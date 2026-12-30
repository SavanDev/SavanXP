# Big Kernel Lock audit

**Snapshot** — 2026-12-29, commit `1129e2c2` on local `master`, working tree
clean at the start of the audit. This change contains only documentation and
comment updates: no kernel behavior was changed. A read-only
[second pass](#second-pass-read-only-2026-12-29) traced the hot callers,
diagnosed the `native-test` failure and re-ran the KVM scenarios on disposable
copies.

**Scope** — Every place that takes or releases the big kernel lock (BKL,
`g_kernel_lock`), every system call that bypasses it, the fine-grained locks
and wait paths around it, the `smp-stats:` instrumentation, the checks that
were run, and the BKL claims in the active documentation and previous audits.
The living roadmap is [SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md).

> [!NOTE]
> **Follow-up resolution (2026-12-30):** This document is preserved verbatim as
> the historical 2026-12-29 snapshot at commit `1129e2c2`. Every BKL slice and
> correctness priority listed in [Remaining work](#remaining-work) and
> [Priorities from the second pass](#priorities-from-the-second-pass-maximum-4)
> has since been resolved on `master` (all verified with 116/116 non-skipped
> host tests and 24/24 PASS on `tools/kvm_suite.sh`):
> - Priority 1 (`rtc::valid_time()` UTC year validation, `native-test` failure): fixed in `90f00ec7`.
> - Priority 2 (section/view BKL holds + files/VFS/SxFS/FAT): slices 5.5b (`0f0fe8ef`), 5.6a (`99b05967`, also unlocking `SYSTEM_TIME*` under `Rank::rtc`) and 5.6b (`586d195d`, `fs::VolumeGate`, `FF_FS_REENTRANT = 1`, VFS per-node pinning).
> - Priority 3 (GPU/display, audio, input, network/NIC, fast/unlocked `poll`, and BKL-free GPU/PS/2/NIC IRQs): slices 5.7a (`f8694f88`), 5.7b (`e078f7f5`) and 5.7c (`67ee5815`).
> - Slice 5.8 (interruptible BKL-free `fork` address-space/section copy): landed in `e72f17af`.
> - Only non-BKL follow-ups remain open in their own tracks: SxFS commits per operation (`SXFS_ROADMAP.md`), real-hardware tick & 5.2 polish items (`POLISH_ROADMAP.md`, K-2..K-9), and per-disk DMA bounce buffers in `ahci.cpp`/`nvme.cpp`. See [SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md) for current numbers and details.

## Verdict

**The BKL is not gone; it remains the default lock for kernel state and most
kernel paths, but phase 5 of the SMP roadmap has partially dismantled it.**

- Phase 5 is in progress: 5.0–5.5 are done except 5.1's open items; 5.6
  (files), 5.7 (drivers) and 5.8 (`fork`'s copy) are pending.
- Only 11 SUN/native system calls, 10 POSIX system calls and no Linux system
  calls are dispatched by the unlocked fast path. Several of those only avoid
  the BKL when the handle is a pipe or a waitable object; otherwise they fall
  back to it.
- The timer, device IRQ, ring-3 exception, reschedule IPI and all Linux
  system calls still take the BKL at the door. VFS, SxFS, FAT, drivers,
  `fork`'s address-space copy and most system calls still run under it.
- The measurements taken under KVM show low BKL contention in normal smokes
  (`contended=1%`, `wait=1–5%`, `held=14–30%`). TCG shows more contention
  (`contended=18%`, `wait=15%`, `held=43%` in one `native-test` window),
  consistent with the roadmap's warning that TCG overstates it.
- The slice entries in the main roadmap and `CHANGELOG.md` describe 5.2–5.5
  accurately. Several authoritative documents and comments still stated
  pre-5.4/5.5 behavior; they were corrected in this audit and are listed under
  "Documentation corrected".

## Implementation in the code

### Entry points and the BKL

- `arch/x86_64/smp.cpp`: `smp::lock_kernel()` and `smp::unlock_kernel()`
  operate on `g_kernel_lock`, a ticket `sync::SpinLock` of
  `lock_rank::Rank::kernel` (`include/kernel/spinlock.hpp`,
  `include/kernel/lock_rank.hpp`).
- `arch/x86_64/context.S`: `SYSCALL_ENTRY` only calls
  `savanxp_syscall_enter()` → `smp::enter_kernel()`. `CONTEXT_ENTRY` is still
  used by the timer (door 1), reschedule IPI (door 2) and ring-3 `#UD` (door
  4), and those paths call `smp::lock_kernel()` before their handlers.
- `kernel/process.cpp`, `handle_syscall()`: tries `try_unlocked_syscall()`
  first; if it returns false, takes `smp::lock_kernel(smp::Door::syscall)`.
  Calls that took the lock release it in `savanxp_kernel_leave()` after the
  stack switch.
- `arch/x86_64/cpu_init.cpp`: ring-3 exceptions take `Door::exception`
  (`handle_exception`); device interrupt vectors below `kIpiPingVector` (64)
  take `Door::device_irq` (`dispatch_external_vector`). The ping IPI (vector
  64) takes no lock.
- `kernel/process.cpp`, `start_init()`: boot runs without the BKL until
  `start_init()` takes it; after that every core schedules.
- Linux system calls enter through the ring-3 invalid-opcode stub
  (`CONTEXT_ENTRY`, `Door::exception`), are reclassified to `Door::syscall`,
  and keep the BKL for the whole call.
- `smp::run_without_kernel_lock()` and `smp::wait_for_interrupt()` release the
  BKL inside an entry while a core waits for a device or sleeps, then reacquire
  it as `Door::wake`.

### System calls on the unlocked fast path

`kernel/process.cpp`, `try_unlocked_syscall()`:

| SUN call | Number | When the BKL is skipped |
| --- | ---: | --- |
| `SXN_SYS_CLOCK` | `0x1016` | Always |
| `SXN_SYS_THREAD_ID` | `0x105B` | Always |
| `SXN_SYS_SET_THREAD_BASE` | `0x1026` | Always |
| `SXN_SYS_WAKE_ADDRESS` | `0x1028` | Always |
| `SXN_SYS_WAIT_ADDRESS` | `0x1027` | Always |
| `SXN_SYS_EVENT_SET` | `0x1006` | Always; returns an error without the BKL on a bad handle |
| `SXN_SYS_EVENT_RESET` | `0x1007` | Always |
| `SXN_SYS_WAIT_ONE` | `0x1008` | Waitable objects and pipes; other IO falls back to the BKL |
| `SXN_SYS_WAIT_MANY` | `0x101D` | Waitable objects and pipes; other IO falls back to the BKL |
| `SXN_SYS_READ` | `0x100E` | Only when the handle is a pipe; otherwise falls back |
| `SXN_SYS_WRITE` | `0x100F` | Only when the handle is a pipe; otherwise falls back |

`subsystems/posix/kernel/posix_dispatch.cpp`, `posix_dispatch_unlocked()`:

| POSIX call | Number | When the BKL is skipped |
| --- | ---: | --- |
| `SAVANXP_SYS_GETPID` | 30 | Always |
| `SAVANXP_SYS_UPTIME_MS` | 9 | Always |
| `SAVANXP_SYS_MONOTONIC_NS` | 55 | Always |
| `SAVANXP_SYS_EVENT_SET` | 43 | Always |
| `SAVANXP_SYS_EVENT_RESET` | 44 | Always |
| `SAVANXP_SYS_SEMAPHORE_RELEASE` | 54 | Always |
| `SAVANXP_SYS_WAIT_ONE` | 45 | Waitable objects and pipes; other IO falls back to the BKL |
| `SAVANXP_SYS_WAIT_MANY` | 46 | Waitable objects and pipes; other IO falls back to the BKL |
| `SAVANXP_SYS_READ` | 0 | Only when the handle is a pipe; otherwise falls back |
| `SAVANXP_SYS_WRITE` | 1 | Only when the handle is a pipe; otherwise falls back |

The headers define 117 `SXN_SYS_*` constants and 91 named
`SAVANXP_SYS_*` constants. There is no unlocked dispatcher for the Linux
subsystem. POSIX `SAVANXP_SYS_POLL` stays under the BKL by design because it
runs `device::service_background()`, `input::poll()` and `net::poll()`.

The `unlocked=` counter (`smp::note_unlocked_syscall()`,
`arch/x86_64/smp.cpp`) is incremented immediately after `try_unlocked_syscall()`
returns true, in `handle_syscall()` before the possible BKL fallback for a
stopping caller or a next thread that needs it, and inside some unlocked paths
that can re-enter the BKL for a subsystem recheck (`maybe_bkl_subsystem_recheck()`,
for example from `try_unlocked_event_set()` and `try_unlocked_semaphore_release()`).
It therefore counts calls dispatched through the unlocked fast path, not calls
that never acquired the BKL in any form. This is now stated in the code comments
and in `SMP_ROADMAP.md`.

### Fine-grained locks

The lock order is defined in `include/kernel/lock_rank.hpp`:

```text
kernel -> handle_table -> object -> scheduler -> address_space -> acpi
-> console -> klog -> heap -> physical_memory -> timer
```

The rank check runs on every acquisition in every build (`kernel/lock_rank.cpp`);
violations panic with `lock order: X taken while holding Y` before spinning.

- `sched-lock`: `g_scheduler_lock` (`kernel/process.cpp`).
- `handle-lock`: per-process handle-table locks (`kernel/process.cpp`).
- `pipe-lock`: per-pipe locks (`kernel/process.cpp`).
- `obj-pool-lock`: event, timer, section, semaphore, port and thread-object
  table locks, plus per-port locks (`kernel/object.cpp`).
- `space-lock`: per-address-space page-table locks (`kernel/vmm.cpp`).
- `physical_memory`, `heap`, `console`, `klog`: leaf locks introduced in 5.3.
- `timer`: the PM-timer lock in `kernel/uacpi_glue.cpp`.

Still outside the ranked `sync::SpinLock` scheme: SxFS's per-volume mutation
guard (`kernel/sxfs.cpp`), `virtio_gpu`'s `AtomicSectionGuard`
(`kernel/virtio_gpu.cpp`), and uACPI's internal mutexes. They are named in
`include/kernel/lock_rank.hpp`.

### Waits outside the BKL

The slice 5.2 paths remain as documented in
[BLOCK_WRITEBACK.md](../kernel/BLOCK_WRITEBACK.md):

- `wait_for_disk_unlocked()` in `kernel/process.cpp` releases the BKL around a
  disk read through `smp::run_system_call_without_kernel_lock()`.
- `idle_writeback_step()` in `subsystems/posix/kernel/posix_dispatch.cpp`
  runs one writeback command on an AP idle with the BKL released.
- `console::send_serial_batch_unlocked()` in `kernel/console.cpp` uses
  `smp::run_quietly_without_kernel_lock()` for up to 8 serial bytes.
- Writeback queue writes in general, FAT writes, USB stick writes and flushes,
  VFS/SxFS operations and nearly all drivers still wait under the BKL.

## Measurements run on 2026-12-29

### Commands and exact outcomes

```text
SAVANXP_QUIET=1 ./build.sh test
==> ctest: OK, 100% tests passed out of 120, 199s (log: build/build-logs/ctest.log)
    (5 Win32 fixture tests skipped; lock-rank-test, spinlock-concurrency-test
     and block-writeback-test passed)

SAVANXP_QUIET=1 ./build.sh smoke smp-stress --accel kvm --smp 4
smoke: smp-stress: success token 'SMP STRESS PASS' observed
    (guest: SMP STRESS PASS (634 ms, 4 cores); phase 7: 3000 round trips in
     132 ms, 89 noise wakes)

SAVANXP_QUIET=1 ./build.sh smoke smoke --accel kvm --smp 4
smoke: smoke: success token 'SMOKE PASS' observed

SAVANXP_QUIET=1 ./build.sh smoke smp-tlb-wait --accel kvm --smp 4
smoke: smp-tlb-wait: success token 'smp: TLB wait ok' observed

SAVANXP_QUIET=1 ./build.sh smoke native-test --accel kvm --smp 4
NATIVE TEST FAIL status=1
    (twice, both times: nativetest: check failed at line 346 and line 241)

SAVANXP_QUIET=1 ./build.sh smoke native-test --smp 4   (TCG)
NATIVE TEST FAIL status=1
    (same two checks, lines 346 and 241)
```

After applying the documentation and comment corrections in this audit:

```text
SAVANXP_QUIET=1 ./build.sh build
==> configure (Debug): OK, 0 warnings, 1s
==> build savanxp: OK, 83 steps, 15 warnings, 15s
check_shared_libs: OK
    (the 15 warnings are unused-symbol warnings in cpu_init.cpp, uacpi_glue.cpp,
     net.cpp and posix_translation.cpp, plus vendored uACPI header warnings;
     none comes from this comment/documentation change)

SAVANXP_QUIET=1 ./build.sh test
==> ctest: OK, 100% tests passed out of 120, 195s
    (same 5 Win32 fixture skips)

SAVANXP_QUIET=1 ./build.sh smoke smoke --accel kvm --smp 4
smoke: smoke: success token 'SMOKE PASS' observed
```

The `native-test` failures are date/time assertions in
`sdk/nativetest/main.c`: line 346 checks that
`sxn_set_system_time(4102444800ull)` returns `-SAVANXP_EINVAL`, and line 241
checks that the first reading is between 2024-01-01 and 2100-01-01
(`first < 4102444800`); the ordering assertion
`second >= first && second - first < 5u` is line 242. Neither of those calls
is in the unlocked dispatcher. This is a real failing check in the current tree
and persistent image; it is not evidence of a BKL regression, but it means the
documented "24 of 24" KVM-suite result is a historical record and was not
reproduced in this session. The second pass below finds the kernel cause. The
full `tools/kvm_suite.sh` matrix was not run.

### Observed `smp-stats:` lines

From the KVM `smoke` run (4 cores, `window=2169 ms`):

```text
smp-stats: window=2169 ms acq=806327 contended=1% wait=5% of 4 cores (max 10092 us) held=30% (max 10249 us, syscall #50 posix)
smp-stats: doors acq/wait ms/held ms: syscall=790971/154/543 timer=8023/203/105 resched=12/0/0 irq=0/0/0 fault=0/0/0 wake=7321/112/21 other=0/0/0
smp-stats: top held ms/max us/calls: native#4198=198/108/776453 posix#52=77/6273/324 posix#50=66/10249/418 posix#51=34/2443/323 report=0 us unlocked=194185
smp-stats: sched-lock acq=113053 contended=0% wait=0% (max 4 us) held=1% (max 21 us)
smp-stats: handle-lock acq=4953 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
smp-stats: pipe-lock acq=1347 contended=0% wait=0% (max 0 us) held=0% (max 8 us)
smp-stats: obj-pool-lock acq=3457 contended=0% wait=0% (max 0 us) held=0% (max 7 us)
smp-stats: space-lock acq=26444 contended=0% wait=0% (max 0 us) held=4% (max 3606 us)
```

From the KVM `native-test` run (4 cores, `window=2021 ms`):

```text
smp-stats: window=2021 ms acq=814080 contended=1% wait=1% of 4 cores (max 1425 us) held=14% (max 1421 us, syscall #4099 native)
smp-stats: doors acq/wait ms/held ms: syscall=802333/48/226 timer=8099/17/59 resched=304/0/1 irq=0/0/0 fault=13/8/0 wake=3331/7/6 other=0/0/0
smp-stats: top held ms/max us/calls: native#4198=127/24/531728 native#4163=60/9/265865 native#4099=20/1421/144 posix#8=7/12/4077 report=0 us unlocked=852413
smp-stats: sched-lock acq=100138 contended=32% wait=0% (max 11 us) held=1% (max 10 us)
smp-stats: handle-lock acq=1148 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: pipe-lock acq=165 contended=0% wait=0% (max 0 us) held=0% (max 4 us)
smp-stats: obj-pool-lock acq=2186 contended=0% wait=0% (max 0 us) held=0% (max 4 us)
smp-stats: space-lock acq=44661 contended=0% wait=0% (max 0 us) held=0% (max 227 us)
```

`native#4198` is `SXN_SYS_SYSTEM_TIME_NS`, `native#4163` is
`SXN_SYS_SYSTEM_TIME`, and `native#4099` is `SXN_SYS_SPAWN`; none is converted.
`posix#50`, `#51` and `#52` are `SECTION_CREATE`, `MAP_VIEW` and `UNMAP_VIEW`,
also still under the BKL. The highest BKL contention in these KVM runs is
therefore in unconverted calls, not in the fine-grained locks.

The TCG `native-test` run showed the expected TCG overstatement:
`acq=80803 contended=18% wait=15% of 4 cores held=43%` in its first window.
That is consistent with `SMP_ROADMAP.md`'s instruction to read TCG `wait` as an
upper bound.

### Documented desktop measurements not re-run

`SMP_ROADMAP.md` records the KVM desktop measurements made on 2026-11-20:
idle desktop `held=7–11%`, `wait=0–1%`; desktop scenarios `held=5–19%`,
`wait=0–5%`; Gfx Demo `spin` up to `held=68%` on two cores and `66%` on four.
The 4 MB copy that used to hold the lock 97–99% of the time, with a 2.3 s
maximum, had no hold reaching 2 ms after slice 5.2. These figures were not
re-measured in this audit.

## Documentation corrected

These statements were no longer true of the code at `1129e2c2` and were fixed
in this audit:

| Location | Old claim | Current fact |
| --- | --- | --- |
| `docs/kernel/KERNEL_SECURITY.md`, "Existing structural defenses" | "a kernel lock serializes system calls, interrupts, scheduling and process teardown" | Unconverted system calls still hold it; converted calls use the fine-grained locks of phase 5. |
| `docs/kernel/KERNEL_SECURITY.md`, "User-access windows (SMAP)" | "every access is validated against the page tables first, under the kernel lock" | Validation and copies use `VmSpace::lock` in converted calls (`sx::read_user_memory`/`write_user_memory`, `wait_on_address`). |
| `docs/kernel/KERNEL_SECURITY.md`, "Verified" | "Every system call holds the kernel lock from entry to return (`CONTEXT_ENTRY` in `context.S`)" | `SYSCALL_ENTRY` only enters the kernel; `handle_syscall()` takes the BKL only for unconverted calls. Converted calls use fine-grained locks. |
| `docs/kernel/KERNEL_SECURITY.md`, "Verified" | `WAIT_ADDRESS` reads the word "under the lock" | It reads under `g_scheduler_lock` and `VmSpace::lock`. |
| `docs/roadmaps/open/SMP_ROADMAP.md`, "The rules every slice keeps" | "The doors keep taking it" and "the lock moves from the door to the dispatch" | The syscall door no longer takes it; `handle_syscall()` takes it only for unconverted calls. Timer, device IRQ, ring-3 exception and reschedule entries still take it at the door. |
| `docs/roadmaps/open/SMP_ROADMAP.md`, same section | "a debug build checks on each acquisition" | Every build checks (`kernel/lock_rank.cpp`), as the same bullet later says. |
| `docs/roadmaps/open/SMP_ROADMAP.md`, same section | "Ranked today: the kernel lock and uACPI's spinlocks" | 11 ranks exist: `kernel`, `handle_table`, `object`, `scheduler`, `address_space`, `acpi`, `console`, `klog`, `heap`, `physical_memory`, `timer`. |
| `docs/roadmaps/open/SMP_ROADMAP.md`, "What the lock carries" | "Each of these is true today only because one lock is taken at every door" / "none of which has an owner lock" | Converted calls now use their own locks; the table describes guarantees each conversion must preserve. |
| `docs/roadmaps/open/SMP_ROADMAP.md`, "Reading `smp-stats`" | `unlocked=` counts calls that "finished without taking the big kernel lock" | It counts calls dispatched through the unlocked fast path; some still take the BKL briefly for a subsystem recheck or to finish a stopping/user-resume path. |
| `docs/roadmaps/open/SMP_ROADMAP.md`, "Reading `smp-stats`" | `report=` "is kept out of the window it opens"; counters cost two `rdtsc` per acquisition | The hold time is kept out of the next window's hold totals, but the elapsed printing time stays in its `window` denominator because `g_stats_window_start` is set at report entry. The lock path takes three `rdtsc` reads (before/after acquire and at release). |
| `docs/roadmaps/open/SMP_ROADMAP.md`, slice 5.8 | "nothing may change the parent's page tables ... which today only the kernel lock guarantees, so either a lock per address space or ... one thread" | `VmSpace::lock` exists since 5.5 and `vm::clone_address_space()` holds it around the snapshot (`kernel/vmm.cpp`). The remaining need is running the long copy without the lock and with interrupts on. |
| `docs/roadmaps/open/POLISH_ROADMAP.md`, section 2 | "Splitting the lock (5.3–5.7) stays behind the roadmap's measured triggers" | 5.3–5.5 were done by maintainer decision although the triggers were not met; 5.6–5.8 remain. |
| `docs/README.md`, SMP roadmap summary | phase 5 "planned with the measurement that says when" | Phase 5 is in progress: 5.0–5.5 done (5.1 with open items), 5.6–5.8 pending. |
| `docs/net/NETWORKING.md` | "Syscalls, the timer and external IRQs already hold the big kernel lock" | Network system calls still do; some non-network system calls no longer do. |
| `include/kernel/smp.hpp` | BKL "taken on every entry and released on every exit"; enum/comments still described the pre-5.4 model | Updated to the conditional syscall entry, the default BKL, wait releases, and the new `smp-stats` names. |
| `include/kernel/subsystem.hpp`, `include/kernel/process_detail.hpp` | "handled/completed without the big kernel lock" without qualification | Clarified that the unlocked dispatcher handled the call and that a subsystem recheck or stopping/user-resume path may briefly take the BKL. |
| `arch/x86_64/smp.cpp`, `kernel/process.cpp`, `kernel/uacpi_glue.cpp`, `arch/x86_64/context.S`, `kernel/net.cpp`, `kernel/physical_memory.cpp` | Comments claiming every kernel entry or uACPI call holds the BKL, that the stats window excludes the whole report, that all tag/attribution survives waits, or that `physical_memory` is only taken under the BKL | Comments aligned with the current paths and the actual lock/stat behavior. |

The chronological entries in `SMP_ROADMAP.md` for earlier slices (for example
"nothing runs without the kernel lock yet" in the 5.3 and 5.4a records) were
left as history rather than rewritten. `docs/hardware/RYZEN5_1600_VEGA56.md`'s
2026-12-16 entry about USB reads waiting under the lock is likewise a record of
the Build 1228 run; current `umass` requests unlocked reads.

## Remaining work

1. **5.6 — files.** Convert the VFS, SxFS per volume and FatFs
   (`FF_FS_REENTRANT` is still 0), including ranking SxFS's mutation guard.
2. **5.7 — drivers.** Add per-device-instance locks and convert interrupt
   handlers, starting with the GPU; `virtio_gpu`'s `AtomicSectionGuard` is still
   outside the ranked lock scheme, and POSIX `poll` remains on the BKL until
   device background service is safe without it.
3. **5.8 — `fork`'s copy.** `vm::clone_address_space()` still runs inside the
   system call under the BKL (now with `VmSpace::lock` around the snapshot).
   A long-work path with interrupts on and kill synchronization is still
   missing.
4. **5.1 leftovers.** SxFS commits per operation, the `poll` cost, and the tick
   measurement on real hardware.
5. **5.2 leftovers (K-2 to K-9 in `POLISH_ROADMAP.md`).** Fair turn for parked
   calls, tick device polling, unexplained `SXN_SYS_WRITE` holds, the tick on
   hardware, FAT writes draining the writeback queue under the lock, lost ticks
   beside paced readers, intermittent KVM boot failures, and USB writes/flushes
   still waiting under the lock.
6. **System calls with no dedicated slice named in the roadmap.** In the runs
   above the top BKL holders were `SXN_SYS_SYSTEM_TIME_NS`,
   `SXN_SYS_SYSTEM_TIME`, `SXN_SYS_SPAWN`, `SECTION_CREATE`, `MAP_VIEW`,
   `UNMAP_VIEW` and `SAVANXP_SYS_YIELD`. The roadmap should either name a
   slice for each or record why it stays under the BKL.
7. **Tests.** `native-test` currently fails its two date/time checks in this
   environment; the full 24-run KVM suite and the hardware checks were not
   re-run in this audit.

*(Historical list as of 2026-12-29; items 1–3, 4's `poll` cost, 6 and 7 were
resolved on 2026-12-30 — see the follow-up note at the top of this document and
[SMP_ROADMAP.md](../roadmaps/open/SMP_ROADMAP.md#the-slices).)*

## Second pass (read-only, 2026-12-29)

**Scope** — same commit `1129e2c2`, no repository file modified during this
pass. It traced the hot BKL callers from the measurements above, diagnosed the
`native-test` failure, and repeated the QEMU/KVM scenarios on disposable copies
in `/tmp/opencode/bkl2` so `build/disk.img`, `build/image` and `build/rootfs`
were not modified. Host: AMD Ryzen 5 1600, 12 logical CPUs; QEMU 11.2.0 with
KVM.

`tools/kvm_suite.sh` was not invoked literally because it calls `build.sh
smoke`, which writes `build/disk.img`, `build/rootfs` and `build/image`
(`build.sh:651-656`). The same 11 QEMU scenarios from its list
(`tools/kvm_suite.sh:41-43`) were run with `tools/run_smoke.py` on disposable
copies, plus `desktop` and `spin` through `tools/shoot.sh`. `sxfs-smoke` is a
host test (`tools/smoke_catalog.py:2158`, `sxfs-volume-test`), not a QEMU run.

### Consolidated KVM results

`held` is the share of one core's time the BKL was held; `wait` is against
all cores. `windows` is the number of `smp-stats: window=...` lines emitted.
`worst fine` is the largest individual hold among `sched-lock`, `handle-lock`,
`pipe-lock`, `obj-pool-lock` and `space-lock`.

| Scenario | SMP | Status | wall | windows | held % | contended max | wait max | max hold us (door) | max wait us | unlocked | worst fine lock |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| `smoke` | 2 | PASS | 19.1 s | 2 | 10–30% | 0% | 3% | 9163 (`syscall #50 posix`) | 8633 | 76282–432287 | `space-lock` 3573 us |
| `native-test` | 2 | FAIL | 15.7 s | 0 | — | — | — | — | — | — | — |
| `windowd-smoke` | 2 | PASS | 20.9 s | 2 | 9–13% | 18% | 2% | 17126 (`syscall #4098 native`) | 17127 | 1576–7493 | `space-lock` 918 us |
| `sxgui-smoke` | 2 | PASS | 162.2 s | 73 | 4–13% | 13% | 1% | 12262 (`syscall #4154 native`) | 12261 | 3090–3894 | `space-lock` 358 us |
| `taskbar-smoke` | 2 | PASS | 199.9 s | 92 | 6–16% | 18% | 2% | 11955 (`syscall #4154 native`) | 11956 | 3094–4637 | `space-lock` 550 us |
| `sxfs3-smoke` | 2 | PASS | 60.6 s | 9 | 32–50% | 16% | 22% | 9832 (`syscall #4148 native`) | 9833 | 0 | `space-lock` 220 us |
| `panic-smoke` | 2 | PASS | 13.3 s | 0 | — | — | — | — | — | — | — |
| `panic-lock-order` | 2 | PASS | 15.3 s | 0 | — | — | — | — | — | — | — |
| `smp-tlb-wait` | 2 | PASS | 12.9 s | 0 | — | — | — | — | — | — | — |
| `pthread-test` | 2 | PASS | 13.8 s | 0 | — | — | — | — | — | — | — |
| `smp-stress` | 2 | PASS | 20.7 s | 2 | 6–9% | 11% | 0% | 139 (`timer`) | 207 | 0–55563 | `space-lock` 66 us |
| `smoke` | 4 | PASS | 20.4 s | 2 | 17–33% | 2% | 5% | 11122 (`syscall #50 posix`) | 10698 | 103923–372506 | `space-lock` 3569 us |
| `native-test` | 4 | FAIL | 16.9 s | 0 | — | — | — | — | — | — | — |
| `windowd-smoke` | 4 | PASS | 19.9 s | 2 | 13–19% | 36% | 3% | 19858 (`syscall #4098 native`) | 19864 | 921–7196 | `space-lock` 1217 us |
| `sxgui-smoke` | 4 | PASS | 161.6 s | 73 | 9–17% | 84% | 6% | 12396 (`timer`) | 12353 | 3142–3928 | `space-lock` 362 us |
| `taskbar-smoke` | 4 | PASS | 200.0 s | 92 | 8–18% | 34% | 3% | 12700 (`syscall #39 posix`) | 12690 | 3116–4896 | `space-lock` 758 us |
| `sxfs3-smoke` | 4 | PASS | 60.7 s | 10 | 18–48% | 23% | 27% | 8111 (`syscall #4148 native`) | 8112 | 0 | `space-lock` 138 us |
| `panic-smoke` | 4 | PASS | 13.2 s | 0 | — | — | — | — | — | — | — |
| `panic-lock-order` | 4 | PASS | 14.3 s | 0 | — | — | — | — | — | — | — |
| `smp-tlb-wait` | 4 | PASS | 12.9 s | 0 | — | — | — | — | — | — | — |
| `pthread-test` | 4 | PASS | 13.8 s | 0 | — | — | — | — | — | — | — |
| `smp-stress` | 4 | PASS | 19.6 s | 2 | 9–12% | 15% | 0% | 418 (`timer`) | 130 | 0–57480 | `space-lock` 86 us |
| `desktop` (`shoot.sh`) | 2 | PASS | ~55 s | 21 | 8–10% | 7% | 0% | 682 (`syscall #4154 native`) | 640 | 3102–3241 | `space-lock` 74 us |
| `desktop` (`shoot.sh`) | 4 | PASS | ~54 s | 21 | 10–13% | 48% | 2% | 1364 (`syscall #4154 native`) | 1359 | 3131–3275 | `sched-lock` 61 us |
| `spin` (`shoot.sh`) | 2 | PASS | ~110 s | 49 | 6–63% | 23% | 7% | 8001 (`syscall #4154 native`) | 8001 | 3096–266376 | `space-lock` 700 us |
| `spin` (`shoot.sh`) | 4 | PASS | ~112 s | 49 | 10–62% | 36% | 7% | 5424 (`syscall #4154 native`) | 7985 | 3128–215759 | `sched-lock` 622 us |

`shoot.sh` does not print a duration; the `desktop`/`spin` wall values are from
the files' start and completion timestamps.

**Runs with no `smp-stats` lines:**
- `native-test` (both SMP counts) and `pthread-test` (both) reached exactly
  one 2000-tick `timer-stats` line. The first call to
  `smp::report_lock_stats()` only initializes the window and returns silently
  (`arch/x86_64/smp.cpp:914-934`); they ended before the second report. In
  `native-test` the first timer line appeared at 2055 ms (2 cores) and 2063 ms
  (4 cores).
- `panic-smoke`, `panic-lock-order` and `smp-tlb-wait` (both SMP counts) had
  no complete 2000-tick report (`timer-stats` absent).
- `sxfs-smoke` is host-only and does not boot QEMU.

**Top BKL holders by scenario:**
- `smoke`: `native#4198` (`SXN_SYS_SYSTEM_TIME_NS`) 387 ms/34 us max (2c) and
  375 ms/46 us (4c); then `posix#52`/`#50`/`#51` (`UNMAP_VIEW`,
  `SECTION_CREATE`, `MAP_VIEW`).
- `windowd-smoke`: `native#4098` (`SXN_SYS_EXIT`) reaches 17.126 ms (2c) and
  19.858 ms (4c) over 3 calls; also `native#4127` (`SPAWN_STDIO`) and
  `native#4117` (`DEVICE_CONTROL`).
- `sxgui-smoke`/`taskbar-smoke`: `native#4154` (`SOCKET_RECVFROM`),
  `posix#39` (`POLL`), `native#4111` (`WRITE`), `posix#8` (`YIELD`).
- `sxfs3-smoke`: `native#4148` (`WRITE_FILE`) and `native#4173`
  (`DELETE_PATH`), with `held` up to 50% and `wait` up to 27%.
- `spin`: `native#4117` (`DEVICE_CONTROL`) and `posix#39` (`POLL`), with
  `held` up to 63% (2c) and 62% (4c).
- `desktop` idle: `native#4154` (`SOCKET_RECVFROM`), `native#4111` (`WRITE`),
  `posix#8` (`YIELD`); `held` 8–13% and `wait` 0–2%.

**Comparison with the historical table at `SMP_ROADMAP.md:630-684`:** that
table records idle `desktop` at `held=7–11%`, `wait=0–1%` and `spin` up to
`held=68%` (2c) and `66%` (4c). This pass got `held=8–10%`/`wait=0%` for
2-core `desktop`, `held=10–13%`/`wait=1–2%` for 4-core `desktop`, and `held`
up to `63%`/`62%` for `spin`, with the same dominant calls
(`DEVICE_CONTROL` and `POLL`). The current `scenario_spin` runs for 20 s + 4 s
(`tools/shoot_session.py:5242-5256`), not the 60 s of the historical table, and
these runs did not pass `--virtio`.

**Exact worst-hold window transcripts** (the 4024 emitted `smp-stats:` lines
were captured in `/tmp/opencode/bkl2/all_smp_stats.txt`; these are the complete
lines of the worst window of each run):

`smoke`, 2 cores:
```text
smp-stats: window=2055 ms acq=1743904 contended=0% wait=3% of 2 cores (max 8633 us) held=30% (max 9163 us, syscall #50 posix)
smp-stats: doors acq/wait ms/held ms: syscall=1736664/40/593 timer=3989/45/38 resched=12/0/0 irq=0/0/0 fault=0/0/0 wake=3239/37/5 other=0/0/0
smp-stats: top held ms/max us/calls: native#4198=330/34/1728984 posix#52=84/6193/321 posix#50=64/9163/321 posix#51=36/2373/320 report=0 us unlocked=432287
smp-stats: sched-lock acq=72870 contended=0% wait=0% (max 0 us) held=0% (max 10 us)
smp-stats: handle-lock acq=3246 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: pipe-lock acq=354 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: obj-pool-lock acq=2868 contended=0% wait=0% (max 0 us) held=0% (max 3 us)
smp-stats: space-lock acq=17356 contended=0% wait=0% (max 0 us) held=4% (max 3573 us)
```

`smoke`, 4 cores:
```text
smp-stats: window=2071 ms acq=1517577 contended=1% wait=5% of 4 cores (max 10698 us) held=33% (max 11122 us, syscall #50 posix)
smp-stats: doors acq/wait ms/held ms: syscall=1502363/134/616 timer=8013/197/71 resched=12/0/0 irq=0/0/0 fault=0/0/0 wake=7189/160/16 other=0/0/0
smp-stats: top held ms/max us/calls: native#4198=292/46/1489759 posix#52=92/6164/324 posix#50=81/11122/418 posix#51=43/2992/323 report=0 us unlocked=372506
smp-stats: sched-lock acq=97176 contended=0% wait=0% (max 0 us) held=1% (max 17 us)
smp-stats: handle-lock acq=4268 contended=0% wait=0% (max 0 us) held=0% (max 8 us)
smp-stats: pipe-lock acq=1295 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
smp-stats: obj-pool-lock acq=3099 contended=0% wait=0% (max 0 us) held=0% (max 20 us)
smp-stats: space-lock acq=18879 contended=0% wait=0% (max 0 us) held=5% (max 3569 us)
```

`windowd-smoke`, 2 cores:
```text
smp-stats: window=2022 ms acq=14996 contended=14% wait=1% of 2 cores (max 17127 us) held=9% (max 17126 us, syscall #4098 native)
smp-stats: doors acq/wait ms/held ms: syscall=6653/33/73 timer=3998/14/104 resched=245/0/1 irq=0/0/0 fault=0/0/0 wake=4100/3/9 other=0/0/0
smp-stats: top held ms/max us/calls: native#4098=18/17126/3 native#4107=11/1408/41 native#4117=8/7215/30 posix#8=8/7/4359 report=201 us unlocked=1576
smp-stats: sched-lock acq=106530 contended=0% wait=0% (max 4 us) held=1% (max 6 us)
smp-stats: handle-lock acq=2068 contended=0% wait=0% (max 0 us) held=0% (max 0 us)
smp-stats: pipe-lock acq=396 contended=0% wait=0% (max 0 us) held=0% (max 5 us)
smp-stats: obj-pool-lock acq=3431 contended=0% wait=0% (max 0 us) held=0% (max 4 us)
smp-stats: space-lock acq=5347 contended=0% wait=0% (max 0 us) held=1% (max 918 us)
```

`windowd-smoke`, 4 cores:
```text
smp-stats: window=2027 ms acq=25649 contended=36% wait=1% of 4 cores (max 19864 us) held=13% (max 19858 us, syscall #4098 native)
smp-stats: doors acq/wait ms/held ms: syscall=9432/89/82 timer=8001/36/165 resched=168/0/0 irq=0/0/0 fault=0/0/0 wake=8048/20/34 other=0/0/0
smp-stats: top held ms/max us/calls: posix#8=34/30/8353 native#4098=20/19858/3 native#4107=10/1218/41 native#4117=8/6535/26 report=219 us unlocked=921
smp-stats: sched-lock acq=120327 contended=0% wait=0% (max 7 us) held=3% (max 65 us)
smp-stats: handle-lock acq=814 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: pipe-lock acq=168 contended=0% wait=0% (max 0 us) held=0% (max 10 us)
smp-stats: obj-pool-lock acq=2854 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
smp-stats: space-lock acq=1650 contended=0% wait=0% (max 0 us) held=1% (max 1217 us)
```

`sxgui-smoke`, 2 cores:
```text
smp-stats: window=2010 ms acq=15606 contended=11% wait=1% of 2 cores (max 12261 us) held=11% (max 12262 us, syscall #4154 native)
smp-stats: doors acq/wait ms/held ms: syscall=6835/16/92 timer=4000/1/114 resched=410/17/2 irq=20/0/2 fault=0/0/0 wake=4341/7/10 other=0/0/0
smp-stats: top held ms/max us/calls: native#4154=32/12262/432 posix#39=24/133/622 native#4111=18/168/238 posix#8=11/24/4614 report=267 us unlocked=3392
smp-stats: sched-lock acq=92139 contended=0% wait=0% (max 5 us) held=1% (max 13 us)
smp-stats: handle-lock acq=4660 contended=0% wait=0% (max 1 us) held=0% (max 2 us)
smp-stats: pipe-lock acq=704 contended=0% wait=0% (max 0 us) held=0% (max 7 us)
smp-stats: obj-pool-lock acq=2385 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
smp-stats: space-lock acq=6691 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
```

`sxgui-smoke`, 4 cores:
```text
smp-stats: window=2010 ms acq=27070 contended=45% wait=3% of 4 cores (max 12353 us) held=11% (max 12396 us, timer)
smp-stats: doors acq/wait ms/held ms: syscall=10496/73/77 timer=8000/108/128 resched=522/12/4 irq=18/0/3 fault=0/0/0 wake=8034/66/25 other=0/0/0
smp-stats: top held ms/max us/calls: posix#8=23/14/8311 posix#39=21/92/617 native#4154=15/94/417 native#4111=11/149/223 report=779 us unlocked=3327
smp-stats: sched-lock acq=111636 contended=0% wait=0% (max 5 us) held=2% (max 70 us)
smp-stats: handle-lock acq=4566 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: pipe-lock acq=689 contended=0% wait=0% (max 0 us) held=0% (max 5 us)
smp-stats: obj-pool-lock acq=2384 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
smp-stats: space-lock acq=6679 contended=0% wait=0% (max 0 us) held=0% (max 17 us)
```

`taskbar-smoke`, 2 cores:
```text
smp-stats: window=2010 ms acq=16614 contended=16% wait=1% of 2 cores (max 11956 us) held=12% (max 11955 us, syscall #4154 native)
smp-stats: doors acq/wait ms/held ms: syscall=7618/41/122 timer=4000/1/117 resched=532/10/4 irq=4/0/0 fault=0/0/0 wake=4460/20/12 other=0/0/0
smp-stats: top held ms/max us/calls: posix#39=51/109/1089 native#4154=31/11955/414 native#4111=16/189/218 posix#8=12/29/4749 report=263 us unlocked=4037
smp-stats: sched-lock acq=99558 contended=0% wait=0% (max 5 us) held=1% (max 32 us)
smp-stats: handle-lock acq=5642 contended=0% wait=0% (max 1 us) held=0% (max 2 us)
smp-stats: pipe-lock acq=1247 contended=0% wait=0% (max 0 us) held=0% (max 8 us)
smp-stats: obj-pool-lock acq=2496 contended=0% wait=0% (max 0 us) held=0% (max 16 us)
smp-stats: space-lock acq=8902 contended=0% wait=0% (max 0 us) held=0% (max 29 us)
```

`taskbar-smoke`, 4 cores:
```text
smp-stats: window=2009 ms acq=28606 contended=22% wait=2% of 4 cores (max 12690 us) held=15% (max 12700 us, syscall #39 posix)
smp-stats: doors acq/wait ms/held ms: syscall=11591/52/126 timer=7999/58/145 resched=580/23/4 irq=4/0/0 fault=0/0/0 wake=8432/43/27 other=0/0/0
smp-stats: top held ms/max us/calls: posix#39=61/12700/1102 posix#8=25/24/8704 native#4154=17/100/408 native#4111=13/147/212 report=885 us unlocked=3347
smp-stats: sched-lock acq=119525 contended=0% wait=0% (max 30 us) held=3% (max 41 us)
smp-stats: handle-lock acq=5084 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: pipe-lock acq=683 contended=0% wait=0% (max 0 us) held=0% (max 8 us)
smp-stats: obj-pool-lock acq=2498 contended=0% wait=0% (max 0 us) held=0% (max 3 us)
smp-stats: space-lock acq=8300 contended=0% wait=0% (max 0 us) held=0% (max 28 us)
```

`sxfs3-smoke`, 2 cores:
```text
smp-stats: window=2465 ms acq=31204 contended=11% wait=19% of 2 cores (max 9833 us) held=44% (max 9832 us, syscall #4148 native)
smp-stats: doors acq/wait ms/held ms: syscall=13743/37/981 timer=3739/39/77 resched=378/163/1 irq=0/0/0 fault=0/0/0 wake=13344/744/33 other=0/0/0
smp-stats: top held ms/max us/calls: native#4148=959/9832/378 posix#8=21/16/13365 report=0 us unlocked=0
smp-stats: sched-lock acq=48714 contended=0% wait=0% (max 0 us) held=0% (max 24 us)
smp-stats: obj-pool-lock acq=2000 contended=0% wait=0% (max 0 us) held=0% (max 12 us)
smp-stats: space-lock acq=7938 contended=0% wait=0% (max 0 us) held=0% (max 17 us)
```

`sxfs3-smoke`, 4 cores:
```text
smp-stats: window=2312 ms acq=39602 contended=18% wait=20% of 4 cores (max 8112 us) held=40% (max 8111 us, syscall #4148 native)
smp-stats: doors acq/wait ms/held ms: syscall=15822/96/797 timer=8146/1090/89 resched=310/317/1 irq=0/0/0 fault=0/0/0 wake=15324/406/49 other=0/0/0
smp-stats: top held ms/max us/calls: native#4148=762/8111/310 posix#8=34/30/15512 report=223 us unlocked=0
smp-stats: sched-lock acq=64846 contended=0% wait=0% (max 0 us) held=1% (max 44 us)
smp-stats: obj-pool-lock acq=2000 contended=0% wait=0% (max 0 us) held=0% (max 7 us)
smp-stats: space-lock acq=6510 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
```

`smp-stress`, 2 cores:
```text
smp-stats: window=1999 ms acq=50278 contended=11% wait=0% of 2 cores (max 207 us) held=9% (max 139 us, timer)
smp-stats: doors acq/wait ms/held ms: syscall=38275/11/66 timer=4005/0/94 resched=4229/3/9 irq=0/0/0 fault=0/0/0 wake=3769/0/9 other=0/0/0
smp-stats: top held ms/max us/calls: native#4107=20/38/4337 native#4106=11/24/4336 native#4105=9/26/4336 posix#8=9/16/3994 report=515 us unlocked=55563
smp-stats: sched-lock acq=83326 contended=2% wait=0% (max 10 us) held=1% (max 20 us)
smp-stats: handle-lock acq=56214 contended=6% wait=0% (max 6 us) held=0% (max 6 us)
smp-stats: pipe-lock acq=12016 contended=0% wait=0% (max 0 us) held=0% (max 22 us)
smp-stats: obj-pool-lock acq=16347 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
smp-stats: space-lock acq=36326 contended=14% wait=0% (max 23 us) held=1% (max 66 us)
```

`smp-stress`, 4 cores:
```text
smp-stats: window=1999 ms acq=24012 contended=4% wait=0% of 4 cores (max 43 us) held=9% (max 418 us, timer)
smp-stats: doors acq/wait ms/held ms: syscall=8017/1/20 timer=8000/1/142 resched=0/0/0 irq=0/0/0 fault=0/0/0 wake=7995/1/24 other=0/0/0
smp-stats: top held ms/max us/calls: posix#8=20/53/8017 report=0 us unlocked=0
smp-stats: sched-lock acq=76013 contended=0% wait=0% (max 0 us) held=1% (max 52 us)
smp-stats: obj-pool-lock acq=2000 contended=0% wait=0% (max 0 us) held=0% (max 5 us)
```

`desktop`, 2 cores:
```text
smp-stats: window=1999 ms acq=14484 contended=6% wait=0% of 2 cores (max 105 us) held=10% (max 174 us, timer)
smp-stats: doors acq/wait ms/held ms: syscall=5668/6/57 timer=4000/0/130 resched=411/9/3 irq=0/0/0 fault=0/0/0 wake=4405/2/13 other=0/0/0
smp-stats: top held ms/max us/calls: native#4154=22/112/413 native#4111=18/120/214 posix#8=12/19/4427 native#4125=1/18/125 report=0 us unlocked=3183
smp-stats: sched-lock acq=76691 contended=0% wait=0% (max 5 us) held=1% (max 45 us)
smp-stats: handle-lock acq=3581 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: pipe-lock acq=665 contended=0% wait=0% (max 0 us) held=0% (max 0 us)
smp-stats: obj-pool-lock acq=2250 contended=0% wait=0% (max 0 us) held=0% (max 10 us)
smp-stats: space-lock acq=4392 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
```

`desktop`, 4 cores:
```text
smp-stats: window=2000 ms acq=26059 contended=44% wait=2% of 4 cores (max 659 us) held=13% (max 185 us, syscall #4111 native)
smp-stats: doors acq/wait ms/held ms: syscall=9550/63/72 timer=8000/45/161 resched=430/6/2 irq=0/0/0 fault=0/0/0 wake=8079/46/27 other=0/0/0
smp-stats: top held ms/max us/calls: posix#8=26/45/8335 native#4154=23/115/400 native#4111=18/185/201 native#4125=1/28/125 report=725 us unlocked=3131
smp-stats: sched-lock acq=96272 contended=0% wait=0% (max 21 us) held=2% (max 44 us)
smp-stats: handle-lock acq=3516 contended=0% wait=0% (max 0 us) held=0% (max 22 us)
smp-stats: pipe-lock acq=652 contended=0% wait=0% (max 0 us) held=0% (max 5 us)
smp-stats: obj-pool-lock acq=2250 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: space-lock acq=4290 contended=0% wait=0% (max 0 us) held=0% (max 22 us)
```

`spin`, 2 cores:
```text
smp-stats: window=1998 ms acq=85645 contended=23% wait=7% of 2 cores (max 141 us) held=63% (max 122 us, syscall #4117 native)
smp-stats: doors acq/wait ms/held ms: syscall=80412/270/1210 timer=4001/29/54 resched=53/0/0 irq=0/0/0 fault=0/0/0 wake=1179/4/1 other=0/0/0
smp-stats: top held ms/max us/calls: native#4117=842/122/61932 posix#39=345/109/15464 native#4154=10/76/401 native#4111=7/87/208 report=221 us unlocked=266376
smp-stats: sched-lock acq=263233 contended=2% wait=0% (max 10 us) held=4% (max 33 us)
smp-stats: handle-lock acq=235952 contended=0% wait=0% (max 0 us) held=0% (max 12 us)
smp-stats: pipe-lock acq=648 contended=0% wait=0% (max 0 us) held=0% (max 0 us)
smp-stats: obj-pool-lock acq=2242 contended=0% wait=0% (max 0 us) held=0% (max 2 us)
smp-stats: space-lock acq=205559 contended=0% wait=0% (max 0 us) held=2% (max 22 us)
```

`spin`, 4 cores:
```text
smp-stats: window=1998 ms acq=83700 contended=36% wait=7% of 4 cores (max 692 us) held=62% (max 692 us, syscall #39 posix)
smp-stats: doors acq/wait ms/held ms: syscall=69438/418/1135 timer=7999/111/92 resched=386/7/2 irq=0/0/0 fault=0/0/0 wake=5877/54/13 other=0/0/0
smp-stats: top held ms/max us/calls: native#4117=768/154/49380 posix#39=325/692/12325 posix#8=16/43/6429 native#4154=11/76/418 report=226 us unlocked=213946
smp-stats: sched-lock acq=250166 contended=3% wait=0% (max 28 us) held=6% (max 28 us)
smp-stats: handle-lock acq=189832 contended=0% wait=0% (max 1 us) held=0% (max 18 us)
smp-stats: pipe-lock acq=670 contended=0% wait=0% (max 0 us) held=0% (max 0 us)
smp-stats: obj-pool-lock acq=2250 contended=0% wait=0% (max 0 us) held=0% (max 1 us)
smp-stats: space-lock acq=164931 contended=0% wait=0% (max 0 us) held=2% (max 21 us)
```

### Block 1 — `SXN_SYS_SYSTEM_TIME_NS` (`native#4198`) and `SXN_SYS_SYSTEM_TIME` (`native#4163`)

Numbers and names: `SXN_SYS_SYSTEM_TIME = 0x1043` and
`SXN_SYS_SYSTEM_TIME_NS = 0x1066`
(`include/abi/savanxp_native_abi.h:404`, `:600`).

- `kernel/native_dispatch.cpp:dispatch_native_syscall():2622-2627` dispatches
  `SXN_SYS_SYSTEM_TIME` to `rtc::epoch_seconds()` and `SXN_SYS_SYSTEM_TIME_NS`
  to `rtc::epoch_ns()`.
- Neither appears in `try_unlocked_syscall()` (`kernel/process.cpp:4854-4911`),
  so `handle_syscall()` takes the BKL at `kernel/process.cpp:4962`.
- `kernel/rtc.cpp:epoch_seconds():517-542` calls `require_serialized()` and,
  when `g_epoch_known` is false, calls `read_time()` (`kernel/rtc.cpp:480-495`)
  → `read_raw_time()` (`kernel/rtc.cpp:246-268`), which polls the CMOS registers
  until two readings match. It then caches `g_epoch_base` and
  `g_epoch_base_ns = timer::monotonic_ns()` and sets `g_epoch_known = true`
  (`kernel/rtc.cpp:519-530`). Later reads only compute
  `g_epoch_base + (timer::monotonic_ns() - g_epoch_base_ns) / 1e9`
  (`kernel/rtc.cpp:532`).
- In local mode with DST, `epoch_seconds()` can also set
  `g_rtc_sync_pending = true` (`kernel/rtc.cpp:534-539`).
- `kernel/rtc.cpp:epoch_ns():557-562` first calls `epoch_seconds()`, then reads
  `g_epoch_base`, `g_epoch_base_ns` and `timer::monotonic_ns()` again.
- `kernel/rtc.cpp:require_serialized():202-206` panics only when
  `smp::scheduling_count() > 1` and the BKL is not held. It is an assertion of
  the current locking model, not a lock.

**CMOS or cache?** The steady-state call does **not** touch CMOS; the first call
after boot or after an invalidation does (`read_time`/`read_raw_time`). The
invalidation sites are `write_raw_time()` (`kernel/rtc.cpp:275`),
`initialize_timezone()` (`kernel/rtc.cpp:653`), `set_timezone()` (`:731`) and
`drop_epoch_cache()` (`:758-760`).

**Monotonic part:** `kernel/uacpi_glue.cpp:monotonic_ns():689-695` uses the ACPI
PM timer when `g_pm_port != 0`; otherwise it calls
`uacpi_kernel_get_nanoseconds_since_boot()` (`kernel/uacpi_glue.cpp:430-433`),
a scaled TSC read. The QEMU boot log says
`timer: 24-bit ACPI PM timer (0x608), the wall clock stays on the TSC`; the
kernel rejects a 24-bit PM timer in `adopt_pm_timer()` (`kernel/uacpi_glue.cpp:661-676`).
Thus these runs use the TSC path with no lock. On a machine with a 32-bit PM
timer, `pm_timer_ns()` (`kernel/uacpi_glue.cpp:643-655`) takes
`g_pm_timer_lock` (`Rank::timer`) and performs `in32(port)` on every call.

**Shared state protected besides `require_serialized()`:** `g_epoch_known`,
`g_epoch_base` and `g_epoch_base_ns` (`kernel/rtc.cpp:173-175`), plus
`g_set_since_boot`, `g_tz`, `g_rule`, `g_rtc_mode`, `g_rtc_offset`,
`g_syncing_rtc`, `g_rtc_sync_pending` and `g_rtc_sync_retry_ms`
(`kernel/rtc.cpp:177-198`). `set_timezone()` and `run_deferred()` mutate the
timezone/offset/pending state, and `write_raw_time()` sets `g_epoch_known =
false`.

**Does it need the BKL?** Today, yes: the cache is a multi-word state that is
filled lazily, invalidated, and can mutate `g_rtc_sync_pending` even on a read;
the first call performs CMOS I/O. A plain atomic 64-bit read is not sufficient.
`[inference]` A dedicated spinlock or a seqlock over the epoch cache plus
serialization of chip writes would be the mechanism needed to remove the BKL,
but no such epoch lock or seqlock exists in the tree. The BKL is therefore a
real requirement of the current implementation, not just a legacy wrapper.

**Where the ~350k–395k calls/s come from:**
- `sdk/nativetest/main.c:test_system_time_ns():404-430` runs a tight `do {
  ... } while (sxn_clock_ns() - begin < 1200 * 1e6)` loop (`:409-426`). Per
  iteration it calls `sxn_system_time()` twice (`:412`, `:419`),
  `sxn_system_time_ns()` once (`:413`), `time(0)` (`:414`), `gettimeofday()`
  (`:417`) and `clock_gettime(CLOCK_REALTIME)` (`:418`). In the POSIX runtime,
  `time()`, `gettimeofday()` and `CLOCK_REALTIME` go through `sx_epoch_ns()`
  (`subsystems/posix/sdk/v1/runtime/posix.c:5089-5091`) →
  `sx_clock_epoch_ns()` (`subsystems/posix/sdk/v1/runtime/libc.c:491-493`) →
  `sxn_system_time_ns()`. So each iteration makes **2 `SYSTEM_TIME` + 4
  `SYSTEM_TIME_NS`** calls. The first-pass counts 265,865 and 531,728 are
  ~132,932 iterations at a 2:4 ratio.
- `subsystems/posix/userland/smoke.c:579` runs `/bin/libctest`, whose
  `test_wall_clock()` (`subsystems/posix/userland/libctest.c:633-671`) has
  another 1200 ms tight loop (`:655-668`): two `time(0)` calls (`:657`, `:661`),
  `gettimeofday()` (`:659`) and `clock_gettime(CLOCK_REALTIME)` (`:660`), i.e.
  **4 `SYSTEM_TIME_NS`** calls per iteration. The first-pass 776,453 count is
  ~194k iterations.
- The `system/` callers (`system/desktop/desktop_sys.c:43`,
  `system/timedate/timedate.c:137,178,348,460,462`, `system/tz/tz.c:93`,
  `system/screencapture/screencapture.c:157`,
  `system/runtime/sxn_runtime.c:84`,
  `system/runtime/httpstest.c:208`) are not part of these headless tests.
  `native-test` starts `audiod` (`sdk/nativetest/main.c:1881`), which is not one
  of those callers. `[inference]` The high counts are therefore the two 1.2 s
  test loops, not a production hot path. In the `desktop` and `spin` runs of
  this pass, `SYSTEM_TIME*` did not appear in the top four BKL holders.

### Block 2 — `posix#50/#51/#52` and `native#4099`

The numbers map exactly as follows
(`subsystems/posix/sdk/v1/include/savanxp/syscall.h:64-66`):

- `SAVANXP_SYS_SECTION_CREATE = 50`
- `SAVANXP_SYS_MAP_VIEW = 51`
- `SAVANXP_SYS_UNMAP_VIEW = 52`

They run under the BKL: `posix_dispatch_unlocked()` does not handle them
(`subsystems/posix/kernel/posix_dispatch.cpp:95-143`), and the locked cases are
at `posix_dispatch.cpp:1154-1171`.

**`SECTION_CREATE` (`#50`)**
- `kernel/process.cpp:create_section_handle():3434-3455` →
  `kernel/sx.cpp:create_section():301-303` →
  `kernel/object.cpp:create_section():400-418` →
  `kernel/object.cpp:allocate_section():345-398`.
- `allocate_section()` reserves the page array from the heap (`:346-351`) and
  loops once per page: `memory::allocate_page()` (`:355`), taking
  `physical_memory::g_lock` (`kernel/physical_memory.cpp:180-196`), then
  `memset(page.virtual_address, 0, 4096)` (`object.cpp:364`) and stores the
  physical address (`:365`). It takes `g_section_table_lock` at `:368-389`.
- No `VmSpace::lock`, no disk I/O, no TLB shootdown. The cost is physical
  reservation + page zeroing proportional to section size.
- In `smoke`, `heaptest` (`subsystems/posix/userland/smoke.c:547`) allocates
  section-backed malloc arenas (`sx_heap_pages_map()`,
  `subsystems/posix/sdk/v1/runtime/posix.c:498-512`): 2 MiB blocks
  (`heaptest.c:21`), 300 recycle rounds (`heaptest.c:24`, `:109-124`) and 40
  live 4 MiB blocks (`heaptest.c:262-292`). The observed 418 calls at 4 cores
  (321 at 2 cores) fit this workload. `[inference]` The exact 11.122 us peak
  call is not individually tagged, but the only heavy work in the path is that
  allocation/zeroing loop; `space-lock` is not used by `SECTION_CREATE`.

**`MAP_VIEW` (`#51`)**
- `kernel/process.cpp:map_view_handle():3514-3516` →
  `map_view_base_handle():3498-3512` → `kernel/sx.cpp:map_view():309-349` →
  `kernel/vmm.cpp:map_section_view():1345-1436`.
- `map_section_view()` takes `ScopedSpaceLock` (`kernel/vmm.cpp:1351`) and
  loops over every page of the section (`:1399-1417`) calling
  `map_page_locked()` (`kernel/vmm.cpp:810-846`). `next_table()`
  (`kernel/vmm.cpp:308-321`) can call `allocate_table_page()`
  (`kernel/vmm.cpp:296-306`), which takes `physical_memory::g_lock` and zeroes
  one page-table page; then `map_page_locked()` writes the PTE and invalidates
  the local TLB if this is the active space (`:841-844`).
- No section data zeroing (already done at create), no disk I/O, no remote
  shootdown. The measured peak was 2992 us (4c) / 2373 us (2c); the same
  `smoke` run reported `space-lock` max 3569 us (4c) / 3573 us (2c).
  `[inference]` That matches a per-page mapping loop under `VmSpace::lock`;
  the exact peak call was not individually tagged.

**`UNMAP_VIEW` (`#52`)**
- `kernel/process.cpp:unmap_view_address():3518-3520` →
  `kernel/sx.cpp:unmap_view():351-356` →
  `kernel/vmm.cpp:unmap_section_view():1490-1516`.
- Under `ScopedSpaceLock` (`:1495`), it loops over every page (`:1501-1504`)
  calling `unmap_page_locked()` (`kernel/vmm.cpp:848-871`). Each page reaches
  `note_user_unmap()` (`kernel/vmm.cpp:475-485`), which invalidates the local
  page if needed and scans all 32 possible CPUs (`arch::kMaxCpus = 32`,
  `include/arch/x86_64/cpu.hpp:57`) comparing `g_loaded_pml4[]`.
- `finish_shootdown()` (`kernel/vmm.cpp:499-513`) assigns a sequence, writes
  `g_flush_requested[]` and kicks the affected cores with `smp::kick()`. It
  does **not** wait for the remote flushes. Deferred page/section release waits
  for `flushed_since()`; if no other core has the space loaded (`sequence == 0`),
  `release_section_after_shootdown()` (`:519-532`) releases the section
  immediately, and `destroy_section()` (`kernel/object.cpp:134-169`) frees its
  pages one by one through `memory::free_pages()` (`:155-159`,
  `kernel/physical_memory.cpp:231-249`) and frees the array with `heap::free()`
  (`:161`).
- Outside the space lock, `unmap_section_view()` also calls
  `reclaim_deferred_views()` (`kernel/vmm.cpp:1511`, `:1839-1869`), still under
  the BKL. The measured peak was 6164 us (4c) / 6193 us (2c), above the
  `space-lock` maximum, so `[inference]` the remaining time is the per-page
  unmap scans and/or the section destruction outside `space-lock`, not a
  synchronous TLB wait. No disk I/O or page zeroing is involved.

**`SXN_SYS_SPAWN` (`native#4099`)**
- `SXN_SYS_SPAWN = 0x1003` (`include/abi/savanxp_native_abi.h:52`).
  `kernel/native_dispatch.cpp:2071-2111` copies arguments, resolves the path
  and calls `create_process_internal()` (`kernel/process.cpp:3049-3214`).
- `create_process_internal()` resolves the path (`:3063`), opens the image
  source (`:3086`, `:646-665`), allocates a process slot (`:3091`), calls
  `vm::create_address_space()` (`:3113`, `kernel/vmm.cpp:1002-1025`), allocates
  a thread (`:3122`), inherits stdio handles (`:3140-3142`) and calls
  `elf::load_user_image()` (`:3166-3167` → `kernel/elf.cpp:load_image():459-786`).
- `load_image()` allocates, zeroes and maps each ELF page that is not present
  (`kernel/elf.cpp:691-713`), then reads file chunks through
  `read_image_from_vnode()` (`kernel/process.cpp:633-642`) → `vfs::read()`
  (`kernel/elf.cpp:733-735`) and builds the initial stack. `SXN_SYS_SPAWN`
  additionally clones all parent handles (`kernel/native_dispatch.cpp:2102`,
  `kernel/process.cpp:3323-3329`).
- It does **not** call `vm::clone_address_space()` or copy the parent's pages.
  The 144 calls, 20 ms total and 1421 us maximum recorded in the first pass fit
  VFS/ELF loading, per-page allocation/zeroing and handle setup, not the
  `fork` copy. `[inference]` Without per-stage timing, the exact split among
  cached VFS reads, ELF page setup and handle cloning for the 1421 us sample is
  not known.

**Additional finding from the KVM table:** `windowd-smoke`'s largest BKL hold was
`native#4098` = `SXN_SYS_EXIT` (`include/abi/savanxp_native_abi.h:45`):
17.126 us (2c) and 19.858 us (4c) over 3 calls. `SXN_SYS_EXIT` goes through
`kernel/native_dispatch.cpp:2068-2070` → `kernel/sx.cpp:exit_current():144-146`
→ `process::terminate_current()` (`kernel/process.cpp:4040-4060`) →
`process::terminate_process()` (`kernel/process.cpp:2292-2369`), which releases
handles, sessions and thread state while holding the BKL. `[inference]` That
teardown path, not a section syscall, explains this peak; it was not split by
stage.

### Block 3 — Root cause of the `native-test` failure at `:241` and `:346`

**It is a real kernel bug in `rtc::valid_time()`, not a test bug and not the
current host date.**

- The test at `sdk/nativetest/main.c:test_set_system_time():340-355` expects
  `sxn_set_system_time(4102444800ull)` (2100-01-01 00:00:00 UTC) to return
  `-SAVANXP_EINVAL` (`:346`).
- The persistent image read read-only with `sxfs-cli extract build/disk.img
  /tmp/opencode/bkl2-disk` has `system/time.cfg`:
  `tz=<-03>3`, `rtc=local`, `rtc_offset=-10800`.
  `kernel/rtc.cpp:initialize_timezone():574-639` loads this at boot
  (`kernel/kernel_main.cpp:550`) and keeps `g_rtc_offset = -10800`
  (`kernel/rtc.cpp:633-637`).
- `kernel/native_dispatch.cpp:2534-2542` calls
  `rtc::set_epoch_seconds(context->rdi)`. `set_epoch_seconds()`
  (`kernel/rtc.cpp:736-755`) rejects only values above `253402300799` (year
  9999), converts `4102444800` to 2100-01-01 UTC and calls `valid_time()`.
- `kernel/rtc.cpp:valid_time():497-506` checks the year directly only when
  `g_rtc_offset == 0` (`:501-502`). With `g_rtc_offset == -10800`, it instead
  calls `shift_realtime(value, g_rtc_offset)` (`:504`), turning 2100-01-01
  00:00 UTC into 2099-12-31 21:00 local; `valid_chip_time()` (`:221-223`)
  accepts year 2099. `valid_time()` returns true, `set_epoch_seconds()` returns
  0 and the `:346` assertion fails.
- The test continues after that failure and leaves the clock at 2100-01-01 UTC
  (`test_set_system_time():350-352`). Later `main()` calls `test_system_time()`
  (`sdk/nativetest/main.c:7334`), where the first reading is exactly
  `4102444800`; **line 241** checks `first < 4102444800` and fails. (The
  `second >= first && second - first < 5u` assertion is line 242.)
- `docs/kernel/TIME.md:168-170` documents that the accepted range is 2000..2099
  and that a bad date returns `-EINVAL`, so the test expresses the intended
  contract.
- This is independent of the 2026-12-29/30 host date (the constant is fixed
  year 2100) and reproduces under both KVM and TCG. `[inference]` With
  `rtc_offset=0`, the `:501-502` branch rejects 2100; a clean UTC0 image would
  not fail this check. That clean-image run was not performed because the
  persistent image could not be modified in this read-only pass.

### Priorities from the second pass (maximum 4)

1. **Fix `rtc::valid_time()`'s UTC year validation (`kernel/rtc.cpp:497-506`).**
   Real correctness bug: `native-test` fails deterministically on 2 and 4 cores,
   KVM and TCG, because a negative local RTC offset shifts year 2100 into 2099
   before the range check. It is localized and low-risk compared with BKL
   concurrency changes. This is not a BKL change.
2. **Continue with 5.6 for sections/heap/files.** `sxfs3-smoke` held the BKL
   18–50% of the time and `wait` reached 27%, led by `SXN_SYS_WRITE_FILE` and
   `SXN_SYS_DELETE_PATH`. `smoke`'s largest individual holds were 11.122 ms in
   `SECTION_CREATE`, 6.164 ms in `UNMAP_VIEW` and 2.992 ms in `MAP_VIEW`; the
   section paths are per-page allocation/zeroing, PTE loops and page-table
   teardown. Risk is medium because it touches page tables, `VmSpace::lock`,
   `physical_memory` and `heap`.
3. **Continue with 5.7 for the saturated GPU/display path when that matters.**
   `spin` held the BKL 62–63% of the time (`wait=7–8%`), led by
   `SXN_SYS_DEVICE_CONTROL` and POSIX `POLL`; this matches the historical
   66–68% result. Idle `desktop`, in contrast, stayed at `held=8–13%` and
   `wait=0–2%`. Driver locking is higher risk because it includes interrupt
   handlers and `device::service_background()`.
4. **Do not spend BKL work on `SYSTEM_TIME*` or `SPAWN` based on these
   measurements.** `SYSTEM_TIME*` averages 0.23–0.26 us per call (max
   9–108 us), and the 350k–395k calls/s come from two 1.2 s test loops, not
   daemons; in `desktop` and `spin` they are not among the top four holders.
   `SXN_SYS_SPAWN` peaked at 1.421 us and does not use
   `clone_address_space()`. Removing `SYSTEM_TIME*` from the BKL would require
   handling the epoch cache, CMOS reads and timezone mutations; the evidence
   does not justify that now.

*(Historical priorities as of 2026-12-29; all four were subsequently addressed
on 2026-12-30 — see the follow-up note at the top of this document.)*

### Second-pass commands and verification

```text
python3 /tmp/opencode/bkl2_harness.py 2,4
    # runs tools/run_smoke.py for the 11 QEMU scenarios from kvm_suite.sh
    # on disposable image/disk copies; output in /tmp/opencode/bkl2/results.json,
    # /tmp/opencode/bkl2/logs/<scenario>-<cores>/*.serial.log and
    # /tmp/opencode/bkl2/all_smp_stats.txt (4024 smp-stats lines, 404 KiB).

/tmp/opencode/shoot_harness.sh
    # for scenario in desktop spin and smp in 2 4:
    # SAVANXP_OUTPUT_ROOT=/tmp/opencode/bkl2/shoot
    # SAVANXP_DISK_IMAGE=/tmp/opencode/bkl2/source.disk.img
    # SAVANXP_SXFS_CLI=/mnt/sxp-dev/SavanXP/build/tools/sxfs-cli
    # tools/shoot.sh --accel kvm --smp <2|4> --scenario <desktop|spin> \
    #     --out-dir /tmp/opencode/bkl2/shoot/out-<scenario>-<smp>

./build/tools/sxfs-cli extract build/disk.img /tmp/opencode/bkl2-disk \
    >/tmp/opencode/bkl2-extract.log 2>&1
cat /tmp/opencode/bkl2-disk/system/time.cfg
    # tz=<-03>3 / rtc=local / rtc_offset=-10800

lscpu
qemu-system-x86_64 --version
    # AMD Ryzen 5 1600, 12 logical CPUs; QEMU 11.2.0
```

The second pass did not modify the repository or `build/disk.img`; the working
tree still contained the first pass's uncommitted comment/documentation edits
during the runs. Both passes are committed together after this document was
updated.
