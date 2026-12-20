/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Costin Lupu <costin.lupu@cs.pub.ro>
 *          Simon Kuenzer <simon@unikraft.io>
 *
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 * Copyright (c) 2022, NEC Laboratories GmbH, NEC Corrporation.
 *                     All rights reserved.
 * Copyright (c) 2022, Unikraft GmbH. All rights reserved.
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

#ifndef __UK_SCHED_H__
#define __UK_SCHED_H__

#include <uk/alloc.h>
#include <uk/thread.h>
#include <uk/assert.h>
#include <uk/arch/types.h>
#include <uk/essentials.h>
#include <uk/lcpu.h>
#include <uk/plat/smp.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

struct uk_sched;

/*
 * CPUs the scheduler runs threads on.  With UKPLAT_SMP_SYNC every CPU
 * has its own run queue, guarded by its own lock; an idle CPU may steal
 * an unpinned, off-stack runnable thread in ascending CPU lock order.
 * Otherwise there is one CPU and the "lock" only disables interrupts.
 */
#if CONFIG_UKPLAT_SMP_SYNC
#define UK_SCHED_NCPU	CONFIG_UKPLAT_CPU_MAXCOUNT
#else
#define UK_SCHED_NCPU	1
#endif

static inline unsigned int uk_sched_cpu_idx(void)
{
#if CONFIG_UKPLAT_SMP_SYNC
	return ukplat_smp_idx();
#else
	return 0;
#endif
}

#if CONFIG_UKPLAT_SMP_SYNC
struct uk_sched_rq_lock_slot {
	uk_smp_lock_t lock;
} __align(64);
extern struct uk_sched_rq_lock_slot uk_sched_rq_lock[UK_SCHED_NCPU];
/* Guards every scheduler's thread_list; may precede one run-queue lock */
extern uk_smp_lock_t uk_sched_list_lock;
#endif

/*
 * Lock CPU @cpu's run queue, with interrupts off.  Lock order: a wait
 * queue, futex or other subsystem lock, then one run-queue lock; idle
 * work stealing takes two run-queue locks in strictly ascending CPU
 * order with no outer subsystem lock held.  Never allocate or free
 * under a run-queue lock.
 */
static inline unsigned long uk_sched_cpu_lock(unsigned int cpu __maybe_unused)
{
#if CONFIG_UKPLAT_SMP_SYNC
	return uk_smp_lock(&uk_sched_rq_lock[cpu].lock);
#else
	return uk_lcpu_save_irqf();
#endif
}

static inline void uk_sched_cpu_unlock(unsigned int cpu __maybe_unused,
				       unsigned long flags)
{
#if CONFIG_UKPLAT_SMP_SYNC
	uk_smp_unlock(&uk_sched_rq_lock[cpu].lock, flags);
#else
	uk_lcpu_restore_irqf(flags);
#endif
}

/*
 * Lock @t's current home CPU run queue, retrying if an idle peer stole
 * @t onto another CPU before the lock was acquired.
 */
static inline unsigned long uk_sched_thread_lock(struct uk_thread *t,
						 unsigned int *cpu_out)
{
#if CONFIG_UKPLAT_SMP_SYNC
	for (;;) {
		unsigned int cpu = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
		unsigned long flags = uk_sched_cpu_lock(cpu);

		if (likely(__atomic_load_n(&t->cpu, __ATOMIC_RELAXED) == cpu)) {
			*cpu_out = cpu;
			return flags;
		}
		uk_sched_cpu_unlock(cpu, flags);
	}
#else
	(void)t;
	*cpu_out = 0;
	return uk_sched_cpu_lock(0);
#endif
}

/*
 * Set, under the CPU's run-queue lock, while CPU @cpu idles away from
 * the guest; a wake that queues a thread there then kicks it.
 */
extern __u8 uk_sched_cpu_parked[UK_SCHED_NCPU];

/*
 * Whether a thread just queued on @cpu (its lock held) needs
 * ukplat_smp_kick(@cpu) once the lock is dropped.  CPU 0 polls a flag
 * the kick sets, so it always takes one.
 */
