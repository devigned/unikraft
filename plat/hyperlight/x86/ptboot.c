/* SPDX-License-Identifier: BSD-3-Clause */
#include <hyperlight/ptboot.h>
#ifdef __Unikraft__
#include <uk/config.h>
#include <uk/arch/x86_64.h>
#include <uk/arch/util.h>
#include <hyperlight/mem.h>
#ifdef CONFIG_HYPERLIGHT_NATIVE_RSV
#include <uk/plat/hl_native_rsv.h>
#endif
#endif

#define PAGE 4096ULL
#define ADDR 0x000ffffffffff000ULL
#define NX (1ULL << 63)

static int span(uint64_t start, uint64_t bytes, uint64_t limit)
{
	return start && bytes && !((start | bytes) & (PAGE - 1)) &&
	       start < limit && bytes <= limit - start;
}

static int overlaps(uint64_t a, uint64_t ae, uint64_t b, uint64_t be)
{
	return a < be && b < ae;
}

/* Walk only through host-built pages. Return the end of this leaf to
 * avoid walking every 4 KiB of a prescribed static large mapping.
 */
enum mapping_kind { ALIAS, DESCRIPTOR, GUARD, IMAGE_RO };

static int mapping(const struct hl_ptboot *d, uint64_t va, uint64_t end,
		   uint64_t expected, enum mapping_kind kind, uint64_t phys_end,
		   uint64_t *next)
{
	uint64_t table = d->root, e, pa, size;
	int rw = 1, user = 1, nx = 0;
	unsigned int shift;

	for (shift = 39; ; shift -= 9) {
		const volatile uint64_t *entries;

		if (table < d->bootstrap || table > d->pool - PAGE)
			return 0;
		entries = (const volatile uint64_t *)(uintptr_t)table;
		e = entries[(va >> shift) & 511];
		pa = e & ADDR;
		if (!(e & 1)) {
			*next = va + PAGE;
			return kind == GUARD;
		}
		if ((e & (1U << 9)) || pa >= phys_end)
			return 0;
		rw &= !!(e & 2);
		user &= !!(e & 4);
		nx |= !!(e & NX);
		if (shift == 12 || (e & (1U << 7)))
			break;
		table = pa;
	}
	if (shift == 39 || kind == GUARD || user || !nx ||
	    rw != (kind == ALIAS))
		return 0;
	size = 1ULL << shift;
	/* No leaf may extend outside its named mapping. Bit 12 is PAT
	 * on a large leaf, not an address bit.
	 */
	if (shift != 12)
		pa &= ~PAGE;
	if (((va | pa) & (size - 1)) || size > end - va ||
	    (kind == ALIAS && pa != expected))
		return 0;
	if (kind == DESCRIPTOR &&
	    (overlaps(pa, pa + PAGE, d->bootstrap, d->pool + d->pool_bytes) ||
	     overlaps(pa, pa + PAGE, d->data, d->data + d->data_bytes) ||
	     overlaps(pa, pa + PAGE, d->scratch, d->scratch + d->scratch_bytes)))
		return 0;
	*next = va + size;
	return 1;
}

int hl_ptboot_check(const struct hl_ptboot *d, uint64_t locator,
		    uint64_t image_start, uint64_t cr3, uint64_t phys_end,
		    unsigned int max_cpus)
{
	static const char magic[] = "HLPTBOOT";
	uint64_t data_end, table_end, next, va;
	unsigned int i;

	for (i = 0; i < sizeof(d->magic); ++i)
		if (d->magic[i] != magic[i])
			return HL_PTBOOT_DESCRIPTOR;
	if (d->self != locator || d->version != 1 || d->record_bytes != 176 ||
	    d->flags || d->reserved || d->page_shift != 12 || d->levels != 4 ||
	    d->cpus < 2 || d->cpus > max_cpus ||
	    !span(d->data, d->data_bytes, phys_end) ||
	    !span(d->bootstrap, d->bootstrap_bytes, phys_end) ||
	    !span(d->pool, d->pool_bytes, phys_end) ||
	    !span(d->scratch, d->scratch_bytes, phys_end) ||
	    d->bootstrap != d->root ||
	    d->bootstrap + d->bootstrap_bytes != d->pool ||
	    !span(locator, PAGE, 1ULL << 47) || image_start >= locator)
		return HL_PTBOOT_DESCRIPTOR;
	if (d->root != cr3)
		return HL_PTBOOT_MODE;
	for (i = 0; i < sizeof(d->padding); ++i)
		if (d->padding[i])
			return HL_PTBOOT_DESCRIPTOR;
	data_end = d->data + d->data_bytes;
	table_end = d->pool + d->pool_bytes;
	if (table_end > (1ULL << 47) || data_end > (1ULL << 47) ||
	    overlaps(d->data, data_end, d->bootstrap, table_end) ||
	    overlaps(d->data, data_end, image_start, locator + PAGE) ||
	    overlaps(d->bootstrap, table_end, image_start, locator + PAGE) ||
	    overlaps(d->data, data_end, d->scratch, d->scratch + d->scratch_bytes) ||
	    overlaps(d->bootstrap, table_end, d->scratch, d->scratch + d->scratch_bytes))
		return HL_PTBOOT_DESCRIPTOR;
	if (!mapping(d, locator, locator + PAGE, 0, DESCRIPTOR, phys_end, &next))
		return HL_PTBOOT_DESCRIPTOR;
	for (va = d->bootstrap; va < table_end; va = next)
		if (!mapping(d, va, table_end, va, ALIAS, phys_end, &next))
			return HL_PTBOOT_DESCRIPTOR;
	for (va = d->data; va < data_end; va = next)
		if (!mapping(d, va, data_end, va, ALIAS, phys_end, &next))
			return HL_PTBOOT_DESCRIPTOR;
	return 0;
}

