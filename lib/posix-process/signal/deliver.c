/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/arch/ctx.h>
#include <uk/essentials.h>
#include <uk/plat/config.h>
#include <uk/prio.h>
#include <uk/process.h>
#include <uk/syscall.h>

#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#endif /* CONFIG_LIBUKVMEM */

#include "process.h"
#include "sigset.h"
#include "signal.h"
#include "siginfo.h"

static void uk_sigact_term(int __unused sig)
{
	struct posix_thread *thread, *threadn;
	struct posix_process *pprocess;
	__bool unwinding;
	int expected = 0;

	pprocess = uk_pprocess_current();
	UK_ASSERT(pprocess);

	/* This thread is out of its call (it may come from a fault, not a
	 * syscall exit, where the request is cleared): left set, a sibling
	 * here would wait for it as one still unwinding, and it for them.
	 */
	uk_thread_clear_interrupted(uk_thread_current());

	/* The process ends of the first such signal a thread takes.  A
	 * signal other than SIGKILL is dequeued by that thread, so the rest
	 * find it here on their way out (see uk_signal_deliver()) rather
	 * than going back to the program.
	 */
	if (__atomic_compare_exchange_n(&pprocess->term_signal, &expected, sig,
					0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		/* Not decided when sent (an out-of-memory fault, a signal
		 * left pending): the others are to leave their calls too
		 */
		pprocess_signal_interrupt(pprocess);
	}

	/* Let the threads interrupted for this signal (see
	 * pprocess_signal_interrupt()) that can run leave their system calls
	 * first: ended where they wait, they would keep what their calls
	 * hold.  Each clears its flag on the way out and comes here too.
	 * Threads blocked where an interrupt does not reach are ended where
	 * they are, as before.
	 */
	do {
		unsigned long flags = uk_smp_lock(&tid_lock);

		unwinding = false;
		uk_pprocess_foreach_pthread(pprocess, thread, threadn) {
			struct uk_thread *t = thread->thread;

			if (t && t != uk_thread_current() &&
			    uk_thread_is_interrupted(t) &&
			    uk_thread_is_runnable(t))
				unwinding = true;
		}
		uk_smp_unlock(&tid_lock, flags);
		if (unwinding)
			uk_sched_yield();
	} while (unwinding && pprocess->state == POSIX_PROCESS_RUNNING);

	/* Another thread ended the process while this one waited */
	if (pprocess->state != POSIX_PROCESS_RUNNING)
		uk_sched_thread_exit();

	uk_pr_info("pid: %d terminated by signal\n", pprocess->pid);

	pprocess_exit(pprocess, POSIX_PROCESS_KILLED,
		      __atomic_load_n(&pprocess->term_signal, __ATOMIC_ACQUIRE));
	uk_sched_thread_exit(); /* noreturn */
}

static void uk_sigact_ign(int __unused sig)
{
	UK_BUG(); /* We should never reach this point */
}

static void uk_sigact_core(int __unused sig)
{
	uk_pr_warn("%d: SIG_CORE not supported, falling back to SIG_TERM\n",
		   sig);
	uk_sigact_term(sig);
}

static void uk_sigact_stop(int __unused sig)
{
	uk_pr_warn("SIG_STOP not supported\n");
}

static void uk_sigact_cont(int __unused sig)
{
	uk_pr_warn("SIG_CONT not supported\n");
}

bool pprocess_signal_is_deliverable(struct posix_thread *pthread, int signum)
{
	struct posix_process *proc;

	UK_ASSERT(pthread);
	UK_ASSERT(signum);

	proc = pthread->process;
	UK_ASSERT(proc);

	return (!IS_MASKED(pthread, signum) && !IS_IGNORED(proc, signum));
}

/* The program's stack pointer is on the alternate stack: Linux's test */
static inline __bool sp_on_altstack(const stack_t *altstack, __uptr sp)
{
	return altstack->ss_sp && !(altstack->ss_flags & SS_DISABLE) &&
	       sp > (__uptr)altstack->ss_sp &&
	       sp - (__uptr)altstack->ss_sp <= altstack->ss_size;
}

__bool pprocess_signal_on_altstack(struct posix_thread *pthread, __uptr sp)
{
	return sp_on_altstack(&pthread->signal->altstack, sp);
}

/* Have the calling thread enter the handler of @sig when it goes back to
 * the program, as Linux does: the context it would have gone back to
 * (@execenv, a system call's or a fault's) is saved in a frame on the
 * program's stack, and @execenv is set to start the handler there. The
 * handler returns through rt_sigreturn(), which loads that context again;
 * one that leaves another way (siglongjmp(), setcontext()) leaves nothing
 * of it behind in the kernel. @old_mask: the mask to go back to, which
 * the caller replaced already with the handler's.
 */
static void handle_self(struct uk_signal *sig, const struct kern_sigaction *ks,
			struct ukarch_execenv *execenv,
			const uk_sigset_t *old_mask)
{
	struct posix_thread *pthread;
	stack_t *altstack;
	stack_t uc_stack;
	void *restorer;
	__uptr sp, top, lo;

	UK_ASSERT(sig);
	UK_ASSERT(ks);
	UK_ASSERT(execenv);

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

	altstack = &pthread->signal->altstack;

	sp = uk_lcpu_regs_get(execenv->regs, SP);

	uk_pr_debug("tid %d handling signal %d, handler: 0x%lx, flags: 0x%lx\n",
		    uk_sys_gettid(), sig->siginfo.si_signo,
		    (__u64)ks->ks_handler,
		    ks->ks_flags);

	/* What the handler is told of the alternate stack (uc_stack), and
	 * where its frame goes: an SA_ONSTACK handler runs at the top of the
	 * alternate stack if there is one and the program is not on it
	 * already; else below the stack pointer, past the red zone. Whether
	 * the program is on the alternate stack is told by its stack
	 * pointer, as on Linux: a handler that leaves it without returning
	 * leaves nothing to undo.
	 */
	if (altstack->ss_sp && !(altstack->ss_flags & SS_DISABLE)) {
		uc_stack = *altstack;
		uc_stack.ss_flags = sp_on_altstack(altstack, sp) ?
				    SS_ONSTACK : 0;
	} else {
		uc_stack = (stack_t){ .ss_flags = SS_DISABLE };
	}

	/* On the alternate stack, the frame must fit in it, as on Linux */
	lo = 0;
	if ((ks->ks_flags & SA_ONSTACK) && !uc_stack.ss_flags) {
		top = (__uptr)altstack->ss_sp + altstack->ss_size;
		lo = (__uptr)altstack->ss_sp;
		uk_pr_debug("Using altstack, ss_sp: 0x%lx, ss_size: 0x%lx\n",
			    (__u64)altstack->ss_sp, altstack->ss_size);
	} else {
		top = sp - PPROCESS_SIGNAL_REDZONE;
		if (uc_stack.ss_flags == SS_ONSTACK)
			lo = (__uptr)altstack->ss_sp;
		uk_pr_debug("Using the application stack @ 0x%lx\n", top);
	}

	restorer = (ks->ks_flags & SA_RESTORER) && ks->ks_restorer ?
		   (void *)ks->ks_restorer : (void *)pprocess_signal_restorer;

	/* No room: the process ends of a SIGSEGV, as Linux's does */
	if (unlikely(pprocess_signal_arch_frame_push(execenv, top, lo,
						     &sig->siginfo,
						     ks->ks_handler, restorer,
						     old_mask, &uc_stack))) {
		uk_pr_err("tid %d: no room on the alternate stack for the frame of signal %d\n",
			  uk_sys_gettid(), sig->siginfo.si_signo);
		uk_sigact_core(SIGSEGV);
	}
}

/* Deliver a signal to the calling thread. The caller must check that the
 * signal is not masked by the handling thread or ignored by the process or
 * its default disposition. @suspended: the mask sigsuspend() replaced, if
 * this is its way out, else NULL; the first handler's frame takes it as the
 * mask to go back to, and it is then set to NULL.
 */
static void do_deliver(struct posix_thread *pthread, struct uk_signal *sig,
		       struct ukarch_execenv *execenv,
		       const uk_sigset_t **suspended)
{
	struct kern_sigaction action;
	struct posix_process *pproc;
	uk_sigset_t old_mask, new_mask;
	int signum;

	UK_ASSERT(sig && sig->siginfo.si_signo);
	UK_ASSERT(pthread);
	UK_ASSERT(pthread == uk_pthread_current());

	pproc = pthread->process;
	UK_ASSERT(pproc);

	signum = sig->siginfo.si_signo;
	action = pprocess_sigaction_get(pproc, signum, true);
	if (action.ks_handler == SIG_IGN ||
	    (action.ks_handler == SIG_DFL && signum < SIGRTMIN &&
	     (UK_BIT(signum) & SIGACT_IGN_MASK)))
		return;

	/* Execute the default action if a signal handler is not defined */
	if (action.ks_handler == SIG_DFL) {
		/* Standard signals: Invoke signal-specific default action */
		if (signum < SIGRTMIN) {
			if (UK_BIT(signum) & SIGACT_CORE_MASK)
				uk_sigact_core(signum);
			else if (UK_BIT(signum) & SIGACT_TERM_MASK)
				uk_sigact_term(signum);
			else if (UK_BIT(signum) & SIGACT_STOP_MASK)
				uk_sigact_stop(signum);
			else if (UK_BIT(signum) & SIGACT_CONT_MASK)
				uk_sigact_cont(signum);
			else if (UK_BIT(signum) & SIGACT_IGN_MASK)
				uk_sigact_ign(signum);
			else
				UK_BUG();
		} else {
			/* Real-time signals: SIG_TERM by default */
			uk_sigact_term(signum);
		}
		return;
	}

	/* The mask the handler's frame goes back to; the handler runs with
	 * the sigaction's added, and its own signal unless SA_NODEFER.
	 * rt_sigreturn() puts the former back.
	 */
	if (suspended && *suspended) {
		old_mask = **suspended;
		*suspended = __NULL;
	} else {
		old_mask = __atomic_load_n(&pthread->signal->mask,
					   __ATOMIC_ACQUIRE);
	}
	new_mask = old_mask | action.ks_mask;
	if (!(action.ks_flags & SA_NODEFER))
		uk_sigaddset(&new_mask, signum);
	uk_sigdelset(&new_mask, SIGKILL);
	uk_sigdelset(&new_mask, SIGSTOP);
	__atomic_store_n(&pthread->signal->mask, new_mask, __ATOMIC_RELEASE);

	handle_self(sig, &action, execenv, &old_mask);
}

/* Deliver pending signals of a given process: each to this thread, if no
 * other thread is to take it (see below). One of each number at most: a
 * handler's frame masks its signal (unless SA_NODEFER), and the next is
 * delivered once it returns, on the way out of its rt_sigreturn(), as on
 * Linux. Handlers for several numbers are entered one inside the other,
 * the last one delivered first.
 */
static int deliver_pending_proc(struct posix_process *proc,
				struct ukarch_execenv *execenv,
				const uk_sigset_t **suspended)
{
	struct posix_thread *this_thread;
	struct uk_signal *sig;
	uk_sigset_t pend;
	int handled_cnt = 0;
	int signum;

	UK_ASSERT(proc);
	UK_ASSERT(execenv);

	this_thread = uk_pthread_current();
	UK_ASSERT(this_thread);

	pend = __atomic_load_n(&proc->signal->sigqueue.pending,
			       __ATOMIC_ACQUIRE) &
	       ~__atomic_load_n(&this_thread->signal->mask, __ATOMIC_ACQUIRE);
	if (likely(!pend))
		return 0;

	while (pend) {
		signum = __builtin_ctzl(pend) + 1;
		pend &= pend - 1;
		if (unlikely(signum >= SIG_ARRAY_COUNT))
			break;
		/* Only the current thread owns execenv. Leave a masked
		 * process signal pending for another eligible thread.
		 */
		if (IS_MASKED(this_thread, signum) || IS_IGNORED(proc, signum))
			continue;
		sig = pprocess_signal_dequeue(proc, NULL, signum);
		if (sig) {
			uk_sigset_t rem =
				(signum < (int)(sizeof(uk_sigset_t) * 8)) ?
				(~0UL << signum) : 0UL;

			do_deliver(this_thread, sig, execenv, suspended);
			uk_signal_free(proc->_a, sig);
			handled_cnt++;
			pend = (__atomic_load_n(&proc->signal->sigqueue.pending,
						__ATOMIC_ACQUIRE) &
				~__atomic_load_n(&this_thread->signal->mask,
						 __ATOMIC_ACQUIRE)) & rem;
		}
	}

	return handled_cnt;
}

static int deliver_pending_thread(struct posix_thread *thread,
				  struct ukarch_execenv *execenv,
				  const uk_sigset_t **suspended)
{
	struct posix_process *proc;
	struct uk_signal *sig;
	uk_sigset_t pend;
	int handled = 0;
	int signum;

	proc = thread->process;
	UK_ASSERT(proc);

	pend = __atomic_load_n(&thread->signal->sigqueue.pending,
			       __ATOMIC_ACQUIRE) &
	       ~__atomic_load_n(&thread->signal->mask, __ATOMIC_ACQUIRE);
	if (likely(!pend))
		return 0;

	/* Deliver this thread's signals. SUS requires that RT signals
	 * must be delivered starting from the lowest signal number.
	 * Delivery order of standard signals is undefined. We deliver
	 * all signals in order, one of each number (see above).
	 */
	while (pend) {
		signum = __builtin_ctzl(pend) + 1;
		pend &= pend - 1;
		if (unlikely(signum >= SIG_ARRAY_COUNT))
			break;
		if (!pprocess_signal_is_deliverable(thread, signum))
			continue;

		sig = pprocess_signal_dequeue(proc, thread, signum);
		if (sig) {
			uk_sigset_t rem =
				(signum < (int)(sizeof(uk_sigset_t) * 8)) ?
				(~0UL << signum) : 0UL;

			do_deliver(thread, sig, execenv, suspended);
			uk_signal_free(thread->_a, sig);
			handled++;
			pend = (__atomic_load_n(
					&thread->signal->sigqueue.pending,
					__ATOMIC_ACQUIRE) &
				~__atomic_load_n(&thread->signal->mask,
						 __ATOMIC_ACQUIRE)) & rem;
		}
	}

	return handled;
}

/* Take the mask sigsuspend() replaced, if it is to come back on this way
 * out: into @saved, and the request is spent, so the system calls a
 * handler makes do not put it back from within the handler (which would
 * then return to the suspend mask, kept for good).
 */
static __bool pthread_signal_sigsuspend_take(struct posix_thread *pthread,
					     uk_sigset_t *saved)
{
	if (!pthread || !pthread->signal->sigsuspend_restore)
		return false;
	*saved = pthread->signal->sigsuspend_saved;
	pthread->signal->sigsuspend_restore = false;
	return true;
}

/* Which call a thread is in is what tells whether a signal handler may
 * interrupt it (see pthread_signal_interrupt()).  Only a call from the
 * program: one the kernel makes is part of the call it serves.
 */
static void uk_signal_enter(struct uk_syscall_enter_ctx *enter_ctx)
{
	struct posix_thread *pthread;

	if (!(enter_ctx->flags & UK_SYSCALL_ENTER_CTX_BINARY_SYSCALL))
		return;

	pthread = uk_pthread_current();
	if (unlikely(!pthread))
		return;

	pthread->sys_rret0 = _UK_EXECENV_REGS_GET(enter_ctx->execenv,
						  __syscall_rret0);
	pthread->sys_sp = uk_lcpu_regs_get(enter_ctx->execenv->regs, SP);
	__atomic_store_n(&pthread->sys_restart, false, __ATOMIC_RELAXED);
	{
		long nr = _UK_EXECENV_REGS_GET(enter_ctx->execenv,
					       __syscall_rsyscall);
		struct posix_process *pproc = pthread->process;

		__atomic_store_n(&pthread->sys_nr, nr + 1, __ATOMIC_SEQ_CST);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (pproc && pproc->signal && pthread->signal) {
			uk_sigset_t pend =
				__atomic_load_n(&pproc->signal->sigqueue.pending,
						__ATOMIC_RELAXED) |
				__atomic_load_n(
					&pthread->signal->sigqueue.pending,
					__ATOMIC_RELAXED);
			uk_sigset_t mask =
				__atomic_load_n(&pthread->signal->mask,
						__ATOMIC_RELAXED);

			if (unlikely((pend & ~mask) ||
				     __atomic_load_n(&pproc->term_signal,
						     __ATOMIC_RELAXED)))
				pthread_signal_check_entry(pproc, pthread, nr);
		}
	}
}

uk_syscall_entertab_prio(uk_signal_enter, UK_PRIO_EARLIEST);

static void uk_signal_deliver(struct uk_syscall_exit_ctx *exit_ctx)
{
	struct ukarch_execenv *execenv;
	struct posix_thread *pthread;
	struct posix_process *pproc;
	uk_sigset_t sigsuspend_saved;
	const uk_sigset_t *suspended;
	__bool restart, sigreturn;
	int term_signal;

	UK_ASSERT(exit_ctx);

	execenv = exit_ctx->execenv;

	/* FIXME: This can go away once we eliminate the last syscall made
	 *        by kernel context and pass execenv to syscalls in native
	 *        mode.
	 */
	if (!execenv ||
	    !(exit_ctx->flags & UK_SYSCALL_EXIT_CTX_BINARY_SYSCALL)) {
		/* Nothing is delivered here (a handler is entered by going
		 * back to the program, which a call the kernel makes does
		 * not): a sigsuspend() of the caller's gets its mask back at
		 * once
		 */
		pthread = uk_pthread_current();
		if (pthread_signal_sigsuspend_take(pthread, &sigsuspend_saved))
			__atomic_store_n(&pthread->signal->mask, sigsuspend_saved,
					 __ATOMIC_RELEASE);
		return;
	}

	/* Out of the call it was interrupted in: the request is spent.  Not
	 * before: a call the kernel makes from within it has no execenv, and
	 * must leave the request to the call it is part of.
	 */
	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

	/* A call that a handler's signal interrupted, and that gave up its
	 * wait for it (EINTR; one that had something to return keeps its
	 * result), is made again after the handlers if that signal's was
	 * installed with SA_RESTART and the call is one that restarts.  Out
	 * of the call from here on: a signal sent while a handler runs finds
	 * nothing to interrupt.
	 */
	restart = uk_thread_is_interrupted_signal(uk_thread_current()) &&
		  __atomic_load_n(&pthread->sys_restart, __ATOMIC_ACQUIRE) &&
		  (long)_UK_EXECENV_REGS_GET(execenv, __syscall_rret0) == -EINTR;
	sigreturn = __atomic_load_n(&pthread->sys_nr, __ATOMIC_RELAXED) ==
		    SYS_rt_sigreturn + 1;
	__atomic_store_n(&pthread->sys_nr, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&pthread->sys_restart, false, __ATOMIC_RELAXED);

	uk_thread_clear_interrupted(uk_thread_current());

	pproc = uk_pprocess_current();
	UK_ASSERT(pproc);

	/* If there's SIGKILL pending, kill the process right away */
	if (IS_PENDING(pproc->signal->sigqueue, SIGKILL)) {
		uk_pr_info("SIGKILL tid %d\n", uk_sys_gettid());
		uk_sigact_term(SIGKILL);
		/* We assume that we always call this function
		 * on the running process.
		 */
		UK_BUG();
	}

	/* Its process is ending: so does this thread, not back to the program */
	term_signal = __atomic_load_n(&pproc->term_signal, __ATOMIC_ACQUIRE);
	if (term_signal) {
		uk_sigact_term(term_signal);
		UK_BUG();
	}

	/* SIGSTOP / SIGCONT should have been already ignored by rt_sigaction */
	UK_ASSERT(!IS_PENDING(pproc->signal->sigqueue, SIGSTOP));
	UK_ASSERT(!IS_PENDING(pproc->signal->sigqueue, SIGCONT));

	/* Made again by going back to the call's instruction: a handler's
	 * frame records that, so it is where the handler returns to, as on
	 * Linux
	 */
	if (restart)
		pprocess_signal_arch_restart(execenv, pthread->sys_rret0);

	/* Deliver the pending signals of this process & thread, under the
	 * mask sigsuspend() set, if this is its way out: the first handler's
	 * frame goes back to the one it replaced, or it is put back now if
	 * none runs.
	 */
	suspended = pthread_signal_sigsuspend_take(pthread, &sigsuspend_saved) ?
		    &sigsuspend_saved : __NULL;
	deliver_pending_proc(pproc, execenv, &suspended);
	if (pthread->state == POSIX_THREAD_RUNNING ||
	    pthread->state == POSIX_THREAD_BLOCKED_SIGNAL)
		deliver_pending_thread(pthread, execenv, &suspended);
	if (suspended)
		__atomic_store_n(&pthread->signal->mask, *suspended,
				 __ATOMIC_RELEASE);

	/* The context rt_sigreturn() loaded may have registers the plain
	 * way back from a system call does not restore
	 */
	if (sigreturn)
		exit_ctx->flags |= UK_SYSCALL_EXIT_CTX_LOAD;
}

/* The way back from a handler: the restorer it returns to makes this call
 * on the handler's frame (see handle_self())
 */
UK_LLSYSCALL_R_E_DEFINE(long, rt_sigreturn)
{
	struct posix_thread *pthread;
	uk_sigset_t mask;
	long ret;

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);
	UK_ASSERT(execenv);

	/* A context the CPU cannot go back to: the process ends of a
	 * SIGSEGV, as Linux's does when its own return to it faults
	 */
	if (unlikely(pprocess_signal_arch_frame_pop(execenv, &mask, &ret))) {
		uk_pr_err("tid %d: rt_sigreturn() to a bad context\n",
			  uk_sys_gettid());
		uk_sigact_core(SIGSEGV);
	}

	uk_sigdelset(&mask, SIGKILL);
	uk_sigdelset(&mask, SIGSTOP);
	__atomic_store_n(&pthread->signal->mask, mask, __ATOMIC_RELEASE);

	return ret;
}

