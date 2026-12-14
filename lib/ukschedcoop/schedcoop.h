/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#ifndef __UK_SCHEDCOOP_SCHEDCOOP_H__
#define __UK_SCHEDCOOP_SCHEDCOOP_H__

#include <uk/schedcoop.h>

/*
 * One per CPU, each under that CPU's run-queue lock
 * (uk_sched_cpu_lock()).  A thread sits on its home CPU's queues only.
 */
struct schedcoop_cpu {
	struct uk_thread_list run_queue;
	struct uk_thread_list sleep_queue;
	struct uk_thread *idle;
	__nsec idle_return_time;
	__nsec ts_prev_switch;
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

void schedcoop_thread_woken_isr(struct uk_sched *s, struct uk_thread *t);

/* Whether @t is what its home CPU runs: its own call to schedule()
 * decides whether to queue it again.
 */
static inline int schedcoop_is_current(struct uk_thread *t)
{
#if CONFIG_UKPLAT_SMP_SYNC
	return uk_pcpuvar_lval(t->cpu, __uk_sched_thread_current) == t;
#else
	return uk_thread_current() == t;
#endif
}

#endif /* __UK_SCHEDCOOP_SCHEDCOOP_H__ */
