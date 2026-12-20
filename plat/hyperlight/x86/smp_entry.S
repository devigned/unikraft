/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * AP entry and resume, and parking from the idle thread.
 *
 * The host enters with RSP = the start block's stack, RDI = vCPU index,
 * RSI = its argument, interrupts off, and CR4 without FSGSBASE.  Both
 * entries check 1 <= RDI < MAXCPU.  A resume entry clears any stale
 * sync-IPI flag, re-enrolls in smp_online, reads smp_gen after that
 * locked RMW, and flushes local translations (including PGE globals)
 * before calling C.  Both entries then set up CPU state, point GS
 * (and, for the CPL0 syscall entry, the swapgs base) at the CPU's
 * per-CPU copy, and call hl_smp_ap_main(id, arg, resumed).
 */
#include <uk/config.h>
#include <uk/asm.h>
#include <uk/arch/x86_64.h>
#include <uk/pcpuvar.h>
#include <hyperlight/smp.h>

#define MAXCPU		CONFIG_UKPLAT_CPU_MAXCOUNT

.macro AP_ENTRY name, resumed
.code64
.section .text
ENTRY(\name)
	cli
	testq	%rdi, %rdi
	jz	.Lbad_ap_\@
	cmpq	$MAXCPU, %rdi
	jae	.Lbad_ap_\@
.if \resumed
	/* Rejoin translation sync using fixed kernel symbols and scratch
	 * registers (%rax, %rcx, %rdx) only, preserving %rdi and %rsi:
	 * 1. Clear stale pre-park smp_cpu[id].pending before enrollment.
	 * 2. Enroll in smp_online with a locked RMW.
	 * 3. Load smp_gen after enrollment in the SC total order.
	 * 4. Flush local TLB (toggling CR4.PGE when set, else reloading
	 *    CR3) before any C pointer dereference or indirect call.
	 */
	movq	%rdi, %rcx
	shlq	$HL_SMP_CPU_SHIFT, %rcx
	leaq	smp_cpu(%rip), %rdx
	xorl	%eax, %eax
	xchgl	%eax, HL_SMP_CPU_PENDING_OFF(%rdx, %rcx)
	lock btsq %rdi, smp_online(%rip)
	movq	smp_gen(%rip), %rax
	movq	%cr4, %rdx
	testl	$HL_X86_CR4_PGE, %edx
	jz	.Lflush_cr3_\@
	movq	%rdx, %rcx
	andq	$~HL_X86_CR4_PGE, %rcx
	movq	%rcx, %cr4
	movq	%rdx, %cr4
	jmp	.Lflush_done_\@
.Lflush_cr3_\@:
	movq	%cr3, %rcx
	movq	%rcx, %cr3
.Lflush_done_\@:
	movq	%rdi, %rcx
	shlq	$6, %rcx
	leaq	smp_full_flush_seq(%rip), %rdx
	lock addq $1, (%rdx, %rcx)
.endif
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
.Lbad_ap_\@:
	ud2
END(\name)
.endm

AP_ENTRY hl_smp_ap_entry, 0
AP_ENTRY hl_smp_ap_resume, 1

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
