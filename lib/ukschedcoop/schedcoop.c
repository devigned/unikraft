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
#include <uk/arch.h>
#include <uk/lcpu.h>
#include <uk/plat/memory.h>
#include <uk/plat/time.h>
#include <uk/sched_impl.h>
#include <uk/schedcoop.h>
#include <uk/essentials.h>
#if CONFIG_PLAT_HYPERLIGHT
#include <hyperlight/time.h>
#endif
#if CONFIG_LIBHOSTSOCK
#include <uk/hostsock.h>
#endif
#include "schedcoop.h"

static inline struct schedcoop_cpu *schedcoop_cpu(struct schedcoop *c,
						 unsigned int cpu)
{
	UK_ASSERT(cpu < UK_SCHED_NCPU);
	return &c->cpu[cpu];
}

static void sq_del(struct schedcoop_cpu *q, struct uk_thread *t)
{
	if (uk_thread_flags(t) & UK_THREADF_INSQ) {
		UK_TAILQ_REMOVE(&q->sleep_queue, t, queue);
		uk_thread_flags_clear(t, UK_THREADF_INSQ);
	}
}

#if CONFIG_UKPLAT_SMP_SYNC
#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && CONFIG_LIBPOSIX_MMAP
extern int uk_process_switch_prep_cpu(struct uk_thread *next,
				      unsigned int cpu);
#define schedcoop_prep_switch(next, cpu) \
	uk_process_switch_prep_cpu((next), (cpu))
#else
#define schedcoop_prep_switch(next, cpu) \
	((void)(next), (void)(cpu), 0)
#endif

struct schedcoop_hold_slot {
	unsigned int hold;
} __align(64);
static struct schedcoop_hold_slot ap_hold_slot[UK_SCHED_NCPU];
#define ap_hold(i) (ap_hold_slot[(i)].hold)
static unsigned int assist_rr __align(64);
static __u64 schedcoop_busy_cpus __align(64);
extern unsigned long sched_have_pending_events;

#define SCHEDCOOP_PREPARK_SPIN_NS	8000ULL
#define SCHEDCOOP_PREPARK_SPIN_BATCH	16U
#define SCHEDCOOP_STEAL_MIN_WAIT_NS	10000ULL

static inline int schedcoop_bsp_ext_pending(void)
{
#if CONFIG_PLAT_HYPERLIGHT
	if (__atomic_load_n(&hl_async_poll_pending, __ATOMIC_ACQUIRE))
		return 1;
#endif
#if CONFIG_LIBHOSTSOCK
	if (hostsock_rings_have_pending())
		return 1;
#endif
	return 0;
}

static inline int schedcoop_all_aps_parked_seq_cst(unsigned int count)
{
	for (unsigned int i = 1; i < count; i++)
		if (!__atomic_load_n(&uk_sched_cpu_parked[i], __ATOMIC_SEQ_CST))
			return 0;
	return 1;
}

static inline void schedcoop_set_busy(struct schedcoop_cpu *q,
				      unsigned int cpu, unsigned int busy)
{
	if (q->active_nonidle == busy)
		return;
	__atomic_store_n(&q->active_nonidle, busy, __ATOMIC_RELAXED);
	if (cpu >= 64)
		return;
	if (busy)
		__atomic_fetch_or(&schedcoop_busy_cpus, 1ULL << cpu,
				  __ATOMIC_SEQ_CST);
	else
		__atomic_fetch_and(&schedcoop_busy_cpus, ~(1ULL << cpu),
				   __ATOMIC_SEQ_CST);
}

static unsigned int schedcoop_cpu_load(struct uk_sched *s, unsigned int cpu)
{
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), cpu);

	return __atomic_load_n(&q->active_nonidle, __ATOMIC_RELAXED) +
	       __atomic_load_n(&q->rq_len, __ATOMIC_RELAXED);
}

static bool schedcoop_cpu_runnable(struct uk_sched *s, unsigned int cpu)
{
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), cpu);

	return __atomic_load_n(&q->rq_len, __ATOMIC_RELAXED) != 0 ||
	       __atomic_load_n(&UK_TAILQ_FIRST(&q->sleep_queue),
			       __ATOMIC_RELAXED) != __NULL;
}

/*
 * Complete a staged self-migration from @from_cpu to @to_cpu after @t has
 * switched off its stack.  Caller holds both uk_sched_cpu_lock(lo) and (hi).
 */
static int schedcoop_finish_migrate(struct uk_sched *s, struct uk_thread *t,
				    unsigned int from_cpu, unsigned int to_cpu)
{
	struct schedcoop *c = uksched2schedcoop(s);
	struct schedcoop_cpu *qt = schedcoop_cpu(c, to_cpu);

	if (uk_thread_is_stopped(t) || uk_thread_is_exited(t))
		return 0;
	uk_sched_migrate_thread_cpu(t, from_cpu, to_cpu);
	if (!uk_thread_is_runnable(t))
		return 0;
	schedcoop_rq_add(qt, t);
	return __atomic_load_n(&uk_sched_cpu_parked[to_cpu], __ATOMIC_SEQ_CST);
}

