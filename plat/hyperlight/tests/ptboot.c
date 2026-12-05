/* SPDX-License-Identifier: BSD-3-Clause */
/* Build with x86/ptboot.c as an ordinary host executable. */
#include <assert.h>
#include <string.h>
#include <hyperlight/ptboot.h>

#define PAGE 4096ULL
#define NX (1ULL << 63)
#define ADDRESS 0x000ffffffffff000ULL
static _Alignas(4096) uint64_t tables[17][512], data[512];
static unsigned int used = 1;
static struct hl_ptboot d;

static uint64_t *map(uint64_t va, uint64_t pa, unsigned int flags)
{
	uint64_t *t = tables[0];
	unsigned int shift;

	for (shift = 39; shift != 12; shift -= 9) {
		uint64_t *p = &t[(va >> shift) & 511];

		if (!*p) {
			assert(used < 16);
			*p = (uintptr_t)tables[used++] | 3;
		}
		t = (uint64_t *)(uintptr_t)(*p & ADDRESS);
	}
	t += (va >> 12) & 511;
	*t = pa | flags | NX;
	return t;
}

static int check(void)
{
	return hl_ptboot_check(&d, 0x20000, 0x4000, (uintptr_t)tables,
			       1ULL << 47, 8);
}

int main(void)
{
	uint64_t *locator, *last, saved;
	unsigned int i;

	memcpy(d.magic, "HLPTBOOT", 8);
	d.version = 1;
	d.record_bytes = 176;
	d.cpus = 2;
	d.page_shift = 12;
	d.levels = 4;
	d.self = 0x20000;
	d.data = (uintptr_t)data;
	d.data_bytes = PAGE;
	d.bootstrap = d.root = (uintptr_t)tables;
	d.bootstrap_bytes = 16 * PAGE;
	d.pool = d.bootstrap + d.bootstrap_bytes;
	d.pool_bytes = PAGE;
	d.scratch = 0x80000;
	d.scratch_bytes = 2 * PAGE;
	locator = map(d.self, 0x30000, 1);
	map(d.data, d.data, 3);
	for (i = 0; i < 17; ++i)
		last = map((uintptr_t)tables[i], (uintptr_t)tables[i], 3);
	assert(!check());
	*last &= ~NX;
	assert(check() == HL_PTBOOT_DESCRIPTOR);
	*last |= NX;
	*locator |= 2;
	assert(check() == HL_PTBOOT_DESCRIPTOR);
	*locator &= ~2ULL;
	*locator |= 1U << 9;
	assert(check() == HL_PTBOOT_DESCRIPTOR);
	*locator &= ~(1ULL << 9);
	saved = tables[0][0];
	tables[0][0] = d.pool | 3;
	assert(check() == HL_PTBOOT_DESCRIPTOR);
	tables[0][0] = saved;
	d.padding[sizeof(d.padding) - 1] = 1;
	assert(check() == HL_PTBOOT_DESCRIPTOR);
	d.padding[sizeof(d.padding) - 1] = 0;
	assert(!check());
	return 0;
}
