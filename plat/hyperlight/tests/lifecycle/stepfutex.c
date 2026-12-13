/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <uk/plat/smp.h>

static int src, dst;
static unsigned ap;
static long wait_rc;
static unsigned resumed;

static void *worker(void *unused)
{
	unsigned cpu = ukplat_smp_idx();

	__atomic_store_n(&ap, cpu, __ATOMIC_RELEASE);
	if (cpu) {
		wait_rc = syscall(SYS_futex, &src, FUTEX_WAIT, 0L,
				  NULL, NULL, 0L);
		resumed = ukplat_smp_idx();
	}
	return unused;
}

int main(void)
{
	const struct timespec short_sleep = { .tv_nsec = 20000000 };
	unsigned n = ukplat_smp_count(), cpu;
	pthread_t child;
	void *result;
	long moved, woke;

	if (n < 2 || ukplat_smp_idx())
		return 1;
	for (unsigned i = 0; i < n; i++) {
		__atomic_store_n(&ap, n, __ATOMIC_RELAXED);
		if (pthread_create(&child, NULL, worker, NULL))
			return 1;
		while ((cpu = __atomic_load_n(&ap, __ATOMIC_ACQUIRE)) == n)
			sched_yield();
		if (cpu)
			break;
		if (pthread_join(child, NULL))
			return 1;
	}
	if (!cpu || cpu >= n)
		return 1;
	/* Move, but do not wake, the only waiter. A return of one proves
	 * that WAIT already queued; observing the worker CPU alone cannot.
	 */
	do {
		moved = syscall(SYS_futex, &src, FUTEX_CMP_REQUEUE, 0L,
				1L, &dst, 0L);
		if (!moved)
			sched_yield();
	} while (!moved);
	if (moved != 1)
		return 1;
	printf("stepfutex: queued ap=%u moved=1\n", cpu);
	if (fflush(stdout) || nanosleep(&short_sleep, NULL))
		return 1;
	/* The first sleep may return from boot. Require a joined Step
	 * inside this second sleep, in the host transcript.
	 */
	puts("stepfutex: before-step");
	if (fflush(stdout) || nanosleep(&short_sleep, NULL) || ukplat_smp_idx())
		return 1;
	puts("stepfutex: bsp-before-wake");
	if (fflush(stdout))
		return 1;
	woke = syscall(SYS_futex, &dst, FUTEX_WAKE, 1L, 0L, NULL, 0L);
	if (woke != 1 || pthread_join(child, &result) || result ||
	    wait_rc || resumed != cpu)
		return 1;
	printf("stepfutex: joined ap=%u wait=0 wake=1\n", resumed);
	puts("smptest: PASS");
	return fflush(stdout) != 0;
}
