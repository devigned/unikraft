/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Translation synchronisation, PV IRQ dispatch, and AP lifecycle for
 * Hyperlight arm64 SMP partitions (<uk/plat/smp.h>).
 *
 * The host sets TPIDRRO_EL0 to each vCPU's index (0..N-1).  Because
 * arm64 broadcasts inner-shareable TLB invalidations in hardware,
 * ukplat_smp_sync() completes across all vCPUs with `dsb ish;
 * tlbi vmalle1is; dsb ish; isb` — zero IPIs and zero VM exits.
 *
 * Cross-CPU wakes and IPIs use MMIO port 111 (SendIpi) and per-vCPU
 * VcpuIpiControl bitmaps in the scratch transport arena:
 *   ctl[0]: send_mask (multicast 0xffff target bitmask)
 *   ctl[1]: pv_irq_pending (vectors 32..95, bit vec - 32)
 *   ctl[2]: park_deadline_ns
 *   ctl[3..5]: pv_irq_pending_ext[3] (vectors 96..255)
 */
#include <stddef.h>
#include <uk/alloc.h>
#include <uk/arch/tls.h>
#include <uk/arch/types.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/event.h>
#include <uk/intctlr.h>
#include <uk/intctlr/limits.h>
#include <uk/lcpu.h>
#include <uk/pcpuvar.h>
#include <uk/plat/common/sections.h>
#include <uk/plat/smp.h>
#include <uk/print.h>
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#include <uk/vmem/vma_types.h>
#endif
#if CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif
#if CONFIG_HYPERLIGHT_SMP_SCHED
#include <errno.h>
#include <uk/init.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/schedcoop.h>
#include <uk/thread.h>
#endif

#include <hyperlight/dispatch.h>
#include <hyperlight/mem.h>
#include <hyperlight/outb.h>
#include <hyperlight/setup.h>
#include <hyperlight/smp.h>
#include <hyperlight/time.h>
#include <hyperlight/transport.h>

#define PORT_START_VCPU		110
#define PORT_SEND_IPI		111
#define PORT_PARK_VCPU		112

#define WAKE_VECTOR		0xf3U
#define WAKE_EXT2_BIT		(WAKE_VECTOR - 224U)
#define ASYNC_COMPLETE_VECTOR	0xf4U
#define ASYNC_EXT2_BIT		(ASYNC_COMPLETE_VECTOR - 224U)

extern unsigned long sched_have_pending_events;

#define MAXCPU			CONFIG_UKPLAT_CPU_MAXCOUNT

static __u64 smp_online __align(8) = 1;	/* the BSP */

struct smp_flush_seq {
	__u64 seq;
} __align(64);
struct smp_flush_seq smp_full_flush_seq[MAXCPU];
UK_CTASSERT(sizeof(smp_full_flush_seq[0]) == 64);

UK_CTASSERT(MAXCPU <= 64);

/* Guest features: FEATURE_SMP (bit 0) for fresh boot, up to MAXCPU vCPUs. */
__asm__(
	".pushsection .note.hyperlight-features,\"\",%note\n"
	".balign 4\n"
	".long 11, 16, 2\n"
	".asciz \"Hyperlight\"\n"
	".balign 4\n"
	".quad 1\n"
	".long " STRINGIFY(CONFIG_UKPLAT_CPU_MAXCOUNT) ", 0\n"
	".popsection\n");

unsigned int ukplat_smp_idx(void)
{
	__u64 id;

	__asm__ __volatile__("mrs %0, tpidrro_el0" : "=r"(id));
	return (unsigned int)id;
}

unsigned int ukplat_smp_count(void)
{
	__u64 n = hl_scratch_num_vcpus();

	if (!n)
		return 1;
	return n < MAXCPU ? (unsigned int)n : MAXCPU;
}

__u64 ukplat_smp_online(void)
{
	return __atomic_load_n(&smp_online, __ATOMIC_ACQUIRE);
}

