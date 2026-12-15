/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <uk/binfmt.h>
#include <uk/thread.h>

static struct uk_thread *worker;
static int loading, ended;

static void term(struct uk_thread *t)
{
	if (t == __atomic_load_n(&worker, __ATOMIC_ACQUIRE))
		__atomic_store_n(&ended, 1, __ATOMIC_RELEASE);
}

UK_THREAD_INIT_PRIO_FLAGS(0, term, 0, 0);

static void *noop(void *unused)
{
	return unused;
}

static void *exit_during_exec(void *unused)
{
	(void)unused;
	__atomic_store_n(&worker, uk_thread_current(), __ATOMIC_RELEASE);
	while (!__atomic_load_n(&loading, __ATOMIC_ACQUIRE))
		sched_yield();
	_exit(0);
}

#if defined(__x86_64__)
#define ENTRY_ATTR __attribute__((force_align_arg_pointer, noreturn))
#else
#define ENTRY_ATTR __attribute__((noreturn))
#endif

static void ENTRY_ATTR image(void)
{
	_exit(1); /* The pending exit must run before this image. */
}

static int load(struct uk_binfmt_loader_args *a)
{
	if (strcmp(a->pathname, "/exit-during-exec"))
		return UK_BINFMT_NOT_HANDLED;
	__atomic_store_n(&loading, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&ended, __ATOMIC_ACQUIRE))
		sched_yield();
	a->ctx.ip = (__uptr)image;
	puts("smptest: PASS");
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
		.name = "exit-during-exec", .type = UK_BINFMT_LOADER_TYPE_EXEC,
		.ops = { .load = load, .unload = unload }, .native = 1
	};
	static char *const argv[] = { "exit-during-exec", NULL };
	pthread_t child;

	if (uk_binfmt_register(&loader) ||
	    pthread_create(&child, NULL, noop, NULL) || pthread_join(child, NULL) ||
	    pthread_create(&child, NULL, exit_during_exec, NULL))
		return 1;
	execve("/exit-during-exec", argv, NULL);
	return 1;
}
