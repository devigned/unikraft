/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2021 Karlsruhe Institute of Technology (KIT).
 *               All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */
#ifndef __UKARCH_SPINLOCK_H__
#error Do not include this header directly
#endif

#include <uk/arch/types.h>

/*
 * Ticket lock.  A CPU takes a ticket by atomically incrementing `next'
 * and owns the lock when `owner' equals its ticket; unlock increments
 * `owner'.  Waiters are served in arrival order.
 *
 * Ordering: the locked xadd/cmpxchg that takes the ticket is a full
 * barrier, and x86-TSO does not move later loads or stores above the
 * load that sees `owner' equal the ticket, so the critical section
 * cannot leak above the acquire.  Unlock is a plain store; x86-TSO does
 * not move earlier loads or stores below a later store, so it releases.
 * Every asm carries a "memory" clobber so the compiler cannot move
 * accesses across the lock either.
 *
 * Both 16-bit halves share one 32-bit word so trylock can test and take
 * a ticket with a single cmpxchg.  16 bits hold more waiters than
 * UKPLAT_CPU_MAXCOUNT allows.
 */
struct __spinlock {
	union {
		volatile __u32 val;
		struct {
			volatile __u16 owner;
			volatile __u16 next;
		};
	};
};

#define UKARCH_SPINLOCK_INITIALIZER() { { 0 } }

static inline void ukarch_spin_init(struct __spinlock *lock)
{
	lock->val = 0;
	__asm__ __volatile__("" ::: "memory");
}

static inline void ukarch_spin_lock(struct __spinlock *lock)
{
	__u32 t = 1U << 16;
	__u16 ticket, owner;

	__asm__ __volatile__("lock; xaddl %0, %1"
			     : "+r" (t), "+m" (lock->val)
			     :
			     : "memory", "cc");
	ticket = (__u16)(t >> 16);
	owner = (__u16)t;
	while (owner != ticket) {
		__asm__ __volatile__("pause" ::: "memory");
		owner = lock->owner;
	}
	__asm__ __volatile__("" ::: "memory");
}

static inline void ukarch_spin_unlock(struct __spinlock *lock)
{
	__asm__ __volatile__("" ::: "memory");
	lock->owner = (__u16)(lock->owner + 1);
	__asm__ __volatile__("" ::: "memory");
}

static inline int ukarch_spin_trylock(struct __spinlock *lock)
{
	__u32 old, new;
	__u8 ok;

	old = lock->val;
	if ((__u16)old != (__u16)(old >> 16))
		return 0;
	new = old + (1U << 16);
	__asm__ __volatile__("lock; cmpxchgl %3, %1\n\t"
			     "sete %0"
			     : "=q" (ok), "+m" (lock->val), "+a" (old)
			     : "r" (new)
			     : "memory", "cc");
	return ok;
}

static inline int ukarch_spin_is_locked(struct __spinlock *lock)
{
	__u32 v = lock->val;

	return (__u16)v != (__u16)(v >> 16);
}
