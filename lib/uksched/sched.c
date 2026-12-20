/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Costin Lupu <costin.lupu@cs.pub.ro>
 *          Simon Kuenzer <simon.kuenzer@neclab.eu>
 *
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 * Copyright (c) 2022, NEC Laboratories GmbH, NEC Corrporation,
 *                     All rights reserved.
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

#include <stdlib.h>
#include <string.h>
#include <sys/membarrier.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#include <uk/plat/smp.h>
#include <uk/alloc.h>
#include <uk/lcpu.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/wait.h>
#include <uk/pcpuvar.h>

struct uk_sched *uk_sched_head;

__uk_pcpuvar struct uk_thread *__uk_sched_thread_current;

int uk_sched_register(struct uk_sched *s)
{
	struct uk_sched *this = uk_sched_head;

	if (!uk_sched_head) {
		uk_sched_head = s;
		s->next = NULL;
		return 0;
	}

	while (this && this->next)
		this = this->next;
	this->next = s;
	s->next = NULL;
	return 0;
}

struct uk_thread *uk_sched_thread_create_fn0(struct uk_sched *s,
					     uk_thread_fn0_t fn0,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn0(s->a,
				 fn0,
				 s->a_stack, stack_len,
				 s->a_auxstack, auxstack_len,
				 no_uktls ? NULL : s->a_uktls,
				 no_ectx,
				 name,
				 priv,
				 dtor);
	if (!t)
		goto err_out;

	uk_thread_pin(t);
	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

struct uk_thread *uk_sched_thread_create_fn1(struct uk_sched *s,
					     uk_thread_fn1_t fn1,
					     void *argp,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn1(s->a,
				 fn1, argp,
				 s->a_stack, stack_len,
				 s->a_auxstack, auxstack_len,
				 no_uktls ? NULL : s->a_uktls,
				 no_ectx,
				 name,
				 priv,
				 dtor);
	if (!t)
		goto err_out;

	uk_thread_pin(t);
	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

struct uk_thread *uk_sched_thread_create_fn2(struct uk_sched *s,
					     uk_thread_fn2_t fn2,
					     void *argp0, void *argp1,
					     size_t stack_len,
					     size_t auxstack_len,
					     bool no_uktls,
					     bool no_ectx,
					     const char *name,
					     void *priv,
					     uk_thread_dtor_t dtor)
{
	struct uk_thread *t;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(s->a_stack);
	UK_ASSERT(s->a_auxstack);

	if (!no_uktls && !s->a_uktls)
		goto err_out;

	t = uk_thread_create_fn2(s->a,
				 fn2, argp0, argp1,
				 s->a_stack, stack_len,
				 s->a_auxstack, auxstack_len,
				 no_uktls ? NULL : s->a_uktls,
				 no_ectx,
				 name,
				 priv,
				 dtor);
	if (!t)
		goto err_out;

	uk_thread_pin(t);
	rc = uk_sched_thread_add(s, t);
	if (rc < 0)
		goto err_free_t;

	return t;

err_free_t:
	uk_thread_release(t);
err_out:
	return NULL;
}

#if CONFIG_UKPLAT_SMP_SYNC
struct uk_sched_rq_lock_slot uk_sched_rq_lock[UK_SCHED_NCPU];
uk_smp_lock_t uk_sched_list_lock = UK_SMP_LOCK_INITIALIZER();
unsigned int uk_sched_quiesce_count;
#define sched_list_lock uk_sched_list_lock
#else
static uk_smp_lock_t sched_list_lock = UK_SMP_LOCK_INITIALIZER();
#endif
__u8 uk_sched_cpu_parked[UK_SCHED_NCPU] __align(64);

static __u64 sched_cpu_ready = 1;
static unsigned int sched_cpu_rr;
static unsigned int sched_cpu_nthr[UK_SCHED_NCPU];
/* The APs' together: one read is a snapshot of them all */
static unsigned int sched_ap_nthr;

static void sched_nthr_add(unsigned int cpu)
{
	if (cpu)
		__atomic_fetch_add(&sched_ap_nthr, 1, __ATOMIC_RELEASE);
	__atomic_fetch_add(&sched_cpu_nthr[cpu], 1, __ATOMIC_RELEASE);
}

static void sched_nthr_sub(unsigned int cpu)
{
	__atomic_fetch_sub(&sched_cpu_nthr[cpu], 1, __ATOMIC_RELEASE);
	/* The last AP thread gone: CPU 0 may be waiting on a far timer
	 * with nothing else to wake it (hyperlight_step_halt())
	 */
	if (cpu && __atomic_sub_fetch(&sched_ap_nthr, 1, __ATOMIC_SEQ_CST) == 0)
		ukplat_smp_kick(0);
}

#if CONFIG_UKPLAT_SMP_SYNC && CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && \
    CONFIG_LIBPOSIX_MMAP
extern void uk_process_note_thread_cpu(struct uk_thread *t, unsigned int cpu);
extern void uk_process_post_switch_cpu(unsigned int cpu);
extern void uk_process_reset_thread_cpumask(struct uk_thread *t,
					    unsigned int cpu);
#define sched_note_thread_cpu(t, cpu)	uk_process_note_thread_cpu((t), (cpu))
#define sched_post_switch_cpu(cpu)	uk_process_post_switch_cpu(cpu)
#define sched_reset_thread_cpumask(t, cpu) \
	uk_process_reset_thread_cpumask((t), (cpu))
#else
#define sched_note_thread_cpu(t, cpu)	do { (void)(t); (void)(cpu); } while (0)
#define sched_post_switch_cpu(cpu)	do { (void)(cpu); } while (0)
#define sched_reset_thread_cpumask(t, cpu) \
	do { (void)(t); (void)(cpu); } while (0)
#endif

void uk_sched_migrate_thread_cpu(struct uk_thread *t, unsigned int from_cpu,
				 unsigned int to_cpu)
{
	UK_ASSERT(t);
	UK_ASSERT(from_cpu < UK_SCHED_NCPU && to_cpu < UK_SCHED_NCPU);
	UK_ASSERT(from_cpu != to_cpu);

	/* Increment destination before decrementing source so sched_ap_nthr
	 * never transiently reaches zero during an AP-to-AP migration.
	 */
	sched_nthr_add(to_cpu);
	sched_nthr_sub(from_cpu);
#if CONFIG_UKPLAT_SMP_SYNC
	if (to_cpu < 64)
		__atomic_fetch_or(&t->cpu_seen, 1ULL << to_cpu,
				  __ATOMIC_SEQ_CST);
#endif
	sched_note_thread_cpu(t, to_cpu);
	__atomic_store_n(&t->cpu, to_cpu, __ATOMIC_RELEASE);
}

static void sched_list_add(struct uk_sched *s, struct uk_thread *t)
{
	unsigned long flags = uk_smp_lock(&sched_list_lock);

	UK_TAILQ_INSERT_TAIL(&s->thread_list, t, thread_list);
	uk_smp_unlock(&sched_list_lock, flags);
}

static void sched_list_del(struct uk_sched *s, struct uk_thread *t)
{
	unsigned long flags = uk_smp_lock(&sched_list_lock);

	UK_TAILQ_REMOVE(&s->thread_list, t, thread_list);
	uk_smp_unlock(&sched_list_lock, flags);
}

void uk_sched_cpu_ready(unsigned int cpu)
{
	UK_ASSERT(cpu < UK_SCHED_NCPU);
	__atomic_fetch_or(&sched_cpu_ready, 1ULL << cpu, __ATOMIC_SEQ_CST);
}

int uk_sched_cpu_is_ready(unsigned int cpu)
{
	UK_ASSERT(cpu < UK_SCHED_NCPU);
	return !!(__atomic_load_n(&sched_cpu_ready, __ATOMIC_ACQUIRE) &
		  (1ULL << cpu));
}

unsigned int uk_sched_cpu_nthreads(unsigned int cpu)
{
	UK_ASSERT(cpu < UK_SCHED_NCPU);
	return __atomic_load_n(&sched_cpu_nthr[cpu], __ATOMIC_ACQUIRE);
}

unsigned int uk_sched_ap_nthreads(void)
{
	return __atomic_load_n(&sched_ap_nthr, __ATOMIC_ACQUIRE);
}

unsigned int uk_sched_cpu_next(void)
{
	__u64 ready = __atomic_load_n(&sched_cpu_ready, __ATOMIC_ACQUIRE);
	struct uk_sched *s = uk_sched_current();
	unsigned int cand[UK_SCHED_NCPU];
	unsigned int start, i, nready = 0;
	unsigned int best_cpu = 0, best_load = ~0U;

	if (ready == 1)
		return 0;
	for (i = 0; i < UK_SCHED_NCPU; i++)
		if (ready & (1ULL << i))
			cand[nready++] = i;
	start = __atomic_fetch_add(&sched_cpu_rr, 1, __ATOMIC_RELAXED) % nready;
	if (!s || !s->cpu_load)
		return cand[start];
	for (i = 0; i < nready; i++) {
		unsigned int cpu = cand[(start + i) % nready];
		unsigned int load = s->cpu_load(s, cpu);

		if (load < best_load) {
			best_load = load;
			best_cpu = cpu;
			if (load == 0)
				break;
		}
	}
	return best_cpu;
}

int uk_sched_start(struct uk_sched *s)
{
	struct uk_thread *main_thread;
	uintptr_t tlsp;
	uintptr_t auxsp;
	int ret;

	UK_ASSERT(s);
	UK_ASSERT(s->sched_start);
	UK_ASSERT(!s->is_started);
	UK_ASSERT(!uk_thread_current()); /* No other thread runs */

	/* Allocate an `uk_thread` instance for current context
	 * NOTE: We assume that if we have a TLS pointer, it points to
	 *       an TLS that is derived from the Unikraft TLS template.
	 */
	tlsp = uk_lcpu_tlsp_get();
	auxsp = uk_pcpuvar_current_get(UK_LCPU_AUXSP_SYM);
	main_thread = uk_thread_create_bare(s->a,
					    0x0, 0x0, auxsp,
					    tlsp, !(!tlsp), false,
					    "init", NULL, NULL);
	if (!main_thread) {
		ret = -ENOMEM;
		goto err_out;
	}
	main_thread->sched = s;

	/* Because `main_thread` acts as container for storing the current
	 * context, it does not have IP and SP set. We have to manually mark
	 * the thread as RUNNABLE.
	 */
	uk_thread_set_runnable(main_thread);
	uk_thread_pin(main_thread);
	main_thread->cpu = 0;
	main_thread->oncpu = 1;

	/* Set main_thread as current scheduled thread */
	uk_pcpuvar_current_set(__uk_sched_thread_current, main_thread);

	/* Add main to the scheduler's thread list */
	sched_list_add(s, main_thread);
	sched_nthr_add(0);

	/* Enable scheduler, like time slicing, etc. and notify that `s`
	 * has an (already) scheduled thread
	 */
	ret = s->sched_start(s, main_thread);
	if (ret < 0)
		goto err_unset_thread_current;
	s->is_started = true;

#if CONFIG_LIBUKSCHED_STATS
	s->start_time = (__u64)ukplat_monotonic_clock();
#endif /* CONFIG_LIBUKSCHED_STATS */

	return 0;

err_unset_thread_current:
	uk_pcpuvar_current_set(__uk_sched_thread_current, NULL);
	uk_thread_release(main_thread);
err_out:
	return ret;
}

unsigned int uk_sched_thread_gc(struct uk_sched *sched)
{
	unsigned int cpu = uk_sched_cpu_idx();
	struct uk_thread *thread;
	unsigned int num = 0;
	unsigned long flags;

	/* A destructor that makes a thread collects them too (see
	 * uk_sched_thread_gc_current()): not from within this walk, whose
	 * next entry it could release.  Each CPU frees only what exited
	 * there: those threads are off its stack once it runs this.
	 */
	if (sched->collecting[cpu])
		return 0;
	sched->collecting[cpu] = true;

	for (;;) {
		flags = uk_sched_cpu_lock(cpu);
		thread = UK_TAILQ_FIRST(&sched->exited_threads[cpu]);
		if (thread)
			UK_TAILQ_REMOVE(&sched->exited_threads[cpu], thread,
					thread_list);
		uk_sched_cpu_unlock(cpu, flags);
		if (!thread)
			break;

		UK_ASSERT(thread != uk_thread_current());
		UK_ASSERT(uk_thread_is_exited(thread));

		uk_pr_debug("%p: garbage collect thread %p (%s)\n",
			    sched, thread,
			    thread->name ? thread->name : "<unnamed>");

		if (thread->_gc_fn)
			thread->_gc_fn(thread,  thread->_gc_argp);
		uk_thread_release(thread);
		sched_nthr_sub(cpu);
		++num;
	}

	sched->collecting[cpu] = false;
	return num;
}

void uk_sched_thread_gc_current(void)
{
	struct uk_sched *s = uk_sched_current();
	unsigned long flags;

	if (!s)
		return;
	/* As the idle thread does it */
	flags = uk_lcpu_save_irqf();
	uk_sched_thread_gc(s);
	uk_lcpu_restore_irqf(flags);
}

/* Take @t off its home CPU's queues; from here nothing queues it */
static void sched_thread_stop(struct uk_sched *s, struct uk_thread *t)
{
	unsigned int cpu;
	unsigned long flags;

	flags = uk_sched_thread_lock(t, &cpu);
	uk_thread_flags_set(t, UK_THREADF_STOP);
	s->thread_remove(s, t);
	uk_sched_cpu_unlock(cpu, flags);
}

/*
 * A thread counts on its CPU (uk_sched_cpu_nthreads()) until it is
 * gone: a thread that ends itself, until that CPU has collected it.
 */
static void sched_thread_unlist(struct uk_sched *s, struct uk_thread *t,
				bool uncount)
{
	unsigned int cpu = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);

	t->sched = NULL;
	sched_list_del(s, t);
	if (uncount)
		sched_nthr_sub(cpu);
}

/*
 * The current thread ends itself.  Its CPU frees it, from another
 * thread, once it has switched away (uk_sched_thread_gc()).
 */
static void __noreturn sched_thread_exit_self(struct uk_sched *sched,
					      struct uk_thread *thread)
{
	unsigned int cpu;
	unsigned long flags;

	/* Pin and run termination callbacks before detaching so teardown
	 * locks can block and wake without migrating off this CPU.
	 */
	uk_thread_pin(thread);
	uk_thread_set_exited(thread);
	if (uk_thread_in_waitq(thread))
		uk_waitq_cancel(thread);
	sched_thread_stop(sched, thread);
	cpu = uk_sched_cpu_idx();
	UK_ASSERT(cpu == __atomic_load_n(&thread->cpu, __ATOMIC_RELAXED));
	sched_thread_unlist(sched, thread, false);

	uk_pr_debug("%p: thread %p (%s) on gc list\n",
		    sched, thread, thread->name ? thread->name : "<unnamed>");
	flags = uk_sched_cpu_lock(cpu);
	UK_TAILQ_INSERT_TAIL(&sched->exited_threads[cpu], thread,
			     thread_list);
	uk_sched_cpu_unlock(cpu, flags);

	/* leave this thread */
	sched->yield(sched); /* we won't return */
	UK_CRASH("Unexpectedly returned to exited thread %p\n", thread);
}

static DEFINE_WAIT_QUEUE(sched_oncpu_wq);

static inline bool sched_oncpu_cleared(struct uk_thread *thread)
{
	__u32 val = __atomic_load_n(&thread->oncpu, __ATOMIC_ACQUIRE);

	while (val != 0) {
		if (val & 2U)
			return false;
		if (__atomic_compare_exchange_n(&thread->oncpu, &val,
						val | 2U, false,
						__ATOMIC_SEQ_CST,
						__ATOMIC_ACQUIRE))
			return false;
	}
	return true;
}

#if CONFIG_UKPLAT_SMP_SYNC
static struct uk_thread *sched_mig_thread[UK_SCHED_NCPU];
static unsigned int sched_mig_target[UK_SCHED_NCPU];
static bool sched_mig_reset_exec[UK_SCHED_NCPU];

static inline void sched_flush_local_tlb(void)
{
#if defined(__x86_64__)
	unsigned long r;

	__asm__ __volatile__("mov %%cr4, %0" : "=r"(r));
	if (r & 0x80UL) {
		__asm__ __volatile__("mov %0, %%cr4"
				     : : "r"(r & ~0x80UL) : "memory");
		__asm__ __volatile__("mov %0, %%cr4" : : "r"(r) : "memory");
		ukplat_smp_note_local_full_flush(uk_sched_cpu_idx());
		return;
	}
	__asm__ __volatile__("mov %%cr3, %0\n\tmov %0, %%cr3"
			     : "=r"(r) : : "memory");
	ukplat_smp_note_local_full_flush(uk_sched_cpu_idx());
#elif defined(__aarch64__)
	__asm__ __volatile__("dsb nshst\n\t"
			     "tlbi vmalle1\n\t"
			     "dsb nsh\n\t"
			     "isb"
			     : : : "memory");
	ukplat_smp_note_local_full_flush(uk_sched_cpu_idx());
#endif
}

int uk_sched_stage_migrate(struct uk_thread *prev, unsigned int from_cpu,
			   unsigned int to_cpu, bool reset_exec)
{
	if (!prev || !prev->sched || !prev->sched->finish_migrate ||
	    from_cpu >= UK_SCHED_NCPU || to_cpu >= UK_SCHED_NCPU ||
	    from_cpu == to_cpu)
		return 0;
	sched_mig_thread[from_cpu] = prev;
	sched_mig_target[from_cpu] = to_cpu;
	sched_mig_reset_exec[from_cpu] = reset_exec;
	__atomic_fetch_or(&prev->oncpu, 4U, __ATOMIC_RELEASE);
	return 1;
}

void uk_sched_migrate_self(unsigned int target_cpu)
{
	struct uk_thread *t = uk_thread_current();
	unsigned int me = uk_sched_cpu_idx();

	if (!t || target_cpu == me || target_cpu >= UK_SCHED_NCPU ||
	    !uk_sched_cpu_is_ready(target_cpu))
		return;
	t->migrate_to = target_cpu + 1;
	uk_sched_yield();
}

void uk_sched_migrate_self_exec(unsigned int target_cpu)
{
	struct uk_thread *t = uk_thread_current();
	unsigned int me = uk_sched_cpu_idx();

	if (!t || target_cpu == me || target_cpu >= UK_SCHED_NCPU ||
	    !uk_sched_cpu_is_ready(target_cpu))
		return;
	t->migrate_to = (target_cpu + 1) | UK_SCHED_MIGRATE_EXEC_FLAG;
	uk_sched_yield();
}
#endif

void uk_sched_post_switch(__u32 *prev_oncpu)
{
	__u32 old;

#if CONFIG_UKPLAT_SMP_SYNC
	unsigned int me = uk_sched_cpu_idx();
	struct uk_thread *mig = sched_mig_thread[me];

	sched_post_switch_cpu(me);
	if (mig) {
		unsigned int to_cpu = sched_mig_target[me];
		bool reset_exec = sched_mig_reset_exec[me];
		unsigned int lo = MIN(me, to_cpu), hi = MAX(me, to_cpu);
		struct uk_sched *s = mig->sched;
		unsigned long flags_lo, flags_hi;
		int kick = 0;

		UK_ASSERT(&mig->oncpu == prev_oncpu);
		sched_mig_thread[me] = NULL;
		sched_mig_reset_exec[me] = false;
		flags_lo = uk_sched_cpu_lock(lo);
		flags_hi = uk_sched_cpu_lock(hi);
		old = __atomic_exchange_n(prev_oncpu, 0U, __ATOMIC_SEQ_CST);
		if (reset_exec) {
			sched_flush_local_tlb();
			if (to_cpu < 64)
				__atomic_store_n(&mig->cpu_seen,
						 1ULL << to_cpu,
						 __ATOMIC_SEQ_CST);
			sched_reset_thread_cpumask(mig, to_cpu);
		}
		if (s && s->finish_migrate)
			kick = s->finish_migrate(s, mig, me, to_cpu);
		uk_sched_cpu_unlock(hi, flags_hi);
		uk_sched_cpu_unlock(lo, flags_lo);
		if (old & 2U)
			uk_waitq_wake_up(&sched_oncpu_wq);
		if (kick)
			ukplat_smp_kick(to_cpu);
		return;
	}
#endif
	old = __atomic_exchange_n(prev_oncpu, 0U, __ATOMIC_SEQ_CST);
	if (old & 2U)
		uk_waitq_wake_up(&sched_oncpu_wq);
}

/*
 * End @thread, which is not the current thread, and free it.  It may be
 * running on its home CPU: once stopped it is never queued again, so it
 * leaves that CPU at its next block or yield.  Wait for that before its
 * wait ticket is cancelled (a woken thread still on its CPU unlinks the
 * ticket itself), the termination table runs and its stack goes.
 *
 * On SMP a scheduler-owned worker completes remote requests. The
 * requester may itself be stopped before this operation completes.
 */
static void sched_thread_end_other(struct uk_sched *sched,
				   struct uk_thread *thread)
{
	sched_thread_stop(sched, thread);

	if (!uk_lcpu_irqs_disabled() &&
	    uk_thread_current() != uk_sched_idle_thread(sched,
							uk_sched_cpu_idx())) {
		uk_waitq_wait_event(&sched_oncpu_wq,
				    sched_oncpu_cleared(thread));
	} else {
		while (__atomic_load_n(&thread->oncpu, __ATOMIC_ACQUIRE)) {
			ukplat_smp_poll();
			uk_arch_spinwait();
		}
	}

	/* It may have blocked once more on its way off the CPU */
	sched_thread_stop(sched, thread);
	if (uk_thread_in_waitq(thread))
		uk_waitq_cancel(thread);
	sched_thread_unlist(sched, thread, true);
	/* causes calling termination table */
	uk_thread_set_exited(thread);
	/* free thread resources immediately */
	uk_thread_release(thread);
}

#if CONFIG_UKPLAT_SMP_SYNC
static uk_smp_lock_t reap_lock = UK_SMP_LOCK_INITIALIZER();
static DEFINE_WAIT_QUEUE(reap_done_wq);
static struct uk_thread *reaper, *reap_head, **reap_tail = &reap_head;
static __u64 reap_issued, reap_done;

static void __noreturn sched_reaper(void)
{
	for (;;) {
		unsigned long flags = uk_smp_lock(&reap_lock);
		struct uk_thread *t = reap_head;
		__u64 ticket;

		if (!t) {
			uk_thread_block(uk_thread_current());
			uk_smp_unlock(&reap_lock, flags);
			uk_sched_yield();
			continue;
		}
		ticket = t->reap_ticket;
		reap_head = t->reap_next;
		if (!reap_head)
			reap_tail = &reap_head;
		uk_smp_unlock(&reap_lock, flags);
		sched_thread_end_other(t->sched, t);
		__atomic_store_n(&reap_done, ticket, __ATOMIC_RELEASE);
		uk_waitq_wake_up(&reap_done_wq);
	}
}

int uk_sched_reaper_start(struct uk_sched *s)
{
	reaper = uk_sched_thread_create_fn0(s, sched_reaper, 0, 0,
					   false, false, "reaper", NULL, NULL);
	if (!reaper)
		return -ENOMEM;
	uk_thread_pin(reaper);
	return 0;
}

static void sched_reap_remote(struct uk_sched *s, struct uk_thread *t)
{
	unsigned long flags;
	__u64 ticket;

	sched_thread_stop(s, t);
	flags = uk_smp_lock(&reap_lock);
	ticket = t->reap_ticket = ++reap_issued;
	*reap_tail = t;
	reap_tail = &t->reap_next;
	uk_smp_unlock(&reap_lock, flags);
	uk_thread_wake(reaper);
	/* No pointer into a caller or victim survives this wait. */
	if (!uk_lcpu_irqs_disabled() &&
	    uk_thread_current() != uk_sched_idle_thread(s,
							uk_sched_cpu_idx())) {
		uk_waitq_wait_event(&reap_done_wq,
			__atomic_load_n(&reap_done, __ATOMIC_ACQUIRE) >=
			ticket);
	} else {
		while (__atomic_load_n(&reap_done, __ATOMIC_ACQUIRE) < ticket) {
			ukplat_smp_poll();
			uk_arch_spinwait();
		}
	}
}
#endif

void uk_sched_thread_terminate(struct uk_thread *thread)
{
	struct uk_sched *sched;
	__u32 old;

	UK_ASSERT(thread);
	/* One end per thread: it may end itself while another CPU ends it */
	old = __atomic_fetch_or(&thread->flags, UK_THREADF_DYING,
				__ATOMIC_ACQ_REL);
	if ((old & UK_THREADF_DYING) && thread != uk_thread_current())
		return;
	sched = thread->sched;
	UK_ASSERT(sched);
	if (thread == uk_thread_current()) {
		if (!(old & UK_THREADF_DYING))
			sched_thread_exit_self(sched, thread);
		/* Another CPU ends us and waits for us to leave: block */
		for (;;) {
			uk_thread_block(thread);
			sched->yield(sched);
		}
	}
#if CONFIG_UKPLAT_SMP_SYNC
	if (reaper && uk_thread_current() != reaper &&
	    (uk_sched_cpu_idx() || !uk_lcpu_irqs_disabled())) {
		sched_reap_remote(sched, thread);
		return;
	}
#endif
	sched_thread_end_other(sched, thread);
}

/* This function has the __noreturn attribute set */
void uk_sched_thread_exit2(uk_thread_gc_t gc_fn, void *gc_argp)
{
	struct uk_thread *t = uk_thread_current();

	t->_gc_fn   = gc_fn;
	t->_gc_argp = gc_argp;
	uk_sched_thread_terminate(t);
	UK_CRASH("Unexpectedly returned to exited thread %p\n", t);
}

/* This function has the __noreturn attribute set */
void uk_sched_thread_exit(void)
{
	uk_sched_thread_exit2(NULL, NULL);
}

void uk_sched_thread_sleep(__nsec nsec)
{
	struct uk_thread *thread;

	thread = uk_thread_current();
	uk_thread_block_timeout(thread, nsec);
	uk_sched_yield();
}

int uk_sched_thread_add_cpu(struct uk_sched *s, struct uk_thread *t,
			    unsigned int cpu)
{
	unsigned int assist = 0;
	unsigned long flags;
	int kick = 0;
	int rc;

	UK_ASSERT(s);
	UK_ASSERT(t);
	UK_ASSERT(!t->sched);
	UK_ASSERT(cpu < UK_SCHED_NCPU);
	UK_ASSERT(__atomic_load_n(&sched_cpu_ready, __ATOMIC_ACQUIRE) &
		  (1ULL << cpu));

	__atomic_store_n(&t->cpu, cpu, __ATOMIC_RELEASE);
	sched_note_thread_cpu(t, cpu);
	t->oncpu = 0;
	t->sched = s;
	sched_list_add(s, t);
	sched_nthr_add(cpu);

	flags = uk_sched_cpu_lock(cpu);
	rc = s->thread_add(s, t);
	if (rc >= 0 && uk_thread_is_runnable(t)) {
		kick = uk_sched_cpu_needs_kick(cpu);
		if (s->assist_ap)
			assist = s->assist_ap(s, cpu);
	}
	uk_sched_cpu_unlock(cpu, flags);

	if (rc < 0) {
		sched_thread_unlist(s, t, true);
		return rc;
	}
	if (kick)
		ukplat_smp_kick(cpu);
	if (assist && (!kick || assist - 1 != cpu))
		ukplat_smp_kick(assist - 1);
	return rc;
}

int uk_sched_thread_add(struct uk_sched *s, struct uk_thread *t)
{
	/* Kernel threads stay with the boot CPU: drivers and the
	 * platform's host interface run there.
	 */
	uk_thread_pin(t);
	return uk_sched_thread_add_cpu(s, t, 0);
}

int uk_sched_thread_remove(struct uk_thread *t)
{
	struct uk_sched *s;
	unsigned int cpu;
	unsigned long flags;

	UK_ASSERT(t);
	UK_ASSERT(t->sched);

	s = t->sched;
	flags = uk_sched_thread_lock(t, &cpu);
	s->thread_remove(s, t);
	uk_sched_cpu_unlock(cpu, flags);
	sched_thread_unlist(s, t, true);
	return 0;
}

UK_SYSCALL_R_DEFINE(int, sched_yield)
{
	uk_sched_yield();
	return 0;
}

void uk_sched_dumpk_threads(int klvl, struct uk_sched *s)
{
	struct uk_thread *t, *tmp;

	if (uk_sched_current() == s) {
		/* Let the scheduler update the thread execution time
		 * of the current thread with a forced context switch.
		 */
		uk_sched_yield();
	}

	uk_printk(klvl, "sched %p:\n", s);
	uk_sched_foreach_thread_safe(s, t, tmp) {
		uk_printk(klvl,
			  " + thread %p (%s), ctx: %p, "
			  "execution time: %"__PRInsec".%06"__PRInsec"s, "
			  "flags: %c%c%c%c%c\n",
			  t, t->name ? t->name : "<unnamed>",
			  &t->ctx,
			  ukarch_time_nsec_to_sec(t->exec_time),
			  ukarch_time_nsec_to_usec(t->exec_time) % 1000000,
			  (t->flags & UK_THREADF_RUNNABLE) ? 'R' : '-',
			  (t->flags & UK_THREADF_EXITED)   ? 'D' : '-',
			  (t->flags & UK_THREADF_ECTX)     ? 'E' : '-',
			  (t->flags & UK_THREADF_AUXSP)    ? 'A' : '-',
			  (t->flags & UK_THREADF_UKTLS)    ? 'T' : '-');
	}
}

UK_SYSCALL_R_DEFINE(int, sched_getaffinity, int, pid, long, cpusetsize,
						unsigned long*, mask)
{
	unsigned int n = ukplat_smp_count();
	unsigned int i;

	/* Applications count CPUs with this: report every CPU the platform
	 * provides.  There is no placement; any thread may run anywhere.
	 */
	if (unlikely(cpusetsize <= 0 || !mask))
		return -EINVAL;
	if (unlikely((unsigned long)cpusetsize * 8 < n))
		return -EINVAL;
	memset(mask, 0, cpusetsize);
	for (i = 0; i < n; i++)
		mask[i / (8 * sizeof(*mask))] |=
			1UL << (i % (8 * sizeof(*mask)));

	return cpusetsize;
}

UK_SYSCALL_R_DEFINE(int, sched_setaffinity, int, pid, long, cpusetsize,
						unsigned long*, mask)
{
	UK_WARN_STUBBED();
	return 0;
}

#define MEMBARRIER_SUPPORTED_CMDS (\
	MEMBARRIER_CMD_GLOBAL | \
	MEMBARRIER_CMD_GLOBAL_EXPEDITED | \
	MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED | \
	MEMBARRIER_CMD_PRIVATE_EXPEDITED | \
	MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED | \
	MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE | \
	MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE)

