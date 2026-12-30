/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "controller.h"

#include <tam.h>

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_IPC_LINE 384
#define MAX_IPC_RESP 4096
#define PICK_TTL_MS 30000
#ifndef REQUEST_MS /* the test build waits less */
#define REQUEST_MS 2000
#endif
#define MAX_SERVER_LOCKOUT_SEC 10

static int64_t ctrl_monotonic_ms(void) {
	return tam_monotonic_ms();
}

const char *seat_state_name(enum seat_state st) {
	switch (st) {
	case SEAT_STATE_LOCKED:
		return "LOCKED";
	case SEAT_STATE_ACTIVE_USER:
		return "ACTIVE_USER";
	case SEAT_STATE_OPEN:
		return "OPEN";
	default:
		return "UNKNOWN";
	}
}

const char *session_kind_name(enum session_kind kind) {
	return (kind == SESSION_KIND_GRAPHICAL) ? "graphical" : "console";
}

static void wipe_pending_pick(struct seat_controller *c) {
	explicit_bzero(&c->pending_pick, sizeof(c->pending_pick));
}

static int bind_unix_socket(const char *path, mode_t mode, gid_t gid) {
	/* tam_sock_listen replaces only a stale socket: a daemon that is still
	 * running, or anything that is not a socket, is never unlinked. */
	int fd = tam_sock_listen(path, 0600, 8);
	if (fd < 0)
		return -errno;

	if (gid != (gid_t)-1) {
		if (chown(path, (uid_t)-1, gid) < 0) {
			int err = -errno;
			close(fd);
			(void)unlink(path);
			return err;
		}
	}

	if (chmod(path, mode) < 0) {
		int err = -errno;
		close(fd);
		(void)unlink(path);
		return err;
	}

	return fd;
}

static struct seat_session *find_session_by_vt(struct seat_controller *c,
											   int vt_nr) {
	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (c->sessions[i].active && c->sessions[i].vt_nr == vt_nr)
			return &c->sessions[i];
	}
	return NULL;
}

static bool active_graphical_unconfirmed(struct seat_controller *c) {
	if (c->state != SEAT_STATE_ACTIVE_USER || c->active_vt == c->lock_vt)
		return false;
	struct seat_session *s = find_session_by_vt(c, c->active_vt);
	if (!s)
		return false;
	if (s->kind != SESSION_KIND_GRAPHICAL || s->lock_confirmed)
		return false;
	if (s->has_locker && c->vt.is_text &&
		c->vt.is_text(c->vt.ctx, s->vt_nr) == 1) {
		/* The desktop has ended and left its text login. */
		s->has_locker = false;
		s->kind = SESSION_KIND_CONSOLE;
		s->lock_confirmed = true;
		return false;
	}
	return true;
}

static bool auth_peer_allowed(struct seat_controller *c, uid_t peer_uid) {
	if (peer_uid == c->allowed_uid)
		return true;
	struct seat_session *s = find_session_by_vt(c, c->active_vt);
	if (s && s->kind == SESSION_KIND_GRAPHICAL && s->lock_confirmed &&
		s->uid == peer_uid)
		return true;
	return false;
}

static int parse_vt_arg(const char *s, int *out_vt) {
	if (!s || *s == '\0')
		return -EINVAL;
	int64_t val = 0;
	if (tam_parse_i64(s, strlen(s), 10, 0, &val) != 0)
		return -EINVAL;
	if (val < TAM_VT_MIN || val > TAM_VT_MAX)
		return -ERANGE;
	*out_vt = (int)val;
	return 0;
}

static int generate_pick_token(char out[TAM_HIDE_PICK_TOKEN_HEX_LEN + 1]) {
	static const char hex[] = "0123456789abcdef";
	uint8_t raw[16];
	size_t off = 0;
	while (off < sizeof(raw)) {
		ssize_t n = getrandom(raw + off, sizeof(raw) - off, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			explicit_bzero(raw, sizeof(raw));
			return -errno;
		}
		off += (size_t)n;
	}
	for (size_t i = 0; i < sizeof(raw); i++) {
		out[i * 2] = hex[(raw[i] >> 4) & 0x0f];
		out[i * 2 + 1] = hex[raw[i] & 0x0f];
	}
	out[TAM_HIDE_PICK_TOKEN_HEX_LEN] = '\0';
	explicit_bzero(raw, sizeof(raw));
	return 0;
}

static bool consttime_streq(const char *a, const char *b, size_t len) {
	unsigned char diff = 0;
	for (size_t i = 0; i < len; i++)
		diff |= (unsigned char)(a[i] ^ b[i]);
	return diff == 0;
}

