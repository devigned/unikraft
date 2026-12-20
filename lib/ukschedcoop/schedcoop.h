/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#ifndef __UK_SCHEDCOOP_SCHEDCOOP_H__
#define __UK_SCHEDCOOP_SCHEDCOOP_H__

#include <uk/plat/time.h>
#include <uk/schedcoop.h>

/*
 * One per CPU, each under that CPU's run-queue lock
 * (uk_sched_cpu_lock()).  An idle CPU may steal an unpinned, off-stack
 * runnable thread under ascending dual CPU locks.
 */
struct schedcoop_cpu {
	struct uk_thread_list run_queue;
	struct uk_thread_list sleep_queue;
	struct uk_thread *idle;
	__nsec idle_return_time;
	__nsec ts_prev_switch;
	__nsec rq_head_since;
	unsigned int rq_len;
	unsigned int rq_stealable;
	unsigned int active_nonidle;
	unsigned int dispatch_seq;
	unsigned int last_spin_seq;
	unsigned int has_spun;
} __align(64);

struct schedcoop {
	struct uk_sched sched;
	struct schedcoop_cpu cpu[UK_SCHED_NCPU];

	struct uk_thread idle;	/* CPU 0's */
};

static inline struct schedcoop *uksched2schedcoop(struct uk_sched *s)
{
	UK_ASSERT(s);

	return __containerof(s, struct schedcoop, sched);
}

static inline void schedcoop_rq_add(struct schedcoop_cpu *q,
				    struct uk_thread *t)
{
	__nsec now = 0;

	UK_ASSERT(!(uk_thread_flags(t) & UK_THREADF_INRQ));
	UK_TAILQ_INSERT_TAIL(&q->run_queue, t, queue);
	uk_thread_flags_set(t, UK_THREADF_INRQ);
	if (!uk_thread_is_pinned(t)) {
#if CONFIG_UKPLAT_SMP_SYNC
		now = ukplat_monotonic_clock();
		__atomic_store_n(&t->rq_since, now, __ATOMIC_RELAXED);
		if (q->rq_stealable == 0)
			__atomic_store_n(&q->rq_head_since, now,
					 __ATOMIC_RELAXED);
#endif
		__atomic_store_n(&q->rq_len, q->rq_len + 1, __ATOMIC_RELEASE);
		__atomic_store_n(&q->rq_stealable, q->rq_stealable + 1,
				 __ATOMIC_SEQ_CST);
	} else {
		(void)now;
		__atomic_store_n(&q->rq_len, q->rq_len + 1, __ATOMIC_RELEASE);
	}
}

static inline void schedcoop_rq_del(struct schedcoop_cpu *q,
				    struct uk_thread *t)
{
	if (uk_thread_flags(t) & UK_THREADF_INRQ) {
		UK_TAILQ_REMOVE(&q->run_queue, t, queue);
		uk_thread_flags_clear(t, UK_THREADF_INRQ);
		UK_ASSERT(q->rq_len > 0);
		__atomic_store_n(&q->rq_len, q->rq_len - 1, __ATOMIC_RELEASE);
		if (!uk_thread_is_pinned(t)) {
			UK_ASSERT(q->rq_stealable > 0);
			__atomic_store_n(&q->rq_stealable, q->rq_stealable - 1,
					 __ATOMIC_RELAXED);
#if CONFIG_UKPLAT_SMP_SYNC
			if (q->rq_stealable == 0) {
				__atomic_store_n(&q->rq_head_since, 0,
						 __ATOMIC_RELAXED);
			} else {
				struct uk_thread *it;

				UK_TAILQ_FOREACH(it, &q->run_queue, queue) {
					if (!uk_thread_is_pinned(it)) {
						__atomic_store_n(
							&q->rq_head_since,
							it->rq_since,
							__ATOMIC_RELAXED);
						break;
					}
				}
			}
#endif
		}
	}
}

void schedcoop_thread_woken_isr(struct uk_sched *s, struct uk_thread *t);

/* Whether @t is what its home CPU runs: its own call to schedule()
 * decides whether to queue it again.
 */
static inline int schedcoop_is_current(struct uk_thread *t)
{
#if CONFIG_UKPLAT_SMP_SYNC
	unsigned int cpu = __atomic_load_n(&t->cpu, __ATOMIC_RELAXED);

	return uk_pcpuvar_lval(cpu, __uk_sched_thread_current) == t;
#else
	return uk_thread_current() == t;
#endif
}

#endif /* __UK_SCHEDCOOP_SCHEDCOOP_H__ */
