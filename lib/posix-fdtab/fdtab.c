/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/assert.h>
#include <uk/config.h>
#include <uk/init.h>
#include <uk/syscall.h>
#include <uk/spinlock.h>
#include <uk/lcpu.h>

#include <uk/posix-fdtab.h>

#include "fmap.h"

#if CONFIG_LIBPOSIX_FDTAB_MULTITAB
#include <uk/essentials.h>
#include <uk/refcount.h>
#include <uk/thread.h>
#endif /* CONFIG_LIBPOSIX_FDTAB_MULTITAB */

#if CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM
#include <uk/posix-fdtab-legacy.h>
#endif /* CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM */

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
#include <uk/process.h>
#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

#if CONFIG_LIBPOSIX_PROCESS_EXECVE
#include <uk/event.h>
#include <uk/prio.h>
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE */

#define UK_FDTAB_SIZE CONFIG_LIBPOSIX_FDTAB_MAXFDS
UK_CTASSERT(UK_FDTAB_SIZE <= UK_FD_MAX);


struct uk_fdtab {
	struct uk_alloc *alloc;
	uk_spinlock lock;
	struct uk_fmap fmap;
#if CONFIG_LIBPOSIX_FDTAB_MULTITAB
	__atomic refcnt;
#endif /* CONFIG_LIBPOSIX_FDTAB_MULTITAB */
	unsigned long _bmap[UK_BMAP_NELEM(UK_FDTAB_SIZE)];
	void *_fdmap[UK_FDTAB_SIZE];
};

static struct uk_fdtab init_fdtab = {
	.lock = UK_SPINLOCK_INITIALIZER(),
	.fmap = {
		.bmap = {
			.size = UK_FDTAB_SIZE,
			.bitmap = init_fdtab._bmap
		},
		.map = init_fdtab._fdmap
	},
#if CONFIG_LIBPOSIX_FDTAB_MULTITAB
	.refcnt = UK_REFCOUNT_INITIALIZER(1)
#endif /* CONFIG_LIBPOSIX_FDTAB_MULTITAB */
};

#if CONFIG_LIBPOSIX_FDTAB_MULTITAB

/* Every thread keeps its own fdtab reference */
static __uk_tls struct uk_fdtab *active_fdtab;

#else /* !CONFIG_LIBPOSIX_FDTAB_MULTITAB */

/* All threads share the same static init fdtab */
static struct uk_fdtab *const active_fdtab = &init_fdtab;

#endif /* !CONFIG_LIBPOSIX_FDTAB_MULTITAB */

static int init_posix_fdtab(struct uk_init_ctx *ictx __unused)
{
	init_fdtab.alloc = uk_alloc_get_default();
	/* Consider skipping init for .map (static vars are inited to 0) */
	uk_fmap_init(&init_fdtab.fmap);
#if CONFIG_LIBPOSIX_FDTAB_MULTITAB
	/* Ensure the init thread has a valid fdtab ref */
	uk_refcount_acquire(&init_fdtab.refcnt);
	active_fdtab = &init_fdtab;
#endif /* CONFIG_LIBPOSIX_FDTAB_MULTITAB */
	return 0;
}

/* Encode flags in entry pointer using the least significant bits */
/* made available by the open file structure's alignment */
struct fdval {
	void *p;
	int flags;
};

#define UK_FDTAB_CLOEXEC 1

#if CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM
#define UK_FDTAB_VFSCORE 2
#define _MAX_FLAG 2
#else /* !CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM */
#define _MAX_FLAG 1
#endif /* !CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM */

#define _FLAG_MASK (((uintptr_t)_MAX_FLAG << 1) - 1)

UK_CTASSERT(__alignof__(struct uk_ofile) > _MAX_FLAG);
#if CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM && CONFIG_LIBVFSCORE
UK_CTASSERT(__alignof__(struct vfscore_file) > _MAX_FLAG);
#endif /* CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM && CONFIG_LIBVFSCORE */

