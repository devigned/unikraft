/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/binfmt.h>
#include <uk/config.h>
#include <uk/event.h>
#include <uk/essentials.h>
#include <uk/plat/config.h>
#include <uk/process.h>
#include <uk/syscall.h>
#include <uk/sched.h>
#include <uk/thread.h>
#if CONFIG_UKPLAT_SMP_SYNC
#include <uk/lcpu.h>
#include <uk/plat/smp.h>
#endif
#if CONFIG_LIBUKVMEM && CONFIG_LIBUKALLOCSTACK_PAGE_GUARDS
#include <uk/paging.h>
#include <uk/vmem.h>
#include <uk/vmem/vma_types.h>
#endif

#include "process.h"

void execve_arch_execenv_init(struct ukarch_execenv *execenv_new,
			      struct ukarch_execenv *execenv,
			      __uptr ip, __uptr sp);

/* arg0: execenv_new, arg1: stack_old */
static void __noreturn execve_ctx_switch(long arg0, long arg1)
{
	struct ukarch_execenv *execenv_new;
	struct posix_thread *pthread;
	struct uk_thread *this_thread;
	void *stack_old;
#if CONFIG_UKPLAT_SMP_SYNC
	int from_vfork;
#endif

	execenv_new = (struct ukarch_execenv *)arg0;
	stack_old = (void *)arg1;

	this_thread = uk_thread_current();
	UK_ASSERT(this_thread);

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

#if CONFIG_UKPLAT_SMP_SYNC
	from_vfork = uk_thread_is_pinned(this_thread) && !stack_old;
	/* Switched onto stack_new: release any vfork pin and borrowed stack. */
	if (from_vfork)
		uk_thread_unpin(this_thread);
#else
	/* Switched onto stack_new: release any vfork pin and borrowed stack. */
	uk_thread_unpin(this_thread);
#endif
	pthread_return_vfork_stack(pthread);
	if (stack_old)
		uk_free(this_thread->_mem.stack_a, stack_old);
	pprocess_end_exec(pthread->process);
#if CONFIG_UKPLAT_SMP_SYNC
	if (from_vfork && ukplat_smp_count() > 1 && !uk_lcpu_irqs_disabled()) {
		unsigned int me = uk_sched_cpu_idx();
		unsigned int target = uk_sched_cpu_next();

		if (target == me)
			target = (me + 1) % ukplat_smp_count();
		if (target != me && uk_sched_cpu_is_ready(target))
			uk_sched_migrate_self_exec(target);
		else
			uk_sched_yield();
	}
#endif

	uk_pr_debug("Switching context\n");
	ukarch_execenv_load((long)execenv_new);
}

/* Prepare process for executing new context. For a complete list see
 * "Effect on process attributes" in execve(2).
 */
