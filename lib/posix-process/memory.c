/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <string.h>
#include <uk/alloc.h>
#include <uk/falloc.h>
#include <uk/paging.h>
#include <uk/process.h>
#include <uk/refcount.h>
#include <uk/vmem.h>
#include "process.h"

#ifndef MAP_UNINITIALIZED
#define MAP_UNINITIALIZED 0x4000000
#endif
#ifndef MAP_POPULATE
#define MAP_POPULATE 0x8000
#endif

#define OWNER_ANON_CACHE_SLOTS		4U
#define OWNER_ANON_CACHE_MAX_PAGES	16U
#define OWNER_ANON_CACHE_CAP_PAGES	32U
#define OWNER_ANON_CACHE_MIN_FREE_PAGES	256UL

struct owner_anon_slot {
	struct uk_vma *vma;
	__vaddr_t vaddr;
	__sz len;
	unsigned int npages;
	unsigned int present_pages;
	__paddr_t frames[OWNER_ANON_CACHE_MAX_PAGES];
};

struct process_mmap_owner {
	struct uk_vma_owner vma_head;
	__atomic references;
#if CONFIG_UKPLAT_SMP_SYNC
	uk_smp_lock_t lock;
	__u64 cpumask;
	__u64 active_cpumask;
	__u64 leave_flush_seq[CONFIG_UKPLAT_CPU_MAXCOUNT];
#endif
	__u8 multi_threaded;
	__u8 cache_count;
	__u16 cache_pages;
	struct uk_vma *pending_zombie;
	struct owner_anon_slot anon_cache[OWNER_ANON_CACHE_SLOTS];
};
UK_CTASSERT(__offsetof(struct process_mmap_owner, vma_head) == 0);

static void owner_free_slot_frames(struct uk_pagetable *pt,
				   const struct owner_anon_slot *slot,
				   int pt_locked)
{
	unsigned int i;

	if (!pt || !pt->fa)
		return;
	for (i = 0; i < slot->npages; i++) {
		if (slot->frames[i] == UK_PAGING_PADDR_INV)
			continue;
#if CONFIG_UKPLAT_SMP_SYNC
		if (pt_locked) {
			uk_paging_pt_free_frames(pt, slot->frames[i], 1);
			continue;
		}
#else
		(void)pt_locked;
#endif
		pt->fa->ffree(pt->fa, slot->frames[i], 1);
	}
}

static unsigned long owner_evict_vma_locked(struct uk_vas *vas,
					    struct uk_vma *vma)
{
	struct process_mmap_owner *owner =
		(struct process_mmap_owner *)DECONST(void *, vma->owner);
	unsigned long freed = 0;

	if (owner) {
		unsigned int i;

		if (owner->pending_zombie == vma)
			owner->pending_zombie = __NULL;
		for (i = 0; i < owner->cache_count; i++) {
			if (owner->anon_cache[i].vma == vma) {
				struct owner_anon_slot slot =
					owner->anon_cache[i];
				unsigned int last = --owner->cache_count;

				if (i != last)
					owner->anon_cache[i] =
						owner->anon_cache[last];
				UK_ASSERT(owner->cache_pages >=
					  slot.present_pages);
				owner->cache_pages -= slot.present_pages;
				owner_free_slot_frames(vas->pt, &slot, 1);
				freed += slot.present_pages;
				break;
			}
		}
	}
	uk_vma_drop_zombie_locked(vas, vma);
	return freed;
}

void uk_process_mmap_evict_range_locked(struct uk_vas *vas, __vaddr_t vaddr,
					__sz len)
{
	struct uk_vma *vma, *next;
	__vaddr_t vend;

	if (!vas || len == 0 || vaddr > __VADDR_MAX - len)
		return;
	vend = vaddr + len;
	vma = uk_vma_find_mut_locked(vas, vaddr, len);
	while (vma && vma->start < vend) {
		next = (vma->vma_list.next == &vas->vma_list) ?
			__NULL : uk_list_next_entry(vma, vma_list);
		if (vma->end > vaddr && (vma->flags & UK_VMA_FLAG_ZOMBIE))
			(void)owner_evict_vma_locked(vas, vma);
		vma = next;
	}
}

