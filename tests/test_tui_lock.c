/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The text cover in a terminal of its own, with a stand-in password check. */
#include "tui_lock.h"

#include <assert.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static char seen[262144];
static size_t seen_len;

static enum auth_outcome verify(const char *password, size_t len, void *ctx) {
	(void)ctx;
	return len == 6 && memcmp(password, "secret", 6) == 0 ? AUTH_OK : AUTH_DENIED;
}

/* Read what the cover writes until text shows up in it. */
static bool wait_for(int fd, const char *text) {
	for (;;) {
		seen[seen_len] = '\0';
		if (strstr(seen, text))
			return true;
		struct pollfd p = {.fd = fd, .events = POLLIN};
		if (poll(&p, 1, 5000) <= 0 || seen_len + 1 >= sizeof(seen))
			return false;
		ssize_t n = read(fd, seen + seen_len, sizeof(seen) - 1 - seen_len);
		if (n <= 0)
			return false;
		seen_len += (size_t)n;
	}
}

static void forget(void) {
	seen_len = 0;
	seen[0] = '\0';
}

static void type(int fd, const char *text) {
	assert(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
}

static pid_t start(int *master, unsigned short rows, unsigned short cols) {
	struct winsize size = {.ws_row = rows, .ws_col = cols};
	forget();
	pid_t pid = forkpty(master, NULL, NULL, &size);
	assert(pid >= 0);
	if (pid == 0) {
		setenv("TERM", "xterm-256color", 1);
		_exit(tui_lock_run(0, 1, verify, NULL));
	}
	return pid;
}

/* Drain until it ends; its exit status, or -1 when a signal ended it. */
static int finish(int fd, pid_t pid) {
	char buf[4096];
	while (read(fd, buf, sizeof(buf)) > 0) {
	}
	int status = 0;
	assert(waitpid(pid, &status, 0) == pid);
	close(fd);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static bool running(pid_t pid) {
	return waitpid(pid, NULL, WNOHANG) == 0;
}

int main(void) {
	int fd;
	pid_t pid = start(&fd, 24, 80);
	assert(wait_for(fd, "\x1b[?1049h")); /* how tam-balm knows it is ready */
	assert(wait_for(fd, "Locked"));
	assert(wait_for(fd, "press Enter"));

	/* The keys that would end or stop another program do nothing. */
	type(fd, "\x03\x1c\x1a\x04\r");
	forget();
	type(fd, "wrong\r");
	assert(wait_for(fd, "Incorrect"));
	assert(!strstr(seen, "wrong"));
	assert(running(pid));

	/* A second try, with a slip corrected and a resize on the way. */
	struct winsize size = {.ws_row = 10, .ws_col = 40};
	type(fd, "junk\x15" "secrex\x7ft");
	assert(ioctl(fd, TIOCSWINSZ, &size) == 0);
	forget();
	type(fd, "\r");
	assert(finish(fd, pid) == 0);
	assert(!strstr(seen, "secre"));

	/* Killed, or its terminal gone, is not unlocked. */
	pid = start(&fd, 24, 80);
	assert(wait_for(fd, "press Enter"));
	assert(kill(pid, SIGTERM) == 0);
	assert(finish(fd, pid) != 0);

	/* Too small to draw in, it still takes the password. */
	pid = start(&fd, 2, 8);
	assert(wait_for(fd, "\x1b[?1049h"));
	type(fd, "secret\r");
	assert(finish(fd, pid) == 0);

	/* Not a terminal. */
	int pipes[2];
	assert(pipe(pipes) == 0);
	assert(tui_lock_run(pipes[0], pipes[1], verify, NULL) == 2);
	puts("test_tui_lock: ok");
	return 0;
}
