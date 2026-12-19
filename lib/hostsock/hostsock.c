/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors. */

/*
 * hostsock — Unikraft socket driver backed by Hyperlight host functions.
 *
 * Ordinary operations park on batched host futures via hl_hcall_*.
 * The host manages the real sockets; the guest holds the host-side id
 * plus what it takes to re-create the socket after a snapshot restore
 * (struct hostsock, hostsock_resume).
 *
 * Registers for AF_INET (2) and AF_INET6 (10).
 */

#include <uk/essentials.h>
#include <uk/alloc.h>
#include <uk/assert.h>
#include <uk/errptr.h>
#include <uk/print.h>
#include <uk/list.h>
#include <uk/sched.h>
#include <uk/thread.h>
#include <uk/mutex.h>
#if CONFIG_LIBUKPAGING
#include <uk/paging.h>
#include <uk/falloc.h>
#endif
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include <signal.h>
#include <uk/process.h>
#include <uk/syscall.h>
#endif

#include <uk/socket_driver.h>
#include <uk/hostsock.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include <hyperlight/hcall.h>
#include <hyperlight/transport.h>

/*
 * Transfer buffers, sized from the host's G2H pool (hl_hcall_max_payload)
 * when the first socket is created: the host decides how much one call
 * carries, the guest never guesses.  Heap, not stack -- a payload does not
 * fit a thread stack -- and shared between non-yielding sections. Submissions
 * copy their input before parking. Socket waiters own completion storage and
 * copy it here only when the caller resumes, before any further scheduling.
 */
static struct hostsock_scratch {
	__u8 *recv, *send;
	__sz cap;
} scratch[UK_SCHED_NCPU];

#define hs_scratch (&scratch[uk_sched_cpu_idx()])

/* A net_recvfrom result is an i32 count, an optional address (7-byte
 * prefix plus up to 16 address bytes, see unpack_addr), then the data.
 */
#define HOSTSOCK_RECV_HDR (4 + 7 + 16)

static int hostsock_bufs_init(void)
{
	__u64 max = hl_hcall_max_payload();
	__u8 *blk;

	if (hs_scratch->recv)
		return 0;
	if (unlikely(max <= HOSTSOCK_RECV_HDR))
		return -EIO;
	blk = uk_malloc(uk_alloc_get_default(), 2 * max);
	if (unlikely(!blk))
		return -ENOMEM;
	hs_scratch->send = blk + max;
	hs_scratch->cap = max;
	hs_scratch->recv = blk;
	return 0;
}

/* ── Per-socket scratch stream ring (HostSockRing) ───────────────── */

#define HOSTSOCK_RING_PAGES	17UL
#define HOSTSOCK_RING_BYTES	(HOSTSOCK_RING_PAGES * 4096UL)
#define HOSTSOCK_RING_MAGIC	0x48535247U /* "HSRG" */
#define HOSTSOCK_RING_VERSION	1U
#define HOSTSOCK_RING_CAP	32768U
#define HOSTSOCK_RING_MASK	(HOSTSOCK_RING_CAP - 1U)
#define HOSTSOCK_RING_RESERVE	64UL

struct hostsock_ring_hdr {
	/* 0x000: Read-only metadata */
	__u32 magic;
	__u32 version;
	__u32 rx_cap;
	__u32 tx_cap;
	__u8  pad0[48];

	/* 0x040: Guest RX consumer / wake line */
	__u32 rx_head;
	__u32 guest_rx_need_wake;
	__u32 guest_tx_need_wake;
	__u8  pad1[52];

	/* 0x080: Host RX producer / status line */
	__u32 rx_tail;
	__u32 rx_eof;
	__s32 rx_err;
	__u32 rx_notify_seq;
	__u32 host_rx_parked;
	__u8  pad2[44];

	/* 0x0c0: Guest TX producer line */
	__u32 tx_tail;
	__u32 tx_shutdown;
	__u8  pad3[56];

	/* 0x100: Host TX consumer / active line */
	__u32 tx_head;
	__u32 host_tx_active;
	__s32 tx_err;
	__u8  pad4[4096 - 0x10c];
};

struct hostsock_ring {
	struct hostsock_ring_hdr hdr;
	__u8 rx_buf[HOSTSOCK_RING_CAP];
	__u8 tx_buf[HOSTSOCK_RING_CAP];
};

UK_CTASSERT(offsetof(struct hostsock_ring_hdr, magic) == 0x000);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, version) == 0x004);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, rx_cap) == 0x008);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, tx_cap) == 0x00c);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, rx_head) == 0x040);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, guest_rx_need_wake) == 0x044);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, guest_tx_need_wake) == 0x048);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, rx_tail) == 0x080);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, rx_eof) == 0x084);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, rx_err) == 0x088);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, rx_notify_seq) == 0x08c);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, host_rx_parked) == 0x090);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, tx_tail) == 0x0c0);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, tx_shutdown) == 0x0c4);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, tx_head) == 0x100);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, host_tx_active) == 0x104);
UK_CTASSERT(offsetof(struct hostsock_ring_hdr, tx_err) == 0x108);
UK_CTASSERT(sizeof(struct hostsock_ring_hdr) == 0x1000);
UK_CTASSERT(offsetof(struct hostsock_ring, rx_buf) == 0x1000);
UK_CTASSERT(offsetof(struct hostsock_ring, tx_buf) == 0x9000);
UK_CTASSERT(sizeof(struct hostsock_ring) == HOSTSOCK_RING_BYTES);

/* ── Per-socket state ─────────────────────────────────────────────── */

/*
 * What the guest knows about one of its host sockets.  The host holds the
 * real socket; this is what it takes to put an equivalent one back after
 * the guest is restored from a snapshot in a host that no longer has it
 * (see hostsock_resume()).
 */
enum hostsock_state {
	HS_FRESH,	/* created, not bound */
	HS_BOUND,	/* bind() done */
	HS_LISTENING,	/* listen() done */
	HS_CONNECTED,	/* connect() done, or returned by accept() */
	HS_DEAD,	/* a connection whose host end is gone: EOF / EPIPE */
};

struct hostsock {
	int host_fd;			/* host-side id; -1 once HS_DEAD */
	int family, type, protocol;	/* socket() arguments */
	enum hostsock_state state;
	struct sockaddr_storage local;	/* bind() address */
	socklen_t local_len;
	struct sockaddr_storage peer;	/* connect() / accept() peer */
	socklen_t peer_len;
	int backlog;			/* listen() argument */
	int reuseaddr, reuseport;	/* SOL_SOCKET options to replay */
	posix_sock *psock;		/* its file, once poll_setup() saw it */
	struct uk_mutex rx_lock;	/* serialises ring RX consumers */
	struct uk_mutex tx_lock;	/* serialises ring TX producers */
	struct uk_mutex ev_lock;	/* serialises revents + pollq updates */
	__u64 ev_gen;			/* direct-op counter, under ev_lock */
	int revents;
	struct hostsock_ring *ring;	/* lazy 68 KiB scratch stream ring */
	__u64 ring_gpa;
	__s32 so_error;			/* deferred async connect error */
	__u8 connecting;		/* non-blocking connect in flight */
	__u8 ring_tried;		/* bind already attempted */
	__u8 shut_rd;			/* local SHUT_RD applied */
	struct uk_list_head list;	/* on hostsock_all */
	struct uk_list_head ring_list;	/* on hostsock_rings */
};

/* Every live socket, in creation order, for hostsock_resume(). */
static UK_LIST_HEAD(hostsock_all);
static UK_LIST_HEAD(hostsock_rings);
static uk_smp_lock_t hs_list_lock = UK_SMP_LOCK_INITIALIZER();
static __sz hs_list_len;
static __sz hs_bound_ring_count;
static int hs_ring_unsupported;

/* The final file release removes its socket under the same lock.
 * try_acquire skips a file whose finalizer is waiting for us.
 */
static int hs_snapshot(posix_sock ***out, __sz *count)
{
	posix_sock **files = NULL;
	__sz cap = 0;

	for (;;) {
		struct hostsock *hs;
		unsigned long flags = uk_smp_lock(&hs_list_lock);
		__sz n = hs_list_len;

		if (n <= cap) {
			n = 0;
			uk_list_for_each_entry(hs, &hostsock_all, list)
				if (hs->psock && uk_file_try_acquire(hs->psock))
					files[n++] = hs->psock;
			uk_smp_unlock(&hs_list_lock, flags);
			*out = files;
			*count = n;
			return 0;
		}
		uk_smp_unlock(&hs_list_lock, flags);
		uk_free(uk_alloc_get_default(), files);
		files = uk_calloc(uk_alloc_get_default(), n, sizeof(*files));
		if (!files)
			return -ENOMEM;
		cap = n;
	}
}

static void hs_snapshot_put(posix_sock **files, __sz n)
{
	while (n)
		uk_file_release(files[--n]);
	uk_free(uk_alloc_get_default(), files);
}

static struct uk_thread *hostsock_waiter;
static struct uk_thread *hostsock_ring_worker;
static int hs_ring_work_pending;
static struct uk_mutex hs_init_lock = UK_MUTEX_INITIALIZER(hs_init_lock);
static __noreturn void hostsock_wait_loop(void *arg);
static __noreturn void hostsock_ring_loop(void *arg);
#if CONFIG_LIBDEVFS
static uk_smp_lock_t hs_worker_lock = UK_SMP_LOCK_INITIALIZER();
static int hostsock_waiting;
static __u64 hostsock_generation;
#endif

static struct uk_thread *hs_spawn_bsp_worker(uk_thread_fn1_t fn,
					     const char *name)
{
	struct uk_sched *s = uk_sched_current();
	struct uk_thread *t;

	if (!s)
		return NULL;
	t = uk_thread_create_fn1(s->a, fn, NULL, s->a_stack, 0,
				 s->a_auxstack, 0, NULL, false, name,
				 NULL, NULL);
	if (!t)
		return NULL;
	uk_thread_pin(t);
	if (uk_sched_thread_add_cpu(s, t, 0)) {
		uk_thread_release(t);
		return NULL;
	}
	return t;
}

static void hostsock_wake_waiter(void)
{
#if CONFIG_LIBDEVFS
	unsigned long flags = uk_smp_lock(&hs_worker_lock);

	__atomic_add_fetch(&hostsock_generation, 1, __ATOMIC_RELEASE);
	if (hostsock_waiter && uk_thread_current() != hostsock_waiter) {
		if (hostsock_waiting == 2)
			hl_hcall_interrupt_thread(hostsock_waiter);
		if (!hostsock_waiting)
			uk_thread_wake(hostsock_waiter);
	}
	uk_smp_unlock(&hs_worker_lock, flags);
#endif
}

#if CONFIG_LIBDEVFS
/* Wake the readiness worker only when it is neither scanning nor armed
 * in net_wait_async, avoiding cancellations on steady-state transfers.
 */
static void hostsock_wake_if_unarmed(void)
{
	unsigned long flags = uk_smp_lock(&hs_worker_lock);

	if (hostsock_waiter && !hostsock_waiting &&
	    uk_thread_current() != hostsock_waiter) {
		__atomic_add_fetch(&hostsock_generation, 1, __ATOMIC_RELEASE);
		uk_thread_wake(hostsock_waiter);
	}
	uk_smp_unlock(&hs_worker_lock, flags);
}
#endif

static inline struct hostsock *hs_of(posix_sock *sock)
{
	return (struct hostsock *)posix_sock_get_data(sock);
}

static inline int sock_fd(posix_sock *sock)
{
	return hs_of(sock)->host_fd;
}

static inline int sock_dead(posix_sock *sock)
{
	return hs_of(sock)->state == HS_DEAD;
}

static struct hostsock *hs_new(int host_fd, int family, int type,
			       int protocol)
{
	struct hostsock *hs;

	hs = uk_calloc(uk_alloc_get_default(), 1, sizeof(*hs));
	if (unlikely(!hs))
		return NULL;
	uk_mutex_lock(&hs_init_lock);
	if (!__atomic_load_n(&hostsock_waiter, __ATOMIC_ACQUIRE)) {
		/* No TLS: this kernel worker must not inherit a process fd table. */
		struct uk_thread *thread =
			hs_spawn_bsp_worker(hostsock_wait_loop,
					    "hostsock_wait");

		if (!thread || PTRISERR(thread)) {
			uk_mutex_unlock(&hs_init_lock);
			uk_pr_err("hostsock: cannot create readiness waiter\n");
			uk_free(uk_alloc_get_default(), hs);
			return NULL;
		}
		__atomic_store_n(&hostsock_waiter, thread, __ATOMIC_RELEASE);
	}
	uk_mutex_unlock(&hs_init_lock);
	uk_mutex_init(&hs->rx_lock);
	uk_mutex_init(&hs->tx_lock);
	uk_mutex_init(&hs->ev_lock);
	UK_INIT_LIST_HEAD(&hs->list);
	UK_INIT_LIST_HEAD(&hs->ring_list);
	hs->host_fd = host_fd;
	hs->family = family;
	hs->type = type;
	hs->protocol = protocol;
	hs->state = HS_FRESH;
	return hs;
}

