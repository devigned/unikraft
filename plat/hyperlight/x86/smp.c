/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Translation synchronisation across the vCPUs of a Hyperlight SMP
 * partition (<uk/plat/smp.h>), AP start, park and wake for the
 * scheduler (HYPERLIGHT_SMP_SCHED), and the test-only AP bring-up.
 *
 * The host loads IA32_TSC_AUX with the vCPU index; RDTSCP reads it in
 * any context.  An AP leaves the guest only by parking (port 112) and
 * comes back at its resume entry; it is "online" here in between.
 *
 * ukplat_smp_sync() advances a generation and waits until every other
 * online CPU has acknowledged it.  A CPU acknowledges a generation after
 * it has read it and flushed its local TLB, so it then sees every
 * page-table store made before the generation was advanced.  CPUs that
 * run with interrupts on are asked with an IPI; those spinning with
 * interrupts off acknowledge in ukplat_smp_poll().  A CPU that parks
 * clears its online bit and so is not waited for; on return in
 * smp_entry.S it clears any stale IPI flag, sets its online bit, reads
 * smp_gen, and flushes its local TLB (including PGE globals) before C
 * code runs, so it misses nothing.
 */
#include <stddef.h>
#include <uk/alloc.h>
#include <uk/arch/tls.h>
#include <uk/arch/types.h>
#include <uk/arch/x86_64.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/event.h>
#include <uk/isr/string.h>
#include <uk/lcpu.h>
#include <uk/pcpuvar.h>
#include <uk/plat/smp.h>
#include <uk/print.h>
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#endif
#if CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif
#if CONFIG_LIBUKBOOT
#include <uk/init.h>
#endif
#if CONFIG_HYPERLIGHT_SMP_SCHED
#include <errno.h>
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
#define IPI_MULTICAST		0xffffU

#define SYNC_VECTOR		0xf2
#define SYNC_IRQ		(SYNC_VECTOR - 32)
#define WAKE_VECTOR		0xf3
#define WAKE_IRQ		(WAKE_VECTOR - 32)
#define ASYNC_COMPLETE_VECTOR	0xf4
#define ASYNC_COMPLETE_IRQ	(ASYNC_COMPLETE_VECTOR - 32)

#define XAPIC_EOI		0xfee000b0UL
#define CR4_PGE			((unsigned long)HL_X86_CR4_PGE)

#define MAXCPU			CONFIG_UKPLAT_CPU_MAXCOUNT

struct smp_cpu {
	__u64 ack;		/* last generation this CPU has taken */
	__u32 pending;		/* a sync IPI is on its way */
} __align(HL_SMP_CPU_SIZE);

/* Shared with x86/smp_entry.S for pre-C warm-entry enrollment */
__u64 smp_gen __align(8);
__u64 smp_online __align(8) = 1;	/* the BSP */
struct smp_cpu smp_cpu[MAXCPU];

struct smp_flush_seq {
	__u64 seq;
	__u64 inflight;
} __align(64);
struct smp_flush_seq smp_full_flush_seq[MAXCPU];
UK_CTASSERT(__offsetof(struct smp_flush_seq, seq) == 0);
UK_CTASSERT(sizeof(smp_full_flush_seq[0]) == 64);

#define SMP_INVLPG_MAX_PAGES	32UL
static uk_smp_lock_t smp_sync_lock = UK_SMP_LOCK_INITIALIZER();
static __u64 smp_range_gen;
static __vaddr_t smp_range_va;
static unsigned long smp_range_pages;
static __u8 smp_force_full[MAXCPU];

/* ── Paravirtual KVM & Hyper-V / MSHV enlightenment state ──────── */

#define KVM_CPUID_SIG_EBX		0x4b4d564bU /* "KVMK" */
#define KVM_CPUID_SIG_ECX		0x564b4d56U /* "VMKV" */
#define KVM_CPUID_SIG_EDX		0x0000004dU /* "M\0\0\0" */
#define KVM_FEATURE_STEAL_TIME		(1U << 5)
#define KVM_FEATURE_PV_SCHED_YIELD	(1U << 13)
#define MSR_KVM_STEAL_TIME		0x4b564d03U
#define KVM_VCPU_PREEMPTED		(1U << 0)
#define KVM_HC_SCHED_YIELD		11UL

#define HV_CPUID_SIG_EBX		0x7263694dU /* "Micr" */
#define HV_CPUID_SIG_ECX		0x666f736fU /* "osof" */
#define HV_CPUID_SIG_EDX		0x76482074U /* "t Hv" */
#define HV_CPUID_INTERFACE_EAX		0x31237648U /* "Hv#1" */
#define HV_MSR_HYPERCALL_AVAILABLE	(1U << 5)
#define HV_RECOMMEND_REMOTE_TLB_FLUSH_HYPERCALLS (1U << 2)
#define HV_X64_MSR_GUEST_OS_ID		0x40000000U
#define HV_X64_MSR_HYPERCALL		0x40000001U
#define HV_GUEST_OS_ID_UNIKRAFT		0x8001000000000000ULL
#define HVCALL_FLUSH_VA_SPACE		0x0002ULL
#define HVCALL_FLUSH_VA_LIST		0x0003ULL
#define HVCALL_NOTIFY_LONG_SPIN_WAIT	0x0008ULL
#define HV_HYPERCALL_FAST_BIT		0x00010000ULL
#define HV_FLUSH_ALL_VA_SPACES		0x00000002ULL
#define HV_TLB_FLUSH_MAX_PAGES		64UL

