/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 * Copyright (c) 2022, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/config.h>
#include <sys/types.h>
#include <stddef.h>
#include <errno.h>
#include <uk/config.h>
#include <uk/syscall.h>

struct uk_thread *pprocess_thread_main;

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
#include <signal.h> /* SIGCHLD */

#include <uk/bitops/bitmap.h>
#include <uk/list.h>
#include <uk/alloc.h>
#include <uk/sched.h>
#include <uk/thread.h>
#include <uk/init.h>
#include <uk/errptr.h>
#include <uk/essentials.h>
#include <uk/plat/config.h>
#include <uk/process.h>

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "signal/signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#include "process.h"

/**
 * System global lists
 * NOTE: We pre-allocate PID/TID 0 which is reserved by the kernel.
 *       An application should never get PID/TID 0 assigned.
 */
static struct posix_thread *tid_thread[TIDMAP_SIZE];
uk_smp_lock_t tid_lock = UK_SMP_LOCK_INITIALIZER();
static unsigned long tid_map[UK_BITS_TO_LONGS(TIDMAP_SIZE)] = { [0] = 0x01UL };

/* Process Table */
struct posix_process *pid_process[TIDMAP_SIZE];
UK_LIST_HEAD(pprocess_all_list);
static __u64 pthread_next_seq;
static __u64 pprocess_next_seq;

/**
 * Thread-local posix_thread reference
 */
__uk_tls struct posix_thread *pthread_self = NULL;
static __sptr pthread_uktls_off;
static int pthread_uktls_ready;

static void pthread_uktls_record_self(void)
{
	struct uk_thread *cur;
	__uptr tlsp;

	if (likely(__atomic_load_n(&pthread_uktls_ready, __ATOMIC_ACQUIRE)))
		return;
	cur = uk_thread_current();
	tlsp = uk_lcpu_tlsp_get();
	if (!tlsp || (cur && (!(uk_thread_flags(cur) & UK_THREADF_UKTLS) ||
			      tlsp != cur->uktlsp)))
		return;
	pthread_uktls_off = (__sptr)((__uptr)&pthread_self - tlsp);
	__atomic_store_n(&pthread_uktls_ready, 1, __ATOMIC_RELEASE);
}

struct posix_thread **uk_pthread_slot(struct uk_thread *t)
{
	if (!t || !(uk_thread_flags(t) & UK_THREADF_UKTLS) || !t->uktlsp)
		return NULL;
	if (unlikely(!__atomic_load_n(&pthread_uktls_ready, __ATOMIC_ACQUIRE)))
		return NULL;
	return (struct posix_thread **)(t->uktlsp + pthread_uktls_off);
}

struct posix_thread *uk_pthread_of(const struct uk_thread *t)
{
	struct posix_thread *const *slot;

	if (!t || !(uk_thread_flags(t) & UK_THREADF_UKTLS) || !t->uktlsp)
		return NULL;
	if (unlikely(!__atomic_load_n(&pthread_uktls_ready, __ATOMIC_ACQUIRE)))
		return NULL;
	slot = (struct posix_thread *const *)(t->uktlsp + pthread_uktls_off);
	return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
}

/**
 * Helpers to find and reserve a `pid_t`
 */
/* Whether @id names a process group or a session that still has members */
static bool tid_names_group(unsigned long id)
{
	struct posix_process *p;

	uk_pprocess_foreach(p) {
		if ((unsigned long)p->pgid == id || (unsigned long)p->sid == id)
			return true;
	}
	return false;
}

