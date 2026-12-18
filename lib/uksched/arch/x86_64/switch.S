/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uk_sched_ctx_switch_release(prev, next, prev_oncpu)
 *
 * As ukarch_ctx_switch(), then, once on next's stack, store 0 to
 * *prev_oncpu.  From that store another CPU may free prev and its
 * stack: nothing here touches either after it.  x86 stores are ordered,
 * so the saved SP and IP are visible before it.  The same store serves
 * a next that resumes and a next that runs for the first time: both
 * are entered through its saved IP.
 */
#include <uk/config.h>
#include <uk/asm.h>
#include <uk/arch/ctx.h>

ENTRY(uk_sched_ctx_switch_release)
	pushq %rbp
	pushq %rbx
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	movq %rsp, UKARCH_CTX_OFFSETOF_SP(%rdi)
	lea .Lresume(%rip), %rbx
	movq %rbx, UKARCH_CTX_OFFSETOF_IP(%rdi)
	movq UKARCH_CTX_OFFSETOF_SP(%rsi), %rsp
	movl $1, %eax
	xorl %ecx, %ecx
	lock cmpxchgl %ecx, (%rdx)
	jne .Lslow_oncpu
	pushq UKARCH_CTX_OFFSETOF_IP(%rsi)
	ret

.Lslow_oncpu:
	pushq UKARCH_CTX_OFFSETOF_IP(%rsi)
	pushq %rbp
	movq %rsp, %rbp
	andq $-16, %rsp
	movq %rdx, %rdi
	call uk_sched_post_switch
	movq %rbp, %rsp
	popq %rbp
	ret

.Lresume:
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbx
	popq %rbp
	ret
END(uk_sched_ctx_switch_release)
