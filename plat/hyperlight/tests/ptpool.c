/* SPDX-License-Identifier: BSD-3-Clause */
/* Host process, no active guest root. See ptpool-check.py. */
#include <uk/falloc.h>
#include <uk/paging.h>
#include <hyperlight/private_pin.h>
#include <hyperlight/ptpool.h>

#define PAGE 4096UL
#define NX (1UL << 63)
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define VERIFY(x) do { if (!(x)) __builtin_trap(); } while (0)

static _Alignas(4096) uint64_t tables[6][512], ledger[512], data[129][512];
static struct uk_pagetable pt;
static int syncs, check_ack, witnessed;
static unsigned int takes, drops, mixed_drains;

const struct hl_ptboot hl_ptboot_locator = {
	.bootstrap = (uintptr_t)tables, .bootstrap_bytes = 2 * PAGE,
	.root = (uintptr_t)tables,
	.pool = (uintptr_t)(tables + 2), .pool_bytes = 4 * PAGE,
	.data = (uintptr_t)ledger, .data_bytes = PAGE,
};

__paddr_t uk_plat_native_x86_64_pg_maxphysaddr = (1UL << 47) - 1;

int hl_pin_owns(const struct uk_pagetable *p) { return p == &pt; }
int hl_pin_refuses(__vaddr_t va, __sz len) { return 0; }
int hl_pin_leaf_allowed(__paddr_t pa, __sz len)
{
	return len == PAGE && !(pa & (PAGE - 1)) &&
	       pa >= (uintptr_t)data && pa < (uintptr_t)(data + 129);
}
unsigned int ukplat_smp_idx(void) { return 0; }
void ukplat_smp_poll(void) { __builtin_trap(); }

void ukplat_smp_sync(void)
{
	struct hl_ptpath path;
	unsigned int i;

	syncs++;
	if (pt.sync.nr_defer == UK_PAGING_PT_DEFER_MAX)
		for (i = 0; i < pt.sync.nr_defer; i++)
			mixed_drains += pt.sync.defer[i].pool_table;
	if (!check_ack)
		return;
	VERIFY(pt.sync.nr_defer == 4);
	for (i = 0; i < 4; i++)
		VERIFY(pt.sync.defer[i].pool_table);
	VERIFY(hl_ptpool_walk(pt.pt_pbase, 3UL << 39, 1, &path) == -ENOMEM);
	VERIFY(!path.fresh);
	witnessed++;
}

static int take(struct uk_falloc *fa, __paddr_t *pa, unsigned long nr,
		unsigned long flags)
{
	VERIFY(nr == 1 && takes < 129);
	*pa = (uintptr_t)data[takes++];
	return 0;
}

static int drop(struct uk_falloc *fa, __paddr_t pa, unsigned long nr)
{
	VERIFY(nr == 1 && drops < takes && pa == (uintptr_t)data[drops]);
	drops++;
	return 0;
}

static int drop_sibling(struct uk_pagetable *p, __vaddr_t va, __vaddr_t table,
			unsigned int level, __pte_t *pte, void *ctx)
{
	struct hl_ptpath path;

	VERIFY(!uk_paging_page_unmap(p, va + PAGE, 1,
				     UK_PAGING_PAGE_FLAG_KEEP_FRAMES));
	VERIFY(!hl_ptpool_walk(pt.pt_pbase, va, 0, &path));
	VERIFY(!path.bottom && path.table[0] == table);
	VERIFY(!((uint64_t *)(uintptr_t)table)[1]);
	return UK_PAGING_PAGE_MAPX_ESKIP;
}

