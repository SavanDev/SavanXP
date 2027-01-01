# Changelog

Record of user-visible changes per version for SavanXP. This file holds the
changes not released yet; each released version has its own file in
[`docs/changelog/`](docs/changelog/), listed under "Previous versions".

## [Unreleased]

### Added

- **Win32 WF5 background threads and change notifications (`SXW_ABI_VERSION` 14):**
  Implemented `FindFirstChangeNotificationW`, `FindNextChangeNotification`, `FindCloseChangeNotification` (over SUN
  dir watch in `winhost` and Linux `inotify` in `win32-harness`), `SwitchToThread`, and full
  `MsgWaitForMultipleObjects` (`0..63` handles, `fWaitAll`, `dwWakeMask`). `x86/Winfile.exe` now runs through WF5 and
  exits with status `0` and no declared calls in `win32-winfile-test`.
- **Directory change notifications (`SXN_SYS_DIR_WATCH_OPEN`/`RESET`, POSIX SDK 2.1 `dir_watch_open`/`dir_watch_reset`):**
  VFS mutations notify waitable manual-reset `DirWatchObject` handles (with `*_DIR_WATCH_SUBTREE` support and
  `vfs::set_change_observer`), consumed by `Files` for automatic folder refresh and covered by `nativetest`,
  `sxfs3-vfs-test`, and `object-table-test`.
- **Guest resource-reclamation checks in `smoke` and `nativetest`:** repeat anonymous/file sections, events, pipes,
  ports, and exited/killed child processes, asserting live sections, file sections, process counts, open handles, and
  free RAM return cleanly within a 256 KiB slack.
- **Host tests for kernel objects, Azalia adapter, dynamic loader and POSIX runtime (`object-table-test`,
  `azalia-adapter-test`, `ldso-test`, `posix-runtime-test`):** closes `AZ-7`/`A-4` and covers pool exhaustion,
  refcounting, `submit`/`poll` rollbacks, `DT_HASH`/`DT_GNU_HASH` relocations, `sx_malloc` arenas, `setvbuf` and `fflush(NULL)`.
- **Host parser tests for ELF64, USB HID and the network stack (`elf-loader-test`, `hid-report-test`,
  `net-parser-test`):** cover malformed headers/segments/descriptors/frames, TCP sequence wraparound, DHCP bounds, and
  zero-leak page/socket reclamation under ASan+UBSan.
- **Host unit tests for the kernel heap and byte-range file locks (`heap-test`, `file-lock-test`):** cover
  alignment, bidirectional coalescing, arena zero-leak release, invalid-free panics, POSIX/SUN lock policies, FIFO
  waiter grants, `EDEADLK` cycles, table exhaustion and atomic split refusal under ASan+UBSan.
