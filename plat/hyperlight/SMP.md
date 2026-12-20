# SMP on Hyperlight (x86-64 and arm64)

`CONFIG_HYPERLIGHT_SMP` runs one Unikraft image across 2 to
`UKPLAT_CPU_MAXCOUNT` vCPUs of a Hyperlight x86-64 (KVM) or arm64
(HVF/KVM) partition.  It selects `CONFIG_UKPLAT_SMP_SYNC`; without it
the synchronisation primitives compile to inline no-ops and every CPU
index is 0.

`CONFIG_HYPERLIGHT_SMP_SCHED` (default) places and schedules threads on
every vCPU.  `CONFIG_HYPERLIGHT_SMP_TEST` instead provides
`hl_smp_start()` to run a single test function on an application
processor (AP); the two options exclude each other.

## CPU identity and entry

On x86-64, the host loads `IA32_TSC_AUX` with the vCPU index before
first entry; `ukplat_smp_idx()` reads it in any context with `RDTSCP`.
Each CPU owns its own IDT descriptor pointer (`idtptr[cpu]`), GDT, TSS
and exception stacks.  Trap and interrupt vectors
(`cpu_vectors_x86_64.S`) save the interrupted `GS_BASE` in `%r12`,
compute the CPU's per-CPU offset from `RDTSCP`
(`idx * _uk_pcpuvar_tmpl_size`), install it with `WRGSBASE`, and restore
`%r12` on return, so faults and IPIs work whether interrupted code ran
with the kernel's `GS` or an application's.

On arm64, the host sets `TPIDRRO_EL0` to the vCPU index (`0..N-1`);
`ukplat_smp_idx()` reads `TPIDRRO_EL0`, and exception/syscall prologues
stage `x0` and `x1` through `SP_EL0` and `[TPIDR_EL1, #0..15]` so
`TPIDRRO_EL0` remains read-only.  `TPIDR_EL1` holds
`_uk_pcpuvar_base + id * _uk_pcpuvar_tmpl_size` and `TPIDR_EL0` holds
application TLS.  Before starting the first AP, the BSP pre-faults all
writable image pages so arm64 break-before-make CoW remaps never run on
kernel data beneath live peers, and reserves `[hl_scratch_base_gva(),
1 << 48)` in `kernel_vas`.

## Locks and memory synchronisation

`uk_smp_lock()` is a ticket spinlock acquired with interrupts masked:
on x86-64, waiters call `ukplat_smp_poll()` while spinning so a lock
holder waiting in `ukplat_smp_sync()` always receives TLB
acknowledgements; on arm64, waiters sleep in `WFE` and unlock signals
`SEV`.

    frame allocator   one ticket lock (fallocbuddy) plus per-CPU 32-frame
                      order-0 leaf magazines and an outer reserve lock;
                      entry points pre-fault stack headroom unlocked so
                      demand-paged stacks never fault under falloc locks
    heap              one ticket lock (bbuddy); spare chunk headers are
                      faulted in unlocked, and free merges release only
                      newly freed pages and absorbed split headers under
                      one VAS lock while the chunk stays marked allocated
    page table + VMAs one recursive ticket lock per page table; outermost
                      entry pre-faults 2.5 KiB of stack headroom unlocked
                      and unlock keeps depth == 1 across deferred drains

`uk_vas_lock()` nests on the page-table lock to keep a VMA lookup and a
subsequent modification atomic (`mremap`, user VMA owner checks).
Nothing may sleep under it, so demand-paged and shared file VMAs are
refused (`ENODEV`).  Demand-paging suppression (`uk_vas_nopaging_cpu`)
and active VAS / page-table pointers are per CPU.  `vmem_pagefault()`
re-walks the leaf PTE under the VAS lock and returns at once if another
CPU already populated the page.

