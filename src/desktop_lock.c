/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "desktop_lock.h"

#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static bool has_suffix(const char *s, const char *suffix) {
	size_t slen = strlen(s);
	size_t xlen = strlen(suffix);
	return slen >= xlen && strcmp(s + slen - xlen, suffix) == 0;
}

static int send_lock_to_socket(const char *path, uid_t expected_uid) {
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	if (strlen(path) >= sizeof(addr.sun_path))
		return -ENAMETOOLONG;

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;

	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		int err = -errno;
		fprintf(stderr, "tam-hided: desktop lock connect %s: %s\n",
				path, strerror(-err));
		close(fd);
		return err;
	}

	struct ucred cred;
	socklen_t clen = sizeof(cred);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
		cred.uid != expected_uid) {
		fprintf(stderr, "tam-hided: desktop lock peercred mismatch on %s\n",
				path);
		close(fd);
		return -EPERM;
	}

	const char cmd[] = "lock\n";
	ssize_t n = send(fd, cmd, sizeof(cmd) - 1, MSG_NOSIGNAL);
	if (n != (ssize_t)(sizeof(cmd) - 1)) {
		int err = (n < 0) ? -errno : -EIO;
		close(fd);
		return err;
	}
	char resp[128];
	ssize_t rn = recv(fd, resp, sizeof(resp) - 1, 0);
	if (rn > 0) {
		resp[rn] = '\0';
		if (strncmp(resp, "OK", 2) != 0)
			fprintf(stderr, "tam-hided: desktop lock reply: %s", resp);
	}
	close(fd);
	return 0;
}

static int find_first_socket(uid_t uid, char out[256]) {
	char dir_path[128];
	int n = snprintf(dir_path, sizeof(dir_path), "/run/user/%u/tam-pane",
					 (unsigned)uid);
	if (n < 0 || (size_t)n >= sizeof(dir_path))
		return -ENAMETOOLONG;

	DIR *dir = opendir(dir_path);
	if (!dir)
		return -errno;

	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (!has_suffix(ent->d_name, ".sock"))
			continue;
		n = snprintf(out, 256, "%s/%s", dir_path, ent->d_name);
		if (n > 0 && (size_t)n < 256) {
			closedir(dir);
			return 0;
		}
	}
	closedir(dir);
	return -ENOENT;
}

int desktop_lock_request(uid_t uid) {
	char sock_path[256];
	int rc = find_first_socket(uid, sock_path);
	if (rc < 0)
		return rc;

	gid_t gid = (gid_t)uid;
	struct passwd pw;
	struct passwd *res = NULL;
	char buf[1024];
	if (getpwuid_r(uid, &pw, buf, sizeof(buf), &res) == 0 && res)
		gid = res->pw_gid;

	/*
	 * tam-pane requires peer euid == compositor uid. Double-fork so tam-hided
	 * drops privileges cleanly, never leaves a zombie, and never blocks on a
	 * stalled compositor.
	 */
	pid_t mid = fork();
	if (mid < 0)
		return -errno;
	if (mid == 0) {
		pid_t leaf = fork();
		if (leaf < 0)
			_exit(1);
		if (leaf > 0)
			_exit(0);

		if (setgroups(0, NULL) < 0 || setresgid(gid, gid, gid) < 0 ||
			setresuid(uid, uid, uid) < 0)
			_exit(1);
		(void)send_lock_to_socket(sock_path, uid);
		_exit(0);
	}

	int status = 0;
	while (waitpid(mid, &status, 0) < 0 && errno == EINTR)
		;
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -EIO;
}
