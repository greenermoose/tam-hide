/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "idle_watch.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_disabled(void) {
	struct idle_watch w;
	assert(idle_watch_init(&w, "/nonexistent", 0, 1000) == 0);
	assert(!w.active);
	bool expired = true;
	assert(idle_watch_next_timeout_ms(&w, 99999, &expired) == -1);
	assert(!expired);
	struct pollfd pfd;
	assert(idle_watch_collect_fds(&w, 99999, &pfd, 1) == 0);
	idle_watch_destroy(&w);
}

static void test_activity_cooldown_and_expiry(void) {
	char dir[] = "/tmp/tam-hide-idle-test.XXXXXX";
	assert(mkdtemp(dir) != NULL);

	char fifo_path[256];
	snprintf(fifo_path, sizeof(fifo_path), "%s/event0", dir);
	assert(mkfifo(fifo_path, 0600) == 0);

	/* Keep a writer open so the reader doesn't see EOF. */
	int wfd = open(fifo_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	assert(wfd >= 0);

	struct idle_watch w;
	assert(idle_watch_init(&w, dir, 4000, 1000) == 0);
	assert(w.active);
	assert(w.dev_count == 1);

	/* Before timeout: not expired, exact remaining ms returned. */
	bool expired = false;
	assert(idle_watch_next_timeout_ms(&w, 2500, &expired) == 2500);
	assert(!expired);

	/* Simulate input activity at t=2500. */
	const char ev[] = "12345678";
	assert(write(wfd, ev, sizeof(ev)) == (ssize_t)sizeof(ev));

	struct pollfd pfds[4];
	size_t n = idle_watch_collect_fds(&w, 2500, pfds, 4);
	assert(n == 2); /* inotify + event0 */
	assert(poll(pfds, (nfds_t)n, 100) > 0);
	idle_watch_handle_events(&w, pfds, n, 2500);

	/* During cooldown (4000/4 = 1000ms -> until 3500), event0 is NOT polled. */
	size_t n_cd = idle_watch_collect_fds(&w, 2600, pfds, 4);
	assert(n_cd == 1); /* only inotify */

	/* Activity during cooldown is picked up when cooldown ends at t=3500. */
	assert(write(wfd, ev, sizeof(ev)) == (ssize_t)sizeof(ev));
	int rem = idle_watch_next_timeout_ms(&w, 3500, &expired);
	assert(!expired);
	assert(rem == 1000); /* new cooldown until 4500 */

	/* No more activity: cooldown ends at 4500, expires at 3500 + 4000 = 7500. */
	rem = idle_watch_next_timeout_ms(&w, 4500, &expired);
	assert(!expired);
	assert(rem == 3000);

	rem = idle_watch_next_timeout_ms(&w, 7500, &expired);
	assert(expired);
	assert(rem == 0);

	/* Reset clears expiry. */
	idle_watch_reset(&w, 7500);
	rem = idle_watch_next_timeout_ms(&w, 7600, &expired);
	assert(!expired);
	assert(rem == 3900);

	/* Hotplug: create event1 and verify inotify picks it up. */
	char fifo2[256];
	snprintf(fifo2, sizeof(fifo2), "%s/event1", dir);
	assert(mkfifo(fifo2, 0600) == 0);
	int wfd2 = open(fifo2, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	assert(wfd2 >= 0);

	n = idle_watch_collect_fds(&w, 7600, pfds, 4);
	assert(poll(pfds, (nfds_t)n, 100) > 0);
	idle_watch_handle_events(&w, pfds, n, 7600);
	assert(w.dev_count == 2);

	idle_watch_destroy(&w);
	close(wfd);
	close(wfd2);
	unlink(fifo_path);
	unlink(fifo2);
	rmdir(dir);
}

int main(void) {
	test_disabled();
	test_activity_cooldown_and_expiry();
	printf("PASS: test_idle_watch\n");
	return 0;
}