Any operation that removes or narrows a present PTE either enters the
x86-64 shared-PT TLB quarantine or marks the page table stale and queues
freed frames in `pt->sync.defer[]` (`512` runs, coalescing forward- and
backward-adjacent physical ranges); unmaps of unpopulated ranges and
unchanged attribute updates leave `stale` clear.  Multi-VMA unmaps
(`uk_vma_unmap()`, `uk_vma_unmap_owner_locked_unlock()`,
`uk_vas_destroy()`) hold the page-table lock across consecutive
batchable VMA `unmap` entries (`uk_vma_op_unmap`, `mmap_roshare_ops`)
and destroy detached VMA structures outside the lock (`zombie_reap`).
Because all processes share `pg_active_pt` (`CR3` / `TTBR0_EL1`), any
online CPU's hardware prefetcher or speculative page-table walker can
cache valid PTEs regardless of `owner->cpumask`, so synchronous
`pg_sync_tlb()` shootdowns always broadcast to `~0ULL`.  On x86-64 SMP,
emptied user L0, L1, and L2 page tables are retained on `pg_active_pt`
(reclaimed with `pg_mark_stale_global()` under memory pressure), and
private sole-owner or exiting-owner unmaps (`<= 64` VMAs / `32 MiB` in
`uk_vma_anon_ops`, `uk_vma_stack_ops`, or `mmap_roshare_ops`) clear leaf
PTEs, flush the local CPU (`invlpg` up to 64 leaves, else local
`CR4.PGE` / `CR3` flush), keep the VMA range reserved in `vma_tree_root`
under `UK_VMA_FLAG_QUARANTINE` via `owner_list`, and hold physical
frames in `pt->sync.qdefer[]` until a `~0ULL` full broadcast advances
`pt->sync.full_flush_seq` (by piggyback, watermark, fixed-address
overlap, `-ENOMEM` reclaim, or VAS teardown).  Sole-owner private
`mprotect()` updates likewise flush locally and record remote CPUs in
`owner->zombie_stale_cpus` for switch-in convergence (converged globally
on `clone(CLONE_THREAD)` or `vfork()`).
At the outermost `uk_paging_pt_unlock()` when `stale` is set (or when
`defer[]` / `qdefer[]` drains):

- On x86-64, `ukplat_smp_sync()` increments `smp_gen`, flushes the
  caller's TLB, sends `SYNC_VECTOR` to unacknowledged online peers
  (unicast for one target, or a single `0xffff` multicast port write via
  `VcpuIpiControl.send_mask` for several), and waits until each peer has
  acknowledged `smp_gen` or parked before freeing the queued frames.
- On arm64, `ukplat_smp_sync()` executes `dsb ish; tlbi vmalle1is;
  dsb ish; isb`, completing inner-shareable TLB invalidation across all
  vCPUs in hardware with zero IPIs and zero VM exits.  Wake and LCPU
  IPIs travel over MMIO port 111 (`SendIpi`) and per-vCPU
  `pv_irq_pending` / `pv_irq_pending_ext` bitmaps in `VcpuIpiControl`;
  `smp_irq_handler()` drains the four pending words and executes
  `hvc #0x484d` before `eret` to clear the host's level-sensitive
  virtual IRQ line.  `hl_smp_ap_resume + 0` flushes local TLBs
  (`tlbi vmalle1`) and `+ 4` skips the flush when the host kept the
  vCPU's TLB coherent.

An idle AP parks via port 112 after clearing its bit in `smp_online`.
On x86-64 return (`hl_smp_ap_resume` in `x86/smp_entry.S`), with
interrupts off and using only fixed kernel symbols and scratch registers
before any C call or pointer dereference, the AP:

1. validates `1 <= %rdi < UKPLAT_CPU_MAXCOUNT` (`ud2` otherwise);
2. clears any stale pre-park `smp_cpu[id].pending` with `xchgl`;
3. sets its bit in `smp_online` with `lock btsq`;
4. loads `smp_gen`; and
5. flushes its local TLB (toggling `CR4.PGE` when set, else reloading
   `CR3`), then calls `ap_setup()`, which verifies `CR3` matches the
   entry root and publishes `ack` via `ukplat_smp_poll()`.

`uk_paging_pt_free()` refuses with `UK_CRASH` to free any page table
whose structure or physical root is active on a CPU or bound to a
started AP (`ukplat_smp_pt_bound()`), including parked APs.

## Scheduling, process lifetime, and Step quiescence

