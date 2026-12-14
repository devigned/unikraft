/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Synchronous hostfs on APs, for hluk's ap_hostfs_* tests: the host mounts
 * index 0 at /mnt/ap (rw) and index 1 at /mnt/ro (ro) through vfs.fstab.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uk/plat/config.h>
#include <uk/plat/smp.h>
#include <uk/sched.h>

#define AP  "/mnt/ap/"
#define RT_SIZE (3 * 65536 + 123)

long uk_syscall_r_pread64(long fd, long buf, long count, long pos);
long uk_syscall_r_pwrite64(long fd, long buf, long count, long pos);

static unsigned char out[RT_SIZE], in[RT_SIZE];

struct ap_result {
	unsigned int cpu;
	int enoent, erofs;
};

/* Whether the caller is still on the CPU it first reported. */
static int on_cpu(unsigned int *cpu)
{
	unsigned int now = ukplat_smp_idx();

	if (*cpu == ~0U)
		*cpu = now;
	return *cpu == now;
}

static int read_is(const char *path, const char *want)
{
	char buf[16];
	ssize_t n;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf));
	return !close(fd) && n == (ssize_t)strlen(want) && !memcmp(buf, want, n);
}

/* A multi-chunk regular file round trip; its name avoids "ap-". */
static int round_trip(void)
{
	struct stat st;
	int fd = open(AP "rt.bin", O_CREAT | O_TRUNC | O_WRONLY, 0600);

	if (fd < 0 || write(fd, out, RT_SIZE) != RT_SIZE || close(fd))
		return 0;
	memset(in, 0, sizeof(in));
	fd = open(AP "rt.bin", O_RDONLY);
	return fd >= 0 && read(fd, in, RT_SIZE) == RT_SIZE &&
	       read(fd, in, 1) == 0 && !close(fd) && !memcmp(in, out, RT_SIZE) &&
	       !stat(AP "rt.bin", &st) && st.st_size == RT_SIZE &&
	       !unlink(AP "rt.bin");
}

/* NULL on the first failing step, or if the thread changed CPU. */
static void *ap_ops(void *arg)
{
	struct ap_result *r = arg;
	int fd;

	if (!on_cpu(&r->cpu) || r->cpu == 0)
		return r; /* a BSP placement: the caller tries again */
	if (!read_is(AP "bsp.bin", "bsp-data") || !on_cpu(&r->cpu))
		return NULL;
	fd = open(AP "ap-out.txt", O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd < 0 || write(fd, "from-ap", 7) != 7 || close(fd) ||
	    !round_trip() || !on_cpu(&r->cpu))
		return NULL;
	if (open(AP "missing", O_RDONLY) < 0)
		r->enoent = errno;
	if (open("/mnt/ro/ap-out.txt", O_CREAT | O_WRONLY, 0644) < 0)
		r->erofs = errno;
	return on_cpu(&r->cpu) ? r : NULL;
}

/* Raw uk threads keep libc's per-thread state out of termination. */
struct pinned {
	struct uk_thread *t;
	int fd;
	unsigned int cpu, done, failed, released;
	long n;
	char buf[8];
};

static void release(struct uk_thread *t)
{
	__atomic_store_n(&((struct pinned *)t->priv)->released, 1,
			 __ATOMIC_RELEASE);
}

/* Counts writes on CPU 1 until the first failure, then only yields. */
static __noreturn void writer(void *arg)
{
	struct pinned *p = arg;

	for (;;) {
		if (!__atomic_load_n(&p->failed, __ATOMIC_RELAXED)) {
			p->n = uk_syscall_r_pwrite64(p->fd, (long)out, 4096, 0);
			p->cpu = ukplat_smp_idx();
			if (p->n == 4096 && p->cpu == 1)
				__atomic_fetch_add(&p->done, 1, __ATOMIC_RELEASE);
			else
				__atomic_store_n(&p->failed, 1, __ATOMIC_RELEASE);
		}
		uk_sched_yield();
	}
}

static __noreturn void reader(void *arg)
{
	struct pinned *p = arg;

	p->cpu = ukplat_smp_idx();
	p->n = uk_syscall_r_pread64(p->fd, (long)p->buf, sizeof(p->buf), 0);
	if (ukplat_smp_idx() != p->cpu)
		p->n = -1;
	uk_sched_thread_exit();
}

