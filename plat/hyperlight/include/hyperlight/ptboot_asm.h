/* SPDX-License-Identifier: BSD-3-Clause */
#include <hyperlight/ptboot.h>

/* Incoming RSP is independently admitted. Leave the gate above the
 * working stack until the PAL installs its own, or restore the live
 * instance's descriptor tables after a dispatch/park-return check.
 * No segment cache, FS/GS base, or task register is changed here.
 */
.macro ptboot_gate save=0
	andq $-16, %rsp
	subq $576, %rsp
.if \save
	sgdt 544(%rsp)
	sidt 560(%rsp)
.endif
	movq $0, 512(%rsp)
	movabs $0x00af9b000000ffff, %rax
	movq %rax, 520(%rsp)
	movw $15, 528(%rsp)
	leaq 512(%rsp), %rax
	movq %rax, 530(%rsp)
	lgdt 528(%rsp)
	/* All architectural exceptions terminate; none retries or needs to
	 * distinguish frames with and without an error code.
	 */
	leaq hl_ptboot_early_pf(%rip), %rax
	movq %rax, %rsi
	movq %rax, %rdx
	shrq $16, %rsi
	shrq $32, %rdx
	movq %rsp, %rdi
	cld
	movl $32, %ecx
1:	movw %ax, (%rdi)
	movw $8, 2(%rdi)
	movw $0x8e00, 4(%rdi)
	movw %si, 6(%rdi)
	movq %rdx, 8(%rdi)
	addq $16, %rdi
	decl %ecx
	jnz 1b
	movw $511, 528(%rsp)
	movq %rsp, 530(%rsp)
	lidt 528(%rsp)
.endm

.macro ptboot_restore_gate
	lgdt 544(%rsp)
	lidt 560(%rsp)
	addq $576, %rsp
.endm

/* Use only pinned stack/descriptor and instructions allowed at entry.
 * NXE and LMA are host preconditions; executing 64-bit code with the
 * required NX mappings exercises both. No additional MSR access.
 */
.macro ptboot_mode cold_bsp=0
	movq %cr0, %rax
	movl %eax, %eax
	andl $0x80010001, %eax
	cmpl $0x80010001, %eax
	jne hl_ptboot_bad_mode
	movq %cr4, %rax
	andl $0x21020, %eax /* PCIDE, LA57, PAE */
	cmpl $0x20, %eax
	jne hl_ptboot_bad_mode
	leaq hl_ptboot_locator(%rip), %rdi
.if !\cold_bsp
	/* The BSP already validated this sealed record. */
	movq %cr3, %rax
	cmpq 80(%rdi), %rax
	jne hl_ptboot_bad_mode
.endif
.endm
