/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static pthread_t initial;
static int started;

static void *noop(void *unused)
{
	return unused;
}

static void *survivor(void *arg)
{
	void *result;

	__atomic_store_n(&started, 1, __ATOMIC_RELEASE);
	if (arg) {
		if (pthread_join(initial, &result) ||
		    result != (void *)(uintptr_t)42)
			exit(1);
		puts("smptest: PASS");
		return NULL;
	}
	for (;;)
		sched_yield();
}

int main(void)
{
	pthread_t child;
	void *join = NULL;

#ifdef TEST_JOIN_MAIN
	join = &initial;
#endif
	initial = pthread_self();
	/* Consume the BSP's round-robin slot. On SMP the survivor runs
	 * on an AP; on a single CPU both threads still take turns.
	 */
	if (pthread_create(&child, NULL, noop, NULL) ||
	    pthread_join(child, NULL))
		return 1;
	if (pthread_create(&child, NULL, survivor, join))
		return 1;
	while (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
		sched_yield();
	if (join)
		pthread_exit((void *)(uintptr_t)42);
	puts("smptest: PASS");
	return 0;
}
