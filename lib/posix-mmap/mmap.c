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

/* The Linux ELF loader maps executables and libraries privately from
 * their files; under SMP the file VMAs it would need are refused.
 */
#define MMAP_PRIVATE_COPY (CONFIG_UKPLAT_SMP_SYNC &&			\
			   (CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL ||	\
			    (CONFIG_ARCH_ARM_64 &&			\
			     CONFIG_HYPERLIGHT_SMP)) &&			\
			   CONFIG_LIBPOSIX_FDTAB && CONFIG_LIBPOSIX_FDIO)

#if MMAP_PRIVATE_COPY
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <uk/alloc.h>
#include <uk/assert.h>
#include <uk/falloc.h>
#include <uk/paging.h>
#include <uk/posix-fdio.h>
#include <uk/vmem/vma_ops.h>
#if CONFIG_LIBVFSCORE
#include <vfscore/dentry.h>
#include <vfscore/fs.h>
#include <vfscore/syscalls.h>
#include <vfscore/vnode.h>
#if CONFIG_LIBRAMFS
#include <uk/ramfs.h>
#define MMAP_ROSHARE	1
#endif /* CONFIG_LIBRAMFS */
#endif /* CONFIG_LIBVFSCORE */

/* Pages the host or boot code mapped have no VMA, so a map there succeeds,
 * WILLNEED skips their present PTEs and the copy would land on them: the
 * identity-mapped image, PEB and initrd (below the heap) and the scratch
 * alias (upper canonical half on x86-64; top of TTBR0 on arm64).
 */
#if CONFIG_ARCH_ARM_64 && CONFIG_HYPERLIGHT_SMP
extern __vaddr_t hyperlight_mmap_vaddr_top(void);
#define MMAP_COPY_VADDR_TOP	hyperlight_mmap_vaddr_top()
#else
#define MMAP_COPY_VADDR_TOP	0x0000800000000000UL
#endif

static int do_mmap_private_copy(void **addr, size_t len, int prot, int flags,
				int fd, off_t offset);
#endif /* MMAP_PRIVATE_COPY */
#ifndef MMAP_ROSHARE
#define MMAP_ROSHARE	0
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
#if MMAP_PRIVATE_COPY
		if (!(vflags & UK_VMA_FILE_SHARED))
			return do_mmap_private_copy(addr, len, prot, flags,
						    fd, offset);
#endif /* MMAP_PRIVATE_COPY */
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

#if MMAP_ROSHARE
static void mmap_roshare_reclaim(struct uk_pagetable *pt,
				 unsigned long want_pages);
#endif /* MMAP_ROSHARE */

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

#if MMAP_ROSHARE
	if ((prot & PROT_WRITE) &&
	    vas->pt->fa->free_memory < alen + (256UL << UK_PAGING_PAGE_SHIFT))
		mmap_roshare_reclaim(vas->pt, UK_PAGING_PAGE_COUNT(alen));
#endif /* MMAP_ROSHARE */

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

#if MMAP_PRIVATE_COPY
#define MMAP_COPY_INLINE_PAGES	128UL

#ifdef CONFIG_LIBUKVMEM_RESERVE_PAGES
#define MMAP_ROSHARE_RESERVE	((unsigned long)CONFIG_LIBUKVMEM_RESERVE_PAGES)
#else
#define MMAP_ROSHARE_RESERVE	0UL
#endif

#if MMAP_ROSHARE
static void mmap_roshare_reclaim(struct uk_pagetable *pt,
				 unsigned long want_pages);
#endif

/* Allocate @frames physical pages while preserving @reserve_after free pages
 * when @owned is non-zero, sharing fa->reserve_lock with vmem faults.
 */
static int mmap_alloc_owned_frames(struct uk_pagetable *pt, __paddr_t *pa,
				   unsigned long frames,
				   unsigned long reserve_after,
				   int owned, int allow_reclaim)
{
	unsigned long min_free = owned ? reserve_after : 0;
	int rc;

	*pa = UK_PAGING_PADDR_ANY;
	rc = uk_falloc_reserve(pt->fa, pa, frames, FALLOC_FLAG_ALIGNED,
			       min_free);
	if (likely(!rc))
		return 0;

#if MMAP_ROSHARE
	if (!allow_reclaim)
		return rc;
	mmap_roshare_reclaim(pt, frames + min_free);
	*pa = UK_PAGING_PADDR_ANY;
	rc = uk_falloc_reserve(pt->fa, pa, frames, FALLOC_FLAG_ALIGNED,
			       min_free);
#else
	(void)allow_reclaim;
#endif
	return rc;
}

struct mmap_copy_mapx_ctx {
	__vaddr_t start;
	const __paddr_t *frames;
	unsigned long npages;
	unsigned long mapped;
};

static int mmap_copy_mapx(struct uk_pagetable *pt __unused, __vaddr_t vaddr,
			  __vaddr_t pt_vaddr __unused, unsigned int level,
			  __pte_t *pte, void *user)
{
	struct mmap_copy_mapx_ctx *c = user;
	unsigned long idx = (vaddr - c->start) >> UK_PAGING_PAGE_SHIFT;

	UK_ASSERT(level == UK_PAGING_PAGE_LEVEL);
	UK_ASSERT(idx == c->mapped && idx < c->npages);
	*pte = UK_PAGING_PT_Lx_PTE_SET_PADDR(*pte, level, c->frames[idx]);
	c->mapped = idx + 1;
	return 0;
}

static __vaddr_t mmap_copy_staging_get_base(struct uk_vas *vas, void *data,
					    unsigned long flags)
{
	if (uk_vma_anon_ops.get_base)
		return uk_vma_anon_ops.get_base(vas, data, flags);
	return vas->vma_base;
}

