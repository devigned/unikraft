/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/mman.h>
#include <errno.h>

#include <uk/config.h>
#include <uk/syscall.h>
#include <uk/essentials.h>
#include <uk/arch/limits.h>
#include <uk/lcpu.h>
#include <uk/vmem.h>

#if CONFIG_LIBPOSIX_FDTAB
#include <uk/posix-fdtab.h>

#if CONFIG_LIBVFSCORE
#include <vfscore/vma.h>
#include <vfscore/file.h>
#endif /* CONFIG_LIBVFSCORE */

#if CONFIG_LIBPOSIX_FDIO
#include <uk/posix-file-vma.h>
#endif /* CONFIG_LIBPOSIX_FDIO */

#endif /* CONFIG_LIBPOSIX_FDTAB */

#ifndef MAP_UNINITIALIZED
#define MAP_UNINITIALIZED 0x4000000
#endif /* !MAP_UNINITIALIZED */

#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif /* !MADV_HUGEPAGE */

#ifndef MADV_NOHUGEPAGE
#define MADV_NOHUGEPAGE 15
#endif /* !MADV_NOHUGEPAGE */

#ifndef MAP_ALIGNMENT_SHIFT
#define MAP_ALIGNMENT_SHIFT 21
#define MAP_ALIGNMENT_MASK  (0x1fU << MAP_ALIGNMENT_SHIFT)
#define MAP_ALIGNED(n)      (((unsigned int)(n) & 0x1fU) << MAP_ALIGNMENT_SHIFT)
#endif /* !MAP_ALIGNMENT_SHIFT */

#define VALID_PROT_MASK		(PROT_READ | PROT_WRITE | PROT_EXEC)

static inline unsigned long prot_to_attr(int prot)
{
	unsigned long attr = UK_PAGING_PAGE_ATTR_PROT_NONE;

	/* Note that specifying invalid values is not an error for mmap. You
	 * just don't get any meaningful permissions on the area.
	 */

	if (prot & PROT_READ)
		attr |= UK_PAGING_PAGE_ATTR_PROT_READ;
	if (prot & PROT_WRITE)
		attr |= UK_PAGING_PAGE_ATTR_PROT_WRITE;
	if (prot & PROT_EXEC)
		attr |= UK_PAGING_PAGE_ATTR_PROT_EXEC;

	return attr;
}

#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS
#include <uk/process.h>
#define MMAP_OWNER() uk_process_mmap_owner()
#define MMAP_CACHE_TRY_GET(vas, l, fl, out) \
	uk_process_mmap_cache_try_get((vas), (l), (fl), (out))
#define MMAP_CACHE_TRY_PUT(vas, va, l) \
	uk_process_mmap_cache_try_put((vas), (va), (l))
#define MMAP_EVICT_ZOMBIES_LOCKED(vas, va, l) \
	uk_vmem_evict_dead_locked((vas), (va), (l))
#define MMAP_RECLAIM_CACHES(vas) \
	uk_process_mmap_reclaim_caches(vas)
#else
#define MMAP_OWNER() NULL
#define MMAP_CACHE_TRY_GET(vas, l, fl, out) 0
#define MMAP_CACHE_TRY_PUT(vas, va, l) 0
#define MMAP_EVICT_ZOMBIES_LOCKED(vas, va, l) \
	uk_vmem_evict_dead_locked((vas), (va), (l))
#define MMAP_RECLAIM_CACHES(vas) \
	({ struct uk_vas *_v = (vas); unsigned long _fr = 0; \
	   if (_v) { uk_vas_lock(_v); \
	             _fr = uk_vmem_drain_quarantine_locked(_v); \
	             uk_vas_unlock(_v); \
	             uk_vma_reap_zombies(_v); } _fr; })
#endif

static int do_mmap(void **addr, size_t len, int prot, int flags, int fd,
		   off_t offset)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned long vattr = prot_to_attr(prot);
	unsigned long vflags = 0;
	__vaddr_t vaddr;
