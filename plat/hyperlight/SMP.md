# SMP on Hyperlight (x86-64)

`CONFIG_HYPERLIGHT_SMP` lets one kernel run on 2 to
`UKPLAT_CPU_MAXCOUNT` vCPUs of a Hyperlight SMP partition (Linux KVM).
It selects `CONFIG_UKPLAT_SMP_SYNC`, which turns on the locks below.
Without it nothing changes: the locks compile to nothing and every
CPU index is 0.

`CONFIG_HYPERLIGHT_SMP_SCHED` (the default) runs threads on every
vCPU.  `CONFIG_HYPERLIGHT_SMP_TEST` instead adds `hl_smp_start()`,
which starts an AP on one function, for the kernel's own tests; the
two exclude each other.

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

## Scheduling

Each CPU has its own cooperative run queue and sleep queue
(`ukschedcoop`), under its own lock.  A thread stays on the CPU it
was placed on; there is no stealing and no migration.
`uk_sched_cpu_next()` deals new threads to the CPUs in turn: a
`clone(2)` with `CLONE_THREAD` and without `CLONE_VFORK` goes to the
next CPU, anything else stays with its parent.

An AP starts in its idle thread (`hl_smp_sched_start()`, a late
initcall).  When the idle thread finds nothing to run it parks the AP
until its earliest sleeper is due or a kick arrives
(`ukplat_smp_idle()`): it saves its registers, leaves from the AP's
boot stack, and the resume entry returns it to where it stopped.  A
wake of a thread on another CPU queues it there and calls
`ukplat_smp_kick()`.  To an AP that is a wake IPI; the host latches it,
so a park that follows returns at once, and the handler issues the
xAPIC EOI.  To CPU 0 it is a flag its idle wait polls.

A thread is switched out on its own stack; the next one either
resumes or, the first time, starts on a fresh stack.  `oncpu` marks a
thread whose stack is still in use.  Thread state flags change by
atomic operations under the run-queue lock.

A thread that exits is reaped on its own CPU, after it has switched
off: by the idle thread, or by the next thread to come back from the
scheduler there, so a CPU that never idles still reaps.
`uk_sched_thread_terminate()` of a thread on another CPU stops it,
waits until it is off its CPU (yielding, unless the caller is an
idle thread), then cancels any wait it was in.  Only then are its
stack and TLS freed.  Lock order is futex list, then run queue; a
run-queue lock is taken with interrupts off.

`CLONE_CHILD_CLEARTID` is honoured when the child is released, not
when it exits, so a joiner cannot free a stack still in use.  The
child holds its process's image until then, in case the process
ends or execs first.  The wait-queue wake now unlinks an entry
before it relocks; the old order lost wakes under SMP.

The step loop (`step.c`) on CPU 0 returns to the host only when no
thread is runnable or sleeping on any AP; the last AP thread to go
kicks CPU 0 so that it looks again.

## Host calls

Each vCPU has its own G2H ring and pool (lane); the host serves the
ring of the vCPU that notifies.  The BSP owns lane 0, H2G, guest
function results, stdin and the async batch.  An AP uses only its
own lane, for generic host calls and console output; it reattaches
its cursors when the snapshot generation moves.  Anything else
refuses on an AP:

    stdin, /dev/hlcall, async batch   -EIO
    hostfs                            -EIO
    hostsock close                    crash (sockets are CPU 0's)
    shutdown                          fail-stop crash

## What else

`membarrier(2)` issues the same sync for its global and private
commands; registration is accepted and does nothing.
`sched_getaffinity(2)` and `sysconf(_SC_NPROCESSORS_ONLN/CONF)` report
every vCPU of the partition.

## Limits

- Without `HYPERLIGHT_SMP_SCHED` only the BSP talks to the host.
- An AP halts by parking.  A park may end early.
- Lazy AVX enablement is frozen once the first AP starts.  APs take
  the XCR0 the BSP had then.
- No SYSCALL MSRs or PAT write: the host's MSR filter denies them.
- No abort or debug port: under SMP the host treats either as fatal.
- `FEATURE_SMP` bit 0 (fresh boot) only.  Bit 1 (snapshot resume)
  needs generation-aware reset of every cursor, fixed AP entries and
  stacks, quiescent parked APs, canonical register state and an
  enumerated set of page-table roots; none is claimed.
  `hyperlight_paging_reinit()` is not supported.
- A step ends only when every AP is idle.  Threads blocked on an AP
  keep CPU 0 in the guest; coordinated quiescence is for later.
- No ELF threads on an AP: no SYSCALL MSRs there.
- Large-page splits and copy-on-write PTE updates do not sync.
- `sched_setaffinity(2)` accepts and ignores its mask.
- Host sockets and files are used from the BSP only.
- Not yet SMP-safe (WP-08): the posix-process TID registry and thread
  list; `exit_group` frees a thread's `posix_thread`, and its wait
  queue, before terminating it; two threads terminating each other
  both stop and hang the step; the fd table; shutdown from an AP.

## Testing

The gate app (`smptest`) and its host driver run on Linux KVM with
2, 3, 4 and 8 vCPUs.  They check concurrent malloc/free and
mmap/munmap/mprotect; a translation removed on one CPU faulting on
the others; frames held until every CPU has acknowledged; parking and
re-entry; and a store-buffering litmus test with and without
`membarrier`.

The scheduler gate (`schedtest`, same driver) runs on 1, 2, 3, 4 and
8 vCPUs.  It does not use pthreads.  It starts threads with the raw
clone syscall (`CLONE_VM|CLONE_SIGHAND|CLONE_THREAD` with
`CLONE_PARENT_SETTID|CLONE_CHILD_CLEARTID`) and waits for each on its cleared TID with
`futex(2)`; children exit one at a time.  It checks that the threads
land on every CPU and make progress there; arms timerfds on every
CPU and checks each fires; terminates threads on other CPUs and
waits for them; repeats create and teardown; and makes host calls
from every AP at once.  A 1-vCPU kernel without `HYPERLIGHT_SMP`
must behave as before.

The tree has no `pthread_create`.  A native C pthread test needs an
external libc, such as `lib-musl`, which is not yet part of the
build.