static int init_controller(struct seat_controller *c, const struct vt_ops *vt,
						   int lock_vt, const char *socket_path,
						   uid_t allowed_uid, bool open) {
	if (!c || !vt || !socket_path)
		return -EINVAL;
	if (lock_vt < TAM_VT_MIN || lock_vt > TAM_VT_MAX)
		return -EINVAL;

	memset(c, 0, sizeof(*c));
	c->vt = *vt;
	c->lock_vt = lock_vt;
	c->active_vt = -1;
	c->state = SEAT_STATE_LOCKED;
	c->vt_locked = false;
	c->allowed_uid = allowed_uid;
	c->listen_fd = -1;
	c->auth_fd = -1;
	passcode_store_init(&c->store);
	strncpy(c->socket_path, socket_path, sizeof(c->socket_path) - 1);

	c->login_vt = TAM_VT_MIN;
	int rc;
	if (open) {
		rc = c->vt.get_active(c->vt.ctx, &c->active_vt);
		if (rc < 0)
			return rc;
		if (c->active_vt != lock_vt)
			c->login_vt = c->active_vt;
		c->state = SEAT_STATE_OPEN;
		c->starting = true;
		goto bind;
	}

	/* Fail-closed first: engage VT_LOCKSWITCH before anything else. */
	rc = c->vt.lock_switch(c->vt.ctx);
	if (rc < 0)
		return rc;
	c->vt_locked = true;

	/* Check current active VT; atomically move to lock_vt if needed. */
	int cur_vt = -1;
	rc = c->vt.get_active(c->vt.ctx, &cur_vt);
	if (rc < 0 || cur_vt != lock_vt) {
		rc = vt_atomic_handoff(&c->vt, lock_vt, NULL);
		if (rc < 0)
			return rc;
	}
	c->active_vt = lock_vt;
	c->state = SEAT_STATE_LOCKED;

	if (c->vt.render_banner)
		(void)c->vt.render_banner(c->vt.ctx, lock_vt, "controller ready");

bind:;
	int fd = bind_unix_socket(socket_path, 0600, (gid_t)-1);
	if (fd < 0)
		return fd;
	c->listen_fd = fd;
	return 0;
}

int controller_init(struct seat_controller *c, const struct vt_ops *vt,
					int lock_vt, const char *socket_path, uid_t allowed_uid) {
	return init_controller(c, vt, lock_vt, socket_path, allowed_uid, false);
}

int controller_init_open(struct seat_controller *c, const struct vt_ops *vt,
						 int lock_vt, const char *socket_path,
						 uid_t allowed_uid) {
	return init_controller(c, vt, lock_vt, socket_path, allowed_uid, true);
}

int controller_open_seat(struct seat_controller *c) {
	if (!c)
		return -EINVAL;
	int vt = -1;
	int rc = c->vt.get_active(c->vt.ctx, &vt);
	if (rc < 0)
		return rc;
	/* A controller that has just started may find what a killed one left. */
	if (c->state == SEAT_STATE_OPEN && !(c->starting && vt == c->lock_vt))
		return 0;

	wipe_pending_pick(c);
	rc = c->vt.unlock_switch(c->vt.ctx);
	if (rc < 0)
		return rc;
	if (vt == c->lock_vt) {
		rc = c->vt.activate_and_wait(c->vt.ctx, c->login_vt);
		if (rc < 0) {
			(void)c->vt.lock_switch(c->vt.ctx);
			return rc;
		}
		vt = c->login_vt;
	}
	c->active_vt = vt;
	c->vt_locked = false;
	c->state = SEAT_STATE_OPEN;
	return 0;
}

/* Someone has logged in on an open seat. */
static int close_open_seat(struct seat_controller *c) {
	/* First hold the VT, then look which one it is. */
	int rc = c->vt.lock_switch(c->vt.ctx);
	if (rc < 0)
		return rc;
	c->vt_locked = true;
	int vt = -1;
	rc = c->vt.get_active(c->vt.ctx, &vt);
	if (rc == 0 && !c->starting && find_session_by_vt(c, vt)) {
		c->active_vt = vt;
		c->state = SEAT_STATE_ACTIVE_USER;
		return 0;
	}
	rc = vt_atomic_handoff(&c->vt, c->lock_vt, NULL);
	if (rc < 0)
		return rc;
	c->active_vt = c->lock_vt;
	c->state = SEAT_STATE_LOCKED;
	if (c->vt.render_banner)
		(void)c->vt.render_banner(c->vt.ctx, c->lock_vt, "locked");
	return 0;
}

int controller_enable_auth_socket(struct seat_controller *c,
								  const char *auth_socket_path,
								  mode_t mode,
								  gid_t gid) {
	if (!c || !auth_socket_path || auth_socket_path[0] == '\0')
		return -EINVAL;
	if (c->auth_fd >= 0) {
		close(c->auth_fd);
		c->auth_fd = -1;
	}
	if (c->auth_socket_path[0] != '\0') {
		(void)unlink(c->auth_socket_path);
		c->auth_socket_path[0] = '\0';
	}

	int fd = bind_unix_socket(auth_socket_path, mode, gid);
	if (fd < 0)
		return fd;
	c->auth_fd = fd;
	strncpy(c->auth_socket_path, auth_socket_path,
			sizeof(c->auth_socket_path) - 1);
	return 0;
}

int controller_load_store(struct seat_controller *c, const char *store_path) {
	if (!c || !store_path || store_path[0] == '\0')
		return -EINVAL;
	if (strlen(store_path) >= sizeof(c->store_path))
		return -ENAMETOOLONG;
	snprintf(c->store_path, sizeof(c->store_path), "%s", store_path);
	return passcode_store_load(&c->store, store_path);
}