uk_syscall_exittab_prio(uk_signal_deliver, UK_PRIO_BEFORE(UK_PRIO_LATEST));

/* SEGV_ACCERR for an address that is mapped but not for this access,
 * SEGV_MAPERR for one that is not mapped, as Linux reports them.
 */
static int sys_error_segv_code(__vaddr_t vaddr __maybe_unused)
{
#if CONFIG_LIBUKVMEM
	struct uk_vas *vas = uk_vas_get_active();

	if (vas && uk_vma_find(vas, vaddr))
		return SEGV_ACCERR;
#endif /* CONFIG_LIBUKVMEM */
	return SEGV_MAPERR;
}

#if CONFIG_ARCH_ARM_64
#ifndef FPE_FLTUNK
#define FPE_FLTUNK 14 /* Linux's: an FP exception of unknown kind */
#endif /* !FPE_FLTUNK */

/* Alignment faults and synchronous external aborts, told apart by ESR */
static void sys_error_siginfo_bus(const struct sys_error_desc *error,
				  siginfo_t *si)
{
	__u64 ec = UK_ARCH_ARM64_ESR_EC_FROM(error->esr);
	__u64 fsc = UK_ARCH_ARM64_ESR_ISS_ABRT_FSC_FROM(
		UK_ARCH_ARM64_ESR_ISS_FROM(error->esr));

	if (ec == UK_ARCH_ARM64_ESR_EL1_EC_SP_ALIGN)
		/* FAR is not the address here: the stack pointer is */
		set_siginfo_fault(SIGBUS, BUS_ADRALN, (void *)error->sp, si);
	else if (ec == UK_ARCH_ARM64_ESR_EL1_EC_PC_ALIGN ||
		 fsc == UK_ARCH_ARM64_ESR_ISS_ABRT_FSC_ALIGN)
		set_siginfo_fault(SIGBUS, BUS_ADRALN, (void *)error->vaddr, si);
	else
		set_siginfo_fault(SIGBUS, BUS_OBJERR, (void *)error->vaddr, si);
}

