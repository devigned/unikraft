/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __UK_PLAT_HL_NATIVE_RSV_H__
#define __UK_PLAT_HL_NATIVE_RSV_H__

#include <stdint.h>

enum hl_class { HL_HEAP = 1, HL_SPARSE, HL_STACK, HL_AUX, HL_ANON };
enum hl_state { HL_FREE, HL_PREP, HL_LIVE, HL_RETIRING };
enum hl_op { HL_MAP, HL_UNMAP, HL_ATTR };
#define HL_CLASS_FLAG(c) ((unsigned long)(c) << 48)
#define HL_CLASS_MASK HL_CLASS_FLAG(7)
struct hl_key { uint32_t slot; uint64_t gen; };
struct hl_record {
	uint32_t slot;
	uint8_t state, kind, role, prot;
	uint64_t gen, vpn, pages;
	uint32_t leader;
	uint8_t backing, zero[3];
	uint64_t leader_gen;
};
struct hl_arena { uint32_t id, zero; uint64_t vpn, pages; };
struct hl_envelope {
	char magic[8];
	uint32_t version, bytes, stride, cap, arenas, zero;
	uint64_t records, buddy, first, end;
	struct hl_arena arena[5];
};
extern const struct hl_envelope hl_rsv_envelope;
extern uint32_t hl_rsv_depth, hl_rsv_ineligible;
extern struct hl_key hl_heap_key;
struct uk_pagetable;
struct uk_paging_page_mapx;
int hl_rsv_init(uint64_t data, uint64_t size, uint64_t ledger,
		uint64_t buddy, uint64_t first);
int hl_rsv_claim(unsigned int kind, uint64_t pages, struct hl_key *key);
struct hl_record *hl_rsv_get(struct hl_key key);
int hl_rsv_suffix(struct hl_key key, uint64_t split, struct hl_key *high);
void hl_rsv_retire(struct hl_key key);
void hl_rsv_drained(void);
int hl_rsv_faultmap(struct hl_key key, struct uk_pagetable *pt,
		    unsigned long va, unsigned long pages, unsigned long attr,
		    unsigned long flags, struct uk_paging_page_mapx *cb);
int hl_rsv_unmap(struct hl_key key, struct uk_pagetable *pt,
		 unsigned long va, unsigned long pages);
int hl_rsv_bootmap(struct uk_pagetable *pt, unsigned long va);
int hl_rsv_range(struct hl_key key, enum hl_op op, unsigned long va,
		 unsigned long pages);
int hl_rsv_pages(struct hl_key key, enum hl_op op, struct uk_pagetable *pt,
		 unsigned long va, unsigned long pages, unsigned long flags,
		 struct uk_paging_page_mapx *cb);
#endif
