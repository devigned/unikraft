/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Process groups and sessions, as setsid(2) and setpgid(2) describe them.
 * There is no controlling terminal: a session only groups process groups,
 * which is what a supervisor needs to signal (kill(-pgid)) or reap
 * (wait4(-pgid)) everything a command started.
 */

#include <errno.h>
#include <sys/types.h>

#include <uk/process.h>
#include <uk/syscall.h>

#include "process.h"

/* @p leaves its group: wake its parent's threads waiting for a child of
 * that group, which may have no child left in it (ECHILD).
 */
static struct posix_process *pgroup_parent_locked(struct posix_process *p)
{
	if (p->parent)
		pprocess_get(p->parent);
	return p->parent;
}

static void pgroup_notify(struct posix_process *p)
{
	if (p) {
		pprocess_wake_waiters(p);
		pprocess_put(p);
	}
}

/* Whether a process of @sid has @pgid as its group */
static bool pgroup_exists(pid_t pgid, pid_t sid)
{
	struct posix_process *p;

	uk_pprocess_foreach(p) {
		if (p->pgid == pgid && p->sid == sid)
			return true;
	}
	return false;
}

UK_SYSCALL_R_DEFINE(pid_t, setsid)
{
	struct posix_process *this = uk_pprocess_current();
	struct posix_process *p, *parent;
	unsigned long flags;
	pid_t sid;

	UK_ASSERT(this);

	/* A group leader cannot leave: its group would span two sessions */
	flags = uk_smp_lock(&tid_lock);
	uk_pprocess_foreach(p) {
		if (p->pgid == this->pid) {
			uk_smp_unlock(&tid_lock, flags);
			return -EPERM;
		}
	}

	parent = pgroup_parent_locked(this);
	sid = this->sid = this->pid;
	this->pgid = this->pid;
	uk_smp_unlock(&tid_lock, flags);
	pgroup_notify(parent);
	return sid;
}

UK_SYSCALL_R_DEFINE(pid_t, getsid, pid_t, pid)
{
	unsigned long flags = uk_smp_lock(&tid_lock);
	struct posix_process *p = pid ? pid2pprocess(pid) : uk_pprocess_current();
	pid_t sid = p ? p->sid : -ESRCH;

	uk_smp_unlock(&tid_lock, flags);
	return sid;
}

UK_SYSCALL_R_DEFINE(int, setpgid, pid_t, pid, pid_t, pgid)
{
	struct posix_process *this = uk_pprocess_current();
	struct posix_process *p, *parent = NULL;
	unsigned long flags;
	int ret;

	UK_ASSERT(this);

	if (pgid < 0)
		return -EINVAL;

	/* Only the caller or one of its children can be moved */
	flags = uk_smp_lock(&tid_lock);
	p = pid ? pid2pprocess(pid) : this;
	ret = -ESRCH;
	if (!p || (p != this && p->parent != this))
		goto out;

	ret = -EPERM;
	if (p->sid == p->pid || p->sid != this->sid)
		goto out;

	if (!pgid)
		pgid = p->pid;

	/* Join a group of this session, or start one named after p */
	if (pgid != p->pid && !pgroup_exists(pgid, this->sid))
		goto out;

	if (p->pgid != pgid)
		parent = pgroup_parent_locked(p);
	p->pgid = pgid;
	ret = 0;
out:
	uk_smp_unlock(&tid_lock, flags);
	pgroup_notify(parent);
	return ret;
}

UK_SYSCALL_R_DEFINE(pid_t, getpgid, pid_t, pid)
{
	unsigned long flags = uk_smp_lock(&tid_lock);
	struct posix_process *p = pid ? pid2pprocess(pid) : uk_pprocess_current();
	pid_t pgid = p ? p->pgid : -ESRCH;

	uk_smp_unlock(&tid_lock, flags);
	return pgid;
}

UK_SYSCALL_R_DEFINE(pid_t, getpgrp)
{
	return uk_pprocess_current()->pgid;
}
