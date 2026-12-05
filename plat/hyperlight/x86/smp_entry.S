/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * AP entry and resume, and parking from the idle thread.
 *
 * The host enters with RSP = the start block's stack, RDI = vCPU index,
 * RSI = its argument, interrupts off, and CR4 without FSGSBASE.  Both
 * entries set up what a fresh vCPU lacks, point GS (and, for the CPL0
 * syscall entry, the swapgs base) at the CPU's per-CPU copy, and call
 * hl_smp_ap_main(id, arg, resumed).
 */
#include <uk/config.h>
#include <uk/asm.h>
#include <uk/arch/x86_64.h>
#include <uk/pcpuvar.h>
#ifdef CONFIG_HYPERLIGHT_PTBOOT
#include <hyperlight/ptboot_asm.h>
#endif

.macro AP_ENTRY name, resumed
.code64
.section .text
ENTRY(\name)
	cli
#ifdef CONFIG_HYPERLIGHT_PTBOOT
	movq %rdi, %r10
	movq %rsi, %r11
	ptboot_gate \resumed
	ptboot_mode
	movzwl 16(%rdi), %eax
	cmpq %rax, %r10
	jae hl_ptboot_bad_mode
	testq %r10, %r10
	jz hl_ptboot_bad_mode
	cmpl $1, hl_ptboot_ready(%rip)
	jne hl_ptboot_bad_mode
	rdtscp
	cmpl %ecx, %r10d
	jne hl_ptboot_bad_mode
.if \resumed
	ptboot_restore_gate
.endif
	movq %r10, %rdi
	movq %r11, %rsi
#endif
	movq	%cr4, %rax
	orq	$(UK_ARCH_X86_64_CR4_OSFXSR | UK_ARCH_X86_64_CR4_OSXMMEXCPT | UK_ARCH_X86_64_CR4_FSGSBASE), %rax
	movq	%rax, %cr4
	fninit
	pushq	$0x1f80
	ldmxcsr	(%rsp)
	addq	$8, %rsp
	uk_pcpuvar_x86_64_gsval	%rax, %rdi
	wrgsbase %rax
#if CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL
	/* The base the syscall entry swaps in: this CPU's too */
	swapgs
	wrgsbase %rax
	swapgs
#endif
	andq	$~0xf, %rsp
	xorl	%ebp, %ebp
	movq	$\resumed, %rdx
	call	hl_smp_ap_main
	ud2
END(\name)
.endm

#ifdef CONFIG_HYPERLIGHT_PTBOOT
AP_ENTRY hl_ptboot_ap_start, 0
AP_ENTRY hl_ptboot_ap_return, 1
#else
AP_ENTRY hl_smp_ap_entry, 0
AP_ENTRY hl_smp_ap_resume, 1
#endif

#if CONFIG_HYPERLIGHT_SMP_SCHED
/*
 * hl_smp_park_switch(saved_sp, stack, deadline_ns): save the callee-saved
 * registers and the stack pointer in *saved_sp, then park from @stack.
 * Interrupts are off.  The resume entry comes back through
 * hl_smp_park_return(saved_sp), which returns from here.
 */
ENTRY(hl_smp_park_switch)
	pushq	%rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, (%rdi)
	movq	%rsi, %rsp
	xorl	%ebp, %ebp
	movq	%rdx, %rdi
	call	hl_smp_park
	ud2
END(hl_smp_park_switch)

ENTRY(hl_smp_park_return)
	movq	%rdi, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	ret
END(hl_smp_park_return)
#endif