static void hs_unlink(struct hostsock *hs)
{
	unsigned long flags = uk_smp_lock(&hs_list_lock);

	if (!uk_list_empty(&hs->ring_list)) {
		uk_list_del_init(&hs->ring_list);
		UK_ASSERT(hs_bound_ring_count > 0);
		__atomic_sub_fetch(&hs_bound_ring_count, 1, __ATOMIC_RELEASE);
	}
	if (!uk_list_empty(&hs->list)) {
		uk_list_del_init(&hs->list);
		hs_list_len--;
	}
	uk_smp_unlock(&hs_list_lock, flags);
	hostsock_wake_waiter();
}

static void hs_remember(struct sockaddr_storage *dst, socklen_t *dst_len,
			const struct sockaddr *addr, socklen_t addrlen)
{
	if (!addr || addrlen == 0) {
		*dst_len = 0;
		return;
	}
	if (addrlen > sizeof(*dst))
		addrlen = sizeof(*dst);
	memcpy(dst, addr, addrlen);
	*dst_len = addrlen;
}

static int hs_recall(const struct sockaddr_storage *src, socklen_t src_len,
		     struct sockaddr *addr, socklen_t *addrlen)
{
	if (!src_len)
		return -ENOTCONN;
	if (addr && addrlen) {
		socklen_t n = *addrlen < src_len ? *addrlen : src_len;

		memcpy(addr, src, n);
		*addrlen = src_len;
	}
	return 0;
}

/* ── Helpers ──────────────────────────────────────────────────────── */

/* Format an IPv4 address as "d.d.d.d". */
static void fmt_ipv4(char *buf, size_t sz, const struct in_addr *addr)
{
	const unsigned char *b = (const unsigned char *)addr;

	snprintf(buf, sz, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

/* Format an IPv6 address in abbreviated hex notation. */
static void fmt_ipv6(char *buf, size_t sz, const struct in6_addr *addr)
{
	const unsigned char *b = (const unsigned char *)addr;

	snprintf(buf, sz,
		 "%x:%x:%x:%x:%x:%x:%x:%x",
		 (b[0] << 8) | b[1], (b[2] << 8) | b[3],
		 (b[4] << 8) | b[5], (b[6] << 8) | b[7],
		 (b[8] << 8) | b[9], (b[10] << 8) | b[11],
		 (b[12] << 8) | b[13], (b[14] << 8) | b[15]);
}

/*
 * Format a sockaddr into (family, addr_string, port) for the host.
 * Returns 0 on success, -errno on failure.
 */
static int format_addr(const struct sockaddr *addr, socklen_t addrlen,
		       int *family, char *addrbuf, size_t addrbuf_sz,
		       int *port)
{
	if (addr->sa_family == AF_INET) {
		const struct sockaddr_in *sin =
			(const struct sockaddr_in *)addr;

		if (addrlen < sizeof(*sin))
			return -EINVAL;

		*family = AF_INET;
		*port = ntohs(sin->sin_port);
		fmt_ipv4(addrbuf, addrbuf_sz, &sin->sin_addr);
		return 0;
	} else if (addr->sa_family == AF_INET6) {
		const struct sockaddr_in6 *sin6 =
			(const struct sockaddr_in6 *)addr;

		if (addrlen < sizeof(*sin6))
			return -EINVAL;

		*family = AF_INET6;
		*port = ntohs(sin6->sin6_port);
		fmt_ipv6(addrbuf, addrbuf_sz, &sin6->sin6_addr);
		return 0;
	}

	return -EAFNOSUPPORT;
}

/*
 * Decode a packed address from a host result buffer into a sockaddr.
 *
 * Packed format at buf[off..]:
 *   i32 family, u16 port, u8 addr_len, [addr_len] addr bytes
 *
 * Returns number of bytes consumed, or 0 on error.
 */
static size_t unpack_addr(const __u8 *buf, size_t len, size_t off,
			  struct sockaddr *addr, socklen_t *addrlen)
{
	if (off + 7 > len)
		return 0;

	int32_t family = buf[off] | (buf[off+1] << 8) |
			 (buf[off+2] << 16) | (buf[off+3] << 24);
	uint16_t port = buf[off+4] | (buf[off+5] << 8);
	uint8_t alen = buf[off+6];

	if (off + 7 + alen > len)
		return 0;

	if (family == AF_INET && alen == 4) {
		struct sockaddr_in *sin = (struct sockaddr_in *)addr;

		if (addrlen && *addrlen < sizeof(*sin))
			return 0;

		memset(sin, 0, sizeof(*sin));
		sin->sin_family = AF_INET;
		sin->sin_port = htons(port);
		memcpy(&sin->sin_addr, buf + off + 7, 4);
		if (addrlen)
			*addrlen = sizeof(*sin);
		return 7 + alen;
	} else if (family == AF_INET6 && alen == 16) {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)addr;

		if (addrlen && *addrlen < sizeof(*sin6))
			return 0;

		memset(sin6, 0, sizeof(*sin6));
		sin6->sin6_family = AF_INET6;
		sin6->sin6_port = htons(port);
		memcpy(&sin6->sin6_addr, buf + off + 7, 16);
		if (addrlen)
			*addrlen = sizeof(*sin6);
		return 7 + alen;
	}

	return 0;
}

static inline __s32 rd_i32(const __u8 *b, size_t off)
{
	return (__s32)(b[off] | (b[off+1] << 8) |
		      (b[off+2] << 16) | (b[off+3] << 24));
}

/*
 * Check if a host socket has pending events using net_poll(timeout=0).
 *
 * This is critical for intra-guest networking: a blocking host call
 * (accept, recv) freezes the single vCPU, preventing other guest
 * threads from running.  By polling with timeout=0 first and returning
 * -EAGAIN when not ready, we let Unikraft's scheduler yield to other
 * threads that can make progress (e.g. a client connecting).
 */
#if !CONFIG_LIBDEVFS
static int hostsock_check_ready(int host_fd, int events)
{
	/* Pack one pollfd: i32 fd + i16 events + i16 pad = 8 bytes */
	__u8 req[8];
	__u8 resp[6]; /* i32 retval + i16 revents */
	__sz resp_len;

	req[0] = host_fd & 0xFF;
	req[1] = (host_fd >> 8) & 0xFF;
	req[2] = (host_fd >> 16) & 0xFF;
	req[3] = (host_fd >> 24) & 0xFF;
	req[4] = events & 0xFF;
	req[5] = (events >> 8) & 0xFF;
	req[6] = 0;
	req[7] = 0;
	struct hl_param p[2];

	p[0].type = HL_PV_HLVECBYTES;
	p[0].vec.ptr = req;
	p[0].vec.len = sizeof(req);
	p[1].type = HL_PV_HLINT;
	p[1].i32_val = 0; /* timeout_ms = 0 (non-blocking) */

	if (hl_hcall_vecbytes("net_poll", p, 2,
			      resp, sizeof(resp), &resp_len) < 0)
		return 0;

	if (resp_len < 6)
		return 0;

	/* retval at [0..4], revents at [4..6] */
	__s32 retval = rd_i32(resp, 0);

	if (retval <= 0)
		return 0;

	return (int)(__s16)(resp[4] | (resp[5] << 8));
}
#endif

static unsigned hostsock_publish_events(posix_sock *sock, int revents,
				       int mask);
static void hs_try_bind_ring(posix_sock *sock);
static void hs_ring_sync_events(posix_sock *sock);

static inline void hs_maybe_sigpipe(int flags)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	if (!(flags & MSG_NOSIGNAL)) {
		pid_t tid = uk_sys_gettid();

		if (tid > 0)
			(void)uk_syscall_r_tkill(tid, SIGPIPE);
	}
#else
	(void)flags;
#endif
}

/* Returns 0 on success, < 0 on host rejection (*ambiguous = 0), or -EIO with
 * *ambiguous = 1 if a reply decode failure left host bind state uncertain.
 */
static int hc_stream_ring_bind(int host_fd, __u64 ring_gpa, __u32 ring_len,
			       int *ambiguous)
{
	struct hl_param p[3];
	__s32 ret = -ENOSYS;
	int rc;

	*ambiguous = 0;
	p[0].type = HL_PV_HLINT;   p[0].i32_val = host_fd;
	p[1].type = HL_PV_HLULONG; p[1].u64_val = ring_gpa;
	p[2].type = HL_PV_HLUINT;  p[2].u32_val = ring_len;
	rc = hl_hcall_int("net_stream_ring_bind", p, 3, &ret);
	if (rc == HL_HCALL_REFUSED) {
		__atomic_store_n(&hs_ring_unsupported, 1, __ATOMIC_RELAXED);
		return -ENOSYS;
	}
	if (rc < 0) {
		if (rc == HL_HCALL_BAD_RESULT)
			*ambiguous = 1;
		return -EIO;
	}
	if (ret == -ENOSYS || ret == -EOPNOTSUPP)
		__atomic_store_n(&hs_ring_unsupported, 1, __ATOMIC_RELAXED);
	return ret;
}

static int hc_stream_ring_unbind(int host_fd)
{
	struct hl_param p[1];
	__s32 ret = 0;
	int rc;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	rc = hl_hcall_int("net_stream_ring_unbind", p, 1, &ret);
	if (rc < 0)
		return (rc == HL_HCALL_REFUSED) ? -ENOSYS : -EIO;
	return ret;
}

static int hc_stream_kick(int host_fd)
{
	struct hl_param p[1];
	__s32 ret = 0;
	int rc;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	rc = hl_hcall_int("net_stream_kick", p, 1, &ret);
	if (!rc && !hl_transport_barred() && !hl_smp_is_active())
		hl_hcall_yield_at_exit();
	if (rc < 0)
		return -EIO;
	return ret;
}

static int hs_ring_compute_want(const struct hostsock *hs,
				const struct hostsock_ring *ring)
{
	__u32 rx_tail = __atomic_load_n(&ring->hdr.rx_tail, __ATOMIC_ACQUIRE);
	__u32 rx_head = __atomic_load_n(&ring->hdr.rx_head, __ATOMIC_ACQUIRE);
	__u32 rx_eof  = __atomic_load_n(&ring->hdr.rx_eof, __ATOMIC_ACQUIRE);
	__s32 rx_err  = __atomic_load_n(&ring->hdr.rx_err, __ATOMIC_ACQUIRE);
	__u32 tx_head = __atomic_load_n(&ring->hdr.tx_head, __ATOMIC_ACQUIRE);
	__u32 tx_tail = __atomic_load_n(&ring->hdr.tx_tail, __ATOMIC_ACQUIRE);
	__s32 tx_err  = __atomic_load_n(&ring->hdr.tx_err, __ATOMIC_ACQUIRE);
	__u32 tx_shut = __atomic_load_n(&ring->hdr.tx_shutdown,
					__ATOMIC_ACQUIRE);
	int rev = 0;

	if (rx_tail != rx_head || rx_eof != 0 || rx_err != 0 || hs->shut_rd)
		rev |= POLLIN;
	if ((tx_tail - tx_head) < HOSTSOCK_RING_CAP || tx_err != 0 ||
	    tx_shut != 0)
		rev |= POLLOUT;
	if (rx_err != 0 || tx_err != 0)
		rev |= POLLERR | POLLIN | POLLOUT;
	if (rx_eof != 0 && rx_tail == rx_head && (tx_shut != 0 || tx_err != 0))
		rev |= POLLHUP;
	return rev;
}

