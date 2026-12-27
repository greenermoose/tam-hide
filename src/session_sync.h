/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TAM_HIDE_SESSION_SYNC_H
#define TAM_HIDE_SESSION_SYNC_H

#include "controller.h"

#include <stdbool.h>
#include <sys/types.h>

/* The first process of a login. It outlives its session file by a moment. */
struct session_leader {
	char id[TAM_HIDE_SESSION_ID_MAX]; /* "" if unused */
	int fd;                           /* pidfd, in the epoll set */
};

struct session_watcher {
	void *monitor; /* sd_login_monitor, or NULL until a login manager runs */
	int fd;        /* epoll set of everything below and the monitor */
	int folder_fd;
	int mounts_fd;
	dev_t folder_dev; /* the folder that the monitor watches */
	ino_t folder_ino;
	struct session_leader leaders[TAM_HIDE_MAX_SESSIONS];
	bool active;
};

/*
 * Initialize live seat0 session watcher (sd-login monitor of systemd-logind or
 * elogind when compiled with TAM_HIDE_HAVE_SYSTEMD=1). Returns 0 on success,
 * also when no login manager runs yet: the watcher then finds it when it
 * starts. Returns -ENOTSUP when built without libsystemd or libelogind, or
 * negative errno on failure.
 */
int session_watcher_init(struct session_watcher *w);

/*
 * session_watcher_sync() also opens the seat (controller_open_seat) when nobody
 * is logged in. For that, the login manager must list no login and the first
 * process of every login seen before must have ended, so that hidden or lost
 * session files never open it.
 */

/* Whether a login manager has been found. */
bool session_watcher_found(const struct session_watcher *w);

/* File descriptor suitable for poll(POLLIN), or -1 if inactive. */
int session_watcher_fd(const struct session_watcher *w);

/* Flush pending monitor events and reconcile seat0 sessions into controller. */
int session_watcher_sync(struct session_watcher *w, struct seat_controller *c);

/* Release monitor resources. */
void session_watcher_destroy(struct session_watcher *w);

#endif
