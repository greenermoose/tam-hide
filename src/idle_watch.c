/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "idle_watch.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t cooldown_ms_for(uint64_t timeout_ms) {
	uint64_t cd = timeout_ms / 4;
	if (cd > 10000)
		cd = 10000;
	if (cd < 200)
		cd = 0;
	return cd;
}

static bool has_device(const struct idle_watch *w, const char *name) {
	for (size_t i = 0; i < w->dev_count; i++) {
		if (strcmp(w->dev_names[i], name) == 0)
			return true;
	}
	return false;
}

static void remove_device_at(struct idle_watch *w, size_t idx) {
	if (idx >= w->dev_count)
		return;
	if (w->dev_fds[idx] >= 0)
		close(w->dev_fds[idx]);
	size_t last = w->dev_count - 1;
	if (idx != last) {
		w->dev_fds[idx] = w->dev_fds[last];
		memcpy(w->dev_names[idx], w->dev_names[last], sizeof(w->dev_names[idx]));
	}
	w->dev_fds[last] = -1;
	w->dev_names[last][0] = '\0';
	w->dev_count--;
}

static void try_add_device(struct idle_watch *w, const char *name) {
	if (!name || strncmp(name, "event", 5) != 0)
		return;
	if (strlen(name) >= sizeof(w->dev_names[0]))
		return;
	if (w->dev_count >= TAM_HIDE_MAX_INPUT_DEVS || has_device(w, name))
		return;

	char path[256];
	int n = snprintf(path, sizeof(path), "%s/%s", w->input_dir, name);
	if (n < 0 || (size_t)n >= sizeof(path))
		return;

	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return;

	size_t idx = w->dev_count++;
	w->dev_fds[idx] = fd;
	snprintf(w->dev_names[idx], sizeof(w->dev_names[idx]), "%s", name);
}

static void scan_input_dir(struct idle_watch *w) {
	DIR *dir = opendir(w->input_dir);
	if (!dir)
		return;
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL)
		try_add_device(w, ent->d_name);
	closedir(dir);
}

/* Drain pending bytes from fd; returns 1 if any byte read, -1 if dead, 0 if empty. */
static int drain_fd(int fd) {
	char buf[512];
	bool saw_data = false;
	for (int iter = 0; iter < 16; iter++) {
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n > 0) {
			saw_data = true;
			continue;
		}
		if (n == 0)
			return saw_data ? 1 : -1;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			break;
		if (errno == EINTR)
			continue;
		return saw_data ? 1 : -1;
	}
	return saw_data ? 1 : 0;
}

static bool drain_all_devices(struct idle_watch *w) {
	bool saw_any = false;
	size_t i = 0;
	while (i < w->dev_count) {
		int rc = drain_fd(w->dev_fds[i]);
		if (rc > 0) {
			saw_any = true;
			i++;
		} else if (rc < 0) {
			remove_device_at(w, i);
		} else {
			i++;
		}
	}
	return saw_any;
}

int idle_watch_init(struct idle_watch *w, const char *input_dir,
					uint64_t timeout_ms, int64_t now_ms) {
	if (!w)
		return -EINVAL;
	memset(w, 0, sizeof(*w));
	w->inotify_fd = -1;
	for (size_t i = 0; i < TAM_HIDE_MAX_INPUT_DEVS; i++)
		w->dev_fds[i] = -1;

	if (timeout_ms == 0)
		return 0;

	const char *dir = (input_dir && input_dir[0] != '\0') ? input_dir : "/dev/input";
	if (strlen(dir) >= sizeof(w->input_dir))
		return -ENAMETOOLONG;
	snprintf(w->input_dir, sizeof(w->input_dir), "%s", dir);

	w->timeout_ms = timeout_ms;
	w->last_activity_ms = now_ms;
	w->cooldown_until_ms = 0;

	w->inotify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (w->inotify_fd >= 0) {
		(void)inotify_add_watch(w->inotify_fd, w->input_dir,
								IN_CREATE | IN_ATTRIB | IN_MOVED_TO);
	}

	scan_input_dir(w);
	w->active = true;
	return 0;
}

void idle_watch_reset(struct idle_watch *w, int64_t now_ms) {
	if (!w || !w->active)
		return;
	(void)drain_all_devices(w);
	w->last_activity_ms = now_ms;
	w->cooldown_until_ms = 0;
}

