/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2022, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>

#include <uk/config.h>
#include <uk/lcpu.h>
#include <uk/process.h>
#include <uk/print.h>

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL

#include "signal.h"

static
int uk_posix_clone_sighand(void *arg)
{
	struct posix_process_clone_event_data *event_data;
	const struct clone_args *cl_args;
	struct posix_process *pp; /* parent process */
	struct posix_process *cp; /* child process */
	struct posix_thread *ct; /* child thread */
	struct posix_thread *pt; /* parent thread */
	pid_t ppid; /* parent pid */
	pid_t cpid; /* child pid */

	event_data = (struct posix_process_clone_event_data *)arg;
	UK_ASSERT(event_data);
	UK_ASSERT(event_data->cl_args);
	UK_ASSERT(event_data->child);

	cl_args = event_data->cl_args;

	cpid = ukthread2pid(event_data->child);
	cp = pid2pprocess(cpid);

	if (event_data->parent) {
		ppid = ukthread2pid(event_data->parent);
		pp = pid2pprocess(ppid);
	} else {
		pp = __NULL;
	}

	ct = tid2pthread(ukthread2tid(event_data->child));

	/* CLONE_SIGHAND and CLONE_CLEAR_SIGHAND should not be together */
	if (unlikely((cl_args->flags & (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND))
		     == (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND)))
		return -EINVAL;

	/* CLONE_SIGHAND requires CLONE_VM */
	if (unlikely((cl_args->flags & CLONE_SIGHAND) &&
		     !(cl_args->flags & CLONE_VM)))
		return -EINVAL;

	/* CLONE_THREAD requires CLONE_SIGHAND */
	if (unlikely((cl_args->flags & CLONE_THREAD) &&
		     !(cl_args->flags & CLONE_SIGHAND)))
		return -EINVAL;

	/* The new thread's signal descriptor is the one it was made with (see
	 * pprocess_create_pthread())
	 */
	UK_ASSERT(ct->signal);

	/* sigaltstack(2): a child inherits the alternate stack of the thread
	 * that made it, unless clone() was passed CLONE_VM and not
	 * CLONE_VFORK (a new thread, mostly): then it has none, as its
	 * signal descriptor was made (see pprocess_signal_tdesc_init()).
	 */
	if (event_data->parent &&
	    !((cl_args->flags & CLONE_VM) && !(cl_args->flags & CLONE_VFORK))) {
		unsigned long flags = uk_smp_lock(&tid_lock);

		pt = tid2pthread(ukthread2tid(event_data->parent));
		if (pt)
			ct->signal->altstack = pt->signal->altstack;
		uk_smp_unlock(&tid_lock, flags);
	}

	/* If CLONE_THREAD was passed, the child is assigned to the
	 * calling process, so no further action is required.
	 */
	if (cl_args->flags & CLONE_THREAD)
		return 0;

	/* The new process' signal descriptor is the one it was made with (see
	 * pprocess_signal_pdesc_init()): default dispositions in a table of
	 * its own, nothing pending, no alternate signal stack, an empty
	 * signal file context.
	 *
	 * TODO: At this time we do not support proper open file inheritance
	 * across vfork/execve for those that do not have the O_CLOEXEC flag.
	 * Therefore, for now, the child process' signal file context stays
	 * empty.
	 */
	UK_ASSERT(cp->signal);

	/* No parent, or CLONE_CLEAR_SIGHAND: the child keeps the default
	 * signal dispositions it was made with.
	 */
	if (pp && !(cl_args->flags & CLONE_CLEAR_SIGHAND)) {
		struct uk_sigaction *psa, *old = NULL;
		unsigned long pflags, tflags;

		pflags = uk_smp_lock(&pp->signal->sa_lock);
		psa = __atomic_load_n(&pp->signal->sigaction, __ATOMIC_ACQUIRE);
		UK_ASSERT(psa);
		pprocess_signal_sigaction_acquire(psa);
		uk_smp_unlock(&pp->signal->sa_lock, pflags);

		if (cl_args->flags & CLONE_SIGHAND) {
			/* CLONE_SIGHAND: Inherit a reference of the parent's
			 * signal handler table.
			 */
			pflags = uk_smp_lock(&cp->signal->sa_lock);
			old = __atomic_load_n(&cp->signal->sigaction,
					      __ATOMIC_ACQUIRE);
			__atomic_store_n(&cp->signal->sigaction, psa,
					 __ATOMIC_RELEASE);
			uk_smp_unlock(&cp->signal->sa_lock, pflags);
			if (old)
				pprocess_signal_sigaction_release(old);
		} else {
			/* Default: Inherit a copy of the parent's signal
			 * dispositions; the handlers only: the table's
			 * allocator and reference count are the new table's
			 * own.
			 */
			pflags = uk_smp_lock(&cp->signal->sa_lock);
			tflags = uk_smp_lock(&psa->lock);
			memcpy(cp->signal->sigaction->ks, psa->ks,
			       sizeof(cp->signal->sigaction->ks));
			uk_smp_unlock(&psa->lock, tflags);
			uk_smp_unlock(&cp->signal->sa_lock, pflags);
			pprocess_signal_sigaction_release(psa);
		}
	}

	return 0;
}
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
static int uk_posix_clone_sighand(void *arg)
{
	struct posix_process_clone_event_data *event_data;
	const struct clone_args *cl_args;

	event_data = (struct posix_process_clone_event_data *)arg;
	UK_ASSERT(event_data);
	UK_ASSERT(event_data->cl_args);

	cl_args = event_data->cl_args;

	/* CLONE_SIGHAND and CLONE_CLEAR_SIGHAND should not be together */
	if (unlikely((cl_args->flags & (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND)) ==
		     (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND)))
		return -EINVAL;
	/* CLONE_SIGHAND requires CLONE_VM */
	if (unlikely((cl_args->flags & CLONE_SIGHAND) &&
		     !(cl_args->flags & CLONE_VM)))
		return -EINVAL;
	/* CLONE_THREAD requires CLONE_SIGHAND */
	if (unlikely((cl_args->flags & CLONE_THREAD) &&
		     !(cl_args->flags & CLONE_SIGHAND)))
		return -EINVAL;

	UK_WARN_STUBBED();
	return 0;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */

POSIX_PROCESS_CLONE_HANDLER(CLONE_SIGHAND | CLONE_CLEAR_SIGHAND,
			    uk_posix_clone_sighand);