static int mmap_copy_staging_new(struct uk_vas *vas, __vaddr_t vaddr __unused,
				 __sz len __unused, void *data,
				 unsigned long attr __unused,
				 unsigned long *flags __unused,
				 struct uk_vma **vma)
{
	struct uk_vma *v;

	UK_ASSERT(data);
	v = uk_malloc(vas->a, sizeof(*v));
	if (unlikely(!v))
		return -ENOMEM;

	v->name = __NULL;
	*vma = v;
	*(struct uk_vma **)data = v;
	return 0;
}

static const struct uk_vma_ops mmap_copy_staging_ops = {
	.get_base	= mmap_copy_staging_get_base,
	.new		= mmap_copy_staging_new,
	.destroy	= __NULL,
	.fault		= uk_vma_op_deny,
	.unmap		= uk_vma_op_unmap,
	.split		= uk_vma_op_deny,
	.merge		= uk_vma_op_deny,
	.set_attr	= uk_vma_op_set_attr,
	.advise		= uk_vma_op_advise,
};

#if MMAP_ROSHARE
#define MMAP_ROSHARE_MAX_SLOTS	32
#define MMAP_ROSHARE_MAX_PAGES	((64UL << 20) >> UK_PAGING_PAGE_SHIFT)

#if defined(UK_PAGING_PAGE_LARGE_SHIFT) && CONFIG_HYPERLIGHT_SMP
#define MMAP_ROSHARE_LARGE_SHIFT UK_PAGING_PAGE_LARGE_SHIFT
#define MMAP_ROSHARE_LARGE_SIZE	 (1UL << MMAP_ROSHARE_LARGE_SHIFT)
#define MMAP_ROSHARE_LARGE_PAGES \
	(1UL << (MMAP_ROSHARE_LARGE_SHIFT - UK_PAGING_PAGE_SHIFT))
#endif

struct mmap_roshare_slice {
	struct ramfs_node *node;
	uint64_t ver;
	off_t offset;
	unsigned long npages;
	unsigned long refs;
	uint64_t lru_seq;
	struct uk_pagetable *pt;
	struct mmap_roshare_slice *free_next;
	unsigned char cached;
	__paddr_t frames[];
};

struct mmap_roshare_vma {
	struct uk_vma base;
	struct mmap_roshare_slice *slice;
	unsigned long page_off;
};

struct mmap_roshare_args {
	struct mmap_roshare_slice *slice;
	unsigned long page_off;
};

static uk_smp_lock_t roshare_lock = UK_SMP_LOCK_INITIALIZER();
static struct mmap_roshare_slice *roshare_slots[MMAP_ROSHARE_MAX_SLOTS];
static unsigned long roshare_cached_pages;
static uint64_t roshare_lru_seq;

static void roshare_free_slice(struct mmap_roshare_slice *s)
{
	unsigned long i = 0;

	uk_paging_pt_lock(s->pt);
	while (i < s->npages) {
		__paddr_t base = s->frames[i];
		unsigned long run = 1;

		while (i + run < s->npages &&
		       s->frames[i + run] ==
		       base + (run << UK_PAGING_PAGE_SHIFT))
			run++;
		uk_paging_pt_free_frames(s->pt, base, run);
		i += run;
	}
	uk_paging_pt_flush(s->pt);
	uk_paging_pt_unlock(s->pt);
	uk_free(uk_alloc_get_default(), s);
}

static void roshare_free_list(struct mmap_roshare_slice *head)
{
	struct mmap_roshare_slice *next;

	while (head) {
		next = head->free_next;
		head->free_next = __NULL;
		roshare_free_slice(head);
		head = next;
	}
}

static void roshare_slice_get(struct mmap_roshare_slice *s)
{
	unsigned long irqf = uk_smp_lock(&roshare_lock);

	UK_ASSERT(s->refs > 0);
	s->refs++;
	uk_smp_unlock(&roshare_lock, irqf);
}

static void roshare_slice_put(struct mmap_roshare_slice *s)
{
	unsigned long irqf = uk_smp_lock(&roshare_lock);
	int do_free;

	UK_ASSERT(s->refs > 0);
	s->refs--;
	do_free = (s->refs == 0 && !s->cached);
	uk_smp_unlock(&roshare_lock, irqf);
	if (do_free)
		roshare_free_slice(s);
}

/* Evict unreferenced cached slices in LRU order until @want_pages frames
 * have been queued for release or no unreferenced slice remains.
 */
static void mmap_roshare_reclaim(struct uk_pagetable *pt,
				 unsigned long want_pages)
{
	struct mmap_roshare_slice *reap = __NULL;
	unsigned long freed = 0;
	unsigned long irqf;

	if (!want_pages)
		return;

	irqf = uk_smp_lock(&roshare_lock);
	while (freed < want_pages) {
		unsigned int best = MMAP_ROSHARE_MAX_SLOTS, i;
		uint64_t best_seq = UINT64_MAX;
		struct mmap_roshare_slice *s;

		for (i = 0; i < MMAP_ROSHARE_MAX_SLOTS; i++) {
			s = roshare_slots[i];
			if (!s || s->refs != 0 || (pt && s->pt != pt))
				continue;
			if (s->lru_seq < best_seq) {
				best_seq = s->lru_seq;
				best = i;
			}
		}
		if (best == MMAP_ROSHARE_MAX_SLOTS)
			break;
		s = roshare_slots[best];
		roshare_slots[best] = __NULL;
		s->cached = 0;
		UK_ASSERT(roshare_cached_pages >= s->npages);
		roshare_cached_pages -= s->npages;
		freed += s->npages;
		s->free_next = reap;
		reap = s;
	}
	uk_smp_unlock(&roshare_lock, irqf);
	roshare_free_list(reap);
	if (freed < want_pages)
		freed += MMAP_RECLAIM_CACHES(uk_vas_get_active());
	if (freed < want_pages && pt)
		(void)uk_paging_pt_reclaim_empty(pt, want_pages - freed);
}

