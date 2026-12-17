/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __UK_RAMFS_H__
#define __UK_RAMFS_H__

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct vfscore_file;
struct ramfs_node;
struct uio;

typedef void (*uk_ramfs_invalidate_fn)(struct ramfs_node *np);

/* Register a callback invoked whenever @np is opened for write, modified,
 * truncated, unlinked, moved, or freed.
 */
void uk_ramfs_set_invalidate(uk_ramfs_invalidate_fn fn);

/* If @fp names a live, writer-free regular ramfs file open for reading,
 * acquire shared rn_iolock, store its identity and buffer in the output
 * pointers, and return 0; caller must release with uk_ramfs_unlock_file(@fp).
 * Otherwise return -1 with no lock held.
 */
int uk_ramfs_lock_ro_file(struct vfscore_file *fp,
			  struct ramfs_node **npp, uint64_t *verp,
			  const char **bufp, size_t *sizep);
void uk_ramfs_unlock_file(struct vfscore_file *fp);

/* Positional read fast path for regular ramfs files under shared rn_iolock.
 * Returns 1 with *@errp set to the positive errno (or 0) if handled, else 0.
 */
int uk_ramfs_try_pread(struct vfscore_file *fp, struct uio *uio, int *errp);

#endif /* __UK_RAMFS_H__ */
