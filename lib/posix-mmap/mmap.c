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
#else
#define MMAP_OWNER() NULL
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

	if (*addr) {
		if (flags & MAP_FIXED)
			vflags |= UK_VMA_MAP_REPLACE;

		vaddr = (__vaddr_t)*addr;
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
			/* MAP_SHARED(_VALIDATE): Note, we ignore it for
			 * anonymous memory since we only have a single
			 * process. There is no one to share the mapping with.
			 * It is thus fine to create a private mapping.
			 */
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

		vargs = NULL;
		vops  = &uk_vma_anon_ops;
	} else {
#if CONFIG_LIBPOSIX_FDTAB
		union uk_shim_file sf;

		if ((flags & MAP_SHARED) ||
		    (flags & MAP_SHARED_VALIDATE) == MAP_SHARED_VALIDATE)
			vflags |= UK_VMA_FILE_SHARED;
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

	if (flags & MAP_POPULATE)
		vflags |= UK_VMA_MAP_POPULATE;

	/* MAP_LOCKED: Ignored for now */
	/* MAP_NONBLOCKED: Ignored for now */
	/* MAP_NORESERVE : Ignored for now */

	rc = uk_vma_map_owned(vas, &vaddr, len, vattr, vflags, NULL, vops,
			      vargs, MMAP_OWNER());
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

	uk_vas_lock(vas);
	rc = uk_vma_check_owner(vas, vaddr, alen, MMAP_OWNER());
	if (likely(!rc))
		rc = uk_vma_unmap(vas, vaddr, alen, 0);
	uk_vas_unlock(vas);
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
	rc = uk_vma_check_owner(vas, vaddr, alen, MMAP_OWNER());
	if (likely(!rc))
		rc = uk_vma_set_attr(vas, vaddr, alen, vattr,
				     UK_VMA_FLAG_STRICT_VMA_CHECK);
	uk_vas_unlock(vas);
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
	default:
		/* Just ignore unsupported advices for now. The call to
		 * uk_vma_advise() does not have an effect but will validate
		 * parameters nevertheless and return errors if needed.
		 */
		break;
	}

	uk_vas_lock(vas);
	rc = uk_vma_check_owner(vas, vaddr, alen, MMAP_OWNER());
	if (likely(!rc))
		rc = uk_vma_advise(vas, vaddr, alen, vadvice,
				   UK_VMA_FLAG_STRICT_VMA_CHECK);
	uk_vas_unlock(vas);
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
/* Reads at most @len bytes of the regular file behind @fd from @offset into
 * a kernel buffer.  One reference to the open file is held throughout, so a
 * concurrent close or dup2() cannot redirect the reads.  Returns the number
 * of bytes read (short only at the end of the file) and sets *@bufp (NULL
 * when nothing is read), or a negative errno.
 */