static void hs_ring_sync_events(posix_sock *sock)
{
	struct hostsock *hs = hs_of(sock);
	struct hostsock_ring *ring;
	unsigned int f_set = 0, f_clr = 0, cur_ev;
	int rx_ready, tx_ready, has_err, has_hup, rev = 0;
	__u32 rx_tail, rx_head, rx_eof, tx_head, tx_tail, tx_shut;
	__s32 rx_err, tx_err;

	uk_mutex_lock(&hs->ev_lock);
	ring = __atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);
	if (unlikely(!ring || hs->state == HS_DEAD)) {
		uk_mutex_unlock(&hs->ev_lock);
		return;
	}

	rx_tail = __atomic_load_n(&ring->hdr.rx_tail, __ATOMIC_ACQUIRE);
	rx_head = __atomic_load_n(&ring->hdr.rx_head, __ATOMIC_ACQUIRE);
	rx_eof  = __atomic_load_n(&ring->hdr.rx_eof, __ATOMIC_ACQUIRE);
	rx_err  = __atomic_load_n(&ring->hdr.rx_err, __ATOMIC_ACQUIRE);
	rx_ready = (rx_tail != rx_head) || (rx_eof != 0) ||
		   (rx_err != 0) || hs->shut_rd;
	if (!rx_ready) {
		/* Dekker invariant: (POLLIN clear) ==> (guest_rx_need_wake == 1) */
		__atomic_store_n(&ring->hdr.guest_rx_need_wake, 1U,
				 __ATOMIC_SEQ_CST);
		rx_tail = __atomic_load_n(&ring->hdr.rx_tail, __ATOMIC_SEQ_CST);
		rx_eof  = __atomic_load_n(&ring->hdr.rx_eof, __ATOMIC_SEQ_CST);
		rx_err  = __atomic_load_n(&ring->hdr.rx_err, __ATOMIC_SEQ_CST);
		rx_head = __atomic_load_n(&ring->hdr.rx_head, __ATOMIC_ACQUIRE);
		rx_ready = (rx_tail != rx_head) || (rx_eof != 0) ||
			   (rx_err != 0) || hs->shut_rd;
	}

	tx_head = __atomic_load_n(&ring->hdr.tx_head, __ATOMIC_ACQUIRE);
	tx_tail = __atomic_load_n(&ring->hdr.tx_tail, __ATOMIC_ACQUIRE);
	tx_err  = __atomic_load_n(&ring->hdr.tx_err, __ATOMIC_ACQUIRE);
	tx_shut = __atomic_load_n(&ring->hdr.tx_shutdown, __ATOMIC_ACQUIRE);
	tx_ready = ((tx_tail - tx_head) < HOSTSOCK_RING_CAP) ||
		   (tx_err != 0) || (tx_shut != 0);
	if (!tx_ready) {
		/* Dekker invariant: (POLLOUT clear) ==> (guest_tx_need_wake == 1) */
		__atomic_store_n(&ring->hdr.guest_tx_need_wake, 1U,
				 __ATOMIC_SEQ_CST);
		tx_head = __atomic_load_n(&ring->hdr.tx_head, __ATOMIC_SEQ_CST);
		tx_err  = __atomic_load_n(&ring->hdr.tx_err, __ATOMIC_SEQ_CST);
		tx_tail = __atomic_load_n(&ring->hdr.tx_tail, __ATOMIC_ACQUIRE);
		tx_ready = ((tx_tail - tx_head) < HOSTSOCK_RING_CAP) ||
			   (tx_err != 0) || (tx_shut != 0);
	}

	has_err = (rx_err != 0) || (tx_err != 0);
	has_hup = (rx_eof != 0 && rx_tail == rx_head &&
		   (tx_shut != 0 || tx_err != 0));

	if (rx_ready || has_err) {
		rev |= POLLIN;
		f_set |= UKFD_POLLIN;
#ifdef EPOLLRDHUP
		if (rx_eof != 0)
			f_set |= EPOLLRDHUP;
#endif
	} else {
		f_clr |= UKFD_POLLIN;
	}
	if (tx_ready || has_err) {
		rev |= POLLOUT;
		f_set |= UKFD_POLLOUT;
	} else {
		f_clr |= UKFD_POLLOUT;
	}
	if (has_err) {
		rev |= POLLERR;
		f_set |= EPOLLERR;
	} else {
		f_clr |= EPOLLERR;
	}
	if (has_hup) {
		rev |= POLLHUP;
		f_set |= EPOLLHUP;
	}

	__atomic_store_n(&hs->ev_gen, hs->ev_gen + 1, __ATOMIC_RELEASE);
	__atomic_store_n(&hs->revents, rev, __ATOMIC_RELEASE);

	cur_ev = uk_file_poll_immediate(sock, f_set | f_clr);
	if (cur_ev & f_clr)
		posix_sock_event_clear(sock, cur_ev & f_clr);
	if ((cur_ev & f_set) != f_set)
		posix_sock_event_set(sock, f_set & ~cur_ev);
	uk_mutex_unlock(&hs->ev_lock);
}

static void hs_try_bind_ring(posix_sock *sock)
{
#if CONFIG_LIBUKPAGING
	struct hostsock *hs = hs_of(sock);
	struct uk_pagetable *pt;
	struct hostsock_ring *ring;
	__paddr_t gpa = UK_PAGING_PADDR_ANY;
	unsigned long flags;
	int err;

	if ((hs->type & 0xff) != SOCK_STREAM || hs->state != HS_CONNECTED ||
	    hs->connecting || hs->ring_tried ||
	    __atomic_load_n(&hs_ring_unsupported, __ATOMIC_RELAXED))
		return;

	uk_mutex_lock(&hs->rx_lock);
	uk_mutex_lock(&hs->tx_lock);
	if (hs->state != HS_CONNECTED ||
	    __atomic_load_n(&hs->connecting, __ATOMIC_ACQUIRE) || hs->ring ||
	    __atomic_load_n(&hs->ring_tried, __ATOMIC_ACQUIRE) ||
	    hs->host_fd < 0 ||
	    __atomic_load_n(&hs_ring_unsupported, __ATOMIC_RELAXED)) {
		uk_mutex_unlock(&hs->tx_lock);
		uk_mutex_unlock(&hs->rx_lock);
		return;
	}
	__atomic_store_n(&hs->ring_tried, 1, __ATOMIC_RELEASE);

	uk_mutex_lock(&hs_init_lock);
	if (!__atomic_load_n(&hostsock_ring_worker, __ATOMIC_ACQUIRE)) {
		struct uk_thread *rt =
			hs_spawn_bsp_worker(hostsock_ring_loop,
					    "hostsock_ring");

		if (rt && !PTRISERR(rt))
			__atomic_store_n(&hostsock_ring_worker, rt,
					 __ATOMIC_RELEASE);
	}
	uk_mutex_unlock(&hs_init_lock);
	if (!__atomic_load_n(&hostsock_ring_worker, __ATOMIC_ACQUIRE)) {
		uk_mutex_unlock(&hs->tx_lock);
		uk_mutex_unlock(&hs->rx_lock);
		return;
	}

	pt = uk_paging_pt_get_active();
	if (!pt || !pt->fa ||
	    uk_falloc_reserve(pt->fa, &gpa, HOSTSOCK_RING_PAGES,
			      FALLOC_FLAG_ALIGNED, HOSTSOCK_RING_RESERVE)) {
		uk_mutex_unlock(&hs->tx_lock);
		uk_mutex_unlock(&hs->rx_lock);
		return;
	}

	{
		__vaddr_t rva = uk_paging_page_kmap(pt, gpa,
						    HOSTSOCK_RING_PAGES, 0);
		int ambiguous = 0;

		if (unlikely(rva == UK_PAGING_VADDR_INV)) {
			pt->fa->ffree(pt->fa, gpa, HOSTSOCK_RING_PAGES);
			uk_mutex_unlock(&hs->tx_lock);
			uk_mutex_unlock(&hs->rx_lock);
			return;
		}
		ring = (struct hostsock_ring *)rva;
		memset(ring, 0, sizeof(*ring));
		ring->hdr.magic = HOSTSOCK_RING_MAGIC;
		ring->hdr.version = HOSTSOCK_RING_VERSION;
		ring->hdr.rx_cap = HOSTSOCK_RING_CAP;
		ring->hdr.tx_cap = HOSTSOCK_RING_CAP;
		ring->hdr.guest_rx_need_wake = 1U;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);

		err = hc_stream_ring_bind(hs->host_fd, (__u64)gpa,
					  HOSTSOCK_RING_BYTES, &ambiguous);
		if (err < 0) {
			int safe_free = !ambiguous ||
					(hc_stream_ring_unbind(hs->host_fd) ==
					 0);

			if (err == -EINPROGRESS || err == -EAGAIN)
				__atomic_store_n(&hs->ring_tried, 0,
						 __ATOMIC_RELEASE);
			uk_paging_page_kunmap(pt, rva, HOSTSOCK_RING_PAGES, 0);
			if (safe_free)
				pt->fa->ffree(pt->fa, gpa, HOSTSOCK_RING_PAGES);
			uk_mutex_unlock(&hs->tx_lock);
			uk_mutex_unlock(&hs->rx_lock);
			return;
		}
	}

	hs->ring_gpa = (__u64)gpa;
	__atomic_store_n(&hs->ring, ring, __ATOMIC_RELEASE);
	flags = uk_smp_lock(&hs_list_lock);
	if (hs->psock && uk_list_empty(&hs->ring_list)) {
		uk_list_add_tail(&hs->ring_list, &hostsock_rings);
		__atomic_add_fetch(&hs_bound_ring_count, 1, __ATOMIC_RELEASE);
	}
	uk_smp_unlock(&hs_list_lock, flags);
	uk_mutex_unlock(&hs->tx_lock);
	uk_mutex_unlock(&hs->rx_lock);

	hs_ring_sync_events(sock);
#else
	(void)sock;
#endif
}

int hostsock_rings_have_pending(void)
{
	struct hostsock *hs;
	unsigned long flags;
	int pending = 0;

	if (__atomic_load_n(&hs_bound_ring_count, __ATOMIC_ACQUIRE) == 0)
		return 0;
	flags = uk_smp_lock(&hs_list_lock);
	uk_list_for_each_entry(hs, &hostsock_rings, ring_list) {
		const struct hostsock_ring *ring =
			__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);

		if (!ring || !hs->psock || hs->state == HS_DEAD)
			continue;
		if (hs_ring_compute_want(hs, ring) !=
		    __atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE)) {
			pending = 1;
			break;
		}
	}
	uk_smp_unlock(&hs_list_lock, flags);
	return pending;
}

int hostsock_has_hot_ring(void)
{
	struct hostsock *hs;
	unsigned long flags;
	int hot = 0;

	if (__atomic_load_n(&hs_bound_ring_count, __ATOMIC_ACQUIRE) == 0)
		return 0;
	flags = uk_smp_lock(&hs_list_lock);
	uk_list_for_each_entry(hs, &hostsock_rings, ring_list) {
		const struct hostsock_ring *ring =
			__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);

		if (!ring || !hs->psock || hs->state == HS_DEAD)
			continue;
		if (__atomic_load_n(&ring->hdr.host_tx_active,
				    __ATOMIC_ACQUIRE) != 0 ||
		    hs_ring_compute_want(hs, ring) !=
		    __atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE)) {
			hot = 1;
			break;
		}
	}
	uk_smp_unlock(&hs_list_lock, flags);
	return hot;
}

int hostsock_poll_rings(int can_sleep)
{
	posix_sock *stack_files[16];
	posix_sock **files = stack_files;
	__sz cap = ARRAY_SIZE(stack_files), n = 0;
	struct uk_thread *cur;
	unsigned int before;

	if (!hostsock_rings_have_pending())
		return 0;

	if (!can_sleep) {
		struct uk_thread *rw =
			__atomic_load_n(&hostsock_ring_worker,
					__ATOMIC_ACQUIRE);

		__atomic_store_n(&hs_ring_work_pending, 1, __ATOMIC_SEQ_CST);
		if (rw)
			uk_thread_wake(rw);
		return 1;
	}

	for (;;) {
		struct hostsock *hs;
		unsigned long flags = uk_smp_lock(&hs_list_lock);
		__sz need = 0;

		uk_list_for_each_entry(hs, &hostsock_rings, ring_list) {
			const struct hostsock_ring *ring =
				__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);

			if (!ring || !hs->psock || hs->state == HS_DEAD)
				continue;
			if (hs_ring_compute_want(hs, ring) !=
			    __atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE))
				need++;
		}
		if (need <= cap) {
			int overflow = 0;

			n = 0;
			uk_list_for_each_entry(hs, &hostsock_rings, ring_list) {
				const struct hostsock_ring *ring =
					__atomic_load_n(&hs->ring,
							__ATOMIC_ACQUIRE);

				if (!ring || !hs->psock || hs->state == HS_DEAD)
					continue;
				if (hs_ring_compute_want(hs, ring) !=
				    __atomic_load_n(&hs->revents,
						    __ATOMIC_ACQUIRE)) {
					if (unlikely(n == cap)) {
						overflow = 1;
						break;
					}
					if (uk_file_try_acquire(hs->psock))
						files[n++] = hs->psock;
				}
			}
			uk_smp_unlock(&hs_list_lock, flags);
			if (unlikely(overflow)) {
				while (n > 0)
					uk_file_release(files[--n]);
				need = cap * 2;
			} else {
				break;
			}
		} else {
			uk_smp_unlock(&hs_list_lock, flags);
		}
		if (files != stack_files)
			uk_free(uk_alloc_get_default(), files);
		files = uk_calloc(uk_alloc_get_default(), need, sizeof(*files));
		if (unlikely(!files))
			return 0;
		cap = need;
	}

	cur = uk_thread_current();
	before = cur ? cur->poll_wakes : 0;
	for (__sz i = 0; i < n; i++) {
		hs_ring_sync_events(files[i]);
		uk_file_release(files[i]);
	}
	if (files != stack_files)
		uk_free(uk_alloc_get_default(), files);
	return (cur && cur->poll_wakes != before) || n > 0;
}

static __noreturn void hostsock_ring_loop(void *arg __unused)
{
	struct uk_thread *self = uk_thread_current();

	for (;;) {
		__atomic_store_n(&hs_ring_work_pending, 0, __ATOMIC_SEQ_CST);
		(void)hostsock_poll_rings(1);
		if (__atomic_load_n(&hs_ring_work_pending, __ATOMIC_SEQ_CST) ||
		    hostsock_rings_have_pending())
			continue;
		uk_thread_block(self);
		if (__atomic_load_n(&hs_ring_work_pending, __ATOMIC_SEQ_CST) ||
		    hostsock_rings_have_pending()) {
			uk_thread_wake(self);
			continue;
		}
		uk_sched_yield();
	}
}

/* An error condition on a socket makes it "ready" in every direction:
 * poll(2) semantics, and what lets a blocked recv/send return the real
 * error (or EOF) instead of waiting for data that can never arrive.  The
 * host reports POLLNVAL for a socket it no longer has -- every connection
 * that was open when a guest was snapshotted and restored elsewhere -- so
 * without this a server parked in recv() on such a connection hangs
 * forever and never gets back to accept().
 */
#define HOSTSOCK_ERR	(POLLERR | POLLHUP | POLLNVAL)
#define HOSTSOCK_READY_IN	(POLLIN | HOSTSOCK_ERR)
#define HOSTSOCK_READY_OUT	(POLLOUT | HOSTSOCK_ERR)

