/* SPDX-License-Identifier: MIT */
/*
 * Authors: Grzegorz Milos
 *          Robert Kaiser
 *          Costin Lupu <costin.lupu@cs.pub.ro>
 *
 * Copyright (c) 2005, Intel Research Cambridge
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
/*
 * The scheduler is non-preemptive (cooperative), and schedules according
 * to Round Robin algorithm.
 */
#include <uk/plat/config.h>
#include <uk/lcpu.h>
#include <uk/plat/memory.h>
#include <uk/plat/time.h>
#include <uk/sched_impl.h>
#include <uk/schedcoop.h>
#include <uk/essentials.h>
#include "schedcoop.h"

static inline struct schedcoop_cpu *schedcoop_cpu(struct schedcoop *c,
						 unsigned int cpu)
{
	UK_ASSERT(cpu < UK_SCHED_NCPU);
	return &c->cpu[cpu];
}

static void rq_del(struct schedcoop_cpu *q, struct uk_thread *t)
{
	if (uk_thread_flags(t) & UK_THREADF_INRQ) {
		UK_TAILQ_REMOVE(&q->run_queue, t, queue);
		uk_thread_flags_clear(t, UK_THREADF_INRQ);
	}
}

static void sq_del(struct schedcoop_cpu *q, struct uk_thread *t)
{
	if (uk_thread_flags(t) & UK_THREADF_INSQ) {
		UK_TAILQ_REMOVE(&q->sleep_queue, t, queue);
		uk_thread_flags_clear(t, UK_THREADF_INSQ);
	}
}

/*
 * Wake sleepers whose time has come; return the earliest time still to
 * come, or 0.  With the CPU locked.
 */
static __snsec schedcoop_wake_expired(struct schedcoop *c,
				      struct schedcoop_cpu *q, __snsec now)
{
	struct uk_thread *thread, *tmp;
	__snsec min_wakeup_time = 0;

	UK_TAILQ_FOREACH_SAFE(thread, &q->sleep_queue, queue, tmp) {
		if (likely(thread->wakeup_time)) {
			if (thread->wakeup_time <= now) {
				uk_thread_set_runnable(thread);
				schedcoop_thread_woken_isr(&c->sched, thread);
				thread->wakeup_time = 0LL;
			} else if (!min_wakeup_time
				 || thread->wakeup_time < min_wakeup_time)
				min_wakeup_time = thread->wakeup_time;
		}
	}
	return min_wakeup_time;
}

static void schedcoop_schedule(struct uk_sched *s)
{
	struct schedcoop *c = uksched2schedcoop(s);
	unsigned int cpu = uk_sched_cpu_idx();
	struct schedcoop_cpu *q = schedcoop_cpu(c, cpu);
	struct uk_thread *prev, *next;
	__snsec now, min_wakeup_time;
	unsigned long flags;
	int keep;

	if (unlikely(uk_lcpu_irqs_disabled()))
		UK_CRASH("Must not call %s with IRQs disabled\n", __func__);

	now = ukplat_monotonic_clock();
	prev = uk_thread_current();
	flags = uk_sched_cpu_lock(cpu);

	/* Update execution time of current thread */
	prev->exec_time += now - q->ts_prev_switch;
	q->ts_prev_switch = now;

	/* Examine all sleeping threads.
	 * Wake up expired ones and find the time when the next timeout expires.
	 */
	min_wakeup_time = schedcoop_wake_expired(c, q, now);

	/* A stopped thread is being ended from another CPU: never again */
	keep = prev != q->idle && uk_thread_is_runnable(prev) &&
	       !uk_thread_is_stopped(prev);

	next = UK_TAILQ_FIRST(&q->run_queue);
	if (next) {
		UK_ASSERT(next != prev);
		UK_ASSERT(uk_thread_is_runnable(next));
		UK_ASSERT(!uk_thread_is_exited(next));
		rq_del(q, next);

		/* Put previous thread on the end of the list */
		if (keep) {
			UK_TAILQ_INSERT_TAIL(&q->run_queue, prev, queue);
			uk_thread_flags_set(prev, UK_THREADF_INRQ);
		}
	} else if (keep || (prev == q->idle && uk_thread_is_runnable(prev))) {
		next = prev;
	} else {
		/*
		 * Schedule idle thread that will halt the CPU
		 * We select the idle thread only if we do not have anything
		 * else to execute
		 */
		q->idle_return_time = min_wakeup_time;
		next = q->idle;
		uk_sched_stats_idle_count_incr(s);
	}

	/* From here a wake of prev, from any CPU, queues it: this CPU takes
	 * it from its queue only after it has left prev's stack.
	 */
	if (next != prev) {
		uk_pcpuvar_current_set(__uk_sched_thread_current, next);
		next->oncpu = 1;
	}

	uk_sched_stats_sched_count_incr(s);

	uk_sched_cpu_unlock(cpu, flags);

	/* Interrupting the switch is equivalent to having the next thread
	 * interrupted at the return instruction. And therefore at safe point.
	 */
	if (prev != next) {
		if (next != q->idle)
			uk_sched_stats_next_count_incr(s);
		uk_sched_thread_switch_release(prev, next);
	}

#if CONFIG_UKPLAT_SMP_SYNC
	/* Back on this CPU: collect what exited here, as idle would.  A
	 * CPU whose queue never empties would otherwise keep its exited
	 * threads, and their joiners waiting, for ever.  A peek that misses
	 * a concurrent exit is caught on the next pass.
	 */
	if (prev != q->idle && !uk_thread_is_stopped(prev) &&
	    __atomic_load_n(&UK_TAILQ_FIRST(&s->exited_threads[cpu]),
			    __ATOMIC_RELAXED))
		uk_sched_thread_gc_current();
#endif /* CONFIG_UKPLAT_SMP_SYNC */
}