/* brk, a single step, or a watchpoint */
static void sys_error_siginfo_trap(const struct sys_error_desc *error,
				   siginfo_t *si)
{
	switch (UK_ARCH_ARM64_ESR_EC_FROM(error->esr)) {
	case UK_ARCH_ARM64_ESR_EL1_EC_STEP_EL0:
	case UK_ARCH_ARM64_ESR_EL1_EC_STEP_EL1:
		set_siginfo_fault(SIGTRAP, TRAP_TRACE, (void *)error->pc, si);
		break;
	case UK_ARCH_ARM64_ESR_EL1_EC_WATCHP_EL0:
	case UK_ARCH_ARM64_ESR_EL1_EC_WATCHP_EL1:
		set_siginfo_fault(SIGTRAP, TRAP_HWBKPT, (void *)error->vaddr,
				  si);
		break;
	default:
		set_siginfo_fault(SIGTRAP, TRAP_BRKPT, (void *)error->pc, si);
		break;
	}
}

/* arm64 integer division never traps: a SIGFPE is a trapped FP exception,
 * whose kind the syndrome gives when its TFV bit is set (as Linux decodes
 * it in do_fpsimd_exc()).
 */
static void sys_error_siginfo_fpe(const struct sys_error_desc *error,
				  siginfo_t *si)
{
	__u64 iss = UK_ARCH_ARM64_ESR_ISS_FROM(error->esr);
	int code = FPE_FLTUNK;

	if (UK_ARCH_ARM64_ESR_EC_FROM(error->esr) ==
	    UK_ARCH_ARM64_ESR_EL1_EC_FP64 && (iss & (1UL << 23))) {
		if (iss & (1UL << 0))		/* IOF */
			code = FPE_FLTINV;
		else if (iss & (1UL << 1))	/* DZF */
			code = FPE_FLTDIV;
		else if (iss & (1UL << 2))	/* OFF */
			code = FPE_FLTOVF;
		else if (iss & (1UL << 3))	/* UFF */
			code = FPE_FLTUND;
		else if (iss & (1UL << 4))	/* IXF */
			code = FPE_FLTRES;
	}
	set_siginfo_fault(SIGFPE, code, (void *)error->pc, si);
}
#endif /* CONFIG_ARCH_ARM_64 */