/*
 * Read the worker's cached readiness, or probe inline without devfs.
 *
 * Every readiness check must go through here, not just the idle-loop
 * rescan: the poll layer waits on the published bits, and they are
 * level-triggered state that only the host can refresh.  A bit left set
 * after the host said "not ready" is a livelock -- a listener whose only
 * pending connection was just accepted keeps POLLIN, so select() returns
 * at once, accept() asks the host, gets EAGAIN, and round it goes, one
 * host call per iteration, without the scheduler ever going idle.
 */
static int hostsock_ready(posix_sock *sock, int events)
{
	struct hostsock *hs = hs_of(sock);

	if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
		hs_ring_sync_events(sock);
		return __atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE) &
		       (events | HOSTSOCK_ERR);
	}
#if CONFIG_LIBDEVFS
	{
	int mask = events | HOSTSOCK_ERR;
	int ready = __atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE) & mask;
	int stale = 0;

	if (ready)
		return ready;

	uk_mutex_lock(&hs->ev_lock);
	ready = hs->revents & mask;
	if (!ready) {
		unsigned want = ((events & POLLIN) ? UKFD_POLLIN : 0)
			      | ((events & POLLOUT) ? UKFD_POLLOUT : 0);

		if (want) {
			stale = !!uk_file_poll_immediate(sock, want);
			posix_sock_event_clear(sock, want);
		}
	}
	uk_mutex_unlock(&hs->ev_lock);
	if (stale)
		hostsock_wake_waiter();
	return ready;
	}
#else
	int revents;

	/* A dead connection is ready for everything: the read returns EOF
	 * and the write EPIPE, exactly what a parked thread must see.
	 */
	if (sock_dead(sock))
		revents = POLLIN | POLLOUT | POLLHUP;
	else
		revents = hostsock_check_ready(sock_fd(sock), events);
	hostsock_publish_events(sock, revents, events);
	hostsock_wake_waiter();
	return revents;
#endif
}

static void hostsock_refresh(posix_sock *sock, int events)
{
#if CONFIG_LIBDEVFS
	if (sock_dead(sock))
		hostsock_publish_events(sock, POLLIN | POLLOUT | POLLHUP, events);
	else
		hostsock_publish_events(sock, 0, events);
	hostsock_wake_waiter();
#else
	hostsock_ready(sock, events);
#endif
}

/* After a send of @len bytes returned @ret.
 *
 * A stream that took everything it was given was writable a moment ago,
 * and nothing says it no longer is: keep the published POLLOUT, so that
 * the next send goes straight to the host instead of first waiting for the
 * readiness worker to probe again (one more VM halt and entry per send).
 * The host send is nonblocking: when the buffer does fill it reports a
 * short count or EAGAIN, and that is what drops the bit and asks the
 * worker, so a writer never spins on a stale "writable".
 */
#if CONFIG_LIBDEVFS
static unsigned hostsock_publish_locked(posix_sock *sock, int revents,
					int mask, int bump_gen);
#endif

static void hostsock_sent(posix_sock *sock, __s32 ret, size_t len)
{
#if CONFIG_LIBDEVFS
	struct hostsock *hs = hs_of(sock);

	if (ret >= 0 && (size_t)ret == len && !sock_dead(sock)) {
		int keep = 0;

		uk_mutex_lock(&hs->ev_lock);
		if (!(hs->revents & HOSTSOCK_ERR)) {
			if (!(hs->revents & POLLOUT))
				hostsock_publish_locked(sock, POLLOUT, POLLOUT,
							1);
			keep = 1;
		}
		uk_mutex_unlock(&hs->ev_lock);
		if (keep) {
			hostsock_wake_if_unarmed();
			return;
		}
	}
#else
	(void)ret; (void)len;
#endif
	hostsock_refresh(sock, POLLOUT);
}

/* ── Host calls shared by the socket ops and hostsock_resume() ───── */

/* net_socket: a new host socket, or -errno. */
static int hc_socket(int family, int type, int protocol)
{
	struct hl_param p[3];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = family;
	p[1].type = HL_PV_HLINT; p[1].i32_val = type;
	p[2].type = HL_PV_HLINT; p[2].i32_val = protocol;
	int rc = hl_hcall_net_int("net_socket", p, 3, &ret);
	if (rc < 0)
		return rc;
	return ret;
}

static int hc_close(int host_fd)
{
	struct hl_param p[1];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	int rc = hl_hcall_net_int("net_close", p, 1, &ret);

	/* Cancellation transfers release to the host's close cleanup. */
	if (rc == -EINTR)
		return 0;
	return rc < 0 ? rc : ret;
}