static void owner_purge_cache(struct uk_vas *vas,
			      struct process_mmap_owner *owner)
{
	if (!vas || !owner ||
	    (!__atomic_load_n(&owner->cache_count, __ATOMIC_ACQUIRE) &&
	     !__atomic_load_n(&owner->pending_zombie, __ATOMIC_ACQUIRE)))
		return;
	uk_vas_lock(vas);
	if (owner->pending_zombie) {
		struct uk_vma *pz = owner->pending_zombie;

		owner->pending_zombie = __NULL;
		if (pz->flags & UK_VMA_FLAG_ZOMBIE)
			uk_vma_drop_zombie_locked(vas, pz);
	}
	while (owner->cache_count > 0) {
		struct owner_anon_slot slot =
			owner->anon_cache[--owner->cache_count];

		UK_ASSERT(owner->cache_pages >= slot.present_pages);
		owner->cache_pages -= slot.present_pages;
		owner_free_slot_frames(vas->pt, &slot, 1);
		if (slot.vma && (slot.vma->flags & UK_VMA_FLAG_ZOMBIE))
			uk_vma_drop_zombie_locked(vas, slot.vma);
	}
	uk_vas_unlock(vas);
}

static unsigned long owner_reclaim_caches_locked(struct uk_vas *vas)
{
	struct uk_vma *vma, *next;
	unsigned long freed = 0;

	if (!vas)
		return 0;
	uk_list_for_each_entry_safe(vma, next, &vas->vma_list, vma_list) {
		if (vma->flags & UK_VMA_FLAG_ZOMBIE)
			freed += owner_evict_vma_locked(vas, vma);
	}
	return freed;
}

unsigned long uk_process_mmap_reclaim_caches(struct uk_vas *vas)
{
	unsigned long freed;

	if (!vas)
		return 0;
	uk_vas_lock(vas);
	freed = owner_reclaim_caches_locked(vas);
	if (freed > 0 && vas->pt)
		uk_paging_pt_flush(vas->pt);
	uk_vas_unlock(vas);
	return freed;
}

static inline int owner_can_cache_now(const struct process_mmap_owner *owner)
{
#if CONFIG_UKPLAT_SMP_SYNC
	struct posix_thread *pt;

	if (!owner || ukplat_smp_count() <= 1 ||
	    __atomic_load_n(&owner->multi_threaded, __ATOMIC_ACQUIRE) ||
	    uk_refcount_read(&owner->references) != 1)
		return 0;
	pt = uk_pthread_current();
	if (!pt || pt->mmap_exec_owner || !pt->process ||
	    pt->process->mmap_owner != owner)
		return 0;
	return 1;
#else
	(void)owner;
	return 0;
#endif
}

