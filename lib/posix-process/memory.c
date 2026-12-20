/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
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
#if defined(__x86_64__)
	__u64 zombie_stale_cpus;
#endif
	__u64 leave_flush_seq[CONFIG_UKPLAT_CPU_MAXCOUNT];
#endif
	__u8 multi_threaded;
	__u8 cache_count;
	__u16 cache_pages;
	struct uk_vma *pending_zombie;
	struct owner_anon_slot anon_cache[OWNER_ANON_CACHE_SLOTS];
};
UK_CTASSERT(__offsetof(struct process_mmap_owner, vma_head) == 0);

static inline void owner_copy_slot(struct owner_anon_slot *dst,
				   const struct owner_anon_slot *src)
{
	unsigned int k;

	dst->vma = src->vma;
	dst->vaddr = src->vaddr;
	dst->len = src->len;
	dst->npages = src->npages;
	dst->present_pages = src->present_pages;
	for (k = 0; k < src->npages; k++) {
		dst->frames[k] = src->frames[k];
		__asm__ __volatile__("" ::: "memory");
	}
}

static inline void owner_zero_page(void *kva)
{
#if defined(__x86_64__)
	unsigned long words = UK_PAGING_PAGE_SIZE / sizeof(__u64);
	void *dst = kva;

	__asm__ __volatile__("rep stosq"
			     : "+D"(dst), "+c"(words)
			     : "a"(0UL)
			     : "memory");
#else
	volatile __u64 *p = (volatile __u64 *)kva;
	unsigned long k;

	for (k = 0; k < UK_PAGING_PAGE_SIZE / sizeof(__u64); k++)
		p[k] = 0;
#endif
}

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

	if (vas && vas->pt)
		uk_paging_pt_mark_stale_range(vas->pt, vma->start,
					      uk_vma_len(vma));
	if (owner) {
		unsigned int cnt = __atomic_load_n(&owner->cache_count,
						   __ATOMIC_ACQUIRE);
		unsigned int i;

		if (__atomic_load_n(&owner->pending_zombie, __ATOMIC_ACQUIRE) ==
		    vma)
			__atomic_store_n(&owner->pending_zombie, __NULL,
					 __ATOMIC_RELEASE);
		for (i = 0; i < cnt; i++) {
			if (owner->anon_cache[i].vma == vma) {
				unsigned int last = cnt - 1;
				unsigned int pres =
					owner->anon_cache[i].present_pages;

				UK_ASSERT(owner->cache_pages >= pres);
				owner->cache_pages -= pres;
				owner_free_slot_frames(vas->pt,
						       &owner->anon_cache[i],
						       1);
				if (i != last)
					owner_copy_slot(
						&owner->anon_cache[i],
						&owner->anon_cache[last]);
				__atomic_store_n(&owner->cache_count,
						 (__u8)last, __ATOMIC_RELEASE);
				freed += pres;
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

static void owner_purge_cache_locked(struct uk_vas *vas,
				     struct process_mmap_owner *owner,
				     int allow_quarantine)
{
	struct uk_vma *pz = __atomic_load_n(&owner->pending_zombie,
					    __ATOMIC_ACQUIRE);
	unsigned int cnt = __atomic_load_n(&owner->cache_count,
					   __ATOMIC_ACQUIRE);

	if (pz) {
		__atomic_store_n(&owner->pending_zombie, __NULL,
				 __ATOMIC_RELEASE);
		if (vas->pt)
			uk_paging_pt_mark_stale_range(vas->pt, pz->start,
						      uk_vma_len(pz));
		if (pz->flags & UK_VMA_FLAG_ZOMBIE)
			uk_vma_drop_zombie_locked(vas, pz);
	}
	while (cnt > 0) {
		const struct owner_anon_slot *sp =
			&owner->anon_cache[--cnt];
		struct uk_vma *svma = sp->vma;
		unsigned int pres = sp->present_pages;

		__atomic_store_n(&owner->cache_count, (__u8)cnt,
				 __ATOMIC_RELEASE);
		UK_ASSERT(owner->cache_pages >= pres);
		owner->cache_pages -= pres;
		if (allow_quarantine && svma &&
		    (svma->flags & UK_VMA_FLAG_ZOMBIE) &&
		    uk_vma_quarantine_zombie_locked(vas, svma, sp->frames,
						    sp->npages, pres))
			continue;
		if (pres > 0 && vas->pt)
			uk_paging_pt_mark_stale_range(vas->pt, sp->vaddr,
						      sp->len);
		owner_free_slot_frames(vas->pt, sp, 1);
		if (svma && (svma->flags & UK_VMA_FLAG_ZOMBIE))
			uk_vma_drop_zombie_locked(vas, svma);
	}
}

static void owner_purge_and_converge(struct uk_vas *vas,
				     struct process_mmap_owner *owner)
{
	int need_purge;
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	int need_global;
#endif

	if (!vas || !owner)
		return;
	need_purge = __atomic_load_n(&owner->cache_count, __ATOMIC_ACQUIRE) !=
		     0 ||
		     __atomic_load_n(&owner->pending_zombie,
				     __ATOMIC_ACQUIRE) != __NULL;
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	need_global = __atomic_load_n(&owner->zombie_stale_cpus,
				      __ATOMIC_ACQUIRE) != 0;
	if (!need_purge && !need_global)
		return;
#else
	if (!need_purge)
		return;
#endif
	uk_vas_lock(vas);
	if (need_purge)
		owner_purge_cache_locked(vas, owner, 0);
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	if (__atomic_load_n(&owner->zombie_stale_cpus, __ATOMIC_ACQUIRE) != 0 &&
	    vas->pt) {
		uk_paging_pt_mark_stale_global(vas->pt);
		__atomic_store_n(&owner->zombie_stale_cpus, 0ULL,
				 __ATOMIC_SEQ_CST);
	}
#endif
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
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
	freed = uk_vmem_drain_quarantine_locked(vas);
	freed += owner_reclaim_caches_locked(vas);
	if (freed > 0 && vas->pt)
		uk_paging_pt_flush(vas->pt);
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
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
	if (__atomic_load_n(&owner->cache_count, __ATOMIC_ACQUIRE) >=
	    OWNER_ANON_CACHE_SLOTS ||
	    __atomic_load_n(&vas->pt->fa->free_memory, __ATOMIC_RELAXED) <
	    ((OWNER_ANON_CACHE_MIN_FREE_PAGES + npages) <<
	     UK_PAGING_PAGE_SHIFT))
		return 0;

	uk_vas_lock(vas);
	if (!owner_can_cache_now(owner) ||
	    __atomic_load_n(&owner->pending_zombie, __ATOMIC_ACQUIRE) !=
	    __NULL ||
	    __atomic_load_n(&owner->cache_count, __ATOMIC_ACQUIRE) >=
	    OWNER_ANON_CACHE_SLOTS) {
		uk_vas_unlock(vas);
		return 0;
	}
	vma = uk_vma_find_mut_locked(vas, vaddr, len);
	if (!vma || vma->start != vaddr || vma->end != vaddr + len ||
	    vma->owner != owner || vma->ops != &uk_vma_anon_ops ||
	    vma->name != __NULL ||
	    vma->attr != UK_PAGING_PAGE_ATTR_PROT_RW || vma->page_lvl >= 0 ||
	    (vma->flags & (UK_VMA_FLAG_SHARED | UK_VMA_FLAG_DEAD))) {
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
		if (present > 0)
			uk_paging_pt_mark_stale_range(vas->pt, vaddr, len);
		for (i = 0; i < npages; i++)
			if (frames[i] != UK_PAGING_PADDR_INV)
				uk_paging_pt_free_frames(vas->pt, frames[i], 1);
		vma->flags |= UK_VMA_FLAG_ZOMBIE;
		uk_vma_drop_zombie_locked(vas, vma);
		uk_vas_unlock(vas);
		uk_vma_reap_zombies(vas);
		return 1;
	}
	vma->flags |= UK_VMA_FLAG_ZOMBIE;
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	if (present > 0) {
		unsigned int me = ukplat_smp_idx();
		__u64 remote = (me < 64) ? ~(1ULL << me) : ~0ULL;

		__atomic_fetch_or(&owner->zombie_stale_cpus, remote,
				  __ATOMIC_SEQ_CST);
	}
#endif
	__atomic_store_n(&owner->pending_zombie, vma, __ATOMIC_RELEASE);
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
			owner_zero_page((void *)kva);
			uk_paging_page_kunmap(vas->pt, kva, 1, 0);
		}
	}

	uk_vas_lock(vas);
	{
		struct uk_vma *pz = __atomic_load_n(&owner->pending_zombie,
						    __ATOMIC_ACQUIRE);
		unsigned int cnt = __atomic_load_n(&owner->cache_count,
						   __ATOMIC_ACQUIRE);
		int still_mine = (pz == vma);

		if (still_mine)
			__atomic_store_n(&owner->pending_zombie, __NULL,
					 __ATOMIC_RELEASE);
		if (likely(still_mine && zero_ok &&
			   owner_can_cache_now(owner) &&
			   cnt < OWNER_ANON_CACHE_SLOTS &&
			   owner->cache_pages + present <=
			   OWNER_ANON_CACHE_CAP_PAGES &&
			   vma->owner == owner &&
			   (vma->flags & UK_VMA_FLAG_ZOMBIE))) {
			struct owner_anon_slot *dst =
				&owner->anon_cache[cnt];

			dst->vma = vma;
			dst->vaddr = vaddr;
			dst->len = len;
			dst->npages = npages;
			dst->present_pages = (unsigned int)present;
			for (i = 0; i < npages; i++) {
				dst->frames[i] = frames[i];
				__asm__ __volatile__("" ::: "memory");
			}
			owner->cache_pages += (unsigned int)present;
			__atomic_store_n(&owner->cache_count, (__u8)(cnt + 1),
					 __ATOMIC_RELEASE);
			uk_vas_unlock(vas);
			uk_vma_reap_zombies(vas);
			return 1;
		}
		if (present > 0)
			uk_paging_pt_mark_stale_range(vas->pt, vaddr, len);
		for (i = 0; i < npages; i++)
			if (frames[i] != UK_PAGING_PADDR_INV)
				uk_paging_pt_free_frames(vas->pt, frames[i], 1);
		if (still_mine && (vma->flags & UK_VMA_FLAG_ZOMBIE))
			uk_vma_drop_zombie_locked(vas, vma);
	}
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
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
	unsigned int cnt, i;
	int found = -1, rc;

	if (!vas || !vas->pt || !UK_PAGING_PAGE_ALIGNED(len) || len == 0 ||
	    len > (__sz)OWNER_ANON_CACHE_MAX_PAGES * UK_PAGING_PAGE_SIZE ||
	    !owner_can_cache_now(owner) ||
	    __atomic_load_n(&owner->cache_count, __ATOMIC_ACQUIRE) == 0)
		return 0;

	uk_vas_lock(vas);
	cnt = __atomic_load_n(&owner->cache_count, __ATOMIC_ACQUIRE);
	if (!owner_can_cache_now(owner) || cnt == 0) {
		uk_vas_unlock(vas);
		return 0;
	}
	for (i = cnt; i > 0; i--) {
		if (owner->anon_cache[i - 1].len == len) {
			found = (int)(i - 1);
			break;
		}
	}
	if (found < 0) {
		uk_vas_unlock(vas);
		return 0;
	}

	owner_copy_slot(&slot, &owner->anon_cache[found]);
	--cnt;
	if ((unsigned int)found != cnt)
		owner_copy_slot(&owner->anon_cache[found],
				&owner->anon_cache[cnt]);
	__atomic_store_n(&owner->cache_count, (__u8)cnt, __ATOMIC_RELEASE);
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
		if (slot.present_pages > 0)
			uk_paging_pt_mark_stale_range(vas->pt, slot.vaddr,
						      slot.len);
		owner_free_slot_frames(vas->pt, &slot, 1);
		vma->flags |= UK_VMA_FLAG_ZOMBIE;
		uk_vma_drop_zombie_locked(vas, vma);
		uk_vas_unlock(vas);
		uk_vma_reap_zombies(vas);
		return 0;
	}
	if ((flags & MAP_POPULATE) && slot.present_pages < slot.npages)
		(void)uk_vma_advise(vas, slot.vaddr, slot.len,
				    UK_VMA_ADV_WILLNEED, 0);

	*vaddr_out = slot.vaddr;
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
	return 1;
}

