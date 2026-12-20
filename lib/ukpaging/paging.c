/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2021, Karlsruhe Institute of Technology (KIT).
 *                     All rights reserved.
 * Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* API based on prototype for virtual memory by:
 * Stefan Teodorescu <stefanl.teodorescu@gmail.com>
 * See https://github.com/unikraft/unikraft/pull/247
 */

#include <errno.h>

#include <uk/config.h>
#include <uk/arch/limits.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/falloc.h>
#include <uk/isr/string.h>
#include <uk/paging/arch.h>
#include <uk/paging.h>
#include <uk/plat/memory.h>
#include <uk/print.h>

/* Forward declarations */
static inline int pg_pt_alloc(struct uk_pagetable *pt, __vaddr_t *pt_vaddr,
			      __paddr_t *pt_paddr, unsigned int level);

static inline void pg_pt_free(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			      unsigned int level);

static int pg_page_split(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 __vaddr_t vaddr, unsigned int level);

static int pg_page_mapx(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			unsigned int level, __vaddr_t vaddr, __paddr_t paddr,
			__sz len, unsigned long attr, unsigned long flags,
			__pte_t tmpl, unsigned int tmpl_level,
			struct uk_paging_page_mapx *mapx);

static int pg_page_unmap(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 unsigned int level, __vaddr_t vaddr, __sz len,
			 unsigned long flags);

#ifdef CONFIG_LIBUKPAGING_STATS
/* Don't update stats */
#define UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP	0x80000000
#endif /* CONFIG_LIBUKPAGING_STATS */

/* The largest level for which UK_PAL_PAGE_Lx_HAS() returns a non-zero value,
 * that is the largest level which can map a page.
 */
static unsigned int pg_page_largest_level = UK_PAL_PAGE_LEVEL;

/*
 * Pointer to currently active page table.
 * TODO: With SMP support, this should move to a CPU-local variable or we
 * need a way to derive the struct pagetable pointer from the configured
 * HW page table base pointer.
 */
static struct uk_pagetable kernel_pt;
#ifdef CONFIG_UKPLAT_SMP_SYNC
/* Each CPU loads its own CR3 */
static struct uk_pagetable *pg_active_pt_cpu[CONFIG_UKPLAT_CPU_MAXCOUNT];
#define pg_active_pt	(pg_active_pt_cpu[ukplat_smp_idx()])
#else /* !CONFIG_UKPLAT_SMP_SYNC */
static struct uk_pagetable *pg_active_pt;
#endif /* !CONFIG_UKPLAT_SMP_SYNC */

struct uk_pagetable *uk_paging_pt_get_active(void)
{
	return pg_active_pt;
}

unsigned int uk_paging_page_largest_level(void)
{
	return pg_page_largest_level;
}

#ifdef CONFIG_UKPLAT_SMP_SYNC
/* Pre-fault stack headroom before outermost uk_paging_pt_lock() acquisition so
 * nested frame-allocator stack probes never fault while pt->sync.lock is held.
 */
#define UK_PAGING_STACK_HEADROOM	2560UL
#define PG_CPU_DEFER_CAP		(UK_PAGING_PT_DEFER_MAX + 64)

static struct uk_pagetable_defer
	pg_cpu_defer[CONFIG_UKPLAT_CPU_MAXCOUNT][PG_CPU_DEFER_CAP];
static unsigned int pg_cpu_defer_sp[CONFIG_UKPLAT_CPU_MAXCOUNT];

static __noinline void pg_ffree_now(struct uk_pagetable *pt, __paddr_t paddr,
				    unsigned long frames);

#if defined(__x86_64__)
static unsigned long pg_qdefer_drain_ready(struct uk_pagetable *pt)
{
	unsigned long total_frames = 0;

	while (pt->sync.nr_qdefer > 0) {
		unsigned int idx = --pt->sync.nr_qdefer;
		__paddr_t paddr = pt->sync.qdefer[idx].paddr;
		unsigned long frames = pt->sync.qdefer[idx].frames;

		total_frames += frames;
		pg_ffree_now(pt, paddr, frames);
	}
	return total_frames;
}
#endif

/* Complete pending TLB invalidations under pt->sync.lock before any unmapped
 * VA or physical frame can be reused by another CPU.  Because all processes
 * share pg_active_pt, any online CPU's hardware prefetcher or speculative
 * page-table walker may cache valid PTEs regardless of owner->cpumask; always
 * broadcast to ~0ULL.
 */
static void pg_sync_tlb(struct uk_pagetable *pt)
{
	__vaddr_t va_min, va_max;
	unsigned long nr_pages = 0;
	int full;

	if (!pt->sync.stale)
		return;

	va_min  = pt->sync.stale_va_min;
	va_max  = pt->sync.stale_va_max;
	full    = pt->sync.stale_all;

	pt->sync.stale = 0;
	pt->sync.stale_all = 0;
	pt->sync.stale_owner = __NULL;
	pt->sync.stale_cpumask = 0;
	pt->sync.stale_va_min = 0;
	pt->sync.stale_va_max = 0;

	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	if (!full && va_max > va_min && va_min != UK_PAL_VADDR_INV) {
		__sz span = va_max - va_min;

		if ((span >> UK_PAL_PAGE_SHIFT) <= 64UL)
			nr_pages = (unsigned long)(span >> UK_PAL_PAGE_SHIFT);
		else
			full = 1;
	} else {
		full = 1;
	}

	if (pt == pg_active_pt)
		ukplat_smp_sync_range(~0ULL, va_min, nr_pages, full);
	else
		ukplat_smp_sync();
	if (full || pt != pg_active_pt) {
		pt->sync.full_flush_seq++;
#if defined(__x86_64__)
		(void)pg_qdefer_drain_ready(pt);
#endif
	}
}

/* Flush TLBs and release held-back frames while keeping pt->sync.lock held
 * (used on mid-batch defer[] overflow and explicit uk_paging_pt_flush()).
 */
static void pg_sync_drain(struct uk_pagetable *pt)
{
	while (pt->sync.stale || pt->sync.nr_defer > 0) {
		pg_sync_tlb(pt);
		if (pt->sync.nr_defer > 0) {
			unsigned int idx = --pt->sync.nr_defer;
			__paddr_t paddr = pt->sync.defer[idx].paddr;
			unsigned long frames = pt->sync.defer[idx].frames;

			pg_ffree_now(pt, paddr, frames);
		}
	}
}

void uk_paging_pt_lock(struct uk_pagetable *pt)
{
	unsigned int me = ukplat_smp_idx() + 1;
	unsigned long irqf;

	/* Only this CPU stores its own index here, so a match is ours */
	if (__atomic_load_n(&pt->sync.owner, __ATOMIC_RELAXED) == me) {
		pt->sync.depth++;
		return;
	}
	uk_falloc_probe_stack_bytes(UK_PAGING_STACK_HEADROOM);
	irqf = uk_smp_lock(&pt->sync.lock);
	__atomic_store_n(&pt->sync.owner, me, __ATOMIC_RELAXED);
	pt->sync.depth = 1;
	pt->sync.local_owner = __NULL;
	pt->sync.local_cpumask = ~0ULL;
	pt->sync.irqf = irqf;
}

void uk_paging_pt_unlock(struct uk_pagetable *pt)
{
	unsigned int cpu = ukplat_smp_idx();
	unsigned int base = 0, copied = 0;
	unsigned long irqf;

	UK_ASSERT(pt->sync.owner == cpu + 1);
	UK_ASSERT(pt->sync.depth > 0);

	if (pt->sync.depth > 1) {
		pt->sync.depth--;
		return;
	}

	/* Complete TLB invalidation under pt->sync.lock so no CPU can reuse
	 * an unmapped VA before shootdown finishes, then detach deferred
	 * physical frames into this CPU's LIFO gather buffer and release
	 * them outside pt->sync.lock with interrupts restored.
	 */
	pg_sync_tlb(pt);
	if (pt->sync.nr_defer > 0) {
		base = pg_cpu_defer_sp[cpu];
		if (likely(base + pt->sync.nr_defer <= PG_CPU_DEFER_CAP)) {
			unsigned int k;

			copied = pt->sync.nr_defer;
			for (k = 0; k < copied; k++) {
				pg_cpu_defer[cpu][base + k].paddr =
					pt->sync.defer[k].paddr;
				pg_cpu_defer[cpu][base + k].frames =
					pt->sync.defer[k].frames;
				__asm__ __volatile__("" ::: "memory");
			}
			pg_cpu_defer_sp[cpu] = base + copied;
			pt->sync.nr_defer = 0;
		} else {
			pg_sync_drain(pt);
		}
	}
	UK_ASSERT(pt->sync.depth == 1);
	pt->sync.depth = 0;
	pt->sync.local_owner = __NULL;
	pt->sync.local_cpumask = ~0ULL;
	irqf = pt->sync.irqf;
	__atomic_store_n(&pt->sync.owner, 0, __ATOMIC_RELEASE);
	uk_smp_unlock(&pt->sync.lock, irqf);

	if (copied > 0) {
		unsigned int i;

		for (i = copied; i > 0; i--) {
			__paddr_t pa = pg_cpu_defer[cpu][base + i - 1].paddr;
			unsigned long fr =
				pg_cpu_defer[cpu][base + i - 1].frames;

			pg_ffree_now(pt, pa, fr);
		}
		UK_ASSERT(pg_cpu_defer_sp[cpu] == base + copied);
		pg_cpu_defer_sp[cpu] = base;
	}
}

static inline int pg_locked(struct uk_pagetable *pt)
{
	return __atomic_load_n(&pt->sync.owner, __ATOMIC_RELAXED) ==
	       ukplat_smp_idx() + 1;
}

void uk_paging_pt_flush(struct uk_pagetable *pt)
{
	UK_ASSERT(pg_locked(pt));
	pg_sync_drain(pt);
}

void uk_paging_pt_mark_stale_global(struct uk_pagetable *pt)
{
	if (!pt)
		return;
	UK_ASSERT(pg_locked(pt));
	pt->sync.stale = 1;
	pt->sync.stale_all = 1;
	pt->sync.stale_owner = __NULL;
	pt->sync.stale_cpumask = ~0ULL;
}

int uk_paging_pt_will_full_flush(const struct uk_pagetable *pt)
{
	if (!pt || !pt->sync.stale)
		return 0;
	if (pt->sync.stale_all || pt != pg_active_pt)
		return 1;
	if (pt->sync.stale_va_max <= pt->sync.stale_va_min ||
	    pt->sync.stale_va_min == UK_PAL_VADDR_INV)
		return 1;
	return ((pt->sync.stale_va_max - pt->sync.stale_va_min) >>
		UK_PAL_PAGE_SHIFT) > 64UL;
}

__u64 uk_paging_pt_full_flush_seq(const struct uk_pagetable *pt)
{
	return pt ? pt->sync.full_flush_seq : 0;
}

#if defined(__x86_64__)
static void pg_qfree_frames(struct uk_pagetable *pt, __paddr_t paddr,
			    unsigned long pages)
{
	UK_ASSERT(pg_locked(pt));
	if (!pages)
		return;
	if (pt->sync.nr_qdefer > 0) {
		__paddr_t bytes = (__paddr_t)pages << UK_PAGING_PAGE_SHIFT;
		__paddr_t last_paddr =
			pt->sync.qdefer[pt->sync.nr_qdefer - 1].paddr;
		__paddr_t last_bytes =
			(__paddr_t)pt->sync.qdefer[pt->sync.nr_qdefer - 1].frames
			<< UK_PAGING_PAGE_SHIFT;

		if (last_paddr + last_bytes == paddr) {
			pt->sync.qdefer[pt->sync.nr_qdefer - 1].frames += pages;
			return;
		}
		if (paddr + bytes == last_paddr) {
			pt->sync.qdefer[pt->sync.nr_qdefer - 1].paddr = paddr;
			pt->sync.qdefer[pt->sync.nr_qdefer - 1].frames += pages;
			return;
		}
	}
	if (unlikely(pt->sync.nr_qdefer == UK_PAGING_PT_QDEFER_MAX)) {
		uk_paging_pt_mark_stale_global(pt);
		pg_sync_drain(pt);
	}
	UK_ASSERT(pt->sync.nr_qdefer < UK_PAGING_PT_QDEFER_MAX);
	pt->sync.qdefer[pt->sync.nr_qdefer].paddr = paddr;
	pt->sync.qdefer[pt->sync.nr_qdefer].frames = pages;
	pt->sync.nr_qdefer++;
}

