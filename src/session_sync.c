/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session_sync.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef TAM_HIDE_HAVE_SYSTEMD
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <systemd/sd-login.h>
#include <unistd.h>

/*
 * The login manager may start after tam-hided: OpenRC and runit do not wait
 * for elogind to be ready. Its session files may also move out of sight, when
 * a service mounts a new /run/systemd. So w->fd is an epoll set of:
 *
 *   - the login manager's own monitor, once its folder exists;
 *   - until then, an inotify watch for that folder and its parent;
 *   - the mount table, which is always watched;
 *   - the first process of each login, to know when it has really ended.
 *
 * It only says that something happened. The mount table tells of a change
 * once, and poll() on the set takes that, so epoll_wait() may not see it.
 */

#define SESSIONS_FOLDER "/run/systemd/sessions"

static bool add_event(struct session_watcher *w, int fd, uint32_t events) {
	struct epoll_event ev = { .events = events, .data.fd = fd };
	return epoll_ctl(w->fd, EPOLL_CTL_ADD, fd, &ev) == 0;
}

static void drop_monitor(struct session_watcher *w) {
	if (!w->monitor)
		return;
	(void)epoll_ctl(w->fd, EPOLL_CTL_DEL, sd_login_monitor_get_fd(w->monitor),
					NULL);
	w->monitor = sd_login_monitor_unref(w->monitor);
}

static void drop_folder_watch(struct session_watcher *w) {
	if (w->folder_fd >= 0)
		close(w->folder_fd); /* leaves the epoll set too */
	w->folder_fd = -1;
}

/* The first process of a login: 0, or a negative errno. */
static int get_leader(const char *id, pid_t *pid) {
#ifdef TAM_HIDE_HAVE_LEADER
	return sd_session_get_leader(id, pid);
#else
	/* Void's elogind has no call for it, but keeps it in the same file. */
	char path[sizeof(SESSIONS_FOLDER "/") + TAM_HIDE_SESSION_ID_MAX];
	snprintf(path, sizeof(path), SESSIONS_FOLDER "/%s", id);
	FILE *file = fopen(path, "re");
	if (!file)
		return -errno;
	char line[256];
	int found = 0;
	while (found <= 0 && fgets(line, sizeof(line), file)) {
		if (sscanf(line, "LEADER=%d", &found) != 1)
			found = 0;
	}
	fclose(file);
	*pid = found;
	return found > 0 ? 0 : -EINVAL;
#endif
}

/* Follow the first process of a login until it ends. */
static bool follow_leader(struct session_watcher *w, const char *id) {
	struct session_leader *free_one = NULL;
	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (strcmp(w->leaders[i].id, id) == 0)
			return true;
		if (!free_one && w->leaders[i].id[0] == '\0')
			free_one = &w->leaders[i];
	}
	pid_t pid = 0;
	if (!free_one || strlen(id) >= sizeof(free_one->id) ||
		get_leader(id, &pid) < 0)
		return false;
	int fd = (int)syscall(SYS_pidfd_open, pid, 0);
	if (fd < 0)
		return errno == ESRCH;
	if (!add_event(w, fd, EPOLLIN)) {
		close(fd);
		return false;
	}
	free_one->fd = fd;
	snprintf(free_one->id, sizeof(free_one->id), "%s", id);
	return true;
}

static void forget_leader(struct session_leader *leader) {
	close(leader->fd); /* leaves the epoll set too */
	leader->id[0] = '\0';
}

/* Whether a login seen before still runs. Forgets those that have ended. */
static bool leaders_run(struct session_watcher *w) {
	bool any = false;
	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (w->leaders[i].id[0] == '\0')
			continue;
		struct pollfd p = { .fd = w->leaders[i].fd, .events = POLLIN };
		if (poll(&p, 1, 0) > 0)
			forget_leader(&w->leaders[i]);
		else
			any = true;
	}
	return any;
}

/* A session that has gone since it was listed is no login; any other failure
 * leaves the question open. */
static bool may_be_login(int rc) {
	return rc != -ENXIO && rc != -ENOENT;
}

