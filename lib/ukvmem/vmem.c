/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stddef.h>
#include <stdbool.h>
#include <errno.h>

struct uk_vma;
static bool vma_rb_augment(struct uk_vma *v);
#define UK_RB_AUGMENT_CHECK(elm) vma_rb_augment(elm)

#include "vmem.h"

#include <uk/essentials.h>
#include <uk/arch/limits.h>
#ifdef CONFIG_LIBUKPAGING
#include <uk/paging.h>
#include <uk/falloc.h>
#include <uk/arch/ctx.h>
#include <uk/lcpu.h>
#include <uk/pal/except.h>
#include <uk/plat/config.h>
#endif /* CONFIG_LIBUKPAGING */
#include <uk/alloc.h>
#include <uk/assert.h>
#include <uk/lcpu.h>
#include <uk/list.h>
#include <uk/config.h>

#ifdef CONFIG_UKPLAT_SMP_SYNC
/* Active virtual address space, one per CPU */
static struct uk_vas *vmem_active_vas_cpu[CONFIG_UKPLAT_CPU_MAXCOUNT];
unsigned long uk_vas_nopaging_cpu[CONFIG_UKPLAT_CPU_MAXCOUNT];
#define vmem_active_vas	(vmem_active_vas_cpu[ukplat_smp_idx()])
#else /* !CONFIG_UKPLAT_SMP_SYNC */
/*
 * Pointer to currently active virtual address space.
 * TODO: This should move to a CPU-local variable
 */
static struct uk_vas *vmem_active_vas;
#endif /* !CONFIG_UKPLAT_SMP_SYNC */

/* The VMA list of a space is guarded by the lock of its page table,
 * a spinlock held with interrupts off: no VMA operation may sleep under
 * it, so file mappings are refused (vfscore, posix-fdio).
 */
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
#define vmem_lock(vas)		uk_paging_pt_lock((vas)->pt)
#define vmem_unlock(vas)	uk_paging_pt_unlock((vas)->pt)
#else
#define vmem_lock(vas)		do { (void)(vas); } while (0)
#define vmem_unlock(vas)	do { (void)(vas); } while (0)
#endif

/* Forward declarations */
static void vmem_vma_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len);
static void vmem_vma_destroy(struct uk_vma *vma);
static void vmem_vma_unlink_and_free(struct uk_vma *vma);
static struct uk_vma *vmem_vma_find(struct uk_vas *vas, __vaddr_t vaddr,
				    __sz len);
static unsigned long (*vmem_reclaim_locked)(struct uk_vas *vas);
static void (*vmem_evict_locked)(struct uk_vas *vas, __vaddr_t vaddr, __sz len);

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__) && \
    defined(CONFIG_LIBUKPAGING)
#define VAS_QUARANTINE_MAX_VMAS		64U
#define VAS_QUARANTINE_MAX_PAGES	8192UL

#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && CONFIG_LIBPOSIX_MMAP
extern int uk_process_mmap_owner_is_sole(const void *owner);
extern void uk_process_mmap_owner_note_local_tlb(const void *owner);

static inline int vmem_owner_is_sole(const void *owner)
{
	return uk_process_mmap_owner_is_sole(owner);
}

static inline void vmem_owner_note_local_tlb(const void *owner)
{
	uk_process_mmap_owner_note_local_tlb(owner);
}
#else
static inline int vmem_owner_is_sole(const void *owner __unused)
{
	return 0;
}

static inline void vmem_owner_note_local_tlb(const void *owner __unused)
{
}
#endif

static void vmem_quarantine_piggyback_locked(struct uk_vas *vas);
static unsigned long vmem_quarantine_drain_all_locked(struct uk_vas *vas);

static void vmem_quarantine_evict_range_locked(struct uk_vas *vas,
					       __vaddr_t vaddr, __sz len)
{
	struct uk_vma *qv;
	__vaddr_t qend;

	if (!vas || len == 0)
		return;
	vmem_quarantine_piggyback_locked(vas);
	if (vas->quarantine_count == 0)
		return;
	qend = vaddr + len;
	qv = vmem_vma_find(vas, vaddr, len);
	while (qv && qv->start < qend) {
		if (qv->end > vaddr && (qv->flags & UK_VMA_FLAG_QUARANTINE)) {
			(void)vmem_quarantine_drain_all_locked(vas);
			break;
		}
		if (qv->vma_list.next == &vas->vma_list)
			break;
		qv = uk_list_next_entry(qv, vma_list);
	}
}
#else
static inline void
vmem_quarantine_piggyback_locked(struct uk_vas *vas __unused)
{
}

static inline unsigned long
vmem_quarantine_drain_all_locked(struct uk_vas *vas __unused)
{
	return 0;
}

static inline void
vmem_quarantine_evict_range_locked(struct uk_vas *vas __unused,
				   __vaddr_t vaddr __unused,
				   __sz len __unused)
{
}
#endif

static inline void vmem_evict_zombies_locked(struct uk_vas *vas,
					     __vaddr_t vaddr, __sz len)
{
	void (*evict)(struct uk_vas *, __vaddr_t, __sz) =
		__atomic_load_n(&vmem_evict_locked, __ATOMIC_ACQUIRE);

	if (!vas || len == 0)
		return;
	if (unlikely(vaddr > __VADDR_MAX - len))
		len = __VADDR_MAX - vaddr;
	if (len == 0)
		return;
	vmem_quarantine_evict_range_locked(vas, vaddr, len);
	if (evict)
		evict(vas, vaddr, len);
}

UK_RB_HEAD(uk_vma_tree, uk_vma);
UK_CTASSERT(__offsetof(struct uk_vma_tree, rbh_root) == 0);

static inline struct uk_vma_tree *vmem_tree(struct uk_vas *vas)
{
	return (struct uk_vma_tree *)&vas->vma_tree_root;
}

static __vaddr_t vma_rb_key(struct uk_vma *v)
{
	return v->start;
}

static int vma_rb_cmp(__vaddr_t a, __vaddr_t b)
{
	return (a < b) ? -1 : (a > b) ? 1 : 0;
}

static bool vma_rb_augment(struct uk_vma *v)
{
	struct uk_vma *prev, *left, *right;
	__vaddr_t gap_start;
	__sz max_gap;

	if (!v)
		return false;
	prev = (v->vma_list.prev == &v->vas->vma_list) ?
		__NULL : uk_list_prev_entry(v, vma_list);
	gap_start = prev ? prev->end : 0;
	max_gap = (v->start > gap_start) ? (v->start - gap_start) : 0;

	left = UK_RB_LEFT(v, rb_entry);
	if (left && left->rb_max_gap > max_gap)
		max_gap = left->rb_max_gap;
	right = UK_RB_RIGHT(v, rb_entry);
	if (right && right->rb_max_gap > max_gap)
		max_gap = right->rb_max_gap;

	if (v->rb_max_gap == max_gap)
		return false;
	v->rb_max_gap = max_gap;
	return true;
}

UK_RB_KEY_GENERATE_STATIC(uk_vma_tree, uk_vma, rb_entry,
			  vma_rb_cmp, vma_rb_key);

static void vmem_vma_tree_link_after(struct uk_vas *vas,
				     struct uk_vma *prev_vma,
				     struct uk_vma *vma)
{
	struct uk_vma *next;

	uk_list_add(&vma->vma_list,
		    prev_vma ? &prev_vma->vma_list : &vas->vma_list);
	if (vma->owner) {
		struct uk_vma_owner *oh =
			(struct uk_vma_owner *)DECONST(void *, vma->owner);

		uk_list_add_tail(&vma->owner_list, &oh->vmas);
	} else {
		UK_INIT_LIST_HEAD(&vma->owner_list);
	}

	if (vma->vma_list.next != &vas->vma_list) {
		next = uk_list_next_entry(vma, vma_list);
		UK_RB_UPDATE_AUGMENT(next, rb_entry);
	}

	vma->rb_max_gap = 0;
	if (prev_vma)
		UK_RB_INSERT_NEXT(uk_vma_tree, vmem_tree(vas), prev_vma, vma);
	else
		UK_RB_INSERT(uk_vma_tree, vmem_tree(vas), vma);
}

static void vmem_vma_tree_unlink(struct uk_vas *vas, struct uk_vma *vma)
{
	struct uk_vma *next = (vma->vma_list.next != &vas->vma_list) ?
		uk_list_next_entry(vma, vma_list) : __NULL;

	UK_RB_REMOVE(uk_vma_tree, vmem_tree(vas), vma);
	uk_list_del_init(&vma->vma_list);
	if (!uk_list_empty(&vma->owner_list))
		uk_list_del_init(&vma->owner_list);
	if (next)
		UK_RB_UPDATE_AUGMENT(next, rb_entry);
}

struct uk_vas *uk_vas_get_active(void)
{
	return vmem_active_vas;
}

int uk_vas_set_active(struct uk_vas *vas)
{
#ifdef CONFIG_LIBUKPAGING
	int rc;

	rc = uk_paging_pt_set_active(vas->pt);
	if (unlikely(rc))
		return rc;
#endif /* CONFIG_LIBUKPAGING */

	vmem_active_vas = vas;
	return 0;
}

int uk_vas_init(struct uk_vas *vas, struct uk_pagetable *pt __maybe_unused,
		struct uk_alloc *a)
{
	UK_ASSERT(vas);
	UK_ASSERT(pt);
	UK_ASSERT(a);

	vas->a = a;

#ifdef CONFIG_LIBUKPAGING
	vas->pt = pt;

	vas->vma_base = UK_PAGING_PAGE_ALIGN_UP(CONFIG_LIBUKVMEM_DEFAULT_BASE);
	UK_ASSERT(uk_paging_vaddr_isvalid(vas->vma_base));
#endif /* CONFIG_LIBUKPAGING */

	vas->flags = 0;
	vas->zombie_reap_pending = 0;

	UK_INIT_LIST_HEAD(&vas->vma_list);
	UK_INIT_LIST_HEAD(&vas->zombie_reap);
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
	UK_INIT_LIST_HEAD(&vas->quarantine_vmas);
	vas->quarantine_count = 0;
	vas->quarantine_pages = 0;
#endif
	vas->vma_tree_root = __NULL;

	return 0;
}

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
static void vmem_vma_unmap_detached_unlock(struct uk_vas *vas,
					   struct uk_list_head *list,
					   int pt_locked);
static void vmem_vma_destroy_list(struct uk_list_head *list);
#endif /* CONFIG_UKPLAT_SMP_SYNC && CONFIG_LIBUKPAGING */

void uk_vas_destroy(struct uk_vas *vas)
{
	struct uk_vma *vma, *next;

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
	UK_LIST_HEAD(reap);
	UK_LIST_HEAD(zreap);

	vmem_lock(vas);
	(void)vmem_quarantine_drain_all_locked(vas);
	{
		unsigned long (*reclaim)(struct uk_vas *) =
			__atomic_load_n(&vmem_reclaim_locked, __ATOMIC_ACQUIRE);

		if (reclaim)
			(void)reclaim(vas);
	}
	vas->vma_tree_root = __NULL;
	uk_list_for_each_entry_safe(vma, next, &vas->vma_list, vma_list) {
		uk_list_del(&vma->vma_list);
		if (!uk_list_empty(&vma->owner_list))
			uk_list_del_init(&vma->owner_list);
		uk_list_add_tail(&vma->vma_list, &reap);
	}
	uk_list_for_each_entry_safe(vma, next, &vas->zombie_reap, vma_list) {
		uk_list_del(&vma->vma_list);
		uk_list_add_tail(&vma->vma_list, &zreap);
	}
	__atomic_store_n(&vas->zombie_reap_pending, 0U, __ATOMIC_RELEASE);
	vmem_vma_unmap_detached_unlock(vas, &reap, 1);
	vmem_vma_destroy_list(&reap);
	vmem_vma_destroy_list(&zreap);
#else
	vas->vma_tree_root = __NULL;
	uk_list_for_each_entry_safe(vma, next, &vas->vma_list, vma_list) {
		vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
		if (!uk_list_empty(&vma->owner_list))
			uk_list_del_init(&vma->owner_list);
		uk_list_del_init(&vma->vma_list);
		vmem_vma_destroy(vma);
	}
	uk_list_for_each_entry_safe(vma, next, &vas->zombie_reap, vma_list) {
		uk_list_del_init(&vma->vma_list);
		vmem_vma_destroy(vma);
	}
	__atomic_store_n(&vas->zombie_reap_pending, 0U, __ATOMIC_RELEASE);
#endif

	UK_ASSERT(uk_list_empty(&vas->vma_list));

	if (vmem_active_vas == vas)
		vmem_active_vas = __NULL;
}

