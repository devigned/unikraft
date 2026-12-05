/* SPDX-License-Identifier: BSD-3-Clause */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <uk/plat/smp.h>
#include <uk/vmem/vma_types.h>
#include <hyperlight/ptboot.h>
#include <hyperlight/ptpool.h>

#ifndef HL_PRIVATE_POOLCYCLE
#error "poolcycle requires the private PTBOOT lifecycle build"
#endif

#define PAGE 4096UL
#define PT_SPAN (512 * PAGE)
#define PD_SPAN (512 * PT_SPAN)
#define CAP 64
#define STRICT UK_VMA_FLAG_STRICT_VMA_CHECK

unsigned int hl_poolcycle_free(void);
static unsigned int ready, request, seen, stop;
static __u64 observed_gen;
static unsigned int armed, samples;
static unsigned int retired_ordinal;

/* These callbacks run on the BSP with the real root lock still held. */
__attribute__((target("general-regs-only")))
void hl_poolcycle_ack_sample(int completed, __u64 generation)
{
	struct uk_pagetable *pt;
	unsigned int i;

	if (!armed)
		return;
	pt = uk_paging_pt_get_active();
	for (i = 0; i < pt->sync.nr_defer; i++)
		if (pt->sync.defer[i].pool_table &&
		    pt->sync.defer[i].paddr ==
		    hl_ptboot_locator.pool + retired_ordinal * PAGE)
			break;
	if (i == pt->sync.nr_defer || hl_poolcycle_free())
		return;
	if (!completed && !samples) {
		observed_gen = generation;
		samples = 1;
	} else if (completed && samples == 1 && generation == observed_gen) {
		samples = 2;
	}
}

/* An independent timeout only fails the test. It cannot release a frame,
 * change online membership, or acknowledge a generation. IRQs stay enabled
 * on the peer; it touches no address from the sparse VMA.
 */
static int wait_for(unsigned int *word)
{
	unsigned long long start = __builtin_ia32_rdtsc();

	while (!__atomic_load_n(word, __ATOMIC_ACQUIRE)) {
		if (__builtin_ia32_rdtsc() - start > 30000000000ULL)
			return -1;
		__asm__ volatile("pause");
	}
	return 0;
}

int hl_poolcycle_peer(void)
{
	if (ukplat_smp_idx() != 1)
		return -1;
	__atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
	if (wait_for(&request))
		return -1;
	__atomic_store_n(&seen, 1, __ATOMIC_RELEASE);
	return wait_for(&stop);
}

static unsigned int available(struct uk_vas *vas)
{
	unsigned int n;

	uk_vas_lock(vas);
	n = hl_poolcycle_free();
	uk_vas_unlock(vas);
	return n;
}

static int path(struct uk_vas *vas, __vaddr_t va, struct hl_ptpath *p)
{
	int rc;

	uk_vas_lock(vas);
	rc = hl_ptpool_walk(vas->pt->pt_pbase, va, 0, p);
	uk_vas_unlock(vas);
	return rc;
}

/* Only pages we populated. Verify backing and compare ordinals, never
 * touch an absent leaf (which would itself demand-allocate backing).
 */
static int ordinal(struct uk_vas *vas, __vaddr_t va, unsigned long *out)
{
	const struct hl_ptboot *d = &hl_ptboot_locator;
	unsigned int level = 0;
	__paddr_t pa;
	__pte_t pte;

	if (uk_paging_pt_walk(vas->pt, va, &level, NULL, &pte) ||
	    level || !UK_PAGING_PT_Lx_PTE_PRESENT(pte, level))
		return -1;
	pa = UK_PAGING_PT_Lx_PTE_PADDR(pte, level);
	if (pa < d->data || pa - d->data >= d->data_bytes)
		return -1;
	*out = (pa - d->data) / PAGE;
	return 0;
}

static int populate(struct uk_vas *vas, __vaddr_t va)
{
	return uk_vma_advise(vas, va, PAGE, UK_VMA_ADV_WILLNEED, STRICT);
}

static int discard(struct uk_vas *vas, __vaddr_t va)
{
	return uk_vma_advise(vas, va, PAGE, UK_VMA_ADV_DONTNEED, STRICT);
}

/* Every error exits the fresh instance; no retry on partial evidence. */
#define REQUIRE(x) do { if (!(x)) return __LINE__; } while (0)

