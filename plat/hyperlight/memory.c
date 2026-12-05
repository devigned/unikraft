/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Hyperlight memory initialisation.
 *
 * _ukplat_mem_mappings_init() is a no-op: the host sets up all
 * page-table mappings before guest entry.
 *
 * In legacy mode ukplat_mem_init() allocates scratch for the frame
 * allocator and adopts the host's existing page tables. Scratch memory
 * is EPT-writable, so page table frames allocated from it can be
 * modified by both the CPU page-table walker and guest code — unlike the
 * snapshot memory, which sits in the read-only snapshot EPT slot.
 * PTBOOT adopts the validated root in place and keeps its pool ledger,
 * buddy metadata and ordinary frames in the separate durable data arena.
 */

#include <uk/config.h>
#include <uk/arch/limits.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/fallocbuddy.h>
#include <uk/paging.h>
#include <uk/paging/arch.h>
#include <uk/plat/memory.h>
#include <uk/plat/common/bootinfo.h>
#include <uk/print.h>

#include <hyperlight/hcall.h>
#include <hyperlight/mem.h>
#if defined(CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST) || defined(CONFIG_HYPERLIGHT_PTBOOT)
#include <hyperlight/private_pin.h>
#endif
#ifdef CONFIG_HYPERLIGHT_PTBOOT
#include <hyperlight/ptpool.h>
#endif
#ifdef CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST
#if CONFIG_LIBUKBOOT_HEAP_BASE < HL_PIN_END || CONFIG_LIBUKVMEM_DEFAULT_BASE < HL_PIN_END
#error "Private allocator fixture requires heap and VMA bases above its direct map"
#endif
#endif

/* LIBUKBOOT_INITALLOC follows the boot allocator choice, which a platform
 * cannot select for: without an allocator there is no LIBUKBOOT_HEAP_BASE,
 * and this kernel registers no free region the boot code could take one
 * from.
 */
#if !CONFIG_LIBUKBOOT_INITALLOC
#error "plat/hyperlight needs a boot allocator (LIBUKBOOT_INITALLOC)"
#endif

/* The host's identity-mapped pages (image, PEB, initrd: GVA == GPA, at most
 * HL_MAX_GPA) have no VMAs.  The private-copy mmap() takes addresses from
 * the VMEM base up, so with it no base may reach down into them, nor up
 * into the scratch alias in the upper canonical half: the window is
 * (HL_MAX_GPA, 1 << 47).
 */
#if CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL && CONFIG_LIBUKVMEM
#if CONFIG_LIBUKVMEM_DEFAULT_BASE <= HL_MAX_GPA || \
	CONFIG_LIBUKVMEM_DEFAULT_BASE >= 0x0000800000000000
#error "LIBUKVMEM_DEFAULT_BASE outside Hyperlight's window"
#endif
#if defined(CONFIG_LIBUKVMEM_ANON_BASE) && \
	(CONFIG_LIBUKVMEM_ANON_BASE <= HL_MAX_GPA || \
	 CONFIG_LIBUKVMEM_ANON_BASE >= 0x0000800000000000)
#error "LIBUKVMEM_ANON_BASE outside Hyperlight's window"
#endif
#endif /* CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL && CONFIG_LIBUKVMEM */

/*
 * Called by plat/common/memory.c during ukplat_memallocator_set().
 * Hyperlight sets up page tables on the host side before guest entry,
 * so there are no guest-side mappings to initialise.
 */
int _ukplat_mem_mappings_init(void)
{
	return 0;
}

static struct uk_pagetable hyperlight_pt;

/* The root page table's physical address (x86: CR3; arm64: TTBR0_EL1). */
static inline __paddr_t read_pt_root(void)
{
	__paddr_t val;

#if defined(__x86_64__)
	__asm__ volatile("mov %%cr3, %0" : "=r"(val));
	return val & ~0xFFFULL;
#elif defined(__aarch64__)
	__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(val));
	return val & PTE_ADDR_MASK; /* drop ASID and CnP */
#endif
}

