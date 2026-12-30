# SavanXP documentation

Design documents, decisions, and specifications. `README.md` at the repository
root covers how to build and run; this directory explains how the system is put
together and why.

Anything that has to stay true for the future of the OS lives here, not in a
changelog entry. See the rules in [`AGENTS.md`](../AGENTS.md).

## Audits — `audits/`

- [`AUDIT_REPORT.md`](audits/AUDIT_REPORT.md) — the independent integrity audit,
  its findings, and the fixes and regression checks for file and image preservation.
- [`BKL_AUDIT.md`](audits/BKL_AUDIT.md) — the 2026-12-29 audit of the big
  kernel lock in code and documentation (with its read-only second pass and the
  2026-12-30 resolution note covering `90f00ec7` and slices 5.5b–5.8): what ran
  without it, what held it, the KVM measurements, the `native-test` diagnosis,
  and the stale claims corrected.

## Build — `build/`

- [`DEVELOPING.md`](build/DEVELOPING.md) — the developer guide that used to be
  the root README: requirements, `build.sh` commands, the QEMU machines, booting
  a USB stick, external apps, persistence and the layout of the tree.
- [`BUILD_CMAKE.md`](build/BUILD_CMAKE.md) — the native Bash/CMake build graph, tools,
  targets, external applications, version and build number, and persistent-image rules.
- [`BUILD_LINUX.md`](build/BUILD_LINUX.md) — host packages, QEMU setup, official
  ports, smoke tests, KVM configuration, and the GitHub Actions CI.
- [`RELEASING.md`](build/RELEASING.md) — closing a version: release commit, the
  release ISO in its own output root, the checks before publishing, tag, assets,
  release notes and the GitHub release.

## Changelog — `changelog/`

- [`vX.Y.Z.md`](changelog/) — the notes of each released version, one file per
  version. [`CHANGELOG.md`](../CHANGELOG.md) holds only what is not released yet
  and lists these files; [`RELEASING.md`](build/RELEASING.md) moves a version here.

## Kernel — `kernel/`

- [`ARCH.md`](kernel/ARCH.md) — the architecture boundary: what lives in `arch/x86_64`
  and `include/arch/x86_64`, the named CPU operations drivers call instead of
  inline assembly, and what a second architecture would change.
- [`KERNEL_NATIVE_API.md`](kernel/KERNEL_NATIVE_API.md) — the NT-style kernel API:
  the native dispatcher boundary, the slice plan, and what stays invariant.
- [`KERNEL_SECURITY.md`](kernel/KERNEL_SECURITY.md) — the kernel trust boundary and
  audit record.
- [`USERS_AND_PERMISSIONS.md`](kernel/USERS_AND_PERMISSIONS.md) — the planned user model:
  one everyday account, NT-style elevation through a broker and a prompt `windowd`
  owns, owner/group/mode in the SxFS inode, and the phases to build it.
- [`USER_ADDRESS_SPACE.md`](kernel/USER_ADDRESS_SPACE.md) — the user half's layout
  (floor, image, views, stack, kernel boundary): why the floor is `0x10000`
  and why SDK programs load at `0x400000`.
- [`MEMORY_REGIONS.md`](kernel/MEMORY_REGIONS.md) — memory regions (S2a/S2b): the
  region list, first-touch pages, private file snapshots, protection, map, unmap, remap and the program break,
  and freeing pages another core may still reach; the physical page allocator and its spill list.
- [`SECTIONS.md`](kernel/SECTIONS.md) — section objects and views: the grant model,
  execution as a view permission, W^X, the view and section budgets, and where
  shared library images belong.
- [`SHARED_LIBRARIES.md`](kernel/SHARED_LIBRARIES.md) — the shared-library subsystem: what
  is built and measured, the decisions and the bugs behind them, and the remaining
  work as ordered phases with the dependencies between them.
- [`SYSTEM_LOG.md`](kernel/SYSTEM_LOG.md) — the system log: the ring of lines sent
  to the serial port, who each line is attributed to, and who may read it
  (`SXN_SYS_LOG_READ`).
- [`VIRTIO.md`](kernel/VIRTIO.md) — the virtio-pci transport and its MMIO rules.
- [`RANDOM.md`](kernel/RANDOM.md) — the kernel's CSPRNG: the BLAKE2s pool and
  ChaCha20 generator, which sources are credited (virtio-rng, RDSEED), why an
  unseeded machine refuses, and its SUN, POSIX and Linux faces.
- [`IOMMU.md`](kernel/IOMMU.md) — the IOMMU layer: reading the IVRS and DMAR at
  boot, the rules a table must pass, AMD-Vi with one identity domain behind the
  `iommu` boot option, per-device domains and isolation groups, interrupt
  remapping, how faults reach the log and the domain's owner, QEMU's quirks,
  the self-test, and what is still pending.
- [`FILESYSTEMS.md`](kernel/FILESYSTEMS.md) — the VFS, the `fs::` registry and
  what a filesystem driver provides: the system disk as the root, `/dev` and
  `/rescue` in memory and the `/disk` alias, the rescue system, how a request
  finds its driver, the rules the VFS enforces for all of them, and what still
  names SxFS.