int controller_reload_store(struct seat_controller *c) {
	if (!c || c->store_path[0] == '\0')
		return -EINVAL;

	struct passcode_store tmp;
	passcode_store_init(&tmp);
	int rc = passcode_store_load(&tmp, c->store_path);
	if (rc < 0) {
		passcode_store_destroy(&tmp);
		return rc;
	}

	passcode_store_destroy(&c->store);
	c->store = tmp;
	wipe_pending_pick(c);
	return 0;
}

int controller_reconcile_sessions(struct seat_controller *c,
								  const struct session_snapshot_entry *entries,
								  size_t count) {
	if (!c || (!entries && count > 0))
		return -EINVAL;

	bool active_was_registered =
		(c->state == SEAT_STATE_ACTIVE_USER && c->active_vt != c->lock_vt &&
		 find_session_by_vt(c, c->active_vt) != NULL);
	bool active_replaced = false;

	bool seen[TAM_HIDE_MAX_SESSIONS];
	memset(seen, 0, sizeof(seen));

	for (size_t e = 0; e < count; e++) {
		const struct session_snapshot_entry *ent = &entries[e];
		if (ent->vt_nr < TAM_VT_MIN || ent->vt_nr > TAM_VT_MAX ||
			ent->vt_nr == c->lock_vt)
			continue;
		if (!passcode_username_valid(ent->username))
			continue;

		int existing_idx = -1;
		for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
			if (c->sessions[i].active && c->sessions[i].vt_nr == ent->vt_nr) {
				existing_idx = (int)i;
				break;
			}
		}

		if (existing_idx >= 0) {
			struct seat_session *s = &c->sessions[existing_idx];
			seen[existing_idx] = true;
			bool same_login = s->id[0] == '\0' || strcmp(s->id, ent->id) == 0;
			if (!same_login || s->uid != ent->uid)
				s->has_locker = false;
			enum session_kind kind =
				s->has_locker ? SESSION_KIND_GRAPHICAL : ent->kind;
			bool same_owner =
				same_login && s->uid == ent->uid && s->kind == kind;
			if (ent->vt_nr == c->active_vt &&
				(!same_login || s->uid != ent->uid))
				active_replaced = true;
			snprintf(s->id, sizeof(s->id), "%s", ent->id);
			s->uid = ent->uid;
			s->kind = kind;
			snprintf(s->username, sizeof(s->username), "%s", ent->username);
			if (!same_owner)
				s->lock_confirmed = (kind == SESSION_KIND_CONSOLE);
			continue;
		}

		for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
			if (!c->sessions[i].active) {
				struct seat_session *s = &c->sessions[i];
				s->active = true;
				snprintf(s->id, sizeof(s->id), "%s", ent->id);
				s->vt_nr = ent->vt_nr;
				s->uid = ent->uid;
				snprintf(s->username, sizeof(s->username), "%s", ent->username);
				s->kind = ent->kind;
				s->lock_confirmed = (ent->kind == SESSION_KIND_CONSOLE);
				seen[i] = true;
				break;
			}
		}
	}

	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (c->sessions[i].active && !seen[i]) {
			c->login_vt = c->sessions[i].vt_nr;
			memset(&c->sessions[i], 0, sizeof(c->sessions[i]));
		}
	}

	if (c->state == SEAT_STATE_OPEN) {
		for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
			if (c->sessions[i].active)
				return close_open_seat(c);
		}
		return 0;
	}

	if (active_was_registered &&
		(active_replaced || find_session_by_vt(c, c->active_vt) == NULL)) {
		wipe_pending_pick(c);
		int hrc = vt_atomic_handoff(&c->vt, c->lock_vt, NULL);
		if (hrc == 0) {
			c->active_vt = c->lock_vt;
			c->state = SEAT_STATE_LOCKED;
			if (c->vt.render_banner)
				(void)c->vt.render_banner(c->vt.ctx, c->lock_vt,
										  "session ended");
		}
		return hrc;
	}

	return 0;
}

static int perform_handoff_to_vt(struct seat_controller *c, int target_vt,
								 double *elapsed_ms) {
	if (c->state == SEAT_STATE_OPEN)
		return -ENOENT;
	if (target_vt == c->active_vt && c->state == SEAT_STATE_ACTIVE_USER) {
		struct seat_session *s = find_session_by_vt(c, target_vt);
		if (s && s->kind == SESSION_KIND_GRAPHICAL)
			s->lock_confirmed = false;
		if (elapsed_ms)
			*elapsed_ms = 0.0;
		return 0;
	}
	if (active_graphical_unconfirmed(c))
		return -EAGAIN;

	int rc = vt_atomic_handoff(&c->vt, target_vt, elapsed_ms);
	if (rc < 0)
		return rc;

	c->active_vt = target_vt;
	c->state = SEAT_STATE_ACTIVE_USER;
	/*
	 * Do not clear dst->lock_confirmed on a cross-VT handoff: a newly
	 * registered unlocked graphical session already starts with
	 * lock_confirmed=false, while a previously locked graphical session
	 * remains locked by its compositor until its own tam-hide unlocks it
	 * via a same-VT AUTH/SELECT.
	 */
	return 0;
}