void uk_paging_pt_qfree_frames(struct uk_pagetable *pt, __paddr_t paddr,
			       unsigned long frames)
{
	if (!pt || !frames)
		return;
	pg_qfree_frames(pt, paddr, frames);
}

unsigned long uk_paging_pt_qdrain_locked(struct uk_pagetable *pt)
{
	unsigned long freed = 0;
	unsigned int i;

	if (!pt)
		return 0;
	UK_ASSERT(pg_locked(pt));
	for (i = 0; i < pt->sync.nr_qdefer; i++)
		freed += pt->sync.qdefer[i].frames;
	uk_paging_pt_mark_stale_global(pt);
	pg_sync_drain(pt);
	UK_ASSERT(pt->sync.nr_qdefer == 0);
	return freed;
}

void uk_paging_pt_begin_quarantine_unmap(struct uk_pagetable *pt)
{
	UK_ASSERT(pt && pg_locked(pt));
	UK_ASSERT(!pt->sync.quarantine_unmap && !pt->sync.local_set_attr);
	pt->sync.quarantine_unmap = 1;
	pt->sync.op_leaves = 0;
	pt->sync.op_pages = 0;
}

unsigned long uk_paging_pt_end_quarantine_unmap(struct uk_pagetable *pt,
						unsigned long *leaves_out)
{
	unsigned long pages;

	UK_ASSERT(pt && pg_locked(pt));
	pt->sync.quarantine_unmap = 0;
	if (leaves_out)
		*leaves_out = pt->sync.op_leaves;
	pages = pt->sync.op_pages;
	pt->sync.op_leaves = 0;
	pt->sync.op_pages = 0;
	return pages;
}

void uk_paging_pt_begin_local_set_attr(struct uk_pagetable *pt)
{
	UK_ASSERT(pt && pg_locked(pt));
	UK_ASSERT(!pt->sync.quarantine_unmap && !pt->sync.local_set_attr);
	pt->sync.local_set_attr = 1;
	pt->sync.op_leaves = 0;
	pt->sync.op_pages = 0;
}

unsigned long uk_paging_pt_end_local_set_attr(struct uk_pagetable *pt)
{
	unsigned long leaves;

	UK_ASSERT(pt && pg_locked(pt));
	pt->sync.local_set_attr = 0;
	leaves = pt->sync.op_leaves;
	pt->sync.op_leaves = 0;
	pt->sync.op_pages = 0;
	return leaves;
}
#endif

void uk_paging_pt_mark_stale_range(struct uk_pagetable *pt, __vaddr_t vaddr,
				   __sz len)
{
	__vaddr_t vend;

	if (!pt || len == 0)
		return;
	UK_ASSERT(pg_locked(pt));
	if (!pt->sync.stale) {
		pt->sync.stale = 1;
		pt->sync.stale_all = 0;
		pt->sync.stale_owner = __NULL;
		pt->sync.stale_cpumask = ~0ULL;
		pt->sync.stale_va_min = UK_PAL_VADDR_INV;
		pt->sync.stale_va_max = 0;
	} else {
		pt->sync.stale_owner = __NULL;
		pt->sync.stale_cpumask = ~0ULL;
	}
	if (vaddr == UK_PAL_VADDR_INV || vaddr > __VADDR_MAX - len ||
	    (len >> UK_PAL_PAGE_SHIFT) > 64UL) {
		pt->sync.stale_all = 1;
		return;
	}
	if (!pt->sync.stale_all) {
		vend = vaddr + len;
		if (pt->sync.stale_va_min == UK_PAL_VADDR_INV ||
		    vaddr < pt->sync.stale_va_min)
			pt->sync.stale_va_min = vaddr;
		if (vend > pt->sync.stale_va_max)
			pt->sync.stale_va_max = vend;
	}
}

const void *uk_paging_pt_scope_owner(struct uk_pagetable *pt,
				     const void *owner)
{
	const void *prev;

	if (!pg_locked(pt))
		return __NULL;
	prev = pt->sync.local_owner;
	pt->sync.local_owner = owner;
	return prev;
}

__u64 uk_paging_pt_scope_cpumask(struct uk_pagetable *pt, __u64 cpumask)
{
	__u64 prev;

	if (!pg_locked(pt))
		return ~0ULL;
	prev = pt->sync.local_cpumask;
	pt->sync.local_cpumask = cpumask ? cpumask : ~0ULL;
	return prev;
}

static inline void pg_mark_stale_range(struct uk_pagetable *pt,
				       __vaddr_t vaddr, unsigned int lvl)
{
	if (!pt->sync.stale) {
		pt->sync.stale = 1;
		pt->sync.stale_all = 0;
		pt->sync.stale_owner = __NULL;
		pt->sync.stale_cpumask = 0;
		pt->sync.stale_va_min = UK_PAL_VADDR_INV;
		pt->sync.stale_va_max = 0;
		if (pt->sync.local_cpumask != ~0ULL)
			pt->sync.stale_cpumask = pt->sync.local_cpumask;
		else if (pt->sync.local_owner)
			pt->sync.stale_owner = pt->sync.local_owner;
		else
			pt->sync.stale_cpumask = ~0ULL;
	} else {
		if (pt->sync.local_cpumask != ~0ULL) {
			pt->sync.stale_cpumask |= pt->sync.local_cpumask;
		} else if (pt->sync.local_owner) {
			if (pt->sync.stale_owner &&
			    pt->sync.stale_owner != pt->sync.local_owner) {
				pt->sync.stale_owner = __NULL;
				pt->sync.stale_cpumask = ~0ULL;
			} else if (!pt->sync.stale_owner &&
				   pt->sync.stale_cpumask != ~0ULL) {
				pt->sync.stale_owner = pt->sync.local_owner;
			}
		} else {
			pt->sync.stale_owner = __NULL;
			pt->sync.stale_cpumask = ~0ULL;
		}
	}

	if (vaddr == UK_PAL_VADDR_INV || lvl > UK_PAL_PAGE_LEVEL) {
		pt->sync.stale_all = 1;
	} else if (!pt->sync.stale_all) {
		if (pt->sync.stale_va_min == UK_PAL_VADDR_INV ||
		    vaddr < pt->sync.stale_va_min)
			pt->sync.stale_va_min = vaddr;
		if (vaddr + UK_PAL_PAGE_SIZE > pt->sync.stale_va_max)
			pt->sync.stale_va_max = vaddr + UK_PAL_PAGE_SIZE;
	}
}

static inline void pg_mark_stale(struct uk_pagetable *pt)
{
	pg_mark_stale_range(pt, UK_PAL_VADDR_INV, UK_PAL_PAGE_LEVEL);
}

/* Shared non-leaf page-table pages may sit in remote paging-structure
 * caches across owners: always require a full cross-CPU shootdown.
 */
static inline void pg_mark_stale_global(struct uk_pagetable *pt)
{
	pt->sync.stale = 1;
	pt->sync.stale_all = 1;
	pt->sync.stale_owner = __NULL;
	pt->sync.stale_cpumask = ~0ULL;
}
#else /* !CONFIG_UKPLAT_SMP_SYNC */
#define pg_mark_stale_range(pt, va, lvl)	do { } while (0)
#define pg_mark_stale(pt)			do { } while (0)
#define pg_mark_stale_global(pt)		do { } while (0)
#endif /* !CONFIG_UKPLAT_SMP_SYNC */

int uk_paging_pt_set_active(struct uk_pagetable *pt)
{
	int rc;

	rc = uk_pal_pt_write_base(pt->pt_pbase);
	if (rc)
		return rc;

#ifdef CONFIG_UKPLAT_SMP_SYNC
	__atomic_store_n(&pg_active_pt, pt, __ATOMIC_RELEASE);
#else
	pg_active_pt = pt;
#endif

	return 0;
}

static int pg_pt_clone(struct uk_pagetable *pt_dst, struct uk_pagetable *pt_src,
		       unsigned long flags)
{
	unsigned int lvl = UK_PAL_PT_LEVELS - 1;
	__vaddr_t pt_vaddr_scache[UK_PAL_PT_LEVELS];
	__vaddr_t pt_vaddr_dcache[UK_PAL_PT_LEVELS];
	__vaddr_t pt_svaddr, pt_dvaddr;
	__paddr_t pt_dpaddr, pt_dpaddr_root;
	__pte_t pte;
	unsigned int pte_idx_cache[UK_PAL_PT_LEVELS];
	unsigned int pte_idx = 0;
	int rc;

	UK_ASSERT(pt_src->pt_vbase != UK_PAL_VADDR_INV);
	UK_ASSERT(pt_src->pt_pbase != UK_PAL_PADDR_INV);

	if (pt_dst != pt_src)
		memset_isr(pt_dst, 0, sizeof(struct uk_pagetable));

	/* Use the same frame allocator for the new page table */
	pt_dst->fa = pt_src->fa;

	pt_vaddr_scache[lvl] = pt_svaddr = pt_src->pt_vbase;

	/* Allocate a new top-level page table */
	rc = pg_pt_alloc(pt_dst, &pt_dvaddr, &pt_dpaddr_root, lvl);
	if (unlikely(rc))
		return rc;

	pt_vaddr_dcache[lvl] = pt_dvaddr;

	/* We should create a new page table hierarchy instead of doing a deep
	 * copy of the entire source page table. Cancel the copy. Note that
	 * this page table will be completely empty and thus do not map any
	 * code or data segments of the kernel.
	 */
	if (flags & UK_PAGING_PAGE_FLAG_CLONE_NEW)
		goto EXIT;

	do {
		rc = uk_pal_pte_read(pt_svaddr, lvl, pte_idx, &pte);
		if (unlikely(rc))
			goto EXIT_FREE;

		/* This is a page table. Copy it and descent. */
		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl) &&
		    !UK_PAL_PAGE_Lx_IS(pte, lvl)) {
			rc = pg_pt_alloc(pt_dst, &pt_dvaddr, &pt_dpaddr,
					 lvl - 1);
			if (unlikely(rc))
				goto EXIT_FREE;

			pt_svaddr = pgarch_pt_pte_to_vaddr(pt_src, pte, lvl);

			/* Set the PTE in the destination page table to point
			 * to the copy of the lower-level page table
			 */
			pte = uk_pal_pt_pte_create(pt_dpaddr, lvl, pte, lvl);

			rc = uk_pal_pte_write(pt_vaddr_dcache[lvl], lvl,
					      pte_idx, pte);
			if (unlikely(rc)) {
				pg_pt_free(pt_dst, pt_dvaddr, lvl - 1);
				goto EXIT_FREE;
			}

			pte_idx_cache[lvl] = pte_idx;

			UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
			lvl--;

			pt_vaddr_scache[lvl] = pt_svaddr;
			pt_vaddr_dcache[lvl] = pt_dvaddr;

			pte_idx = 0;
			continue;
		}

#ifdef CONFIG_LIBUKPAGING_STATS
		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
			UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, lvl));
			pt_dst->nr_lx_pages[lvl]++;
		}
#endif /* CONFIG_LIBUKPAGING_STATS */

		/* Copy whatever PTE we have here */
		rc = uk_pal_pte_write(pt_dvaddr, lvl, pte_idx, pte);
		if (unlikely(rc))
			goto EXIT_FREE;

		/* At this point we reached the last PTE in this page table and
		 * we have to walk up one level again.
		 */
		if (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) {
			do {
				/* If we reached the top level, stop. */
				if (lvl == UK_PAL_PT_LEVELS - 1)
					break;

				/* Go up one level */
				pte_idx = pte_idx_cache[++lvl];
				UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));
			} while (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1);

			pt_svaddr = pt_vaddr_scache[lvl];
			pt_dvaddr = pt_vaddr_dcache[lvl];
		}

		pte_idx++;
	} while (pte_idx < UK_PAL_PT_Lx_PTES(lvl));

