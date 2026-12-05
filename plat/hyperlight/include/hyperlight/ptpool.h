/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __HYPERLIGHT_PTPOOL_H__
#define __HYPERLIGHT_PTPOOL_H__

#include <stddef.h>
#include <stdint.h>

struct hl_ptboot;

/* Call once on the BSP after descriptor validation. Supply aligned durable
 * storage reserved from data RAM and excluded from the buddy.
 */
int hl_ptpool_ledger_size(const struct hl_ptboot *d, size_t *bytes);
int hl_ptpool_init(const struct hl_ptboot *d, void *ledger, size_t bytes);

/* All operations below run under the sole pagetable's recursive lock. */
struct hl_ptpath {
	uint64_t table[4];
	struct hl_ptpath *outer;
	uint64_t va;
	unsigned int bottom, fresh;
	int writable, executable, prune_on_return;
};

int hl_ptpool_preflight_access(uint64_t root, uint64_t va, uint64_t len,
			       int write, int exec, int mapping);
/* VA ownership only; a lazy VMA need not populate any leaves yet. */
static inline int hl_ptpool_preflight(uint64_t root, uint64_t va, uint64_t len)
{
	return hl_ptpool_preflight_access(root, va, len, 0, 0, 0);
}
int hl_ptpool_walk(uint64_t root, uint64_t va, int create,
		   struct hl_ptpath *path);
void hl_ptpool_hold(struct hl_ptpath *path);
void hl_ptpool_drop(struct hl_ptpath *path);
int hl_ptpool_leaf_permitted(uint64_t pte);
/* Even an unsuccessful creating walk may have a partial path to unwind. */
void hl_ptpool_prune(struct hl_ptpath *path, uint64_t va, int only_new,
		     void (*retire)(void *, uint64_t), void *arg);
void hl_ptpool_release(uint64_t frame);

#endif