struct kvm_steal_time {
	__u64 steal;
	__u32 version;
	__u32 flags;
	__u8  preempted;
	__u8  u8_pad[3];
	__u32 pad[11];
} __align(64);

struct hv_tlb_flush {
	__u64 address_space;
	__u64 flags;
	__u64 processor_mask;
	__u64 gva_list[1];
};

UK_CTASSERT(sizeof(struct kvm_steal_time) == 64);

static struct kvm_steal_time *kvm_steal;
static __u64 kvm_steal_gpa;
static __u8 kvm_pv_yield;
static __u8 smp_cpu_is_amd;

static void *hv_hypercall_va;
static __u64 hv_spin_mask;
static __u8 hv_spin_shift;
static __u8 hv_hypercall_ready;
static __u8 hv_tlb_flush_ready;
static struct hv_tlb_flush *hv_flush_va[MAXCPU];
static __u64 hv_flush_gpa[MAXCPU];
static __u8 smp_pv_probed;

extern const char smp_wrmsr_insn[], smp_wrmsr_fixup[];
extern const char smp_rdmsr_insn[], smp_rdmsr_fixup[];

static int smp_msr_gp_handler(void *data)
{
	struct uk_lcpu_except_err_ctx *ctx = data;
	struct uk_lcpu_regs *regs = uk_lcpu_except_err_ctx_get_regs(ctx);
	__u64 rip = uk_lcpu_regs_get(regs, RIP);

	if (rip == (__u64)smp_wrmsr_insn) {
		uk_lcpu_regs_set(regs, RAX, -1ULL);
		uk_lcpu_regs_set(regs, RIP, (__u64)smp_wrmsr_fixup);
		return UK_EVENT_HANDLED;
	}
	if (rip == (__u64)smp_rdmsr_insn) {
		uk_lcpu_regs_set(regs, RAX, -1ULL);
		uk_lcpu_regs_set(regs, RIP, (__u64)smp_rdmsr_fixup);
		return UK_EVENT_HANDLED;
	}
	return UK_EVENT_NOT_HANDLED;
}

UK_EVENT_HANDLER_PRIO(UK_LCPU_X86_64_EXCEPT_EVENT_ERR_GP_FAULT,
		      smp_msr_gp_handler, UK_PRIO_EARLIEST);

/* Single out-of-line assembly definitions so IPA cloning under -O3/LTO can
 * never duplicate the global RIP-matched exception fixup labels.
 */
__asm__(
	".pushsection .text\n"
	".balign 16\n"
	"smp_wrmsr_safe:\n"
	"\tmovl %edi, %ecx\n"
	"\tmovl %esi, %eax\n"
	"\tmovq %rsi, %rdx\n"
	"\tshrq $32, %rdx\n"
	".global smp_wrmsr_insn\n"
	"smp_wrmsr_insn:\n"
	"\twrmsr\n"
	"\txorl %eax, %eax\n"
	".global smp_wrmsr_fixup\n"
	"smp_wrmsr_fixup:\n"
	"\tret\n"
	".balign 16\n"
	"smp_rdmsr_safe:\n"
	"\tmovl %edi, %ecx\n"
	".global smp_rdmsr_insn\n"
	"smp_rdmsr_insn:\n"
	"\trdmsr\n"
	"\tshlq $32, %rdx\n"
	"\torq %rax, %rdx\n"
	"\tmovq %rdx, (%rsi)\n"
	"\txorl %eax, %eax\n"
	".global smp_rdmsr_fixup\n"
	"smp_rdmsr_fixup:\n"
	"\tret\n"
	".popsection\n");
extern int smp_wrmsr_safe(__u32 msr, __u64 val);
extern int smp_rdmsr_safe(__u32 msr, __u64 *out);

static inline void smp_cpuid(__u32 leaf, __u32 *eax, __u32 *ebx,
			     __u32 *ecx, __u32 *edx)
{
	__asm__ __volatile__("cpuid"
			     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
			     : "a"(leaf), "c"(0));
}

static __u32 smp_find_hv_leaf(__u32 sig_b, __u32 sig_c, __u32 sig_d,
			      __u32 *max_leaf)
{
	__u32 base, a, b, c, d;

	for (base = 0x40000000U; base < 0x40010000U; base += 0x100U) {
		smp_cpuid(base, &a, &b, &c, &d);
		if (b == sig_b && c == sig_c && d == sig_d && a >= base + 1) {
			*max_leaf = a;
			return base;
		}
	}
	return 0;
}

/* Switch one 4 KiB scratch alias page at @gva from RW+NX to R+X (W^X) in
 * Stage-1 page tables, clearing NX on its upper table descriptors if set.
 */