- **Web Viewer content-process isolation and default-on scripting (E8):** HTML parsing, libdom, libcss, layout and
  QuickJS-ng now run in a per-window `/system/webview_content.sxe` process communicating with `/system/webview.sxe` over
  non-blocking pipes; crashes and 5-second hangs terminate only the content process and show a UI error page with Reload
  (`about:crash`, `about:hang`), and inline JavaScript now runs on every origin by default with **View > Block/Allow
  scripts from this origin** acting as a per-window blocklist. See [`WEBVIEWER_ROADMAP.md`](docs/roadmaps/open/WEBVIEWER_ROADMAP.md#e8--the-content-process) and [`WEBVIEWER.md`](docs/desktop/WEBVIEWER.md#scripting-and-the-content-process-e7-e8).
- **Image Viewer roadmap completed (EXIF orientation, GIF, view rotation, clipboard copy, wallpaper, slideshow, Paint JPEG/GIF):**
  `libsximg` adds EXIF `APP1` orientation (1..8) for JPEG and a GIF87a/89a decoder (`sx_gif_info`, `sx_gif_decode_into`,
  `sx_gif_decode_argb_into`, `SX_IMAGE_FORMAT_GIF`); `imgview` adds Rotate Left/Right (`L`/`R`), Edit > Copy (`Ctrl+C`,
  `image/bmp`), File > Set as Desktop Background and View > Slideshow (`F5`/`Space`); Paint reads JPEG and GIF via the
  common API (auto-reducing oversized JPEGs to 512x384) and Display Properties lists `.gif`. See [`IMAGE_VIEWER.md`](docs/desktop/IMAGE_VIEWER.md) and [`IMAGE_FORMATS.md`](docs/media/IMAGE_FORMATS.md).
- **Device management control actions (`SXN_SYS_DEVICE_MANAGE`, D6):** `sxn_device_manage` supports runtime rescan
  and privileged (`uid=0`) disable, enable, restart and eject with boot-path and holder protection
  (`lifecycle::control_device`); Device Manager adds "Scan for hardware changes" and displays disabled/gave-up reasons.
- **Plug and Play central binding, surprise removal, open-handle tracking and device-gone volume teardown (D5):**
  `SXN_SYS_DEVICE_EVENTS` (`sxn_device_events`, `pnp::EventRing`), central PCI matching (`pnp::DriverRegistry` wired
  into all kernel PCI probes), `Subject::remove` across all lifecycle drivers, `Holder::handle` tracking on VFS volume
  files and `/dev/audio0`+`/dev/gpu0`, and sync-free teardown of pulled SxFS/FAT volumes (`fs::release(..., device_gone=true)`).
  Host tests `pnp-test`, `fs-registry-test`; `nativetest` and `lifecycle-*` assertions.
- **SDF driver promotion and qualification gates (F5):** `cmake/Drivers.cmake` defines declarative TKD and IUD driver
  lists; `SDF_TKD_FORBIDDEN_CAPS` and `SDF_ASSERT_TKD_ELIGIBLE` enforce kernel-host eligibility at compile time and
  runtime (`sdf_host::driver_supported`). Host test `sdf-qualification-test` verifies gating and 20-cycle zero-leak start/stop/recover.
- **SDF firmware loading and USB client API (F4):** `sdf_firmware_load`/`sdf_firmware_free` load validated bare-name
  images from `/system/firmware/` across all three hosts; `sdf_usb_*` and `SXN_SYS_DEVICE_USB_OP` (`usb::client::`)
  let confined USB IUDs claim unclaimed interfaces and run control/bulk/interrupt transfers. Host tests `sdf-f4-test`, `usb-client-rules-test`; scenario `iud-usb-smoke`.
- **Intel VT-d IOMMU driver (`vt_d::`, M5):** drives Intel DMAR units with 39/48-bit second-level page tables,
  per-device domains, queued invalidation, fault recording and interrupt remapping (`iommu::format_msi`,
  `iommu::format_ioapic_rte`). Host test `vt-d-tables-test`; scenarios `iommu-intel-on`, `iommu-rtl8139-fault-intel`, `lifecycle-rtl8139-iommu-intel`, `dma-io-iommu-intel`, `iud-rtl8139-confined-intel`.
- **IUD supervision, containment and automatic recovery (F3):** `driverd` launches hosts under an unprivileged identity,
  restarts crashed or faulted IUD hosts with exponential backoff and gives up after 5 rapid failures
  (`SXN_DEVICE_REASON_HOST_GAVE_UP`); the kernel enforces a 500 ms masked-INTx deadline (`iud::tick`) and contains
  AMD-Vi and Intel VT-d DMA faults without rebooting. Host test `driver-policy-test`; scenarios `iud-f3-soak20`, `iud-f3-soak20-confined`, `iud-f3-soak20-confined-intel`, `iud-f3-giveup`, `iud-f3-dma-fault`, `iud-f3-dma-fault-intel`, `iud-f3-irq-timeout`, `iud-security-smoke`, `iud-security-confined`, `iud-security-confined-intel`.
- **Isolated Userland Drivers (IUDs), `driverd` and the Sx device surface (F2):** `SXN_SYS_DEVICE_CLAIM`..`POLICY`,
  kernel teardown on handle close (with PCIe/AF FLR when advertised), MSI-X BAR page exclusion and host-capability
  config-write filtering (`pci-rules-test`), non-blocking NIC proxy (`nic::unbind`), SDF user host, and `/system/driverd.sxe`
  launching `/system/iud_rtl8139.sxe` (confined when optional IOMMU is enabled, or unconfined). Scenarios `iud-rtl8139-*`.
- **Savan Driver Framework (SDF) C API, kernel host and test host (F1):** freestanding C driver headers (`include/sdf/`),
  the TKD kernel host (`kernel/sdf_host.cpp`) over D3/D4, and the CTest test host (`sdf-rtl8139-test`). The RTL8139 is
  rewritten as the first SDF driver (`drivers/rtl8139/rtl8139_sdf.c`) and legacy `kernel/rtl8139.cpp` is removed.
- **Common bus-DMA and asynchronous I/O request contracts (`dma::`, `io::`, D4):** drivers allocate and map DMA buffers
  with address/alignment/boundary constraints, optional per-device IOMMU IOVA domains, and failed-quiesce retention (RTL8139
  and AC'97 migrated); `io::Queue` tracks `Holder::request`/`callback` references with strictly-once completion and draining stops (`lifecycle::request_stop_wait`). Scenarios `dma-io-smoke`, `dma-io-iommu`, `dma-io-iommu-intel`, `lifecycle-ac97`.
- **Win32 WF4 drive, file, number, INI, registry, and `shlwapi` APIs (`SXW_ABI_VERSION` 13, `wf4.exe`):** adds
  `GetDriveTypeW`, `GetDiskFreeSpaceExW`, `FindFirstFileExW`, `CompareFileTime`, `CopyFileExW`/`CopyFileW`, `SetFileAttributesW`,
  `GetNumberFormatW`, `WritePrivateProfileStringW`, `IsLFNDriveW` (`#42`), `IsNetDrive` (`#66`), `RegOpenKeyW`/`RegEnumKeyW`, and `StrCpyNW`/`StrRChrW`.
- **Win32 MDI frame, bar helpers, and WF3 controls (`mdi.exe`):** adds `MDICLIENT`, `DefFrameProcW`, `DefMDIChildProcW`,
  `TranslateMDISysAccel`, `CreateToolbarEx`, `CreateStatusWindowW`, `MenuHelp` (`#2`), `GetEffectiveClientRect` (`#4`),
  `GetLayout`, `DrawFrameControl`, `wvsprintfW`, multi-select/multi-column `ListBox`, and `RegEnumKey*` returning `ERROR_NO_MORE_ITEMS` until WF4.
- **Win32 x86 `Winfile.exe` v10.4.0.0 loads all 367 imports and reaches its first window call (WF2):** adds
  `@ORDINAL` exports to `declared.py`, `version.dll` and `oleaut32.dll`, the 10 pre-window Win32 functions,
  `win32-harness --relocate`, and `win32-winfile-test` (via `SAVANXP_WIN32_WINFILE`, fetched by SHA-256 in CI).
- **Win32 programs built with Visual Studio 2015 or later find their C runtime:** SSW's own `ucrtbase.dll`,
  `vcruntime140.dll` and `msvcp140.dll`, the `api-ms-win-crt-*` names resolved by the loader, and SEH4
  (`_except_handler4_common`). No redistributable needed; the `ucrt.exe` fixture. See [`WIN32.md`](docs/userland/WIN32.md#the-c-runtimes).
- **Linux `execve` runs `#!` scripts, and the pinned yt-dlp downloads from xterm.** Scripts work as on Linux
  (one argument, five levels deep, then `-ELOOP`); `profile.sh setup-ytdlp` stages yt-dlp and `linux-ytdlp`
  checks it. See [`LINUX_YTDLP_PROFILE.md`](docs/userland/LINUX_YTDLP_PROFILE.md).
- **The system has a `/dev/null`**, which takes every write and reads as the end of the file; Linux programs
  reach it at the same name, so a shell's `2>/dev/null` works from xterm. Asserted by `nativetest` and `linux-tools`.
- **Linux `getrlimit`, `setrlimit` and `prlimit64`** report SavanXP's fixed limits (256 descriptors, a 1 MiB stack,
  no core files) and accept only the values in force. Python's `subprocess` child reads them; the `limits` fixture.
- **`vfork` lends the address space instead of copying it**, for Linux programs (call 58) and POSIX
  (`vfork`, `SAVANXP_SYS_VFORK`, SDK 2.1): the parent waits until the child calls `execve` or ends.
  A process with other threads gets a `fork`. Asserted by the Linux `vfork` fixture and `vforktest`.
- **POSIX `lseek` and the `stat` family carry 64-bit offsets and sizes (SDK 2.1).** `struct stat`'s `st_size` is an
  `off_t`, filled by the new `SAVANXP_SYS_STAT64`/`FSTAT64` (`savanxp_stat64`, `savanxp_fstat64`); the older `STAT` and
  `STAT_EX` answer `EOVERFLOW` for a file past 4 GiB - 1. Programs already installed keep working.
- **`sxfs-cli` reads and writes SxFS v3 images.** `sxfs-cli create --v3` formats one; `info`, `apply` (with new
  `symlink`, `symlink-if-free` and `link` operations), `extract`, `rm`, `check` and `recover` detect a v3 image and work on it alike.
  See [`docs/fs/LIBSXFS3.md`](docs/fs/LIBSXFS3.md).
- **SxFS v3 volumes mount read-only and writable, the root included** (`sxfs3` driver; "SxFS v3" in Disk Management):
  power-cut recovery, files past 4 GiB, unlinked files kept while open, hard links as one file under every name.
  Scenarios `sxfs3-smoke`, `sxfs3-cut-smoke`. See [`docs/fs/SXFS3_DRIVER.md`](docs/fs/SXFS3_DRIVER.md).
- **`./build.sh migrate-disk` moves `build/disk.img` from SxFS v2 to v3** (`sxfs-cli migrate`, `tools/migrate_disk.py`):
  a verified candidate replaces the image, the original stays as `disk.img.v2-backup`, and `./build.sh rollback-disk`
  restores it. `fscheck` reports on a v3 root. See [`docs/fs/SXFS_MIGRATION.md`](docs/fs/SXFS_MIGRATION.md).
- **Symbolic links on SxFS v3, followed by every path lookup:** SUN's `sxn_make_link`, `sxn_read_link`, `sxn_query_link`;
  POSIX's `symlink`, `readlink` and a real `lstat` (SDK 2.1); Linux's `symlink`, `readlink`, `lstat`, `DT_LNK` and `rename`.
  Loops end in `ELOOP`. See [`docs/kernel/FILESYSTEMS.md`](docs/kernel/FILESYSTEMS.md#symbolic-links).
- **A file's modification time can be set:** SUN's `sxn_set_file_time` and POSIX's `futimens` and `utimensat` (SDK 2.1),
  on SxFS v2, v3 and FAT. Copies made by the desktop, Files and `cp` now keep their source's modification time.
- **Reads and writes at a position that leave a handle's offset alone:** SUN's `sxn_read_at` and `sxn_write_at`, POSIX's
  `pread` and `pwrite` (SDK 2.1), Linux's `pread64`, `pwrite64` and `pwritev2`; `-ESPIPE` on a pipe, socket or device. See
  [`docs/kernel/KERNEL_NATIVE_API.md`](docs/kernel/KERNEL_NATIVE_API.md#slice-38-reading-and-writing-at-a-position).
- **BusyBox's applets run by name in the Linux guest tree** (`ls`, not `busybox ls`): symbolic links made by
  `tools/linux_applets.py` on SxFS v3, which `tools/sxfs_sync.py` now installs without replacing a real file.
- **Linux programs can create a file exclusively with `O_CREAT | O_EXCL`:** `-EEXIST` when the name exists, a directory
  or a dangling link included, where SSLX refused the flag with `-EINVAL`.
- **The kernel checks the order and ownership of its spinlocks:** every spinlock has a rank, taking one out of order
  panics with `lock order: X taken while holding Y`, and missing required locks panic with `lock ownership: X not held`.
  Scenario `panic-lock-order` (`POWER_IOC_PANIC_LOCK_ORDER`, SDK 2.1; `panictest --lock-order`). See `include/kernel/lock_rank.hpp`.
- **`tools/kvm_suite.sh` runs CI's QEMU scenarios, the desktop, both file systems, the panics, `smp-tlb-wait`,
  `pthread-test` and `smp-stress` under KVM** on two and four cores, with one `PASS`, `FAIL` or `NO BOOT` line each.
  See [`docs/build/DEVELOPING.md`](docs/build/DEVELOPING.md).
- **Scheduler lock, timer leaf lock, first BKL-free syscalls and multi-core concurrency tests (SMP slice 5.4b):**
  `SXN_SYS_CLOCK`, `SXN_SYS_THREAD_ID`, `SXN_SYS_SET_THREAD_BASE`, `SXN_SYS_WAKE_ADDRESS` and POSIX `getpid`/`uptime_ms`/
  `monotonic_ns` now run without taking the big kernel lock (`smp-stats:` reports `unlocked=` and `sched-lock`). Adds
  multi-threaded TSan host test `spinlock-concurrency-test` and SUN race stress scenario `smp-stress`. See
  [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **Per-volume filesystem gates, FatFs `FF_FS_REENTRANT` and VFS per-node cache pinning (SMP slice 5.6b):**
  Replaces SxFS v2's pause-less `MutationGuard` spinloop and SxFS v3's non-atomic `Call` busy check with per-volume
  `fs::VolumeGate`, enables FatFs `FF_FS_REENTRANT = 1`, and adds atomic VFS per-node pinning (`vfs::ScopedPin`) so
  `vfs::trim()` never evicts active nodes (verified by `sxfs3-vfs-test`, TSan `spinlock-concurrency-test`,
  `fat-*-test` and `diskmgmt-smoke`). See [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **`fork` copies address-space pages and private sections outside the big kernel lock (SMP slice 5.8):**
  Adds interruptible BKL-free execution (`smp::run_interruptible_without_kernel_lock`, `smp::interrupt_window`),
  copies private user pages and non-shared sections in 16-page batches with cross-core kill/`exec` abort checks,
  and marks POSIX/Linux `fork`/`vfork` storage-free (`smptest` adds 4 MiB fork isolation and mid-fork kill checks).
  See [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **Network/NIC lock, BKL-free socket syscalls and lock-free NIC IRQs (SMP slice 5.7c):**
  Adds `Rank::net` (`smp-stats: net-lock`) and leaf `Rank::ioapic`, moving `rtl8139`/`rtl8168` IRQs, SUN socket
  syscalls (`SOCKET_CREATE`..`RECVFROM`, `READ`/`WRITE`/`CLOSE`), POSIX `SOCKET`/`BIND`/`SETSOCKOPT`/non-blocking
  socket I/O/`POLL`/`CLOSE` and `/dev/net0` query ioctls off the big kernel lock while keeping USB RNDIS on the BKL
  (`smp-stress` phase 12). See [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **Audio/input locks, BKL-free `/dev/audio0` & input syscalls, and lock-free GPU/PS/2 IRQs (SMP slice 5.7b):**
  Adds `Rank::audio` (`smp-stats: audio-lock`), `Rank::input` (`smp-stats: input-lock`), and per-vector BKL-free IRQ
  dispatch (`smp-stats: unlocked_irq=`), moving `virtio_gpu` MSI-X/INTx and PS/2 IRQ1/IRQ12 plus SUN/POSIX `/dev/audio0`,
  `/dev/input0`, `/dev/mouse0`, `/dev/keyboard` and `/dev/pointer` operations off the big kernel lock (`smp-stress` phase 11).
  See [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **Display/GPU lock, BKL-free `/dev/gpu0` control and fast POSIX `poll` (SMP slice 5.7a):**
  Adds `Rank::gpu` (`smp-stats: gpu-lock`) to serialize `display::`/`fb_gpu`/`virtio_gpu`, unlocks SUN
  `SXN_SYS_DEVICE_CONTROL` and POSIX `SAVANXP_SYS_IOCTL` on `/dev/gpu0` (frame, query, cursor and 3D ioctls), SUN
  `SXN_SYS_GFX_INFO`, and ready/non-blocking POSIX `SAVANXP_SYS_POLL` on pipes/files/waitables, and skips unnecessary
  input/net polling in `poll` (`spin` BKL `held` 65–68% → 8–13% VGA, 51–55% → 9–11% virtio; `smp-stress` phase 10).
  See [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **Block/RTC locks, non-spinning storage owner gate and BKL-free file/clock syscalls (SMP slice 5.6a):**
  Adds `Rank::block` (`smp-stats: block-lock`), `Rank::rtc`, and a non-spinning storage ownership gate so SUN and POSIX
  file I/O, path/metadata mutations (`WRITE_FILE`, `DELETE_PATH`, `RENAME`, `MKDIR`, `STAT*`, `READ`/`WRITE`/`PREAD`/
  `PWRITE`, `UNLINK`, etc.) and `SXN_SYS_SYSTEM_TIME*` run without taking the big kernel lock (`sxfs3-smoke` BKL
  `held` 40–48% → 7%, `wait` 20–27% → 0%). Adds `smp-stress` phase 9 and storage-gate host tests. See
  [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **Per-process handle tables, per-object/pipe/address-space/TLB locks and BKL-free object/section syscalls (SMP slice 5.5/5.5b):**
  SUN and POSIX `EVENT_SET`/`EVENT_RESET`/`WAIT_ONE`/`WAIT_MANY`, pipe `READ`/`WRITE`, anonymous `SECTION_CREATE`/
  `MAP_VIEW`/`MAP_VIEW_AT`/`UNMAP_VIEW`/`PROTECT_VIEW`, non-file `CLOSE`, SUN `WAIT_ADDRESS` and POSIX
  `SEMAPHORE_RELEASE` run without the big kernel lock (`smp-stats:` adds `handle-lock`, `pipe-lock`, `obj-pool-lock`,
  `space-lock`, `tlb-lock`). Adds lock-hierarchy TSan tests and `smp-stress` phases 7–8. See
  [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md#the-slices).
- **Unmapping kernel pages waits for every other core still inside the kernel with an older TLB** (cores in ring 3,
  asleep, spinning for a lock or waiting for a device do not count), and each entry syncs its TLB at the door. Boot
  self-test line `smp: TLB wait ok`, scenario `smp-tlb-wait`. See [`SMP_ROADMAP.md`](docs/roadmaps/open/SMP_ROADMAP.md), slice 5.4.
- **POSIX programs resolve host names: `getaddrinfo`, `gethostbyname` and `<netdb.h>` (SDK 2.1).** IPv4, numeric
  services, `localhost` without a question, the system DNS server or `SAVANXP_DNS_SERVER`; same wire module as SUN's
  `sxndns`. The Xash3D port resolves names through it. Scenario `posix-dns`. See `docs/net/NETWORKING.md`.
- **A stop asked for from outside a driver is refused while the device is in use:** the inventory counts each PCI
  function's holders (handles, class sessions, requests, callbacks; `inventory::pci_reference`), every class core holds
  the devices it keeps, and `lifecycle::request_stop` refuses with `stop refused`. `lifecycle-selftest` checks both. The
  device snapshot ends in the counts (`sxn_device_info` v2, POSIX's too, SDK 2.1) and Device Manager shows **In use**.
  See [`docs/kernel/DRIVER_LIFECYCLE.md`](docs/kernel/DRIVER_LIFECYCLE.md#references).
- **A device that failed to quiesce can be recovered:** `lifecycle::request_recover` resets it with its driver's
  strongest reset, proves it quiet, gives everything back and starts it anew, refused while the device is held. Every
  driver on the start/stop contracts has it; `lifecycle-selftest` drives a failed stop through it
  (`lifecycle::inject_quiesce_failure`). See [`docs/kernel/DRIVER_LIFECYCLE.md`](docs/kernel/DRIVER_LIFECYCLE.md#recover).
- **The boot log reports the framebuffer's real memory type:** a `framebuffer: cache` line gives the PAT entry of every
  page, the MTRR type of its physical range and the effective type, and says whether every AP has the same PAT and
  MTRRs; `fb_gpu:` audits the view it writes through. FB2a of [FRAMEBUFFER_ROADMAP.md](docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md).
- **Ports install to a USB drive the way `update-disk` updates it:** `./build.sh install-port PORT --device DISK`
  (or `--image IMAGE`, options for the port after `--`). `SAVANXP_DISK_IMAGE` now also takes the whole disk or image
  `prepare-disk` made and writes its SxFS root. See [`BUILD_CMAKE.md`](docs/build/BUILD_CMAKE.md#installing-ports-to-a-personal-volume).

### Changed

- **The Start menu's `Programs` entry now cascades two levels (`Programs ▸ <Group> ▸ <Program>`):**
  groups appear as folder rows with arrows that open a level-2 cascade on hover (400 ms) or click, flipping left when
  near the screen edge, and `SAVANXP_WM_MAX_OWNED_WINDOWS` rises from 4 to 8 so each layer and cascade context menu has
  its own window id. See [`START_MENU.md`](docs/desktop/START_MENU.md) and [`SYSTEM_LIMITS_ROADMAP.md`](docs/roadmaps/open/SYSTEM_LIMITS_ROADMAP.md).

- **Stage 1 CI (`.github/workflows/ci.yml`) adds `net-smoke`, `udp-smoke`, `power-smoke`, `sxfs3-smoke`,
  `win32-hello`, and `linux-hello`:** covers networking, power-off/writeback, SxFS v3, Win32, and Linux on every push
  (~8m 35s added under TCG).
- **Host C/C++ tests enable ASan+UBSan and `-UNDEBUG`, and `./build.sh test` runs CTest in parallel:** catches
  leaks, UAF, OOB and UB across `savanxp_tests` (`spinlock-concurrency-test` stays on TSan); `fdtest` now runs inside
  `smoke`, and `udp-smoke` exercises `udptest`.
- **SxFS v3 truncating rewrites commit once and file copies commit 16× less often (SMP phase 5.1):**
  `sxfs3_replace()` (`libsxfs3`, wired into `kernel/sxfs3.cpp:write()`) folds truncate + write into one atomic
  transaction (2 flushes instead of 4), and `FILE_COPY_BUFFER_SIZE` + `kFileWriteChunk` are raised to 256 KiB
  to match `kWritePiece` (4 MiB copy: 256 → 16 commits). See [`SXFS_ROADMAP.md`](docs/roadmaps/open/SXFS_ROADMAP.md#where-the-remaining-cost-is).
- **FAT writes queue through the block writeback cache instead of draining the whole queue per sector (K-6):**
  `fat_diskio.cpp` now calls `block::write_cached()` and `block::flush()` for normal I/O and `CTRL_SYNC`, leaving
  `block::sync()` for explicit `fat::sync()` and unmount ([`FAT_ROADMAP.md`](docs/roadmaps/open/FAT_ROADMAP.md)).
- **`rtl8168` now acquires its IPv4 address, gateway and DNS server through DHCP** with RFC 768 UDP checksums, Option 61,
  broadcast DF=0, `siaddr`/OFFER-option fallbacks, a 6 s autoneg wait, bounded `net: DHCP pending` diagnostics, single
  `rtl8168: link up` logging and `netinfo` stats on `NET_IOC_UP` failure. See [`docs/net/NETWORKING.md`](docs/net/NETWORKING.md#usb-tethering).
- **The Linux Python profile pins Python 3.14.11-r0**, with `sqlite-libs` 3.54.1-r1 and `libffi` 3.8.3-r0:
  Alpine's mirror dropped 3.14.10-r2, so `profile.sh setup` and `setup-python` failed with a 404.
- **A clang or lld update rebuilds the Linux fixtures** and no longer fails `linux-fixture-hash-test` by
  itself: their hashes leave out `.comment`, where the tools write their version.
- **`./build.sh update-disk` shows progress:** reading and writing the SxFS root
  and the EFI partition draw a bar with the percentage, the MiB done and the
  rate, only on a terminal.
- **Doom keeps any decimal value in its configuration files.** `default.cfg` and
  `doomgenericdoom.cfg` are read and written with the C library (`sscanf`, `%f`,
  `atof`) instead of a table that only knew 0, 0.5, 1 and 2.
- **The smokes and `shoot.sh` write QEMU's serial log to `/dev/shm` while the machine runs** and move it back to
  `build/smoke-logs/` (or the shoot's directory) when it stops. `SAVANXP_SERIAL_IN_PLACE=1` keeps the old behavior
  ([DEVELOPING.md](docs/build/DEVELOPING.md#running-in-qemu)).
- **New volumes are SxFS v3:** `build/disk.img` when the build creates it, an installation's root, Disk Management's
  Format (v2 only below 16 MiB), and the LiveCD's volume when the image it comes from is v3. An existing image keeps
  its format until it is migrated.
- **A seek, size or write past what a file's volume can store is refused, in SUN and POSIX alike:** `EINVAL` for a
  seek, `EFBIG` for a size or a write (`fs::Driver::max_file_size`; 4 GiB - 1 on SxFS v2 and FAT, where an offset past
  it used to wrap modulo 2^32).
- **`ports/xash3d/build.sh --valve` installs Half-Life's sounds loose on an SxFS v3 image** and removes the
  `savanxp-sounds.pak` an earlier install left; a v2 image still gets the PAK, for lack of inodes.
- **The ATA, AHCI, NVMe and HD Audio (azalia) drivers start and stop on the driver lifecycle contracts, one controller
  at a time** (`lifecycle-selftest=ata`, `=ahci`, `=nvme`, `=azalia`; scenarios `lifecycle-ata`, `lifecycle-ahci`,
  `lifecycle-nvme`, `lifecycle-azalia`, `lifecycle-azalia-multi`). An NVMe stop is a normal shutdown. An HD Audio
  controller with no analog codec now gives its command rings back. A smoke scenario can name its disk controller
  (`disk_bus`), and `SAVANXP_DISK_BUS=pci-ide` puts the disk on QEMU's PIIX3 PCI IDE function.
  See [`docs/kernel/DRIVER_LIFECYCLE.md`](docs/kernel/DRIVER_LIFECYCLE.md#drivers-on-the-contracts).
- **The four USB host controller drivers (xHCI, EHCI, UHCI, OHCI) start and stop on the driver lifecycle contracts,
  one controller at a time** (`lifecycle-selftest=xhci`, `=ehci`, `=uhci`, `=ohci`; scenarios `lifecycle-xhci`,
  `lifecycle-ehci`, `lifecycle-ehci-ohci`, `lifecycle-uhci`, `lifecycle-ohci`). A stopped EHCI hands every port back
  to its companions; an xHCI whose start fails now gives back the memory it allocated.
  See [`docs/kernel/DRIVER_LIFECYCLE.md`](docs/kernel/DRIVER_LIFECYCLE.md#usb-host-controllers).

### Fixed

- **`win32-harness` now checks mode write bits (`0222`) alongside `access(W_OK)`** so read-only (`0444`) files are
  still reported as `FILE_ATTRIBUTE_READONLY` when running as `root` in CI containers (`wf4.exe`).
- **`filesapp-smoke` selftests now match `/system/assoc.ini` and the 256 KiB copy chunk:** the association selftest
  expects 11 actions across 6 slots (including `.gif` and `edit:.gif`), and `filesapp_copy_engine_selftest` cancels a
  temporary `FILE_COPY_BUFFER_SIZE + 4096` file so the first step stops halfway.
- **`windowd`, `compositord` and storage-free native syscalls no longer park behind disk or USB I/O:**
  `SXN_SYS_PROCESS_QUERY`, `SXN_SYS_PIPE_SEND_HANDLE`/`RECEIVE_HANDLE`, port/section/view/thread/info/log/random
  calls and `SXN_SYS_DUPLICATE` on non-file handles now join `native_call_avoids_storage()`.
- **Win32 registry edits are now flushed once on idle (2 s) and on process exit** instead of rewriting and syncing
  `win32.reg` on every `RegCreateKeyEx`/`RegSetValueEx` call, eliminating hundreds of synchronous USB flushes when
  closing apps like WordPad.
- **`console::printf` now formats `%lld`, `%lli`, `%ld` and `%li` signed integers** instead of leaving them unconsumed
  and shifting later arguments, fixing `azalia: late writer` output (`queued=` and `fifo=`).

- **Win32 SafeSEH validation accepts MSVC 14+ images with a `0x40`-byte `LOAD_CONFIG` data directory:**
  `pe_allows_seh_handler()` checks the struct's own `Size` field against the mapped image instead of rejecting
  `DataDirectory[PE_DIR_LOAD_CONFIG].Size < 72` (`win32-pe-test`).
- **POSIX `setvbuf` honors `_IONBF` and `_IOLBF` and `fflush(NULL)` flushes all writable streams (audit M7, M13):**
  unbuffered streams write directly, line-buffered streams flush on `'\n'`, and `fflush(NULL)` flushes every open
  writable stream while attempting the rest on error (`posix-runtime-test`).
- **Integer wrap-around guards in `kernel/elf.cpp`:** native `PT_INTERP` bounds use `range_within()`, and `PT_PHDR`
  and `ET_DYN` entry-point checks reject `uint64_t` overflow when adding `load_bias` (`elf-loader-test`).
- **Integer overflow and overlapping memory-map counting bugs in `kernel/heap.cpp` and `kernel/physical_memory.cpp`:**
  overflow-checked alignment/arena/page-count arithmetic prevents wrap-around allocations, and `total_page_count()` sums
  merged regions so overlapping firmware entries are not double-counted (`heap-test`, `physical-memory-test`).
- **`tools/run_smoke.py` no longer ignores post-PASS failures during the settle window:** failure tokens, unexpected
  kernel panics (outside `panic-*` scenarios) and non-zero QEMU exits after the success token now fail the scenario
  (`run-smoke-verdict-test`).
- **Undefined behavior caught by UBSan in console tab-completion and the POSIX audio mixer:** `system/console/complete.c`
  parenthesizes `typed + (slash + 1)` so `slash == -1` does not form `typed[-1]`, and `audio.c` replaces a negative
  signed left shift with `* 256`.
- **Self-reaping processes no longer free their active kernel stack or live `%cr3` PML4 while still executing on them:**
  `release_process_resources()` retires the active stack until the core switches away and `vm::destroy_address_space()`
  loads the kernel PML4 first, preventing concurrent BKL-free allocations from zeroing a live stack (`smp-stress` phase 13).
- **`sessiond` no longer restarts `compositord` while shutting down:** its main loop now checks `g_ending` before
  treating an empty `waitpid` (`-ECHILD`) as a dead session.
- **BSP timer tick no longer polls `virtio-rng` at 1000 Hz or stalls behind overdue writeback on busy SMP cores (K-3):**
  `random::tick()` polls `virtio_rng::poll()` only when the entropy pool needs seed bits (cutting `random::tick` from
  17–19 µs to 0.0–0.2 µs/tick), APs leaving unlocked storage syscalls step overdue writeback BKL-free
  (`block::writeback_overdue()`), and `schedule_timer_tick()` never preempts non-idle threads inside `smp::interrupt_window()`.
- **Setting the date in local RTC mode refuses a UTC year outside 2000..2099:** `rtc::valid_time`
  checks the UTC year before applying `rtc_offset`, so `sxn_set_system_time(4102444800)` returns
  `-EINVAL` even with `rtc_offset=-10800` instead of shifting 2100 into 2099. Host test `rtc-test`.
- **Polling-only `virtio-rng` no longer causes a level-triggered INTx storm when sharing a PCI GSI:** `virtio-rng`
  keeps PCI `InterruptDisable` set, clears any latched ISR bit and sets `VRING_AVAIL_F_NO_INTERRUPT` on its request
  queue (preventing a ~100 kHz GSI 11 storm under AMD-Vi alongside `iud_rtl8139`).
- **A directory of any size on an SxFS v3 volume lists and looks up without filling the node pool (`ENOSPC`) or holding
  the kernel lock for its whole contents:** a lookup publishes one name and a listing none (`fs::Driver::lookup`,
  `read_directory`, `file_id`; VFS-C slice 7), and the cache gives back single entries. Linux `st_ino` and `d_ino` are the
  file's own stable number. See [`docs/kernel/FILESYSTEMS.md`](docs/kernel/FILESYSTEMS.md#capacity).
- **Memory freed in scattered pages is no longer lost** once the page allocator's table of free runs (2048) is
  full: such pages go on a spill list and are handed out again. A yt-dlp download lost about 100 MiB to it.
  `physical-memory-test` covers it.
- **Starting a dynamic program no longer overruns the 32 KiB kernel stack and corrupts the kernel heap:** `execve`
  keeps its two 8 KiB address-space records on the heap, which crashed the kernel some minutes after yt-dlp ran.
- **A Linux program reading a pipe now sees its end once every writer is gone:** `pipe` and `pipe2` kept one
  reference of their own to each end, so `a | b` from a shell never finished. `linux-tools` runs one now.
- **A system installed on a USB stick no longer freezes every core while it accesses its disk (K-9):** stick reads,
  writes and flushes all wait without the kernel lock (`DeviceOps::unlocked_reads`, `DeviceOps::unlocked_writes`)
  while writes remain written through. See [`docs/kernel/BLOCK_WRITEBACK.md`](docs/kernel/BLOCK_WRITEBACK.md#usb-sticks).
- **Parked storage callers take fair round-robin turns instead of being starved by a looping reader (K-2):**
  `wake_storage_waiters()` wakes one parked `WaitReason::storage` thread per slot cursor and reserves the next
  turn (bounded by a 2-tick deadline and cleared on exit/kill). Asserted by `nativetest`.
- **`./build.sh iso` works again on a development image that carries Half-Life
  data.** The LiveCD leaves out the paths in `SAVANXP_ISO_EXCLUDE` (default
  `games/xash3d/valve`), and a volume that does not fit names its largest folders.
- **AHCI finds a disk on a port the firmware left spun down:** each port is spun up and its signature taken with FIS
  receive on (AHCI 1.3.1, 10.1.2), instead of trusting the link and `PxSIG` the firmware left behind.

- **`time()`, `gettimeofday()` and `CLOCK_REALTIME` read one clock, in POSIX and SUN programs alike:** the C library
  carried its own copy of the date, up to a second behind `time()`, so a later reading could give an earlier second.
  They now read the kernel's date with its nanoseconds, the new `SXN_SYS_SYSTEM_TIME_NS` (`sxn_system_time_ns`, SDK 2.1).

- **A Win32 program that keeps its window when closed can be closed again:** a `WM_CLOSE` handled without
  `DestroyWindow` is reported to the window manager (`SXW_SVC_WINDOW_CLOSE_DECLINED`), so the window is not
  marked "not responding", the next click on the X reaches the program, and a session end is cancelled.
- **A program that turned a close down answers the next one even when it comes at once:** `windowd` numbers each
  close request (`close.request` in the surface header, `sxnwm_close_request`, `gfx_close_request`), and the
  `on_close` frames answer each number once. A shutdown asked again right after a cancelled one used to leave
  the program "not responding".
- **`ports/tinycc/build.sh` builds again.** Its `-run` support included `abi/savanxp_abi.h`, whose
  `storage_snapshot` field `total_bytes` TinyCC's own `tcc.h` defines as a macro.
- **A file opened for appending is written at its end by every write, not only where the end was at open:** POSIX
  `O_APPEND` (also in `fcntl` `F_GETFL`/`F_SETFL`), Linux `O_APPEND` (refused by SSLX until now) and SUN's new
  `SXN_FILE_APPEND`. Two appenders no longer overwrite each other, and a read through the handle starts at 0.
- **A Linux program's signal handler runs before the call that a child's exit woke returns.** A parent waiting in
  `wait4` sometimes got its child before its SIGCHLD handler had run: a thread resumed by another's exit, or by an idle
  core's reschedule, reached user mode without its pending signals delivered (`linux-hello`'s `signals` case).
- **A fast writer no longer freezes every core while the writeback queue drains.** Past 4 MiB queued, calls that may
  reach storage park at the system call door until it is under 2 MiB, instead of the writer draining it under the
  kernel lock; on an SxFS v3 root a 4 MB `cp` held it 95-135 ms at a time ([BLOCK_WRITEBACK.md](docs/kernel/BLOCK_WRITEBACK.md#draining)).
- **`smp-stats:` names a native call made by a POSIX or Linux process as `native#N`.** It printed as that subsystem's
  own call with the same low bits: `SXN_SYS_WRITE_IF_UNCHANGED` from `cp` showed as `posix#86`, POSIX's `READLINK`.
- **`SAVANXP_SYS_PROC_INFO`, `SXN_SYS_SET_THREAD_BASE` and `SXN_SYS_SET_NONBLOCKING` no longer wait while a read owns
  the disk.** They never reach storage, and `audiod` lost up to milliseconds parked behind a busy reader.
- **Serial output reaches the UART without the kernel lock held.** An idle core sends each batch, and the BSP's tick
  only when the queue has waited 20 ticks, so a slow port exit no longer stalls every core from the tick
  ([SYSTEM_LOG.md](docs/kernel/SYSTEM_LOG.md#the-serial-port)).
- **The timer tick no longer reads the HDA controller while audio plays.** `azalia::poll` read every stream's registers
  each tick with the kernel lock held (50 µs a tick under KVM, sometimes 12-15 ms); writes and capture reads poll it
  now, and the tick only polls a stream left alone for 32 ms ([AZALIA.md](docs/kernel/AZALIA.md#dma-and-timing)).
- **No stale pixels on the double-buffered framebuffer after a surface change.** After a full copy forced by a new
  surface, a `PRESENT_REGION` or a failed present, the next partial present on `fb_gpu` could flip to a buffer with
  old pixels outside its damage. FB3 of [FRAMEBUFFER_ROADMAP.md](docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md).
- **A BGR firmware framebuffer shows correct colours.** The console, the splash, the power-off screen and `fb_gpu`
  convert from XRGB as they write, instead of booting with red and blue swapped; the boot log's warning is gone.
  FB5a of [FRAMEBUFFER_ROADMAP.md](docs/roadmaps/open/FRAMEBUFFER_ROADMAP.md).

## Previous versions

- [0.4.4](docs/changelog/v0.4.4.md) — 2026-12-10
- [0.4.3](docs/changelog/v0.4.3.md) — 2026-11-17
- [0.4.2](docs/changelog/v0.4.2.md) — 2026-11-06
- [0.4.1](docs/changelog/v0.4.1.md) — 2026-10-23
- [0.4.0](docs/changelog/v0.4.0.md) — 2026-10-08
- [0.3.4](docs/changelog/v0.3.4.md) — 2026-08-28
- [0.3.3](docs/changelog/v0.3.3.md) — 2026-07-09
- [0.3.2](docs/changelog/v0.3.2.md) — 2026-07-03
- [0.3.1](docs/changelog/v0.3.1.md) — 2026-07-02
- [0.3.0](docs/changelog/v0.3.0.md) — 2026-06-18
- [0.2.2](docs/changelog/v0.2.2.md) — 2026-04-01
- [0.2.1](docs/changelog/v0.2.1.md) — 2026-03-30
- [0.2.0](docs/changelog/v0.2.0.md) — 2026-03-22
- [0.1.4](docs/changelog/v0.1.4.md) — 2026-03-19
- [0.1.3](docs/changelog/v0.1.3.md) — 2026-03-17
- [0.1.2](docs/changelog/v0.1.2.md) — 2026-03-14
- [0.1.1](docs/changelog/v0.1.1.md) — 2026-03-10
- [0.1.0](docs/changelog/v0.1.0.md) — 2026-03-08