int uk_process_mmap_cache_try_put(struct uk_vas *vas, __vaddr_t vaddr,
				  __sz len)
{
	struct process_mmap_owner *owner =
		(struct process_mmap_owner *)DECONST(void *,
						     uk_process_mmap_owner());
	unsigned int npages;
	__paddr_t frames[OWNER_ANON_CACHE_MAX_PAGES];
	unsigned long present = 0;
	struct uk_vma *vma;
	const void *prev_scope;
	unsigned int i;
	int zero_ok = 1;
	int rc;

	if (!vas || !vas->pt || !vas->pt->fa ||
	    !UK_PAGING_PAGE_ALIGNED(vaddr) || !UK_PAGING_PAGE_ALIGNED(len) ||
	    len == 0 ||
	    len > (__sz)OWNER_ANON_CACHE_MAX_PAGES * UK_PAGING_PAGE_SIZE ||
	    !owner_can_cache_now(owner))
		return 0;
	npages = (unsigned int)(len >> UK_PAGING_PAGE_SHIFT);
	if (owner->cache_count >= OWNER_ANON_CACHE_SLOTS ||
	    __atomic_load_n(&vas->pt->fa->free_memory, __ATOMIC_RELAXED) <
	    ((OWNER_ANON_CACHE_MIN_FREE_PAGES + npages) <<
	     UK_PAGING_PAGE_SHIFT))
		return 0;

	uk_vas_lock(vas);
	if (!owner_can_cache_now(owner) || owner->pending_zombie != __NULL ||
	    owner->cache_count >= OWNER_ANON_CACHE_SLOTS) {
		uk_vas_unlock(vas);
		return 0;
	}
	vma = uk_vma_find_mut_locked(vas, vaddr, len);
	if (!vma || vma->start != vaddr || vma->end != vaddr + len ||
	    vma->owner != owner || vma->ops != &uk_vma_anon_ops ||
	    vma->attr != UK_PAGING_PAGE_ATTR_PROT_RW || vma->page_lvl >= 0 ||
	    (vma->flags & (UK_VMA_FLAG_SHARED | UK_VMA_FLAG_ZOMBIE))) {
		uk_vas_unlock(vas);
		return 0;
	}

	prev_scope = uk_paging_pt_scope_owner(vas->pt, owner);
	rc = uk_paging_page_harvest_anon(vas->pt, vaddr, npages, frames,
					 &present);
	(void)uk_paging_pt_scope_owner(vas->pt, prev_scope);
	if (unlikely(rc != 0)) {
		uk_vas_unlock(vas);
		return 0;
	}
	if (owner->cache_pages + present > OWNER_ANON_CACHE_CAP_PAGES) {
		for (i = 0; i < npages; i++)
			if (frames[i] != UK_PAGING_PADDR_INV)
				uk_paging_pt_free_frames(vas->pt, frames[i], 1);
		vma->flags |= UK_VMA_FLAG_ZOMBIE;
		uk_vma_drop_zombie_locked(vas, vma);
		uk_vas_unlock(vas);
		return 1;
	}
	vma->flags |= UK_VMA_FLAG_ZOMBIE;
	owner->pending_zombie = vma;
	uk_vas_unlock(vas);

	/* Pre-zero harvested frames outside pt->sync.lock with IRQs enabled */
	for (i = 0; i < npages; i++) {
		if (frames[i] != UK_PAGING_PADDR_INV) {
			__vaddr_t kva = uk_paging_page_kmap(vas->pt, frames[i],
							    1, 0);

			if (unlikely(kva == UK_PAGING_VADDR_INV)) {
				zero_ok = 0;
				break;
			}
			memset((void *)kva, 0, UK_PAGING_PAGE_SIZE);
			uk_paging_page_kunmap(vas->pt, kva, 1, 0);
		}
	}

	uk_vas_lock(vas);
	{
		int still_mine = (owner->pending_zombie == vma);

		owner->pending_zombie = __NULL;
		if (likely(still_mine && zero_ok &&
			   owner_can_cache_now(owner) &&
			   owner->cache_count < OWNER_ANON_CACHE_SLOTS &&
			   owner->cache_pages + present <=
			   OWNER_ANON_CACHE_CAP_PAGES &&
			   vma->owner == owner &&
			   (vma->flags & UK_VMA_FLAG_ZOMBIE))) {
			struct owner_anon_slot *dst =
				&owner->anon_cache[owner->cache_count++];

			dst->vma = vma;
			dst->vaddr = vaddr;
			dst->len = len;
			dst->npages = npages;
			dst->present_pages = (unsigned int)present;
			memcpy(dst->frames, frames, npages * sizeof(frames[0]));
			owner->cache_pages += (unsigned int)present;
			uk_vas_unlock(vas);
			return 1;
		}
		for (i = 0; i < npages; i++)
			if (frames[i] != UK_PAGING_PADDR_INV)
				uk_paging_pt_free_frames(vas->pt, frames[i], 1);
		if (still_mine && (vma->flags & UK_VMA_FLAG_ZOMBIE))
			uk_vma_drop_zombie_locked(vas, vma);
	}
	uk_vas_unlock(vas);
	return 1;
}