void ukplat_smp_poll_cpu(unsigned int me __unused)
{
}

void ukplat_smp_poll(void)
{
}

__u64 ukplat_smp_full_flush_seq(unsigned int cpu)
{
	if (unlikely(cpu >= MAXCPU))
		return 0;
	return __atomic_load_n(&smp_full_flush_seq[cpu].seq, __ATOMIC_SEQ_CST);
}

__u64 ukplat_smp_full_flush_leave_seq(unsigned int cpu)
{
	return ukplat_smp_full_flush_seq(cpu);
}

void ukplat_smp_note_local_full_flush(unsigned int cpu)
{
	if (likely(cpu < MAXCPU))
		__atomic_add_fetch(&smp_full_flush_seq[cpu].seq, 1,
				   __ATOMIC_SEQ_CST);
}

void ukplat_smp_flush_local(void)
{
	unsigned int me = ukplat_smp_idx();

	__asm__ __volatile__("dsb nshst\n\t"
			     "tlbi vmalle1\n\t"
			     "dsb nsh\n\t"
			     "isb"
			     ::: "memory");
	if (likely(me < MAXCPU))
		__atomic_add_fetch(&smp_full_flush_seq[me].seq, 1,
				   __ATOMIC_SEQ_CST);
}

#define SMP_TLBI_MAX_PAGES	64UL

void ukplat_smp_sync(void)
{
	unsigned int me = ukplat_smp_idx();

	__asm__ __volatile__("dsb ish\n\t"
			     "tlbi vmalle1is\n\t"
			     "dsb ish\n\t"
			     "isb"
			     ::: "memory");
	if (likely(me < MAXCPU))
		__atomic_add_fetch(&smp_full_flush_seq[me].seq, 1,
				   __ATOMIC_SEQ_CST);
}

void ukplat_smp_sync_range(__u64 cpumask, __vaddr_t va_start,
			   unsigned long nr_pages, int full_flush)
{
	unsigned int me = ukplat_smp_idx();
	int local_only = (me < 64) && ((cpumask & ~(1ULL << me)) == 0);

	if (!full_flush && nr_pages > 0 && nr_pages <= SMP_TLBI_MAX_PAGES &&
	    va_start != (__vaddr_t)-1) {
		if (local_only) {
			__asm__ __volatile__("dsb nshst" ::: "memory");
			for (unsigned long i = 0; i < nr_pages; i++) {
				__u64 pn = (va_start >> 12) + i;

				__asm__ __volatile__("tlbi vaae1, %x0"
						     :: "r"(pn) : "memory");
			}
			__asm__ __volatile__("dsb nsh\n\tisb" ::: "memory");
		} else {
			__asm__ __volatile__("dsb ishst" ::: "memory");
			for (unsigned long i = 0; i < nr_pages; i++) {
				__u64 pn = (va_start >> 12) + i;

				__asm__ __volatile__("tlbi vaae1is, %x0"
						     :: "r"(pn) : "memory");
			}
			__asm__ __volatile__("dsb ish\n\tisb" ::: "memory");
		}
		return;
	}

	if (local_only) {
		__asm__ __volatile__("dsb nshst\n\t"
				     "tlbi vmalle1\n\t"
				     "dsb nsh\n\t"
				     "isb"
				     ::: "memory");
		if (likely(me < MAXCPU))
			__atomic_add_fetch(&smp_full_flush_seq[me].seq, 1,
					   __ATOMIC_SEQ_CST);
	} else {
		ukplat_smp_sync();
	}
}

static void smp_send_ipi(unsigned int c, unsigned int vector)
{
	hyperlight_out32(PORT_SEND_IPI, (vector << 16) | c);
}

