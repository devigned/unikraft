# SMP on Hyperlight (x86-64)

`CONFIG_HYPERLIGHT_SMP` lets one kernel run on 2 to
`UKPLAT_CPU_MAXCOUNT` vCPUs of a Hyperlight SMP partition (Linux KVM).
It selects `CONFIG_UKPLAT_SMP_SYNC`, which turns on the locks below.
Without it nothing changes: the locks compile to nothing and every
CPU index is 0.

This is the foundation only.  There is no scheduler on the APs and no
AP lifecycle; `CONFIG_HYPERLIGHT_SMP_TEST` adds `hl_smp_start()`, which
starts an AP on one function, for tests.

## CPU identity

The host sets `IA32_TSC_AUX` to the vCPU index; `ukplat_smp_idx()`
reads it with `RDTSCP`.  GS points at the CPU's per-CPU area.  Entries
from user mode swap GS; nested entries keep the interrupted GS.

## Locks

`uk_smp_lock()` is a ticket lock (acquire on entry, release on exit)
taken with interrupts off.  A waiter polls for TLB-sync requests, so a
CPU holding a lock can always get an acknowledgement.

    frame allocator   its own lock
    heap              its own lock; DONTNEED after it is dropped,
                      with the chunk kept out of the free lists
    page table + VMAs one recursive lock per page table

`uk_vas_lock()` holds a space across a lookup and the change that
follows (`mremap`).  Nothing may sleep under it, so file mappings are
refused (`ENODEV`).

## Translations

A change that removes or narrows a mapping marks the page table stale.
At the outermost unlock `ukplat_smp_sync()` sends an IPI to every
other online CPU and waits until each has flushed its TLB; only then
are the freed frames returned.  A parked AP is not online; it reloads
CR3 when it comes back, after setting its online bit.

Page faults run with interrupts off.  A fault on a page another CPU
has just filled returns without change.

## What else

`membarrier(2)` issues the same sync for its global and private
commands; registration is accepted and does nothing.
`sched_getaffinity(2)` and `sysconf(_SC_NPROCESSORS_ONLN/CONF)` report
every vCPU of the partition.

## Limits

- Only the BSP talks to the host.  On an AP, host calls, stdin, the
  async batch and `/dev/hlcall` fail; log output goes to the console.
- An AP halts by parking (`hl_smp_park()`).  A park may end early.
- Lazy AVX enablement is frozen once the first AP starts.  APs take
  the XCR0 the BSP had then.
- No SYSCALL MSRs or PAT write: the host's MSR filter denies them.
- No abort or debug port: under SMP the host treats either as fatal.
- `FEATURE_SMP` bit 0 (fresh boot) only.  No snapshot of a running SMP
  guest; `hyperlight_paging_reinit()` is not supported.
- Large-page splits and copy-on-write PTE updates do not sync.
- `sched_setaffinity(2)` accepts and ignores its mask.
- Host sockets are used from the BSP only.

## Testing

The gate app (`smptest`) and its host driver run on Linux KVM with
2, 3, 4 and 8 vCPUs.  They check concurrent malloc/free and
mmap/munmap/mprotect; a translation removed on one CPU faulting on
the others; frames held until every CPU has acknowledged; parking and
re-entry; and a store-buffering litmus test with and without
`membarrier`.