int uk_process_mmap_cache_try_get(struct uk_vas *vas, __sz len, int flags,
				  __vaddr_t *vaddr_out)
{
	struct process_mmap_owner *owner =
		(struct process_mmap_owner *)DECONST(void *,
						     uk_process_mmap_owner());
	struct owner_anon_slot slot;
	struct uk_vma *vma;
	int found = -1, rc;
	unsigned int i;

	if (!vas || !vas->pt || !UK_PAGING_PAGE_ALIGNED(len) || len == 0 ||
	    len > (__sz)OWNER_ANON_CACHE_MAX_PAGES * UK_PAGING_PAGE_SIZE ||
	    !owner_can_cache_now(owner) || owner->cache_count == 0)
		return 0;

	uk_vas_lock(vas);
	if (!owner_can_cache_now(owner) || owner->cache_count == 0) {
		uk_vas_unlock(vas);
		return 0;
	}
	for (i = owner->cache_count; i > 0; i--) {
		if (owner->anon_cache[i - 1].len == len) {
			found = (int)(i - 1);
			break;
		}
	}
	if (found < 0) {
		uk_vas_unlock(vas);
		return 0;
	}

	slot = owner->anon_cache[found];
	if ((unsigned int)found != --owner->cache_count)
		owner->anon_cache[found] =
			owner->anon_cache[owner->cache_count];
	UK_ASSERT(owner->cache_pages >= slot.present_pages);
	owner->cache_pages -= slot.present_pages;

	vma = slot.vma;
	UK_ASSERT(vma && (vma->flags & UK_VMA_FLAG_ZOMBIE));
	vma->flags &= ~(UK_VMA_FLAG_ZOMBIE | UK_VMA_FLAG_HUGEPAGE |
			UK_VMA_FLAG_NOHUGEPAGE | UK_VMA_FLAG_UNINITIALIZED);
	if (flags & MAP_UNINITIALIZED)
		vma->flags |= UK_VMA_FLAG_UNINITIALIZED;

	rc = 0;
	if (slot.present_pages > 0)
		rc = uk_paging_page_reinstall_anon(
			vas->pt, slot.vaddr, slot.npages, slot.frames,
			UK_PAGING_PAGE_ATTR_PROT_RW);
	if (unlikely(rc != 0)) {
		owner_free_slot_frames(vas->pt, &slot, 1);
		vma->flags |= UK_VMA_FLAG_ZOMBIE;
		uk_vma_drop_zombie_locked(vas, vma);
		uk_vas_unlock(vas);
		return 0;
	}
	if ((flags & MAP_POPULATE) && slot.present_pages < slot.npages)
		(void)uk_vma_advise(vas, slot.vaddr, slot.len,
				    UK_VMA_ADV_WILLNEED, 0);

	*vaddr_out = slot.vaddr;
	uk_vas_unlock(vas);
	return 1;
}

#if CONFIG_UKPLAT_SMP_SYNC
static inline void owner_note_cpu(struct process_mmap_owner *owner,
				  unsigned int cpu)
{
	__u64 bit;
	unsigned long flags;

	if (!owner || cpu >= 64)
		return;
	bit = 1ULL << cpu;
	if ((__atomic_load_n(&owner->active_cpumask, __ATOMIC_RELAXED) & bit) &&
	    (__atomic_load_n(&owner->cpumask, __ATOMIC_RELAXED) & bit))
		return;
	flags = uk_smp_lock(&owner->lock);
	owner->active_cpumask |= bit;
	__atomic_fetch_or(&owner->cpumask, bit, __ATOMIC_SEQ_CST);
	uk_smp_unlock(&owner->lock, flags);
}

static inline void owner_leave_cpu(struct process_mmap_owner *owner,
				   unsigned int cpu)
{
	__u64 bit;
	unsigned long flags;

	if (!owner || cpu >= 64 || cpu >= CONFIG_UKPLAT_CPU_MAXCOUNT)
		return;
	bit = 1ULL << cpu;
	flags = uk_smp_lock(&owner->lock);
	if (owner->active_cpumask & bit) {
		owner->active_cpumask &= ~bit;
		owner->leave_flush_seq[cpu] =
			ukplat_smp_full_flush_leave_seq(cpu);
	}
	uk_smp_unlock(&owner->lock, flags);
}