static void vmem_vma_destroy(struct uk_vma *vma)
{
	UK_ASSERT(vma);

	if (vma->ops->destroy)
		vma->ops->destroy(vma);

	uk_free(vma->vas->a, vma);
}

static void vmem_vma_unlink_and_free(struct uk_vma *vma)
{
	UK_ASSERT(vma);
	UK_ASSERT(!uk_list_empty(&vma->vma_list));

	vmem_vma_tree_unlink(vma->vas, vma);
	vmem_vma_destroy(vma);
}

static struct uk_vma *vmem_vma_find(struct uk_vas *vas, __vaddr_t vaddr,
				    __sz len)
{
	struct uk_vma *n, *cand = __NULL;
	__vaddr_t vstart = vaddr;
	__vaddr_t vend = vaddr + MAX(len, (__sz)1);

	UK_ASSERT(vas);
	UK_ASSERT(vaddr <= __VADDR_MAX - len);

	n = vas->vma_tree_root;
	while (n) {
		if (n->end > vstart) {
			cand = n;
			n = UK_RB_LEFT(n, rb_entry);
		} else {
			n = UK_RB_RIGHT(n, rb_entry);
		}
	}

	if (cand && cand->start < vend)
		return cand;
	return __NULL;
}

void uk_vmem_set_reclaim_locked(unsigned long (*fn)(struct uk_vas *vas))
{
	__atomic_store_n(&vmem_reclaim_locked, fn, __ATOMIC_RELEASE);
}

void uk_vmem_set_evict_locked(void (*fn)(struct uk_vas *vas, __vaddr_t vaddr,
					 __sz len))
{
	__atomic_store_n(&vmem_evict_locked, fn, __ATOMIC_RELEASE);
}

const struct uk_vma *uk_vma_find(struct uk_vas *vas, __vaddr_t vaddr)
{
	const struct uk_vma *vma;

	vmem_lock(vas);
	vma = vmem_vma_find(vas, vaddr, 0);
	if (vma && (vma->flags & UK_VMA_FLAG_DEAD))
		vma = __NULL;
	vmem_unlock(vas);
	return vma;
}

struct uk_vma *uk_vma_find_mut_locked(struct uk_vas *vas, __vaddr_t vaddr,
				      __sz len)
{
	return vmem_vma_find(vas, vaddr, len);
}

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
static inline int vmem_is_locked(const struct uk_vas *vas)
{
	return __atomic_load_n(&vas->pt->sync.owner, __ATOMIC_RELAXED) ==
	       ukplat_smp_idx() + 1;
}
#else
static inline int vmem_is_locked(const struct uk_vas *vas __unused)
{
	return 0;
}
#endif

void uk_vma_drop_zombie_locked(struct uk_vas *vas, struct uk_vma *vma)
{
	UK_ASSERT(vas && vma && vma->vas == vas);
	UK_ASSERT(vma->flags & UK_VMA_FLAG_DEAD);
	vmem_vma_tree_unlink(vas, vma);
	vma->owner = __NULL;
	uk_list_add_tail(&vma->vma_list, &vas->zombie_reap);
	__atomic_store_n(&vas->zombie_reap_pending, 1U, __ATOMIC_RELEASE);
}

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__) && \
    defined(CONFIG_LIBUKPAGING)
static void vmem_quarantine_piggyback_locked(struct uk_vas *vas)
{
	struct uk_vma *vma, *next;
	__u64 done_seq;

	if (!vas || !vas->pt || vas->quarantine_count == 0)
		return;
	done_seq = uk_paging_pt_full_flush_seq(vas->pt);
	uk_list_for_each_entry_safe(vma, next, &vas->quarantine_vmas,
				    owner_list) {
		if (vma->quarantine_seq > done_seq)
			break;
		UK_ASSERT(vas->quarantine_count > 0);
		vas->quarantine_count--;
		uk_vma_drop_zombie_locked(vas, vma);
	}
	if (vas->quarantine_count == 0)
		vas->quarantine_pages = 0;
}

static unsigned long vmem_quarantine_drain_all_locked(struct uk_vas *vas)
{
	unsigned long freed = 0;

	if (!vas || !vas->pt)
		return 0;
	vmem_quarantine_piggyback_locked(vas);
	if (vas->quarantine_count == 0)
		return 0;
	freed = uk_paging_pt_qdrain_locked(vas->pt);
	vmem_quarantine_piggyback_locked(vas);
	UK_ASSERT(vas->quarantine_count == 0 && vas->quarantine_pages == 0);
	return freed;
}

int uk_vma_quarantine_zombie_locked(struct uk_vas *vas, struct uk_vma *vma,
				    const __paddr_t *frames,
				    unsigned int npages,
				    unsigned int present_pages)
{
	unsigned int i;

	if (!vas || !vas->pt || !vma || ukplat_smp_count() <= 1 ||
	    vas->pt != uk_paging_pt_get_active() ||
	    !vma->ops->can_quarantine ||
	    !(vma->flags & UK_VMA_FLAG_ZOMBIE) ||
	    present_pages > VAS_QUARANTINE_MAX_PAGES)
		return 0;

	vmem_quarantine_piggyback_locked(vas);
	if (present_pages == 0) {
		uk_vma_drop_zombie_locked(vas, vma);
		return 1;
	}
	if (vas->quarantine_count >= VAS_QUARANTINE_MAX_VMAS ||
	    vas->quarantine_pages + present_pages > VAS_QUARANTINE_MAX_PAGES)
		(void)vmem_quarantine_drain_all_locked(vas);

	for (i = 0; i < npages; i++)
		if (frames[i] != UK_PAGING_PADDR_INV)
			uk_paging_pt_qfree_frames(vas->pt, frames[i], 1);

	if (!uk_list_empty(&vma->owner_list))
		uk_list_del_init(&vma->owner_list);
	vma->owner = __NULL;
	vma->flags = (vma->flags & ~UK_VMA_FLAG_ZOMBIE) |
		     UK_VMA_FLAG_QUARANTINE;
	vma->quarantine_seq = uk_paging_pt_full_flush_seq(vas->pt) + 1;
	uk_list_add_tail(&vma->owner_list, &vas->quarantine_vmas);
	vas->quarantine_count++;
	vas->quarantine_pages += present_pages;
	return 1;
}

static int vmem_try_quarantine_vma_locked(struct uk_vas *vas,
					  struct uk_vma *vma,
					  int owner_exiting)
{
	unsigned long max_vma_pages, q_pages, q_leaves = 0;
	const void *orig_owner;

	if (!vas || !vas->pt || !vma || ukplat_smp_count() <= 1 ||
	    vas->pt != uk_paging_pt_get_active() ||
	    !vma->ops->can_quarantine ||
	    (vma->flags & (UK_VMA_FLAG_SHARED | UK_VMA_FLAG_DEAD)) ||
	    vma->owner == __NULL)
		return 0;

	max_vma_pages = uk_vma_len(vma) >> UK_PAGING_PAGE_SHIFT;
	if (max_vma_pages == 0 || max_vma_pages > VAS_QUARANTINE_MAX_PAGES)
		return 0;
	if (!owner_exiting && !vmem_owner_is_sole(vma->owner))
		return 0;

	vmem_quarantine_piggyback_locked(vas);
	if (vas->quarantine_count >= VAS_QUARANTINE_MAX_VMAS ||
	    vas->quarantine_pages + max_vma_pages > VAS_QUARANTINE_MAX_PAGES)
		(void)vmem_quarantine_drain_all_locked(vas);

	orig_owner = vma->owner;
	uk_paging_pt_begin_quarantine_unmap(vas->pt);
	vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
	q_pages = uk_paging_pt_end_quarantine_unmap(vas->pt, &q_leaves);

	if (q_leaves == 0) {
		vma->flags |= UK_VMA_FLAG_QUARANTINE;
		uk_vma_drop_zombie_locked(vas, vma);
		return 1;
	}
	if (!owner_exiting)
		vmem_owner_note_local_tlb(orig_owner);

	if (!uk_list_empty(&vma->owner_list))
		uk_list_del_init(&vma->owner_list);
	vma->owner = __NULL;
	vma->flags |= UK_VMA_FLAG_QUARANTINE;
	vma->quarantine_seq = uk_paging_pt_full_flush_seq(vas->pt) + 1;
	uk_list_add_tail(&vma->owner_list, &vas->quarantine_vmas);
	vas->quarantine_count++;
	vas->quarantine_pages += q_pages;
	return 1;
}
#else
#ifdef CONFIG_LIBUKPAGING
int uk_vma_quarantine_zombie_locked(struct uk_vas *vas __unused,
				    struct uk_vma *vma __unused,
				    const __paddr_t *frames __unused,
				    unsigned int npages __unused,
				    unsigned int present_pages __unused)
{
	return 0;
}
#endif
#endif

void uk_vmem_evict_dead_locked(struct uk_vas *vas, __vaddr_t vaddr, __sz len)
{
	vmem_evict_zombies_locked(vas, vaddr, len);
}

unsigned long uk_vmem_drain_quarantine_locked(struct uk_vas *vas)
{
	return vmem_quarantine_drain_all_locked(vas);
}

#ifdef CONFIG_LIBUKPAGING
static unsigned long vmem_reclaim_all_locked(struct uk_vas *vas)
{
	unsigned long (*reclaim)(struct uk_vas *) =
		__atomic_load_n(&vmem_reclaim_locked, __ATOMIC_ACQUIRE);
	__sz before;
	unsigned long freed;

	if (!vas || !vas->pt)
		return 0;
	before = vas->pt->fa ?
		__atomic_load_n(&vas->pt->fa->free_memory, __ATOMIC_RELAXED) :
		0;
	freed = vmem_quarantine_drain_all_locked(vas);
	if (reclaim)
		freed += reclaim(vas);
	freed += uk_paging_pt_reclaim_empty(vas->pt, 64);
	uk_paging_pt_flush(vas->pt);
	if (freed == 0 && vas->pt->fa) {
		__sz after = __atomic_load_n(&vas->pt->fa->free_memory,
					     __ATOMIC_RELAXED);

		if (after > before)
			freed = (unsigned long)((after - before) >>
						UK_PAGING_PAGE_SHIFT);
	}
	return freed;
}
#else
static inline unsigned long
vmem_reclaim_all_locked(struct uk_vas *vas __unused)
{
	return 0;
}
#endif /* CONFIG_LIBUKPAGING */

void uk_vma_reap_zombies(struct uk_vas *vas)
{
	UK_LIST_HEAD(reap);
	struct uk_vma *vma, *next;

	if (!vas ||
	    !__atomic_load_n(&vas->zombie_reap_pending, __ATOMIC_ACQUIRE) ||
	    vmem_is_locked(vas) || uk_lcpu_irqs_disabled())
		return;

	vmem_lock(vas);
	uk_list_for_each_entry_safe(vma, next, &vas->zombie_reap, vma_list) {
		uk_list_del(&vma->vma_list);
		uk_list_add_tail(&vma->vma_list, &reap);
	}
	__atomic_store_n(&vas->zombie_reap_pending, 0U, __ATOMIC_RELEASE);
	vmem_unlock(vas);

	uk_list_for_each_entry_safe(vma, next, &reap, vma_list)
		vmem_vma_destroy(vma);
}

