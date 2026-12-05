/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __HYPERLIGHT_PTBOOT_H__
#define __HYPERLIGHT_PTBOOT_H__

#define HL_PTBOOT_DESCRIPTOR 0x48500001
#define HL_PTBOOT_MODE       0x48500002
#define HL_PTBOOT_EARLY_PF   0x48500003
#define HL_PTBOOT_WRITE_PF   0x48500004
#define HL_PTBOOT_FIXUP      0x48500005

#ifndef __ASSEMBLY__
#include <stdint.h>
#include <stddef.h>

struct hl_ptboot {
	uint8_t magic[8];
	uint16_t version, record_bytes;
	uint32_t flags;
	uint16_t cpus;
	uint8_t page_shift, levels;
	uint32_t reserved;
	uint64_t self, data, data_bytes, bootstrap, bootstrap_bytes;
	uint64_t pool, pool_bytes, root, scratch, scratch_bytes, scratch_va;
	uint8_t policy_hash[32], elf_hash[32];
	uint8_t padding[4096 - 176];
};

_Static_assert(offsetof(struct hl_ptboot, policy_hash) == 112, "policy offset");
_Static_assert(offsetof(struct hl_ptboot, elf_hash) == 144, "image offset");
_Static_assert(offsetof(struct hl_ptboot, padding) == 176, "record size");
_Static_assert(sizeof(struct hl_ptboot) == 4096, "descriptor page");
extern const struct hl_ptboot hl_ptboot_locator;
int hl_ptboot_admit(const struct hl_ptboot *d);

void hl_ptboot_refuse(uint32_t reason) __attribute__((noreturn));

/* The host has pinned the image, descriptor and bootstrap edit mapping.
 * This checks stage-1 mappings; it cannot attest backing or alias uniqueness.
 */
int hl_ptboot_check(const struct hl_ptboot *d, uint64_t locator,
		    uint64_t image_start, uint64_t cr3, uint64_t phys_end,
		    unsigned int max_cpus);
#endif
#endif
