/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Hyperlight SMP: parking an AP, and the test-only bring-up.
 *
 * With CONFIG_HYPERLIGHT_SMP_SCHED the platform starts every AP in
 * the scheduler itself (ukplat_smp_kick, ukplat_smp_idle).
 * CONFIG_HYPERLIGHT_SMP_TEST instead starts an AP on one function,
 * for the kernel's own tests.  See plat/hyperlight/SMP.md.
 */
#ifndef __HYPERLIGHT_SMP_H__
#define __HYPERLIGHT_SMP_H__

#include <uk/config.h>

/* Shared layout and control-register constants for x86/smp_entry.S */
#define HL_SMP_CPU_SHIFT	6
#define HL_SMP_CPU_SIZE		(1 << HL_SMP_CPU_SHIFT)
#define HL_SMP_CPU_PENDING_OFF	8
#define HL_X86_CR4_PGE		(1 << 7)

#if !__ASSEMBLY__
#include <uk/essentials.h>
#include <uk/arch/types.h>

/**
 * Leave the guest until woken, or for @deadline_ns (0: until woken).
 * AP only.  The AP comes back at its resume entry, on a fresh stack.
 */
void __noreturn hl_smp_park(__u64 deadline_ns);
void hl_bsp_park(__u64 deadline_ns);

#if CONFIG_HYPERLIGHT_SMP && defined(__x86_64__)
void hl_smp_notify_virtq(void);
#endif

/* Set, before it starts, once any AP has been started.  From then on
 * CPU-wide modes set lazily (XSAVE) are frozen: an AP takes them as
 * they stand at each entry or resume.
 */
extern int hl_smp_aps_started;

#if CONFIG_HYPERLIGHT_SMP_TEST
/* Run on an AP with interrupts on; @resumed is 0 on the first entry and
 * 1 after each park.  Returning parks the AP indefinitely.
 */
typedef void (*hl_smp_fn_t)(void *arg, int resumed);

/**
 * Start AP @id (1 .. ukplat_smp_count() - 1) on @fn(@arg), in the
 * current address space, and wait until it is online.  BSP only; once
 * per AP.  Returns 0, or -1 on a bad @id.
 */
int hl_smp_start(unsigned int id, hl_smp_fn_t fn, void *arg);

/* Wake a parked AP @id; harmless if it runs.  BSP only. */
int hl_smp_wake(unsigned int id);

/* Print, from the BSP, what the APs have written */
void hl_smp_test_flush_log(void);
#endif /* CONFIG_HYPERLIGHT_SMP_TEST */
#endif /* !__ASSEMBLY__ */

#endif /* __HYPERLIGHT_SMP_H__ */