static int smp_make_scratch_rx(__u64 gva)
{
	__u64 cr3, table, entry;
	int shift;

	__asm__ __volatile__("mov %%cr3, %0" : "=r"(cr3));
	table = cr3 & ~0xfffULL;
	for (shift = 39; shift > 12; shift -= 9) {
		__u64 idx = (gva >> shift) & 0x1ffULL;
		volatile __u64 *ptep = (volatile __u64 *)
			(table + HL_SCRATCH_GVA_MINUS_GPA + idx * 8);

		entry = *ptep;
		if (!(entry & PTE_PRESENT) ||
		    (entry & UK_ARCH_X86_64_PTE_PSE))
			return -1;
		if (entry & (UK_ARCH_X86_64_PTE_NX | UK_ARCH_X86_64_PTE_US)) {
			entry &= ~(UK_ARCH_X86_64_PTE_NX |
				   UK_ARCH_X86_64_PTE_US);
			*ptep = entry;
		}
		table = entry & PTE_ADDR_MASK;
	}
	{
		__u64 idx = (gva >> 12) & 0x1ffULL;
		volatile __u64 *ptep = (volatile __u64 *)
			(table + HL_SCRATCH_GVA_MINUS_GPA + idx * 8);

		entry = *ptep;
		if (!(entry & PTE_PRESENT))
			return -1;
		entry &= ~(UK_ARCH_X86_64_PTE_RW | UK_ARCH_X86_64_PTE_NX |
			   UK_ARCH_X86_64_PTE_US);
		*ptep = entry;
	}
	__asm__ __volatile__("invlpg (%0)" :: "r"(gva) : "memory");
	return 0;
}

static inline void kvm_sched_yield(unsigned int dest_cpu)
{
	unsigned long nr = KVM_HC_SCHED_YIELD;

	if (smp_cpu_is_amd)
		__asm__ __volatile__("vmmcall"
				     : "+a"(nr)
				     : "b"((unsigned long)dest_cpu)
				     : "rcx", "memory");
	else
		__asm__ __volatile__("vmcall"
				     : "+a"(nr)
				     : "b"((unsigned long)dest_cpu)
				     : "rcx", "memory");
}

static inline __u64 hv_do_hypercall(__u64 control, __u64 input, __u64 output)
{
	register __u64 r8 __asm__("r8") = output;
	__u64 status;

	__asm__ __volatile__("call *%4"
			     : "=a"(status), "+c"(control), "+d"(input),
			       "+r"(r8)
			     : "r"(hv_hypercall_va)
			     : "r9", "r10", "r11", "memory", "cc");
	return status;
}