/*
 * With @cpu locked: if @cpu has at least one unpinned thread waiting
 * behind another runnable/running thread, pick at most one parked CPU
 * (returned as cpu_id + 1, or 0 for none) to kick outside the lock.
 */
static unsigned int schedcoop_assist_ap(struct uk_sched *s, unsigned int cpu)
{
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), cpu);
	unsigned int count = ukplat_smp_count();
	unsigned int base;

	if (count < 2 || !q->rq_stealable ||
	    q->active_nonidle + q->rq_len < 2)
		return 0;
	base = __atomic_fetch_add(&assist_rr, 1, __ATOMIC_RELAXED);
	for (unsigned int k = 0; k < count; k++) {
		unsigned int cand = (base + k) % count;

		if (cand == cpu || !uk_sched_cpu_is_ready(cand))
			continue;
		if (__atomic_load_n(&uk_sched_cpu_parked[cand],
				    __ATOMIC_SEQ_CST) &&
		    !(cand && __atomic_load_n(&ap_hold(cand),
					      __ATOMIC_RELAXED)))
			return cand + 1;
	}
	return 0;
}

static int schedcoop_wake_place(struct uk_sched *s, struct uk_thread *t,
				int *kick_out, unsigned int *kick_cpu_out,
				unsigned int *assist_out)
{
	struct schedcoop *c = uksched2schedcoop(s);
	unsigned int count = ukplat_smp_count();
	unsigned int cpu, base, k;
	unsigned int unparked_ap = ~0U, unparked_bsp = ~0U, parked_cand = ~0U;
	unsigned int target, lo, hi;
	unsigned long flags_lo, flags_hi;
	__u64 busy_mask;

	*kick_out = 0;
	*kick_cpu_out = 0;
	*assist_out = 0;

	if (count < 2 || uk_sched_quiesce_active() || uk_thread_is_pinned(t) ||
	    __atomic_load_n(&t->oncpu, __ATOMIC_ACQUIRE) != 0)
		return -1;

	cpu = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
	if (unlikely(cpu >= count))
		return -1;
	if (__atomic_load_n(&c->cpu[cpu].active_nonidle, __ATOMIC_RELAXED) == 0 &&
	    __atomic_load_n(&c->cpu[cpu].rq_len, __ATOMIC_RELAXED) == 0 &&
	    !(cpu && __atomic_load_n(&ap_hold(cpu), __ATOMIC_RELAXED)))
		return -1;

	busy_mask = __atomic_load_n(&schedcoop_busy_cpus, __ATOMIC_ACQUIRE);
	base = __atomic_fetch_add(&assist_rr, 1, __ATOMIC_RELAXED);
	for (k = 0; k < count; k++) {
		unsigned int cand = (base + k) % count;
		int parked;

		if (cand == cpu || !uk_sched_cpu_is_ready(cand))
			continue;
		if ((cand < 64 && (busy_mask & (1ULL << cand))) ||
		    __atomic_load_n(&c->cpu[cand].active_nonidle,
				    __ATOMIC_RELAXED) != 0 ||
		    __atomic_load_n(&c->cpu[cand].rq_len,
				    __ATOMIC_RELAXED) != 0)
			continue;
		if (cand && __atomic_load_n(&ap_hold(cand), __ATOMIC_RELAXED))
			continue;
		parked = __atomic_load_n(&uk_sched_cpu_parked[cand],
					 __ATOMIC_SEQ_CST);
		if (!parked) {
			if (cand > 0) {
				unparked_ap = cand;
				break;
			}
			if (unparked_bsp == ~0U)
				unparked_bsp = cand;
		} else if (parked_cand == ~0U) {
			parked_cand = cand;
		}
	}

	if (unparked_ap != ~0U)
		target = unparked_ap;
	else if (unparked_bsp != ~0U)
		target = unparked_bsp;
	else if (parked_cand != ~0U)
		target = parked_cand;
	else
		return -1;

	lo = MIN(cpu, target);
	hi = MAX(cpu, target);
	flags_lo = uk_sched_cpu_lock(lo);
	flags_hi = uk_sched_cpu_lock(hi);

	if (unlikely(__atomic_load_n(&t->cpu, __ATOMIC_RELAXED) != cpu)) {
		uk_sched_cpu_unlock(hi, flags_hi);
		uk_sched_cpu_unlock(lo, flags_lo);
		return -1;
	}
	if (uk_thread_is_runnable(t) || uk_thread_is_stopped(t)) {
		t->wakeup_time = 0LL;
		uk_sched_cpu_unlock(hi, flags_hi);
		uk_sched_cpu_unlock(lo, flags_lo);
		return 0;
	}

	sq_del(&c->cpu[cpu], t);
	t->wakeup_time = 0LL;
	uk_thread_set_runnable(t);

	if (t->sched == s && !uk_thread_is_pinned(t) &&
	    __atomic_load_n(&t->oncpu, __ATOMIC_ACQUIRE) == 0 &&
	    !schedcoop_is_current(t) &&
	    (c->cpu[cpu].active_nonidle + c->cpu[cpu].rq_len > 0) &&
	    uk_sched_cpu_is_ready(target) &&
	    !(target && ap_hold(target)) &&
	    !uk_sched_quiesce_active() &&
	    c->cpu[target].active_nonidle == 0 &&
	    c->cpu[target].rq_len == 0) {
		uk_sched_migrate_thread_cpu(t, cpu, target);
		schedcoop_rq_add(&c->cpu[target], t);
		*kick_out = uk_sched_cpu_needs_kick(target);
		*kick_cpu_out = target;
		uk_sched_cpu_unlock(hi, flags_hi);
		uk_sched_cpu_unlock(lo, flags_lo);
		return 1;
	}

	if (t->sched == s) {
		if (!(uk_thread_flags(t) & (UK_THREADF_STOP | UK_THREADF_INRQ)) &&
		    !schedcoop_is_current(t))
			schedcoop_rq_add(&c->cpu[cpu], t);
		*kick_out = uk_sched_cpu_needs_kick(cpu);
		*kick_cpu_out = cpu;
		*assist_out = schedcoop_assist_ap(s, cpu);
	}
	uk_sched_cpu_unlock(hi, flags_hi);
	uk_sched_cpu_unlock(lo, flags_lo);
	return 1;
}