/* Whether the thread runs; if not, it is already released. */
static int start(struct pinned *p, uk_thread_fn1_t fn, unsigned int cpu)
{
	struct uk_sched *s = uk_sched_current();

	p->done = p->failed = p->released = p->cpu = 0;
	p->n = -1;
	p->t = uk_thread_create_fn1(s->a, fn, p, s->a_stack, STACK_SIZE,
				    s->a_auxstack, AUXSTACK_SIZE, s->a_uktls,
				    false, "hostfs-ap", p, release);
	if (!p->t) {
		p->released = 1;
		return 0;
	}
	uk_thread_pin(p->t);
	if (uk_sched_thread_add_cpu(s, p->t, cpu)) {
		uk_thread_release(p->t);
		return 0;
	}
	return 1;
}

static void wait_released(struct pinned *p)
{
	while (!__atomic_load_n(&p->released, __ATOMIC_ACQUIRE))
		sched_yield();
}

/* An AP stopped between host calls, with its file still open. */
static int terminate_writers(void)
{
	struct pinned p;

	for (unsigned int round = 0; round < 16; round++) {
		p.fd = open(AP "victim.bin", O_CREAT | O_WRONLY, 0600);
		if (p.fd < 0)
			return 0;
		if (start(&p, writer, 1)) {
			while (__atomic_load_n(&p.done, __ATOMIC_ACQUIRE) < 4 &&
			       !__atomic_load_n(&p.failed, __ATOMIC_ACQUIRE))
				sched_yield();
			uk_sched_thread_terminate(p.t);
			wait_released(&p);
		} else {
			p.failed = 1;
		}
		if (close(p.fd) || unlink(AP "victim.bin") || p.failed) {
			printf("aphostfs: writer round %u failed: n=%ld cpu=%u\n",
			       round, p.n, p.cpu);
			return 0;
		}
	}
	return 1;
}

/* First reads of ap-a.bin and ap-b.bin from two APs at once. */
static int overlap(void)
{
	static const char *const name[2] = { "ap-a.bin", "ap-b.bin" };
	static const char *const want[2] = { "AAAA", "BBBB" };
	struct pinned p[2] = { { .n = -1 }, { .n = -1 } };
	char path[32];
	int ok = 1;

	for (unsigned int i = 0; i < 2; i++) {
		snprintf(path, sizeof(path), AP "%s", name[i]);
		p[i].fd = open(path, O_RDONLY);
		if (p[i].fd < 0)
			ok = 0;
	}
	/* Every started reader is waited for before p goes out of scope. */
	for (unsigned int i = 0; i < 2; i++)
		if (!ok || !start(&p[i], reader, i + 1)) {
			p[i].released = 1;
			ok = 0;
		}
	for (unsigned int i = 0; i < 2; i++) {
		wait_released(&p[i]);
		if (p[i].fd >= 0 && close(p[i].fd))
			ok = 0;
		if (p[i].n != 4 || memcmp(p[i].buf, want[i], 4) ||
		    p[i].cpu == 0)
			ok = 0;
	}
	if (!ok || p[0].cpu == p[1].cpu)
		return 0;
	for (unsigned int i = 0; i < 2; i++)
		printf("overlap file=%s cpu=%u\n", name[i], p[i].cpu);
	return 1;
}

int main(void)
{
	unsigned int bsp = ~0U;
	struct ap_result r;

	for (unsigned int i = 0; i < RT_SIZE; i++)
		out[i] = (unsigned char)(i * 31 + 7);
	if (!on_cpu(&bsp) || bsp != 0 || !read_is(AP "bsp.bin", "bsp-data") ||
	    !round_trip() || !on_cpu(&bsp))
		return 1;
	printf("bsp cpu=%u read ok\n", bsp);
	if (ukplat_smp_count() < 2) {
		puts("aphostfs: no AP started");
		return 2;
	}

	/* Consecutive clones exercise both BSP and AP placement. */
	r.cpu = 0;
	for (unsigned int i = 0; i < 8 && r.cpu == 0; i++) {
		pthread_t thread;
		void *result;

		r = (struct ap_result){ .cpu = ~0U };
		if (pthread_create(&thread, NULL, ap_ops, &r) ||
		    pthread_join(thread, &result) || result != &r)
			return 3;
	}
	if (r.cpu == 0)
		return 4;
	printf("ap read cpu=%u ok\n", r.cpu);
	printf("ap write cpu=%u ok\n", r.cpu);
	printf("ap enoent errno=%d\n", r.enoent);
	printf("ap erofs errno=%d\n", r.erofs);
	if (r.enoent != ENOENT || r.erofs != EROFS)
		return 5;

	if (!terminate_writers())
		return 6;
	puts("aphostfs: terminated 16 writers on cpu 1");
	if (ukplat_smp_count() >= 3 && !overlap())
		return 7;
	if (!read_is(AP "bsp.bin", "bsp-data"))
		return 8;
	puts("PASS");
	return 0;
}