static void schedcoop_yield(struct uk_sched *s)
{
	uk_sched_stats_yield_count_incr(s);
	schedcoop_schedule(s);
}

/* The four below: with t's home CPU locked */
static int schedcoop_thread_add(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), t->cpu);

	UK_ASSERT(t);
	UK_ASSERT(!uk_thread_is_exited(t));

	/* Add to run queue if runnable */
	if (uk_thread_is_runnable(t)) {
		UK_TAILQ_INSERT_TAIL(&q->run_queue, t, queue);
		uk_thread_flags_set(t, UK_THREADF_INRQ);
	}

	return 0;
}

static void schedcoop_thread_remove(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), t->cpu);

	/* A runnable thread sits on the run queue; a blocked one with a
	 * wake-up time sits on the sleep queue (schedcoop_thread_blocked),
	 * and must leave it as well: otherwise the scheduler wakes it when
	 * its time comes, after it has been terminated and released -- a
	 * process exiting while another of its threads sleeps in
	 * nanosleep(2) ended with the scheduler switching to a dead thread.
	 */
	rq_del(q, t);
	sq_del(q, t);
}

static void schedcoop_thread_blocked(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), t->cpu);

	UK_ASSERT(uk_lcpu_irqs_disabled());

	rq_del(q, t);
	if (t->wakeup_time > 0 && !uk_thread_is_stopped(t) &&
	    !(uk_thread_flags(t) & UK_THREADF_INSQ)) {
		UK_TAILQ_INSERT_TAIL(&q->sleep_queue, t, queue);
		uk_thread_flags_set(t, UK_THREADF_INSQ);
	}
}

static __noreturn void idle_thread_fn(void *argp)
{
	struct schedcoop *c = (struct schedcoop *) argp;
	struct schedcoop_cpu *q = schedcoop_cpu(c, 0);
	__nsec now, wake_up_time;
	unsigned long flags;

	UK_ASSERT(c);

	for (;;) {
		flags = uk_lcpu_save_irqf();

		/*
		 * FIXME: We assume that `uk_sched_thread_gc()` is non-blocking
		 *        because we implement a cooperative scheduler. However,
		 *        this assumption may not be true depending on the
		 *        destructor functions that are assigned to the threads
		 *        and are called by `uk_sched_thred_gc()`.
		 *	  Also check if in the meantime we got a runnable
		 *	  thread.
		 * NOTE:  This idle thread must be non-blocking so that the
		 *        scheduler has always something to schedule.
		 */
		if (uk_sched_thread_gc(&c->sched) > 0 ||
		    UK_TAILQ_FIRST(&q->run_queue)) {
			/* We collected successfully some garbage or there is
			 * a runnable thread in the queue.
			 * Check if something else can be scheduled now.
			 */
			uk_lcpu_restore_irqf(flags);

			/* Use yield() here instead of schedule(), as the
			 * latter would cause num_sched to exceed num_yield,
			 * which would errneously imply a preemption, as
			 * num_preempt = num_sched - num_yield
			 */
			schedcoop_yield(&c->sched);

			continue;
		}

		/* Read return time set by last schedule operation */
		wake_up_time = (volatile __nsec) q->idle_return_time;
		now = ukplat_monotonic_clock();

		if (!wake_up_time || wake_up_time > now) {
			if (wake_up_time)
				uk_lcpu_halt_irq_until(wake_up_time);
			else
				uk_lcpu_halt_irq();

			/* handle pending events if any */
			uk_lcpu_irqs_handle_pending();
		}

		uk_lcpu_restore_irqf(flags);

		/* Try to schedule a thread that might now be available.
		 * Use yield() here instead of schedule(), as the
		 * latter would cause num_sched to exceed num_yield,
		 * which would errneously imply a preemption, as
		 * num_preempt = num_sched - num_yield
		 */
		schedcoop_yield(&c->sched);
	}
}