/* Whether the monitor watches the folder that is at its path now. */
static bool folder_is_watched(struct session_watcher *w) {
	/* The kernel tells of a mount before it can be seen. Reading the table
	 * waits until it is done. */
	char byte;
	(void)!pread(w->mounts_fd, &byte, 1, 0);
	struct stat st;
	return w->monitor && stat(SESSIONS_FOLDER, &st) == 0 &&
		   st.st_dev == w->folder_dev && st.st_ino == w->folder_ino;
}

/* Watch the login manager's sessions, or wait for its folder to appear. */
static int find_login_manager(struct session_watcher *w) {
	drop_monitor(w);
	drop_folder_watch(w);

	/* Watch first and look second, so that nothing falls in between. */
	w->folder_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (w->folder_fd < 0)
		return -errno;
	const uint32_t made = IN_CREATE | IN_MOVED_TO | IN_ONLYDIR;
	if (inotify_add_watch(w->folder_fd, "/run", made) < 0)
		return -errno;
	(void)inotify_add_watch(w->folder_fd, "/run/systemd", made);
	if (!add_event(w, w->folder_fd, EPOLLIN))
		return -errno;

	struct stat st;
	sd_login_monitor *mon = NULL;
	if (stat(SESSIONS_FOLDER, &st) < 0 ||
		sd_login_monitor_new("session", &mon) < 0)
		return 0; /* not there yet */
	int fd = sd_login_monitor_get_fd(mon);
	if (fd < 0 || !add_event(w, fd, EPOLLIN)) {
		sd_login_monitor_unref(mon);
		return 0;
	}
	w->monitor = mon;
	w->folder_dev = st.st_dev;
	w->folder_ino = st.st_ino;
	drop_folder_watch(w);
	return 0;
}

int session_watcher_init(struct session_watcher *w) {
	if (!w)
		return -EINVAL;
	memset(w, 0, sizeof(*w));
	w->fd = w->folder_fd = w->mounts_fd = -1;

	w->fd = epoll_create1(EPOLL_CLOEXEC);
	if (w->fd < 0)
		return -errno;
	w->mounts_fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
	int rc = 0;
	if (w->mounts_fd < 0 || !add_event(w, w->mounts_fd, EPOLLPRI))
		rc = -errno;
	if (rc == 0)
		rc = find_login_manager(w);
	if (rc < 0) {
		session_watcher_destroy(w);
		return rc;
	}
	w->active = true;
	return 0;
}

bool session_watcher_found(const struct session_watcher *w) {
	return w && w->monitor;
}

int session_watcher_fd(const struct session_watcher *w) {
	if (!w || !w->active)
		return -1;
	return w->fd;
}

static bool resolve_username(uid_t uid, char out[TAM_HIDE_USER_MAX]) {
	struct passwd pw;
	struct passwd *res = NULL;
	char buf[1024];
	if (getpwuid_r(uid, &pw, buf, sizeof(buf), &res) == 0 && res &&
		res->pw_name && passcode_username_valid(res->pw_name)) {
		snprintf(out, TAM_HIDE_USER_MAX, "%s", res->pw_name);
		return true;
	}
	snprintf(out, TAM_HIDE_USER_MAX, "uid%u", (unsigned)uid);
	return passcode_username_valid(out);
}

