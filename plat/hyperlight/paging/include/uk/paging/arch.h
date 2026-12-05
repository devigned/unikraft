/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Hyperlight-specific paging arch layer.
 *
 * Overrides lib/ukpaging/arch/<arch>/include/uk/paging/arch.h.
 *
 * Hyperlight's guest memory has two regions with different
 * physical-to-virtual translations:
 *
 *   1. Identity-mapped low region (guest code and data, PEB, init data,
 *      and the initrd, which the guest maps itself): GVA == GPA.  These
 *      pages are CoW-protected by the host.
 *
 *   2. Scratch region (page tables, I/O buffers, CoW copies):
 *      GPAs at the top of guest RAM, GVAs near the top of the
 *      address space (see hyperlight/mem.h).  Linear offset:
 *      GVA = GPA + HL_SCRATCH_GVA_MINUS_GPA.
 *
 * There is no single-offset directmap.  Instead,
 * pgarch_directmap_paddr_to_vaddr() dispatches based on which
 * region the GPA falls in.
 *
 * PTBOOT instead uses immutable descriptor extents: identity for the
 * data and table arenas, the specified alias for scratch, no default.
 */

#include <uk/arch/types.h>
#include <uk/essentials.h>

#include <uk/plat/pal/addr.h>
#include <uk/plat/pal/page.h>
#include <uk/plat/pal/paging.h>
#include <uk/plat/pal/pt.h>
#include <uk/plat/pal/tlb.h>

#ifdef __cplusplus
extern "C" {
#endif

#if !__ASSEMBLY__

#include <uk/assert.h>
#include <hyperlight/mem.h>
#ifdef CONFIG_HYPERLIGHT_PTBOOT
#include <hyperlight/private_pin.h>
#endif

#if UK_PAL_PT_LEVELS < 4
#error "Unsupported number of page table levels"
#endif

struct uk_pagetable;

/**
 * Translate a guest physical address to a guest virtual address.
 *
 * For scratch-region GPAs (>= hl_scratch_base_gpa()), applies the
 * scratch offset.  For identity-mapped low GPAs, returns the GPA
 * directly (since GVA == GPA in the identity-mapped region).
 */
static inline
__vaddr_t pgarch_directmap_paddr_to_vaddr(__paddr_t paddr)
{
#ifdef CONFIG_HYPERLIGHT_PTBOOT
	const struct hl_ptboot *d = &hl_ptboot_locator;

	if ((paddr >= d->data && paddr - d->data < d->data_bytes) ||
	    (paddr >= d->bootstrap && paddr < d->pool + d->pool_bytes))
		return paddr;
	if (paddr >= d->scratch && paddr - d->scratch < d->scratch_bytes)
		return d->scratch_va + (paddr - d->scratch);
	return UK_PAL_VADDR_INV;
#else
	if (paddr >= hl_scratch_base_gpa())
		return (__vaddr_t)(paddr + HL_SCRATCH_GVA_MINUS_GPA);
	return (__vaddr_t)paddr;
#endif
}

/**
 * Translate a guest virtual address back to a guest physical address.
 *
 * Reverse of pgarch_directmap_paddr_to_vaddr.
 */
static inline
__paddr_t pgarch_directmap_vaddr_to_paddr(__vaddr_t vaddr)
{
#ifdef CONFIG_HYPERLIGHT_PTBOOT
	const struct hl_ptboot *d = &hl_ptboot_locator;

	if ((vaddr >= d->data && vaddr - d->data < d->data_bytes) ||
	    (vaddr >= d->bootstrap && vaddr < d->pool + d->pool_bytes))
		return vaddr;
	if (vaddr >= d->scratch_va && vaddr - d->scratch_va < d->scratch_bytes)
		return d->scratch + (vaddr - d->scratch_va);
	return UK_PAL_PADDR_INV;
#else
	/* Identity-mapped addresses are GPAs, all at or below HL_MAX_GPA;
	 * every scratch GVA is above it, whatever the scratch size.
	 */
	if (vaddr > HL_MAX_GPA)
		return (__paddr_t)(vaddr - HL_SCRATCH_GVA_MINUS_GPA);
	return (__paddr_t)vaddr;
#endif
}

/*
 * Page tables
 */
#ifdef CONFIG_HYPERLIGHT_PTBOOT
static inline int hl_pt_edit_page(__paddr_t pa)
{
	const struct hl_ptboot *d = &hl_ptboot_locator;

	return !(pa & (HL_PAGE_SIZE - 1)) && pa >= d->bootstrap &&
	       pa < d->pool + d->pool_bytes;
}
#endif

static inline
__vaddr_t pgarch_pt_pte_to_vaddr(struct uk_pagetable *pt __unused, __pte_t pte,
				 unsigned int level __maybe_unused)
{
	__paddr_t pa = UK_PAL_PT_Lx_PTE_PADDR(pte, level);

#ifdef CONFIG_HYPERLIGHT_PTBOOT
	if (!hl_pin_owns(pt) || !hl_pt_edit_page(pa))
		return UK_PAL_VADDR_INV;
#endif
	return pgarch_directmap_paddr_to_vaddr(pa);
}

static inline
__vaddr_t pgarch_pt_map(struct uk_pagetable *pt __unused, __paddr_t pt_paddr,
			unsigned int level __unused)
{
#ifdef CONFIG_HYPERLIGHT_PTBOOT
	if (!hl_pin_owns(pt) || !hl_pt_edit_page(pt_paddr))
		return UK_PAL_VADDR_INV;
#endif
	return pgarch_directmap_paddr_to_vaddr(pt_paddr);
}

static inline
__paddr_t pgarch_pt_unmap(struct uk_pagetable *pt __unused, __vaddr_t pt_vaddr,
			  unsigned int level __unused)
{
#ifdef CONFIG_HYPERLIGHT_PTBOOT
	if (!hl_pin_owns(pt) || !hl_pt_edit_page(pt_vaddr))
		return UK_PAL_PADDR_INV;
#endif
	return pgarch_directmap_vaddr_to_paddr(pt_vaddr);
}

/* Temporary kernel mapping */
static inline
__vaddr_t pgarch_kmap(struct uk_pagetable *pt __unused, __paddr_t paddr,
		      __sz len __unused)
{
#ifdef CONFIG_HYPERLIGHT_PTBOOT
	if (!hl_pin_owns(pt) || !hl_pin_leaf_allowed(paddr, len))
		return UK_PAL_VADDR_INV;
#endif
	return pgarch_directmap_paddr_to_vaddr(paddr);
}

static inline
void pgarch_kunmap(struct uk_pagetable *pt __unused, __vaddr_t vaddr __unused,
		   __sz len __unused)
{
	/* nothing to do */
}

int pgarch_pt_add_mem(struct uk_pagetable *pt, __paddr_t start, __sz len);

int pgarch_pt_init(struct uk_pagetable *pt, __paddr_t start, __sz len);

#endif /* !__ASSEMBLY__ */

#ifdef __cplusplus
}
#endif