EXIT:
	UK_ASSERT(lvl == UK_PAL_PT_LEVELS - 1);

	/* We successfully created a new page table hierarchy. Now assign it to
	 * the destination page table. We do not free any existing page tables,
	 * but assume that the caller provided us an uninitialized page table or
	 * dst and src are the same.
	 */
	pt_dst->pt_vbase = pt_vaddr_dcache[UK_PAL_PT_LEVELS - 1];
	pt_dst->pt_pbase = pt_dpaddr_root;

	return 0;

EXIT_FREE:
	pg_page_unmap(pt_dst, pt_vaddr_dcache[UK_PAL_PT_LEVELS - 1],
		      UK_PAL_PT_LEVELS - 1, UK_PAL_VADDR_INV, __SZ_MAX,
		      UK_PAGING_PAGE_FLAG_KEEP_FRAMES);

	pg_pt_free(pt_dst, pt_vaddr_dcache[UK_PAL_PT_LEVELS - 1],
		   UK_PAL_PT_LEVELS - 1);

	return rc;
}

int uk_paging_pt_init(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	static __u8 initialized; /* = 0 on startup */
#ifndef CONFIG_PLAT_HYPERLIGHT
	unsigned int lvl;
#endif /* !CONFIG_PLAT_HYPERLIGHT */
	int rc;

	/* If this is the first time we setup a new page table, perform
	 * architecture-dependent initialization of the paging API
	 */
	if (!initialized) {
		rc = uk_pal_paging_init();
		if (unlikely(rc))
			return rc;

		/* Find out largest supported level that can map a page.
		 * Hyperlight SMP supports 2 MiB L2 leaves; 1-vCPU snapshot
		 * configurations remain 4 KiB-only so snapshot dirtiness and
		 * post-restore scratch growth stay bounded to HL_FA_CHUNK.
		 */
#ifndef CONFIG_PLAT_HYPERLIGHT
		for (lvl = UK_PAL_PT_LEVELS - 1; lvl > UK_PAL_PAGE_LEVEL; lvl--)
			if (UK_PAL_PAGE_Lx_HAS(lvl)) {
				pg_page_largest_level = lvl;
				break;
			}
#elif CONFIG_HYPERLIGHT_SMP && defined(UK_PAL_PAGE_LARGE_LEVEL)
		if (UK_PAL_PAGE_Lx_HAS(UK_PAL_PAGE_LARGE_LEVEL))
			pg_page_largest_level = UK_PAL_PAGE_LARGE_LEVEL;
#endif /* !CONFIG_PLAT_HYPERLIGHT */

		initialized = 1;
	}

	UK_ASSERT(start <= __PADDR_MAX - len);
	UK_ASSERT(uk_pal_paddr_range_isvalid(start, len));

	/* Initialize the frame allocator and any architecture-dependent parts
	 * of the new page table
	 */
	memset_isr(pt, 0, sizeof(struct uk_pagetable));

	rc = pgarch_pt_init(pt, start, len);
	if (unlikely(rc))
		return rc;

	/* Allocate a new top-level page table */
	rc = pg_pt_alloc(pt, &pt->pt_vbase, &pt->pt_pbase,
			 UK_PAL_PT_LEVELS - 1);
	if (unlikely(rc))
		return rc;

#if CONFIG_LIBUKPAGING_DIRECTMAP
	/* FIXME: The direct-mapped page table is an architecture-specific
	 * abstraction, so it should be mapped by the pgarch_ API. What
	 * currently prevents us from doing so is that upon pgarch_pt_init()
	 * we haven't yet allocated a top-level pagetable.
	 *
	 * Options:
	 * 1. Move both the allocation of the top-level page table to
	 *    pgarch_pt_init() and make it a requriement that it is
	 *    initialized by that function. Move mapping of the direct
	 *    mapped region into pgarch_pt_init(). Requires that the
	 *    pgarch layer has access to pg_pt_alloc() and pg_pt_map().
	 *
	 * 2. Create a pgarch_pt_post_init() and move mapping of the
	 *    direct-mapped region there. It also requires mapping
	 *    capabilities from pgarch.
	 */
	rc = pg_page_mapx(pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1,
			  PGARCH_DIRECTMAP_AREA_START, /* vaddr */
			  0x00000000, /* paddr */
			  PGARCH_DIRECTMAP_AREA_SIZE, /* len */
			  UK_PAL_PAGE_ATTR_PROT_READ | UK_PAL_PAGE_ATTR_PROT_WRITE, /* attr */
			  0, /* flags */
			  UK_PAL_PT_Lx_PTE_INVALID(UK_PAL_PAGE_LEVEL),
			  UK_PAL_PAGE_LEVEL, NULL);
	if (unlikely(rc))
		return rc;
#endif /* CONFIG_LIBUKPAGING_DIRECTMAP */

#ifdef CONFIG_LIBUKPAGING_STATS
	/* If we have stats active, we need to discover all mappings etc. We
	 * simplify this by just cloning the page table hierarchy.
	 */
	rc = pg_pt_clone(pt, pt, 0);
	if (unlikely(rc))
		return rc;
#endif

	return 0;
}

int uk_paging_pt_add_mem(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	if (len == 0)
		return 0;

	UK_ASSERT(start <= __PADDR_MAX - len);
	UK_ASSERT(uk_pal_paddr_range_isvalid(start, len));

	return pgarch_pt_add_mem(pt, start, len);
}

int uk_paging_pt_clone(struct uk_pagetable *pt, struct uk_pagetable *pt_src,
		       unsigned long flags)
{
	int rc;

	UK_ASSERT(pt != pt_src);

	uk_paging_pt_lock(pt_src);
	rc = pg_pt_clone(pt, pt_src, flags);
	uk_paging_pt_unlock(pt_src);
	return rc;
}

static void pg_assert_pt_freeable(const struct uk_pagetable *pt)
{
	const struct uk_pagetable *active;
#ifdef CONFIG_UKPLAT_SMP_SYNC
	unsigned int i;

	for (i = 0; i < CONFIG_UKPLAT_CPU_MAXCOUNT; i++) {
		active = __atomic_load_n(&pg_active_pt_cpu[i],
					 __ATOMIC_ACQUIRE);
		if (unlikely(active &&
			     (active == pt || active->pt_pbase == pt->pt_pbase)))
			UK_CRASH("Cannot free active page table %p (root 0x%lx) on CPU %u\n",
				 pt, (unsigned long)pt->pt_pbase, i);
	}
	if (unlikely(ukplat_smp_pt_bound(pt)))
		UK_CRASH("Cannot free page table %p (root 0x%lx) bound to started AP\n",
			 pt, (unsigned long)pt->pt_pbase);
#else /* !CONFIG_UKPLAT_SMP_SYNC */
	active = pg_active_pt;
	if (unlikely(active &&
		     (active == pt || active->pt_pbase == pt->pt_pbase)))
		UK_CRASH("Cannot free active page table %p (root 0x%lx)\n",
			 pt, (unsigned long)pt->pt_pbase);
#endif /* !CONFIG_UKPLAT_SMP_SYNC */
}

