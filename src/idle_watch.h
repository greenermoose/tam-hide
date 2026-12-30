/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TAM_HIDE_IDLE_WATCH_H
#define TAM_HIDE_IDLE_WATCH_H

#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define TAM_HIDE_MAX_INPUT_DEVS 64

struct idle_watch {
	bool active;
	uint64_t timeout_ms;
	int64_t last_activity_ms;
	int64_t cooldown_until_ms;
	char input_dir[128];
	int inotify_fd;
	int dev_fds[TAM_HIDE_MAX_INPUT_DEVS];
	char dev_names[TAM_HIDE_MAX_INPUT_DEVS][32];
	size_t dev_count;
};

/*
 * Initialize an event-driven input idle watcher over input_dir (default
 * "/dev/input"). timeout_ms == 0 disables idle watching cleanly.
 */
int idle_watch_init(struct idle_watch *w, const char *input_dir,
					uint64_t timeout_ms, int64_t now_ms);

/* Reset idle timer (e.g. on login or unlock) and drain pending input bytes. */
void idle_watch_reset(struct idle_watch *w, int64_t now_ms);

/*
 * Append pollable fds to out (up to max_fds). During post-activity cooldown,
 * input device fds are omitted so high-rate pointer motion does not wake
 * tam-hided repeatedly.
 */
size_t idle_watch_collect_fds(const struct idle_watch *w, int64_t now_ms,
							  struct pollfd *out, size_t max_fds);

/* Handle poll revents for the slice returned by idle_watch_collect_fds(). */
void idle_watch_handle_events(struct idle_watch *w, const struct pollfd *pfds,
							  size_t count, int64_t now_ms);

/*
 * Compute milliseconds until next idle check or expiry. Sets *expired = true
 * if the idle timeout has elapsed without activity. Returns -1 if inactive.
 */
int idle_watch_next_timeout_ms(struct idle_watch *w, int64_t now_ms,
							   bool *expired);

/* True if the user has Stay Awake enabled (tam-toggle-idle). */
bool idle_watch_stay_awake(uid_t uid);

/* Close all input and inotify file descriptors. */
void idle_watch_destroy(struct idle_watch *w);

#endif