size_t idle_watch_collect_fds(const struct idle_watch *w, int64_t now_ms,
							  struct pollfd *out, size_t max_fds) {
	if (!w || !w->active || !out || max_fds == 0)
		return 0;

	size_t n = 0;
	if (w->inotify_fd >= 0 && n < max_fds) {
		out[n].fd = w->inotify_fd;
		out[n].events = POLLIN;
		out[n].revents = 0;
		n++;
	}

	if (now_ms >= w->cooldown_until_ms) {
		for (size_t i = 0; i < w->dev_count && n < max_fds; i++) {
			if (w->dev_fds[i] < 0)
				continue;
			out[n].fd = w->dev_fds[i];
			out[n].events = POLLIN;
			out[n].revents = 0;
			n++;
		}
	}
	return n;
}

static void record_activity(struct idle_watch *w, int64_t now_ms) {
	w->last_activity_ms = now_ms;
	uint64_t cd = cooldown_ms_for(w->timeout_ms);
	w->cooldown_until_ms = cd > 0 ? (now_ms + (int64_t)cd) : 0;
}

void idle_watch_handle_events(struct idle_watch *w, const struct pollfd *pfds,
							  size_t count, int64_t now_ms) {
	if (!w || !w->active || !pfds || count == 0)
		return;

	bool saw_activity = false;
	bool rescan = false;

	for (size_t p = 0; p < count; p++) {
		if (pfds[p].revents == 0)
			continue;
		if (pfds[p].fd == w->inotify_fd) {
			if (pfds[p].revents & (POLLHUP | POLLERR | POLLNVAL)) {
				close(w->inotify_fd);
				w->inotify_fd = -1;
			} else if (pfds[p].revents & POLLIN) {
				char buf[512];
				while (read(w->inotify_fd, buf, sizeof(buf)) > 0)
					;
				rescan = true;
			}
			continue;
		}

		for (size_t i = 0; i < w->dev_count; i++) {
			if (w->dev_fds[i] != pfds[p].fd)
				continue;
			if (pfds[p].revents & (POLLHUP | POLLERR | POLLNVAL)) {
				remove_device_at(w, i);
			} else if (pfds[p].revents & POLLIN) {
				int rc = drain_fd(w->dev_fds[i]);
				if (rc > 0)
					saw_activity = true;
				else if (rc < 0)
					remove_device_at(w, i);
			}
			break;
		}
	}

	if (rescan)
		scan_input_dir(w);
	if (saw_activity)
		record_activity(w, now_ms);
}

int idle_watch_next_timeout_ms(struct idle_watch *w, int64_t now_ms,
							   bool *expired) {
	if (expired)
		*expired = false;
	if (!w || !w->active)
		return -1;

	if (w->cooldown_until_ms > 0 && now_ms >= w->cooldown_until_ms) {
		w->cooldown_until_ms = 0;
		if (drain_all_devices(w))
			record_activity(w, now_ms);
	}

	int64_t deadline = w->last_activity_ms + (int64_t)w->timeout_ms;
	if (now_ms >= deadline) {
		/* Final check in case events arrived during a short cooldown. */
		if (drain_all_devices(w)) {
			record_activity(w, now_ms);
			deadline = w->last_activity_ms + (int64_t)w->timeout_ms;
		} else {
			if (expired)
				*expired = true;
			return 0;
		}
	}

	int64_t rem = deadline - now_ms;
	if (w->cooldown_until_ms > now_ms) {
		int64_t cd_rem = w->cooldown_until_ms - now_ms;
		if (cd_rem < rem)
			rem = cd_rem;
	}
	if (rem < 1)
		rem = 1;
	if (rem > INT_MAX)
		rem = INT_MAX;
	return (int)rem;
}

bool idle_watch_stay_awake(uid_t uid) {
	struct passwd pw;
	struct passwd *res = NULL;
	char buf[1024];
	if (getpwuid_r(uid, &pw, buf, sizeof(buf), &res) != 0 || !res ||
		!res->pw_dir || res->pw_dir[0] != '/')
		return false;

	char path[PATH_MAX];
	int n = snprintf(path, sizeof(path), "%s/.local/state/tamlinux/stay-awake",
					 res->pw_dir);
	if (n < 0 || (size_t)n >= sizeof(path))
		return false;

	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

void idle_watch_destroy(struct idle_watch *w) {
	if (!w)
		return;
	if (w->inotify_fd >= 0) {
		close(w->inotify_fd);
		w->inotify_fd = -1;
	}
	for (size_t i = 0; i < w->dev_count; i++) {
		if (w->dev_fds[i] >= 0)
			close(w->dev_fds[i]);
		w->dev_fds[i] = -1;
	}
	w->dev_count = 0;
	w->active = false;
}
