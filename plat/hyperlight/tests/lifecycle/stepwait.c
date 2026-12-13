/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <uk/plat/smp.h>

static void *noop(void *unused)
{
	return unused;
}

static void *sleeper(void *unused)
{
	struct timespec timer = { .tv_nsec = 300000000 };

	if (!ukplat_smp_idx() || nanosleep(&timer, NULL))
		return (void *)1;
	return unused;
}

int main(void)
{
	pthread_t child;
	void *result;

	if (pthread_create(&child, NULL, noop, NULL) || pthread_join(child, NULL) ||
	    pthread_create(&child, NULL, sleeper, NULL) ||
	    pthread_join(child, &result) || result)
		return 1;
	puts("smptest: PASS");
	return 0;
}