#if defined(CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST) || defined(CONFIG_HYPERLIGHT_PTBOOT)
static __paddr_t pinned_root;

int hl_pin_owns(const struct uk_pagetable *pt)
{
	return pinned_root && pt == &hyperlight_pt &&
	       pt->pt_pbase == pinned_root &&
	       pt->pt_vbase == pgarch_directmap_paddr_to_vaddr(pinned_root);
}

#ifdef CONFIG_HYPERLIGHT_PTBOOT
static __paddr_t buddy_start, first_frame;
uint32_t hl_ptboot_ready;

/* Grow zone metadata up and carve a contiguous suffix of naturally aligned
 * power-of-two zones down. Each zone has natural alignment, including
 * when the data arena does not. Dry-run before the first allocator write.
 */
static __paddr_t pin_layout(__paddr_t base, __paddr_t end, struct uk_falloc *fa)
{
	__sz hdr = ALIGN_UP(uk_fallocbuddy_size(), 8);
	__paddr_t meta, top = end;

	if (!base || base >= end || end > (1ULL << 47) ||
	    !UK_PAL_PAGE_ALIGNED(base | end) || hdr >= end - base)
		return 0;
	meta = base + hdr;
	while (top - meta >= UK_PAL_PAGE_SIZE) {
		__sz zone = top & -top;
		__sz md;

		/* The buddy uses unsigned int bitmap indices. */
		while (zone > (1ULL << (31 + UK_PAL_PAGE_SHIFT)) ||
		       zone > top - meta)
			zone >>= 1;
		for (; zone >= UK_PAL_PAGE_SIZE; zone >>= 1) {
			md = ALIGN_UP(uk_fallocbuddy_metadata_size(
					zone >> UK_PAL_PAGE_SHIFT), 8);
			if (md <= top - meta - zone)
				break;
		}
		if (zone < UK_PAL_PAGE_SIZE)
			break;
		top -= zone;
		if (fa && fa->addmem(fa, (void *)meta, top,
				     zone >> UK_PAL_PAGE_SHIFT, top))
			return 0;
		meta += md;
	}
	return top == end ? 0 : top;
}

static int pin_no_addmem(struct uk_falloc *fa __unused, void *meta __unused,
			 __paddr_t pa __unused, unsigned long pages __unused,
			 __vaddr_t dm __unused)
{
	return -EPERM;
}

int hl_pin_buddy_init(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	int rc;

	if (!hl_pin_owns(pt) || pt->fa || !first_frame || start != buddy_start ||
	    len != HL_PIN_END - start)
		return -EPERM;
	pt->fa = (struct uk_falloc *)start;
	rc = uk_fallocbuddy_init(pt->fa);
	if (rc)
		return rc;
	if (pin_layout(start, HL_PIN_END, pt->fa) != first_frame)
		return -EINVAL;
	pt->fa->addmem = pin_no_addmem;
	return 0;
}

__paddr_t hl_pin_buddy_start(void)
{
	return buddy_start;
}

int hl_pin_leaf_allowed(__paddr_t pa, __sz len)
{
	return first_frame && len && !((pa | len) & (HL_PAGE_SIZE - 1)) &&
	       pa >= first_frame && pa < HL_PIN_END && len <= HL_PIN_END - pa;
}

__vaddr_t hl_pin_next_va(__vaddr_t va, __sz len)
{
	const struct hl_ptboot *d = &hl_ptboot_locator;

	/* No dynamic mappings of the platform prefix or in the upper half
	 * (including scratch, its stacks, guards and transport).
	 */
	va = MAX(va, (__vaddr_t)d + HL_PAGE_SIZE);
	for (;;) {
		if (!pinned_root || va >= (1ULL << 47) ||
		    len > (1ULL << 47) - va)
			return UK_PAGING_VADDR_INV;
		if (va < HL_PIN_END && va + len > d->data)
			va = HL_PIN_END;
		else if (va < d->pool + d->pool_bytes && va + len > d->bootstrap)
			va = d->pool + d->pool_bytes;
		else
			return va;
	}
}