static void smp_pv_init_once(void)
{
	unsigned int n = ukplat_smp_count();
	__u32 a, b, c, d, base, max_leaf = 0;

	if (__atomic_load_n(&smp_pv_probed, __ATOMIC_ACQUIRE))
		return;
	__atomic_store_n(&smp_pv_probed, 1, __ATOMIC_RELEASE);
	if (n <= 1)
		return;

	smp_cpuid(0, &a, &b, &c, &d);
	if (b == 0x68747541U && d == 0x69746e65U && c == 0x444d4163U)
		smp_cpu_is_amd = 1;

	base = smp_find_hv_leaf(KVM_CPUID_SIG_EBX, KVM_CPUID_SIG_ECX,
				KVM_CPUID_SIG_EDX, &max_leaf);
	if (base) {
		smp_cpuid(base + 1, &a, &b, &c, &d);
		if (a & KVM_FEATURE_STEAL_TIME) {
			__u64 pages = DIV_ROUND_UP(
				(__u64)MAXCPU * sizeof(struct kvm_steal_time),
				HL_PAGE_SIZE);
			__u64 gpa = hl_scratch_alloc_pages(pages);
			void *va = (void *)(gpa + HL_SCRATCH_GVA_MINUS_GPA);

			memset_isr(va, 0, pages * HL_PAGE_SIZE);
			if (smp_wrmsr_safe(MSR_KVM_STEAL_TIME, gpa | 1ULL) == 0) {
				kvm_steal_gpa = gpa;
				__atomic_store_n(&kvm_steal,
						 (struct kvm_steal_time *)va,
						 __ATOMIC_RELEASE);
			}
		}
		if (a & KVM_FEATURE_PV_SCHED_YIELD)
			__atomic_store_n(&kvm_pv_yield, 1, __ATOMIC_RELEASE);
		return;
	}

	base = smp_find_hv_leaf(HV_CPUID_SIG_EBX, HV_CPUID_SIG_ECX,
				HV_CPUID_SIG_EDX, &max_leaf);
	if (base && max_leaf >= base + 3) {
		smp_cpuid(base + 1, &a, &b, &c, &d);
		if (a != HV_CPUID_INTERFACE_EAX)
			return;
		smp_cpuid(base + 3, &a, &b, &c, &d);
		if (a & HV_MSR_HYPERCALL_AVAILABLE) {
			/* Safe fallback stub: movq $-1, %rax; ret; int3... */
			static const __u8 stub[8] = {
				0x48, 0xc7, 0xc0, 0xff, 0xff, 0xff, 0xff, 0xc3
			};
			__u64 spin_mask = 0;
			__u8 spin_shift = 0;
			int want_tlb = 0;
			__u64 hc_gpa, hc_gva, orig = 0;
			unsigned int i;

			if (max_leaf >= base + 4) {
				__u32 a4, b4, c4, d4;

				smp_cpuid(base + 4, &a4, &b4, &c4, &d4);
				if (n <= 64)
					want_tlb = (a4 &
						HV_RECOMMEND_REMOTE_TLB_FLUSH_HYPERCALLS) != 0;
				if (b4 != 0xffffffffU) {
					__u64 stride = (b4 <= 4096U) ? 4096ULL :
						(1ULL << (32 - __builtin_clz(b4 - 1U)));

					spin_mask = stride - 1ULL;
					spin_shift = (__u8)__builtin_ctzll(stride);
				}
			}
			hc_gpa = hl_scratch_alloc_pages(want_tlb ? (1 + n) : 1);
			hc_gva = hc_gpa + HL_SCRATCH_GVA_MINUS_GPA;

			memset_isr((void *)hc_gva, 0xcc, HL_PAGE_SIZE);
			memcpy_isr((void *)hc_gva, stub, sizeof(stub));
			if (want_tlb) {
				for (i = 0; i < n; i++) {
					__u64 fgpa = hc_gpa +
						(__u64)(i + 1) * HL_PAGE_SIZE;
					void *fva = (void *)(fgpa +
						HL_SCRATCH_GVA_MINUS_GPA);

					memset_isr(fva, 0, HL_PAGE_SIZE);
					hv_flush_gpa[i] = fgpa;
					hv_flush_va[i] =
						(struct hv_tlb_flush *)fva;
				}
			}
			if (smp_make_scratch_rx(hc_gva) == 0 &&
			    smp_wrmsr_safe(HV_X64_MSR_GUEST_OS_ID,
					   HV_GUEST_OS_ID_UNIKRAFT) == 0 &&
			    smp_rdmsr_safe(HV_X64_MSR_HYPERCALL, &orig) == 0 &&
			    smp_wrmsr_safe(HV_X64_MSR_HYPERCALL,
					   (orig & 0xffeULL) |
					   (hc_gpa & ~0xfffULL) | 1ULL) == 0) {
				smp_cpuid(0, &a, &b, &c, &d);
				if (*(const volatile __u32 *)hc_gva !=
				    0xffc0c748U) {
					hv_hypercall_va = (void *)hc_gva;
					hv_spin_mask = spin_mask;
					hv_spin_shift = spin_shift;
					__atomic_store_n(&hv_hypercall_ready, 1,
							 __ATOMIC_RELEASE);
					if (want_tlb)
						__atomic_store_n(
							&hv_tlb_flush_ready, 1,
							__ATOMIC_RELEASE);
				}
			}
		}
	}
}

#if CONFIG_LIBUKBOOT
static int hl_smp_pv_init(struct uk_init_ctx *ictx __unused)
{
	if (ukplat_smp_idx() == 0)
		smp_pv_init_once();
	return 0;
}
uk_plat_initcall(hl_smp_pv_init, 0x0);
#endif

void ukplat_smp_spin_hint(unsigned int me, unsigned long spins)
{
	if (__atomic_load_n(&hv_hypercall_ready, __ATOMIC_ACQUIRE)) {
		__u64 mask = hv_spin_mask;

		if (mask != 0 && spins != 0 && (spins & mask) == 0) {
			unsigned long count = spins >> hv_spin_shift;

			if (unlikely(count > 0xffffffffUL))
				count = 0xffffffffUL;
			(void)hv_do_hypercall(HVCALL_NOTIFY_LONG_SPIN_WAIT |
					      HV_HYPERCALL_FAST_BIT,
					      (__u64)(__u32)count, 0);
		}
		return;
	}
	if (__atomic_load_n(&kvm_pv_yield, __ATOMIC_ACQUIRE)) {
		struct kvm_steal_time *st =
			__atomic_load_n(&kvm_steal, __ATOMIC_ACQUIRE);
		unsigned int n = ukplat_smp_count();

		if (st && n > 1) {
			__u64 online = __atomic_load_n(&smp_online,
						       __ATOMIC_RELAXED);
			unsigned int start = (unsigned int)((spins >> 8) % n);
			unsigned int i;

			for (i = 0; i < n; i++) {
				unsigned int c = (start + i) % n;

				if (c == me || !(online & (1ULL << c)))
					continue;
				if (__atomic_load_n(&st[c].preempted,
						    __ATOMIC_RELAXED) &
				    KVM_VCPU_PREEMPTED) {
					kvm_sched_yield(c);
					break;
				}
			}
		}
	}
}

UK_CTASSERT(MAXCPU <= 64);
UK_CTASSERT(sizeof(smp_cpu[0]) == HL_SMP_CPU_SIZE);
UK_CTASSERT(offsetof(struct smp_cpu, pending) == HL_SMP_CPU_PENDING_OFF);
UK_CTASSERT(sizeof(smp_cpu[0].pending) == 4);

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
	__u64 n = hl_scratch_num_vcpus();

	if (!n)
		return 1;
	return n < MAXCPU ? (unsigned int)n : MAXCPU;
}