static inline const void *fdtab_encode(const void *f, int flags)
{
	UK_ASSERT(!((uintptr_t)f & _FLAG_MASK));
	return (const void *)((uintptr_t)f | flags);
}

static inline struct fdval fdtab_decode(void *p)
{
	uintptr_t v = (uintptr_t)p;

	return (struct fdval) {
		.p = (void *)(v & ~_FLAG_MASK),
		.flags = v & _FLAG_MASK
	};
}

static inline void file_acq(void *p, int flags __maybe_unused)
{
#if CONFIG_LIBVFSCORE
	if (flags & UK_FDTAB_VFSCORE)
		fhold((struct vfscore_file *)p);
	else
#endif /* CONFIG_LIBVFSCORE */
		uk_ofile_acquire((struct uk_ofile *)p);
}

static inline void file_rel(void *p, int flags __maybe_unused)
{
#if CONFIG_LIBVFSCORE
	if (flags & UK_FDTAB_VFSCORE)
		fdrop((struct vfscore_file *)p);
	else
#endif /* CONFIG_LIBVFSCORE */
		uk_ofile_release((struct uk_ofile *)p);
}

static int fdtab_put(struct uk_fdtab *tab, const void *entry, int min)
{
	unsigned long flags;
	int fd;

	uk_spin_lock_irqsave(&tab->lock, flags);
	fd = uk_fmap_put(&tab->fmap, entry, min);
	uk_spin_unlock_irqrestore(&tab->lock, flags);
	return fd;
}

/* Ops */

int uk_fdtab_open_desc(struct uk_ofile *of, unsigned int mode)
{
	int fd;
	const void *entry = fdtab_encode(of,
		(mode & O_CLOEXEC) ? UK_FDTAB_CLOEXEC : 0);

	fd = fdtab_put(active_fdtab, entry, 0);
	if (unlikely(fd >= UK_FDTAB_SIZE))
		return -ENFILE;
	return fd;
}

int uk_fdtab_open_named(const struct uk_file *f, unsigned int mode,
			const char *name, size_t len)
{
	struct uk_ofile *of;
	int fd;

	UK_ASSERT(f);
	if (!name)
		len = 0;

	of = uk_ofile_new(f, mode, len);
	if (unlikely(!of))
		return -ENOMEM;
	if (len) {
		memcpy(of->name, name, len);
		of->name[len] = 0;
	}

	/* Place the file in fdtab */
	fd = uk_fdtab_open_desc(of, mode);
	if (unlikely(fd < 0))
		uk_ofile_release(of);
	return fd;
}

int uk_fdtab_open(const struct uk_file *f, unsigned int mode)
{
	return uk_fdtab_open_named(f, mode, NULL, 0);
}

int uk_fdtab_setflags(int fd, int flags)
{
	struct uk_fmap *fmap;
	void *p;
	struct fdval v;
	const void *newp;
	unsigned long irqf;

	if (flags & ~O_CLOEXEC)
		return -EINVAL;

	fmap = &active_fdtab->fmap;

	uk_spin_lock_irqsave(&active_fdtab->lock, irqf);
	p = uk_fmap_lookup(fmap, fd);
	if (p) {
		v = fdtab_decode(p);
		v.flags &= ~UK_FDTAB_CLOEXEC;
		v.flags |= flags ? UK_FDTAB_CLOEXEC : 0;
		newp = fdtab_encode(v.p, v.flags);
		uk_fmap_set(fmap, fd, newp);
	}
	uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
	return p ? 0 : -EBADF;
}

int uk_fdtab_getflags(int fd)
{
	void *p;
	unsigned long irqf;
	struct fdval v;
	int ret;

	uk_spin_lock_irqsave(&active_fdtab->lock, irqf);
	p = uk_fmap_lookup(&active_fdtab->fmap, fd);
	uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
	if (!p)
		return -EBADF;

	v = fdtab_decode(p);
	ret = 0;
	if (v.flags & UK_FDTAB_CLOEXEC)
		ret |= O_CLOEXEC;
	return ret;
}