static int exercise(struct uk_vas *vas)
{
	const struct hl_ptboot *d = &hl_ptboot_locator;
	struct hl_ptpath original, other, p;
	__vaddr_t area = UK_PAGING_VADDR_ANY, a, b, victim, reuse;
	unsigned long ord[CAP], check;
	unsigned int initial, i, n = 0;
	int marked;

	REQUIRE(vas && !ukplat_smp_idx() && ukplat_smp_count() == 2);
	REQUIRE(d->pool_bytes <= CAP * PAGE && !wait_for(&ready));
	REQUIRE(!uk_vma_map_anon(vas, &area, 3 * PD_SPAN,
				 UK_PAGING_PAGE_ATTR_PROT_RW,
				 UK_VMA_MAP_SIZE_4KB | HL_NATIVE_CLASS(SPARSE),
				 "poolcycle"));
	REQUIRE(area >= CONFIG_LIBUKVMEM_DEFAULT_BASE &&
		area - CONFIG_LIBUKVMEM_DEFAULT_BASE <= PD_SPAN);
	a = (area + PD_SPAN - 1) & ~(PD_SPAN - 1);
	b = a + PD_SPAN;
	REQUIRE(!path(vas, a, &original) && original.bottom == 2 &&
		original.table[2] >= d->bootstrap && original.table[2] < d->pool);
	REQUIRE(!path(vas, b, &other) && other.bottom == 2 &&
		other.table[2] == original.table[2]);
	initial = available(vas);
	REQUIRE(initial >= 5 && initial <= CAP);
	while (available(vas) > 1) {
		REQUIRE(n < CAP && !populate(vas, a + n * PT_SPAN));
		REQUIRE(!ordinal(vas, a + n * PT_SPAN, &ord[n]));
		n++;
	}
	REQUIRE(n == initial - 2 && available(vas) == 1);
	/* b needs two tables. The first must roll back and be reusable. */
	REQUIRE(populate(vas, b) == -ENOMEM && available(vas) == 1);
	REQUIRE(!path(vas, b, &p) && p.bottom == 2 &&
		p.table[2] == other.table[2]);
	REQUIRE(!populate(vas, a + n * PT_SPAN) &&
		!ordinal(vas, a + n * PT_SPAN, &ord[n]));
	n++;
	REQUIRE(!available(vas));
	reuse = a + n * PT_SPAN;
	REQUIRE(populate(vas, reuse) == -ENOMEM);
	/* A new data page under an existing table still succeeds. */
	REQUIRE(!populate(vas, a + PAGE) && !ordinal(vas, a + PAGE, &check));
	for (i = 0; i < n; i++) {
		unsigned long live;
		unsigned int j;

		REQUIRE(ord[i] != check &&
			!ordinal(vas, a + i * PT_SPAN, &live) && live == ord[i]);
		for (j = 0; j < i; j++)
			REQUIRE(ord[j] != live);
	}
	victim = a + (n - 1) * PT_SPAN;
	REQUIRE(!path(vas, victim, &p) && !p.bottom);
	REQUIRE(p.table[0] >= d->pool && p.table[0] - d->pool < d->pool_bytes);
	retired_ordinal = (p.table[0] - d->pool) / PAGE;

	/* Nest under the regular VAS transaction. A different prefix cannot
	 * claim the unlinked frame, even after the live peer makes progress.
	 * Unlock normally; do not mask an IPI or write any ACK state.
	 */
	uk_vas_lock(vas);
	marked = !discard(vas, victim) && !hl_poolcycle_free() &&
		 !path(vas, victim, &p) && p.bottom == 1;
	__atomic_store_n(&request, 1, __ATOMIC_RELEASE);
	marked = marked && !wait_for(&seen) && ukplat_smp_online() == 3 &&
		 populate(vas, reuse) == -ENOMEM && !hl_poolcycle_free();
	armed = marked;
	uk_vas_unlock(vas);
	armed = 0;
	REQUIRE(marked && samples == 2 && available(vas) == 1);
	REQUIRE(!populate(vas, reuse) && !available(vas));
	REQUIRE(!path(vas, reuse, &p) && !p.bottom &&
		p.table[0] == d->pool + retired_ordinal * PAGE);
	REQUIRE(!ordinal(vas, reuse, &check));

	REQUIRE(!uk_vma_unmap(vas, area, 3 * PD_SPAN, STRICT));
	REQUIRE(available(vas) == initial);
	REQUIRE(!path(vas, a, &p) && p.bottom == 2 &&
		p.table[2] == original.table[2]);
	REQUIRE(!path(vas, b, &p) && p.bottom == 2 &&
		p.table[2] == other.table[2]);
	REQUIRE(printf("poolcycle: mapped=%u rollback=1 ack=1 reused=1 pruned=1\n",
		       n) >= 0);
	return 0;
}

int hl_poolcycle_run(void)
{
	int rc = exercise(uk_vas_get_active());

	__atomic_store_n(&request, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
	if (rc)
		printf("poolcycle: failed check %d\n", rc);
	return rc;
}
