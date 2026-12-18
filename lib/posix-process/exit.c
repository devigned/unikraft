/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <stddef.h>

#include <uk/config.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#if CONFIG_LIBUKBOOT_MAINTHREAD
#include <uk/boot.h>
#endif

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "signal/signal.h"
#include "signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#include "process.h"

#define PTHREAD_WAITING_FOR(_pt, _pproc)				\
	((_pt)->state == POSIX_THREAD_BLOCKED_WAIT &&			\
	 ((_pt)->wait_pid == (_pproc)->pid ||				\
	  ((_pt)->wait_pid == -1 &&					\
	   (!(_pt)->wait_pgid || (_pt)->wait_pgid == (_pproc)->pgid))))

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#define PTHREAD_BLOCKING_ON_SIGNAL(_pt)					\
	((_pt)->state == POSIX_THREAD_BLOCKED_SIGNAL)
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
#define PTHREAD_BLOCKING_ON_SIGNAL(_pt)		    0
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */

int pprocess_exit_status = PPROCESS_EXIT_STATUS_UNSET;

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING

/* pprocess exit state to pthread exit state */
#define PP2PT_EXIT_STATE(_pp_state)					\
	((_pp_state) == POSIX_PROCESS_EXITED ? POSIX_THREAD_EXITED :	\
					      POSIX_THREAD_KILLED)

static void pprocess_reparent_children(struct posix_process *pprocess)
{
	struct posix_process *pchild, *pchildn;
	struct posix_process *pprocess_init;

	pprocess_init = pid2pprocess(UK_PID_INIT);

	uk_list_for_each_entry_safe(pchild, pchildn, &pprocess->children,
				    child_list_entry) {
		uk_list_del(&pchild->child_list_entry);
		if (pprocess_init && pprocess != pprocess_init) {
			pchild->parent = pprocess_init;
			/* Its exit is for init to hear of as SIGCHLD, whatever
			 * signal it was to send its parent, as on Linux: init
			 * has no handler for most signals and would die of one
			 */
			pchild->exit_signal = SIGCHLD;
			uk_list_add(&pchild->child_list_entry,
				    &pprocess_init->children);
			uk_pr_debug("Process PID %d re-assigned to PID %d\n",
				    pchild->pid, pchild->parent->pid);
		} else {
			/* There is no parent, disconnect */
			pchild->parent = NULL;
			uk_pr_debug("Process PID %d loses its parent\n",
				    pchild->pid);
		}
	}
}

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
/* Signal @parent that @child exits, with the child's exit signal (the one
 * its clone() named), not the parent's own.  Returns 1 when the parent
 * discards its children's status (SIGCHLD ignored, or SA_NOCLDWAIT).
 */
static int exit_disposition(struct posix_process *parent, __u64 *exit_signal)
{
	struct kern_sigaction ks;

	UK_ASSERT(parent);
	UK_ASSERT(parent->signal);

	if (!*exit_signal)
		*exit_signal = SIGCHLD;

	if (*exit_signal == SIGCHLD) {
		ks = pprocess_sigaction_get(parent, SIGCHLD, false);
		if (ks.ks_handler == SIG_IGN) {
			*exit_signal = 0;
			return 1;
		}
		/* Reaped at once, but a handler still hears of it */
		if (ks.ks_flags & SA_NOCLDWAIT)
			return 1;
	}

	/* clone() takes any number for the exit signal: one that is not a
	 * signal sends nothing, as on Linux; nor do SIGSTOP and SIGCONT,
	 * which kill() ignores too (stop and resume are not supported)
	 */
	if (!IS_VALID(*exit_signal) ||
	    *exit_signal == SIGSTOP || *exit_signal == SIGCONT)
		*exit_signal = 0;
	return 0;
}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

void pprocess_wake_waiters(struct posix_process *pprocess)
{
	__u64 last_seq = 0;

	for (;;) {
		struct posix_thread *iter, *pt = NULL;
		unsigned long flags = uk_smp_lock(&tid_lock);

		uk_list_for_each_entry(iter, &pprocess->threads,
				       thread_list_entry) {
			if (iter->seq <= last_seq)
				continue;
			last_seq = iter->seq;
			if (iter->state == POSIX_THREAD_BLOCKED_WAIT) {
				pt = iter;
				pthread_get(pt);
				break;
			}
		}
		uk_smp_unlock(&tid_lock, flags);
		if (!pt)
			break;
		uk_semaphore_up(&pt->wait_semaphore);
		pthread_put(pt);
	}
}