#if CONFIG_LIBPOSIX_FDTAB
#if CONFIG_LIBVFSCORE
	struct uk_vma_file_args vfscore_vma_args;
#endif /* CONFIG_LIBVFSCORE */
#if CONFIG_LIBPOSIX_FDIO
	struct uk_fdio_vma_args fdio_vma_args;
#endif /* CONFIG_LIBPOSIX_FDIO */
#endif /* CONFIG_LIBPOSIX_FDTAB */
	void *vargs;
	const struct uk_vma_ops *vops;
	unsigned int align_order;
	unsigned int order, lvl = UK_PAGING_PAGE_LEVEL;
	int rc;

	if (unlikely(len == 0))
		return -EINVAL;

	/* len will overflow when aligning it to page size */
	if (unlikely(len > __SZ_MAX - UK_PAGING_PAGE_SIZE))
		return -ENOMEM;

	if (unlikely(offset < 0 || !UK_PAGING_PAGE_ALIGNED(offset)))
		return -EINVAL;

	if (unlikely((__sz)offset > __OFF_MAX - len))
		return -EOVERFLOW;

	align_order = ((unsigned int)flags & MAP_ALIGNMENT_MASK) >>
		      MAP_ALIGNMENT_SHIFT;
	if (align_order != 0) {
		if (unlikely(align_order < UK_PAGING_PAGE_SHIFT ||
			     align_order >= sizeof(__vaddr_t) * 8))
			return -EINVAL;
		vflags |= UK_VMA_MAP_ALIGN(align_order);
	}

	if (*addr) {
		if (flags & MAP_FIXED)
			vflags |= UK_VMA_MAP_REPLACE;

		vaddr = (__vaddr_t)*addr;
		if (align_order != 0 &&
		    (vaddr & (((__vaddr_t)1UL << align_order) - 1))) {
			if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE))
				return -EINVAL;
			vaddr = UK_PAGING_VADDR_ANY;
		}
	} else {
		/* Linux returns -EPERM if addr is NULL for a fixed mapping */
		if (unlikely(flags & MAP_FIXED))
			return -EPERM;

		if (unlikely(flags & MAP_FIXED_NOREPLACE))
			return -EPERM;

		vaddr = UK_PAGING_VADDR_ANY;
	}

	if (flags & MAP_ANONYMOUS) {
		if ((flags & MAP_SHARED) ||
		    (flags & MAP_SHARED_VALIDATE) == MAP_SHARED_VALIDATE) {
			/* Shared anonymous mappings may be touched across
			 * processes with distinct mmap_owners, so mark the
			 * VMA shared to prevent single-owner shootdown elision
			 * and cross-type merging.
			 */
			vflags |= UK_VMA_MAP_SHARED;
		} else if (unlikely(!(flags & MAP_PRIVATE)))
			return -EINVAL;

		/* We do not support unrestricted VMAs */
		if (unlikely(flags & MAP_GROWSDOWN))
			return -ENOTSUP;

		if (flags & MAP_UNINITIALIZED)
			vflags |= UK_VMA_MAP_UNINITIALIZED;

		if (flags & MAP_HUGETLB) {
#ifdef CONFIG_PLAT_HYPERLIGHT
			/* Hyperlight's snapshot drops large pages (see
			 * ukpaging), so there are none to give: ENOMEM, as
			 * on Linux without a hugepage pool.
			 */
			return -ENOMEM;
#endif /* CONFIG_PLAT_HYPERLIGHT */
#ifdef UK_PAGING_PAGE_LARGE_SHIFT
			order = (flags >> MAP_HUGE_SHIFT) & MAP_HUGE_MASK;
			if (order == 0)
				order = UK_PAGING_PAGE_LARGE_SHIFT;

			lvl = UK_PAGING_PAGE_SHIFT_Lx(order);

			if (unlikely(!UK_PAGING_PAGE_Lx_HAS(lvl)))
				return -EINVAL;

			vflags |= UK_VMA_MAP_SIZE(order);
#else
			return -EINVAL;
#endif /* UK_PAGING_PAGE_LARGE_SHIFT */
		}

#ifdef UK_PAGING_PAGE_LARGE_SHIFT
		if (!(flags & MAP_HUGETLB) &&
		    vaddr == UK_PAGING_VADDR_ANY &&
		    UK_VMA_MAP_ALIGN_TO_ORDER(vflags) == 0 &&
		    len >= (1UL << UK_PAGING_PAGE_LARGE_SHIFT))
			vflags |= UK_VMA_MAP_ALIGN(UK_PAGING_PAGE_LARGE_SHIFT);
#endif
		vargs = NULL;
		vops  = &uk_vma_anon_ops;
	} else {
#if CONFIG_LIBPOSIX_FDTAB
		union uk_shim_file sf;

		if ((flags & MAP_SHARED) ||
		    (flags & MAP_SHARED_VALIDATE) == MAP_SHARED_VALIDATE)
			vflags |= UK_VMA_FILE_SHARED | UK_VMA_MAP_SHARED;
		else if (unlikely(!(flags & MAP_PRIVATE)))
			return -EINVAL;

		if (unlikely(flags & MAP_GROWSDOWN))
			return -EINVAL;

		if (unlikely(flags & MAP_HUGETLB))
			return -EINVAL;

		/* Not supported yet. Linux returns EOPNOTSUPP here */
		if (unlikely(flags & MAP_SYNC))
			return -EOPNOTSUPP;

		if (unlikely(!UK_PAGING_PAGE_ALIGNED(offset)))
			return -EINVAL;

#if CONFIG_UKPLAT_SMP_SYNC
		/* Filling a file mapping reads the file, which may sleep,
		 * under the space's spinlock.  Refuse before anything else
		 * is done (a fixed mapping would split what it lands on).
		 */
		return -ENODEV;
#endif /* CONFIG_UKPLAT_SMP_SYNC */
		switch (uk_fdtab_shim_get(fd, &sf)) {
		case UK_SHIM_LEGACY:
#if CONFIG_LIBVFSCORE
			vfscore_vma_args.fd = fd;
			vfscore_vma_args.offset = offset;
			vargs = &vfscore_vma_args;
			vops = &uk_vma_file_ops;
			fdrop(sf.vfile);
			break;
#else /* !CONFIG_LIBVFSCORE */
			UK_CRASH("Impossible\n");
#endif /* !CONFIG_LIBVFSCORE */
		case UK_SHIM_OFILE:
#if CONFIG_LIBPOSIX_FDIO
			fdio_vma_args.of = sf.ofile;
			fdio_vma_args.offset = offset;
			vargs = &fdio_vma_args;
			vops = &uk_fdio_vma_ops;
			/* We release the ofile after VMA creation */
			break;
#else /* !CONFIG_LIBPOSIX_FDIO */
			return -ENOTSUP;
#endif /* CONFIG_LIBPOSIX_FDTAB */
		default:
			return -EBADF;
		}
#else
		(void)fd; /* silence warning */

		return -ENOTSUP;
#endif /* CONFIG_LIBPOSIX_FDTAB */
	}

	/* Linux will always align len to the selected page size */
	len = UK_PAGING_PAGE_Lx_ALIGN_UP(len, lvl);

	if ((flags & MAP_ANONYMOUS) && !(flags & MAP_HUGETLB) &&
	    !(vflags & UK_VMA_MAP_SHARED) && vaddr == UK_PAGING_VADDR_ANY &&
	    align_order == 0 && vattr == UK_PAGING_PAGE_ATTR_PROT_RW &&
	    MMAP_CACHE_TRY_GET(vas, len, flags, &vaddr)) {
		*addr = (void *)vaddr;
		return 0;
	}

	if (flags & MAP_POPULATE)
		vflags |= UK_VMA_MAP_POPULATE;

	/* MAP_LOCKED: Ignored for now */
	/* MAP_NONBLOCKED: Ignored for now */
	/* MAP_NORESERVE : Ignored for now */

	if (vaddr != UK_PAGING_VADDR_ANY) {
		uk_vas_lock(vas);
		MMAP_EVICT_ZOMBIES_LOCKED(vas, vaddr, len);
		rc = uk_vma_map_owned(vas, &vaddr, len, vattr, vflags, NULL,
				      vops, vargs, MMAP_OWNER());
		uk_vas_unlock(vas);
	} else {
		rc = uk_vma_map_owned(vas, &vaddr, len, vattr, vflags, NULL,
				      vops, vargs, MMAP_OWNER());
	}
	if (unlikely(rc && !(flags & MAP_FIXED) &&
		     vaddr != UK_PAGING_VADDR_ANY)) {
		/* If addr was meant as a hint and we fail to map, we retry
		 * without specifying an address.
		 */
		vaddr = UK_PAGING_VADDR_ANY;
		rc = uk_vma_map_owned(vas, &vaddr, len, vattr, vflags, NULL,
				      vops, vargs, MMAP_OWNER());
	}