static int smp_irq_handler(void *data)
{
	struct uk_lcpu_except_irq_ctx *ctx = data;
	unsigned int me = ukplat_smp_idx();
	volatile __u64 *ctl = hl_transport_ipi_control(me);
	__u64 words[4] = { 0 };

	if (likely(ctl)) {
		words[0] = __atomic_exchange_n(&ctl[1], 0, __ATOMIC_ACQ_REL);
		words[1] = __atomic_exchange_n(&ctl[3], 0, __ATOMIC_ACQ_REL);
		words[2] = __atomic_exchange_n(&ctl[4], 0, __ATOMIC_ACQ_REL);
		words[3] = __atomic_exchange_n(&ctl[5], 0, __ATOMIC_ACQ_REL);
	}
	/* Clear the host's level-sensitive virtual IRQ line before ERET. */
	__asm__ __volatile__("hvc #0x484d" ::: "memory");
	if (unlikely(!ctl))
		return UK_EVENT_HANDLED;

	/* WAKE_VECTOR (0xf3) and fallback wake bit 0 exist to unpark a vCPU
	 * so its idle loop inspects its run queue; ASYNC_COMPLETE_VECTOR
	 * (0xf4) marks host async completions ready for CPU 0's poll.
	 */
	words[3] &= ~(1ULL << WAKE_EXT2_BIT);
	if (words[3] & (1ULL << ASYNC_EXT2_BIT)) {
		words[3] &= ~(1ULL << ASYNC_EXT2_BIT);
		__atomic_store_n(&hl_async_poll_pending, 1, __ATOMIC_SEQ_CST);
		__atomic_fetch_or(&sched_have_pending_events, 1,
				  __ATOMIC_SEQ_CST);
	}

	for (unsigned int w = 0; w < 4; w++) {
		__u64 bits = words[w];

		while (bits) {
			unsigned int b = (unsigned int)__builtin_ctzll(bits);
			unsigned int irq = w * 64 + b;

			bits &= bits - 1;
			if (irq < UK_INTCTLR_MAX_IRQ) {
				uk_lcpu_except_irq_ctx_set_irq(ctx, irq);
				uk_intctlr_irq_handle(ctx);
			}
		}
	}
	return UK_EVENT_HANDLED;
}

UK_EVENT_HANDLER(UK_LCPU_EXCEPT_EVENT_IRQ, smp_irq_handler);

int uk_plat_native_except_send_ipi(__u64 id, __u32 irq)
{
	if (id >= MAXCPU || !(ukplat_smp_online() & (1ULL << id)) ||
	    irq > 255 - 32)
		return -1;
	smp_send_ipi((unsigned int)id, 32 + irq);
	return 0;
}

void hl_bsp_park(__u64 deadline_ns)
{
	volatile __u64 *ctl = hl_transport_ipi_control(0);
	unsigned long flags;

	UK_ASSERT(ukplat_smp_idx() == 0);
	if (unlikely(!ctl))
		return;
	flags = uk_pal_save_irqf();
	if (__atomic_load_n(&hl_async_poll_pending, __ATOMIC_SEQ_CST) ||
	    __atomic_load_n(&sched_have_pending_events, __ATOMIC_SEQ_CST)) {
		uk_pal_restore_irqf(flags);
		return;
	}
	ctl[2] = deadline_ns;
	__atomic_fetch_and(&smp_online, ~1ULL, __ATOMIC_SEQ_CST);
	hyperlight_out32(PORT_PARK_VCPU, 0);
	__atomic_fetch_or(&smp_online, 1ULL, __ATOMIC_SEQ_CST);
	uk_pal_restore_irqf(flags);
}

void __noreturn hl_smp_park(__u64 deadline_ns)
{
	unsigned int me = ukplat_smp_idx();
	volatile __u64 *ctl = hl_transport_ipi_control(me);

	UK_ASSERT(me != 0 && ctl);
	uk_lcpu_disable_irq();
	ctl[2] = deadline_ns;
	__atomic_fetch_and(&smp_online, ~(1ULL << me), __ATOMIC_SEQ_CST);
	hyperlight_out32(PORT_PARK_VCPU, 0);
	UK_BUG();
}

int hl_smp_aps_started;

