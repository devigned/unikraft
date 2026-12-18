/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <uk/alloc.h>
#include <uk/process.h>
#include <uk/refcount.h>
#include <uk/vmem.h>
#include "process.h"

struct process_mmap_owner {
	struct uk_vma_owner vma_head;
	__atomic references;
#if CONFIG_UKPLAT_SMP_SYNC
	__u64 cpumask;
#endif
};
UK_CTASSERT(__offsetof(struct process_mmap_owner, vma_head) == 0);

#if CONFIG_UKPLAT_SMP_SYNC
static inline void owner_note_cpu(struct process_mmap_owner *owner,
				  unsigned int cpu)
{
	__u64 bit;

	if (!owner || cpu >= 64)
		return;
	bit = 1ULL << cpu;
	if ((__atomic_load_n(&owner->cpumask, __ATOMIC_RELAXED) & bit) != bit)
		__atomic_fetch_or(&owner->cpumask, bit, __ATOMIC_SEQ_CST);
}

__u64 uk_process_mmap_owner_cpumask(const void *owner)
{
	const struct process_mmap_owner *o = owner;

	if (!o)
		return ~0ULL;
	return __atomic_load_n(&o->cpumask, __ATOMIC_SEQ_CST);
}

void uk_process_note_thread_cpu(struct uk_thread *t, unsigned int cpu)
{
	struct posix_thread *pt = uk_pthread_of(t);

	if (!pt)
		return;
	owner_note_cpu(__atomic_load_n(&pt->mmap_exec_owner, __ATOMIC_ACQUIRE),
		       cpu);
	if (pt->process)
		owner_note_cpu(__atomic_load_n(&pt->process->mmap_owner,
					       __ATOMIC_ACQUIRE), cpu);
}

void uk_process_reset_thread_cpumask(struct uk_thread *t, unsigned int cpu)
{
	struct posix_thread *pt = uk_pthread_of(t);
	struct process_mmap_owner *owner;

	if (!pt || !pt->process || cpu >= 64)
		return;
	owner = __atomic_load_n(&pt->process->mmap_owner, __ATOMIC_ACQUIRE);
	if (owner && uk_refcount_read(&owner->references) == 1)
		__atomic_store_n(&owner->cpumask, 1ULL << cpu,
				 __ATOMIC_SEQ_CST);
}
#endif

static struct process_mmap_owner *owner_new(void)
{
	struct process_mmap_owner *owner;

	owner = uk_malloc(uk_alloc_get_default(), sizeof(*owner));
	if (owner) {
		UK_INIT_LIST_HEAD(&owner->vma_head.vmas);
		uk_refcount_init(&owner->references, 1);
#if CONFIG_UKPLAT_SMP_SYNC
		owner->cpumask = 1ULL << uk_sched_cpu_idx();
#endif
	}
	return owner;
}

static void owner_put(struct process_mmap_owner *owner)
{
	if (!owner || !uk_refcount_release(&owner->references))
		return;
	uk_vma_unmap_owner(uk_vas_get_active(), owner);
	uk_free(uk_alloc_get_default(), owner);
}

/* The ELF loader maps the new image before exec commits, under an owner
 * of the exec'ing thread's own: the process's other threads go on mapping
 * into the old image until they are terminated.
 */
const void *uk_process_mmap_owner(void)
{
	struct posix_thread *thread = uk_pthread_current();

	if (!thread)
		return __NULL;
	if (thread->mmap_exec_owner)
		return thread->mmap_exec_owner;
	return thread->process->mmap_owner;
}