#if CONFIG_LIBPOSIX_FDTAB && CONFIG_LIBPOSIX_FDIO
	/* Return open file description after creation of VMAs */
	if (vargs == &fdio_vma_args)
		uk_ofile_release(fdio_vma_args.of);
#endif /* CONFIG_LIBPOSIX_FDTAB && CONFIG_LIBPOSIX_FDIO */

	*addr = (void *)vaddr;
	return rc;
}

UK_SYSCALL_DEFINE(void *, mmap, void *, addr, size_t, len, int, prot,
		  int, flags, int, fd, off_t, offset)
{
	int rc;

	rc = do_mmap(&addr, len, prot, flags, fd, offset);
	if (unlikely(rc)) {
		errno = -rc;
		return MAP_FAILED;
	}

	return addr;
}

static inline int mmap_align_len(__vaddr_t vaddr, size_t len, __sz *alen)
{
	if (unlikely(len > __SZ_MAX - (UK_PAGING_PAGE_SIZE - 1)))
		return -EINVAL;
	*alen = UK_PAGING_PAGE_ALIGN_UP(len);
	if (unlikely(vaddr > __VADDR_MAX - *alen))
		return -EINVAL;
	return 0;
}

UK_SYSCALL_R_DEFINE(int, munmap, void *, addr, size_t, len)
{
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t vaddr = (__vaddr_t)addr;
	__sz alen;
	int rc;

	if (unlikely(len == 0 || mmap_align_len(vaddr, len, &alen)))
		return -EINVAL;

	if (MMAP_CACHE_TRY_PUT(vas, vaddr, alen))
		return 0;

	uk_vas_lock(vas);
	MMAP_EVICT_ZOMBIES_LOCKED(vas, vaddr, alen);
	rc = uk_vma_check_owner(vas, vaddr, alen, MMAP_OWNER());
	if (likely(!rc))
		rc = uk_vma_unmap(vas, vaddr, alen, 0);
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
	if (unlikely(rc)) {
		if (rc == -ENOENT)
			return 0;

		return rc;
	}

	return 0;
}

