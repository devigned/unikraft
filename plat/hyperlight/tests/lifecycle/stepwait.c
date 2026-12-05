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

#ifdef HL_PTBOOT_STEPWAIT
static uint32_t gates[2];

/* Use the existing private pump hook. Only a no-argument step returning
 * VecBytes can enter here. Each gate must already have a real waiter.
 */
int hl_private_rampark_step(void)
{
	static unsigned int next;
	uint32_t *gate;

	if (ukplat_smp_idx())
		return -1;
	if (next == 2)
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

	if (!ukplat_smp_idx() || nanosleep(&timer, NULL))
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
	    pthread_create(&child, NULL, sleeper, NULL) ||
	    pthread_join(child, &result) || result)
		return 1;
	puts("smptest: PASS");
	return 0;
}
