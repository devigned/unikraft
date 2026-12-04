/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Translation synchronisation across the vCPUs of a Hyperlight SMP
 * partition (<uk/plat/smp.h>), and the test-only AP bring-up.
 *
 * The host loads IA32_TSC_AUX with the vCPU index; RDTSCP reads it in
 * any context.  An AP leaves the guest only by parking (port 112) and
 * comes back at its resume entry; it is "online" here in between.
 *
 * ukplat_smp_sync() advances a generation and waits until every other
 * online CPU has acknowledged it.  A CPU acknowledges a generation after
 * it has read it and reloaded CR3, so it then sees every page-table
 * store made before the generation was advanced.  CPUs that run with
 * interrupts on are asked with an IPI; those spinning with interrupts
 * off acknowledge in ukplat_smp_poll().  A CPU that parks clears its
 * online bit and so is not waited for; it sets the bit again, then
 * reloads CR3, on its way back, so it misses nothing.
 */
#include <uk/alloc.h>
#include <uk/arch/tls.h>
#include <uk/arch/types.h>
#include <uk/arch/x86_64.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/event.h>
#include <uk/lcpu.h>
#include <uk/pcpuvar.h>
#include <uk/plat/smp.h>
#include <uk/print.h>
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#elif CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif

#include <hyperlight/dispatch.h>
#include <hyperlight/mem.h>
#include <hyperlight/outb.h>
#include <hyperlight/smp.h>
#include <hyperlight/transport.h>

#define PORT_START_VCPU		110
#define PORT_SEND_IPI		111
#define PORT_PARK_VCPU		112

#define SYNC_VECTOR		0xf2
#define SYNC_IRQ		(SYNC_VECTOR - 32)

#define XAPIC_EOI		0xfee000b0UL
#define CR4_PGE			(1UL << 7)

#define MAXCPU			CONFIG_UKPLAT_CPU_MAXCOUNT

struct smp_cpu {
	__u64 ack;		/* last generation this CPU has taken */
	__u32 pending;		/* a sync IPI is on its way */
} __align(64);

static __u64 smp_gen;
static __u64 smp_online = 1;	/* the BSP */
static struct smp_cpu smp_cpu[MAXCPU];

UK_CTASSERT(MAXCPU <= 64);

/* Guest features: FEATURE_SMP (bit 0) for fresh boot, up to MAXCPU
 * vCPUs.  Not FEATURE_SMP_SNAPSHOT_RESUME (bit 1): the kernel does not
 * reset its queues on a new snapshot generation, nor resume on fixed
 * entries and stacks.  The host finds the note by its section name.
 */
__asm__(
	".pushsection .note.hyperlight-features,\"\",@note\n"
	".balign 4\n"
	".long 11, 16, 2\n"
	".asciz \"Hyperlight\"\n"
	".balign 4\n"
	".quad 1\n"
	".long " STRINGIFY(CONFIG_UKPLAT_CPU_MAXCOUNT) ", 0\n"
	".popsection\n");

unsigned int ukplat_smp_idx(void)
{
	__u32 aux;

	__asm__ __volatile__("rdtscp" : "=c"(aux) : : "rax", "rdx");
	return aux;
}

unsigned int ukplat_smp_count(void)
{
	__u64 n = *(volatile __u64 *)
		HL_SCRATCH_META_GVA(HL_SCRATCH_NUM_VCPUS_OFF);

	if (!n)
		return 1;
	return n < MAXCPU ? (unsigned int)n : MAXCPU;
}

__u64 ukplat_smp_online(void)
{
	return __atomic_load_n(&smp_online, __ATOMIC_ACQUIRE);
}

/* Discard this CPU's translations and paging-structure caches.  Both
 * writes are serialising, so they are also full barriers.
 */
static void smp_flush_local(void)
{
	unsigned long r;

	__asm__ __volatile__("mov %%cr4, %0" : "=r"(r));
	if (r & CR4_PGE) {
		__asm__ __volatile__("mov %0, %%cr4"
				     : : "r"(r & ~CR4_PGE) : "memory");
		__asm__ __volatile__("mov %0, %%cr4" : : "r"(r) : "memory");
		return;
	}
	__asm__ __volatile__("mov %%cr3, %0\n\tmov %0, %%cr3"
			     : "=r"(r) : : "memory");
}

/* Acknowledge @gen; never move backwards, even when an IPI handler
 * runs between the caller's read of the generation and this store.
 */
static void smp_ack(unsigned int me, __u64 gen)
{
	__u64 old = __atomic_load_n(&smp_cpu[me].ack, __ATOMIC_RELAXED);

	while (old < gen &&
	       !__atomic_compare_exchange_n(&smp_cpu[me].ack, &old, gen, 0,
					    __ATOMIC_RELEASE,
					    __ATOMIC_RELAXED))
		;
}

void ukplat_smp_poll(void)
{
	unsigned int me = ukplat_smp_idx();
	__u64 gen = __atomic_load_n(&smp_gen, __ATOMIC_SEQ_CST);

	if (__atomic_load_n(&smp_cpu[me].ack, __ATOMIC_RELAXED) >= gen)
		return;
	smp_flush_local();
	smp_ack(me, gen);
}