#if CONFIG_UKPLAT_SMP_SYNC
static unsigned int ap_hold[UK_SCHED_NCPU];

static void release_idle(struct schedcoop *c, int reentry)
{
	for (unsigned int i = 1; i < ukplat_smp_count(); i++) {
		struct schedcoop_cpu *q = &c->cpu[i];
		unsigned long flags = uk_sched_cpu_lock(i);
		int sleeping = ap_hold[i] == 2 ||
			       (ap_hold[i] && reentry &&
				(UK_TAILQ_FIRST(&q->run_queue) != NULL ||
				 q->idle_return_time != 0));

		ap_hold[i] = 0;
		uk_sched_cpu_unlock(i, flags);
		if (sleeping)
			ukplat_smp_kick(i);
	}
}

void uk_schedcoop_release_idle(void)
{
	struct uk_sched *s = uk_sched_current();

	UK_ASSERT(s);
	release_idle(uksched2schedcoop(s), 1);
}

int uk_schedcoop_hold_idle(struct uk_sched *s, __nsec *deadline)
{
	struct schedcoop *c = uksched2schedcoop(s);
	unsigned int count = ukplat_smp_count();
	__nsec earliest = *deadline;

	UK_ASSERT(uk_sched_cpu_idx() == 0 && count <= UK_SCHED_NCPU);
	/* Pin each idle AP before inspecting the queues. An AP still
	 * running can wake work on one we already pinned.
	 */
	for (unsigned int i = 1; i < count; i++) {
		unsigned long flags = uk_sched_cpu_lock(i);
		int parked = uk_sched_cpu_parked[i];

		if (parked)
			ap_hold[i] = 1;
		uk_sched_cpu_unlock(i, flags);
		if (!parked)
			goto retry;
	}
	for (unsigned int i = 0; i < count; i++) {
		struct schedcoop_cpu *q = &c->cpu[i];
		unsigned long flags = uk_sched_cpu_lock(i);
		int runnable = UK_TAILQ_FIRST(&q->run_queue) != NULL;

		int due = i && q->idle_return_time &&
			  q->idle_return_time <= ukplat_monotonic_clock();
		if (i && q->idle_return_time &&
		    (!earliest || q->idle_return_time < earliest))
			earliest = q->idle_return_time;
		uk_sched_cpu_unlock(i, flags);
		if (runnable || due)
			goto retry;
	}
	*deadline = earliest;
	return 1;
retry:
	release_idle(c, 0);
	return 0;
}

/*
 * An application processor's idle thread.  With nothing to run, it
 * leaves the guest until its next sleeper is due or a wake kicks it
 * (ukplat_smp_idle()).  It marks the CPU parked under its lock, so a
 * wake that queues a thread after the check below kicks it; the kick
 * is latched, so a park after it returns at once.
 */
static __noreturn void ap_idle_thread_fn(void *argp)
{
	struct schedcoop *c = (struct schedcoop *) argp;
	unsigned int cpu = uk_sched_cpu_idx();
	struct schedcoop_cpu *q = schedcoop_cpu(c, cpu);
	__nsec now, until;
	unsigned long flags;

	uk_sched_cpu_ready(cpu);
	for (;;) {
		uk_sched_thread_gc(&c->sched);

		flags = uk_sched_cpu_lock(cpu);
		now = ukplat_monotonic_clock();
		until = schedcoop_wake_expired(c, q, now);
		if (UK_TAILQ_FIRST(&q->run_queue)) {
			uk_sched_cpu_unlock(cpu, flags);
			schedcoop_yield(&c->sched);
			continue;
		}
		__atomic_store_n(&uk_sched_cpu_parked[cpu], 1,
				 __ATOMIC_SEQ_CST);
		q->idle_return_time = until;
		uk_sched_cpu_unlock(cpu, flags);

		ukplat_smp_idle(until);
		flags = uk_sched_cpu_lock(cpu);
		while (ap_hold[cpu]) {
			ap_hold[cpu] = 2;
			uk_sched_cpu_unlock(cpu, flags);
			ukplat_smp_idle(0);
			flags = uk_sched_cpu_lock(cpu);
		}
		__atomic_store_n(&uk_sched_cpu_parked[cpu], 0,
				 __ATOMIC_SEQ_CST);
		uk_sched_cpu_unlock(cpu, flags);
	}
}