int uk_paging_pt_free(struct uk_pagetable *pt, unsigned long flags)
{
	int rc;

	if (unlikely(!pt || pt->pt_vbase == UK_PAL_VADDR_INV ||
		     pt->pt_pbase == UK_PAL_PADDR_INV))
		UK_CRASH("Invalid page table in uk_paging_pt_free: %p\n", pt);

	uk_paging_pt_lock(pt);
	pg_assert_pt_freeable(pt);
	rc = pg_page_unmap(pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1,
			   UK_PAL_VADDR_INV, __SZ_MAX,
			   flags & UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	if (unlikely(rc))
		goto out;

	/* Also free the top-level page table */
	pg_pt_free(pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1);

	pt->pt_vbase = UK_PAL_VADDR_INV;
	pt->pt_pbase = UK_PAL_PADDR_INV;
out:
	uk_paging_pt_unlock(pt);
	return rc;
}

static inline int pg_pt_walk(struct uk_pagetable *pt, __vaddr_t *pt_vaddr,
			     __vaddr_t vaddr, unsigned int *level,
			     unsigned int to_level, __pte_t *pte)
{
	unsigned int lvl = *level;
	__pte_t lpte;
	int rc;

	while (lvl > to_level) {
		rc = uk_pal_pte_read(*pt_vaddr, lvl,
				     UK_PAL_PT_Lx_IDX(vaddr, lvl),
				     &lpte);
		if (unlikely(rc))
			goto EXIT;

		if (!UK_PAL_PT_Lx_PTE_PRESENT(lpte, lvl) ||
		    UK_PAL_PAGE_Lx_IS(lpte, lvl))
			goto EXIT;

		*pt_vaddr = pgarch_pt_pte_to_vaddr(pt, lpte, lvl);
		lvl--;
	}

	UK_ASSERT(lvl == to_level);
	rc = uk_pal_pte_read(*pt_vaddr, lvl, UK_PAL_PT_Lx_IDX(vaddr, to_level),
			     &lpte);

EXIT:
	*level = lvl;
	*pte = lpte;

	return rc;
}

int uk_paging_pt_walk(struct uk_pagetable *pt, __vaddr_t vaddr,
		      unsigned int *level, __vaddr_t *pt_vaddr,
		      __pte_t *pte)
{
	unsigned int lvl = UK_PAL_PT_LEVELS - 1;
	unsigned int to_lvl = (level) ? *level : UK_PAL_PAGE_LEVEL;
	__vaddr_t tmp_pt_vaddr = pt->pt_vbase;
	__pte_t tmp_pte;
	int rc;

	UK_ASSERT(pt->pt_vbase != UK_PAL_VADDR_INV);
	UK_ASSERT(pt->pt_pbase != UK_PAL_PADDR_INV);

	UK_ASSERT(uk_pal_vaddr_isvalid(vaddr));
	UK_ASSERT(to_lvl < UK_PAL_PT_LEVELS);

	/* A caller that uses *pt_vaddr afterwards must hold the lock */
	uk_paging_pt_lock(pt);
	rc = pg_pt_walk(pt, &tmp_pt_vaddr, vaddr, &lvl, to_lvl, &tmp_pte);
	uk_paging_pt_unlock(pt);

	if (pt_vaddr)
		*pt_vaddr = tmp_pt_vaddr;
	if (level)
		*level = lvl;
	if (pte)
		*pte = tmp_pte;

	return rc;
}

#define PG_Lx_L0_PAGES(lvl)					\
	(1UL << (UK_PAL_PAGE_Lx_SHIFT(lvl) - UK_PAL_PAGE_Lx_SHIFT(0)))

static inline int pg_falloc(struct uk_pagetable *pt, __paddr_t *paddr,
			    unsigned int level)
{
	unsigned long pages = PG_Lx_L0_PAGES(level);

	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	UK_ASSERT(pt->fa->falloc);

	return pt->fa->falloc(pt->fa, paddr, pages, FALLOC_FLAG_ALIGNED);
}

#ifdef CONFIG_UKPLAT_SMP_SYNC
static inline void pg_ffree_frames(struct uk_pagetable *pt, __paddr_t paddr,
				   unsigned long pages)
{
	/* An unlocked table is private to its builder (clone, init) */
	if (!pg_locked(pt)) {
		pg_ffree_now(pt, paddr, pages);
		return;
	}
	if (pt->sync.nr_defer > 0) {
		__paddr_t bytes = (__paddr_t)pages << UK_PAGING_PAGE_SHIFT;
		__paddr_t last_paddr =
			pt->sync.defer[pt->sync.nr_defer - 1].paddr;
		__paddr_t last_bytes =
			(__paddr_t)pt->sync.defer[pt->sync.nr_defer - 1].frames
			<< UK_PAGING_PAGE_SHIFT;

		if (last_paddr + last_bytes == paddr) {
			pt->sync.defer[pt->sync.nr_defer - 1].frames += pages;
			return;
		}
		if (paddr + bytes == last_paddr) {
			pt->sync.defer[pt->sync.nr_defer - 1].paddr = paddr;
			pt->sync.defer[pt->sync.nr_defer - 1].frames += pages;
			return;
		}
	}
	if (pt->sync.nr_defer == UK_PAGING_PT_DEFER_MAX)
		pg_sync_drain(pt);
	pt->sync.defer[pt->sync.nr_defer].paddr = paddr;
	pt->sync.defer[pt->sync.nr_defer].frames = pages;
	pt->sync.nr_defer++;
}

static inline void pg_ffree(struct uk_pagetable *pt, __paddr_t paddr,
			    unsigned int level)
{
	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	pg_ffree_frames(pt, paddr, PG_Lx_L0_PAGES(level));
}

void uk_paging_pt_free_frames(struct uk_pagetable *pt, __paddr_t paddr,
			      unsigned long frames)
{
	if (!frames)
		return;
	pg_ffree_frames(pt, paddr, frames);
}

static __noinline void pg_ffree_now(struct uk_pagetable *pt, __paddr_t paddr,
				    unsigned long pages)
{
	int rc __maybe_unused;
#else /* !CONFIG_UKPLAT_SMP_SYNC */
static __noinline void pg_ffree_now(struct uk_pagetable *pt, __paddr_t paddr,
				    unsigned long pages);

static inline void pg_ffree(struct uk_pagetable *pt, __paddr_t paddr,
			    unsigned int level)
{
	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	pg_ffree_now(pt, paddr, PG_Lx_L0_PAGES(level));
}

void uk_paging_pt_free_frames(struct uk_pagetable *pt, __paddr_t paddr,
			      unsigned long frames)
{
	if (!frames)
		return;
	pg_ffree_now(pt, paddr, frames);
}

static __noinline void pg_ffree_now(struct uk_pagetable *pt, __paddr_t paddr,
				    unsigned long pages)
{
	int rc __maybe_unused;
#endif /* !CONFIG_UKPLAT_SMP_SYNC */

	UK_ASSERT(pt->fa->ffree);
	rc = pt->fa->ffree(pt->fa, paddr, pages);

	/* We expect the free to succeed or to fail with -EFAULT if
	 * the address is not in the range managed by the allocator (e.g.,
	 * mapping of the kernel code segment), or -ENOMEM if the memory has
	 * not been previously allocated or already been freed (e.g., due to
	 * a stale mapping or multiple mappings pointing to the same frame
	 * during unmap). We silently ignore all of these as the frame
	 * allocator must be able to gracefully handle these scenarios. Just
	 * capture unexpected errors with this assert.
	 */
	UK_ASSERT(rc == 0 || rc == -EFAULT || rc == -ENOMEM);
}

static inline int pg_pt_alloc(struct uk_pagetable *pt, __vaddr_t *pt_vaddr,
			      __paddr_t *pt_paddr, unsigned int level)
{
	__pte_t invalid;
	__paddr_t new_pt_paddr = UK_PAL_PADDR_INV;
	__vaddr_t new_pt_vaddr;
	unsigned int i;
#ifdef CONFIG_UKPLAT_SMP_SYNC
	int retried = 0;
#endif
	int rc;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	invalid = UK_PAL_PT_Lx_PTE_INVALID(level);

#ifdef CONFIG_UKPLAT_SMP_SYNC
retry:
	__asm__ __volatile__("" : "+r"(retried));
#endif
	rc = pg_falloc(pt, &new_pt_paddr, UK_PAL_PAGE_LEVEL);
#ifdef CONFIG_UKPLAT_SMP_SYNC
	if (unlikely(rc) && !retried && pg_locked(pt) &&
	    (pt->sync.nr_defer > 0
#if defined(__x86_64__)
	     || pt->sync.nr_qdefer > 0
#endif
	    )) {
		retried = 1;
		uk_paging_pt_mark_stale_global(pt);
		pg_sync_drain(pt);
		new_pt_paddr = UK_PAL_PADDR_INV;
		goto retry;
	}
#endif
	if (unlikely(rc))
		return rc;

	new_pt_vaddr = pgarch_pt_map(pt, new_pt_paddr, level);
	if (unlikely(new_pt_vaddr == UK_PAL_VADDR_INV))
		goto EXIT_FREE;

	/* Clear the page table */
	for (i = 0; i < UK_PAL_PT_Lx_PTES(level); ++i) {
		rc = uk_pal_pte_write(new_pt_vaddr, level, i, invalid);
		if (unlikely(rc))
			goto EXIT_FREE;
	}

#ifdef CONFIG_LIBUKPAGING_STATS
	pt->nr_pt_pages[level]++;
#endif /* CONFIG_LIBUKPAGING_STATS */

	*pt_vaddr = new_pt_vaddr;
	*pt_paddr = new_pt_paddr;

	return 0;

EXIT_FREE:
	pg_ffree(pt, new_pt_paddr, level);
	return -ENOMEM;
}

static inline void pg_pt_free(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			      unsigned int level)
{
	__paddr_t pt_paddr;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);

	pt_paddr = pgarch_pt_unmap(pt, pt_vaddr, level);
	UK_ASSERT(pt_paddr != UK_PAL_PADDR_INV);

#ifdef CONFIG_UKPLAT_SMP_SYNC
	if (pg_locked(pt))
		pg_mark_stale_global(pt);
#endif
	pg_ffree(pt, pt_paddr, UK_PAL_PAGE_LEVEL);

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(pt->nr_pt_pages[level] > 0);
	pt->nr_pt_pages[level]--;
#endif /* CONFIG_LIBUKPAGING_STATS */
}

static inline int pg_largest_level(__vaddr_t vaddr, __paddr_t paddr, __sz len,
				   unsigned int max_lvl)
{
	unsigned int lvl = max_lvl;

	while (lvl > UK_PAL_PAGE_LEVEL) {
		if (UK_PAL_PAGE_Lx_HAS(lvl) &&
		    UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl) &&
		    UK_PAL_PAGE_Lx_ALIGNED(paddr, lvl) &&
		    UK_PAL_PAGE_Lx_SIZE(lvl) <= len)
			return lvl;

		lvl--;
	}

	return lvl;
}

static int pg_page_mapx(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			unsigned int level, __vaddr_t vaddr, __paddr_t paddr,
			__sz len, unsigned long attr, unsigned long flags,
			__pte_t tmpl, unsigned int tmpl_level,
			struct uk_paging_page_mapx *mapx)
{
	unsigned int to_lvl = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	unsigned int max_lvl = pg_page_largest_level;
	unsigned int lvl = level;
	unsigned int tmp_lvl;
	__vaddr_t pt_vaddr_cache[UK_PAL_PT_LEVELS];
	__paddr_t pt_paddr;
	__pte_t pte, orig_pte;
	__sz page_size;
	unsigned int pte_idx;
	int rc, alloc_pmem, mapx_pmem;

	UK_ASSERT(len > 0);
	UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(len, to_lvl));
	UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, to_lvl));
	UK_ASSERT(uk_pal_vaddr_range_isvalid(vaddr, len));

	if (paddr != UK_PAL_PADDR_INV) {
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(paddr, to_lvl));
		UK_ASSERT(paddr <= __PADDR_MAX - len);
		UK_ASSERT(uk_pal_paddr_range_isvalid(paddr, len));

		alloc_pmem = 0;
		mapx_pmem = (mapx != __NULL && paddr == 0);
	} else {
		alloc_pmem = 1;
		mapx_pmem = 0;
	}

	if (!(flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE)) {
		if (level < max_lvl)
			max_lvl = level;

		to_lvl = pg_largest_level(vaddr, paddr, len, max_lvl);
	}

	UK_ASSERT(lvl >= to_lvl);
	pt_vaddr_cache[lvl] = pt_vaddr;

	pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
	page_size = UK_PAL_PAGE_Lx_SIZE(lvl);

	do {
		/* This loop is responsible for walking the page table down
		 * until we reach the desired level. If there is a page table
		 * missing on the way it is allocated and linked.
		 */
		while (lvl > to_lvl) {
			/* We are too high and need to walk further down */
			rc = uk_pal_pte_read(pt_vaddr, lvl, pte_idx, &pte);
			if (unlikely(rc))
				return rc;
			if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
				/* If there is already a larger page mapped
				 * at this address and we have a mapx, we
				 * split the page until we reach the target
				 * level and let the mapx decide what to do.
				 * Otherwise, we bail out.
				 */
				if (UK_PAL_PAGE_Lx_IS(pte, lvl)) {
					if (!mapx)
						return -EEXIST;

					rc = pg_page_split(pt, pt_vaddr, vaddr,
							   lvl);
					if (unlikely(rc))
						return rc;

					continue;
				}

				pt_vaddr = pgarch_pt_pte_to_vaddr(pt, pte, lvl);
			} else {
				__vaddr_t new_pt_vaddr;
				__pte_t cur_pte;

				/* There is nothing here, not even a page table.
				 * So allocate a new one and link it.
				 */
				rc = pg_pt_alloc(pt, &new_pt_vaddr, &pt_paddr,
						 lvl - 1);
				if (unlikely(rc))
					return rc;

				/* Re-read in case a nested fault installed the
				 * intermediate table while pg_pt_alloc() ran.
				 */
				rc = uk_pal_pte_read(pt_vaddr_cache[lvl], lvl,
						     pte_idx, &cur_pte);
				if (unlikely(rc)) {
					pg_pt_free(pt, new_pt_vaddr, lvl - 1);
					return rc;
				}
				if (unlikely(UK_PAL_PT_Lx_PTE_PRESENT(cur_pte,
								      lvl))) {
					pg_pt_free(pt, new_pt_vaddr, lvl - 1);
					continue;
				}

				if (!(flags & UK_PAGING_PAGE_FLAG_KEEP_PTES))
					pte = tmpl;
				else
					tmpl_level = lvl;

				pte = uk_pal_pt_pte_create(pt_paddr, lvl, pte, tmpl_level);
				rc = uk_pal_pte_write(pt_vaddr_cache[lvl], lvl,
						      pte_idx, pte);
				if (unlikely(rc)) {
					pg_pt_free(pt, new_pt_vaddr, lvl - 1);
					return rc;
				}
				pt_vaddr = new_pt_vaddr;
			}

			UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
			lvl--;

			pt_vaddr_cache[lvl] = pt_vaddr;

			pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
			page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
		}

		UK_ASSERT(lvl == to_lvl);
		UK_ASSERT(UK_PAL_PAGE_Lx_HAS(lvl));

		/* At this point, we are at the target level and know that
		 * pages can be mapped at this level.
		 */
		rc = uk_pal_pte_read(pt_vaddr, lvl, pte_idx, &pte);
		if (unlikely(rc))
			return rc;

		orig_pte = pte;

		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
			/* If an empty retained L1 page table occupies a slot
			 * where we want to map a large page, allocate/prepare
			 * the large leaf first and unlink the empty L1 table
			 * via Break-Before-Make only once backing succeeds.
			 */
			if (!UK_PAL_PAGE_Lx_IS(pte, lvl) &&
			    lvl == UK_PAL_PAGE_LEVEL + 1) {
				__vaddr_t child_v =
					pgarch_pt_pte_to_vaddr(pt, pte, lvl);
				unsigned int ci;
				int empty = 1;

				for (ci = 0;
				     ci < UK_PAL_PT_Lx_PTES(UK_PAL_PAGE_LEVEL);
				     ci++) {
					__pte_t cpte;

					if (uk_pal_pte_read(child_v,
							    UK_PAL_PAGE_LEVEL,
							    ci, &cpte) ||
					    cpte != UK_PAL_PT_Lx_PTE_INVALID(
							    UK_PAL_PAGE_LEVEL)) {
						empty = 0;
						break;
					}
				}
				if (empty) {
					__pte_t new_pte;

					if (alloc_pmem) {
						paddr = UK_PAL_PADDR_INV;
						rc = pg_falloc(pt, &paddr, lvl);
						if (unlikely(rc))
							goto TOO_BIG;
					}
					UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr,
									 lvl));
					UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(paddr,
									 lvl));
					new_pte = (flags &
						   UK_PAGING_PAGE_FLAG_KEEP_PTES) ?
						uk_pal_pte_create(paddr, attr,
								  lvl, orig_pte,
								  lvl) :
						uk_pal_pte_create(paddr, attr,
								  lvl, tmpl,
								  tmpl_level);
					if (mapx) {
						UK_ASSERT(mapx->map);
						rc = mapx->map(pt, vaddr,
							       pt_vaddr, lvl,
							       &new_pte,
							       mapx->ctx);
						if (unlikely(rc)) {
							if (alloc_pmem)
								pg_ffree(pt,
									 paddr,
									 lvl);
							if (rc ==
							    UK_PAGING_PAGE_MAPX_ESKIP)
								goto NEXT_PTE;
							if (rc ==
							    UK_PAGING_PAGE_MAPX_ETOOBIG) {
								rc = -ENOMEM;
								goto TOO_BIG;
							}
							UK_ASSERT(rc < 0);
							return rc;
						}
					}
					rc = uk_pal_pte_write(
						pt_vaddr, lvl, pte_idx,
						UK_PAL_PT_Lx_PTE_INVALID(lvl));
					if (unlikely(rc)) {
						if (alloc_pmem)
							pg_ffree(pt, paddr,
								 lvl);
						return rc;
					}
					pg_mark_stale_global(pt);
					if (pt == pg_active_pt) {
						uk_pal_tlb_flush_entry(vaddr);
#ifdef CONFIG_UKPLAT_SMP_SYNC
						if (pg_locked(pt))
							pg_sync_tlb(pt);
						else
							ukplat_smp_sync();
#endif
					}
					pg_pt_free(pt, child_v,
						   UK_PAL_PAGE_LEVEL);
					pte = new_pte;
					orig_pte =
						UK_PAL_PT_Lx_PTE_INVALID(lvl);
					goto write_target_pte;
				}
			}

			/* It could be that there is a page table linked at
			 * this PTE. In this case, descend further down unless
			 * the caller forced this page size.
			 */
			if (!UK_PAL_PAGE_Lx_IS(pte, lvl)) {
				if (flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE)
					return -EEXIST;

				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
				to_lvl = pg_largest_level(0, 0, __SZ_MAX,
							  lvl - 1);
				UK_ASSERT(to_lvl < lvl);

				continue;
			}

			/* This is not a page table. However, we are on the
			 * correct level. If we have a mapping function we let
			 * the mapping function decide what we should do with
			 * the existing mapping. Otherwise, bail out.
			 */
			if (!mapx)
				return -EEXIST;

			paddr = UK_PAL_PT_Lx_PTE_PADDR(pte, lvl);
		} else if (alloc_pmem) {
			UK_ASSERT(!UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl));

			paddr = UK_PAL_PADDR_INV;
			rc = pg_falloc(pt, &paddr, lvl);
			if (unlikely(rc)) {
TOO_BIG:
				/* We could not allocate a contiguous,
				 * self-aligned block of physical memory with
				 * the requested size. If we should map largest
				 * possible size, we reduce page size.
				 */
				if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) ||
				    lvl == UK_PAL_PAGE_LEVEL)
					return rc;

				/* Find lower level that allows to map pages */
				to_lvl = pg_largest_level(0, 0, __SZ_MAX,
							  lvl - 1);
				UK_ASSERT(to_lvl < lvl);

				/* Restrict following mappings */
				max_lvl = to_lvl;

				continue;
			}

			/* If something goes wrong in the following, we must
			 * free the physical memory!
			 */
		}

		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl));
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(paddr, lvl));

		if (!(flags & UK_PAGING_PAGE_FLAG_KEEP_PTES))
			pte = tmpl;
		else
			tmpl_level = lvl;

		pte = uk_pal_pte_create(paddr, attr, lvl, pte, tmpl_level);

		if (mapx) {
			/* pte will always be prepared with the PTE that we
			 * intend to write if the mapx returns success.
			 * Accessing the current PTE can be done by reading it
			 * from the page table.
			 */
			UK_ASSERT(mapx->map);
			rc = mapx->map(pt, vaddr, pt_vaddr, lvl, &pte,
				       mapx->ctx);
			if (unlikely(rc)) {
				if (alloc_pmem &&
				    !UK_PAL_PT_Lx_PTE_PRESENT(orig_pte, lvl))
					pg_ffree(pt, paddr, lvl);

				if (rc == UK_PAGING_PAGE_MAPX_ESKIP)
					goto NEXT_PTE;

				if (rc == UK_PAGING_PAGE_MAPX_ETOOBIG) {
					rc = -ENOMEM;
					goto TOO_BIG;
				}

				UK_ASSERT(rc < 0);
				return rc;
			}
		}