#if CONFIG_UKPLAT_SMP_SYNC
/* Per-CPU active mmap owners.  Lock order: owner->lock -> cpu_mmap[c].lock.
 * Outgoing owners remain in prev/prev_exec across the stack switch until
 * uk_process_post_switch_cpu() runs on next's stack and records
 * leave_flush_seq[c], preventing premature cpumask pruning while prev's
 * stack or TLS PTEs could still be reloaded before switching stacks.
 */
struct cpu_mmap_slot {
	uk_smp_lock_t lock;
	struct process_mmap_owner *cur;
	struct process_mmap_owner *cur_exec;
	struct process_mmap_owner *prev;
	struct process_mmap_owner *prev_exec;
	struct process_mmap_owner *touch;
} __align(64);

static struct cpu_mmap_slot cpu_mmap[CONFIG_UKPLAT_CPU_MAXCOUNT];

static inline int
cpu_slot_has_owner_locked(const struct cpu_mmap_slot *s,
			  const struct process_mmap_owner *o)
{
	return s->cur == o || s->cur_exec == o || s->prev == o ||
	       s->prev_exec == o || s->touch == o;
}

static inline int
cpu_slot_has_owner_seq_cst(const struct cpu_mmap_slot *s,
			   const struct process_mmap_owner *o)
{
	return __atomic_load_n(&s->cur, __ATOMIC_SEQ_CST) == o ||
	       __atomic_load_n(&s->cur_exec, __ATOMIC_SEQ_CST) == o ||
	       __atomic_load_n(&s->prev, __ATOMIC_SEQ_CST) == o ||
	       __atomic_load_n(&s->prev_exec, __ATOMIC_SEQ_CST) == o ||
	       __atomic_load_n(&s->touch, __ATOMIC_SEQ_CST) == o;
}