static inline pid_t find_free_tid(void)
{
	static pid_t prev = 0;
	unsigned long found = prev;
	unsigned long tries;

	for (tries = 0; tries < TIDMAP_SIZE; tries++) {
		/* search starting from last position */
		found = uk_find_next_zero_bit(tid_map, TIDMAP_SIZE, found + 1);
		if (found == TIDMAP_SIZE) {
			/* search again starting from the beginning */
			found = uk_find_first_zero_bit(tid_map, TIDMAP_SIZE);
		}
		if (found == TIDMAP_SIZE)
			break;
		/* As Linux, keep a pid that still names a group or session
		 * out of use: given out, it would join a stranger's group
		 * (kill(-pgid)) and refuse its owner setsid()
		 */
		if (!pid_process[found] && !tid_names_group(found)) {
			prev = found;
			return found;
		}
	}

	/* no free PID */
	uk_pr_err("Could not allocate TID: Out of TIDs (configured max: %d)\n",
		  CONFIG_LIBPOSIX_PROCESS_MAX_PID);
	return -1;
}

static pid_t find_and_reserve_tid(void)
{
	pid_t tid;

	unsigned long flags = uk_smp_lock(&tid_lock);

	tid = find_free_tid();
	if (tid > 0)
		uk_set_bit(tid, tid_map);
	uk_smp_unlock(&tid_lock, flags);
	return tid;
}

static void release_tid(pid_t tid)
{
	UK_ASSERT(tid > 0 && tid <= CONFIG_LIBPOSIX_PROCESS_MAX_PID);

	uk_clear_bit(tid, tid_map);
}

/* Allocate a thread for a process */
struct posix_thread *pprocess_create_pthread(struct posix_process *pprocess,
					     struct uk_thread *th)
{
	struct posix_thread **slot;
	struct posix_thread *pthread;
	struct uk_alloc *a;
	pid_t tid;
	unsigned long flags;
	int err;

	UK_ASSERT(pprocess);
	UK_ASSERT(pprocess->_a);
	pthread_uktls_record_self();
	slot = uk_pthread_slot(th);
	UK_ASSERT(slot);

	/* Take allocator from process */
	a = pprocess->_a;

	tid = find_and_reserve_tid();
	if (unlikely(tid < 0)) {
		err = -EAGAIN;
		goto err_out;
	}

	pthread = uk_zalloc(a, sizeof(*pthread));
	if (unlikely(!pthread)) {
		err = -ENOMEM;
		goto err_free_tid;
	}