write_target_pte:
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(UK_PAL_PT_Lx_PTE_PADDR(pte, lvl), lvl));

		rc = uk_pal_pte_write(pt_vaddr, lvl, pte_idx, pte);
		if (unlikely(rc)) {
			if (alloc_pmem &&
			    !UK_PAL_PT_Lx_PTE_PRESENT(orig_pte, lvl))
				pg_ffree(pt, paddr, lvl);

			return rc;
		}

#ifdef CONFIG_LIBUKPAGING_STATS
		if (!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP))
			pt->nr_lx_pages[lvl]++;
#endif /* CONFIG_LIBUKPAGING_STATS */

		if (UK_PAL_PT_Lx_PTE_PRESENT(orig_pte, lvl)) {
			pg_mark_stale(pt);
			if (pt == pg_active_pt)
				uk_pal_tlb_flush_entry(vaddr);
		}

NEXT_PTE:
		UK_ASSERT(len >= page_size);
		len -= page_size;

		if (len == 0)
			break;

		UK_ASSERT(vaddr <= __VADDR_MAX - page_size);
		UK_ASSERT(paddr <= __PADDR_MAX - page_size);

		/* We need to map more pages. If we have reached the last PTE
		 * in this page table, we have to walk up again until we reach
		 * a page table where this is not the last PTE. We then walk
		 * down to the target level again.
		 */
		if (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) {
			do {
				UK_ASSERT(lvl <= level);

				/* Go up one level */
				pte_idx = UK_PAL_PT_Lx_IDX(vaddr, ++lvl);
				UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));
			} while (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1);

			pt_vaddr = pt_vaddr_cache[lvl];

			vaddr += page_size;
			if (mapx_pmem)
				paddr = 0;
			else
				paddr += page_size;

			/* When we reach the last PTE in a page table, this is
			 * always a point where the vaddr will be aligned to a
			 * larger page size, if existing. So re-evaluate the
			 * target level.
			 */
			if (!(flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE)) {
				/* Custom mappers may mix 4 KiB and large runs:
				 * allow large mappings again at table edges.
				 */
				if (!alloc_pmem && mapx) {
					max_lvl = pg_page_largest_level;
					if (level < max_lvl)
						max_lvl = level;
				}
				/* The new target level must not be larger than
				 * the updated current level as we know there
				 * are page tables down to that level anyways.
				 */
				tmp_lvl = (max_lvl > lvl) ? lvl : max_lvl;
				if (alloc_pmem)
					paddr = UK_PAL_PADDR_INV;

				to_lvl = pg_largest_level(vaddr, paddr, len,
							  tmp_lvl);
				UK_ASSERT(to_lvl <= lvl);
			}

			page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
		} else {
			vaddr += page_size;
			if (mapx_pmem)
				paddr = 0;
			else
				paddr += page_size;

			if (len < page_size) {
				UK_ASSERT(!(flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE));

				/* We should not map another whole page at the
				 * current level. We therefore search for the
				 * next smaller page size, that fits the
				 * remaining len. Since we know addresses are
				 * aligned at this level, we know that they
				 * will implicitly be aligned for all lower
				 * levels.
				 */
				to_lvl = pg_largest_level(0, 0, len, lvl - 1);
				UK_ASSERT(to_lvl < lvl);
			}
		}

		pte_idx++;
		UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));

	} while (1);

	return 0;
}

int uk_paging_page_mapx(struct uk_pagetable *pt, __vaddr_t vaddr,
			__paddr_t paddr, unsigned long pages,
			unsigned long attr, unsigned long flags,
			struct uk_paging_page_mapx *mapx)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len;
	int rc;

	if (unlikely(pages == 0))
		return 0;

	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
	UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

	len = pages * UK_PAL_PAGE_Lx_SIZE(level);

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP));
#endif /* CONFIG_LIBUKPAGING_STATS */

	UK_ASSERT(pt->pt_vbase != UK_PAL_VADDR_INV);
	UK_ASSERT(pt->pt_pbase != UK_PAL_PADDR_INV);

	UK_ASSERT(vaddr <= __VADDR_MAX - len);

	uk_paging_pt_lock(pt);
	rc = pg_page_mapx(pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1, vaddr,
			  paddr, len, attr, flags,
			  UK_PAL_PT_Lx_PTE_INVALID(UK_PAL_PAGE_LEVEL),
			  UK_PAL_PAGE_LEVEL, mapx);
	uk_paging_pt_unlock(pt);
	return rc;
}

static int pg_page_split(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 __vaddr_t vaddr, unsigned int level)
{
	unsigned int to_lvl;
	__vaddr_t new_pt_vaddr;
	__paddr_t new_pt_paddr;
	__paddr_t paddr;
	__pte_t pte;
	unsigned long attr;
	unsigned long flags;
	int rc;

	UK_ASSERT(level > UK_PAL_PAGE_LEVEL);
	UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
	UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, level));

	rc = uk_pal_pte_read(pt_vaddr, level, UK_PAL_PT_Lx_IDX(vaddr, level),
			     &pte);
	if (unlikely(rc))
		return rc;

	UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, level));

	attr = uk_pal_attr_from_pte(pte, level);

	/* Find the next smaller page size */
	to_lvl = pg_largest_level(vaddr, 0, __SZ_MAX, level - 1);
	UK_ASSERT(to_lvl <= level - 1);

	/* Create a page table that will hold all mappings and potential
	 * child tables.
	 */
	rc = pg_pt_alloc(pt, &new_pt_vaddr, &new_pt_paddr, level - 1);
	if (unlikely(rc))
		return rc;

	flags = UK_PAGING_PAGE_FLAG_SIZE(to_lvl) |
		UK_PAGING_PAGE_FLAG_FORCE_SIZE;
#ifdef CONFIG_LIBUKPAGING_STATS
	flags |= UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP;
#endif /* CONFIG_LIBUKPAGING_STATS */

	/* Create mappings of the next smaller page size that map the same
	 * contiguous range of physical memory than the input page
	 */
	paddr = UK_PAL_PT_Lx_PTE_PADDR(pte, level);

	UK_ASSERT(vaddr <= __VADDR_MAX - UK_PAL_PAGE_Lx_SIZE(level));

	rc = pg_page_mapx(pt, new_pt_vaddr, level - 1, vaddr, paddr,
			  UK_PAL_PAGE_Lx_SIZE(level), attr, flags, pte,
			  level, NULL);
	if (unlikely(rc))
		goto EXIT_FREE;

	/* Break-before-make: ensure all child PTE writes are visible, clear
	 * the large-page descriptor, and complete TLB invalidation across
	 * online CPUs before linking the child page table.
	 */
#if defined(__aarch64__)
	__asm__ __volatile__("dsb ishst" ::: "memory");
#else
	uk_arch_wmb();