static int hc_setsockopt(int host_fd, int level, int optname, int value)
{
	struct hl_param p[4];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	p[1].type = HL_PV_HLINT; p[1].i32_val = level;
	p[2].type = HL_PV_HLINT; p[2].i32_val = optname;
	p[3].type = HL_PV_HLINT; p[3].i32_val = value;
	int rc = hl_hcall_net_int("net_setsockopt", p, 4, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

/* net_bind / net_connect: both take (fd, family, addr, port). */
static int hc_addr_op(const char *op, int host_fd,
		      const struct sockaddr *addr, socklen_t addrlen)
{
	int family, port;
	char addrbuf[64];
	struct hl_param p[4];
	__s32 ret;
	int err;

	err = format_addr(addr, addrlen, &family, addrbuf, sizeof(addrbuf),
			  &port);
	if (err)
		return err;
	p[0].type = HL_PV_HLINT;    p[0].i32_val = host_fd;
	p[1].type = HL_PV_HLINT;    p[1].i32_val = family;
	p[2].type = HL_PV_HLSTRING; p[2].str.ptr = addrbuf;
				     p[2].str.len = strlen(addrbuf);
	p[3].type = HL_PV_HLINT;    p[3].i32_val = port;
#if CONFIG_LIBDEVFS
	if (!hl_transport_barred() && !hl_smp_is_active() &&
	    !strcmp(op, "net_connect")) {
		int rc = hl_hcall_async_int("net_connect_async", p, 4, &ret);

		if (rc < 0)
			return rc;
		return ret < 0 ? ret : 0;
	}
#endif
	int rc = hl_hcall_net_int(op, p, 4, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

/* net_disconnect: connect(2) with AF_UNSPEC on a datagram socket. */
static int hc_disconnect(int host_fd)
{
	struct hl_param p[1];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	int rc = hl_hcall_net_int("net_disconnect", p, 1, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

static int hc_listen(int host_fd, int backlog)
{
	struct hl_param p[2];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = host_fd;
	p[1].type = HL_PV_HLINT; p[1].i32_val = backlog;
	int rc = hl_hcall_net_int("net_listen", p, 2, &ret);
	if (rc < 0)
		return rc;
	return ret < 0 ? ret : 0;
}

/* ── Socket operations ───────────────────────────────────────────── */

static void *
hostsock_create(struct posix_socket_driver *d __unused,
		int family, int type, int protocol)
{
	struct hostsock *hs;
	int host_fd, err;

	err = hostsock_bufs_init();
	if (unlikely(err))
		return ERR2PTR(err);
	host_fd = hc_socket(family, type, protocol);
	if (host_fd < 0)
		return ERR2PTR(host_fd);
	hs = hs_new(host_fd, family, type, protocol);
	if (unlikely(!hs)) {
		hc_close(host_fd);
		return ERR2PTR(-ENOMEM);
	}
	return hs;
}

static int
hostsock_bind(posix_sock *sock,
	      const struct sockaddr *addr, socklen_t addrlen)
{
	struct hostsock *hs = hs_of(sock);
	int err;

	if (hs->state == HS_DEAD)
		return -EPIPE;
	err = hc_addr_op("net_bind", hs->host_fd, addr, addrlen);
	if (err)
		return err;
	hs_remember(&hs->local, &hs->local_len, addr, addrlen);
	if (hs->state == HS_FRESH)
		hs->state = HS_BOUND;
	return 0;
}

static int
hostsock_listen(posix_sock *sock, int backlog)
{
	struct hostsock *hs = hs_of(sock);
	int err;

	if (hs->state == HS_DEAD)
		return -EPIPE;
	err = hc_listen(hs->host_fd, backlog);
	if (err)
		return err;
	hs->backlog = backlog;
	hs->state = HS_LISTENING;
	/* The state published when the socket was made is that of an
	 * unconnected socket, which the host reports hung up -- ready both
	 * ways. A listener is ready only with a connection pending: left
	 * stale, select() calls it readable and accept() blocks.
	 */
	hostsock_refresh(sock, POLLIN | POLLOUT);
	return 0;
}

static void *
hostsock_accept4(posix_sock *sock,
		 struct sockaddr *restrict addr,
		 socklen_t *restrict addrlen,
		 int flags __unused)
{
	struct hostsock *parent = hs_of(sock), *hs;
	struct sockaddr_storage peer;
	socklen_t peer_len = sizeof(peer);

	/* A listener that could not be re-created after a restore. */
	if (parent->state == HS_DEAD)
		return ERR2PTR(-EIO);

	/*
	 * Check readiness before calling the host's accept.  A blocking
	 * host call freezes the entire VM (single vCPU), so we must never
	 * let accept block on the host side.  Return EAGAIN and let
	 * Unikraft's poll/scheduler layer handle the wait.
	 */
	{
		int ready = hostsock_ready(sock, POLLIN);

		if (!(ready & HOSTSOCK_READY_IN))
			return ERR2PTR(-EAGAIN);
	}

	struct hl_param p[1];
	__u8 buf[64];
	__sz len;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = parent->host_fd;

	int rc = hl_hcall_net_vecbytes("net_accept", p, 1, buf, sizeof(buf), &len);
	if (rc < 0)
		return ERR2PTR(rc);

	if (len < 4)
		return ERR2PTR(-EIO);

	__s32 new_fd = rd_i32(buf, 0);

	/* Taking a connection can leave none pending: ask again, or the
	 * listener stays readable and the next accept() blocks for good.
	 */
	hostsock_refresh(sock, POLLIN);
	if (new_fd < 0)
		return ERR2PTR(new_fd);

	/* Keep the peer: it is all getpeername() can answer once the host
	 * end is gone after a restore.
	 */
	if (len > 4)
		unpack_addr(buf, len, 4, (struct sockaddr *)&peer, &peer_len);
	else
		peer_len = 0;
	if (addr && addrlen && peer_len) {
		socklen_t n = *addrlen < peer_len ? *addrlen : peer_len;

		memcpy(addr, &peer, n);
		*addrlen = peer_len;
	}

	hs = hs_new(new_fd, parent->family, parent->type, parent->protocol);
	if (unlikely(!hs)) {
		hc_close(new_fd);
		return ERR2PTR(-ENOMEM);
	}
	hs->state = HS_CONNECTED;
	hs_remember(&hs->peer, &hs->peer_len, (struct sockaddr *)&peer,
		    peer_len);
	return hs;
}

static int
hostsock_connect(posix_sock *sock,
		 const struct sockaddr *addr, socklen_t addrlen)
{
	struct hostsock *hs = hs_of(sock);
	int err;

	if (hs->state == HS_DEAD)
		return -EPIPE;
	/* connect(2) with AF_UNSPEC dissolves a datagram socket's association
	 * (POSIX, and Linux, where glibc's getaddrinfo() relies on it to probe
	 * every candidate through one socket: it disconnects between an IPv6
	 * and an IPv4 candidate so the next connect picks a source address of
	 * the new family).  The host forgets the peer; the socket keeps the
	 * address the guest bound, and a restore re-creates it as such.
	 */
	if (addr && addrlen >= sizeof(addr->sa_family) &&
	    addr->sa_family == AF_UNSPEC) {
		/* The low byte is the type; the upper bits are SOCK_NONBLOCK
		 * and SOCK_CLOEXEC.
		 */
		if ((hs->type & 0xff) != SOCK_DGRAM)
			return -EOPNOTSUPP;
		err = hc_disconnect(hs->host_fd);
		if (err)
			return err;
		hs->peer_len = 0;
		hs->state = hs->local_len ? HS_BOUND : HS_FRESH;
		return 0;
	}
	/* The host starts the handshake and answers -EINPROGRESS while it is
	 * under way, as a non-blocking connect(2) does; posix-socket then
	 * polls for writability and reads SO_ERROR, so the thread parks and
	 * the vCPU is not held for the peer.  The peer is recorded at once:
	 * it is what getpeername() and a restore need, and a handshake still
	 * pending at a snapshot could not complete on the new host anyway.
	 */
	err = hc_addr_op("net_connect", hs->host_fd, addr, addrlen);
	if (err && err != -EINPROGRESS)
		return err;
	hs_remember(&hs->peer, &hs->peer_len, addr, addrlen);
	hs->state = HS_CONNECTED;
	/* The readiness published at creation is an unconnected socket's:
	 * writable and hung up, as the host reports a closed TCP socket.
	 * The handshake makes it stale, and the poll layer trusts the
	 * published bits, so a poll for POLLOUT would return at once with
	 * SO_ERROR still 0 and the caller would believe it connected.
	 * Refresh from the host now: nothing is ready until it says so.
	 */
	__atomic_store_n(&hs->so_error, 0, __ATOMIC_RELEASE);
	if (err == -EINPROGRESS) {
		__atomic_store_n(&hs->connecting, 1, __ATOMIC_RELEASE);
		hostsock_refresh(sock, POLLIN | POLLOUT);
	} else {
		__atomic_store_n(&hs->connecting, 0, __ATOMIC_RELEASE);
		hostsock_publish_events(sock, POLLOUT, POLLIN | POLLOUT);
		hs_try_bind_ring(sock);
		if (!__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE))
			hostsock_wake_waiter();
	}
	return err;
}

static int
hostsock_shutdown(posix_sock *sock, int how)
{
	struct hostsock *hs = hs_of(sock);
	struct hostsock_ring *ring;
	struct hl_param p[2];
	__s32 ret;

	if (sock_dead(sock))
		return 0;

	if (how == SHUT_RD || how == SHUT_RDWR) {
		uk_mutex_lock(&hs->rx_lock);
		hs->shut_rd = 1;
		uk_mutex_unlock(&hs->rx_lock);
	}
	ring = __atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);
	if (ring && (how == SHUT_WR || how == SHUT_RDWR)) {
		uk_mutex_lock(&hs->tx_lock);
		__atomic_store_n(&ring->hdr.tx_shutdown, 1U, __ATOMIC_SEQ_CST);
		if (hs->host_fd >= 0)
			(void)hc_stream_kick(hs->host_fd);
		uk_mutex_unlock(&hs->tx_lock);
	}

	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT; p[1].i32_val = how;

	int rc = hl_hcall_net_int("net_shutdown", p, 2, &ret);
	if (rc < 0)
		return rc;
	if (ret < 0)
		return ret;

	if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
		hs_ring_sync_events(sock);
		return 0;
	}
	hostsock_refresh(sock, (how == SHUT_RD) ? POLLIN :
			       (how == SHUT_WR) ? POLLOUT :
			       (POLLIN | POLLOUT));
	return 0;
}

static int hostsock_can_send(posix_sock *sock)
{
	if (sock_dead(sock))
		return -EPIPE;

	/* A resolver must be able to send its first UDP query before the
	 * worker publishes writability. Keep stream backpressure on the
	 * existing poll/retry path.
	 */
	if ((hs_of(sock)->type & 0xff) != SOCK_DGRAM &&
	    !(hostsock_ready(sock, POLLOUT) & HOSTSOCK_READY_OUT))
		return -EAGAIN;
	return 0;
}

static ssize_t
hostsock_send_ready(posix_sock *sock, const void *buf, size_t len,
		    const struct sockaddr *dest_addr, socklen_t addrlen)
{
	if (len > hl_hcall_max_payload()) {
		if ((hs_of(sock)->type & 0xff) == SOCK_DGRAM)
			return -EMSGSIZE;
		len = hl_hcall_max_payload();
	}

	if (dest_addr) {
		/* sendto with destination */
		int family, port;
		char addrbuf[64];
		int err = format_addr(dest_addr, addrlen, &family, addrbuf,
				      sizeof(addrbuf), &port);
		if (err)
			return err;

		struct hl_param p[5];
		__s32 ret;

		p[0].type = HL_PV_HLINT;     p[0].i32_val = sock_fd(sock);
		p[1].type = HL_PV_HLVECBYTES; p[1].vec.ptr = (const __u8 *)buf;
					       p[1].vec.len = len;
		p[2].type = HL_PV_HLINT;      p[2].i32_val = family;
		p[3].type = HL_PV_HLSTRING;   p[3].str.ptr = addrbuf;
					       p[3].str.len = strlen(addrbuf);
		p[4].type = HL_PV_HLINT;      p[4].i32_val = port;

#if CONFIG_LIBDEVFS
		{
			int rc = (hl_transport_barred() ||
				  hl_smp_is_active()) ?
				hl_hcall_net_int("net_sendto", p, 5, &ret) :
				hl_hcall_async_int("net_sendto_async", p, 5, &ret);

			if (rc < 0)
				return rc;
		}
#else
		if (hl_hcall_int("net_sendto", p, 5, &ret) < 0)
			return -EIO;
#endif

		hostsock_sent(sock, ret, len);
		return ret;
	} else {
		/* send (no destination) */
		struct hl_param p[2];
		__s32 ret;

		p[0].type = HL_PV_HLINT;     p[0].i32_val = sock_fd(sock);
		p[1].type = HL_PV_HLVECBYTES; p[1].vec.ptr = (const __u8 *)buf;
					       p[1].vec.len = len;

#if CONFIG_LIBDEVFS
		{
			int rc = (hl_transport_barred() ||
				  hl_smp_is_active()) ?
				hl_hcall_net_int("net_send", p, 2, &ret) :
				hl_hcall_async_int("net_send_async", p, 2, &ret);

			if (rc < 0)
				return rc;
		}
#else
		if (hl_hcall_int("net_send", p, 2, &ret) < 0)
			return -EIO;
#endif

		hostsock_sent(sock, ret, len);
		return ret;
	}
}

static int hs_maybe_finish_connect(posix_sock *sock)
{
	struct hostsock *hs = hs_of(sock);
	__s32 pending_err;

	if (unlikely(__atomic_load_n(&hs->connecting, __ATOMIC_ACQUIRE))) {
		int rev = __atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE);

		if ((rev & POLLOUT) && !(rev & HOSTSOCK_ERR)) {
			uk_mutex_lock(&hs->tx_lock);
			if (__atomic_load_n(&hs->connecting,
					    __ATOMIC_ACQUIRE) &&
			    hs->host_fd >= 0) {
				struct hl_param p[3];
				__s32 so_err = -EINPROGRESS;

				p[0].type = HL_PV_HLINT;
				p[0].i32_val = hs->host_fd;
				p[1].type = HL_PV_HLINT;
				p[1].i32_val = SOL_SOCKET;
				p[2].type = HL_PV_HLINT;
				p[2].i32_val = SO_ERROR;
				if (hl_hcall_net_int("net_getsockopt", p, 3,
						     &so_err) == 0) {
					if (so_err == 0) {
						__atomic_store_n(
							&hs->connecting, 0,
							__ATOMIC_RELEASE);
					} else if (so_err > 0) {
						__atomic_store_n(
							&hs->so_error, so_err,
							__ATOMIC_RELEASE);
						__atomic_store_n(
							&hs->connecting, 0,
							__ATOMIC_RELEASE);
					}
				}
			}
			uk_mutex_unlock(&hs->tx_lock);
		}
	}
	pending_err = __atomic_exchange_n(&hs->so_error, 0, __ATOMIC_ACQ_REL);
	if (unlikely(pending_err > 0))
		return -pending_err;
	if (!__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&hs->ring_tried, __ATOMIC_ACQUIRE) &&
	    hs->state == HS_CONNECTED &&
	    !__atomic_load_n(&hs->connecting, __ATOMIC_ACQUIRE))
		hs_try_bind_ring(sock);
	return 0;
}

static ssize_t
hs_ring_send_iov(posix_sock *sock, const struct iovec *iov, size_t iovcnt,
		 int flags)
{
	struct hostsock *hs = hs_of(sock);
	struct hostsock_ring *ring;
	size_t total_len = 0, sent_total = 0, iov_idx = 0, iov_off = 0, i;
	__u32 head, tail, used, space, new_tail, new_used, tx_active;
	__s32 tx_err;
	int need_kick = 0;

	for (i = 0; i < iovcnt; i++) {
		if (iov[i].iov_len > 0 && unlikely(!iov[i].iov_base))
			return -EFAULT;
		if (unlikely(iov[i].iov_len > (__SZ_MAX - total_len)))
			return -EINVAL;
		total_len += iov[i].iov_len;
	}
	if (total_len == 0)
		return 0;
	if (unlikely(total_len > (size_t)__SSZ_MAX))
		total_len = (size_t)__SSZ_MAX;

	uk_mutex_lock(&hs->tx_lock);
retry_tx:
	ring = __atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);
	if (unlikely(!ring)) {
		uk_mutex_unlock(&hs->tx_lock);
		return sent_total ? (ssize_t)sent_total : -ENOSYS;
	}
	if (unlikely(hs->state == HS_DEAD ||
		     __atomic_load_n(&ring->hdr.tx_shutdown,
				     __ATOMIC_ACQUIRE))) {
		if (sent_total > 0) {
			hs_ring_sync_events(sock);
			uk_mutex_unlock(&hs->tx_lock);
			return (ssize_t)sent_total;
		}
		uk_mutex_unlock(&hs->tx_lock);
		hs_maybe_sigpipe(flags);
		return -EPIPE;
	}

	if (sent_total > 0) {
		if (unlikely(__atomic_load_n(&ring->hdr.tx_err,
					     __ATOMIC_ACQUIRE) > 0 ||
			     __atomic_load_n(&ring->hdr.rx_err,
					     __ATOMIC_ACQUIRE) > 0)) {
			hs_ring_sync_events(sock);
			uk_mutex_unlock(&hs->tx_lock);
			return (ssize_t)sent_total;
		}
	} else {
		tx_err = __atomic_exchange_n(&ring->hdr.tx_err, 0,
					     __ATOMIC_ACQ_REL);
		if (unlikely(tx_err > 0)) {
			hs_ring_sync_events(sock);
			uk_mutex_unlock(&hs->tx_lock);
			if (tx_err == EPIPE)
				hs_maybe_sigpipe(flags);
			return -tx_err;
		}
	}

	head = __atomic_load_n(&ring->hdr.tx_head, __ATOMIC_ACQUIRE);
	tail = __atomic_load_n(&ring->hdr.tx_tail, __ATOMIC_RELAXED);
	used = tail - head;
	if (unlikely(used > HOSTSOCK_RING_CAP)) {
		uk_mutex_unlock(&hs->tx_lock);
		return sent_total ? (ssize_t)sent_total : -EIO;
	}
	space = HOSTSOCK_RING_CAP - used;
	if (space == 0) {
		if (hs->host_fd >= 0) {
			(void)hc_stream_kick(hs->host_fd);
			if (unlikely(hs->state == HS_DEAD ||
				     __atomic_load_n(&ring->hdr.tx_shutdown,
						     __ATOMIC_ACQUIRE) ||
				     __atomic_load_n(&ring->hdr.tx_err,
						     __ATOMIC_ACQUIRE) > 0 ||
				     (sent_total > 0 &&
				      __atomic_load_n(&ring->hdr.rx_err,
						      __ATOMIC_ACQUIRE) > 0)))
				goto retry_tx;
			head = __atomic_load_n(&ring->hdr.tx_head,
					       __ATOMIC_ACQUIRE);
			used = tail - head;
			space = (used <= HOSTSOCK_RING_CAP) ?
				(HOSTSOCK_RING_CAP - used) : 0;
		}
		if (space == 0) {
			if (sent_total > 0) {
				hs_ring_sync_events(sock);
				uk_mutex_unlock(&hs->tx_lock);
				return (ssize_t)sent_total;
			}
			{
				__s32 rx_err = __atomic_exchange_n(
					&ring->hdr.rx_err, 0, __ATOMIC_ACQ_REL);

				if (unlikely(rx_err > 0)) {
					hs_ring_sync_events(sock);
					uk_mutex_unlock(&hs->tx_lock);
					if (rx_err == EPIPE)
						hs_maybe_sigpipe(flags);
					return -rx_err;
				}
			}
			hs_ring_sync_events(sock);
			if ((tail - __atomic_load_n(&ring->hdr.tx_head,
						    __ATOMIC_ACQUIRE)) <
			    HOSTSOCK_RING_CAP ||
			    __atomic_load_n(&ring->hdr.tx_err,
					    __ATOMIC_ACQUIRE) > 0)
				goto retry_tx;
			uk_mutex_unlock(&hs->tx_lock);
			return -EAGAIN;
		}
	}

	{
		size_t rem_copy = MIN(total_len - sent_total, (size_t)space);

		new_tail = tail;
		while (rem_copy > 0 && iov_idx < iovcnt) {
			size_t avail_iov = iov[iov_idx].iov_len - iov_off;
			const __u8 *src;
			size_t chunk;

			if (avail_iov == 0) {
				iov_idx++;
				iov_off = 0;
				continue;
			}
			src = (const __u8 *)iov[iov_idx].iov_base + iov_off;
			chunk = MIN(avail_iov, rem_copy);
			while (chunk > 0) {
				__u32 idx = new_tail & HOSTSOCK_RING_MASK;
				size_t span = MIN(chunk,
					(size_t)(HOSTSOCK_RING_CAP - idx));

				memcpy(ring->tx_buf + idx, src, span);
				src += span;
				new_tail += (__u32)span;
				chunk -= span;
				rem_copy -= span;
				iov_off += span;
				sent_total += span;
			}
			if (iov_off == iov[iov_idx].iov_len) {
				iov_idx++;
				iov_off = 0;
			}
		}
	}

	__atomic_store_n(&ring->hdr.tx_tail, new_tail, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);

	if (sent_total < total_len) {
		if (hs->host_fd < 0) {
			hs_ring_sync_events(sock);
			uk_mutex_unlock(&hs->tx_lock);
			return (ssize_t)sent_total;
		}
		head = __atomic_load_n(&ring->hdr.tx_head, __ATOMIC_ACQUIRE);
		new_used = new_tail - head;
		if (new_used >= HOSTSOCK_RING_CAP ||
		    !hl_smp_is_active() ||
		    __atomic_load_n(&ring->hdr.host_tx_active,
				    __ATOMIC_SEQ_CST) == 0) {
			(void)hc_stream_kick(hs->host_fd);
			head = __atomic_load_n(&ring->hdr.tx_head,
					       __ATOMIC_ACQUIRE);
			new_used = new_tail - head;
		}
		if (new_used < HOSTSOCK_RING_CAP &&
		    !uk_thread_is_interrupted(uk_thread_current()))
			goto retry_tx;
		hs_ring_sync_events(sock);
		uk_mutex_unlock(&hs->tx_lock);
		return (ssize_t)sent_total;
	}

	tx_active = __atomic_load_n(&ring->hdr.host_tx_active,
				    __ATOMIC_SEQ_CST);
	new_used = new_tail - __atomic_load_n(&ring->hdr.tx_head,
					      __ATOMIC_ACQUIRE);
	if (hl_smp_is_active()) {
		if (tx_active == 0)
			need_kick = 1;
	} else if (new_used >= (HOSTSOCK_RING_CAP / 2)) {
		need_kick = 1;
	}

	if (new_used >= HOSTSOCK_RING_CAP ||
	    !(__atomic_load_n(&hs->revents, __ATOMIC_RELAXED) & POLLOUT))
		hs_ring_sync_events(sock);

	uk_mutex_unlock(&hs->tx_lock);
	if (need_kick && hs->host_fd >= 0) {
		(void)hc_stream_kick(hs->host_fd);
		if (new_used >= HOSTSOCK_RING_CAP)
			hs_ring_sync_events(sock);
	}
	return (ssize_t)sent_total;
}