	pthread->_a = a;
	pthread->refs = 1;
	pthread->process = pprocess;
	pthread->parent = uk_pthread_current();
	pthread->tid = tid;
	pthread->thread = th;
	uk_semaphore_init(&pthread->wait_semaphore, 0);

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	err = pprocess_signal_tdesc_alloc(pthread);
	if (unlikely(err)) {
		uk_pr_err("Could not allocate signal descriptor\n");
		/* Handle rollback manually to avoid adding more
		 * signal conditionals.
		 */
		uk_free(a, pthread);
		goto err_free_tid;
	}
	err = pprocess_signal_tdesc_init(pthread);
	if (unlikely(err)) {
		uk_pr_err("Could not initialize signal descriptor\n");
		/* Handle rollback manually to avoid adding more
		 * signal conditionals.
		 */
		pprocess_signal_tdesc_free(pthread);
		uk_free(a, pthread);
		goto err_free_tid;
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	/* Store reference to pthread with TID */
	flags = uk_smp_lock(&tid_lock);
	if (pprocess->exiting) {
		uk_smp_unlock(&tid_lock, flags);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
		pprocess_signal_tdesc_free(pthread);
#endif
		uk_free(a, pthread);
		err = -EAGAIN;
		goto err_free_tid;
	}
	__atomic_store_n(slot, pthread, __ATOMIC_RELEASE);
	pprocess_get(pprocess);
	tid_thread[tid] = pthread;

	/* Add to parent's list of threads */
	pthread->seq = ++pthread_next_seq;
	uk_list_add_tail(&pthread->thread_list_entry, &pprocess->threads);
	uk_smp_unlock(&tid_lock, flags);

	uk_pr_debug("Process PID %d: New thread TID %d\n",
		    (int) pprocess->pid, (int) pthread->tid);
	return pthread;

err_free_tid:
	flags = uk_smp_lock(&tid_lock);
	release_tid(tid);
	uk_smp_unlock(&tid_lock, flags);
err_out:
	return ERR2PTR(err);
}

/* Free thread that is part of a process
 * NOTE: The process is not released here when its thread list
 *       becomes empty.
 */
bool pprocess_release_pthread(struct posix_thread *pthread)
{
	struct posix_process *p;
	struct posix_thread **slot;
	unsigned long flags;
	bool last;

	UK_ASSERT(pthread);
	UK_ASSERT(pthread->_a);
	UK_ASSERT(pthread->process);
	p = pthread->process;
	slot = uk_pthread_slot(pthread->thread);
	UK_ASSERT(slot);

	uk_pr_debug("pid %d: Release tid %d\n",
		    p->pid, pthread->tid);

	flags = uk_smp_lock(&tid_lock);
	__atomic_store_n(slot, NULL, __ATOMIC_RELEASE);

	/* remove from process' thread list */
	uk_list_del_init(&pthread->thread_list_entry);

	/* The threads it created outlive it: their parent is gone, not
	 * this memory once freed (execve() and exit read their parent)
	 */
	for (unsigned long tid = uk_find_next_bit(tid_map, TIDMAP_SIZE, 1);
	     tid < TIDMAP_SIZE;
	     tid = uk_find_next_bit(tid_map, TIDMAP_SIZE, tid + 1)) {
		if (tid_thread[tid] && tid_thread[tid]->parent == pthread)
			tid_thread[tid]->parent = NULL;
	}

	/* release TID */
	release_tid(pthread->tid);
	tid_thread[pthread->tid] = NULL;
	last = !p->exiting && uk_list_empty(&p->threads);
	uk_smp_unlock(&tid_lock, flags);

	uk_waitq_wake_up(&p->peer_waitq);
	pthread_put(pthread);
	return last;
}

void pthread_get(struct posix_thread *pthread)
{
	__atomic_fetch_add(&pthread->refs, 1, __ATOMIC_RELAXED);
}

void pthread_put(struct posix_thread *pthread)
{
	struct posix_process *p = pthread->process;

	if (__atomic_sub_fetch(&pthread->refs, 1, __ATOMIC_ACQ_REL))
		return;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pprocess_signal_tdesc_free(pthread);
#endif
	uk_free(pthread->_a, pthread);
	pprocess_put(p);
}

int uk_posix_process_create_pthread(struct uk_thread *thread)
{
	struct posix_process *pprocess;
	struct posix_thread *pthread;

	pprocess = uk_pprocess_current();
	UK_ASSERT(pprocess);

	pthread = pprocess_create_pthread(pprocess, thread);
	if (unlikely(PTRISERR(pthread)))
		return PTR2ERR(pthread);

	return 0;
}

/* Create a new posix process for a given thread */
struct posix_process *pprocess_create(struct uk_alloc *a,
				      struct uk_thread *thread,
				      struct uk_thread *parent)
{
	struct posix_thread  *parent_pthread  = NULL;
	struct posix_process *parent_pprocess = NULL;
	struct posix_thread  **pthread;
	struct posix_thread  *_pthread;
	struct posix_process *pprocess;
	struct posix_process *orig_pprocess;
	unsigned long flags;
	int ret;

	pthread_uktls_record_self();

	/* Retrieve a reference to the `pthread_self` pointer on the remote TLS:
	 * Allows us changing the pointer value.
	 */
	pthread = uk_pthread_slot(thread);
	UK_ASSERT(pthread);

	if (parent)
		parent_pthread = uk_pthread_of(parent);
	if (parent_pthread) {
		 /* if we have a parent pthread,
		  *  it must have a surrounding pprocess
		  */
		UK_ASSERT(parent_pthread->process);

		parent_pprocess = parent_pthread->process;
	}