static inline void owner_set_cpumask_bit(struct process_mmap_owner *owner,
					 unsigned int cpu)
{
	unsigned long flags;

	if (!owner || cpu >= 64)
		return;
	flags = uk_smp_lock(&owner->lock);
	__atomic_fetch_or(&owner->cpumask, 1ULL << cpu, __ATOMIC_SEQ_CST);
	uk_smp_unlock(&owner->lock, flags);
}

static inline void owner_touch_cpu(struct process_mmap_owner *owner,
				   unsigned int cpu)
{
	unsigned long flags, cflags;

	if (!owner || cpu >= 64 || cpu >= CONFIG_UKPLAT_CPU_MAXCOUNT)
		return;
	flags = uk_smp_lock(&owner->lock);
	cflags = uk_smp_lock(&cpu_mmap[cpu].lock);
	if (!cpu_slot_has_owner_locked(&cpu_mmap[cpu], owner))
		owner->leave_flush_seq[cpu] =
			ukplat_smp_full_flush_leave_seq(cpu);
	__atomic_fetch_or(&owner->cpumask, 1ULL << cpu, __ATOMIC_SEQ_CST);
	uk_smp_unlock(&cpu_mmap[cpu].lock, cflags);
	uk_smp_unlock(&owner->lock, flags);
}