int hl_pin_refuses(__vaddr_t va, __sz len)
{
	return len && (va == UK_PAGING_VADDR_INV ||
		       hl_pin_next_va(va, len) != va);
}

#ifdef CONFIG_HYPERLIGHT_NATIVE_RSV
#include <uk/plat/hl_native_rsv.h>
#endif
static int hl_pin_boot(void)
{
	const struct hl_ptboot *d = &hl_ptboot_locator;
	struct ukplat_memregion_desc *mrd;
	size_t bytes;
	int rc;

	if (d->root != read_pt_root())
		hl_ptboot_refuse(HL_PTBOOT_MODE);
	if (pinned_root)
		return -EPERM;
	ukplat_memregion_foreach(&mrd, UKPLAT_MEMRT_INITRD, 0, 0)
		return -ENOTSUP;
	rc = hl_ptpool_ledger_size(d, &bytes);
	if (rc)
		return rc;
	if (!bytes || bytes > d->data_bytes)
		return -ENOMEM;
	buddy_start = ALIGN_UP(d->data + bytes, HL_PAGE_SIZE);
#ifdef CONFIG_HYPERLIGHT_NATIVE_RSV
	if (d->bootstrap_bytes != 128 * HL_PAGE_SIZE ||
	    d->pool_bytes != 64 * HL_PAGE_SIZE ||
	    d->data_bytes != hl_rsv_envelope.end ||
	    buddy_start - d->data != hl_rsv_envelope.records)
		return -EINVAL;
	for (unsigned int i = 0; i < 5; i++) {
		const struct hl_arena *a = &hl_rsv_envelope.arena[i];
		const uint64_t lo = a->vpn * HL_PAGE_SIZE;
		const uint64_t hi = lo + a->pages * HL_PAGE_SIZE;

		if (lo < d->self + HL_PAGE_SIZE ||
		    (lo < HL_PIN_END && hi > d->data) ||
		    (lo < d->pool + d->pool_bytes && hi > d->bootstrap))
			return -EINVAL;
	}
	buddy_start = d->data + hl_rsv_envelope.buddy;
#endif
	first_frame = pin_layout(buddy_start, HL_PIN_END, __NULL);
	if (!first_frame)
		return -ENOMEM;
#ifdef CONFIG_HYPERLIGHT_NATIVE_RSV
	rc = hl_rsv_init(d->data, d->data_bytes, ALIGN_UP(bytes, HL_PAGE_SIZE),
			 buddy_start, first_frame);
	if (rc)
		return rc;
#endif
	rc = hl_ptpool_init(d, (void *)d->data, bytes);
	if (rc)
		return rc;
	hyperlight_pt.pt_pbase = d->root;
	hyperlight_pt.pt_vbase = d->root;
	pinned_root = d->root;
	rc = uk_paging_pt_init(&hyperlight_pt, buddy_start,
			       HL_PIN_END - buddy_start);
	if (rc)
		return rc;
	if ((__uptr)hyperlight_pt.fa != buddy_start ||
	    hyperlight_pt.fa->total_memory != HL_PIN_END - first_frame ||
	    hyperlight_pt.fa->free_memory != hyperlight_pt.fa->total_memory)
		return -EINVAL;
	rc = uk_paging_pt_set_active(&hyperlight_pt);
	if (!rc)
		__atomic_store_n(&hl_ptboot_ready, 1, __ATOMIC_RELEASE);
	return rc;
}
#else
/* Walk only the host's bootstrap tables, before any allocator write.
 * The host independently admits the slot; PTEs alone prove no ownership.
 */
