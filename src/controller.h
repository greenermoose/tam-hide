/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TAM_HIDE_CONTROLLER_H
#define TAM_HIDE_CONTROLLER_H

#include "passcode_store.h"
#include "vt.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define TAM_HIDE_MAX_SESSIONS 16
#define TAM_HIDE_MAX_PICK_CANDIDATES 16
#define TAM_HIDE_SESSION_ID_MAX 64
#define TAM_HIDE_PICK_TOKEN_HEX_LEN 32

enum seat_state {
	SEAT_STATE_LOCKED = 0,
	SEAT_STATE_ACTIVE_USER = 1,
	SEAT_STATE_OPEN = 2, /* nobody is logged in; VTs switch freely */
};

enum session_kind {
	SESSION_KIND_CONSOLE = 0,
	SESSION_KIND_GRAPHICAL = 1,
};

struct seat_session {
	bool active;
	char id[TAM_HIDE_SESSION_ID_MAX]; /* login manager's; "" if registered by hand */
	int vt_nr;
	uid_t uid;
	char username[TAM_HIDE_USER_MAX];
	enum session_kind kind;
	bool lock_confirmed;
	bool has_locker; /* a text login whose desktop's tam-hide confirmed a lock */
};

struct session_snapshot_entry {
	char id[TAM_HIDE_SESSION_ID_MAX];
	int vt_nr;
	uid_t uid;
	char username[TAM_HIDE_USER_MAX];
	enum session_kind kind;
};

struct seat_pick_candidate {
	int index;
	uid_t uid;
	int vt_nr;
	char username[TAM_HIDE_USER_MAX];
	enum session_kind kind;
};

struct pending_pick {
	bool active;
	uid_t owner_uid;
	int64_t expires_ms;
	char token[TAM_HIDE_PICK_TOKEN_HEX_LEN + 1];
	struct seat_pick_candidate items[TAM_HIDE_MAX_PICK_CANDIDATES];
	size_t count;
};

struct seat_controller {
	struct vt_ops vt;
	int lock_vt;
	int active_vt;
	enum seat_state state;
	bool vt_locked;
	bool starting; /* logins found now were there before the controller */
	int login_vt;  /* where to show a login prompt when the seat opens */
	uid_t allowed_uid;
	int listen_fd;
	char socket_path[108];

	/* Optional privilege-separated auth socket for tam-hide locker instances. */
	int auth_fd;
	char auth_socket_path[108];

	/* Registered sessions & compositor lock-confirmation tracking. */
	struct seat_session sessions[TAM_HIDE_MAX_SESSIONS];

	/* Privileged Argon2id passcode store and server-side backoff state. */
	struct passcode_store store;
	char store_path[256];
	unsigned int auth_fail_count;
	int64_t auth_lockout_until_ms;
	struct pending_pick pending_pick;
};

/*
 * Initialize controller, immediately engage VT_LOCKSWITCH, atomically
 * switch to lock_vt (recovering from any prior crash/user VT), render the
 * non-disclosing banner, and bind the root-only Unix domain control socket.
 */
int controller_init(struct seat_controller *c,
					const struct vt_ops *vt,
					int lock_vt,
					const char *socket_path,
					uid_t allowed_uid);

/*
 * The same, but touch no VT: the seat stays as it is until
 * controller_reconcile_sessions() finds a login. Clear c->starting once the
 * logins that are already there have been looked for.
 */
int controller_init_open(struct seat_controller *c,
						 const struct vt_ops *vt,
						 int lock_vt,
						 const char *socket_path,
						 uid_t allowed_uid);

/*
 * Nobody is logged in: show a login prompt and let VTs switch, so that someone
 * can. The caller must be sure that every login has ended.
 */
int controller_open_seat(struct seat_controller *c);

/*
 * Bind the optional privilege-separated auth socket (CONFIRM_LOCK, AUTH,
 * SELECT, CANCEL only, gated by SO_PEERCRED). Pass gid == (gid_t)-1 to keep
 * default group.
 */
int controller_enable_auth_socket(struct seat_controller *c,
								  const char *auth_socket_path,
								  mode_t mode,
								  gid_t gid);

/* Load Argon2id passcode store from path into controller. */
int controller_load_store(struct seat_controller *c, const char *store_path);

/* Atomically reload passcodes.db from the previously configured store_path. */
int controller_reload_store(struct seat_controller *c);

/*
 * Reconcile active seat0 sessions against an authoritative snapshot (e.g.
 * systemd-logind). Preserves lock_confirmed for unchanged (id, vt, uid, kind)
 * entries and fails closed back to lock_vt if the active user session ends,
 * also when another login has already taken its place. A session whose
 * tam-hide has confirmed a lock stays graphical, whatever the snapshot says: a
 * desktop started from a text login is still a "tty" to the login manager. It
 * is a console again once that desktop has ended and its VT shows text.
 * An open seat becomes the user's when the login is on the VT that shows, and
 * locks when it is not, or when the controller has only just started.
 */
int controller_reconcile_sessions(struct seat_controller *c,
								  const struct session_snapshot_entry *entries,
								  size_t count);

/* Handle one pending connection on listen_fd (root-only control socket). */
int controller_handle_one(struct seat_controller *c);

/* Handle one pending connection on auth_fd (privilege-separated auth socket). */
int controller_handle_auth_one(struct seat_controller *c);

/* Process a single admin command line directly (control.sock semantics). */
int controller_dispatch(struct seat_controller *c,
						const char *line,
						char *resp,
						size_t resp_size);

/* Process a single auth-socket command line for peer_uid. */
int controller_dispatch_auth(struct seat_controller *c,
							 uid_t peer_uid,
							 const char *line,
							 char *resp,
							 size_t resp_size);

/* Close sockets, wipe secrets, and optionally release VT_LOCKSWITCH. */
void controller_cleanup(struct seat_controller *c, bool release_vt_lock);

/* Return the active session on c->active_vt when SEAT_STATE_ACTIVE_USER, else NULL. */
const struct seat_session *controller_active_session(const struct seat_controller *c);

/*
 * True if the active session is graphical (including a desktop started from a
 * text login whose VT is currently in KD_GRAPHICS) and has not yet confirmed a
 * compositor lock. Sets *out_uid and *out_vt when non-NULL.
 */
bool controller_active_needs_desktop_lock(const struct seat_controller *c,
										  uid_t *out_uid, int *out_vt);

/* True if the active session is a graphical desktop whose locker has confirmed. */
bool controller_active_is_locked_desktop(const struct seat_controller *c);

/*
 * Lock the seat to lock_vt now. Always refuses when SEAT_STATE_OPEN (-ENOENT).
 * When force is false, refuses an unconfirmed graphical session (-EAGAIN).
 */
int controller_lock_seat_now(struct seat_controller *c, const char *reason,
							 bool force);

const char *seat_state_name(enum seat_state st);
const char *session_kind_name(enum session_kind kind);

#endif
