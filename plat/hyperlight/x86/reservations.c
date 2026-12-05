/* SPDX-License-Identifier: BSD-3-Clause */
#include <errno.h>
#include <stddef.h>
#include <uk/paging.h>
#include <uk/plat/hl_native_rsv.h>

#define PG 4096UL
#define GVPN (1UL << 18)
#define CAP 128
_Static_assert(sizeof(struct hl_record) == 48 &&
	       offsetof(struct hl_record, gen) == 8 &&
	       offsetof(struct hl_record, leader_gen) == 40, "record layout");
_Static_assert(sizeof(struct hl_envelope) == 184 &&
	       offsetof(struct hl_envelope, arena) == 64, "envelope layout");
#define PIN(member, offset) \
	_Static_assert(offsetof(struct uk_pagetable, sync.member) == offset && \
		       sizeof(((struct uk_pagetable *)0)->sync.member) == 4, \
		       "native paging scalar: " #member)
PIN(lock, 24);
PIN(owner, 28);
PIN(depth, 32);
PIN(stale, 48);
PIN(nr_defer, 52);
const struct hl_envelope hl_rsv_envelope = {
	"HLRSVENV", 1, 184, 48, CAP, 5, 0, 0x3000, 0x5000, 0x8000, 64UL << 20,
	{{HL_HEAP, 0, 16 * GVPN, GVPN / 4},
	 {HL_SPARSE, 0, 64 * GVPN, 4 * GVPN},
	 {HL_STACK, 0, 68 * GVPN, GVPN},
	 {HL_AUX, 0, 69 * GVPN, GVPN},
	 {HL_ANON, 0, 70 * GVPN, GVPN}}
};
static struct hl_record *records;
uint32_t hl_rsv_depth, hl_rsv_ineligible;
struct hl_key hl_heap_key;

int hl_rsv_init(uint64_t data, uint64_t size, uint64_t ledger,
		uint64_t buddy, uint64_t first)
{
	unsigned int i;

	if (records || size != hl_rsv_envelope.end ||
	    ledger != hl_rsv_envelope.records ||
	    buddy != data + hl_rsv_envelope.buddy ||
	    first != data + hl_rsv_envelope.first ||
	    ledger + CAP * sizeof(*records) > buddy - data)
		return -EINVAL;
	records = (struct hl_record *)(data + ledger);
	for (i = 0; i < CAP; i++)
		records[i] = (struct hl_record){ .slot = i };
	return 0;
}

struct hl_record *hl_rsv_get(struct hl_key k)
{
	if (!records || k.slot >= CAP || !k.gen ||
	    records[k.slot].gen != k.gen || records[k.slot].state == HL_FREE)
		return NULL;
	return &records[k.slot];
}

static int allocate(unsigned int kind, uint64_t vpn, uint64_t pages,
		    struct hl_key *k)
{
	unsigned int i;

	for (i = 0; i < CAP; i++) {
		struct hl_record *r = &records[i];

		if (r->state != HL_FREE || r->gen == UINT64_MAX)
			continue;
		*r = (struct hl_record){
			.slot = i, .gen = r->gen + 1, .state = HL_PREP,
			.kind = kind, .role = kind, .vpn = vpn, .pages = pages,
			.prot = kind != HL_ANON, .backing = kind != HL_ANON,
			.leader = i, .leader_gen = r->gen + 1
		};
		*k = (struct hl_key){i, r->gen};
		return 0;
	}
	return -ENOSPC;
}

int hl_rsv_claim(unsigned int kind, uint64_t pages, struct hl_key *k)
{
	const struct hl_arena *a;
	uint64_t va, next;
	unsigned int i;

	if (!records || !pages || kind < HL_HEAP || kind > HL_ANON)
		return -EINVAL;
	a = &hl_rsv_envelope.arena[kind - 1];
	if (((kind == HL_STACK || kind == HL_AUX) && pages != 21) ||
	    (kind == HL_HEAP && pages != 16) ||
	    (kind == HL_SPARSE && pages != 3 * GVPN))
		return -ENOTSUP;
	for (va = a->vpn; pages <= a->pages && va <= a->vpn + a->pages - pages;
	     va = next) {
		next = va;
		for (i = 0; i < CAP; i++) {
			struct hl_record *r = &records[i];

			if (r->state == HL_FREE || r->kind != kind)
				continue;
			if (kind == HL_HEAP || kind == HL_SPARSE)
				return -EBUSY;
			if (va < r->vpn + r->pages && va + pages > r->vpn &&
			    next < r->vpn + r->pages)
				next = r->vpn + r->pages;
		}
		if (next == va)
			return allocate(kind, va, pages, k);
	}
	return -ENOMEM;
}

int hl_rsv_suffix(struct hl_key key, uint64_t split, struct hl_key *high)
{
	struct hl_record *r = hl_rsv_get(key), *h;
	int rc;

	if (!r || r->state != HL_LIVE || r->kind != HL_ANON || r->prot ||
	    r->leader != r->slot || split != r->vpn + 2 || r->pages <= 2)
		return -ENOTSUP;
	rc = allocate(HL_ANON, split, r->pages - 2, high);
	if (rc)
		return rc;
	h = hl_rsv_get(*high);
	h->leader = key.slot;
	h->leader_gen = key.gen;
	h->prot = h->backing = 1;
	return 0;
}

void hl_rsv_retire(struct hl_key k)
{
	struct hl_record *r = hl_rsv_get(k);

	if (!r || r->state == HL_RETIRING)
		__builtin_trap();
	r->state = HL_RETIRING;
}

/* Called only at final root unlock, after the frame queue was drained. */
void hl_rsv_drained(void)
{
	unsigned int i, j;

	if (!records)
		return;
	if (hl_rsv_depth)
		__builtin_trap();
	for (i = 0; i < CAP; i++) {
		struct hl_record *r = &records[i];

		if (r->state != HL_RETIRING)
			continue;
		if (r->leader == i)
			for (j = 0; j < CAP; j++) {
				const struct hl_record *child = &records[j];

				if (child->state != HL_FREE &&
				    child->state != HL_RETIRING &&
				    child->leader == i && child->leader_gen == r->gen)
					__builtin_trap();
			}
		*r = (struct hl_record){ .slot = i, .gen = r->gen };
	}
}

int hl_rsv_range(struct hl_key k, enum hl_op op, unsigned long va,
		 unsigned long pages)
{
	struct hl_record *r = hl_rsv_get(k);
	uint64_t lo, hi, vpn = va / PG;

	if (!r || (va % PG) || !pages || (op != HL_MAP && op != HL_UNMAP))
		return -EPERM;
	lo = r->vpn;
	hi = lo + r->pages;
	if (op == HL_MAP) {
		if (!r->prot || r->state == HL_RETIRING)
			return -EPERM;
		if (r->kind == HL_STACK || r->kind == HL_AUX) {
			lo++;
			hi -= 4;
		}
	} else if (r->state != HL_RETIRING &&
		   (r->kind != HL_HEAP && r->kind != HL_SPARSE)) {
		return -EPERM;
	}
	if (vpn < lo || vpn >= hi || pages > hi - vpn)
		return -EPERM;
	return 0;
}

int hl_rsv_faultmap(struct hl_key k, struct uk_pagetable *pt, unsigned long va,
		    unsigned long pages, unsigned long attr, unsigned long flags,
		    struct uk_paging_page_mapx *cb)
{
	if (!cb || attr != UK_PAGING_PAGE_ATTR_PROT_RW)
		return -EPERM;
	return hl_rsv_pages(k, HL_MAP, pt, va, pages, flags, cb);
}

int hl_rsv_unmap(struct hl_key k, struct uk_pagetable *pt, unsigned long va,
		 unsigned long pages)
{
	return hl_rsv_pages(k, HL_UNMAP, pt, va, pages, 0, NULL);
}

int hl_rsv_bootmap(struct uk_pagetable *pt, unsigned long va)
{
	int rc;

	uk_paging_pt_lock(pt);
	rc = hl_rsv_claim(HL_HEAP, 16, &hl_heap_key);
	if (!rc) {
		rc = hl_rsv_pages(hl_heap_key, HL_MAP, pt, va, 16, 0, NULL);
		if (rc)
			hl_rsv_ineligible = 1;
	}
	uk_paging_pt_unlock(pt);
	return rc;
}