static void owner_set_cur_self(struct process_mmap_owner *owner)
{
	unsigned long irqf = uk_pal_save_irqf();
	unsigned int me = ukplat_smp_idx();

	if (likely(me < CONFIG_UKPLAT_CPU_MAXCOUNT)) {
		unsigned long cflags = uk_smp_lock(&cpu_mmap[me].lock);

		__atomic_store_n(&cpu_mmap[me].cur, owner, __ATOMIC_SEQ_CST);
		uk_smp_unlock(&cpu_mmap[me].lock, cflags);
		owner_set_cpumask_bit(owner, me);
	}
	uk_pal_restore_irqf(irqf);
}

static void owner_exec_begin_self(struct process_mmap_owner *owner)
{
	unsigned long irqf;
	unsigned int me;

	if (!owner)
		return;
	irqf = uk_pal_save_irqf();
	me = ukplat_smp_idx();
	if (likely(me < CONFIG_UKPLAT_CPU_MAXCOUNT)) {
		unsigned long cflags = uk_smp_lock(&cpu_mmap[me].lock);

		__atomic_store_n(&cpu_mmap[me].cur_exec, owner,
				 __ATOMIC_SEQ_CST);
		uk_smp_unlock(&cpu_mmap[me].lock, cflags);
		owner_set_cpumask_bit(owner, me);
	}
	uk_pal_restore_irqf(irqf);
}