#if CONFIG_HYPERLIGHT_SMP_TEST
#define SMP_TEST_STALL		(10ULL * 3000000000ULL)

static inline __u64 smp_rdtsc(void)
{
	__u32 lo, hi;

	__asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
	return ((__u64)hi << 32) | lo;
}
#endif /* CONFIG_HYPERLIGHT_SMP_TEST */

static void smp_send_ipi(unsigned int c, unsigned int vector)
{
	hyperlight_out32(PORT_SEND_IPI, (vector << 16) | c);
}

void ukplat_smp_sync(void)
{
	unsigned int me = ukplat_smp_idx();
	__u64 gen, online;
	unsigned long flags;
	unsigned int c;

	/* seq_cst: the page-table stores before it are visible to whoever
	 * reads this generation.
	 */
	gen = __atomic_add_fetch(&smp_gen, 1, __ATOMIC_SEQ_CST);
	smp_flush_local();
	smp_ack(me, gen);

	online = __atomic_load_n(&smp_online, __ATOMIC_SEQ_CST) &
		 ~(1ULL << me);
	if (!online)
		return;

	for (c = 0; c < MAXCPU; c++) {
		if (!(online & (1ULL << c)))
			continue;
		if (__atomic_load_n(&smp_cpu[c].ack, __ATOMIC_ACQUIRE) >= gen)
			continue;
		/* One IPI in flight per CPU: its handler clears the flag
		 * before it reads the generation, so it sees this one.  A
		 * nested sync from an interrupt here would see the flag
		 * set and wait on an IPI not yet sent; keep IRQs off.
		 */
		flags = uk_pal_save_irqf();
		if (!__atomic_exchange_n(&smp_cpu[c].pending, 1,
					 __ATOMIC_SEQ_CST))
			smp_send_ipi(c, SYNC_VECTOR);
		uk_pal_restore_irqf(flags);
	}

	for (c = 0; c < MAXCPU; c++) {
#if CONFIG_HYPERLIGHT_SMP_TEST
		__u64 t0 = smp_rdtsc();
#endif /* CONFIG_HYPERLIGHT_SMP_TEST */

		if (!(online & (1ULL << c)))
			continue;
		while (__atomic_load_n(&smp_cpu[c].ack, __ATOMIC_ACQUIRE) <
		       gen) {
			if (!(__atomic_load_n(&smp_online, __ATOMIC_SEQ_CST) &
			      (1ULL << c)))
				break;
			ukplat_smp_poll();
			__asm__ __volatile__("pause" ::: "memory");
#if CONFIG_HYPERLIGHT_SMP_TEST
			if (t0 && smp_rdtsc() - t0 > SMP_TEST_STALL) {
				t0 = 0;
				uk_pr_crit("smp: cpu%u waits for cpu%u: gen %lu ack %lu pending %u online 0x%lx\n",
					   me, c, (unsigned long)gen,
					   (unsigned long)smp_cpu[c].ack,
					   smp_cpu[c].pending,
					   (unsigned long)smp_online);
			}
#endif /* CONFIG_HYPERLIGHT_SMP_TEST */
		}
	}
}

static int smp_ipi_handler(void *data)
{
	struct uk_lcpu_except_irq_ctx *ctx = data;
	unsigned int me;

	if (uk_lcpu_except_irq_ctx_get_irq(ctx) != SYNC_IRQ)
		return UK_EVENT_NOT_HANDLED;

	me = ukplat_smp_idx();
	__atomic_store_n(&smp_cpu[me].pending, 0, __ATOMIC_SEQ_CST);
	ukplat_smp_poll();
	*(volatile __u32 *)XAPIC_EOI = 0;
	return UK_EVENT_HANDLED;
}

UK_EVENT_HANDLER(UK_LCPU_EXCEPT_EVENT_IRQ, smp_ipi_handler);

int uk_plat_native_except_send_ipi(__u64 id, __u32 irq)
{
	if (id >= MAXCPU || !(ukplat_smp_online() & (1ULL << id)) ||
	    irq > 255 - 32)
		return -1;
	smp_send_ipi((unsigned int)id, 32 + irq);
	return 0;
}

void __noreturn hl_smp_park(__u64 deadline_ns)
{
	unsigned int me = ukplat_smp_idx();
	volatile __u64 *ctl = hl_transport_ipi_control(me);

	UK_ASSERT(me != 0 && ctl);
	uk_lcpu_disable_irq();
	ctl[2] = deadline_ns;
	/* Not waited for from here: back through hl_smp_ap_main(), which
	 * sets the bit again before it reloads CR3.
	 */
	__atomic_fetch_and(&smp_online, ~(1ULL << me), __ATOMIC_SEQ_CST);
	hyperlight_out32(PORT_PARK_VCPU, 0);
	UK_BUG();
}

int hl_smp_aps_started;

/* ── Test-only AP bring-up ─────────────────────────────────────── */