static int hl_pin_boot(void)
{
	struct ukplat_memregion_desc *mrd;
	__u64 base, size, va, root = read_pt_root();
	__u64 scratch = hl_scratch_base_gpa();
	int rc;

	if (pinned_root || !root || scratch < HL_PIN_END ||
	    *(volatile __u64 *)HL_SCRATCH_META_GVA(HL_SCRATCH_NUM_VCPUS_OFF) != 2)
		return -EINVAL;
	rc = hl_hcall_ulong("GetRuntimeRamBase", NULL, 0, &base);
	if (rc)
		return rc;
	rc = hl_hcall_ulong("GetRuntimeRamSize", NULL, 0, &size);
	if (rc)
		return rc;
	if (base != HL_PIN_START || size != HL_PIN_END - HL_PIN_START)
		return -EINVAL;
	ukplat_memregion_foreach(&mrd, UKPLAT_MEMRT_ANY, 0, 0) {
		if (mrd->type == UKPLAT_MEMRT_INITRD)
			return -ENOTSUP;
		if (mrd->pg_count > __SZ_MAX / HL_PAGE_SIZE ||
		    hl_pin_refuses(mrd->pbase, mrd->pg_count * HL_PAGE_SIZE) ||
		    hl_pin_refuses(mrd->vbase, mrd->pg_count * HL_PAGE_SIZE))
			return -EINVAL;
	}

	for (va = base; va < HL_PIN_END; va += HL_PAGE_SIZE) {
		__u64 table = root;
		int shift;

		for (shift = 39; shift >= 12; shift -= 9) {
			const volatile __u64 *entries;
			__u64 e;

			if (table < scratch || table > HL_MAX_GPA + 1 - HL_PAGE_SIZE)
				return -EINVAL;
			entries = (void *)pgarch_directmap_paddr_to_vaddr(table);
			e = entries[(va >> shift) & 511];
			if ((e & (PTE_PRESENT | PTE_RW)) != (PTE_PRESENT | PTE_RW))
				return -EINVAL;
			if (shift != 12 && (e & (1ULL << 7)))
				return -ENOTSUP;
			table = e & PTE_ADDR_MASK;
			if (shift == 12 && (table != va || !(e & PTE_NX) ||
					    (e & PTE_AVL_COW)))
				return -EINVAL;
		}
	}

	/* No dummy root or switch: the bootstrap BSP already runs on root.
	 * No AP or VAS exists yet. Publish before pgarch touches metadata.
	 */
	hyperlight_pt.pt_pbase = root;
	hyperlight_pt.pt_vbase = pgarch_directmap_paddr_to_vaddr(root);
	pinned_root = root;
	rc = uk_paging_pt_init(&hyperlight_pt, base, size);
	if (!rc && ((__uptr)hyperlight_pt.fa != base ||
		    !hyperlight_pt.fa->total_memory ||
		    hyperlight_pt.fa->total_memory >= size ||
		    hyperlight_pt.fa->free_memory != hyperlight_pt.fa->total_memory))
		return -EINVAL;
	if (!rc)
		rc = uk_paging_pt_set_active(&hyperlight_pt);
	return rc;
}
#endif
#endif

/*
 * Determine how much scratch memory to give the paging frame allocator.
 *
 * 1. Ask the host via GetPagingBudget (explicit control).
 * 2. If the host doesn't register it, compute dynamically:
 *    use 75% of remaining scratch, leaving 25% for CoW faults.
 */
#if !defined(CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST) && !defined(CONFIG_HYPERLIGHT_PTBOOT)
static __sz hl_paging_fa_size(void)
{
	__u64 budget;
	__u64 bump_pos, max_avail, available;

	/* Try host function first */
	budget = hl_call_get_paging_budget();
	if (budget > 0)
		return (__sz)(budget & ~((__u64)__PAGE_SIZE - 1));

	/* Dynamic fallback: read bump pointer, compute remaining */
	bump_pos = *(volatile __u64 *)HL_SCRATCH_ALLOC_GVA;
	max_avail = hl_scratch_alloc_limit_gpa();
	if (bump_pos >= max_avail)
		return 0;

	available = max_avail - bump_pos;
	return (__sz)((available * 3 / 4) & ~((__u64)__PAGE_SIZE - 1));
}
#endif