#if CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM
#if CONFIG_LIBVFSCORE
int uk_fdtab_legacy_open(struct vfscore_file *vf)
{
	const void *entry;
	int fd;

	fhold(vf);
	entry = fdtab_encode(vf, UK_FDTAB_VFSCORE);
	fd = fdtab_put(active_fdtab, entry, 0);
	if (fd >= UK_FDTAB_SIZE)
		goto err_out;
	vf->fd = fd;
	return fd;
err_out:
	fdrop(vf);
	return -ENFILE;
}

struct vfscore_file *uk_fdtab_legacy_get(int fd)
{
	struct uk_fmap *fmap = &active_fdtab->fmap;
	struct vfscore_file *vf = NULL;
	unsigned long irqf;
	void *p;

	uk_spin_lock_irqsave(&active_fdtab->lock, irqf);
	p = uk_fmap_lookup(fmap, fd);
	if (p) {
		struct fdval v = fdtab_decode(p);

		if (v.flags & UK_FDTAB_VFSCORE) {
			vf = (struct vfscore_file *)v.p;
			fhold(vf);
		}
	}
	uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
	return vf;
}
#endif /* CONFIG_LIBVFSCORE */

int uk_fdtab_shim_get(int fd, union uk_shim_file *out)
{
	struct uk_fmap *fmap;
	void *p;
	unsigned long irqf;

	if (fd < 0)
		return -1;

	fmap = &active_fdtab->fmap;

	uk_spin_lock_irqsave(&active_fdtab->lock, irqf);
	p = uk_fmap_lookup(fmap, fd);
	if (p) {
		struct fdval v = fdtab_decode(p);

#if CONFIG_LIBVFSCORE
		if (v.flags & UK_FDTAB_VFSCORE) {
			struct vfscore_file *vf = (struct vfscore_file *)v.p;

			fhold(vf);
			uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
			out->vfile = vf;
			return UK_SHIM_LEGACY;
		} else
#endif /* CONFIG_LIBVFSCORE */
		{
			struct uk_ofile *of = (struct uk_ofile *)v.p;

			uk_ofile_acquire(of);
			uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
			out->ofile = of;
			return UK_SHIM_OFILE;
		}
	}
	uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
	return -1;
}
#endif /* CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM */

static struct fdval _fdtab_get(struct uk_fdtab *tab, int fd)
{
	struct fdval ret = { NULL, 0 };

	if (fd >= 0) {
		struct uk_fmap *fmap = &tab->fmap;
		void *p = uk_fmap_lookup(fmap, fd);

		if (p) {
			ret = fdtab_decode(p);
			file_acq(ret.p, ret.flags);
		}
	}
	return ret;
}

struct uk_ofile *uk_fdtab_get(int fd)
{
	struct fdval v;
	unsigned long irqf;

	uk_spin_lock_irqsave(&active_fdtab->lock, irqf);
	v = _fdtab_get(active_fdtab, fd);
	uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);

#if CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM
	/* Report legacy files as not present if called through new API */
	if (v.p && v.flags & UK_FDTAB_VFSCORE) {
		file_rel(v.p, v.flags);
		return NULL;
	}
#endif /* CONFIG_LIBPOSIX_FDTAB_LEGACY_SHIM */
	return (struct uk_ofile *)v.p;
}

#define FDTAB_CLEANUP_BATCH 64