#if CONFIG_HYPERLIGHT_SMP_TEST
#define AP_STACK_SIZE		(16 * 4096)

struct ap_job {
	hl_smp_fn_t fn;
	void *arg;
	void *vas;
	void *tls;
	__u32 started;
};

static struct ap_job ap_job[MAXCPU];
static __u8 ap_stack[MAXCPU][AP_STACK_SIZE] __align(64);

extern char hl_smp_ap_entry[], hl_smp_ap_resume[];

void __noreturn hl_smp_ap_main(__u64 id, __u64 arg __unused, __u64 resumed);

void __noreturn hl_smp_ap_main(__u64 id, __u64 arg __unused, __u64 resumed)
{
	struct ap_job *job = &ap_job[id];
	__u64 cr4, xcr0;
	int rc;

	UK_ASSERT(id == ukplat_smp_idx());
	if (!resumed) {
		rc = uk_lcpu_init(uk_pcpuvar_current_ptr_get(uk_lcpus));
		if (unlikely(rc))
			UK_CRASH("AP %lu init failed: %d\n",
				 (unsigned long)id, rc);
	}

	/* XSAVE, if the BSP enabled it before any AP started */
	xcr0 = __atomic_load_n(&g_xcr0, __ATOMIC_ACQUIRE);
	if (xcr0) {
		__asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
		__asm__ volatile("movq %0, %%cr4"
				 :: "r"(cr4 | UK_ARCH_X86_64_CR4_OSXSAVE));
		__asm__ volatile("xsetbv"
				 :: "a"((__u32)xcr0), "d"((__u32)(xcr0 >> 32)),
				    "c"(0));
	}

	/* Library code (e.g. the syscall shim) uses __thread variables */
	ukarch_tls_set(job->tls);

	__atomic_fetch_or(&smp_online, 1ULL << id, __ATOMIC_SEQ_CST);
	/* An IPI taken while parking left its flag set; with it set, no
	 * sync would ask this CPU again.  The poll below reads the
	 * generation after this store.
	 */
	__atomic_store_n(&smp_cpu[id].pending, 0, __ATOMIC_SEQ_CST);
#if CONFIG_LIBUKVMEM
	rc = uk_vas_set_active(job->vas);
#else
	rc = uk_paging_pt_set_active(job->vas);
#endif
	if (unlikely(rc))
		UK_CRASH("AP %lu cannot load its tables: %d\n",
			 (unsigned long)id, rc);
	/* The CR3 write above discarded everything: take what is current */
	ukplat_smp_poll();
	if (!resumed)
		__atomic_store_n(&job->started, 1, __ATOMIC_RELEASE);

	uk_lcpu_enable_irq();
	job->fn(job->arg, (int)resumed);
	hl_smp_park(0);
}

int hl_smp_start(unsigned int id, hl_smp_fn_t fn, void *arg)
{
	volatile __u64 *blk = hl_transport_start_block(id);

	if (ukplat_smp_idx() != 0 || id == 0 || id >= ukplat_smp_count() ||
	    !blk || ap_job[id].fn)
		return -1;

	if (!ap_job[id].tls) {
		ap_job[id].tls = uk_memalign(uk_alloc_get_default(),
					     ukarch_tls_area_align(),
					     ukarch_tls_area_size());
		if (!ap_job[id].tls)
			return -1;
		ukarch_tls_area_init(ap_job[id].tls);
	}
	ap_job[id].fn = fn;
	ap_job[id].arg = arg;
#if CONFIG_LIBUKVMEM
	ap_job[id].vas = uk_vas_get_active();
#else
	ap_job[id].vas = uk_paging_pt_get_active();
#endif
	uk_pcpuvar_lval(id, uk_pcpuvar_cpu_idx) = id;
	uk_pcpuvar_lval(id, uk_pcpuvar_cpu_id) = id;
	uk_pcpuvar_lval(id, uk_lcpus).state = UK_LCPU_STATE_INIT;

	__atomic_store_n(&hl_smp_aps_started, 1, __ATOMIC_RELAXED);
	blk[0] = (__u64)hl_smp_ap_entry;
	blk[1] = (__u64)hl_smp_ap_resume;
	blk[2] = (__u64)&ap_stack[id][AP_STACK_SIZE];
	blk[3] = 0;		/* GS base: set by the entry */
	blk[4] = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	hyperlight_out32(PORT_START_VCPU, id);

	while (!__atomic_load_n(&ap_job[id].started, __ATOMIC_ACQUIRE)) {
		ukplat_smp_poll();
		__asm__ __volatile__("pause" ::: "memory");
	}
	return 0;
}

int hl_smp_wake(unsigned int id)
{
	if (ukplat_smp_idx() != 0 || id == 0 || id >= ukplat_smp_count() ||
	    !__atomic_load_n(&ap_job[id].started, __ATOMIC_ACQUIRE))
		return -1;
	smp_send_ipi(id, SYNC_VECTOR);
	return 0;
}
#endif /* CONFIG_HYPERLIGHT_SMP_TEST */