/*
 * Overrides the weak ukplat_mem_init() from plat/common/memory.c.
 *
 * Hyperlight's memory has two EPT-backed regions, and the initrd a third:
 *  - Snapshot (low GPAs): code and data, PEB, init data — EPT read-only
 *  - Scratch  (high GPAs): I/O + CoW pages — EPT writable
 *  - Initrd   (map_file_cow, mapped by the guest below) — EPT read-only
 *
 * Standard Unikraft feeds the FREE regions to the frame allocator; this
 * kernel registers none, as it takes no memory from a host heap region
 * (it reads nothing from the PEB).  Instead, we allocate a block of
 * scratch memory via the bump allocator (hl_scratch_alloc_pages) and
 * feed THAT to the frame allocator.  Since scratch is EPT-writable, page
 * table frames and mapped-page frames are all writable — no CoW aliasing
 * issues.  boot.c maps the kernel heap at LIBUKBOOT_HEAP_BASE, backed
 * entirely by frames from that allocator.
 */
int ukplat_mem_init(void)
{
#ifdef CONFIG_HYPERLIGHT_PTBOOT
	if (hl_pin_boot())
		hl_ptboot_refuse(HL_PTBOOT_DESCRIPTOR);
	return 0;
#elif defined(CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST)
	int rc = hl_pin_boot();

	if (rc)
		uk_pr_err("Private allocator admission failed: %d\n", rc);
	return rc;
#else
	struct ukplat_memregion_desc *mrd;
	__paddr_t scratch_block;
	__paddr_t root;
	__sz fa_size;
	__u64 fa_pages;
	int rc;

	/*
	 * Determine how much scratch to give the frame allocator.
	 * The host can control this via GetPagingBudget; otherwise
	 * we use 75% of remaining scratch.
	 */
	fa_size = hl_paging_fa_size();
	if (unlikely(fa_size < 16 * __PAGE_SIZE)) {
		uk_pr_err("Not enough scratch for paging (%lu bytes)\n",
			  (unsigned long)fa_size);
		return -ENOMEM;
	}

	fa_pages = fa_size / __PAGE_SIZE;
	scratch_block = hl_scratch_alloc_pages(fa_pages);

	uk_pr_info("Paging frame allocator: %lu pages (%lu KiB) from scratch GPA %lx\n",
		   (unsigned long)fa_pages,
		   (unsigned long)(fa_size >> 10),
		   (unsigned long)scratch_block);

	/*
	 * Initialise the frame allocator with the scratch block.
	 * uk_paging_pt_init() also does one-time arch init and allocates
	 * a dummy PML4 (which we discard below in favour of the host's).
	 */
	rc = uk_paging_pt_init(&hyperlight_pt, scratch_block, fa_size);
	if (unlikely(rc)) {
		uk_pr_err("uk_paging_pt_init failed: %d\n", rc);
		return rc;
	}

	/*
	 * Adopt the host's existing page tables.  The PML4 is in the
	 * scratch region; pgarch_directmap_paddr_to_vaddr converts
	 * the scratch GPA of the root table to its GVA.
	 */
	root = read_pt_root();
	hyperlight_pt.pt_pbase = root;
	hyperlight_pt.pt_vbase = pgarch_directmap_paddr_to_vaddr(root);

	uk_pr_info("Adopting host page tables: root=%lx vbase=%lx\n",
		   (unsigned long)root,
		   (unsigned long)hyperlight_pt.pt_vbase);

	/*
	 * Set as active.  Writing the same root back switches no
	 * tables.
	 */
	rc = uk_paging_pt_set_active(&hyperlight_pt);
	if (unlikely(rc))
		return rc;

	/*
	 * If the host mapped an initrd via map_file_cow, create
	 * first-stage page table entries for it.  The EPT already
	 * covers these GPAs (the host set that up), but the guest's
	 * page tables don't — they only cover the snapshot and
	 * scratch regions.  We identity-map the initrd so VA = GPA.
	 *
	 * With 4 KiB pages only: a snapshot takes the pages the guest maps,
	 * and Hyperlight's page table walk does not handle large pages (it
	 * reads a 2 MiB page as a page table).  Files extracted from the
	 * initrd reference it (CONFIG_LIBVFSCORE_AUTOMOUNT_EXTRACT_BORROW),
	 * so it has to survive a snapshot whole.
	 */
	ukplat_memregion_foreach(&mrd, UKPLAT_MEMRT_INITRD, 0, 0) {
		unsigned long pages = mrd->pg_count;

		rc = uk_paging_page_map(&hyperlight_pt,
					mrd->vbase, mrd->pbase, pages,
					UK_PAGING_PAGE_ATTR_PROT_READ,
					UK_PAGING_PAGE_FLAG_FORCE_SIZE |
					UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL));
		if (unlikely(rc)) {
			uk_pr_err("Failed to map initrd at %lx: %d\n",
				  (unsigned long)mrd->vbase, rc);
			return rc;
		}

		uk_pr_info("Mapped initrd: %lu pages at VA %lx → GPA %lx\n",
			   pages, (unsigned long)mrd->vbase,
			   (unsigned long)mrd->pbase);
	}

	return 0;
