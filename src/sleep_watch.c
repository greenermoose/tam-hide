/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sleep_watch.h"

#include <errno.h>
#include <string.h>

#ifdef TAM_HIDE_HAVE_SYSTEMD
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#define LOGIN_SVC "org.freedesktop.login1"
#define LOGIN_PATH "/org/freedesktop/login1"
#define LOGIN_MGR LOGIN_SVC ".Manager"
#define RETRY_INTERVAL_MS 2000

static int acquire_inhibitor(sd_bus *bus) {
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	int fd = -1;
	int r = sd_bus_call_method(bus, LOGIN_SVC, LOGIN_PATH, LOGIN_MGR, "Inhibit",
							   &error, &reply, "ssss", "sleep", "tam-hided",
							   "Lock the seat before sleep", "delay");
	if (r >= 0)
		r = sd_bus_message_read(reply, "h", &fd);
	if (r > 0) {
		int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
		r = (copy < 0) ? -errno : copy;
	} else if (r == 0) {
		r = -EBADMSG;
	}
	if (sd_bus_error_has_name(&error, LOGIN_SVC ".OperationInProgress"))
		r = -EINPROGRESS;
	sd_bus_error_free(&error);
	sd_bus_message_unref(reply);
	return r;
}

static int on_prepare_for_sleep(sd_bus_message *msg, void *userdata,
								sd_bus_error *error) {
	(void)error;
	struct sleep_watch *w = userdata;
	int sleeping = 0;
	int r = sd_bus_message_read(msg, "b", &sleeping);
	if (r <= 0)
		return r < 0 ? r : -EBADMSG;
	if (sleeping) {
		w->preparing = true;
	} else {
		w->preparing = false;
		w->need_inhibit = true;
	}
	return 0;
}

static void drop_bus(struct sleep_watch *w) {
	if (w->inhibitor_fd >= 0) {
		close(w->inhibitor_fd);
		w->inhibitor_fd = -1;
	}
	if (w->bus) {
		sd_bus_unref(w->bus);
		w->bus = NULL;
	}
	w->preparing = false;
	w->need_inhibit = true;
}

static bool try_connect(struct sleep_watch *w, int64_t now_ms) {
	sd_bus *bus = NULL;
	int r = sd_bus_open_system(&bus);
	if (r < 0) {
		w->retry_at_ms = now_ms + RETRY_INTERVAL_MS;
		return false;
	}
	r = sd_bus_match_signal(bus, NULL, LOGIN_SVC, LOGIN_PATH, LOGIN_MGR,
							"PrepareForSleep", on_prepare_for_sleep, w);
	if (r < 0) {
		sd_bus_unref(bus);
		w->retry_at_ms = now_ms + RETRY_INTERVAL_MS;
		return false;
	}
	w->bus = bus;
	w->need_inhibit = true;
	w->retry_at_ms = 0;
	return true;
}

int sleep_watch_init(struct sleep_watch *w, int64_t now_ms) {
	if (!w)
		return -EINVAL;
	memset(w, 0, sizeof(*w));
	w->inhibitor_fd = -1;
	w->need_inhibit = true;
	w->active = true;

	if (try_connect(w, now_ms)) {
		int fd = acquire_inhibitor(w->bus);
		if (fd >= 0) {
			w->inhibitor_fd = fd;
			w->need_inhibit = false;
			w->retry_at_ms = 0;
		} else if (fd != -EINPROGRESS) {
			/* Login manager may not be on D-Bus yet; retry cleanly. */
			w->retry_at_ms = now_ms + RETRY_INTERVAL_MS;
		}
		while (sd_bus_process(w->bus, NULL) > 0)
			;
	}
	return 0;
}