Each CPU owns a cooperative run queue and sleep queue (`ukschedcoop`)
guarded by `uk_sched_rq_lock[cpu]`, tracking its active non-idle flag
and queued runnable counts (`rq_len`, `rq_stealable`).  `clone(2)` with
`CLONE_THREAD` (and without `CLONE_VFORK`) assigns `uk_sched_cpu_next()`,
which selects the ready CPU with the lowest runnable load
(`active_nonidle + rq_len`) and breaks ties round-robin.  When a CPU
has no local runnable thread and is not held at a `Step` boundary, it
scans peers locklessly and, if an overloaded peer (`active_nonidle +
rq_len > 1`) has an unpinned runnable thread, acquires both run-queue
locks in ascending CPU order to steal the first runnable, off-stack
(`!oncpu`), unpinned thread, migrating per-CPU thread counts (`add`
before `sub`) so `sched_ap_nthr` never dips transiently to zero.  Waking an unpinned off-stack thread
whose home CPU is busy (`schedcoop_wake_place()`) acquires ascending
dual run-queue locks, unlinks from the home `sleep_queue` first, and
migrates directly onto a ready idle CPU (preferring unparked spinning
APs so wakeups complete without an IPI, and gating kicks on
`uk_sched_cpu_needs_kick()` under the target lock).  Before marking
itself parked and leaving the guest (`ParkVcpu`), an idle AP checks
`schedcoop_busy_cpus`: while any peer CPU runs a non-idle thread and
neither `ap_hold` nor a process-ending quiescence barrier is active, it
spins with interrupts enabled (`pause` / `yield`, servicing
`ukplat_smp_poll()`) for up to `8 us` polling its run queue, timer
expiry, and stealable peers, while an idle CPU 0 likewise spin-polls up
to `8 us` once per dispatch cycle (`last_spin_seq`) before parking; when
`schedcoop_busy_cpus == 0`, APs park with zero spin.  External callers
locking a thread's queue use `uk_sched_thread_lock()` to re-verify
`t->cpu` after acquiring the lock.

Kernel threads, root threads added via `uk_sched_thread_add()`, idle
threads, `vfork()` children while borrowing the parent's stack, and any
thread entering a BSP-only host path (`stdin`, `/dev/hlcall`, async
host-call batch) carry `UK_THREADF_PINNED` and are never stolen.
`execve()` clears `UK_THREADF_PINNED` and yields when switching a
`vfork()` child onto `stack_new` so pipeline stages can spread across
idle APs, while keeping non-`vfork` pinned callers on CPU 0.
`uk_plat_native_sysctx_load()` rebases saved kernel per-CPU `GS_BASE`
strides onto the current CPU after migration while preserving non-zero
user `GS_BASE` values.

`uk_sched_ctx_switch_release()` clears `prev->oncpu` in assembly only
after switching to `next`'s stack, so a remote terminator waiting on
`!oncpu` never frees a stack still in use.  Each CPU collects threads
that exited on it (`exited_threads[cpu]`), both from idle and on return
from `schedcoop_schedule()`.  Remote `uk_sched_thread_terminate()` calls
from schedulable contexts hand off to a BSP `reaper` thread so the
caller can yield safely while waiting for the victim to leave its CPU.
Wait-queue sleepers unlink their wait ticket before re-acquiring an
outer lock on wakeup (`uk/wait.h`).

Futexes hash into 64 spinlocked buckets; `FUTEX_REQUEUE` and
`FUTEX_CMP_REQUEUE` acquire distinct bucket locks in address order
before waking or moving waiters (`bucket -> run queue`).  Under SMP,
`CLONE_CHILD_CLEARTID` and the child's reference to its process
`mmap_owner` are held in a heap `clone_release` record and cleared in
`_clone_child_gc()` after the thread has switched off its stack.

Process and thread tables are guarded by `tid_lock` with reference
counts on `posix_process`, `posix_thread` and `uk_thread`.  `execve()`
and group `exit()` serialise through `exec_owner` / `exiting`, wait for
in-flight `clone()` creators and `vfork()` stack borrowers
(`pprocess_wait_vfork()`), and stop peer threads without holding
`tid_lock` across yields.  System shutdown (`force_kill_all()`) closes
admission and terminates `vfork()` borrowers before their stack lenders.
File-descriptor tables (`fdtab`), environment variables (`uk_env_lock`),
`eventfd` counter/poll updates, `signalfd` notifications and `swrand`
reseeding are likewise synchronised across CPUs; `membarrier(2)` calls
`ukplat_smp_sync()`, and `sched_getaffinity(2)` / `sysconf(3)` report
`ukplat_smp_count()`.

