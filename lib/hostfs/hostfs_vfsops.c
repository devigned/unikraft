/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors. */

/*
 * hostfs — VFS operations for host filesystem pass-through.
 *
 * Mounts are backed by Hyperlight host functions (fs_stat, fs_read_bytes,
 * fs_write_bytes, fs_mkdir, fs_unlink, fs_truncate, fs_list).  Each VFS
 * operation makes a synchronous host call via hl_hcall_*.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/essentials.h>
#include <uk/thread.h>
#include <vfscore/vnode.h>
#include <vfscore/mount.h>

#include <hyperlight/hcall.h>
#include <hyperlight/transport.h>
#include <uk/spinlock.h>
#include <uk/lcpu.h>
#include <uk/mutex.h>

#include "hostfs.h"

extern struct vnops hostfs_vnops;

struct hostfs_io hostfs_io;

struct hostfs_buffer {
	struct uk_list_head link;
	struct uk_thread *owner;
	__u8 data[];
};

/* The buffers operations hold, for hostfs_thread_term() to find. */
static UK_LIST_HEAD(hostfs_buffers);
/* Threads on any CPU end, and so walk the list (hostfs_thread_term()) */
static uk_spinlock hostfs_buffers_lock = UK_SPINLOCK_INITIALIZER();

/*
 * Released buffers, kept for the next operations: at most
 * HOSTFS_SPARE_MAX, all of hostfs_io.result_max bytes (sized once, by the
 * first mount).
 *
 * A buffer is a little over 16 pages, and from 16 pages on the heap gives
 * the frames behind a block back as it is freed and maps new ones as it is
 * handed out again (lib/ukboot/boot.c, HEAP_RELEASE_MIN_PAGES): a malloc()
 * and free() per operation unmaps and maps most of the buffer every time,
 * which made a small read half as slow again.
 *
 * One operation at a time is the common case and takes the same buffer
 * every time. More than one is in flight only when threads park in their
 * host calls (async host calls), and then each needs a buffer of its own
 * for as long as it waits; the list keeps as many as were in use at once,
 * up to HOSTFS_SPARE_MAX, and operations beyond that allocate and free as
 * before. So a guest that only ever has one operation in flight pins one
 * buffer (the two global ones this replaced were twice that), and none
 * pins more than HOSTFS_SPARE_MAX.
 *
 * No lock: threads are cooperative on a single vCPU and nothing here
 * yields, the thread termination hook included.
 */
#define HOSTFS_SPARE_MAX 4

static UK_LIST_HEAD(hostfs_spares);
static unsigned int hostfs_spare_count;

/* Keep the buffer for the next operation, or return it to free unlocked.
 * Newest first: the next operation takes the buffer just written to.
 */
static struct hostfs_buffer *hostfs_buffer_put_locked(struct hostfs_buffer *buf)
{
	uk_list_del(&buf->link);
	if (hostfs_spare_count < HOSTFS_SPARE_MAX) {
		uk_list_add(&buf->link, &hostfs_spares);
		hostfs_spare_count++;
		return NULL;
	}
	return buf;
}

__u8 *hostfs_io_acquire(void)
{
	struct hostfs_buffer *buf = NULL;
	unsigned long irqf;

	if (!hostfs_io_lane())
		return NULL;
	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&hostfs_buffers_lock);
	if (hostfs_spare_count) {
		buf = uk_list_first_entry(&hostfs_spares, struct hostfs_buffer,
					  link);
		uk_list_del(&buf->link);
		hostfs_spare_count--;
		buf->owner = uk_thread_current();
		uk_list_add_tail(&buf->link, &hostfs_buffers);
	}
	uk_spin_unlock(&hostfs_buffers_lock);
	uk_lcpu_restore_irqf(irqf);
	if (buf)
		return buf->data;

	buf = malloc(sizeof(*buf) + hostfs_io.result_max);
	if (!buf)
		return NULL;
	buf->owner = uk_thread_current();
	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&hostfs_buffers_lock);
	uk_list_add_tail(&buf->link, &hostfs_buffers);
	uk_spin_unlock(&hostfs_buffers_lock);
	uk_lcpu_restore_irqf(irqf);
	return buf->data;
}

void hostfs_io_release(__u8 **data)
{
	struct hostfs_buffer *buf, *drop;
	unsigned long irqf;

	if (!*data)
		return;
	buf = __containerof(*data, struct hostfs_buffer, data);
	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&hostfs_buffers_lock);
	drop = hostfs_buffer_put_locked(buf);
	uk_spin_unlock(&hostfs_buffers_lock);
	uk_lcpu_restore_irqf(irqf);
	if (drop)
		free(drop);
	*data = NULL;
}

/* A killed thread never unwinds, so its operations' buffers are taken back
 * here. They can be reused at once: a thread being terminated is not
 * waiting any more, and plat/hyperlight's own hook (hl_async_thread_term)
 * drops its pending replies without writing them, whichever of the two
 * hooks runs first, as nothing is delivered to that thread in between.
 */