static ssize_t
hs_ring_recv_iov(posix_sock *sock, const struct iovec *iov, size_t iovcnt,
		 int flags)
{
	struct hostsock *hs = hs_of(sock);
	struct hostsock_ring *ring;
	size_t total_req = 0, rem_copy, copied, i;
	__u32 head, tail, avail, pos;
	__s32 rx_err;
	int need_kick = 0;

	if (unlikely(flags & MSG_OOB))
		return -EINVAL;
	for (i = 0; i < iovcnt; i++) {
		if (iov[i].iov_len > 0 && unlikely(!iov[i].iov_base))
			return -EFAULT;
		if (unlikely(iov[i].iov_len > (__SZ_MAX - total_req)))
			return -EINVAL;
		total_req += iov[i].iov_len;
	}
	if (total_req == 0)
		return 0;

	uk_mutex_lock(&hs->rx_lock);
retry_rx:
	ring = __atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);
	if (unlikely(!ring)) {
		uk_mutex_unlock(&hs->rx_lock);
		return -ENOSYS;
	}
	if (unlikely(hs->state == HS_DEAD)) {
		uk_mutex_unlock(&hs->rx_lock);
		return 0;
	}

	tail = __atomic_load_n(&ring->hdr.rx_tail, __ATOMIC_ACQUIRE);
	head = __atomic_load_n(&ring->hdr.rx_head, __ATOMIC_RELAXED);
	avail = tail - head;
	if (unlikely(avail > HOSTSOCK_RING_CAP)) {
		uk_mutex_unlock(&hs->rx_lock);
		return -EIO;
	}

	/* On 1-vCPU, flush any coalesced TX burst before blocking on empty RX
	 * so the host sends queued requests and opportunistically refills RX
	 * in the same exit.
	 */
	if (avail == 0 && !hl_smp_is_active() && hs->host_fd >= 0 &&
	    __atomic_load_n(&ring->hdr.tx_tail, __ATOMIC_ACQUIRE) !=
	    __atomic_load_n(&ring->hdr.tx_head, __ATOMIC_ACQUIRE)) {
		(void)hc_stream_kick(hs->host_fd);
		tail = __atomic_load_n(&ring->hdr.rx_tail, __ATOMIC_ACQUIRE);
		avail = tail - head;
		if (unlikely(avail > HOSTSOCK_RING_CAP)) {
			uk_mutex_unlock(&hs->rx_lock);
			return -EIO;
		}
	}

	if (avail > 0) {
		copied = MIN(total_req, (size_t)avail);
		rem_copy = copied;
		pos = head;
		for (i = 0; i < iovcnt && rem_copy > 0; i++) {
			__u8 *dst = (__u8 *)iov[i].iov_base;
			size_t chunk = MIN(iov[i].iov_len, rem_copy);

			while (chunk > 0) {
				__u32 idx = pos & HOSTSOCK_RING_MASK;
				size_t span = MIN(chunk,
					(size_t)(HOSTSOCK_RING_CAP - idx));

				memcpy(dst, ring->rx_buf + idx, span);
				dst += span;
				pos += (__u32)span;
				chunk -= span;
				rem_copy -= span;
			}
		}

		if (!(flags & MSG_PEEK)) {
			__atomic_store_n(&ring->hdr.rx_head, pos,
					 __ATOMIC_RELEASE);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			if (__atomic_load_n(&ring->hdr.host_rx_parked,
					    __ATOMIC_SEQ_CST) != 0)
				need_kick = 1;
			if (pos == tail ||
			    !(__atomic_load_n(&hs->revents, __ATOMIC_RELAXED) &
			      POLLIN))
				hs_ring_sync_events(sock);
		}
		uk_mutex_unlock(&hs->rx_lock);
		if (need_kick && hs->host_fd >= 0)
			(void)hc_stream_kick(hs->host_fd);
		return (ssize_t)copied;
	}

	rx_err = __atomic_exchange_n(&ring->hdr.rx_err, 0, __ATOMIC_ACQ_REL);
	if (unlikely(rx_err > 0)) {
		hs_ring_sync_events(sock);
		uk_mutex_unlock(&hs->rx_lock);
		return -rx_err;
	}

	if (__atomic_load_n(&ring->hdr.rx_eof, __ATOMIC_ACQUIRE) != 0 ||
	    hs->shut_rd) {
		hs_ring_sync_events(sock);
		uk_mutex_unlock(&hs->rx_lock);
		return 0;
	}

	{
		__s32 tx_err = __atomic_exchange_n(&ring->hdr.tx_err, 0,
						   __ATOMIC_ACQ_REL);

		if (unlikely(tx_err > 0)) {
			hs_ring_sync_events(sock);
			uk_mutex_unlock(&hs->rx_lock);
			return -tx_err;
		}
	}

	hs_ring_sync_events(sock);
	if (__atomic_load_n(&ring->hdr.rx_tail, __ATOMIC_ACQUIRE) != head ||
	    __atomic_load_n(&ring->hdr.rx_eof, __ATOMIC_ACQUIRE) != 0 ||
	    __atomic_load_n(&ring->hdr.rx_err, __ATOMIC_ACQUIRE) > 0)
		goto retry_rx;
	uk_mutex_unlock(&hs->rx_lock);
	return -EAGAIN;
}

static ssize_t
hostsock_sendto(posix_sock *sock, const void *buf, size_t len,
		int flags, const struct sockaddr *addr, socklen_t addrlen)
{
	struct hostsock *hs = hs_of(sock);
	ssize_t ret;
	int rc;

	rc = hs_maybe_finish_connect(sock);
	if (unlikely(rc)) {
		if (rc == -EPIPE)
			hs_maybe_sigpipe(flags);
		return rc;
	}
	if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
		struct iovec iov = {
			.iov_base = DECONST(void *, buf),
			.iov_len = len,
		};

		ret = hs_ring_send_iov(sock, &iov, 1, flags);
		if (ret != -ENOSYS)
			return ret;
	}

	rc = hostsock_can_send(sock);
	if (rc) {
		if (rc == -EPIPE)
			hs_maybe_sigpipe(flags);
		return rc;
	}
	ret = hostsock_send_ready(sock, buf, len, addr, addrlen);
	if (ret == -EPIPE)
		hs_maybe_sigpipe(flags);
	return ret;
}

static ssize_t
hostsock_recvfrom(posix_sock *sock, void *restrict buf, size_t len,
		  int flags,
		  struct sockaddr *from, socklen_t *restrict fromlen)
{
	struct hostsock *hs = hs_of(sock);
	int was_ready_in;

	{
		int crc = hs_maybe_finish_connect(sock);

		if (unlikely(crc))
			return crc;
	}
	if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
		struct iovec iov = {
			.iov_base = buf,
			.iov_len = len,
		};
		ssize_t rret = hs_ring_recv_iov(sock, &iov, 1, flags);

		if (rret != -ENOSYS)
			return rret;
	}

	/* The host end went away with the process that was checkpointed:
	 * end of file, the same as a peer that closed.
	 */
	if (sock_dead(sock))
		return 0;

#if CONFIG_LIBDEVFS
	/* With devfs readiness, try one non-blocking receive directly when
	 * POLLIN is not cached: ready data returns in one VirtqNotify exit,
	 * and EAGAIN refreshes readiness below before the caller parks.
	 */
	was_ready_in = __atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE) &
		       HOSTSOCK_READY_IN;
#else
	was_ready_in = hostsock_ready(sock, POLLIN) & HOSTSOCK_READY_IN;
	if (!was_ready_in)
		return -EAGAIN;
#endif

	struct hl_param p[2];
	struct hostsock_scratch *sc;
	__sz rlen;
	int rc = hostsock_bufs_init();

	if (rc)
		return rc;
	sc = hs_scratch;
	/* Ask for what a result carries beside its header. */
	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT;
	p[1].i32_val = MIN(len, sc->cap - HOSTSOCK_RECV_HDR - 1);

	rc = hl_hcall_net_vecbytes("net_recvfrom", p, 2,
				   sc->recv, sc->cap, &rlen);
	if (rc < 0)
		return rc;

	if (rlen < 4)
		return -EIO;

	__s32 nbytes = rd_i32(sc->recv, 0);

	/* Clear stale readiness and request a worker probe to rearm host
	 * interests. Refresh never parks or touches g_recv_buf; copy the
	 * received bytes below before another guest thread can use it.
	 */
	if (nbytes < 0) {
		hostsock_refresh(sock, POLLIN);
		return nbytes;
	}

	/* Decode the source address. */
	size_t addr_consumed = 0;

	if (rlen > 4 && from && fromlen)
		addr_consumed = unpack_addr(sc->recv, rlen, 4, from, fromlen);
	else if (rlen > 4)
		/* Skip the addr even if caller doesn't want it. */
		addr_consumed = 7 + (rlen > 10 ? sc->recv[10] : 0);

	/* Copy received data. */
	size_t data_off = 4 + addr_consumed;
	size_t data_avail = rlen > data_off ? rlen - data_off : 0;
	size_t copy = data_avail < len ? data_avail : len;

	if (copy > 0)
		memcpy(buf, sc->recv + data_off, copy);

#if CONFIG_LIBDEVFS
	if (was_ready_in ||
	    (__atomic_load_n(&hs->revents, __ATOMIC_ACQUIRE) &
	     HOSTSOCK_READY_IN) ||
	    uk_file_poll_immediate(sock, UKFD_POLLIN) ||
	    ((hs->type & 0xff) != SOCK_DGRAM && copy == 0 && len > 0))
		hostsock_refresh(sock, POLLIN);
	else
		hostsock_wake_if_unarmed();
#else
	(void)hs;
	hostsock_refresh(sock, POLLIN);
#endif
	return (ssize_t)copy;
}

static ssize_t
hostsock_send_iov(posix_sock *sock, const struct iovec *iov, size_t iovcnt,
		  int flags, const struct sockaddr *addr, socklen_t addrlen)
{
	struct hostsock *hs = hs_of(sock);
	struct hostsock_scratch *sc;
	size_t off = 0;
	ssize_t ret;
	int err;

	err = hs_maybe_finish_connect(sock);
	if (unlikely(err)) {
		if (err == -EPIPE)
			hs_maybe_sigpipe(flags);
		return err;
	}
	if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
		ret = hs_ring_send_iov(sock, iov, iovcnt, flags);
		if (ret != -ENOSYS)
			return ret;
	}

	err = hostsock_can_send(sock);
	if (err) {
		if (err == -EPIPE)
			hs_maybe_sigpipe(flags);
		return err;
	}
	err = hostsock_bufs_init();
	if (err)
		return err;
	sc = hs_scratch;
	for (size_t i = 0; i < iovcnt; i++) {
		size_t chunk = iov[i].iov_len;

		if (chunk > sc->cap - off) {
			if ((hs_of(sock)->type & 0xff) == SOCK_DGRAM)
				return -EMSGSIZE;
			chunk = sc->cap - off;
		}
		if (!chunk)
			continue;
		memcpy(sc->send + off, iov[i].iov_base, chunk);
		off += chunk;
	}
	ret = hostsock_send_ready(sock, sc->send, off, addr, addrlen);
	if (ret == -EPIPE)
		hs_maybe_sigpipe(flags);
	return ret;
}

static ssize_t
hostsock_write(posix_sock *sock, const struct iovec *iov, size_t iovcnt)
{
	return hostsock_send_iov(sock, iov, iovcnt, 0, NULL, 0);
}

static ssize_t
hostsock_read(posix_sock *sock, const struct iovec *iov, size_t iovcnt)
{
	struct hostsock *hs = hs_of(sock);

	if (iovcnt == 0)
		return 0;

	{
		int crc = hs_maybe_finish_connect(sock);

		if (unlikely(crc))
			return crc;
	}
	if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
		ssize_t rret = hs_ring_recv_iov(sock, iov, iovcnt, 0);

		if (rret != -ENOSYS)
			return rret;
	}

	/* Read into the first iovec only, clamped to its actual size.
	 * POSIX allows short reads, so the caller retries as needed. */
	return hostsock_recvfrom(sock, iov[0].iov_base, iov[0].iov_len,
				 0, NULL, NULL);
}