static unsigned int schedcoop_find_victim_ex(struct schedcoop *c,
					     unsigned int cpu, __nsec now,
					     __nsec *retry_until)
{
	unsigned int count = ukplat_smp_count();
	unsigned int best_v = ~0U, best_load = 1;

	for (unsigned int k = 0; k + 1 < count; k++) {
		unsigned int v = (cpu + 1 + k) % count;
		struct schedcoop_cpu *qv;
		unsigned int load;
		__nsec since;

		if (!uk_sched_cpu_is_ready(v))
			continue;
		qv = &c->cpu[v];
		if (!__atomic_load_n(&qv->rq_stealable, __ATOMIC_SEQ_CST))
			continue;
		load = __atomic_load_n(&qv->rq_len, __ATOMIC_RELAXED) +
		       __atomic_load_n(&qv->active_nonidle, __ATOMIC_RELAXED);
		if (load <= 1)
			continue;
		since = __atomic_load_n(&qv->rq_head_since, __ATOMIC_RELAXED);
		if (since && (now <= since ||
			      (__u64)(now - since) <
			      SCHEDCOOP_STEAL_MIN_WAIT_NS)) {
			__nsec due = since + SCHEDCOOP_STEAL_MIN_WAIT_NS;

			if (retry_until && (!*retry_until || due < *retry_until))
				*retry_until = due;
			continue;
		}
		if (load > best_load) {
			best_load = load;
			best_v = v;
		}
	}
	return best_v;
}

static unsigned int schedcoop_find_victim(struct schedcoop *c,
					  unsigned int cpu)
{
	return schedcoop_find_victim_ex(c, cpu, ukplat_monotonic_clock(),
					__NULL);
}
#endif /* CONFIG_UKPLAT_SMP_SYNC */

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
	unsigned int assist = 0;
	unsigned int mig_raw = 0;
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

#if CONFIG_UKPLAT_SMP_SYNC
	if (prev != q->idle && prev->migrate_to) {
		unsigned int tgt;

		mig_raw = prev->migrate_to;
		prev->migrate_to = 0;
		tgt = (mig_raw & ~UK_SCHED_MIGRATE_EXEC_FLAG) - 1;
		if (tgt >= UK_SCHED_NCPU || tgt == cpu ||
		    !uk_sched_cpu_is_ready(tgt) ||
		    !uk_thread_is_runnable(prev) ||
		    uk_thread_is_stopped(prev))
			mig_raw = 0;
	}