static int handle_register_session(struct seat_controller *c, const char *args,
								   char *resp, size_t resp_size) {
	char vt_s[16], uid_s[32], user_s[TAM_HIDE_USER_MAX], kind_s[16], extra[4];
	int n = sscanf(args, "%15s %31s %63s %15s %3s", vt_s, uid_s, user_s, kind_s,
				   extra);
	if (n != 4) {
		snprintf(resp, resp_size, "ERR invalid_args\n");
		return -EINVAL;
	}

	int vt_nr = 0;
	int rc = parse_vt_arg(vt_s, &vt_nr);
	if (rc < 0 || vt_nr == c->lock_vt) {
		snprintf(resp, resp_size, "ERR invalid_vt\n");
		return -EINVAL;
	}

	uint64_t uid_v = 0;
	if (tam_parse_u64(uid_s, strlen(uid_s), 10, 0, &uid_v) != 0 || uid_v > UINT_MAX) {
		snprintf(resp, resp_size, "ERR invalid_uid\n");
		return -EINVAL;
	}

	if (!passcode_username_valid(user_s)) {
		snprintf(resp, resp_size, "ERR invalid_user\n");
		return -EINVAL;
	}

	enum session_kind kind;
	if (strcmp(kind_s, "graphical") == 0) {
		kind = SESSION_KIND_GRAPHICAL;
	} else if (strcmp(kind_s, "console") == 0) {
		kind = SESSION_KIND_CONSOLE;
	} else {
		snprintf(resp, resp_size, "ERR invalid_kind\n");
		return -EINVAL;
	}

	struct seat_session *slot = find_session_by_vt(c, vt_nr);
	if (!slot) {
		for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
			if (!c->sessions[i].active) {
				slot = &c->sessions[i];
				break;
			}
		}
	}
	if (!slot) {
		snprintf(resp, resp_size, "ERR sessions_full\n");
		return -ENOSPC;
	}

	slot->active = true;
	slot->id[0] = '\0';
	slot->has_locker = false;
	slot->vt_nr = vt_nr;
	slot->uid = (uid_t)uid_v;
	snprintf(slot->username, sizeof(slot->username), "%s", user_s);
	slot->kind = kind;
	slot->lock_confirmed = (kind == SESSION_KIND_CONSOLE);

	snprintf(resp, resp_size,
			 "OK registered vt=%d uid=%u user=%s kind=%s\n",
			 slot->vt_nr, (unsigned)slot->uid, slot->username,
			 session_kind_name(slot->kind));
	return 0;
}

static int handle_unregister_session(struct seat_controller *c,
									 const char *args, char *resp,
									 size_t resp_size) {
	int vt_nr = 0;
	int rc = parse_vt_arg(args, &vt_nr);
	if (rc < 0) {
		snprintf(resp, resp_size, "ERR invalid_vt\n");
		return rc;
	}
	struct seat_session *s = find_session_by_vt(c, vt_nr);
	if (!s) {
		snprintf(resp, resp_size, "ERR unknown_session\n");
		return -ENOENT;
	}
	memset(s, 0, sizeof(*s));
	snprintf(resp, resp_size, "OK unregistered vt=%d\n", vt_nr);
	return 0;
}

static int handle_confirm_lock(struct seat_controller *c, uid_t peer_uid,
							   bool is_admin, const char *args, char *resp,
							   size_t resp_size) {
	int vt_nr = 0;
	int rc = parse_vt_arg(args, &vt_nr);
	if (rc < 0) {
		snprintf(resp, resp_size, "ERR invalid_vt\n");
		return rc;
	}
	struct seat_session *s = find_session_by_vt(c, vt_nr);
	if (!s) {
		snprintf(resp, resp_size, "ERR unknown_session\n");
		return -ENOENT;
	}
	if (!is_admin && peer_uid != c->allowed_uid && s->uid != peer_uid) {
		snprintf(resp, resp_size, "ERR permission_denied\n");
		return -EPERM;
	}
	if (s->uid == peer_uid) {
		/* Only a compositor's locker says this, so this is a desktop. */
		if (s->kind == SESSION_KIND_CONSOLE)
			s->has_locker = true;
		s->kind = SESSION_KIND_GRAPHICAL;
	}
	s->lock_confirmed = true;
	snprintf(resp, resp_size, "OK lock_confirmed vt=%d\n", vt_nr);
	return 0;
}

static int handle_sessions_list(struct seat_controller *c, char *resp,
								size_t resp_size) {
	size_t count = 0;
	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (c->sessions[i].active)
			count++;
	}
	size_t off = 0;
	int n = snprintf(resp, resp_size, "OK count=%zu\n", count);
	if (n < 0 || (size_t)n >= resp_size)
		return -ENOSPC;
	off = (size_t)n;

	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (!c->sessions[i].active)
			continue;
		const struct seat_session *s = &c->sessions[i];
		n = snprintf(resp + off, resp_size - off,
					 "SESSION vt=%d uid=%u user=%s kind=%s locked=%d\n",
					 s->vt_nr, (unsigned)s->uid, s->username,
					 session_kind_name(s->kind), s->lock_confirmed ? 1 : 0);
		if (n < 0 || off + (size_t)n >= resp_size)
			return -ENOSPC;
		off += (size_t)n;
	}
	n = snprintf(resp + off, resp_size - off, "END\n");
	if (n < 0 || off + (size_t)n >= resp_size)
		return -ENOSPC;
	return 0;
}