void uk_vas_lock(struct uk_vas *vas)
{
	vmem_lock(vas);
}

void uk_vas_unlock(struct uk_vas *vas)
{
	vmem_unlock(vas);
}

static int vmem_check_owner_locked(struct uk_vas *vas, __vaddr_t vaddr,
				   __sz len, const void *owner)
{
	struct uk_vma *vma;
	__vaddr_t vend;

	UK_ASSERT(vas);
	if (!owner || len == 0)
		return 0;
	if (unlikely(vaddr > __VADDR_MAX - len))
		return -EINVAL;
	vmem_evict_zombies_locked(vas, vaddr, len);
	vend = vaddr + len;

	vma = vmem_vma_find(vas, vaddr, len);
	while (vma && vma->start < vend) {
		if (vma->end > vaddr && !(vma->flags & UK_VMA_FLAG_DEAD) &&
		    vma->owner != owner)
			return -EPERM;
		if (vma->vma_list.next == &vas->vma_list)
			break;
		vma = uk_list_next_entry(vma, vma_list);
	}

	return 0;
}

int uk_vma_check_owner(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		       const void *owner)
{
	int rc;

	if (!owner || len == 0)
		return 0;
	if (unlikely(vaddr > __VADDR_MAX - len))
		return -EINVAL;

	vmem_lock(vas);
	rc = vmem_check_owner_locked(vas, vaddr, len, owner);
	vmem_unlock(vas);
	return rc;
}

static int vmem_vma_find_range(struct uk_vas *vas, __vaddr_t *vaddr, __sz *len,
			       struct uk_vma **start, struct uk_vma **end,
			       int strict)
{
	struct uk_vma *vma_start, *vma_end, *next;
	__vaddr_t vstart, vend;
	__sz vl;
	int algn_lvl;

	UK_ASSERT(vas);
	UK_ASSERT(start);
	UK_ASSERT(end);

	UK_ASSERT(vaddr);
	vstart = *vaddr;

	UK_ASSERT(len);
	vl = *len;

	UK_ASSERT(vstart <= __VADDR_MAX - vl);
	vend = vstart + vl;

	if (!*start) {
		vma_start = vmem_vma_find(vas, vstart, vl);
		if (unlikely(!vma_start))
			return -ENOENT;
	} else {
		vma_start = *start;
	}

	/* Adjust vstart to make sure it is within the VMA. We expect
	 * vstart to be properly aligned by the caller.
	 */
	UK_ASSERT(vstart < vma_start->end);
	if (vstart < vma_start->start) {
		if (strict)
			return -ENOENT;

		vstart = vma_start->start;
	} else if (vstart > vma_start->start) {
		algn_lvl = MAX(vma_start->page_lvl, UK_PAGING_PAGE_LEVEL);
		if (!UK_PAGING_PAGE_Lx_ALIGNED(vstart, algn_lvl))
			return -EINVAL;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vstart, MAX(vma_start->page_lvl,
							UK_PAGING_PAGE_LEVEL)));

	/* Find the end VMA */
	vma_end = vma_start;
	if (likely(vl > 0)) {
		while (vma_end->vma_list.next != &vas->vma_list) {
			if (vend > vma_end->start && vend <= vma_end->end)
				break;

			/* In strict mode, we do not allow the specified
			 * address range to contain holes between VMAs
			 */
			next = uk_list_next_entry(vma_end, vma_list);
			if (strict && vma_end->end != next->start)
				return -ENOENT;

			if (vend <= next->start)
				break;

			vma_end = next;
		}

		/* Adjust vend to make sure it is within the VMA. We expect
		 * vend to be properly aligned by the caller (via len).
		 */
		if (vend > vma_end->end) {
			if (strict)
				return -ENOENT;

			vend = vma_end->end;
		} else if (vend < vma_end->end) {
			algn_lvl = MAX(vma_end->page_lvl, UK_PAGING_PAGE_LEVEL);
			if (!UK_PAGING_PAGE_Lx_ALIGNED(vend, algn_lvl))
				return -EINVAL;
		}
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vend, MAX(vma_end->page_lvl,
						      UK_PAGING_PAGE_LEVEL)));

	UK_ASSERT(vend > vstart);
	UK_ASSERT(vstart >= vma_start->start && vstart < vma_start->end);
	UK_ASSERT(vend > vma_end->start && vend <= vma_end->end);
	UK_ASSERT(uk_paging_vaddr_range_isvalid(vstart, vend - vstart));

	*vaddr = vstart;
	*len   = vend - vstart;
	*start = vma_start;
	*end   = vma_end;

	return 0;
}

static void vmem_vma_insert(struct uk_vas *vas, struct uk_vma *vma)
{
	struct uk_vma *n, *next = __NULL, *prev_vma = __NULL;

	UK_ASSERT(vas);
	UK_ASSERT(uk_list_empty(&vma->vma_list));
	UK_ASSERT(!vmem_vma_find(vas, vma->start, vma->end - vma->start));

	n = vas->vma_tree_root;
	while (n) {
		if (vma->start < n->end) {
			UK_ASSERT(vma->end <= n->start);
			next = n;
			n = UK_RB_LEFT(n, rb_entry);
		} else {
			prev_vma = n;
			n = UK_RB_RIGHT(n, rb_entry);
		}
	}
	if (next) {
		prev_vma = (next->vma_list.prev == &vas->vma_list) ?
			__NULL : uk_list_prev_entry(next, vma_list);
	} else if (!uk_list_empty(&vas->vma_list)) {
		prev_vma = uk_list_last_entry(&vas->vma_list, struct uk_vma,
					      vma_list);
	}

	vmem_vma_tree_link_after(vas, prev_vma, vma);
}

static inline int vmem_vma_can_merge(struct uk_vma *vma, struct uk_vma *next)
{
	UK_ASSERT(vma);
	UK_ASSERT(next);
	UK_ASSERT(vma->vas == next->vas);

	if ((vma->flags | next->flags) & UK_VMA_FLAG_DEAD)
		return 0;

	return ((vma->end == next->start) &&
		!((vma->flags | next->flags) & UK_VMA_FLAG_DEAD) &&
		(vma->ops == next->ops) &&
		(vma->attr == next->attr) &&
		(vma->flags == next->flags) &&
		(vma->page_lvl == next->page_lvl) &&
		(vma->name == next->name) &&
		(vma->owner == next->owner));
}

static int vmem_vma_do_try_merge_with_next(struct uk_vma *vma)
{
	struct uk_vma *next;
	int rc;

	UK_ASSERT(vma);

	if (vma->vma_list.next == &vma->vas->vma_list)
		return -ENOENT;

	next = uk_list_next_entry(vma, vma_list);

	if (!vmem_vma_can_merge(vma, next))
		return -EPERM;

	rc = VMA_MERGE(vma, next);
	if (unlikely(rc))
		return rc;

	/* Expand the VMA to include the next VMA */
	vma->end = next->end;

	/* Remove and destroy the next VMA. However, we keep the mapping! */
	vmem_vma_unlink_and_free(next);

	return 0;
}

static struct uk_vma *vmem_vma_try_merge_with_next(struct uk_vma *vma)
{
	vmem_vma_do_try_merge_with_next(vma);
	return vma;
}

static struct uk_vma *vmem_vma_try_merge_with_prev(struct uk_vma *vma)
{
	struct uk_vma *prev;

	if (vma->vma_list.prev == &vma->vas->vma_list)
		return vma;

	prev = uk_list_prev_entry(vma, vma_list);
	return (vmem_vma_do_try_merge_with_next(prev) == 0) ? prev : vma;
}

static struct uk_vma *vmem_vma_try_merge(struct uk_vma *vma)
{
	vmem_vma_try_merge_with_next(vma);
	return vmem_vma_try_merge_with_prev(vma);
}

int uk_vma_retype(struct uk_vas *vas, __vaddr_t vaddr,
		  const struct uk_vma_ops *ops, const char *name)
{
	struct uk_vma *vma;
	int rc = 0;

	UK_ASSERT(ops);
	UK_ASSERT(!ops->new && !ops->destroy);

	vmem_lock(vas);
	vmem_evict_zombies_locked(vas, vaddr, 1);
	vma = vmem_vma_find(vas, vaddr, 0);
	if (unlikely(!vma || vma->start != vaddr ||
		     (vma->flags & UK_VMA_FLAG_DEAD)))
		rc = -ENOENT;
	else {
		/* Neither type keeps state of its own in the VMA */
		UK_ASSERT(!vma->ops->new && !vma->ops->destroy);
		vma->ops = ops;
		vma->name = name;
		vmem_vma_try_merge(vma);
	}
	vmem_unlock(vas);
	uk_vma_reap_zombies(vas);
	return rc;
}

#ifdef CONFIG_LIBUKPAGING
static inline const void *vmem_vma_sync_owner(const struct uk_vma *vma)
{
	return (vma->flags & UK_VMA_FLAG_SHARED) ? __NULL : vma->owner;
}

static inline int vmem_vma_allow_thp(const struct uk_vma *vma)
{
#ifdef UK_PAGING_PAGE_LARGE_LEVEL
	if (uk_paging_page_largest_level() < UK_PAGING_PAGE_LARGE_LEVEL ||
	    vma->ops != &uk_vma_anon_ops || vma->page_lvl >= 0 ||
	    (vma->flags & UK_VMA_FLAG_NOHUGEPAGE))
		return 0;
	if ((vma->flags & UK_VMA_FLAG_HUGEPAGE) ||
	    (vma->flags & UK_VMA_FLAG_SHARED))
		return 1;
	return ukplat_smp_count() > 1 &&
	       (vma->end - vma->start) >= (4UL << 20);
#else
	(void)vma;
	return 0;
#endif
}
#endif

/* Argument list is empty to accept (and ignore) any number of args.
 *
 * Do not convert to `uk_vma_op_deny(void)` no matter how much your static code
 * checker screams at you.
 */
int uk_vma_op_deny()
{
	return -EPERM;
}

static int vmem_vma_split(struct uk_vma *vma, __vaddr_t vaddr,
			  struct uk_vma **new_vma)
{
	struct uk_vma *v = __NULL;
	int rc;

	UK_ASSERT(vma);
	UK_ASSERT(new_vma);

	UK_ASSERT(vaddr >= vma->start && vaddr < vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vma->end - vaddr,
					    MAX(vma->page_lvl,
						UK_PAGING_PAGE_LEVEL)));

	if ((const void *)vma->ops->split == (const void *)uk_vma_op_deny)
		return -EPERM;

#ifdef CONFIG_LIBUKPAGING
	if (vma->page_lvl < 0 && vma->vas && vma->vas->pt) {
		const void *prev = uk_paging_pt_scope_owner(
			vma->vas->pt, vmem_vma_sync_owner(vma));

		rc = uk_paging_page_split(vma->vas->pt, vaddr);
		(void)uk_paging_pt_scope_owner(vma->vas->pt, prev);
		if (unlikely(rc))
			return rc;
	}
#endif

	rc = VMA_SPLIT(vma, vaddr, &v);
	if (unlikely(rc))
		return rc;

	if (!v) {
		v = uk_malloc(vma->vas->a, sizeof(struct uk_vma));
		if (unlikely(!v))
			return -ENOMEM;
	}

	UK_ASSERT(v);

	UK_INIT_LIST_HEAD(&v->vma_list);
	UK_INIT_LIST_HEAD(&v->owner_list);
	v->start	= vaddr;
	v->end		= vma->end;
	v->vas		= vma->vas;
	v->ops		= vma->ops;
	v->attr		= vma->attr;
	v->flags	= vma->flags;
	v->page_lvl	= vma->page_lvl;
	v->name		= vma->name;
	v->owner	= vma->owner;

	vma->end	= vaddr;

	vmem_vma_tree_link_after(vma->vas, vma, v);

	*new_vma = v;
	return 0;
}