#endif

	/* A stopped or self-migrating thread is not re-queued on @cpu */
	keep = prev != q->idle && uk_thread_is_runnable(prev) &&
	       !uk_thread_is_stopped(prev) && !mig_raw;

	next = UK_TAILQ_FIRST(&q->run_queue);
	if (next) {
		UK_ASSERT(next != prev);
		UK_ASSERT(uk_thread_is_runnable(next));
		UK_ASSERT(!uk_thread_is_exited(next));
		schedcoop_rq_del(q, next);

		/* Put previous thread on the end of the list */
		if (keep) {
			schedcoop_rq_add(q, prev);
#if CONFIG_UKPLAT_SMP_SYNC
			assist = schedcoop_assist_ap(s, cpu);
#endif
		}
	} else if (keep) {
		next = prev;
	} else {
#if CONFIG_UKPLAT_SMP_SYNC
		if (!(cpu && __atomic_load_n(&ap_hold(cpu), __ATOMIC_RELAXED))) {
			unsigned int v = schedcoop_find_victim_ex(c, cpu, now,
								  __NULL);

			if (v != ~0U) {
				unsigned int lo = MIN(cpu, v), hi = MAX(cpu, v);
				struct schedcoop_cpu *qv = schedcoop_cpu(c, v);
				unsigned long flags_lo, flags_hi;

				uk_sched_cpu_unlock(cpu, flags);
				flags_lo = uk_sched_cpu_lock(lo);
				flags_hi = uk_sched_cpu_lock(hi);

				now = ukplat_monotonic_clock();
				min_wakeup_time = schedcoop_wake_expired(c, q,
									 now);
				keep = prev != q->idle &&
				       uk_thread_is_runnable(prev) &&
				       !uk_thread_is_stopped(prev) && !mig_raw;
				next = UK_TAILQ_FIRST(&q->run_queue);
				if (next) {
					UK_ASSERT(next != prev);
					UK_ASSERT(uk_thread_is_runnable(next));
					UK_ASSERT(!uk_thread_is_exited(next));
					schedcoop_rq_del(q, next);
					if (keep) {
						schedcoop_rq_add(q, prev);
						assist = schedcoop_assist_ap(
							s, cpu);
					}
				} else if (keep) {
					next = prev;
				} else if (!(cpu && ap_hold(cpu)) &&
					   qv->rq_stealable > 0 &&
					   qv->rq_len + qv->active_nonidle > 1) {
					struct uk_thread *t;

					UK_TAILQ_FOREACH(t, &qv->run_queue,
							 queue) {
						if (uk_thread_is_pinned(t) ||
						    (uk_thread_flags(t) &
						     UK_THREADF_INSQ))
							continue;
						if (!uk_thread_is_runnable(t) ||
						    uk_thread_is_stopped(t) ||
						    uk_thread_is_exited(t))
							continue;
						if (t->rq_since &&
						    ((__nsec)now <= t->rq_since ||
						     ((__nsec)now - t->rq_since) <
						     SCHEDCOOP_STEAL_MIN_WAIT_NS))
							continue;
						if (__atomic_load_n(&t->oncpu,
							__ATOMIC_ACQUIRE) ||
						    schedcoop_is_current(t))
							continue;
						schedcoop_rq_del(qv, t);
						uk_sched_migrate_thread_cpu(
							t, v, cpu);
						next = t;
						break;
					}
				}

				if (!next) {
					q->idle_return_time = min_wakeup_time;
					if (prev == q->idle &&
					    uk_thread_is_runnable(prev)) {
						next = prev;
					} else {
						next = q->idle;
						uk_sched_stats_idle_count_incr(
							s);
					}
				}
				schedcoop_set_busy(q, cpu, next != q->idle);
				if (next != q->idle)
					q->dispatch_seq++;
				if (next != prev) {
					if (schedcoop_prep_switch(
						    next == q->idle ?
						    __NULL : next, cpu))
						__atomic_fetch_or(
							&prev->oncpu,
							UK_SCHED_ONCPU_POST,
							__ATOMIC_RELEASE);
					if (mig_raw &&
					    uk_thread_is_runnable(prev) &&
					    !uk_thread_is_stopped(prev))
						uk_sched_stage_migrate(
							prev, cpu,
							(mig_raw &
							 ~UK_SCHED_MIGRATE_EXEC_FLAG) - 1,
							!!(mig_raw &
							   UK_SCHED_MIGRATE_EXEC_FLAG));
					if (next != q->idle && cpu < 64)
						__atomic_fetch_or(
							&next->cpu_seen,
							1ULL << cpu,
							__ATOMIC_SEQ_CST);
					uk_pcpuvar_current_set(
						__uk_sched_thread_current,
						next);
					next->oncpu = 1;
				}
				uk_sched_stats_sched_count_incr(s);
				uk_sched_cpu_unlock(hi, flags_hi);
				uk_sched_cpu_unlock(lo, flags_lo);
				goto switch_out;
			}
		}
#endif
		/*
		 * Schedule idle thread that will halt the CPU
		 * We select the idle thread only if we do not have anything
		 * else to execute
		 */
		q->idle_return_time = min_wakeup_time;
		if (prev == q->idle && uk_thread_is_runnable(prev)) {
			next = prev;
		} else {
			next = q->idle;
			uk_sched_stats_idle_count_incr(s);
		}
	}

