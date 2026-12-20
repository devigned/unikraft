/* SPDX-License-Identifier: BSD-3-Clause */
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/signalfd.h>
#include <unistd.h>

static int ready;

static void *receive(void *unused)
{
	struct signalfd_siginfo si;
	sigset_t mask;
	int fd;

	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	if (pthread_sigmask(SIG_BLOCK, &mask, NULL))
		goto fail;
	fd = signalfd(-1, &mask, SFD_CLOEXEC);
	if (fd < 0)
		goto fail;
	__atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
	if (read(fd, &si, sizeof(si)) != sizeof(si) ||
	    si.ssi_signo != SIGUSR1 || close(fd))
		return (void *)1;
	return unused;
fail:
	__atomic_store_n(&ready, -1, __ATOMIC_RELEASE);
	return (void *)1;
}

int main(void)
{
	pthread_t receiver;
	void *result;

	for (int i = 0; i < 16; i++) {
		__atomic_store_n(&ready, 0, __ATOMIC_RELAXED);
		if (pthread_create(&receiver, NULL, receive, NULL))
			return 1;
		while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
			sched_yield();
		if (ready < 0 || pthread_kill(receiver, SIGUSR1) ||
		    pthread_join(receiver, &result) || result)
			return 1;
	}
	puts("smptest: PASS");
	return 0;
}
