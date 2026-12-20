/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uk_sched_ctx_switch_release(prev, next, prev_oncpu)
 *
 * Save prev's callee-saved state onto prev's stack, record its resume
 * PC and SP in *prev, switch SP onto next's stack, release *prev_oncpu
 * with STLR so all stores to prev and its stack are visible before any
 * CPU observes oncpu == 0, and branch to next's saved PC.
 */
#include <uk/config.h>
#include <uk/asm.h>
#include <uk/arch/ctx.h>

#if UKARCH_CTX_OFFSETOF_IP != 0 || UKARCH_CTX_OFFSETOF_SP != 8
#error "Unexpected struct ukarch_ctx layout on arm64"
#endif

ENTRY(uk_sched_ctx_switch_release)
	str	x18, [sp, #-16]!
#if CONFIG_FPSIMD
	sub	sp, sp, #160
#else
	sub	sp, sp, #96
#endif
	stp	x19, x20, [sp, #16 * 0]
	stp	x21, x22, [sp, #16 * 1]
	stp	x23, x24, [sp, #16 * 2]
	stp	x25, x26, [sp, #16 * 3]
	stp	x27, x28, [sp, #16 * 4]
	stp	x29, x30, [sp, #16 * 5]
#if CONFIG_FPSIMD
	stp	d8,  d9,  [sp, #16 * 6]
	stp	d10, d11, [sp, #16 * 7]
	stp	d12, d13, [sp, #16 * 8]
	stp	d14, d15, [sp, #16 * 9]
#endif

	adrp	x30, .Lresume
	add	x30, x30, :lo12:.Lresume
	mov	x3, sp
	stp	x30, x3, [x0]

	ldp	x30, x3, [x1]
	mov	sp, x3
1:	ldxr	w4, [x2]
	cmp	w4, #1
	b.ne	.Lslow_oncpu
	stlxr	w5, wzr, [x2]
	cbnz	w5, 1b
	br	x30

.Lslow_oncpu:
	clrex
	str	x30, [sp, #-16]!
	mov	x0, x2
	bl	uk_sched_post_switch
	ldr	x30, [sp], #16
	br	x30

.Lresume:
#if CONFIG_FPSIMD
	ldp	d14, d15, [sp, #16 * 9]
	ldp	d12, d13, [sp, #16 * 8]
	ldp	d10, d11, [sp, #16 * 7]
	ldp	d8,  d9,  [sp, #16 * 6]
#endif
	ldp	x19, x20, [sp, #16 * 0]
	ldp	x21, x22, [sp, #16 * 1]
	ldp	x23, x24, [sp, #16 * 2]
	ldp	x25, x26, [sp, #16 * 3]
	ldp	x27, x28, [sp, #16 * 4]
	ldp	x29, x30, [sp, #16 * 5]
#if CONFIG_FPSIMD
	add	sp, sp, #160
#else
	add	sp, sp, #96
#endif
	ldr	x18, [sp], #16
	ret
END(uk_sched_ctx_switch_release)