static int
hostsock_close(posix_sock *sock)
{
	struct hostsock *hs = hs_of(sock);
	struct hostsock_ring *ring = hs->ring;
	__u64 ring_gpa = hs->ring_gpa;
	int fd = hs->state == HS_DEAD ? -1 : hs->host_fd;
	int revoked = (fd < 0);
	int rc;

	__atomic_store_n(&hs->ring, NULL, __ATOMIC_RELEASE);
	hs->ring_gpa = 0;

	/* Unlink from guest lists first, then confirm synchronous host
	 * StreamRing revocation BEFORE returning the 17 physical frames to
	 * fallocbuddy so the host reactor can never touch reused frames.
	 */
	hs_unlink(hs);
	if (ring && fd >= 0) {
		if (hc_stream_ring_unbind(fd) == 0)
			revoked = 1;
	}
	if (fd < 0) {
		rc = 0;
	} else if (ring && !revoked) {
		struct hl_param p = { .type = HL_PV_HLINT, .i32_val = fd };
		__s32 cret = -EIO;

		rc = hl_hcall_int("net_close", &p, 1, &cret) < 0 ? -EIO : cret;
		if (rc == 0)
			revoked = 1;
	} else {
		rc = hc_close(fd);
	}
#if CONFIG_LIBUKPAGING
	if (ring && ring_gpa) {
		struct uk_pagetable *pt = uk_paging_pt_get_active();

		if (pt) {
			uk_paging_page_kunmap(pt, (__vaddr_t)ring,
					      HOSTSOCK_RING_PAGES, 0);
			if (revoked && pt->fa)
				pt->fa->ffree(pt->fa, (__paddr_t)ring_gpa,
					      HOSTSOCK_RING_PAGES);
		}
	}
#else
	(void)ring_gpa;
	(void)revoked;
#endif
	uk_free(uk_alloc_get_default(), hs);
	return rc;
}

static int
hostsock_getpeername(posix_sock *sock,
		    struct sockaddr *restrict addr,
		    socklen_t *restrict addrlen)
{
	struct hl_param p[1];
	__u8 buf[32];
	__sz len;

	if (sock_dead(sock)) {
		struct hostsock *hs = hs_of(sock);

		return hs_recall(&hs->peer, hs->peer_len, addr, addrlen);
	}

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = sock_fd(sock);

	int rc = hl_hcall_net_vecbytes("net_getpeername", p, 1,
				      buf, sizeof(buf), &len);
	if (rc < 0)
		return rc;

	if (len < 4)
		return -EIO;

	__s32 status = rd_i32(buf, 0);

	if (status < 0)
		return status;

	if (addr && addrlen)
		unpack_addr(buf, len, 4, addr, addrlen);

	return 0;
}

static int
hostsock_getsockname(posix_sock *sock,
		     struct sockaddr *restrict addr,
		     socklen_t *restrict addrlen)
{
	struct hl_param p[1];
	__u8 buf[32];
	__sz len;

	if (sock_dead(sock)) {
		struct hostsock *hs = hs_of(sock);

		return hs_recall(&hs->local, hs->local_len, addr, addrlen);
	}

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = sock_fd(sock);

	int rc = hl_hcall_net_vecbytes("net_getsockname", p, 1,
				      buf, sizeof(buf), &len);
	if (rc < 0)
		return rc;

	if (len < 4)
		return -EIO;

	__s32 status = rd_i32(buf, 0);

	if (status < 0)
		return status;

	if (addr && addrlen)
		unpack_addr(buf, len, 4, addr, addrlen);

	return 0;
}

static int
hostsock_getsockopt(posix_sock *sock, int level, int optname,
		    void *restrict optval, socklen_t *restrict optlen)
{
	struct hostsock *hs = hs_of(sock);
	struct hostsock_ring *ring;
	struct hl_param p[3];
	__s32 ret;

	/* Nothing left to ask about; report no pending error. */
	if (sock_dead(sock)) {
		if (optval && optlen && *optlen >= sizeof(int)) {
			*(int *)optval = 0;
			*optlen = sizeof(int);
		}
		return 0;
	}

	if (level == SOL_SOCKET && optname == SO_ERROR) {
		__s32 perr = __atomic_exchange_n(&hs->so_error, 0,
						 __ATOMIC_ACQ_REL);

		if (perr > 0) {
			if (optval && optlen && *optlen >= sizeof(int)) {
				*(int *)optval = (int)perr;
				*optlen = sizeof(int);
			}
			return 0;
		}
	}

	ring = __atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE);
	if (ring && level == SOL_SOCKET && optname == SO_ERROR) {
		__s32 err = __atomic_exchange_n(&ring->hdr.tx_err, 0,
						__ATOMIC_ACQ_REL);

		if (err <= 0)
			err = __atomic_exchange_n(&ring->hdr.rx_err, 0,
						  __ATOMIC_ACQ_REL);
		if (err > 0) {
			if (optval && optlen && *optlen >= sizeof(int)) {
				*(int *)optval = (int)err;
				*optlen = sizeof(int);
			}
			hs_ring_sync_events(sock);
			return 0;
		}
	}

	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT; p[1].i32_val = level;
	p[2].type = HL_PV_HLINT; p[2].i32_val = optname;

	int rc = hl_hcall_net_int("net_getsockopt", p, 3, &ret);
	if (rc < 0)
		return rc;

	if (ret < 0)
		return ret;

	if (level == SOL_SOCKET && optname == SO_ERROR &&
	    __atomic_load_n(&hs->connecting, __ATOMIC_ACQUIRE)) {
		if (ret == 0) {
			__atomic_store_n(&hs->connecting, 0, __ATOMIC_RELEASE);
			hs_try_bind_ring(sock);
		} else if (ret > 0) {
			__atomic_store_n(&hs->connecting, 0, __ATOMIC_RELEASE);
		}
	}

	/* Write the option value back. */
	if (optval && optlen && *optlen >= sizeof(int)) {
		*(int *)optval = ret;
		*optlen = sizeof(int);
	}

	return 0;
}

static int
hostsock_setsockopt(posix_sock *sock, int level, int optname,
		    const void *optval, socklen_t optlen)
{
	struct hostsock *hs = hs_of(sock);
	int value = 0;

	if (optval && optlen >= sizeof(int))
		value = *(const int *)optval;
	if (hs->state == HS_DEAD)
		return 0;
	struct hl_param p[4];
	__s32 ret;

	p[0].type = HL_PV_HLINT; p[0].i32_val = sock_fd(sock);
	p[1].type = HL_PV_HLINT; p[1].i32_val = level;
	p[2].type = HL_PV_HLINT; p[2].i32_val = optname;
	p[3].type = HL_PV_HLINT; p[3].i32_val = value;

	int rc = hl_hcall_net_int("net_setsockopt", p, 4, &ret);
	if (rc < 0)
		return rc;

	if (ret < 0)
		return ret;
	/* Only completed options belong in a restored listener's state. */
	if (level == SOL_SOCKET && optname == SO_REUSEADDR)
		hs->reuseaddr = value;
	else if (level == SOL_SOCKET && optname == SO_REUSEPORT)
		hs->reuseport = value;
	return 0;
}

static ssize_t
hostsock_sendmsg(posix_sock *sock, const struct msghdr *msg, int flags)
{
	/* Flatten msg_iov and delegate to sendto. */
	if (msg->msg_iovlen == 0)
		return 0;

	return hostsock_send_iov(sock, msg->msg_iov, msg->msg_iovlen, flags,
				 msg->msg_name, msg->msg_namelen);
}

static ssize_t
hostsock_recvmsg(posix_sock *sock, struct msghdr *msg, int flags)
{
	struct hostsock *hs = hs_of(sock);

	if (msg->msg_iovlen == 0)
		return 0;

	{
		int crc = hs_maybe_finish_connect(sock);

		if (unlikely(crc))
			return crc;
	}
	if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
		ssize_t rret = hs_ring_recv_iov(sock, msg->msg_iov,
						msg->msg_iovlen, flags);

		if (rret != -ENOSYS) {
			if (rret >= 0) {
				msg->msg_namelen = 0;
				msg->msg_controllen = 0;
				msg->msg_flags = 0;
			}
			return rret;
		}
	}

	socklen_t addrlen = msg->msg_namelen;

	return hostsock_recvfrom(sock,
				msg->msg_iov[0].iov_base,
				msg->msg_iov[0].iov_len,
				flags,
				msg->msg_name, &addrlen);
}

static int
hostsock_ioctl(posix_sock *sock __unused, int request __unused,
	       void *argp __unused)
{
	return -ENOTSUP;
}

/*
 * Publish the host's answer as the socket's readiness state.
 *
 * The host poll result is authoritative and level-triggered, so a bit
 * that came back clear must be *cleared*, not merely left alone.  Only
 * ever setting bits latches a socket readable forever: POLLIN goes up
 * on the first connection or byte and never comes down, so poll() and
 * select() keep reporting the fd ready, the caller retries accept/recv,
 * hostsock re-checks with the host, gets "not ready" and returns EAGAIN
 * -- a livelock that never reaches the idle loop.  A listener that has
 * just accepted its only pending connection hits this every time.
 *
 * Clear first: a set is what wakes waiters, so raising the new edge
 * last avoids a spurious wake on a bit about to be dropped.
 *
 * Only the bits in @mask -- the ones the host was actually asked about --
 * are touched, so a POLLIN-only check leaves POLLOUT as it was.
 *
 * Returns the events now set, so callers can tell whether this socket
 * has anything to wake on.
 */
/* Must hold hs->ev_lock.  Lock order: optional uk_file_rlock/wlock(sock) ->
 * hs->ev_lock -> pollq.{waitlock, proplock}; never acquire hs_list_lock or
 * hs_worker_lock under hs->ev_lock.
 */
static unsigned hostsock_publish_locked(posix_sock *sock, int revents,
					int mask, int bump_gen)
{
	struct hostsock *hs = hs_of(sock);
	unsigned want = ((mask & POLLIN) ? UKFD_POLLIN : 0)
		      | ((mask & POLLOUT) ? UKFD_POLLOUT : 0);
	unsigned set = (((revents & POLLIN) ? UKFD_POLLIN : 0)
		      | ((revents & POLLOUT) ? UKFD_POLLOUT : 0)) & want;
	unsigned clr;
	int next;

	if (bump_gen)
		__atomic_store_n(&hs->ev_gen, hs->ev_gen + 1, __ATOMIC_RELEASE);
	next = (hs->revents & ~(mask | HOSTSOCK_ERR)) | revents;
	__atomic_store_n(&hs->revents, next, __ATOMIC_RELEASE);

	/* Error, hang-up or a vanished socket: wake every waiter so the
	 * operation it retries reports the condition (see HOSTSOCK_ERR).
	 */
	if (revents & HOSTSOCK_ERR)
		set = want;
	clr = want & ~set;

	if (clr)
		posix_sock_event_clear(sock, clr);
	if (set)
		posix_sock_event_set(sock, set);

	return set;
}

static unsigned hostsock_publish_events(posix_sock *sock, int revents,
				       int mask)
{
	struct hostsock *hs = hs_of(sock);
	unsigned set;

	uk_mutex_lock(&hs->ev_lock);
	set = hostsock_publish_locked(sock, revents, mask, 1);
	uk_mutex_unlock(&hs->ev_lock);
	return set;
}

static void
hostsock_poll_setup(posix_sock *sock)
{
	/* From here on the rescans below keep its events current. */
	unsigned long flags = uk_smp_lock(&hs_list_lock);
	struct hostsock *hs = hs_of(sock);

	hs->psock = sock;
	uk_list_add_tail(&hs->list, &hostsock_all);
	hs_list_len++;
	uk_smp_unlock(&hs_list_lock, flags);
	if (hs->state == HS_CONNECTED && (hs->type & 0xff) == SOCK_STREAM &&
	    !hs->connecting) {
		hostsock_publish_events(sock, POLLOUT, POLLIN | POLLOUT);
		hs_try_bind_ring(sock);
		if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE))
			return;
		hostsock_refresh(sock, POLLIN | POLLOUT);
		return;
	}
#if CONFIG_LIBDEVFS
	if ((hs->type & 0xff) == SOCK_DGRAM) {
		hostsock_publish_events(sock, POLLOUT, POLLIN | POLLOUT);
		hostsock_wake_waiter();
		return;
	}
#endif
	hostsock_refresh(sock, POLLIN | POLLOUT);
}

/*
 * Rescan every socket somebody has polled for readiness.  Called from
 * the platform's idle loop (and by the cooperative step pump on every
 * re-entry) so Unikraft's scheduler can wake threads that are blocked
 * on socket I/O.
 *
 * The BSP idle and dispatch threads cannot block on poll queue locks.
 * Probe from a schedulable BSP worker instead.
 */
#if !CONFIG_LIBDEVFS
static int hostsock_probe(void)
{
	posix_sock **files;
	__sz count;
	unsigned int before = uk_thread_current()->poll_wakes;

	if (hs_snapshot(&files, &count))
		return -ENOMEM;
	for (__sz i = 0; i < count; i++) {
		struct hostsock *hs = hs_of(files[i]);
		__u64 gen;
		int revents;

		/* Dead: published once then, nothing more can happen to it. */
		if (hs->state == HS_DEAD)
			continue;
		if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
			hs_ring_sync_events(files[i]);
			continue;
		}
		gen = __atomic_load_n(&hs->ev_gen, __ATOMIC_ACQUIRE);
		revents = hostsock_check_ready(hs->host_fd, POLLIN | POLLOUT);
		uk_mutex_lock(&hs->ev_lock);
		if (hs->ev_gen == gen)
			hostsock_publish_locked(files[i], revents,
						POLLIN | POLLOUT, 0);
		uk_mutex_unlock(&hs->ev_lock);
	}
	hs_snapshot_put(files, count);
	return uk_thread_current()->poll_wakes - before;
}