static void hostfs_thread_term(struct uk_thread *thread)
{
	struct hostfs_buffer *buf, *next;
	UK_LIST_HEAD(mine);
	unsigned long irqf;

	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&hostfs_buffers_lock);
	uk_list_for_each_entry_safe(buf, next, &hostfs_buffers, link) {
		if (buf->owner == thread && hostfs_buffer_put_locked(buf))
			uk_list_add_tail(&buf->link, &mine);
	}
	uk_spin_unlock(&hostfs_buffers_lock);
	uk_lcpu_restore_irqf(irqf);
	/* free() unlocked */
	uk_list_for_each_entry_safe(buf, next, &mine, link)
		free(buf);
}

UK_THREAD_INIT_PRIO_FLAGS(0, hostfs_thread_term, 0, 0);

/* Mounts are not serialised: one first mount sizes, the rest wait. */
static struct uk_mutex hostfs_io_init_lock =
	UK_MUTEX_INITIALIZER(hostfs_io_init_lock);

int hostfs_io_init(void)
{
	__u64 max = hl_hcall_max_payload();
	__u64 chunk, preferred;
	int err = 0;

	if (__atomic_load_n(&hostfs_io.result_max, __ATOMIC_ACQUIRE))
		return 0;
	uk_mutex_lock(&hostfs_io_init_lock);
	if (__atomic_load_n(&hostfs_io.result_max, __ATOMIC_RELAXED))
		goto out;
	if (unlikely(max <= HOSTFS_STATUS_LEN)) {
		err = EIO;
		goto out;
	}

	/* As much as a call carries, unless the host prefers less. */
	chunk = max - HOSTFS_STATUS_LEN;
	if (hl_hcall_ulong("GetHostFsChunkSize", NULL, 0, &preferred) == 0 &&
	    preferred > 0 && preferred < chunk)
		chunk = preferred;

	hostfs_io.chunk = chunk;
	__atomic_store_n(&hostfs_io.result_max, max, __ATOMIC_RELEASE);
out:
	uk_mutex_unlock(&hostfs_io_init_lock);
	return err;
}

int hostfs_opt(const char *opts, const char *opt)
{
	const __sz len = strlen(opt);

	while (opts && *opts) {
		const char *end = strchr(opts, ',');
		__sz n = end ? (__sz)(end - opts) : strlen(opts);

		if (n == len && !strncmp(opts, opt, len))
			return 1;
		opts = end ? end + 1 : NULL;
	}
	return 0;
}

static int hostfs_mount(struct mount *mp, const char *dev,
			int flags __unused, const void *data)
{
	struct hostfs_node *root;
	int mount_idx = 0;
	int err;

	if (dev && dev[0] != '\0') {
		char *endp;
		long val = strtol(dev, &endp, 10);
		if (endp != dev && *endp == '\0')
			mount_idx = (int)val;
	}

	err = hostfs_io_init();
	if (err)
		return err;

	root = malloc(sizeof(*root));
	if (!root)
		return ENOMEM;

	memset(root, 0, sizeof(*root));
	root->hf_path[0] = '\0'; /* root is "" (relative to host mount) */
	root->hf_type = VDIR;
	root->hf_mount_idx = mount_idx;
	hostfs_map_node_init(root);
	root->hf_mnt = hostfs_mnt_add(mp, mount_idx, data);

	mp->m_root->d_vnode->v_data = root;
	mp->m_root->d_vnode->v_type = VDIR;
	mp->m_root->d_vnode->v_mode = S_IFDIR | 0755;

	return 0;
}

static int hostfs_unmount(struct mount *mp, int flags)
{
	/* Every dentry under the root, an open file's or a cwd's, holds a
	 * reference on it, and vfscore would free the mount from under
	 * them: refuse, unless forced.
	 */
	if (uk_refcount_read(&mp->m_root->d_refcnt) > 1 && !(flags & MNT_FORCE))
		return EBUSY;

	hostfs_mnt_del(mp);
	/* Releases the root, whose inactive frees its hostfs_node. */
	vfscore_release_mp_dentries(mp);
	return 0;
}

#define hostfs_sync    ((vfsop_sync_t)vfscore_nullop)
#define hostfs_vget    ((vfsop_vget_t)vfscore_nullop)
#define hostfs_statfs  ((vfsop_statfs_t)vfscore_nullop)

struct vfsops hostfs_vfsops = {
	hostfs_mount,
	hostfs_unmount,
	hostfs_sync,
	hostfs_vget,
	hostfs_statfs,
	&hostfs_vnops,
};

static struct vfscore_fs_type fs_hostfs = {
	.vs_name = "hostfs",
	.vs_init = NULL,
	.vs_op = &hostfs_vfsops,
};

UK_FS_REGISTER(fs_hostfs);
