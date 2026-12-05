/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __HYPERLIGHT_PRIVATE_PIN_H__
#define __HYPERLIGHT_PRIVATE_PIN_H__

#include <uk/config.h>
#ifndef CONFIG_HYPERLIGHT_PTBOOT
#define HL_PIN_START	0x200000000ULL
#define HL_PIN_END	0x20c000000ULL
#endif

#ifndef __ASSEMBLY__
#include <uk/arch/types.h>

struct uk_pagetable;
int hl_pin_owns(const struct uk_pagetable *pt);

#ifdef CONFIG_HYPERLIGHT_PTBOOT
#include <hyperlight/ptboot.h>
/* Buddy input excludes the pool ledger, but includes its own metadata. */
__paddr_t hl_pin_buddy_start(void);
#define HL_PIN_START	hl_pin_buddy_start()
#define HL_PIN_END	(hl_ptboot_locator.data + hl_ptboot_locator.data_bytes)

/* The paging and VAS guards must use different tests for a destination VA
 * and a supplied leaf GPA. Only actual buddy frames may be leaf targets.
 */
int hl_pin_refuses(__vaddr_t va, __sz len);
__vaddr_t hl_pin_next_va(__vaddr_t va, __sz len);
int hl_pin_leaf_allowed(__paddr_t pa, __sz len);
int hl_pin_buddy_init(struct uk_pagetable *pt, __paddr_t start, __sz len);
#else
/* The interval never changes and has no guest release operation. */
static inline int hl_pin_refuses(__vaddr_t va, __sz len)
{
	return len && (len > ~(__vaddr_t)0 - va ||
		       (va < HL_PIN_END && va + len > HL_PIN_START));
}
#endif
#endif
#endif