When CPU 0's pump is ready to yield (`hyperlight_step_halt()`),
`uk_schedcoop_hold_idle()` holds every parked AP at idle and inspects
all run and sleep queues.  If any CPU has runnable work or an expired
AP timer, holds are released and scheduling continues; otherwise CPU 0
reports the earliest deadline across all CPUs to the host.  On the next
`step` entry, `uk_schedcoop_release_idle()` clears the holds under each
AP's run-queue lock and kicks an AP only if it re-parked in the hold
loop, has queued work, or has a pending sleep deadline; untimed idle APs
stay parked with `uk_sched_cpu_parked` set until work is queued for them.

## Host calls, files, and sockets

Each vCPU has its own `G2H` virtqueue and buffer pool (lane); the host
serves the ring of the notifying vCPU.  The BSP owns lane 0, `H2G`,
guest function results, `stdin`, `/dev/hlcall` and the asynchronous
host-call batch.  An AP uses its own lane for generic host calls,
console output, and synchronous `hostfs` and `hostsock` calls:

    stdin, /dev/hlcall, async batch   -EIO (or ENODEV on /dev/hlcall)
    hostfs I/O without a lane         -EIO
    normal AP shutdown                wake BSP shutdown thread

`hostfs` initialises transfer sizes once under `hostfs_io_init_lock`,
storing `chunk` before releasing `result_max`, and refuses `"map"`
file-mapping windows when `ukplat_smp_count() > 1`.  Under SMP,
`:immediate:` syscall exits yield only when the local CPU has a queued
runnable or sleeping thread (`uk_sched_cpu_has_runnable()`).  Active and
spare per-call I/O buffers are tracked under `hostfs_buffers_lock` and
reclaimed by a thread-termination hook if a thread stops at a scheduling
point.  `hostfs_getattr()` copies the path under the vnode lock, calls
`host_stat` unlocked, retries if `hf_ren` changed across a concurrent
rename, and caches size and mode only if `hf_gen` is unchanged.

`libhostsock` keeps per-CPU transfer scratch buffers, snapshots live
sockets under `hs_list_lock` with `uk_file_try_acquire()`, and protects
each socket's `(hs->revents, pollq.events)` pair with a sleeping mutex
`hs->ev_lock` and direct-operation counter `hs->ev_gen` (lock order:
optional `uk_file` lock -> `hs->ev_lock` -> `pollq` locks; never
`hs_list_lock` or `hs_worker_lock` under `hs->ev_lock`).  Once secondary
vCPUs have started (`hl_smp_is_active()`), `net_send`, `net_sendto`,
`net_connect`, and peer `hl_hcall_net_*` calls run synchronously over
each vCPU's `G2H` lane on all vCPUs (including vCPU 0) so socket worker
threads on vCPU 0 remain unpinned, yielding at lock-free boundaries only
when another thread is runnable on the local CPU.  Full non-errored stream and datagram
sends preserve `POLLOUT` without cancelling an active `net_wait_async`
wait, and `hostsock_recvfrom()` attempts one non-blocking `net_recvfrom`
directly when `POLLIN` is not cached, refreshing readiness and parking
in `poll()` only on `EAGAIN` or stream EOF.  `hostsock_scan` snapshots
`ev_gen` before `net_poll` and skips any socket refreshed concurrently,
returning `-EINTR` after updating non-stale peers so the BSP waiter
rescans immediately.

## Ring-0 Linux ELF SYSCALL and VMA ownership

`CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL` exports `_ukplat_syscall` as the
global, sized symbol `_hyperlight_cpl0_syscall_v1` (preserved across
`strip` via `-K`).  A host configured with
`build_kvm_smp_with_cpl0_syscalls()` programs `STAR`, `LSTAR` and
`SFMASK` on every vCPU before entry; the guest writes no `SYSCALL` MSRs.
The BSP (`lcpu_start64`) and each AP (`AP_ENTRY`, cold and warm) set
both `GS_BASE` and `KernelGSBase` (`swapgs`) to the CPU's per-CPU base
so `SYSCALL` on any vCPU switches onto that CPU's `auxsp`.  Linux
binaries execute in ring 0 without user/kernel privilege isolation.