	/* Allocate pprocess structure */
	pprocess = uk_zalloc(a, sizeof(*pprocess));
	if (!pprocess) {
		ret = -ENOMEM;
		goto err_out;
	}
	pprocess->_a = a;
	pprocess->refs = 1;
	UK_INIT_LIST_HEAD(&pprocess->threads);
	UK_INIT_LIST_HEAD(&pprocess->children);
	UK_INIT_LIST_HEAD(&pprocess->all_list_entry);

	pprocess->state = POSIX_PROCESS_RUNNING;

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	ret = pprocess_signal_pdesc_alloc(pprocess);
	if (unlikely(ret)) {
		uk_pr_err("Could not allocate signal descriptor\n");
		/* Free manually as we can jump to err_free_pprocess
		 * after this allocation is successful.
		 */
		uk_free(a, pprocess);
		goto err_out;
	}
	ret = pprocess_signal_pdesc_init(pprocess);
	if (unlikely(ret)) {
		uk_pr_err("Could not initialize signal descriptor\n");
		goto err_free_pprocess;
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	uk_semaphore_init(&pprocess->exit_semaphore, 0);
	uk_waitq_init(&pprocess->vfork_waitq);
	uk_waitq_init(&pprocess->peer_waitq);

	/* Check if we have a pthread structure already for this thread
	 * or if we need to allocate one
	 */
	if (!__atomic_load_n(pthread, __ATOMIC_ACQUIRE)) {
		_pthread = pprocess_create_pthread(pprocess, thread);
		if (PTRISERR(_pthread)) {
			ret = PTR2ERR(_pthread);
			goto err_free_pprocess;
		}
		/* take thread id for process id */
		pprocess->pid = _pthread->tid;
		__atomic_store_n(pthread, _pthread, __ATOMIC_RELEASE);
	} else {
		/* Re-use existing pthread, re-link it and re-use its TID */
		UK_ASSERT((*pthread)->thread == thread);

		/* Remove thread from original process */
		flags = uk_smp_lock(&tid_lock);
		orig_pprocess = (*pthread)->process;
		uk_list_del(&(*pthread)->thread_list_entry);

		/* Re-assign thread to current process */
		(*pthread)->process = pprocess;
		pprocess_get(pprocess);
		pprocess->pid = (*pthread)->tid;
		(*pthread)->seq = ++pthread_next_seq;
		uk_list_add_tail(&(*pthread)->thread_list_entry,
				 &pprocess->threads);

		/* Update parent */
		(*pthread)->parent = parent_pthread;
		uk_smp_unlock(&tid_lock, flags);
		uk_waitq_wake_up(&orig_pprocess->peer_waitq);
		pprocess_put(orig_pprocess);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
		/* Reset signal state of this thread */
		ret = pprocess_signal_tdesc_init(*pthread);
		if (unlikely(ret)) {
			uk_pr_err("Could not initialize signal descriptor\n");
			goto err_free_pprocess;
		}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

		/* Release original process if it became empty of threads */
		if (uk_list_empty(&orig_pprocess->threads))
			pprocess_release(orig_pprocess);
	}

	/* Add to process table. No failure past this point. */
	if (unlikely((unsigned long)pprocess->pid >= ARRAY_SIZE(pid_process))) {
		uk_pr_err("Process limit reached, could not create new process\n");
		ret = -EAGAIN;
		goto err_free_pprocess;
	}

	flags = uk_smp_lock(&tid_lock);
	pprocess->parent = parent_pprocess;
	if (parent_pprocess) {
		uk_list_add_tail(&pprocess->child_list_entry,
				 &parent_pprocess->children);
		/* fork(2): the child is in its parent's group and session */
		pprocess->pgid = parent_pprocess->pgid;
		pprocess->sid = parent_pprocess->sid;
	} else {
		/* The first process leads its own group and session */
		pprocess->pgid = pprocess->pid;
		pprocess->sid = pprocess->pid;
	}
	pprocess->seq = ++pprocess_next_seq;
	pid_process[pprocess->pid] = pprocess;
	uk_list_add_tail(&pprocess->all_list_entry, &pprocess_all_list);
	uk_smp_unlock(&tid_lock, flags);

	uk_pr_debug("Process PID %d created (parent PID: %d)\n",
		    (int) pprocess->pid,
		    (int) ((pprocess->parent) ? pprocess->parent->pid : 0));
	return pprocess;

err_free_pprocess:
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pprocess_signal_pdesc_free(pprocess);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	uk_free(a, pprocess);
err_out:
	return ERR2PTR(ret);
}

static inline int raise_process_clone_event(struct uk_thread *child,
					    struct uk_thread *parent)
{
	struct posix_process_clone_event_data clone_data;
	struct clone_args cl_args;
	pid_t child_tid, child_pid;
	pid_t parent_tid, parent_pid;
	int ret;

