/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_PROCESS_SIGNAL_H__
#error Do not include this header directly
#endif

#include <stdbool.h>
#include <uk/file.h>
#include <uk/posix-fd.h>

/* Signal file structure combining file operations with signal handling */
struct uk_signal_file {
	/* Allocator used to create this signal file */
	struct uk_alloc *a;
	struct posix_process *owner;
	__u64 serial;
	/* Signal file refcount */
	uk_file_refcnt frefcnt;
	/* Signal file state */
	struct uk_file_state fstate;
	/* Base file structure */
	struct uk_file f;
	/* Signal mask for this file */
	uk_sigset_t mask;
	/* List head for tracking in signal context */
	struct uk_list_head sigf_head;
};

/* Context for managing multiple signal files */
struct uk_signal_files_ctx {
	uk_smp_lock_t lock;
	__u64 serial;
	/* List head for tracking signal files */
	struct uk_list_head sigfiles;
};

/*
 * Initialize signal files context
 *
 * param ctx
 *   Context structure to initialize
 */
static inline
void uk_signal_files_ctx_init(struct uk_signal_files_ctx *ctx)
{
	UK_INIT_LIST_HEAD(&ctx->sigfiles);
	ctx->lock = (uk_smp_lock_t)UK_SMP_LOCK_INITIALIZER();
	ctx->serial = 0;
}

/*
 * Add signal file to context.
 *
 * param ctx
 *   Context to modify
 * param sigf
 *   Signal file to add
 */
static inline
void uk_signal_files_ctx_add(struct uk_signal_files_ctx *ctx,
			     struct uk_signal_file *sigf)
{
	unsigned long flags = uk_smp_lock(&ctx->lock);

	sigf->serial = ++ctx->serial;
	uk_list_add_tail(&sigf->sigf_head, &ctx->sigfiles);
	uk_smp_unlock(&ctx->lock, flags);
}

/*
 * Remove signal file from context.
 *
 * param ctx
 *   Context to modify
 * param sigf
 *   Signal file to remove
 */
static inline
void uk_signal_files_ctx_del(struct uk_signal_files_ctx *ctx,
			     struct uk_signal_file *sigf)
{
	unsigned long flags = uk_smp_lock(&ctx->lock);

	uk_list_del_init(&sigf->sigf_head);
	uk_smp_unlock(&ctx->lock, flags);
}

/*
 * Check if a signal is present in the combined mask
 *
 * param ctx
 *   Context to check
 * param signum
 *   Signal number to check
 *
 * @return
 *   True if signal is in mask, false otherwise
 */
static inline
bool uk_signal_files_ctx_is_set(struct uk_signal_files_ctx *ctx, int signum)
{
	unsigned long flags = uk_smp_lock(&ctx->lock);
	struct uk_signal_file *it;
	bool found = false;

	uk_list_for_each_entry(it, &ctx->sigfiles, sigf_head) {
		if (__atomic_load_n(&it->mask, __ATOMIC_ACQUIRE) &
		    (1UL << (signum - 1))) {
			found = true;
			break;
		}
	}
	uk_smp_unlock(&ctx->lock, flags);
	return found;
}

/*
 * Notify matching files present when the scan starts. Pin each file before
 * dropping the registry lock; close and poll callbacks may run during a wake.
 *
 * param ctx
 *   Context whose signal files to notify
 * param signum
 *   Signal number to check against for monitoring signal files
 */
static inline
void uk_signal_files_ctx_notify(struct uk_signal_files_ctx *ctx,
				int signum)
{
	unsigned long flags = uk_smp_lock(&ctx->lock);
	__u64 end = ctx->serial, last = 0;
	struct uk_signal_file *it;

	while (last < end) {
		const struct uk_file *f = NULL;

		uk_list_for_each_entry(it, &ctx->sigfiles, sigf_head) {
			if (it->serial <= last || it->serial > end)
				continue;
			if (!(__atomic_load_n(&it->mask, __ATOMIC_ACQUIRE) &
			      (1UL << (signum - 1))) || !uk_file_try_acquire(&it->f))
				continue;
			last = it->serial;
			f = &it->f;
			break;
		}
		if (!f)
			break;
		uk_smp_unlock(&ctx->lock, flags);
		uk_file_event_set(f, UKFD_POLLIN);
		uk_file_release(f);
		flags = uk_smp_lock(&ctx->lock);
	}
	uk_smp_unlock(&ctx->lock, flags);
}

/*
 * Create a signal file with a given mask
 *
 * param a
 *   Allocator to use for signal file creation
 * param mask
 *   Signal mask to be monitored by the signal file
 *
 * @return
 *   Pointer to the created signal file or ERR2PTR on creation failure
 */
const struct uk_file *signal_file_create(struct uk_alloc *a,
					 const uk_sigset_t *mask);