#if CONFIG_UKPLAT_SMP_SYNC
	schedcoop_set_busy(q, cpu, next != q->idle);
#else
	__atomic_store_n(&q->active_nonidle, next != q->idle, __ATOMIC_RELAXED);
#endif
	if (next != q->idle)
		q->dispatch_seq++;

	/* From here a wake of prev, from any CPU, queues it: this CPU takes
	 * it from its queue only after it has left prev's stack.
	 */
	if (next != prev) {
#if CONFIG_UKPLAT_SMP_SYNC
		if (schedcoop_prep_switch(next == q->idle ? __NULL : next, cpu))
			__atomic_fetch_or(&prev->oncpu, UK_SCHED_ONCPU_POST,
					  __ATOMIC_RELEASE);
		if (mig_raw && uk_thread_is_runnable(prev) &&
		    !uk_thread_is_stopped(prev))
			uk_sched_stage_migrate(
				prev, cpu,
				(mig_raw & ~UK_SCHED_MIGRATE_EXEC_FLAG) - 1,
				!!(mig_raw & UK_SCHED_MIGRATE_EXEC_FLAG));
		if (next != q->idle && cpu < 64)
			__atomic_fetch_or(&next->cpu_seen, 1ULL << cpu,
					  __ATOMIC_SEQ_CST);
#endif
		uk_pcpuvar_current_set(__uk_sched_thread_current, next);
		next->oncpu = 1;
	}

	uk_sched_stats_sched_count_incr(s);

	uk_sched_cpu_unlock(cpu, flags);

#if CONFIG_UKPLAT_SMP_SYNC
switch_out:
	if (assist)
		ukplat_smp_kick(assist - 1);
#else
	(void)assist;
#endif
	/* Interrupting the switch is equivalent to having the next thread
	 * interrupted at the return instruction. And therefore at safe point.
	 */
	if (prev != next) {
		if (next != q->idle)
			uk_sched_stats_next_count_incr(s);
		uk_sched_thread_switch_release(prev, next);
	}

#if CONFIG_UKPLAT_SMP_SYNC
	/* Reload CPU index after resuming: an unpinned thread may have
	 * been stolen onto another CPU while off-stack.
	 */
	cpu = uk_sched_cpu_idx();
	q = schedcoop_cpu(c, cpu);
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
	unsigned int cpu = __atomic_load_n(&t->cpu, __ATOMIC_RELAXED);
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), cpu);

	UK_ASSERT(t);
	UK_ASSERT(!uk_thread_is_exited(t));

	/* Add to run queue if runnable */
	if (uk_thread_is_runnable(t))
		schedcoop_rq_add(q, t);

	return 0;
}

static void schedcoop_thread_remove(struct uk_sched *s, struct uk_thread *t)
{
	unsigned int cpu = __atomic_load_n(&t->cpu, __ATOMIC_RELAXED);
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), cpu);

	/* A runnable thread sits on the run queue; a blocked one with a
	 * wake-up time sits on the sleep queue (schedcoop_thread_blocked),
	 * and must leave it as well: otherwise the scheduler wakes it when
	 * its time comes, after it has been terminated and released -- a
	 * process exiting while another of its threads sleeps in
	 * nanosleep(2) ended with the scheduler switching to a dead thread.
	 */
	schedcoop_rq_del(q, t);
	sq_del(q, t);
}

static void schedcoop_thread_blocked(struct uk_sched *s, struct uk_thread *t)
{
	unsigned int cpu = __atomic_load_n(&t->cpu, __ATOMIC_RELAXED);
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), cpu);

	UK_ASSERT(uk_lcpu_irqs_disabled());

	schedcoop_rq_del(q, t);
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
#if CONFIG_UKPLAT_SMP_SYNC
		__atomic_store_n(&sched_have_pending_events, 0,
				 __ATOMIC_SEQ_CST);