UK_LLSYSCALL_R_DEFINE(int, membarrier, int, cmd, unsigned int, flags,
		      int __unused, cpu_id)
{
	/*
	 * membarrier is intended as an optimized alternative to using SMP-safe
	 * memory barriers in threads that might run in parallel.
	 * In essence, it allows threads in the fast path to proceed without
	 * barriers, while providing a safe option to trigger a barrier between
	 * running threads on demand with the `membarrier` syscall.
	 * Only threads actively executing on different cores are affected,
	 * since sleeping threads are implicitly already "barriered".
	 *
	 * Without SMP support membarrier is a no-op, since only a single thread
	 * -- the one calling membarrier -- can run at one time.
	 * With SMP support, ukplat_smp_sync() returns after every other CPU in
	 * the guest has executed a full barrier.  All threads share one
	 * address space, so the private and global commands are alike, and
	 * no registration is needed.
	 */
	if (unlikely(flags))
		return -EINVAL;
	switch (cmd) {
	case MEMBARRIER_CMD_QUERY:
		return MEMBARRIER_SUPPORTED_CMDS;
	case MEMBARRIER_CMD_GLOBAL:
	case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
		ukplat_smp_sync();
		return 0;
	case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
	case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
		/* Nothing to register: every command covers every CPU */
		return 0;
	default:
		return -EINVAL;
	}
}