/* The siginfo Linux gives a signal the CPU raised: runtimes read it to tell
 * a fault from a kill(2) (si_code) and where it happened (si_addr), e.g., to
 * turn a null dereference into an exception.
 */
static void sys_error_siginfo(const struct sys_error_desc *error,
			      siginfo_t *si)
{
	switch (error->signum) {
	case SIGSEGV:
		set_siginfo_fault(SIGSEGV, sys_error_segv_code(error->vaddr),
				  (void *)error->vaddr, si);
		break;
#if CONFIG_ARCH_X86_64
	case SIGBUS:
		/* #NP, #SS or #AC: which one is not known here, and CR2 holds
		 * the last page fault's address, not theirs.
		 */
	case SIGTRAP:
		/* int3 or #DB (Linux would say TRAP_TRACE for a single step) */
		set_siginfo_fault(error->signum, SI_KERNEL, __NULL, si);
		break;
	case SIGILL:
		/* #UD */
		set_siginfo_fault(SIGILL, ILL_ILLOPN, (void *)error->pc, si);
		break;
	case SIGFPE:
		/* A divide error: FP exceptions are masked unless enabled */
		set_siginfo_fault(SIGFPE, FPE_INTDIV, (void *)error->pc, si);
		break;
#else /* !CONFIG_ARCH_X86_64 */
	case SIGBUS:
		sys_error_siginfo_bus(error, si);
		break;
	case SIGTRAP:
		sys_error_siginfo_trap(error, si);
		break;
	case SIGILL:
		set_siginfo_fault(SIGILL, ILL_ILLOPC, (void *)error->pc, si);
		break;
	case SIGFPE:
		sys_error_siginfo_fpe(error, si);
		break;
#endif /* !CONFIG_ARCH_X86_64 */
	default:
		set_siginfo_kill(error->signum, si);
		break;
	}
}