int uk_process_mmap_owner_is_sole(const void *owner_ptr)
{
	const struct process_mmap_owner *owner;
	struct posix_thread *pt;

	if (!owner_ptr || ukplat_smp_count() <= 1)
		return 0;
	pt = uk_pthread_current();
	if (!pt)
		return 0;
	if (owner_ptr != pt->mmap_exec_owner &&
	    (!pt->process || owner_ptr != pt->process->mmap_owner))
		return 0;
	owner = (const struct process_mmap_owner *)owner_ptr;
	if (__atomic_load_n(&owner->multi_threaded, __ATOMIC_ACQUIRE) ||
	    uk_refcount_read(&owner->references) != 1)
		return 0;
	return 1;
}

void uk_process_mmap_owner_note_local_tlb(const void *owner_ptr)
{
#if defined(__x86_64__)
	struct process_mmap_owner *owner;
	struct posix_thread *pt;
	unsigned int me;
	__u64 remote;

	if (!owner_ptr)
		return;
	pt = uk_pthread_current();
	if (!pt)
		return;
	if (owner_ptr != pt->mmap_exec_owner &&
	    (!pt->process || owner_ptr != pt->process->mmap_owner))
		return;
	owner = (struct process_mmap_owner *)DECONST(void *, owner_ptr);
	me = ukplat_smp_idx();
	remote = (me < 64) ? ~(1ULL << me) : ~0ULL;
	__atomic_fetch_or(&owner->zombie_stale_cpus, remote, __ATOMIC_SEQ_CST);
#else
	(void)owner_ptr;
#endif
}

static inline void owner_flush_stale_self(struct process_mmap_owner *owner,
					  unsigned int cpu)
{
#if defined(__x86_64__)
	if (owner && cpu < 64 &&
	    (__atomic_load_n(&owner->zombie_stale_cpus, __ATOMIC_ACQUIRE) &
	     (1ULL << cpu))) {
		ukplat_smp_flush_local();
		__atomic_fetch_and(&owner->zombie_stale_cpus,
				   ~(1ULL << cpu), __ATOMIC_SEQ_CST);
	}
#else
	(void)owner;
	(void)cpu;
#endif
}

static void owner_exec_commit_self(struct process_mmap_owner *old,
				   struct process_mmap_owner *next)
{
	unsigned long irqf = uk_pal_save_irqf();
	unsigned int me = ukplat_smp_idx();

	if (likely(me < CONFIG_UKPLAT_CPU_MAXCOUNT)) {
		unsigned long cflags = uk_smp_lock(&cpu_mmap[me].lock);

		__atomic_store_n(&cpu_mmap[me].cur, next, __ATOMIC_SEQ_CST);
		__atomic_store_n(&cpu_mmap[me].cur_exec, __NULL,
				 __ATOMIC_SEQ_CST);
		if (old && !cpu_slot_has_owner_locked(&cpu_mmap[me], old))
			old->leave_flush_seq[me] =
				ukplat_smp_full_flush_leave_seq(me);
		uk_smp_unlock(&cpu_mmap[me].lock, cflags);
		owner_set_cpumask_bit(next, me);
		owner_flush_stale_self(next, me);
	}
	uk_pal_restore_irqf(irqf);
}