struct uk_thread *uk_schedcoop_idle_create(struct uk_sched *s,
					   unsigned int cpu)
{
	struct schedcoop *c = uksched2schedcoop(s);
	struct schedcoop_cpu *q;
	struct uk_thread *t;

	if (cpu == 0 || cpu >= UK_SCHED_NCPU)
		return NULL;
	q = schedcoop_cpu(c, cpu);
	if (q->idle)
		return q->idle;

	t = uk_thread_create_fn1(s->a, ap_idle_thread_fn, (void *) c,
				 s->a_stack, STACK_SIZE,
				 s->a_auxstack, AUXSTACK_SIZE,
				 s->a_uktls, false,
				 "idle", NULL, NULL);
	if (!t)
		return NULL;
	t->sched = s;
	t->cpu = cpu;
	uk_thread_set_runnable(t);
	q->ts_prev_switch = ukplat_monotonic_clock();
	q->idle = t;
	return t;
}
#endif /* CONFIG_UKPLAT_SMP_SYNC */

static int schedcoop_start(struct uk_sched *s,
			   struct uk_thread *main_thread __maybe_unused)
{
	struct schedcoop *c = uksched2schedcoop(s);

	UK_ASSERT(main_thread);
	UK_ASSERT(main_thread->sched == s);
	UK_ASSERT(uk_thread_is_runnable(main_thread));
	UK_ASSERT(!uk_thread_is_exited(main_thread));
	UK_ASSERT(uk_thread_current() == main_thread);

	/* Since we are now starting to schedule, we save the current timestamp
	 * as the start time for the first time slice.
	 */
	c->cpu[0].ts_prev_switch = ukplat_monotonic_clock();

	/* NOTE: We do not put `main_thread` into the thread list.
	 *       Current running threads will be added as soon as
	 *       a different thread is scheduled.
	 */

	uk_lcpu_enable_irq();

	return 0;
}

static const struct uk_thread *schedcoop_idle_thread(struct uk_sched *s,
						     unsigned int proc_id)
{
	struct schedcoop *c = uksched2schedcoop(s);

	if (proc_id >= UK_SCHED_NCPU)
		return NULL;

	return c->cpu[proc_id].idle;
}

struct uk_sched *uk_schedcoop_create(struct uk_alloc *a,
				     struct uk_alloc *sa,
				     struct uk_alloc *auxsa,
				     struct uk_alloc *tls_a)
{
	struct schedcoop *c = NULL;
	int rc;

	uk_pr_info("Initializing cooperative scheduler\n");
	c = uk_zalloc(a, sizeof(struct schedcoop));
	if (!c)
		goto err_out;

	for (unsigned int cpu = 0; cpu < UK_SCHED_NCPU; cpu++) {
		UK_TAILQ_INIT(&c->cpu[cpu].run_queue);
		UK_TAILQ_INIT(&c->cpu[cpu].sleep_queue);
	}

	/* Create idle thread */
	rc = uk_thread_init_fn1(&c->idle,
				idle_thread_fn, (void *) c,
				sa, STACK_SIZE,
				auxsa, AUXSTACK_SIZE,
				a, false,
				NULL,
				"idle",
				NULL,
				NULL);
	if (rc < 0)
		goto err_free_c;

	c->idle.sched = &c->sched;
	c->cpu[0].idle = &c->idle;

	uk_sched_init(&c->sched,
			schedcoop_start,
			schedcoop_yield,
			schedcoop_thread_add,
			schedcoop_thread_remove,
			schedcoop_thread_blocked,
			schedcoop_thread_woken_isr,
			schedcoop_thread_woken_isr,
			schedcoop_idle_thread,
			a, sa, auxsa, tls_a);

	/* Add idle thread to the scheduler's thread list */
	UK_TAILQ_INSERT_TAIL(&c->sched.thread_list, &c->idle, thread_list);

	return &c->sched;

err_free_c:
	uk_free(a, c);
err_out:
	return NULL;
}