/* Wait until no thread of @pprocess, the caller's, lends its stack to a
 * vfork child: the child runs on it until it execs or exits, which gives
 * it back.  Ending such a thread first would free the stack, and the
 * thread the child wakes, from under the child.
 */
static __bool pprocess_lends_to_vfork(struct posix_process *pprocess)
{
	struct posix_thread *pt, *ptn;
	unsigned long flags = uk_smp_lock(&tid_lock);
	bool lending = false;

	uk_pprocess_foreach_pthread(pprocess, pt, ptn) {
		if (pt->vfork_child) {
			lending = true;
			break;
		}
	}
	uk_smp_unlock(&tid_lock, flags);
	return lending;
}

void pprocess_wait_vfork(struct posix_process *pprocess)
{
	/* Blocked, not yielding: the guest goes idle, so what the child
	 * waits for (the host, another thread) can come.
	 */
	uk_waitq_wait_event(&pprocess->vfork_waitq,
			    !__atomic_load_n(&pprocess->creators, __ATOMIC_ACQUIRE) &&
			    !pprocess_lends_to_vfork(pprocess));
}

static bool admission_closed;

void pprocess_close_admission(void)
{
	unsigned long flags = uk_smp_lock(&tid_lock);

	admission_closed = true;
	uk_smp_unlock(&tid_lock, flags);
}

int pprocess_begin_create(struct posix_process *p)
{
	unsigned long flags = uk_smp_lock(&tid_lock);
	int ret = -EAGAIN;

	if (!admission_closed && !p->exiting && !p->exec_owner) {
		__atomic_add_fetch(&p->creators, 1, __ATOMIC_RELAXED);
		ret = 0;
	}
	uk_smp_unlock(&tid_lock, flags);
	return ret;
}

void pprocess_end_create(struct posix_process *p)
{
	if (!__atomic_sub_fetch(&p->creators, 1, __ATOMIC_RELEASE))
		uk_waitq_wake_up(&p->vfork_waitq);
}

int pprocess_begin_exec(struct posix_process *p)
{
	unsigned long flags = uk_smp_lock(&tid_lock);

	if (admission_closed || p->exiting || p->exec_owner) {
		uk_smp_unlock(&tid_lock, flags);
		return -EAGAIN;
	}
	p->exec_owner = uk_thread_current();
	uk_smp_unlock(&tid_lock, flags);
	pprocess_wait_vfork(p);
	return 0;
}

void pprocess_end_exec(struct posix_process *p)
{
	unsigned long flags = uk_smp_lock(&tid_lock);
	bool pending = p->exit_pending;
	enum posix_process_state state = p->pending_state;
	int status = p->pending_status;

	UK_ASSERT(p->exec_owner == uk_thread_current());
	/* Keep the claim until the exit owner takes it in the same lock. */
	if (!pending)
		p->exec_owner = NULL;
	uk_smp_unlock(&tid_lock, flags);
	if (pending) {
		pprocess_exit(p, state, status);
		uk_sched_thread_exit();
	}
}

void pthread_return_vfork_stack(struct posix_thread *child)
{
	unsigned long flags = uk_smp_lock(&tid_lock);
	struct posix_thread *parent = child->parent;
	struct posix_process *process;
	struct uk_thread *thread;

	if (!parent || parent->vfork_child != child) {
		uk_smp_unlock(&tid_lock, flags);
		return;
	}
	process = parent->process;
	thread = parent->thread;
	pprocess_get(process);
	uk_thread_get(thread);
	parent->vfork_child = NULL;
	parent->state = POSIX_THREAD_RUNNING;
	uk_smp_unlock(&tid_lock, flags);
	uk_thread_wake(thread);
	uk_waitq_wake_up(&process->vfork_waitq);
	uk_thread_put(thread);
	pprocess_put(process);
}

/* Exit AND release pthread.
 * Notice: Unlike pprocesses, pthreads are released upon exit.
 */
