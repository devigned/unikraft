/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2021, Karlsruhe Institute of Technology (KIT).
 *                     All rights reserved.
 * Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>

#include <uk/fallocbuddy.h>
#include <uk/paging/arch.h>
#include <uk/paging.h>
#if defined(CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST) || defined(CONFIG_HYPERLIGHT_PTBOOT)
#include <hyperlight/private_pin.h>
#endif

#ifdef CONFIG_HYPERLIGHT_PTBOOT
int pgarch_pt_add_mem(struct uk_pagetable *pt __unused, __paddr_t start __unused,
		      __sz len __unused)
{
	return -EPERM;
}

int pgarch_pt_init(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	return hl_pin_buddy_init(pt, start, len);
}
#else
int pgarch_pt_add_mem(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	unsigned long pages = len >> UK_PAL_PAGE_SHIFT;
	void *fa_meta;
	__sz fa_meta_size;
	__vaddr_t dm_off;

	UK_ASSERT(start <= __PADDR_MAX - len);
	UK_ASSERT(uk_pal_paddr_range_isvalid(start, len));

	/* Reserve space for the metadata at the beginning of the area. Note
	 * that the metadata area will be a bit too large because we eat away
	 * from the frames by placing the metadata in the first frames.
	 */
	fa_meta = (void *)pgarch_directmap_paddr_to_vaddr(start);
	fa_meta_size = uk_fallocbuddy_metadata_size(pages);

	if (unlikely(fa_meta_size >= len))
		return -ENOMEM;

	start = UK_PAL_PAGE_ALIGN_UP(start + fa_meta_size);
	pages = (len - fa_meta_size) >> UK_PAL_PAGE_SHIFT;

	dm_off = pgarch_directmap_paddr_to_vaddr(start);

#ifdef CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST
	/* Check the actual metadata and frame arguments before adding a zone. */
	if (!hl_pin_owns(pt) || (__uptr)pt->fa != HL_PIN_START ||
	    (__uptr)fa_meta != HL_PIN_START + ALIGN_UP(uk_fallocbuddy_size(), 8) ||
	    start >= HL_PIN_END || start < (__uptr)fa_meta + fa_meta_size ||
	    dm_off != start || pages != (HL_PIN_END - start) / UK_PAL_PAGE_SIZE)
		return -EINVAL;
#endif
	UK_ASSERT(pt->fa->addmem);

	return pt->fa->addmem(pt->fa, fa_meta, start, pages, dm_off);
}

int pgarch_pt_init(struct uk_pagetable *pt, __paddr_t start, __sz len)
{
	__sz fa_size;
	int rc;

	/* Reserve space for the allocator at the beginning of the area. */
	pt->fa = (struct uk_falloc *)pgarch_directmap_paddr_to_vaddr(start);

	fa_size = ALIGN_UP(uk_fallocbuddy_size(), 8);
	if (unlikely(fa_size >= len))
		return -ENOMEM;

	rc = uk_fallocbuddy_init(pt->fa);
	if (unlikely(rc))
		return rc;

	return pgarch_pt_add_mem(pt, start + fa_size, len - fa_size);
}
#endif
