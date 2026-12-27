/* SPDX-License-Identifier: GPL-3.0-or-later */
/* as UID COMMAND...: run a command as a user without opening a login session,
 * which su would. For the test machine only; linked statically. */
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
	if (argc < 3)
		return 2;
	uid_t uid = (uid_t)strtoul(argv[1], NULL, 10);
	if (uid == 0 || setgroups(0, NULL) != 0 || setgid(uid) != 0 ||
		setuid(uid) != 0) {
		perror("as");
		return 2;
	}
	execvp(argv[2], argv + 2);
	perror(argv[2]);
	return 127;
}
