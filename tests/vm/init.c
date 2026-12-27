/* SPDX-License-Identifier: GPL-3.0-or-later */
/* First program in the test machine: load the modules its disk needs, mount
 * the disk and hand over to the system's own init. Linked statically. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void) {
	char name[256];
	FILE *list = fopen("/modules/order", "r");
	while (list && fgets(name, sizeof(name), list)) {
		name[strcspn(name, "\n")] = '\0';
		int fd = open(name, O_RDONLY | O_CLOEXEC);
		if (fd < 0 || syscall(SYS_finit_module, fd, "", 0) != 0)
			perror(name);
		if (fd >= 0)
			close(fd);
	}
	if (mount("dev", "/dev", "devtmpfs", 0, NULL) != 0)
		perror("mount /dev");
	/* The disks appear a moment after their driver loads. */
	for (int i = 0; i < 500 && (access("/dev/vda", F_OK) != 0 ||
			access("/dev/vdb", F_OK) != 0); i++)
		usleep(10000);
	if (mount("/dev/vda", "/new", "ext4", 0, NULL) != 0) {
		perror("mount /dev/vda");
		return 1;
	}
	if (mount("/dev", "/new/dev", NULL, MS_MOVE, NULL) != 0)
		perror("move /dev");
	if (chdir("/new") != 0 || mount(".", "/", NULL, MS_MOVE, NULL) != 0 ||
		chroot(".") != 0 || chdir("/") != 0) {
		perror("change root");
		return 1;
	}
	/* The second disk is a tar file of what the test adds; its setup starts
	 * the system's init. */
	execl("/bin/sh", "sh", "-c",
		  "export PATH=/usr/bin:/bin:/usr/sbin:/sbin; "
		  "tar -xf /dev/vdb -C / && exec sh /srv/setup",
		  (char *)NULL);
	perror("/bin/sh");
	return 1;
}