static inline int uk_sched_cpu_needs_kick(unsigned int cpu __maybe_unused)
{
#if CONFIG_UKPLAT_SMP_SYNC
	if (cpu == uk_sched_cpu_idx())
		return 0;
	return cpu == 0 ||
	       __atomic_load_n(&uk_sched_cpu_parked[cpu], __ATOMIC_SEQ_CST);
#else
	return 0;
#endif
}

/**
 * Let CPU @cpu take new threads (uk_sched_thread_add()): its scheduler
 * is running.  CPU 0 takes them from the start.
 */
void uk_sched_cpu_ready(unsigned int cpu);

/* Whether CPU @cpu takes new threads yet */
int uk_sched_cpu_is_ready(unsigned int cpu);

/* The next ready CPU in turn, for uk_sched_thread_add_cpu() */
unsigned int uk_sched_cpu_next(void);

/* Live threads placed on @cpu, idle thread excluded */
unsigned int uk_sched_cpu_nthreads(unsigned int cpu);

/* Live threads on all APs together, in one read */
unsigned int uk_sched_ap_nthreads(void);
#if CONFIG_UKPLAT_SMP_SYNC
int uk_sched_reaper_start(struct uk_sched *s);
#endif

static inline struct uk_sched *uk_sched_current(void)
{
	struct uk_thread *th = uk_thread_current();

	if (th)
		return th->sched;
	return NULL;
}

typedef void  (*uk_sched_yield_func_t)
		(struct uk_sched *s);

typedef int   (*uk_sched_thread_add_func_t)
		(struct uk_sched *s, struct uk_thread *t);
typedef void  (*uk_sched_thread_remove_func_t)
		(struct uk_sched *s, struct uk_thread *t);
typedef void  (*uk_sched_thread_blocked_func_t)
		(struct uk_sched *s, struct uk_thread *t);
typedef void  (*uk_sched_thread_woken_func_t)
		(struct uk_sched *s, struct uk_thread *t);

typedef const struct uk_thread * (*uk_sched_idle_thread_func_t)
		(struct uk_sched *s, unsigned int proc_id);
typedef unsigned int (*uk_sched_cpu_load_func_t)
		(struct uk_sched *s, unsigned int cpu);
typedef bool (*uk_sched_runq_empty_func_t)
		(struct uk_sched *s, unsigned int cpu);
typedef unsigned int (*uk_sched_assist_ap_func_t)
		(struct uk_sched *s, unsigned int cpu);
#if CONFIG_UKPLAT_SMP_SYNC
typedef bool (*uk_sched_cpu_runnable_func_t)
		(struct uk_sched *s, unsigned int cpu);
typedef int (*uk_sched_finish_migrate_func_t)
		(struct uk_sched *s, struct uk_thread *t,
		 unsigned int from_cpu, unsigned int to_cpu);
typedef int (*uk_sched_wake_place_func_t)
		(struct uk_sched *s, struct uk_thread *t,
		 int *kick_out, unsigned int *kick_cpu_out,
		 unsigned int *assist_out);
#endif

typedef int   (*uk_sched_start_t)(struct uk_sched *s, struct uk_thread *main);

#if CONFIG_LIBUKSCHED_STATS
struct uk_sched_stats {
	unsigned long sched_count;
	unsigned long yield_count;
	unsigned long next_count;
	unsigned long idle_count;
};
#endif /* CONFIG_LIBUKSCHED_STATS */

struct uk_sched {
	uk_sched_yield_func_t yield;

	uk_sched_thread_add_func_t      thread_add;
	uk_sched_thread_remove_func_t   thread_remove;
	uk_sched_thread_blocked_func_t  thread_blocked;
	uk_sched_thread_woken_func_t    thread_woken;
	uk_sched_thread_woken_func_t    thread_woken_isr;
	uk_sched_idle_thread_func_t     idle_thread;
	uk_sched_cpu_load_func_t        cpu_load;
	uk_sched_runq_empty_func_t      runq_empty;
	uk_sched_assist_ap_func_t       assist_ap;
#if CONFIG_UKPLAT_SMP_SYNC
	uk_sched_cpu_runnable_func_t    cpu_runnable;
	uk_sched_finish_migrate_func_t  finish_migrate;
	uk_sched_wake_place_func_t      wake_place;
#endif

