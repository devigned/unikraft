/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __HYPERLIGHT_PRIVATE_PIN_H__
#define __HYPERLIGHT_PRIVATE_PIN_H__

#define HL_PIN_START	0x200000000ULL
#define HL_PIN_END	0x20c000000ULL

#ifndef __ASSEMBLY__
#include <uk/arch/types.h>

struct uk_pagetable;
int hl_pin_owns(const struct uk_pagetable *pt);

/* The interval never changes and has no guest release operation. */
static inline int hl_pin_refuses(__vaddr_t va, __sz len)
{
	return len && (len > ~(__vaddr_t)0 - va ||
		       (va < HL_PIN_END && va + len > HL_PIN_START));
}
#endif
#endif