static int handle_auth_attempt(struct seat_controller *c, uid_t peer_uid,
							   const char *pass, size_t pass_len, char *resp,
							   size_t resp_size) {
	if (!auth_peer_allowed(c, peer_uid)) {
		snprintf(resp, resp_size, "ERR permission_denied\n");
		return -EPERM;
	}

	int64_t now_ms = ctrl_monotonic_ms();
	if (c->auth_lockout_until_ms > now_ms) {
		int rem = (int)((c->auth_lockout_until_ms - now_ms + 999) / 1000);
		snprintf(resp, resp_size, "ERR lockout sec=%d\n", rem);
		return -EAGAIN;
	}

	if (pass_len == 0) {
		snprintf(resp, resp_size, "ERR denied\n");
		return -EACCES;
	}

	struct passcode_match matches[TAM_HIDE_MAX_ACCOUNTS];
	size_t nmatch = passcode_store_match(&c->store, pass, pass_len, matches,
										 TAM_HIDE_MAX_ACCOUNTS);
	if (nmatch == 0) {
		wipe_pending_pick(c);
		c->auth_fail_count++;
		if (c->auth_fail_count >= 3) {
			unsigned int shift = c->auth_fail_count - 3;
			int64_t delay_sec = (shift >= 4) ? MAX_SERVER_LOCKOUT_SEC
											 : ((int64_t)1 << shift);
			if (delay_sec > MAX_SERVER_LOCKOUT_SEC)
				delay_sec = MAX_SERVER_LOCKOUT_SEC;
			c->auth_lockout_until_ms = now_ms + delay_sec * 1000;
			snprintf(resp, resp_size, "ERR lockout sec=%d\n", (int)delay_sec);
			return -EAGAIN;
		}
		snprintf(resp, resp_size, "ERR denied\n");
		return -EACCES;
	}

	/* Build candidate list across matched accounts and their sessions. */
	struct seat_pick_candidate cands[TAM_HIDE_MAX_PICK_CANDIDATES];
	size_t ncand = 0;
	for (size_t m = 0; m < nmatch && ncand < TAM_HIDE_MAX_PICK_CANDIDATES; m++) {
		bool had_session = false;
		for (size_t s = 0;
			 s < TAM_HIDE_MAX_SESSIONS && ncand < TAM_HIDE_MAX_PICK_CANDIDATES;
			 s++) {
			if (c->sessions[s].active && c->sessions[s].uid == matches[m].uid) {
				struct seat_pick_candidate *dst = &cands[ncand];
				dst->index = (int)ncand;
				dst->uid = c->sessions[s].uid;
				dst->vt_nr = c->sessions[s].vt_nr;
				snprintf(dst->username, sizeof(dst->username), "%s",
						 matches[m].username);
				dst->kind = c->sessions[s].kind;
				ncand++;
				had_session = true;
			}
		}
		if (!had_session && ncand < TAM_HIDE_MAX_PICK_CANDIDATES) {
			struct seat_pick_candidate *dst = &cands[ncand];
			dst->index = (int)ncand;
			dst->uid = matches[m].uid;
			dst->vt_nr = 0;
			snprintf(dst->username, sizeof(dst->username), "%s",
					 matches[m].username);
			dst->kind = SESSION_KIND_CONSOLE;
			ncand++;
		}
	}

	c->auth_fail_count = 0;
	c->auth_lockout_until_ms = 0;

	if (ncand == 1) {
		wipe_pending_pick(c);
		if (cands[0].vt_nr >= TAM_VT_MIN) {
			double ms = 0.0;
			int rc = perform_handoff_to_vt(c, cands[0].vt_nr, &ms);
			if (rc == -EAGAIN) {
				snprintf(resp, resp_size, "ERR lock_unconfirmed\n");
				return rc;
			}
			if (rc < 0) {
				snprintf(resp, resp_size, "ERR handoff_failed errno=%d\n", -rc);
				return rc;
			}
		}
		snprintf(resp, resp_size, "OK user=%s uid=%u vt=%d\n",
				 cands[0].username, (unsigned)cands[0].uid, cands[0].vt_nr);
		return 0;
	}

	/* Multiple accounts or sessions matched: issue a single-use PICK token. */
	wipe_pending_pick(c);
	if (generate_pick_token(c->pending_pick.token) < 0) {
		snprintf(resp, resp_size, "ERR internal\n");
		return -EIO;
	}
	c->pending_pick.active = true;
	c->pending_pick.owner_uid = peer_uid;
	c->pending_pick.expires_ms = now_ms + PICK_TTL_MS;
	c->pending_pick.count = ncand;
	memcpy(c->pending_pick.items, cands, ncand * sizeof(*cands));

	size_t off = 0;
	int w = snprintf(resp, resp_size, "PICK token=%s count=%zu\n",
					 c->pending_pick.token, ncand);
	if (w < 0 || (size_t)w >= resp_size) {
		wipe_pending_pick(c);
		snprintf(resp, resp_size, "ERR resp_overflow\n");
		return -ENOSPC;
	}
	off = (size_t)w;
	for (size_t i = 0; i < ncand; i++) {
		w = snprintf(resp + off, resp_size - off,
					 "ITEM %d user=%s uid=%u vt=%d kind=%s\n",
					 cands[i].index, cands[i].username,
					 (unsigned)cands[i].uid, cands[i].vt_nr,
					 session_kind_name(cands[i].kind));
		if (w < 0 || off + (size_t)w >= resp_size) {
			wipe_pending_pick(c);
			snprintf(resp, resp_size, "ERR resp_overflow\n");
			return -ENOSPC;
		}
		off += (size_t)w;
	}
	w = snprintf(resp + off, resp_size - off, "END\n");
	if (w < 0 || off + (size_t)w >= resp_size) {
		wipe_pending_pick(c);
		snprintf(resp, resp_size, "ERR resp_overflow\n");
		return -ENOSPC;
	}
	return 0;
}