#endif
}

/*
 * After a restore the frame allocator gets its memory a chunk at a time.
 *
 * Its metadata (a bitmap per zone and level, a header in each free block)
 * lives in the scratch it manages, which the restore released: every page
 * of it written costs the host a fresh page.  Writing it for the whole
 * budget took about a millisecond per restore, mostly for memory the next
 * request never maps.  So the allocator takes its memory from the scratch
 * bump allocator HL_FA_CHUNK at a time, up to the same budget as before:
 * when an allocation finds it full, the wrappers below add a chunk and
 * retry.  Taking the chunks as needed, rather than reserving the budget
 * up front, keeps them next to the copy-on-write pages, so a restore
 * touches as few of the host's (huge) pages as it can.  The wrappers run
 * in the page fault handler, hence ukfallocbuddy's addmem has to be
 * ISR-safe.
 */
#ifdef CONFIG_HYPERLIGHT_PTBOOT
void hyperlight_paging_reinit(void)
{
	hl_ptboot_refuse(HL_PTBOOT_FIXUP);
}
#else
#define HL_FA_CHUNK (512UL << 10)

/* Pieces smaller than this are not worth a zone of their own. */
#define HL_FA_MIN_ZONE (64UL << 10)

/* Scratch the allocator leaves for copy-on-write faults between two of its
 * looks at what is left (see hl_fa_grow())
 */
#define HL_FA_COW_MARGIN (1UL << 20)

/* What the allocator may still take from scratch. */
static __sz hl_fa_budget;

static int (*hl_fa_falloc)(struct uk_falloc *fa, __paddr_t *paddr,
			   unsigned long frames, unsigned long flags);
static int (*hl_fa_falloc_from_range)(struct uk_falloc *fa, __paddr_t *paddr,
				      unsigned long frames, unsigned long flags,
				      __paddr_t min, __paddr_t max);

/*
 * Add [start, start + len) to the frame allocator as zones that are each
 * a naturally aligned power of two.  The buddy allocator merges a freed
 * block with its buddy when the buddy starts inside the zone, without
 * checking that it ends there: in a zone whose end is not aligned to the
 * block, the merged block would reach past it.  In an aligned power-of-two
 * zone a buddy that starts inside also ends inside.
 */
static int hl_fa_add_range(__paddr_t start, __sz len)
{
	int rc;

	while (len >= HL_FA_MIN_ZONE) {
		/* The largest power of two @start is aligned to and @len holds. */
		__sz size = start ? (__sz)1 << __builtin_ctzl(start) : len;

		while (size > len)
			size >>= 1;
		if (size >= HL_FA_MIN_ZONE) {
			rc = uk_paging_pt_add_mem(&hyperlight_pt, start, size);
			if (unlikely(rc))
				return rc;
		}
		start += size;
		len -= size;
	}
	return 0;
}

/* Stop counting @cut of the budget, and the memory it stood for: it is
 * not to be had
 */
static void hl_fa_uncount(struct uk_falloc *fa, __sz cut)
{
	hl_fa_budget -= cut;
	fa->total_memory -= MIN(cut, fa->total_memory);
	fa->free_memory -= MIN(cut, fa->free_memory);
}

/*
 * Give the allocator a chunk of scratch large enough for an aligned block
 * of @frames: a power of two, at least twice that, on a multiple of its
 * size.  add_mem puts a zone's metadata at its start, so the upper half of
 * such a chunk is an aligned free block.  The scratch skipped to reach that
 * boundary is added too, as smaller zones.
 */
