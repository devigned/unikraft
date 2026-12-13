/* SPDX-License-Identifier: BSD-3-Clause */
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <uk/plat/smp.h>

static int rx;

static void *noop(void *unused)
{
	return unused;
}

static void *receiver(void *unused)
{
	struct pollfd p = { .fd = rx, .events = POLLIN };

	if (!ukplat_smp_idx())
		return (void *)1;
	for (unsigned char i = 1; i <= 16; i++) {
		unsigned char b;

		if (poll(&p, 1, -1) != 1 || !(p.revents & POLLIN) ||
		    recv(rx, &b, 1, 0) != 1 || b != i)
			return (void *)1;
	}
	return close(rx) ? (void *)1 : unused;
}

int main(void)
{
	pthread_t child;
	void *result;
	int idle = socket(AF_INET, SOCK_DGRAM, 0);
	struct pollfd writable = { .fd = idle, .events = POLLOUT };

	rx = socket(AF_INET, SOCK_DGRAM, 0);
	if (idle < 0 || rx < 0 || poll(&writable, 1, 0) != 1 ||
	    writable.revents != POLLOUT ||
	    pthread_create(&child, NULL, noop, NULL) || pthread_join(child, NULL) ||
	    pthread_create(&child, NULL, receiver, NULL) ||
	    pthread_join(child, &result) || result || close(idle))
		return 1;
	puts("smptest: PASS");
	return 0;
}