static void fdtab_cleanup(struct uk_fdtab *tab, int all)
{
	struct uk_fmap *fmap = &tab->fmap;
	void *batch[FDTAB_CLEANUP_BATCH];
	size_t idx = 0;

	while (idx < UK_FDTAB_SIZE) {
		unsigned long flags;
		unsigned int n = 0;

		uk_spin_lock_irqsave(&tab->lock, flags);
		for (idx = uk_bmap_find_next_set(&fmap->bmap, idx);
		     idx < UK_FDTAB_SIZE;
		     idx = uk_bmap_find_next_set(&fmap->bmap, idx + 1)) {
			void *p = fmap->map[idx];

			if (!p)
				continue;
			if (all || (fdtab_decode(p).flags & UK_FDTAB_CLOEXEC)) {
				uk_fmap_set(fmap, (int)idx, NULL);
				batch[n++] = p;
				if (n == FDTAB_CLEANUP_BATCH) {
					idx++;
					break;
				}
			}
		}
		uk_spin_unlock_irqrestore(&tab->lock, flags);

		for (unsigned int j = 0; j < n; j++) {
			struct fdval v = fdtab_decode(batch[j]);

			file_rel(v.p, v.flags);
		}
	}
}

void uk_fdtab_cloexec(void)
{
	fdtab_cleanup(active_fdtab, 0);
}

#if CONFIG_LIBPOSIX_PROCESS_EXECVE
#if CONFIG_LIBPOSIX_FDTAB_MULTITAB
static struct uk_fdtab *fdtab_duplicate(struct uk_fdtab *tab);
static void fdtab_free(struct uk_fdtab *tab);

static int fdtab_handle_execve(void *data)
{
	struct posix_process_execve_event_data *edat = data;
	struct uk_fdtab **slot = &uk_thread_uktls_var(edat->thread, active_fdtab);
	struct uk_fdtab *old = *slot;
	struct uk_fdtab *tab;

	if (uk_refcount_read(&old->refcnt) == 1) {
		fdtab_cleanup(old, 0);
		return UK_EVENT_HANDLED_CONT;
	}

	tab = fdtab_duplicate(old);
	if (!tab)
		return -ENOMEM;
	*slot = tab;
	if (uk_refcount_release(&old->refcnt))
		fdtab_free(old);
	fdtab_cleanup(tab, 0);
	return UK_EVENT_HANDLED_CONT;
}
#else /* !CONFIG_LIBPOSIX_FDTAB_MULTITAB */
static int fdtab_handle_execve(void *data)
{
	uk_fdtab_cloexec();
	return UK_EVENT_HANDLED_CONT;
}
#endif /* !CONFIG_LIBPOSIX_FDTAB_MULTITAB */

POSIX_PROCESS_EXECVE_HANDLER_PRIO(fdtab_handle_execve, UK_PRIO_EARLIEST);
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE */

/* Cleanup all leftover open fds in the initial fdtab */
static void term_posix_fdtab(struct uk_term_ctx *tctx __unused)
{
	fdtab_cleanup(&init_fdtab, 1);
}

#if CONFIG_LIBPOSIX_FDTAB_MULTITAB

/* When using multi-fdtabs, the init thread has a ref to the init fdtab.
 *
 * Newly-created raw threads will start off with a copy of their parent's ref,
 * as a compatibility stop-gap.
 * It is the responsibility of other posix libs and their callbacks to init
 * a new thread's fdtab ref, unsharing as necessary (e.g., clone handler either
 * copying a ref or duplicating the entire fdtab).
 */

/**
 * Duplicate the current fdtab and return a pointer to the copy.
 *
 * @param tab fdtab to duplicate
 *
 * @return
 *  != NULL: Success, pointer to copy
 *  == NULL: Failed to allocate memory
 */
static struct uk_fdtab *fdtab_duplicate(struct uk_fdtab *tab)
{
	struct uk_fdtab *ret = uk_malloc(tab->alloc, sizeof(*ret));
	unsigned long flags;

	if (unlikely(!ret))
		return NULL;