static inline int vmem_vma_need_split(struct uk_vma *vma, __sz len,
				      unsigned long *attr)
{
	UK_ASSERT(vma);

	return (len > 0) && (!attr || (vma->attr != *attr));
}

static int vmem_vma_split_vmas(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			       unsigned long *attr, struct uk_vma **start,
			       struct uk_vma **end, int strict)
{
	struct uk_vma *vma_start = __NULL, *vma_end, *vma;
	__vaddr_t vend;
	__sz left, right;
	int rc;

	UK_ASSERT(vas);
	UK_ASSERT(start);
	UK_ASSERT(end);

	/*
	 * We can have the following cases:
	 *
	 * AAAAAAAAA        AAAAAAAAA         AAAAAAAAA         AAAAAAAAA
	 * ^-------^        ^---^                 ^---^           ^---^
	 *
	 * AAA C BBB        AAA C BBB         AAA C BBB         AAA C BBB
	 * ^-------^         ^------^         ^------^           ^-----^
	 */
	rc = vmem_vma_find_range(vas, &vaddr, &len, &vma_start, &vma_end,
				 strict);
	if (unlikely(rc))
		return rc;

	vend  = vaddr + len;
	left  = vaddr - vma_start->start;
	right = vma_end->end - vend;

	if (vmem_vma_need_split(vma_start, left, attr)) {
		rc = vmem_vma_split(vma_start, vaddr, &vma);
		if (unlikely(rc))
			return rc;

		UK_ASSERT(vma);

		if (vma_start == vma_end)
			vma_end = vma;

		vma_start = vma;
	}

	if (likely(len > 0)) {
		if (vmem_vma_need_split(vma_end, right, attr)) {
			rc = vmem_vma_split(vma_end, vend, &vma);
			if (unlikely(rc)) {
				vmem_vma_try_merge(vma_start);
				return rc;
			}

			UK_ASSERT(vma);
		}
	} else {
		UK_ASSERT(vma_start == vma_end);
	}

	*start = vma_start;
	*end   = vma_end;

	return 0;
}

int uk_vma_op_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len)
{
	UK_ASSERT(vaddr >= vma->start);
	UK_ASSERT(vaddr + len <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(len));

	return uk_paging_page_unmap(vma->vas->pt, vaddr,
				    len / UK_PAGING_PAGE_SIZE, 0);
}