	uk_sched_start_t sched_start;

	/* internal */
	bool is_started;
	struct uk_thread_list thread_list;
	/* Per CPU: threads that ended themselves there, freed there */
	struct uk_thread_list exited_threads[UK_SCHED_NCPU];
	bool collecting[UK_SCHED_NCPU]; /**< in uk_sched_thread_gc() */
	struct uk_alloc *a;       /**< default allocator for struct uk_thread */
	struct uk_alloc *a_stack; /**< default allocator for stacks */
	struct uk_alloc *a_auxstack; /**< default allocator for aux stacks */
	struct uk_alloc *a_uktls; /**< default allocator for TLS+ectx */
	struct uk_sched *next;
#if CONFIG_LIBUKSCHED_STATS
	__nsec start_time;
	struct uk_sched_stats stats;
#endif /* CONFIG_LIBUKSCHED_STATS */
};

/**
 * Release the current scheduler's threads that exited since it last
 * idled, as its idle thread would: until then they keep their stacks. A
 * thread made after another one exits without the CPU idling in between
 * (a shell running one command after another) would otherwise take new
 * stacks while the old ones pile up, and run the memory out with them.
 */
void uk_sched_thread_gc_current(void);

/* wrapper functions over scheduler callbacks */

static inline void uk_sched_yield(void)
{
	struct uk_sched *s;
	struct uk_thread *current = uk_thread_current();

	UK_ASSERT(current);

	s = current->sched;
	UK_ASSERT(s);
	s->yield(s);
}

static inline bool uk_sched_runq_empty_local(void)
{
	struct uk_sched *s = uk_sched_current();

	if (!s || !s->runq_empty)
		return true;
	return s->runq_empty(s, uk_sched_cpu_idx());
}

#if CONFIG_UKPLAT_SMP_SYNC
static inline bool uk_sched_cpu_has_runnable(struct uk_sched *s,
					     unsigned int cpu)
{
	return !s || !s->cpu_runnable || s->cpu_runnable(s, cpu);
}

#define UK_SCHED_MIGRATE_EXEC_FLAG	0x8000U
#define UK_SCHED_ONCPU_POST		8U

void uk_sched_migrate_self(unsigned int target_cpu);
void uk_sched_migrate_self_exec(unsigned int target_cpu);
int uk_sched_stage_migrate(struct uk_thread *prev, unsigned int from_cpu,
			   unsigned int to_cpu, bool reset_exec);
void uk_sched_post_switch(__u32 *prev_oncpu);
#else
static inline void uk_sched_migrate_self(unsigned int target_cpu __unused) {}
static inline void uk_sched_migrate_self_exec(unsigned int target_cpu __unused)
{
}
#endif

/* Places @t on CPU 0 */
int uk_sched_thread_add(struct uk_sched *s, struct uk_thread *t);

/**
 * As uk_sched_thread_add(), on CPU @cpu rather than the next one in
 * turn.  @cpu must be ready (uk_sched_cpu_ready()).
 */
int uk_sched_thread_add_cpu(struct uk_sched *s, struct uk_thread *t,
			    unsigned int cpu);

int uk_sched_thread_remove(struct uk_thread *t);

/* The two below: with t's home CPU locked (uk_sched_cpu_lock()) */
static inline void uk_sched_thread_blocked(struct uk_thread *t)
{
	struct uk_sched *s;

	UK_ASSERT(t);
	UK_ASSERT(t->sched);
	UK_ASSERT(!uk_thread_is_runnable(t));

	s = t->sched;
	s->thread_blocked(s, t);
}

static inline void uk_sched_thread_woken(struct uk_thread *t)
{

	struct uk_sched *s;

	UK_ASSERT(t);
	UK_ASSERT(t->sched);
	UK_ASSERT(uk_thread_is_runnable(t));

	s = t->sched;
	s->thread_woken(s, t);
}