/* We land here from the trap handler that executes in exception context.
 * Once we return, the trampoline will pass control back to the application.
 */
void sys_error_handler(struct ukarch_execenv *ee __unused, long arg)
{
	struct ukarch_auxspcb *auxspcb;
	struct sys_error_desc *error;
	struct posix_thread *pthread;
	struct posix_process *pproc;
	struct uk_signal sig = {0};

	/* Now we can enable IRQs */
	uk_lcpu_enable_irq();

	/* Get arg */
	error = (struct sys_error_desc *)arg;
	UK_ASSERT(error);

	/* Switch to uk sysregs */
	auxspcb = ukarch_auxsp_get_cb(error->auxsp);
	uk_lcpu_sysctx_load((struct uk_lcpu_sysctx *)auxspcb->uksysctx);

	/* Derive current process and thread */
	pproc = uk_pprocess_current();
	UK_ASSERT(pproc);

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

	/* If there's a SIGKILL pending, kill the process right away */
	if (IS_PENDING(pproc->signal->sigqueue, SIGKILL)) {
		uk_sigact_term(SIGKILL);
		UK_BUG(); /* noreturn */
	}

	/* Out of memory (see pprocess_signal_pf_handler) */
	if (error->signum == SIGKILL) {
		uk_pr_err("Out of memory: killed process %d (pc 0x%lx, no page for 0x%lx)\n",
			  pproc->pid, error->pc, error->vaddr);
		uk_sigact_term(SIGKILL);
		UK_BUG(); /* noreturn */
	}

	/* If the application masks or ignores this signal, panic.
	 * A general-purpose OS would terminate the application.
	 * Being a unikernel, we treat this as a non-recoverable
	 * error instead.
	 */
	if (!pprocess_signal_is_deliverable(pthread, error->signum))
		goto err_panic;

	if (pprocess_sigaction_get(pproc, error->signum, false).ks_handler == SIG_DFL)
		goto err_panic;

	/* Prepare siginfo */
	sys_error_siginfo(error, &sig.siginfo);

	/* Execute standard delivery path */
	/* Its handler starts when the trampoline goes back to the program
	 * with @ee, and returns to the faulting instruction (or to where it
	 * set its context to) through rt_sigreturn()
	 */
	do_deliver(pthread, &sig, ee, __NULL);

	return;

err_panic:
	/* FIXME: Cascading faulting */
	{
		/* Computed first: KERN_SIGACTION() asserts, and an assertion
		 * inside UK_CRASH's own arguments would not expand.
		 */
		int masked = IS_MASKED(pthread, error->signum);
		int ignored = IS_IGNORED(pproc, error->signum);
		unsigned long handler = (unsigned long)
			pprocess_sigaction_get(pproc, error->signum, false).ks_handler;
		UK_CRASH("Cannot deliver signal %d for pf at 0x%lx: tid %d, pc 0x%lx, sp 0x%lx, masked %d, ignored %d, handler 0x%lx\n",
			 error->signum, error->vaddr, pthread->tid,
			 error->pc, error->sp, masked, ignored, handler);
	}
}