static int memory_clone(void *arg)
{
	struct posix_process_clone_event_data *event = arg;
	struct posix_process *process = pid2pprocess(event->pid);
	struct posix_thread *parent = __NULL;

	if (event->cl_args->flags & CLONE_THREAD)
		return UK_EVENT_HANDLED_CONT;
	/* A process started by no process's thread (the init process)
	 * owns its mappings alone
	 */
	if (event->parent)
		parent = uk_pthread_of(event->parent);
	if (parent) {
		process->mmap_owner = parent->process->mmap_owner;
		UK_ASSERT(process->mmap_owner);
		uk_refcount_acquire(&process->mmap_owner->references);
#if CONFIG_UKPLAT_SMP_SYNC
		owner_note_cpu(process->mmap_owner, uk_sched_cpu_idx());
#endif
	} else {
		process->mmap_owner = owner_new();
		if (!process->mmap_owner)
			return -ENOMEM;
	}
	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_CLONE_HANDLER(0, memory_clone);

static int memory_exit(void *arg)
{
	struct posix_process_ppexit_event_data *event = arg;
	struct posix_process *process = pid2pprocess(event->pid);
	struct process_mmap_owner *owner = process->mmap_owner;

	__atomic_store_n(&process->mmap_owner, __NULL, __ATOMIC_RELEASE);
	owner_put(owner);
	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_PPEXIT_HANDLER(memory_exit);

/* The image a thread's execve() was loading goes when the exec fails,
 * and when the thread ends before the exec completes (another thread's
 * exit_group(), a signal).
 */
static void exec_owner_drop(struct posix_thread *thread)
{
	struct process_mmap_owner *owner = thread->mmap_exec_owner;

	__atomic_store_n(&thread->mmap_exec_owner, __NULL, __ATOMIC_RELEASE);
	owner_put(owner);
}

#if CONFIG_UKPLAT_SMP_SYNC && CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && \
    CONFIG_LIBPOSIX_MMAP
static void mmap_hold(struct uk_thread *t, struct posix_thread *thread)
{
	struct process_mmap_owner *owner = thread->process->mmap_owner;
	struct clone_release *release = pprocess_clone_release(t);

	if (!owner || !release || release->owner)
		return;
	uk_refcount_acquire(&owner->references);
	release->owner = owner;
}

void pprocess_mmap_note_cpu(struct process_mmap_owner *owner, unsigned int cpu)
{
	owner_note_cpu(owner, cpu);
}

void pprocess_mmap_drop(struct process_mmap_owner *owner)
{
	owner_put(owner);
}
#endif

static int memory_thread_exit(void *arg)
{
	struct posix_process_ptexit_event_data *event = arg;
	struct posix_thread *thread;

	thread = uk_pthread_of(event->thread);
	UK_ASSERT(thread);
#if CONFIG_UKPLAT_SMP_SYNC && CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && \
    CONFIG_LIBPOSIX_MMAP
	uk_process_note_thread_cpu(event->thread, uk_sched_cpu_idx());
	if (thread->process && thread->process->mmap_owner)
		__atomic_fetch_or(&event->thread->cpu_seen,
				  uk_process_mmap_owner_cpumask(
					  thread->process->mmap_owner),
				  __ATOMIC_SEQ_CST);
	mmap_hold(event->thread, thread);
#endif
	exec_owner_drop(thread);
	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_PTEXIT_HANDLER(memory_thread_exit);

int uk_process_mmap_exec_begin(void)
{
	struct posix_thread *thread = uk_pthread_current();
	struct process_mmap_owner *owner;

	UK_ASSERT(thread && !thread->mmap_exec_owner);
	owner = owner_new();
	__atomic_store_n(&thread->mmap_exec_owner, owner, __ATOMIC_RELEASE);
	return owner ? 0 : -ENOMEM;
}

void uk_process_mmap_exec_commit(void)
{
	struct posix_thread *thread = uk_pthread_current();
	struct posix_process *process = thread->process;
	struct process_mmap_owner *old = process->mmap_owner;
	struct process_mmap_owner *next = thread->mmap_exec_owner;

	UK_ASSERT(next);
#if CONFIG_UKPLAT_SMP_SYNC
	owner_note_cpu(next, uk_sched_cpu_idx());
#endif
	__atomic_store_n(&process->mmap_owner, next, __ATOMIC_RELEASE);
	__atomic_store_n(&thread->mmap_exec_owner, __NULL, __ATOMIC_RELEASE);
	owner_put(old);
}

void uk_process_mmap_exec_abort(void)
{
	exec_owner_drop(uk_pthread_current());
}