UK_SYSCALL_R_E_DEFINE(int, execve, const char *, pathname,
		      char *const *, argv,
		      char *const *, envp)
{
	struct posix_process_execve_event_data event_data;
	struct uk_binfmt_loader_args loader_args = { 0 };
	struct ukarch_execenv *execenv_new;
	struct uk_alloc *stack_a;
	struct uk_thread *this_thread;
	struct ukarch_ctx ctx_old;
	void *stack_old;
	void *stack_new;
	int rc = 0;

	/* Linux deviates from POSIX by treating NULL pointers to
	 * argv / envp equivalently to passing a list with a single
	 * NULL element. Preserve this behavior for compatibiltiy
	 * and treat NULL pointers as valid.
	 */
	UK_ASSERT(pathname);

#if CONFIG_HYPERLIGHT_SMP && !CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL && \
	!CONFIG_ARCH_ARM_64
	/* On x86-64, multi-vCPU partitions have no Linux syscall entry
	 * unless the image exports the host's CPL0 one; arm64 traps
	 * svc #0 through VBAR_EL1 natively.
	 */
	loader_args.native_only = ukplat_smp_count() > 1;
#endif
	this_thread = uk_thread_current();
	UK_ASSERT(this_thread);

	/* The other threads end with the old image (pprocess_cleanup()), and
	 * not one may be lending its stack to a running vfork child.  Wait
	 * for that here, before anything of the image is replaced: the wait
	 * lets them run.
	 */
	rc = pprocess_begin_exec(uk_pprocess_current());
	if (rc)
		return rc;

	loader_args.argv = (const char **)argv;
	loader_args.envp = (const char **)envp;
	loader_args.pathname = (char *)pathname;
	loader_args.loader = NULL;
	loader_args.user = NULL;

	/* Assume that if argv is set the caller follows the convention */
	loader_args.progname = (argv && argv[0]) ? argv[0] : "<null>";

	/* Assign the default allocator to the loader. This will be used
	 * to allocate memory for the executable image.
	 */
	loader_args.alloc = uk_alloc_get_default();

	/* Allocate a new stack. Even if we don't come from vfork we
	 * can't operate on the current thread's stack without either
	 * corrupting it or wasting space.
	 */
#if CONFIG_LIBPOSIX_PROCESS_EXECVE_STACK_SIZE_PAGES
#define EXECVE_RAW_STACK_SIZE \
	((__sz)CONFIG_LIBPOSIX_PROCESS_EXECVE_STACK_SIZE_PAGES * __PAGE_SIZE)
#else
#define EXECVE_RAW_STACK_SIZE ((__sz)STACK_SIZE)
#endif
#if CONFIG_LIBUKVMEM && CONFIG_LIBUKALLOCSTACK_PAGE_GUARDS && \
	defined(UK_PAGING_PAGE_LARGE_SHIFT)
	const __sz exec_stack_size =
		(EXECVE_RAW_STACK_SIZE >=
		 ((__sz)1UL << UK_PAGING_PAGE_LARGE_SHIFT)) ?
		(EXECVE_RAW_STACK_SIZE - UK_VMA_STACK_GUARDS_SIZE) :
		EXECVE_RAW_STACK_SIZE;
#else
	const __sz exec_stack_size = EXECVE_RAW_STACK_SIZE;
#endif
	/* A thread made by clone() got its stack from its caller and has
	 * no stack allocator: the new stack comes from the scheduler's.
	 */
	stack_a = this_thread->_mem.stack_a;
	if (!stack_a)
		stack_a = uk_sched_current()->a_stack;
	stack_new = uk_malloc(stack_a, exec_stack_size);
	if (unlikely(!stack_new)) {
		uk_pr_err("Could not allocate stack\n");
		pprocess_end_exec(uk_pprocess_current());
		return -ENOMEM;
	}

	loader_args.stack_size = exec_stack_size;
	loader_args.ctx.sp = ukarch_gen_sp((__uptr)stack_new,
					   loader_args.stack_size);

	uk_pr_debug("%s: New stack at %p - %p, stack pointer: %p\n",
		    loader_args.progname, stack_new,
		    (void *)((uintptr_t)stack_new + loader_args.stack_size),
		    (void *)loader_args.ctx.sp);

	/* Make room for the new execenv (context) to restore. Normally we
	 * would use the aux stack for this, and since this function is a
	 * noreturn we could even ovewrite the current auxsp frame. But
	 * just in case one day this is called outside the syscall context
	 * using the aux stack could corrupt the state of a syscall or the
	 * deferred exception handler. Avoid that by pushing instead into
	 * the newly allocated stack.
	 */
	loader_args.ctx.sp = ALIGN_DOWN(loader_args.ctx.sp,
					UKARCH_EXECENV_END_ALIGN);
	loader_args.ctx.sp -= UKARCH_EXECENV_SIZE;
	execenv_new = (struct ukarch_execenv *)loader_args.ctx.sp;

	/* Load executable */
#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && CONFIG_LIBPOSIX_MMAP
	rc = uk_process_mmap_exec_begin();
	if (unlikely(rc))
		goto err_free_stack_new;
#endif
	rc = uk_binfmt_load(&loader_args);
	if (unlikely(rc)) {
		uk_pr_err("%s: Unable to load (%d)\n", pathname, rc);
		goto err_abort_image;
	}

	/* Do arch-specific context (execenv) initialization */
	execve_arch_execenv_init(execenv_new, execenv,
				 loader_args.ctx.ip,
				 loader_args.ctx.sp);

	/* Prepare process for executing new context. First notify posix
	 * libraries that may have registered for the event, then do the
	 * internal cleanup.
	 */
	event_data = (struct posix_process_execve_event_data) {
		.thread = this_thread,
		.tid = ukthread2tid(this_thread),
		.pid = ukthread2pid(this_thread),
	};
	rc = pprocess_raise_execve_event(&event_data);
	if (unlikely(rc < 0)) {
		uk_pr_err("execve event error (%d)\n", rc);
		goto err_abort_image;
	}
	pprocess_stop_peers(uk_pprocess_current());

	/* Prepare switch to the new context.
	 *
	 * Update this thread's ctx and stack. We then need to free the old
	 * stack, and restore the new execenv (context). This needs to happen
	 * on the new stack, to avoid freeing the stack we are currently
	 * operating on, in case we are not on the auxstack. We do both via
	 * a context-switch trampoline that we execute on the new stack.
	 */
	stack_old = this_thread->_mem.stack;
	/* The trampoline frees the old stack (except from init) with the
	 * thread's allocator: a thread without one did not allocate it
	 */
	if (!this_thread->_mem.stack_a)
		stack_old = NULL;
	if (stack_old)
		uk_pr_debug("%s: Old stack at %p\n",
			    loader_args.progname, stack_old);

#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && CONFIG_LIBPOSIX_MMAP
	/* This unmaps the old image, where argv and envp may live: nothing
	 * may read them from here on.
	 */
	uk_process_mmap_exec_commit();
#endif

	this_thread->_mem.stack = stack_new;
	this_thread->_mem.stack_a = stack_a;
	this_thread->ctx = loader_args.ctx;

	ukarch_ctx_init_entry2(&loader_args.ctx,
			       loader_args.ctx.sp,
			       1, /* keep regs */
			       execve_ctx_switch,
			       (long)execenv_new, (long)stack_old);
	ukarch_ctx_switch(&ctx_old, &loader_args.ctx);
	UK_BUG(); /* noreturn */

err_abort_image:
#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && CONFIG_LIBPOSIX_MMAP
	uk_process_mmap_exec_abort();
#endif
err_free_stack_new:
	uk_free(stack_a, stack_new);
	pprocess_end_exec(uk_pprocess_current());

	return rc;
}