static int hl_fa_grow(unsigned long frames)
{
	struct uk_falloc *fa = hyperlight_pt.fa;
	__u64 max_avail = hl_scratch_alloc_limit_gpa();
	__sz size = HL_FA_CHUNK, len, left, added;
	__paddr_t start;
	__u64 bump;
	int rc;

	while (size < (__sz)frames * __PAGE_SIZE * 2)
		size <<= 1;
	bump = *(volatile __u64 *)HL_SCRATCH_ALLOC_GVA;

	/* Copy-on-write faults take from the same scratch: the budget, and
	 * the free memory counted with it, cannot be more than is left, less
	 * what those faults may take before the next look here.
	 */
	left = bump + HL_FA_COW_MARGIN < max_avail ?
		(max_avail - bump - HL_FA_COW_MARGIN) &
		~((__sz)__PAGE_SIZE - 1) : 0;
	if (hl_fa_budget > left)
		hl_fa_uncount(fa, hl_fa_budget - left);

	/* With no room for a whole chunk, the rest of the budget, in the
	 * pieces it makes: the free memory counted should be there to take.
	 */
	len = ALIGN_UP(bump, size) - bump + size;
	if (len > hl_fa_budget)
		len = hl_fa_budget;
	if (len < HL_FA_MIN_ZONE) {
		/* Too little to make a zone of: not to be had */
		hl_fa_uncount(fa, hl_fa_budget);
		return -ENOMEM;
	}
	start = hl_scratch_alloc_pages(len / __PAGE_SIZE);
	hl_fa_budget -= len;

	/* The budget already counts in the totals (see
	 * hyperlight_paging_reinit()); add_mem counts it again.
	 */
	fa->total_memory -= len;
	fa->free_memory -= len;
	added = fa->total_memory;
	rc = hl_fa_add_range(start, len);
	if (unlikely(rc))
		return rc;

	/* A tail cut from the budget can be all pieces too small for a zone:
	 * then there is no more to grow into
	 */
	if (fa->total_memory == added) {
		hl_fa_uncount(fa, hl_fa_budget);
		return -ENOMEM;
	}
	return 0;
}

static int hl_falloc_grow(struct uk_falloc *fa, __paddr_t *paddr,
			  unsigned long frames, unsigned long flags)
{
	__paddr_t want = *paddr;
	int rc = hl_fa_falloc(fa, paddr, frames, flags);

	if (rc == -ENOMEM && hl_fa_grow(frames) == 0) {
		*paddr = want;
		rc = hl_fa_falloc(fa, paddr, frames, flags);
	}
	return rc;
}

static int hl_falloc_from_range_grow(struct uk_falloc *fa, __paddr_t *paddr,
				     unsigned long frames, unsigned long flags,
				     __paddr_t min, __paddr_t max)
{
	int rc = hl_fa_falloc_from_range(fa, paddr, frames, flags, min, max);

	if (rc == -ENOMEM && hl_fa_grow(frames) == 0)
		rc = hl_fa_falloc_from_range(fa, paddr, frames, flags, min, max);
	return rc;
}

/*
 * Re-initialise the paging frame allocator after snapshot restore.
 *
 * The frame allocator (FA) struct, zone metadata, bitmaps, and free-list
 * entries all live in scratch memory — allocated there by ukplat_mem_init
 * during the initial boot (evolve).  Snapshot/restore zeroes scratch
 * (only the rebuilt page tables, the transport rings and the host's
 * metadata are copied back), so every byte of FA state is lost.  The new
 * FA takes its budget from what lies between the bump pointer and the
 * allocation limit (hl_scratch_alloc_limit_gpa).
 *
 * Without re-initialisation, the first demand fault after restore
 * (e.g. a new mmap page, stack growth) calls through the FA's NULL
 * function pointers and crashes.
 *
 * This function also fixes hyperlight_pt.pt_pbase / pt_vbase: after
 * restore the host points the root register (CR3/TTBR0_EL1) at the
 * relocated page tables in scratch, but the snapshot copy of
 * hyperlight_pt still holds the evolve-time values.
 *
 * Called ONLY from hyperlight_dispatch_function's snapshot fixup path
 * (x86: entered with ZF=1; arm64: entered at +4), after pre-faulting
 * and restoring the kernel vectors.
 * This means every call follows a snapshot restore, so we always
 * perform the full reinit unconditionally.
 */