static ssize_t mmap_copy_read(int fd, off_t offset, size_t len, void **bufp)
{
	struct uk_alloc *a = uk_alloc_get_default();
	union uk_shim_file sf;
	struct stat st;
	size_t want, done = 0;
	char *buf = NULL;
	ssize_t n;
	off_t size;
#if CONFIG_LIBVFSCORE
	int legacy = 0;
#endif /* CONFIG_LIBVFSCORE */

	switch (uk_fdtab_shim_get(fd, &sf)) {
	case UK_SHIM_OFILE:
		n = uk_sys_fstat(sf.ofile, &st);
		if (unlikely(n))
			goto out;
		if (!S_ISREG(st.st_mode)) {
			n = -ENODEV;
			goto out;
		}
		if ((sf.ofile->mode & O_PATH) ||
		    (sf.ofile->mode & O_ACCMODE) == O_WRONLY) {
			n = -EACCES;
			goto out;
		}
		size = st.st_size;
		break;
#if CONFIG_LIBVFSCORE
	case UK_SHIM_LEGACY:
		legacy = 1;
		if (!sf.vfile->f_dentry ||
		    sf.vfile->f_dentry->d_vnode->v_type != VREG) {
			n = -ENODEV;
			goto out;
		}
		if ((sf.vfile->f_flags & O_PATH) ||
		    !(sf.vfile->f_flags & UK_FREAD)) {
			n = -EACCES;
			goto out;
		}
		/* The file's current size: a cached v_size may be stale */
		n = vfscore_fstat(sf.vfile, &st);
		if (unlikely(n)) {
			n = (n > 0) ? -n : n;
			goto out;
		}
		size = st.st_size;
		break;
#endif /* CONFIG_LIBVFSCORE */
	default:
		return -EBADF;
	}

	/* What lies past the end of the file reads as zeros */
	want = (size > offset) ? MIN(len, (size_t)(size - offset)) : 0;
	if (want) {
		buf = uk_malloc(a, want);
		if (unlikely(!buf)) {
			n = -ENOMEM;
			goto out;
		}
	}

	while (done < want) {
		/* vfscore refuses a single read past INT_MAX bytes */
		size_t chunk = MIN(want - done, (size_t)INT_MAX);

#if CONFIG_LIBVFSCORE
		if (legacy)
			n = vfscore_pread64(sf.vfile, buf + done, chunk,
					    offset + done);
		else
#endif /* CONFIG_LIBVFSCORE */
			n = uk_sys_pread(sf.ofile, buf + done, chunk,
					 offset + done);
		if (unlikely(n < 0))
			goto out;
		if (n == 0)
			break;
		done += n;
	}
	n = done;

out:
#if CONFIG_LIBVFSCORE
	if (legacy)
		fdrop(sf.vfile);
	else
#endif /* CONFIG_LIBVFSCORE */
		uk_ofile_release(sf.ofile);
	if (n < 0 || done == 0) {
		uk_free(a, buf);
		buf = NULL;
	}
	*bufp = buf;
	return n;
}

/* Names a copy's VMA until it is complete.  No other VMA has this name,
 * so the new VMA merges with no neighbor: unmapping it after a failure
 * needs no split, and so cannot fail.
 */
static const char mmap_copy_staging[] = "mmap private copy";

/* The copy being populated.  Only set while the space is locked, which the
 * page fault handler takes as well, so no fault sees it half set.
 */
static struct {
	__vaddr_t start;
	const char *buf;
	size_t n;
} mmap_copy_src;

/* Supplies a frame for the copy's VMA, filled from the buffer (the rest
 * zeroed) through a kernel alias before the populate installs the PTE, so
 * no page of the mapping is ever visible unfilled, nor with any protection
 * but its own.
 */
static int mmap_copy_fault(struct uk_vma *vma, struct uk_vm_fault *fault)
{
	struct uk_pagetable * const pt = vma->vas->pt;
	unsigned long pages = fault->len / UK_PAGING_PAGE_SIZE;
	__paddr_t paddr = UK_PAGING_PADDR_ANY;
	size_t off, cp = 0;
	__vaddr_t kva;
	int rc;

	UK_ASSERT(vma->name == mmap_copy_staging);
	UK_ASSERT(mmap_copy_src.start == vma->start);
	UK_ASSERT(fault->vbase >= vma->start &&
		  fault->len <= vma->end - fault->vbase);
	UK_ASSERT(fault->type & UK_VMA_FAULT_NONPRESENT);

	rc = pt->fa->falloc(pt->fa, &paddr, pages, FALLOC_FLAG_ALIGNED);
	if (unlikely(rc))
		return rc;

	kva = uk_paging_page_kmap(pt, paddr, pages, 0);
	if (unlikely(kva == UK_PAGING_VADDR_INV)) {
		pt->fa->ffree(pt->fa, paddr, pages);
		return -ENOMEM;
	}
	off = fault->vbase - vma->start;
	if (off < mmap_copy_src.n)
		cp = MIN(mmap_copy_src.n - off, fault->len);
	if (cp)
		memcpy((void *)kva, mmap_copy_src.buf + off, cp);
	memset((char *)kva + cp, 0, fault->len - cp);
	uk_paging_page_kunmap(pt, kva, pages, 0);

	fault->paddr = paddr;
	return 0;
}

/* The anonymous operations, but for the fault: only the populate faults
 * on this type, as the space stays locked until the VMA is retyped
 * anonymous.  No get_base: the copy is placed from the VMEM base.
 */