#if CONFIG_HYPERLIGHT_SMP_TEST || CONFIG_HYPERLIGHT_SMP_SCHED
extern char hl_smp_ap_entry[], hl_smp_ap_resume[];

void __noreturn hl_smp_ap_main(__u64 id, __u64 arg, __u64 resumed);

static inline __u64 read_ttbr0_root(void)
{
	__u64 val;

	__asm__ __volatile__("mrs %0, ttbr0_el1" : "=r"(val));
	return val & PTE_ADDR_MASK;
}

/* Pre-fault writable image pages (.tdata, .data, .uk_pcpuvar, .bss) on the
 * BSP before starting the first AP so arm64's break-before-make CoW remap
 * never invalidates a live kernel data page beneath a running peer.
 */
static void ap_prefault_writable_image(void)
{
	__uptr start = (__uptr)_tls_start != (__uptr)_etdata ?
		       (__uptr)_tls_start : (__uptr)_data;
	__uptr p = ALIGN_DOWN(start, __PAGE_SIZE);
	__uptr end = ALIGN_UP((__uptr)_end, __PAGE_SIZE);

	for (; p < end; p += __PAGE_SIZE) {
		__u8 tmp = *(volatile __u8 *)p;
		*(volatile __u8 *)p = tmp;
	}
	__asm__ __volatile__("dsb ish" ::: "memory");
}

static void ap_setup(__u64 id, __u64 resumed, void *vas, __uptr tlsp)
{
	__u64 entry_root = 0, active_root;
	int rc;

	UK_ASSERT(id == ukplat_smp_idx());
	if (resumed) {
		entry_root = read_ttbr0_root();
	} else {
		rc = uk_lcpu_init(uk_pcpuvar_current_ptr_get(uk_lcpus));
		if (unlikely(rc))
			UK_CRASH("AP %lu init failed: %d\n",
				 (unsigned long)id, rc);
	}

	uk_lcpu_tlsp_set(tlsp);
	__atomic_fetch_or(&smp_online, 1ULL << id, __ATOMIC_SEQ_CST);

#if CONFIG_LIBUKVMEM
	rc = uk_vas_set_active(vas);
#else
	rc = uk_paging_pt_set_active(vas);
#endif
	if (unlikely(rc))
		UK_CRASH("AP %lu cannot load its tables: %d\n",
			 (unsigned long)id, rc);

	active_root = read_ttbr0_root();
	if (unlikely(resumed && active_root != entry_root))
		UK_CRASH("AP %lu entry root 0x%lx != active 0x%lx\n",
			 (unsigned long)id, (unsigned long)entry_root,
			 (unsigned long)active_root);
}

static void *ap_current_vas(void)
{
#if CONFIG_LIBUKVMEM
	return uk_vas_get_active();
#else
	return uk_paging_pt_get_active();
#endif
}

static void ap_kick_off(unsigned int id, volatile __u64 *blk, void *stack_top)
{
	if (!__atomic_load_n(&hl_smp_aps_started, __ATOMIC_RELAXED)) {
		ap_prefault_writable_image();
		__atomic_store_n(&hl_smp_aps_started, 1, __ATOMIC_RELEASE);
	}

	uk_pcpuvar_lval(id, uk_pcpuvar_cpu_idx) = id;
	uk_pcpuvar_lval(id, uk_pcpuvar_cpu_id) = id;
	uk_pcpuvar_lval(id, uk_lcpus).state = UK_LCPU_STATE_INIT;

	blk[0] = (__u64)hl_smp_ap_entry;
	blk[1] = (__u64)hl_smp_ap_resume;
	blk[2] = (__u64)stack_top;
	blk[3] = (__u64)_uk_pcpuvar_base +
		 (__u64)id * (__u64)(__sz)_uk_pcpuvar_tmpl_size_ptr;
	blk[4] = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	hyperlight_out32(PORT_START_VCPU, id);
}
#endif /* CONFIG_HYPERLIGHT_SMP_TEST || CONFIG_HYPERLIGHT_SMP_SCHED */