__u64 ukplat_smp_online(void)
{
	return __atomic_load_n(&smp_online, __ATOMIC_ACQUIRE);
}

__u64 ukplat_smp_full_flush_seq(unsigned int cpu)
{
	if (unlikely(cpu >= MAXCPU))
		return 0;
	return __atomic_load_n(&smp_full_flush_seq[cpu].seq, __ATOMIC_SEQ_CST);
}

__u64 ukplat_smp_full_flush_leave_seq(unsigned int cpu)
{
	__u64 s1, inf, s2;

	if (unlikely(cpu >= MAXCPU))
		return 0;
	do {
		s1 = __atomic_load_n(&smp_full_flush_seq[cpu].seq,
				     __ATOMIC_SEQ_CST);
		inf = __atomic_load_n(&smp_full_flush_seq[cpu].inflight,
				      __ATOMIC_SEQ_CST);
		s2 = __atomic_load_n(&smp_full_flush_seq[cpu].seq,
				     __ATOMIC_SEQ_CST);
	} while (unlikely(s1 != s2));
	return s2 + inf;
}

void ukplat_smp_note_local_full_flush(unsigned int cpu)
{
	if (likely(cpu < MAXCPU))
		__atomic_add_fetch(&smp_full_flush_seq[cpu].seq, 1,
				   __ATOMIC_SEQ_CST);
}

/* Discard this CPU's translations and paging-structure caches.  Both
 * writes are serialising, so they are also full barriers.
 */
static void smp_flush_local(void)
{
	unsigned int me = ukplat_smp_idx();
	unsigned long r;

	__asm__ __volatile__("mov %%cr4, %0" : "=r"(r));
	if (r & CR4_PGE) {
		__asm__ __volatile__("mov %0, %%cr4"
				     : : "r"(r & ~CR4_PGE) : "memory");
		__asm__ __volatile__("mov %0, %%cr4" : : "r"(r) : "memory");
		if (likely(me < MAXCPU))
			__atomic_add_fetch(&smp_full_flush_seq[me].seq, 1,
					   __ATOMIC_SEQ_CST);
		return;
	}
	__asm__ __volatile__("mov %%cr3, %0\n\tmov %0, %%cr3"
			     : "=r"(r) : : "memory");
	if (likely(me < MAXCPU))
		__atomic_add_fetch(&smp_full_flush_seq[me].seq, 1,
				   __ATOMIC_SEQ_CST);
}