- [`FILE_LOCKS.md`](kernel/FILE_LOCKS.md) — byte-range file locks: one table, the
  POSIX and SUN owner policies, where they are released, how a waiter is
  granted, `EDEADLK`, and the limits.
- [`INPUT.md`](kernel/INPUT.md) — the input layer: how drivers register, why
  registration order decides which keyboard and pointer win, and the keyboard
  core that turns set 1 key positions into keys, text and modifiers, and the
  pointer speed applied to relative mice.
- [`DEVICE_INVENTORY.md`](kernel/DEVICE_INVENTORY.md) — the hardware inventory:
  what is listed and what each instance hangs from, ids that are never reused,
  the states and their reasons, how drivers report what they took, who owns a
  function and the ranges claimed in it, recorded resources, and
  `SXN_SYS_DEVICE_SNAPSHOT`.
- [`DRIVER_LIFECYCLE.md`](kernel/DRIVER_LIFECYCLE.md) — a driver's start, quiesce
  and stop: what a failed start gives back, taking an interrupt handler back
  safely, failure injection, and the RTL8139 as the first driver written to it.
- [`USB_HOST_CONTROLLERS.md`](kernel/USB_HOST_CONTROLLERS.md) — xHCI, EHCI, UHCI and OHCI
  behind one controller table: start order, taking them from the firmware,
  EHCI's companion routing, each one's schedule, and what QEMU cannot test.
- [`AHCI.md`](kernel/AHCI.md) — the AHCI (SATA, DMA) disk driver: which QEMU port
  holds what, how a request runs, and what it measured against PIO.
- [`NVME.md`](kernel/NVME.md) — the NVMe disk driver ported from OpenBSD: why disks
  are read-only without `nvme-rw`, the polled bring-up, the shutdown notification
  and the limits (512-byte blocks, 2 TiB).
- [`POWER.md`](kernel/POWER.md) — power-off and reboot: who can ask for them,
  how `init`, `sessiond` and `windowd` end the session first (every window
  asked to close, "save changes?", a Cancel that cancels the shutdown), the
  kernel sequence (volumes synced and marked clean, writeback drained, drivers
  told, then ACPI), how `init` asks its services to stop
  (`SAVANXP_SERVICE_CONTROL_SHUTDOWN`), how the power button goes through
  `init` (and when it powers off at once, even from an interrupt), the
  "shutting down" and "safe to turn off" screens, and what is still missing
  next to an NT shutdown.
- [`BLOCK_WRITEBACK.md`](kernel/BLOCK_WRITEBACK.md) — deferred disk writes: the
  queue's contract, how it keeps write order, when it drains, and what durability
  it gives up.
- [`AZALIA.md`](kernel/AZALIA.md) — pinned OpenBSD analog HDA playback/capture port, source map,
  codec routing, DMA lifetime, controller recovery and verification boundaries.
- [`TIME.md`](kernel/TIME.md) — kernel clocks, virtualization, and diagnosis; plus the
  calendar date: the CMOS RTC, manual setting (`date`, `SET_REALTIME`), network
  sync (`ntpsync`, SNTP), and the taskbar clock with its calendar popup.

## Hardware targets — `hardware/`

- [`REAL_HARDWARE.md`](hardware/REAL_HARDWARE.md) — the targets and their status,
  what `master` requires of any machine, the instruction-set baseline rule, how the
  ISO boots on metal, the shared driver work packages (HW-1 to HW-15) and their
  order, and how to inventory a machine and record a run.
- [`RYZEN5_1600_VEGA56.md`](hardware/RYZEN5_1600_VEGA56.md) — the development host:
  inventory, what was verified on it, the Vega 56 on the firmware framebuffer,
  why no native mode setting is planned and the page flips possible without it,
  the ALC892 notes and the pending audio checks.
- [`PENTIUM4_EVO_N1020V.md`](hardware/PENTIUM4_EVO_N1020V.md) — the Compaq laptop:
  why it cannot boot `master`, whether `master` could support it, the state of the
  i386 port on `legacy`, and the 64-bit Pentium 4s that are `master` targets.
- [`ATHLON_II.md`](hardware/ATHLON_II.md) — AM3 desktops with AMD 7/8-series
  chipset graphics: the C1E timer check, SB7x0 devices and the work in order.
- [`CORE2_DUO.md`](hardware/CORE2_DUO.md) — Core 2 machines with Intel GMA
  graphics: telling Core 2 from the 32-bit Core Duo, the XD bit, ICH devices, and
  why native mode setting is most plausible here.
- [`ATHLON_64.md`](hardware/ATHLON_64.md) — K8 desktops, the oldest CPU `master`
  can boot: the untrustworthy TSC, the four chipset families and their devices.
- [`COMPAQ_21N2F7AR.md`](hardware/COMPAQ_21N2F7AR.md) — a Skylake-U laptop (Core i7-6500U,
  HD Graphics 520) verified on a legacy boot: the unit against the retail listing,
  what the boot log shows device by device, performance, and what is left.
