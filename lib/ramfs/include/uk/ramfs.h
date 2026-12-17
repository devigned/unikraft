/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __UK_RAMFS_H__
#define __UK_RAMFS_H__

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct vfscore_file;
struct ramfs_node;

typedef void (*uk_ramfs_invalidate_fn)(struct ramfs_node *np);

/* Register a callback invoked whenever @np is opened for write, modified,
 * truncated, unlinked, moved, or freed.
 */
void uk_ramfs_set_invalidate(uk_ramfs_invalidate_fn fn);

/* If @fp names a live, writer-free regular ramfs file open for reading,
 * lock its vnode, store its identity and buffer in the output pointers,
 * and return 0; caller must release with uk_ramfs_unlock_file(@fp).
 * Otherwise return -1 with no lock held.
 */
int uk_ramfs_lock_ro_file(struct vfscore_file *fp,
			  struct ramfs_node **npp, uint64_t *verp,
			  const char **bufp, size_t *sizep);
void uk_ramfs_unlock_file(struct vfscore_file *fp);

#endif /* __UK_RAMFS_H__ */
