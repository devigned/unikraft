/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Marc Rittinghaus <marc.rittinghaus@kit.edu>
 *
 * Copyright (c) 2021, Karlsruhe Institute of Technology (KIT).
 *                     All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __UK_FALLOC_H__
#define __UK_FALLOC_H__

#include <errno.h>
#include <uk/arch.h>
#include <uk/arch/types.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/paging.h>
#include <uk/plat/smp.h>

#ifdef CONFIG_LIBUKFALLOC_STATS
#include <uk/atomic.h>
#include <uk/falloc/store.h>
#include <uk/list.h>
#include <uk/store.h>
#endif /* CONFIG_LIBUKFALLOC_STATS */

#ifdef __cplusplus
extern "C" {
#endif

struct uk_falloc {

#define FALLOC_FLAG_ALIGNED		0x01 /* align allocation to its size */

	/**
	 * Allocates physical memory
	 *
	 * @param fa the instance of the frame allocator
	 * @param [in,out] paddr the start address of the physical memory to
	 *    allocate. The memory range has to be included in a prior call to
	 *    `addmem`. Can be UK_PAGING_PADDR_ANY to let the allocator choose
	 *    an address. In this case, paddr receives the start address of the
	 *    physical memory area on success, UK_PAGING_PADDR_INV otherwise.
	 *    FALLOC_FLAG_ALIGNED is ignored if a physical address is supplied
	 * @param flags allocation flags (FALLOC_FLAG_*)
	 * @param frames the number of frames to allocate
	 *		 (i.e., UK_PAGING_PAGE_SIZE)
	 *
	 * @return 0 on success, a non-zero error otherwise
	 */
	int (*falloc)(struct uk_falloc *fa, __paddr_t *paddr,
		      unsigned long frames, unsigned long flags);

	/**
	 * Allocates physical memory in a certain address range. The range has
	 * to be included in a prior call to `addmem`.
	 *
	 * @param fa the instance of the frame allocator
	 * @param [out] paddr the start address of the allocated physical
	 *    memory area. Not touched on error
	 * @param flags allocation flags (FALLOC_FLAG_*)
	 * @param frames the number of frames to allocate
	 *		 (i.e., UK_PAGING_PAGE_SIZE)
	 * @param min the start of the permissable address range. Can be
	 *    __PADDR_MIN to not restrict the permissable range at the low end
	 * @param max the end of the permissable address range. Can be
	 *    __PADDR_MAX to not restrict the permissable range at the hight end
	 *
	 * @return 0 on success, a non-zero error otherwise
	 */
	int (*falloc_from_range)(struct uk_falloc *fa, __paddr_t *paddr,
				 unsigned long frames, unsigned long flags,
				 __paddr_t min, __paddr_t max);

	/**
	 * Frees physical memory
	 *
	 * Note that the address and size do not have to match a previous
	 * allocation. The physical memory area must only fully cover one or
	 * more previous allocations with no holes in between. Attempting to
	 * free unallocated memory fails with an error code
	 *
	 * @param fa the instance of the frame allocator
	 * @param paddr the start address of the physical memory area to free
	 * @param frames the number of frames to free
	 *
	 * @return 0 on success, a non-zero error otherwise. On error, the
	 *    state of the specified memory region is undefined (i.e., some
	 *    parts may have been freed)
	 */
	int (*ffree)(struct uk_falloc *fa, __paddr_t paddr,
		     unsigned long frames);

	/**
	 * Adds a physical memory region to be managed by the allocator
	 *
	 * @param fa the instance of the frame allocator
	 * @param metadata pointer to a buffer that will hold the metadata of
	 *    the allocator for the memory range. See the respective allocator
	 *    for a utility function to compute the required size
	 * @param paddr the start address of the physical memory area which is
	 *    to be added to the allocator
	 * @param frames the number of frames to add
	 * @param dm_off the offset in the virtual address space where a
	 *    direct mapping of the specified physical memory area can be found
	 *    or UK_PAGING_VADDR_INV if no such mapping exists
	 *
	 * @return 0 on success, a non-zero error otherwise
	 */
	int (*addmem)(struct uk_falloc *fa, void *metadata, __paddr_t paddr,
		      unsigned long frames, __vaddr_t dm_off);

	/** The amount of free memory managed by the allocator in bytes */
	__sz free_memory;

	/** The total amount of memory managed by the allocator in bytes */
	__sz total_memory;

	/** Serializes reserve-checked owned allocations */
	uk_smp_lock_t reserve_lock;

#ifdef CONFIG_LIBUKFALLOC_STATS
	struct uk_list_head store_obj_list;
	struct uk_store_object *stats;
#endif /* CONFIG_LIBUKFALLOC_STATS */
};

#if CONFIG_LIBUKFALLOC_STATS
struct _uk_falloc_stats_global {
	__sz free_memory;
	__sz total_memory;
};

extern struct _uk_falloc_stats_global _uk_falloc_stats_global;

int _uk_falloc_init_stats(struct uk_falloc *fa);
#else /* !CONFIG_LIBUKFALLOC_STATS */
static inline int _uk_falloc_init_stats(struct uk_falloc *fa __unused)
{
	return 0;
}
#endif /* !CONFIG_LIBUKFALLOC_STATS */

/* Helper for initialzing a frame allocator */
#define uk_falloc_init(_fa, _falloc_f, _falloc_from_range_f, _ffree_f,	\
		       _addmem_f)					\
	({								\
		int _rc;						\
		(_fa)->falloc = (_falloc_f);				\
		(_fa)->falloc_from_range = (_falloc_from_range_f);	\
		(_fa)->ffree  = (_ffree_f);				\
		(_fa)->addmem = (_addmem_f);				\
		(_fa)->free_memory = 0;					\
		(_fa)->total_memory = 0;				\
		(_fa)->reserve_lock =					\
			(uk_smp_lock_t)UK_SMP_LOCK_INITIALIZER();	\
		_rc = _uk_falloc_init_stats(_fa);			\
		_rc;							\
	})