	UK_ASSERT(child);

	child_tid = ukthread2tid(child);
	child_pid = ukthread2pid(child);

	if (parent) {
		parent_tid = ukthread2tid(parent);
		parent_pid = ukthread2pid(parent);
	} else {
		parent_tid = 0;
		parent_pid = 0;
	}

	/* We pass the flags used when creating a new process
	 * i.e. CLONE_VM | CLONE_VFORK | SIGCHLD.
	 */
	cl_args = (struct clone_args) {
		.flags       = CLONE_VM | CLONE_VFORK,
		.child_tid   = child_tid,
		.parent_tid  = parent_tid,
		.exit_signal = SIGCHLD,
	};

	clone_data = (struct posix_process_clone_event_data) {
		.cl_args = &cl_args,
		.cl_args_len = sizeof(cl_args),
		.child = child,
		.parent = parent,
		.ppid = parent_pid,
		.pid = child_pid,
		.tid = child_tid,
	};

	ret = pprocess_raise_clone_event(&clone_data);
	if (unlikely(ret < 0)) {
		uk_pr_err("clone event error (%d)\n", ret);
		return ret;
	}

	return 0;
}

#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS
pid_t uk_posix_process_run(uk_posix_process_mainlike_func fn,
			   int argc, const char *argv[])
{
	struct posix_process_execve_event_data execve_data;
	struct posix_process *child_process;
	struct uk_sched *s = uk_sched_current();
	struct uk_thread *parent;
	struct uk_thread *child;
	int ret;

	UK_ASSERT(s);

	parent = uk_thread_current();
	UK_ASSERT(ukthread2tid(parent) > 0);

	struct posix_process *p = uk_pprocess_current();

	ret = pprocess_begin_create(p);
	if (ret)
		return ret;
	/* Create container thread */
	child = uk_thread_create_container(uk_alloc_get_default(),
					   s->a_stack,
					   STACK_SIZE,
					   s->a_auxstack, 0, s->a_uktls,
					   false, "application", NULL, NULL);
	if (unlikely(!child)) {
		uk_pr_err("Could not create thread\n");
		pprocess_end_create(p);
		return -ENOMEM;
	}

	/* Create new process */
	child_process = pprocess_create(uk_alloc_get_default(), child, parent);
	if (unlikely(PTRISERR(child_process))) {
		ret = PTR2ERR(child_process);
		uk_pr_err("Could not create process (%d)\n", ret);
		goto err_free_thread;
	}

	ret = raise_process_clone_event(child, parent);
	if (unlikely(ret)) {
		uk_pr_err("clone event error (%d)\n", ret);
		goto err_free_process;
	}

	/* Raise the execve event */
	execve_data = (struct posix_process_execve_event_data) {
		.thread = child,
		.tid = ukthread2tid(child),
		.pid = ukthread2pid(child),
	};
	ret = pprocess_raise_execve_event(&execve_data);
	if (unlikely(ret < 0)) {
		uk_pr_err("exeve event error (%d)\n", ret);
		goto err_free_process;
	}

	/* Schedule the process */
	uk_thread_get(child);
	child_process->native_root = child;
	uk_thread_container_init_fn2(child,
				     (uk_thread_fn2_t)fn,
				     (void *)(unsigned long)argc,
				     (void *)argv);
	ret = uk_sched_thread_add(s, child);
	if (unlikely(ret < 0)) {
		uk_pr_err("Unable to add tid %d to scheduler (%d)\n",
			  ukthread2tid(child), ret);
		goto err_free_process;
	}

	pprocess_end_create(p);
	return execve_data.pid;

err_free_process:
	pprocess_release_unrun(child_process, child);
	pprocess_end_create(p);
	return ret;

err_free_thread:
	/* also issues exit events */
	uk_thread_release(child);
	pprocess_end_create(p);

	return ret;
}

void pprocess_release_unrun(struct posix_process *pprocess,
			    struct uk_thread *thread)
{
	/* No child of its caller's, as the call that made it failed: it
	 * ends with no exit signal and leaves no zombie to wait for
	 */
	unsigned long flags = uk_smp_lock(&tid_lock);