int main(void)
{
	struct uk_paging_page_mapx cb = { .map = drop_sibling };
	struct uk_falloc fa = { .falloc = take, .ffree = drop };
	const __vaddr_t a = 1UL << 39, b = 2 * a;
	const __paddr_t pa = (uintptr_t)data;
	struct hl_ptpath path;
	uint64_t frames[3], *leaf, present;
	unsigned int seen[4] = {0}, i, j, reused = 0;
	int before;
	size_t bytes, idx;

	pt.pt_pbase = pt.pt_vbase = (uintptr_t)tables;
	tables[0][0] = (uintptr_t)tables[1] | NX | 1;
	CHECK(!hl_ptpool_ledger_size(&hl_ptboot_locator, &bytes));
	CHECK(!hl_ptpool_init(&hl_ptboot_locator, ledger, bytes));

	/* A read-only, NX branch with one present and one absent leaf. */
	CHECK(!uk_paging_page_map(&pt, 0, pa, 1, 1, 0));
	CHECK(!hl_ptpool_walk(pt.pt_pbase, PAGE, 0, &path) && !path.bottom);
	leaf = (uint64_t *)(uintptr_t)path.table[0];
	present = leaf[0];
	CHECK(present && !leaf[1]);
	before = syncs;
	CHECK(!uk_paging_page_set_attr(&pt, PAGE, 1, UK_PAGING_PAGE_ATTR_PROT_RW, 0));
	CHECK(!uk_paging_page_set_attr(&pt, PAGE, 1, UK_PAGING_PAGE_ATTR_PROT_EXEC, 0));
	CHECK(leaf[0] == present && !leaf[1] && syncs == before);
	CHECK(uk_paging_page_set_attr(&pt, 0, 1, UK_PAGING_PAGE_ATTR_PROT_RW, 0) == -EACCES);
	CHECK(!uk_paging_page_unmap(&pt, 0, 1, UK_PAGING_PAGE_FLAG_KEEP_FRAMES));
	CHECK(tables[0][0] && !tables[1][0]);

	/* Three linked frames; one left to begin the failing second path. */
	uk_paging_pt_lock(&pt);
	CHECK(!uk_paging_page_map(&pt, a + PAGE, pa, 1, 3, 0));
	CHECK(!hl_ptpool_walk(pt.pt_pbase, a + PAGE, 0, &path) && !path.bottom);
	for (i = 0; i < 3; i++)
		frames[i] = path.table[i];
	CHECK(uk_paging_page_map(&pt, b, pa, 1, 3, 0) == -ENOMEM);
	CHECK(!tables[0][2] && pt.sync.nr_defer == 1 && pt.sync.defer[0].pool_table);
	CHECK(!hl_ptpool_walk(pt.pt_pbase, a + PAGE, 0, &path));
	CHECK(!path.bottom && path.table[0] == frames[0]);
	CHECK(((uint64_t *)(uintptr_t)frames[0])[1]);

	/* Unmap the last sibling from a callback; its table must remain live
	 * until the callback returns, even though the callback skips its leaf.
	 */
	CHECK(!uk_paging_page_mapx(&pt, a, 0, 1, 3, 0, &cb));
	CHECK(!tables[0][1] && pt.sync.nr_defer == 4);
	for (i = 0; i < 4; i++) {
		idx = (pt.sync.defer[i].paddr - (uintptr_t)tables[2]) / PAGE;
		CHECK(idx < 4 && !seen[idx]++);
	}
	CHECK(uk_paging_page_map(&pt, b, pa, 1, 3, 0) == -ENOMEM && !tables[0][2]);
	before = syncs;
	check_ack = 1;
	uk_paging_pt_unlock(&pt);
	check_ack = 0;
	CHECK(witnessed == 1 && syncs == before + 1 && !pt.sync.nr_defer);
	for (i = 2; i < 6; i++)
		for (j = 0; j < 512; j++)
			CHECK(!tables[i][j]);
	CHECK(!uk_paging_page_map(&pt, b, pa, 1, 3, 0));
	CHECK(!hl_ptpool_walk(pt.pt_pbase, b, 0, &path) && !path.bottom);
	for (i = 0; i < 3; i++)
		for (j = 0; j < 3; j++)
			reused += frames[i] == path.table[j];
	CHECK(reused >= 2);
	CHECK(!uk_paging_page_unmap(&pt, b, 1, UK_PAGING_PAGE_FLAG_KEEP_FRAMES));

	/* Place the first leaf at the end of one PT. That PT retires into
	 * the first full data batch rather than at the final unlock.
	 */
	pt.fa = &fa;
	CHECK(!uk_paging_page_map(&pt, b + 511 * PAGE, UK_PAGING_PADDR_ANY,
				  129, UK_PAGING_PAGE_ATTR_PROT_RW, 0));
	CHECK(takes == 129 && !drops);
	before = syncs;
	CHECK(!uk_paging_page_unmap(&pt, b + 511 * PAGE, 129, 0));
	CHECK(!tables[0][2] && drops == 129 && mixed_drains &&
	      syncs >= before + 3 && !pt.sync.nr_defer);
	return 0;
}
