/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Cross-CPU synchronisation the memory code needs when several CPUs
 * share one address space.
 *
 * A platform that runs more than one CPU in an address space selects
 * UKPLAT_SMP_SYNC and provides the functions below.  Elsewhere they
 * are inline no-ops, and the locks built on them are empty, so a
 * single-CPU kernel compiles to what it was.
 *
 * ukplat_smp_sync() is the one primitive.  It returns after every
 * other CPU running in the guest has executed a full memory barrier
 * and discarded its translations (and paging-structure caches), or has
 * left the guest.  A CPU leaves the guest only with its translations
 * discarded on return, so a page-table change made before the call is
 * seen by every CPU after it: frames unmapped before the call can be
 * reused after it.
 *
 * A CPU waiting with interrupts off for something another CPU holds
 * must call ukplat_smp_poll() as it waits: the holder may be in
 * ukplat_smp_sync(), waiting for it.  uk_smp_lock() does so.
 */
#ifndef __UKPLAT_SMP_H__
#define __UKPLAT_SMP_H__

#include <uk/config.h>
#include <uk/essentials.h>
#include <uk/arch/types.h>
#include <uk/arch/time.h>

#ifdef __cplusplus
extern "C" {
#endif

struct uk_pagetable;

#if CONFIG_UKPLAT_SMP_SYNC
#include <uk/arch/spinlock.h>
#include <uk/plat/pal/except.h>

/* Index of the current CPU, from any context */
unsigned int ukplat_smp_idx(void);

/* CPUs the host provides, and the mask of those started */
unsigned int ukplat_smp_count(void);
__u64 ukplat_smp_online(void);

/* See above */
void ukplat_smp_sync(void);
void ukplat_smp_sync_range(__u64 cpumask, __vaddr_t va_start,
			   unsigned long nr_pages, int full_flush);
void ukplat_smp_poll(void);
void ukplat_smp_poll_cpu(unsigned int me);
__u64 ukplat_smp_full_flush_seq(unsigned int cpu);
__u64 ukplat_smp_full_flush_leave_seq(unsigned int cpu);
void ukplat_smp_note_local_full_flush(unsigned int cpu);
void ukplat_smp_flush_local(void);
#if !defined(__aarch64__)
void ukplat_smp_spin_hint(unsigned int me, unsigned long spins);
#endif

/*
 * Make CPU @cpu look at its run queue: a thread was queued there.  CPU 0
 * stops waiting for its deadline; a parked CPU comes back.
 */
void ukplat_smp_kick(unsigned int cpu);

/*
 * Leave the guest from an application processor until @until
 * (monotonic ns; 0 for no deadline) or a kick.  Returns on this CPU,
 * on the caller's stack, with its interrupt state.  It may return
 * early.
 */
void ukplat_smp_idle(__nsec until);

/* Non-zero if @pt or its physical root is bound to any started AP */
int ukplat_smp_pt_bound(const struct uk_pagetable *pt);

#if defined(__aarch64__)
typedef struct {
	__u32 next;
	__u32 owner;
} uk_smp_lock_t;
#define UK_SMP_LOCK_INITIALIZER()	{ 0, 0 }

static inline unsigned long uk_smp_lock(uk_smp_lock_t *l)
{
	unsigned long flags = uk_pal_save_irqf();
	__u32 ticket = __atomic_fetch_add(&l->next, 1, __ATOMIC_ACQUIRE);

	if (unlikely(__atomic_load_n(&l->owner, __ATOMIC_ACQUIRE) != ticket)) {
		__asm__ __volatile__("sevl" ::: "memory");
		do {
			__asm__ __volatile__("wfe" ::: "memory");
		} while (__atomic_load_n(&l->owner, __ATOMIC_ACQUIRE) !=
			 ticket);
	}
	return flags;
}

static inline void uk_smp_unlock(uk_smp_lock_t *l, unsigned long flags)
{
	__u32 next = __atomic_load_n(&l->owner, __ATOMIC_RELAXED) + 1;

	__atomic_store_n(&l->owner, next, __ATOMIC_RELEASE);
	__asm__ __volatile__("sev" ::: "memory");
	uk_pal_restore_irqf(flags);
}
#else /* !__aarch64__ */
typedef __spinlock uk_smp_lock_t;
#define UK_SMP_LOCK_INITIALIZER()	UKARCH_SPINLOCK_INITIALIZER()

static inline void uk_smp_spin_lock_raw(struct __spinlock *l)
{
	__u32 t = 1U << 16;
	__u16 ticket, owner;

	__asm__ __volatile__("lock; xaddl %0, %1"
			     : "+r" (t), "+m" (l->val)
			     :
			     : "memory", "cc");
	ticket = (__u16)(t >> 16);
	owner = (__u16)t;
	if (unlikely(owner != ticket)) {
		unsigned int me = ukplat_smp_idx();
		unsigned long spins = 0;

		do {
			ukplat_smp_poll_cpu(me);
			__asm__ __volatile__("pause" ::: "memory");
			if (unlikely((++spins & 0xffUL) == 0))
				ukplat_smp_spin_hint(me, spins);
			owner = l->owner;
		} while (owner != ticket);
	}
	__asm__ __volatile__("" ::: "memory");
}

static inline unsigned long uk_smp_lock(uk_smp_lock_t *l)
{
	unsigned long flags = uk_pal_save_irqf();

	uk_smp_spin_lock_raw(l);
	return flags;
}

static inline void uk_smp_unlock(uk_smp_lock_t *l, unsigned long flags)
{
	ukarch_spin_unlock(l);
	uk_pal_restore_irqf(flags);
}
#endif /* !__aarch64__ */

#else /* !CONFIG_UKPLAT_SMP_SYNC */

static inline unsigned int ukplat_smp_idx(void) { return 0; }
static inline unsigned int ukplat_smp_count(void) { return 1; }
static inline __u64 ukplat_smp_online(void) { return 1; }
static inline void ukplat_smp_sync(void) {}
static inline void ukplat_smp_sync_range(__u64 cpumask __unused,
					 __vaddr_t va_start __unused,
					 unsigned long nr_pages __unused,
					 int full_flush __unused)
{
}
static inline void ukplat_smp_poll(void) {}
static inline void ukplat_smp_poll_cpu(unsigned int me __unused) {}
static inline __u64 ukplat_smp_full_flush_seq(unsigned int cpu __unused)
{
	return 0;
}
static inline void ukplat_smp_note_local_full_flush(unsigned int cpu __unused)
{
}
static inline void ukplat_smp_flush_local(void) {}
static inline void ukplat_smp_kick(unsigned int cpu __unused) {}
static inline int ukplat_smp_pt_bound(const struct uk_pagetable *pt __unused)
{
	return 0;
}

typedef struct { } uk_smp_lock_t;
#define UK_SMP_LOCK_INITIALIZER()	{ }

static inline unsigned long uk_smp_lock(uk_smp_lock_t *l __unused)
{
	return 0;
}

static inline void uk_smp_unlock(uk_smp_lock_t *l __unused,
				 unsigned long flags __unused)
{
}

#endif /* !CONFIG_UKPLAT_SMP_SYNC */

#ifdef __cplusplus
}
#endif

#endif /* __UKPLAT_SMP_H__ */