static int handle_select(struct seat_controller *c, uid_t peer_uid,
						 const char *args, char *resp, size_t resp_size) {
	if (!auth_peer_allowed(c, peer_uid)) {
		snprintf(resp, resp_size, "ERR permission_denied\n");
		return -EPERM;
	}

	char tok[64], idx_s[16], extra[4];
	if (sscanf(args, "%63s %15s %3s", tok, idx_s, extra) != 2) {
		snprintf(resp, resp_size, "ERR invalid_args\n");
		return -EINVAL;
	}

	int64_t now_ms = ctrl_monotonic_ms();
	if (!c->pending_pick.active || now_ms > c->pending_pick.expires_ms) {
		wipe_pending_pick(c);
		snprintf(resp, resp_size, "ERR pick_expired\n");
		return -ENOENT;
	}
	if (c->pending_pick.owner_uid != peer_uid) {
		snprintf(resp, resp_size, "ERR permission_denied\n");
		return -EPERM;
	}
	if (strlen(tok) != TAM_HIDE_PICK_TOKEN_HEX_LEN ||
		!consttime_streq(tok, c->pending_pick.token,
						 TAM_HIDE_PICK_TOKEN_HEX_LEN)) {
		snprintf(resp, resp_size, "ERR invalid_token\n");
		return -EACCES;
	}

	int64_t idx = 0;
	if (tam_parse_i64(idx_s, strlen(idx_s), 10, 0, &idx) != 0 || idx < 0 ||
		(size_t)idx >= c->pending_pick.count) {
		snprintf(resp, resp_size, "ERR invalid_index\n");
		return -EINVAL;
	}

	struct seat_pick_candidate chosen = c->pending_pick.items[idx];
	/* Single-use token: consume and wipe immediately before handoff. */
	wipe_pending_pick(c);

	if (chosen.vt_nr >= TAM_VT_MIN) {
		double ms = 0.0;
		int rc = perform_handoff_to_vt(c, chosen.vt_nr, &ms);
		if (rc == -EAGAIN) {
			snprintf(resp, resp_size, "ERR lock_unconfirmed\n");
			return rc;
		}
		if (rc < 0) {
			snprintf(resp, resp_size, "ERR handoff_failed errno=%d\n", -rc);
			return rc;
		}
	}

	snprintf(resp, resp_size, "OK user=%s uid=%u vt=%d\n",
			 chosen.username, (unsigned)chosen.uid, chosen.vt_nr);
	return 0;
}

int controller_dispatch_auth(struct seat_controller *c,
							 uid_t peer_uid,
							 const char *line,
							 char *resp,
							 size_t resp_size) {
	if (!c || !line || !resp || resp_size == 0)
		return -EINVAL;

	char buf[MAX_IPC_LINE];
	size_t len = strnlen(line, sizeof(buf));
	if (len >= sizeof(buf)) {
		snprintf(resp, resp_size, "ERR line_too_long\n");
		return -E2BIG;
	}
	memcpy(buf, line, len);
	buf[len] = '\0';

	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
		buf[--len] = '\0';

	int rc = -EINVAL;
	if (strncmp(buf, "CONFIRM_LOCK ", 13) == 0) {
		while (len > 13 && buf[len - 1] == ' ')
			buf[--len] = '\0';
		rc = handle_confirm_lock(c, peer_uid, false, buf + 13, resp, resp_size);
	} else if (strncmp(buf, "AUTH ", 5) == 0) {
		rc = handle_auth_attempt(c, peer_uid, buf + 5, len - 5, resp,
								 resp_size);
	} else if (strncmp(buf, "SELECT ", 7) == 0) {
		while (len > 7 && buf[len - 1] == ' ')
			buf[--len] = '\0';
		rc = handle_select(c, peer_uid, buf + 7, resp, resp_size);
	} else if (strcmp(buf, "CANCEL") == 0) {
		if (!auth_peer_allowed(c, peer_uid)) {
			snprintf(resp, resp_size, "ERR permission_denied\n");
			rc = -EPERM;
		} else {
			if (c->pending_pick.active &&
				(c->pending_pick.owner_uid == peer_uid ||
				 peer_uid == c->allowed_uid))
				wipe_pending_pick(c);
			snprintf(resp, resp_size, "OK cancelled\n");
			rc = 0;
		}
	} else {
		snprintf(resp, resp_size, "ERR unknown_command\n");
		rc = -EINVAL;
	}

	explicit_bzero(buf, sizeof(buf));
	return rc;
}

