/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <uk/pm.h>
#include <uk/thread.h>

#if !CONFIG_LIBUKBOOT_MAINTHREAD_NOHALT
#error Enable CONFIG_LIBUKBOOT_MAINTHREAD_NOHALT for this fixture
#endif

static void *after_main(void *arg)
{
	struct uk_thread *initial = arg;

	while (!uk_thread_is_exited(initial))
		sched_yield();
	uk_thread_put(initial);
	puts("smptest: PASS");
	uk_pm_syshalt();
}

int main(void)
{
	struct uk_thread *initial = uk_thread_current();
	pthread_t worker;

	uk_thread_get(initial);
	if (pthread_create(&worker, NULL, after_main, initial)) {
		uk_thread_put(initial);
		return 1;
	}
	return 0;
}