	if (pprocess->parent) {
		uk_list_del(&pprocess->child_list_entry);
		pprocess->parent = NULL;
	}
	uk_smp_unlock(&tid_lock, flags);
	/* Ends the process (see posix_thread_fini()), with exit events */
	uk_thread_release(thread);
	pprocess_release(pprocess);
}
#endif /* CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS */

/* Releases pprocess memory and other resources.
 * NOTE: All pthreads must be removed already
 *       from this pprocess. All chilren must
 *       be already reparented.
 */
void pprocess_unlink_locked(struct posix_process *pprocess)
{
	UK_ASSERT(pprocess);
	UK_ASSERT(uk_list_empty(&pprocess->threads));
	UK_ASSERT(uk_list_empty(&pprocess->children));

	/* Unlink this process from its parent */
	if (pprocess->parent) {
		uk_list_del(&pprocess->child_list_entry);
		pprocess->parent = NULL;
	}
	uk_list_del_init(&pprocess->all_list_entry);
	pid_process[pprocess->pid] = NULL;
}

void pprocess_get(struct posix_process *pprocess)
{
	__atomic_fetch_add(&pprocess->refs, 1, __ATOMIC_RELAXED);
}

void pprocess_put(struct posix_process *pprocess)
{
	if (__atomic_sub_fetch(&pprocess->refs, 1, __ATOMIC_ACQ_REL))
		return;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pprocess_signal_pdesc_free(pprocess);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	uk_free(pprocess->_a, pprocess);

}

void pprocess_release(struct posix_process *pprocess)
{
	unsigned long flags = uk_smp_lock(&tid_lock);

	pprocess_unlink_locked(pprocess);
	uk_smp_unlock(&tid_lock, flags);
	pprocess_put(pprocess);
}

static int posix_process_init(struct uk_init_ctx *ictx)
{
	struct posix_process *p;
	struct uk_thread *t;
	int ret;

	UK_ASSERT(ictx);
	pthread_uktls_record_self();
	UK_ASSERT(pthread_uktls_ready);

	/* If ictx->tmain in set, main() executes on a
	 * separate uk_thread. Instantiate PID_INIT from
	 * that thread, and set pprocess_thread_main, as
	 * we will need that information later.
	 */
	if (ictx->tmain) {
		t = ictx->tmain;
		pprocess_thread_main = ictx->tmain;
	} else {
		t = uk_thread_current();
	}

	/* Create a POSIX process without parent ("init" process) */
	p = pprocess_create(uk_alloc_get_default(), t, NULL);
	if (unlikely(PTRISERR(p))) {
		uk_pr_err("Could not create process (%d)\n", PTR2ERR(p));
		return PTR2ERR(p);
	}

	ret = raise_process_clone_event(t, NULL);
	if (unlikely(ret))
		pprocess_release(p);
	else if (ictx->tmain) {
		/* A pthread can join this native thread after its scheduler
		 * exit. Its TCB is in scheduler-owned TLS, not a libc mapping.
		 */
		uk_thread_get(t);
		p->native_root = t;
	}

	return ret;
}

uk_late_initcall(posix_process_init, 0x0);

/* Thread release: Release TID and posix_thread */
static void posix_thread_fini(struct uk_thread *thread)
{
	struct posix_process *pprocess;
	struct posix_thread *pthread;

	pthread = uk_pthread_of(thread);

	/* No pthread was ever assigned to this uk_thread,
	 * or the pthread was already terminated as a result
	 * to an exit syscall or a signal.
	 *
	 * If the pthread exists, this is its return path.
	 */
	if (!pthread)
		return;

	pprocess = pthread->process;
	UK_ASSERT(pprocess);

	pprocess_exit_pthread(pthread, POSIX_THREAD_EXITED, pthread->exit_status);
}

UK_THREAD_INIT_PRIO(0, posix_thread_fini, UK_PRIO_EARLIEST);

struct posix_process *pid2pprocess(pid_t pid)
{
	/* Callers pass pids from userland (kill(2), wait4(2)): one that no
	 * process could have is not a bug, just no process.
	 */
	if ((__sz)pid >= ARRAY_SIZE(pid_process) || pid < 0)
		return NULL;
	return pid_process[pid];
}

struct posix_thread *tid2pthread(pid_t tid)
{
	if ((__sz)tid >= ARRAY_SIZE(tid_thread) || tid < 0)
		return NULL;
	return tid_thread[tid];
}

struct posix_process *tid2pprocess(pid_t tid)
{
	struct posix_thread *pthread;