static void vmem_vma_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len)
{
	int rc;

	UK_ASSERT(vma);

	UK_ASSERT(vaddr >= vma->start && vaddr < vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(vaddr <= __VADDR_MAX - len);
	UK_ASSERT((vaddr + len) > vma->start && (vaddr + len) <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(len, MAX(vma->page_lvl,
						     UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(len > 0);

#ifdef CONFIG_LIBUKPAGING
	{
		const void *prev = uk_paging_pt_scope_owner(
			vma->vas->pt, vmem_vma_sync_owner(vma));

		rc = VMA_UNMAP(vma, vaddr, len);
		(void)uk_paging_pt_scope_owner(vma->vas->pt, prev);
	}
#else
	rc = VMA_UNMAP(vma, vaddr, len);
#endif
	if (unlikely(rc)) {
		/* We consider a failure to unmap an address range as fatal
		 * to simplify error handling.
		 */
		UK_CRASH("Failed to unmap address range 0x%" __PRIvaddr
			 "-0x%" __PRIvaddr ": %d", vaddr, vaddr + len, rc);
	}
}

static void vmem_vma_unmap_and_free(struct uk_vma *vma)
{
	vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
	vmem_vma_destroy(vma);
}

static void vmem_vma_detach_range(struct uk_vas *vas, struct uk_vma *start,
				  struct uk_vma *end, struct uk_list_head *out)
{
	struct uk_vma *cur = start, *next;

	for (;;) {
		next = (cur == end) ? __NULL :
			uk_list_next_entry(cur, vma_list);
		vmem_vma_tree_unlink(vas, cur);
		uk_list_add_tail(&cur->vma_list, out);
		if (cur == end)
			break;
		cur = next;
	}
}

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
/* Unmap detached VMAs in @list, holding vas->pt's lock across consecutive
 * uk_vma_op_unmap entries so one shootdown covers the whole batch.  Caller
 * enters with @pt_locked reflecting whether vmem_lock(vas) is held, and
 * exits unlocked.
 */
static void vmem_vma_unmap_detached_unlock(struct uk_vas *vas,
					   struct uk_list_head *list,
					   int pt_locked)
{
	struct uk_vma *vma;

	uk_list_for_each_entry(vma, list, vma_list) {
		if (vma->ops->unmap == uk_vma_op_unmap ||
		    vma->ops->unmap_batch) {
			if (!pt_locked) {
				uk_paging_pt_lock(vas->pt);
				pt_locked = 1;
			}
		} else if (pt_locked) {
			uk_paging_pt_unlock(vas->pt);
			pt_locked = 0;
		}
		vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
	}
	if (pt_locked) {
#if defined(__x86_64__)
		if (vas->quarantine_count > 0 &&
		    uk_paging_pt_will_full_flush(vas->pt)) {
			uk_paging_pt_flush(vas->pt);
			vmem_quarantine_piggyback_locked(vas);
		}
#endif
		uk_paging_pt_unlock(vas->pt);
	}
}

static void vmem_vma_destroy_list(struct uk_list_head *list)
{
	struct uk_vma *vma, *next;

	uk_list_for_each_entry_safe(vma, next, list, vma_list)
		vmem_vma_destroy(vma);
}
#else /* !CONFIG_UKPLAT_SMP_SYNC || !CONFIG_LIBUKPAGING */
static int vmem_do_unmap(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			 unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	UK_LIST_HEAD(reap);
	struct uk_vma *vma, *next;
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_split_vmas(vas, vaddr, len, __NULL,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	vmem_vma_detach_range(vas, vma_start, vma_end, &reap);
	uk_list_for_each_entry_safe(vma, next, &reap, vma_list)
		vmem_vma_unmap_and_free(vma);

	return 0;
}
#endif /* !CONFIG_UKPLAT_SMP_SYNC || !CONFIG_LIBUKPAGING */

int uk_vma_unmap(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		 unsigned long flags)
{
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
	struct uk_vma *vma_start = __NULL, *vma_end;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	UK_LIST_HEAD(reap);
	int rc;

	if (unlikely(len == 0))
		return 0;

	vmem_lock(vas);
	vmem_evict_zombies_locked(vas, vaddr, len);
	if (vas->pt && vas->pt->fa &&
	    __atomic_load_n(&vas->pt->fa->free_memory, __ATOMIC_RELAXED) <
		    (8UL << UK_PAGING_PAGE_SHIFT))
		(void)vmem_reclaim_all_locked(vas);
	rc = vmem_vma_split_vmas(vas, vaddr, len, __NULL,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc == -ENOMEM) && vmem_reclaim_all_locked(vas) > 0)
		rc = vmem_vma_split_vmas(vas, vaddr, len, __NULL,
					 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		vmem_unlock(vas);
		uk_vma_reap_zombies(vas);
		return (rc == -ENOENT && !strict) ? 0 : rc;
	}
#if defined(__x86_64__)
	{
		struct uk_vma *cur = vma_start, *next;

		for (;;) {
			next = (cur == vma_end) ? __NULL :
				uk_list_next_entry(cur, vma_list);
			if (!vmem_try_quarantine_vma_locked(vas, cur, 0)) {
				vmem_vma_tree_unlink(vas, cur);
				uk_list_add_tail(&cur->vma_list, &reap);
			}
			if (cur == vma_end)
				break;
			cur = next;
		}
	}
	if (uk_list_empty(&reap)) {
		if (vas->quarantine_count > 0 &&
		    uk_paging_pt_will_full_flush(vas->pt)) {
			uk_paging_pt_flush(vas->pt);
			vmem_quarantine_piggyback_locked(vas);
		}
		vmem_unlock(vas);
		uk_vma_reap_zombies(vas);
		return 0;
	}
#else
	vmem_vma_detach_range(vas, vma_start, vma_end, &reap);
#endif
	vmem_vma_unmap_detached_unlock(vas, &reap, 1);
	vmem_vma_destroy_list(&reap);
	uk_vma_reap_zombies(vas);
	return 0;
#else
	int rc;

	vmem_lock(vas);
	vmem_evict_zombies_locked(vas, vaddr, len);
	rc = vmem_do_unmap(vas, vaddr, len, flags);
	vmem_unlock(vas);
	uk_vma_reap_zombies(vas);
	return rc;
#endif
}

int uk_vma_unmap_stack(struct uk_vas *vas, __vaddr_t sp_base, __u64 cpumask)
{
	struct uk_vma *vma;

	UK_ASSERT(vas);
	vmem_lock(vas);
	vma = vmem_vma_find(vas, sp_base, 0);
	if (unlikely(!vma || (vma->flags & UK_VMA_FLAG_DEAD))) {
		vmem_unlock(vas);
		return -ENOENT;
	}
	vmem_vma_tree_unlink(vas, vma);
#ifdef CONFIG_LIBUKPAGING
	{
		__u64 prev_mask = uk_paging_pt_scope_cpumask(vas->pt, cpumask);
		int rc = VMA_UNMAP(vma, vma->start, uk_vma_len(vma));

		(void)uk_paging_pt_scope_cpumask(vas->pt, prev_mask);
		if (unlikely(rc))
			UK_CRASH("Failed to unmap stack VMA 0x%" __PRIvaddr
				 ": %d", vma->start, rc);
	}
#else
	(void)cpumask;
	vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
#endif
	vmem_unlock(vas);
	vmem_vma_destroy(vma);
	return 0;
}

static __vaddr_t vma_rb_find_gap(struct uk_vas *vas, struct uk_vma *n,
				 __vaddr_t base, __sz align, __sz len)
{
	struct uk_vma *left, *right, *prev;
	__vaddr_t va, gap_start;

	if (!n || n->rb_max_gap < len)
		return UK_PAGING_VADDR_INV;

	left = UK_RB_LEFT(n, rb_entry);
	if (left && left->rb_max_gap >= len &&
	    n->start > base && n->start - base >= len) {
		va = vma_rb_find_gap(vas, left, base, align, len);
		if (va != UK_PAGING_VADDR_INV)
			return va;
	}

	if (n->start > base && n->start - base >= len) {
		prev = (n->vma_list.prev == &vas->vma_list) ?
			__NULL : uk_list_prev_entry(n, vma_list);
		gap_start = prev ? MAX(prev->end, base) : base;
		if (likely(gap_start <= __VADDR_MAX - align)) {
			va = ALIGN_UP(gap_start, align);
			if (va <= __VADDR_MAX - len && va + len <= n->start)
				return va;
		}
	}

	right = UK_RB_RIGHT(n, rb_entry);
	if (right && right->rb_max_gap >= len)
		return vma_rb_find_gap(vas, right, base, align, len);

	return UK_PAGING_VADDR_INV;
}

static __vaddr_t vmem_first_fit(struct uk_vas *vas, __vaddr_t base, __sz align,
				__sz len)
{
	__vaddr_t vaddr;
	struct uk_vma *last;

	UK_ASSERT(vas);

	vaddr = vma_rb_find_gap(vas, vas->vma_tree_root, base, align, len);
	if (vaddr != UK_PAGING_VADDR_INV)
		return vaddr;

	last = uk_list_empty(&vas->vma_list) ? __NULL :
		uk_list_last_entry(&vas->vma_list, struct uk_vma, vma_list);
	vaddr = last ? MAX(last->end, base) : base;

	if (unlikely(vaddr > __VADDR_MAX - align))
		return UK_PAGING_VADDR_INV;

	vaddr = ALIGN_UP(vaddr, align);
	if (unlikely(vaddr > __VADDR_MAX - len))
		return UK_PAGING_VADDR_INV;

	return vaddr;
}

#if CONFIG_LIBUKVMEM_RESERVE_PAGES
/* Whether a fault with @regs was taken by the kernel: on the auxiliary stack
 * system calls run on (copying to a program's buffer, say), or on an
 * exception stack. As posix-process tells them apart (system_error.c).
 */
static int vmem_fault_in_kernel(struct uk_lcpu_regs *regs)
{
	__u64 idx = uk_lcpu_get_current_idx_in_except();
	__uptr auxsp, sp;

	/* Not on an exception stack (the handler took the fault on another
	 * stack): no telling, so taken as the kernel's, which may not fail
	 */
	if (idx >= CONFIG_UKPLAT_CPU_MAXCOUNT)
		return 1;
	auxsp = uk_pcpuvar_lval(idx, UK_LCPU_AUXSP_SYM);
	sp = uk_lcpu_regs_get(regs, SP);
	if (!auxsp || SP_IN_AUXSP(sp, auxsp))
		return 1;
	return sp >= uk_pal_except_get_except_stack_base() &&
	       sp < uk_pal_except_get_except_stack_base() +
		    CONFIG_UKPLAT_CPU_MAXCOUNT * 3 * CPU_EXCEPT_STACK_SIZE;
}
#endif /* CONFIG_LIBUKVMEM_RESERVE_PAGES */

/* A program's fault in its own mapping (one with an owner) may not take the
 * frames kept for the kernel: a fault the kernel takes, on its own stack or
 * on a program's buffer a system call fills, has no way to fail. The
 * program's fails instead, which ends it; a populate request (no @regs)
 * leaves the page to be faulted in when touched.
 */
static unsigned long vmem_vma_reserve_pages(struct uk_vma *vma,
					    struct uk_lcpu_regs *regs)
{
#if CONFIG_LIBUKVMEM_RESERVE_PAGES
	if (vma->owner && (!regs || !vmem_fault_in_kernel(regs)))
		return (unsigned long)CONFIG_LIBUKVMEM_RESERVE_PAGES;
#else /* !CONFIG_LIBUKVMEM_RESERVE_PAGES */
	(void)vma;
	(void)regs;
#endif /* !CONFIG_LIBUKVMEM_RESERVE_PAGES */
	return 0;
}

static int vmem_vma_reserved(struct uk_vma *vma, struct uk_vm_fault *fault)
{
#if CONFIG_LIBUKVMEM_RESERVE_PAGES
	struct uk_falloc *fa = vma->vas->pt->fa;

	return fault->reserve_pages &&
	       __atomic_load_n(&fa->free_memory, __ATOMIC_RELAXED) <
	       fault->len + (fault->reserve_pages << UK_PAGING_PAGE_SHIFT);
#else /* !CONFIG_LIBUKVMEM_RESERVE_PAGES */
	(void)vma;
	(void)fault;
	return 0;
#endif /* !CONFIG_LIBUKVMEM_RESERVE_PAGES */
}

/* vmem_mapx_populate() stopped a best-effort populate: not an error */
#define VMEM_POPULATE_STOP	(-ECANCELED)

static int vmem_mapx_populate(struct uk_pagetable *pt __unused,
			      __vaddr_t vaddr, __vaddr_t pt_vaddr __unused,
			      unsigned int level, __pte_t *pte, void *user)
{
	struct uk_vma *vma = (struct uk_vma *)user;
	struct uk_vm_fault fault = {
		.vaddr = vaddr,
		.vbase = vaddr,
		.len   = UK_PAGING_PAGE_Lx_SIZE(level),
		.paddr = UK_PAGING_PT_Lx_PTE_PADDR(*pte, level),
		.type  = UK_VMA_FAULT_SOFT | UK_VMA_FAULT_NONPRESENT,
		.pte   = *pte,
		.level = level,
		.regs  = __NULL,
		.reserve_pages = vmem_vma_reserve_pages(vma, __NULL),
	};
	int rc;

	UK_ASSERT(vma->ops);
	UK_ASSERT(vma->ops->fault);

	/* For a mapping of anonymous memory with MAP_POPULATE, best effort,
	 * as on Linux: what the reserve refuses is faulted in when touched,
	 * and refused then. A smaller page may fit first; past that the
	 * populate stops, rather than go on taking frames for the page tables
	 * of pages it leaves out (an advise request then fails, see
	 * uk_vma_op_advise()). Not for a VMA whose pages must be loaded now (a
	 * file's, which its fault handler cannot read): the mapping fails.
	 */
	if (vmem_vma_reserved(vma, &fault)) {
		if ((level > UK_PAGING_PAGE_LEVEL && vma->page_lvl < 0) ||
		    vma->ops != &uk_vma_anon_ops)
			return UK_PAGING_PAGE_MAPX_ETOOBIG;
		return VMEM_POPULATE_STOP;
	}

	rc = vma->ops->fault(vma, &fault);
	if (unlikely(rc)) {
		if (rc == -ENOMEM) {
			if ((level > UK_PAGING_PAGE_LEVEL &&
			     vma->page_lvl < 0) ||
			    vma->ops != &uk_vma_anon_ops)
				return UK_PAGING_PAGE_MAPX_ETOOBIG;
			if (fault.reserve_pages &&
			    vmem_vma_reserved(vma, &fault))
				return VMEM_POPULATE_STOP;
			return UK_PAGING_PAGE_MAPX_ETOOBIG;
		}

		return rc;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(fault.paddr, fault.level));

	*pte = UK_PAGING_PT_Lx_PTE_SET_PADDR(fault.pte, fault.level,
					     fault.paddr);

	return 0;
}

static int vmem_do_map_owned(struct uk_vas *vas, __vaddr_t *vaddr, __sz len,
			     unsigned long attr, unsigned long flags,
			     const char *name, const struct uk_vma_ops *ops,
			     void *args, const void *owner)
{
	unsigned int order = UK_VMA_MAP_SIZE_TO_ORDER(flags);
	unsigned int align_order = UK_VMA_MAP_ALIGN_TO_ORDER(flags);
	int rc, to_lvl, algn_lvl, strict;
	struct uk_vma *vma_start = __NULL;
	struct uk_vma *vma_end = __NULL;
	struct uk_vma *vma = __NULL;
	unsigned long extf;
	unsigned long flgs;
	__vaddr_t va, base;
	__sz va_align;

	UK_ASSERT(vas);
	UK_ASSERT(vaddr);
	UK_ASSERT(ops);
	UK_ASSERT(len > 0);

	if (order > 0) {
		UK_ASSERT(order >= 12);

		to_lvl   = UK_PAGING_PAGE_SHIFT_Lx(order);
		algn_lvl = to_lvl;

		UK_ASSERT(UK_PAGING_PAGE_Lx_HAS(algn_lvl));
	} else {
		to_lvl   = -1;
		algn_lvl = UK_PAGING_PAGE_LEVEL;
	}

	if (unlikely(!UK_PAGING_PAGE_Lx_ALIGNED(len, algn_lvl)))
		return -EINVAL;

	va_align = UK_PAGING_PAGE_Lx_SIZE(algn_lvl);
	if (align_order > 0) {
		if (unlikely(align_order < UK_PAGING_PAGE_SHIFT ||
			     align_order >= sizeof(__sz) * 8))
			return -EINVAL;
		va_align = MAX(va_align, (__sz)1UL << align_order);
	}

	va = *vaddr;
	vmem_quarantine_piggyback_locked(vas);
	if (va == UK_PAGING_VADDR_ANY) {
		/* Select the first virtual address range starting at the
		 * mapping base that can accommodate the requested VMA.
		 * On APs, prefer a per-CPU 64 GiB sub-arena so concurrent
		 * processes reuse CPU-local page-table subtrees.
		 */
		base = (ops->get_base) ? ops->get_base(vas, args, flags) :
					 vas->vma_base;
#ifdef CONFIG_UKPLAT_SMP_SYNC
		if (!ops->get_base && ukplat_smp_idx() > 0) {
			__vaddr_t ap_base = base +
				((__vaddr_t)ukplat_smp_idx() << 36);

			if (ap_base > base &&
			    uk_paging_vaddr_range_isvalid(ap_base, len)) {
				va = vmem_first_fit(vas, ap_base, va_align,
						    len);
				if (va != UK_PAGING_VADDR_INV &&
				    uk_paging_vaddr_range_isvalid(va, len))
					goto found_va;
			}
		}
#endif
		va = vmem_first_fit(vas, base, va_align, len);
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
		if (unlikely(va == UK_PAGING_VADDR_INV) &&
		    vas->quarantine_count > 0) {
			(void)vmem_quarantine_drain_all_locked(vas);
			va = vmem_first_fit(vas, base, va_align, len);
		}
#endif
		if (unlikely(va == UK_PAGING_VADDR_INV))
			return -ENOMEM;
#ifdef CONFIG_UKPLAT_SMP_SYNC
found_va:
		;
#endif
	} else {
		if (unlikely(!UK_PAGING_PAGE_Lx_ALIGNED(va, algn_lvl) ||
			     (va & (va_align - 1))))
			return -EINVAL;
		if (unlikely(va > __VADDR_MAX - len))
			return -ENOMEM;

		vmem_evict_zombies_locked(vas, va, len);

		/* The caller specified an exact address to map to. We only
		 * allow this if the mapping does not collide with other
		 * mappings. However, we enforce the new mapping if the replace
		 * flag is provided by unmapping everything in the range first.
		 */
		if ((vma_start = vmem_vma_find(vas, va, len))) {
			if (unlikely(!(flags & UK_VMA_MAP_REPLACE)))
				return -EEXIST;

			rc = vmem_check_owner_locked(vas, va, len, owner);
			if (unlikely(rc))
				return rc;

#ifdef CONFIG_LIBUKPAGING
			if (vas->pt && vas->pt->fa &&
			    __atomic_load_n(&vas->pt->fa->free_memory,
					    __ATOMIC_RELAXED) <
				    (8UL << UK_PAGING_PAGE_SHIFT))
				(void)vmem_reclaim_all_locked(vas);
#endif
			strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
			rc = vmem_vma_split_vmas(vas, va, len, __NULL,
						 &vma_start, &vma_end, strict);
			if (unlikely(rc == -ENOMEM) &&
			    vmem_reclaim_all_locked(vas) > 0)
				rc = vmem_vma_split_vmas(vas, va, len, __NULL,
							 &vma_start, &vma_end,
							 strict);
			if (unlikely(rc))
				return rc;

			/* It could be that during the split operation we
			 * recognized that len must be aligned to a larger
			 * page size to allow the split.
			 */
			UK_ASSERT(vma_end->end > vma_start->start);
			len = vma_end->end - vma_start->start;
		}
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(va, algn_lvl));
	UK_ASSERT(va <= __VADDR_MAX - len);

	/* Applications can request invalid memory ranges in mmap. In case the
	 * address is not valid, then ENOMEM is the specfied error code.
	 * This should only happen rarely in practice, for example when JS
	 * engines (mozjs) do weird stuff to figure out the available address
	 * bits.
	 */
	if (unlikely(!uk_paging_vaddr_range_isvalid(va, len)))
		return -ENOMEM;

	/* Create a new VMA for the requested range. */
	if (ops->new) {
		/* Split also needs to allocate a new VMA */
		UK_ASSERT(ops->split);

		rc = ops->new(vas, va, len, args, attr, &flags, &vma);
		if (unlikely(rc))
			return rc;
	} else {
		vma = uk_malloc(vas->a, sizeof(struct uk_vma));
		if (unlikely(!vma))
			return -ENOMEM;

		vma->name = __NULL;
	}

	UK_ASSERT(vma);

	/* If this mapping replaces existing VMAs we now have to unmap them
	 * before we attempt to map the new VMA because this entail changes to
	 * the page table.
	 */
	if (vma_start) {
		UK_LIST_HEAD(repl);
		struct uk_vma *rv, *rnext;

		UK_ASSERT(vma_end);

		vmem_vma_detach_range(vas, vma_start, vma_end, &repl);
		uk_list_for_each_entry_safe(rv, rnext, &repl, vma_list)
			vmem_vma_unmap_and_free(rv);
#ifdef CONFIG_LIBUKPAGING
		uk_paging_pt_flush(vas->pt);
#endif
	}

	UK_ASSERT(vmem_vma_find(vas, va, len) == __NULL);

	/* Extract extended flags */
	extf = flags & (UK_VMA_MAP_EXTF_MASK << UK_VMA_MAP_EXTF_SHIFT);

	UK_INIT_LIST_HEAD(&vma->vma_list);
	UK_INIT_LIST_HEAD(&vma->owner_list);
	vma->start	= va;
	vma->end	= va + len;
	vma->vas	= vas;
	vma->ops	= ops;
	vma->attr	= attr;
	vma->flags	= extf;
	vma->page_lvl	= to_lvl;
	vma->owner	= owner;
	if (name)
		vma->name = name;

	if (flags & UK_VMA_MAP_UNINITIALIZED)
		vma->flags |= UK_VMA_FLAG_UNINITIALIZED;
	if (flags & UK_VMA_MAP_SHARED)
		vma->flags |= UK_VMA_FLAG_SHARED;
	if (flags & UK_VMA_MAP_HUGEPAGE)
		vma->flags |= UK_VMA_FLAG_HUGEPAGE;
	if (flags & UK_VMA_MAP_NOHUGEPAGE)
		vma->flags |= UK_VMA_FLAG_NOHUGEPAGE;

	if (flags & UK_VMA_MAP_POPULATE) {
		UK_ASSERT(vma->ops->fault);

		if (vma->page_lvl >= 0) {
			/* Enforce desired page size when populating the VMA */
			flgs = UK_PAGING_PAGE_FLAG_SIZE(vma->page_lvl) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
		} else if (vma->ops == &uk_vma_stack_ops ||
			   (vma->ops == &uk_vma_anon_ops &&
			    !vmem_vma_allow_thp(vma))) {
			flgs = UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
		} else {
			flgs = 0;
		}

		rc = uk_paging_page_mapx(vas->pt, vma->start, 0,
					 len >> UK_PAGING_PAGE_Lx_SHIFT(algn_lvl),
					 vma->attr, flgs,
					 &(struct uk_paging_page_mapx){
						.map = vmem_mapx_populate,
						.ctx = vma,
					 });
		if (rc == VMEM_POPULATE_STOP)
			rc = 0;
		if (unlikely(rc == -ENOMEM)) {
			if (vmem_reclaim_all_locked(vas) > 0) {
				VMA_UNMAP(vma, vma->start, uk_vma_len(vma));
				uk_paging_pt_flush(vas->pt);
				rc = uk_paging_page_mapx(
					vas->pt, vma->start, 0,
					len >> UK_PAGING_PAGE_Lx_SHIFT(algn_lvl),
					vma->attr, flgs,
					&(struct uk_paging_page_mapx){
						.map = vmem_mapx_populate,
						.ctx = vma,
					});
				if (rc == VMEM_POPULATE_STOP)
					rc = 0;
			}
		}
		if (unlikely(rc)) {
			/* If the address range replaces existing mappings, we
			 * have an unrecoverable error and the address range
			 * will be empty!  What was populated before the
			 * failure (the reserve fails a file's populate
			 * partway, see vmem_mapx_populate()) goes with it, or
			 * its frames stay mapped with no VMA.
			 */
			VMA_UNMAP(vma, vma->start, uk_vma_len(vma));
			vmem_vma_destroy(vma);

			return rc;
		}
	}

	vmem_vma_insert(vas, vma);
	vmem_vma_try_merge(vma);

	*vaddr = va;
	return 0;
}

int uk_vma_map_owned(struct uk_vas *vas, __vaddr_t *vaddr, __sz len,
		     unsigned long attr, unsigned long flags, const char *name,
		     const struct uk_vma_ops *ops, void *args,
		     const void *owner)
{
	int rc;

	vmem_lock(vas);
	rc = vmem_do_map_owned(vas, vaddr, len, attr, flags, name, ops, args,
			       owner);
	vmem_unlock(vas);
	uk_vma_reap_zombies(vas);
	return rc;
}

int uk_vma_map(struct uk_vas *vas, __vaddr_t *vaddr, __sz len,
	       unsigned long attr, unsigned long flags, const char *name,
	       const struct uk_vma_ops *ops, void *args)
{
	return uk_vma_map_owned(vas, vaddr, len, attr, flags, name, ops,
				args, __NULL);
}

void uk_vma_unmap_owner_locked_unlock(struct uk_vas *vas, const void *owner,
				      int owner_exiting)
{
	struct uk_vma_owner *oh;
	struct uk_vma *vma, *next;
	UK_LIST_HEAD(owned);

	UK_ASSERT(vas && owner);
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
	UK_ASSERT(vas->pt->sync.owner == ukplat_smp_idx() + 1);
	UK_ASSERT(vas->pt->sync.depth == 1);
#endif
	oh = (struct uk_vma_owner *)DECONST(void *, owner);

	vmem_quarantine_piggyback_locked(vas);
	/* Unlink owned VMAs in O(V_proc) directly via oh->vmas instead of
	 * scanning the entire VAS.
	 */
	uk_list_for_each_entry_safe(vma, next, &oh->vmas, owner_list) {
		UK_ASSERT(vma->owner == owner);
		if (vma->vas != vas)
			continue;
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__) && \
    defined(CONFIG_LIBUKPAGING)
		if (vmem_try_quarantine_vma_locked(vas, vma, owner_exiting))
			continue;
#endif
		(void)owner_exiting;
		vmem_vma_tree_unlink(vas, vma);
		uk_list_add_tail(&vma->vma_list, &owned);
	}

	if (uk_list_empty(&owned)) {
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__) && \
    defined(CONFIG_LIBUKPAGING)
		if (vas->quarantine_count > 0 &&
		    uk_paging_pt_will_full_flush(vas->pt)) {
			uk_paging_pt_flush(vas->pt);
			vmem_quarantine_piggyback_locked(vas);
		}
#endif
		vmem_unlock(vas);
		uk_vma_reap_zombies(vas);
		return;
	}

#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(CONFIG_LIBUKPAGING)
	vmem_vma_unmap_detached_unlock(vas, &owned, 1);
	vmem_vma_destroy_list(&owned);
	uk_vma_reap_zombies(vas);
#else
	uk_list_for_each_entry_safe(vma, next, &owned, vma_list)
		vmem_vma_unmap_and_free(vma);
	vmem_unlock(vas);
	uk_vma_reap_zombies(vas);
#endif
}

void uk_vma_unmap_owner(struct uk_vas *vas, const void *owner)
{
	UK_ASSERT(vas && owner);
	vmem_lock(vas);
	uk_vma_unmap_owner_locked_unlock(vas, owner, 0);
}

int uk_vma_op_set_attr(struct uk_vma *vma, unsigned long attr)
{
	unsigned long pgs = uk_vma_len(vma) / UK_PAGING_PAGE_SIZE;

	return uk_paging_page_set_attr(vma->vas->pt, vma->start, pgs, attr, 0);
}

static int vmem_vma_set_attr(struct uk_vma *vma, unsigned long attr)
{
	int rc;

	UK_ASSERT(vma);

	if (vma->attr == attr)
		return 0;

	/* Do not change attributes if there is no VMA handler for this */
	if (!vma->ops->set_attr)
		return 0;

#ifdef CONFIG_LIBUKPAGING
	{
		const void *prev = uk_paging_pt_scope_owner(
			vma->vas->pt, vmem_vma_sync_owner(vma));
#if defined(CONFIG_UKPLAT_SMP_SYNC) && defined(__x86_64__)
		int local_attr = ukplat_smp_count() > 1 &&
				 vma->vas->pt == uk_paging_pt_get_active() &&
				 !(vma->flags & (UK_VMA_FLAG_SHARED |
						 UK_VMA_FLAG_DEAD)) &&
				 vma->owner != __NULL &&
				 (vma->ops->set_attr == uk_vma_op_set_attr ||
				  (vma->ops->can_quarantine &&
				   !(attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))) &&
				 vmem_owner_is_sole(vma->owner);
		unsigned long changed = 0;

		if (local_attr)
			uk_paging_pt_begin_local_set_attr(vma->vas->pt);
		rc = VMA_SETATTR(vma, attr);
		if (local_attr) {
			changed = uk_paging_pt_end_local_set_attr(vma->vas->pt);
			if (changed > 0)
				vmem_owner_note_local_tlb(vma->owner);
		}
#else
		rc = VMA_SETATTR(vma, attr);
#endif
		(void)uk_paging_pt_scope_owner(vma->vas->pt, prev);
	}
#else
	rc = VMA_SETATTR(vma, attr);
#endif
	if (unlikely(rc))
		return rc;

	vma->attr = attr;
	return 0;
}

static int vmem_vma_set_attr_vmas(struct uk_vma *start, struct uk_vma *end,
				  unsigned long attr)
{
	struct uk_vma *vma = start;
	int rc = 0;

	UK_ASSERT(start);
	UK_ASSERT(end);

	for (;;) {
		rc = vmem_vma_set_attr(vma, attr);
		if (unlikely(rc) || vma == end)
			break;
		vma = uk_list_next_entry(vma, vma_list);
	}

	/* Do a second pass and try to merge VMAs */
	vma = vmem_vma_try_merge_with_next(end);
	UK_ASSERT(vma == end);

	vma = start;
	while (vma != end) {
		vma = vmem_vma_try_merge_with_prev(vma);
		vma = uk_list_next_entry(vma, vma_list);
	}

	vmem_vma_try_merge_with_prev(end);
	return rc;
}

static int vmem_do_set_attr(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			    unsigned long attr, unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_split_vmas(vas, vaddr, len, &attr,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	return vmem_vma_set_attr_vmas(vma_start, vma_end, attr);
}

int uk_vma_set_attr(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		    unsigned long attr, unsigned long flags)
{
	int rc;

	vmem_lock(vas);
	vmem_evict_zombies_locked(vas, vaddr, len);
	rc = vmem_do_set_attr(vas, vaddr, len, attr, flags);
	if (unlikely(rc == -ENOMEM) && vmem_reclaim_all_locked(vas) > 0)
		rc = vmem_do_set_attr(vas, vaddr, len, attr, flags);
	vmem_unlock(vas);
	uk_vma_reap_zombies(vas);
	return rc;
}

static int vmem_mapx_advise(struct uk_pagetable *pt,
			    __vaddr_t vaddr, __vaddr_t pt_vaddr,
			    unsigned int level, __pte_t *pte, void *user)
{
	__pte_t opte;
	int rc;

	/* With advise it can happen that we get calls for pages already
	 * present. Just ignore these.
	 */
	rc = uk_paging_pte_read(pt_vaddr, level,
				UK_PAGING_PT_Lx_IDX(vaddr, level), &opte);
	if (unlikely(rc))
		return rc;

	if (UK_PAGING_PT_Lx_PTE_PRESENT(opte, level) &&
	    UK_PAGING_PAGE_Lx_IS(opte, level))
		return UK_PAGING_PAGE_MAPX_ESKIP;

	return vmem_mapx_populate(pt, vaddr, pt_vaddr, level, pte, user);
}

int uk_vma_op_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
		     unsigned long advice)
{
	unsigned int lvl;
	unsigned long flgs;
	int rc;

	if (vma->ops == &uk_vma_anon_ops && vma->page_lvl < 0) {
		if (advice & UK_VMA_ADV_HUGEPAGE)
			vma->flags = (vma->flags & ~UK_VMA_FLAG_NOHUGEPAGE) |
				     UK_VMA_FLAG_HUGEPAGE;
		else if (advice & UK_VMA_ADV_NOHUGEPAGE)
			vma->flags = (vma->flags & ~UK_VMA_FLAG_HUGEPAGE) |
				     UK_VMA_FLAG_NOHUGEPAGE;
	}

	/* WILLNEED takes precedence over DONTNEED */
	if (advice & UK_VMA_ADV_WILLNEED) {
		if (vma->page_lvl >= 0) {
			flgs = UK_PAGING_PAGE_FLAG_SIZE(vma->page_lvl) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
			lvl  = vma->page_lvl;
		} else if (vma->ops == &uk_vma_stack_ops ||
			   (vma->ops == &uk_vma_anon_ops &&
			    !vmem_vma_allow_thp(vma))) {
			flgs = UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
			lvl  = UK_PAGING_PAGE_LEVEL;
		} else {
			flgs = 0;
			lvl  = UK_PAGING_PAGE_LEVEL;
		}

		rc = uk_paging_page_mapx(vma->vas->pt, vaddr, 0,
					 len >> UK_PAGING_PAGE_Lx_SHIFT(lvl),
					 vma->attr, flgs,
					 &(struct uk_paging_page_mapx){
						.map = vmem_mapx_advise,
						.ctx = vma,
					 });
		/* Not best effort here: a caller asking for the pages (a
		 * scatter-gather list for a device) needs them backed
		 */
		if (rc == VMEM_POPULATE_STOP)
			rc = -ENOMEM;
		if (unlikely(rc))
			return rc;
	} else if (advice & UK_VMA_ADV_DONTNEED) {
		/* Note: We are using the same semantic as Linux here, where
		 * DONTNEED means we will actually free the physical memory and
		 * not only swap it out.
		 */
		rc = uk_vma_op_unmap(vma, vaddr, len);
		if (unlikely(rc))
			return rc;
	}

	return 0;
}

static int vmem_vma_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
			   unsigned long advice)
{
	UK_ASSERT(vma);
	UK_ASSERT(vaddr <= __VADDR_MAX - len);
	UK_ASSERT(vaddr >= vma->start && vaddr + len <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(len, MAX(vma->page_lvl,
						     UK_PAGING_PAGE_LEVEL)));

#ifdef CONFIG_LIBUKPAGING
	{
		const void *prev = uk_paging_pt_scope_owner(
			vma->vas->pt, vmem_vma_sync_owner(vma));
		int rc = VMA_ADVISE(vma, vaddr, len, advice);

		(void)uk_paging_pt_scope_owner(vma->vas->pt, prev);
		return rc;
	}
#else
	return VMA_ADVISE(vma, vaddr, len, advice);
#endif
}

static int vmem_vma_need_adv_split(const struct uk_vma *vma,
				   unsigned long advice)
{
	unsigned long next_flags;

	if (vma->ops != &uk_vma_anon_ops || vma->page_lvl >= 0)
		return 0;
	if (advice & UK_VMA_ADV_HUGEPAGE)
		next_flags = (vma->flags & ~UK_VMA_FLAG_NOHUGEPAGE) |
			     UK_VMA_FLAG_HUGEPAGE;
	else if (advice & UK_VMA_ADV_NOHUGEPAGE)
		next_flags = (vma->flags & ~UK_VMA_FLAG_HUGEPAGE) |
			     UK_VMA_FLAG_NOHUGEPAGE;
	else
		return 0;
	return next_flags != vma->flags;
}

static int vmem_do_advise(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			  unsigned long advice, unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end, *vma;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	int split_flags = 0;
	__vaddr_t vend;
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_find_range(vas, &vaddr, &len,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	vend = vaddr + len;
	if (advice & (UK_VMA_ADV_HUGEPAGE | UK_VMA_ADV_NOHUGEPAGE)) {
		if (vaddr > vma_start->start &&
		    vmem_vma_need_adv_split(vma_start, advice)) {
			rc = vmem_vma_split(vma_start, vaddr, &vma);
			if (unlikely(rc))
				return rc;
			if (vma_start == vma_end)
				vma_end = vma;
			vma_start = vma;
			split_flags = 1;
		}
		if (vend < vma_end->end &&
		    vmem_vma_need_adv_split(vma_end, advice)) {
			rc = vmem_vma_split(vma_end, vend, &vma);
			if (unlikely(rc)) {
				if (split_flags)
					vmem_vma_try_merge(vma_start);
				return rc;
			}
			split_flags = 1;
		}
	}

	vma = vma_start;
	while (vma != vma_end) {
		rc = vmem_vma_advise(vma, vaddr, vma->end - vaddr, advice);
		if (unlikely(rc))
			return rc;

		vma   = uk_list_next_entry(vma, vma_list);
		vaddr = vma->start;
	}

	rc = vmem_vma_advise(vma, vaddr, vend - vaddr, advice);
	if (unlikely(rc))
		return rc;

	if (advice & (UK_VMA_ADV_HUGEPAGE | UK_VMA_ADV_NOHUGEPAGE)) {
		vma = vmem_vma_try_merge_with_next(vma_end);
		UK_ASSERT(vma == vma_end);
		vma = vma_start;
		while (vma != vma_end) {
			vma = vmem_vma_try_merge_with_prev(vma);
			vma = uk_list_next_entry(vma, vma_list);
		}
		vmem_vma_try_merge_with_prev(vma_end);
	}
	return 0;
}

int uk_vma_advise(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		  unsigned long advice, unsigned long flags)
{
	int rc;

	vmem_lock(vas);
	vmem_evict_zombies_locked(vas, vaddr, len);
	rc = vmem_do_advise(vas, vaddr, len, advice, flags);
	if (unlikely(rc == -ENOMEM)) {
		unsigned long (*reclaim)(struct uk_vas *) =
			__atomic_load_n(&vmem_reclaim_locked, __ATOMIC_ACQUIRE);
		unsigned long freed = vmem_quarantine_drain_all_locked(vas);

		if (reclaim)
			freed += reclaim(vas);
#ifdef CONFIG_UKPLAT_SMP_SYNC
		if (freed == 0 && vas->pt)
			freed += uk_paging_pt_reclaim_empty(vas->pt, 64);
#endif
		if (freed > 0) {
			uk_paging_pt_flush(vas->pt);
			rc = vmem_do_advise(vas, vaddr, len, advice, flags);
		}
	}
	vmem_unlock(vas);
	return rc;
}

#ifdef CONFIG_LIBUKPAGING
static inline int vmem_largest_level(__vaddr_t vaddr, __sz len,
				   unsigned int max_lvl)
{
	unsigned int lvl = max_lvl;

	while (lvl > UK_PAGING_PAGE_LEVEL) {
		if (UK_PAGING_PAGE_Lx_HAS(lvl) &&
		    UK_PAGING_PAGE_Lx_ALIGNED(vaddr, lvl) &&
		    UK_PAGING_PAGE_Lx_SIZE(lvl) <= len)
			return lvl;

		lvl--;
	}

	return lvl;
}

static inline int vmem_access_allowed(unsigned long attr,
				      unsigned int faulttype)
{
	switch (faulttype & UK_VMA_FAULT_ACCESSTYPE) {
	case UK_VMA_FAULT_READ:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_READ);
	case UK_VMA_FAULT_WRITE:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE);
	case UK_VMA_FAULT_EXEC:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_EXEC);
	}

	return 0;
}