static void mmap_roshare_invalidate(struct ramfs_node *np)
{
	struct mmap_roshare_slice *reap = __NULL;
	unsigned long irqf = uk_smp_lock(&roshare_lock);
	unsigned int i;

	for (i = 0; i < MMAP_ROSHARE_MAX_SLOTS; i++) {
		struct mmap_roshare_slice *s = roshare_slots[i];

		if (!s || s->node != np)
			continue;
		roshare_slots[i] = __NULL;
		s->cached = 0;
		UK_ASSERT(roshare_cached_pages >= s->npages);
		roshare_cached_pages -= s->npages;
		if (s->refs == 0) {
			s->free_next = reap;
			reap = s;
		}
	}
	uk_smp_unlock(&roshare_lock, irqf);
	roshare_free_list(reap);
}

/* Look up or populate a read-only slice for @fd[@offset, @offset + @len).
 * Returns 0 with *@out holding one caller reference, 1 when @fd is not an
 * eligible ramfs file (caller falls back to mmap_copy_read()), or < 0.
 */
static int mmap_roshare_open(struct uk_vas *vas, int fd, off_t offset,
			     size_t len, struct mmap_roshare_slice **out)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct uk_pagetable *pt = vas->pt;
	unsigned long npages = len >> UK_PAGING_PAGE_SHIFT;
	unsigned long reserve = MMAP_ROSHARE_RESERVE +
				UK_PAGING_PT_PAGES(npages) + 16;
	struct mmap_roshare_slice *s = __NULL, *reap = __NULL;
	struct ramfs_node *node;
	const char *rn_buf;
	size_t rn_size;
	uint64_t ver;
	union uk_shim_file sf;
	unsigned long irqf, i;
	int rc;

	switch (uk_fdtab_shim_get(fd, &sf)) {
	case UK_SHIM_OFILE:
		uk_ofile_release(sf.ofile);
		return 1;
	case UK_SHIM_LEGACY:
		break;
	default:
		return -EBADF;
	}

	if (uk_ramfs_lock_ro_file(sf.vfile, &node, &ver, &rn_buf, &rn_size)) {
		fdrop(sf.vfile);
		return 1;
	}

	irqf = uk_smp_lock(&roshare_lock);
	for (i = 0; i < MMAP_ROSHARE_MAX_SLOTS; i++) {
		struct mmap_roshare_slice *cand = roshare_slots[i];

		if (cand && cand->node == node && cand->ver == ver &&
		    cand->offset == offset && cand->npages == npages &&
		    cand->pt == pt) {
			cand->refs++;
			cand->lru_seq = ++roshare_lru_seq;
			uk_smp_unlock(&roshare_lock, irqf);
			uk_ramfs_unlock_file(sf.vfile);
			fdrop(sf.vfile);
			if (pt->fa->free_memory <
			    (reserve << UK_PAGING_PAGE_SHIFT))
				mmap_roshare_reclaim(pt, reserve);
			*out = cand;
			return 0;
		}
	}
	uk_smp_unlock(&roshare_lock, irqf);

	{
		unsigned long cur_pages = __atomic_load_n(&roshare_cached_pages,
							  __ATOMIC_RELAXED);

		if (npages <= MMAP_ROSHARE_MAX_PAGES &&
		    cur_pages + npages > MMAP_ROSHARE_MAX_PAGES)
			mmap_roshare_reclaim(pt, (cur_pages + npages) -
						 MMAP_ROSHARE_MAX_PAGES);
	}
	if (pt->fa->free_memory < len + (reserve << UK_PAGING_PAGE_SHIFT))
		mmap_roshare_reclaim(pt, npages + reserve);

	s = uk_malloc(a, sizeof(*s) + npages * sizeof(__paddr_t));
	if (unlikely(!s)) {
		mmap_roshare_reclaim(pt, 64);
		s = uk_malloc(a, sizeof(*s) + npages * sizeof(__paddr_t));
		if (unlikely(!s)) {
			rc = -ENOMEM;
			goto out_unlock;
		}
	}

	for (i = 0; i < npages; ) {
		__paddr_t pa = UK_PAGING_PADDR_ANY;
		__vaddr_t kva;
		size_t foff = (size_t)offset + (i << UK_PAGING_PAGE_SHIFT);
		size_t cp = 0;

#ifdef MMAP_ROSHARE_LARGE_PAGES
		if ((foff & (MMAP_ROSHARE_LARGE_SIZE - 1)) == 0 &&
		    npages - i >= MMAP_ROSHARE_LARGE_PAGES &&
		    mmap_alloc_owned_frames(
			pt, &pa, MMAP_ROSHARE_LARGE_PAGES,
			(npages - i - MMAP_ROSHARE_LARGE_PAGES) + reserve,
			1, 0) == 0) {
			unsigned long k;

			UK_ASSERT(IS_ALIGNED(pa, MMAP_ROSHARE_LARGE_SIZE));
			kva = uk_paging_page_kmap(pt, pa,
						  MMAP_ROSHARE_LARGE_PAGES, 0);
			if (unlikely(kva == UK_PAGING_VADDR_INV)) {
				pt->fa->ffree(pt->fa, pa,
					      MMAP_ROSHARE_LARGE_PAGES);
				rc = -ENOMEM;
				goto err_frames;
			}
			if (rn_buf && foff < rn_size)
				cp = MIN(rn_size - foff,
					 (size_t)MMAP_ROSHARE_LARGE_SIZE);
			if (cp)
				memcpy((void *)kva, rn_buf + foff, cp);
			if (cp < MMAP_ROSHARE_LARGE_SIZE)
				memset((char *)kva + cp, 0,
				       MMAP_ROSHARE_LARGE_SIZE - cp);
			uk_paging_page_kunmap(pt, kva,
					      MMAP_ROSHARE_LARGE_PAGES, 0);
			for (k = 0; k < MMAP_ROSHARE_LARGE_PAGES; k++)
				s->frames[i + k] = pa +
					(k << UK_PAGING_PAGE_SHIFT);
			i += MMAP_ROSHARE_LARGE_PAGES;
			continue;
		}
#endif /* MMAP_ROSHARE_LARGE_PAGES */

		rc = mmap_alloc_owned_frames(pt, &pa, 1,
					     (npages - i - 1) + reserve, 1, 1);
		if (unlikely(rc))
			goto err_frames;
		kva = uk_paging_page_kmap(pt, pa, 1, 0);
		if (unlikely(kva == UK_PAGING_VADDR_INV)) {
			pt->fa->ffree(pt->fa, pa, 1);
			rc = -ENOMEM;
			goto err_frames;
		}
		if (rn_buf && foff < rn_size)
			cp = MIN(rn_size - foff, (size_t)UK_PAGING_PAGE_SIZE);
		if (cp)
			memcpy((void *)kva, rn_buf + foff, cp);
		if (cp < UK_PAGING_PAGE_SIZE)
			memset((char *)kva + cp, 0, UK_PAGING_PAGE_SIZE - cp);
		uk_paging_page_kunmap(pt, kva, 1, 0);
		s->frames[i++] = pa;
	}

	s->node = node;
	s->ver = ver;
	s->offset = offset;
	s->npages = npages;
	s->refs = 1;
	s->lru_seq = 0;
	s->pt = pt;
	s->free_next = __NULL;
	s->cached = 0;

	uk_ramfs_set_invalidate(mmap_roshare_invalidate);

	if (npages <= MMAP_ROSHARE_MAX_PAGES) {
		struct mmap_roshare_slice *winner = __NULL;
		unsigned int free_slot = MMAP_ROSHARE_MAX_SLOTS, k;

		irqf = uk_smp_lock(&roshare_lock);
		for (k = 0; k < MMAP_ROSHARE_MAX_SLOTS; k++) {
			struct mmap_roshare_slice *c = roshare_slots[k];

			if (c && c->node == node && c->ver == ver &&
			    c->offset == offset && c->npages == npages &&
			    c->pt == pt) {
				c->refs++;
				c->lru_seq = ++roshare_lru_seq;
				winner = c;
				break;
			}
		}
		while (!winner) {
			unsigned int lru_idx = MMAP_ROSHARE_MAX_SLOTS, j;
			uint64_t lru_min = UINT64_MAX;

			free_slot = MMAP_ROSHARE_MAX_SLOTS;
			for (j = 0; j < MMAP_ROSHARE_MAX_SLOTS; j++) {
				struct mmap_roshare_slice *c = roshare_slots[j];

				if (!c) {
					if (free_slot == MMAP_ROSHARE_MAX_SLOTS)
						free_slot = j;
					continue;
				}
				if (c->refs == 0 && c->lru_seq < lru_min) {
					lru_min = c->lru_seq;
					lru_idx = j;
				}
			}
			if (free_slot < MMAP_ROSHARE_MAX_SLOTS &&
			    roshare_cached_pages + npages <=
			    MMAP_ROSHARE_MAX_PAGES)
				break;
			if (lru_idx == MMAP_ROSHARE_MAX_SLOTS)
				break;
			{
				struct mmap_roshare_slice *ev =
					roshare_slots[lru_idx];

				roshare_slots[lru_idx] = __NULL;
				ev->cached = 0;
				roshare_cached_pages -= ev->npages;
				ev->free_next = reap;
				reap = ev;
			}
		}
		if (!winner && free_slot < MMAP_ROSHARE_MAX_SLOTS &&
		    roshare_cached_pages + npages <= MMAP_ROSHARE_MAX_PAGES) {
			s->cached = 1;
			s->lru_seq = ++roshare_lru_seq;
			roshare_slots[free_slot] = s;
			roshare_cached_pages += npages;
		}
		uk_smp_unlock(&roshare_lock, irqf);
		roshare_free_list(reap);
		if (winner) {
			s->free_next = __NULL;
			roshare_free_list(s);
			s = winner;
		}
	}

	uk_ramfs_unlock_file(sf.vfile);
	fdrop(sf.vfile);
	*out = s;
	return 0;

