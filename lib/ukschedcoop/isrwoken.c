/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#include "schedcoop.h"

/* With t's home CPU locked */
void schedcoop_thread_woken_isr(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop_cpu *q = &uksched2schedcoop(s)->cpu[t->cpu];
	__u32 f = uk_thread_flags(t);

	UK_ASSERT(uk_lcpu_irqs_disabled());

	if (f & UK_THREADF_INSQ) {
		UK_TAILQ_REMOVE(&q->sleep_queue, t, queue);
		uk_thread_flags_clear(t, UK_THREADF_INSQ);
	}
	if ((f & (UK_THREADF_STOP | UK_THREADF_INRQ)) ||
	    !uk_thread_is_runnable(t) || schedcoop_is_current(t))
		return;
	UK_TAILQ_INSERT_TAIL(&q->run_queue, t, queue);
	uk_thread_flags_set(t, UK_THREADF_INRQ);
}
