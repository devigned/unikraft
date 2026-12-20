/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2022, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <uk/syscall.h>

#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS
#include <uk/process.h>
#include <uk/semaphore.h>

#include "process.h"
#include "signal/siginfo.h"

#define PPROCESS_STATE_CHANGED(_pp, _state)				  \
	(((_state) & WEXITED) && ((_pp)->state == POSIX_PROCESS_EXITED || \
				(_pp)->state == POSIX_PROCESS_KILLED))

static inline
struct posix_process *pprocess_state_changed(struct posix_process *pproc,
					     int state)
{
	UK_ASSERT(pproc);
	return (PPROCESS_STATE_CHANGED(pproc, state)) ? pproc : NULL;
}

/* A child of @pgid (any child for 0) whose state changed */
static inline
struct posix_process *pprocess_child_state_changed(pid_t pgid, int state)
{
	struct posix_process *pchild, *pchildn;
	struct posix_process *pproc;

	uk_pprocess_foreach_child(uk_pprocess_current(), pchild, pchildn) {
		if (pgid && pchild->pgid != pgid)
			continue;
		if ((pproc = pprocess_state_changed(pchild, state)))
			return pproc;
	}
	return NULL;
}

static bool pprocess_has_child_in(struct posix_process *pproc, pid_t pgid)
{
	struct posix_process *pchild, *pchildn;

	uk_pprocess_foreach_child(pproc, pchild, pchildn) {
		if (pchild->pgid == pgid)
			return true;
	}
	return false;
}

/* Wait helper
 *
 * @param pid: child pid to wait for or -1 for any
 * @param opt: same as waitid()
 * @return child pid, zero if no waitable, negative value on error
 */
/* Wait for the child @pid, or with @pid -1 for any child of the
 * process group @pgid (any child at all for 0).
 */
static int pprocess_wait(pid_t pid, pid_t pgid, siginfo_t *si, int opt)
{
	struct posix_process *this_process;
	struct posix_thread *this_thread;
	struct posix_process *waitable = NULL;
	struct posix_process *child = NULL;
	struct posix_process *reaped = NULL;
	unsigned long flags;
	int ret;

	UK_ASSERT(pid > 0 || pid == -1);

	this_thread = uk_pthread_current();
	UK_ASSERT(this_thread);

	this_process = this_thread->process;
	UK_ASSERT(this_process);

	flags = uk_smp_lock(&tid_lock);
	this_thread->state = POSIX_THREAD_BLOCKED_WAIT;
	this_thread->wait_pid = pid;
	this_thread->wait_pgid = pgid;

	for (;;) {
		/* Find process with changed state. No change means that
		 * the state change happened to a different child, so we
		 * loop back to the semaphore.
		 */
		if (pid > 0) {
			/* Again each time: another thread of this process
			 * may have reaped (and freed) it while this one slept
			 */
			child = pid2pprocess(pid);
			if (!child || child->parent != this_process) {
				ret = -ECHILD;
				break;
			}
			waitable = pprocess_state_changed(child, opt);
		} else if (uk_list_empty(&this_process->children) ||
			   (pgid && !pprocess_has_child_in(this_process, pgid))) {
			ret = -ECHILD;
			break;
		} else {
			waitable = pprocess_child_state_changed(pgid, opt);
		}

		if (waitable) {
			ret = waitable->pid;
			if (si)
				set_siginfo_wait(waitable, si);
			if (!(opt & WNOWAIT)) {
				pprocess_unlink_locked(waitable);
				reaped = waitable;
			}
			break;
		}

		if (opt & WNOHANG) {
			ret = 0;
			break;
		}

		/* Asked to end its waits (a signal ends the process, or the
		 * thread is to run a handler).  Checked once the children
		 * have been looked at: a child that ends raises SIGCHLD,
		 * whose handler must not hide the child from this call.
		 */
		if (uk_thread_is_interrupted(uk_thread_current())) {
			ret = -EINTR;
			break;
		}

		/* Wait for a state change on one of our children */
		uk_smp_unlock(&tid_lock, flags);
		uk_semaphore_down(&this_thread->wait_semaphore);
		flags = uk_smp_lock(&tid_lock);

		/* Leaving: the children are not looked at again */
		if (uk_thread_is_interrupted_hard(uk_thread_current())) {
			ret = -EINTR;
			break;
		}

	}

	this_thread->state = POSIX_THREAD_RUNNING;
	uk_smp_unlock(&tid_lock, flags);
	if (reaped)
		pprocess_put(reaped);
	return ret;
}

