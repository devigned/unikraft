/* SPDX-License-Identifier: BSD-3-Clause */
#ifdef HL_PTBOOT_STEPWAIT
#define _GNU_SOURCE
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <uk/plat/smp.h>
#ifdef HL_PRIVATE_POOLCYCLE
int hl_poolcycle_peer(void);
int hl_poolcycle_run(void);
#endif

#ifdef HL_PTBOOT_STEPWAIT
#ifdef HL_PRIVATE_POOLCYCLE
static uint32_t gates[3];
static int final_gate;
#else
static uint32_t gates[2];
#endif

/* Use the existing private pump hook. Only a no-argument step returning
 * VecBytes can enter here. Each gate must already have a real waiter.
 */
int hl_private_rampark_step(void)
{
	static unsigned int next;
	uint32_t *gate;

	if (ukplat_smp_idx())
		return -1;
#ifdef HL_PRIVATE_POOLCYCLE
	if (next == 3 || (next == 2 && !final_gate))
#else
	if (next == 2)
#endif
		return 0; /* Only the ordinary timer/join can still be pending. */
	gate = &gates[next++];
	__atomic_store_n(gate, 1, __ATOMIC_RELEASE);
	return syscall(SYS_futex, gate, FUTEX_WAKE, 1, NULL, NULL, 0) != 1;
}

static int wait_step(unsigned int i)
{
	return syscall(SYS_futex, &gates[i], FUTEX_WAIT, 0, NULL, NULL, 0) == 0 &&
	       __atomic_load_n(&gates[i], __ATOMIC_ACQUIRE) == 1;
}
#endif

static void *noop(void *unused)
{
	return unused;
}

static void *sleeper(void *unused)
{
	struct timespec timer = { .tv_nsec = 300000000 };

	if (!ukplat_smp_idx()
#ifdef HL_PRIVATE_POOLCYCLE
	    || hl_poolcycle_peer()
#endif
	    || nanosleep(&timer, NULL))
		return (void *)1;
	return unused;
}

int main(void)
{
	pthread_t child;
	void *result;

#ifdef HL_PTBOOT_STEPWAIT
	if (!wait_step(0) || !wait_step(1))
		return 1;
#endif
	if (pthread_create(&child, NULL, noop, NULL) || pthread_join(child, NULL) ||
	    pthread_create(&child, NULL, sleeper, NULL))
		return 1;
#ifdef HL_PRIVATE_POOLCYCLE
	int rc = hl_poolcycle_run();

	if (pthread_join(child, &result) || result || rc)
#else
	if (pthread_join(child, &result) || result)
#endif
		return 1;
#ifdef HL_PRIVATE_POOLCYCLE
	if (puts("poolcycle: drained") == EOF || fflush(stdout) == EOF ||
	    ferror(stdout))
		return 1;
	final_gate = 1;
	if (!wait_step(2))
		return 1;
#endif
	puts("smptest: PASS");
	return 0;
}