struct mapx_pagefault_ctx {
	/** Faulting virtual address */
	__vaddr_t vaddr;
	/** Type of the fault */
	unsigned int type;
	/** Trap frame */
	struct uk_lcpu_regs *regs;
	/** VMA in which the fault happens */
	struct uk_vma *vma;
};

static int vmem_mapx_pagefault(struct uk_pagetable *pt __unused,
			       __vaddr_t vaddr, __vaddr_t pt_vaddr,
			       unsigned int level, __pte_t *pte, void *user)
{
	struct mapx_pagefault_ctx *ctx = (struct mapx_pagefault_ctx *)user;
	__pte_t opte;
	int rc;

	UK_ASSERT(ctx->vma->ops);
	UK_ASSERT(ctx->vma->ops->fault);

	rc = uk_paging_pte_read(pt_vaddr, level,
				UK_PAGING_PT_Lx_IDX(vaddr, level), &opte);
	if (unlikely(rc))
		return rc;
	if (UK_PAGING_PT_Lx_PTE_PRESENT(opte, level) &&
	    UK_PAGING_PAGE_Lx_IS(opte, level))
		return UK_PAGING_PAGE_MAPX_ESKIP;

	struct uk_vm_fault fault = {
		.vaddr = ctx->vaddr,
		.vbase = vaddr,
		.len   = UK_PAGING_PAGE_Lx_SIZE(level),
		.paddr = UK_PAGING_PT_Lx_PTE_PADDR(*pte, level),
		.type  = ctx->type | UK_VMA_FAULT_NONPRESENT,
		.pte   = *pte,
		.level = level,
		.regs  = ctx->regs,
		.reserve_pages = vmem_vma_reserve_pages(ctx->vma, ctx->regs),
	};

	/* A smaller page may fit; with none, the fault fails with -ENOMEM */
	if (vmem_vma_reserved(ctx->vma, &fault))
		return UK_PAGING_PAGE_MAPX_ETOOBIG;

	rc = ctx->vma->ops->fault(ctx->vma, &fault);
	if (unlikely(rc)) {
		if (rc == -ENOMEM)
			return UK_PAGING_PAGE_MAPX_ETOOBIG;

		return rc;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(fault.paddr, fault.level));

	*pte = UK_PAGING_PT_Lx_PTE_SET_PADDR(fault.pte, fault.level,
					     fault.paddr);

	return 0;
}

