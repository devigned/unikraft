/* SPDX-License-Identifier: BSD-3-Clause */
#include <stdint.h>
#include <stdio.h>
#include <uk/plat/config.h>
#include <uk/plat/smp.h>
#include <uk/sched.h>

static struct uk_thread *peers[2];
static unsigned int arrived, released;

static void release(struct uk_thread *t)
{
	(void)t;
	__atomic_fetch_add(&released, 1, __ATOMIC_RELEASE);
}

static void __noreturn end_peer(void *arg)
{
	unsigned int id = (uintptr_t)arg;

	__atomic_fetch_add(&arrived, 1, __ATOMIC_RELEASE);
	while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) != 2)
		ukplat_smp_poll();
	uk_sched_thread_terminate(peers[1 - id]);
	uk_sched_thread_exit();
}

int main(void)
{
	struct uk_sched *s = uk_sched_current();

	if (ukplat_smp_count() < 2)
		return 1;
	for (unsigned int round = 0; round < 32; round++) {
		arrived = released = 0;
		for (uintptr_t i = 0; i < 2; i++) {
			peers[i] = uk_thread_create_fn1(s->a, end_peer, (void *)i,
					s->a_stack, STACK_SIZE, s->a_auxstack,
					AUXSTACK_SIZE, s->a_uktls, false,
					"end-peer", NULL, release);
			if (!peers[i])
				return 1;
		}
		for (unsigned int i = 0; i < 2; i++) {
			uk_thread_pin(peers[i]);
			if (uk_sched_thread_add_cpu(s, peers[i], i))
				return 1;
		}
		while (__atomic_load_n(&released, __ATOMIC_ACQUIRE) != 2)
			uk_sched_yield();
	}
	puts("smptest: PASS");
	return 0;
}