	ret->alloc = tab->alloc;
	ret->fmap = (struct uk_fmap){
		.bmap = {
			.size = UK_FDTAB_SIZE,
			.bitmap = (unsigned long *)ret->_bmap
		},
		.map = ret->_fdmap
	};
	uk_refcount_init(&ret->refcnt, 1);
	uk_spin_init(&ret->lock);
	uk_fmap_init(&ret->fmap);
	uk_spin_lock_irqsave(&tab->lock, flags);
	for (size_t i = uk_bmap_find_next_set(&tab->fmap.bmap, 0);
	     i < UK_FDTAB_SIZE;
	     i = uk_bmap_find_next_set(&tab->fmap.bmap, i + 1)) {
		void *p = tab->fmap.map[i];

		if (p) {
			struct fdval v = fdtab_decode(p);

			file_acq(v.p, v.flags);
			uk_fmap_set(&ret->fmap, (int)i, p);
		}
	}
	uk_spin_unlock_irqrestore(&tab->lock, flags);
	return ret;
}

static void fdtab_free(struct uk_fdtab *tab)
{
	fdtab_cleanup(tab, 1);
	uk_free(tab->alloc, tab);
}

static int fdtab_thread_init(struct uk_thread *child,
			     struct uk_thread *parent)
{
	struct uk_fdtab *tab;

	if (!parent)
		tab = &init_fdtab;
	else
		tab = uk_thread_uktls_var(parent, active_fdtab);
	uk_refcount_acquire(&tab->refcnt);
	uk_thread_uktls_var(child, active_fdtab) = tab;
	return 0;
}

static void fdtab_thread_term(struct uk_thread *child)
{
	struct uk_fdtab *tab = uk_thread_uktls_var(child, active_fdtab);

	/* If a thread has acquired an fdtab ref over its life, release it */
	if (tab && uk_refcount_release(&tab->refcnt))
		fdtab_free(tab);
}

