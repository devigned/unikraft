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
refused (`ENODEV`), except private ones with
`HYPERLIGHT_SMP_CPL0_SYSCALL` (see below).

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
On SMP a BSP reaper completes remote stop requests for schedulable
callers. It waits until the victim is off its CPU before cancelling its
wait and releasing scheduler ownership. A reference can keep the thread
and its TLS alive after that. Futex waiters are hashed by address. Requeue takes
both bucket locks in array order. Lock order is bucket, then run queue; a
run-queue lock is taken with interrupts off.

`CLONE_CHILD_CLEARTID` is honoured when the child is released, not
when it exits, so a joiner cannot free a stack still in use.  The
child holds its process's image until then, in case the process
ends or execs first.  The wait-queue wake now unlinks an entry
before it relocks; the old order lost wakes under SMP.

CPU 0 holds each parked AP at idle, then checks every run queue. If
there is work to run, or an AP timer is due, it drops the holds and
retries. Otherwise it reports the earliest deadline in `Yield`.
The next Step releases the APs. A socket remaining writable is not
a reason to keep the guest running.

## Host calls

Each vCPU has its own G2H ring and pool (lane); the host serves the
ring of the vCPU that notifies.  The BSP owns lane 0, H2G, guest
function results, stdin and the async batch.  An AP uses only its
own lane for generic calls, console output and synchronous socket
operations. It cannot consume the BSP's incoming calls or completions.
Only the BSP reports `Exited` and halts the partition.

    stdin, /dev/hlcall, async batch   -EIO
    hostfs                            -EIO
    normal AP halt                    request shutdown on the BSP

## What else

`membarrier(2)` issues the same sync for its global and private
commands; registration is accepted and does nothing.
`sched_getaffinity(2)` and `sysconf(_SC_NPROCESSORS_ONLN/CONF)` report
every vCPU of the partition.

## Linux ELF SYSCALL (CPL0)

`CONFIG_HYPERLIGHT_SMP_CPL0_SYSCALL` lets a multi-vCPU partition run a
Linux ELF through `execve()`.  The host must be started with
`build_kvm_smp_with_cpl0_syscalls()`.  It programs STAR, LSTAR and
SFMASK on every vCPU before the vCPU's first entry.  LSTAR is the
global, sized function `_hyperlight_cpl0_syscall_v1`.  It is
`_ukplat_syscall`, kept by name in the stripped image.  The guest
writes no MSR.

The binary runs in ring 0 like the kernel, as on one vCPU.  `SYSCALL`
and its return stay in ring 0, so the kernel is not isolated from the
binary.

The entry's two `swapgs` read the per-CPU `auxsp` through the hidden
GS base.  The BSP (`lcpu_start64`) and each AP (`AP_ENTRY`, also on
resume) set both GS bases to their own per-CPU base.  No other code
writes the hidden base.  Outside the entry it is always the CPU's own
base, so a syscall on any vCPU takes its own `auxsp`.  The scheduler
sets `auxsp` on every switch.  `uk_plat_native_set_auxsp()` records the
CPU's base as the thread's kernel GS.  The handler loads that GS
before running C code.  Threads never migrate between vCPUs.

`clone()` rebases a child's GS to another CPU's per-CPU base only when
the parent ran on its own CPU's per-CPU base.  A GS base a binary set
for itself is kept.

The guest cannot read LSTAR, so it cannot tell whether the host opted
in.  Without the host's opt-in, a `SYSCALL` jumps to LSTAR 0 and
faults.  Only `execve()` checks the configuration.  An external
loader's direct entry (app-elfloader's `INITRDEXEC`) bypasses it and
is not supported under SMP.  A one-vCPU (non-SMP) host still has the
guest program its own SYSCALL MSRs, as before.