UK_SYSCALL_R_DEFINE(pid_t, wait4, pid_t, pid,
		    int *, wstatus, int, options,
		    struct rusage *, rusage)
{
	siginfo_t si;
	int ret;

	if (options)
		if (unlikely(!(options & (WNOHANG | WUNTRACED | WCONTINUED))))
			return -EINVAL;

	if (pid == 0) /* the caller's process group */
		ret = pprocess_wait(-1, uk_pprocess_current()->pgid, &si,
				    options | WEXITED);
	else if (pid < -1) /* process group -pid */
		ret = pprocess_wait(-1, -pid, &si, options | WEXITED);
	else
		ret = pprocess_wait(pid, 0, &si, options | WEXITED);

	if (ret > 0 && wstatus) {
		if (si.si_code == CLD_KILLED)
			*wstatus = si.si_status;
		else /* CLD_EXITED */
			*wstatus = si.si_status << 8;
	}

	return ret;
}

UK_LLSYSCALL_R_DEFINE(int, waitid, idtype_t, idtype, id_t, id,
		      siginfo_t *, infop, int, options,
		      struct rusage * __unused, rusage)
{
	int ret;

	if (options)
		if (unlikely(!(options & (WEXITED | WSTOPPED | WCONTINUED |
					  WNOHANG | WNOWAIT))))
			return -EINVAL;

	switch (idtype) {
	case P_PID:
		if ((pid_t)id <= 0)
			return -EINVAL;
		ret = pprocess_wait(id, 0, infop, options);
		break;
	case P_PGID:
		/* Since Linux 5.4, 0 means the caller's process group */
		if ((pid_t)id < 0)
			return -EINVAL;
		ret = pprocess_wait(-1, id ? (pid_t)id
					   : uk_pprocess_current()->pgid,
				    infop, options);
		break;
	case P_PIDFD:
		return -ENOTSUP;
	case P_ALL:
		ret = pprocess_wait(-1, 0, infop, options);
		break;
	default:
		return -EINVAL;
	}

	/* POSIX.1-2008 requires that infop must not be NULL, yet Linux
	 * violates the standard and returns the pid of the waited child
	 * when that happens. wait(2) discourages applications to rely on
	 * that behavior, still for backwards compatibility we implement
	 * Linux's behavior nevertheless.
	 */
	return (infop && ret >= 0) ? 0 : ret;
}
#else /* !CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS */
UK_SYSCALL_R_DEFINE(pid_t, wait4, pid_t, pid,
		    int *, wstatus, int, options,
		    struct rusage *, rusage)
{
	return -ECHILD;
}

UK_LLSYSCALL_R_DEFINE(int, waitid, idtype_t, idtype, id_t, id,
		      siginfo_t *, infop, int, options,
		      struct rusage *, rusage)
{
	return -ECHILD;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS */

#if UK_LIBC_SYSCALLS
pid_t wait3(int *wstatus, int options, struct rusage *rusage)
{
	return uk_syscall_e_wait4((long)-1, (long)wstatus,
				  (long)options, (long)rusage);
}

int waitpid(pid_t pid, int *wstatus, int options)
{
	return uk_syscall_e_wait4((long)pid, (long)wstatus,
				  (long)options, (long)NULL);
}

int wait(int *wstatus)
{
	return uk_syscall_e_wait4((long)-1, (long)wstatus,
				  (long)0x0, (long)NULL);
}

int waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options)
{
	return uk_syscall_e_waitid((long)idtype, (long)id, (long)infop,
				   (long)options, (long)NULL);
}
#endif /* !UK_LIBC_SYSCALLS */
