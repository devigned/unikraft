/* SPDX-License-Identifier: BSD-3-Clause */
#include <errno.h>
#include <hyperlight/ptboot.h>
#include <hyperlight/ptpool.h>
#ifdef __Unikraft__
#include <uk/isr/string.h>
#define clear_bytes(p, n) memset_isr((p), 0, (n))
#else
#include <string.h>
#define clear_bytes(p, n) memset((p), 0, (n))
#endif

#define PAGE 4096ULL
#define ADDR 0x000ffffffffff000ULL
#define PRESENT 1U
#define WRITE 2U
#define CACHE ((1U << 3) | (1U << 4))
#define ACCESSED_DIRTY ((1U << 5) | (1U << 6))
#define LARGE (1U << 7)
#define COW (1U << 9)
#define NX (UINT64_C(1) << 63)

/* Record the initial occupied slots, not a workload-specific VA list.
 * An empty bootstrap slot may grow an edge; the node itself never retires.
 */
struct boot_table {
	uint64_t occupied[8];
	uint8_t depth_tag, shared;
};

enum state { FREE, LINKED, RETIRING };
struct pool_table {
	uint64_t parent;
	uint16_t slot;
	uint8_t level, state;
};

static struct {
	const struct hl_ptboot *d;
	struct boot_table *boot;
	struct pool_table *pool;
	size_t count, cursor;
	struct hl_ptpath *held;
} arena;
#ifdef CONFIG_HYPERLIGHT_NATIVE_RSV
_Static_assert(__builtin_offsetof(__typeof__(arena), held) == 40 &&
	       sizeof(arena.held) == 8, "native held-path pin");
#endif

static uint64_t *entries(uint64_t table)
{
	return (uint64_t *)(uintptr_t)table;
}

static unsigned int index_at(uint64_t va, unsigned int level)
{
	return (va >> (12 + 9 * level)) & 511;
}

int hl_ptpool_ledger_size(const struct hl_ptboot *d, size_t *bytes)
{
	size_t b, p;

	if (!d || !bytes || !d->bootstrap_bytes || !d->pool_bytes ||
	    ((d->bootstrap_bytes | d->pool_bytes) & (PAGE - 1)))
		return -EINVAL;
	if (__builtin_mul_overflow(d->bootstrap_bytes / PAGE,
				   sizeof(struct boot_table), &b) ||
	    __builtin_mul_overflow(d->pool_bytes / PAGE,
				   sizeof(struct pool_table), &p) ||
	    __builtin_add_overflow(b, p, bytes))
		return -EOVERFLOW;
	return 0;
}

/* Never follow an edge into an unclassified frame. Mark shared bootstrap
 * subtrees read-only: growing one would create aliases at another VA.
 */
static int scan(const struct hl_ptboot *d, struct boot_table *boot,
		uint64_t table, unsigned int level)
{
	struct boot_table *b;
	unsigned int i;

	if (table < d->bootstrap || table >= d->pool || (table & (PAGE - 1)))
		return -EINVAL;
	b = &boot[(table - d->bootstrap) / PAGE];
	if (b->depth_tag) {
		if (b->depth_tag != level + 1)
			return -EINVAL;
		b->shared = 1;
		return 0;
	}
	b->depth_tag = level + 1;
	for (i = 0; i < 512; i++) {
		uint64_t e = entries(table)[i];

		if (!e)
			continue;
		b->occupied[i / 64] |= UINT64_C(1) << (i % 64);
		if (!(e & PRESENT) || (e & COW) || (level == 3 && (e & LARGE)))
			return -EINVAL;
		if (level && !(e & LARGE) &&
		    scan(d, boot, e & ADDR, level - 1))
			return -EINVAL;
	}
	return 0;
}