err_frames:
	{
		unsigned long j = 0;

		while (j < i) {
			__paddr_t base = s->frames[j];
			unsigned long run = 1;

			while (j + run < i &&
			       s->frames[j + run] ==
			       base + (run << UK_PAGING_PAGE_SHIFT))
				run++;
			pt->fa->ffree(pt->fa, base, run);
			j += run;
		}
	}
	uk_free(a, s);
out_unlock:
	uk_ramfs_unlock_file(sf.vfile);
	fdrop(sf.vfile);
	return rc;
}

static int mmap_roshare_new(struct uk_vas *vas, __vaddr_t vaddr __unused,
			    __sz len __unused, void *data,
			    unsigned long attr __unused,
			    unsigned long *flags __unused,
			    struct uk_vma **vma)
{
	struct mmap_roshare_args *args = data;
	struct mmap_roshare_vma *rvma;

	UK_ASSERT(args && args->slice);
	rvma = uk_malloc(vas->a, sizeof(*rvma));
	if (unlikely(!rvma))
		return -ENOMEM;

	roshare_slice_get(args->slice);
	rvma->base.name = __NULL;
	rvma->slice = args->slice;
	rvma->page_off = args->page_off;
	*vma = &rvma->base;
	return 0;
}

static void mmap_roshare_destroy(struct uk_vma *vma)
{
	struct mmap_roshare_vma *rvma =
		__containerof(vma, struct mmap_roshare_vma, base);

	if (rvma->slice) {
		roshare_slice_put(rvma->slice);
		rvma->slice = __NULL;
	}
}