static void owner_exec_drop_self(struct process_mmap_owner *owner)
{
	unsigned long irqf;
	unsigned int me;

	if (!owner)
		return;
	irqf = uk_pal_save_irqf();
	me = ukplat_smp_idx();
	if (likely(me < CONFIG_UKPLAT_CPU_MAXCOUNT)) {
		unsigned long cflags = uk_smp_lock(&cpu_mmap[me].lock);

		if (cpu_mmap[me].cur_exec == owner) {
			__atomic_store_n(&cpu_mmap[me].cur_exec, __NULL,
					 __ATOMIC_SEQ_CST);
			if (!cpu_slot_has_owner_locked(&cpu_mmap[me], owner))
				owner->leave_flush_seq[me] =
					ukplat_smp_full_flush_leave_seq(me);
		}
		uk_smp_unlock(&cpu_mmap[me].lock, cflags);
	}
	uk_pal_restore_irqf(irqf);
}

static void owner_scrub_cpu_slots(const struct process_mmap_owner *owner)
{
	unsigned int c;

	for (c = 0; c < CONFIG_UKPLAT_CPU_MAXCOUNT; c++) {
		struct cpu_mmap_slot *s = &cpu_mmap[c];
		unsigned long cflags;

		if (!cpu_slot_has_owner_seq_cst(s, owner))
			continue;
		cflags = uk_smp_lock(&s->lock);
		if (s->cur == owner)
			__atomic_store_n(&s->cur, __NULL, __ATOMIC_SEQ_CST);
		if (s->cur_exec == owner)
			__atomic_store_n(&s->cur_exec, __NULL,
					 __ATOMIC_SEQ_CST);
		if (s->prev == owner)
			__atomic_store_n(&s->prev, __NULL, __ATOMIC_SEQ_CST);
		if (s->prev_exec == owner)
			__atomic_store_n(&s->prev_exec, __NULL,
					 __ATOMIC_SEQ_CST);
		if (s->touch == owner)
			__atomic_store_n(&s->touch, __NULL, __ATOMIC_SEQ_CST);
		uk_smp_unlock(&s->lock, cflags);
	}
}

int uk_process_switch_prep_cpu(struct uk_thread *next, unsigned int cpu)
{
	struct process_mmap_owner *next_o = __NULL, *next_eo = __NULL;
	struct process_mmap_owner *old_o, *old_eo, *prev_o, *prev_eo;
	struct cpu_mmap_slot *s;
	unsigned long cflags;

	if (unlikely(cpu >= CONFIG_UKPLAT_CPU_MAXCOUNT))
		return 0;
	if (next) {
		struct posix_thread *npt = uk_pthread_of(next);

		if (npt) {
			next_eo = __atomic_load_n(&npt->mmap_exec_owner,
						  __ATOMIC_ACQUIRE);
			if (npt->process)
				next_o = __atomic_load_n(
					&npt->process->mmap_owner,
					__ATOMIC_ACQUIRE);
		}
	}

	s = &cpu_mmap[cpu];
	if (__atomic_load_n(&s->cur, __ATOMIC_RELAXED) == next_o &&
	    __atomic_load_n(&s->cur_exec, __ATOMIC_RELAXED) == next_eo &&
	    __atomic_load_n(&s->prev, __ATOMIC_RELAXED) == __NULL &&
	    __atomic_load_n(&s->prev_exec, __ATOMIC_RELAXED) == __NULL) {
		owner_flush_stale_self(next_o, cpu);
		if (next_eo != next_o)
			owner_flush_stale_self(next_eo, cpu);
		return 0;
	}

	cflags = uk_smp_lock(&s->lock);
	if (s->prev || s->prev_exec) {
		__u64 seq = ukplat_smp_full_flush_leave_seq(cpu);

		if (s->prev && s->prev != next_o && s->prev != next_eo &&
		    s->prev != s->touch)
			s->prev->leave_flush_seq[cpu] = seq;
		if (s->prev_exec && s->prev_exec != next_o &&
		    s->prev_exec != next_eo && s->prev_exec != s->touch)
			s->prev_exec->leave_flush_seq[cpu] = seq;
	}
	old_o = s->cur;
	old_eo = s->cur_exec;
	prev_o = (old_o && old_o != next_o && old_o != next_eo) ?
		 old_o : __NULL;
	prev_eo = (old_eo && old_eo != old_o && old_eo != next_o &&
		   old_eo != next_eo) ? old_eo : __NULL;
	__atomic_store_n(&s->prev, prev_o, __ATOMIC_SEQ_CST);
	__atomic_store_n(&s->prev_exec, prev_eo, __ATOMIC_SEQ_CST);
	__atomic_store_n(&s->cur, next_o, __ATOMIC_SEQ_CST);
	__atomic_store_n(&s->cur_exec, next_eo, __ATOMIC_SEQ_CST);
	uk_smp_unlock(&s->lock, cflags);

	if (next_o) {
		owner_set_cpumask_bit(next_o, cpu);
		owner_flush_stale_self(next_o, cpu);
	}
	if (next_eo && next_eo != next_o) {
		owner_set_cpumask_bit(next_eo, cpu);
		owner_flush_stale_self(next_eo, cpu);
	}

	return prev_o != __NULL || prev_eo != __NULL;
}