#endif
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
#if CONFIG_UKPLAT_SMP_SYNC
		schedcoop_set_busy(q, 0, 0);
		if (schedcoop_find_victim(c, 0) != ~0U) {
			unsigned int seq = q->dispatch_seq;

			uk_lcpu_restore_irqf(flags);
			schedcoop_yield(&c->sched);
			if (q->dispatch_seq != seq)
				continue;
			flags = uk_lcpu_save_irqf();
			if (UK_TAILQ_FIRST(&q->run_queue)) {
				uk_lcpu_restore_irqf(flags);
				schedcoop_yield(&c->sched);
				continue;
			}
		}
		wake_up_time = (volatile __nsec) q->idle_return_time;
		now = ukplat_monotonic_clock();
		if ((!wake_up_time || wake_up_time > now) &&
		    !uk_sched_quiesce_active() &&
		    (__atomic_load_n(&schedcoop_busy_cpus, __ATOMIC_ACQUIRE) &
		     ~1ULL) != 0) {
			__nsec spin_end = now + SCHEDCOOP_PREPARK_SPIN_NS;
			unsigned int spin_seq = q->dispatch_seq;
			int woke = 0;

			uk_lcpu_restore_irqf(flags);
			for (;;) {
				unsigned int b;

				for (b = 0; b < SCHEDCOOP_PREPARK_SPIN_BATCH;
				     b++) {
					ukplat_smp_poll();
					if (__atomic_load_n(&q->rq_len,
							    __ATOMIC_ACQUIRE)) {
						woke = 1;
						break;
					}
					if (__atomic_load_n(
						&sched_have_pending_events,
						__ATOMIC_ACQUIRE))
						break;
					uk_arch_spinwait();
				}
				if (woke)
					break;
				if (schedcoop_find_victim(c, 0) != ~0U) {
					woke = 1;
					break;
				}
				if (__atomic_load_n(&sched_have_pending_events,
						    __ATOMIC_ACQUIRE) ||
				    schedcoop_bsp_ext_pending() ||
				    uk_sched_quiesce_active() ||
				    (__atomic_load_n(&schedcoop_busy_cpus,
						     __ATOMIC_ACQUIRE) &
				     ~1ULL) == 0)
					break;
				now = ukplat_monotonic_clock();
				if ((wake_up_time && wake_up_time <= now) ||
				    now >= spin_end)
					break;
			}
			if (woke) {
				schedcoop_yield(&c->sched);
				continue;
			}
			flags = uk_lcpu_save_irqf();
			q->last_spin_seq = spin_seq;
			q->has_spun = 1;
			if (UK_TAILQ_FIRST(&q->run_queue)) {
				uk_lcpu_restore_irqf(flags);
				schedcoop_yield(&c->sched);
				continue;
			}
		}
#endif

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
static void release_idle(struct schedcoop *c, unsigned int limit, int reentry)
{
	for (unsigned int i = 1; i < limit; i++) {
		struct schedcoop_cpu *q = &c->cpu[i];
		unsigned long flags = uk_sched_cpu_lock(i);
		int sleeping = ap_hold(i) == 2 ||
			       (ap_hold(i) && reentry &&
				(UK_TAILQ_FIRST(&q->run_queue) != NULL ||
				 q->idle_return_time != 0));

		__atomic_store_n(&ap_hold(i), 0, __ATOMIC_RELAXED);
		uk_sched_cpu_unlock(i, flags);
		if (sleeping)
			ukplat_smp_kick(i);
	}
}

void uk_schedcoop_release_idle(void)
{
	struct uk_sched *s = uk_sched_current();

	UK_ASSERT(s);
	release_idle(uksched2schedcoop(s), ukplat_smp_count(), 1);
}

