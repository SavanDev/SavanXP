# Windows File Manager on SSW — the third Win32 profile

> **Status: WF4 done (2027-01-01); WF5 is next.** This is the plan of
> the File Manager profile, the third named profile after Solitaire and
> WordPad ([WIN32.md](../../userland/WIN32.md#profiles)) and the first
> consumer of PE32+. Its inventory, the W0 record taken before any code, is
> [WIN32_WINFILE_PROFILE.md](../../userland/WIN32_WINFILE_PROFILE.md): its
> static imports, its Windows 10 trace and the decision on the C runtime.
> Every count and function name below comes from there. What SSW already
> is, is [WIN32.md](../../userland/WIN32.md).

## Objective

The official release of Microsoft's open-source File Manager,
`Winfile.exe` 10.4.0.0, unchanged, browses the SavanXP disk on the
desktop: its tree and directory windows, copy, move, delete and rename,
search, a file's properties, the views and the font. First the x86 build
on SSW's existing 32-bit path, then the x64 build as SSW's first 64-bit
(PE32+) program.

The binaries are the release's own, checked against the hashes in the
inventory. A build from source does not satisfy this goal: the decision on
[the C runtime](../../userland/WIN32_WINFILE_PROFILE.md#the-c-runtime-decided-2026-12-16)
keeps the rule that the user runs the program they downloaded, and every
program built with Visual Studio 2015 or later asks for the same DLLs.

## Decisions taken

### winfile is the next profile, x86 first (2026-12-16)

winfile comes before Space Cadet Pinball
([WIN32_PINBALL_PROFILE.md](../../userland/WIN32_PINBALL_PROFILE.md)),
which waits for it: Pinball needs the same C runtime and the same PE32+
work, and adds `winmm`, palettes and ANSI windows on top. The x86 build
goes first, on the 32-bit path SSW has, so the C runtime, the file system
and the frame are proven before the 64-bit layer changes under them. The
x64 build follows from the same source, so a difference between the two
runs is a PE32+ bug, not a program difference.

### The C runtime is SSW's own (2026-12-16)

Recorded in the inventory
([The C runtime: decided](../../userland/WIN32_WINFILE_PROFILE.md#the-c-runtime-decided-2026-12-16)):
`ucrtbase` from the source of SSW's `msvcrt`, `vcruntime140` mostly
forwarders to it, a small `msvcp140`, and the `api-ms-win-*` names
resolved by a table in the loader. No Visual C++ Redistributable is ever
required.

### Windows 10 is the reference (2026-12-16)

Windows XP cannot run these binaries (subsystem 6.0, the Universal CRT).
The fixtures of this profile are built here as for W1 to W5 and run on
Windows 10 22H2 x64, in the harness and on SavanXP; their expected output
is Windows 10's. The fixtures of the earlier profiles keep Windows XP's.
Where Windows 10 and Windows XP answer differently and both profiles
reach the call, the difference is written down in WIN32.md and resolved
there, not by changing an earlier expectation as a side effect.

Pixels are not compared with Windows 10: its themed frames and controls
are not what SSW draws. Each phase is proven by what the system answers
(output bytes, exit status, the files on disk), and the session's
captures are for looking, as `AGENTS.md` asks.

### What SSW does not provide, the program turns off

winfile checks every DLL it loads at run time and every function it
resolves with `GetProcAddress`, and disables the feature when it is
absent. The trace shows which ones it asks for. SSW provides none of these
for this profile, and each feature stays off:

| Asked for | Feature that stays off |
| --- | --- |
| `mpr.dll` (`WNet*`) | network drives |
| `ntshrui.dll` (`ShowShareFolderUI`) | sharing a folder |
| `acledit.dll` (`FMExtensionProcW`) | the Security menu |
| `uxtheme.dll` (`SetWindowTheme`) | Explorer's theme on the tree and list |
| `fmifs.dll` | format and disk copy |
| `kernel32!CreateSymbolicLinkW` | Symlink in the File menu |
| `ntdll!RtlSetProcessPlaceholderCompatibilityMode` | cloud-file placeholders |
| `kernel32!Wow64DisableWow64FsRedirection` and `Revert` | nothing: SSW has no redirection for the x86 build to turn off until WF8 brings two DLL sets |

`LoadLibraryW` of a DLL that does not exist fails with
`ERROR_MOD_NOT_FOUND`, and `GetProcAddress` of a name a DLL does not
export returns NULL with `ERROR_PROC_NOT_FOUND`, as on Windows. That is a
run-time lookup the program expects to fail, not an import: the rule that
an unimplemented import fails the load by name is unchanged.

### Where the tests find the binaries (2027-01-01)

`SAVANXP_WIN32_WINFILE` names the folder holding `Winfile_v10.4.0.0.zip` or
`x86/Winfile.exe`, checked against the inventory's SHA-256. Locally, CTest
never downloads anything and skips `win32-winfile-test` when the variable
is unset. In CI (`.github/workflows/ci.yml`), a step before `Host tests`
fetches the pinned MIT release archive into `/tmp/winfile`, verifies its
SHA-256, and exports `SAVANXP_WIN32_WINFILE=/tmp/winfile`. The rule that
Microsoft binaries never enter the repository, the image or the ISO holds
either way.

## Decisions to take

### Change notification

winfile's directory windows refresh when a folder changes, with
`FindFirstChangeNotificationW`, `FindNextChangeNotification` and
`FindCloseChangeNotification` waited on by its update thread (WF5). SUN
has no way to watch a folder, and [`AGENTS.md`](../../../AGENTS.md)'s
rule is that no call enters SUN because Windows has one: it enters when a
SavanXP program needs it. `winhost` is that program here, and Files would
be the second. The choices:

- **A SUN slice that watches a folder** (a handle that becomes ready when
  a name in the folder is created, removed, renamed or written), with its
  `nativetest` assertion, the POSIX runtime's counterpart for parity, and
  Files as a second consumer. The [drivers
  roadmap](DRIVERS_ROADMAP.md) already names generation-based change
  notification as SUN work.
- **`winhost` checks the folder when the program waits**: the handle is
  signalled when a listing taken at `FindFirstChangeNotificationW` differs
  from a new one. No SUN call, but a wait that reads a folder each time,
  which the kernel-lock rule makes a measured cost, not a free one.

Recommended: the SUN slice, decided before WF5 starts.

### The Properties verb

On Windows 10, File > Properties is one `ShellExecuteExW` with the
`properties` verb, and the shell draws the sheet (the trace). SSW's
`shell32` has `ShellExecuteExW` and `comctl32` has property sheets, so the
recommended answer is a General page drawn by SSW's `shell32` (name, type,
folder, size, dates, attributes), the one page whose data SSW has. The
alternative, failing the verb, leaves winfile showing an error. Decided
before WF6.

### Where the tests find the binaries

The release is MIT-licensed and fetched from a pinned URL, so a test could
download it into the build directory, check the SHA-256 against the
inventory, and run in CI, which no earlier profile could. The rule that
Microsoft binaries never enter the repository, the image or the ISO
holds either way; the question is whether CI fetches them or a test finds
them only through `SAVANXP_WIN32_FIXTURES`, like `sol.exe`. Decided before
WF2, the first phase that loads the program.

### Where the tests find the binaries

The release is MIT-licensed and fetched from a pinned URL, so a test could
download it into the build directory, check the SHA-256 against the
inventory, and run in CI, which no earlier profile could. The rule that
Microsoft binaries never enter the repository, the image or the ISO
holds either way; the question is whether CI fetches them or a test finds
them only through `SAVANXP_WIN32_FIXTURES`, like `sol.exe`. Decided before
WF2, the first phase that loads the program.

## What the rest of the system gets

[Feature parity between subsystems](../../../AGENTS.md#feature-parity-between-subsystems)
applies: what this profile adds to SSW that other subsystems lack is added
to them too.

- **Watching a folder**, if the decision above takes the SUN slice: SUN,
  the POSIX runtime, and Files refreshing a window it shows.
- **PE32+** in SSW's parser and loader, and a 64-bit `winhost` path where
  the gate is a call. Nothing outside SSW changes for it, except a SUN
  call to set a thread's GS base if SUN lacks one (WF8).
- **The Universal CRT** for every later Windows program, Pinball first.

## Phases

Each phase is one or more commits that leave the tree green, with fixtures
built here that give the same output on Windows 10, in the build-host
harness and on SavanXP. A test that needs the program's binaries is
skipped without them, and reported as skipped.

```text
WF1 ─► WF2 ─┬─► WF3 ─┐
            ├─► WF4 ─┼─► WF6 ─► WF7 ─► WF8 ─► WF9 ─► WF10
            └─► WF5 ─┘
```

WF3, WF4 and WF5 touch different DLLs and can go in any order once WF2
loads the program; WF6 needs the frame, the files and the threads.

### WF1 — the C runtime

**Done (2026-12-17).** As built: [The C runtimes](../../userland/WIN32.md#the-c-runtimes)
and [API sets](../../userland/WIN32.md#api-sets) in WIN32.md. One change
to the plan below: `vcruntime140` links `msvcrt`'s exception sources
instead of forwarding them, because `lld-link` gives a forwarded `stdcall`
name (`_CxxThrowException`) a `cdecl` symbol in the import library; only
the `mem` and wide string functions and `_purecall` forward. `ucrt.exe`
writes the same bytes and status on Windows 10 (with Microsoft's
redistributable 14.44.35211 installed), in `win32-harness-test` and in
`win32-hello`; `win32-pe-test` checks the table, and `missingapiset.exe` the
unknown name refused by name.

Size M to L.

- **`ucrtbase.dll`** built from `subsystems/win32/dlls/msvcrt` with a
  version test, not a copy of the source: the UCRT start-up and exit
  (`_set_app_type`, `_configure_narrow_argv` and `_wide_argv`,
  `_initialize_narrow_environment`, `_get_narrow_winmain_command_line`,
  `_initterm`, `_initterm_e`, `_initialize_onexit_table`,
  `_register_onexit_function`, `_crt_atexit`,
  `_register_thread_local_exe_atexit_callback`, `_seh_filter_exe`, `exit`,
  `_exit`, `_cexit`, `_c_exit`, `terminate`,
  `_invalid_parameter_noinfo_noreturn`, `_controlfp_s`); the heap
  (`malloc`, `calloc`, `free`, `_callnewh`, `_set_new_mode`); the string
  set the inventory lists; `__stdio_common_vswprintf` and its `_s` form
  over `dlls/common/wformat.c`, with the options word and the locale;
  `__p__commode`, `_set_fmode`, `_configthreadlocale`,
  `__setusermatherr`.
- **`vcruntime140.dll`**: forwarders to `ucrtbase` for what the shared
  source has (`memcpy`, `memmove`, `memset`, `wcsrchr`, `wcsstr`,
  `_CxxThrowException`, the `__std_exception_*` and `__current_exception*`
  helpers), and its own `__CxxFrameHandler3` (the VC8 tables `msvcrt`
  already reads) and `_except_handler4_common` (SEH4: the scope table
  encoded with the security cookie). No trace reached the last two, but
  any `__try` or C++ throw in the program needs them.
- **`msvcp140.dll`**: `std::_Xlength_error` and `std::_Xout_of_range`,
  which throw.
- **API set names in the loader.** A DLL name that starts with `api-` or
  `ext-` goes through a fixed table before the search; an unknown one fails
  the load as a missing DLL does, naming it. The table holds the
  `api-ms-win-crt-*` names.

**Done when:** a UCRT fixture built here, importing through the
`api-ms-win-crt-*` names, `vcruntime140` and `msvcp140` (wide `printf`
with its options, the environment and command line, exit functions in
order, a `__try` scope and a C++ throw caught by type), writes the same
bytes with the same status on Windows 10, in `win32-harness-test` and in
`win32-hello`; and `win32-pe-test` covers an import through an API set
name, and one through an unknown name refused by name.

### WF2 — loading winfile (x86)

**Done (2027-01-01).** Every load-time import (367 functions, 6 by ordinal,
from 18 DLLs) resolves: `declared.py` now supports optional `@ORDINAL`
exports (and keeps C++ `@` names intact); `comctl32` (#2 `MenuHelp`, #4
`GetEffectiveClientRect`), `shell32` (#42 `IsLFNDriveW`, #66 `IsNetDrive`)
and the new declared-only `version.dll` and `oleaut32.dll` (#94, #185) are
installed in `system32`. `pe_allows_seh_handler` now accepts MSVC 14+
`LOAD_CONFIG` directories whose data-directory size is `0x40` while the
struct's own size (`0xC0`) fits in the image, allowing all 8 SafeSEH
handlers. To keep the declared-call report empty before the first window
call (`CreateWindowExW`), the 10 pre-window functions reached in the W0
trace were written (`IsProcessorFeaturePresent`, `InitializeSListHead`,
`SetUnhandledExceptionFilter`, `GetEnvironmentVariableW`,
`GetPrivateProfileStringW`, `GetPrivateProfileIntW`, `GetVersionExW`,
`CreateDIBitmap`, `SetWindowsHookW`, `RegisterClassA`).
`win32-winfile-test` (via `SAVANXP_WIN32_WINFILE`, fetched by SHA-256 in
CI and skipped locally when unset) checks parsing, relocation, SafeSEH,
and execution under `win32-harness` both at `0x00400000` and with
`--relocate`, reaching `user32.dll!DefFrameProcW` as the first declared
call.

Size M.

- **Every load-time import resolves**, 367 of them: what the trace reached
  is written in the phase that owns it; the rest is declared
  ([WIN32.md](../../userland/WIN32.md#declared-entry-points)) and reports
  its first call.
- **Ordinal exports.** `comctl32` #2 `MenuHelp` and #4
  `GetEffectiveClientRect`, `shell32` #42 `IsLFNDriveW` and #66
  `IsNetDrive`, `oleaut32` #94 and #185: SSW's `.def` files gain ordinals
  for exactly these, and the generator of declared entry points learns
  them. The loader already resolves imports by ordinal.
- **Two new DLLs**, `version.dll` and `oleaut32.dll`, declared only: no
  trace reaches them.
- The image at its preferred `0x00400000` is taken by `winhost`, so it is
  relocated, as `msls31.dll` is; the SafeSEH table (8 handlers) is checked;
  the Control Flow Guard flags are ignored, as before Windows 8.1.
- The run-time lookups of [the table above](#what-ssw-does-not-provide-the-program-turns-off)
  fail as on Windows.

**Done when:** with the binaries present, a host test loads the x86
`Winfile.exe` with every import resolved, runs the UCRT start-up and the
program's own up to its first window call, and its declared-call report
names nothing reached before it; skipped without the binaries.

### WF3 — the frame

**Done (2027-01-01).** Implemented MDI (`MDICLIENT`, `DefFrameProcW`,
`DefMDIChildProcW`, `TranslateMDISysAccel`, Z-order `WM_MDINEXT` and
`WM_MDIDESTROY`, Window menu child list and checkmarks, floor-divided tile
and cascade, maximized child title and 4-item merged frame menu bar),
`comctl32` bars and ordinals (`CreateToolbarEx`, `CreateStatusWindowW`,
`MenuHelp` @2 sending `SB_SETTEXTW` before `SB_SIMPLE(TRUE)`,
`GetEffectiveClientRect` @4 checking `WS_VISIBLE` style), `gdi32!GetLayout`,
`user32` helpers (`DrawFrameControl`, `CharLowerW`, `CharUpperBuffW`,
`GetDoubleClickTime`, `InternalGetWindowText`, `DestroyIcon`, `SetCursor`,
`wvsprintfW`), and multi-select/multi-column owner-drawn `ListBox`
(`LBS_EXTENDEDSEL`, `LBS_MULTICOLUMN`). `mdi.exe` matches Windows 10 22H2
byte for byte (`expected/mdi.out`), in `win32-harness-test`, and in
`win32-hello`. `advapi32/declared.txt` now returns `ERROR_NO_MORE_ITEMS`
(259) for `RegEnumKeyW`/`RegEnumKeyExW`, so `x86/Winfile.exe` runs past
WF3 through `GetDriveTypeW` (first declared call) to
`FindFirstChangeNotificationW`, opens its MDI frame, and exits with status
0 on both preferred base and `--relocate` in `win32-winfile-test`.

Size L.

The first MDI program on SSW.

- **MDI:** the `MDICLIENT` class, `DefFrameProcW`, `DefMDIChildProcW`,
  `TranslateMDISysAccel`, the Window menu's list of children, cascade and
  tile, maximised children sharing the frame's menu bar.
- **The bars:** `CreateToolbarEx` and `CreateStatusWindowW` over the
  toolbar and status bar `comctl32` has; `MenuHelp` (#2) for the status
  line of a menu item; `GetEffectiveClientRect` (#4).
- **`user32`**: `DrawFrameControl`, `CharLowerW`, `CharUpperBuffW`,
  `GetDoubleClickTime`, `InternalGetWindowText`, `RegisterClassA` (the
  one ANSI class), `SetWindowsHookW`, `DestroyIcon`, `SetCursor`,
  `wvsprintfW`; the owner-drawn list boxes of the tree and directory panes
  and the drive bar.
- **`gdi32`**: `GetLayout` (left to right; the Hebrew resources are not
  this profile's) and `CreateDIBitmap`.

**Done when:** an MDI fixture (a frame, three children, maximise and
restore, cascade and tile, the Window menu, a toolbar and a status bar with
menu help) writes the same message log and layout on Windows 10, in the
harness and on SavanXP.

### WF4 — drives and files

**Done (2027-01-01).** Bumped `SXW_ABI_VERSION` to `13u` with
`SXW_SVC_PATH_SET_WRITABLE` (`67`), `SXW_SVC_VOLUME_SPACE` (`68`, over
`statvfs` in the harness and `sxn_storage_snapshot` in `winhost`), and
`SXW_SVC_REG_ENUM_KEY` (`69`, over `sxw_reg_enum_key` in `registry.c`).
Implemented `kernel32` (`GetDriveTypeW`, `GetDiskFreeSpaceExW`,
`FindFirstFileExW`, `CompareFileTime`, `CopyFileExW` with progress/cancel/quiet,
`CopyFileW`, `SetFileAttributesW`, `GetNumberFormatW`,
`WritePrivateProfileStringW`), `shell32` (`IsLFNDriveW` `#42` returning `TRUE`
when `GetVolumeInformationW` fails as on Windows 10, `IsNetDrive` `#66`),
`advapi32` (`RegOpenKeyW`, `RegEnumKeyW`), and `shlwapi` (`StrCpyNW`,
`StrRChrW`). `wf4.exe` matches Windows 10 22H2 byte for byte
(`expected/wf4.out`, 1,017 bytes), in `win32-harness-test`, and in
`win32-hello`. `win32-winfile-test` now runs `x86/Winfile.exe` through WF4
with exit status `0x00000000` on both preferred base and `--relocate`, with
`kernel32.dll!FindFirstChangeNotificationW` (WF5) as the sole declared call.

KVM `smp-stats:` / `timer-stats:` (`win32-hello`, 2 cores):

- **Before WF4** (`win32-hello.788117.serial.log`): boot lost `17%`/`13%`
  (max hold `33203 us`); steady lost `0%–8%`, peak hold `55981 us`
  (`syscall #4130 native`).
- **After WF4** (`win32-hello.819315.serial.log`, including `wf4.exe`'s
  500-entry `FindFirstFileExW` walk of `C:`): boot lost `16%`/`11%` (max hold
  `36983 us`); `wf4.exe` window lost `4%` (`87 ms`), max hold `16620 us`;
  steady lost `0%–8%`, peak hold `44763 us` (`syscall #4130 native`). No
  regression in longest hold or lost ticks.

Size M.

- **Drives**: `GetLogicalDrives` keeps answering C: and Z:;
  `GetDriveTypeW` (fixed for both), `GetDiskFreeSpaceExW` from the volume
  under each, `IsLFNDriveW` (#42) and `IsNetDrive` (#66).
- **Listing**: `FindFirstFileExW` (the basic info level and the
  large-fetch flag, which only tunes Windows), `CompareFileTime`.
- **Operations**: `CopyFileExW` with its progress routine and cancel,
  `SetFileAttributesW` within what SxFS keeps, and the rename, move and
  delete paths winfile takes; `GetNumberFormatW` for sizes in the
  locale; `GetVersionExW`, `GetEnvironmentVariableW`,
  `InitializeSListHead`, `IsProcessorFeaturePresent`.
- **Settings**: `GetPrivateProfileIntW`, `GetPrivateProfileStringW`,
  `WritePrivateProfileStringW` on the program's ini file; `RegOpenKeyW`
  and `RegEnumKeyW`.
- **The Go To index walks the whole drive at start-up** (the trace: tens
  of thousands of directory reads). Each read is a host call that reaches
  SxFS, so the walk is measured with `smp-stats:` and `timer-stats:` under
  KVM before and after, as the kernel-lock rule asks; a longer longest
  hold or lost ticks is a regression of this phase.

**Done when:** a files fixture (drive types and free space, a listing with
`FindFirstFileExW`, a copy with progress and a cancelled one, attributes,
a rename and a delete, numbers in the locale) writes the same bytes on
Windows 10, in the harness and on SavanXP, run from a folder on C: so no
drive letter or serial is printed; and the measurement above is recorded.

### WF5 — the background threads

Size M to L. Needs the [change notification](#change-notification)
decision.

- winfile's update, directory-reader, copy, search and Go To threads under
  [guest threads take turns](WIN32_WORDPAD_ROADMAP.md#guest-threads-take-turns-2026-11-25):
  eight threads ran the program's code in the trace, against WordPad's
  two. A thread that walks a drive calls the host on every folder, so it
  gives up the turn often; the phase confirms that no thread spins in
  guest code.
- `MsgWaitForMultipleObjects` on the main thread, `PostMessageW` from the
  others, `SwitchToThread`.
- **Change notification**: `FindFirstChangeNotificationW`,
  `FindNextChangeNotification` and `FindCloseChangeNotification` as
  waitable handles, over whichever answer the decision gives.

**Done when:** a threads fixture (a reader thread filling a window by
posted messages while the main thread waits in
`MsgWaitForMultipleObjects`, and a change notification signalled by a file
created from another thread, then re-armed) writes the same bytes on
Windows 10, in the harness and on SavanXP at `--smp 1` and `--smp 4`.

### WF6 — the shell and the dialogs

Size M. Needs the [Properties](#the-properties-verb) decision.

- `ShellExecuteExW` with the `properties` verb, answered as decided;
  `ExtractIconExW` (the x64 build calls it at start-up) and `DrawIconEx`.
- The program's own dialogs: Copy, Move, Delete and its confirmation,
  Rename, Search and its results window, Go To Directory, Confirmation
  and Additional Preferences; Font through `ChooseFontW`, which SSW's
  `comdlg32` has, loaded with `LoadLibraryW` by full path.
- The language: the resources have no Spanish, so the program shows its
  English ones, as on Windows; `SetThreadUILanguage` answers without
  changing that.

**Done when:** a shell fixture (`ShellExecuteExW` with `properties` on a
file, returning as Windows 10's does, and `ExtractIconExW` on an
executable and on a DLL) writes the same bytes on Windows 10, in the
harness and on SavanXP.

### WF7 — winfile x86

Size M.

- The recorded session of the trace, scripted: start, maximise, open a
  window on C:, walk to a test folder, copy a file into a subfolder,
  delete it with confirmation, rename another, search for `*.txt`,
  Properties, All File Details and Sort by Size, a new font size, exit.
- From the Start menu and from Files, as Solitaire and WordPad.
- A catalog entry on the website once it runs.

**Done when:** the session runs in the harness and on SavanXP under a
smoke scenario registered in `tools/smoke_catalog.py`; the program exits
with status 0; the test folder's listing afterwards (names, sizes) equals
the Windows 10 run's; the declared-call report names nothing; and
`./tools/shoot.sh` captures of each step are looked at beside the
Windows 10 references.

### WF8 — PE32+ and the 64-bit gate

Size L.

- **The parser and loader accept PE32+ for AMD64**: the 64-bit optional
  header, `IMAGE_REL_BASED_DIR64`, 64-bit thunks and TLS, high-entropy
  ASLR bases. `win32-pe-test`'s built image and malformed corpus gain a
  PE32+ twin.
- **A second build of every SSW DLL as PE32+**, with `windows.h`'s
  pointer-sized types made LLP64 (`ULONG_PTR`, `LONG_PTR`, `WPARAM`,
  `LPARAM`, `LRESULT`) and every structure holding them checked;
  `GetWindowLongPtrW` and `SetWindowLongPtrW` as functions.
- **The gate becomes a call**, with the change from the Microsoft x64
  convention to the System V one at the boundary with `winhost`.
- **The TEB in GS.** SavanXP saves both bases per thread; if SUN has no
  call for a thread to set its GS base, this phase adds it, with its
  `nativetest` assertion.
- **Two DLL sets**: the 64-bit DLLs in `System32`, the 32-bit ones in
  `SysWOW64`, the loader choosing the set by the executable's machine. The
  x86 build's `Wow64DisableWow64FsRedirection` and `Revert` are then
  written, for the one place it uses them.

**Done when:** the W1 fixtures (`hello.exe`, `startup.exe`, `resource.exe`)
built as PE32+ write the same bytes as their x86 builds on Windows 10, in
the harness and on SavanXP, under KVM; and `win32-pe-test` passes with the
PE32+ corpus.

### WF9 — exceptions from unwind tables

Size M to L.

- `.pdata` and `.xdata`: `RtlLookupFunctionEntry`, `RtlVirtualUnwind`,
  `RtlCaptureContext`, and dispatch that walks frames by their unwind
  codes instead of the `fs:[0]` chain; `RtlUnwindEx`.
- `__C_specific_handler` for `__try`, and `vcruntime140_1`'s
  `__CxxFrameHandler4` for C++, with the compressed FH4 tables.
- An exception nobody catches ends the process with Windows 10's status.

**Done when:** WP2's `sehscope.exe` and `cxxthrow.exe` and WF1's UCRT
fixture, built as PE32+, write the same bytes as on Windows 10, in the
harness and on SavanXP.

### WF10 — winfile x64

Size S to M.

The x64 build through WF7's session. What differs from the x86 run is a
PE32+ bug by construction, since both builds come from one source.

**Done when:** WF7's scenario passes with the x64 binary, on SavanXP under
KVM, with the same listing afterwards and status 0.

## Not promised

Network drives and sharing, the Security menu, format and disk copy,
symbolic and hard links, compression, File Manager extensions, printing,
help, right-to-left layout, and Explorer's theme. Each is asked for at run
time, and the program turns it off when it is absent.