void pprocess_exit_pthread(struct posix_thread *pthread,
			   enum posix_thread_state state,
			   int exit_status __unused)
{
	struct posix_process_ptexit_event_data event_data;
	struct posix_process *pprocess;
	unsigned long flags;

	UK_ASSERT(state == POSIX_THREAD_EXITED ||
		  state == POSIX_THREAD_KILLED);

	UK_ASSERT(pthread);
	UK_ASSERT(pthread->state != POSIX_THREAD_EXITED &&
		  pthread->state != POSIX_THREAD_KILLED);

	pprocess = pthread->process;
	UK_ASSERT(pprocess);
	UK_ASSERT(pprocess->state == POSIX_PROCESS_RUNNING);

	uk_pr_debug("pid %d: exit tid %d\n", pprocess->pid, pthread->tid);

	flags = uk_smp_lock(&tid_lock);
	pthread->state = state;
	uk_smp_unlock(&tid_lock, flags);

	/* Raise event */
	event_data.thread = pthread->thread;
	event_data.tid = pthread->tid;
	pprocess_raise_ptexit_event(&event_data);

	/* Wake up parent if it was blocking on vfork for this child */
	pthread_return_vfork_stack(pthread);

	if (pprocess_release_pthread(pthread))
		pprocess_exit(pprocess, POSIX_PROCESS_EXITED, exit_status);
}

static bool pprocess_peer_gone(struct posix_process *p,
			       struct uk_thread *other)
{
	struct posix_thread *pt;
	unsigned long flags = uk_smp_lock(&tid_lock);
	bool found = false;

	uk_list_for_each_entry(pt, &p->threads, thread_list_entry) {
		if (pt->thread == other) {
			found = true;
			break;
		}
	}
	uk_smp_unlock(&tid_lock, flags);
	return !found;
}

/* Never keep an iterator or the registry lock across a wait. A
 * thread already leaving on its own runs its own termination table.
 */
void pprocess_stop_peers(struct posix_process *p)
{
	struct uk_thread *self = uk_thread_current();

	for (;;) {
		struct posix_thread *pt;
		struct uk_thread *other = NULL;
		unsigned long flags = uk_smp_lock(&tid_lock);

		uk_list_for_each_entry(pt, &p->threads, thread_list_entry) {
			if (pt->thread != self) {
				other = pt->thread;
				uk_thread_get(other);
				break;
			}
		}
		uk_smp_unlock(&tid_lock, flags);
		if (!other)
			return;
		if (__atomic_load_n(&other->sched, __ATOMIC_ACQUIRE))
			uk_sched_thread_terminate(other);
		if (!pprocess_peer_gone(p, other)) {
			if (!uk_lcpu_irqs_disabled())
				uk_waitq_wait_event(&p->peer_waitq,
						    pprocess_peer_gone(p,
								       other));
			else
				uk_arch_spinwait();
		}
		uk_thread_put(other);
	}
}

void pprocess_exit(struct posix_process *pprocess,
		   enum posix_process_state state,
		   int exit_status)
{
	struct posix_process_ppexit_event_data event_data;
	struct posix_process *parent_process;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	__u64 exit_signal = 0;
#endif
	struct posix_thread *pt;
	__bool nowait = false;
	int ret __maybe_unused;
	int init __maybe_unused;
	unsigned long flags;

	UK_ASSERT(state == POSIX_PROCESS_EXITED ||
		  state == POSIX_PROCESS_KILLED);

	UK_ASSERT(pprocess);
	init = pprocess->pid == UK_PID_INIT;

	flags = uk_smp_lock(&tid_lock);
	if (pprocess->exiting || pprocess->state != POSIX_PROCESS_RUNNING) {
		uk_smp_unlock(&tid_lock, flags);
		return;
	}
	if (pprocess->exec_owner && pprocess->exec_owner != uk_thread_current()) {
		if (!pprocess->exit_pending) {
			pprocess->pending_state = state;
			pprocess->pending_status = exit_status;
			pprocess->exit_pending = true;
		}
		uk_smp_unlock(&tid_lock, flags);
		return;
	}
	pprocess->exec_owner = NULL;
	pprocess->exiting = true;
	uk_smp_unlock(&tid_lock, flags);
	pprocess_wait_vfork(pprocess);

	uk_pr_debug("pid %d: exit process\n", pprocess->pid);

	/* Terminate pthreads.
	 *
	 * This must happen before we unblock wait(), so that threads
	 * have already been released when we reap the process.
	 */
	pprocess_stop_peers(pprocess);
	pt = uk_pthread_current();
	if (pt && pt->process == pprocess)
		pprocess_exit_pthread(pt, PP2PT_EXIT_STATE(state), exit_status);

	/* ---> No ops at the posix level on behalf of the current <---
	 * ---> thread from this point                             <---
	 */
	UK_ASSERT(uk_list_empty(&pprocess->threads));

	if (pprocess->native_root) {
		uk_thread_flags_set(pprocess->native_root, UK_THREADF_GROUP_DEAD);
		uk_thread_put(pprocess->native_root);
		pprocess->native_root = NULL;
	}

	/* Update process state & exit_status*/
	if (state == POSIX_PROCESS_EXITED)
		pprocess->exit_status = exit_status & 0xff;
	else /* POSIX_PROCESS_KILLED */
		pprocess->exit_status = exit_status;
	/* Notify handlers */
	event_data.pid = pprocess->pid;
	pprocess_raise_ppexit_event(&event_data);

	/* Publish a reapable state only after the callbacks finish. A waiter
	 * may free the descriptor as soon as the registry lock is released.
	 */
	flags = uk_smp_lock(&tid_lock);
	pprocess_reparent_children(pprocess);
	pprocess->state = state;
	parent_process = pprocess->parent;
	if (parent_process)
		pprocess_get(parent_process);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	if (parent_process) {
		exit_signal = pprocess->exit_signal;
		nowait = exit_disposition(parent_process, &exit_signal);
	}
#endif
	if (nowait)
		pprocess_unlink_locked(pprocess);
	pprocess_get(pprocess);
	uk_smp_unlock(&tid_lock, flags);
	uk_semaphore_up(&pprocess->exit_semaphore);
	if (parent_process) {
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
		if (exit_signal) {
			ret = pprocess_signal_notify_parent(parent_process,
					(int)exit_signal, pprocess->pid);
			if (ret < 0)
				uk_pr_warn("pid %d: parent notification failed (%d)\n",
					   pprocess->pid, ret);
		}
#endif
		pprocess_wake_waiters(parent_process);
		pprocess_put(parent_process);
	}
	if (nowait)
		pprocess_put(pprocess);
	pprocess_put(pprocess);
#if CONFIG_LIBUKBOOT_MAINTHREAD && !CONFIG_LIBUKBOOT_MAINTHREAD_NOHALT
	if (init)
		uk_boot_shutdown_req(UK_PM_SHUTDOWN_OP_SYSHALT);
#endif
}

