/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <uk/plat/smp.h>
#include <uk/pm.h>

static void *noop(void *unused)
{
	return unused;
}

static void *halt(void *unused)
{
	if (!ukplat_smp_idx())
		exit(1);
	puts("smptest: PASS");
#ifdef TEST_AP_EXIT_GROUP
	_Exit(0);
#else
	uk_pm_syshalt();
#endif
}

int main(void)
{
	pthread_t child;

	if (pthread_create(&child, NULL, noop, NULL) || pthread_join(child, NULL) ||
	    pthread_create(&child, NULL, halt, NULL))
		return 1;
	/* Keep the BSP runnable: shutdown must not depend on reaching idle. */
	for (;;)
		sched_yield();
}