	pthread = tid2pthread(tid);
	if (!pthread)
		return NULL;

	return pthread->process;
}

struct uk_thread *tid2ukthread(pid_t tid)
{
	struct posix_thread *pthread;

	pthread = tid2pthread(tid);
	if (!pthread)
		return NULL;

	return pthread->thread;
}

pid_t ukthread2tid(struct uk_thread *thread)
{
	struct posix_thread *pthread;

	UK_ASSERT(thread);

	pthread = uk_pthread_of(thread);
	if (!pthread)
		return -ENOTSUP;

	return pthread->tid;
}

pid_t ukthread2pid(struct uk_thread *thread)
{
	struct posix_thread *pthread;

	UK_ASSERT(thread);

	pthread = uk_pthread_of(thread);
	if (!pthread)
		return -ENOTSUP;

	UK_ASSERT(pthread->process);

	return pthread->process->pid;
}

pid_t uk_sys_getpid(void)
{
	struct posix_thread *pt = uk_pthread_current();

	if (!pt)
		return -ENOTSUP;

	UK_ASSERT(pt->process);
	return pt->process->pid;
}

pid_t uk_sys_gettid(void)
{
	struct posix_thread *pt = uk_pthread_current();

	if (!pt)
		return -ENOTSUP;

	return pt->tid;
}

/* PID of parent process  */
pid_t uk_sys_getppid(void)
{
	struct posix_thread *pt = uk_pthread_current();
	unsigned long flags;
	pid_t pid;

	if (!pt)
		return -ENOTSUP;

	UK_ASSERT(pt->process);

	flags = uk_smp_lock(&tid_lock);
	pid = pt->process->parent ? pt->process->parent->pid : 0;
	uk_smp_unlock(&tid_lock, flags);
	return pid;
}
#else  /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

#define UNIKRAFT_PID      1
#define UNIKRAFT_TID      1
#define UNIKRAFT_PPID     0

pid_t uk_sys_getpid(void)
{
	return UNIKRAFT_PID;
}

pid_t uk_sys_gettid(void)
{
	return UNIKRAFT_TID;
}

pid_t uk_sys_getppid(void)
{
	return UNIKRAFT_PPID;
}

#endif /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

UK_SYSCALL_R_DEFINE(pid_t, gettid)
{
	return uk_sys_gettid();
}

UK_SYSCALL_R_DEFINE(pid_t, getppid)
{
	return uk_sys_getppid();
}

UK_SYSCALL_R_DEFINE(pid_t, getpid)
{
	return uk_sys_getpid();
}