void hyperlight_paging_reinit(void)
{
	struct uk_falloc *fa;
	__paddr_t root;
	__sz fa_size, fa_struct_size;
	__u64 bump_pos, max_avail, available;
	__paddr_t scratch_block;
	int rc;

#if CONFIG_HYPERLIGHT_SMP
	/* An SMP partition boots fresh: nothing restores it */
	UK_CRASH("Snapshot restore with HYPERLIGHT_SMP\n");
#endif

	/* Fix pt_pbase / pt_vbase to match the current root. */
	root = read_pt_root();
	hyperlight_pt.pt_pbase = root;
	hyperlight_pt.pt_vbase = pgarch_directmap_paddr_to_vaddr(root);

	/* Compute remaining scratch dynamically.  The host-provided
	 * GetPagingBudget was set at evolve time: the restored scratch can be
	 * smaller (a resized snapshot), and the budget does not account for
	 * scratch consumed by the PT copy and CoW pre-fault, so we always use
	 * the bump-pointer calculation here.  The frame allocator from the
	 * snapshot sat in scratch, which the restore zeroed: leaving it in
	 * place would fail later, far from the cause, so too little scratch is
	 * fatal here.
	 */
	bump_pos = *(volatile __u64 *)HL_SCRATCH_ALLOC_GVA;
	max_avail = hl_scratch_alloc_limit_gpa();
	if (bump_pos >= max_avail)
		UK_CRASH("paging reinit: no scratch left (allocator at 0x%lx, limit 0x%lx)\n",
			 (unsigned long)bump_pos, (unsigned long)max_avail);

	available = max_avail - bump_pos;
	fa_size = (__sz)((available * 3 / 4) & ~((__u64)__PAGE_SIZE - 1));
	fa_struct_size = ALIGN_UP(uk_fallocbuddy_size(), __PAGE_SIZE);

	if (fa_size < fa_struct_size + HL_FA_CHUNK * 2)
		UK_CRASH("paging reinit: not enough scratch (%lu bytes for the frame allocator, %lu needed)\n",
			 (unsigned long)fa_size,
			 (unsigned long)(fa_struct_size + HL_FA_CHUNK * 2));

	/* The FA struct gets page(s) of its own; hl_fa_grow() takes the rest
	 * of the budget as it is needed.
	 */
	scratch_block = hl_scratch_alloc_pages(fa_struct_size / __PAGE_SIZE);
	fa = (struct uk_falloc *)pgarch_directmap_paddr_to_vaddr(scratch_block);
	rc = uk_fallocbuddy_init(fa);
	if (unlikely(rc))
		UK_CRASH("paging reinit: fallocbuddy_init failed: %d\n", rc);
	hyperlight_pt.fa = fa;
	hl_fa_budget = fa_size - fa_struct_size;

	/* sysinfo() and sysconf() report the totals: count the budget from
	 * the start, so they show the memory the allocator can reach.
	 */
	fa->total_memory = hl_fa_budget;
	fa->free_memory = hl_fa_budget;

	hl_fa_falloc = fa->falloc;
	hl_fa_falloc_from_range = fa->falloc_from_range;
	fa->falloc = hl_falloc_grow;
	fa->falloc_from_range = hl_falloc_from_range_grow;

	rc = hl_fa_grow(1);
	if (unlikely(rc)) {
		uk_pr_warn("paging reinit: add_mem failed: %d\n", rc);
		return;
	}

	uk_pr_info("Paging reinit: %lu KiB from scratch GPA %lx\n",
		   (unsigned long)(fa_size >> 10),
		   (unsigned long)scratch_block);
}
#endif