#endif

	rc = uk_pal_pte_write(pt_vaddr, level,
			      UK_PAL_PT_Lx_IDX(vaddr, level),
			      UK_PAL_PT_Lx_PTE_INVALID(level));
	if (unlikely(rc))
		goto EXIT_FREE;

	pg_mark_stale_global(pt);
	if (pt == pg_active_pt) {
		uk_pal_tlb_flush_entry(vaddr);
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
		pt->sync.stale = 0;
		pt->sync.stale_owner = __NULL;
		ukplat_smp_sync();
		pt->sync.full_flush_seq++;
		(void)pg_qdefer_drain_ready(pt);
#endif
	}

	/* Update the original PTE to point to the split page */
	pte = uk_pal_pt_pte_create(new_pt_paddr, level - 1, pte, level);

	rc = uk_pal_pte_write(pt_vaddr, level,
			      UK_PAL_PT_Lx_IDX(vaddr, level), pte);
	if (unlikely(rc))
		goto EXIT_FREE;

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(pt->nr_lx_pages[level] > 0);
	pt->nr_lx_pages[level]--;
	pt->nr_lx_pages[to_lvl] += UK_PAL_PAGE_Lx_SIZE(level) /
				   UK_PAL_PAGE_Lx_SIZE(to_lvl);
	pt->nr_lx_splits[level]++;
#endif /* CONFIG_LIBUKPAGING_STATS */

	return 0;

EXIT_FREE:
	flags = UK_PAGING_PAGE_FLAG_KEEP_FRAMES;
#ifdef CONFIG_LIBUKPAGING_STATS
	flags |= UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP;
#endif /* CONFIG_LIBUKPAGING_STATS */

	pg_page_unmap(pt, new_pt_vaddr, level - 1, UK_PAL_VADDR_INV,
		      __SZ_MAX, flags);

	pg_pt_free(pt, new_pt_vaddr, level - 1);

	return rc;
}

/* The distance from vaddr to the start of the next page of page_size. A
 * walk that steps over a PTE mapping nothing at a level above the
 * smallest is inside that PTE's page, not at its start, when the range
 * began there: stepping a whole page_size from there would enter the
 * next page table past its first entries and leave their pages as they
 * were. An invalid vaddr walks a whole table with a page_size of 0.
 */
static inline __sz pg_step(__vaddr_t vaddr, __sz page_size)
{
	if (vaddr == UK_PAL_VADDR_INV)
		return page_size;
	return page_size - (vaddr & (page_size - 1));
}

static int pg_page_unmap(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			 unsigned int level, __vaddr_t vaddr, __sz len,
			 unsigned long flags)
{
	unsigned int to_lvl = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	unsigned int plvl, lvl = level;
	__vaddr_t pt_vaddr_cache[UK_PAL_PT_LEVELS];
	__pte_t pte, new_pte;
	__sz page_size;
	unsigned int pte_idx_cache[UK_PAL_PT_LEVELS];
	unsigned int first_pte_idx[UK_PAL_PT_LEVELS];
	unsigned int pte_idx, i;
	int rc, skip_pt_free;
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	int q_unmap = pt->sync.quarantine_unmap &&
		      pt_vaddr == pt->pt_vbase &&
		      vaddr != UK_PAL_VADDR_INV &&
		      pt == pg_active_pt &&
		      !(flags & UK_PAGING_PAGE_FLAG_KEEP_PTES);
	unsigned long local_flushes = 0;
#endif
	__sz step;

	UK_ASSERT(lvl >= to_lvl);
	pt_vaddr_cache[lvl] = pt_vaddr;

	if (vaddr == UK_PAL_VADDR_INV) {
		UK_ASSERT(len == __SZ_MAX);

		pte_idx = 0;
		page_size = 0;
	} else {
		UK_ASSERT(len > 0);
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(len, to_lvl));
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, to_lvl));
		UK_ASSERT(vaddr <= __VADDR_MAX - len);
		UK_ASSERT(uk_pal_vaddr_range_isvalid(vaddr, len));

		pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
		page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
	}

	first_pte_idx[lvl] = pte_idx;
	skip_pt_free = (flags & UK_PAGING_PAGE_FLAG_KEEP_PTES);

	do {
		rc = uk_pal_pte_read(pt_vaddr, lvl, pte_idx, &pte);
		if (unlikely(rc))
			goto out;

		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {

			/* There is a page table at this PTE.
			 * Descent, if allowed.
			 */
			if (!UK_PAL_PAGE_Lx_IS(pte, lvl)) {
				if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
				    lvl == to_lvl) {
					rc = -EFAULT;
					goto out;
				}

				pt_vaddr = pgarch_pt_pte_to_vaddr(pt, pte, lvl);

				pte_idx_cache[lvl] = pte_idx;

				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
				lvl--;

				pt_vaddr_cache[lvl] = pt_vaddr;

				if (vaddr == UK_PAL_VADDR_INV) {
					pte_idx = 0;
					UK_ASSERT(page_size == 0);
				} else {
					pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
					page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
				}

				first_pte_idx[lvl] = pte_idx;
				skip_pt_free = (flags & UK_PAGING_PAGE_FLAG_KEEP_PTES);

				continue;
			}

			UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, lvl));

			/* At this point, we know that there is a page mapped
			 * here. If we do not enforce a certain page size we
			 * might have to split the page (i.e., it is larger
			 * than the remaining len to unmap, or it is not
			 * aligned to the current vaddr).
			 */
			if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
			    lvl != to_lvl) {
				rc = -EFAULT;
				goto out;
			}

			if ((page_size > len) ||
			    (!UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl))) {
				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);

				rc = pg_page_split(pt, pt_vaddr,
					UK_PAL_PAGE_Lx_ALIGN_DOWN(vaddr, lvl),
					lvl);
				if (unlikely(rc))
					goto out;

				continue;
			}

			UK_ASSERT(len >= page_size);
			UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl));

			/* At this point, we know that we can safely invalidate
			 * the current PTE as it is a page with a size that
			 * is below the remaining len to unmap and the address
			 * we want to unmap is aligned to the page size.
			 */
			new_pte = (flags & UK_PAGING_PAGE_FLAG_KEEP_PTES) ?
					UK_PAL_PT_Lx_PTE_CLEAR_PRESENT(pte, lvl) :
					UK_PAL_PT_Lx_PTE_INVALID(lvl);

			rc = uk_pal_pte_write(pt_vaddr, lvl, pte_idx, new_pte);
			if (unlikely(rc))
				goto out;

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
			if (q_unmap) {
				pt->sync.op_leaves++;
				pt->sync.op_pages += PG_Lx_L0_PAGES(lvl);
				if (++local_flushes <= 64UL)
					uk_pal_tlb_flush_entry(vaddr);
			} else {
				pg_mark_stale_range(pt, vaddr, lvl);
				if (!pg_locked(pt) &&
				    vaddr != UK_PAL_VADDR_INV &&
				    pt == pg_active_pt)
					uk_pal_tlb_flush_entry(vaddr);
			}
#elif defined(CONFIG_UKPLAT_SMP_SYNC)
			pg_mark_stale_range(pt, vaddr, lvl);
			if (!pg_locked(pt) && vaddr != UK_PAL_VADDR_INV &&
			    pt == pg_active_pt)
				uk_pal_tlb_flush_entry(vaddr);
#else
			if (vaddr != UK_PAL_VADDR_INV && pt == pg_active_pt)
				uk_pal_tlb_flush_entry(vaddr);
#endif

#ifdef CONFIG_LIBUKPAGING_STATS
			if (!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP)) {
				UK_ASSERT(pt->nr_lx_pages[lvl] > 0);
				pt->nr_lx_pages[lvl]--;
			}
#endif /* CONFIG_LIBUKPAGING_STATS */

			if (!(flags & UK_PAGING_PAGE_FLAG_KEEP_FRAMES)) {
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
				if (q_unmap)
					pg_qfree_frames(
						pt,
						UK_PAL_PT_Lx_PTE_PADDR(pte, lvl),
						PG_Lx_L0_PAGES(lvl));
				else
#endif
					pg_ffree(
						pt,
						UK_PAL_PT_Lx_PTE_PADDR(pte, lvl),
						lvl);
			}
		}

		step = pg_step(vaddr, page_size);

		/* If this is not the last PTE and there are still pages to
		 * unmap, we continue to the next PTE in this level
		 */
		if ((pte_idx < UK_PAL_PT_Lx_PTES(lvl) - 1) && len > step) {
			UK_ASSERT(vaddr <= __VADDR_MAX - step);
			vaddr += step;
			len -= step;
			pte_idx++;

			continue;
		}

		UK_ASSERT((pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) ||
			  (len <= step));

		/* At this point, we either invalidated the last PTE in this
		 * page table and we have to walk up again, or we tried to
		 * invalidate the last page in the mapping (i.e.,
		 * len <= page size). Note that if len < page size there was no
		 * mapping for the remaining page and the mapping should have
		 * been on a lower level. In all cases, we can free page
		 * tables on the way up if the caller did not request to keep
		 * the PTEs and all other PTEs are INVALID.
		 */
		while ((pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) ||
		       ((len <= step) && !skip_pt_free)) {

			/* If we reached the top level, stop. */
			if (lvl == level)
				break;

			/* Save PTE index and level in case we try to free
			 * the PT
			 */
			i = pte_idx;
			plvl = lvl;

			/* Go up one level */
			pte_idx = pte_idx_cache[++lvl];
			UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));

			if (skip_pt_free)
				continue;

			/* Retain emptied user L0/L1/L2 page tables in the
			 * active VAS so subsequent 4 KiB and 2 MiB mappings
			 * reuse them without non-leaf unlinks or stale remote
			 * paging-structure cache shootdowns.
			 */
			if (vaddr != UK_PAL_VADDR_INV && pt == pg_active_pt) {
				skip_pt_free = 1;
				continue;
			}

			/* Check if the PTEs we did not touch are all invalid.
			 * In that case we can free the page table. We start
			 * with the entries following the unmapped range and
			 * continue with the entries preceding the range. If
			 * we find a non-zero PTE, we know the page table is
			 * still in use and we cannot free it. This means we
			 * cannot remove any of the upper page table levels.
			 * Note that we always have to include the PTE that
			 * we started with in the level, because when we run
			 * this while loop multiple times and go up each level
			 * we might not freed the lower-level page table. So it
			 * is not guaranteed that the "current" PTE is always
			 * invalid.
			 */
			while (i++ < UK_PAL_PT_Lx_PTES(plvl) - 1) {
				rc = uk_pal_pte_read(pt_vaddr, plvl, i, &pte);
				if (unlikely(rc))
					goto out;

				if (pte != UK_PAL_PT_Lx_PTE_INVALID(plvl)) {
					skip_pt_free = 1;
					break;
				}
			}

			if (skip_pt_free)
				continue;

			i = first_pte_idx[plvl];
			do {
				rc = uk_pal_pte_read(pt_vaddr, plvl, i, &pte);
				if (unlikely(rc))
					goto out;

				if (pte != UK_PAL_PT_Lx_PTE_INVALID(plvl)) {
					skip_pt_free = 1;
					break;
				}
			} while (i-- > 0);

			if (skip_pt_free)
				continue;

			pt_vaddr = pt_vaddr_cache[lvl];
			/* At this point, we know that the page table does not
			 * contain any valid entries and we can safely free it
			 */
			rc = uk_pal_pte_write(pt_vaddr, lvl, pte_idx,
					      UK_PAL_PT_Lx_PTE_INVALID(lvl));
			if (unlikely(rc))
				goto out;

			pg_mark_stale_global(pt);
			if (vaddr != UK_PAL_VADDR_INV && pt == pg_active_pt)
				uk_pal_tlb_flush_entry(vaddr);

			pg_pt_free(pt, pt_vaddr_cache[plvl], plvl);
		}

		if (len <= step)
			break;

		pt_vaddr = pt_vaddr_cache[lvl];

		UK_ASSERT(vaddr <= __VADDR_MAX - step);
		vaddr += step;
		len -= step;

		if (vaddr != UK_PAL_VADDR_INV)
			page_size = UK_PAL_PAGE_Lx_SIZE(lvl);

		/* Do not move this into the while condition. We use continue */
		if (++pte_idx == UK_PAL_PT_Lx_PTES(lvl))
			break;

	} while (1);

	rc = 0;
out:
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	if (q_unmap && local_flushes > 64UL)
		ukplat_smp_flush_local();
#endif
	if (vaddr == UK_PAL_VADDR_INV && pt == pg_active_pt)
		uk_pal_tlb_flush();

	return rc;
}