#ifdef __Unikraft__
extern const char _base_addr[];

int hl_ptboot_admit(const struct hl_ptboot *d)
{
	uint32_t a, b, c, e;
	uint64_t phys_end, cr3, va, next;
	const uint64_t guard = HL_SCRATCH_TRANSPORT_END_GPA + HL_SCRATCH_GVA_MINUS_GPA;
	const uint64_t reserved = HL_SCRATCH_RESERVED_TOP_GPA + HL_SCRATCH_GVA_MINUS_GPA;
	int rc;

	uk_arch_x86_64_cpuid(0x80000000, 0, &a, &b, &c, &e);
	if (a < 0x80000008)
		return HL_PTBOOT_MODE;
	uk_arch_x86_64_cpuid(0x80000008, 0, &a, &b, &c, &e);
	a &= 255;
	if (a < 32 || a > 52)
		return HL_PTBOOT_MODE;
	phys_end = MIN(1ULL << a, HL_MAX_GPA + 1);
	if (!span(d->scratch, d->scratch_bytes, phys_end) ||
	    d->scratch + d->scratch_bytes != HL_MAX_GPA + 1 ||
	    d->scratch_va != d->scratch + HL_SCRATCH_GVA_MINUS_GPA)
		return HL_PTBOOT_DESCRIPTOR;
	__asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
	rc = hl_ptboot_check(d, (uintptr_t)&hl_ptboot_locator,
			     (uintptr_t)_base_addr, cr3, phys_end,
			     CONFIG_UKPLAT_CPU_MAXCOUNT);
	if (rc)
		return rc;
#ifdef CONFIG_HYPERLIGHT_NATIVE_RSV
	/* The host checks exact backing, bytes and absence of aliases. */
	{
		uint64_t addr = (uintptr_t)&hl_rsv_envelope;
		uint64_t lo = addr & ~(PAGE - 1);
		uint64_t end = (addr + sizeof(hl_rsv_envelope) + PAGE - 1) &
			       ~(PAGE - 1);

		if (lo < (uintptr_t)_base_addr || end > d->self)
			return HL_PTBOOT_DESCRIPTOR;
		for (va = lo; va < end; va = next)
			if (!mapping(d, va, end, 0, IMAGE_RO, phys_end, &next))
				return HL_PTBOOT_DESCRIPTOR;
	}
#endif
	if (d->scratch_va >= guard)
		return HL_PTBOOT_DESCRIPTOR;
	for (va = d->scratch_va; va <= HL_MAX_GVA; va = next) {
		uint64_t end = va < guard ? guard :
			(va < reserved ? reserved : HL_MAX_GVA + 1);
		enum mapping_kind kind = va >= guard && va < reserved ?
			GUARD : ALIAS;

		if (!mapping(d, va, end, va - HL_SCRATCH_GVA_MINUS_GPA,
			     kind, phys_end, &next))
			return HL_PTBOOT_DESCRIPTOR;
	}
	if (d->scratch_bytes != *(volatile uint64_t *)HL_SCRATCH_SIZE_GVA ||
	    d->cpus != *(volatile uint64_t *)
				HL_SCRATCH_META_GVA(HL_SCRATCH_NUM_VCPUS_OFF))
		return HL_PTBOOT_DESCRIPTOR;
	return 0;
}
#endif
