# SMP — running SavanXP on more than one core

> **Status: phases 0 to 4 done, on master. [Phase 5](#phase-5--taking-the-lock-apart--done),
> taking the big kernel lock apart, is done across slices 5.0–5.8 (2026-12-30).**
> 5.2 was closed on 2026-12-12 (writeback and reads run outside the lock, with
> its loose ends in [POLISH_ROADMAP.md](POLISH_ROADMAP.md#2-the-kernel-lock-slice-52));
> 5.3's leaf locks landed on 2026-12-12; 5.4's TLB wait and scheduler lock on
> 2026-12-26; 5.5's handle/object/pipe/address-space locks on 2026-12-27; and
> 5.5b (TLB/section/view/close), 5.6a/5.6b (block/RTC/file syscalls, per-volume
> `fs::VolumeGate`, FatFs `FF_FS_REENTRANT 1`, VFS per-node pinning), 5.7a/5.7b/5.7c
> (display/GPU, audio, input, network/NIC, IOAPIC leaf lock, fast `poll` and
> BKL-free GPU/PS/2/NIC IRQs) and 5.8 (interruptible BKL-free `fork` copy) all
> landed on 2026-12-30. Under 5.1, only the real-hardware tick measurement
> ([POLISH_ROADMAP.md](POLISH_ROADMAP.md#2-the-kernel-lock-slice-52), K-5)
> remains open (SxFS commits per operation landed on 2026-12-30). The 2026-12-29
> code and documentation audit (with its 2026-12-30 resolution note) is in
> [BKL_AUDIT.md](../../audits/BKL_AUDIT.md).
>
> Phase 0 landed as `smp::` ([smp.hpp](../../../include/kernel/smp.hpp),
> [smp.cpp](../../../arch/x86_64/smp.cpp)): the APs start, identify themselves by
> their own LAPIC ID and park in a `hlt` loop, and a ping IPI proves the ICR
> delivers. Verified on 4 cores in **both** APIC modes — x2APIC (`-cpu max`)
> and xAPIC (`-cpu qemu64`, the VirtualBox path; SMEP later broke `qemu64`,
> see phase 4, and `-cpu max,-x2apic` tests xAPIC now). Nothing schedules on
> them: from the outside the system behaves exactly as it did on one core.
>
> Phase 1 gave every core its own TSS and its own `smp::Cpu` (current process,
> idle, reschedule request), indexed by the TSS selector. Still nothing
> schedules on the APs.
>
> Phase 2 made every core run user processes, one at a time inside the kernel,
> under a single big kernel lock.
>
> **QEMU boots two cores by default** (`build.sh`, `run_qemu.py`,
> `run_smoke.py`, `shoot.sh`; `--smp 1` still gives one), and so does every
> smoke. [Why two, and what was measured](#two-cores-by-default).
>
> Phase 3 keeps the other cores' TLBs honest when a kernel page is unmapped —
> lazily, at lock acquisition, not with an IPI
> ([why](#phase-3--tlb-shootdown--done)). A boot self-test catches an AP reading a
> stale translation and proves the flush removes it.
>
> Phase 4 paid the debt around the lock without splitting it: a panic stops
> every core by NMI, uACPI has real locks, device interrupts go to the APs, and
> the lock counts its own contention per entry point (`smp-stats:`). The
> counters' first finding was QEMU's: under TCG, `pause` in the lock's spin
> made four cores crawl.
>
> Phase 5 is the plan for what remains, with what the counters say today, the
> conditions that start each slice, and what the lock quietly guarantees that a
> split has to guarantee some other way.

**What to read.** Changing kernel code that runs under the lock:
[Known traps](#known-traps),
[What the lock carries besides exclusion](#what-the-lock-carries-besides-exclusion)
and [The rules every slice keeps](#the-rules-every-slice-keeps). Starting a
phase 5 slice: [The slices](#the-slices). Reading the `smp-stats:` lines:
[Reading `smp-stats`](#reading-smp-stats). Checking a change:
[Verification](#verification). The phase sections before them record how each
piece was built.

The short version: **bringing up the other cores is the cheap part.** The
kernel has around 450 mutable globals and no lock discipline at all, so the
expensive part is deciding what protects them — and the answer, for a long
while, should be "one lock".

## Two structural advantages worth naming first

Two decisions already in the tree make SMP far cheaper here than in a typical
hobby kernel. Both should be defended rather than traded away.

**1. The kernel is already non-preemptible.** Every IDT gate is an interrupt
gate ([`cpu_init.cpp:16`](../../arch/x86_64/cpu_init.cpp:16)), the syscall gate at
vector `0x80` included, and nothing in the syscall path re-enables interrupts.
`IF` is 0 from the moment a process enters the kernel until it leaves. That is
a big kernel lock, implicitly held, with no code written to implement it. Phase
2 is not introducing a new concurrency model; it is writing down the one that
already exists and making it hold across cores.

**2. Syscalls never block on the kernel stack.** A syscall that cannot complete
records a state and returns `kBlockedResult`
([`process.hpp:213`](../../include/kernel/process.hpp:213)); the waker then **retries the
operation on the sleeper's behalf** and completes it — see
`wake_blocked_readers_for_pipe()`
([`process.cpp:726`](../../kernel/process.cpp:726)), which re-runs `try_pipe_read`
for every process parked on that pipe. There are no kernel threads halted
halfway down a call stack, no sleep queues holding kernel context, and no
stack-switching context switch: the scheduler picks a `SavedContext` and
`iretq`s into it (`pick_next_runnable()`,
[`process.cpp:594`](../../kernel/process.cpp:594)). A second core therefore needs
no second copy of anything the scheduler owns — only its own idea of which
process it is running.

## Inventory

### Already there

- **Local APIC**, in both modes: xAPIC through MMIO and x2APIC through MSRs,
  behind one pair of accessors
  ([`cpu_init.cpp:191`](../../arch/x86_64/cpu_init.cpp:191)). `local_apic_id()` is
  already exported.
- **A calibrated periodic LAPIC timer** with a PIT fallback
  ([`timer.cpp`](../../../arch/x86_64/timer.cpp)), and a tick handler that already
  returns the next context to run
  ([`timer.cpp:210`](../../arch/x86_64/timer.cpp:210)).
- **MADT parsing and IOAPIC programming** ([`ioapic.cpp`](../../../kernel/ioapic.cpp)),
  with interrupt source overrides resolved.
- **FPU/SSE state per process**, saved and restored on switch
  ([`cpu.hpp`](../../../include/arch/x86_64/cpu.hpp)) — already per-context, not per-CPU.

### Missing

| Gap | Where |
| --- | --- |
| No IPIs. The ICR is unimplemented, and the code says why: "no consumers while there is no SMP" | [`cpu_init.cpp:178`](../../arch/x86_64/cpu_init.cpp:178) |
| One global GDT, one global TSS. `set_kernel_stack()` writes the single `g_tss.rsp0` on every switch | [`cpu_init.cpp:117`](../../arch/x86_64/cpu_init.cpp:117), [`cpu_init.cpp:768`](../../arch/x86_64/cpu_init.cpp:768) |
| No per-CPU infrastructure: no `struct Cpu`, no GS base, no way to ask "which core am I" beyond the LAPIC ID | — |
| `parse_madt()` only handles type 1 (IOAPIC) and type 2 (ISO). Type 0 (Local APIC) — the CPU list — is skipped | [`ioapic.cpp:57`](../../kernel/ioapic.cpp:57), [`ioapic.cpp:143`](../../kernel/ioapic.cpp:143) |
| GSIs are routed to the BSP in physical mode, hardcoded | [`ioapic.cpp:262`](../../kernel/ioapic.cpp:262) |
| No spinlock primitive. The only lock in the kernel is a bare `__atomic_test_and_set` in SxFS | [`sxfs.cpp:148`](../../kernel/sxfs.cpp:148) |
| uACPI's spinlocks and mutexes are stubs that only save and restore `IF` | [`uacpi_glue.cpp:428`](../../kernel/uacpi_glue.cpp:428) |
| The vendored `limine.h` is a 197-line subset with no `limine_mp_request` | [`vendor/limine.h`](../../../vendor/limine.h) |
| QEMU is launched without `--smp`; every smoke runs on one core | [`build.sh`](../../../build.sh) |
| Scheduler state is global and singular: `g_current`, `g_idle`, `g_schedule_cursor`, `g_resched_pending` | [`process.cpp:61`](../../kernel/process.cpp:61) |

## Phase 0 — bring the APs up — **DONE**

**Goal:** the other cores execute kernel code and park in `hlt`. Nothing else
changes.

What it actually took, against the plan below:

- **The Limine path was the right call.** `limine_mp_request` went into the
  vendored header; the APs arrive in long mode, on their own stacks, on the
  same page tables — no real-mode trampoline, no identity mapping. The MADT
  type 0 path stays available behind the same `smp::` API if another bootloader
  ever matters.
- **The MP structures survive the boot for free.** They live in
  bootloader-reclaimable memory, which this kernel never reclaims —
  `memory::initialize` takes only `usable` regions
  ([`physical_memory.cpp:117`](../../kernel/physical_memory.cpp:117)). That removed
  the usual hazard of the bootloader's AP stacks being recycled underfoot.
- **Two things an AP must not do**, both found by reading before writing:
  `ltr` on the shared TSS (its Busy bit makes the second load a #GP), and
  `initialize_local_apic()`, which sets LINT0 to ExtINT — legal for exactly one
  core in the system, and the BSP already claimed it. Hence the narrower
  `ap_initialize_cpu()` / `ap_initialize_local_apic()` pair.
- **An AP cannot print.** The console is unprotected shared state, so the parked
  cores touch nothing but their own registers and atomics. The BSP does all the
  reporting.
- **Step 3 was not needed.** Limine gives each AP a stack, and a parked core
  does not outgrow it. Allocating kernel stacks belongs to phase 1, where the AP
  actually runs something.

**Delivered:** `smp: 4 cores reported, 4 online (bsp lapic 0, x2APIC)` and
`smp: ping IPI 3/3 ok` under `./build.sh smoke smoke --smp 4`.

The original plan follows.

1. Enumerate the CPUs. Two options: add `limine_mp_request` to the vendored
   header, or extend `parse_madt()` with entry type 0. The Limine path also
   hands over the APs already in long mode with their own stacks, which saves
   writing a real-mode trampoline and the identity mapping it needs — that is
   the single biggest saving available in this phase, and the reason to prefer
   it.
2. Write `send_ipi()` in `arch`, covering both APIC modes. The 64-bit
   x2APIC ICR is one MSR write; the xAPIC one is two MMIO writes, high word
   first, and needs the delivery-status poll.
3. Give each AP a kernel stack and park it.

**Deliverable:** `cpu: 3 APs online` in the boot log under `--smp 4`, with the
system otherwise behaving exactly as it does today. **Estimate: 2-3 days.**

## Phase 1 — per-CPU state — **DONE**

**Goal:** each core can hold its own current process, without any core yet
being allowed to schedule.

What it actually took, against the plan below:

- **One GDT, a TSS per core.** Not a GDT per core: every TSS descriptor sits in
  the one shared GDT, side by side from selector `0x28`, all installed by the
  BSP before any AP starts. Each core then loads its own with `ltr`.
- **Indexed by the TSS selector, not the LAPIC ID.** Each core has a different
  TSS loaded, so `str` names the core with a register read
  (`arch::cpu_index()`). The LAPIC ID is an MSR or MMIO read that can
  exit the VM under KVM on every access, and the current process is
  read dozens of times per syscall. `ltr` is privileged, so user space cannot
  change the answer. Each AP reads its selector back at boot and the BSP checks
  it: `smp: own TSS on 3/3 APs ok`.
- **`smp::Cpu` holds `current`, `idle` and `resched_pending`.** The 148
  references across `process.cpp` and both dispatchers now go through
  `this_cpu()`. `g_schedule_cursor` stays global on purpose: it is the cursor
  of the one shared queue that phase 2 puts under the lock.
- **Deferred: an idle process per AP.** Only the BSP has one. Whether the idle
  of an AP is a process like the BSP one (a process slot, an address space and
  16 KiB of kernel stack each) or a `hlt` loop in the kernel is a phase 2
  decision, and phase 2 is its first consumer.
- **Still not needed: kernel stacks per AP.** A parked AP never reaches ring 3,
  so its `rsp0` is never used.

Verified on 4 cores in both APIC modes, as in phase 0.

The original plan follows.

- **A TSS per CPU.** This is the hard requirement, not a nicety: `rsp0` is
  where the CPU lands on a ring 3 to ring 0 transition, and two cores sharing
  one `rsp0` corrupt each other on the first concurrent syscall.
- **A GDT per CPU**, because the TSS descriptor lives in it. The **IDT can stay
  shared** — it is written once during init and read-only afterwards.
- **`struct Cpu`**, indexed by LAPIC ID. Reading the LAPIC ID on kernel entry is
  slower than `swapgs`, but it is correct, it needs no MSR discipline in the
  entry stubs, and the entry paths are three
  ([`context.S`](../../../arch/x86_64/context.S)). Take the simple version first; a
  GS-based fast path is an optimization for later, and one that has to be
  designed against interrupt gates rather than `syscall`/`sysret`.
- **An idle process per CPU.** Today there is one `g_idle`
  ([`process.cpp:75`](../../kernel/process.cpp:75)); every core needs something to
  run when the ready queue is empty.
- Move `g_current` into `struct Cpu`. This is the change that touches the most
  call sites, and it is mechanical.

**Estimate: 3-5 days.**

## Phase 2 — the big kernel lock and the multi-core scheduler — **DONE**

**Goal:** all cores run user processes. Correct, with essentially no scaling.

What it actually took, against the plan below:

- **Five doors, not three.** The lock (`smp::lock_kernel()`, a ticket
  spinlock from [`spinlock.hpp`](../../../include/kernel/spinlock.hpp)) is taken by
  the syscall, timer and reschedule-IPI stubs in
  [`context.S`](../../../arch/x86_64/context.S), by `dispatch_external_vector` for
  device vectors, and by `handle_exception` for faults from ring 3 — a
  user page fault grows the stack or kills the process, and both are kernel
  state. The ping IPI does not take it: the BSP sends it during boot and waits
  for the acknowledgement.
- **Released after the stack switch, never before.** The stubs release it after
  `movq %rax, %rsp`, and `resume_context` after loading the new `rsp`.
  Releasing it in C, still on the outgoing process's kernel stack, lets another
  core resume that process; its next syscall lands at the top of the very stack
  the first core is still executing on.
- **Boot runs without the lock.** The APs are parked until
  `process::start_init()`, so there is nobody to exclude; `start_init` takes it,
  creates the idles and releases the APs with `smp::start_scheduling()`.
- **Sleeping inside the kernel was the real work.** Four places did `sti; hlt`
  in the middle of a syscall — the idle's `SYS_YIELD`, the network stack's
  `wait_for_tick`, the PC speaker's beep and `tty::read_line` — and one driver
  (the PS/2 LED update) turned interrupts back on unconditionally from inside
  the tick. All now go through `smp::wait_for_interrupt()`, which releases the
  lock around the `hlt`, or save and restore `IF`.
- **A context preempted in ring 0 is pinned to its core.** A process sleeping
  in `wait_for_interrupt` can be preempted by the tick with its context in the
  middle of a syscall. That context is only resumed on the core it slept on
  (`runnable_here()` in [`process.cpp`](../../../kernel/process.cpp)): the kernel code
  around it — `cpu_index()` is deliberately fusable by the compiler — assumes
  the core does not change during one kernel entry.
- **The idle of an AP is a process, like the BSP's.** Deferred from phase 1.
  The scheduler only knows how to return to a `SavedContext`, so an in-kernel
  `hlt` loop would have needed a second way out of the kernel. Each idle costs
  a process slot, 16 KiB of kernel stack and two pages; each core returns only
  to its own.
- **One clock, N preemption timers.** Each AP starts its LAPIC timer with the
  BSP's calibrated count (`timer::start_on_secondary()`). Only the BSP's tick
  advances `timer::ticks()` and does the system's periodic work — sleeper and
  timeout scans, device service, input polling, `timer-stats`. With N cores
  adding to it, everything paced in ticks would run N times too fast.
- **Killing a process that runs on another core is deferred.** Its kernel
  stack and page tables are live over there. `terminate_process` marks it
  (`exit_requested` since threads; a per-thread `kill_pending` before) and
  sends the reschedule IPI; the owning core terminates it on its next return
  to ring 3 — the IPI itself, the next tick, or the end of the syscall it was
  in.
- **No reschedule IPI for wakeups.** See
  [the trap below](#known-traps): the same-core handoff stays, and an idle core
  picks up whatever is left in the queue on its own tick, at most 1 ms later.
  The IPI exists, but only kills use it, and since slice 5.2 the BSP's tick:
  what that tick wakes (sleepers, wait timeouts, timers) goes to a free idle
  core by IPI, or takes the BSP from its current thread if no core is free.
  Wakeups from system calls, the RPC case below, are unchanged.
- **CPU accounting counts every core.** `cpu_ticks_total` is now the ticks that
  found a process running on *any* core, so one tick still increments exactly
  one process; `cpu_online` is the number of cores that schedule, which is also
  the number of idle processes. [Details](../../userland/SYSTEM_MONITORING.md#more-than-one-core).

**Delivered:** `smp: scheduling on 4 of 4 cores` under
`./build.sh smoke smoke --smp 4`,
and `smptest` in the smoke suite: it sees a child in `State::running` from
inside its own syscall — impossible on one core — kills a child spinning on
another core, and runs a pipe ping-pong.

**One measurement to keep: the lock is held across disk I/O.** On the
development host (an i5-2400, 4 logical CPUs) `windowd-smoke` passes at
`./build.sh smoke windowd-smoke --smp 2` under the available accelerators but
fails at `./build.sh smoke windowd-smoke --smp 4`: its size-hint check assumes
`progman` finishes its startup scan of `/` within 60 frames.
That scan is ATA PIO inside syscalls, under the lock; with four vCPUs on four
host CPUs, the cores spinning for the lock take host time from the thread that
emulates the disk, and `progman` measured more than 1.8 s of CPU without
getting there. Nothing is lost or corrupted — it is phase 4's problem showing
up early, and the reason not to size `--smp` to every host CPU.

**Not done:** TLB shootdown, which became [phase 3](#phase-3--tlb-shootdown--done).
Also still pending: a `panic` on one core does not stop the others, and every
device interrupt still goes to the BSP (phase 4).

The original plan follows.

- **A real spinlock** in `include/kernel/spinlock.hpp`: a ticket lock that saves
  and restores `IF`, with `pause` in the spin body. Recursion is not needed if
  the acquisition points are the entry points and only the entry points.
- **Take the BKL on kernel entry, release it on exit.** There are exactly three
  doors, which is why this is tractable: `savanxp_handle_syscall`,
  `savanxp_handle_timer_interrupt`
  ([`timer.cpp:228`](../../arch/x86_64/timer.cpp:228)) and
  `dispatch_external_vector`
  ([`cpu_init.cpp:280`](../../arch/x86_64/cpu_init.cpp:280)).
- **A shared ready queue under the BKL.** `pick_next_runnable()`
  ([`process.cpp:1147`](../../kernel/process.cpp:1147)) must skip processes already
  running on another core, so `Process` grows an owning-CPU field. Without it,
  two cores resume the same `SavedContext` and the process forks in place.
  `has_runnable_non_idle()` ([`process.cpp:1138`](../../kernel/process.cpp:1138))
  needs the same treatment, or an idle core spins waking itself for a process
  another core is already running.
- **A reschedule IPI.** `resched_pending`
  (per core since phase 1, in [`smp::Cpu`](../../../include/kernel/smp.hpp))
  currently hands the CPU to a
  woken process on the syscall return path. When the waker and the target are on
  different cores, that becomes an IPI to the core running something less
  urgent — or, in the first cut, nothing at all: the next tick will pick it up,
  at the cost of latency.
- **Release the BKL around the idle `hlt`**, or the idle core holds the lock and
  the machine stops.

Once user processes run on more than one core,
[asynchronous present](../../desktop/GRAPHICS_PERF.md#asynchronous-present) is ready to turn
the compositor round trip into real overlap. It was implemented and measured
on one core, and reverted only because one core has nothing to overlap with.

This phase is where the debugging lives. **Estimate: 1-2 weeks.**

## Phase 3 — TLB shootdown — **DONE**

What it actually took, against the plan below: **no IPI at all.**

- **The planned IPI deadlocks under the BKL.** The core that unmaps holds the
  lock; the cores it would wait on are, as often as not, spinning for that same
  lock with `IF=0` — interrupt gates — and never take the IPI. Waiting without
  the lock would work, but it would mean dropping the lock in the middle of an
  unmap.
- **The BKL already gives the ordering the IPI was for.** Every access to kernel
  memory that can be unmapped happens with the lock held, so a core only has to
  be current *before it takes the lock*, not at the moment of the unmap.
  `unmap_kernel_page` bumps a global generation; `smp::lock_kernel()` calls
  `vm::sync_kernel_tlb()`, which flushes this core's TLB (toggling `CR4.PGE`,
  so global pages go too) when its generation is behind. The cost is one
  comparison per lock acquisition and one full flush per core per batch of
  unmaps, which are rare: the compositor's display surface, uACPI regions.
- **Today no correct code needed it** — the audit that preceded the change.
  The kernel mapping window is a bump allocator (`g_kernel_mmio_next` only
  grows), so an unmapped kernel VA is never mapped again; a stale translation
  could only be used by a use-after-unmap bug, which on one core faults and on
  several silently reads freed memory. The generation check turns that back into
  a fault, and it keeps the system correct the day the window starts reusing
  addresses, which it will have to eventually: the window never gives back
  address space, nor the page tables under ranges that were unmapped. A
  driver that stops and starts again does not grow it: its register windows
  come from `vm::map_device_registers`, which keeps them and hands the same
  window back ([DRIVER_LIFECYCLE.md](../../kernel/DRIVER_LIFECYCLE.md)).
- **User space needs no mechanism, but the reasons are now rules.** The
  argument below holds, and is written down next to `sync_kernel_tlb()` in
  [`vmm.hpp`](../../../include/kernel/vmm.hpp): an address space is loaded on at most
  one core, a process switch reloads `CR3`, and only the space of the process
  running *here* or of one running *nowhere* is ever unmapped. Deferring the
  kill of a process that runs on another core (phase 2) is what keeps the last
  part true.
- **Proven at boot, not argued.** `smp::selftest_tlb()` has an AP read a kernel
  page, retargets that page to another physical page on the BSP
  (`vm::retarget_kernel_page`), and reads again: `smp: lazy TLB ok (before
  0xa1, unsynchronized 0xa1, synchronized 0xb2)`. The unsynchronized read
  returning the old byte is the stale translation, observed under the supported
  accelerators; the synchronized one is the fix.

**Threads ended the user-space half of that argument.** Two threads of one
process on two cores share an address space, so "loaded on at most one core"
no longer holds; phase 2 of [THREADS_ROADMAP.md](../done/THREADS_ROADMAP.md) replaced
it with a user shootdown built the same way: an IPI that nobody waits for, a
flush at the next `lock_kernel()`, and pages freed only after every core
involved has flushed.

**The rule this leaves for phase 4:** the moment any code touches unmappable
kernel memory without the lock, the lazy flush stops being enough, and the IPI
comes back — designed against cores that wait for locks with interrupts
enabled.

The original plan follows.

`map_page`/`unmap_page` invalidate only when the current `CR3` matches the space
being modified ([`vmm.cpp:473`](../../kernel/vmm.cpp:473),
[`vmm.cpp:499`](../../kernel/vmm.cpp:499)). Two different exposures:

- **User space: mostly safe by construction.** There were no threads when this
  was planned, so an address space was loaded on at most one core at a time, and
  every unmap path runs on behalf of the process that owns the space while
  holding the BKL. A `CR3` reload flushes non-global entries, so a core that ran
  the process earlier does not keep stale entries. Native threads lifted the
  one-core rule with a user-space shootdown
  ([THREADS_ROADMAP.md](../done/THREADS_ROADMAP.md#phase-2--the-address-space-on-many-cores--done)).
- **Kernel space: a real requirement.** `create_address_space()` copies the
  kernel PML4 entries into every new space
  ([`vmm.cpp:406`](../../kernel/vmm.cpp:406)) — those entries point at *shared*
  lower tables, so a kernel mapping change propagates to every space and every
  core. And `map_kernel_pages`/`unmap_kernel_pages`
  ([`vmm.cpp:698`](../../kernel/vmm.cpp:698)) are called **at runtime**, not only
  during init: the GPU drivers map and unmap surface backing on every import and
  destroy ([`virtio_gpu.cpp:2269`](../../kernel/virtio_gpu.cpp:2269),
  [`fb_gpu.cpp:667`](../../kernel/fb_gpu.cpp:667)).

So: an invalidation IPI, broadcast on kernel-range changes, with the initiator
waiting for acknowledgement before it reuses the physical page. **Estimate: 2-4
days.**

## Phase 4 — the debt around the BKL, and a way to measure it — **DONE**

**Goal, as narrowed when it started:** close what phase 2 left owed — a panic
that stops only one core, uACPI's placeholder locks, every device interrupt on
the BSP — and build the measurement the rule below asks for. **Split nothing
without it.** The only contention ever measured (`windowd-smoke --smp 4`
failing on the lock held across ATA PIO, [above](#phase-2--the-big-kernel-lock-and-the-multi-core-scheduler--done))
no longer reproduced when the phase started: the disk is AHCI with DMA now,
and the test passes.

What it actually took:

- **A panic stops every core.** `panic()` and a ring-0 exception call
  `smp::stop_other_cores()` before printing: one core claims the stop with a
  compare-and-swap, sends every other online core an NMI (`arch::send_nmi`,
  delivery mode NMI on the same ICR path as `send_ipi`) and waits, bounded,
  for each to acknowledge. The NMI is what makes it work: a core spinning for
  the kernel lock the panicking core still holds has `IF=0` and would never
  take a normal IPI. The NMI handler checks `smp::stopping()` before anything
  else and halts with NMIs blocked. Two cores failing at once: the loser halts
  quietly and the winner reports. The panic ends with
  `smp: other cores stopped (n/n)`, or `NOT stopped (k/n)` if some did not
  answer. `panic-smoke` crashes the kernel on purpose through
  `POWER_IOC_PANIC` on `/dev/power` (system identity only) and waits for that
  line: 1/1 on two cores, 3/3 on four, in both APIC modes.
- **The lock counts its contention, per door.** `smp::lock_kernel(Door)`
  records, for syscall, timer, reschedule IPI, device IRQ, ring-3 fault, the
  retake after `wait_for_interrupt` (`wake`) and the scheduler start
  (`other`): acquisitions, how many found the lock taken, cycles waited and
  cycles held. `sync::acquire` now says whether it waited. The BSP's tick prints
  it next to `timer-stats:`, every 2000 ticks, [read like this](#reading-smp-stats).
  The counters live under the lock they measure, so they cost three `rdtsc`
  per acquisition (before and after acquiring, and on release) and no atomics
  on that path.
- **The first thing it measured was not the kernel: it was `pause` under TCG.**
  With four cores under TCG the smoke timed out, the guest saw 75-83% of its
  ticks lost, and `smptest`'s pipe ping-pong took 37 s (the 1.1 s measured in
  phase 2 was on another host and QEMU). The counters said the lock was
  *held* 22% of the time while the cores spent 92% of theirs *waiting* for it:
  a lock mostly free that nobody manages to take. QEMU's TCG emulates `pause`
  by leaving translated code through its global lock, so four cores spinning
  with `pause` queue behind each other inside QEMU, holder included. Without
  `pause` in the spin, the same smoke passes in 35 s and the ping-pong takes
  0.37 s. `pause` stays on hardware and under KVM, where it is what lets KVM's
  pause-loop exiting run a preempted holder instead of the spinner (0.023 s for
  the ping-pong there): `arch::lock_spin_hint()` drops it only when CPUID's
  hypervisor leaf says `TCGTCGTCGTCG` (`cpu: QEMU TCG, the kernel lock spins
  without pause`). Only the lock's spin changes; device polling keeps `pause`.
- **uACPI has real locks.** Spinlocks are ticket locks that clear `IF` first, as
  the API asks; mutexes take a compare-and-swap and spin until their timeout;
  events count with atomics; and `uacpi_kernel_get_thread_id` returns the
  running thread (a per-core number during boot, before there is one). Under the
  BKL none of them ever waits — whoever holds a uACPI lock is inside uACPI, and
  so holds the kernel lock — so they are what keeps uACPI correct the day it
  runs without the BKL, not a fix for today. An infinite mutex wait that lasts
  5 s panics: by then two cores are waiting on each other.
- **Device interrupts go to the APs.** `route_gsi()` still targets the core that
  routes, which during boot is the BSP; `smp::start_scheduling()` then calls
  `ioapic::spread()`, which rewrites each routed GSI's destination round-robin
  over the scheduling APs (`ioapic: GSI 1 (vector 51) -> lapic 1`). Not earlier:
  a parked AP that took a device IRQ would run the driver alongside a boot that
  holds no lock. The BSP is left out because its tick already does the
  system's periodic work. A keyboard IRQ was observed handled on core 1, and
  `kbd-smoke` passes. Two limits, both written next to `ioapic::kMaxDestination`:
  - **An APIC ID above 254 gets no device interrupts.** An IOAPIC entry names
    its destination in 8 bits (255 is broadcast). Logical destination mode, the
    remedy the original plan named, does not help in x2APIC mode, where logical
    IDs are 32 bits; the remedy is interrupt remapping (VT-d / AMD-Vi) with
    entries that name 32 bits. AMD-Vi remapping exists now
    ([IOMMU.md](../../kernel/IOMMU.md#interrupt-remapping-m4)), but with
    32-bit entries, which name 8 bits as well. Such cores are skipped.
  - **MSI-X stays on the BSP.** virtio-gpu programs its MSI-X entry at boot,
    before the APs schedule; moving it means rewriting that entry afterwards,
    and nothing measured asks for it.
- **A bug from v0.4.0: no SMEP, no APs.** Verifying in xAPIC mode with
  `-cpu qemu64` found every AP offline. `ap_initialize_cpu()` required SMEP
  outright since the commit that enabled it, while the BSP treats it as
  optional; on a processor without SMEP the system had quietly run on one core.
  The APs now mirror the BSP ([KERNEL_SECURITY.md](../../kernel/KERNEL_SECURITY.md)).
  `-cpu max,-x2apic` is the better way to test xAPIC: it drops only the x2APIC.

**Not done, on purpose: splitting the BKL**, which became
[phase 5](#phase-5--taking-the-lock-apart--done). Each subsystem is split when
`smp-stats` shows it is the one, and not before. What the counters showed when
this phase closed is [below](#what-the-counters-showed); the candidates, in the
order the global counts suggest, and what each split must respect, are the
original plan that follows. One rule from phase 3 travels with every split: the
moment code touches unmappable kernel memory without the lock, the lazy TLB
flush stops being enough and the IPI comes back.

### Reading `smp-stats`

```
smp-stats: window=3826 ms acq=24559 contended=10% wait=38% of 4 cores (max 689221 us) held=54% (max 690095 us, syscall #59 posix)
smp-stats: doors acq/wait ms/held ms: syscall=8675/4313/2477 timer=8039/2945/69 resched=0/0/0 irq=0/0/0 fault=447/0/4 wake=7316/60/7 other=0/0/0
smp-stats: top held ms/max us/calls: native#4117=702/4156/48324 posix#39=391/5778/12696 native#4104=45/2459/60414 posix#43=45/2899/12081 report=38116 us
```

- `contended` is the share of acquisitions that found the lock taken.
- `wait` is time spent spinning, against **every** scheduling core's time:
  100% would be all cores spinning for the whole window.
- `held` is time the lock was held, against **one** core's time: it is held by
  one core at a time, so 100% means it was never free. A `held` near 100% is a
  lock that is the bottleneck; a `wait` far above `held` is a lock that is free
  but not being taken, which is what the TCG `pause` problem looked like.
- The longest hold names its door and, for a syscall, its number and subsystem
  (`handle_syscall` tags it); `#59 posix` is `SAVANXP_SYS_FSCHECK`.
- The second line splits acquisitions, milliseconds waited and milliseconds held
  by door. Silent on one core.
- The third line, added when phase 5 was planned, names the four syscalls that
  held the lock the most **in total**: milliseconds held, their longest hold
  in microseconds, and how many calls. `native#4117` is `SXN_SYS_DEVICE_CONTROL`
  (`0x1015`), `posix#39` is `SAVANXP_SYS_POLL`. A native call is `native#N`
  whichever subsystem's process makes it (a POSIX program's
  `SXN_SYS_WRITE_IF_UNCHANGED` included). This is the line that says
  which subsystem a split would relieve; the longest hold only says who froze
  the others once.
- Linux system calls (SSLX) appear as `linux#N`, with Linux's own numbers
  (`linux#1` is `write`). They enter through the invalid-opcode trap, the
  fault door, and are counted as `syscall` once the kernel recognizes the
  instruction (`smp::reclassify_lock_hold`). The `top held` table has a row
  per subsystem, sized from `subsystem::Id`, so a new subsystem cannot be
  left out of it.
- `report=` is what the previous report path cost: from the tick's lock
  acquisition through printing, `timer-stats:` included, with the lock held.
  Resetting the hold at the end keeps that hold time out of the hold totals of
  the window it opens — before, it was the "longest hold" of every quiet window,
  25-40 ms under KVM — but the elapsed printing time stays in that window's
  denominator, and the other cores' wait behind it is real and stays in `wait`.
- `unlocked=` counts the calls dispatched through the unlocked fast path
  (slices 5.4b–5.7c). A call may still take the big kernel lock briefly for a
  subsystem recheck or to finish a stopping or user-resume path, so this is not
  a strict "never acquired" count. `unlocked_irq=` counts device interrupt
  vectors dispatched without taking the big kernel lock (slices 5.7b–5.7c). The
  finer locks print their own lines in the same `acq`/`contended`/`wait`/`held`
  shape: `sched-lock` (scheduler), `handle-lock` (per-process handle tables),
  `pipe-lock` (pipes), `obj-pool-lock` (event/timer/section/semaphore/port/
  thread-object tables and ports), `space-lock` (per-address-space page tables),
  `tlb-lock` (user TLB shootdown/deferred views), `block-lock` (block queue and
  cache), `gpu-lock` (display/GPU), `audio-lock` (audio), `input-lock` (input
  and PS/2) and `net-lock` (network/NIC).

### What the counters showed

Measured on a Ryzen 5 1600 (12 logical CPUs), QEMU 11.1, when phase 4 closed.
Windows of 2000 ticks; ranges are over the windows of one run (for `smoke`,
over the first, busiest window of two runs).

| Run | `contended` | `wait` | `held` | Longest hold |
| --- | --- | --- | --- | --- |
| `windowd-smoke`, KVM, 2 cores | 28-36% | 15-21% of 2 | 46-84% | up to 76 ms, `SXN_SYS_SPAWN_STDIO` |
| `windowd-smoke`, KVM, 4 cores | 28-56% | 1-40% of 4 | 6-87% | up to 67 ms, `SXN_SYS_SPAWN_STDIO` |
| `smoke`, KVM, 4 cores | 10-22% | 38-43% of 4 | 54-60% | 0.7-0.8 s, `SAVANXP_SYS_FSCHECK` |

- **The desktop smoke keeps the lock busy.** While `windowd-smoke` launches
  its programs one after another, the lock is held up to 87% of the time, and
  the longest holds are program launches: `SXN_SYS_SPAWN_STDIO` reads the
  image from disk and maps it without letting go, 50-76 ms each. Next come
  `SXN_SYS_DEVICE_CONTROL` calls, the compositor's GPU requests, up to 12 ms.
  Those are the first candidates the counters name: image loading (storage and
  the VFS under it), then the GPU path. In the quiet window after the launches,
  `held` drops to 6%.
- **`SYS_FSCHECK` is the longest single hold**, 0.7-0.8 s: the smoke's
  `fscheck` walks the whole filesystem in one syscall. A test tool, not a
  workload; it is the reason the `smoke` row's maximum is not worth chasing.
- **Under TCG, `wait` overstates.** On two cores under TCG, `taskbar-smoke`
  showed `wait=53%` of two cores with `held=29%` — more waiting than there was
  holding to wait for, which two honest cores cannot produce. Under KVM the
  same smokes keep `wait` below `held`. The likely mechanism, not confirmed in
  QEMU's source: a vCPU spinning with `IF=0` while an interrupt is pending goes
  through QEMU's global lock on every block of translated code, and stalls there
  with the kernel lock already free. Read TCG's `wait` as an upper bound and act
  on KVM's.

The original plan follows.

Open-ended, and deliberately last. The BKL is correct; it just does not scale.
Splitting it is a per-subsystem campaign, and each subsystem should only be
split once there is a measurement showing it is the contended one.

The order suggested by the global counts (`kernel/` and `arch/` hold roughly 450
mutable globals) is: `physical_memory` (`g_regions`), `heap` (`g_first_arena`),
the handle table in `object`, pipes, `vfs`/`sxfs`, `tty`/`console`, `clipboard`,
`net`, then the drivers.

**The drivers are the bulk of the work, not the core kernel.**
[`virtio_gpu.cpp`](../../../kernel/virtio_gpu.cpp) is 3876 lines with 47 globals, a
hand-rolled `AtomicSectionGuard` whose spin limits have never actually contended
([`virtio_gpu.cpp:577`](../../kernel/virtio_gpu.cpp:577)) and a recovery path that
assumes it is alone. [`ps2.cpp`](../../../kernel/ps2.cpp) has 40 globals.
[`rtl8139.cpp:182`](../../kernel/rtl8139.cpp:182) states outright that its critical
section is only atomic on a single core. The AC'97 driver is polling with no IRQ
of its own, and its feed loop is written against a scheduler that cannot preempt
it.

Also in this phase: real spinlocks and mutexes for uACPI
([`uacpi_glue.cpp:428`](../../kernel/uacpi_glue.cpp:428)), and IOAPIC routing that
picks a destination CPU instead of pinning to the BSP
([`ioapic.cpp:262`](../../kernel/ioapic.cpp:262)) — including logical destination
mode, since an x2APIC ID does not necessarily fit in the 8 bits the current
write uses.

## Phase 5 — taking the lock apart — **DONE**

*(Slices 5.0–5.8 completed on 2026-12-30; K-5 and K-9 verified on the Ryzen 5
1600 in Build 1302 on 2027-01-01. SxFS commits per operation landed on
2026-12-30. A new follow-up, K-10 in [POLISH_ROADMAP.md](POLISH_ROADMAP.md#2-the-kernel-lock-slice-52),
tracks BSP tick loss when unlocked USB/storage polling runs with `IF=0` on CPU 0.)*

**Goal:** kernel work on one core stops excluding kernel work on another, one
subsystem at a time, and no device wait freezes the machine. Every slice
boots, passes the suite and can be measured on its own, as in phases 0 to 4.

### The measurement that was owed

Phase 4 ended on a question: the lock is busy under a smoke that launches a
dozen programs back to back, but does a desktop in use feel it? Measured on a
Ryzen 5 1600 (12 logical CPUs), QEMU 11.1 under KVM, AHCI, `tools/shoot.sh
--accel kvm` scenarios, windows of 2000 ticks. `held` and `wait` are the range
over the windows of one run; "syscalls" and "tick" are the share of one core
the lock was held from each door over the whole run.

| Run | Cores | `held` | `wait` | Syscalls | Tick | Longest syscall hold |
| --- | --- | --- | --- | --- | --- | --- |
| `desktop` (idle) | 2 | 7-11% | 0-1% | 3.3% | 5.9% | 7 ms, `SAVANXP_SYS_WRITE` |
| `files` | 2 | 6-13% | 0-2% | 3.8% | 5.6% | 19 ms, `SAVANXP_SYS_SPAWN` |
| `webview` | 2 | 5-14% | 0-2% | 4.4% | 6.1% | 20 ms, `SAVANXP_SYS_SPAWN` |
| `console` | 2 | 5-12% | 0-3% | 4.0% | 5.9% | 14 ms, `SXN_SYS_WRITE` |
| `startmenu` | 2 | 7-16% | 0-3% | 5.0% | 6.2% | 16 ms, `SAVANXP_SYS_SPAWN` |
| `startmenu` | 4 | 7-19% | 1-5% | 5.4% | 7.2% | 19 ms, `SAVANXP_SYS_SPAWN` |
| `nightwood` (a game, ~80 fps, sound) | 2 | 7-13% | 0-2% | 4.7% | 4.7% | 17 ms, `SAVANXP_SYS_SPAWN` |
| `nightwood` | 4 | 9-14% | 0-3% | 5.2% | 6.3% | 17 ms, `SAVANXP_SYS_SPAWN` |
| Gfx Demo's `spin`, 60 s (display path saturated, ~5 400 fps) | 2 | up to 68% | up to 20% | 35% | 4.4% | 20 ms, `SAVANXP_SYS_SPAWN` |
| the same | 4 | up to 66% | up to 8% | 35% | 5.7% | 17 ms, `SAVANXP_SYS_SPAWN` |
| `cp` of a 4 MB file, desktop otherwise idle | 2 | **97-99%** | **48-49%** | — | — | **2.3 s**, the idle's `SAVANXP_SYS_YIELD` |
| `spin` plus that `cp` | 2 | 96-99% | 48-50% | — | — | 338 ms, `SAVANXP_SYS_WRITE` |
| `spin` plus that `cp` | 4 | up to 99% | up to 74% | — | — | 183 ms, `SAVANXP_SYS_WRITE` |

What it says:

- **A desktop in use leaves the lock free about nine tenths of the time.**
  Every syscall of every process together holds it 3-5% of one core; nobody
  waits (0-3%). Going from two cores to four changes nothing. There is no
  contention here for a split to remove.
- **The biggest holder on a calm desktop is not a syscall: it is the BSP's
  tick**, 5-7% of a core, more than all syscalls together. A thousand times a
  second it polls the display, the input drivers and the audio codec and
  walks the thread table several times, 60-80 µs each under KVM, where every
  port read leaves the VM.
- **The longest holds on a calm desktop are the diagnostics.** `timer-stats:`
  and `smp-stats:` cost 20-45 ms every two seconds, and the stats lines
  `windowd` and `compositord` write to `/dev/serial` 7-15 ms each:
  `serial_write_char()` waits for the UART a character at a time, with the
  lock held and interrupts off. Before `report=` existed
  ([reading `smp-stats`](#reading-smp-stats)) the report's own print was the
  "longest hold" of every quiet window. On hardware with a real COM1 at 38400
  baud the same lines cost more, not less.
- **Launching a program holds the lock 13-28 ms.** The 50-76 ms of phase 4's
  reading are gone with the block read cache; what is left is one or two
  frames, once per launch.
- **The display path is the only kernel work that scales with use**, and only
  in a benchmark: `spin` drives `SXN_SYS_DEVICE_CONTROL` (the compositor's
  present, ~14 µs a call) and POSIX `poll` (~30 µs a call) hundreds of
  thousands of times and keeps the lock held 60-68%. At 60 frames a second the
  same path is under 1%.
- **Storage is the exception, and it is not a matter of contention.** Copying
  4 MB took about 50 s, with the lock held 97-99% of that, the compositor at
  2 frames a second and the tick clock losing 87% of its ticks — the system's
  time ran eight times slow. The copy was 1 018 `write` calls; a commit has
  four ordering points and QEMU turns each device flush into an `fsync` of the
  image on the host ([SXFS_ROADMAP.md](SXFS_ROADMAP.md)). [Block writeback](../../kernel/BLOCK_WRITEBACK.md) moved those waits
  out of the writer, but not out of the lock: the idle core's
  `SAVANXP_SYS_YIELD` drains the queue (one hold of 2.3 s), and once the queue
  passes its 8 MiB cap the writer drains it itself (`make_room`, 39 ms per
  `write` on average, up to 338 ms). Either way a core polls the disk with the
  kernel lock held and `IF=0`, which freezes one core as surely as four. The
  figures depend on what an `fsync` costs on the host; the shape does not.

### Verdict: not yet for the split, now for storage

**Splitting the lock by subsystem waits.** The reasons, in order of weight:

1. **There is nothing to win on anything measured except storage.** A lock
   held 10% and waited on 1% bounds the gain of a perfect split at about that
   1%.
2. **Nothing in user space would collect it.** Processes are single-threaded
   with three exceptions (Nightwood's and Sound's audio threads, and ports
   through pthreads); what runs in parallel is distinct processes, and they
   spend 3-5% of their time in the kernel.
3. **The cost is at its highest now.** The kernel has no lock discipline to
   extend, the lock carries more than exclusion
   ([below](#what-the-lock-carries-besides-exclusion)), and the suite runs
   under TCG, which cannot show a memory-ordering race. Splitting locks before
   there is contention is how a kernel acquires races it cannot reproduce;
   that sentence from [the end of this document](#is-it-worth-it) still holds.
4. **The cheap gains need no new lock.** The tick, the serial port and the
   commit count are all shorter holds of the same lock (slice 5.1).

**Storage does not wait**, because what it needs is not a finer lock but a
device wait that happens outside the lock and with interrupts on (slice 5.2).
That is also the first real split, the one phase 2's `windowd-smoke --smp 4`
failure already pointed at, and the one every later slice learns from.

**What reopens the rest.** Any one of these, read under KVM or on hardware,
never under TCG:

- `held` above 50% for consecutive windows, with `wait` above 10% of the
  cores, in something a person does — not a smoke, not `spin` — after 5.1 and
  5.2 have landed. The `top held` line names the subsystem.
- A syscall whose longest hold stays above a frame (16 ms) in normal use and
  cannot be shortened by deferring the work, the way block writeback did.
- A consumer that needs the kernel in parallel: a port that does I/O from
  several threads (a browser engine, or Xash3D if it ever loads on a thread;
  today's port does not), overlapping storage requests
  ([DRIVERS_ROADMAP.md](DRIVERS_ROADMAP.md), D4), a network server.
- More than two cores by default.

**5.3 starts by decision, not by a trigger (2026-12-12).** None of the
triggers above is met. With 5.2 closed, the maintainer chose to go on with
the split, its preconditions first: the rank check and the routine KVM run
that slice 5.0 owed are in place, and 5.3 comes next. That does not answer
the reasons above, it accepts them: 5.3 buys nothing by itself, and its
locks are taken under the kernel lock where they never wait, so the risk the
third reason names starts at 5.4, the first slice that runs code without the
kernel lock. Whether 5.4 starts on a decision too is decided when 5.3 is
done, with its measurements in front of it.

### What storage under the lock sounds like

Measured on 2026-11-18, while finding out why `audio-preferences` fails. It
turned out to be the clearest user-visible cost of the lock so far, and it is
what makes 5.2 the next job rather than a later one. On hardware it shows as
short audio dropouts while something touches the disk, worse on older
machines. That was reported on hardware, but not measured there.

**The scenario.** `./build.sh smoke audio-preferences` plays a continuous
source through `audiod` on HDA while it captures and saves preferences. It has
failed since it was introduced (`b4c02b9a`: 1 pass in 5 here), in three ways
that depend on host load:

- the recorded output has a silence gap of 31-59 ms (the limit is 20 ms);
- capture drops frames;
- capture reads fail.

Under KVM it fails less often, but it still fails. The test is right: it
measures a real stall.

**The mechanism.** It is the same as the `cp` row of the table above, at a
smaller scale. When a core has nothing to run, the idle's `SAVANXP_SYS_YIELD`
runs one `block::writeback_step()` (up to 64 KiB, or a device flush) with the
kernel lock held and the disk polled. Each of `audiod`'s system calls on the
other core waits for that step, so a loop iteration that needs a few calls
stalls for a few steps. Its device queue drains, and the HDA stream underruns.
The preference saves the scenario makes are enough writeback to cause it.
Media Player reading a file is a lighter case of the same path: a read issued
under the lock, polled.

**The evidence.** The 2-core TCG machine of the suite ran on a Ryzen 5 1600
with QEMU 11.1.3. Two temporary probes were used, and neither was committed:

- `unlock_kernel()` printed every hold over 15 ms with its time, holder and
  call;
- `audiod` printed every loop phase over 15 ms, and every `sleep_ms(10)` that
  returned more than 15 ms late.

In one run:

| | count | how many overlap an idle `YIELD` hold |
| --- | --- | --- |
| kernel lock holds over 15 ms | 37, 34 of them the idle's `YIELD` (longest 80 ms) | — |
| `audiod` stalls over 15 ms | 46 | 30 |
| `audiod` stalls of 30 ms or more | 15 | 11 |
| HDA underruns | 2 | 2: right after idle holds of 37 and 80 ms |

The holds and the stalls end within a millisecond of each other. One example
is a 69 ms idle hold that ended at t=4494, and a `sleep_ms(10)` that started
at t=4424 and took 70 ms. The stalls fall in whichever phase of `audiod` is
running (accept, drain, capture, render), which is what a lock wait looks
like and not what slow mixer code looks like. Neither tick reports
(`timer-stats:`, `smp-stats:`) printed once during the run. Under storage
load that is the lost-tick symptom of the `cp` row, but it was not
investigated.

**Ruled out:**

- *Scheduling.* With the scheduler temporarily forced to pick `audiod` first
  whenever it was ready, the stalls (31-44 per run) and the gaps stayed.
- *Clock drift.* `uptime_ms()` is the TSC (`timer::monotonic_ms()`), not the
  tick count.
- *The preference worker's `sync`.* With it removed, capture still dropped
  frames.

**What 5.2 must also respect, learned here:**

- *The power-off path.* [POWER.md](../../kernel/POWER.md#why-it-may-run-from-an-interrupt)
  relies on SxFS and the block layer never dropping the lock partway through,
  so the SCI handler can call `power::shutdown()` with no volume halfway
  through a mutation. A writeback step that waits for the disk without the
  lock breaks that premise. `block::shutdown_all()` then has to wait for the
  device's own lock, which an interrupt handler holding the kernel lock
  cannot do. Either the drain hands its in-flight command over to the
  shutdown path, or the SCI path defers to a context that can wait. Since the
  power button goes to `init` whenever someone watches it, the interrupt path
  only remains for the rescue system and smoke runs.
- *Acceptance.* `audio-preferences` passing repeatedly under TCG, with
  `drops=0 underruns=0` in the `azalia: stop` line, joins the 4 MB copy as the
  measure that the slice is done.

**Mitigations that do not replace 5.2.** Both shorten the symptom, not the
stall:

- *Azalia's recovery margin.* After a late write, Azalia resumes at the
  minimal safe position (FIFO plus one period, about 21 ms ahead) and never
  rebuilds the 128 ms initial lead, so after the first underrun any stall
  over about 21 ms is another one ([AZALIA.md](../../kernel/AZALIA.md#dma-and-timing)).
  Restoring the full lead on recovery left one underrun per run instead of
  1-4, but that one became a 108-121 ms gap.
- *Smaller writeback steps.* They shorten every hold except a device flush,
  which is the longest one.

### What the lock carries besides exclusion

The audit a split starts from. Each row was true because one lock was taken at
every door; converted calls now have their own answers, and each new conversion
must keep the row's guarantee with its own locks.

| What | Where it is written down |
| --- | --- |
| Exclusion over every mutable global in `kernel/` and `arch/` not covered by a finer lock below | the inventory above |
| **Kernel TLB coherence.** A core flushes when it takes the lock; nobody waits for anybody. Since slice 5.4 it flushes at the door, and an unmap waits for the cores inside | `vm::sync_kernel_tlb()`, `vm::wait_for_kernel_tlb()`, [phase 3](#phase-3--tlb-shootdown--done) |
| **User TLB coherence** for threads on several cores, and the late release of unmapped pages | `vm::sync_user_tlb()`, `vm::reclaim_deferred_views()` |
| **A kernel stack has one user.** The lock is released only after the stack switch | `context.S`, `arch::resume_context` |
| **A waker finishes the sleeper's syscall**, writing into another process's threads, objects and memory | `wake_blocked_readers_for_pipe()` and the other wakers in `process.cpp` |
| Copying to another process loads its address space for one `memcpy`, with nothing able to unmap in between | `sx::write_user_memory`, `vmm.hpp` |
| Ending a process that runs on another core is deferred to that core's next entry | `terminate_process`, `exit_requested` |
| A process that reaps itself frees the stack it is running on | [THREADS_ROADMAP.md](../done/THREADS_ROADMAP.md), phase 0 |
| No lost wake between reading a word and parking on it | `SXN_SYS_WAIT_ADDRESS` |
| The console, the serial port and the system log are not interleaved. They have locks of their own since 5.3 (`Rank::console`, `Rank::klog`), used from both BKL and BKL-free paths | [SYSTEM_LOG.md](../../kernel/SYSTEM_LOG.md) |
| uACPI's locks never wait | `uacpi_glue.cpp` |
| Drivers originally written as if alone — **resolved in 5.6b–5.7c**: `virtio-gpu`'s `AtomicSectionGuard` retired under `Rank::gpu` (5.7a), AC'97/HDA/virtio-sound under `Rank::audio` (5.7b), RTL8139/RTL8168/virtio-net under `Rank::net` (5.7c), SxFS v2/v3 and FatFs (`FF_FS_REENTRANT 1`) under per-volume `fs::VolumeGate` (5.6b) | each driver; [FAT_ROADMAP.md](FAT_ROADMAP.md) |
| The lock's own counters, and every `*-stats:` line | `smp.cpp` |

### The rules every slice keeps

- **The lock is taken at the point that needs it, one syscall or IRQ vector at a time.**
  The syscall door (`SYSCALL_ENTRY`) no longer takes it: `handle_syscall`
  dispatches a converted call on its own locks and takes the kernel lock only
  for calls not yet converted. Device IRQ vectors whose handlers all opt out
  (`virtio_gpu`, PS/2, `rtl8139`/`rtl8168`; slices 5.7b–5.7c) also skip the BKL
  in `dispatch_external_vector()` while keeping `enter_kernel()`/`leave_kernel()`.
  Timer, ring-3 exception, reschedule and unconverted device IRQ entries still
  take it at the door. The lock stays, for good, as the lock of everything
  nobody converted. There is never a tree where a subsystem is half under one
  scheme and half under the other.
- **Spinlocks only, taken with `IF=0`, never held across a return to ring 3.**
  This kernel does not sleep on a kernel stack
  ([advantage 2](#two-structural-advantages-worth-naming-first)), so a lock is
  never held by a thread that is not running: no sleeping locks, no priority
  inversion, no lock held by a preempted thread. A wait for a device is not a
  lock hold (5.2).
- **One written order.** Every lock has a rank in one header, the kernel lock
  first; every build checks on each acquisition that this core holds nothing
  of a higher rank. Converted code called from unconverted code takes its own
  lock inside the kernel lock, never the reverse. **Built on 2026-12-12**
  ([`lock_rank.hpp`](../../../include/kernel/lock_rank.hpp)): a
  `sync::SpinLock` cannot be made without naming its rank, and the check
  runs in every build, not only a debug one, because the releases are built
  like a development tree and it costs a load and a compare. Taking a rank
  already held is refused too, since two locks of one rank have no order. A
  violation panics before the lock spins, with `lock order: X taken while
  holding Y`; `panic-lock-order` makes one on purpose and `lock-rank-test`
  holds the rule on the host. Ranked today: `kernel`, `gpu`, `audio`, `input`,
  `net`, `handle_table`, `object`, `scheduler`, `address_space`, `tlb`,
  `block`, `acpi`, `console`, `klog`, `heap`, `physical_memory`, `rtc`,
  `ioapic` and `timer`.
  SxFS's per-volume gate (`fs::VolumeGate`, slice 5.6b) is intentionally a
  non-spinlock ownership gate because filesystem operations hold it across
  synchronous disk I/O and BKL-dropping read waits; uACPI's mutexes keep
  uACPI's own internal order and never wait under the kernel lock.
- **New locks spin with `arch::lock_spin_hint()`** ([known traps](#known-traps)),
  and each one reports like the kernel lock does, or it cannot be shown to be
  the next bottleneck.
- **The phase 3 rule.** Code that touches unmappable kernel memory without the
  kernel lock needs the TLB answer of 5.4 first. It exists since 2026-12-13
  (slice 5.4): such code runs between a door's `smp::enter_kernel()` and its
  `smp::leave_kernel()`, never in a wait that counts as outside.
- **Verified under KVM on four cores**, not only under TCG, and with a stress
  program that hammers the converted subsystem from every core.

### The slices

**5.0 — the instrument. Done with the plan.** `smp-stats` names the syscalls
that hold the lock the most in total (`top held`) and no longer counts its own
print as the longest hold (`report=`). What it owed before the first split is
in place since 2026-12-12: the rank check above, and a KVM run of the suite as
routine ([`tools/kvm_suite.sh`](#verification)).

**5.1 — shorter holds, no new lock. Start now.** Nothing here adds
concurrency, so nothing here can add a race.

- *The serial port.* **Done.** The plan was for the UART to read the system
  log; it cannot, because the log keeps only complete, cleaned lines and the
  port needs every byte. Serial output goes to a 4 KiB queue instead, which the
  BSP's tick feeds to the UART at up to 8 bytes per tick while its transmitter
  is free. A full queue, a panic, a fatal exception and power-off write
  synchronously ([SYSTEM_LOG.md](../../kernel/SYSTEM_LOG.md#the-serial-port)).
  Measured on 2026-11-18, idle `desktop` under KVM on two cores, 60 s, two runs
  each against the previous commit:

  | | Before | After |
  | --- | --- | --- |
  | Longest hold of a calm window | 8-11 ms | 0.65-0.86 ms, the tick |
  | Print of the stats reports (`report=`) | ~40 ms | 0.22 ms |
  | Ticks lost per calm 2 s window | 23-41 ms | 0 |
  | Tick handler, average | 65-68 µs | 75-90 µs |
  | `held` | 10.6-11.1% | 10.6-13.3% |

  The serial port costs what it cost; it is paid in pieces of under a
  millisecond inside the tick rather than in one hold per line. Under KVM a
  byte costs about 100 µs of port exits, which is why the tick sends 8 bytes
  and not the FIFO's 16. Each run also had one to five windows where every
  hold stretched at once, syscalls included, and windows lasted 2.3-2.4 s:
  the host taking the CPU away, not the kernel.
- *The tick.* **Done under KVM; owed on hardware.** Measured with a
  temporary probe (not committed) around each part of the BSP's tick, idle
  `desktop` under KVM on two cores, on 2026-11-18. Average per tick, 110 µs
  in all with the probe's own cost:

  | Part | µs per tick |
  | --- | --- |
  | `net::poll()`: the RTL8139's status registers | 36.7 |
  | the serial queue (proportional to output) | 34.3 |
  | `ps2`: the 8042's status port | 20.2 |
  | `wake_parked_waiters` | 3.4 |
  | `object::poll_timers` | 1.7 |
  | the other three thread-table walks together | 1.4 |
  | the AP's tick, on the AP | 1.0 |
  | display, Azalia, writeback, view reclaim, splash | under 0.3 each |

  Nearly all of it was port reads that leave the VM. Both devices already
  had a routed interrupt that drained them, so the tick now reads each one
  only every 64 ticks as a safety net, and polls every tick again if two
  checks in a row find data no interrupt announced
  ([NETWORKING.md](../../net/NETWORKING.md#receive-interrupts-and-the-tick),
  [INPUT.md](../../kernel/INPUT.md#the-tick-and-ps2-interrupts)). Against
  the previous commit, two runs each: tick average 79-83 µs to 28 µs, and
  `held` 12.2-12.7% to 6.6-6.8%. The walks of the thread table cost about
  5 µs together, not worth merging. What is left is mostly the serial
  queue, which costs what the output costs. On hardware a port read is
  about a microsecond, so the gain there is small; it has not been
  measured.
- *Commits per operation.* **Done (2026-12-30).** SxFS v3 now exposes
  `sxfs3_replace()` (`libsxfs3/sxfs3.c`, called from `kernel/sxfs3.cpp:write()`
  on truncating rewrites), folding truncate + write into a single atomic
  transaction (2 flushes instead of 4, with a truncate+checkpoint+write
  fallback on nearly-full volumes; verified by `sxfs3-writer-test` including
  power-cut prefix/reorder recovery and `sxfs3-vfs-test`), and
  `FILE_COPY_BUFFER_SIZE` (`include/shell/file_copy.h`) plus `kFileWriteChunk`
  (`kernel/sx_file.cpp`) now match `kWritePiece` (256 KiB), cutting a 4 MiB
  copy (`cp`, Files, desktop) on SxFS v3 from 256 commits (512 flushes) to 16
  commits (32 flushes). See [SXFS_ROADMAP.md](SXFS_ROADMAP.md#where-the-remaining-cost-is).
- *`poll`.* **Done (2026-12-30, landed with slice 5.7a).** The ~30 µs cost
  was not the descriptor scan: `poll_fds()` called `input::poll()` (PS/2
  port read) and `net::poll()` (RTL8139 register read and socket sweep) on
  every call even when polling only pipes or waitables. `poll_fds()` now
  polls input hardware only when a tty or non-pty device is in the set and
  network hardware only when a socket is in the set, while ready/non-blocking
  pipe, vnode and waitable polls run BKL-free in slice 5.7a.

**5.2 — device waits leave the lock. Done (2026-12-12), by decision; see
[closing it](#closing-52) for what that accepted and where its loose ends
went.** The first split, and it is in time rather than in data: while a core waits for the disk it holds neither the kernel lock nor
`IF=0`. `ahci::issue()`'s poll of `PxCI` is the one place where the default
disk waits. What it must respect:

- The device is owned by a lock of its own for the length of a command, taken
  before the kernel lock is released. A second core that wants the same disk
  must not spin for it holding the kernel lock, or nothing was gained: it
  queues its request or parks its thread.
- Everything above the wait — block cache and queue, SxFS, FAT, the VFS, the
  ELF loader, `exec` — runs again on another core while the first one waits.
  That is the same audit phase 2 did for four `sti; hlt` sites, now for every
  path that reaches the disk, and it is the real work of the slice. The
  cheapest first cut keeps callers out of it: only the writeback drain
  (`block::writeback_step()`, which runs from the idle and from the tick and
  has no caller state above it) waits without the lock, and the writer parks
  when the queue is full instead of draining it (`make_room`), the way `sync`
  callers already park on their durability frontier.
- The wait must not touch unmappable kernel memory. The AHCI command tables
  and bounce buffer are mapped once and never unmapped, which is why this
  slice can go before 5.4.
- Completion by interrupt is not required: polling with interrupts on already
  ends the freeze. It becomes worth it with D4's request contract.
- Then the same for the GPU's command waits
  ([VIRGL_ROADMAP.md](VIRGL_ROADMAP.md): up to 2 s spinning) and Azalia's
  ([AZALIA_ROADMAP.md](AZALIA_ROADMAP.md), AZ-3).

**State: writeback and reads wait outside the lock; acceptance not met yet.** An application
processor's idle waits for its writeback command with the kernel lock released
and interrupts off (`smp::run_without_kernel_lock`); the BSP's idle no longer
steps on an SMP machine. The command is chosen and applied under the lock, the
queue stays consistent and readable meanwhile, and any path that needs a
driver under the lock settles the command first
([BLOCK_WRITEBACK.md](../../kernel/BLOCK_WRITEBACK.md#draining)). Power-off
waits for it the same way ([POWER.md](../../kernel/POWER.md#why-it-may-run-from-an-interrupt)).
`make_room` is only the fallback for one call that queues more than 4 MiB
(the writer parks at the door, below). What still drains the queue under the
lock is listed in item 2 of "Left open when 5.2 closed".

Measured on 2026-11-20, 2-core TCG, the Ryzen 5 1600 host, `audio-preferences`:

| | Passes | HDA underruns (2 streams) | Holds over 15 ms |
| --- | --- | --- | --- |
| Before: every idle steps under the lock | 0 of 5 | 9, in both streams | 37 in the earlier measurement, 34 of them the idle's `YIELD` |
| After | 4 of 5, then 0 of 5, 0 of 5 in later batches | 6 in 5 runs, none in the first stream | 4-6 per run, none from the idle |

With a temporary probe in `unlock_kernel()` it passed 7 of 7, which says the
remaining failure is sensitive to timing rather than tied to a long hold.

**The second cut is scheduling.** The BSP's tick woke `audiod` from its 10 ms
sleep and left it in the queue: the AP waiting for the disk could not take
it (its interrupts, its tick included, are off), and the BSP went on with its
current thread for the rest of a 20 ms slice. Now a thread the tick wakes goes
to a free idle core at once (`smp::kick_free_core`, which skips a core in
`waiting_on_device`), or, with none free, takes the BSP from its current
thread. Same conditions, 8 runs each:

| | Passes | HDA underruns |
| --- | --- | --- |
| First cut only | 0 of 8 | 9, at least one in every run |
| Tick wakeups preempt the BSP | 2 of 8 | 3 |
| Free core first, then the BSP | 7 of 8 | 0 |

The one failure left had a 40.6 ms gap in the recording and no underrun
anywhere in the guest; the scenario is not yet passing "repeatedly".

**The 4 MB copy, measured again** on 2026-11-20 the way the table above was:
KVM, AHCI, the desktop with a Command Prompt, `cp` of
`/system/samples/system.mp3` (3.9 MiB) to `/tmp`, on a quiet Ryzen 5 1600
host. Windows of 2000 ticks; idle, the same machine sits at `held` 5-10% and
loses no ticks.

| | Copy takes | Windows above idle | `held` | Ticks lost | Longest hold |
| --- | --- | --- | --- | --- | --- |
| Before 5.2, 2 cores | about 50 s | all of them | 97-99% | 87% | 2.3 s, the idle's `SAVANXP_SYS_YIELD` |
| First cuts, 2 cores (2 runs) | 2 s, by `date` | one | 43-48% | 26-31% | 8-51 ms |
| First cuts, 4 cores, before the fix below | not timed | two | 91%, then 68% | 75%, then 56% | 73 ms, `SAVANXP_SYS_YIELD` |
| First cuts, 4 cores (2 runs) | 1-2 s | one | 50-53% | 32-36% | 42-47 ms, `SAVANXP_SYS_READ` |
| Reads in 64 KiB pieces, 2 cores (2 runs) | under 1 s | one | 13-16% | 1-2% | 5-29 ms, `SAVANXP_SYS_READ` |
| Reads in 64 KiB pieces, 4 cores (2 runs) | under 1 s | one | 29% | 14-15% | 37-39 ms, `SAVANXP_SYS_READ` |

- *The compositor keeps up.* It drew 6 frames a second in the copy's window
  (the console's output) against 2 at rest, where before it fell to 2 for
  the length of the copy.
- *Writeback no longer shows.* The queue the copy leaves drains afterwards
  with every window at idle levels; `make_room` does not run, since 4 MB is
  under the 8 MiB budget.
- *The copy's reads were one sector at a time.* `sx::read_file` handed the
  VFS 256 bytes per call from a stack scratch, so SxFS asked the disk for
  half a sector: a timing probe in `block::read` counted about 7 900
  one-sector commands of ~100 µs each under KVM, with no time at all spent
  settling another core's command on two cores. Reads now go through a heap
  buffer of up to 64 KiB, the way writes already did, and SxFS reads whole
  runs of up to 128 sectors: the copy's reads held the lock 45-78 ms in all
  instead of 1.0-1.35 s.
- *What is left is settling, on four cores.* With idle APs to drain it, the
  queue the copy fills is written back while the copy still reads; a read
  that finds a writeback command in flight settles it under the lock, and
  when that command is a flush, QEMU's `fsync` on the host makes it a
  30-40 ms hold. The tick waits behind it with interrupts off, which is the
  ticks lost. Taking reads out of the lock is what answers it.
- *The fix below.* On four cores a second idle AP's `begin_writeback_step`
  settled the first one's command under the lock: 5.6 s of `YIELD` holds in
  an 8 s window. An idle that finds a command running now leaves it to its
  core.
- *Not chased then:* the BSP tick's forced step ("Age" in
  [BLOCK_WRITEBACK.md](../../kernel/BLOCK_WRITEBACK.md#draining)) still runs
  under the lock; one run showed a 143 ms tick hold before the copy started.
  It no longer steps while another core moves the queue (item 2 of "Left
  open when 5.2 closed" below).

**Reads outside the lock: merged on 2026-12-01.** Built as branch
`smp-storage-owner` (910fa017), it takes reads out the "single owner" way. A read
of a disk from a system call on an SMP machine waits for the device with the
lock released, and for that long it owns storage (`block::waiting_unlocked()`).
The system call doors park every call its subsystem has not declared
storage-free (`subsystem::register_storage_free`) and restart it from its
`syscall` when the read ends; the tick and the idle skip their storage work;
a volume node's last release and a power-button shutdown wait for a safe
point. [BLOCK_WRITEBACK.md](../../kernel/BLOCK_WRITEBACK.md#reads-outside-the-kernel-lock)
describes it. The copy, measured as above:

| | `held` | Ticks lost | Longest hold |
| --- | --- | --- | --- |
| Reads outside the lock, 2 cores (2 runs) | 13% | 1-3% | 4.2-4.4 ms, `SAVANXP_SYS_WRITE` |
| Reads outside the lock, 4 cores (2 runs) | 13-15% | 0% | 4.4-4.9 ms, `SAVANXP_SYS_WRITE` |

What the copy still holds the lock for is its writes into the queue, about
100 ms in each 2 s window.

It waited to be merged because `audio-preferences` regresses under 2-core TCG.
Each variant ran in one worktree, interleaved run by run with `b04c1632` in
another whose path has the same length (see the build-path trap in
[Known traps](#known-traps)):

| The branch, as | Runs with an HDA underrun | `b04c1632`, same batch |
| --- | --- | --- |
| Committed | 6 of 6 | 1 of 6 |
| Without installing the wait (no read leaves the lock) | 6 of 6 | 0 of 6 |
| With a partition's read settling first, as before | 2 of 4, 4 of 4 failing | 0 of 5 |

The underruns land at the same two points every time: about 27 KB (140 ms)
into the first `audiod`'s stream, and about 141 KB into the second
`audiod`'s, during the capture checks. (The first was read as `audiod`'s
startup, [AUDIO_DAEMON.md](../../media/AUDIO_DAEMON.md#who-holds-the-device);
measured below, it is not.) The base's
rare underruns land anywhere. Since the second row regresses with no read
leaving the lock, the cause is in a part that should be inert then:
- the door checks and the safe point;
- the tick's and the idle's guards;
- `runnable_here` refusing a thread with no context;
- a partition's read no longer settling first;
- two new struct fields;
- a kernel 2.5 KB larger, with `.bss` 16 KB larger and one page further on.

It is the last one. `b04c1632` with no code changed, but each object the
branch grows padded by the same bytes in the same sections (an
`__asm__(".pushsection .text.zz_layout_pad ... .skip N")` at the end of each
source), builds a kernel whose sections have the branch's sizes and start
addresses, with 4118 of 4491 common symbols at the branch's addresses (201
without the padding). Interleaved in three worktrees of equal path length,
6 rounds:

| Kernel | Runs with an HDA underrun | Where |
| --- | --- | --- |
| `b04c1632` | 1 of 6 | 397 KB into the first stream |
| `b04c1632`, padded | 6 of 6 | 25-27 KB into the first (4), 137-150 KB into the second (6) |
| The branch | 6 of 6 | 140-153 KB into the second (6), and 255 and 300 KB |

The padded base fails at the branch's two points, and fails at the first one
more often than the branch does. The regression is how TCG runs a kernel laid
out that way, not anything the branch does.

**Under KVM the regression is gone.** Same two trees, no probes, run disks in
`/dev/shm`, 6 interleaved rounds with `SAVANXP_ACCEL=kvm`:

| Kernel | Booted | HDA underruns | `NATIVE PREFERENCES` | Host WAV check | Ticks lost in the test's window |
| --- | --- | --- | --- | --- | --- |
| `b04c1632` | 3 of 6 | 0 | 3 pass | 3 pass | 17-24 ms |
| The branch | 3 of 6 | 0 | 3 pass | 3 pass | 20-37 ms |

Under TCG the same window loses 350-710 ms of a 2 s window on every tree,
because the vCPU running the BSP spends that long unable to take its
interrupt. With the November runs, the branch has passed 5 of 5 KVM runs that
booted. The six that did not boot are a separate problem, below.

What `audiod` loses under TCG, and what was ruled out on the way (probes in
`audiod`'s loop and in the kernel, none committed):
- `audiod` goes 80-190 ms without running, either asleep in its 10 ms
  `sleep_ms` or inside `audiod_drain_native`; with the driver's 128 ms lead and
  a render cap of 100 ms, any such gap underruns. Its startup is not the
  cause: the first mixed write lands 18-31 ms after the claim.
- *The host's disk.* Run disks in `/dev/shm` instead of `build/smoke-logs` on
  the host's HDD left base 0 of 6 and the branch 4 of 6 with underruns.
- *Frames that held code* ([KERNEL_SECURITY.md, F2](../../kernel/KERNEL_SECURITY.md#found-while-porting-tinycc-2026-11-21)).
  Clearing every frame
  `physical_memory` hands out left the padded kernel at 6 of 6, at the same
  two points.
- *Long holds of the kernel lock.* Outside boot, holds over 15 ms are few and
  15-20 ms long, and none lines up with `audiod`'s gaps.
- *Late wakeups by the BSP's tick.* Only the BSP's tick checks deadlines, but
  in the layout measured no sleeper woke 20 ms or more late, and letting the
  first core to tick each millisecond check them changed nothing.
- The probes themselves move the layout: the padded kernel with them failed
  0 of 6. A comparison under TCG holds only between kernels that carry the
  same probes.

**What the merge checked and changed.** Brought up to master, the branch passed
the area's scenarios and the Linux ones, and `audio-preferences` under KVM 6
of 6 with no HDA underrun and no boot stall. Reading the code found two
races, fixed with it; no test reproduces either:
- closing a file was storage-free, so a thread could free the open file its
  sibling's read was using. A close of a file now parks;
- a native spawn's start directory is set once the child can run, so a disk
  read in that lookup let it run meanwhile. That lookup reads under the lock.

**The 4 MB copy on an SxFS v3 root: writes fill the queue.** Measured again
on 2026-12-11 (00f79b60, KVM, the same `cp` as the tables above), one kernel
booted on the migrated v3 image and on its v2 backup, interleaved:

| Root | Copy takes | `held` | Ticks lost, worst window | Longest hold |
| --- | --- | --- | --- | --- |
| v2, 2 and 4 cores (3 runs) | 0-1 s | 10-14% | 20-22 ms | 4.1-5.1 ms, `SXN_SYS_WRITE_IF_UNCHANGED` |
| v3, 2 cores (3 runs) | 10 s | 45-47%, then 19-28% | 1.3-2.0 s | 95-135 ms, the same call |
| v3, 4 cores (2 runs) | 10 s | 50-52%, then 17-26% | 1.9-4.7 s | 101-135 ms, the same call |

`cp` writes through the copy engine in 16 KiB calls. A temporary probe in
the `sxfs3` driver's backend found no reads and under a millisecond of the
library's own work per call: on v3 each call commits, queuing 11 writes and 2
flushes, so the copy outgrows the queue's 8 MiB budget and `make_room` drains
it in the writer, under the lock (50-110 ms a call, up to 1.7 s). On v2 the
same copy stays under the budget. This is the `make_room` of the first cut,
which the plan meant to park the writer instead (item 2 below).

**The writer parks at the door now.** Past 4 MiB queued, a call that may
reach storage parks before it starts and resumes under 2 MiB, while the idle
cores drain the queue without the lock
([BLOCK_WRITEBACK.md](../../kernel/BLOCK_WRITEBACK.md#draining)). The same
copy on the v3 root, both kernels interleaved, with the run disks on an NVMe
partition of their own and QEMU pinned to three physical cores, so another
session's runs on the hard disk could not reach the measurement:

| Kernel | Cores | Runs | Copy takes | `held` | Ticks lost in the copy's window | Longest hold |
| --- | --- | --- | --- | --- | --- | --- |
| Before (635787e3) | 2 | 4 | 1 s | 39-40% | 595-649 ms | 8.7-9.5 ms, `SXN_SYS_WRITE_IF_UNCHANGED` |
| Parking at the door | 2 | 3 | 1-2 s | 13-16% | 25-78 ms | 1.5-2.0 ms |
| Before (635787e3) | 4 | 4 | 1 s | 39-41% | 560-589 ms | 8.9-10.7 ms, the same call |
| Parking at the door | 4 | 3 | 1 s | 15-17% | 16-83 ms | 1.3-1.7 ms; one run 38 ms, the tick |

On the NVMe the old drain is short, so the copy held the lock in holds of
under 11 ms rather than 100 ms, but for 40% of the window and with a third of
its ticks lost; the hard disk only stretched each hold. Parking keeps the
copy as fast and leaves the lock where the 64 KiB reads left it on v2. The
38 ms tick hold showed once in six runs. It was neither the forced step nor
`azalia::poll`: that bench ran with AC'97 (`shoot.sh`'s default), and the
probe in item 2 below finds holds of that length in the serial port's writes.

On the hard disk, with the host shared with another session's smoke runs,
the parked copy took 20-22 s (one run 70 s) with `held` at an idle desktop's
level: each 16 KiB `write` on v3 commits with two flushes, each an `fsync`
of the image on the host, and the writer now waits for them instead of
running ahead into the queue. That is SxFS v3's cost per operation (5.1,
"Commits per operation"), not the lock's. Those runs also lost 1.3-6.0 s of
ticks in windows where the lock was free, item 5's unknown, which the NVMe
runs did not show.

Two v2 runs, one in each core count, misbehaved apart from this: the whole
guest froze 11.4 s with the lock held 2% of the window (item 5's unknown),
and `cp` stopped writing for about 8 s with the lock free and no ticks lost.
Neither recurred in the other runs.

**Left open when 5.2 closed.** These are the measurements and the loose ends
the slice left; each one that is still open is an item of
[POLISH_ROADMAP.md](POLISH_ROADMAP.md#2-the-kernel-lock-slice-52), which is
where it is tracked and closed now:
1. *A call off the list waits for a whole run of reads.* Every read wakes
   the parked calls and the next one parks them again: one call parked up to
   149 times in a row, for 29 ms, beside a process reading in a loop.
   Accepting a connection on a port is storage-free now, but it was not the
   weight this list gave it: `audiod` accepts once per connection, not every
   turn, and waited about 1 ms each time. `SAVANXP_SYS_PROC_INFO`,
   `SXN_SYS_SET_THREAD_BASE`, `SXN_SYS_SET_NONBLOCKING` and opening files
   cost it more (2026-12-01, KVM, 2 cores, a temporary probe, host in use).
   The first three are storage-free now (2026-12-11); opening a file is not
   and cannot be. What is left is the turn itself: a call that must park
   still waits for a reader that reads again before the woken call runs. A
   fair turn (a read that finds callers it woke not yet back yields to
   them) needs a count that a killed waiter cannot leave stuck; not done.
2. *The tick's forced step,* above, and the copy's writes. The step was forced
   while an idle core was draining the queue: a temporary probe found the
   application processor waiting for the disk 99.8% of the time the queue
   held records, and the tick took a command in the gap between two of its
   commands (2026-12-01, KVM, 2 cores, host loaded by another build). It now
   waits until no other step has moved the queue for a second; one forced
   flush took 232 ms before that. Under a loaded host the tick's longest holds
   are elsewhere: `azalia::poll` reading the emulated HDA's registers took
   20-325 ms on master and on audiod's SUN port alike, with drops. The tick
   polls devices with the kernel lock held, so a slow device stops every
   core.

   **The tick no longer reads the HDA controller while a stream is fed.** It
   read LPIB and the stream status of every prepared stream on every tick, to
   clear played periods to silence and to see each lap of the cyclic buffer
   ([AZALIA.md](../../kernel/AZALIA.md#dma-and-timing)). A write already runs
   the same poll, and `audiod` writes every 10 ms; a capture read does it for
   capture. The tick now polls only a stream nobody has polled for 32 ms, a
   safety net well inside the 682 ms after which an unseen lap stops the
   stream. Stream interrupts were not taken: their handler would read the
   same registers under the lock, adding exits instead of removing them.
   Measured on 2026-12-11 under KVM, the NVMe bench of the parked writer
   above but with the HDA as the sound card (`audiod` streaming silence
   throughout), each run a 2-minute idle desktop with the 4 MB `cp` in it,
   base and fix interleaved, three runs each:

   | Kernel | Cores | Tick handler, average | `held`, median window | Windows with a tick over 5 ms | Longest hold | Ticks lost, a run |
   | --- | --- | --- | --- | --- | --- | --- |
   | Before (cccde42f) | 2 | 105-108 µs | 14% | 2, 6, 3 | 14.8-38.3 ms, the tick | 157-217 ms |
   | Safety net only | 2 | 50-55 µs | 8-9% | 5, 9, 0 | 10.7-38.5 ms | 100-479 ms |
   | Before (cccde42f) | 4 | 105-110 µs | 15-16% | 5, 5, 10 | 38.3-38.5 ms, the tick | 202-409 ms |
   | Safety net only | 4 | 52-56 µs | 10-11% | 0, 2, 7 | 13.4-38.6 ms | 208-250 ms; one run 1466 |

   The copy took 1 s on both kernels; in its window `held` went from 18-22%
   to 13-16%, its longest hold stayed at 1.5-2.9 ms, and the compositor's
   rate did not move (3.4-3.9 fps median, an idle desktop's). The 1466 ms run
   lost 1021 ms in one window with the lock free and no long hold, item 5's
   unknown. `audio-preferences` under KVM on 2 cores, pinned the same way,
   passed 3 of 3 on each kernel with no HDA underrun and no gap in the
   recording; its tick average went from 73-107 µs to 31-54 µs.

   The 38 ms tick holds are left, and they are not Azalia. A temporary probe
   (not committed) around each part of the tick, logging any tick over 5 ms,
   on the same bench: before the change 8 of 17 such ticks were
   `azalia::poll` (12-15 ms each) and 8 the serial queue (9-40 ms); after it,
   9 of 10 were the serial queue (7-38 ms, most of them 38 ms) and one the
   PS/2 safety poll (12.5 ms). Azalia cost about 50 µs on every other tick.
   So any port access the tick makes can stall for tens of milliseconds
   under KVM: the exit is served by QEMU, which sometimes keeps it waiting
   that long. The serial queue's 8 bytes a tick were the largest such
   exposure.

   **The serial port is written without the kernel lock.** A batch of up to
   8 bytes is taken out of the queue under the lock, and the wait for the
   transmitter and the port writes run without it, from an idle application
   processor's loop; the BSP's tick sends a batch only when the queue has
   waited 20 ticks or the machine has one core
   ([SYSTEM_LOG.md](../../kernel/SYSTEM_LOG.md#the-serial-port)). Same bench,
   2026-12-11, base c2a609a1, three interleaved runs each:

   | Kernel | Cores | Tick handler, average | Longest tick | `held`, median | Longest hold | Windows with a hold over 20 ms | Ticks lost, a run |
   | --- | --- | --- | --- | --- | --- | --- | --- |
   | Before (c2a609a1) | 2 | 51-53 µs | 38.3-38.4 ms | 8-9% | 38.4 ms, the tick | 2, 3, 2 | 173-218 ms |
   | Serial without the lock | 2 | 34 µs | 0.4-5.4 ms | 6-7% | 5.4-37.7 ms, system calls | 0, 8, 1 | 94-348 ms |
   | Before (c2a609a1) | 4 | 54 µs | 35.6-38.4 ms | 10% | 35.6-38.4 ms, the tick | 2, 2, 2 | 136-204 ms |
   | Serial without the lock | 4 | 36-38 µs | 0.4-14.4 ms | 9% | 35.4-39.0 ms, system calls | 1, 2, 5 | 129-226 ms |

   The tick is clean, but the 30-39 ms holds moved into two native calls,
   `SXN_SYS_SOCKET_RECVFROM` (the RTL8139's ports, about 400 calls a
   window) and `SXN_SYS_WRITE` (the HDA), so the longest hold did not drop.
   The reason: every emulated device is served under QEMU's own global
   lock, so a serial write QEMU delays, now made without the kernel lock,
   still delays the core that touches the NIC or the HDA at that moment
   with the kernel lock held.

   **The long holds were QEMU's serial file, not the kernel.** Same bench on
   ff944fbc, 2026-12-11, three interleaved runs each, all booted. The serial
   output went either to a file on the NVMe, as `shoot.sh` sends it, or to an
   in-memory `ringbuf` chardev read back over QMP (`ringbuf-read`) at the end.
   The ringbuf costs what `null` would, and the run keeps its `smp-stats:`
   lines, which go out only through the serial port:

   | Cores | Serial | Longest hold | Windows with a hold over 20 ms | Ticks lost, a run | `held`, median |
   | --- | --- | --- | --- | --- | --- |
   | 2 | file | 46.8, 50.0, 50.8 ms | 1, 5, 1 | 53, 193, 59 ms | 6% |
   | 2 | ringbuf | 7.5, 12.6, 7.7 ms | 0, 0, 0 | 15, 30, 22 ms | 6% |
   | 4 | file | 27.2, 15.2, 44.6 ms | 1, 0, 4 | 62, 23, 145 ms | 8-9% |
   | 4 | ringbuf | 10.5, 13.0, 12.4 ms | 0, 0, 0 | 23, 19, 11 ms | 8-9% |

   The longest hold was `SXN_SYS_SOCKET_RECVFROM` in every run but one,
   whose longest was the tick (50.8 ms, file). `SXN_SYS_WRITE` stayed under
   0.5 ms in both modes this time; why it held 30-39 ms in the earlier runs is
   not known. What is left with the ringbuf, 7.5-13 ms in `RECVFROM`, is the
   RTL8139's port accesses under KVM with the lock held. That is under a
   frame, so it does not reopen the split
   ([the verdict](#verdict-not-yet-for-the-split-now-for-storage)), and taking
   it out of the lock is slice 5.7's work, not 5.2's. Whether the copy
   finished in each run was not checked: it was typed over QMP and its output
   was not read.

   A file on tmpfs does as well as the ringbuf. Same bench, same day, the
   serial file in `/dev/shm` against the ringbuf, three interleaved runs each,
   all booted: the longest hold 11.9-15.0 ms against 4.7-16.4 ms, no window
   with a hold over 20 ms on either, 12-36 ms of ticks lost a run against
   15-34 ms. Three of the six tmpfs runs had a tick of 12-14 ms, one ringbuf
   run had one of 9 ms. So a bench that measures holds under KVM keeps the
   serial file off a disk: on a disk it measures the host's disk as much as
   the kernel.

   The copy's writes: on a v3 root they fill the queue
   and `make_room` drained it under the lock; the writer now parks at the
   door (measured above), and `make_room` is only the fallback for one call
   that queues more than 4 MiB. `sync` from user space no longer drains:
   POSIX `SYS_SYNC`, `fsync` and the native calls that promise durability
   park on a writeback ticket
   ([BLOCK_WRITEBACK.md](../../kernel/BLOCK_WRITEBACK.md)). What still
   drains the whole queue under the lock, found on 2026-12-11: every FAT
   write, because `disk_write` is synchronous by decision (`block::write`
   is write, flush and sync; FatFs's `CTRL_SYNC` drains again), so copying
   to a FAT partition or stick holds the lock for each sector's drain;
   saving the time settings (`rtc`'s `write_time_config` calls `fs::sync`,
   rare); unmounting a volume and rescanning partitions; power-off, where
   it is meant. FAT needs its writes queued with ordering points, a change
   to its documented decision, before it can leave the lock.
3. *`audio-preferences` itself.* Without any of this it fails about one run in
   three under TCG, mostly on a gap of 22-43 ms with no underrun in the guest.
4. *A writer starved beside a continuous reader; a read now carries the
   queue.* While a read waits without the lock it owns storage, so neither the
   idle nor the tick steps the writeback queue, and back-to-back reads left it
   almost no turn. A read now runs one writeback command before its own when a
   sync waits or the oldest record is due
   ([the device](../../kernel/BLOCK_WRITEBACK.md#reads-outside-the-kernel-lock)).
   The first preferences flush of `audio-preferences` (two files, three
   syncs), its 5 s deadline raised to 60 s to time it, beside a process reading
   `system.mp3` without a pause; KVM, 2 cores, 2026-12-01, two interleaved
   rounds of three runs, boots that failed left out. The kernel alone changes:

   | Disk | | Before (ad2b4075) | Reads outside the lock (5d88c7fe) | With the carried command |
   | --- | --- | --- | --- | --- |
   | RAM | Runs | 6 | 5 | 6 |
   | | First flush | 3.5-9.5 s | 22.3-44.2 s | 0.14-0.15 s |
   | | HDA drops, a run | 0 | 0-12 | 0 |
   | | Ticks lost, worst window | 14-26 ms | 14-107 ms | 23-40 ms |
   | Hard disk | Runs | 6 | 6 | 5 |
   | | First flush | 18.7-24.1 s | 22.6-45.5 s | 0.7-3.6 s |
   | | HDA underruns, a run | 1-18 | 0-14 | 0-1 |
   | | Ticks lost, worst window | 2.1-4.7 s | 0.2-2.8 s | 0.04-0.6 s |

   Re-parking (item 1), the first suspect, was not the cause. The test's 5 s
   deadline measured the host's disk as much as the feature; it is 60 s now
   and the log carries the time. A run passes with 14 underruns. The
   starvation is older than the slice: with the same reader 6348e58a and
   04d80076 lose 22-27 s of ticks, `READ` holding the lock for 99% of the
   window looked at. What improved it between 04d80076 and ad2b4075 was not
   measured; 47dcca1c (reads of 64 KiB, not 256 bytes) is the candidate.
   Those two ran with their own userland, so they do not compare exactly.
5. *Ticks lost beside a paced reader.* With 20 ms between 64 KiB blocks, hard
   disk, three runs each, the worst window lost 0.5-3.2 s before, 0.6-3.5 s
   with reads outside the lock and 0.5-0.7 s with the carried command, which
   is too few runs to say it helps. 04d80076 loses 1.7 and 3.6 s. The tick's
   own handler stays under 0.6 ms and no `smp-stats` line covers the window:
   what holds the machine is not known.

**The 4 MB copy, measured again on 2026-12-11**, on ff944fbc, with the bench
above (KVM, the HDA, the serial output in a ringbuf). The copy ran 30 s into a
2-minute idle desktop, between two markers written to `/dev/serial`, three runs
on 2 cores and three on 4. Every run copied its 4 MiB: `df` went from 627 to
631 MiB used and `cp` printed no error. The whole copy fits one 2-second
window:

| Cores | `held` in the copy's window | Longest hold | Ticks lost in that window | `held`, idle median | Ticks lost, idle window |
| --- | --- | --- | --- | --- | --- |
| 2 | 13, 14, 13% | 1.4-1.8 ms | 4, 8, 1 ms | 6% | 0-2 ms |
| 4 | 17, 15, 18% | 1.6-2.0 ms | 0, 6, 14 ms | 8-9% | 0 ms |

The compositor drew 6.7-7.7 fps through the copy, the rate it keeps while the
Command Prompt is being typed into. No hold reached 2 ms. The copy's window
still doubles the idle `held`, and it loses up to 14 ms of ticks where an idle
window loses none, so the letter of the criterion below is not met. How much
of that is the copy's own work, which no lock split removes, is not measured.

<a id="closing-52"></a>**Closing 5.2 (2026-12-12), by decision.** The slice
is closed on these numbers, and the letter of the criterion below is not
what closed it. No hold in the copy reached 2 ms, where it held the lock
2.3 s before the slice, and the compositor kept the rate it has under
typing; what the copy's window adds over an idle one (`held` doubled, up to
14 ms of ticks lost) is accepted as the copy's own work. If a later
measurement shows that part is the lock and not the work, it is a new item,
not a reopened slice. What the slice leaves open (the items above that are
not done, the tick's other device polls, the unexplained `SXN_SYS_WRITE`
holds, FAT's drains, the ticks lost beside a paced reader, KVM boots that
stop early, and the tick on hardware) moved to section 2 of
[POLISH_ROADMAP.md](POLISH_ROADMAP.md#2-the-kernel-lock-slice-52). The
future work under TCG stays here.

**Follow-up on 5.2's loose ends (2026-12-30; metal run 2027-01-01).** Every item
in [POLISH_ROADMAP.md](POLISH_ROADMAP.md#2-the-kernel-lock-slice-52) (K-2,
K-3, K-4, K-5, K-6, K-7, K-8, and K-9) is now closed. On 2027-01-01, Build 1302
on the Ryzen 5 1600 (`usb0p2`, 12 cores, ~5 min 13 s) measured calm-window BSP
tick cost at `lost=0 ms (0%)`, `handler avg=27–31 µs, max=42–105 µs` (K-5), and
cut BKL max hold from 3.6 s (Build 1228) to **2.57 ms** (`SXN_SYS_WAITPID`),
storage syscalls ≤ 0.43 ms, and `wait` from 35–59% to **1–5%** (2–3% typical),
with all 11 subsystem locks (`sched`..`net`) at `contended=0% wait=0%` (K-9).
During `usb0p2` I/O bursts only the BSP lost `16–317 ms` (1–13%) while the 11
APs kept ticking (`doors timer=27095` in `2287 ms` ≈ `2000 + 11×2281`), because
unlocked `umass`/`block` polling runs with `IF=0` on the caller's core; that is
tracked as **K-10**.

- **K-3 (BSP tick device poll audit under KVM):** measured with a temporary
  per-part `monotonic_ns()` probe across 2- and 4-core KVM runs of
  `taskbar-smoke` (93 windows), `audio-preferences`, `smp-stress`, and
  `diskmgmt-smoke`. Two real costs were found and fixed:
  1. `random::tick()` called `virtio_rng::poll()` on every 1 ms tick (1,000
     VirtIO VMEXITS/s + BLAKE2s hashing even with a full pool and a 60 s
     reseed interval), averaging **13.1–19.1 µs/tick**. Gating it on
     `!g_seeded || g_pool_bits < kSeedBits` dropped `rand` to **0.0–0.2 µs/tick**
     (max 10–42 µs) and cut total BSP tick average from ~55–60 µs to 25–44 µs.
  2. Under saturated 2-core `smp-stress`, `block::writeback_tick()` triggered
     its 1 s forced synchronous writeback step inside the BSP tick (`wb` max
     **12,231 µs**). Adding `block::writeback_overdue()` (500 ms threshold) so
     APs leaving unlocked storage syscalls step writeback BKL-free reduced
     saturated 2-core `wb` max to 3,583 µs (0.5 µs avg / 197 µs max on 4-core).

  Measured per-part BSP tick cost after both fixes (KVM, avg / max µs):

  | Part | `taskbar-smoke` (4c, 93w) | `audio-preferences` (4c) | `smp-stress` (4c) | `smp-stress` (2c) |
  | --- | --- | --- | --- | --- |
  | `boot_screen::animate` | 0.1 / 47 | 1.3 / 66 | 0.9 / 66 | 0.7 / 78 |
  | `display::poll` | 0.2 / 22 | 0.1 / 5 | 0.1 / 2 | 0.0 / 11 |
  | `input::poll_from_tick` | 1.4 / 11238\* | 1.4 / 61 | 1.1 / 60 | 0.7 / 47 |
  | `azalia::poll` | 0.6 / 40 | 0.7 / 2 | 0.5 / 2 | 0.3 / 45 |
  | `console::serial_tick` | 0.9 / 30 | 0.9 / 7 | 0.6 / 6 | 7.8 / 1049 |
  | `object::poll_timers` | 1.8 / 30 | 1.5 / 8 | 1.1 / 5 | 1.0 / 18 |
  | `net::tick` | 2.6 / 11018\* | 1.7 / 9 | 1.4 / 20 | 0.9 / 18 |
  | `random::tick` | 0.2 / 42 | 0.2 / 10 | 0.1 / 12 | 0.0 / 22 |
  | thread wakeups (`wake_*`) | 24.1 / 122 | 12.3 / 25 | 10.8 / 104 | 8.3 / 38 |
  | `block::writeback_tick` | 0.6 / 166 | 0.7 / 250 | 0.5 / 197 | 5.2 / 3583 |
  | `storage_safe_point` | 1.6 / 40 | 1.6 / 10 | 1.3 / 10 | 0.9 / 17 |
  | `iommu::tick` / `iud::tick` | 0.1 / 25, 0.1 / 21 | 0.2 / 3, 0.2 / 6 | 0.1 / 3, 0.1 / 2 | 0.0 / 6, 0.0 / 13 |
  | `vm::reclaim_deferred_views` | 0.8 / 24 | 0.8 / 6 | 0.7 / 8 | 0.4 / 18 |

  \* Single-instruction I/O-port exits (`inb(0x64)`, RTL8139 `inw`) stalled once
  behind QEMU's global BQL during QMP screendumps; across 186,000 ticks the
  averages stay 1.4 µs and 2.6 µs.

- **K-4 (`SXN_SYS_WRITE` 30–39 ms holds explained):** in the 2026-12-11
  "serial without the lock" run, COM1 disk-file writes ran concurrently with
  HDA MMIO (`SXN_SYS_WRITE` on `/dev/audio0`), stalling HDA MMIO behind QEMU's
  single global BQL for 30–39 ms. Once serial returned inside the BKL, COM1
  could no longer overlap `SXN_SYS_WRITE`, shifting host-disk stalls into the
  tick (50.8 ms) and high-frequency `RECVFROM`; moving serial off host disk
  (`ringbuf` / `/dev/shm`) eliminated them. Slices 5.5, 5.6a, 5.7b and 5.7c have
  since moved all four hot `SXN_SYS_WRITE` targets (pipes, files, `/dev/audio0`,
  sockets) off the BKL.
- **K-7 (lost ticks under disk I/O with BKL free):** sampling QEMU's threads
  (`/proc/<pid>/task/*/wchan`) during 4-core KVM `sxfs3-smoke` (8,951 samples,
  47 windows) recorded 527 `worker:bio_await` samples and `lost=10–191 ms`
  while tick handler max stayed 76–434 µs, dropping to `lost=0 ms` in calm
  windows. An experimental `smp::interrupt_window()` every 64 spins in
  `ahci::issue()` did not reduce `lost=` (`6–272 ms`), proving the loss comes
  from QEMU's host `bio_await`/BQL stalls and KVM periodic LAPIC coalescing
  rather than SavanXP holding a lock or `IF=0`. The ring-0 non-preemption guard
  and `smp::Cpu::in_interrupt_window` added during the experiment are kept to
  harden slice 5.8's `fork` interrupt windows.
- **K-8 (KVM boot reliability):** 10 of 10 consecutive 4-core KVM
  `windowd-smoke` boots with QMP open under continuous host CPU+disk load
  (`dd conv=fdatasync` + `/dev/urandom`) booted and passed (`no_boot=0`), in
  addition to 150+ consecutive zero-`NO BOOT` runs across slices 5.6–5.8.

The criterion the slice was planned with: done when the 4 MB copy of the
table above leaves `held` and the compositor's frame rate where an idle desktop has them, and the tick clock loses no time.
Done also when `audio-preferences` passes repeatedly under KVM with no HDA
underrun ([what storage under the lock sounds like](#what-storage-under-the-lock-sounds-like)).
The criterion was TCG until the measurements above; it moved to KVM because
under TCG the result follows the kernel's layout more than its code.

**Future work under TCG.** `audio-preferences` under TCG is still where a
slow machine shows first, and it should become a usable measure again:
- find what the BSP's vCPU does for the 350-700 ms it cannot take its tick
  (sampling QEMU's own threads, with gdb launching QEMU and `thread apply all
  bt` on each stop, changes no guest layout);
- a late-wakeup counter carried by every kernel in `timer-stats:`, so that a
  control and a change share the same probe;
- `audiod`'s margin: a lead longer than the 100 ms render cap, so one late
  turn does not underrun.

**Pending: KVM does not always boot.** Six of the twelve KVM runs above, on
both trees alike, stopped before the kernel: five with no serial output at
all, inside OVMF, and one after `BdsDxe: starting Boot0002`, as Limine began
to draw. In November two of four did the same, then only on the branch's
side. Not reproduced on 2026-12-11: 25 KVM boots in a row on master plus two
small fixes, all reached the system (15 `./build.sh smoke --accel kvm
--scenario smoke`, 10 `shoot.sh --scenario desktop --accel kvm` with the run
disk on an NVMe partition), QEMU pinned to four host threads while another
session's benchmark ran on three other cores. The failing batches ran on the
hard disk with the host loaded, and with `--keep-running` and a QMP session
open; which of those matters is not known. Two runner refusals look like it
and are not: `build.sh` takes `--accel` after the command, and `shoot.sh`
stops at once on a smoke specification still planted ("run ./build.sh build
first").

The power-off path's reliance on the lock is answered in the same slice,
not after it.

<a id="usb-sticks"></a>**USB sticks read outside the lock too (2026-12-16).** A
root on a USB stick (Ryzen 5 1600, 12 cores, `usb0p2` from
`./build.sh prepare-disk`, Build 1228) held the kernel lock 187 ms and 3.6 s in
`SXN_SYS_READ`, 1.5 s in a POSIX read, about 145 ms on each Linux `execve`
and 410 ms in `SXN_SYS_SECTION_OPEN_RANGE`, with `wait` at 35-59% of 12
cores and ticks lost. `umass` writes through (`deferred_writes = false`, so a
pulled stick loses at most the write in flight), and only disks that queue
their writes took the read path that waits without the lock. That path is no
longer tied to the writeback queue: `DeviceOps::unlocked_reads` gives it to a
disk that writes through, and `umass` sets it
([BLOCK_WRITEBACK.md](../../kernel/BLOCK_WRITEBACK.md#reads-outside-the-kernel-lock)).

- *What had to be kept off the controller.* Bulk-Only polls the host
  controller to completion and needs nothing the lock guards, but the BSP's
  tick drains the same xHCI event ring (`input::poll` → `usb::poll`), and the
  RNDIS link submits bulk transfers from the network stack. While a stick's
  read waits (`block::unlocked_read_context()` names one of its disks,
  `usb::storage_reading_unlocked`), `usb::poll`, `usb::service` and RNDIS's
  transmit and receive do nothing; the reading core's own wait drains the
  events, and the HID reports and port changes it records are taken once the
  read ends. USB input waits at most one stick read, as it did when the read
  held the lock.
- *Measured* on 2026-12-16 under KVM, 4 cores, the stick image from
  `prepare-disk` as a `usb-storage` on xHCI and the only disk, the core
  `smoke` program as the load, three runs side by side for each kernel. The
  smoke's busy window:

  | Kernel | `held` | `wait` of 4 cores | Longest hold | Ticks lost | Boot window lost |
  | --- | --- | --- | --- | --- | --- |
  | Before (3e767220) | 18% | 6-8% | 12.5-26.4 ms, `SPAWN` or `SECTION_CREATE` | 92-128 ms | 19-22% |
  | After | 16-17% | 4-5% | 11.3-14.5 ms, `SECTION_CREATE`, `SYNC` or `UNLINK` | 69-95 ms | 8-10% |

  `SXN_SYS_SECTION_OPEN_RANGE` (36-48 ms a window, up to 11 ms a call) and
  `SAVANXP_SYS_SPAWN` (up to 26 ms) left the `top held` line. On 2027-01-01,
  Ryzen Build 1302 (`usb0p2`, 12 cores, ~5 min 13 s, with slices 5.3–5.8 and
  `unlocked_writes`) verified the metal win: BKL max hold fell from 3.6 s
  (Build 1228) to **2.57 ms** (`SXN_SYS_WAITPID`), storage syscalls stayed
  ≤ 0.43 ms (`SXN_SYS_CREATE_FILE` 431 µs, `SXN_SYS_SPAWN_EX` 295 µs,
  `SXN_SYS_STORAGE_MOUNT` 287 µs), `wait` dropped from 35–59% to **1–5%**
  (2–3% typical), and all 11 subsystem locks reported `contended=0% wait=0%`.
  ([POLISH_ROADMAP.md](POLISH_ROADMAP.md#2-the-kernel-lock-slice-52), K-9.)
- *Closed on metal (2027-01-01):* stick writes and flushes now also wait
  outside the kernel lock (`DeviceOps::unlocked_writes`). One new follow-up
  remains (**K-10**): because unlocked `umass`/`block` polling runs with `IF=0`
  on the caller's core, when it runs on CPU 0 the BSP alone loses `16–317 ms`
  (1–13%) of ticks during `usb0p2` I/O bursts.

**5.3 — leaf locks. Done (2026-12-12); started by decision ([the verdict](#verdict-not-yet-for-the-split-now-for-storage)).** `physical_memory`, `heap`, and the console with the
system log each get a lock of their own, still taken under the kernel lock,
where they never wait. They buy nothing by themselves; they are what lets any
later slice allocate or print without the kernel lock. Order from the global
counts of the original plan in [phase 4](#phase-4--the-debt-around-the-bkl-and-a-way-to-measure-it--done).

- *`physical_memory`.* **Done (2026-12-12).** One lock, rank
  `physical_memory`, over the free-region list and its counts, taken by
  every entry with interrupts saved and off (`sync::ScopedInterruptsOffLock`,
  because boot code reaches the allocator with interrupts on). Nothing is
  called with it held. `tools/kvm_suite.sh`: 18 of 18.
- *`heap`.* **Done (2026-12-12).** One lock, rank `heap`, just below
  `physical_memory`, over the arenas, their blocks and the used count,
  taken by every entry the same way. The page allocator is the only thing
  called with it held, for a new arena or to give an empty one back.
  `tools/kvm_suite.sh`: 18 of 18.
- *The console and the system log.* **Done (2026-12-12).** Two locks, not
  one, because the log is read by system calls that never pass through the
  console: rank `console` over the text screen, the serial queue and the
  deferred output, and rank `klog` after it over the log. The console calls
  the log and the display driver with its lock held, so the order is
  kernel, acpi, console, klog, heap, physical_memory. Every entry takes them
  through `sync::ScopedOutputLock`, which does not take the lock again on a
  core already inside (a fault or a panic in the middle of a write), nor on
  any core once a panic has stopped the others. The serial batch is taken out
  under the console's lock and that lock is released before the kernel lock
  is: releasing the kernel lock inside the console's would take it back out
  of rank order, which the check would stop. The deferral of a core's output
  while it runs without the kernel lock stays; with the console's lock it
  could go, which is a change of behavior for its own commit.
  `tools/kvm_suite.sh`: 18 of 18; `power-smoke` and `power-button-smoke`
  pass. One `smoke` run failed in `libctest`'s date checks, not this change:
  the POSIX runtime anchors `CLOCK_REALTIME` on whole seconds of the date
  at an arbitrary point in a second, so it can trail `time()` by up to one
  (`sx_epoch_ns`), reported apart. Three more runs passed.

**What 5.3 leaves for 5.4.** The locks exist and keep their order; nothing
runs without the kernel lock yet. The first code that does is 5.4's, and the
rank check is what will catch a 5.4 path that takes them out of order.

**5.4 — the scheduler's lock, and the TLB without the kernel lock. Done
(2026-12-26); started by decision, like 5.3.** The gate
to every syscall that can block or wake. The thread table, the ready queue and
the wait state get one lock; "released after the stack switch" becomes that
lock's rule. The two TLB syncs move from `lock_kernel()` to the kernel's
entries, and an unmap waits until every core has entered the kernel since, or
is outside it. That wait is bounded because an entry runs to completion —
with `smp::wait_for_interrupt()`'s sleepers counted as outside, since they
sync when they wake. The design to evaluate first; if it does not hold, the
IPI phase 3 set aside comes back, against cores that wait with interrupts on.

- *The TLB at the doors.* **Done (2026-12-13).** The design held, with one
  addition: a core spinning for the kernel lock counts as outside too, or
  the unmapper (which holds the lock) would wait for a core that waits for
  it, phase 3's deadlock again. Every door calls `smp::enter_kernel()`
  before it takes the lock and `smp::leave_kernel()` after it releases it
  (the stubs in `context.S`, `dispatch_external_vector`, `handle_exception`);
  entering marks the core inside (`Cpu::in_kernel`) and runs both syncs.
  `lock_kernel()` marks the core outside while it spins and enters again
  once it holds the lock, so a core that spun is synced like one that just
  came in. `run_without_kernel_lock()` and `wait_for_interrupt()` mark it
  outside for their wait, which already touched no unmappable memory.
  `unmap_kernel_pages()` and `retarget_kernel_page()` end in
  `vm::wait_for_kernel_tlb()`, which spins while another core is inside with
  a TLB older than the unmap (`vm::kernel_tlb_behind`), and panics if the
  unmapper holds any lock but the kernel's: a core waited on could be
  spinning for it. Entering stores `in_kernel` and then reads the
  generation; unmapping stores the generation and then reads `in_kernel`;
  both sequentially consistent, so either the entering core flushes or the
  unmapper waits for it. The user half keeps its deferred release and gains
  only the sync at the door; its counters became atomics, since a core now
  reads them before it holds the lock. Nothing runs inside the kernel
  without the kernel lock yet, so today the wait finds nobody but a core
  between its door and its lock; it is there for the first converted
  syscall. Proven at boot: an AP held inside by the ping counts as behind
  the next unmap and stops counting once it leaves (`smp: TLB wait ok`,
  scenario `smp-tlb-wait`, now in `tools/kvm_suite.sh`).
  `tools/kvm_suite.sh`: 20 of 20, every boot reached the kernel; under TCG
  `smoke`, `native-test`, `power-smoke` and `power-button-smoke` pass.
- *The scheduler's lock and first unlocked syscalls.* **Done (2026-12-26).**
  The syscall door (`x86_64_syscall_entry` / `savanxp_syscall_enter`) no longer
  takes the big kernel lock unconditionally; it marks the core inside and syncs
  its TLB (`smp::enter_kernel()`), and `handle_syscall()` takes the big kernel
  lock only for calls not yet converted. Two new lock ranks land in
  [`lock_rank.hpp`](../../../include/kernel/lock_rank.hpp): `Rank::scheduler`
  right after `Rank::kernel` (for `g_scheduler_lock` in `kernel/process.cpp`,
  reporting via `smp-stats: sched-lock ...`) and `Rank::timer` as the innermost
  leaf (for `pm_timer_ns()` in `kernel/uacpi_glue.cpp`, making
  `timer::monotonic_ns()` safe from `klog`, the scheduler and unlocked clock
  calls). `sync::assert_held()` / `lock_rank::assert_held()` check lock
  ownership at runtime on leaf and scheduler helpers and format violations on
  the stack straight into `panic()` so they cannot deadlock on `g_console_lock`.
  Rather than holding `g_scheduler_lock` across `finish_user_call()`,
  `prepare_user_return()` and `release_thread()` (whose kernel-stack unmap
  waits for kernel TLBs and forbids holding any lock other than the kernel
  lock), each thread carries `Thread::on_cpu` and each core carries
  `smp::Cpu::leaving`: `switch_to_thread_locked()` keeps `on_cpu` set on the
  outgoing stack owner until `savanxp_kernel_leave()` clears it in
  `process::finish_context_switch()` after `%rsp` has left the old stack, while
  `runnable_here()` skips any thread active on another core or leaving this one.
  First syscalls running without the big kernel lock (counted by `unlocked=` in
  `smp-stats:`): `SXN_SYS_CLOCK`, `SXN_SYS_THREAD_ID`, `SXN_SYS_SET_THREAD_BASE`,
  `SXN_SYS_WAKE_ADDRESS` (serialized against `wait_on_address()` and
  `wake_wait_timeouts()` on `g_scheduler_lock` alone), and POSIX
  `SAVANXP_SYS_GETPID`, `SAVANXP_SYS_UPTIME_MS` and `SAVANXP_SYS_MONOTONIC_NS`
  through `subsystem::register_unlocked_dispatcher`.
  Concurrency verification added alongside the slice: multi-threaded host TSan
  test `spinlock-concurrency-test` (6 threads hammering `sync::SpinLock`,
  `physical_memory` and `klog`), SUN multi-core race stress test `smp-stress`
  (`sdk/smpstress/main.c`: 5.2 storage/close/spawn-in races, 5.4a TLB/sections,
  `wait_address` lost-wake, concurrent pipes/events, thread/klog churn, and
  unlocked syscalls vs BKL contenders), and both `pthread-test` and `smp-stress`
  added to `tools/kvm_suite.sh`.
  Measured on 2026-12-26 (Ryzen 5 1600, KVM): `tools/kvm_suite.sh` 24 of 24
  passed (12 scenarios × 2 and 4 cores, zero NO BOOTs); 4-core `native-test`
  logged `unlocked=832396` in one 2 s window with `sched-lock acq=90273
  contended=11% wait=0% (max 19 us) held=1% (max 23 us)`; 4-core `smoke` logged
  `unlocked=166608`–`262381`; 4-core `smp-stress` passed in 498 ms.

**5.5 — objects. Done (2026-12-27); started by decision, like 5.3 and 5.4.**
Handle tables per process; pipes, ports, events and
sections per object. The wakers are the hard part: a waker that completes a
sleeper's read holds the object, the sleeper's thread and its address space at
once, which fixes the order of those three ranks. The first syscalls that can
be marked as running without the kernel lock are the ones the desktop's
round trip is made of — pipe read and write, `WAIT_ONE`, `EVENT_SET` — and
`spin` is the measurement.

- *Object, handle and address-space locks, and the unlocked round trip.*
  **Done (2026-12-27).** Four ranks in
  [`lock_rank.hpp`](../../../include/kernel/lock_rank.hpp) now order the path:
  `handle_table` (a per-process handle-table lock, `ScopedHandleTableLock`,
  with retained lookups and entry copies for `native_dispatch`,
  `posix_translation`, `linux_dispatch`, `sx_file`, `fb_gpu` and
  `virtio_gpu`), `object` (per-pool locks in `kernel/object.cpp` for events,
  timers, sections, semaphores, ports and thread objects, per-port locks, and
  one lock per `Pipe`), `scheduler` (`g_scheduler_lock`), and `address_space`
  (`VmSpace::lock`, owned by a parallel per-slot array and preserved across
  `transfer_address_space()` in fork/exec/vfork; `ScopedSpaceLock` guards page
  tables, regions, section views and cross-process user copies, with
  `read_user_memory`/`write_user_memory` holding it across validation and
  copy).
  Pipes no longer make wakers scan the handle table: `Pipe` carries a
  scheduler-locked readiness summary (`sched_size`, `sched_reader_refs`,
  `sched_writer_refs`) and a blocked thread retains its pipe end in
  `Thread::blocked_io`. `pump_pipe_waiters_locked()` holds the pipe lock and
  `g_scheduler_lock`, then takes each sleeper's space lock to copy straight
  into or out of its buffer, in the rank order above.
  New syscalls running without the big kernel lock: SUN `SXN_SYS_WAIT_ADDRESS`,
  `SXN_SYS_EVENT_SET`, `SXN_SYS_EVENT_RESET`, `SXN_SYS_WAIT_ONE`,
  `SXN_SYS_WAIT_MANY`, `SXN_SYS_READ` and `SXN_SYS_WRITE` on pipes; POSIX
  `SAVANXP_SYS_EVENT_SET`, `SAVANXP_SYS_EVENT_RESET`,
  `SAVANXP_SYS_SEMAPHORE_RELEASE`, `SAVANXP_SYS_WAIT_ONE`,
  `SAVANXP_SYS_WAIT_MANY`, `SAVANXP_SYS_READ` and `SAVANXP_SYS_WRITE` on pipes.
  Non-pipe reads, writes and waits still fall back to the big kernel lock, as
  does POSIX `SAVANXP_SYS_POLL`: poll runs device background service
  (`device::service_background()`, `input::poll()`, `net::poll()`) and the
  drivers still assume the big kernel lock until 5.7. Measured on `spin` under
  KVM + virtio, unlocking POSIX poll starved the GPU's MSI-X background work to
  the 1 kHz timer and dropped the compositor from ~5 500 to 1 000 fps.
  `smp-stats:` reports the new lock contention under `handle-lock`,
  `pipe-lock`, `obj-pool-lock` and `space-lock`, and counts these calls in
  `unlocked=`.
  Verification added alongside the slice: `lock-rank-test` covers the new ranks
  and conflicts; `spinlock-concurrency-test` adds
  `test_object_lock_hierarchy` (6 threads taking `handle_table -> object ->
  scheduler -> address_space` and every shorter suffix); `smp-stress` phase 7
  runs 3 000 pipe/event `wait_many` round trips while another thread races
  handle duplicate/close and section view map/unmap, and `smp-stress`'s
  description in `tools/smoke_catalog.py` names it.
  Measured on 2026-12-27 (Ryzen 5 1600, KVM): `./build.sh build` OK;
  `./build.sh test` 115 passed + 5 Win32 fixture tests skipped out of 120
  (including `lock-rank-test` and `spinlock-concurrency-test` under TSan);
  TCG smokes `smoke`, `native-test`, `smp-stress`, `power-smoke` and
  `power-button-smoke` pass; `spin` (KVM + virtio, 2 cores, ten 2 s windows)
  went from 5 217–5 778 fps (mean 5 501, two baseline runs at `8d253bdd`) to
  5 216–6 007 fps (mean 5 680), with the rejected unlocked-poll variant at
  1 000.2–1 000.4 fps. Full `tools/kvm_suite.sh`: 24 of 24 passed (12
  scenarios × 2 and 4 cores, zero NO BOOTs); 4-core `native-test` logged
  `unlocked=859845` in one 2 s window with `sched-lock acq=103598 contended=33%
  wait=0% (max 64 us) held=1% (max 21 us)` and `space-lock acq=45252
  contended=0% wait=0% (max 0 us) held=0% (max 130 us)`; 4-core `smp-stress`
  passed in 625 ms with phase 7's 3 000 round trips in 100 ms.
- *Section/view syscalls, thread-safe user TLB shootdown and non-file close
  (slice 5.5b).* **Done (2026-12-30).** Directly closes the section/view BKL
  holds identified by the 2026-12-29 audit (`BKL_AUDIT.md`, priority 2:
  `SECTION_CREATE` 11.1 ms, `UNMAP_VIEW` 6.2 ms, `MAP_VIEW` 3.0 ms in `smoke`).
  Moves `g_stale_cpus` into `VmSpace::stale_cpus` (guarded by `VmSpace::lock`),
  adds `Rank::tlb` (`g_shootdown_lock`, reported as `smp-stats: tlb-lock`) to
  serialize `g_shootdown_sequence`, monotonic `g_flush_requested[]` updates,
  `g_deferred_views` and `g_deferred_pages`, makes `g_view_failure` atomic,
  and changes `vm::reclaim_deferred_views()` to unlink ready records under
  `g_shootdown_lock` and free/release them outside the lock (skipping
  `file_backed` sections when called without the BKL until slice 5.6 locks
  the VFS). Adds `object::try_retain()` in `object::poll_timers()` so timer
  polling cannot resurrect a timer object concurrently being destroyed.
  Unlocks SUN and POSIX `SECTION_CREATE`, `MAP_VIEW`, `MAP_VIEW_AT`,
  `UNMAP_VIEW`, `PROTECT_VIEW` and `CLOSE` for anonymous sections, events,
  semaphores and timers (file-backed sections and I/O handles fall back to the
  BKL; `try_unlocked_unmap_view` routes through `sx::try_unmap_view_unlocked`
  to preserve the `process -> sx -> vm` boundary).
  Verification: `lock-rank-test` and `spinlock-concurrency-test` (TSan) cover
  `Rank::tlb`; `smp-stress` adds phase 8 (4 threads × 120 concurrent
  create/map/write/protect-RO/protect-RW/close/unmap + shared-section
  shootdown cycles). Measured on 2026-12-30 (Ryzen 5 1600, KVM):
  `./build.sh build` OK; all 116 non-skipped host tests pass (5 Win32 fixture
  tests skipped); full `tools/kvm_suite.sh`: 24 of 24 passed (12 scenarios ×
  2 and 4 cores, zero NO BOOTs). In 4-core KVM `smoke`, `SECTION_CREATE`,
  `MAP_VIEW` and `UNMAP_VIEW` left the BKL entirely; window-1 peak BKL hold
  dropped from 11 122 µs to 2 660 µs (`held` 33% → 22%, `wait` 5% → 2%), with
  `tlb-lock acq=2453 contended=0% wait=0% (max 0 us) held=0% (max 6 us)`. In
  4-core KVM `smp-stress`, phase 8 completed 480 cycles in 13–15 ms with
  `tlb-lock acq=21056 contended=0% wait=0% (max 3 us) held=0% (max 7 us)`.

**5.6 — files. Done (2026-12-30): slices 5.6a (block/RTC locks, non-spinning
storage gate and BKL-free file syscalls) and 5.6b (per-volume gates, FatFs
`FF_FS_REENTRANT` and VFS per-node cache pinning).** The VFS, then SxFS per
volume, then FatFs with `FF_FS_REENTRANT`. After 5.2 the paths are already
audited for running twice. The VFS's bounded cache gives slots back at
system-call entry because, under the one lock, no other core can be halfway
through a lookup there
([VFS_ROADMAP.md](VFS_ROADMAP.md#vfs-c--component-resolution-and-bounded-directory-caches),
slice 2): taking the VFS off that lock needs another rule for when an
unretained `Vnode*` is safe.

- *Block/RTC locks, non-spinning storage owner gate and BKL-free file syscalls
  (slice 5.6a).* **Done (2026-12-30).** Closes the `sxfs3-smoke` BKL holds
  highlighted by the 2026-12-29 audit (`BKL_AUDIT.md`, priority 2: `held`
  18–50%, `wait` up to 27%, 8.1–9.8 ms holds in `SXN_SYS_WRITE_FILE` and
  `SXN_SYS_DELETE_PATH`) without holding a spinlock across disk waits or
  regressing 5.2's unlocked disk reads.
  Adds two new ranks to [`lock_rank.hpp`](../../../include/kernel/lock_rank.hpp):
  `Rank::block` (`g_block_lock` in `kernel/block.cpp`, reported as
  `smp-stats: block-lock`, guarding the device table, writeback queue, read
  cache and in-flight command metadata while always unlocking around driver
  I/O, partition forwarding and `g_unlocked_wait`), and `Rank::rtc`
  (`g_rtc_lock` in `kernel/rtc.cpp`, serializing CMOS I/O, epoch cache and
  timezone queries so filesystems and wall-clock calls no longer require the
  BKL; config file writes still run outside `g_rtc_lock`).
  Generalizes 5.2's single-owner storage rule into a non-spinning storage
  ownership gate (`block::try_acquire_storage_owner`, `release_storage_owner`,
  `storage_busy`, `storage_owned_here`, `storage_owned_by_other_cpu`): at most
  one core runs VFS/filesystem/storage code at a time without holding the BKL
  or spinning with `IF=0`, while competing storage callers park at the door
  (`WaitReason::storage`, re-checked under `g_scheduler_lock` to prevent lost
  wakeups; `WaitReason::queue_room` and `WaitReason::writeback` parking and
  tick rechecks are likewise scheduler-locked). `vfs::retain`/`vfs::release`
  use atomic reference counts and a lock-free deferred-release stack when
  another core owns storage; `vm::reclaim_deferred_views()` skips file-backed
  sections while `block::storage_busy()`; `finish_context_switch()` panics if
  storage ownership is ever leaked across kernel exit.
  Unlocks SUN `READ`/`WRITE` (regular files), `READ_FILE_AT`/`WRITE_FILE_AT`,
  `SEEK_FILE`, `WRITE_FILE`, `WRITE_IF_UNCHANGED`, `DELETE_IF_UNCHANGED`,
  `FLUSH_FILE`, `MAKE_DIRECTORY`, `RENAME_PATH`/`RENAME_NOREPLACE`,
  `DELETE_PATH`, `DELETE_DIRECTORY`, `SET_FILE_SIZE`, `QUERY_PATH`,
  `QUERY_LINK`, `QUERY_FILE`, `FILE_REVISION`, `READ_LINK`, `MAKE_LINK`,
  `SYSTEM_TIME` and `SYSTEM_TIME_NS`, plus POSIX `READ`/`WRITE` (regular
  files), `PREAD`/`PWRITE`, `SEEK`, `UNLINK`, `MKDIR`/`MKDIR_MODE`, `RMDIR`,
  `TRUNCATE`, `RENAME`/`RENAME_NOREPLACE`, `STAT`/`STAT_EX`/`STAT64`,
  `LSTAT64`, `READLINK` and `ACCESS`.
  What remains for 5.6b (parallel operations across distinct volumes):
  ranking SxFS v2's `MutationGuard` and SxFS v3's `Call` per volume, enabling
  FatFs `FF_FS_REENTRANT` (safe only once a volume lock never wraps a
  BKL-dropping `run_without_kernel_lock`), and replacing global VFS trim
  ownership with per-node pinning.
  Verification: `lock-rank-test`, `spinlock-concurrency-test` (TSan),
  `rtc-test`, `block-writeback-test` (storage owner gate + writeback pause),
  and `smp-stress` phase 9 (4 threads × 20 concurrent BKL-free file cycles
  racing a BKL `sxn_system_info` contender + `sxn_system_time_ns`).
  Measured on 2026-12-30 (Ryzen 5 1600, KVM): `./build.sh build` OK (0
  warnings); `./build.sh test` 116 passed + 5 Win32 fixture tests skipped out
  of 121; TCG smokes `smoke`, `native-test`, `power-smoke`,
  `power-button-smoke` and `linux-hello` pass; `./tools/verify_doom_persistence.sh`
  passes; full `tools/kvm_suite.sh`: 24 of 24 passed (12 scenarios × 2 and
  4 cores, zero NO BOOTs). In 4-core KVM `sxfs3-smoke`, BKL `held` dropped
  from 40–48% to 7%, `wait` from 20–27% to 0%, peak hold from 8 111 µs to
  144–248 µs, and lost ticks to 0–3 ms (0%), with `block-lock acq=19876
  contended=0% wait=0% (max 0 us) held=1% (max 29 us)`. In 4-core KVM `smoke`,
  BKL acquisitions dropped from 1 517 577 (pre-5.5b) to 24 553–25 936
  (`held` 12–15%, `wait` 1–2%, `unlocked` 1 380 113–1 632 035). In 4-core KVM
  `smp-stress`, phase 9 passed with 0 ms lost ticks and `block-lock
  contended=0%`.
- *Per-volume ownership gates, FatFs `FF_FS_REENTRANT` and VFS per-node cache
  pinning (slice 5.6b).* **Done (2026-12-30).** Replaces the remaining unranked
  / non-atomic filesystem exclusion mechanisms and adds per-node VFS cache
  pinning so active nodes cannot be evicted by `vfs::trim()`.
  Adds `fs::VolumeGate` / `fs::ScopedVolumeGate`
  ([`fs_volume_lock.hpp`](../../../include/kernel/fs_volume_lock.hpp)), an
  atomic per-volume exclusion gate with x86 `pause` hint and contention
  counters that is intentionally not a `sync::SpinLock` so volume calls can
  safely hold it across synchronous disk I/O and `block::`'s BKL-dropping read
  waits. Migrates SxFS v2's `MutationGuard` (`kernel/sxfs.cpp`, retiring the
  raw pause-less `__atomic_test_and_set` spinloop) and SxFS v3's `Call`
  (`kernel/sxfs3.cpp`, upgrading the non-atomic `bool busy` check) onto
  `fs::ScopedVolumeGate`, and enables `FF_FS_REENTRANT = 1` in
  `kernel/fatfs/ffconf.h` backed by per-volume `fs::VolumeGate` instances in
  `kernel/fat_diskio.cpp` (with single-threaded host-tool stubs in
  `tools/fat_image.c`).
  Adds atomic per-node cache pinning (`Vnode::pins`, `vfs::pin()`,
  `vfs::unpin()`, `vfs::is_pinned()`, `vfs::ScopedPin`) in `include/kernel/vfs.hpp`
  and `kernel/vfs.cpp`, guarding `trim_candidate()`, `subtree_can_go()`,
  `loose_candidate()` and directory-populate rollback so a pinned node (or any
  ancestor directory containing one) is never evicted by `vfs::trim()` without
  altering `unlink`/`rmdir`/`unmount` holder (`references`) semantics;
  `vfs::read()` and `vfs::write()` pin their active node for the duration of
  the transfer. Note: `kernel/ahci.cpp` and `kernel/nvme.cpp` each still share
  one contiguous `g_bounce` DMA buffer across disks, so `block::`'s
  non-spinning storage ownership gate (`g_storage_owner_cpu`) remains in place
  to serialize hardware DMA until those storage drivers allocate per-disk
  bounce buffers (storage driver work, not BKL work: all file/VFS/block
  syscalls already run off the BKL).
  Verification: `sxfs3-vfs-test` verifies `vfs::ScopedPin` protects an unheld
  node across `vfs::trim()` and allows eviction once unpinned;
  `spinlock-concurrency-test` (TSan) adds
  `test_fs_volume_gate_parallel_and_contended()` proving parallel acquisition
  across distinct volumes and mutual exclusion under 6-thread contention;
  `fat-volume-test` and `fat-vfs-test` exercise FatFs with `FF_FS_REENTRANT = 1`.
  Measured on 2026-12-30 (Ryzen 5 1600, KVM): `./build.sh build` OK;
  `./build.sh test` + `win32-harness-test` 116 passed + 5 Win32 fixture tests
  skipped out of 121; `./tools/verify_doom_persistence.sh` PASS; 4-core KVM
  `sxfs-smoke`, `sxfs3-smoke` (`held` 6–10%, `wait` 0%, `block-lock
  contended=0%`), `sxfs3-cut-smoke`, `diskmgmt-smoke` and `smp-stress` pass;
  full `tools/kvm_suite.sh`: 24 of 24 passed (12 scenarios × 2 and 4 cores,
  zero NO BOOTs).

**5.7 — drivers. Done (2026-12-30): slices 5.7a (display/GPU + targeted/unlocked
`poll`), 5.7b (audio, input and BKL-free GPU/PS/2 IRQs) and 5.7c (network/NIC,
BKL-free socket syscalls and lock-free NIC IRQs).** The bulk of the lines, as
the original plan said: one lock per device instance, interrupt handlers marked
one by one. GPU first, because `SXN_SYS_DEVICE_CONTROL` and `SAVANXP_SYS_POLL`
were the top holders under `spin`; then audio, input and network.

- *Display/GPU lock (`Rank::gpu`), BKL-free `/dev/gpu0` control and
  targeted/unlocked `SAVANXP_SYS_POLL` (slice 5.7a).* **Done (2026-12-30).**
  Directly closes the `spin` BKL holds from the 2026-12-29 audit
  (`BKL_AUDIT.md`, priority 3: `held` 62–63% on VGA and 51–55% on virtio,
  led by `SXN_SYS_DEVICE_CONTROL` and `SAVANXP_SYS_POLL`) and slice 5.1's
  `poll` cost item.
  Adds `Rank::gpu` (`g_gpu_lock` in `kernel/display.cpp`, reported as
  `smp-stats: gpu-lock`) below `handle_table`/`object`/`scheduler`/`console`,
  plus `sync::try_acquire()` so `display::poll()` skips when contended
  instead of stalling the BSP tick or concurrent polls (`fb_gpu` sets `poll`
  to null). Breaks the `console -> display` rank cycle by coalescing
  framebuffer console flushes under `g_console_lock` and dispatching them
  after release (or deferring to `console::serial_tick()` when a higher rank
  is held). Retires `virtio_gpu`'s unranked `AtomicSectionGuard` words,
  switches `pause_briefly()` to `arch::lock_spin_hint()`, makes `gpu_irq()`
  stat counters atomic, and defers driver event wakeups
  (`display::defer_object_signal()`) and `vm::unmap_kernel_pages()`
  (`display::defer_kernel_unmap()`) until right after `g_gpu_lock` is
  released so neither BKL rechecks nor `vm::wait_for_kernel_tlb()` ever run
  holding `Rank::gpu`.
  Unlocks SUN `SXN_SYS_DEVICE_CONTROL` and POSIX `SAVANXP_SYS_IOCTL` for
  `/dev/gpu0` frame/query/cursor/3D ioctls (`GPU_IOC_PRESENT_SURFACE_BATCH`,
  `PRESENT_SURFACE_REGION`, `WAIT_PRESENT`, `WAIT_IDLE`, `GET_INFO`,
  `GET_STATS`, `GET_PRESENT_TIMELINE`, `GET_CONNECTOR_PROPERTIES`,
  `GET_SCANOUTS`, `SET_CURSOR`, `MOVE_CURSOR`, `3D_*`), SUN `SXN_SYS_GFX_INFO`,
  and ready/non-blocking POSIX `SAVANXP_SYS_POLL` on pipes, regular files and
  waitables (still calling `device::service_background()` under
  `try_acquire(g_gpu_lock)` so virtio-gpu's MSI-X DPC stays at full speed).
  `poll_fds()` on the BKL path also skips `input::poll()` and `net::poll()`
  unless the polled set actually contains a tty/device or socket.
  Verification: `lock-rank-test` and `spinlock-concurrency-test` (TSan)
  cover `Rank::gpu` and `sync::try_acquire()`; `smp-stress` adds phase 10
  (4 threads × 300 concurrent `/dev/gpu0` queries + `sxn_gfx_info` racing a
  BKL contender: 6 000 queries in 14 ms, `gpu-lock acq=6001 contended=19%
  wait=0% max 14 us`). Measured on 2026-12-30 (Ryzen 5 1600, KVM):
  `./build.sh build` OK; `./build.sh test` 116 passed + 5 Win32 fixture tests
  skipped out of 121; TCG smokes `smoke`, `native-test`, `windowd-smoke`,
  `taskbar-smoke` and `sxgui-smoke` pass; KVM `gpu-soak` (VGA & `--virtio`,
  4 cores), `lifecycle-virtio-gpu` (`--virtio`, 4 cores),
  `panic-display-front` and `panic-display-back` pass; full
  `tools/kvm_suite.sh`: 24 of 24 passed (12 scenarios × 2 and 4 cores, zero
  NO BOOTs). On KVM `spin` (4-core VGA):
  BKL `held` dropped from 65–68% to 8–13%, `wait` from 7–9% to 0%,
  `contended` from 37–41% to 10–18%, with `SXN_SYS_DEVICE_CONTROL` and
  `SAVANXP_SYS_POLL` gone from the BKL and `gpu-lock contended=0% wait=0%`
  at 5 018–6 174 fps (`tl_us` 7–8 → 2–3 µs). On KVM `spin` (2-core
  `--virtio`): BKL `held` dropped from 51–55% to 9–11%, `wait` from 6–10%
  to 0–1%, peak FPS rose from 4 638 to 4 978 fps (`compose_us` 27–31 →
  15–22 µs, `present_us` 27–33 → 21–26 µs), avoiding slice 5.5a's 1 000 fps
  DPC starvation; both final `shoot.sh` screenshots verified clean.
  In 4-core KVM `taskbar-smoke` and `sxgui-smoke`, `SAVANXP_SYS_POLL` left
  the top BKL holders and calm-window BKL `wait` dropped to 0%.
- *Audio (`Rank::audio`), input (`Rank::input`) and BKL-free device IRQs
  (slice 5.7b).* **Done (2026-12-30).** Eliminates `/dev/audio0` writes
  (`SXN_SYS_WRITE`), input device reads/ioctls and `virtio_gpu`/PS/2 device
  interrupts from the big kernel lock.
  Adds `Rank::audio` (`g_audio_lock` in `kernel/audio_device.cpp`, reported as
  `smp-stats: audio-lock`) and `Rank::input` (`g_input_lock` in
  `kernel/input.cpp`, reported as `smp-stats: input-lock`) between `gpu` and
  `handle_table`. Serializes `/dev/audio0` reads, writes, ioctls, close and
  `release_session_for`, uses `ScopedTryAudioLock` in `azalia::poll()` so the
  BSP tick never stalls on an active audio write, and tears down driver state
  under `Rank::audio` before `acquired.unwind()` in `azalia`, `ac97` and
  `virtio_sound`. Serializes input driver polling, keyboard/pointer settings,
  PS/2 raw queue and `/dev/input0`|`/dev/mouse0` queues under `Rank::input`
  (`input::poll_from_tick()` uses `ScopedTryInputLock` for non-BKL drivers and
  keeps `usb-hid` polling on the BKL; `ui::release_input_claims_for()`
  reclaims reader claims on process exit).
  Adds per-handler `requires_kernel_lock` opt-out in
  `arch::register_interrupt_handler()`, `arch::register_irq_handler()`,
  `ioapic::route_gsi()` and `ioapic::route_legacy_irq()`: `dispatch_external_vector()`
  still enters/leaves the kernel for phase 3's TLB rule, skips the BKL when
  every handler on the vector opts out (counting `unlocked_irq=` in
  `smp-stats:`), and tracks per-vector `in_flight` so
  `unregister_interrupt_handler()` drains concurrent BKL-free dispatches
  before returning. Moves `virtio_gpu` MSI-X/legacy IRQ and PS/2 IRQ1/IRQ12
  off the BKL. Unlocks SUN and POSIX `READ`/`WRITE`/`DEVICE_CONTROL`/`IOCTL`
  on `/dev/audio0` and `READ`/`DEVICE_CONTROL`/`IOCTL` on `/dev/input0`,
  `/dev/keyboard`, `/dev/pointer` and `/dev/mouse0` (falling back to the BKL
  for `/dev/mouse0` reads when `usb-hid` is registered).
  Verification: `lock-rank-test` and `spinlock-concurrency-test` (TSan) cover
  `Rank::audio`, `Rank::input` and `try_acquire`; `smp-stress` adds phase 11
  (4 threads × 250 concurrent `/dev/audio0`, `/dev/keyboard` and `/dev/pointer`
  queries racing a BKL contender: 5 000 queries in 4 ms, `audio-lock` wait=0%
  max 24 µs, `input-lock` wait=0% max 7 µs). Measured on 2026-12-30 (Ryzen 5
  1600, KVM): `./build.sh build` OK; `./build.sh test` 116 passed + 5 Win32
  fixture tests skipped out of 121; KVM `audio-devices`, `audiod-smoke`,
  `kbd-smoke`, `usb-kbd-smoke` and `lifecycle-virtio-gpu` (`--virtio`, 4 cores)
  pass; full `tools/kvm_suite.sh`: 24 of 24 passed (12 scenarios × 2 and 4
  cores, zero NO BOOTs). In 4-core KVM `taskbar-smoke` and `sxgui-smoke`,
  `SXN_SYS_WRITE` (`/dev/audio0`) left the BKL (`audio-lock contended=0%
  wait=0%`) and PS/2 interrupts ran BKL-free (`doors irq=0/0/0`,
  `unlocked_irq=10–14`, `input-lock contended=0% wait=0%`).
- *Network/NIC (`Rank::net`), IOAPIC leaf lock (`Rank::ioapic`), BKL-free
  socket syscalls and lock-free NIC IRQs (slice 5.7c).* **Done (2026-12-30).**
  Eliminates `SXN_SYS_SOCKET_RECVFROM` (the #1 non-idle BKL holder left on the
  desktop after 5.7b), SUN/POSIX socket operations, `/dev/net0` query ioctls
  and `rtl8139`/`rtl8168` interrupts from the big kernel lock.
  Adds `Rank::net` (`g_net_lock` in `kernel/net.cpp`, reported as
  `smp-stats: net-lock`) between `input` and `handle_table`, plus leaf
  `Rank::ioapic` (`g_ioapic_lock` in `kernel/ioapic.cpp`) protecting the
  indexed `IOREGSEL`/`IOWIN` window so level-triggered GSIs on IOAPICs without
  an EOI register (including QEMU Q35's version `0x11` IOAPIC) run BKL-free.
  `net::tick()` uses `ScopedTryNetLock` so the BSP tick never stalls on active
  network work; `wait_for_tick()` and IUD's `proxy_bring_up()` drop `Rank::net`
  around `smp::wait_for_interrupt()` via `ScopedNetUnlock` (recording true hold
  time without sleep time); IUD host event signals defer via
  `net::defer_object_signal()` until right after `Rank::net` releases; and
  socket readiness (`socket_can_read`/`can_write`/`has_error`/`has_hangup`/
  `bound`) is published into atomic `Socket::readiness_flags` on lock release so
  scheduler-locked wait/poll checks never acquire `Rank::net`.
  Marks `SDF_CLASS_NET` (`rtl8139`) and `rtl8168` IRQs BKL-free (taking
  `ScopedNetLock` in the handler), tears down `sdf_host`/`virtio_net` state
  under `Rank::net` before `acquired.unwind()`, and keeps USB `rndis` on the
  BKL via `Driver::requires_kernel_lock`. Unlocks SUN `SOCKET_CREATE`, `BIND`,
  `CONNECT`, `STATUS`, `SENDTO`, `RECVFROM`, socket `READ`/`WRITE`/`CLOSE` and
  `/dev/net0` query `DEVICE_CONTROL`, plus POSIX `SOCKET`, `BIND`, `SETSOCKOPT`,
  non-blocking `RECVFROM`/`READ`/`WRITE`, ready/non-blocking `POLL` on sockets,
  socket `CLOSE` and `/dev/net0` query `IOCTL` (also adding missing socket
  syscalls to `posix_call_avoids_storage()` and `native_call_avoids_storage()`
  so blocking `SAVANXP_SYS_CONNECT` never holds storage ownership across
  `smp::wait_for_interrupt()`).
  Verification: `lock-rank-test` and `spinlock-concurrency-test` (TSan) cover
  `Rank::net` and `Rank::ioapic`; `smp-stress` adds phase 12 (4 threads × 150
  concurrent `/dev/net0` queries + SUN UDP socket create/bind/recvfrom/close:
  600 cycles in 24 ms, `net-lock wait=0% max 371 us`). Measured on 2026-12-30
  (Ryzen 5 1600, KVM): `./build.sh build` OK; `./build.sh test` +
  `win32-harness-test` 116 passed + 5 Win32 fixture tests skipped out of 121;
  4-core KVM `tcp-smoke`, `net-smoke`, `posix-dns`, `https-smoke`,
  `rndis-smoke`, `iud-rtl8139-unconfined`, `lifecycle-virtio-net --virtio` and
  `smp-stress` all pass; full `tools/kvm_suite.sh`: 24 of 24 passed (12
  scenarios × 2 and 4 cores, zero NO BOOTs). In 4-core KVM `https-smoke`,
  `doors irq=0/0/0` with `unlocked_irq=1795` (window 1) and `314` (window 2),
  `net-lock` max hold 755–849 µs; in 4-core KVM `taskbar-smoke` and
  `sxgui-smoke`, `SXN_SYS_SOCKET_RECVFROM` left the BKL completely
  (`net-lock contended=0% wait=0%`, `doors irq=0/0/0`).

**5.8 — `fork`'s copy outside the lock. Done (2026-12-30).**
`vm::clone_address_space` previously copied every present page and private
section of the parent while holding the big kernel lock and `IF=0`. It now
runs in three steps without holding the BKL across the bulk copy:
1. Under the BKL, `make_child()` allocates a heap-backed private `VmSpace` and
   initializes its kernel PML4 half via `vm::create_address_space()`.
2. Outside the BKL (`smp::run_interruptible_without_kernel_lock()`),
   `vm::clone_address_space()` snapshots regions and retained section views
   under `source`'s `VmSpace::lock`, walks present private user PTEs in
   16-page batches (releasing `VmSpace::lock` and calling
   `smp::interrupt_window()` — `leave_kernel()`, `sti; pause; cli`,
   `enter_kernel()` — between batches so timers, IRQs, TLB shootdowns and
   preemption run freely), and clones private sections in 16-page batches via
   `object::clone_section()` without redundant zeroing. Each batch checks
   `process::current_thread_must_stop()` (atomic loads of `exit_requested` and
   `end_requested`) so a concurrent `terminate_process()` or sibling `exec`
   (which both defer teardown while the forking thread is `running`/`on_cpu`
   or `stopped_in_kernel`) aborts the copy cleanly.
3. Back under the BKL, `make_child()` releases deferred source section
   references (ensuring file-backed section teardown never touches VFS outside
   storage ownership), destroys the private `VmSpace` if aborted or failed, or
   allocates and publishes the child process slot.
`SAVANXP_SYS_FORK`, `SAVANXP_SYS_VFORK`, and Linux `kSysFork`/`kSysVfork`
are marked storage-free (`runs_without_storage`) so `fork` never holds
`storage_owner` across an interrupt window.
Verification: `smptest` (`subsystems/posix/userland/smptest.c`) adds
`check_unlocked_fork()` (4 MiB private `mmap` + BSS fork verifying byte-for-byte
isolation plus cross-core `SIGTERM` mid-fork cancellation). Measured on
2026-12-30 (Ryzen 5 1600, KVM): `./build.sh build` OK; `./build.sh test` +
`win32-harness-test` 116 passed + 5 Win32 fixture tests skipped out of 121;
4-core KVM `smoke` (`smptest: 4 MiB unlocked fork ok in 2 ms`,
`mid-fork cross-core kill ok`, `SAVANXP_SYS_FORK` absent from `top held`
with `space-lock contended=0%`), `pthread-test`, `linux-hello`, and
`linux-restart` pass; full `tools/kvm_suite.sh`: 24 of 24 passed (12
scenarios × 2 and 4 cores, zero NO BOOTs). `vfork` still lends the space
without copying where the child only calls `execve`
([USER_ADDRESS_SPACE.md](../../kernel/USER_ADDRESS_SPACE.md#lending-the-space-vfork),
2026-12-16).

**Size.** 5.1 is days per item. 5.2's first cut is on the order of phase 3;
the full version is on the order of phase 2. 5.3 to 5.7 are each a phase 2 or
more, months together, and none of them should start on a guess.

## Verification

The existing smoke suite runs on one core and will therefore keep passing while
being blind to every race introduced. Phases 0-3 need `--smp` variants:

- `build.sh` gains an `--smp <n>` switch that reaches the QEMU argument list.
  **Done in phase 0**; it feeds both the interactive and the smoke
  invocations. It defaulted to 1 until the switch to two cores below.
- At least `smoke`, `windowd-smoke` and `sxfs-smoke` get an `--smp 4` run. The
  filesystem and compositor smokes are the ones that actually exercise shared
  state from several processes at once. **Done in phase 2**, with the caveat
  about host CPUs above; `smoke` also carries `smptest`, which fails when the
  cores reported as scheduling do not actually run processes at the same time.
- The automated smokes honour `--accel`, so the same suite runs under TCG or
  KVM. **Done in phase 2.**
- TCG stays the accelerator for the smokes, for determinism — but note that TCG
  serializes far more than real hardware does, so a clean TCG run is weak
  evidence. A KVM run (`--accel kvm`) is where memory-ordering bugs surface.
- **The KVM run is routine since 2026-12-12:** `tools/kvm_suite.sh` runs CI's
  four scenarios, `taskbar-smoke`, `sxfs-smoke`, `sxfs3-smoke`, `panic-smoke`,
  `panic-lock-order`, `smp-tlb-wait`, `pthread-test` and `smp-stress` under KVM
  on two and on four cores, one line each (`PASS`, `FAIL`, or `NO BOOT`, tried
  once more). Every slice of the split runs it before it lands, and its result
  goes into the slice's entry here. It is a local script, not a CI job: CI's
  job runs in a container that is not given `/dev/kvm`. First run, on aa80e344
  (the rank check), the Ryzen 5 1600 host lightly loaded: 18 of 18 passed, and
  every boot reached the kernel. On 2026-12-26 (slice 5.4b + first unlocked
  syscalls), 24 of 24 passed, plus the multi-threaded host TSan test
  `spinlock-concurrency-test` in `./build.sh test`. On 2026-12-27 (slice 5.5),
  24 of 24 passed (12 scenarios × 2 and 4 cores, zero NO BOOTs).
- `panic-smoke` panics the kernel with every core running and fails unless the
  others acknowledge the stop. **Added in phase 4.**

## Two cores by default

The default went from one core to two once every smoke had passed on two.
Measured under TCG on the development host (an i5-2400, 4 logical CPUs):

- **All 51 QEMU smokes pass with `--smp 2`** (`pointer-smoke` with the
  `--virtio` it requires), and the timing-sensitive ones (`smoke`,
  `windowd-smoke`, `session-smoke`, `elevation-smoke`, `native-hw-smoke`,
  `kbd-smoke`, `pthread-test`, `taskmgr-smoke`) passed two more times each.
  The slowest two, `sxgui-smoke` and `taskbar-smoke`, take the same ~170 s on
  one core: their waits are fixed.
- **The display path got faster, not slower.** The
  [`spin` scenario](../../desktop/GRAPHICS_PERF.md#which-workload-measures-what)
  composed about 1 240 fps on one core and 2 200 to 2 600 on two, read from
  `compositord-stats`: `windowd` and `compositord` now overlap instead of
  taking turns. The same-core handoff of a synchronous RPC is unchanged.

Two and not more: `--smp 4` on a 4-CPU host still fails `windowd-smoke` (the
lock held across disk I/O, [above](#phase-2--the-big-kernel-lock-and-the-multi-core-scheduler--done)),
and half the host's CPUs leaves the thread that emulates the disk room to run.
VirtualBox is unaffected: its core count is the VM's setting.

Phase 4 revisited both reasons on a Ryzen 5 1600 (12 logical CPUs), with AHCI
as the default disk: `windowd-smoke --smp 4` passes, and so does `smoke
--smp 4` under TCG and KVM — under TCG only since the lock stopped spinning
with `pause` there ([phase 4](#phase-4--the-debt-around-the-bkl-and-a-way-to-measure-it--done)).
Two stays the default: it is what the whole suite is verified on.

## Known traps

- **VirtualBox.** The APIC there has already cost one round of debugging (the
  I/O APIC masking LINT0, which required xAPIC-over-MMIO support and a restored
  virtual wire). AP bring-up under VirtualBox should be treated as its own
  investigation, not as a footnote to the QEMU work.
- **`pause` under TCG.** QEMU's TCG emulates `pause` by leaving translated code
  through its global lock, so a spin loop with `pause` on several vCPUs
  serializes them inside QEMU, lock holder included. The kernel lock detects
  TCG and spins without it ([phase 4](#phase-4--the-debt-around-the-bkl-and-a-way-to-measure-it--done)).
  A new lock that spins should use `arch::lock_spin_hint()`, not `cpu_relax()`.
- **The RAM budget.** A kernel stack, a GDT and a TSS per CPU are small, but an
  idle process per core costs a real process slot each. The machine runs in
  512 MiB, and the boot log puts the usable figure at 368 MiB with another
  46 MiB reclaimable.
- **Two worktrees of one commit are not one machine.** The binaries carry
  their absolute build path (debug info, `__FILE__`), so worktrees at paths of
  different lengths build images whose files differ in size and layout. With
  identical code, `/mnt/proyectos/sxbase` failed `audio-preferences` 5 of 5
  times in the batch where `/mnt/proyectos/sxnew` passed 5 of 5. Compare
  worktrees whose paths have the same length, interleaved run by run, and
  check the host is idle: TCG turns host load into guest time.
- **`kMaxProcesses` and the fd budget** are unchanged by SMP, but a scheduler
  that actually runs four processes at once makes the existing ceilings easier
  to hit.
- **Phase 2's first cut for the reschedule IPI undoes a measured fix.** Every
  synchronous RPC on the desktop — `windowd` writing a request to
  `compositord` and blocking on the reply — relies on `resched_pending`
  handing the CPU to the woken reader on the same core. Before pipe completions
  requested it, that round trip was 99% of the cost of a frame: 205 ms against
  127 µs of GPU work on a 672-pixel frame. After, present got ~470x faster
  and Doom went to 35 FPS in VirtualBox
  ([numbers](../../desktop/GRAPHICS_PERF.md#what-that-bought)). If `windowd` and
  `compositord` land on different cores and the wakeup waits for the next tick,
  that regression comes back. Implement the IPI in the same phase, or keep the
  two on one core until it exists, and rerun
  [the `spin` scenario](../../desktop/GRAPHICS_PERF.md#which-workload-measures-what) to check.
  Phase 1 kept the one-core half intact: `resched_pending` lives in
  `smp::Cpu`, the waker marks its own core, and that core still reschedules
  on the syscall return. What phase 2 adds is the cross-core half.

  **What phase 2 measured.** The first cut sent a woken process to an idle core
  by IPI instead of handing over the waker's core. With `smptest`'s pipe
  ping-pong (2000 round trips, the shape of a synchronous RPC) under TCG, that
  took 1791 ms on 4 cores against 544 ms on one: the waker blocks on the reply
  right away, so the handoff was the shorter path all along. Keeping the
  handoff brought TCG to ~1100 ms, and neither an IPI for the displaced waker
  nor a cache-hot migration delay improved on it. The rest is TCG itself: under
  hardware acceleration the same test is much faster, so wakeups keep the
  one-core behaviour and nothing else; if a real workload ever shows the
  displaced waker waiting for a tick, that is the measurement to start from.

## Is it worth it?

Honestly: not yet, and the reason is worth writing down.

**There were no threads** when this was written. A process was one context,
so SMP parallelized *distinct processes* and nothing else; native threads
([THREADS_ROADMAP.md](../done/THREADS_ROADMAP.md)) now run in parallel too, and POSIX
gets them with pthreads. The heaviest consumers in the system are games, Doom
and Xash3D. Doom is single-threaded. Xash3D's client has a second thread, but
only to send its sound: the engine, its software renderer and its mixer stay on
the main one ([port notes](../../../ports/xash3d/README.md#graphical-client)).
Neither renders faster on four cores. What would genuinely improve is latency across the desktop: the compositor painting
on one core while an application computes on another, instead of taking turns
through a single round-robin queue.

That makes phases 0-3 worth doing on their own terms — roughly **3-5 weeks** of
focused work for a correct multi-core kernel with a big lock — while splitting
the lock should wait for either threads or a measurement proving that a specific
subsystem is the bottleneck. Splitting locks before there is contention to split
is how a kernel acquires races it cannot reproduce.

Threads have landed, and phase 4 built the measurement. Its first reading
named program loading and the GPU path as where the lock is held longest, but
under a smoke that launches a dozen programs back to back
([numbers](#what-the-counters-showed)). The reading on a desktop in use is
[phase 5's](#the-measurement-that-was-owed): the lock is not what limits it,
storage's device waits are what freeze it, and the split by subsystem waits
for a measurement that asks for it. Slices 5.3–5.8 all went ahead by maintainer
decision and are now done (2026-12-30).