The ELF loader maps segments privately from the file.  With this option
a private file `mmap()` is a copy.  The regular, readable file is first
read into a kernel buffer through one held reference, with no VMA lock
held.  Then, with the space locked (page faults take the same lock), a
VMA with the requested protection is mapped and every page is backed, or
the call fails with `ENOMEM` and the VMA and its frames are released.
Each frame is filled from the buffer, the rest zeroed, through a kernel
alias before its page is mapped, and the VMA then becomes ordinary
anonymous memory.  Later changes to the file are not seen.  Whole pages
past its end read as zeros instead of raising `SIGBUS`.
`MADV_DONTNEED` zeros the copy instead of reloading the file.  A
`MAP_FIXED` that fails after replacing a mapping leaves the range
unmapped.  Every new translation exposes a fully initialized page with
its final protection, but publication is per page: a vCPU may use a
page already mapped before a later one fails and the range is rolled
back, and may use a replaced translation until the shootdown.
Non-regular files are refused (`ENODEV`), as are shared file
mappings.  A caller's address must lie between the VMEM base
(`LIBUKVMEM_DEFAULT_BASE`) and the top of the lower canonical half: the
host's identity-mapped pages below the heap and the scratch alias have
no VMAs, so a copy there would overwrite them.  The build refuses a VMEM
(or anonymous) base outside that window.  Outside that
window a hint is ignored and `MAP_FIXED` fails with `ENOMEM`.  Anonymous
`mmap()` with an address there is unchanged and not supported.
`PROT_NONE` file mappings are refused (`ENOTSUP`): the pages are
populated, and a present page stays readable.  Inside the window a
`MAP_FIXED` still replaces whatever VMA it covers, kernel stacks
included, as anonymous `MAP_FIXED` does.

## Limits

- Without `HYPERLIGHT_SMP_SCHED` only the BSP talks to the host.
- An AP halts by parking.  A park may end early.
- Lazy AVX enablement is frozen once the first AP starts.  APs take
  the XCR0 the BSP had then.
- The guest writes neither SYSCALL MSRs nor PAT: the host's MSR filter
  denies them.  Only `HYPERLIGHT_SMP_CPL0_SYSCALL` with the host's
  opt-in has a SYSCALL entry (see above).
- No abort or debug port: under SMP the host treats either as fatal.
- `FEATURE_SMP` bit 0 (fresh boot) only.  Bit 1 (snapshot resume)
  needs generation-aware reset of every cursor, fixed AP entries and
  stacks, quiescent parked APs, canonical register state and an
  enumerated set of page-table roots; none is claimed.
  `hyperlight_paging_reinit()` is not supported.
- On SMP without `HYPERLIGHT_SMP_CPL0_SYSCALL`, `execve` loaders must
  declare the native entry contract, and there is no Linux ELF `SYSCALL`
  entry on the BSP or the APs.  With it, the entry runs in ring 0, with
  no isolation and no checkpoints, and host files, stdin and the async
  batch stay on the BSP.