int controller_dispatch(struct seat_controller *c,
						const char *line,
						char *resp,
						size_t resp_size) {
	if (!c || !line || !resp || resp_size == 0)
		return -EINVAL;

	char buf[MAX_IPC_LINE];
	size_t len = strnlen(line, sizeof(buf));
	if (len >= sizeof(buf)) {
		snprintf(resp, resp_size, "ERR line_too_long\n");
		return -E2BIG;
	}
	memcpy(buf, line, len);
	buf[len] = '\0';

	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
					   buf[len - 1] == ' '))
		buf[--len] = '\0';

	int rc = 0;
	if (strcmp(buf, "PING") == 0) {
		snprintf(resp, resp_size, "OK pong\n");
	} else if (strcmp(buf, "STATUS") == 0) {
		int live_vt = c->active_vt;
		if (c->vt.get_active(c->vt.ctx, &live_vt) == 0)
			c->active_vt = live_vt;
		snprintf(resp, resp_size,
				 "OK state=%s lock_vt=%d active_vt=%d vt_locked=%d\n",
				 seat_state_name(c->state), c->lock_vt, c->active_vt,
				 c->vt_locked ? 1 : 0);
	} else if (strcmp(buf, "LOCK") == 0) {
		if (c->state == SEAT_STATE_OPEN) {
			/* There would be nobody to unlock it. */
			snprintf(resp, resp_size, "ERR nobody_logged_in\n");
			rc = -ENOENT;
		} else if (active_graphical_unconfirmed(c)) {
			snprintf(resp, resp_size, "ERR lock_unconfirmed\n");
			rc = -EAGAIN;
		} else {
			double ms = 0.0;
			rc = vt_atomic_handoff(&c->vt, c->lock_vt, &ms);
			if (rc < 0) {
				snprintf(resp, resp_size, "ERR handoff_failed errno=%d\n", -rc);
			} else {
				c->active_vt = c->lock_vt;
				c->state = SEAT_STATE_LOCKED;
				if (c->vt.render_banner)
					(void)c->vt.render_banner(c->vt.ctx, c->lock_vt, "locked");
				snprintf(resp, resp_size,
						 "OK state=%s active_vt=%d vt_locked=1 handoff_ms=%.2f\n",
						 seat_state_name(c->state), c->active_vt, ms);
			}
		}
	} else if (strncmp(buf, "HANDOFF ", 8) == 0) {
		int target_vt = 0;
		rc = parse_vt_arg(buf + 8, &target_vt);
		if (rc < 0) {
			snprintf(resp, resp_size, "ERR invalid_vt\n");
		} else if (target_vt == c->lock_vt) {
			snprintf(resp, resp_size, "ERR target_is_lock_vt\n");
			rc = -EINVAL;
		} else {
			double ms = 0.0;
			rc = perform_handoff_to_vt(c, target_vt, &ms);
			if (rc == -EAGAIN) {
				snprintf(resp, resp_size, "ERR lock_unconfirmed\n");
			} else if (rc < 0) {
				snprintf(resp, resp_size, "ERR handoff_failed errno=%d\n", -rc);
			} else {
				snprintf(resp, resp_size,
						 "OK state=%s active_vt=%d vt_locked=1 handoff_ms=%.2f\n",
						 seat_state_name(c->state), c->active_vt, ms);
			}
		}
	} else if (strncmp(buf, "REGISTER_SESSION ", 17) == 0) {
		rc = handle_register_session(c, buf + 17, resp, resp_size);
	} else if (strncmp(buf, "UNREGISTER_SESSION ", 19) == 0) {
		rc = handle_unregister_session(c, buf + 19, resp, resp_size);
	} else if (strncmp(buf, "CONFIRM_LOCK ", 13) == 0) {
		rc = handle_confirm_lock(c, c->allowed_uid, true, buf + 13, resp,
								 resp_size);
	} else if (strcmp(buf, "SESSIONS") == 0) {
		rc = handle_sessions_list(c, resp, resp_size);
	} else if (strcmp(buf, "RELOAD_STORE") == 0) {
		rc = controller_reload_store(c);
		if (rc < 0) {
			snprintf(resp, resp_size, "ERR reload_failed errno=%d\n", -rc);
		} else {
			snprintf(resp, resp_size, "OK reloaded count=%zu\n", c->store.count);
		}
	} else {
		snprintf(resp, resp_size, "ERR unknown_command\n");
		rc = -EINVAL;
	}

	explicit_bzero(buf, sizeof(buf));
	return rc;
}

/* One request line within one 2-second deadline for the whole line. The
 * daemon serves one client at a time, so a client that trickles bytes (or
 * sends none) must not hold it: the old reader allowed 2 s per byte. The
 * reader wipes its copy of the bytes, which may carry a passcode. */
