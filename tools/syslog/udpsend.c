// SPDX-License-Identifier: GPL-3.0-only
/*
 * wembley-udpsend HOST PORT: send each line of stdin as one UDP datagram to HOST:PORT.
 *
 * For wembley-logreplay, which formats complete RFC 5424 messages itself: neither busybox's
 * logger nor sysklogd's can send a message with its original timestamp. A short pause
 * between datagrams keeps a burst of a few hundred from overrunning a receiver. Lines
 * longer than the buffer are cut. Exits 1 if HOST doesn't resolve, else 0.
 */
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_LINE 2048

int main(int argc, char **argv)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM };
	struct addrinfo *addr;
	struct timespec pause = { 0, 2 * 1000 * 1000 };
	char line[MAX_LINE];
	int fd, err;

	if (argc != 3) {
		fprintf(stderr, "usage: %s HOST PORT < messages\n", argv[0]);
		return 2;
	}
	err = getaddrinfo(argv[1], argv[2], &hints, &addr);
	if (err) {
		fprintf(stderr, "%s: %s: %s\n", argv[0], argv[1], gai_strerror(err));
		return 1;
	}
	fd = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
	if (fd < 0) {
		perror("socket");
		return 1;
	}
	while (fgets(line, sizeof(line), stdin)) {
		size_t len = strlen(line);

		if (len && line[len - 1] == '\n')
			line[--len] = '\0';
		else if (!feof(stdin)) {
			/* Cut an over-long line: drop the rest of it. */
			int c;

			while ((c = getchar()) != EOF && c != '\n')
				;
		}
		if (!len)
			continue;
		sendto(fd, line, len, 0, addr->ai_addr, addr->ai_addrlen);
		nanosleep(&pause, NULL);
	}
	close(fd);
	freeaddrinfo(addr);
	return 0;
}
