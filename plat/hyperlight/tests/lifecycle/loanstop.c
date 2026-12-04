/* SPDX-License-Identifier: BSD-3-Clause */
#include <sched.h>
#include <stdio.h>
#include <unistd.h>
#include <uk/process.h>
#include <uk/sched.h>

static int loan;

static void __noreturn lender(void *argc, void *argv)
{
	pid_t child;

	(void)argc;
	(void)argv;
	child = vfork();
	if (!child) {
		/* Kernel fixture: keep the borrowed stack live until shutdown.
		 * Sleep rather than consuming a vCPU; the host bounds the boot.
		 */
		__atomic_store_n(&loan, 1, __ATOMIC_RELEASE);
		uk_sched_thread_sleep(30000000000ULL);
		_exit(1);
	}
	_exit(child < 0);
}

int main(void)
{
	if (uk_posix_process_run(lender, 0, NULL) < 0)
		return 1;
	while (!__atomic_load_n(&loan, __ATOMIC_ACQUIRE))
		sched_yield();
	puts("smptest: PASS");
	return 0;
}
