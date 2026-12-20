/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <uk/binfmt.h>

static int keep, drop;

/* The loader supplies an aligned program-entry stack, not a C call frame. */
#if defined(__x86_64__)
#define ENTRY_ATTR __attribute__((force_align_arg_pointer, noreturn))
#else
#define ENTRY_ATTR __attribute__((noreturn))
#endif

static void ENTRY_ATTR image(void)
{
	if (fcntl(keep, F_GETFD) || fcntl(drop, F_GETFD) != -1 || errno != EBADF)
		_exit(1);
	_exit(42);
}

static int load(struct uk_binfmt_loader_args *a)
{
	if (strcmp(a->pathname, "/native-check"))
		return UK_BINFMT_NOT_HANDLED;
	a->ctx.ip = (__uptr)image;
	return UK_BINFMT_HANDLED;
}

static int unload(struct uk_binfmt_loader_args *a)
{
	(void)a;
	return 0;
}

int main(void)
{
	static struct uk_binfmt_loader loader = {
		.name = "native-check", .type = UK_BINFMT_LOADER_TYPE_EXEC,
		.ops = { .load = load, .unload = unload }, .native = 1
	};
	static char *const argv[] = { "native-check", NULL };
	pid_t child;
	siginfo_t si;
	int status;

	keep = eventfd(0, 0);
	drop = eventfd(0, EFD_CLOEXEC);
	if (keep < 0 || drop < 0 || uk_binfmt_register(&loader))
		return 1;
	child = vfork();
	if (!child) {
		execve("/native-check", argv, NULL);
		_exit(2);
	}
	if (child < 0 || waitid(P_PID, child, &si, WEXITED | WNOWAIT) ||
	    si.si_pid != child || si.si_code != CLD_EXITED || si.si_status != 42 ||
	    waitpid(child, &status, 0) != child ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 42 ||
	    fcntl(drop, F_GETFD) != FD_CLOEXEC || close(keep) || close(drop))
		return 1;
	puts("smptest: PASS");
	return 0;
}
