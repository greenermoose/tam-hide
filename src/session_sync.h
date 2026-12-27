/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TAM_HIDE_SESSION_SYNC_H
#define TAM_HIDE_SESSION_SYNC_H

#include "controller.h"

#include <stdbool.h>

struct session_watcher {
	void *monitor; /* sd_login_monitor, or NULL until a login manager runs */
	int fd;        /* epoll set of everything below and the monitor */
	int folder_fd;
	int mounts_fd;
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

/* Whether a login manager has been found. */
bool session_watcher_found(const struct session_watcher *w);

/* File descriptor suitable for poll(POLLIN), or -1 if inactive. */
int session_watcher_fd(const struct session_watcher *w);

/* Flush pending monitor events and reconcile seat0 sessions into controller. */
int session_watcher_sync(struct session_watcher *w, struct seat_controller *c);

/* Release monitor resources. */
void session_watcher_destroy(struct session_watcher *w);

#endif
