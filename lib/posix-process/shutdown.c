/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <signal.h>
#include <uk/config.h>

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "signal/signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#include <uk/config.h>
#include <uk/init.h>
#include <uk/process.h>

#include "process.h"

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
#include <uk/sched.h>

static void force_kill_all(void)
{
	/* A vfork child may sleep indefinitely on its parent's stack.
	 * End borrowers first; never wait for one in PID order, nor
	 * free its lender's stack before it has stopped.
	 */
	pprocess_close_admission();
	for (;;) {
		struct posix_process *p, *victim = NULL;
		unsigned long flags = uk_smp_lock(&tid_lock);
		bool live = false;
		bool creating = false;

		for (pid_t pid = 1; pid < TIDMAP_SIZE; pid++)
			if ((p = pid_process[pid]) &&
			    __atomic_load_n(&p->creators, __ATOMIC_ACQUIRE)) {
				creating = true;
				break;
			}
		if (creating) {
			uk_smp_unlock(&tid_lock, flags);
			uk_sched_yield();
			continue;
		}
		for (pid_t pid = 1; pid < TIDMAP_SIZE; pid++) {
			struct posix_thread *t;
			bool lends = false;

			p = pid_process[pid];
			if (!p || p->state != POSIX_PROCESS_RUNNING)
				continue;
			live = true;
			uk_list_for_each_entry(t, &p->threads, thread_list_entry) {
				struct posix_thread *c = t->vfork_child;

				if (!c)
					continue;
				lends = true;
				break;
			}
			if (!lends && !p->exiting && !p->exit_pending) {
				pprocess_get(p);
				victim = p;
				break;
			}
		}
		uk_smp_unlock(&tid_lock, flags);
		if (!live)
			return;
		if (victim) {
			pprocess_exit(victim, POSIX_PROCESS_KILLED, SIGKILL);
			pprocess_put(victim);
		} else {
			uk_sched_yield();
		}
	}
}

/* We can enter this path if UK_PID_INIT returns, or
 * while it's still running via the shutdown signal.
 */
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
/* Since signals are enabled, if the application has not returned,
 * send a signal and block until it terminates. Once the application
 * is terminated, kill any remaining processes.
 */
static void pprocess_system_shutdown(struct uk_term_ctx *ctx __unused)
{
	struct posix_process *pproc_init;
	int rc;

	pproc_init = pid2pprocess(UK_PID_INIT);

	/* If the init process does not exist, it must have returned.
	 * We can't know its return status, but hopefully the caller
	 * (libukboot) saved it to term_ctx already.
	 *
	 * If the init process exists and it's stil running, terminate
	 * now with signal, and propagate its status.
	 *
	 * If the init process exists but is not running, it has been
	 * terminated by an exit syscall or a signal. Propagate its exit
	 * status.
	 */
	if (pproc_init) {
		if (pproc_init->state == POSIX_PROCESS_RUNNING) {
			rc = pprocess_signal_send(pproc_init, SIGTERM, NULL);
			if (unlikely(rc))
				UK_CRASH("Could not signal init process (%d)\n",
					 rc);
			uk_semaphore_down(&pproc_init->exit_semaphore);
		}
		ctx->exit_code = pproc_init->exit_status;
	}

	force_kill_all();
}
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
/* With signals not enabled, if the application did not return
 * by now, we have no choice but kill it. Set exit status to
 * SIGKILL to signify forceful termination. Along with the
 * application, force-kill any remaining process.
 */
static void pprocess_system_shutdown(struct uk_term_ctx *ctx)
{
	struct posix_process *pproc_init;

	pproc_init = pid2pprocess(UK_PID_INIT);

	/* If the init process does not exist, it must have returned.
	 * We can't know its return status, but hopefully the caller
	 * (libukboot) saved it to term_ctx already.
	 *
	 * If the init process exists and it's stil running, terminate
	 * now with an appropriate exit code and propagate its status.
	 *
	 * If the init process exists but is not running, it has been
	 * terminated by an exit syscall or by signal. Propagate its
	 * exit status.
	 */
	if (pproc_init) {
		if (pproc_init->state == POSIX_PROCESS_RUNNING)
			ctx->exit_code = 0x80 | SIGKILL;
		else
			ctx->exit_code = pproc_init->exit_status;
	}

	force_kill_all();
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
#else /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
/* Multithreading is not enabled. Return the exit code
 * saved by the exit_group() / _exit() stubs.
 */
static void pprocess_system_shutdown(struct uk_term_ctx *ctx)
{
	/* If we the application called one of the emulated
	 * exit syscalls, propagate the status. Otherwise,
	 * main() returned already and its return status
	 * was already set, so do not overwrite.
	 */
	if (pprocess_exit_status != PPROCESS_EXIT_STATUS_UNSET)
		ctx->exit_code = pprocess_exit_status;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

/* init last, term first */
uk_late_initcall(0, pprocess_system_shutdown);
