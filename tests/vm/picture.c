/* SPDX-License-Identifier: GPL-3.0-or-later */
/* picture SOCKET FILE: save what a QEMU machine shows, asked for over its VNC
 * socket, as a PPM file. QEMU's own screendump cannot see a display that a
 * graphics card draws. */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static int fd;

static void get(void *buf, size_t len) {
	for (char *at = buf; len > 0;) {
		ssize_t n = read(fd, at, len);
		if (n <= 0) {
			fprintf(stderr, "picture: no answer\n");
			exit(1);
		}
		at += n;
		len -= (size_t)n;
	}
}

static void put(const void *buf, size_t len) {
	if (write(fd, buf, len) != (ssize_t)len) {
		perror("picture: write");
		exit(1);
	}
}

static unsigned get16(void) {
	uint16_t v;
	get(&v, 2);
	return ntohs(v);
}

static uint32_t get32(void) {
	uint32_t v;
	get(&v, 4);
	return ntohl(v);
}

int main(int argc, char **argv) {
	struct sockaddr_un to = { .sun_family = AF_UNIX };
	struct timeval limit = { .tv_sec = 5 };
	if (argc != 3 || strlen(argv[1]) >= sizeof(to.sun_path))
		return 2;
	strcpy(to.sun_path, argv[1]);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&to, sizeof(to)) != 0) {
		perror("picture: connect");
		return 1;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));

	char text[256];
	get(text, 12);
	put("RFB 003.008\n", 12);
	unsigned char kinds;
	get(&kinds, 1);
	get(text, kinds);
	put("\1", 1); /* no password: the socket is a private file */
	if (get32() != 0)
		return 1;
	put("\1", 1);
	unsigned width = get16(), height = get16();
	get(text, 16);
	uint32_t name = get32();
	if (name >= sizeof(text) || width == 0 || height == 0)
		return 1;
	get(text, name);

	/* 32 bits a pixel, little endian, blue first; raw, and told of changes
	 * of size. */
	static const unsigned char format[20] = { 0, 0, 0, 0, 32, 24, 0, 1, 0, 255,
		0, 255, 0, 255, 16, 8, 0 };
	static const unsigned char encodings[12] = { 2, 0, 0, 2, 0, 0, 0, 0,
		0xff, 0xff, 0xff, 0x21 };
	put(format, sizeof(format));
	put(encodings, sizeof(encodings));

	unsigned char *pixels = calloc((size_t)width * height, 4);
	size_t have = 0;
	while (pixels && have < (size_t)width * height) {
		/* The whole display, whether it changed or not. */
		unsigned char ask[10] = { 3, 0, 0, 0, 0, 0, width >> 8, width & 255,
			height >> 8, height & 255 };
		put(ask, sizeof(ask));
		unsigned char head[2];
		get(head, 1);
		if (head[0] != 0) {
			fprintf(stderr, "picture: message %d\n", head[0]);
			return 1;
		}
		get(head, 1);
		for (unsigned left = get16(); left > 0; left--) {
			unsigned x = get16(), y = get16(), w = get16(), h = get16();
			if ((int32_t)get32() == -223) {
				width = w;
				height = h;
				free(pixels);
				pixels = calloc((size_t)width * height, 4);
				if (!pixels)
					return 1;
				have = 0;
				continue;
			}
			if (x + w > width || y + h > height)
				return 1;
			for (unsigned row = 0; row < h; row++)
				get(pixels + ((size_t)(y + row) * width + x) * 4,
					(size_t)w * 4);
			have += (size_t)w * h;
		}
	}

	FILE *out = fopen(argv[2], "wb");
	if (!out || !pixels) {
		perror(argv[2]);
		return 1;
	}
	fprintf(out, "P6\n%u %u\n255\n", width, height);
	for (size_t i = 0; i < (size_t)width * height; i++) {
		unsigned char rgb[3] = { pixels[i * 4 + 2], pixels[i * 4 + 1],
			pixels[i * 4] };
		fwrite(rgb, 3, 1, out);
	}
	return fclose(out) == 0 ? 0 : 1;
}