Under `CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL` on x86-64 and natively on
arm64 SMP (`svc #0` via `VBAR_EL1`), `MAP_PRIVATE` file `mmap()` is
satisfied by `do_mmap_private_copy()`.  Non-writable mappings of regular
`ramfs` files without open writers share physical frames through a
bounded (`32` slices, `64 MiB`), reference-counted slice cache
(`mmap_roshare_ops`), using `2 MiB` L2 leaves where aligned and `4 KiB`
frames elsewhere: cold misses populate frames directly from `rn_buf`
under shared `rn_iolock` without a bounce buffer, hits install read-only
or executable PTEs with zero frame allocations or copies, `ramfs`
invalidates cached slices on write-open, write, truncate, unlink, or
free while retaining slices still mapped by live VMAs, and
`mprotect(PROT_WRITE)` or `MADV_DONTNEED` copies kept pages into fresh
private frames (using break-before-make invalidation and TLB flush on
any split `2 MiB` entry) before granting write permission or zeroing.
Writable or non-`ramfs` private mappings pre-allocate `4 KiB` frames and
`pread()` directly into them via `uk_paging_page_kmap()` with no VAS
lock held before installing anonymous PTEs under `uk_vas_lock()`.
Caller-supplied addresses must lie within
`[CONFIG_LIBUKVMEM_DEFAULT_BASE, 0x800000000000)` on x86-64 and
`[CONFIG_LIBUKVMEM_DEFAULT_BASE, hl_scratch_base_gva())` on arm64 so
copies cannot overwrite identity-mapped boot/initrd pages or the scratch
alias.

Under `CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS`, each process and each
in-flight `execve()` tags its user mappings with a distinct
`MMAP_OWNER()`.  Under `uk_vas_lock()`, user `MAP_FIXED` replacements,
`munmap()`, `mprotect()`, `madvise()` and `mremap()` shrinkage call
`uk_vma_check_owner()` and fail with `EPERM` if any overlapping VMA
belongs to another owner or to the kernel (`owner == NULL`), before
splitting or unmapping anything.  `app-elfloader` parses VFS ELF headers
with bounded `pread()`, reserves an `ET_DYN` PIE's `[vabase, vabase +
valen)` span with `PROT_NONE` and `MAP_ALIGNED`, and replaces each
`PT_LOAD` segment and `.bss` tail in place with `MAP_FIXED` so
concurrent `mmap(NULL)` and sibling `execve()` calls cannot claim holes
inside the image.

## Limits

- `FEATURE_SMP` advertises bit 0 only: `hyperlight_paging_reinit()` and
  `v7+json` snapshot/clone restore are refused.  Stopped-machine 1-to-1
  moves are supported when the host preserves per-vCPU registers
  (including `SYSCALL` and `GS` state), live RAM and active page-table
  roots.
- `XCR0` lazy enablement freezes once the first AP starts; APs load
  `g_xcr0` at entry.
- The guest writes neither `MSR_PAT` nor `SYSCALL` MSRs on SMP, and
  never uses port-103 `DebugPrint` once multiple vCPUs are present.
- Without `HYPERLIGHT_SMP_CPL0_SYSCALL`, `execve()` accepts only loaders
  marked `native = 1`.  With it, synchronous fault signal handlers run
  on the kernel `GS` base, nested `SYSCALL` inside a syscall is
  unsupported, and kernel per-CPU `GS_BASE` values are rebased onto the
  current CPU at `clone()` and `uk_plat_native_sysctx_load()`.
- `sched_setaffinity(2)` validates arguments and ignores the mask.
- `clone(CLONE_THREAD | CLONE_VFORK, ...)` returns `ENOTSUP`.
- Synchronous AP `hostfs` calls run with interrupts masked on that AP,
  delaying TLB shootdown acknowledgement on that vCPU until the host
  call returns.

## Lifecycle tests

`plat/hyperlight/tests/lifecycle` provides native `lib-musl` SMP test
fixtures built with:

    A=$PWD/plat/hyperlight/tests/lifecycle
    make A="$A" L="$MUSL" UK_DEFCONFIG="$A/defconfig" defconfig
    make A="$A" L="$MUSL" WP08_CASE=<case>

Cases cover thread placement and initial-thread join (`main`), AP
shutdown (`aphalt`, `nohalt`), cross-CPU termination (`terminate`),
futex requeue and `eventfd` (`waits`, `futexping`), `signalfd`
(`notify`), `vfork`/`execve`/exit/cancellation races (`exec`,
`exitexec`, `loanstop`, `cancelexec`), `Step` timer and futex retention
(`stepwait`, `stepearly` + `check-stepearly.py`, `stepfutex` +
`check-stepfutex.py`), `hostsock` readiness (`sockwait`, `udpjoin`),
synchronous AP `hostfs` (`aphostfs`), and concurrent BusyBox `hush`
`vfork`/`exec` pipelines (`shellpipe/`).