static ssize_t read_bounded_line(int fd, char *buf, size_t max_len) {
	ssize_t n = tam_sock_read_line(fd, buf, max_len, REQUEST_MS);
	if (n >= 0)
		return n;
	if (errno == ENODATA) {
		buf[0] = '\0';
		return 0;
	}
	return -errno;
}

/* One write, which SO_SNDTIMEO bounds: a client that has gone away or does not
 * read loses its answer, and must not hold up the seat. */
static void send_reply(int fd, const char *text) {
	ssize_t sent = write(fd, text, strlen(text));
	(void)sent;
}

static int handle_socket_one(struct seat_controller *c, int listen_fd,
							 bool is_auth) {
	if (!c || listen_fd < 0)
		return -EINVAL;

	int client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
	if (client_fd < 0)
		return -errno;

	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	(void)setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct ucred cred;
	if (tam_sock_peer_uid(client_fd, &cred.uid) < 0) {
		send_reply(client_fd, "ERR peercred_failed\n");
		close(client_fd);
		return -EACCES;
	}

	if (!is_auth && cred.uid != c->allowed_uid) {
		send_reply(client_fd, "ERR permission_denied\n");
		close(client_fd);
		return -EPERM;
	}

	char req[MAX_IPC_LINE];
	ssize_t n = read_bounded_line(client_fd, req, sizeof(req));
	if (n <= 0) {
		explicit_bzero(req, sizeof(req));
		close(client_fd);
		return (n < 0) ? (int)n : 0;
	}

	char resp[MAX_IPC_RESP];
	if (is_auth)
		(void)controller_dispatch_auth(c, cred.uid, req, resp, sizeof(resp));
	else
		(void)controller_dispatch(c, req, resp, sizeof(resp));

	explicit_bzero(req, sizeof(req));
	send_reply(client_fd, resp);
	explicit_bzero(resp, sizeof(resp));
	close(client_fd);
	return 0;
}

int controller_handle_one(struct seat_controller *c) {
	return handle_socket_one(c, c ? c->listen_fd : -1, false);
}

int controller_handle_auth_one(struct seat_controller *c) {
	return handle_socket_one(c, c ? c->auth_fd : -1, true);
}

void controller_cleanup(struct seat_controller *c, bool release_vt_lock) {
	if (!c)
		return;
	wipe_pending_pick(c);
	passcode_store_destroy(&c->store);
	if (c->listen_fd >= 0) {
		close(c->listen_fd);
		c->listen_fd = -1;
	}
	if (c->socket_path[0] != '\0')
		(void)unlink(c->socket_path);
	if (c->auth_fd >= 0) {
		close(c->auth_fd);
		c->auth_fd = -1;
	}
	if (c->auth_socket_path[0] != '\0')
		(void)unlink(c->auth_socket_path);
	if (release_vt_lock && c->vt.unlock_switch) {
		(void)c->vt.unlock_switch(c->vt.ctx);
		c->vt_locked = false;
	}
}

const struct seat_session *controller_active_session(const struct seat_controller *c) {
	if (!c || c->state != SEAT_STATE_ACTIVE_USER || c->active_vt == c->lock_vt)
		return NULL;
	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (c->sessions[i].active && c->sessions[i].vt_nr == c->active_vt)
			return &c->sessions[i];
	}
	return NULL;
}

bool controller_active_needs_desktop_lock(const struct seat_controller *c,
										  uid_t *out_uid, int *out_vt) {
	const struct seat_session *s = controller_active_session(c);
	if (!s)
		return false;
	bool is_graphics = (s->kind == SESSION_KIND_GRAPHICAL);
	if (!is_graphics && c->vt.is_text && c->vt.is_text(c->vt.ctx, s->vt_nr) == 0)
		is_graphics = true;
	if (!is_graphics)
		return false;
	if (s->kind == SESSION_KIND_GRAPHICAL && s->lock_confirmed)
		return false;
	if (out_uid)
		*out_uid = s->uid;
	if (out_vt)
		*out_vt = s->vt_nr;
	return true;
}

bool controller_active_is_locked_desktop(const struct seat_controller *c) {
	const struct seat_session *s = controller_active_session(c);
	return s && s->kind == SESSION_KIND_GRAPHICAL && s->lock_confirmed;
}

int controller_lock_seat_now(struct seat_controller *c, const char *reason,
							 bool force) {
	if (!c)
		return -EINVAL;
	if (c->state == SEAT_STATE_OPEN)
		return -ENOENT;
	if (c->state == SEAT_STATE_LOCKED)
		return 0;
	if (!force && active_graphical_unconfirmed(c))
		return -EAGAIN;

	int rc = vt_atomic_handoff(&c->vt, c->lock_vt, NULL);
	if (rc < 0)
		return rc;
	c->active_vt = c->lock_vt;
	c->state = SEAT_STATE_LOCKED;
	if (c->vt.render_banner)
		(void)c->vt.render_banner(c->vt.ctx, c->lock_vt,
								  reason ? reason : "locked");
	return 0;
}