/* NOTE: The man pages of _exit(2) say:
 *       "In glibc up to version 2.3, the _exit() wrapper function invoked
 *        the kernel system call of the same name.  Since glibc 2.3, the
 *        wrapper function invokes exit_group(2), in order to terminate all
 *        of the threads in a process.
 *        The raw _exit() system call terminates only the calling thread,
 *        and actions such as reparenting child processes or sending
 *        SIGCHLD to the parent process are performed only if this is the
 *        last thread in the thread group."
 */
UK_LLSYSCALL_R_DEFINE(int, exit, int, status)
{
	struct posix_thread *this_pthread;
	struct uk_thread *this_thread;

	this_thread = uk_thread_current();
	this_pthread = uk_pthread_of(this_thread);

	UK_ASSERT(this_pthread);
	UK_ASSERT(this_pthread->process);

	this_pthread->exit_status = status;
	uk_sched_thread_exit();
}

UK_LLSYSCALL_R_DEFINE(int, exit_group, int, status)
{
	struct posix_process *pprocess;

	pprocess = uk_pprocess_current();
	UK_ASSERT(pprocess);

	pprocess_exit(pprocess, POSIX_PROCESS_EXITED, status);
	uk_sched_thread_exit();
}
#else /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
__noreturn void pprocess_exit_stub(int status)
{
	if (pprocess_thread_main) {
		pprocess_exit_status = status;
		uk_sched_thread_exit(); /* noreturn */
	}

	UK_CRASH("Invalid system configuration:\n"
		 "Process support without multithreading does not support _exit() / exit_group()\n"
		 "Select LIBPOSIX_PROCESS_MULTITHREADING, or at minimum LIBUKBOOT_MAINTHREAD\n");
}

UK_LLSYSCALL_R_DEFINE(int, exit, int, status)
{
	pprocess_exit_stub(status);
	UK_BUG(); /* noreturn */
}

UK_LLSYSCALL_R_DEFINE(int, exit_group, int, status)
{
	pprocess_exit_stub(status);
	UK_BUG(); /* noreturn */
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

#if UK_LIBC_SYSCALLS
__noreturn void exit(int status)
{
	/* According to _exit(2): "Since glibc 2.3, the wrapper function invokes
	 * exit_group(2), in order to terminate all of the threads in a
	 * process."
	 */
	uk_syscall_e_exit_group(status);
	UK_BUG(); /* noreturn */
}

__noreturn void exit_group(int status)
{
	uk_syscall_e_exit_group(status);
	UK_BUG(); /* noreturn */
}
#endif /* UK_LIBC_SYSCALLS */