static int mmap_roshare_fault(struct uk_vma *vma, struct uk_vm_fault *fault)
{
	struct mmap_roshare_vma *rvma =
		__containerof(vma, struct mmap_roshare_vma, base);
	unsigned long npages = fault->len >> UK_PAGING_PAGE_SHIFT;
	unsigned long idx;
	__paddr_t base_pa;

	if (!rvma->slice)
		return uk_vma_anon_ops.fault(vma, fault);

	UK_ASSERT(fault->len == UK_PAGING_PAGE_Lx_SIZE(fault->level));
	UK_ASSERT(fault->type & UK_VMA_FAULT_NONPRESENT);
	idx = rvma->page_off +
	      ((fault->vbase - vma->start) >> UK_PAGING_PAGE_SHIFT);
	if (unlikely(idx + npages > rvma->slice->npages))
		return -ENOMEM;

	base_pa = rvma->slice->frames[idx];
	if (npages > 1) {
		unsigned long k;

		if (!UK_PAGING_PAGE_Lx_ALIGNED(base_pa, fault->level))
			return -ENOMEM;
		for (k = 1; k < npages; k++) {
			if (rvma->slice->frames[idx + k] !=
			    base_pa + (k << UK_PAGING_PAGE_SHIFT))
				return -ENOMEM;
		}
	}

	fault->paddr = base_pa;
	return 0;
}