int uk_paging_page_unmap(struct uk_pagetable *pt, __vaddr_t vaddr,
			 unsigned long pages, unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;
	int rc;

	if (unlikely(pages == 0))
		return 0;

	if (vaddr != UK_PAL_VADDR_INV) {
		/* Ensure that the length does not overflow */
		UK_ASSERT(level < UK_PAL_PT_LEVELS);
		UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
		UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

		len = pages * UK_PAL_PAGE_Lx_SIZE(level);
	}

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP));
#endif /* CONFIG_LIBUKPAGING_STATS */

	UK_ASSERT(pt->pt_vbase != UK_PAL_VADDR_INV);
	UK_ASSERT(pt->pt_pbase != UK_PAL_PADDR_INV);

	uk_paging_pt_lock(pt);
	rc = pg_page_unmap(pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1, vaddr, len,
			   flags);
	uk_paging_pt_unlock(pt);
	return rc;
}

int uk_paging_page_split(struct uk_pagetable *pt, __vaddr_t vaddr)
{
	int rc = 0;

	UK_ASSERT(pt->pt_vbase != UK_PAL_VADDR_INV);
	UK_ASSERT(pt->pt_pbase != UK_PAL_PADDR_INV);
	UK_ASSERT(uk_pal_vaddr_isvalid(vaddr));

	uk_paging_pt_lock(pt);
	while (1) {
		unsigned int lvl = UK_PAL_PT_LEVELS - 1;
		__vaddr_t pt_vaddr = pt->pt_vbase;
		__pte_t pte;

		rc = pg_pt_walk(pt, &pt_vaddr, vaddr, &lvl,
				UK_PAL_PAGE_LEVEL, &pte);
		if (unlikely(rc))
			break;
		if (lvl == UK_PAL_PAGE_LEVEL ||
		    !UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl))
			break;
		UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, lvl));
		if (UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl))
			break;
		rc = pg_page_split(pt, pt_vaddr,
				   UK_PAL_PAGE_Lx_ALIGN_DOWN(vaddr, lvl), lvl);
		if (unlikely(rc))
			break;
	}
	uk_paging_pt_unlock(pt);
	return rc;
}

static int pg_page_set_attr(struct uk_pagetable *pt, __vaddr_t pt_vaddr,
			    unsigned int level, __vaddr_t vaddr, __sz len,
			    unsigned long new_attr, unsigned long flags)
{
	unsigned int to_lvl = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	unsigned int lvl = level;
	__vaddr_t pt_vaddr_cache[UK_PAL_PT_LEVELS];
	__pte_t pte, new_pte;
	__sz page_size;
	unsigned int pte_idx_cache[UK_PAL_PT_LEVELS];
	unsigned int pte_idx;
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	int local_attr = pt->sync.local_set_attr &&
			 pt_vaddr == pt->pt_vbase &&
			 vaddr != UK_PAL_VADDR_INV &&
			 pt == pg_active_pt;
	unsigned long local_flushes = 0;
#endif
	__sz step;
	int rc;

	UK_ASSERT(lvl >= to_lvl);
	pt_vaddr_cache[lvl] = pt_vaddr;

	if (vaddr == UK_PAL_VADDR_INV) {
		UK_ASSERT(len == __SZ_MAX);

		pte_idx = 0;
		page_size = 0;
	} else {
		UK_ASSERT(len > 0);
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(len, to_lvl));
		UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, to_lvl));
		UK_ASSERT(vaddr <= __VADDR_MAX - len);
		UK_ASSERT(uk_pal_vaddr_range_isvalid(vaddr, len));

		pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
		page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
	}

	do {
		rc = uk_pal_pte_read(pt_vaddr, lvl, pte_idx, &pte);
		if (unlikely(rc))
			goto out;

		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
			/* Check if there is a page table at this PTE. In that
			 * case descent, if allowed.
			 */
			if (!UK_PAL_PAGE_Lx_IS(pte, lvl)) {
				if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
				    lvl == to_lvl) {
					rc = -EFAULT;
					goto out;
				}

				pt_vaddr = pgarch_pt_pte_to_vaddr(pt, pte, lvl);

				pte_idx_cache[lvl] = pte_idx;

				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);
				lvl--;

				pt_vaddr_cache[lvl] = pt_vaddr;

				if (vaddr == UK_PAL_VADDR_INV) {
					pte_idx = 0;
					UK_ASSERT(page_size == 0);
				} else {
					pte_idx = UK_PAL_PT_Lx_IDX(vaddr, lvl);
					page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
				}

				continue;
			}

			UK_ASSERT(UK_PAL_PAGE_Lx_IS(pte, lvl));

			/* At this point, we know that there is a page mapped
			 * here. If we do not enforce a certain page size we
			 * might have to split the page (i.e., it is larger
			 * than the remaining len to change, or it is not
			 * aligned to the current vaddr).
			 */
			if ((flags & UK_PAGING_PAGE_FLAG_FORCE_SIZE) &&
			    lvl != to_lvl) {
				rc = -EFAULT;
				goto out;
			}

			if ((page_size > len) ||
			    (!UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl))) {
				UK_ASSERT(lvl > UK_PAL_PAGE_LEVEL);

				rc = pg_page_split(pt, pt_vaddr,
					UK_PAL_PAGE_Lx_ALIGN_DOWN(vaddr, lvl),
					lvl);
				if (unlikely(rc))
					goto out;

				continue;
			}

			UK_ASSERT(UK_PAL_PAGE_Lx_ALIGNED(vaddr, lvl));

			/* At this point, we know that we can safely change the
			 * current PTE as it is a page with a size that is
			 * below the remaining len to change and the address we
			 * want to change is aligned to the page size.
			 */
			new_pte = uk_pal_pte_create(UK_PAL_PT_Lx_PTE_PADDR(pte, lvl),
						    new_attr, lvl, pte, lvl);

			if (new_pte != pte) {
				rc = uk_pal_pte_write(pt_vaddr, lvl, pte_idx,
						      new_pte);
				if (unlikely(rc))
					goto out;

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
				if (local_attr) {
					pt->sync.op_leaves++;
					if (++local_flushes <= 64UL)
						uk_pal_tlb_flush_entry(vaddr);
				} else {
					pg_mark_stale_range(pt, vaddr, lvl);
					if (!pg_locked(pt) &&
					    vaddr != UK_PAL_VADDR_INV &&
					    pt == pg_active_pt)
						uk_pal_tlb_flush_entry(vaddr);
				}
#elif defined(CONFIG_UKPLAT_SMP_SYNC)
				pg_mark_stale_range(pt, vaddr, lvl);
				if (!pg_locked(pt) &&
				    vaddr != UK_PAL_VADDR_INV &&
				    pt == pg_active_pt)
					uk_pal_tlb_flush_entry(vaddr);
#else
				if (vaddr != UK_PAL_VADDR_INV &&
				    pt == pg_active_pt)
					uk_pal_tlb_flush_entry(vaddr);
#endif
			}
		}

		step = pg_step(vaddr, page_size);

		/* Bail out if there is nothing more to do */
		if (step >= len)
			break;

		len -= step;

		UK_ASSERT(vaddr <= __VADDR_MAX - step);
		vaddr += step;

		/* We need to change more pages. If we have reached the last PTE
		 * in this page table, we have to walk up again until we reach
		 * a page table where this is not the last PTE.
		 */
		if (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1) {
			do {
				/* If we reached the top level, stop. */
				if (lvl == level)
					break;

				/* Go up one level */
				pte_idx = pte_idx_cache[++lvl];
				UK_ASSERT(pte_idx < UK_PAL_PT_Lx_PTES(lvl));
			} while (pte_idx == UK_PAL_PT_Lx_PTES(lvl) - 1);

			pt_vaddr = pt_vaddr_cache[lvl];

			if (vaddr != UK_PAL_VADDR_INV)
				page_size = UK_PAL_PAGE_Lx_SIZE(lvl);
		}

		/* Do not move this into the while condition. We use continue */
		if (++pte_idx == UK_PAL_PT_Lx_PTES(lvl))
			break;

	} while (1);

	rc = 0;
out:
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	if (local_attr && local_flushes > 64UL)
		ukplat_smp_flush_local();
#endif
	if (vaddr == UK_PAL_VADDR_INV && pt == pg_active_pt)
		uk_pal_tlb_flush();

	return rc;
}

int uk_paging_page_set_attr(struct uk_pagetable *pt, __vaddr_t vaddr,
			    unsigned long pages, unsigned long new_attr,
			    unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;
	int rc;

	if (unlikely(pages == 0))
		return 0;

	if (vaddr != UK_PAL_VADDR_INV) {
		/* Ensure that the length does not overflow */
		UK_ASSERT(level < UK_PAL_PT_LEVELS);
		UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
		UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

		len = pages * UK_PAL_PAGE_Lx_SIZE(level);
	}

#ifdef CONFIG_LIBUKPAGING_STATS
	UK_ASSERT(!(flags & UK_PAGING_PAGE_FLAG_INTERN_STATS_KEEP));
#endif /* CONFIG_LIBUKPAGING_STATS */

	UK_ASSERT(pt->pt_vbase != UK_PAL_VADDR_INV);
	UK_ASSERT(pt->pt_pbase != UK_PAL_PADDR_INV);

	uk_paging_pt_lock(pt);
	rc = pg_page_set_attr(pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1, vaddr,
			      len, new_attr, flags);
	uk_paging_pt_unlock(pt);
	return rc;
}

int uk_paging_page_harvest_anon(struct uk_pagetable *pt, __vaddr_t vaddr,
				unsigned long pages, __paddr_t *frames_out,
				unsigned long *present_out)
{
	unsigned long i, present = 0;
	int rc = 0;

	if (unlikely(!pt || !frames_out || !present_out || pages == 0))
		return -EINVAL;
	UK_ASSERT(UK_PAL_PAGE_ALIGNED(vaddr));

	uk_paging_pt_lock(pt);
	for (i = 0; i < pages; i++) {
		__vaddr_t cur = vaddr + (i << UK_PAL_PAGE_SHIFT);
		__vaddr_t pt_v = pt->pt_vbase;
		unsigned int lvl = UK_PAL_PT_LEVELS - 1;
		__pte_t pte;

		rc = pg_pt_walk(pt, &pt_v, cur, &lvl, UK_PAL_PAGE_LEVEL, &pte);
		if (unlikely(rc))
			goto out;
		if (lvl > UK_PAL_PAGE_LEVEL) {
			if (UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl)) {
				rc = -EBUSY;
				goto out;
			}
			frames_out[i] = UK_PAL_PADDR_INV;
			continue;
		}
		if (!UK_PAL_PT_Lx_PTE_PRESENT(pte, UK_PAL_PAGE_LEVEL)) {
			frames_out[i] = UK_PAL_PADDR_INV;
			continue;
		}
		frames_out[i] = UK_PAL_PT_Lx_PTE_PADDR(pte, UK_PAL_PAGE_LEVEL);
		present++;
	}

	for (i = 0; i < pages; i++) {
		__vaddr_t cur, pt_v;
		unsigned int lvl;
		__pte_t pte;

		if (frames_out[i] == UK_PAL_PADDR_INV)
			continue;
		cur = vaddr + (i << UK_PAL_PAGE_SHIFT);
		pt_v = pt->pt_vbase;
		lvl = UK_PAL_PT_LEVELS - 1;
		rc = pg_pt_walk(pt, &pt_v, cur, &lvl, UK_PAL_PAGE_LEVEL, &pte);
		UK_ASSERT(rc == 0 && lvl == UK_PAL_PAGE_LEVEL);
		rc = uk_pal_pte_write(
			pt_v, UK_PAL_PAGE_LEVEL,
			UK_PAL_PT_Lx_IDX(cur, UK_PAL_PAGE_LEVEL),
			UK_PAL_PT_Lx_PTE_INVALID(UK_PAL_PAGE_LEVEL));
		if (unlikely(rc)) {
			pg_mark_stale(pt);
			break;
		}
#if !(defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__aarch64__))
		if (pt == pg_active_pt)
			uk_pal_tlb_flush_entry(cur);
#endif
#ifdef CONFIG_LIBUKPAGING_STATS
		UK_ASSERT(pt->nr_lx_pages[UK_PAL_PAGE_LEVEL] > 0);
		pt->nr_lx_pages[UK_PAL_PAGE_LEVEL]--;
#endif
	}
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__aarch64__)
	if (likely(rc == 0) && present > 0 && pt == pg_active_pt)
		ukplat_smp_sync_range(~0ULL, vaddr, pages, 0);