bool sleep_watch_get_poll(struct sleep_watch *w, int64_t now_ms, int *fd,
						  short *events, int *timeout_ms) {
	if (fd)
		*fd = -1;
	if (events)
		*events = 0;
	if (timeout_ms)
		*timeout_ms = -1;
	if (!w || !w->active)
		return false;

	if (w->retry_at_ms > 0 && timeout_ms) {
		int64_t rem = w->retry_at_ms - now_ms;
		*timeout_ms = (rem < 1) ? 1 : (rem > INT_MAX ? INT_MAX : (int)rem);
	}

	if (!w->bus)
		return false;

	int bfd = sd_bus_get_fd(w->bus);
	int bev = sd_bus_get_events(w->bus);
	if (bfd < 0 || bev < 0)
		return false;

	uint64_t usec = UINT64_MAX;
	if (timeout_ms && sd_bus_get_timeout(w->bus, &usec) >= 0 &&
		usec != UINT64_MAX) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		uint64_t now_us = (uint64_t)ts.tv_sec * 1000000ULL +
						  (uint64_t)ts.tv_nsec / 1000ULL;
		int ms = (usec <= now_us) ? 0 : (int)((usec - now_us + 999) / 1000);
		if (*timeout_ms < 0 || ms < *timeout_ms)
			*timeout_ms = ms;
	}

	if (fd)
		*fd = bfd;
	if (events)
		*events = (short)bev;
	return true;
}

void sleep_watch_process(struct sleep_watch *w, int64_t now_ms,
						 bool *prepare_for_sleep) {
	if (prepare_for_sleep)
		*prepare_for_sleep = false;
	if (!w || !w->active)
		return;

	if (!w->bus) {
		if (w->retry_at_ms > 0 && now_ms < w->retry_at_ms)
			return;
		if (!try_connect(w, now_ms))
			return;
	}

	for (;;) {
		int r = sd_bus_process(w->bus, NULL);
		if (r < 0) {
			drop_bus(w);
			w->retry_at_ms = now_ms + RETRY_INTERVAL_MS;
			return;
		}
		if (r == 0)
			break;
	}

	if (w->preparing) {
		if (prepare_for_sleep)
			*prepare_for_sleep = true;
		if (w->inhibitor_fd < 0)
			w->preparing = false;
		return;
	}

	if (w->need_inhibit && w->inhibitor_fd < 0 &&
		(w->retry_at_ms == 0 || now_ms >= w->retry_at_ms)) {
		w->need_inhibit = false;
		w->retry_at_ms = 0;
		int fd = acquire_inhibitor(w->bus);
		if (fd >= 0) {
			w->inhibitor_fd = fd;
			w->retry_at_ms = 0;
		} else if (fd == -EINPROGRESS) {
			/* elogind may still be finishing wake; retry shortly too. */
			w->need_inhibit = true;
			w->retry_at_ms = now_ms + 500;
		} else {
			w->need_inhibit = true;
			w->retry_at_ms = now_ms + RETRY_INTERVAL_MS;
		}
		while (sd_bus_process(w->bus, NULL) > 0)
			;
	}
}

void sleep_watch_release_inhibitor(struct sleep_watch *w) {
	if (!w)
		return;
	if (w->inhibitor_fd >= 0) {
		close(w->inhibitor_fd);
		w->inhibitor_fd = -1;
	}
	w->preparing = false;
}

void sleep_watch_destroy(struct sleep_watch *w) {
	if (!w)
		return;
	drop_bus(w);
	w->active = false;
}

#else

int sleep_watch_init(struct sleep_watch *w, int64_t now_ms) {
	(void)now_ms;
	if (!w)
		return -EINVAL;
	memset(w, 0, sizeof(*w));
	w->inhibitor_fd = -1;
	return -ENOTSUP;
}

bool sleep_watch_get_poll(struct sleep_watch *w, int64_t now_ms, int *fd,
						  short *events, int *timeout_ms) {
	(void)w;
	(void)now_ms;
	if (fd)
		*fd = -1;
	if (events)
		*events = 0;
	if (timeout_ms)
		*timeout_ms = -1;
	return false;
}

void sleep_watch_process(struct sleep_watch *w, int64_t now_ms,
						 bool *prepare_for_sleep) {
	(void)w;
	(void)now_ms;
	if (prepare_for_sleep)
		*prepare_for_sleep = false;
}

void sleep_watch_release_inhibitor(struct sleep_watch *w) {
	(void)w;
}

void sleep_watch_destroy(struct sleep_watch *w) {
	if (!w)
		return;
	w->inhibitor_fd = -1;
	w->active = false;
}

#endif
