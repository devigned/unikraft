/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * AP entry, warm resume, and idle parking on arm64.
 *
 * The host sets TPIDRRO_EL0 = vCPU index, SP = start_block.sp, x0 = id,
 * x1 = arg, and enters at EL1 with interrupts masked.
 *
 * hl_smp_ap_resume + 0 flushes local TLB entries (dsb ish; tlbi vmalle1;
 * dsb ish; isb) before setting up EL1 state; hl_smp_ap_resume + 4 skips
 * the local flush when the host kept the vCPU's TLB coherent across the
 * park.  Both validate 1 <= id < MAXCPU and id == TPIDRRO_EL0, configure
 * SPSel = 1, SP, VBAR_EL1, TCR_EL1.EPD1, MAIR_EL1, CPACR_EL1.FPEN,
 * CONTEXTIDR_EL1, and TPIDR_EL1 = _uk_pcpuvar_base + id * tmpl_size,
 * then enter hl_smp_ap_main(id, arg, resumed).
 */
#include <uk/config.h>
#include <uk/asm.h>
#include <uk/arch/arm64.h>
#include <uk/asm/lcpu.h>
#include <uk/pcpuvar.h>

#define MAXCPU		CONFIG_UKPLAT_CPU_MAXCOUNT
#define HL_MAIR_EL1	((MAIR_INIT_ATTR & ~0xff) | MAIR_NORMAL_WB)

.macro AP_SETUP resumed
	msr	daifset, #0xf
.if \resumed
	cbnz	x0, .Lhave_id_\@
	mrs	x0, tpidrro_el0
.Lhave_id_\@:
.endif
	cbz	x0, .Lbad_ap_\@
	cmp	x0, #MAXCPU
	b.hs	.Lbad_ap_\@
	mrs	x9, tpidrro_el0
	cmp	x0, x9
	b.ne	.Lbad_ap_\@

	mov	x9, sp
	msr	spsel, #1
	bic	x9, x9, #0xf
	mov	sp, x9

	adrp	x9, vector_table
	add	x9, x9, #:lo12:vector_table
	msr	vbar_el1, x9

	mrs	x9, tcr_el1
	orr	x9, x9, #UK_ARCH_ARM64_TCR_EL1_EPD1_BIT
	msr	tcr_el1, x9

	ldr	x9, =HL_MAIR_EL1
	msr	mair_el1, x9

	mrs	x9, cpacr_el1
	orr	x9, x9, #(3 << 20)
	msr	cpacr_el1, x9

	msr	contextidr_el1, xzr

	adrp	x9, _uk_pcpuvar_base
	add	x9, x9, #:lo12:_uk_pcpuvar_base
	ldr	x10, =_uk_pcpuvar_tmpl_size
	madd	x9, x0, x10, x9
	msr	tpidr_el1, x9
	isb

	mov	x29, xzr
	mov	x30, xzr
	mov	x2, #\resumed
	b	hl_smp_ap_main
.Lbad_ap_\@:
	brk	#1
.endm

.section .text
.balign 4
ENTRY(hl_smp_ap_entry)
	AP_SETUP 0
END(hl_smp_ap_entry)

.section .text
.balign 4
ENTRY(hl_smp_ap_resume)
	b	.Lresume_flush		/* +0: flush local TLB, then resume */
.Lresume_noflush:			/* +4: skip local TLB flush */
	AP_SETUP 1
.Lresume_flush:
	dsb	ish
	tlbi	vmalle1
	dsb	ish
	isb
	mrs	x9, tpidrro_el0
	cmp	x9, #MAXCPU
	b.hs	.Lresume_noflush
	adrp	x10, smp_full_flush_seq
	add	x10, x10, #:lo12:smp_full_flush_seq
	add	x10, x10, x9, lsl #6
1:	ldxr	x11, [x10]
	add	x11, x11, #1
	stlxr	w12, x11, [x10]
	cbnz	w12, 1b
	dmb	ish
	b	.Lresume_noflush
END(hl_smp_ap_resume)

#if CONFIG_HYPERLIGHT_SMP_SCHED
/*
 * hl_smp_park_switch(saved_sp, stack, deadline_ns): save callee-saved
 * GPR and SIMD registers onto the idle stack, store SP in *saved_sp,
 * switch onto @stack, and call hl_smp_park(deadline_ns).  Interrupts
 * are masked by the caller.
 */
ENTRY(hl_smp_park_switch)
	str	x18, [sp, #-16]!
	sub	sp, sp, #160
	stp	x19, x20, [sp, #16 * 0]
	stp	x21, x22, [sp, #16 * 1]
	stp	x23, x24, [sp, #16 * 2]
	stp	x25, x26, [sp, #16 * 3]
	stp	x27, x28, [sp, #16 * 4]
	stp	x29, x30, [sp, #16 * 5]
	stp	d8,  d9,  [sp, #16 * 6]
	stp	d10, d11, [sp, #16 * 7]
	stp	d12, d13, [sp, #16 * 8]
	stp	d14, d15, [sp, #16 * 9]

	mov	x9, sp
	str	x9, [x0]
	bic	x1, x1, #0xf
	mov	sp, x1
	mov	x29, xzr
	mov	x30, xzr
	mov	x0, x2
	bl	hl_smp_park
	brk	#1
END(hl_smp_park_switch)

ENTRY(hl_smp_park_return)
	mov	sp, x0
	ldp	d14, d15, [sp, #16 * 9]
	ldp	d12, d13, [sp, #16 * 8]
	ldp	d10, d11, [sp, #16 * 7]
	ldp	d8,  d9,  [sp, #16 * 6]
	ldp	x29, x30, [sp, #16 * 5]
	ldp	x27, x28, [sp, #16 * 4]
	ldp	x25, x26, [sp, #16 * 3]
	ldp	x23, x24, [sp, #16 * 2]
	ldp	x21, x22, [sp, #16 * 1]
	ldp	x19, x20, [sp, #16 * 0]
	add	sp, sp, #160
	ldr	x18, [sp], #16
	ret
END(hl_smp_park_return)
#endif