#endif
	*present_out = present;
out:
	uk_paging_pt_unlock(pt);
	return rc;
}

int uk_paging_page_reinstall_anon(struct uk_pagetable *pt, __vaddr_t vaddr,
				  unsigned long pages, const __paddr_t *frames,
				  unsigned long attr)
{
	unsigned long i;
	int rc = 0;

	if (unlikely(!pt || !frames || pages == 0))
		return -EINVAL;
	UK_ASSERT(UK_PAL_PAGE_ALIGNED(vaddr));

	uk_paging_pt_lock(pt);
	for (i = 0; i < pages; i++) {
		if (frames[i] == UK_PAL_PADDR_INV)
			continue;
		rc = pg_page_mapx(
			pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1,
			vaddr + (i << UK_PAL_PAGE_SHIFT), frames[i],
			UK_PAL_PAGE_SIZE, attr,
			UK_PAGING_PAGE_FLAG_SIZE(UK_PAL_PAGE_LEVEL) |
			UK_PAGING_PAGE_FLAG_FORCE_SIZE,
			UK_PAL_PT_Lx_PTE_INVALID(UK_PAL_PAGE_LEVEL),
			UK_PAL_PAGE_LEVEL, __NULL);
		if (unlikely(rc)) {
			if (i > 0) {
				(void)pg_page_unmap(
					pt, pt->pt_vbase, UK_PAL_PT_LEVELS - 1,
					vaddr, i << UK_PAL_PAGE_SHIFT,
					UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
#ifdef CONFIG_UKPLAT_SMP_SYNC
				pg_sync_tlb(pt);
#endif
			}
			break;
		}
	}
	uk_paging_pt_unlock(pt);
	return rc;
}

__paddr_t uk_paging_virt_to_phys(__vaddr_t address)
{
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	__vaddr_t vaddr = (__vaddr_t)address;
	__pte_t pte;
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	unsigned long offset;
	int rc __maybe_unused;

	rc = uk_paging_pt_walk(pt, UK_PAGING_PAGE_ALIGN_DOWN(vaddr),
			       &level, __NULL, &pte);
	UK_ASSERT(rc == 0);

	UK_ASSERT(UK_PAGING_PT_Lx_PTE_PRESENT(pte, level));
	UK_ASSERT(UK_PAGING_PAGE_Lx_IS(pte, level));

	offset = vaddr - UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, level);

	return UK_PAGING_PT_Lx_PTE_PADDR(pte, level) + offset;
}

__vaddr_t uk_paging_page_kmap(struct uk_pagetable *pt, __paddr_t paddr,
			      unsigned long pages, unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;

	UK_ASSERT(pages > 0);
	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
	UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

	len = pages * UK_PAL_PAGE_Lx_SIZE(level);

	return pgarch_kmap(pt, paddr, len);
}

#ifdef CONFIG_UKPLAT_SMP_SYNC
unsigned long uk_paging_pt_reclaim_empty(struct uk_pagetable *pt,
					  unsigned long max_pages)
{
#if UK_PAL_PT_LEVELS == 4
#ifdef CONFIG_LIBUKVMEM_DEFAULT_BASE
	const __vaddr_t lo_va = (__vaddr_t)CONFIG_LIBUKVMEM_DEFAULT_BASE;
#else
	const __vaddr_t lo_va = 0x0000001000000000ULL;
#endif
	const __vaddr_t hi_va = 0x0000800000000000ULL;
	unsigned long reclaimed = 0;
	unsigned int i3, i2, i1, i0;

	if (!pt || !max_pages || pt->pt_vbase == UK_PAL_VADDR_INV)
		return 0;

	uk_paging_pt_lock(pt);
	for (i3 = (unsigned int)(lo_va >> 39);
	     i3 < (unsigned int)(hi_va >> 39) && reclaimed < max_pages;
	     i3++) {
		__vaddr_t base3 = (__vaddr_t)i3 << 39;
		__pte_t pte3;
		__vaddr_t v2;
		int v2_empty = (base3 >= lo_va &&
				base3 + (1ULL << 39) <= hi_va);

		if (uk_pal_pte_read(pt->pt_vbase, 3, i3, &pte3) ||
		    !UK_PAL_PT_Lx_PTE_PRESENT(pte3, 3) ||
		    UK_PAL_PAGE_Lx_IS(pte3, 3))
			continue;
		v2 = pgarch_pt_pte_to_vaddr(pt, pte3, 3);
		for (i2 = 0; i2 < UK_PAL_PT_Lx_PTES(2); i2++) {
			__vaddr_t base2 = base3 | ((__vaddr_t)i2 << 30);
			__pte_t pte2;
			__vaddr_t v1;
			int v1_empty;

			if (uk_pal_pte_read(v2, 2, i2, &pte2) ||
			    pte2 == UK_PAL_PT_Lx_PTE_INVALID(2))
				continue;
			if (!UK_PAL_PT_Lx_PTE_PRESENT(pte2, 2) ||
			    UK_PAL_PAGE_Lx_IS(pte2, 2) ||
			    base2 + (1ULL << 30) <= lo_va || base2 >= hi_va ||
			    reclaimed >= max_pages) {
				v2_empty = 0;
				continue;
			}
			v1 = pgarch_pt_pte_to_vaddr(pt, pte2, 2);
			v1_empty = (base2 >= lo_va &&
				    base2 + (1ULL << 30) <= hi_va);
			for (i1 = 0; i1 < UK_PAL_PT_Lx_PTES(1); i1++) {
				__vaddr_t base1 = base2 |
						  ((__vaddr_t)i1 << 21);
				__pte_t pte1;
				__vaddr_t v0;
				int empty = 1;

				if (uk_pal_pte_read(v1, 1, i1, &pte1) ||
				    pte1 == UK_PAL_PT_Lx_PTE_INVALID(1))
					continue;
				if (!UK_PAL_PT_Lx_PTE_PRESENT(pte1, 1) ||
				    UK_PAL_PAGE_Lx_IS(pte1, 1) ||
				    base1 < lo_va || base1 >= hi_va ||
				    reclaimed >= max_pages) {
					v1_empty = 0;
					continue;
				}
				v0 = pgarch_pt_pte_to_vaddr(pt, pte1, 1);
				for (i0 = 0; i0 < UK_PAL_PT_Lx_PTES(0); i0++) {
					__pte_t pte0;

					if (uk_pal_pte_read(v0, 0, i0, &pte0) ||
					    pte0 != UK_PAL_PT_Lx_PTE_INVALID(0)) {
						empty = 0;
						break;
					}
				}
				if (!empty) {
					v1_empty = 0;
					continue;
				}
				if (uk_pal_pte_write(
					v1, 1, i1,
					UK_PAL_PT_Lx_PTE_INVALID(1))) {
					v1_empty = 0;
					continue;
				}
				pg_mark_stale_global(pt);
				pg_pt_free(pt, v0, 0);
				reclaimed++;
			}
			if (v1_empty && reclaimed < max_pages) {
				if (uk_pal_pte_write(
					v2, 2, i2,
					UK_PAL_PT_Lx_PTE_INVALID(2)) == 0) {
					pg_mark_stale_global(pt);
					pg_pt_free(pt, v1, 1);
					reclaimed++;
					continue;
				}
			}
			v2_empty = 0;
		}
		if (v2_empty && reclaimed < max_pages) {
			if (uk_pal_pte_write(
				pt->pt_vbase, 3, i3,
				UK_PAL_PT_Lx_PTE_INVALID(3)) == 0) {
				pg_mark_stale_global(pt);
				pg_pt_free(pt, v2, 2);
				reclaimed++;
			}
		}
	}
	uk_paging_pt_unlock(pt);
	return reclaimed;
#else
	(void)pt;
	(void)max_pages;
	return 0;
#endif
}
#endif /* CONFIG_UKPLAT_SMP_SYNC */

void uk_paging_page_kunmap(struct uk_pagetable *pt, __vaddr_t vaddr,
			   unsigned long pages, unsigned long flags)
{
	unsigned int level = UK_PAGING_PAGE_FLAG_SIZE_TO_LEVEL(flags);
	__sz len = __SZ_MAX;

	UK_ASSERT(pages > 0);
	UK_ASSERT(level < UK_PAL_PT_LEVELS);
	UK_ASSERT(UK_PAL_PAGE_Lx_HAS(level));
	UK_ASSERT(pages <= (__SZ_MAX / UK_PAL_PAGE_Lx_SIZE(level)));

	len = pages * UK_PAL_PAGE_Lx_SIZE(level);

	pgarch_kunmap(pt, vaddr, len);
}

static inline unsigned long bootinfo_to_page_attr(__u16 flags)
{
	unsigned long prot = 0;

	if (flags & UKPLAT_MEMRF_READ)
		prot |= UK_PAL_PAGE_ATTR_PROT_READ;
	if (flags & UKPLAT_MEMRF_WRITE)
		prot |= UK_PAL_PAGE_ATTR_PROT_WRITE;
	if (flags & UKPLAT_MEMRF_EXECUTE)
		prot |= UK_PAL_PAGE_ATTR_PROT_EXEC;

	return prot;
}

int uk_paging_init(void)
{
	struct ukplat_memregion_desc *mrd;
	unsigned long prot;
	int rc;

	/* Initialize the frame allocator with the free physical memory
	 * regions supplied via the boot info. The new page table uses the
	 * one currently active.
	 */
	rc = -ENOMEM; /* In case there is no region */
	ukplat_memregion_foreach(&mrd, UKPLAT_MEMRT_FREE, 0, 0) {
		UK_ASSERT_VALID_FREE_MRD(mrd);

		/* Not mapped */
		mrd->vbase = __U64_MAX;
		mrd->flags &= ~UKPLAT_MEMRF_PERMS;

		if (!kernel_pt.fa) {
			rc = uk_paging_pt_init(&kernel_pt, mrd->pbase,
					       mrd->pg_count * UK_PAL_PAGE_SIZE);
			if (unlikely(rc))
				kernel_pt.fa = NULL;
		} else {
			rc = uk_paging_pt_add_mem(&kernel_pt, mrd->pbase,
						  mrd->pg_count * UK_PAL_PAGE_SIZE);
		}

		/* We do not fail if we cannot add this memory region to the
		 * frame allocator. If the range is too small to hold the
		 * metadata, this is expected. Just ignore this error.
		 */
		if (unlikely(rc && rc != -ENOMEM))
			uk_pr_err("Cannot add %12lx-%12lx to paging: %d\n",
				  mrd->pbase, mrd->pbase + mrd->len, rc);
	}

	/* The frame allocator should've only had page-aligned memory regions
	 * added to it. Make sure nothing happened in the meantime.
	 */
	UK_ASSERT(!(kernel_pt.fa->free_memory & ~UK_PAL_PAGE_MASK));

	if (unlikely(!kernel_pt.fa))
		return rc;

	/* Perform mappings */
	ukplat_memregion_foreach(&mrd, 0, 0, 0) {
		/* Free mem is managed by falloc */
		if (mrd->type == UKPLAT_MEMRT_FREE)
			continue;

		UK_ASSERT_VALID_MRD(mrd);

		prot  = bootinfo_to_page_attr(mrd->flags);

		rc = uk_paging_page_map(&kernel_pt, mrd->vbase, mrd->pbase,
					mrd->pg_count, prot, 0);
		if (unlikely(rc))
			return rc;
	}

	/* Activate page table */
	rc = uk_paging_pt_set_active(&kernel_pt);
	if (unlikely(rc))
		return rc;

	return 0;
}
