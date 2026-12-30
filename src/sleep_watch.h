/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TAM_HIDE_SLEEP_WATCH_H
#define TAM_HIDE_SLEEP_WATCH_H

#include <stdbool.h>
#include <stdint.h>

#ifdef TAM_HIDE_HAVE_SYSTEMD
typedef struct sd_bus sd_bus;
#endif

struct sleep_watch {
	bool active;
	int inhibitor_fd;
	bool preparing;
	bool need_inhibit;
	int64_t retry_at_ms;
#ifdef TAM_HIDE_HAVE_SYSTEMD
	sd_bus *bus;
#endif
};

/*
 * Watch org.freedesktop.login1 PrepareForSleep on the system bus and hold a
 * delay inhibitor so tam-hided can lock the active seat before suspend.
 * Returns -ENOTSUP when built with USE_SYSTEMD=0.
 */
int sleep_watch_init(struct sleep_watch *w, int64_t now_ms);

/*
 * Fill poll fd, events, and optional timeout_ms (-1 if none).
 * Returns true if *fd >= 0 should be polled.
 */
bool sleep_watch_get_poll(struct sleep_watch *w, int64_t now_ms, int *fd,
						  short *events, int *timeout_ms);

/*
 * Process bus activity and retries. Sets *prepare_for_sleep = true when a
 * PrepareForSleep(true) signal is active and holding the inhibitor; caller
 * must call sleep_watch_release_inhibitor() once locking finishes or times out.
 */
void sleep_watch_process(struct sleep_watch *w, int64_t now_ms,
						 bool *prepare_for_sleep);

/* Release the held sleep delay inhibitor so suspend can proceed. */
void sleep_watch_release_inhibitor(struct sleep_watch *w);

/* Release inhibitor and close bus connection. */
void sleep_watch_destroy(struct sleep_watch *w);

#endif
