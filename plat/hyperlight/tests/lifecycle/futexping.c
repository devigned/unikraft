/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <uk/plat/smp.h>

enum { LAPS = 64, MAX_CPUS = 8 };

struct endpoint {
	int queue[2];
	unsigned cpus;
	unsigned moved[2], woke[2], received[2];
	int error;
};

static struct endpoint peers[MAX_CPUS];
static unsigned count, started_workers, seen_cpus;
static int stop;

/* queue[d] is the wait address in direction d. Only after REQUEUE
 * reports a queued peer may WAKE take it off the other address.
 */
static int send_token(struct endpoint *dst, unsigned d, struct endpoint *src)
{
	struct timespec start, now;
	long rc;

	if (clock_gettime(CLOCK_MONOTONIC, &start))
		return errno;
	for (;;) {
		if (__atomic_load_n(&stop, __ATOMIC_ACQUIRE))
			return ECANCELED;
		rc = syscall(SYS_futex, &dst->queue[d], FUTEX_REQUEUE, 0L,
			     1L, &dst->queue[!d], 0L);
		if (rc == 1)
			break;
		if (rc != 0)
			return rc < 0 ? errno : EIO;
		if (clock_gettime(CLOCK_MONOTONIC, &now))
			return errno;
		if (now.tv_sec - start.tv_sec >= 3)
			return ETIMEDOUT;
		sched_yield();
	}
	src->moved[d]++;
	rc = syscall(SYS_futex, &dst->queue[!d], FUTEX_WAKE, 1L, 0L, NULL, 0L);
	if (rc != 1)
		return rc < 0 ? errno : EIO;
	src->woke[d]++;
	return 0;
}

static int receive_token(struct endpoint *p, unsigned d)
{
	const struct timespec limit = { .tv_sec = 2 };

	if (syscall(SYS_futex, &p->queue[d], FUTEX_WAIT, 0L, &limit, NULL, 0L))
		return errno;
	p->received[d]++;
	return 0;
}

/* Keep every worker runnable until all workers have started and every
 * CPU has scheduled at least one worker: if pthread_create() stacked a
 * worker on an AP while main() still held CPU 0, idle CPU 0 steals it
 * once main() blocks in pthread_join(), before the single-token laps
 * drop concurrency to one runnable worker at a time.
 */
static int await_all_cpus(struct endpoint *p)
{
	unsigned all = (1U << count) - 1U;
	struct timespec start, now;

	if (clock_gettime(CLOCK_MONOTONIC, &start))
		return errno;
	__atomic_add_fetch(&started_workers, 1, __ATOMIC_ACQ_REL);
	for (;;) {
		unsigned c = ukplat_smp_idx();
		unsigned seen;

		if (c >= count)
			return EXDEV;
		p->cpus |= 1U << c;
		seen = __atomic_load_n(&seen_cpus, __ATOMIC_ACQUIRE);
		if (!(seen & (1U << c)))
			seen = __atomic_fetch_or(&seen_cpus, 1U << c,
						 __ATOMIC_ACQ_REL) | (1U << c);
		if (__atomic_load_n(&started_workers, __ATOMIC_ACQUIRE) ==
		    count && seen == all)
			return 0;
		if (__atomic_load_n(&stop, __ATOMIC_ACQUIRE))
			return ECANCELED;
		if (clock_gettime(CLOCK_MONOTONIC, &now))
			return errno;
		if (now.tv_sec - start.tv_sec >= 3)
			return ETIMEDOUT;
		sched_yield();
	}
}

static void *run(void *arg)
{
	struct endpoint *p = arg;
	unsigned i = p - peers;
	unsigned c;

	p->error = await_all_cpus(p);
	if (p->error) {
		__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
		return NULL;
	}
	for (unsigned lap = 0; lap < 2 * LAPS; lap++) {
		unsigned d = lap % 2;
		struct endpoint *next = &peers[(i + (d ? count - 1 : 1)) % count];

		/* Endpoint zero starts each lap and receives the token last.
		 * No sender can lap a receiver or wake a future iteration.
		 */
		if (__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
			p->error = ECANCELED;
			break;
		}
		if (i && (p->error = receive_token(p, d)))
			break;
		if ((p->error = send_token(next, d, p)))
			break;
		if (!i && (p->error = receive_token(p, d)))
			break;
		c = ukplat_smp_idx();
		if (c >= count) {
			p->error = EXDEV;
			break;
		}
		p->cpus |= 1U << c;
	}
	if (p->error)
		__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
	return NULL;
}

int main(void)
{
	pthread_t workers[MAX_CPUS];
	unsigned started = 0, joined = 0, mask = 0, all;
	int rc, failed = 0;

	count = ukplat_smp_count();
	if (count < 2 || count > MAX_CPUS)
		return 1;
	all = (1U << count) - 1U;
	for (; started < count; started++) {
		rc = pthread_create(&workers[started], NULL, run, &peers[started]);
		if (rc) {
			printf("futexping: create %u error %d\n", started, rc);
			__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
			break;
		}
	}
	for (unsigned i = 0; i < started; i++) {
		struct endpoint *p = &peers[i];

		rc = pthread_join(workers[i], NULL);
		if (rc) {
			printf("futexping: join %u error %d\n", i, rc);
			failed = 1;
			continue;
		}
		joined++;
		if (!p->cpus || (p->cpus & ~all))
			failed = 1;
		else
			mask |= p->cpus;
		printf("futexping: worker %u cpus=%#x error %d",
		       i, p->cpus, p->error);
		for (unsigned d = 0; d < 2; d++) {
			printf(" %s=%u/%u/%u", d ? "reverse" : "forward",
			       p->moved[d], p->woke[d], p->received[d]);
			if (p->moved[d] != LAPS || p->woke[d] != LAPS ||
			    p->received[d] != LAPS || p->error)
				failed = 1;
		}
		putchar('\n');
	}
	printf("futexping: cpus=%u mask=%#x joined=%u\n", count, mask, joined);
	if (joined != count || mask != all || failed)
		return 1;
	puts("smptest: PASS");
	return 0;
}