int uk_schedcoop_hold_idle(struct uk_sched *s, __nsec *deadline)
{
	struct schedcoop *c = uksched2schedcoop(s);
	unsigned int count = ukplat_smp_count();
	unsigned int held = 1;
	__nsec earliest = *deadline;

	UK_ASSERT(uk_sched_cpu_idx() == 0 && count <= UK_SCHED_NCPU);
	if (__atomic_load_n(&schedcoop_busy_cpus, __ATOMIC_SEQ_CST) != 0)
		return 0;
	for (unsigned int i = 1; i < count; i++)
		if (!__atomic_load_n(&uk_sched_cpu_parked[i], __ATOMIC_SEQ_CST))
			return 0;
	/* Pin each idle AP before inspecting the queues. An AP still
	 * running can wake work on one we already pinned.
	 */
	for (unsigned int i = 1; i < count; i++) {
		unsigned long flags = uk_sched_cpu_lock(i);
		int parked = uk_sched_cpu_parked[i];

		if (parked) {
			__atomic_store_n(&ap_hold(i), 1, __ATOMIC_RELAXED);
			held = i + 1;
		}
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
	release_idle(c, held, 0);
	return 0;
}

void uk_schedcoop_park_bsp(struct uk_sched *s, __nsec until)
{
	struct schedcoop *c = uksched2schedcoop(s);
	struct schedcoop_cpu *q = &c->cpu[0];
	unsigned int count = ukplat_smp_count();
	unsigned long flags;
	__nsec now;

	UK_ASSERT(uk_sched_cpu_idx() == 0 && count <= UK_SCHED_NCPU);
	if (count < 2 || uk_sched_quiesce_active())
		return;

	flags = uk_sched_cpu_lock(0);
	now = ukplat_monotonic_clock();
	until = schedcoop_wake_expired(c, q, now);

	if (!(q->has_spun && q->last_spin_seq == q->dispatch_seq) &&
	    UK_TAILQ_FIRST(&q->run_queue) == NULL &&
	    !__atomic_load_n(&sched_have_pending_events, __ATOMIC_ACQUIRE) &&
	    (!until || until > now) &&
	    !uk_sched_quiesce_active() &&
	    (__atomic_load_n(&schedcoop_busy_cpus, __ATOMIC_ACQUIRE) &
	     ~1ULL) != 0) {
		__nsec spin_end = now + SCHEDCOOP_PREPARK_SPIN_NS;
		unsigned int spin_seq = q->dispatch_seq;
		int bail = 0;

		q->last_spin_seq = spin_seq;
		q->has_spun = 1;
		uk_sched_cpu_unlock(0, flags);
		for (;;) {
			unsigned int b;

			for (b = 0; b < SCHEDCOOP_PREPARK_SPIN_BATCH; b++) {
				ukplat_smp_poll();
				if (__atomic_load_n(&q->rq_len,
						    __ATOMIC_ACQUIRE) ||
				    __atomic_load_n(&sched_have_pending_events,
						    __ATOMIC_ACQUIRE)) {
					bail = 1;
					break;
				}
				uk_arch_spinwait();
			}
			if (bail || schedcoop_bsp_ext_pending() ||
			    schedcoop_find_victim(c, 0) != ~0U) {
				bail = 1;
				break;
			}
			if (uk_sched_quiesce_active() ||
			    (__atomic_load_n(&schedcoop_busy_cpus,
					     __ATOMIC_ACQUIRE) & ~1ULL) == 0)
				break;
			now = ukplat_monotonic_clock();
			if ((until && until <= now) || now >= spin_end)
				break;
		}
		if (bail)
			return;
		flags = uk_sched_cpu_lock(0);
		now = ukplat_monotonic_clock();
		until = schedcoop_wake_expired(c, q, now);
	}

	/* Symmetric Dekker store-before-load against AP park transitions */
	__atomic_store_n(&uk_sched_cpu_parked[0], 1, __ATOMIC_SEQ_CST);
	if (UK_TAILQ_FIRST(&q->run_queue) != NULL ||
	    __atomic_load_n(&sched_have_pending_events, __ATOMIC_SEQ_CST) ||
	    (until && until <= now) ||
	    (__atomic_load_n(&schedcoop_busy_cpus, __ATOMIC_SEQ_CST) == 0 &&
	     schedcoop_all_aps_parked_seq_cst(count))) {
		__atomic_store_n(&uk_sched_cpu_parked[0], 0, __ATOMIC_SEQ_CST);
		uk_sched_cpu_unlock(0, flags);
		return;
	}
	q->idle_return_time = until;
	uk_sched_cpu_unlock(0, flags);

	{
		__nsec steal_due = until;

		if (schedcoop_find_victim_ex(c, 0, now, &steal_due) != ~0U) {
			flags = uk_sched_cpu_lock(0);
			__atomic_store_n(&uk_sched_cpu_parked[0], 0,
					 __ATOMIC_SEQ_CST);
			uk_sched_cpu_unlock(0, flags);
			return;
		}
		until = steal_due;
	}

	ukplat_smp_idle(until);

	flags = uk_sched_cpu_lock(0);
	q->has_spun = 0;
	__atomic_store_n(&uk_sched_cpu_parked[0], 0, __ATOMIC_SEQ_CST);
	uk_sched_cpu_unlock(0, flags);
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
	unsigned int count = ukplat_smp_count();
	__nsec now, until;
	unsigned long flags;
	int kick_bsp;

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
		if (!ap_hold(cpu) && !uk_sched_quiesce_active() &&
		    (__atomic_load_n(&schedcoop_busy_cpus, __ATOMIC_ACQUIRE) &
		     ~(1ULL << cpu)) != 0) {
			__nsec spin_end = now + SCHEDCOOP_PREPARK_SPIN_NS;
			unsigned int seq = q->dispatch_seq;
			int woke = 0;

			uk_sched_cpu_unlock(cpu, flags);
			for (;;) {
				unsigned int b;
				__u64 busy;

				for (b = 0; b < SCHEDCOOP_PREPARK_SPIN_BATCH;
				     b++) {
					ukplat_smp_poll();
					if (__atomic_load_n(&q->rq_len,
							    __ATOMIC_ACQUIRE)) {
						woke = 1;
						break;
					}
					uk_arch_spinwait();
				}
				if (woke)
					break;
				busy = __atomic_load_n(&schedcoop_busy_cpus,
						       __ATOMIC_ACQUIRE);
				if ((busy & ~(1ULL << cpu)) == 0)
					break;
				if (schedcoop_find_victim(c, cpu) != ~0U) {
					woke = 1;
					break;
				}
				if (__atomic_load_n(&ap_hold(cpu),
						    __ATOMIC_RELAXED) ||
				    uk_sched_quiesce_active())
					break;
				now = ukplat_monotonic_clock();
				if ((until && until <= now) ||
				    now >= spin_end)
					break;
			}
			if (woke) {
				schedcoop_yield(&c->sched);
				if (q->dispatch_seq != seq)
					continue;
			}
			flags = uk_sched_cpu_lock(cpu);
			now = ukplat_monotonic_clock();
			until = schedcoop_wake_expired(c, q, now);
			if (UK_TAILQ_FIRST(&q->run_queue)) {
				uk_sched_cpu_unlock(cpu, flags);
				schedcoop_yield(&c->sched);
				continue;
			}
		}
		__atomic_store_n(&uk_sched_cpu_parked[cpu], 1,
				 __ATOMIC_SEQ_CST);
		q->idle_return_time = until;
		kick_bsp = (__atomic_load_n(&schedcoop_busy_cpus,
					    __ATOMIC_SEQ_CST) == 0 &&
			    schedcoop_all_aps_parked_seq_cst(count) &&
			    __atomic_load_n(&uk_sched_cpu_parked[0],
					    __ATOMIC_SEQ_CST));
		uk_sched_cpu_unlock(cpu, flags);

		if (!__atomic_load_n(&ap_hold(cpu), __ATOMIC_RELAXED)) {
			__nsec steal_due = until;

			if (schedcoop_find_victim_ex(c, cpu, now,
						     &steal_due) != ~0U) {
				flags = uk_sched_cpu_lock(cpu);
				if (!ap_hold(cpu)) {
					unsigned int seq = q->dispatch_seq;

					__atomic_store_n(
						&uk_sched_cpu_parked[cpu], 0,
						__ATOMIC_SEQ_CST);
					uk_sched_cpu_unlock(cpu, flags);
					schedcoop_yield(&c->sched);
					if (q->dispatch_seq != seq)
						continue;
					flags = uk_sched_cpu_lock(cpu);
					if (UK_TAILQ_FIRST(&q->run_queue)) {
						uk_sched_cpu_unlock(cpu, flags);
						schedcoop_yield(&c->sched);
						continue;
					}
					__atomic_store_n(
						&uk_sched_cpu_parked[cpu], 1,
						__ATOMIC_SEQ_CST);
					kick_bsp = (__atomic_load_n(
							&schedcoop_busy_cpus,
							__ATOMIC_SEQ_CST) == 0 &&
						    schedcoop_all_aps_parked_seq_cst(
							count) &&
						    __atomic_load_n(
							&uk_sched_cpu_parked[0],
							__ATOMIC_SEQ_CST));
				}
				uk_sched_cpu_unlock(cpu, flags);
			} else {
				until = steal_due;
			}
		}

		if (kick_bsp)
			ukplat_smp_kick(0);
		ukplat_smp_idle(until);
		flags = uk_sched_cpu_lock(cpu);
		while (ap_hold(cpu)) {
			__atomic_store_n(&ap_hold(cpu), 2, __ATOMIC_RELAXED);
			uk_sched_cpu_unlock(cpu, flags);
			ukplat_smp_idle(0);
			flags = uk_sched_cpu_lock(cpu);
		}
		__atomic_store_n(&uk_sched_cpu_parked[cpu], 0,
				 __ATOMIC_SEQ_CST);
		uk_sched_cpu_unlock(cpu, flags);

		if (schedcoop_find_victim(c, cpu) != ~0U)
			schedcoop_yield(&c->sched);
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
	uk_thread_pin(t);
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
	__atomic_store_n(&c->cpu[0].active_nonidle, 1, __ATOMIC_RELAXED);
#if CONFIG_UKPLAT_SMP_SYNC
	__atomic_store_n(&schedcoop_busy_cpus, 1ULL, __ATOMIC_RELAXED);
#endif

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

static bool schedcoop_runq_empty(struct uk_sched *s, unsigned int cpu)
{
	struct schedcoop_cpu *q = schedcoop_cpu(uksched2schedcoop(s), cpu);

	return __atomic_load_n(&q->rq_len, __ATOMIC_ACQUIRE) == 0;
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
	uk_thread_pin(&c->idle);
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
	c->sched.runq_empty = schedcoop_runq_empty;
#if CONFIG_UKPLAT_SMP_SYNC
	c->sched.cpu_load = schedcoop_cpu_load;
	c->sched.assist_ap = schedcoop_assist_ap;
	c->sched.cpu_runnable = schedcoop_cpu_runnable;
	c->sched.finish_migrate = schedcoop_finish_migrate;
	c->sched.wake_place = schedcoop_wake_place;
#endif

	/* Add idle thread to the scheduler's thread list */
	UK_TAILQ_INSERT_TAIL(&c->sched.thread_list, &c->idle, thread_list);

	return &c->sched;

err_free_c:
	uk_free(a, c);
err_out:
	return NULL;
}