/* Accessed only by the BSP, never across a context switch. */
static enum { SCAN_IDLE, SCAN_PENDING, SCAN_DONE } scan_state;
static int scan_wakes;

static __noreturn void hostsock_wait_loop(void *arg __unused)
{
	for (;;) {
		if (scan_state == SCAN_PENDING) {
			scan_wakes = hostsock_probe();
			if (scan_wakes < 0)
				UK_CRASH("hostsock: readiness scan failed (%d)\n", scan_wakes);
			scan_state = SCAN_DONE;
		}
		uk_thread_block(uk_thread_current());
		uk_sched_yield();
	}
}
#endif

int hostsock_rescan_events(void)
{
	int ring_woke = 0;

	if (!hl_transport_barred())
		ring_woke = hostsock_poll_rings(0);
#if !CONFIG_LIBDEVFS
	struct uk_thread *worker = __atomic_load_n(&hostsock_waiter, __ATOMIC_ACQUIRE);

	if (!worker || hl_transport_barred())
		return ring_woke;
	if (scan_state == SCAN_DONE) {
		scan_state = SCAN_IDLE;
		return scan_wakes || ring_woke;
	}
	if (scan_state == SCAN_IDLE) {
		scan_state = SCAN_PENDING;
		uk_thread_wake(worker);
		return 1;
	}
#endif
	return ring_woke;
}

#if CONFIG_LIBDEVFS
/* Snapshot IDs, not socket pointers: close and restore may run while parked.
 * Only the worker publishes probe results, and a mutation invalidates its scan.
 */
static int hostsock_scan(void)
{
	posix_sock **files;
	__u64 generation = __atomic_load_n(&hostsock_generation, __ATOMIC_ACQUIRE);
	/* Leave room for the batch and typed poll control headers. */
	__sz nfiles, chunk_max, count = 0, pos = 0;
	__sz max = (hl_hcall_max_payload() - 64) / 8;
	__u64 *ev_gens = NULL;
	__u8 *requests = NULL, *reply = NULL;
	int rc = 0;

	rc = hs_snapshot(&files, &nfiles);
	if (rc || !nfiles) {
		if (!rc)
			hs_snapshot_put(files, nfiles);
		return rc;
	}
	chunk_max = MAX(MIN(nfiles, max), (__sz)1);
	requests = uk_malloc(uk_alloc_get_default(), nfiles * 8);
	reply = uk_malloc(uk_alloc_get_default(), 4 + chunk_max * 2);
	ev_gens = uk_malloc(uk_alloc_get_default(),
			    chunk_max * sizeof(*ev_gens));
	if (!requests || !reply || !ev_gens) {
		rc = -ENOMEM;
		goto out;
	}
	for (__sz i = 0; i < nfiles; i++) {
		struct hostsock *hs = hs_of(files[i]);

		if (hs->state == HS_DEAD)
			continue;
		if (__atomic_load_n(&hs->ring, __ATOMIC_ACQUIRE)) {
			hs_ring_sync_events(files[i]);
			continue;
		}
		__u32 fd = hs->host_fd;
		__u8 entry[8] = { fd, fd >> 8, fd >> 16, fd >> 24,
				  POLLIN | POLLOUT, 0, 0, 0 };

		/* Keep the probed files in the same order as the replies. */
		posix_sock *tmp = files[count];

		files[count] = files[i];
		files[i] = tmp;
		memcpy(requests + count++ * 8, entry, sizeof(entry));
	}
	for (pos = 0; pos < count; ) {
		__sz n = MIN(count - pos, max), len;
		int stale = 0;
		struct hl_param p[2] = {
			{ .type = HL_PV_HLVECBYTES,
			  .vec = { requests + pos * 8, n * 8 } },
			{ .type = HL_PV_HLINT, .i32_val = 0 },
		};

		for (__sz i = 0; i < n; i++)
			ev_gens[i] = __atomic_load_n(
				&hs_of(files[pos + i])->ev_gen,
				__ATOMIC_ACQUIRE);

		rc = hl_hcall_net_vecbytes("net_poll", p, 2, reply,
					   4 + n * 2, &len);
		if (rc < 0)
			break;
		if (len != 4 + n * 2 || rd_i32(reply, 0) < 0) {
			rc = -EIO;
			break;
		}
		for (__sz i = 0; i < n; i++) {
			posix_sock *sock = files[pos + i];
			struct hostsock *hs = hs_of(sock);
			int events = reply[4 + i * 2] | (reply[5 + i * 2] << 8);

			uk_mutex_lock(&hs->ev_lock);
			if (hs->ev_gen == ev_gens[i])
				hostsock_publish_locked(sock, events,
							POLLIN | POLLOUT, 0);
			else
				stale = 1;
			uk_mutex_unlock(&hs->ev_lock);
		}
		if (stale ||
		    generation != __atomic_load_n(&hostsock_generation,
						  __ATOMIC_ACQUIRE)) {
			rc = -EINTR;
			break;
		}
		pos += n;
	}
out:
	hs_snapshot_put(files, nfiles);
	uk_free(uk_alloc_get_default(), ev_gens);
	uk_free(uk_alloc_get_default(), requests);
	uk_free(uk_alloc_get_default(), reply);
	return rc;
}

/* A readiness wait is idempotent: EINTR simply rechecks the restored sockets.
 * The socket operations remain nonblocking, including poll/select callers.
 * The completion pump rescans sockets before scheduling this thread again.
 */
static __noreturn void hostsock_wait_loop(void *arg __unused)
{
	for (;;) {
		__s32 result;
		int rc;
		__u64 generation;

		unsigned long flags = uk_smp_lock(&hs_worker_lock);

		hostsock_waiting = 1;
		generation = __atomic_load_n(&hostsock_generation, __ATOMIC_ACQUIRE);
		uk_smp_unlock(&hs_worker_lock, flags);
		rc = hostsock_scan();
		if (rc == -EINTR)
			continue;
		if (rc < 0)
			UK_CRASH("hostsock: readiness scan failed (%d)\n", rc);
		flags = uk_smp_lock(&hs_worker_lock);
		if (generation != __atomic_load_n(&hostsock_generation, __ATOMIC_RELAXED)) {
			uk_smp_unlock(&hs_worker_lock, flags);
			continue;
		}
		hostsock_waiting = 2;
		uk_smp_unlock(&hs_worker_lock, flags);
		rc = hl_hcall_async_int("net_wait_async", NULL, 0, &result);
		flags = uk_smp_lock(&hs_worker_lock);
		hostsock_waiting = 0;
		uk_thread_flags_clear(uk_thread_current(), UK_THREADF_HCALL_INTERRUPT);
		if (rc < 0)
			result = rc;
		if ((!result || result == -EOPNOTSUPP) &&
		    generation == __atomic_load_n(&hostsock_generation, __ATOMIC_RELAXED)) {
			uk_thread_block(uk_thread_current());
			uk_smp_unlock(&hs_worker_lock, flags);
			uk_sched_yield();
			continue;
		}
		uk_smp_unlock(&hs_worker_lock, flags);
		if (result == -EINTR || result == -EOPNOTSUPP)
			continue;
		if (result < 0)
			UK_CRASH("hostsock: readiness wait failed (%d)\n", result);
	}
}
#endif

/* ── Snapshot restore ────────────────────────────────────────────── */

/* Open, bind and listen a socket equal to @hs on the fresh host, with
 * the reuse options the guest had set plus SO_REUSEADDR, since the old
 * incarnation's connections may linger in TIME_WAIT on the same port.
 */
static void hs_recreate(struct hostsock *hs)
{
	int id = hc_socket(hs->family, hs->type, hs->protocol);

	if (id < 0)
		goto dead;
	if (hs->reuseaddr || hs->state != HS_FRESH)
		hc_setsockopt(id, SOL_SOCKET, SO_REUSEADDR, 1);
	if (hs->reuseport)
		hc_setsockopt(id, SOL_SOCKET, SO_REUSEPORT, 1);
	if (hs->state != HS_FRESH &&
	    hc_addr_op("net_bind", id, (struct sockaddr *)&hs->local,
		       hs->local_len) < 0)
		goto close_dead;
	if (hs->state == HS_LISTENING && hc_listen(id, hs->backlog) < 0)
		goto close_dead;
	hs->host_fd = id;
	return;

close_dead:
	hc_close(id);
dead:
	uk_pr_err("hostsock: cannot re-create a %s socket after restore\n",
		  hs->state == HS_LISTENING ? "listening" :
		  hs->state == HS_BOUND ? "bound" : "fresh");
	hs->host_fd = -1;
	hs->state = HS_DEAD;
}

/*
 * The host has restored this guest from a snapshot.  Every host socket
 * the guest held belonged to the process that took the snapshot, so:
 *
 *   listeners and bound sockets are opened, bound and listened again
 *   under the same address -- a server keeps accepting without knowing
 *   anything happened;
 *
 *   unbound sockets are opened again;
 *
 *   connections cannot come back, their peers are gone with the old host,
 *   so they become HS_DEAD: reads return EOF, writes EPIPE, getpeername()
 *   still answers, and any thread parked on one is woken so a server gets
 *   back to accept().
 */
void hostsock_resume(void)
{
	posix_sock **files;
	unsigned long lflags;
	__sz count;

	lflags = uk_smp_lock(&hs_list_lock);
	while (!uk_list_empty(&hostsock_rings)) {
		struct hostsock *rhs = uk_list_first_entry(
			&hostsock_rings, struct hostsock, ring_list);

		uk_list_del_init(&rhs->ring_list);
	}
	__atomic_store_n(&hs_bound_ring_count, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&hs_ring_unsupported, 0, __ATOMIC_RELAXED);
	uk_smp_unlock(&hs_list_lock, lflags);

	if (hs_snapshot(&files, &count))
		UK_CRASH("hostsock: cannot snapshot live sockets for restore\n");
	hostsock_wake_waiter();
	for (__sz i = 0; i < count; i++) {
		struct hostsock *hs = hs_of(files[i]);

		/* Scratch was zeroed on restore and hyperlight_paging_reinit()
		 * built a fresh frame allocator: drop pre-snapshot ring GPAs
		 * without calling ffree.
		 */
		lflags = uk_smp_lock(&hs_list_lock);
		if (!uk_list_empty(&hs->ring_list)) {
			uk_list_del_init(&hs->ring_list);
			if (hs_bound_ring_count > 0)
				__atomic_sub_fetch(&hs_bound_ring_count, 1,
						   __ATOMIC_RELEASE);
		}
		uk_smp_unlock(&hs_list_lock, lflags);
		__atomic_store_n(&hs->ring, NULL, __ATOMIC_RELEASE);
		hs->ring_gpa = 0;
		__atomic_store_n(&hs->so_error, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&hs->ring_tried, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&hs->connecting, 0, __ATOMIC_RELEASE);

		switch (hs->state) {
		case HS_CONNECTED:
			hs->host_fd = -1;
			hs->state = HS_DEAD;
			break;
		case HS_FRESH:
		case HS_BOUND:
		case HS_LISTENING:
			hs_recreate(hs);
			break;
		case HS_DEAD:
			break;
		}
		if (hs->state == HS_DEAD) {
			hostsock_publish_events(files[i],
						POLLIN | POLLOUT | POLLHUP,
						POLLIN | POLLOUT);
		} else {
			uk_mutex_lock(&hs->ev_lock);
			__atomic_store_n(&hs->ev_gen, hs->ev_gen + 1,
					 __ATOMIC_RELEASE);
			uk_mutex_unlock(&hs->ev_lock);
		}
	}
	hs_snapshot_put(files, count);
}

/* ── Driver registration ─────────────────────────────────────────── */

static const struct posix_socket_ops hostsock_ops = {
	.init          = NULL,
	.create        = hostsock_create,
	.accept4       = hostsock_accept4,
	.bind          = hostsock_bind,
	.shutdown      = hostsock_shutdown,
	.getpeername   = hostsock_getpeername,
	.getsockname   = hostsock_getsockname,
	.getsockopt    = hostsock_getsockopt,
	.setsockopt    = hostsock_setsockopt,
	.connect       = hostsock_connect,
	.listen        = hostsock_listen,
	.recvfrom      = hostsock_recvfrom,
	.recvmsg       = hostsock_recvmsg,
	.sendmsg       = hostsock_sendmsg,
	.sendto        = hostsock_sendto,
	.socketpair    = NULL,
	.socketpair_post = NULL,
	.write         = hostsock_write,
	.read          = hostsock_read,
	.close         = hostsock_close,
	.ioctl         = hostsock_ioctl,
#if CONFIG_LIBPOSIX_SOCKET_POLLED
	.poll          = NULL,
#endif
	.poll_setup    = hostsock_poll_setup,
};

/* Register for AF_INET */
POSIX_SOCKET_FAMILY_REGISTER(AF_INET, &hostsock_ops);

/* Register for AF_INET6 */
POSIX_SOCKET_FAMILY_REGISTER(AF_INET6, &hostsock_ops);