int session_watcher_sync(struct session_watcher *w, struct seat_controller *c) {
	if (!w || !w->active || !c)
		return -EINVAL;

	/* Every time, so that an ended process does not wake the loop again. */
	bool running = leaders_run(w);
	if (!folder_is_watched(w)) {
		int rc = find_login_manager(w);
		if (rc < 0)
			return rc;
	}
	if (!w->monitor)
		return 0;
	(void)sd_login_monitor_flush(w->monitor);

	char **sessions = NULL;
	int n = sd_seat_get_sessions("seat0", &sessions, NULL, NULL);
	if (n < 0)
		return n;

	struct session_snapshot_entry entries[TAM_HIDE_MAX_SESSIONS];
	size_t count = 0;
	bool unsure = false; /* there may be a login that could not be read */

	for (int i = 0; i < n && sessions && sessions[i]; i++) {
		const char *sid = sessions[i];

		char *state = NULL;
		if (sd_session_get_state(sid, &state) >= 0 && state) {
			bool closing = (strcmp(state, "closing") == 0);
			free(state);
			if (closing)
				continue;
		}

		unsigned int vtnr = 0;
		if (sd_session_get_vt(sid, &vtnr) < 0 || /* not on a VT */
			vtnr < (unsigned int)TAM_VT_MIN ||
			vtnr > (unsigned int)TAM_VT_MAX ||
			(int)vtnr == c->lock_vt) {
			continue;
		}

		uid_t uid = 0;
		int rc = sd_session_get_uid(sid, &uid);
		if (rc < 0) {
			unsure |= may_be_login(rc);
			continue;
		}

		char *type = NULL;
		rc = sd_session_get_type(sid, &type);
		if (rc < 0 || !type) {
			unsure |= may_be_login(rc);
			continue;
		}

		enum session_kind kind;
		if (strcmp(type, "wayland") == 0 || strcmp(type, "x11") == 0) {
			kind = SESSION_KIND_GRAPHICAL;
		} else if (strcmp(type, "tty") == 0) {
			kind = SESSION_KIND_CONSOLE;
		} else {
			free(type);
			continue;
		}
		free(type);

		char username[TAM_HIDE_USER_MAX];
		if (!resolve_username(uid, username)) {
			unsure = true;
			continue;
		}
		if (!follow_leader(w, sid))
			unsure = true;

		/* Deduplicate by VT, preferring graphical if both exist on a VT. */
		int dup_idx = -1;
		for (size_t k = 0; k < count; k++) {
			if (entries[k].vt_nr == (int)vtnr) {
				dup_idx = (int)k;
				break;
			}
		}
		if (dup_idx >= 0) {
			if (entries[dup_idx].kind == SESSION_KIND_CONSOLE &&
				kind == SESSION_KIND_GRAPHICAL) {
				snprintf(entries[dup_idx].id, sizeof(entries[dup_idx].id),
						 "%s", sid);
				entries[dup_idx].uid = uid;
				entries[dup_idx].kind = kind;
				snprintf(entries[dup_idx].username,
						 sizeof(entries[dup_idx].username), "%s", username);
			}
			continue;
		}

		if (count < TAM_HIDE_MAX_SESSIONS) {
			snprintf(entries[count].id, sizeof(entries[count].id), "%s", sid);
			entries[count].vt_nr = (int)vtnr;
			entries[count].uid = uid;
			entries[count].kind = kind;
			snprintf(entries[count].username, sizeof(entries[count].username),
					 "%s", username);
			count++;
		}
	}

	if (sessions) {
		for (int i = 0; i < n; i++)
			free(sessions[i]);
		free(sessions);
	}

	int rc = controller_reconcile_sessions(c, entries, count);
	if (rc < 0 || count > 0 || unsure || running)
		return rc;
	return controller_open_seat(c);
}

void session_watcher_destroy(struct session_watcher *w) {
	if (!w)
		return;
	if (w->fd >= 0)
		drop_monitor(w);
	drop_folder_watch(w);
	for (size_t i = 0; i < TAM_HIDE_MAX_SESSIONS; i++) {
		if (w->leaders[i].id[0] != '\0')
			forget_leader(&w->leaders[i]);
	}
	if (w->mounts_fd >= 0)
		close(w->mounts_fd);
	if (w->fd >= 0)
		close(w->fd);
	w->fd = w->mounts_fd = -1;
	w->active = false;
}

#else

int session_watcher_init(struct session_watcher *w) {
	if (!w)
		return -EINVAL;
	memset(w, 0, sizeof(*w));
	w->fd = w->folder_fd = w->mounts_fd = -1;
	return -ENOTSUP;
}

bool session_watcher_found(const struct session_watcher *w) {
	(void)w;
	return false;
}

int session_watcher_fd(const struct session_watcher *w) {
	(void)w;
	return -1;
}

int session_watcher_sync(struct session_watcher *w, struct seat_controller *c) {
	(void)w;
	(void)c;
	return -ENOTSUP;
}

void session_watcher_destroy(struct session_watcher *w) {
	if (!w)
		return;
	w->fd = -1;
	w->active = false;
}

#endif