extern unsigned long sched_have_pending_events;

#if CONFIG_HYPERLIGHT_SMP_SCHED
#define AP_BOOT_STACK_SIZE	(4 * 4096)

struct ap_cpu {
	struct uk_thread *idle;
	void *vas;
	__u64 saved_sp;
	__u32 started;
} __align(64);

static struct ap_cpu ap_cpu[MAXCPU];
static __u8 ap_boot_stack[MAXCPU][AP_BOOT_STACK_SIZE] __align(64);

void hl_smp_park_switch(__u64 *saved_sp, void *stack, __u64 deadline_ns);
void __noreturn hl_smp_park_return(__u64 saved_sp);

void __noreturn hl_smp_ap_main(__u64 id, __u64 arg __unused, __u64 resumed)
{
	struct ap_cpu *ap = &ap_cpu[id];
	struct uk_thread *idle = ap->idle;

	ap_setup(id, resumed, ap->vas, idle->tlsp);
	uk_lcpu_set_auxsp(idle->auxsp);
	if (resumed) {
		UK_ASSERT(uk_thread_current() == idle);
		hl_smp_park_return(ap->saved_sp);
	}

	uk_pcpuvar_current_set(__uk_sched_thread_current, idle);
	idle->oncpu = 1;
	__atomic_store_n(&ap->started, 1, __ATOMIC_RELEASE);
	uk_lcpu_enable_irq();
	ukarch_ctx_jump(&idle->ctx);
}

void ukplat_smp_idle(__nsec until)
{
	unsigned int me = ukplat_smp_idx();
	unsigned long flags;
	__nsec now;
	__u64 rel = 0;

	flags = uk_lcpu_save_irqf();
	if (until) {
		now = ukplat_monotonic_clock();
		if (until <= now) {
			uk_lcpu_restore_irqf(flags);
			return;
		}
		rel = until - now;
	}
	if (me == 0) {
		hl_bsp_park(rel);
		uk_lcpu_restore_irqf(flags);
		return;
	}
	UK_ASSERT(ap_cpu[me].idle == uk_thread_current());
	hl_smp_park_switch(&ap_cpu[me].saved_sp,
			   &ap_boot_stack[me][AP_BOOT_STACK_SIZE], rel);
	uk_lcpu_restore_irqf(flags);
}

void ukplat_smp_kick(unsigned int cpu)
{
	if (cpu == 0) {
		__atomic_fetch_or(&sched_have_pending_events, 1,
				  __ATOMIC_SEQ_CST);
		if (ukplat_smp_count() > 1 &&
		    __atomic_load_n(&uk_sched_cpu_parked[0], __ATOMIC_SEQ_CST))
			smp_send_ipi(0, WAKE_VECTOR);
		return;
	}
	if (cpu < MAXCPU && __atomic_load_n(&ap_cpu[cpu].started,
					    __ATOMIC_ACQUIRE))
		smp_send_ipi(cpu, WAKE_VECTOR);
}

static int hl_smp_sched_start(struct uk_init_ctx *ictx __unused)
{
	struct uk_sched *s = uk_sched_current();
	unsigned int id, n = ukplat_smp_count();
	volatile __u64 *blk;

#if CONFIG_LIBUKVMEM
	{
		__vaddr_t rsvd = (__vaddr_t)hl_scratch_base_gva();
		int rc = uk_vma_reserve_ex(uk_vas_get_active(), &rsvd,
					   (1UL << 48) - rsvd, 0, 0, "scratch");

		if (unlikely(rc && rc != -EEXIST))
			return rc;
	}
#endif
	if (n < 2)
		return 0;
	UK_ASSERT(s && ukplat_smp_idx() == 0);
	if (uk_sched_reaper_start(s))
		return -ENOMEM;
	if (hyperlight_ap_shutdown_init())
		return -ENOMEM;
	for (id = 1; id < n; id++) {
		blk = hl_transport_start_block(id);
		if (!blk)
			return -EINVAL;
		ap_cpu[id].idle = uk_schedcoop_idle_create(s, id);
		if (!ap_cpu[id].idle)
			return -ENOMEM;
		__atomic_store_n(&ap_cpu[id].vas, ap_current_vas(),
				 __ATOMIC_RELEASE);
		ap_kick_off(id, blk, &ap_boot_stack[id][AP_BOOT_STACK_SIZE]);
		while (!uk_sched_cpu_is_ready(id))
			__asm__ __volatile__("yield" ::: "memory");
	}
	uk_pr_info("smp: %u CPUs scheduling\n", n);
	return 0;
}
uk_late_initcall(hl_smp_sched_start, 0x0);

