/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int words[128];
static int efd;

static void *waiter(void *arg)
{
	struct timespec timeout = { .tv_sec = 2 };

	return (void *)(intptr_t)syscall(SYS_futex, arg, FUTEX_WAIT, 0,
					 &timeout, NULL, 0);
}

static int move_waiter(int *from, int *to)
{
	struct timespec start, now;
	void *result;
	pthread_t child;
	long r;

	if (pthread_create(&child, NULL, waiter, from))
		return 1;
	if (syscall(SYS_futex, from, FUTEX_CMP_REQUEUE, 0, 1, to, 1) != -1 ||
	    errno != EAGAIN)
		return 1;
	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		r = syscall(SYS_futex, from, FUTEX_CMP_REQUEUE, 0, 1, to, 0);
		if (r < 0)
			return 1;
		if (!r)
			sched_yield();
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (!r && now.tv_sec - start.tv_sec < 2);
	return r != 1 || syscall(SYS_futex, to, FUTEX_WAKE, 1, 0, NULL, 0) != 1 ||
		pthread_join(child, &result) || result;
}

static void *counter(void *unused)
{
	uint64_t one = 1, value;

	for (int i = 0; i < 128; i++) {
		int fd = dup(efd);

		if (fd < 0 || write(fd, &one, sizeof(one)) != sizeof(one) ||
		    read(fd, &value, sizeof(value)) != sizeof(value) ||
		    value != 1 || close(fd))
			return (void *)1;
	}
	return unused;
}

int main(void)
{
	pthread_t threads[4];
	struct pollfd p;
	uint64_t zero = 0;
	void *result;

	for (unsigned int i = 0; i < 8; i++) {
		int *a = &words[i], *b = &words[127 - i];

		if (move_waiter(a, b) || move_waiter(b, a))
			return 1;
	}
	efd = eventfd(0, EFD_SEMAPHORE | EFD_NONBLOCK);
	if (efd < 0 || write(efd, &zero, sizeof(zero)) != sizeof(zero))
		return 1;
	p = (struct pollfd){ .fd = efd, .events = POLLIN | POLLOUT };
	if (poll(&p, 1, 0) != 1 || p.revents != POLLOUT)
		return 1;
	for (unsigned int i = 0; i < 4; i++)
		if (pthread_create(&threads[i], NULL, counter, NULL))
			return 1;
	for (unsigned int i = 0; i < 4; i++)
		if (pthread_join(threads[i], &result) || result)
			return 1;
	if (poll(&p, 1, 0) != 1 || p.revents != POLLOUT || close(efd))
		return 1;
	puts("smptest: PASS");
	return 0;
}
