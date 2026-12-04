/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <uk/paging.h>
#include <uk/plat/smp.h>
#include <uk/thread.h>
#include <hyperlight/private_pin.h>

#ifndef CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST
#error "ramstep needs the paired private allocator fixture"
#endif

static _Thread_local unsigned int subtotal;

/* Sample the backing and the leaf-table frame, not their contents. */
static int in_slot(const void *p)
{
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	__vaddr_t table;
	__pte_t pte;
	__paddr_t frame;

	if (!p || !hl_pin_owns(pt) ||
	    uk_paging_pt_walk(pt, (__vaddr_t)p, &level, &table, &pte) ||
	    level != UK_PAGING_PAGE_LEVEL ||
	    !UK_PAGING_PT_Lx_PTE_PRESENT(pte, level))
		return 0;
	frame = UK_PAGING_PT_Lx_PTE_PADDR(pte, level);
	return frame >= HL_PIN_START && frame < HL_PIN_END &&
	       table >= HL_PIN_START && table < HL_PIN_END;
}

static void *noop(void *unused)
{
	return unused;
}

static void *worker(void *data)
{
	struct uk_thread *t = uk_thread_current();
	struct timespec delay = { .tv_nsec = 300000000 };
	unsigned int *values = data;
	unsigned int i;

	subtotal = 0;
	if (ukplat_smp_idx() != 1 || !in_slot(t) || !in_slot(values) ||
	    !in_slot(&i) || !in_slot(&subtotal) || !t->auxsp ||
	    !in_slot((const void *)(t->auxsp - 1)))
		return NULL;
	for (i = 0; i < 16; ++i)
		subtotal += values[i];
	if (nanosleep(&delay, NULL))
		return NULL;
	values[0] = subtotal + values[15];
	return data;
}

int main(void)
{
	unsigned int *values = calloc(16, sizeof(*values));
	pthread_t child;
	unsigned int i;
	void *result;
	int ok;

	if (!values)
		return 1;
	for (i = 0; i < 16; ++i)
		values[i] = i + 1;
	if (pthread_create(&child, NULL, noop, NULL) ||
	    pthread_join(child, NULL) ||
	    pthread_create(&child, NULL, worker, values) ||
	    pthread_join(child, &result))
		return 1;
	ok = result == values && values[0] == 152;
	free(values);
	return !ok;
}