int hl_ptpool_init(const struct hl_ptboot *d, void *ledger, size_t bytes)
{
	struct boot_table *boot = ledger;
	uintptr_t addr = (uintptr_t)ledger;
	size_t need, i;
	int rc;

	if (arena.d)
		return -EBUSY;
	rc = hl_ptpool_ledger_size(d, &need);
	if (rc)
		return rc;
	if (!addr || (addr & 7) || bytes < need || addr < d->data ||
	    addr - d->data > d->data_bytes ||
	    bytes > d->data_bytes - (addr - d->data) ||
	    !d->bootstrap || d->root != d->bootstrap ||
	    ((d->pool | d->bootstrap) & (PAGE - 1)) ||
	    d->pool < d->bootstrap || d->pool - d->bootstrap != d->bootstrap_bytes ||
	    d->pool_bytes > UINTPTR_MAX - d->pool)
		return -EINVAL;
	for (i = 0; i < d->pool_bytes / sizeof(uint64_t); i++)
		if (entries(d->pool)[i])
			return -EINVAL;
	clear_bytes(ledger, need);
	rc = scan(d, boot, d->root, 3);
	if (rc)
		return rc;
	arena.boot = boot;
	arena.pool = (struct pool_table *)(boot + d->bootstrap_bytes / PAGE);
	arena.count = d->pool_bytes / PAGE;
	arena.d = d;
	return 0;
}

static int is_boot(uint64_t table)
{
	return table >= arena.d->bootstrap && table < arena.d->pool;
}

static struct pool_table *record(uint64_t frame)
{
	if ((frame & (PAGE - 1)) || frame < arena.d->pool ||
	    frame - arena.d->pool >= arena.d->pool_bytes)
		__builtin_trap();
	return &arena.pool[(frame - arena.d->pool) / PAGE];
}

#ifdef HL_PRIVATE_POOLCYCLE
/* Test caller holds the adopted root lock. No frame addresses leave here. */
unsigned int hl_poolcycle_free(void)
{
	size_t i;
	unsigned int n = 0;

	for (i = 0; i < arena.count; i++)
		n += arena.pool[i].state == FREE;
	return n;
}
#endif

static int link_table(uint64_t parent, unsigned int slot, unsigned int level,
		      uint64_t *frame)
{
	size_t n, i;

	for (n = 0; n < arena.count; n++) {
		i = arena.cursor;
		arena.cursor = i + 1 == arena.count ? 0 : i + 1;
		if (arena.pool[i].state != FREE)
			continue;
		*frame = arena.d->pool + i * PAGE;
		clear_bytes(entries(*frame), PAGE);
		arena.pool[i] = (struct pool_table){
			.parent = parent, .slot = slot, .level = level,
			.state = LINKED
		};
		__atomic_store_n(&entries(parent)[slot], *frame | PRESENT | WRITE,
				 __ATOMIC_RELEASE);
		return 0;
	}
	return -ENOMEM;
}

int hl_ptpool_walk(uint64_t root, uint64_t va, int create,
		   struct hl_ptpath *path)
{
	uint64_t table = root;
	unsigned int lvl;

	path->fresh = 0;
	path->bottom = 3;
	path->writable = path->executable = 1;
	path->prune_on_return = 0;
	path->va = va;
	if (!arena.d || root != arena.d->root)
		return -EPERM;
	for (lvl = 3; ; lvl--) {
		unsigned int slot = index_at(va, lvl);
		uint64_t e = __atomic_load_n(&entries(table)[slot], __ATOMIC_ACQUIRE);
		int pinned = 0;

		path->table[lvl] = table;
		path->bottom = lvl;
		if (is_boot(table)) {
			struct boot_table *b = &arena.boot[(table - root) / PAGE];

			if (b->shared)
				return -EPERM;
			pinned = (b->occupied[slot / 64] >> (slot % 64)) & 1;
		}
		if (!lvl)
			return pinned ? -EPERM : 0;
		if (!(e & PRESENT)) {
			int rc;

			if (pinned || e)
				return -EPERM;
			if (!create)
				return 0;
			rc = link_table(table, slot, lvl - 1, &table);
			if (rc)
				return rc;
			path->fresh |= 1U << (lvl - 1);
		} else {
			uint64_t child = e & ADDR;

			if (e & (LARGE | COW))
				return -EPERM;
			path->writable &= !!(e & WRITE);
			path->executable &= !(e & NX);
			if (pinned) {
				if (!is_boot(child))
					return -EPERM;
			} else {
				struct pool_table *r = record(child);

				if (r->state != LINKED || r->parent != table ||
				    r->slot != slot || r->level != lvl - 1)
					__builtin_trap();
			}
			table = child;
		}
	}
}