void ukplat_smp_flush_local(void)
{
	smp_flush_local();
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

static inline void smp_flush_range_local(__vaddr_t va, unsigned long npages)
{
	for (unsigned long i = 0; i < npages; i++) {
		__vaddr_t cur = va + (i << 12);

		__asm__ __volatile__("invlpg (%0)" :: "r"(cur) : "memory");
	}
}

void ukplat_smp_poll_cpu(unsigned int me)
{
	__u64 gen = __atomic_load_n(&smp_gen, __ATOMIC_SEQ_CST);
	__u64 ack = __atomic_load_n(&smp_cpu[me].ack, __ATOMIC_RELAXED);

	if (likely(ack >= gen))
		return;

	if (!__atomic_load_n(&smp_force_full[me], __ATOMIC_RELAXED) &&
	    gen - ack == 1 &&
	    __atomic_load_n(&smp_range_gen, __ATOMIC_ACQUIRE) == gen) {
		__vaddr_t va = __atomic_load_n(&smp_range_va, __ATOMIC_RELAXED);
		unsigned long np = __atomic_load_n(&smp_range_pages,
						   __ATOMIC_RELAXED);

		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (np > 0 && np <= SMP_INVLPG_MAX_PAGES &&
		    __atomic_load_n(&smp_gen, __ATOMIC_ACQUIRE) == gen) {
			smp_flush_range_local(va, np);
			smp_ack(me, gen);
			return;
		}
	}

	__atomic_store_n(&smp_force_full[me], 0, __ATOMIC_RELAXED);
	smp_flush_local();
	smp_ack(me, gen);
}

void ukplat_smp_poll(void)
{
	ukplat_smp_poll_cpu(ukplat_smp_idx());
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

static void smp_send_ipi_mask(unsigned int me, __u64 mask, unsigned int last,
			      unsigned int vector)
{
	volatile __u64 *ctl;
	unsigned int c;

	if (!(mask & (mask - 1))) {
		smp_send_ipi(last, vector);
		return;
	}
	ctl = hl_transport_ipi_control(me);
	if (likely(ctl)) {
		ctl[0] = mask;
		__asm__ __volatile__("" ::: "memory");
		hyperlight_out32(PORT_SEND_IPI,
				 (vector << 16) | IPI_MULTICAST);
		return;
	}
	for (c = 0; c < MAXCPU; c++)
		if (mask & (1ULL << c))
			smp_send_ipi(c, vector);
}

void ukplat_smp_sync_range(__u64 cpumask, __vaddr_t va_start,
			   unsigned long nr_pages, int full_flush)
{
	unsigned int me = ukplat_smp_idx();
	int can_range = !full_flush && nr_pages > 0 &&
			nr_pages <= SMP_INVLPG_MAX_PAGES &&
			va_start != (__vaddr_t)-1;
	unsigned int n = ukplat_smp_count();
	__u64 valid_vp_mask = (n >= 64) ? ~0ULL : ((1ULL << n) - 1ULL);
	__u64 target_mask = (cpumask & valid_vp_mask) &
			    ((me < 64) ? ~(1ULL << me) : ~0ULL);
	__u64 gen, online, mask;
	unsigned long flags;
	unsigned int c, last;

	if (can_range)
		smp_flush_range_local(va_start, nr_pages);
	else
		smp_flush_local();

	if (!target_mask)
		return;

	if (__atomic_load_n(&hv_tlb_flush_ready, __ATOMIC_ACQUIRE) &&
	    n <= 64 && me < n && hv_flush_va[me]) {
		int can_hv_range = !full_flush && nr_pages > 0 &&
				   nr_pages <= HV_TLB_FLUSH_MAX_PAGES &&
				   va_start != (__vaddr_t)-1;
		unsigned long hv_flags = uk_pal_save_irqf();
		struct hv_tlb_flush *fl = hv_flush_va[me];
		__u64 status;
		int ok;

		fl->address_space = 0;
		fl->flags = HV_FLUSH_ALL_VA_SPACES;
		fl->processor_mask = target_mask;
		if (can_hv_range) {
			fl->gva_list[0] = (va_start & ~0xfffULL) |
					  ((nr_pages - 1) & 0xfffULL);
			status = hv_do_hypercall(HVCALL_FLUSH_VA_LIST |
						 (1ULL << 32),
						 hv_flush_gpa[me], 0);
			ok = ((status & 0xffffULL) == 0 &&
			      ((status >> 32) & 0xfffULL) == 1);
		} else {
			__u64 rem = target_mask;

			while (rem) {
				unsigned int tc = __builtin_ctzll(rem);

				rem &= rem - 1;
				if (tc < MAXCPU)
					__atomic_add_fetch(
						&smp_full_flush_seq[tc].inflight,
						1, __ATOMIC_SEQ_CST);
			}
			status = hv_do_hypercall(HVCALL_FLUSH_VA_SPACE,
						 hv_flush_gpa[me], 0);
			ok = ((status & 0xffffULL) == 0);
			rem = target_mask;
			while (rem) {
				unsigned int tc = __builtin_ctzll(rem);

				rem &= rem - 1;
				if (tc < MAXCPU) {
					if (likely(ok))
						__atomic_add_fetch(
							&smp_full_flush_seq[tc].seq,
							1, __ATOMIC_SEQ_CST);
					__atomic_sub_fetch(
						&smp_full_flush_seq[tc].inflight,
						1, __ATOMIC_SEQ_CST);
				}
			}
		}
		uk_pal_restore_irqf(hv_flags);
		if (likely(ok))
			return;
	}

	flags = uk_smp_lock(&smp_sync_lock);
	if (can_range) {
		__atomic_store_n(&smp_range_va, va_start, __ATOMIC_RELAXED);
		__atomic_store_n(&smp_range_pages, nr_pages, __ATOMIC_RELAXED);
		__atomic_store_n(&smp_range_gen, smp_gen + 1, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&smp_range_pages, 0, __ATOMIC_RELAXED);
	}

	/* Symmetric Dekker SEQ_CST order against rejoiners: publish smp_gen
	 * before loading smp_online so any rejoining target either observes
	 * the new generation in ukplat_smp_poll() or appears in @online.
	 */
	gen = __atomic_add_fetch(&smp_gen, 1, __ATOMIC_SEQ_CST);
	smp_ack(me, gen);

	online = __atomic_load_n(&smp_online, __ATOMIC_SEQ_CST) & target_mask;
	if (!online) {
		uk_smp_unlock(&smp_sync_lock, flags);
		return;
	}

	mask = 0;
	last = 0;
	for (c = 0; c < MAXCPU; c++) {
		if (!(online & (1ULL << c)))
			continue;
		if (__atomic_load_n(&smp_cpu[c].ack, __ATOMIC_ACQUIRE) >= gen)
			continue;
		if (!__atomic_exchange_n(&smp_cpu[c].pending, 1,
					 __ATOMIC_SEQ_CST)) {
			mask |= 1ULL << c;
			last = c;
		}
	}
	if (mask)
		smp_send_ipi_mask(me, mask, last, SYNC_VECTOR);

	for (c = 0; c < MAXCPU; c++) {
		unsigned int spins = 0;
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
			ukplat_smp_poll_cpu(me);
			__asm__ __volatile__("pause" ::: "memory");
			if (unlikely((++spins & 0x3fU) == 0) &&
			    __atomic_load_n(&kvm_pv_yield, __ATOMIC_RELAXED) &&
			    kvm_steal &&
			    (__atomic_load_n(&kvm_steal[c].preempted,
					     __ATOMIC_RELAXED) &
			     KVM_VCPU_PREEMPTED))
				kvm_sched_yield(c);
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
	uk_smp_unlock(&smp_sync_lock, flags);
}

void ukplat_smp_sync(void)
{
	ukplat_smp_sync_range(~0ULL, (__vaddr_t)-1, 0, 1);
}

void hl_smp_notify_virtq(void)
{
	unsigned int me = ukplat_smp_idx();
	__u64 bit = (me < 64) ? (1ULL << me) : 0;
	unsigned long flags = uk_pal_save_irqf();
	__u64 prev = bit ?
		__atomic_fetch_and(&smp_online, ~bit, __ATOMIC_SEQ_CST) : 0;

	hyperlight_out32(HYPERLIGHT_PORT_VIRTQ_NOTIFY, 0);
	if (prev & bit) {
		__atomic_store_n(&smp_force_full[me], 1, __ATOMIC_RELAXED);
		__atomic_fetch_or(&smp_online, bit, __ATOMIC_SEQ_CST);
		ukplat_smp_poll_cpu(me);
	}
	uk_pal_restore_irqf(flags);
}

extern unsigned long sched_have_pending_events;

static int smp_ipi_handler(void *data)
{
	struct uk_lcpu_except_irq_ctx *ctx = data;
	unsigned int me;
	unsigned long irq = uk_lcpu_except_irq_ctx_get_irq(ctx);

	/* A wake only brings a parked CPU back (ukplat_smp_idle()); its
	 * idle thread then looks at the run queue.
	 */
	if (irq == WAKE_IRQ) {
		*(volatile __u32 *)XAPIC_EOI = 0;
		return UK_EVENT_HANDLED;
	}
	if (irq == ASYNC_COMPLETE_IRQ) {
		__atomic_store_n(&hl_async_poll_pending, 1, __ATOMIC_SEQ_CST);
		__atomic_fetch_or(&sched_have_pending_events, 1,
				  __ATOMIC_SEQ_CST);
		*(volatile __u32 *)XAPIC_EOI = 0;
		return UK_EVENT_HANDLED;
	}
	if (irq != SYNC_IRQ)
		return UK_EVENT_NOT_HANDLED;

	me = ukplat_smp_idx();
	__atomic_store_n(&smp_cpu[me].pending, 0, __ATOMIC_SEQ_CST);
	ukplat_smp_poll_cpu(me);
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
	__atomic_store_n(&smp_cpu[0].pending, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&smp_force_full[0], 1, __ATOMIC_RELAXED);
	__atomic_fetch_or(&smp_online, 1ULL, __ATOMIC_SEQ_CST);
	ukplat_smp_poll_cpu(0);
	uk_pal_restore_irqf(flags);
}

void __noreturn hl_smp_park(__u64 deadline_ns)
{
	unsigned int me = ukplat_smp_idx();
	volatile __u64 *ctl = hl_transport_ipi_control(me);

	UK_ASSERT(me != 0 && ctl);
	uk_lcpu_disable_irq();
	ctl[2] = deadline_ns;
	/* Not waited for from here: back through smp_entry.S, which clears
	 * stale pending, sets smp_online, reads smp_gen, and flushes local
	 * translations before calling C.
	 */
	__atomic_fetch_and(&smp_online, ~(1ULL << me), __ATOMIC_SEQ_CST);
	hyperlight_out32(PORT_PARK_VCPU, 0);
	UK_BUG();
}

int hl_smp_aps_started;

#if CONFIG_HYPERLIGHT_SMP_TEST || CONFIG_HYPERLIGHT_SMP_SCHED
extern char hl_smp_ap_entry[], hl_smp_ap_resume[];

void __noreturn hl_smp_ap_main(__u64 id, __u64 arg __unused, __u64 resumed);

/*
 * What every AP entry does, cold or resumed: the host sets up nothing
 * but RIP, RSP, RDI and RSI (smp_entry.S), so the CPU state the kernel
 * depends on is set here, then the AP rejoins translation sync.
 */
static void ap_setup(__u64 id, __u64 resumed, void *vas, __uptr tlsp)
{
	unsigned long entry_cr3 = 0, active_cr3;
	__u64 cr4, xcr0;
	int rc;

	UK_ASSERT(id == ukplat_smp_idx());
	if (resumed) {
		__asm__ volatile("movq %%cr3, %0" : "=r"(entry_cr3));
	} else {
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
	uk_lcpu_tlsp_set(tlsp);

	if (!resumed) {
		if (__atomic_load_n(&kvm_steal, __ATOMIC_ACQUIRE) &&
		    id < MAXCPU)
			(void)smp_wrmsr_safe(
				MSR_KVM_STEAL_TIME,
				(kvm_steal_gpa +
				 id * sizeof(struct kvm_steal_time)) | 1ULL);
		__atomic_fetch_or(&smp_online, 1ULL << id, __ATOMIC_SEQ_CST);
		/* Cold start has no prior sync IPI in flight */
		__atomic_store_n(&smp_cpu[id].pending, 0, __ATOMIC_SEQ_CST);
	}
#if CONFIG_LIBUKVMEM
	rc = uk_vas_set_active(vas);
#else
	rc = uk_paging_pt_set_active(vas);
#endif
	if (unlikely(rc))
		UK_CRASH("AP %lu cannot load its tables: %d\n",
			 (unsigned long)id, rc);
	__asm__ volatile("movq %%cr3, %0" : "=r"(active_cr3));
	if (unlikely(resumed &&
		     (active_cr3 & ~0xfffUL) != (entry_cr3 & ~0xfffUL)))
		UK_CRASH("AP %lu entry root 0x%lx != active 0x%lx\n",
			 (unsigned long)id, entry_cr3, active_cr3);
	/* Publish ack for any generation advanced before or after enrollment */
	ukplat_smp_poll();
}

static void *ap_current_vas(void)
{
#if CONFIG_LIBUKVMEM
	return uk_vas_get_active();
#else
	return uk_paging_pt_get_active();
#endif
}

/* Fill AP @id's start block and start it on @stack_top */
static void ap_kick_off(unsigned int id, volatile __u64 *blk, void *stack_top)
{
	smp_pv_init_once();
	uk_pcpuvar_lval(id, uk_pcpuvar_cpu_idx) = id;
	uk_pcpuvar_lval(id, uk_pcpuvar_cpu_id) = id;
	uk_pcpuvar_lval(id, uk_lcpus).state = UK_LCPU_STATE_INIT;

	__atomic_store_n(&hl_smp_aps_started, 1, __ATOMIC_RELEASE);
	blk[0] = (__u64)hl_smp_ap_entry;
	blk[1] = (__u64)hl_smp_ap_resume;
	blk[2] = (__u64)stack_top;
	blk[3] = 0;		/* GS base: set by the entry */
	blk[4] = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	hyperlight_out32(PORT_START_VCPU, id);
}
#endif /* CONFIG_HYPERLIGHT_SMP_TEST || CONFIG_HYPERLIGHT_SMP_SCHED */

/* Nothing in sched_have_pending_events (x86/time.c) but a flag that
 * CPU 0's idle wait polls.
 */
extern unsigned long sched_have_pending_events;

#if CONFIG_HYPERLIGHT_SMP_SCHED
/* ── AP scheduling ─────────────────────────────────────────────── */

/*
 * Each AP runs its own cooperative scheduler queue (ukschedcoop).  It
 * starts in its idle thread.  The idle thread parks the AP when it has
 * nothing to run: it saves its callee-saved registers and stack pointer
 * here, and leaves the guest from the boot stack, which the host hands
 * back at the resume entry.  The resume path restores the CPU state and
 * returns into the idle thread where it parked.
 */
#define AP_BOOT_STACK_SIZE	(4 * 4096)

struct ap_cpu {
	struct uk_thread *idle;
	void *vas;
	__u64 saved_sp;		/* the idle thread's, while parked */
	__u32 started;
} __align(64);

static struct ap_cpu ap_cpu[MAXCPU];
static __u8 ap_boot_stack[MAXCPU][AP_BOOT_STACK_SIZE] __align(64);

/* smp_entry.S */
void hl_smp_park_switch(__u64 *saved_sp, void *stack, __u64 deadline_ns);
void __noreturn hl_smp_park_return(__u64 saved_sp);

void __noreturn hl_smp_ap_main(__u64 id, __u64 arg __unused, __u64 resumed)
{
	struct ap_cpu *ap = &ap_cpu[id];
	struct uk_thread *idle = ap->idle;

	/* The idle thread is the only one that parks */
	ap_setup(id, resumed, ap->vas, idle->tlsp);
	uk_lcpu_set_auxsp(idle->auxsp);
	if (resumed) {
		UK_ASSERT(uk_thread_current() == idle);
		hl_smp_park_return(ap->saved_sp);
	}

	/* First run: become the idle thread.  Its stack is fresh, so the
	 * boot stack is free from here on, for parking.
	 */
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
	/* Back with interrupts off; a wake pending in the LAPIC is taken
	 * here, and its handler issues the EOI.
	 */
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
	/* The host latches the wake: a park after it returns at once */
	if (cpu < MAXCPU && __atomic_load_n(&ap_cpu[cpu].started,
					    __ATOMIC_ACQUIRE))
		smp_send_ipi(cpu, WAKE_VECTOR);
}

/*
 * Start every AP in its idle thread.  After the yield thread
 * (step.c), so the pump is in place when the APs take threads.
 */
static int hl_smp_sched_start(struct uk_init_ctx *ictx __unused)
{
	struct uk_sched *s = uk_sched_current();
	unsigned int id, n = ukplat_smp_count();
	volatile __u64 *blk;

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
		/* Its idle thread marks it ready: then it takes threads */
		while (!uk_sched_cpu_is_ready(id)) {
			ukplat_smp_poll();
			__asm__ __volatile__("pause" ::: "memory");
		}
	}
	uk_pr_info("smp: %u CPUs scheduling\n", n);
	return 0;
}
uk_late_initcall(hl_smp_sched_start, 0x0);

#else /* !CONFIG_HYPERLIGHT_SMP_SCHED */

/* No threads run on an AP: only CPU 0 is ever kicked, and no AP idles */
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