static int do_mremap_locked(struct uk_vas *vas, void *addr, size_t old_len,
			    size_t new_len, int flags, void *new_addr)
{
	__vaddr_t start = (__vaddr_t)addr, extension;
	__vaddr_t target = (__vaddr_t)new_addr;
	const struct uk_vma *vma;
	unsigned long vflags;
	int rc;

	if (!UK_PAGING_PAGE_ALIGNED(start) || !old_len || !new_len)
		return -EINVAL;
	if (flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED))
		return -EINVAL;
	if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE))
		return -EINVAL;
	/* Linux aligns them up, wrapping to zero, which it refuses */
	if (old_len > __SZ_MAX - (UK_PAGING_PAGE_SIZE - 1) ||
	    new_len > __SZ_MAX - (UK_PAGING_PAGE_SIZE - 1))
		return -EINVAL;

	old_len = UK_PAGING_PAGE_ALIGN_UP(old_len);
	new_len = UK_PAGING_PAGE_ALIGN_UP(new_len);
	if (start > __VADDR_MAX - old_len)
		return -EFAULT;
	if (start > __VADDR_MAX - new_len)
		return -ENOMEM;

	/* MREMAP_FIXED's target: Linux checks it first */
	if (flags & MREMAP_FIXED) {
		if (!UK_PAGING_PAGE_ALIGNED(target) ||
		    target > __VADDR_MAX - new_len)
			return -EINVAL;
		if (target < start + old_len && start < target + new_len)
			return -EINVAL;
	}

	MMAP_EVICT_ZOMBIES_LOCKED(vas, start, MAX(old_len, new_len));
	vma = uk_vma_find(vas, start);
	if (!vma)
		return -EFAULT;

	/* A stack's guard pages are not part of it: musl finds the main
	 * thread's stack by growing one page after another in place until
	 * that fails with something else than ENOMEM.
	 */
	if (vma->ops == &uk_vma_stack_ops) {
		__vaddr_t lo = vma->start + UK_VMA_STACK_BOTTOM_GUARD_SIZE;
		__vaddr_t hi = vma->end - UK_VMA_STACK_TOP_GUARD_SIZE;

		if (start < lo || start >= hi || old_len > hi - start)
			return -EFAULT;
	}

	/* Mappings are never relocated. MREMAP_MAYMOVE only permits a move,
	 * so try in place and fail with ENOMEM as Linux does when it cannot
	 * move either: realloc() then falls back to allocate and copy.
	 * MREMAP_FIXED asks for a move, which fails the same way.
	 */
	if (flags & MREMAP_FIXED)
		return -ENOMEM;

	/* Shrinking unmaps the tail when owned by the caller, and the same
	 * size leaves it be
	 */
	if (new_len < old_len) {
		rc = uk_vma_check_owner(vas, start + new_len,
					old_len - new_len, MMAP_OWNER());
		if (unlikely(rc))
			return rc;
		return uk_vma_unmap(vas, start + new_len,
				    old_len - new_len, 0);
	}
	if (new_len == old_len)
		return 0;
	if (old_len > vma->end - start)
		return -EFAULT;

	/* A subrange cannot grow into the rest of its original mapping. */
	extension = start + old_len;
	if (extension < vma->end)
		return -ENOMEM;
	/* Anonymous memory in small pages only: a large page mapping grows
	 * by large pages, which may not fit
	 */
	if (vma->ops != &uk_vma_anon_ops || vma->page_lvl > UK_PAGING_PAGE_LEVEL)
		return -ENOMEM;
	/* Nor another's: what grows takes the mapping's owner, and the
	 * caller's memory would live as long as the kernel's (brk) or
	 * another process's
	 */
	if (vma->owner != MMAP_OWNER())
		return -ENOMEM;

	/* The mapping's own flags and owner, so that the two parts merge:
	 * the type flags as they are, UK_VMA_FLAG_UNINITIALIZED as the map
	 * flag that sets it (its bit means UK_VMA_MAP_POPULATE there).
	 */
	vflags = vma->flags & (UK_VMA_MAP_EXTF_MASK << UK_VMA_MAP_EXTF_SHIFT);
	if (vma->flags & UK_VMA_FLAG_UNINITIALIZED)
		vflags |= UK_VMA_MAP_UNINITIALIZED;
	if (vma->flags & UK_VMA_FLAG_SHARED)
		vflags |= UK_VMA_MAP_SHARED;
	if (vma->flags & UK_VMA_FLAG_HUGEPAGE)
		vflags |= UK_VMA_MAP_HUGEPAGE;
	if (vma->flags & UK_VMA_FLAG_NOHUGEPAGE)
		vflags |= UK_VMA_MAP_NOHUGEPAGE;
	if (vma->page_lvl >= 0)
		vflags |= UK_VMA_MAP_SIZE(UK_PAGING_PAGE_Lx_SHIFT(vma->page_lvl));
	rc = uk_vma_map_owned(vas, &extension, new_len - old_len, vma->attr,
			      vflags, vma->name, &uk_vma_anon_ops, NULL,
			      vma->owner);
	return rc == -EEXIST ? -ENOMEM : rc;
}