#ifdef UK_PAGING_PAGE_LARGE_LEVEL
/* Zero @bytes using general-purpose registers only (-mgeneral-regs-only ISR
 * unit), polling ukplat_smp_poll() every 64 KiB so peer TLB shootdowns never
 * wait while host Stage-2 faults in 2 MiB of fresh scratch memory.
 */
static void vmem_zero_large_unlocked(__vaddr_t kva, __sz bytes)
{
	const __sz chunk = 16UL * UK_PAGING_PAGE_SIZE;
	__sz off = 0;

	while (off < bytes) {
		__sz cur = MIN(chunk, bytes - off);
#if defined(__x86_64__)
		void *dst = (void *)(kva + off);
		unsigned long qwords = cur >> 3;

		__asm__ __volatile__("xorl %%eax, %%eax\n\t"
				     "rep stosq"
				     : "+D"(dst), "+c"(qwords)
				     :
				     : "rax", "memory", "cc");
#else
		__u64 *dst = (__u64 *)(kva + off);
		__sz i, qwords = cur >> 3;

		for (i = 0; i < qwords; i++)
			dst[i] = 0;
#endif
		ukplat_smp_poll();
		off += cur;
	}
}

static int vmem_try_anon_thp_fault(struct uk_vas *vas, struct uk_pagetable *pt,
				   __vaddr_t vaddr, unsigned int type,
				   struct uk_lcpu_regs *regs,
				   struct mapx_pagefault_ctx *ctx)
{
	const unsigned long thp_pages =
		UK_PAGING_PAGE_LARGE_SIZE >> UK_PAGING_PAGE_SHIFT;
	__vaddr_t vbase_2m = UK_PAGING_PAGE_LARGE_ALIGN_DOWN(vaddr);
	__vaddr_t child_v = UK_PAGING_VADDR_INV;
	unsigned long reserve_pages;
	unsigned int wlvl;
	__paddr_t paddr = UK_PAGING_PADDR_ANY;
	__pte_t wpte;
	int need_zero, can_unlock = 1;
	int rc;

	if (vbase_2m < ctx->vma->start ||
	    ctx->vma->end - vbase_2m < UK_PAGING_PAGE_LARGE_SIZE)
		return -EEXIST;