#else /* !CONFIG_HYPERLIGHT_SMP_SCHED */

void ukplat_smp_kick(unsigned int cpu)
{
	if (cpu == 0)
		__atomic_fetch_or(&sched_have_pending_events, 1,
				  __ATOMIC_SEQ_CST);
}

void ukplat_smp_idle(__nsec until __unused)
{
	UK_BUG();
}
#endif /* !CONFIG_HYPERLIGHT_SMP_SCHED */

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

void __noreturn hl_smp_ap_main(__u64 id, __u64 arg __unused, __u64 resumed)
{
	struct ap_job *job = &ap_job[id];

	ap_setup(id, resumed, job->vas, ukarch_tls_tlsp(job->tls));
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
	__atomic_store_n(&ap_job[id].vas, ap_current_vas(), __ATOMIC_RELEASE);
	ap_kick_off(id, blk, &ap_stack[id][AP_STACK_SIZE]);

	while (!__atomic_load_n(&ap_job[id].started, __ATOMIC_ACQUIRE))
		__asm__ __volatile__("yield" ::: "memory");
	return 0;
}

int hl_smp_wake(unsigned int id)
{
	if (ukplat_smp_idx() != 0 || id == 0 || id >= ukplat_smp_count() ||
	    !__atomic_load_n(&ap_job[id].started, __ATOMIC_ACQUIRE))
		return -1;
	smp_send_ipi(id, WAKE_VECTOR);
	return 0;
}
#endif /* CONFIG_HYPERLIGHT_SMP_TEST */

#if CONFIG_LIBUKPAGING && (CONFIG_HYPERLIGHT_SMP_SCHED || CONFIG_HYPERLIGHT_SMP_TEST)
static const struct uk_pagetable *ap_vas_pt(const void *vas)
{
	if (!vas)
		return NULL;
#if CONFIG_LIBUKVMEM
	return ((const struct uk_vas *)vas)->pt;
#else
	return (const struct uk_pagetable *)vas;
#endif
}
#endif

int ukplat_smp_pt_bound(const struct uk_pagetable *pt)
{
#if CONFIG_LIBUKPAGING && (CONFIG_HYPERLIGHT_SMP_SCHED || CONFIG_HYPERLIGHT_SMP_TEST)
	const struct uk_pagetable *ap_pt;
	unsigned int id;

	if (!pt)
		return 0;
	for (id = 1; id < MAXCPU; id++) {
		const void *vas;

#if CONFIG_HYPERLIGHT_SMP_SCHED
		vas = __atomic_load_n(&ap_cpu[id].vas, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&ap_cpu[id].started, __ATOMIC_ACQUIRE) &&
		    !vas)
			return 1;
#elif CONFIG_HYPERLIGHT_SMP_TEST
		vas = __atomic_load_n(&ap_job[id].vas, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&ap_job[id].started, __ATOMIC_ACQUIRE) &&
		    !vas)
			return 1;
#endif
		ap_pt = ap_vas_pt(vas);
		if (ap_pt && (ap_pt == pt || ap_pt->pt_pbase == pt->pt_pbase))
			return 1;
	}
#else
	(void)pt;
#endif
	return 0;
}
