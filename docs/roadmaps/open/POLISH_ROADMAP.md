# Polish before 0.5.0

> **Status: open, gathered on 2026-12-12 from every open roadmap and the
> documents' "Pending" sections.** The loose ends of work that is otherwise
> done: checks that were owed and never run, parity gaps written down as
> pending, small defects found on the way, and tooling that drifted. Version
> 0.5.0 is released when every item here is either closed or moved, by a
> stated decision, to the roadmap that owns its area.

This is not a new plan of features. Each item already lives in an area's
document, which keeps the details, the measurements and the reasons; the
item here says where, what closes it, and how that is checked. When an item
closes, both places say so in the same commit. A new phase, a new driver or a
new program is not polish and stays in its own roadmap
([Not in this roadmap](#not-in-this-roadmap)).

Each item is closed by an assertion that asks the system (a host test, a
`nativetest` assertion, a smoke scenario), a recorded measurement, or a
recorded result on hardware, as the root `AGENTS.md` requires. "Run on metal"
items need the machine and are closed by its report, pass or a filed defect.

## Order

1. [Build, CI and tooling](#1-build-ci-and-tooling) first: a red CI or a
   reference that cannot be rebuilt hides every other result.
2. [The kernel lock](#2-the-kernel-lock-slice-52) and
   [closing windows](#3-closing-windows): both decide what the desktop does
   when the machine is busy or ending a session.
3. The parity gaps ([4](#4-parity-between-subsystems)) and the subsystems'
   own ends ([5](#5-win32), [6](#6-linux)), in any order, each with its
   consumer.
4. Drivers and hardware ([7](#7-audio-azalia), [8](#8-real-hardware)) when a
   machine is at hand.
5. [Applications](#9-applications-and-the-desktop) and
   [audit evidence](#10-audit-evidence) last; the second may move items into
   the others.
6. [Kernel stacks](#11-kernel-stacks) at any point: the item is small and an
   overrun corrupts memory without a word.

## 1. Build, CI and tooling

| # | Item | Recorded in | Closed when |
| --- | --- | --- | --- |
| B-1 | ~~**The pinned Linux profile cannot be fetched whole.**~~ **Closed 2026-12-16:** `alpine.lock` and `python.lock` re-locked to Python 3.14.11-r0, `sqlite-libs` 3.54.1-r1 and `libffi` 3.8.3-r0; `profile.sh all` runs to the end, and every program output and screenshot it takes matches the committed references (the `.strace` and `.x11` logs of the two X clients differ only in polling and repaint counts) | [AUDIT_REPORT.md](../../audits/AUDIT_REPORT.md#pending-evidence-and-areas-still-requiring-audit), `subsystems/linux/profile/` | Done |
| B-2 | ~~**A Linux fixture is not rebuilt when the compiler changes.**~~ **Closed 2026-12-16:** every fixture depends on `linux/toolchain.txt` in the build directory, the clang and lld versions, rewritten at configure only when they change | `subsystems/linux/Linux.cmake` | Done |
| B-3 | **A fresh build prints 17 compiler warnings** (seen in `verify_doom_persistence.sh`'s clean build, 2026-12-11), which an incremental build does not show | `build/build-logs/` of a clean build | Each warning is fixed in its source, or stated as accepted in the area's document; a clean build is warning-free or lists only those |
| B-4 | **A bench that measures lock holds under KVM needs the serial port off the host disk.** Today that is the smokes' `/dev/shm` staging, or a ringbuf set up by hand | [SMP_ROADMAP.md](SMP_ROADMAP.md), slice 5.2 item 2 | `run_qemu.py` has an option for a ringbuf serial with its QMP drain, used by the slice 5.2 benches, or the tmpfs staging is written down there as enough |
| B-5 | ~~**A KVM run of the suite is not routine.**~~ **Closed 2026-12-12:** `tools/kvm_suite.sh`, first run 18 of 18 | [SMP_ROADMAP.md](SMP_ROADMAP.md#verification), owed since phase 4 | Done |

## 2. The kernel lock (slice 5.2)

Slice 5.2 of [SMP_ROADMAP.md](SMP_ROADMAP.md) moved device waits out of the
big kernel lock. It was closed on 2026-12-12 by decision
([closing it](SMP_ROADMAP.md#closing-52)), and what it left open is listed
there under "Left open when 5.2 closed"; these are the items that finish
it. Splitting the lock itself (slices 5.3–5.8) completed on 2026-12-30 in
[SMP_ROADMAP.md](SMP_ROADMAP.md).

| # | Item | Closed when |
| --- | --- | --- |
| K-1 | ~~**Decide whether 5.2 is done.**~~ **Closed 2026-12-12:** 5.2 is done, with the copy's own work accepted (no hold over 2 ms, compositor at its typing rate; the window's doubled `held` and up to 14 ms of lost ticks are the copy's). Its loose ends are K-2 to K-8 | [Recorded](SMP_ROADMAP.md#closing-52) |
| K-2 | ~~**A parked call waits for a whole run of reads**~~ **Closed 2026-12-30:** `wake_storage_waiters()` now wakes one parked `WaitReason::storage` waiter in round-robin slot order and reserves the next storage turn for it (bounded by a 2-tick deadline and cleared immediately on `clear_wait_state()` / exit / kill); verified by `nativetest` competing-waiter + kill-while-parked assertions under 4-core KVM | Done |
| K-3 | ~~**The tick still polls devices under the lock**~~ **Closed 2026-12-30:** every BSP tick component audited under 2- and 4-core KVM (`taskbar-smoke`, `audio-preferences`, `smp-stress`, `diskmgmt-smoke`; full table in [SMP_ROADMAP.md](SMP_ROADMAP.md#closing-52)). Fixed the two findings: `random::tick()` now polls `virtio_rng::poll()` only when `!g_seeded \|\| g_pool_bits < kSeedBits` (`rand` 17–19 µs → 0.0–0.2 µs/tick), and APs leaving unlocked storage syscalls step overdue writeback BKL-free via `block::writeback_overdue()` (`wb` max on saturated 2-core `smp-stress` 12.2 ms → 3.5 ms; 0.5 µs avg / 197 µs max on 4-core). Every polled device averages < 3 µs/tick (`splash` 0.1–1.3, `display` 0.0–0.2, `input` 0.7–1.7, `azalia` 0.3–0.8, `serial` 0.6–0.9, `net` 0.9–2.6, `rand` 0.0–0.2, `iommu`/`iud` 0.0–0.2 µs) | Done |
| K-4 | ~~**`SXN_SYS_WRITE` stopped holding the lock and nobody knows why**~~ **Closed 2026-12-30:** root cause documented in [SMP_ROADMAP.md](SMP_ROADMAP.md#closing-52): in the 2026-12-11 "serial without the lock" bench, concurrent COM1 disk-file writes stalled QEMU's single global BQL for 30–39 ms during HDA MMIO (`SXN_SYS_WRITE` on `/dev/audio0`); reverting serial into the BKL serialized COM1 against `SXN_SYS_WRITE` so host-disk stalls landed in the tick/RTL8139 instead, and moving serial to `ringbuf`/`/dev/shm` removed them. Slices 5.5/5.6a/5.7b/5.7c have since moved all four main `SXN_SYS_WRITE` targets (pipes, files, `/dev/audio0`, sockets) off the BKL | Done |
| K-5 | ~~**The tick on hardware**~~ **Closed 2027-01-01 (Ryzen Build 1302):** calm windows `real=1999–2000 ms`, `ticks=2000 ms`, `lost=0 ms (0%)`, `handler avg=27–31 µs, max=42–105 µs` (first boot window `max=462 µs, lost=33 ms`). The **lock-rank check** landed on 2026-12-12 ([SMP_ROADMAP.md](SMP_ROADMAP.md#the-rules-every-slice-keeps)). USB I/O-burst BSP tick loss moved to K-10 | Done |
| K-6 | ~~**Every FAT write drains the whole writeback queue under the lock**~~ **Closed 2026-12-30:** [FAT_ROADMAP.md](FAT_ROADMAP.md) updated so `fat_diskio.cpp` queues writes via `block::write_cached()` and orders flushes via `block::flush()`, leaving `block::sync()` for explicit `fat::sync()` / unmount; verified by 4-core KVM `diskmgmt-smoke` (tick handler max 121 µs) and `ehci-stick-smoke` | Done |
| K-7 | ~~**Ticks lost beside a paced reader with nothing holding the lock**~~ **Closed 2026-12-30 (named as host/QEMU):** sampling QEMU's threads during 4-core KVM `sxfs3-smoke` (8,951 samples across 47 windows; tick handler avg 13–25 µs, max 76–434 µs) showed 527 `worker:bio_await` samples and `lost=10–191 ms` during host disk I/O dropping to `0 ms` in calm windows; opening `smp::interrupt_window()` every 64 spins inside `ahci::issue()` did not reduce `lost=` (`6–272 ms`), confirming the lost ticks are QEMU's host `bio_await`/BQL stalls and KVM periodic LAPIC coalescing rather than a kernel lock or `IF=0` spin. Details in [SMP_ROADMAP.md](SMP_ROADMAP.md#closing-52) | Done |
| K-8 | ~~**KVM does not always boot**~~ **Closed 2026-12-30:** 10/10 consecutive 4-core KVM `windowd-smoke` boots with QMP open under continuous host CPU+disk load (`dd conv=fdatasync` + `/dev/urandom`) booted and passed (`no_boot=0`), alongside 150+ consecutive zero-`NO BOOT` KVM runs across slices 5.6–5.8 (`tools/kvm_suite.sh`) | Done |
| K-9 | ~~**A USB stick's writes wait under the lock**~~ **Closed 2027-01-01 (Ryzen Build 1302, `usb0p2`):** with `DeviceOps::unlocked_writes` and slices 5.3–5.8, BKL max hold fell from 3.6 s (Build 1228) to **2.57 ms** (`SXN_SYS_WAITPID`), storage syscalls stayed ≤ 0.43 ms, `wait` fell from 35–59% to **1–5%** (2–3% typical), and all 11 subsystem locks (`sched`..`net`) showed `contended=0% wait=0%` with 3.4k–16k `unlocked` syscalls/window | Done |
| K-10 | **BSP loses ticks (`16–317 ms`, 1–13%) during `usb0p2` I/O bursts on metal (Ryzen Build 1302, 2027-01-01).** All 11 APs keep ticking (`doors timer=27095` in `2287 ms` ≈ `2000 + 11×2281`), while `smp::run_without_kernel_lock` and unlocked 5.6 storage syscalls run synchronous `umass`/`block` polling with `IF=0` on CPU 0 | Polling on CPU 0 opens interrupts safely (or migrates/steers unlocked storage waits off the BSP), verified by a Ryzen `usb0p2` run |

## 3. Closing windows

| # | Item | Recorded in | Closed when |
| --- | --- | --- | --- |
| C-1 | **An owned window cannot turn its close down.** `windowd` takes `close_declined` from main windows only, so a dialog whose program keeps it after a close keeps its request up: the next click on its X brings nothing, in SUN and Win32 alike | [WIN32.md](../../userland/WIN32.md#user32-and-gdi32), [DESKTOP_ARCHITECTURE.md](../../desktop/DESKTOP_ARCHITECTURE.md) | `windowd` withdraws a declined close of an owned window too (without ending a session for it), with a `nativetest` assertion and the Win32 case in `win32-dialog` |
| C-2 | **audiod starts the stream before it can feed it** | [AUDIO_DAEMON.md](../../media/AUDIO_DAEMON.md) | The device is claimed when the mixing loop is about to write, and `audio-preferences` under KVM shows no underrun at start |

## 4. Parity between subsystems

Each gap is closed in the subsystem that lacks it, with its first consumer,
as the root `AGENTS.md` requires. Polish means each gap has a named consumer
or is stated as waiting for one; a gap is not closed by removing anything
from the other side.

| # | Gap | Lacking | Recorded in |
| --- | --- | --- | --- |
| P-1 | The common Open and Save As dialog | POSIX | [FILE_DIALOG.md](../../desktop/FILE_DIALOG.md) |
| P-2 | Modeless windows in the POSIX frame (`sxgui_app_run`) | POSIX | [OWNED_WINDOWS.md](../../desktop/OWNED_WINDOWS.md#modeless-windows) |
| P-3 | `on_wake` for a background worker | POSIX | [PLATFORM_GRAPHICS.md](../../desktop/PLATFORM_GRAPHICS.md) |
| P-4 | ~~A name resolver (`getaddrinfo`, `gethostbyname`)~~ **Closed 2026-12-12:** `<netdb.h>` over sxndns's wire module, `posix-dns` | POSIX | [NETWORKING.md](../../net/NETWORKING.md#posix-netdbh) |
| P-5 | An HTTP library over the shared module | POSIX | [HTTP.md](../../net/HTTP.md) |
| P-6 | Raw sectors, rescan, mount and unmount | POSIX | [DISK_MANAGEMENT.md](../../userland/DISK_MANAGEMENT.md) |
| P-7 | Changing a file's permission bits (`chmod`) | SUN | [SUN.md](../../userland/SUN.md) |
| P-8 | A start directory for a Linux child (`workdir=` from the SUN desktop) | Linux | [KERNEL_NATIVE_API.md](../../kernel/KERNEL_NATIVE_API.md) |
| P-9 | `fcntl` and `LockFileEx` reaching the lock table | Linux, Win32 | [FILE_LOCKS.md](../../kernel/FILE_LOCKS.md#pending) |
| P-10 | Append-only handles (`FILE_APPEND_DATA`) | Win32 | [WIN32.md](../../userland/WIN32.md), VFS-D in [VFS_ROADMAP.md](VFS_ROADMAP.md) |
| P-11 | `SetSystemTime`, `SetLocalTime`, `SetTimeZoneInformation` | Win32 | [WIN32.md](../../userland/WIN32.md) |
| P-12 | Creating a hard link from a program | SUN, POSIX | VFS-B in [VFS_ROADMAP.md](VFS_ROADMAP.md) |

**Closed when:** each row is closed with its consumer and assertion, or its
document names the consumer it waits for. A gap with no possible consumer
before 0.5.0 is stated as such there, not left to be found again.

## 5. Win32

| # | Item | Recorded in | Closed when |
| --- | --- | --- | --- |
| W-1 | C-1's Win32 half: an owned window kept after its close | [WIN32.md](../../userland/WIN32.md) | With C-1 |
| W-2 | The fixture-backed matrix (`win32-cards`, `win32-solitaire`, `win32-wordpad`, the `win32-*-test` host tests) runs only where `SAVANXP_WIN32_FIXTURES` is set | [AUDIT_REPORT.md](../../audits/AUDIT_REPORT.md#pending-evidence-and-areas-still-requiring-audit) | One full run with the fixtures is recorded against the 0.5.0 candidate |

## 6. Linux

| # | Item | Recorded in | Closed when |
| --- | --- | --- | --- |
| L-1 | P-8: the start directory of a Linux program | [KERNEL_NATIVE_API.md](../../kernel/KERNEL_NATIVE_API.md) | The launcher passes it and SSLX keeps it, with a `linux-*` scenario |
| L-2 | The SUN file dialog shows a Linux ELF with the generic executable icon (it resolves icons by name only) | [LINUX.md](../../userland/LINUX.md) | The dialog reads the header as Files does |
| L-3 | The reference tests that need the profile (`linux-x11-xlib-test`, `linux-transport-reference-test`, `linux-x11-xeyes-test`) are skipped wherever the profile is missing | B-1 | One run with the profile is recorded against the 0.5.0 candidate |

## 7. Audio (Azalia)

From the "Software backlog" and "Closing this roadmap" of
[AZALIA_ROADMAP.md](AZALIA_ROADMAP.md#software-backlog). Polish is the part
that roadmap names as needed to close it.

| # | Item | Closed when |
| --- | --- | --- |
| A-1 | AZ-2: a converter with a format override and no PCM fails the whole codec | The widget is disabled instead, with a host test |
| A-2 | AZ-3: busy waits under the kernel lock (blocking `capture_read`, a stop on `poll()`'s error path) | Both waits leave the lock or become bounded parks, measured with `smp-stats:` |
| A-3 | AZ-4: selecting the connector already selected restarts DMA | It returns at once, with a test |
| A-4 | ~~AZ-7: the adapter (`kernel/azalia.cpp`) has no host test~~ **Closed 2026-12-31:** `azalia-adapter-test` covers `start()` stage rollbacks, unsupported release, `configure`/`submit`/`poll` ring wraparound and drop cap, `select_endpoint` rollback, missed deadline stop, and zero-leak `stop()` | Done |
| A-5 | P-1 to P-4 on the Ryzen (connectors by hand, jack sense, line-in and gain, restart with preferences) | Recorded results, as [8](#8-real-hardware) |

AZ-1, AZ-5, AZ-6, AZ-8 to AZ-10 stay with HW-6 and the drivers roadmap.

## 8. Real hardware

Owed runs on machines that are already targets
([REAL_HARDWARE.md](../../hardware/REAL_HARDWARE.md)). Each is closed by its
report: pass, or a filed defect with the serial log.

| # | Check | Recorded in |
| --- | --- | --- |
| H-1 | NVMe write test with `nvme-rw` on a partition that can be lost (HW-5; read-only passed on the Ryzen 2026-11-20) | [RYZEN5_1600_VEGA56.md](../../hardware/RYZEN5_1600_VEGA56.md) |
| H-2 | RTL8111/8168 (HW-1): link and ICMP passed on Ryzen Build 1266 (2026-12-26), but DHCP never bound on Build 1302 (2027-01-01; `net0` disconnected, `ping 8.8.8.8` failed with `io error`, link came up at `6.703 s`). DHCP hardened (Option 61, DF=0 broadcast, `siaddr`/OFFER fallbacks, 6 s autoneg) with bounded diagnostics ready for re-run; driver still needs migration onto start/stop contracts (`lifecycle-selftest=rtl8168`) | [REAL_HARDWARE.md](../../hardware/REAL_HARDWARE.md), [DRIVER_LIFECYCLE.md](../../kernel/DRIVER_LIFECYCLE.md#not-covered-yet) |
| H-3 | IOMMU M1 on every other verified target with the firmware setting on; the Ryzen's boot time with queued commands; the default-on decision | [IOMMU.md](../../kernel/IOMMU.md#pending) |
| H-4 | The framebuffer phases whose code is done and whose physical run is pending (FB1, FB2a, FB3 and FB4) | [FRAMEBUFFER_ROADMAP.md](FRAMEBUFFER_ROADMAP.md) |
| H-5 | Azalia P-1 to P-6 | [AZALIA_ROADMAP.md](AZALIA_ROADMAP.md#physical-checks-still-owed) |
| H-6 | ~~The tick's cost (K-5)~~ **Closed 2027-01-01 (Ryzen Build 1302):** calm windows `lost=0 ms`, `avg=27–31 µs`, `max=42–105 µs`; USB-burst BSP `IF=0` loss tracked as K-10 | [SMP_ROADMAP.md](SMP_ROADMAP.md) |

## 9. Applications and the desktop

| # | Item | Recorded in | Closed when |
| --- | --- | --- | --- |
| D-1 | **Edit on a JPEG opens Paint, which cannot read it (done).** Paint now reads BMP, PNG, JPEG and GIF through `libsximg`'s common API (auto-reducing larger JPEGs to fit 512x384) | [IMAGE_VIEWER_ROADMAP.md](../done/IMAGE_VIEWER_ROADMAP.md#later-unordered-done), [PAINT.md](../../desktop/PAINT.md) | Done |
| D-2 | **Add to Favorites blocks Web Viewer's UI thread** on `sxn_write_file`, which syncs the whole volume; once a click was handled late enough to look lost | `tools/shoot_session.py` (webview) | The write leaves the UI thread, or its duration is measured and stated as acceptable |
| D-3 | Device Manager: Scan for hardware changes waits for a bus rescan; a live plug-and-pull scenario with the window open | [DEVICE_MANAGER.md](../../userland/DEVICE_MANAGER.md#pending) | The scenario exists; Scan stays disabled until the rescan exists, and says so |
| D-4 | **PNG encoder in `libsximg` and saving PNG in Paint.** Paint currently saves 24-bit BMP only and refuses `.png` names | [IMAGE_VIEWER_ROADMAP.md](../done/IMAGE_VIEWER_ROADMAP.md#later-unordered-done), [PAINT.md](../../desktop/PAINT.md) | `libsximg` encodes PNG with host round-trip tests and Paint saves `.png` directly |
| D-5 | **Animated GIF playback.** `libsximg` currently decodes only the first frame of GIF87a/GIF89a files | [IMAGE_FORMATS.md](../../media/IMAGE_FORMATS.md#gif), [IMAGE_VIEWER.md](../../desktop/IMAGE_VIEWER.md) | Multi-frame GIF decoding (disposal methods, frame delays, loop count) in `libsximg` and animated playback in Image Viewer |
| D-6 | **Re-decode reduced JPEGs on zoom in Image Viewer.** JPEGs auto-reduced at 1/2, 1/4 or 1/8 keep those decoded pixels when zooming past 100% | [IMAGE_VIEWER.md](../../desktop/IMAGE_VIEWER.md#viewing-controls) | Zooming a reduced JPEG re-decodes at a finer scale denominator when memory limits permit |

## 10. Audit evidence

The [audit report](../../audits/AUDIT_REPORT.md#pending-evidence-and-areas-still-requiring-audit)
lists areas whose evidence is incomplete. Before 0.5.0 each row has either the
run it asks for or a statement of why it waits: the Files duplicate-name cap
through the UI, recovery under competing writers on a disposable device, and
the hardware rows above.

## 11. Kernel stacks

| # | Item | Recorded in | Closed when |
| --- | --- | --- | --- |
| S-1 | **Kernel frames that can run a 32 KiB stack dry, which has no guard page.** `azalia_port::recover_controller` is 53,640 bytes on its own; `vm::clone_address_space` (8.5 KB), `usb::xhci::enable_device` and `disable_device` (7 KB each) and `elf::load_image` (6.4 KB) follow. Found on 2026-12-16 after exec's overrun corrupted the heap | [KERNEL_SECURITY.md](../../kernel/KERNEL_SECURITY.md#userkernel-memory-separation) | Every kernel frame is under 4 KiB, or one above it is stated with the deepest path that reaches it; a build check (`-Wframe-larger-than`) keeps new ones out |

## Not in this roadmap

Open phases that are new work, not loose ends, and stay where they are:
SxFS v3 qualification and the v2 backlog,
VFS-C 5b and VFS-E, the Web Viewer's scripting and content process (E7, E8),
WordPad's Word documents (WP11) and English release (WP12), Linux profiles
after L6 (L7), the driver framework and the IOMMU's VT-d, the drivers
roadmap (D4–D7), native display drivers, VirGL and VMSVGA, SxGL versions,
removable media, FAT, time zone rules, portability, the Recycle Bin and Undo
in Files, the system limits, and the security work in
[KERNEL_SECURITY.md](../../kernel/KERNEL_SECURITY.md#required-follow-up-work).