int hl_ptpool_preflight_access(uint64_t root, uint64_t va, uint64_t len,
			       int write, int exec, int mapping)
{
	struct hl_ptpath path, *p;

	/* A callback may fault or map elsewhere. Only a conflicting write
	 * to a leaf currently being prepared would invalidate its input.
	 */
	for (p = arena.held; p; p = p->outer)
		if (p->va >= va && p->va - va < len)
			return -EBUSY;
	while (len) {
		uint64_t span, step;
		int rc = hl_ptpool_walk(root, va, 0, &path);

		if (rc)
			return rc;
		if ((mapping || (!path.bottom &&
		     (entries(path.table[0])[index_at(va, 0)] & PRESENT))) &&
		    ((write && !path.writable) || (exec && !path.executable)))
			return -EACCES;
		span = PAGE << (9 * path.bottom);
		step = span - (va & (span - 1));
		if (step >= len)
			break;
		va += step;
		len -= step;
	}
	return 0;
}

void hl_ptpool_hold(struct hl_ptpath *path)
{
	path->outer = arena.held;
	arena.held = path;
}

void hl_ptpool_drop(struct hl_ptpath *path)
{
	if (arena.held != path)
		__builtin_trap();
	arena.held = path->outer;
}

int hl_ptpool_leaf_permitted(uint64_t pte)
{
#ifdef CONFIG_HYPERLIGHT_NATIVE_RSV
	if ((pte & (WRITE | NX | CACHE)) != (WRITE | NX))
		return 0;
#endif
	/* No user, global, legacy CoW or other software/reserved bits.
	 * Existing immutable ancestors may narrow effective permissions.
	 */
	return arena.held && (pte & PRESENT) &&
	       !(pte & ~(ADDR | NX | PRESENT | WRITE | CACHE | ACCESSED_DIRTY)) &&
	       (!(pte & WRITE) || ((pte & NX) && arena.held->writable)) &&
	       ((pte & NX) || arena.held->executable);
}

void hl_ptpool_prune(struct hl_ptpath *path, uint64_t va, int only_new,
		     void (*retire)(void *, uint64_t), void *arg)
{
	unsigned int lvl, slot, i;
	uint64_t frame, parent;
	struct pool_table *r;
	struct hl_ptpath *p;

	for (lvl = path->bottom; lvl < 3; lvl++) {
		frame = path->table[lvl];
		if ((only_new && !(path->fresh & (1U << lvl))) || is_boot(frame))
			break;
		for (i = 0; i < 512; i++)
			if (__atomic_load_n(&entries(frame)[i], __ATOMIC_RELAXED))
				return;
		if (!lvl) {
			for (p = arena.held; p; p = p->outer)
				if (p->table[0] == frame) {
					p->prune_on_return = 1;
					return;
				}
		}
		parent = path->table[lvl + 1];
		slot = index_at(va, lvl + 1);
		r = record(frame);
		if (r->state != LINKED || r->parent != parent ||
		    r->slot != slot || r->level != lvl ||
		    (entries(parent)[slot] & (ADDR | PRESENT)) != (frame | PRESENT))
			__builtin_trap();
		__atomic_store_n(&entries(parent)[slot], 0, __ATOMIC_RELEASE);
		r->state = RETIRING;
		retire(arg, frame);
	}
}

void hl_ptpool_release(uint64_t frame)
{
	struct pool_table *r = record(frame);

	if (r->state != RETIRING)
		__builtin_trap();
	clear_bytes(entries(frame), PAGE);
	*r = (struct pool_table){0};
}
