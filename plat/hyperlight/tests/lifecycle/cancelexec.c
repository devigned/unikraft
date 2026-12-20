/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <uk/binfmt.h>
#include <uk/plat/smp.h>
#include <uk/thread.h>

#if !CONFIG_LIBPOSIX_PROCESS_SIGNAL
#error Enable CONFIG_LIBPOSIX_PROCESS_SIGNAL for the native cancellation test
#endif

enum { ROUNDS = 16, READY = 1, SAME_CPU, FAILED };
static int state, timer, cleanups, close_error, joined, expirations, exec_terms;
static unsigned caller_cpu, worker_cpu, cleanup_cpu, cpu_mask;
static struct uk_thread *exec_peer;

static void close_timer(void *unused)
{
	(void)unused;
	cleanup_cpu = ukplat_smp_idx();
	close_error = close(timer);
	cleanups++;
}

static void *worker(void *exec)
{
	struct itimerspec once = { .it_value = { .tv_nsec = 1000000 } };
	struct timespec start, now;
	uint64_t ticks;

	worker_cpu = ukplat_smp_idx();
	if (worker_cpu == caller_cpu) {
		__atomic_store_n(&state, SAME_CPU, __ATOMIC_RELEASE);
		return NULL;
	}
	if (clock_gettime(CLOCK_MONOTONIC, &start))
		goto fail;
	if (exec) {
		__atomic_store_n(&exec_peer, uk_thread_current(), __ATOMIC_RELEASE);
		__atomic_store_n(&state, READY, __ATOMIC_RELEASE);
		do {
			sched_yield();
		} while (!clock_gettime(CLOCK_MONOTONIC, &now) &&
			 now.tv_sec - start.tv_sec < 5);
		_exit(1); /* A successful exec terminates this peer. */
	}
	timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
	if (timer < 0)
		goto fail;
	if (timerfd_settime(timer, 0, &once, NULL) ||
	    read(timer, &ticks, sizeof(ticks)) != sizeof(ticks) || ticks != 1) {
		close(timer);
		goto fail;
	}
	expirations++;
	pthread_cleanup_push(close_timer, NULL);
	__atomic_store_n(&state, READY, __ATOMIC_RELEASE);
	do {
		pthread_testcancel();
		sched_yield();
	} while (!clock_gettime(CLOCK_MONOTONIC, &now) &&
		 now.tv_sec - start.tv_sec < 5);
	pthread_cleanup_pop(1);
fail:
	__atomic_store_n(&state, FAILED, __ATOMIC_RELEASE);
	return (void *)1;
}

static int start_remote(pthread_t *t, void *exec)
{
	unsigned n = ukplat_smp_count();

	for (unsigned i = 0; i < n; i++) {
		int seen;

		__atomic_store_n(&state, 0, __ATOMIC_RELAXED);
		if (pthread_create(t, NULL, worker, exec))
			return 1;
		while (!(seen = __atomic_load_n(&state, __ATOMIC_ACQUIRE)))
			sched_yield();
		if (seen == READY)
			return 0;
		if (pthread_join(*t, NULL) || seen != SAME_CPU)
			return 1;
	}
	return 1;
}

static void on_term(struct uk_thread *t)
{
	if (__atomic_compare_exchange_n(&exec_peer, &t, NULL, 0,
					__ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
		__atomic_add_fetch(&exec_terms, 1, __ATOMIC_RELEASE);
}

UK_THREAD_INIT_PRIO_FLAGS(0, on_term, 0, 0);

#if defined(__x86_64__)
#define ENTRY_ATTR __attribute__((force_align_arg_pointer, noreturn))
#else
#define ENTRY_ATTR __attribute__((noreturn))
#endif

static void ENTRY_ATTR image(void)
{
	int terms = __atomic_load_n(&exec_terms, __ATOMIC_ACQUIRE);

	if (terms != 1 || worker_cpu == caller_cpu || ukplat_smp_idx() != caller_cpu)
		_exit(1);
	printf("cancelexec: caller=%u cancel-mask=%#x timers=%d cleanups=%d "
	       "joins=%d exec-peer=%u exec-terms=%d\n", caller_cpu, cpu_mask,
	       expirations, cleanups, joined, worker_cpu, terms);
	if (puts("smptest: PASS") == EOF || fflush(stdout) == EOF)
		_exit(1);
	_exit(0);
}

static int load(struct uk_binfmt_loader_args *a)
{
	if (strcmp(a->pathname, "/native-cancel-check"))
		return UK_BINFMT_NOT_HANDLED;
	a->ctx.ip = (__uptr)image;
	return UK_BINFMT_HANDLED;
}

static int unload(struct uk_binfmt_loader_args *a)
{
	(void)a;
	return 0;
}

int main(void)
{
	static struct uk_binfmt_loader loader = {
		.name = "native-cancel-check", .type = UK_BINFMT_LOADER_TYPE_EXEC,
		.ops = { .load = load, .unload = unload }, .native = 1
	};
	static char *const argv[] = { "native-cancel-check", NULL };
	pthread_t t;
	void *result;

	caller_cpu = ukplat_smp_idx();
	if (ukplat_smp_count() < 2 || ukplat_smp_count() > 8 ||
	    uk_binfmt_register(&loader))
		return 1;
	for (int round = 1; round <= ROUNDS; round++) {
		if (start_remote(&t, NULL))
			return 1;
		int rc = pthread_cancel(t);
		int jr = pthread_join(t, &result);

		if (rc || jr || result != PTHREAD_CANCELED || close_error ||
		    cleanups != round || expirations != round ||
		    worker_cpu >= ukplat_smp_count() || cleanup_cpu != worker_cpu ||
		    caller_cpu != ukplat_smp_idx() ||
		    fcntl(timer, F_GETFD) != -1 || errno != EBADF) {
			printf("cancelexec: round=%d cancel=%d join=%d cleanup=%d\n",
			       round, rc, jr, cleanups);
			return 1;
		}
		cpu_mask |= 1U << worker_cpu;
		joined++;
	}
	if (start_remote(&t, &loader))
		return 1;
	execve("/native-cancel-check", argv, NULL);
	perror("cancelexec: execve");
	return 1;
}