/* The space stays locked from lookup to resize: the VMA found must be
 * the one that grows or shrinks, whatever other CPUs do.
 */
static int do_mremap(void *addr, size_t old_len, size_t new_len, int flags,
		     void *new_addr)
{
	struct uk_vas *vas = uk_vas_get_active();
	int rc;

	uk_vas_lock(vas);
	rc = do_mremap_locked(vas, addr, old_len, new_len, flags, new_addr);
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
	return rc;
}

UK_LLSYSCALL_R_DEFINE(void *, mremap, void *, addr, size_t, old_len,
		      size_t, new_len, int, flags, void *, new_addr)
{
	int rc;

	rc = do_mremap(addr, old_len, new_len, flags, new_addr);
	return rc ? (void *)(long)rc : addr;
}

UK_SYSCALL_R_DEFINE(int, mprotect, void *, addr, size_t, len, int, prot)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned long vattr = prot_to_attr(prot);
	__vaddr_t vaddr = (__vaddr_t)addr;
	__sz alen;
	int rc;

	/* mprotect does not tolerate invalid prot values */
	if (unlikely((prot & ~VALID_PROT_MASK) ||
		     mmap_align_len(vaddr, len, &alen)))
		return -EINVAL;

	uk_vas_lock(vas);
	MMAP_EVICT_ZOMBIES_LOCKED(vas, vaddr, alen);
	rc = uk_vma_check_owner(vas, vaddr, alen, MMAP_OWNER());
	if (likely(!rc))
		rc = uk_vma_set_attr(vas, vaddr, alen, vattr,
				     UK_VMA_FLAG_STRICT_VMA_CHECK);
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
	if (unlikely(rc)) {
		if (rc == -ENOENT)
			return -ENOMEM;

		return rc;
	}

	return 0;
}