__u64 uk_process_mmap_owner_cpumask(const void *owner)
{
	struct process_mmap_owner *o =
		(struct process_mmap_owner *)DECONST(void *, owner);
	unsigned int me = ukplat_smp_idx();
	__u64 mask, cand, cleared = 0;
	unsigned long flags;

	if (!o)
		return ~0ULL;
	mask = __atomic_load_n(&o->cpumask, __ATOMIC_SEQ_CST);
	if (likely(me < 64 && (mask & ~(1ULL << me)) == 0))
		return mask;

	flags = uk_smp_lock(&o->lock);
	mask = __atomic_load_n(&o->cpumask, __ATOMIC_SEQ_CST);
	cand = mask & ~o->active_cpumask &
	       ((me < 64) ? ~(1ULL << me) : ~0ULL);
	while (cand) {
		unsigned int c = __builtin_ctzll(cand);

		cand &= cand - 1;
		if (c < CONFIG_UKPLAT_CPU_MAXCOUNT &&
		    ukplat_smp_full_flush_seq(c) > o->leave_flush_seq[c])
			cleared |= 1ULL << c;
	}
	if (cleared) {
		mask &= ~cleared;
		__atomic_store_n(&o->cpumask, mask, __ATOMIC_SEQ_CST);
	}
	uk_smp_unlock(&o->lock, flags);
	return mask;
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

void uk_process_leave_thread_cpu(struct uk_thread *t, unsigned int cpu)
{
	struct posix_thread *pt = uk_pthread_of(t);

	if (!pt)
		return;
	owner_leave_cpu(__atomic_load_n(&pt->mmap_exec_owner, __ATOMIC_ACQUIRE),
			cpu);
	if (pt->process)
		owner_leave_cpu(__atomic_load_n(&pt->process->mmap_owner,
						__ATOMIC_ACQUIRE), cpu);
}

void uk_process_reset_thread_cpumask(struct uk_thread *t, unsigned int cpu)
{
	struct posix_thread *pt = uk_pthread_of(t);
	struct process_mmap_owner *owner;
	unsigned long flags;

	if (!pt || !pt->process || cpu >= 64)
		return;
	owner = __atomic_load_n(&pt->process->mmap_owner, __ATOMIC_ACQUIRE);
	if (owner && uk_refcount_read(&owner->references) == 1) {
		flags = uk_smp_lock(&owner->lock);
		owner->active_cpumask = 0;
		__atomic_store_n(&owner->cpumask, 1ULL << cpu,
				 __ATOMIC_SEQ_CST);
		uk_smp_unlock(&owner->lock, flags);
	}
}
#endif

static struct process_mmap_owner *owner_new(void)
{
	struct process_mmap_owner *owner;

	owner = uk_calloc(uk_alloc_get_default(), 1, sizeof(*owner));
	if (owner) {
		uk_vmem_set_reclaim_locked(owner_reclaim_caches_locked);
		UK_INIT_LIST_HEAD(&owner->vma_head.vmas);
		uk_refcount_init(&owner->references, 1);
#if CONFIG_UKPLAT_SMP_SYNC
		owner->lock = (uk_smp_lock_t)UK_SMP_LOCK_INITIALIZER();
		owner->cpumask = 1ULL << uk_sched_cpu_idx();
		owner->active_cpumask = 1ULL << uk_sched_cpu_idx();
#endif
	}
	return owner;
}

static void owner_put(struct process_mmap_owner *owner)
{
	if (!owner || !uk_refcount_release(&owner->references))
		return;
	owner_purge_cache(uk_vas_get_active(), owner);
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

	if (event->cl_args->flags & CLONE_THREAD) {
		if (event->parent) {
			parent = uk_pthread_of(event->parent);
			if (parent && parent->process &&
			    parent->process->mmap_owner) {
				__atomic_store_n(
					&parent->process->mmap_owner->multi_threaded,
					1, __ATOMIC_SEQ_CST);
				owner_purge_cache(uk_vas_get_active(),
						  parent->process->mmap_owner);
			}
		}
		return UK_EVENT_HANDLED_CONT;
	}
	/* A process started by no process's thread (the init process)
	 * owns its mappings alone
	 */
	if (event->parent)
		parent = uk_pthread_of(event->parent);
	if (parent) {
		process->mmap_owner = parent->process->mmap_owner;
		UK_ASSERT(process->mmap_owner);
		uk_refcount_acquire(&process->mmap_owner->references);
		owner_purge_cache(uk_vas_get_active(), process->mmap_owner);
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
#if CONFIG_UKPLAT_SMP_SYNC
	owner_leave_cpu(owner, uk_sched_cpu_idx());
#endif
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
#if CONFIG_UKPLAT_SMP_SYNC
	if (thread == uk_pthread_current())
		owner_leave_cpu(owner, uk_sched_cpu_idx());
#endif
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
	owner_leave_cpu(old, uk_sched_cpu_idx());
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