UK_THREAD_INIT(fdtab_thread_init, fdtab_thread_term);

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
static int fdtab_clone(void *arg)
{
	struct posix_process_clone_event_data *event_data;
	struct uk_fdtab *tab;
	struct uk_fdtab *newtab;
	const struct clone_args *cl_args;
	struct uk_thread *child;
	struct uk_thread *parent;

	event_data = (struct posix_process_clone_event_data *)arg;
	UK_ASSERT(event_data);

	cl_args = event_data->cl_args;
	UK_ASSERT(cl_args);

	child = event_data->child;
	parent = event_data->parent;

	if (!parent)
		return UK_EVENT_HANDLED_CONT;

	tab = uk_thread_uktls_var(parent, active_fdtab);
	UK_ASSERT(tab); /* Do not call clone from raw threads */

	if (cl_args->flags & CLONE_FILES) {
		/* Inherit parent's fdtab */
		/* As a compat stop-gap, the raw thread already inherited the
		 * parent's fdtab ref; we don't need to do anything.
		 *
		 * TODO: move inheritance here once stopgap is removed.
		 */
		UK_ASSERT(uk_thread_uktls_var(child, active_fdtab) == tab);
		return UK_EVENT_HANDLED_CONT;
	} else {
		/* Duplicate parent's fdtab */
		int r __maybe_unused;

		newtab = fdtab_duplicate(tab);
		if (unlikely(!newtab))
			return -ENOMEM;
		/* Compat stop-gap: release previous duplicate ref */
		UK_ASSERT(uk_thread_uktls_var(child, active_fdtab) == tab);
		r = uk_refcount_release(&tab->refcnt);
		UK_ASSERT(!r); /* Cannot have been the last ref */
	}
	uk_thread_uktls_var(child, active_fdtab) = newtab;
	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_CLONE_HANDLER(CLONE_FILES, fdtab_clone);

#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
#endif /* CONFIG_LIBPOSIX_FDTAB_MULTITAB */

/* Init fdtab as early as possible, to enable functions that rely on fds */
uk_lib_initcall_prio(init_posix_fdtab, 0x0, UK_LIBPOSIX_FDTAB_INIT_PRIO);
/* Place fd cleanup to run latest before any rootfs terminators */
uk_rootfs_initcall_prio(0x0, term_posix_fdtab, UK_PRIO_LATEST);

/* Internal Syscalls */

int uk_sys_close(int fd)
{
	void *p;
	struct fdval v;
	unsigned long flags;

	uk_spin_lock_irqsave(&active_fdtab->lock, flags);
	p = uk_fmap_take(&active_fdtab->fmap, fd);
	uk_spin_unlock_irqrestore(&active_fdtab->lock, flags);
	if (!p)
		return -EBADF;
	v = fdtab_decode(p);
	file_rel(v.p, v.flags);
	return 0;
}

int uk_sys_dup3(int oldfd, int newfd, int flags)
{
	int r __maybe_unused;
	struct fdval dup;
	void *prevp;
	const void *newent;
	unsigned long irqf;

	if (oldfd == newfd)
		return -EINVAL;
	if (oldfd < 0 || oldfd >= UK_FDTAB_SIZE ||
	    newfd < 0 || newfd >= UK_FDTAB_SIZE)
		return -EBADF;
	if (flags & ~O_CLOEXEC)
		return -EINVAL;

	uk_spin_lock_irqsave(&active_fdtab->lock, irqf);
	dup = _fdtab_get(active_fdtab, oldfd);
	if (!dup.p) {
		uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
		return -EBADF; /* oldfd not open */
	}
	dup.flags &= ~UK_FDTAB_CLOEXEC;
	dup.flags |= flags ? UK_FDTAB_CLOEXEC : 0;

	prevp = NULL;
	newent = fdtab_encode(dup.p, dup.flags);
	r = uk_fmap_xchg(&active_fdtab->fmap, newfd, newent, &prevp);
	uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
	UK_ASSERT(!r); /* newfd should be in range */
	if (prevp) {
		struct fdval prevv = fdtab_decode(prevp);

		file_rel(prevv.p, prevv.flags);
	}
	return newfd;
}

int uk_sys_dup2(int oldfd, int newfd)
{
	if (oldfd == newfd)
		if (uk_fdtab_getflags(oldfd) >= 0)
			return newfd;
		else
			return -EBADF;
	else
		return uk_sys_dup3(oldfd, newfd, 0);
}

int uk_sys_dup_min(int oldfd, int min, int flags)
{
	struct fdval dup;
	const void *newent;
	int fd;
	unsigned long irqf;

	if (oldfd < 0)
		return -EBADF;
	if (flags & ~O_CLOEXEC)
		return -EINVAL;

	uk_spin_lock_irqsave(&active_fdtab->lock, irqf);
	dup = _fdtab_get(active_fdtab, oldfd);
	if (!dup.p) {
		uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
		return -EBADF;
	}
	dup.flags &= ~UK_FDTAB_CLOEXEC;
	dup.flags |= flags ? UK_FDTAB_CLOEXEC : 0;

	newent = fdtab_encode(dup.p, dup.flags);
	fd = uk_fmap_put(&active_fdtab->fmap, newent, min);
	uk_spin_unlock_irqrestore(&active_fdtab->lock, irqf);
	if (fd >= UK_FDTAB_SIZE) {
		file_rel(dup.p, dup.flags);
		return -ENFILE;
	}
	return fd;
}

int uk_sys_dup(int oldfd)
{
	return uk_sys_dup_min(oldfd, 0, 0);
}

/* Userspace Syscalls */

UK_SYSCALL_R_DEFINE(int, close, int, fd)
{
	return uk_sys_close(fd);
}

UK_SYSCALL_R_DEFINE(int, dup, int, oldfd)
{
	return uk_sys_dup(oldfd);
}

UK_SYSCALL_R_DEFINE(int, dup2, int, oldfd, int, newfd)
{
	return uk_sys_dup2(oldfd, newfd);
}

UK_SYSCALL_R_DEFINE(int, dup3, int, oldfd, int, newfd, int, flags)
{
	return uk_sys_dup3(oldfd, newfd, flags);
}