UK_SYSCALL_R_DEFINE(int, madvise, void *, addr, size_t, len, int, advice)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned long vadvice = 0;
	__vaddr_t vaddr = (__vaddr_t)addr;
	__sz alen;
	int rc;

	if (unlikely(mmap_align_len(vaddr, len, &alen)))
		return -EINVAL;

	switch (advice) {
	case MADV_DONTNEED:
		vadvice |= UK_VMA_ADV_DONTNEED;
		break;
	case MADV_HUGEPAGE:
		vadvice |= UK_VMA_ADV_HUGEPAGE;
		break;
	case MADV_NOHUGEPAGE:
		vadvice |= UK_VMA_ADV_NOHUGEPAGE;
		break;
	default:
		/* Just ignore unsupported advices for now. The call to
		 * uk_vma_advise() does not have an effect but will validate
		 * parameters nevertheless and return errors if needed.
		 */
		break;
	}

	uk_vas_lock(vas);
	MMAP_EVICT_ZOMBIES_LOCKED(vas, vaddr, alen);
	rc = uk_vma_check_owner(vas, vaddr, alen, MMAP_OWNER());
	if (likely(!rc))
		rc = uk_vma_advise(vas, vaddr, alen, vadvice,
				   UK_VMA_FLAG_STRICT_VMA_CHECK);
	uk_vas_unlock(vas);
	uk_vma_reap_zombies(vas);
	if (unlikely(rc)) {
		if (rc == -ENOENT)
			return -ENOMEM;

		return rc;
	}

	return 0;
}

UK_SYSCALL_R_DEFINE(int, msync, void*, addr, size_t, length, int, flags)
{
	/* Since writing mmap memory back to file is not supported,
	 * this doesn't make sense.
	 */
	return 0;
}

UK_SYSCALL_R_DEFINE(int, mlock, const void*, addr, size_t, len)
{
	/* Since swap memory is not supported, this doesn't make sense */
	return 0;
}
