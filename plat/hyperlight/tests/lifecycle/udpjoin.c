/* SPDX-License-Identifier: BSD-3-Clause */
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <uk/plat/smp.h>

static int rx, waiting;
static unsigned int received_cpu;

static void *receiver(void *arg)
{
	struct pollfd in = { .fd = rx, .events = POLLIN };
	unsigned char byte;

	__atomic_store_n(&waiting, 1, __ATOMIC_RELEASE);
	if (poll(&in, 1, 2000) != 1 || !(in.revents & POLLIN) ||
	    recv(rx, &byte, 1, 0) != 1 || byte != *(unsigned char *)arg)
		return NULL;
	received_cpu = ukplat_smp_idx();
	return arg;
}

int main(void)
{
	struct sockaddr_in addr = { .sin_family = AF_INET };
	socklen_t len = sizeof(addr);
	struct timespec pace = { .tv_nsec = 20 * 1000 * 1000 };
	int ap = 0, tx = socket(AF_INET, SOCK_DGRAM, 0);

	rx = socket(AF_INET, SOCK_DGRAM, 0);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (rx < 0 || tx < 0 || bind(rx, (struct sockaddr *)&addr, len) ||
	    getsockname(rx, (struct sockaddr *)&addr, &len))
		return 1;

	/* Consecutive clones exercise both BSP and AP placement. */
	for (unsigned char seq = 1; seq <= 2; seq++) {
		pthread_t thread;
		void *result;

		__atomic_store_n(&waiting, 0, __ATOMIC_RELAXED);
		if (pthread_create(&thread, NULL, receiver, &seq))
			return 2;
		while (!__atomic_load_n(&waiting, __ATOMIC_ACQUIRE))
			sched_yield();
		if (nanosleep(&pace, NULL) ||
		    sendto(tx, &seq, 1, 0, (struct sockaddr *)&addr, len) != 1 ||
		    pthread_join(thread, &result) || result != &seq)
			return 3;
		printf("udpjoin: joined receiver on cpu %u\n", received_cpu);
		ap |= received_cpu != 0;
	}
	if (!ap || close(rx) || close(tx))
		return 4;
	puts("smptest: PASS");
	return 0;
}
