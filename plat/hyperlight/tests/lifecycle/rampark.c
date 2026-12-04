/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <uk/paging.h>
#include <uk/plat/smp.h>
#include <uk/thread.h>
#include <hyperlight/private_pin.h>

#ifndef CONFIG_HYPERLIGHT_PRIVATE_ALLOCATOR_TEST
#error "rampark needs the private single-root allocator"
#endif

struct work {
	uint32_t gate[2];
	unsigned int steps;
};

static struct work *active;
static _Thread_local volatile uint32_t subtotal;

/* Fixed ELF observation site. VAs are translation probes, not authority
 * to read their contents or admit a checkpoint.
 */
static volatile struct {
	uint64_t va[6];
	uint32_t completions;
	uint32_t result;
} rampark_sites;

static int sample(unsigned int i, const volatile void *addr)
{
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	unsigned int lvl = UK_PAGING_PAGE_LEVEL;
	__vaddr_t table;
	__paddr_t frame;
	__pte_t pte;

	if (!addr || !hl_pin_owns(pt) ||
	    uk_paging_pt_walk(pt, (uintptr_t)addr, &lvl, &table, &pte) ||
	    lvl != UK_PAGING_PAGE_LEVEL || !UK_PAGING_PT_Lx_PTE_PRESENT(pte, lvl))
		return 0;
	frame = UK_PAGING_PT_Lx_PTE_PADDR(pte, lvl);
	if (frame < HL_PIN_START || frame >= HL_PIN_END ||
	    table < HL_PIN_START || table >= HL_PIN_END)
		return 0;
	rampark_sites.va[i] = (uintptr_t)addr;
	return 1;
}

/* Called on the BSP yield thread, with IRQs enabled, only by a Step.
 * Require an actual enqueued waiter; pre-posting a token is not a pass.
 */
int hl_private_rampark_step(void)
{
	struct work *w = active;
	uint32_t *gate;

	if (ukplat_smp_idx() || !w || w->steps >= 2)
		return -1;
	gate = &w->gate[w->steps++];
	__atomic_store_n(gate, 1, __ATOMIC_RELEASE);
	return syscall(SYS_futex, gate, FUTEX_WAKE, 1, NULL, NULL, 0) != 1;
}

static int wait_step(uint32_t *gate)
{
	return syscall(SYS_futex, gate, FUTEX_WAIT, 0, NULL, NULL, 0) == 0 &&
	       __atomic_load_n(gate, __ATOMIC_ACQUIRE) == 1;
}

static void *noop(void *unused)
{
	return unused;
}

static void *worker(void *arg)
{
	struct work *w = arg;
	struct uk_thread *t = uk_thread_current();
	volatile uint32_t carry;
	volatile uint32_t *values;
	unsigned int i;
	void *result = NULL;

	if (ukplat_smp_idx() != 1 || !wait_step(&w->gate[0]))
		return NULL;
	values = malloc(16 * sizeof(*values));
	if (!values)
		return NULL;
	subtotal = 0;
	for (i = 0; i < 16; ++i) {
		values[i] = i + 1;
		subtotal += values[i];
	}
	carry = values[3] + values[11];
	if (!t->auxsp || !sample(0, w) || !sample(1, values) ||
	    !sample(2, &carry) || !sample(3, &subtotal) ||
	    !sample(4, t) || !sample(5, (void *)(t->auxsp - 1)) ||
	    !wait_step(&w->gate[1]))
		goto out;
	rampark_sites.result = subtotal + carry + values[14];
	rampark_sites.completions++;
	result = w;
out:
	free((void *)values);
	return result;
}

int main(void)
{
	struct work *w = calloc(1, sizeof(*w));
	pthread_t child;
	void *result;
	int ok;

	if (!w)
		return 1;
	active = w;
	if (pthread_create(&child, NULL, noop, NULL) ||
	    pthread_join(child, NULL) ||
	    pthread_create(&child, NULL, worker, w) ||
	    pthread_join(child, &result))
		return 1;
	ok = result == w && w->steps == 2 && rampark_sites.completions == 1 &&
	     rampark_sites.result == 167;
	active = NULL;
	free(w);
	return !ok;
}
