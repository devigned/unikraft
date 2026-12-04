/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * AP entry and resume (CONFIG_HYPERLIGHT_SMP_TEST).
 *
 * The host enters with RSP = the start block's stack, RDI = vCPU index,
 * RSI = its argument, interrupts off, and CR4 without FSGSBASE.  Both
 * entries set up what a fresh vCPU lacks, point GS at the CPU's per-CPU
 * copy, and call hl_smp_ap_main(id, arg, resumed).
 */
#include <uk/config.h>
#include <uk/asm.h>
#include <uk/arch/x86_64.h>
#include <uk/pcpuvar.h>

.macro AP_ENTRY name, resumed
.code64
.section .text
ENTRY(\name)
	cli
	movq	%cr4, %rax
	orq	$(UK_ARCH_X86_64_CR4_OSFXSR | UK_ARCH_X86_64_CR4_OSXMMEXCPT | UK_ARCH_X86_64_CR4_FSGSBASE), %rax
	movq	%rax, %cr4
	fninit
	pushq	$0x1f80
	ldmxcsr	(%rsp)
	addq	$8, %rsp
	uk_pcpuvar_x86_64_gsval	%rax, %rdi
	wrgsbase %rax
	andq	$~0xf, %rsp
	xorl	%ebp, %ebp
	movq	$\resumed, %rdx
	call	hl_smp_ap_main
	ud2
END(\name)
.endm

AP_ENTRY hl_smp_ap_entry, 0
AP_ENTRY hl_smp_ap_resume, 1
