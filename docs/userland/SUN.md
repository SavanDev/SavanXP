# SUN — Savan Userland Native

> Status: **named 2026-10-21; first application built.** SUN is the userland
> native API: what a program that does not use POSIX writes against. The
> Command Prompt ([CONSOLE.md](../desktop/CONSOLE.md)) is its first application
> and the consumer that drove slices 20-22 and the windowing additions.
> **First game 2026-10-29:** Nightwood ([NIGHTWOOD.md](NIGHTWOOD.md)), drawn
> with SxGL, which is platform code so that a SUN program can link it.
> **Direction clarified 2026-10-24:** SUN is the system's own API, not a
> replica of Win32 ([below](#the-direction-the-systems-own-api)).

## What SUN is

SavanXP has two native APIs, one on each side of the system call:

| Layer | Name | Where | Windows analogue |
|---|---|---|---|
| Kernel native API | **Sx** | `sx::` inside the kernel, `SXN_SYS_*` numbers in `include/abi/savanxp_native_abi.h` | NT (`Nt*` system services) |
| Userland native API | **SUN** | `include/sxn/*.h`, `system/runtime/sxn_runtime.c` | Win32 (`kernel32`, `user32`) |
| Translated subsystem | **POSIX** | `subsystems/posix` | the POSIX/Interix subsystem |

Sx is the contract the kernel keeps: numbers, structs and semantics
([KERNEL_NATIVE_API.md](../kernel/KERNEL_NATIVE_API.md)). SUN is what a
program includes: typed calls over Sx and the conventions that turn them into
an application platform. A SUN program is a native program
(`EI_OSABI=0x53`); how to build, stamp and launch one is in
[NATIVE_APPS.md](NATIVE_APPS.md).

**A SUN program is always an SXE image, named `<program>.sxe` on disk, and
nothing else runs as SUN.** Foreign formats go to their own subsystem. The
loader still decides by `EI_OSABI` alone; the name is a rule of the build and
the tooling. The platform services are SUN programs too, and they show that
the menu metadata is optional: what makes a program SUN is the stamp and the
name, not a `category`. The rule and how it is enforced are in
[SXE_FORMAT.md](SXE_FORMAT.md#sun-programs-are-named-sxe).

Preinstalled SUN programs, including platform services, are installed directly
under `/system` (for example `/system/console.sxe`). Preinstalled POSIX programs
stay in `/bin`. The shell searches `/bin`, then `/system`, then the rescue
commands; the desktop scans both program directories. The normal build retires
only the old `/bin` names of the SUN programs it installs, preserving external
applications and their assets. `tools/build-user.sh --native` still installs
external SUN applications under `/bin` by default.

The Windows column is an analogy of *role*: SUN sits where Win32 sits in
Windows, as the API the system itself is written against. It says nothing about
what SUN's calls look like.

The identifiers keep the `sxn_` prefix (`sxn_spawn`, `sxnwm_connect`). SUN is
the name of the layer, not a rename of its symbols.

## The pieces

| Piece | Header / source | Role | Windows analogue |
|---|---|---|---|
| Base | `include/sxn/sxn.h` | processes, handles, events, waits, sections and views, pipes, devices, ports, the clock | `kernel32` |
| Windowing | `include/sxn/sxnwm.h` | connect to `windowd`, present the whole surface or rectangles, read input from the ring, ask for a size, follow resizes and closing, publish the title and icon, capture the pointer, start and answer a drag ([DRAG_AND_DROP.md](../desktop/DRAG_AND_DROP.md)) | `user32` (window + message loop) |
| Clipboard | `include/sxn/sxnclip.h` | the clipboard's set of formats: its sequence, setting the whole set, one format by name, the formats in order ([CLIPBOARD.md](../desktop/CLIPBOARD.md)); the same calls on a drag's formats, `sxn_dragdata_open` | `OpenClipboard` to `GetClipboardData` |
| Pointer speed | `include/sxn/sxnpointer.h` | read and set the speed the kernel applies to relative mice ([INPUT.md](../kernel/INPUT.md#pointer-speed)) | `SPI_GETMOUSESPEED` / `SPI_SETMOUSESPEED` |
| Sound | `include/sxn/sxnaudio.h` | PCM streams, master gain/mute, and native `audiod` control snapshots with per-stream gain, mute and levels | `waveOut`, XAudio2's source voice |
| Widget seed | `include/sxn/sxnwidgets.h` | Label, Button, Field with a 5x7 font; a proof, not a toolkit | — |
| Toolkit frame | `include/sxn/sxngui.h`, `system/runtime/sxngui.c` | SXGUI-C on a SUN window: the toolkit's host, the loop, dialogs in owned windows, `sxngui_app_wake` from worker threads | `comctl32` + the message loop |
| Name resolution | `include/sxn/sxndns.h`, `system/runtime/sxndns.c` | host names to IPv4: a resolver with its own cache, UDP with a TCP retry, cancellable ([NETWORKING.md](../net/NETWORKING.md#name-resolution-sxndns)) | `getaddrinfo`, `DnsQuery` |
| Randomness | `include/sxn/sxn.h` (`sxn_random_bytes`, `sxn_random_status`) | the kernel CSPRNG's bytes and state; refuses while unseeded ([RANDOM.md](../kernel/RANDOM.md)) | `BCryptGenRandom` |
| Clock validity | `include/sxn/sxn.h` (`sxn_clock_status`) | whether the date can be believed, its source and why not ([TIME.md](../kernel/TIME.md#can-the-date-be-believed)) | -- |
| Time zone and date | `include/sxn/sxn.h` (`sxn_timezone_get`, `sxn_timezone_set`, `sxn_set_system_time`) | the system's POSIX `TZ` string and RTC mode, and setting the date as a UTC instant; setting needs the system ([TIMEZONE_ROADMAP.md](../roadmaps/open/TIMEZONE_ROADMAP.md)) | `GetTimeZoneInformation`, `SetSystemTime` |
| HTTP | `include/sxn/sxnhttp.h`, `system/runtime/sxnhttp.c` | GET over HTTP/1.1 and validated HTTPS: strict framing, redirects, budgets, cancellable; downloads of any length through a sink ([HTTP.md](../net/HTTP.md)) | WinINet's `InternetOpenUrl` |
| Run-time loading | `include/sxn/sxnlibrary.h`, `system/runtime/sxnlibrary.c` | open a shared library by name in a PIE program, find its symbols, release it; the shared loader's scopes, with statuses instead of a held message ([SHARED_LIBRARIES.md](../kernel/SHARED_LIBRARIES.md#run-time-loading-in-sun)) | `LoadLibrary`, `GetProcAddress` |
| Runtime | `system/runtime/sxn_runtime.c` | start-up, `malloc` over SXN sections, `exit` and returning from `main` ([NATIVE_HEAP.md](NATIVE_HEAP.md)) | the CRT |
| Resources | `<program>.sunres.h`, generated | the program's `.sxres` compiled in: title, accent, window style, 16x16 icon | `.rsrc`, `LoadIcon` |
| Shared rendering | SXGFX, SXCHROME, SXGUI-C (`system/gfx`, `include/sxgfx`) | 2D painting, system bevels, the Win9x toolkit; call-free code, usable from SUN | GDI, `DrawEdge`, `comctl32` |

The rendering libraries are not SUN: they belong to the platform and both
subsystems link them. SXGFX and SXCHROME make no system call at all, so they
work unchanged in a native program; the Command Prompt draws its text with the
painter's console face and its scroll bar with SXCHROME. SXGUI-C needs three
services from the system (clipboard read and write, and the uptime for double
clicks), and takes them from a `struct sxgui_host`
([PLATFORM_GRAPHICS.md](../desktop/PLATFORM_GRAPHICS.md#the-toolkits-host)). A
POSIX program gets the POSIX host without asking. A SUN program gets the SUN
host and an application frame over `sxnwm` from `sxn/sxngui.h`
(`sxngui_app_*`), which Task Manager brought as the first SUN program drawn
with the toolkit.

The [Sound panel](../media/SOUND.md) consumes the SUN audio-control slice:
`sxnaudio_control_open/close`, `sxnaudio_control_query/read`, and
`sxnaudio_control_change`, plus typed master gain/mute helpers. Control traffic
uses its own native connection and never claims a PCM writer. `nativetest`
asserts the helpers with the real daemon, including census and meter values.
The same slice now includes `sxnaudio_endpoint_get`, acknowledged
`sxnaudio_endpoint_select` and `sxnaudio_control_receive`: stable hardware
inventory and coordinated output selection, with access/ownership assertions.
`audio-offline` runs the native assertions on HDA without a NIC.
`sxnaudio_preferences_query/flush` and `sxnaudio_control_receive_full` expose
durable generation/error replies. The Sound panel consumes this slice;
`audio-preferences` asserts persistence across daemon and client restarts with
different ids/ports, for both SUN and rebuilt POSIX playback clients without NIC.
`sxnaudio_jack_policy_query/set` and `sxnaudio_control_receive_ex` expose optional
automatic headphone switching and its effective support/error state; endpoint
flags distinguish unsupported, unknown, unplugged and connected jacks.

`sxn/sxncapture.h` supplies nonblocking stereo recording through
`sxnaudio_capture_open/read/close`, input gain/mute and held peak state.
Sound consumes this slice for its input meter and three-second RAM test.
Capture uses a read-only device handle, independently of playback's writable
handle; closing either direction leaves the other running. A native daemon
subscription shares input with other SUN clients, with explicit lost-frame
counts and terminal errors. Without the daemon, the same API reads device
periods directly. `hda-capture` and `virtio-capture` run `nativetest`'s dedicated
capture mode against a deterministic stereo input, including protocol errors,
exact samples, gain/mute, independent ownership, duplex and two subscribers.

### Resources compiled in

A POSIX program's window reads its name and icon from its own `.sxe` at start
(the `.sxmeta` and `.sxicon` sections). SUN presentation resources remain compiled in so startup does not need to
reopen and parse its own executable. `tools/gen_sxe_resources.py --native-program`
writes `<program>.sunres.h` next to the `.sxe` resources for every program CMake
registers as `NATIVE`, defining `sun_resources`, a `struct
sxnwm_presentation_source`; the program includes it and publishes it with
`sxnwm_set_presentation`. The `.sxe` sections are still stamped too, for the
launcher and anything else that scans binaries.

SUN games can call `sxnwm_connect_with_launch_flags` with
`SAVANXP_DESKTOP_LAUNCH_FLAG_FULLSCREEN` to enable windowd's F11 fullscreen
toggle. `sxnwm_connect` keeps ordinary window behavior. Nightwood consumes this
option; fullscreen scales its game surface through the compositor.

## The direction: the system's own API

SUN is what Win32 is to Windows in one sense only: the native API of the
operating system, its own language, and the subsystem that knows the kernel
best. The other subsystems translate a foreign contract onto Sx. SUN has no
foreign contract to translate. It exposes the kernel's objects (handles,
waitable objects, sections, ports, processes with explicit standard handles)
in the form SavanXP programs want.

**SUN is not a replica of Win32.** It does not follow Win32's calls,
structures, names or behaviour. Being "Win32-like" never meant that, and
nothing in SUN exists to make Windows programs easier to run. Running
programs built for other systems is the job of the binary-compatibility
subsystems (Win32 and Linux, planned), which stand on Sx next to POSIX and SUN
([SYSTEM_LAYERING.md](SYSTEM_LAYERING.md#planned-binary-compatibility-subsystems)).

Rules that keep it honest:

1. **Every call has a consumer.** A new SUN call lands together with the
   program that needs it and a `nativetest` assertion that proves it. No call
   is added because another system has one.
2. **Designed from Sx and the consumer.** A SUN call is shaped by what the
   kernel object offers and what the program needs. Other systems' answers
   (Win32, POSIX, Plan 9) are prior art worth reading, not a default to copy.
   Several existing calls ended up close to their Win32 counterparts
   (`sxn_spawn_ex` with explicit standard handles, `sxn_pipe_create`,
   `sxn_wait_many`, job-style `sxn_terminate`) because that answer fit the
   consumer, not to stay compatible with Win32.
3. **Errors stay `-errno`** (`enum sx_status`) until there is a reason for a
   status type; a SUN call returns the value or a negative status.
4. **POSIX keeps working.** SUN stands beside POSIX, not instead of it. A SUN
   program starts POSIX programs and talks to them over pipes; nothing in a
   POSIX program has to know its parent is native.
5. **New programs are SUN programs.** Until 2026-10-21 only the platform
   services were native ([SYSTEM_LAYERING.md](SYSTEM_LAYERING.md)); the
   Command Prompt was the first app written against SUN. Since 2026-11-05
   every new program in the tree is: when SUN lacks something it needs, the
   program is the consumer of the slice that adds it (rule 1). The POSIX
   programs already in the tree move to SUN one at a time, usually when they
   are changed for another reason. POSIX stays for ports and external
   programs ([AGENTS.md](../../AGENTS.md#new-programs-are-sun-programs)).

### Win32 counterparts

A reading aid for anyone who knows Windows: the closest Win32 piece to each
SUN call. It is not a checklist. A Win32 row with no SUN call is not a gap by
itself, because SUN gains a call when a consumer needs one (rule 1). Covering
the Win32 API belongs to the planned Win32 subsystem, not to this table.

| Win32 | SUN | Status |
|---|---|---|
| `CreateProcess` | `sxn_spawn` (clones the table), `sxn_spawn_stdio` (stdio only) | done |
| `CreateProcess` + `STARTUPINFO.hStd*` + handle list | `sxn_spawn_ex` (`struct sxn_spawn_request`) | done (slice 21) |
| `CreateProcess`'s `lpCurrentDirectory` | `sxn_spawn_ex_in` (`SXN_SPAWN_FLAG_DIRECTORY`); a POSIX child keeps it | done (slice 32) |
| `CreatePipe` | `sxn_pipe_create` | done (slice 20) |
| `TerminateProcess` / `TerminateJobObject` | `sxn_terminate` (a descendant, or by owner as kill does) | done (slices 22, 27) |
| `WaitForSingleObject` / `WaitForMultipleObjects` | `sxn_wait_one`, `sxn_wait_many` (pipes and devices included) | done |
| `GetExitCodeProcess` | `sxn_process_query` | done |
| Toolhelp (`CreateToolhelp32Snapshot`, `Process32Next`), `GlobalMemoryStatus`, `GetSystemInfo` | `sxn_process_snapshot`, `sxn_system_info` | done (slice 27) |
| `SetupDiGetClassDevs`, `IOCTL_DISK_GET_DRIVE_LAYOUT_EX`, `GetVolumeInformation` | `sxn_storage_snapshot` | done (slice 28, Disk Management) |
| `SetupDiGetClassDevs` + `SetupDiGetDeviceRegistryProperty` (every device class) | `sxn_device_snapshot` | done (slice 30, Device Manager; [DEVICE_INVENTORY.md](../kernel/DEVICE_INVENTORY.md)) |
| `ReadFile`/`WriteFile` on `\\.\PhysicalDriveN`, `IOCTL_DISK_UPDATE_PROPERTIES` | `sxn_storage_read`, `sxn_storage_write`, `sxn_storage_rescan` (system only) | done (slice 28) |
| `SetVolumeMountPoint`, `DeleteVolumeMountPoint` | `sxn_storage_mount`, `sxn_storage_mount_flags` (`SXN_STORAGE_MOUNT_READ_ONLY`), `sxn_storage_unmount` (system only, under `/mnt`) | done (slice 28; read-only with SxFS V2-C, consumer Disk Management) |
| `ShellExecute` with `runas` | `sxn_elevate` (`sxn/sxnelevate.h`), through the elevation broker | done |
| `CreateThread`, `ExitThread`, `GetExitCodeThread` | `sxn_thread_create`, `sxn_thread_exit`, `sxn_thread_exit_code`; the stack is the caller's | done (slice 23); threads of one process run in parallel on several cores, and the first one turns on the runtime's locks (`malloc`, stdio) |
| `GetCurrentThreadId` | `sxn_thread_current_id` | done (slice 35); consumer: the runtime's locks ([NATIVE_HEAP.md](NATIVE_HEAP.md#threads)) |
| `NtCurrentTeb` (the TEB at `%gs`), the TLS a `TlsAlloc` slot lives in | `sxn_set_thread_base` (`SXN_THREAD_BASE_GS`, or `_FS` for POSIX-style TLS) | done (slice 24) |
| `WaitOnAddress`, `WakeByAddressSingle`/`All` (and what `CRITICAL_SECTION` and `SRWLOCK` sleep on) | `sxn_wait_address`, `sxn_wake_address` | done (slice 25); same-process only |
| `CreateEvent`, `SetEvent`, `ResetEvent` | `sxn_event_*` | done |
| `FindFirstChangeNotificationW`, `FindNextChangeNotification` | `sxn_dir_watch_open`, `sxn_dir_watch_reset` (`SXN_DIR_WATCH_*`) | done (WF5; consumers: `winhost`, `Files`) |
| `CreateFileMapping`, `MapViewOfFile` | `sxn_section_create`, `sxn_map_view` | done |
| `MapViewOfFileEx` (a chosen base) | `sxn_map_view_at` | done (K2 of the Win32 roadmap; consumer: the Win32 loader) |
| `VirtualProtect` on a mapped view | `sxn_protect_view` (the whole view, within its grant; slice 33) | done; consumer: `winhost`, which closes each region's handle after the map |
| `CreateFileMapping` over a file (`SEC_IMAGE`'s shared text) | `sxn_section_open_range` (read-only, one section per file range system-wide) | done; consumer: the loader shared by SUN and POSIX ([SHARED_LIBRARIES.md](../kernel/SHARED_LIBRARIES.md#one-loader-over-sxn)) |
| Implicitly linked DLLs (the import table, shared text) | `savanxp_program(... NATIVE LINK_PROFILE PIE DEPENDS lib...)`: `DT_NEEDED`, mapped before `main` by the loader POSIX uses too | done: `libmath` (consumer `sunlibtest`) and the toolkit, `libsxgui` and `libgfx2d` (`SAVANXP_SUN_TOOLKIT`: Task Manager, Log Viewer, Sound, Mouse, Display Properties, Disk Management, SxGL Diagnostic) ([SHARED_LIBRARIES.md](../kernel/SHARED_LIBRARIES.md#the-toolkit-split-into-neutral-and-host)) |
| `ReadFile` / `WriteFile` on pipes and devices | `sxn_read`, `sxn_write`, `sxn_set_nonblocking` | done |
| `DuplicateHandle`, `CloseHandle` | `sxn_duplicate`, `sxn_close` | done |
| ALPC ports | `sxn_port_*`, `sxn_pipe_send_handle` | done |
| `QueryPerformanceCounter` | `sxn_clock_ns` | done |
| `GetSystemTimeAsFileTime` (the date, UTC) | `sxn_system_time` (seconds since 1970); `sxn_system_time_ns`, the same clock in nanoseconds ([slice 39](../kernel/KERNEL_NATIVE_API.md#slice-39-the-date-in-nanoseconds)) | done (consumers: `winhost`, for the C runtime's `time`; the C library's `time()`, `gettimeofday()` and `CLOCK_REALTIME` in every subsystem) |
| `GetTimeZoneInformation` | `sxn_timezone_get` (the `TZ` string and RTC mode) | done (consumers: `winhost`, the taskbar clock, `tz`) |
| `SetSystemTime` | `sxn_set_system_time` (seconds since 1970, UTC) | done (consumer: *Date and Time*, through `tz --time`) |
| `CreateWindow` + message loop | `sxnwm_connect`, `sxnwm_poll_input` | done |
| `InvalidateRect` / partial `BitBlt` to screen | `sxnwm_submit_rects`, `sxnwm_wait_idle` | done |
| `SetWindowPos` (size), `WM_SIZE`, `WM_CLOSE` | `sxnwm_request_size`, `sxnwm_check_resize`, `sxnwm_close_requested` | done |
| `WM_QUERYENDSESSION` returning `FALSE` (a Cancel to "save changes?") | `sxnwm_decline_close`; `on_close` and `sxngui_app_decline_close` in the frame | done (consumer: `nativetest session-end`) |
| Telling a new close request from one already declined | `sxnwm_close_request` (POSIX: `gfx_close_request`) | done (consumer: `nativetest session-end`) |
| `ExitWindowsEx` | `sxn_request_shutdown` (`init` ends the session first, [POWER.md](../kernel/POWER.md#ending-the-session)) | done (Task Manager) |
| `SetWindowText`, `WM_SETICON` | `sxnwm_set_title`, `sxnwm_set_presentation` | done |
| `ClipCursor` + raw input (`WM_INPUT`), `ShowCursor(FALSE)` | `sxnwm_set_pointer_capture`, `SAVANXP_WM_EVENT_POINTER_MOTION` | done (Nightwood); suspended by the WM whenever the window is not active |
| `waveOutOpen`/`waveOutWrite`, XAudio2 | `sxnaudio_open`, `sxnaudio_frames_due`, `sxnaudio_write` | done (Nightwood); mixed by `audiod` when it runs ([AUDIO_DAEMON.md](../media/AUDIO_DAEMON.md#sun-clients)) |
| `.rsrc` resources | `<program>.sunres.h` (above) | done |
| Console API (`GenerateConsoleCtrlEvent`, `FillConsoleOutputCharacter`) | the console control channel ([CONSOLE.md](../desktop/CONSOLE.md#the-control-channel)) | done |
| Clipboard | `/dev/clipboard` through `sxn_open_device`, wrapped by the toolkit's SUN host: text, and formats through `sxgui_clipboard_*` ([CLIPBOARD.md](../desktop/CLIPBOARD.md)) | text done (Task Manager's Run box); formats done in the toolkit, used by Files (POSIX), no SUN program yet |
| `DoDragDrop`, `RegisterDragDrop`, `WM_DROPFILES` | `sxnwm_drag_start`, `sxnwm_drag_reply`, `SAVANXP_WM_EVENT_DRAG`, `sxn_dragdata_open`; `on_drag_over`, `on_drop`, `on_drag_end` and `sxngui_app_drag_start` in the frame ([DRAG_AND_DROP.md](../desktop/DRAG_AND_DROP.md)) | done (consumers: `winhost` as a target, `win32test --source`; `nativetest`) |
| `CreateFile` and the file API | `sxn_open_file`, `sxn_read`, `sxn_close`, `sxn_write_file`; `sxn_create_file`, `sxn_write`, `sxn_flush_file` | Existing regular files read or written in place, durable whole-file saves up to 4 KiB, and streaming writes of any size |
| `SetFilePointerEx`, `SetEndOfFile`, `GetFileInformationByHandle` | `sxn_seek_file`, `sxn_set_file_size`, `sxn_query_file` | done (consumer: `winhost`, WP4 of the WordPad roadmap) |
| `GetFileAttributesEx`, `FindFirstFile`/`FindNextFile` | `sxn_query_path`, `sxn_open_directory`, `sxn_read_directory` | done (the file dialog) |
| `LockFileEx`, `UnlockFileEx` | `sxn_lock_file` (`SXN_LOCK_EXCLUSIVE`, `SXN_LOCK_FAIL_IMMEDIATELY`), `sxn_unlock_file` | done; advisory, owned by the open file ([FILE_LOCKS.md](../kernel/FILE_LOCKS.md)); consumer: `nativetest`, for parity with POSIX's `fcntl` locks |
| `CreateDirectory`, `MoveFileEx` | `sxn_make_directory`, `sxn_rename_path` | done (SxBASIC's IDE: New Project, and Save as a rename over the old file; the file dialog's Create New Folder); durable when they return |
| `DeleteFile` | `sxn_delete_path` (`SXN_SYS_DELETE_PATH`; files only) | done (Web Viewer deletes a download's `.part`); durable when it returns |
| `RemoveDirectory` | `sxn_delete_directory` (`SXN_SYS_DELETE_DIRECTORY`; an empty directory) | done (consumer: `winhost`); durable when it returns |
| `GetVolumeInformationByHandle` (`FILE_PERSISTENT_ACLS`) | `sxn_query_volume` (`SXN_SYS_QUERY_VOLUME`: `SXN_VOLUME_RECORDS_OWNERS`), open to every subsystem; POSIX's `savanxp_volume_flags` | done (consumer: the copy engine Files and `cp` share, through POSIX) |
| `SetNamedSecurityInfo` (owner) | `sxn_set_owner` (`SXN_SYS_SET_OWNER`; the system only, as POSIX's `chown`) | done (consumer: `audiod`, which gives the person their saved preferences); durable with the volume's next sync, as `chown` |
| `GetOpenFileName`, `GetSaveFileName` | `sxn_file_dialog_begin` ([FILE_DIALOG.md](../desktop/FILE_DIALOG.md)) | done (Log Viewer's Save Log..., Display Properties' Browse...); one filter, Create New Folder |
| `OpenProcessToken` + `GetTokenInformation(TokenUser)` | `sxn_query_identity` (`SXN_SYS_QUERY_IDENTITY`: uid, euid, gid, as POSIX's `GET_IDENTITY`) | done (consumer: `sxn_settings_path`) |
| `SHGetFolderPath(CSIDL_APPDATA)`, the per-user half of the registry | `sxn_profile_directory`, `sxn_settings_path` (`sxn/sxnprofile.h`), the same rules as POSIX's `savanxp_settings_path` ([USERS_AND_PERMISSIONS.md](../kernel/USERS_AND_PERMISSIONS.md#settings-the-users-and-the-machines)) | done (Display Properties); an elevated SUN program does not make a missing `Settings` folder: `sxn_settings_path` does not use `sxn_set_owner` yet |
| Registry / profile settings | `sxncursor_query`, `sxncursor_select`, `sxneffects_request` | Cursor and visual-effects preferences supplied by compositord; no general registry service. |
| Owned windows and dialogs | `sxnwm_window_open`, `sxnwm_popup_open`, `sxnwm_window_close`, `sxnwm_poll_owned_input`; the `sxngui` frame hosts SXGUI dialogs and context menus in them | done (Task Manager) |
| `CreateDialog` (modeless) | `struct sxngui_window`: `sxngui_window_open`, `sxngui_window_close` (`SAVANXP_WM_WINDOW_MODELESS`, [OWNED_WINDOWS.md](../desktop/OWNED_WINDOWS.md#modeless-windows)) | done (Web Viewer's download window); POSIX's frame pending |
| `SetCursor` | `sxnwm_set_cursor_shape` | done |
| `ChangeDisplaySettings` | `sxnwm_set_display_mode` (a main window asks `windowd`; saving the mode is the caller's) | done (Display Properties, [DISPLAY_PROPERTIES.md](../desktop/DISPLAY_PROPERTIES.md#changing-the-resolution)); POSIX has `gfx_set_display_mode` |
| `SystemParametersInfo(SPI_SETNONCLIENTMETRICS)` + `WM_SETTINGCHANGE` | `sxnwm_settings_changed` (`SAVANXP_WM_SETTINGS_FONTS`), `SAVANXP_WM_EVENT_SETTINGS`; `on_settings` in the frame, which reloads the interface faces (`sxngui_reload_interface_faces`) | done (Display Properties' Appearance tab, [DISPLAY_PROPERTIES.md](../desktop/DISPLAY_PROPERTIES.md#appearance)); POSIX has `gfx_settings_changed`, `gfx_take_settings_changed` |
| `EnumWindows`, `SetForegroundWindow`, `PostMessage(WM_CLOSE)` | `sxnwm_task_list_open`/`_read`, `sxnwm_task_activate`, `sxnwm_task_close` (same user or the system); `sxnwm_task_list_snapshot` with no window | done (Task Manager's Applications; `tasklist`) |
| `SetShellWindow`, `RegisterShellHookWindow`, the taskbar's `HSHELL_*` | `sxnwm_connect_shell` (`struct sxnwm_shell`: the window list section and the request pipe), `sxnwm_shell_request`; role windows through `sxnwm_window_open_ex`. POSIX: `gfx_open_shell`, `gfx_shell_request_fd`, `gfx_shell_window_list_fd` | done; consumer: the desktop. windowd grants it only to a process the session started; `nativetest session-end` checks the refusal |
| `comctl32` + a message loop | `sxngui_app_init`, `sxngui_app_run` (`sxn/sxngui.h`) | done (Task Manager) |
| Event Log (`OpenEventLog`, `ReadEventLog`) | `sxn_log_read` over the kernel's line ring ([SYSTEM_LOG.md](../kernel/SYSTEM_LOG.md)) | done (slice 29, Log Viewer); lines, not typed events |

## Slices driven by the console

The Command Prompt needs three kernel slices and some userland; each one is
recorded in [KERNEL_NATIVE_API.md](../kernel/KERNEL_NATIVE_API.md) when it
lands.

- **Slice 20 — `SXN_SYS_PIPE_CREATE`.** A native process creates an anonymous
  pipe and gets both ends. Until now the only way was to connect to a port.
- **Slice 21 — `SXN_SYS_SPAWN_EX`.** Start a child with exactly the handles
  the caller names: three standard handles and up to four more, placed at 3,
  4, 5 and 6 in the child, in order. `STARTUPINFO` plus the inherit list, in
  one request struct. Nothing else crosses.
- **Slice 22 — `SXN_SYS_TERMINATE` reaches descendants.** Having started a
  process tree is the right to end any process in it, which is what a job
  object gives Windows. Used for Ctrl+C: the console ends the foreground job
  its shell reports, never the shell itself.
- **Userland — `sxnwm.h`** grew the partial present a terminal needs so that
  a key costs a row and not the window (`sxnwm_submit_rects`), size requests
  and resizes, the close request, and the title and icon
  (`sxnwm_set_title`, `sxnwm_set_presentation`); and the resources compiled in
  (above).

## What the first game added

Nightwood ([NIGHTWOOD.md](NIGHTWOOD.md)) is the consumer of three additions,
none of them a kernel slice: everything they need was already open to SUN.

- **SxGL as platform code.** The 3D rasterizer makes no system call and is
  presented by the caller (`sxnwm_submit_full` here), so a SUN program links
  it like it links SxGFX ([SXGL.md](../desktop/SXGL.md)).
- **Sound, `sxn/sxnaudio.h`.** audiod gained a native port beside its UDP
  socket, and a SUN stream speaks the same datagrams over it in fixed-size
  records; with no daemon it writes the device. Asserted by `nativetest`
  (both paths) and `nightwood --selftest`.
- **Pointer capture, `sxnwm_set_pointer_capture`.** A request word in the
  surface header and a new event kind; `windowd` grants it only to the active
  window and drops it the moment that changes
  ([WM_SUBSYSTEM.md](../desktop/WM_SUBSYSTEM.md#pointer-capture)). Asserted by
  `windowd --selftest` (the motion of both device kinds) and
  `nightwood --selftest` (the camera it turns).

## Not there (deliberately)

A registry, signals (the kernel
has none; see Isolation D in [KERNEL_NATIVE_API.md](../kernel/KERNEL_NATIVE_API.md)),
a native `fork`, and the rest of the file surface below: positioned or
appending writes in one call, and setting a file's time, which POSIX lacks
too ([VFS-A](../roadmaps/open/VFS_ROADMAP.md#vfs-a--common-io-results-and-the-native-file-surface)).
Each one waits for a consumer, by rule 1.

Pending for parity: **changing a file's permission bits.** POSIX has
`chmod` and `fchmod` (Files' Executable box uses `chmod`); SUN has no call
for it yet. A SUN `chmod` command would also need the shell's current
directory, which a native child does not receive (`sxn_spawn_ex_in` reaches
only a POSIX child), so it waits for both.

## Files and small profile saves

`sxn_open_file(absolute_path, SXN_FILE_READ)` opens a regular file through the
VFS with the process credentials. Access 0 opens for query only and never
permits reading. Directories return `-EISDIR`; devices, relative paths and
unknown access flags return `-EINVAL`. Missing files return `-ENOENT` and
permission failures `-EACCES`. `sxn_read` advances the offset, may return a
partial read and returns 0 at EOF. Duplicates share the offset. Close with
`sxn_close`; process teardown also releases the handle. Compositord's cursor
catalog is the first consumer; `nativetest` covers the contract.

`SXN_FILE_WRITE`, alone or with `SXN_FILE_READ`, opens an existing file to
write it in place without emptying it, and `sxn_create_file` with
`SXN_CREATE_READ` or'd in gives a handle that reads too. `sxn_seek_file`
moves a handle's position from the start, the current position or the end,
past the end included (a write there leaves zeros in the gap), and returns
the new one, 64 bits wide; a position past what the file's volume can store
(4 GiB - 1 on SxFS v2 and FAT) is `-EINVAL`, and a size or a write past it
`-EFBIG`, never narrowed. `sxn_file_revision` identifies the current contents
of an open vnode. `sxn_write_if_unchanged` writes through the handle and
updates its expected revision. `sxn_delete_if_unchanged` removes a name
only while its revision and that of an optional witness name still match.
Files uses these operations during cross-volume moves. A revision is local
to a live vnode and can expire on cache eviction. `SXN_FILE_APPEND`, beside
`SXN_FILE_WRITE` (alone it is `-EINVAL`), makes every write through the
handle go to the file's end at that moment, whole, whoever grew it; the
position starts at 0 and a seek still moves it for reads
([the file contract](../kernel/FILESYSTEMS.md#the-file-contract)).
`sxn_set_file_size` cuts or
grows a file open for writing and leaves its position unchanged.
`sxn_read_at` and `sxn_write_at` read and write at a position given in the
call and leave the handle's own position where it was, so threads sharing a
handle, or a program that keeps its own positions, need no seek first
(`-ESPIPE` on a pipe, socket or device); `winhost` serves Win32 file reads
and writes with them ([slice 38](../kernel/KERNEL_NATIVE_API.md#slice-38-reading-and-writing-at-a-position)).
`sxn_query_file` answers what
`sxn_query_path` does for an open handle. `sxn_set_file_mode` changes the
permission bits of an open file or directory (its owner only, as `fchmod`), and
`sxn_query_file_id` says which node a handle is, so two handles are the same
file when their nodes are equal; the copy engine is their consumer
([slice 34](../kernel/KERNEL_NATIVE_API.md#slice-34-copying-files-from-sun)). `sxn_set_file_time` sets the
last-write time of an open file or directory (its owner only), so a copy keeps
its source's ([slice 36](../kernel/KERNEL_NATIVE_API.md#slice-36-a-files-last-write-time)). `sxn_delete_directory` removes an
empty directory: `-ENOTEMPTY`, `-ENOTDIR`, `-EBUSY` while it is held.
`sxn_make_link`, `sxn_read_link` and `sxn_query_link` make a symbolic link,
read its target and describe the link itself; every other call follows it,
and a listing describes a link as what it leads to
([slice 37](../kernel/KERNEL_NATIVE_API.md#slice-37-symbolic-links)).
`winhost`'s files are the consumer (WIN32.md, "Files"); `nativetest` covers
the contract.

`sxn_rename_noreplace` moves a file or directory within its volume and syncs
the result, like `sxn_rename_path`. It returns `-EEXIST` if another entry
occupies the destination. The kernel checks the destination as part of the
rename. Files and the desktop use it when moving an item.

`sxn_query_path(path, &info)` says what is at a path (type, size, date, owner,
permission bits) and needs only to reach it, as `stat`. `sxn_query_volume(handle,
&volume)` says whether those bits are the file's own
(`SXN_VOLUME_RECORDS_OWNERS`) or made up by a volume that stores none (FAT,
whose files all report 0644); the call is open to every subsystem, and POSIX's
`savanxp_volume_flags(fd)` is the copy engine's way to it. `sxn_open_directory`
and `sxn_read_directory` list a directory one `struct sxn_directory_entry` per
call, each with the same `info`, until 0; an entry removed while listing does
not make the listing skip another. `sxn_create_file(path, SXN_CREATE_NEW or
SXN_CREATE_ALWAYS)` opens a file for writing from offset 0, created 0600 when
missing or emptied (keeping its owner and mode); `sxn_write` appends to it and
`sxn_flush_file` makes it durable. `sxn_make_directory` makes a 0700
directory and `sxn_rename_path` renames within a volume, replacing a file at
the new path; both sync the volume before returning, so writing a file whole
under a temporary name and renaming it over the old one is a save that never
leaves the file half written. With `SXN_CREATE_EXECUTABLE` or'd in, a
file it creates is 0700, a program its owner can run: SxBASIC's Make SXE
writes executables that way ([SXBASIC_IMAGE.md](SXBASIC_IMAGE.md)). The file dialog
([FILE_DIALOG.md](../desktop/FILE_DIALOG.md)) and Log Viewer's Save Log... are
the consumers; `nativetest` covers the contract, including a refused
`CREATE_ALWAYS` that leaves the file it was refused on intact.

`sxn_write_file(absolute_path, bytes, count)` saves a complete small regular file
(up to `SXN_WRITE_FILE_MAX`, 4096 bytes), creating it with mode 0600 or replacing
existing contents while retaining ownership and permissions. The parent must
exist. The complete input is validated and copied before mutation, VFS write
permissions apply, and the containing volume is synced before success (0).
Empty contents truncate to zero. Invalid pointers, sizes, devices and relative
paths return `-EINVAL`, directories `-EISDIR`, and failed writes/sync `-EIO`.
It is not an atomic replacement API: I/O failure may leave incomplete contents.
The cursor profile is the first consumer and rejects invalid saves on startup.

`<sxn/sxncursor.h>` provides the session's query/select calls; the Mouse
Properties SUN program uses them without claiming the GPU. Replies distinguish
an unsuccessful apply from a successful apply whose save failed. See
[CURSORS.md](../desktop/CURSORS.md) for the pack and session contract.

`<sxn/sxneffects.h>` queries or sets the independent window/pointer shadow flags
through a bounded native object-port request. It uses the existing SUN handle,
identity, clock and stream calls, and reports apply and save status separately.
Display Properties is its consumer; `smoke effects-smoke` checks the effective
rendering and restart persistence. See
[Display Properties](../desktop/DISPLAY_PROPERTIES.md#effects).

## IPv4 socket foundation

SUN exposes TCP/UDP socket handles through `sxn_socket_create`,
`sxn_socket_bind`, `sxn_socket_connect`, `sxn_socket_status`,
`sxn_socket_sendto` and `sxn_socket_recvfrom`. They use the network core
without allocating POSIX subsystem state. `sxn_ipv4_endpoint` stores IPv4 as
`0xAABBCCDD` and the port in host byte order. UDP datagrams currently have a
1024-byte maximum; a short receive discards the remainder of that datagram.

TCP uses `sxn_read`/`sxn_write`, with partial counts, `-EAGAIN` for an operation
that needs retrying, zero for orderly EOF, `-ECONNREFUSED` for a rejected handshake,
`-ECONNRESET` for an established connection reset and
`-ETIMEDOUT` for exhausted retransmissions. `sxn_socket_connect` starts the SYN
exchange and returns `-EAGAIN` while pending. `sxn_socket_status` returns zero
only after establishment, `-EAGAIN` while pending and a retained negative error
on failure; an unconnected socket returns `-EINVAL`. Callers must query status
after connection readiness rather than treating readiness as success. A failed
connection wakes write/error interests, and its error remains available through
repeated status queries and I/O until a deliberate new connect attempt or close.
An expired `sxn_wait_io` only expires that wait: it does not cancel the connection
or replace its `-EAGAIN` status. The current SYN retry budget eventually aborts
an unanswered connection with `-ETIMEDOUT`; a caller's shorter navigation budget
still needs its own cancellation protocol.

`sxn_wait_io` waits on an array of `sxn_io_interest` and returns the first ready
index, or `-ETIMEDOUT`. Streams accept `SXN_IO_READ`, `SXN_IO_WRITE` and
`SXN_IO_ERROR`; EOF and socket failure also wake the waiter. Waitable objects
use zero interests and retain their usual acquisition semantics. Put a manual
reset event first to prioritize cancellation, and use monotonic remaining
budgets for repeated waits. Waiting retains the objects until completion;
cancel through the event rather than closing a socket in another thread.
`sxn_wait_many` keeps its existing readable-stream semantics.

Handles support `sxn_duplicate` and `sxn_close`; the last reference detaches an
established TCP stream for asynchronous graceful close, or cancels pending setup.
SUN connect/send operations perform bounded NIC setup steps and return
`-EAGAIN` during reset/link negotiation or ARP resolution; no socket operation
sleeps waiting for either. A route has a six-second monotonic budget (including
initialization), with ARP requests at most once per 250 ms. TCP queues its SYN
until the route is ready; UDP returns `-EAGAIN` without accepting the datagram,
so the caller retries after write/error readiness. Failed routes retain
`-ETIMEDOUT`, `-EIO` or `-ENODEV`; a new TCP connect starts a new route attempt.
Closing the last reference to an unestablished socket cancels its route state.
Cancellation events can interrupt `sxn_wait_io` throughout initialization and ARP. Device setup is
shared: canceling a socket does not reset the NIC used by other sockets.

The BSP heartbeat advances routes, retransmissions and asynchronous close even
without consumer calls or waits. Driver RX/TX work is bounded and serialized
with both SUN and POSIX socket operations by the kernel's global lock. FIN uses
the same retained single segment as data; close waits for accepted data to be
acknowledged before queuing FIN. Active close retains `TIME_WAIT` for 60 seconds;
unfinished orphan closes expire within 60 seconds. The 32-slot socket budget
includes detached close state; a full table reclaims the `TIME_WAIT` slot closest
to expiry, and returns `ENOMEM` only when every slot is live or still closing.
See [NETWORKING.md](../net/NETWORKING.md#closing-keeps-protocol-state-alive).
Names resolve through `sxn/sxndns.h`: a caller-owned resolver with a TTL
cache, source-checked UDP, a TCP retry for truncated replies and a cancel
event ([NETWORKING.md](../net/NETWORKING.md#name-resolution-sxndns)); the
`native-network` scenario asserts it against `tools/dns_fixture.py`. The default
resolver reads the system server with `NET_IOC_GET_DNS` on `/dev/net0`; callers
can still select a server with `sxndns_set_server`. TLS
remains a later browser milestone.

`./build.sh smoke native-network` exercises native UDP loopback, source
addresses, handle lifetime, cancellation, pending ARP, route timeout, TCP
establishment, partial reads and EOF against the local TCP fixture. It also
holds a host port bound without listening to provoke a deterministic refusal,
and drops every outgoing SYN through `NET_IOC_SET_TCP_FAULT` to exercise the
normal retransmission timeout. Independent SYN retries are checked during a
plain event timeout, and close cancels the retry. Two native threads verify
distinct concurrent streams under loss; another closes a connected handle while
readiness retains the object, then signals cancellation. `tcp-smoke` proves
independent data/FIN retransmission and actual TIME_WAIT expiry; the read-only
`NET_IOC_GET_TCP_LIFETIMES` query observes state without driving network progress.
The injector is reset before each test exits.

## Desktop pointer snapshot (P1)

`sxnwm_query_pointer` reports the desktop pointer, buttons, screen dimensions
and the client's content origin even outside its window or while another
window has focus. It reads a bounded seqlock snapshot: `EAGAIN` while a write
is in progress, `ENOSYS` on an older window server, `EINVAL` without a window
or output. All admitted session clients may use it; it exposes no key state.
`x11d` consumes it for X11 `QueryPointer`; `nativetest` and `linux-xclient`
assert it. POSIX has the equivalent `gfx_query_pointer`. See
[WM_SUBSYSTEM.md](../desktop/WM_SUBSYSTEM.md#desktop-pointer-query-p1).