	wlvl = UK_PAGING_PAGE_LEVEL;
	if (uk_paging_pt_walk(pt, vbase_2m, &wlvl, &child_v, &wpte) == 0) {
		if (wlvl > UK_PAGING_PAGE_LEVEL) {
			if (UK_PAGING_PT_Lx_PTE_PRESENT(wpte, wlvl))
				return 0;
		} else {
			unsigned int ci;

			for (ci = 0;
			     ci < UK_PAGING_PT_Lx_PTES(UK_PAGING_PAGE_LEVEL);
			     ci++) {
				__pte_t cpte;

				if (uk_paging_pte_read(child_v,
						       UK_PAGING_PAGE_LEVEL,
						       ci, &cpte) ||
				    cpte != UK_PAGING_PT_Lx_PTE_INVALID(
						    UK_PAGING_PAGE_LEVEL))
					return -EEXIST;
			}
		}
	}

	reserve_pages = vmem_vma_reserve_pages(ctx->vma, regs);
#if CONFIG_LIBUKVMEM_RESERVE_PAGES
	if (reserve_pages &&
	    __atomic_load_n(&pt->fa->free_memory, __ATOMIC_RELAXED) <
	    UK_PAGING_PAGE_LARGE_SIZE +
	    (reserve_pages << UK_PAGING_PAGE_SHIFT))
		return -ENOMEM;
#endif
	need_zero = !(ctx->vma->flags & UK_VMA_FLAG_UNINITIALIZED);

#ifdef CONFIG_UKPLAT_SMP_SYNC
	can_unlock = (pt->sync.depth == 1);
#endif
	if (!can_unlock)
		return -EEXIST;

	vmem_unlock(vas);
	rc = uk_falloc_reserve(pt->fa, &paddr, thp_pages, FALLOC_FLAG_ALIGNED,
			       reserve_pages);
	if (rc == 0 && need_zero) {
		__vaddr_t kva = uk_paging_page_kmap(pt, paddr, thp_pages, 0);

		if (unlikely(kva == UK_PAGING_VADDR_INV)) {
			pt->fa->ffree(pt->fa, paddr, thp_pages);
			rc = -ENOMEM;
		} else {
			vmem_zero_large_unlocked(kva,
						 UK_PAGING_PAGE_LARGE_SIZE);
			uk_paging_page_kunmap(pt, kva, thp_pages, 0);
		}
	}
	vmem_lock(vas);

	ctx->vma = vmem_vma_find(vas, vaddr, 0);
	if (unlikely(!ctx->vma || (ctx->vma->flags & UK_VMA_FLAG_DEAD) ||
		     !vmem_access_allowed(ctx->vma->attr, type) ||
		     !ctx->vma->ops->fault)) {
		if (rc == 0) {
			vmem_unlock(vas);
			pt->fa->ffree(pt->fa, paddr, thp_pages);
			vmem_lock(vas);
		}
		return -EFAULT;
	}

	wlvl = UK_PAGING_PAGE_LEVEL;
	if (uk_paging_pt_walk(pt, UK_PAGING_PAGE_ALIGN_DOWN(vaddr),
			      &wlvl, __NULL, &wpte) == 0 &&
	    UK_PAGING_PT_Lx_PTE_PRESENT(wpte, wlvl)) {
		if (rc == 0) {
			vmem_unlock(vas);
			pt->fa->ffree(pt->fa, paddr, thp_pages);
			vmem_lock(vas);
		}
		return 0;
	}

	if (rc != 0)
		return rc;

	if (!vmem_vma_allow_thp(ctx->vma) ||
	    (!need_zero && !(ctx->vma->flags & UK_VMA_FLAG_UNINITIALIZED)) ||
	    vbase_2m < ctx->vma->start ||
	    ctx->vma->end - vbase_2m < UK_PAGING_PAGE_LARGE_SIZE) {
		rc = -EEXIST;
	} else {
		const void *prev = uk_paging_pt_scope_owner(
			pt, vmem_vma_sync_owner(ctx->vma));

		rc = uk_paging_page_map(
			pt, vbase_2m, paddr, 1, ctx->vma->attr,
			UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LARGE_LEVEL) |
			UK_PAGING_PAGE_FLAG_FORCE_SIZE);
		(void)uk_paging_pt_scope_owner(pt, prev);
	}
	if (unlikely(rc != 0)) {
		vmem_unlock(vas);
		pt->fa->ffree(pt->fa, paddr, thp_pages);
		vmem_lock(vas);
		ctx->vma = vmem_vma_find(vas, vaddr, 0);
		if (unlikely(!ctx->vma ||
			     (ctx->vma->flags & UK_VMA_FLAG_DEAD) ||
			     !vmem_access_allowed(ctx->vma->attr, type) ||
			     !ctx->vma->ops->fault))
			return -EFAULT;
	}
	return rc;
}
#endif /* UK_PAGING_PAGE_LARGE_LEVEL */

static int vmem_do_pagefault(struct uk_vas *vas, __vaddr_t vaddr,
			     unsigned int type, struct uk_lcpu_regs *regs)
{
	const unsigned int demand_lvl =
		UK_PAGING_PAGE_SHIFT_Lx(CONFIG_LIBUKVMEM_DEMAND_PAGE_IN_SIZE);
	struct uk_pagetable *pt;
	struct mapx_pagefault_ctx ctx = {
		.vaddr = vaddr,
		.type  = type,
		.regs  = regs,
	};
	struct uk_paging_page_mapx mapx = {
		.map = vmem_mapx_pagefault,
		.ctx = &ctx,
	};
	__vaddr_t vbase;
	unsigned int lvl = UK_PAGING_PAGE_LEVEL;
	unsigned long flags;
	int rc;

	/* If the page fault was caused by an access to a region not covered by
	 * a virtual memory area, fail early.
	 */
	ctx.vma = vmem_vma_find(vas, vaddr, 0);
	if (unlikely(!ctx.vma || (ctx.vma->flags & UK_VMA_FLAG_DEAD)))
		return -EFAULT;

	UK_ASSERT(vaddr >= ctx.vma->start && vaddr < ctx.vma->end);

	/* Fail if the access is not compatible with the VMA's settings */
	if (unlikely(!vmem_access_allowed(ctx.vma->attr, type)))
		return -EFAULT;

	/* Fail early if the VMA does not have a fault handler */
	if (unlikely(!ctx.vma->ops->fault))
		return -EFAULT;

	UK_ASSERT(ctx.vma->vas);
	UK_ASSERT(ctx.vma->vas->pt);
	pt = ctx.vma->vas->pt;

#ifdef CONFIG_UKPLAT_SMP_SYNC
	/* Another CPU may have mapped the page, or changed its rights,
	 * since this one walked.  The VMA allows the access and, with the
	 * lock held, its pages carry its rights: the fault is spurious.
	 * Mapping again would replace a frame that may already hold data.
	 */
	{
		__pte_t pte;

		lvl = UK_PAGING_PAGE_LEVEL;
		rc = uk_paging_pt_walk(pt, UK_PAGING_PAGE_ALIGN_DOWN(vaddr),
				       &lvl, __NULL, &pte);
		if (rc == 0 && UK_PAGING_PT_Lx_PTE_PRESENT(pte, lvl))
			return 0;
		type |= UK_VMA_FAULT_NONPRESENT;
		ctx.type = type;
		lvl = UK_PAGING_PAGE_LEVEL;
	}
#endif /* CONFIG_UKPLAT_SMP_SYNC */

	int thp_declined = 0;

#ifdef UK_PAGING_PAGE_LARGE_LEVEL
	if ((type & UK_VMA_FAULT_NONPRESENT) &&
	    UK_PAGING_PAGE_Lx_HAS(UK_PAGING_PAGE_LARGE_LEVEL) &&
	    vmem_vma_allow_thp(ctx.vma)) {
		rc = vmem_try_anon_thp_fault(vas, pt, vaddr, type, regs, &ctx);
		if (rc != -ENOMEM && rc != -EEXIST)
			return rc;
		thp_declined = 1;
#ifdef CONFIG_UKPLAT_SMP_SYNC
		{
			__pte_t pte;

			lvl = UK_PAGING_PAGE_LEVEL;
			if (uk_paging_pt_walk(pt,
					      UK_PAGING_PAGE_ALIGN_DOWN(vaddr),
					      &lvl, __NULL, &pte) == 0 &&
			    UK_PAGING_PT_Lx_PTE_PRESENT(pte, lvl))
				return 0;
			lvl = UK_PAGING_PAGE_LEVEL;
		}
#endif
	}
#endif /* UK_PAGING_PAGE_LARGE_LEVEL */

	/* Find the page level at which we want to page-in. If the VMA does not
	 * enforce a specific page size and the configuration allows to page-in
	 * large pages, we first check up to which level we find page tables.
	 * We cannot create pages larger than that. Afterwards, we adjust
	 * according to alignment and VMA boundaries.
	 */
	if (thp_declined && ctx.vma->page_lvl < 0) {
		lvl   = UK_PAGING_PAGE_LEVEL;
		flags = UK_PAGING_PAGE_FLAG_FORCE_SIZE;
	} else if (ctx.vma->page_lvl < 0 && demand_lvl > UK_PAGING_PAGE_LEVEL &&
		   ctx.vma->ops != &uk_vma_stack_ops &&
		   (ctx.vma->ops != &uk_vma_anon_ops ||
		    vmem_vma_allow_thp(ctx.vma))) {
		rc = uk_paging_pt_walk(pt, vaddr, &lvl, __NULL, __NULL);
		if (unlikely(rc))
			return rc;

		vbase = MAX(UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, lvl),
			    ctx.vma->start);

		lvl = vmem_largest_level(vbase, ctx.vma->end - vbase,
					 MIN(lvl, demand_lvl));

		flags = UK_PAGING_PAGE_FLAG_FORCE_SIZE;
	} else {
		lvl   = MAX(ctx.vma->page_lvl, UK_PAGING_PAGE_LEVEL);
		flags = 0;
	}

	vbase = UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, lvl);

	UK_ASSERT(vbase >= ctx.vma->start &&
		  vbase < ctx.vma->end);
	UK_ASSERT(vbase <= __VADDR_MAX - UK_PAGING_PAGE_Lx_SIZE(lvl));
	UK_ASSERT(vbase + UK_PAGING_PAGE_Lx_SIZE(lvl) >= ctx.vma->start &&
		  vbase + UK_PAGING_PAGE_Lx_SIZE(lvl) <= ctx.vma->end);

	return uk_paging_page_mapx(pt, vbase, 0, 1, ctx.vma->attr,
				UK_PAGING_PAGE_FLAG_SIZE(lvl) | flags, &mapx);
}

/* Entered with interrupts off; the lock keeps them off */
int vmem_pagefault(__vaddr_t vaddr, unsigned int type,
		   struct uk_lcpu_regs *regs)
{
	struct uk_vas *vas;
	int rc;

	/* Check if a virtual address space is set */
	vas = uk_vas_get_active();
	if (unlikely(!vas || uk_vas_paging_disabled(vas)))
		return -EFAULT;

	vmem_lock(vas);
	rc = vmem_do_pagefault(vas, vaddr, type, regs);
	if (unlikely(rc == -ENOMEM)) {
		unsigned long (*reclaim)(struct uk_vas *) =
			__atomic_load_n(&vmem_reclaim_locked, __ATOMIC_ACQUIRE);
		unsigned long freed = vmem_quarantine_drain_all_locked(vas);

		if (reclaim)
			freed += reclaim(vas);
#ifdef CONFIG_UKPLAT_SMP_SYNC
		if (freed == 0 && vas->pt)
			freed += uk_paging_pt_reclaim_empty(vas->pt, 64);
#endif
		if (freed > 0) {
			uk_paging_pt_flush(vas->pt);
			rc = vmem_do_pagefault(vas, vaddr, type, regs);
		}
	}
	vmem_unlock(vas);
	return rc;
}
#endif /* CONFIG_LIBUKPAGING */
