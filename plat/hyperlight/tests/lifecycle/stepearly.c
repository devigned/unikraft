/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <uk/plat/smp.h>

enum { LONG_NS = 300000000, SHORT_NS = 20000000, LATE_NS = 100000000 };
enum { STARTING, ON_BSP, SLEEPING, FAILED };
static int state, completed;
static unsigned ap;
static int64_t deadline, woke;

static int64_t now_ns(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void *sleeper(void *unused)
{
	const struct timespec delay = { .tv_nsec = LONG_NS };
	int64_t start;

	ap = ukplat_smp_idx();
	if (!ap) {
		__atomic_store_n(&state, ON_BSP, __ATOMIC_RELEASE);
		return NULL;
	}
	start = now_ns();
	if (start < 0) {
		__atomic_store_n(&state, FAILED, __ATOMIC_RELEASE);
		return (void *)1;
	}
	deadline = start + LONG_NS;
	__atomic_store_n(&state, SLEEPING, __ATOMIC_RELEASE);
	int rc = nanosleep(&delay, NULL);

	woke = now_ns();
	__atomic_store_n(&completed, 1, __ATOMIC_RELEASE);
	printf("stepearly: wake cpu=%u ns=%lld rc=%d\n", ukplat_smp_idx(),
	       (long long)woke, rc);
	if (fflush(stdout) || rc || ukplat_smp_idx() != ap ||
	    woke < deadline || woke - deadline > LATE_NS)
		return (void *)1;
	return unused;
}

static void *witness(void *cpu)
{
	*(unsigned *)cpu = ukplat_smp_idx();
	return NULL;
}

int main(void)
{
	const struct timespec delay = { .tv_nsec = SHORT_NS };
	unsigned n = ukplat_smp_count(), seen = 0;
	pthread_t child, probe;
	void *result;

	if (ukplat_smp_idx() || n < 2)
		return 1;
	for (unsigned i = 0; i < n; i++) {
		int s;

		__atomic_store_n(&state, STARTING, __ATOMIC_RELAXED);
		if (pthread_create(&child, NULL, sleeper, NULL))
			return 1;
		while ((s = __atomic_load_n(&state, __ATOMIC_ACQUIRE)) == STARTING)
			sched_yield();
		if (s == SLEEPING)
			break;
		if (pthread_join(child, &result) || s != ON_BSP || result)
			return 1;
	}
	if (!ap || ap >= n)
		return 1;
	/* On schedcoop this peer cannot run on ap between publication and
	 * nanosleep: the sleeper makes no yielding call in that interval.
	 */
	for (unsigned i = 0; i < n && seen != ap; i++) {
		if (pthread_create(&probe, NULL, witness, &seen) ||
		    pthread_join(probe, NULL))
			return 1;
	}
	if (seen != ap)
		return 1;
	printf("stepearly: armed ap=%u witness=%u deadline=%lld\n",
	       ap, seen, (long long)deadline);
	for (unsigned i = 1; i <= 4; i++) {
		int64_t begin = now_ns(), end;

		if (ukplat_smp_idx() || begin < 0 || begin + SHORT_NS >= deadline ||
		    __atomic_load_n(&completed, __ATOMIC_ACQUIRE))
			return 1;
		printf("stepearly: begin %u ns=%lld\n", i, (long long)begin);
		if (fflush(stdout) || nanosleep(&delay, NULL))
			return 1;
		end = now_ns();
		if (ukplat_smp_idx() || end - begin < SHORT_NS || end >= deadline ||
		    __atomic_load_n(&completed, __ATOMIC_ACQUIRE))
			return 1;
		printf("stepearly: end %u ns=%lld\n", i, (long long)end);
		if (fflush(stdout))
			return 1;
	}
	if (pthread_join(child, &result) || result || !completed)
		return 1;
	printf("stepearly: joined ap=%u late_ns=%lld\n", ap,
	       (long long)(woke - deadline));
	puts("smptest: PASS");
	return fflush(stdout) != 0;
}