- [`AMD_A6_3500.md`](hardware/AMD_A6_3500.md) — a Llano desktop (A75, GeForce GT 610)
  verified on a legacy boot: EHCI/OHCI with low-speed devices on metal, SATA in
  native IDE mode, the steady tick loss.
- [`AMD_FX_4100.md`](hardware/AMD_FX_4100.md) — a Bulldozer desktop on a 760G/SB7x0
  board verified on a legacy boot: the failed PS/2 keyboard, a disk on the legacy
  ATA ports at the 28-bit limit, APIC IDs from 16.
- [`CORE_I5_4440.md`](hardware/CORE_I5_4440.md) — a Haswell desktop (H81) verified
  under UEFI: xHCI and EHCI hubs, AHCI, the steady tick loss, frequent late writers.
- [`NATIVE_GRAPHICS.md`](hardware/NATIVE_GRAPHICS.md) — the research behind native
  graphics: what OpenBSD, FreeBSD and NetBSD carry (Linux's DRM), its measured
  size, what a port needs from the kernel, page flips on the firmware's mode
  (level 1) and mode setting (level 2) family by family, and the references
  with their licenses.

## Userland — `userland/`

- [`SYSTEM_LAYERING.md`](userland/SYSTEM_LAYERING.md) — the layering: the platform,
  apps on the POSIX SDK, when an app may be a SUN program instead, and the
  Win32 (SSW) and Linux binary-compatibility subsystems and their roadmaps.
- [`SUN.md`](userland/SUN.md) — SUN, the Savan Userland Native API: what it is
  next to Sx and POSIX, its pieces, the system's own API rather than a Win32
  replica, the rules that grow it, its Win32 counterparts as a reading aid, and
  the slices the Command Prompt drives.
- [`WIN32.md`](userland/WIN32.md) — SSW, the Savan Subsystem for Windows (the
  Win32 subsystem), as built: the PE32
  parser and what it refuses by name, the loader and its NT statuses, the
  gate and process start and exit, the first DLLs, the reproducible fixture
  build, the C runtime, `kernel32` and registry functions of W2 and what they
  refuse, the registry file, `winhost` on SavanXP and the host harness, the
  view budget, the fixtures' output recorded on Windows XP, and how a new
  profile is added, with the candidates and what waits for a consumer.
- [`WIN32_SOLITAIRE_PROFILE.md`](userland/WIN32_SOLITAIRE_PROFILE.md) — the
  measured scope of the first Win32 profile: the user's Windows XP `sol.exe`
  and `cards.dll` by hash, their headers, the 124 imported functions by DLL,
  their resources, a Wine trace that classifies each function by when it is
  needed, and the Windows XP reference captures.
- [`WIN32_WORDPAD_PROFILE.md`](userland/WIN32_WORDPAD_PROFILE.md) — the
  measured scope of the second Win32 profile, Windows XP WordPad: its files
  and the MFC and RichEdit libraries it runs on, by hash; the import closure
  against what SSW exports; resources and control classes; a Wine trace by
  phase; and the Windows XP reference captures.
- [`WIN32_WINFILE_PROFILE.md`](userland/WIN32_WINFILE_PROFILE.md) — the
  static inventory of a candidate third Win32 profile, the open-source File
  Manager (`winfile`) in its x86 and x64 builds: imports against what SSW
  exports, the Universal CRT it needs, its threads, what PE32+ adds, and a
  Windows 10 trace of what a session reaches.
- [`WIN32_PINBALL_PROFILE.md`](userland/WIN32_PINBALL_PROFILE.md) — the
  static inventory of a candidate Win32 profile after winfile, the Space
  Cadet Pinball decompilation 1.2 in its x86 and x64 builds: imports against
  what SSW exports, its ANSI windows, `winmm` sound and music, palettes, and
  a Windows 10 trace of what a game reaches.
- [`LINUX.md`](userland/LINUX.md) — SSLX as built: `syscall` raises #UD with
  EFER.SCE clear, the #UD entry stub, trap dispatchers
  (`subsystem::register_trap_dispatcher`), the `linux` launcher and
  `SXN_SPAWN_FLAG_SUBSYSTEM`, the guest tree, the Linux start-up stack, the
  descriptor table, static BusyBox and dynamic musl profiles, the calls implemented,
  the SUN `x11d` server, local streams, global pointer snapshots, installed Xeyes
  with Start/Files launch, the Linux smoke gates, and how a new profile is
  added, with the next one and what waits for a consumer.
- [`LINUX_XEYES_PROFILE.md`](userland/LINUX_XEYES_PROFILE.md) — the
  measured scope of SSLX's first profile: Alpine's Xeyes and its 20-file musl
  closure by hash, the L1-L5 fixtures and how they are built, the L6 resize
  repaint reference, the system call
  and X request matrices traced on Linux with every extension absent, what
  each call meets in the kernel today, and the reference outputs.
- [`LINUX_XTERM_PROFILE.md`](userland/LINUX_XTERM_PROFILE.md) — L7's pinned
  Alpine xterm, measured dependencies, PTY and SIGALRM gates, and current blockers.
- [`LINUX_YTDLP_PROFILE.md`](userland/LINUX_YTDLP_PROFILE.md) — the
  yt-dlp profile's inventory: the pinned `yt-dlp-core`, its Linux trace
  against a local HTTPS media fixture, the calls it needs, the cost of `fork`
  for its child processes, and the plan (re-locked Python, `vfork`, smoke).
- [`NATIVE_APPS.md`](userland/NATIVE_APPS.md) — how to write a SUN program:
  headers, connecting a window, manifests, and the worked examples.
- [`NIGHTWOOD.md`](userland/NIGHTWOOD.md) — Nightwood, the forest game: the first game
  written against SUN and SxGL's second consumer; its rules, its frame and its tests.
- [`NATIVE_HEAP.md`](userland/NATIVE_HEAP.md) — `malloc` for native programs: the
  allocator's replaceable page source, what a native process has today, the plan.
- [`SYSTEM_MONITORING.md`](userland/SYSTEM_MONITORING.md) — process, memory, and system
  metrics exposed by the kernel.
- [`SXE_FORMAT.md`](userland/SXE_FORMAT.md) — the executable format, resource sections,
  generator, stamping, runtime rules, and why SUN programs are named `.sxe`.
- [`SXBASIC.md`](userland/SXBASIC.md) — SxBASIC (Savan BASIC), the language
  reference: project, form and module files (`.sbp`, `.sbf`, `.bas`), types,
  statements, errors, forms, controls and their SXGUI widgets, built-ins, what is
  left out, the limits of this version, and the samples. Console and Windows programs run (`/system/sxbasic.sxe`).
- [`SXBASIC_IMAGE.md`](userland/SXBASIC_IMAGE.md) — SxBASIC's Make SXE: a made
  executable as the stub plus sections, and the compiled program image.
- [`SXBASIC_IDE.md`](userland/SXBASIC_IDE.md) — Savan BASIC, SxBASIC's environment
  (`/system/sxbide.sxe`): the window, the form designer, the property grid on a form's
  text, Start and Make SXE in a child process, errors at their line, and its selftests.
- [`DISK_MANAGEMENT.md`](userland/DISK_MANAGEMENT.md) — Disk Management: the window,
  why storage is reached through calls and not `/dev/disk<n>`, the SxFS GPT type GUID,
  the rules for the operations that write, and its tests.
- [`DEVICE_MANAGER.md`](userland/DEVICE_MANAGER.md) — Device Manager: the two views,
  where a device goes and how it is named, the problem marks, Properties, the
  selection kept by id, its tests and what is pending.
- [`LOG_VIEWER.md`](userland/LOG_VIEWER.md) — Log Viewer: the system log on screen,
  by subsystem and by program, how it spots problems, and `logview --print`.
- [`SETUP_AND_UPDATES.md`](userland/SETUP_AND_UPDATES.md) — the planned setup and
  updater: a wizard on the LiveCD over a scriptable engine, the target disk
  layout, the kernel pieces still missing, upgrade from newer media, the update
  settings that do not exist yet, staging and apply at boot, and the phases.

## Desktop and graphics — `desktop/`

- [`DESKTOP_ARCHITECTURE.md`](desktop/DESKTOP_ARCHITECTURE.md) — the target split
  between `compositord`, `windowd` and `desktop` (NT model), window roles,
  global hotkeys, the Task List removal, the move onto the native API, and the
  phases to get there.
- [`WM_SUBSYSTEM.md`](desktop/WM_SUBSYSTEM.md) — the window-manager subsystem, its
  client protocol, and compositor model.
- [`OWNED_WINDOWS.md`](desktop/OWNED_WINDOWS.md) — ownership rules for dialogs and
  other windows created by an application.
- [`PLATFORM_GRAPHICS.md`](desktop/PLATFORM_GRAPHICS.md) — SXGFX, SXCHROME and
  SXGUI-C as platform code: the no-system-call rule, what stays in each
  subsystem (the window client, the application frame), the toolkit's host, and
  the toolkit's known gaps with the workarounds programs carry for them.
- [`SXGL.md`](desktop/SXGL.md) — SxGL, the 3D rasterizer: what it implements call by
  call, `<GL/gl.h>` and `libsxgl`, who presents, and where it still differs from
  the specification.
- [`SXGL_DIAG.md`](desktop/SXGL_DIAG.md) — SxGL Diagnostic Tool (`sxgldiag`):
  where each page's figures come from, the 3D test of each backend and how it
  judges a frame, the saved report and `--selftest`.
- [`GRAPHICS_PERF.md`](desktop/GRAPHICS_PERF.md) — graphics measurements and the
  interpretation of the performance tables.
- [`UI_FONTS.md`](desktop/UI_FONTS.md) — the UI, caption and console faces, the
  rule that every UI font is 1-bit, the faces from files, choosing them
  (`appearance.cfg`) and how a change reaches running programs, and how to
  change a shipped face.
- [`FONT_LIBRARY.md`](desktop/FONT_LIBRARY.md) — `libsxfont`, scalable TrueType
  fonts at run time over FreeType: the API, the v35 hinting and gasp smoothing,
  metrics as Windows reports them, the glyph cache, face matching and
  substitutes, where font files live, and the Win32 path through `winhost`.
- [`SCREEN_CAPTURE.md`](desktop/SCREEN_CAPTURE.md) — capture the whole desktop or a rectangle and save it as BMP.
- [`START_MENU.md`](desktop/START_MENU.md) — the Start menu: Programs and Settings
  cascades from progman's catalog, the cascade's timing and placement, why it is one
  level deep, the banner and its edition switch.
- [`DESKTOP_ICONS.md`](desktop/DESKTOP_ICONS.md) — desktop icons, shortcuts and
  context menus: the Desktop folder, the `.sxlnk` format and what "open"
  means, the icon grid and its keyboard, the desktop's focus in `windowd`,
  and context menus in applications (popups owned by any window,
  `sxgui_context_menu_open`).
- [`DISPLAY_PROPERTIES.md`](desktop/DISPLAY_PROPERTIES.md) — Display Properties:
  the wallpaper configuration (`desktop.cfg`) and how the desktop follows it,
  the shipped wallpapers, the Appearance tab (the interface's fonts and
  Effects), and changing the resolution while the session runs (the
  session's largest mode, the layout after a change, `display.cfg`).
- [`IMAGE_VIEWER.md`](desktop/IMAGE_VIEWER.md) — the SUN Image Viewer: BMP/PNG/JPEG,
  fit and zoom, scrolling and folder navigation, fullscreen, decode limits and tests.
- [`FILES.md`](desktop/FILES.md) — Files, the file browser: My Computer (the
  mounted volumes as drives, in groups), the toolbar, address bar, history and Properties, the toolbar widgets
  (`SXGUI_FLAG_TOOLBAR`), Cut, Copy and Paste with the shared copy engine
  (`file_copy.c`) and the progress dialog, the Large Icons and Details views
  over one widget (`SXGUI_ICONVIEW`) and its group headers, the per-size icon caches and their RAM,
  and what is next.
- [`CLIPBOARD.md`](desktop/CLIPBOARD.md) — the system clipboard (`/dev/clipboard`):
  a set of named formats replaced whole, the media-type names and the UTF-8
  text format every subsystem converts to, the capacity, how each subsystem
  reaches it, and what is missing for copy and paste between subsystems.
- [`DRAG_AND_DROP.md`](desktop/DRAG_AND_DROP.md) — drag and drop between
  programs: `/dev/dragdata`, `windowd`'s drag request and events, what
  each subsystem builds on them (Files as a source, Notepad and Win32's
  `WM_DROPFILES` as targets), and what it does not do.
- [`FILE_DIALOG.md`](desktop/FILE_DIALOG.md) — the common Open and Save As
  dialogs for SUN programs (`sxnfiledlg.h`): the window, what its buttons do,
  the non-blocking API, and what it leaves out.
- [`ICON_STYLE.md`](desktop/ICON_STYLE.md) — the Windows 2000 look of the house
  icon set: the drawing rules, the shared kit and generator, and what is exempt.
- [`CONSOLE.md`](desktop/CONSOLE.md) — the Command Prompt: the console host (SUN)
  and `sh` as two programs, their handles and control channel, line editing,
  Ctrl+C without signals, and how the smokes open programs through it.
- [`PAINT.md`](desktop/PAINT.md) — Paint, the Accessories sketchbook: toolbox
  layout without widgets, the 8 tools, 8-deep undo, BMP/PNG files, and the
  selftest plus visual scenario.
- [`WEBVIEWER.md`](desktop/WEBVIEWER.md) — Web Viewer, the native SUN browser prototype:
  its frontend/I/O and rendering contracts, CSS subset, and remaining limits.
- [`WEBVIEWER_ENGINE.md`](desktop/WEBVIEWER_ENGINE.md) — Web Viewer's engine libraries:
  NetSurf's MIT libraries vendored and built for SUN and the host, what they
  may ask the program for, the libdom/libcss glue and selection handler, and
  their tests.

## Media — `media/`

- [`IMAGE_FORMATS.md`](media/IMAGE_FORMATS.md) — `libsximg`'s common BMP/PNG/JPEG API:
  content detection, output metadata, limits, scaling, error semantics and JPEG stages.
- [`MEDIA_PLAYER.md`](media/MEDIA_PLAYER.md) — Media Player, the optional FFmpeg
  backend, playback timing, and the synchronization selftest.
- [`SOUND.md`](media/SOUND.md) — SUN Sound panel, popup shortcut, master and
  application controls, input selection, recording test, live meters and preferences.
- [`AUDIO_DAEMON.md`](media/AUDIO_DAEMON.md) — `audiod`: native and legacy UDP
  transports, shared recording, trusted application identities and durable settings.
- [`MIDI.md`](media/MIDI.md) — `libsxmidi`, the General MIDI synthesizer: the SMF
  parser, the built-in instrument bank, and how the Doom port plays music
  through it.
- [`SXMEDIA.md`](media/SXMEDIA.md) — **withdrawn, and not coming back.** What the
  multimedia layer was, what building it taught, and why a shared FFmpeg and
  SUN's own `dlopen` leave no reason for it.

## Filesystem — `fs/`

- [`DISK_LAYOUT.md`](fs/DISK_LAYOUT.md) — what lives where on the system disk: the root's
  folders, `/system`'s, and how the build retires a file it moved.
- [`SXFS_CHECK.md`](fs/SXFS_CHECK.md) — checking, recovery and repair: the
  `fscheck` report, looking at a volume without writing to it, journal
  recovery on the host, and `sxfs-cli repair` with what it does and leaves.
- [`SXFS_JOURNAL.md`](fs/SXFS_JOURNAL.md) — the sparse metadata journal: format,
  the write order that makes a commit crash-safe, and the snapshot invariant that
  tells the driver which sectors changed.
- [`SXFS_NAMESPACE.md`](fs/SXFS_NAMESPACE.md) — how create, delete and rename are
  atomic across a power cut: directories copied on change, blocks a transaction
  frees left alone until it commits, doomed inodes, and deleting on a full volume.
- [`LIBSXFS3.md`](fs/LIBSXFS3.md) — libsxfs3, the host writer of v3: how a call
  becomes a journal transaction, the hold on freed blocks, rollback,
  allocation, the rebuilt extent trees, directory splits, the orphan path, and
  what its power-cut tests check.
- [`SXFS3_DRIVER.md`](fs/SXFS3_DRIVER.md) — the kernel's v3 driver: libsxfs3
  compiled freestanding over block::, how each fs::Driver operation maps onto
  it, held files on the orphan list, memory, and its QEMU and power-cut tests.
- [`SXFS_MIGRATION.md`](fs/SXFS_MIGRATION.md) — moving a disk image from v2 to
  v3: the explicit `migrate-disk` and `rollback-disk`, the checks, the
  candidate and the swap, and the defaults for what v2 does not record.
- [`SXFS_V3_FORMAT.md`](fs/SXFS_V3_FORMAT.md) — the v3 on-disk format: 4 KiB
  blocks in groups, inodes allocated in chunks, extent trees, hashed
  directories, the address-logged journal, CRC32C, feature classes, limits,
  the rules a reader checks and the conformance fixtures.

## Networking — `net/`

- [`NETWORKING.md`](net/NETWORKING.md) — TCP guarantees, independent bounded servicing,
  asynchronous close/TIME_WAIT, windows, fault injection and SUN's shared DNS
  resolver (`sxndns`).
- [`HTTP.md`](net/HTTP.md) — SUN's HTTP/1.1 loader (`sxnhttp`): the request it
  sends, the framings it reads and the ones it refuses, redirects, budgets,
  cancellation and its tests.

## Roadmaps — `roadmaps/`

The order of work for the larger efforts, phase by phase. A roadmap lives in
`roadmaps/open/` while any phase is pending and moves to `roadmaps/done/` once
all its phases have landed; the links to it move with it.

### Done — `roadmaps/done/`

- [`THREADS_ROADMAP.md`](roadmaps/done/THREADS_ROADMAP.md) — threads: what moves from the
  process to the thread, the decisions taken, and the phases to get there.
- [`SXGFX_ROADMAP.md`](roadmaps/done/SXGFX_ROADMAP.md) — hardening of the 2D rasterization
  layer and its planned role in the desktop stack.
- [`SXGL_ROADMAP.md`](roadmaps/done/SXGL_ROADMAP.md) — why the 3D layer sits beside SxGFX, the
  design it was built against, and how its batches landed.
- [`USB_ROADMAP.md`](roadmaps/done/USB_ROADMAP.md) — the USB stack: xHCI first and polled,
  HID, mass storage, hubs and hot plug, what was copied from OpenBSD and what
  was only read, the QEMU harness, and the run on real hardware.
- [`SDK_V2_ROADMAP.md`](roadmaps/done/SDK_V2_ROADMAP.md) — why the external SDK
  became 2.0, and how it became one self-contained sysroot for POSIX and SUN
  programs: dynamic linking, sxcc and the CMake toolchain file.
- [`SXBASIC_ROADMAP.md`](roadmaps/done/SXBASIC_ROADMAP.md) — SxBASIC (Savan BASIC),
  a BASIC language and visual development environment in the spirit of Visual Basic
  that runs on SavanXP only: why it lives in this repository, bytecode over a
  call-free core, executables as a stub plus bytecode over `libsxbasic.so`, the code
  editor as `SXGUI_TEXTEDIT` options, the slices it takes from other roadmaps, phases 0-6.
- [`LINUX_SUBSYSTEM_ROADMAP.md`](roadmaps/done/LINUX_SUBSYSTEM_ROADMAP.md) — SSLX,
  the Savan Subsystem for Linux: binary compatibility on Sx under `/system/linux`, for the first application
  goal, Xeyes: a translation layer in the kernel entered by trapping
  `syscall`, memory regions, a musl profile, a small X11 server (`x11d`), the
  paths rejected, the kernel slices, and phases L0-L7 with their gates. Closed: later profiles
  are added as [`LINUX.md`](userland/LINUX.md#profiles) describes.
- [`WIN32_SUBSYSTEM_ROADMAP.md`](roadmaps/done/WIN32_SUBSYSTEM_ROADMAP.md) — SSW,
  Windows binary compatibility under `/system/win`, for the first application goal,
  Windows XP Solitaire: the chosen architecture (own PE32 DLLs over a 64-bit
  SUN host, no Windows code in the kernel), the paths rejected, the two
  kernel slices, and phases W0-W7 with their acceptance gates. Closed: later
  profiles are added as [`WIN32.md`](userland/WIN32.md#profiles) describes.
- [`IMAGE_VIEWER_ROADMAP.md`](roadmaps/done/IMAGE_VIEWER_ROADMAP.md) — completed
  roadmap for Image Viewer and `libsximg` (BMP, PNG, sequential/progressive JPEG
  with EXIF orientation, GIF, view rotation, clipboard copy, wallpaper, slideshow
  and Paint JPEG/GIF support).

### Open — `roadmaps/open/`

- [`POLISH_ROADMAP.md`](roadmaps/open/POLISH_ROADMAP.md) — the loose ends to close before
  0.5.0, gathered from every open roadmap and "Pending" section: CI and tooling, slice 5.2,
  closing windows, the parity gaps, Win32, Linux, Azalia's backlog, the checks owed on
  hardware, small application defects and audit evidence, each pointing at its document.
- [`SYSTEM_LIMITS_ROADMAP.md`](roadmaps/open/SYSTEM_LIMITS_ROADMAP.md) — how many windows,
  descriptors and kernel objects fit today, the chain of limits from the owned windows
  per process down to the kernel tables, a process's memory and the heap, which limits
  become tables that grow and which stay fixed contracts, and the order to do them.
- [`SMP_ROADMAP.md`](roadmaps/open/SMP_ROADMAP.md) — more than one core: startup, the big
  kernel lock, TLB shootdown and the lock's counters, all done; and phase 5,
  taking the lock apart, completed across slices 5.0–5.8 (only the SxFS
  commits-per-operation item under 5.1 remains in `SXFS_ROADMAP.md`),
  including the measurement of what runs under the lock, the audio dropouts
  storage under the lock causes, and the 2026-12-29 BKL audit.
- [`FRAMEBUFFER_ROADMAP.md`](roadmaps/open/FRAMEBUFFER_ROADMAP.md) — firmware framebuffer
  validation, cache attributes, presentation semantics, emergency output, pixel
  formats, measured performance and the gates for a native display driver.
- [`NATIVE_DISPLAY_ROADMAP.md`](roadmaps/open/NATIVE_DISPLAY_ROADMAP.md) — display
  drivers of our own under FB7, one GPU family at a time: page flips and a
  hardware cursor on the firmware's mode first (Haswell, the Vega 56, Skylake,
  the Radeon 3000), then mode setting (AtomBIOS Radeons, Intel GMA, Intel DDI),
  phases ND1-ND7.
- [`DRM_PORT_ROADMAP.md`](roadmaps/open/DRM_PORT_ROADMAP.md) — not planned: porting
  OpenBSD's DRM drivers (`i915` first, `amdgpu` last) on a Linux interface layer
  of our own, when to start, the kernel prerequisites and phases DP0-DP6.
- [`PORTABILITY_ROADMAP.md`](roadmaps/open/PORTABILITY_ROADMAP.md) — a second 64-bit
  architecture: what NT's HAL did and did not do, the split of `arch` into CPU
  and `platform`, what stands in the way on `master`, aarch64 on QEMU `virt`
  as the first target, phases P1-P9, RISC-V as the planned third target, and
  the Galaxy A15 4G (MT6789) noted as a later physical target.
- [`DRIVERS_ROADMAP.md`](roadmaps/open/DRIVERS_ROADMAP.md) — native driver registries,
  common device/resource/I/O lifetime, general Plug and Play and safe removal,
  plus a SUN Device Manager inspired by Windows XP, with staged acceptance gates.
- [`DRIVER_FRAMEWORK_ROADMAP.md`](roadmaps/open/DRIVER_FRAMEWORK_ROADMAP.md) — two kinds
  of driver over one API: TKD in the kernel and IUD as an isolated process, what
  an IUD does and does not contain, the IOMMU phases that come first (M1-M5), the
  framework phases (F1-F5), what the common API must provide, and Wi-Fi last.
- [`WIN32_WORDPAD_ROADMAP.md`](roadmaps/open/WIN32_WORDPAD_ROADMAP.md) — the second
  Win32 profile, Windows XP WordPad on its original MFC: why RichEdit is written
  here and OLE kept to the minimum, real fonts from a system rasterizer,
  comdlg32's own file dialogs, no printer, what the clipboard and drag and
  drop gain, and phases WP1-WP11.
- [`WIN32_WINFILE_ROADMAP.md`](roadmaps/open/WIN32_WINFILE_ROADMAP.md) — the
  third Win32 profile, the official File Manager release, x86 then x64:
  SSW's own C runtime, Windows 10 as the reference, what stays off, the
  decisions still to take, and phases WF1-WF10 up to PE32+.
- [`WEBVIEWER_ROADMAP.md`](roadmaps/open/WEBVIEWER_ROADMAP.md) — Web Viewer, the native
  browser: its direction (downloads first, its own layout over NetSurf's MIT
  libraries, the modern web left to SSLX and SSW), the completed network stages
  N1–N5 with their checkpoints, and the stages D1 and E1–E8.
- [`FAT_ROADMAP.md`](roadmaps/open/FAT_ROADMAP.md) — the planned FAT driver: FatFs adopted
  under `vendor/`, how it maps onto `fs::Driver`, why the root stays SxFS, the
  ESP at `/boot`, and the phases.
- [`VFS_ROADMAP.md`](roadmaps/open/VFS_ROADMAP.md) — the shared filesystem foundation:
  native I/O, identity and lifetime, on-demand lookup, mutation/durability,
  mounts and VM coherence, with conformance gates for current and future drivers.
- [`SXFS_ROADMAP.md`](roadmaps/open/SXFS_ROADMAP.md) — what closed v2 (consistency, file
  contract, recovery and repair, driver-side costs) and who owns what it left;
  the planned stable v3 format, subsystem boundaries, migration and production
  acceptance gates, growing and shrinking a volume, with historical
  performance measurements.
- [`XASH3D_ROADMAP.md`](roadmaps/open/XASH3D_ROADMAP.md) — porting Xash3D FWGS: what the
  engine needs from the platform, why it is a native port rather than the Linux
  build under SSLX, and the order that makes it pay for `dlopen` and SxGL.
- [`VIRGL_ROADMAP.md`](roadmaps/open/VIRGL_ROADMAP.md) — a hardware backend for SxGL:
  virgl in `virtio_gpu`, per-process 3D ioctls on `/dev/gpu0`, an in-tree virgl
  encoder, readback into the window surface, and the `--gl` QEMU machine.
- [`VMSVGA_ROADMAP.md`](roadmaps/open/VMSVGA_ROADMAP.md) — a driver for the
  VMware SVGA II adapter (VirtualBox VMSVGA, QEMU `-vga vmware`): research
  first, then 2D, a VirtualBox harness as the gate, and SVGA3D for SxGL.
- [`SXGL_VERSIONS_ROADMAP.md`](roadmaps/open/SXGL_VERSIONS_ROADMAP.md) — SxGL
  from a documented subset to OpenGL's own versions: extensions as increments,
  `GL_VERSION` raised only when a version is complete, `<GL/gl.h>` and a
  shared `libsxgl`, and the steps from a complete 1.1 to 1.5.

- [`TIMEZONE_ROADMAP.md`](roadmaps/open/TIMEZONE_ROADMAP.md) — local time: a POSIX `TZ`
  string owned by the kernel in `/system/time.cfg`, the RTC as `utc` or `local`
  (`RealTimeIsUniversal`), FAT in local time, and phases T1-T7.
- [`AZALIA_ROADMAP.md`](roadmaps/open/AZALIA_ROADMAP.md) — OpenBSD HDA port for
  the Ryzen/ALC892 host, six-stage completion contract, software evidence, the
  2026-11-11 audit with the remaining physical checks and software backlog;
  HDMI is a separate future objective.
- [`MIDI_ROADMAP.md`](roadmaps/open/MIDI_ROADMAP.md) — `libsxmidi` from Doom's
  music to a system synthesizer: an event engine split from the SMF player, s16
  stereo output, the OPL voice in the library and DMX sequencing in the port,
  then SUN and `winmm` consumers, and phases M0-M6.
- [`REMOVABLE_MEDIA_ROADMAP.md`](roadmaps/open/REMOVABLE_MEDIA_ROADMAP.md) — CD and DVD
  drives, USB first: 2048-byte media over `umass`, discs that come and go, an
  ISO9660/Joliet driver written from ECMA-119, automount by a SUN service (discs
  read-only, USB sticks writable as the session's user), eject in both
  subsystems, the volume as a desktop icon, and phases O1-O8.

## Third-party code — `third-party/`

- [`THIRD_PARTY_ADOPTION.md`](third-party/THIRD_PARTY_ADOPTION.md) — the policy for adopting
  external code.
- [`THIRD_PARTY_PROVENANCE.md`](third-party/THIRD_PARTY_PROVENANCE.md) — origin, pinned
  version, and verified license for distributed third-party components.
- [`LICENSE_NOTICES.md`](third-party/LICENSE_NOTICES.md) — `/system/licenses`: how base
  and port license notices are staged into the image, the `.notice` format and its check.

- [Desktop cursors](desktop/CURSORS.md): Mouse Properties, selectable CUR packs, licensing and rendering fallbacks.