void uk_process_post_switch_cpu(unsigned int cpu)
{
	struct cpu_mmap_slot *s;
	struct process_mmap_owner *o, *eo;
	unsigned long cflags;
	__u64 seq;

	if (unlikely(cpu >= CONFIG_UKPLAT_CPU_MAXCOUNT))
		return;
	s = &cpu_mmap[cpu];
	if (!__atomic_load_n(&s->prev, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&s->prev_exec, __ATOMIC_ACQUIRE))
		return;

	cflags = uk_smp_lock(&s->lock);
	seq = ukplat_smp_full_flush_leave_seq(cpu);
	o = s->prev;
	if (o) {
		__atomic_store_n(&s->prev, __NULL, __ATOMIC_SEQ_CST);
		if (!cpu_slot_has_owner_locked(s, o))
			o->leave_flush_seq[cpu] = seq;
	}
	eo = s->prev_exec;
	if (eo) {
		__atomic_store_n(&s->prev_exec, __NULL, __ATOMIC_SEQ_CST);
		if (!cpu_slot_has_owner_locked(s, eo))
			eo->leave_flush_seq[cpu] = seq;
	}
	uk_smp_unlock(&s->lock, cflags);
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
	cand = mask & ((me < 64) ? ~(1ULL << me) : ~0ULL);
	while (cand) {
		unsigned int c = __builtin_ctzll(cand);
		unsigned long cflags;

		cand &= cand - 1;
		if (c >= CONFIG_UKPLAT_CPU_MAXCOUNT ||
		    cpu_slot_has_owner_seq_cst(&cpu_mmap[c], o))
			continue;
		cflags = uk_smp_lock(&cpu_mmap[c].lock);
		if (!cpu_slot_has_owner_locked(&cpu_mmap[c], o) &&
		    ukplat_smp_full_flush_seq(c) > o->leave_flush_seq[c])
			cleared |= 1ULL << c;
		uk_smp_unlock(&cpu_mmap[c].lock, cflags);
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
	owner_touch_cpu(__atomic_load_n(&pt->mmap_exec_owner, __ATOMIC_ACQUIRE),
			cpu);
	if (pt->process)
		owner_touch_cpu(__atomic_load_n(&pt->process->mmap_owner,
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
	if (owner && !__atomic_load_n(&owner->multi_threaded, __ATOMIC_ACQUIRE) &&
	    uk_refcount_read(&owner->references) == 1) {
		flags = uk_smp_lock(&owner->lock);
		if (cpu < CONFIG_UKPLAT_CPU_MAXCOUNT) {
			unsigned long cflags =
				uk_smp_lock(&cpu_mmap[cpu].lock);

			if (!cpu_slot_has_owner_locked(&cpu_mmap[cpu], owner))
				owner->leave_flush_seq[cpu] =
					ukplat_smp_full_flush_leave_seq(cpu);
			uk_smp_unlock(&cpu_mmap[cpu].lock, cflags);
		}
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
		uk_vmem_set_evict_locked(uk_process_mmap_evict_range_locked);
		UK_INIT_LIST_HEAD(&owner->vma_head.vmas);
		uk_refcount_init(&owner->references, 1);
#if CONFIG_UKPLAT_SMP_SYNC
		{
			unsigned int me = uk_sched_cpu_idx();

			owner->lock = (uk_smp_lock_t)UK_SMP_LOCK_INITIALIZER();
			owner->cpumask = (me < 64) ? (1ULL << me) : ~0ULL;
			if (me < CONFIG_UKPLAT_CPU_MAXCOUNT)
				owner->leave_flush_seq[me] =
					ukplat_smp_full_flush_leave_seq(me);
		}
#endif
	}
	return owner;
}

static void owner_put(struct process_mmap_owner *owner)
{
	struct uk_vas *vas;

	if (!owner || !uk_refcount_release(&owner->references))
		return;
	vas = uk_vas_get_active();
	if (vas) {
		uk_vas_lock(vas);
		owner_purge_cache_locked(vas, owner, 1);
		uk_vma_unmap_owner_locked_unlock(vas, owner, 1);
	}
#if CONFIG_UKPLAT_SMP_SYNC
	owner_scrub_cpu_slots(owner);
#endif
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
				owner_purge_and_converge(
					uk_vas_get_active(),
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
		owner_purge_and_converge(uk_vas_get_active(),
					 process->mmap_owner);
#if CONFIG_UKPLAT_SMP_SYNC
		owner_touch_cpu(process->mmap_owner, uk_sched_cpu_idx());
#endif
	} else {
		process->mmap_owner = owner_new();
		if (!process->mmap_owner)
			return -ENOMEM;
#if CONFIG_UKPLAT_SMP_SYNC
		if (event->child == uk_thread_current())
			owner_set_cur_self(process->mmap_owner);
#endif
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
#if CONFIG_UKPLAT_SMP_SYNC
	if (owner && thread == uk_pthread_current())
		owner_exec_drop_self(owner);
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

void pprocess_mmap_touch_begin(struct process_mmap_owner *owner)
{
	unsigned long irqf;
	unsigned int me;

	if (!owner)
		return;
	irqf = uk_pal_save_irqf();
	me = ukplat_smp_idx();
	if (likely(me < CONFIG_UKPLAT_CPU_MAXCOUNT)) {
		unsigned long cflags = uk_smp_lock(&cpu_mmap[me].lock);

		__atomic_store_n(&cpu_mmap[me].touch, owner, __ATOMIC_SEQ_CST);
		uk_smp_unlock(&cpu_mmap[me].lock, cflags);
		owner_set_cpumask_bit(owner, me);
	}
	uk_pal_restore_irqf(irqf);
}

void pprocess_mmap_touch_end(struct process_mmap_owner *owner)
{
	unsigned long irqf;
	unsigned int me;

	if (!owner)
		return;
	irqf = uk_pal_save_irqf();
	me = ukplat_smp_idx();
	if (likely(me < CONFIG_UKPLAT_CPU_MAXCOUNT)) {
		struct cpu_mmap_slot *s = &cpu_mmap[me];
		unsigned long cflags = uk_smp_lock(&s->lock);

		if (s->touch == owner) {
			__atomic_store_n(&s->touch, __NULL, __ATOMIC_SEQ_CST);
			if (!cpu_slot_has_owner_locked(s, owner))
				owner->leave_flush_seq[me] =
					ukplat_smp_full_flush_leave_seq(me);
		}
		uk_smp_unlock(&s->lock, cflags);
	}
	uk_pal_restore_irqf(irqf);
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
	if (thread->process && thread->process->mmap_owner) {
		owner_touch_cpu(thread->process->mmap_owner,
				uk_sched_cpu_idx());
		__atomic_fetch_or(&event->thread->cpu_seen,
				  uk_process_mmap_owner_cpumask(
					  thread->process->mmap_owner),
				  __ATOMIC_SEQ_CST);
	}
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
#if CONFIG_UKPLAT_SMP_SYNC
	owner_exec_begin_self(owner);
#endif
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
	owner_exec_commit_self(old, next);
#endif
	__atomic_store_n(&process->mmap_owner, next, __ATOMIC_RELEASE);
	__atomic_store_n(&thread->mmap_exec_owner, __NULL, __ATOMIC_RELEASE);
	owner_put(old);
}

void uk_process_mmap_exec_abort(void)
{
	exec_owner_drop(uk_pthread_current());
}