static const struct uk_vma_ops mmap_copy_ops = {
	.get_base	= __NULL,
	.new		= __NULL,
	.destroy	= __NULL,
	.fault		= mmap_copy_fault,
	.unmap		= uk_vma_op_unmap,
	.split		= __NULL,
	.merge		= __NULL,
	.set_attr	= uk_vma_op_set_attr,
	.advise		= uk_vma_op_advise,
};

/* A private file mapping, made as a copy: the file is read into a kernel
 * buffer first (reading may sleep, so no VMA lock is held).  Then, with the
 * space locked, a VMA with the protection asked for is mapped and backed in
 * full, each frame filled from the buffer before its page is mapped, and
 * the VMA becomes anonymous memory.  The file is read once, so later
 * changes to it are not seen (POSIX leaves that unspecified for
 * MAP_PRIVATE); whole pages past its end read as zeros instead of raising
 * SIGBUS; and the memory is anonymous, so MADV_DONTNEED zeros it instead
 * of reloading the file.  Shared mappings are refused.
 */
static int do_mmap_private_copy(void **addr, size_t len, int prot, int flags,
				int fd, off_t offset)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned long attr = prot_to_attr(prot);
	int exact = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
	int replace = (flags & MAP_FIXED) && !(flags & MAP_FIXED_NOREPLACE);
	__vaddr_t vaddr = UK_PAGING_VADDR_ANY;
	const void *owner;
	void *buf;
	ssize_t n;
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

	n = mmap_copy_read(fd, offset, len, &buf);
	if (unlikely(n < 0))
		return (int)n;

	uk_vas_lock(vas);
	owner = MMAP_OWNER();
	/* More than could ever be backed: fail before replacing anything */
	if (unlikely(len > vas->pt->fa->total_memory)) {
		rc = -ENOMEM;
		goto out;
	}
	/* Unmap what a MAP_FIXED replaces first: the new VMA must cover all
	 * of [vaddr, vaddr + len), holes included.
	 */
	if (replace) {
		rc = uk_vma_check_owner(vas, vaddr, len, owner);
		if (unlikely(rc))
			goto out;
		rc = uk_vma_unmap(vas, vaddr, len, 0);
		if (unlikely(rc && rc != -ENOENT))
			goto out;
	}
	rc = uk_vma_map_owned(vas, &vaddr, len, attr, 0, mmap_copy_staging,
			      &mmap_copy_ops, NULL, owner);
	/* A hint may land anywhere; MAP_FIXED(_NOREPLACE) may not */
	if (unlikely(rc && !exact && vaddr != UK_PAGING_VADDR_ANY)) {
		vaddr = UK_PAGING_VADDR_ANY;
		rc = uk_vma_map_owned(vas, &vaddr, len, attr, 0,
				      mmap_copy_staging, &mmap_copy_ops,
				      NULL, owner);
	}
	if (unlikely(rc))
		goto out;

	/* Back every page now or fail (unlike MAP_POPULATE, not best effort),
	 * each filled by mmap_copy_fault() before it is mapped
	 */
	mmap_copy_src.start = vaddr;
	mmap_copy_src.buf = buf;
	mmap_copy_src.n = n;
	rc = uk_vma_advise(vas, vaddr, len, UK_VMA_ADV_WILLNEED,
			   UK_VMA_FLAG_STRICT_VMA_CHECK);
	mmap_copy_src.start = 0;
	mmap_copy_src.buf = NULL;
	mmap_copy_src.n = 0;
	if (unlikely(rc))
		goto err_unmap;

	rc = uk_vma_retype(vas, vaddr, &uk_vma_anon_ops, NULL);
	UK_ASSERT(rc == 0);
	*addr = (void *)vaddr;
	goto out;

err_unmap:
	/* The whole, unmerged VMA: no split, so this cannot fail.  It frees
	 * the frames the populate mapped.
	 */
	uk_vma_unmap(vas, vaddr, len, 0);
out:
	uk_vas_unlock(vas);
	uk_free(uk_alloc_get_default(), buf);
	return rc;
}
#endif /* MMAP_PRIVATE_COPY */