- With `HYPERLIGHT_SMP_CPL0_SYSCALL`, inherited limits stay: a
  synchronous signal (a binary's fault) runs its handler on the
  kernel's GS base, not the binary's; a `SYSCALL` issued from inside a
  system call reuses the thread's saved frame and is not supported;
  `clone()` cannot tell a binary's GS base that equals its CPU's
  per-CPU base (0 on the BSP) from the kernel's, and rebases it.
- Large-page splits and copy-on-write PTE updates do not sync.
- `sched_setaffinity(2)` accepts and ignores its mask.
- Host files and the async socket batch are BSP-only. AP pthreads can
  wait for socket readiness serviced by the BSP's devfs worker.
- Creating pthreads before libc initialization is not supported.
- `clone(CLONE_THREAD | CLONE_VFORK, ...)` returns `ENOTSUP`. A thread
  cannot borrow a stack from a peer that group teardown may stop.
  This does not affect `pthread_create()` or POSIX `vfork()`.

## Testing

### A retained idle boundary is not a checkpoint

On x86-64 KVM, `smp_linux_elf_python_successive_calls` ran on two vCPUs
with a 256 MiB scratch and the stock Python initrd. The kernel SHA-256
was `0457a6229df8709476ebc85ef278f4bc2ac980add79aa8fd098b85f18bde8cf7`;
the 42,508,800-byte archive was
`4db6d791cede1ac486c3855da54f31c4bc553b51b1ccf590fe2f57068fa8a91b`.
The guest was unchanged. Diagnostic builds of Hyperlight (`18ede477`)
and hluk (`7290366b`) sampled the stopped VM and the completed call.
At normal teardown the host drained the VM for exclusive access to
the allocator and table slots. It did not capture or re-enter that VM.

Five boots gave the same result at boot and after each of five calls.
The BSP had retired its halt (the only successful host return path);
the AP had retired an indefinite park,
not just set the scheduler's parked flag. Both CR3s named the host
boot root. The host wake mask, sampled KVM event flags, LAPIC ISR,
IRR and initial timer count were zero. The probes did not inspect the
TSC-deadline MSR or external interrupt sources. After each call the
adapter reported no outstanding async call, call in flight, queued
terminal result or guest deadline. The test did not request networking.
The next retained calls
computed 4, 13 and 29 from prior Python state, then joined threads
and computed 14. These are observations on a joined host epoch, not
a proof that an arbitrary Step is idle. Guest run and sleep queues were
not independently enumerated. No guest queue flag authorizes host capture.

KVM translated the kernel
heap base into scratch and both endpoints of the archive to their high
identity addresses. Both probes shared root slot 0, which matched the
host copy apart from ignored accessed/dirty bits. The first difference
on each path was its level-3 slot, which pointed to a scratch table
outside the host's canonical range. The probes did not follow it. The
allocator cursor was 201,891,840 bytes past the root, not a count of
canonical root copies. The fixed-table check returned `invalid scratch
allocator` before comparing all table pages. Two equal CR3s do not
certify the lower tables or enumerate
dormant roots: boot even allocates a dummy PML4 before adopting the
host root. It does not publish that dummy as an address space.

The host can preserve writable kernel ELF pages, including the AP boot
stack and the saved idle-stack *pointer*. The frame allocator, its
metadata, kernel heap, anonymous VMAs and their populated pages live in
scratch. The scheduler's thread objects, stack frames, TLS and auxiliary
stacks must survive, not just the per-CPU references used to find them.
Private Linux ELF segment pages are runtime RAM, not writable segments
of the kernel ELF. Borrowed file data still needs the separate read-only
initrd mapping. Resetting scratch to bootstrap tables, mailbox and
empty/prefilled rings does not restore any of that runtime RAM.

The retained path reuses its transport cursors. A generation change
reattaches lane 0 and H2G on the BSP and G2H on each AP's next use; it
does not recreate thread stacks. The AP resume entry still returns via
`ap_cpu[id].saved_sp`; SMP refuses BSP paging reinitialization. Before
either can re-enter across a generation, the host and guest need a
contract distinguishing durable RAM and its tables from resettable
scratch, with an independently bound archive and accounted-for roots.
The private two-page low-initrd replay (`3bfc6e49`) has no such runtime
RAM contract. Neither this pause nor that replay enables feature bit 1.

### Private single-root allocator fixture

`HYPERLIGHT_PRIVATE_ALLOCATOR_TEST` is off by default. It requires the
paired two-vCPU host, no initrd, and the boot-only `GetRuntimeRamBase`
and `GetRuntimeRamSize` calls. Only the fixture's 192 MiB identity slot
at 8 GiB is accepted. Normal native startup still needs `GetExnStackTop`
before the allocator queries. The guest checks the bootstrap translations
before writing allocator metadata. Host backing ownership is established
by the host, not by this check.

The guest keeps the active bootstrap root in scratch; it does not allocate
a second root. Its new allocator metadata, managed frames and new lower
tables go in the separate slot. Ordinary threads share the adopted root.
The guest cannot clone, replace or destroy it, release the identity range,
or grow the allocator from scratch. DMA VMAs are unsupported. The host
drains and destroys the instance before releasing its backing. This mode
is not a restore path.

Use the native `tests/lifecycle/defconfig` with just the private option
added and build `WP08_CASE=ramstep`. The AP samples the backing of its
thread, stack, TLS, auxiliary stack and a heap allocation, then waits on
a timer. The host drives lowercase `step` (no arguments, empty `VecBytes`)
after `Yield`. The BSP checks the joined result, 152, before `Exited(0)`.

Use a separate build directory for `WP08_CASE=rampark` with the same
configuration. Before pairing, check that `step.o` references
`hl_private_rampark_step` and the linked debug ELF defines it. A stale
object without the hook can return an idle Yield without running work. Drive
two ordinary `step()` calls on the original instance. Each wakes one
already blocked futex waiter; neither wait has a timeout. After the
first call, require an empty `VecBytes` result, an indefinite `Yield`,
and no `Exited`. Before the next call the host must observe a retired
BSP halt, a retired indefinite AP park, the adopted CR3 on both CPUs,
and no outstanding work, wake, timer or interrupt in the checked host
state. The guest's idle flag is not evidence of retirement.

The fixed `rampark_sites` object labels six worker locations for bounded
translation checks: the gates, heap array, stack carry, TLS subtotal,
thread object and last byte of the auxiliary stack. Without bounded
placement, only the gates, heap array and thread have an independently
bounded VA window. Do not translate the other labels in that build.
The worker's stack is not the park continuation:
`ap_cpu[1].saved_sp` belongs to the idle thread. The second call must
wake the worker, which computes 167 from TLS, stack and heap; the BSP
requires exactly one completion before `Exited(0)`.

To bound the other labels, build `WP08_CASE=rampark WP08_BOUNDED_PARK=y`
in a separate directory. This variant uses the same workload and root.
Under the VAS lock, first-fit must place the entire mapping in one of
two fixed virtual windows (end exclusive):

| Mapping | VA window | Continuation labels |
|---|---|---|
| Anonymous | `0x1000000000` to `0x1000200000` | musl worker stack and TLS |
| Guarded stack | `0x1000200000` to `0x1000400000` | worker auxiliary stack and AP idle stack |

Each window spans one x86 leaf table's VA range. These are allocation
limits, not measured addresses or new backing. Stack guards count against
the limit. Exhaustion fails instead of spilling; the only explicit map
permitted is the non-replacing kernel heap at startup. For pairing, pin
the new ELF, verify the linked mapper (not just its compile flags), and
check each typed address against its window *before* translating it. Use
only the fixed metadata fields; never read the translation targets. A
successful translation witnesses the start byte, not an entire object.

This sequence does not change generations. A new entry would need the
BSP dispatch stack and logical yield thread, plus the AP resume entry
and boot stack, per-CPU GS, idle TLS, auxiliary stack, saved SP and VAS.
Refreshing BSP queue cursors and lazily resetting the AP lane does not
reconstruct those objects or the blocked worker. This is not a restore.

### Private table-pool boot

`HYPERLIGHT_PTBOOT` builds a different x86-64 ELF for a pinned host
launch. It does not enable snapshot resume. Use `tests/lifecycle/defconfig`
with that option, `WP08_CASE=stepwait`, two vCPUs and no archive. Do not
enable the older private allocator fixture. Run
`python3 tests/ptboot-link.py ELF ELF.dbg` (paths relative to this
directory) with GNU binutils to obtain the link inputs for the host plan.
The printed hash is an observation, not a policy pin.

The host maps the sealed boot description at the rounded load end; the
page is not BSS. BSP boot, dispatch, AP
start and AP park return all address it relative to RIP. Each incoming
stack must be writable before entry. Ordinary dispatch and park return
require the PAL descriptor tables of the live vCPU; they are not cold
entries. The linked AP entry stacks are contiguous and have no individual
guard page. A dispatch with ZF set is refused.

On separate fresh launches, `GetCmdLine` may return exactly
`ptboot.test=early-ro` or `ptboot.test=normal-ro`. Both request an
ordinary store to the same private read-only test byte. The first uses
the boot gate; the second uses the installed PAL vectors. Expect one
32-bit Abort on port 102, `0x48500003` or `0x48500004`, respectively.
Neither case returns a successful Halt. Omit both controls for `stepwait`.
Use a separate build directory and verify the linked `hyperlight_step_pump`
calls `hl_private_rampark_step`; that private hook is shared by the two
test builds, not by ordinary guests. The first `step()`
wakes the main thread to wait on a second futex. Only a later `step()`
can release that wait and start the original AP workload.
Require a nonterminal Yield between calls, an actual
timed AP park and park return, and one `Exited(0)` on the original VM.
No scratch replacement is part of this test.

`WP08_CASE=poolcycle` builds a separate native control for the same
two-CPU profile. Use a host-bound pool of at most 64 pages, with at least
five pages still free after startup. The workload selects a sparse
anonymous VMA by first fit; it does not request a particular GPA or
bootstrap prefix. It checks partial allocation rollback, existing leaves,
and successful data allocation with no table frames free.

The BSP removes a leaf table under the ordinary recursive VAS lock.
While AP1 makes progress on unrelated data, a different prefix cannot
use the retired frame. The outer unlock issues the normal shootdown.
Passive samples require AP1 online and first behind, then caught up to
the same generation while the frame is still queued. Neither CPU delays
or substitutes for the flush. After unlock the new prefix must get that
same pool ordinal. The test unmaps its VMA and checks the original pool
count and both bootstrap links. After AP1's timer and join, look for
`poolcycle: drained` **and the following nonterminal Yield**. The fixture
checks both reports and flushes stdout before it opens the final gate. Only a
subsequent ordinary Step may release the last waiter and exit. Counts and
output identify the test phase; they do not authorize a frozen graph.

`CONFIG_HYPERLIGHT_NATIVE_RSV` selects a separate, default-off build of
this workload. The read-only `HLRSVENV` object fixes the five placement
arenas and the data-relative record and buddy offsets. The heap claims its
first 16 pages before the VAS exists. Stacks, the sparse test and musl's
anonymous mapping use first fit within their own arenas. A stack guard
cannot be populated. An auxiliary stack is not published until its whole
body is backed. Removing a group holds its address and slot generation
until the outer paging unlock completes the shootdown.

`tests/ptboot-link.py` checks the envelope bytes against the exact link
and prints the eight scalar locations. The host must pin these inputs
before launch and verify the complete graph at a separately admitted
stopped boundary. This profile does not support general process mappings
or restore. It does not change the boot descriptor.

### Gate applications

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

`tests/lifecycle` is a native musl gate application. Build it on Linux:

    A=$PWD/plat/hyperlight/tests/lifecycle
    make A="$A" L="$MUSL" UK_DEFCONFIG="$A/defconfig" defconfig
    make A="$A" L="$MUSL" WP08_CASE=exec

`MUSL` names the companion checkout, not a musl source tarball. The
tested glue uses musl 1.2.3 and companion commit `95209996b2a4` on
public base `5fed64ecd7f8`. Use a separate build directory per case.
`main` returns with a live worker; `WP08_JOIN_MAIN=y` instead makes
the worker join the initial thread. `waits` checks futex requeue, fd
duplication and eventfd poll levels. `exec` calls `vfork` and `execve`,
checks descriptor inheritance, observes the child with `WNOWAIT`, then
reaps it. Its test loader enters linked native code, not a Linux ELF.
`exitexec` checks an exit requested during exec; `loanstop` checks shutdown
with a live vfork borrower. `notify` directs a blocked signal to a pthread
and reads it through signalfd; enable process signals and signalfd.
`nohalt` requires `LIBUKBOOT_MAINTHREAD_NOHALT`: a survivor must observe
the initial thread's exit before requesting an explicit machine halt.
`terminate` runs 32 pairs of concurrent thread termination requests,
checking that both destructors finish each time. `aphalt` requests
a machine halt from an AP with a runnable BSP; `WP08_AP_EXIT_GROUP=y`
uses `_Exit(0)` instead. Both cases require at least two CPUs.
Require boot admission, the guest pass marker and the host's `Exited(0)`.

`stepwait` parks a pthread on an AP timer. `sockwait` keeps one UDP
socket writable while an AP waits for input on another. After boot
the host calls `step`; for `sockwait` it sends the bytes 1 through 16
in separate datagrams, one per call after the first. The receiver
checks each byte before closing its socket. A call must return within
150 ms. A pass at boot alone does not test Step.

`udpjoin` exercises the devfs path with actual UDP loopback. Add
`LIBVFSCORE`, `LIBDEVFS`, `LIBHOSTFS` and `LIBUKRANDOM` to the lifecycle
configuration and build with `WP08_CASE=udpjoin`. Run the resulting
kernel with the SMP-enabled hluk `smp_kernel_boots_at_each_supported_count`
test, `HLUK_SMP_NET=1`, and `HLUK_SMP_VCPUS` set to 2, 4 and 8 in turn.
Two consecutive receivers wait for a datagram and return to `pthread_join`;
the fixture reports their observed CPU and requires an AP receiver.