/**
 * Returns the reference to the idle thread that is responsible for
 * the processing unit `proc_id`. Please note that `proc_id` is not
 * a logical core ID; it is a linear increasing number over the managed
 * logical cores by the scheduler instance `s`.
 * It is possible that a scheduler implementation does not operate with idle
 * threads and returns `NULL`.
 */
static inline const struct uk_thread *uk_sched_idle_thread(struct uk_sched *s,
							   unsigned int proc_id)
{
	UK_ASSERT(s);

	if (unlikely(!s->idle_thread))
		return NULL;

	return s->idle_thread(s, proc_id);
}

/**
 * Create a main thread from current context and call thread starter function
 */
int uk_sched_start(struct uk_sched *sched);

/**
 * Allocates a uk_thread and assigns it to a scheduler.
 * Similar to `uk_thread_create_fn0()`, general-purpose registers are reset
 * on thread start.
 *
 * @param s
 *   Reference to scheduler that will execute the thread after creation
 *   (required)
 * @param fn0
 *   Thread entry function (required)
 * @param stack_len
 *   Size of the thread stack. If set to 0, a default stack size is used
 *   for the stack allocation.
 * @param auxstack_len
 *   Size of the thread auxiliary stack. If set to 0, a default stack size is
 *   used for the stack allocation.
 * @param no_uktls
 *   If set, no memory is allocated for a TLS. Functions must not use
 *   any TLS variables.
 * @param no_ectx
 *   If set, no memory is allocated for saving/restoring extended CPU
 *   context state (e.g., floating point, vector registers). In such a
 *   case, no extended context is saved nor restored on thread switches.
 *   Executed functions must be ISR-safe.
 * @param name
 *   Optional name for the thread
 * @param priv
 *   Reference to external data that corresponds to this thread
 * @param dtor
 *   Destructor that is called when this thread is released
 * @return
 *   - (NULL): Allocation failed
 *   - Reference to created uk_thread
 */
struct uk_thread *uk_sched_thread_create_fn0(struct uk_sched *s,
					     uk_thread_fn0_t fn0,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor);

/**
 * Similar to `uk_sched_thread_create_fn0()` but with a thread function
 * accepting one argument
 */
struct uk_thread *uk_sched_thread_create_fn1(struct uk_sched *s,
					     uk_thread_fn1_t fn1,
					     void *argp,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor);

/**
 * Similar to `uk_sched_thread_create_fn0()` but with a thread function
 * accepting two arguments
 */
struct uk_thread *uk_sched_thread_create_fn2(struct uk_sched *s,
					     uk_thread_fn2_t fn2,
					     void *argp0, void *argp1,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor);

/* Shortcut for creating a thread with default settings */
#define uk_sched_thread_create(s, fn1, argp, name)		\
	uk_sched_thread_create_fn1((s), (fn1), (void *) (argp),	\
				   0x0, 0x0, false, false,	\
				   (name), NULL, NULL)

/* The thread list changes on every CPU: walk it only where no other
 * CPU runs threads (uk_sched_dumpk_threads()).
 */
#define uk_sched_foreach_thread(sched, itr)				\
	UK_TAILQ_FOREACH((itr), &(sched)->thread_list, thread_list)
#define uk_sched_foreach_thread_safe(sched, itr, tmp)			\
	UK_TAILQ_FOREACH_SAFE((itr), &(sched)->thread_list, thread_list, (tmp))

void uk_sched_dumpk_threads(int klvl, struct uk_sched *s);

void uk_sched_thread_sleep(__nsec nsec);

/* Exits the current thread context */
void uk_sched_thread_exit(void) __noreturn;

/* Exits the current thread and runs the given routine when releasing the
 * thread from garbage collection context.
 */
void uk_sched_thread_exit2(uk_thread_gc_t gc_fn, void *gc_argp) __noreturn;

/* Terminates another thread */
void uk_sched_thread_terminate(struct uk_thread *thread);

#ifdef __cplusplus
}
#endif

#endif /* __UK_SCHED_H__ */