static int mmap_roshare_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len)
{
	struct mmap_roshare_vma *rvma =
		__containerof(vma, struct mmap_roshare_vma, base);

	if (!rvma->slice)
		return uk_vma_op_unmap(vma, vaddr, len);

	UK_ASSERT(vaddr >= vma->start && vaddr + len <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(len));
	return uk_paging_page_unmap(vma->vas->pt, vaddr,
				    len >> UK_PAGING_PAGE_SHIFT,
				    UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
}

static int mmap_roshare_split(struct uk_vma *vma, __vaddr_t vaddr,
			      struct uk_vma **new_vma)
{
	struct mmap_roshare_vma *rvma =
		__containerof(vma, struct mmap_roshare_vma, base);
	struct mmap_roshare_vma *nvma;

	nvma = uk_malloc(vma->vas->a, sizeof(*nvma));
	if (unlikely(!nvma))
		return -ENOMEM;

	nvma->base.name = vma->name;
	nvma->slice = rvma->slice;
	if (rvma->slice) {
		nvma->page_off = rvma->page_off +
				 ((vaddr - vma->start) >> UK_PAGING_PAGE_SHIFT);
		roshare_slice_get(rvma->slice);
	} else {
		nvma->page_off = 0;
	}
	*new_vma = &nvma->base;
	return 0;
}

static int mmap_roshare_merge(struct uk_vma *vma, struct uk_vma *next)
{
	struct mmap_roshare_vma *rvma =
		__containerof(vma, struct mmap_roshare_vma, base);
	struct mmap_roshare_vma *rnext =
		__containerof(next, struct mmap_roshare_vma, base);

	if (!rvma->slice && !rnext->slice)
		return 0;
	if (rvma->slice && rvma->slice == rnext->slice &&
	    rvma->page_off + (uk_vma_len(vma) >> UK_PAGING_PAGE_SHIFT) ==
	    rnext->page_off)
		return 0;
	return -EPERM;
}

/* Copy kept pages of @rvma into private frames and drop its shared slice;
 * pages in [@drop_start, @drop_end) stay unmapped and fault in zeroed.
 */
static int roshare_privatize(struct mmap_roshare_vma *rvma, unsigned long attr,
			     __vaddr_t drop_start, __vaddr_t drop_end)
{
	struct uk_vma *vma = &rvma->base;
	struct uk_pagetable *pt = vma->vas->pt;
	struct mmap_roshare_slice *slice = rvma->slice;
	unsigned long total = uk_vma_len(vma) >> UK_PAGING_PAGE_SHIFT;
	unsigned long dropped = (drop_end > drop_start) ?
		((drop_end - drop_start) >> UK_PAGING_PAGE_SHIFT) : 0;
	unsigned long need = total - dropped;
	int owned = (vma->owner != __NULL);
	unsigned long pt_reserve = owned ?
		(MMAP_ROSHARE_RESERVE + UK_PAGING_PT_PAGES(total) + 4) : 0;
	unsigned long i, k = 0;
	__paddr_t *paddrs = __NULL;
	int rc;

	UK_ASSERT(slice);
	UK_ASSERT(rvma->page_off + total <= slice->npages);

	if (need == 0) {
		rc = uk_paging_page_unmap(pt, vma->start, total,
					  UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
		uk_paging_pt_flush(pt);
		if (unlikely(rc))
			return rc;
		roshare_slice_put(slice);
		rvma->slice = __NULL;
		rvma->page_off = 0;
		return 0;
	}

	paddrs = uk_malloc(vma->vas->a, need * sizeof(*paddrs));
	if (unlikely(!paddrs))
		return -ENOMEM;

	for (i = 0; i < total; i++) {
		__vaddr_t va = vma->start + (i << UK_PAGING_PAGE_SHIFT);
		__paddr_t pa = UK_PAGING_PADDR_ANY;
		__vaddr_t src_kva, dst_kva;

		if (va >= drop_start && va < drop_end)
			continue;

		rc = mmap_alloc_owned_frames(pt, &pa, 1,
					     (need - k - 1) + pt_reserve,
					     owned, 1);
		if (unlikely(rc))
			goto err_free;

		src_kva = uk_paging_page_kmap(
			pt, slice->frames[rvma->page_off + i], 1, 0);
		if (unlikely(src_kva == UK_PAGING_VADDR_INV)) {
			pt->fa->ffree(pt->fa, pa, 1);
			rc = -ENOMEM;
			goto err_free;
		}
		dst_kva = uk_paging_page_kmap(pt, pa, 1, 0);
		if (unlikely(dst_kva == UK_PAGING_VADDR_INV)) {
			uk_paging_page_kunmap(pt, src_kva, 1, 0);
			pt->fa->ffree(pt->fa, pa, 1);
			rc = -ENOMEM;
			goto err_free;
		}
		memcpy((void *)dst_kva, (const void *)src_kva,
		       UK_PAGING_PAGE_SIZE);
		uk_paging_page_kunmap(pt, dst_kva, 1, 0);
		uk_paging_page_kunmap(pt, src_kva, 1, 0);
		paddrs[k++] = pa;
	}

	rc = uk_paging_page_unmap(pt, vma->start, total,
				  UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	uk_paging_pt_flush(pt);
	if (unlikely(rc))
		goto err_free;

	k = 0;
	for (i = 0; i < total; i++) {
		__vaddr_t va = vma->start + (i << UK_PAGING_PAGE_SHIFT);

		if (va >= drop_start && va < drop_end)
			continue;
		rc = uk_paging_page_mapx(
			pt, va, paddrs[k], 1, attr,
			UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL) |
			UK_PAGING_PAGE_FLAG_FORCE_SIZE, __NULL);
		if (unlikely(rc)) {
			if (i > 0) {
				(void)uk_paging_page_unmap(pt, vma->start, i,
							   0);
				uk_paging_pt_flush(pt);
			}
			while (k < need)
				pt->fa->ffree(pt->fa, paddrs[k++], 1);
			uk_free(vma->vas->a, paddrs);
			return rc;
		}
		k++;
	}

	uk_free(vma->vas->a, paddrs);
	roshare_slice_put(slice);
	rvma->slice = __NULL;
	rvma->page_off = 0;
	return 0;

err_free:
	while (k > 0)
		pt->fa->ffree(pt->fa, paddrs[--k], 1);
	uk_free(vma->vas->a, paddrs);
	return rc;
}

static int mmap_roshare_set_attr(struct uk_vma *vma, unsigned long attr)
{
	struct mmap_roshare_vma *rvma =
		__containerof(vma, struct mmap_roshare_vma, base);

	if (!rvma->slice || !(attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))
		return uk_vma_op_set_attr(vma, attr);
	return roshare_privatize(rvma, attr, 0, 0);
}

static int mmap_roshare_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
			       unsigned long advice)
{
	struct mmap_roshare_vma *rvma =
		__containerof(vma, struct mmap_roshare_vma, base);

	if (!rvma->slice)
		return uk_vma_op_advise(vma, vaddr, len, advice);
	if (advice & UK_VMA_ADV_WILLNEED)
		return 0;
	if (advice & UK_VMA_ADV_DONTNEED)
		return roshare_privatize(rvma, vma->attr, vaddr, vaddr + len);
	return 0;
}

static const struct uk_vma_ops mmap_roshare_ops = {
	.get_base	= __NULL,
	.new		= mmap_roshare_new,
	.destroy	= mmap_roshare_destroy,
	.fault		= mmap_roshare_fault,
	.unmap		= mmap_roshare_unmap,
	.split		= mmap_roshare_split,
	.merge		= mmap_roshare_merge,
	.set_attr	= mmap_roshare_set_attr,
	.advise		= mmap_roshare_advise,
	.unmap_batch	= 1,
	.can_quarantine	= 1,
};
#endif /* MMAP_ROSHARE */

static int mmap_copy_frames_read(struct uk_vas *vas, int fd, off_t offset,
				 size_t len, __paddr_t *frames, int owned)
{
	struct uk_pagetable *pt = vas->pt;
	unsigned long npages = len >> UK_PAGING_PAGE_SHIFT;
	unsigned long reserve = owned ?
		(MMAP_ROSHARE_RESERVE + UK_PAGING_PT_PAGES(npages) + 2) : 0;
	union uk_shim_file sf;
	struct stat st;
	size_t want;
	off_t size;
	unsigned long i = 0;
	int eof = 0;
	int rc;
#if CONFIG_LIBVFSCORE
	int legacy = 0;
#endif /* CONFIG_LIBVFSCORE */
#if MMAP_ROSHARE
	struct ramfs_node *rnode = __NULL;
	const char *rn_buf = __NULL;
	size_t rn_size = 0;
	uint64_t rver = 0;
	int ramfs_locked = 0;
#endif

	switch (uk_fdtab_shim_get(fd, &sf)) {
	case UK_SHIM_OFILE:
		rc = (int)uk_sys_fstat(sf.ofile, &st);
		if (unlikely(rc))
			goto out_file;
		if (!S_ISREG(st.st_mode)) {
			rc = -ENODEV;
			goto out_file;
		}
		if ((sf.ofile->mode & O_PATH) ||
		    (sf.ofile->mode & O_ACCMODE) == O_WRONLY) {
			rc = -EACCES;
			goto out_file;
		}
		size = st.st_size;
		break;
#if CONFIG_LIBVFSCORE
	case UK_SHIM_LEGACY:
		legacy = 1;
		if (!sf.vfile->f_dentry ||
		    sf.vfile->f_dentry->d_vnode->v_type != VREG) {
			rc = -ENODEV;
			goto out_file;
		}
		if ((sf.vfile->f_flags & O_PATH) ||
		    !(sf.vfile->f_flags & UK_FREAD)) {
			rc = -EACCES;
			goto out_file;
		}
#if MMAP_ROSHARE
		if (!uk_ramfs_lock_ro_file(sf.vfile, &rnode, &rver, &rn_buf,
					   &rn_size)) {
			ramfs_locked = 1;
			size = (off_t)rn_size;
			break;
		}
#endif
		rc = vfscore_fstat(sf.vfile, &st);
		if (unlikely(rc)) {
			rc = (rc > 0) ? -rc : rc;
			goto out_file;
		}
		size = st.st_size;
		break;
#endif /* CONFIG_LIBVFSCORE */
	default:
		return -EBADF;
	}

	want = (size > offset) ? MIN(len, (size_t)(size - offset)) : 0;

	for (i = 0; i < npages; i++) {
		__paddr_t pa = UK_PAGING_PADDR_ANY;
		__vaddr_t kva;
		size_t foff = (size_t)i << UK_PAGING_PAGE_SHIFT;
		size_t got = 0;

		rc = mmap_alloc_owned_frames(pt, &pa, 1,
					     (npages - i - 1) + reserve,
					     owned, 1);
		if (unlikely(rc))
			goto err_frames;

		kva = uk_paging_page_kmap(pt, pa, 1, 0);
		if (unlikely(kva == UK_PAGING_VADDR_INV)) {
			pt->fa->ffree(pt->fa, pa, 1);
			rc = -ENOMEM;
			goto err_frames;
		}

		if (!eof && foff < want) {
			size_t need = MIN(want - foff,
					  (size_t)UK_PAGING_PAGE_SIZE);

#if MMAP_ROSHARE
			if (ramfs_locked) {
				if (rn_buf) {
					memcpy((void *)kva,
					       rn_buf + (size_t)offset + foff,
					       need);
					got = need;
				}
			} else
#endif
			while (got < need) {
				ssize_t n;

#if CONFIG_LIBVFSCORE
				if (legacy)
					n = vfscore_pread64(
						sf.vfile, (char *)kva + got,
						need - got,
						offset + (off_t)(foff + got));
				else
#endif /* CONFIG_LIBVFSCORE */
					n = uk_sys_pread(
						sf.ofile, (char *)kva + got,
						need - got,
						offset + (off_t)(foff + got));
				if (n == -EINTR)
					continue;
				if (unlikely(n < 0)) {
					uk_paging_page_kunmap(pt, kva, 1, 0);
					pt->fa->ffree(pt->fa, pa, 1);
					rc = (int)n;
					goto err_frames;
				}
				if (n == 0) {
					eof = 1;
					break;
				}
				got += (size_t)n;
			}
		}

		if (got < UK_PAGING_PAGE_SIZE)
			memset((char *)kva + got, 0,
			       UK_PAGING_PAGE_SIZE - got);
		uk_paging_page_kunmap(pt, kva, 1, 0);
		frames[i] = pa;
	}

	rc = 0;
	goto out_file;

err_frames:
	while (i > 0)
		pt->fa->ffree(pt->fa, frames[--i], 1);
out_file:
#if MMAP_ROSHARE
	if (ramfs_locked)
		uk_ramfs_unlock_file(sf.vfile);
#endif
#if CONFIG_LIBVFSCORE
	if (legacy)
		fdrop(sf.vfile);
	else
#endif /* CONFIG_LIBVFSCORE */
		uk_ofile_release(sf.ofile);
	return rc;
}

/* A private file mapping, made by pre-allocating physical frames and reading
 * the file directly into them with no VAS lock held, then installing PTEs
 * under uk_vas_lock().  The file is read once, whole pages past EOF read as
 * zeros, and MADV_DONTNEED zeros pages instead of reloading the file.
 */
static int do_mmap_private_copy(void **addr, size_t len, int prot, int flags,
				int fd, off_t offset)
{
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_alloc *a = uk_alloc_get_default();
	unsigned long attr = prot_to_attr(prot);
	unsigned int align_order = ((unsigned int)flags & MAP_ALIGNMENT_MASK) >>
				   MAP_ALIGNMENT_SHIFT;
	unsigned long align_flag = align_order ? UK_VMA_MAP_ALIGN(align_order) :
						 0;
	int exact = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
	int replace = (flags & MAP_FIXED) && !(flags & MAP_FIXED_NOREPLACE);
	__vaddr_t vaddr = UK_PAGING_VADDR_ANY;
	__paddr_t inline_frames[MMAP_COPY_INLINE_PAGES];
	__paddr_t *frames = inline_frames;
	struct mmap_copy_mapx_ctx mctx;
	unsigned long npages, i;
	const void *owner, *prev_owner;
	int rc;

	if (unlikely(prot & ~VALID_PROT_MASK))
		return -EINVAL;
	/* Every page is populated, and on x86-64 a present page is readable:
	 * PROT_NONE could not be honoured
	 */
	if (unlikely(prot == PROT_NONE))
		return -ENOTSUP;

	/* do_mmap() checked len and offset; the page rounding cannot wrap */
	len = UK_PAGING_PAGE_ALIGN_UP(len);
	npages = len >> UK_PAGING_PAGE_SHIFT;

	if (*addr) {
		vaddr = (__vaddr_t)*addr;
		if (!UK_PAGING_PAGE_ALIGNED(vaddr)) {
			if (exact)
				return -EINVAL;
			vaddr = UK_PAGING_VADDR_ANY;
		} else if (vaddr > __VADDR_MAX - len ||
			   !uk_paging_vaddr_range_isvalid(vaddr, len) ||
			   vaddr < vas->vma_base ||
			   vaddr + len > MMAP_COPY_VADDR_TOP) {
			if (exact)
				return -ENOMEM;
			vaddr = UK_PAGING_VADDR_ANY;
		}
	} else {
		exact = 0;
	}

#if MMAP_ROSHARE
	if (!(prot & PROT_WRITE)) {
		struct mmap_roshare_slice *slice = __NULL;

		rc = mmap_roshare_open(vas, fd, offset, len, &slice);
		if (unlikely(rc < 0))
			return rc;
		if (rc == 0) {
			struct mmap_roshare_args rargs = {
				.slice = slice,
				.page_off = 0,
			};
			unsigned long rflags = UK_VMA_MAP_POPULATE | align_flag;

#ifdef MMAP_ROSHARE_LARGE_SIZE
			if (!align_flag && vaddr == UK_PAGING_VADDR_ANY &&
			    len >= MMAP_ROSHARE_LARGE_SIZE &&
			    (offset & (MMAP_ROSHARE_LARGE_SIZE - 1)) == 0)
				rflags |= UK_VMA_MAP_ALIGN(
					MMAP_ROSHARE_LARGE_SHIFT);
#endif
			uk_vas_lock(vas);
			owner = MMAP_OWNER();
			if (unlikely(len > vas->pt->fa->total_memory)) {
				rc = -ENOMEM;
				goto out_roshare;
			}
			if (vaddr != UK_PAGING_VADDR_ANY)
				MMAP_EVICT_ZOMBIES_LOCKED(vas, vaddr, len);
			if (replace) {
				rc = uk_vma_check_owner(vas, vaddr, len, owner);
				if (unlikely(rc))
					goto out_roshare;
				rc = uk_vma_unmap(vas, vaddr, len, 0);
				if (unlikely(rc && rc != -ENOENT))
					goto out_roshare;
			}
			rc = uk_vma_map_owned(vas, &vaddr, len, attr, rflags,
					      __NULL, &mmap_roshare_ops,
					      &rargs, owner);
			if (unlikely(rc && !exact &&
				     vaddr != UK_PAGING_VADDR_ANY)) {
				vaddr = UK_PAGING_VADDR_ANY;
				rc = uk_vma_map_owned(vas, &vaddr, len, attr,
						      rflags, __NULL,
						      &mmap_roshare_ops,
						      &rargs, owner);
			}
			if (likely(!rc))
				*addr = (void *)vaddr;
out_roshare:
			uk_vas_unlock(vas);
			roshare_slice_put(slice);
			return rc;
		}
	}
#endif /* MMAP_ROSHARE */

	if (npages > MMAP_COPY_INLINE_PAGES) {
		frames = uk_malloc(a, npages * sizeof(*frames));
		if (unlikely(!frames))
			return -ENOMEM;
	}

	rc = mmap_copy_frames_read(vas, fd, offset, len, frames,
				   MMAP_OWNER() != __NULL);
	if (unlikely(rc)) {
		if (frames != inline_frames)
			uk_free(a, frames);
		return rc;
	}

	uk_vas_lock(vas);
	owner = MMAP_OWNER();
	if (unlikely(len > vas->pt->fa->total_memory)) {
		rc = -ENOMEM;
		goto err_free_all;
	}
	if (vaddr != UK_PAGING_VADDR_ANY)
		MMAP_EVICT_ZOMBIES_LOCKED(vas, vaddr, len);
	if (replace) {
		rc = uk_vma_check_owner(vas, vaddr, len, owner);
		if (unlikely(rc))
			goto err_free_all;
		rc = uk_vma_unmap(vas, vaddr, len, 0);
		if (unlikely(rc && rc != -ENOENT))
			goto err_free_all;
	}
	{
		struct uk_vma *staging_vma = __NULL;

		rc = uk_vma_map_owned(vas, &vaddr, len, attr, align_flag,
				      __NULL, &mmap_copy_staging_ops,
				      &staging_vma, owner);
		if (unlikely(rc && !exact && vaddr != UK_PAGING_VADDR_ANY)) {
			vaddr = UK_PAGING_VADDR_ANY;
			rc = uk_vma_map_owned(vas, &vaddr, len, attr,
					      align_flag, __NULL,
					      &mmap_copy_staging_ops,
					      &staging_vma, owner);
		}
		if (unlikely(rc))
			goto err_free_all;

		mctx = (struct mmap_copy_mapx_ctx){
			.start = vaddr,
			.frames = frames,
			.npages = npages,
			.mapped = 0,
		};
		prev_owner = uk_paging_pt_scope_owner(vas->pt, owner);
		rc = uk_paging_page_mapx(
			vas->pt, vaddr, 0, npages, attr,
			UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL) |
			UK_PAGING_PAGE_FLAG_FORCE_SIZE,
			&(struct uk_paging_page_mapx){
				.map = mmap_copy_mapx,
				.ctx = &mctx,
			});
		uk_paging_pt_scope_owner(vas->pt, prev_owner);
		if (unlikely(rc)) {
			int urc __maybe_unused;

			urc = uk_vma_unmap(vas, vaddr, len, 0);
			UK_ASSERT(urc == 0);
			uk_vas_unlock(vas);
			for (i = mctx.mapped; i < npages; i++)
				vas->pt->fa->ffree(vas->pt->fa, frames[i], 1);
			if (frames != inline_frames)
				uk_free(a, frames);
			return rc;
		}

		UK_ASSERT(staging_vma);
		staging_vma->ops = &uk_vma_anon_ops;
	}

	*addr = (void *)vaddr;
	uk_vas_unlock(vas);
	if (frames != inline_frames)
		uk_free(a, frames);
	return 0;

err_free_all:
	uk_vas_unlock(vas);
	for (i = 0; i < npages; i++)
		vas->pt->fa->ffree(vas->pt->fa, frames[i], 1);
	if (frames != inline_frames)
		uk_free(a, frames);
	return rc;
}
#endif /* MMAP_PRIVATE_COPY */