/* Pre-fault stack headroom before acquiring non-reentrant falloc locks so a
 * demand-paged caller stack never faults while reserve_lock, bfa->lock, or a
 * per-CPU magazine lock is held. Reserve admission probes an extra 256 bytes
 * to cover the call frame into fa->falloc().
 */
#define UK_FALLOC_STACK_HEADROOM	768UL
#define UK_FALLOC_RESERVE_HEADROOM	(UK_FALLOC_STACK_HEADROOM + 256UL)

static inline void uk_falloc_probe_stack_bytes(__sz headroom)
{
	__uptr sp = (__uptr)uk_arch_read_sp();

	if (unlikely((sp & (UK_PAGING_PAGE_SIZE - 1)) < headroom)) {
		(void)__atomic_fetch_or((volatile char *)(sp - headroom), 0,
					__ATOMIC_RELAXED);
		__barrier();
	}
}

static inline void uk_falloc_probe_stack(void)
{
	uk_falloc_probe_stack_bytes(UK_FALLOC_STACK_HEADROOM);
}

static inline int uk_falloc_reserve(struct uk_falloc *fa, __paddr_t *paddr,
				    unsigned long frames, unsigned long flags,
				    unsigned long min_free_after)
{
	__sz need_bytes;
	unsigned long irqf;
	int rc;

	uk_falloc_probe_stack_bytes(UK_FALLOC_RESERVE_HEADROOM);
	if (!min_free_after)
		return fa->falloc(fa, paddr, frames, flags);
	if (unlikely(frames > (__SZ_MAX >> UK_PAGING_PAGE_SHIFT) -
			      min_free_after))
		return -ENOMEM;

	need_bytes = ((__sz)(frames + min_free_after)) << UK_PAGING_PAGE_SHIFT;
	irqf = uk_smp_lock(&fa->reserve_lock);
	if (__atomic_load_n(&fa->free_memory, __ATOMIC_RELAXED) >= need_bytes)
		rc = fa->falloc(fa, paddr, frames, flags);
	else
		rc = -ENOMEM;
	uk_smp_unlock(&fa->reserve_lock, irqf);
	return rc;
}

/**
 * Allocates physical memory
 *
 * @param fa the frame allocator from which to allocate
 * @param frames the number of frames to allocate
 *
 * @return the start address of the allocated physical memory area on success,
 *    UK_PAGING_PADDR_INV otherwise
 */
static inline __paddr_t uk_falloc(struct uk_falloc *fa, unsigned long frames)
{
	__paddr_t lpaddr = UK_PAGING_PADDR_ANY;
	int rc;

	UK_ASSERT(fa);
	UK_ASSERT(fa->falloc);

	uk_falloc_probe_stack_bytes(UK_FALLOC_RESERVE_HEADROOM);
	rc = fa->falloc(fa, &lpaddr, frames, 0);
	if (unlikely(rc))
		return UK_PAGING_PADDR_INV;

	return lpaddr;
}

/**
 * Frees physical memory
 *
 * Note that the address and size do not have to match a previous
 * allocation. The physical memory area must only fully cover one or
 * more previous allocations with no holes in between.
 *
 * @param fa the frame allocator from which the memory has been allocated
 * @param paddr the start address of the allocated physical memory area which
 *    is to be freed
 * @param frames the number of frames to free
 */
static inline void uk_ffree(struct uk_falloc *fa, __paddr_t paddr,
			    unsigned long frames)
{
	int rc __maybe_unused;

	UK_ASSERT(fa);
	UK_ASSERT(fa->ffree);

	rc = fa->ffree(fa, paddr, frames);
	UK_ASSERT(rc == 0);
}

/* The following should be used to instrument the frame allocator
 * implementation for statistics.
 *
 * FIXME:
 * Although there is a window of inconsistency between the time
 * total_memory and free_memory counters are initialized, we use
 * atomics as the frame allocator can be called in async context
 * by ukvmem.
 */
#if CONFIG_LIBUKFALLOC_STATS
static inline void uk_falloc_stats_global_memtotal_incr(__sz len)
{
	uk_fetch_add(&_uk_falloc_stats_global.total_memory, len);
}

static inline void uk_falloc_stats_global_memtotal_decr(__sz len)
{
	uk_fetch_sub(&_uk_falloc_stats_global.total_memory, len);
}

static inline void uk_falloc_stats_global_memfree_incr(__sz len)
{
	uk_fetch_add(&_uk_falloc_stats_global.free_memory, len);
}

static inline void uk_falloc_stats_global_memfree_decr(__sz len)
{
	uk_fetch_sub(&_uk_falloc_stats_global.free_memory, len);
}
#else /* !CONFIG_LIBUKFALLOC_STATS */
#define uk_falloc_stats_global_memtotal_incr(_len) do {} while (0)
#define uk_falloc_stats_global_memtotal_decr(_len) do {} while (0)
#define uk_falloc_stats_global_memfree_incr(_len)  do {} while (0)
#define uk_falloc_stats_global_memfree_decr(_len)  do {} while (0)
#endif /* !CONFIG_LIBUKFALLOC_STATS */

#ifdef __cplusplus
}
#endif

#endif /* __UK_FALLOC_H__ */
