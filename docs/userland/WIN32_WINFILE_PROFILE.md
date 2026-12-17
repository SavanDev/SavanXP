# Win32 profile: Windows File Manager (`winfile`)

> **Status: static inventory recorded (2026-12-13); run-time trace and
> reference captures taken on Windows 10 (2026-12-16); planned in
> [WIN32_WINFILE_ROADMAP.md](../roadmaps/open/WIN32_WINFILE_ROADMAP.md),
> nothing implemented.** This is the W0 record of the third Win32 profile,
> taken as
> [the profile rule](WIN32.md#profiles) asks
> before any code. Unlike Solitaire and WordPad, the program is open source
> (MIT), and it ships as PE32 and PE32+ builds from one source: it is the
> candidate first consumer of PE32+ on SSW. None of the files below, nor any
> capture or log taken from them, is in this repository.

The API surface of the profile is what the files below import and what a
recorded session calls. A function that is not in this document is not
written.

## The files

The official release `v10.4.0.0` of
[microsoft/winfile](https://github.com/microsoft/winfile) (the zip
`Winfile_v10.4.0.0.zip`, 2025-02-22), and the source at the same tag
(`63ec2cc`). Read with `llvm-readobj`; nothing was executed. The release
also carries an ARM64 build, out of scope.

| | `x86/Winfile.exe` | `x64/Winfile.exe` |
| --- | --- | --- |
| SHA-256 | `996a1d1adee3497ac3dc29f2582029f2784fd4eeda39d90ad7c133038cd80205` | `d23fc52d2259221a84d0475ce5e750f8824681d5e3e40e60f9184a95b32e483e` |
| Size | 935,504 bytes | 971,848 bytes |
| Format | PE32, i386 | PE32+, AMD64 |
| Link time | 2025-02-18 | 2025-02-18 |
| Linker | MSVC 14 (Visual Studio 2015 or later) | same |
| Subsystem | GUI 6.0 (Vista) | GUI 6.0 |
| Image base | `0x00400000`, dynamic base | `0x140000000`, dynamic base, high-entropy VA |
| Sections | `.text .rdata .data .rsrc .reloc` | the same plus `.pdata` |

What the loader must honour:

- **Both images have relocations** and ask for a dynamic base, so neither
  needs its preferred address. The x86 image prefers `0x00400000`, where
  `winhost` itself is linked: the loader's rule for an occupied base covers
  it, as it does for `msls31.dll`.
- **No delay imports, no TLS directory, no exports.** Every DLL the program
  reaches that is not in its import table is loaded with `LoadLibrary`
  (below).
- **A load configuration in both.** The x86 one has a SafeSEH table of 8
  handlers, which SSW already checks. Both set Control Flow Guard flags
  (`GuardFlags 0x17500`, 80 and 70 functions); Windows before 8.1 ignores
  them, and so can SSW.
- **The x64 image has `.pdata`**: its exceptions are dispatched from unwind
  tables, not from a frame chain (see [What x64 adds](#what-x64-adds)).
- **A manifest** asks for Common Controls 6.0 and declares Vista to
  Windows 10 compatibility and `longPathAware`. SSW has no activation
  contexts; its single `comctl32` answers either way.

## Imports

Both builds import from the same 18 DLLs (19 for x64), 367 functions in the
x86 build and 372 in the x64 one, 377 distinct names together. The table
counts them against what SSW exports today: **written** is in the DLL's
`.def`, **declared** in its `declared.txt` (an entry point that only reports
itself, [WIN32.md](WIN32.md#declared-entry-points)), **missing** neither.

| DLL | x86 | x64 | Written | Declared | Missing |
| --- | --- | --- | --- | --- | --- |
| `user32` | 136 | 138 | 115 | 8 | 15 |
| `kernel32` | 118 | 121 | 80 | 12 | 29 |
| `gdi32` | 22 | 22 | 19 | | 3 |
| `advapi32` | 10 | 10 | 3 | 1 | 6 |
| `ole32` | 7 | 7 | 7 | | |
| `shell32` | 7 | 7 | 2 | | 5 |
| `shlwapi` | 7 | 7 | | | 7 |
| `comctl32` | 4 | 4 | | | 4 |
| `version` (new DLL) | 3 | 3 | | | 3 |
| `oleaut32` (new DLL) | 2 | 2 | | | 2 |
| `vcruntime140` (new DLL) | 12 | 11 | | | 13 |
| `vcruntime140_1` (new DLL, x64) | | 1 | | | 1 |
| `msvcp140` (new DLL) | 2 | 2 | | | 4 |
| `api-ms-win-crt-runtime-l1-1-0` | 18 | 17 | | | 18 |
| `api-ms-win-crt-string-l1-1-0` | 8 | 9 | | | 9 |
| `api-ms-win-crt-heap-l1-1-0` | 5 | 5 | | | 5 |
| `api-ms-win-crt-stdio-l1-1-0` | 4 | 4 | | | 4 |
| `api-ms-win-crt-locale-l1-1-0` | 1 | 1 | | | 1 |
| `api-ms-win-crt-math-l1-1-0` | 1 | 1 | | | 1 |
| **Total** | **367** | **372** | **226** | **21** | **130** |

What the table says:

- **The Windows API is mostly there.** Of the 316 names `user32`,
  `kernel32`, `gdi32`, `advapi32`, `ole32`, `shell32`, `shlwapi` and
  `comctl32` import, 226 are written and 21 declared: WordPad's work covers
  most of the frame, the menus, the dialogs, files, locale and OLE drag and
  drop.
- **The C runtime is the new front.** 56 of the 130 missing names are the
  Universal CRT (`api-ms-win-crt-*`, through API set names), the Visual C++
  runtime (`vcruntime140`, `vcruntime140_1`) and the C++ library
  (`msvcp140`). SSW has only the Windows XP `msvcrt.dll`. Those DLLs are
  Microsoft redistributables: they are never copied in, so SSW would write
  its own, as it wrote `msvcrt`. How is
  [decided below](#the-c-runtime-decided-2026-12-16).
- **The API set names need a loader rule.** Windows 10 resolves
  `api-ms-win-crt-*-l1-1-0.dll` to `ucrtbase.dll` through its API set
  schema; SSW's loader has no such mapping yet
  ([decided below](#the-c-runtime-decided-2026-12-16)).

### What each build imports alone

| Only x86 | Only x64 |
| --- | --- |
| `vcruntime140!__CxxFrameHandler3`, `_except_handler4_common` | `vcruntime140!__C_specific_handler`, `vcruntime140_1!__CxxFrameHandler4` |
| `api-ms-win-crt-runtime!_controlfp_s` | `kernel32!RtlCaptureContext`, `RtlLookupFunctionEntry`, `RtlVirtualUnwind` |
| | `user32!GetWindowLongPtrW`, `SetWindowLongPtrW` (macros over `GetWindowLongW` in x86) |
| | `api-ms-win-crt-string!strcmp` (inlined in x86) |
| `msvcp140!?_Xlength_error@std@@YAXPBD@Z`, `?_Xout_of_range@...PBD@Z` | the same two with `PEBD` (64-bit pointer mangling) |

Everything else is the same name in both. The difference is the exception
model, and it is the whole of what the x64 build asks beyond the x86 one at
the import level.

### Missing and declared, by DLL

Imported by ordinal, resolved against Wine's export tables: `comctl32` #2
`MenuHelp` and #4 `GetEffectiveClientRect`; `shell32` #42 `IsLFNDriveW` and
#66 `IsNetDrive`; `oleaut32` #94 `VarDateFromStr` and #185
`VariantTimeToSystemTime`. SSW's `.def` files export by name only today, so
these six need ordinal exports.

| DLL | Missing | Declared, would have to be written if reached |
| --- | --- | --- |
| `user32` | `CharLowerW`, `CharUpperBuffW`, `DragObject`, `DrawFrameControl`, `DrawIcon`, `DrawIconEx`, `GetClassNameA`, `GetDoubleClickTime`, `GetWindowLongPtrW`, `InsertMenuA`, `InternalGetWindowText`, `IsWindowUnicode`, `RegisterClassA`, `SetWindowLongPtrW`, `SetWindowsHookW` | `CharNextW`, `CharUpperW`, `DefFrameProcW`, `DefMDIChildProcW`, `DestroyIcon`, `SetCursor`, `TranslateMDISysAccel`, `wvsprintfW` |
| `kernel32` | `CompareFileTime`, `CopyFileExW`, `CreateDirectoryExW`, `CreateHardLinkW`, `DeviceIoControl`, `ExpandEnvironmentStringsW`, `FindCloseChangeNotification`, `FindFirstChangeNotificationW`, `FindFirstFileExW`, `FindNextChangeNotification`, `GetCompressedFileSizeW`, `GetDiskFreeSpaceExW`, `GetDriveTypeW`, `GetEnvironmentVariableW`, `GetFileInformationByHandle`, `GetNumberFormatW`, `GetVersionExW`, `InitializeSListHead`, `IsDebuggerPresent`, `IsProcessorFeaturePresent`, `LocalSize`, `SetThreadLocale`, `SetThreadUILanguage`, `SwitchToThread`, `VerLanguageNameW`, `WriteProfileStringW`; x64 only `RtlCaptureContext`, `RtlLookupFunctionEntry`, `RtlVirtualUnwind` | `CopyFileW`, `FormatMessageW`, `GetPrivateProfileIntW`, `GetPrivateProfileStringW`, `GetShortPathNameW`, `GetTempPathW`, `IsDBCSLeadByte`, `SetFileAttributesW`, `SetUnhandledExceptionFilter`, `TerminateProcess`, `UnhandledExceptionFilter`, `WritePrivateProfileStringW` |
| `gdi32` | `CreateDIBitmap`, `GetLayout`, `SetLayout` | |
| `advapi32` | `RegEnumKeyExW`, `RegEnumKeyW`, `RegFlushKey`, `RegOpenKeyW`, `RegQueryValueW`, `RegSetValueW` | `RegDeleteKeyW` |
| `shell32` | `ExtractIconExW`, `SHFormatDrive`, `ShellExecuteW`, #42, #66 | |
| `shlwapi` | `PathAppendW`, `PathFileExistsW`, `PathFindExtensionW`, `PathIsDirectoryW`, `StrChrW`, `StrCpyNW`, `StrRChrW` | |
| `comctl32` | `CreateStatusWindowW`, `CreateToolbarEx`, #2, #4 | |
| `version` | `GetFileVersionInfoSizeW`, `GetFileVersionInfoW`, `VerQueryValueW` | |
| `oleaut32` | #94, #185 | |

The C runtime's missing names, which are all of what those DLLs import:

- **`vcruntime140`**: `_CxxThrowException`, `__current_exception`,
  `__current_exception_context`, `__std_exception_copy`,
  `__std_exception_destroy`, `memcpy`, `memmove`, `memset`, `wcsrchr`,
  `wcsstr`, and the frame handlers above.
- **`msvcp140`**: the two `std::_X*` throw helpers, reached when a
  `std::vector` or `std::wstring` in `wfgoto.cpp` overflows.
- **`api-ms-win-crt-runtime`**: the start-up and exit of a UCRT program
  (`_configure_narrow_argv`, `_initialize_narrow_environment`,
  `_get_narrow_winmain_command_line`, `_initterm`, `_initterm_e`,
  `_initialize_onexit_table`, `_register_onexit_function`, `_crt_atexit`,
  `_register_thread_local_exe_atexit_callback`, `_set_app_type`,
  `_seh_filter_exe`, `_cexit`, `_c_exit`, `_exit`, `exit`, `terminate`,
  `_invalid_parameter_noinfo_noreturn`; x86 also `_controlfp_s`).
- **`api-ms-win-crt-string`**: `_wcsicmp`, `_wcslwr_s`, `strcmp`, `tolower`,
  `wcscpy_s`, `wcsncat_s`, `wcsncmp`, `wcsncpy_s`, `wcstok_s`.
- **`api-ms-win-crt-heap`**: `malloc`, `calloc`, `free`, `_callnewh`,
  `_set_new_mode`.
- **`api-ms-win-crt-stdio`**: `__stdio_common_vswprintf`,
  `__stdio_common_vswprintf_s`, `__p__commode`, `_set_fmode`.
- **`api-ms-win-crt-locale`** `_configthreadlocale`;
  **`api-ms-win-crt-math`** `__setusermatherr`.

The wide `printf` family already exists in `dlls/common/wformat.c`; the UCRT
entry `__stdio_common_vswprintf` takes an options word and a locale on top of
it.

## Loaded at run time

From the source, not the import table, and checked against both release
binaries (the names each one passes to `GetProcAddress`, read with REA on
2026-12-17). Every one is optional: the program checks the result and
disables the feature when it is absent.

| What | DLL | Used for |
| --- | --- | --- |
| `CreateSymbolicLinkW`, `GetLocaleInfoEx`, `LocaleNameToLCID`, `Wow64DisableWow64FsRedirection`, `Wow64RevertWow64FsRedirection` | `kernel32` (`GetModuleHandle`) | links, locale by name, and turning off WoW64 file-system redirection when the 32-bit build browses `System32` |
| `RtlSetProcessPlaceholderCompatibilityMode` | `ntdll` | cloud-file placeholders |
| `SetWindowTheme` | `uxtheme` | the tree and list views' Explorer theme |
| `ChooseFontW`, `GetOpenFileNameW` | `comdlg32` | font and file dialogs |
| `WNetCloseEnum`, `WNetConnectionDialog2`, `WNetDisconnectDialog2`, `WNetEnumResourceW`, `WNetFormatNetworkNameW`, `WNetGetConnection2W`, `WNetGetDirectoryTypeW`, `WNetGetLastErrorW`, `WNetGetPropertyTextW`, `WNetOpenEnumW`, `WNetPropertyDialogW`, `WNetRestoreConnectionW`, `WNetRestoreSingleConnectionW` | `mpr` | network drives |
| `ShowShareFolderUI` | `ntshrui` | sharing a folder |
| `FMExtensionProcW`, else `FMExtensionProc` | `acledit` | the Security menu |
| `Format`, `QuerySupportedMedia`, `SetLabel`, `DiskCopy` | `fmifs` | format and disk copy |
| `FMExtensionProcW`, else `FMExtensionProc` | any DLL listed in `winfile.ini` `[AddOns]` | File Manager extensions |
| `GetFileVersionInfoW`, `GetFileVersionInfoSizeW`, `VerQueryValueW`, `VerQueryValueIndexW` | `version` | the Properties dialog (the first three are also load-time imports) |

Every DLL but `kernel32` and `ntdll` is loaded by full path, the result of
`GetSystemDirectoryW` followed by `\` and the name, never by bare name
(the trace below shows the paths).

The four `version` functions are asked for in a chain, and the version
part of the Properties dialog is filled only when all four are found.
`VerQueryValueIndexW` is an old Windows NT export that current Windows
likely no longer has; if Windows 10 lacks it, the reference never shows
that part, and exporting it from SSW would show what the reference does
not. This is not verified yet:
the trace did not open Properties, and the exports of Windows 10's
`version.dll` have not been read.

`Wow64DisableWow64FsRedirection` is the one place the program knows about
WoW64. Both builds ask for it and call it around every directory read (the
trace below), the x64 one too, where it does nothing; both work without it.

## Threads

Unlike Solitaire and WordPad, File Manager works in the background by
design. The source starts up to six threads besides the main one:

- `wfinit.c`: an update thread started at start-up, which refreshes drives
  and directories;
- `wfdirrd.c`: the directory reader, which fills the directory windows;
- `wfcopy.c`: copy, move and delete;
- `wfsearch.c`, `wfdlgs3.c`: search and the cancellable disk operations;
- `wfgoto.cpp`: the index behind Go To Directory.

They synchronise with events (`CreateEventW`, `SetEvent`, `ResetEvent`),
critical sections, `WaitForSingleObject`, one `MsgWaitForMultipleObjects`
and interlocked operations, and talk to the windows with `PostMessage`. The
update and reader threads run in every session, so the model WP3 chose,
[guest threads take turns](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md#guest-threads-take-turns-2026-11-25),
is on the start-up path, not a corner of it. File change notification
(`FindFirstChangeNotificationW`) needs a SUN way to watch a directory.

## What x64 adds

The x64 build imports little beyond the x86 one, but running it changes the
layer under every DLL. From the inventory and SSW as it is today:

- **A second build of every SSW DLL, as PE32+.** SSW's `windows.h` defines
  `ULONG_PTR` and `LONG_PTR` as `long`, which is 32 bits under the Windows
  x64 ABI (LLP64): every pointer-sized type, `WPARAM`, `LPARAM`, `LRESULT`
  and every structure holding them has to be checked. `GetWindowLongPtrW`
  and `SetWindowLongPtrW` become real functions.
- **Exceptions from unwind tables.** `__C_specific_handler`,
  `__CxxFrameHandler4`, `RtlVirtualUnwind`, `RtlLookupFunctionEntry` and
  `RtlCaptureContext` replace the `fs:[0]` chain that WP2 built. The CRT
  calls the last three from its security-cookie failure path even in a
  program that throws nothing.
- **The calling convention at the host boundary.** The guest uses the
  Microsoft x64 convention and `winhost` the System V one. There is no
  segment switch any more (the gate becomes a call, as W7 says), but there
  is still a convention change.
- **The TEB in GS.** x64 Windows code reaches its TEB through `gs:`, where
  x86 code uses `fs:`. SavanXP saves both bases per thread
  (`include/arch/x86_64/cpu.hpp`); whether SUN lets a thread set its GS base
  is to be checked.
- **Two DLL sets side by side.** A 64-bit program loads from `System32` and
  a 32-bit one from `SysWOW64`. In SSW the 32-bit DLLs talk to `winhost`
  directly through the gate, so there is no translation layer like Windows'
  `wow64.dll`: SysWOW64 is the directory layout, the loader's choice of set
  by machine, and the redirection the x86 build above asks to turn off.

## Resources

Both builds carry the same resources in nine languages: English (US),
German, Hebrew, Japanese, Korean, Polish, Turkish, Simplified Chinese and
Portuguese (Portugal). There is no Spanish; the program picks its language
from the user's locale and falls back to English. Hebrew is right to left,
which is what `GetLayout` and `SetLayout` are for.

| Type | Count (all languages) |
| --- | --- |
| `STRINGTABLE` | 441 |
| `DIALOG` | 369 |
| `ICON` | 24 (4 groups) |
| `MENU` | 18 |
| `CURSOR` | 9 (9 groups) |
| `BITMAP` | 3 |
| `ACCELERATOR`, `VERSIONINFO`, `MANIFEST` | 1 each |

## A build from source

The repository has a `GNUmakefile` for MinGW. With the host's
`i686-w64-mingw32` and `x86_64-w64-mingw32` it builds once three things are
worked around in a scratch copy: include names whose case differs from
MinGW's headers (`windowsX.h`, `resize.h`), includes written with
backslashes, and C that newer GCC refuses by default (implicit `int`). The
result does not shorten the list: the host's MinGW is built on the
Universal CRT, so its `winfile.exe` imports 390 (x86) and 397 (x64)
functions, from eleven `api-ms-win-crt-*` sets instead of six, and
`libwinpthread-1.dll` on top. `-mcrtdll=msvcrt` does not change that with
this toolchain. A build against SSW's own `msvcrt` would need a MinGW
configured for it, or `clang` with SSW's headers. The official binaries stay
the reference: they are what a user runs.

## Run-time trace

Taken on 2026-12-16 on Windows 10 22H2 (build 19045.2965, Spanish
(Mexico), x64) under QEMU/KVM at 1024x768, both official builds, each in a
fresh boot from the same disk snapshot, so the settings file starts empty
every time.

**Neither build starts on a clean Windows 10.** The loader stops with
`VCRUNTIME140.dll` not found; the x64 build also needs `VCRUNTIME140_1.dll`.
The Universal CRT behind the API set names ships with Windows 10, but the
Visual C++ runtime does not: the release assumes the Visual C++ 2015-2022
Redistributable. The trace runs with its x86 and x64 packages (14.44.35211)
installed, which also bring `msvcp140`. On SSW these DLLs are part of the
profile, not something the user is expected to install
([decided below](#the-c-runtime-decided-2026-12-16)).

How it was recorded:

- A tracer of our own, not a third-party tool: a DLL queued as an APC on
  the suspended main thread, so it loads after the static imports are
  bound and before the entry point. It replaces every import address slot
  of `Winfile.exe` with a stub that counts the call and logs the first one
  (time and thread), and wraps `GetProcAddress`, `LoadLibrary*` and
  `GetModuleHandle*` to log what is asked for and what is found. A pointer
  returned by `GetProcAddress` is wrapped too, so the names of the
  previous section are counted like imports.
- It records the calls `Winfile.exe` makes into other DLLs, nothing else:
  not the calls among system DLLs, not window messages.
- The session, the same in both builds: start; maximise; open a window on
  `C:` and walk the tree to a test directory; copy a file into a
  subdirectory (`F8`); delete it with confirmation; rename another
  (`File > Rename`); search for `*.txt` under the test directory; open the
  Properties of a result; switch to All File Details and Sort by Size;
  `Options > Font` and a new size; `File > Exit`. Both exit with code 0.

### What the session reaches

The x86 build reaches 249 of its 367 static imports, the x64 one 251 of
372. The difference is the import list itself (above) plus
`ExtractIconExW` and `DrawIconEx`, which the x64 build called once at
start-up on the main thread and the x86 one did not, for a reason this
trace does not show. Against what SSW lacks today:

| | Missing reached | Missing not reached | Declared reached |
| --- | --- | --- | --- |
| `user32` | 10 of 15: `CharLowerW`, `CharUpperBuffW`, `DrawFrameControl`, `DrawIconEx` (x64), `GetDoubleClickTime`, `GetWindowLongPtrW` and `SetWindowLongPtrW` (x64), `InternalGetWindowText`, `RegisterClassA`, `SetWindowsHookW` | `DragObject`, `DrawIcon`, `GetClassNameA`, `InsertMenuA`, `IsWindowUnicode` | 6 of 8: `DefFrameProcW`, `DefMDIChildProcW`, `DestroyIcon`, `SetCursor`, `TranslateMDISysAccel`, `wvsprintfW` |
| `kernel32` | 12 of 29: `CompareFileTime`, `CopyFileExW`, `FindCloseChangeNotification`, `FindFirstChangeNotificationW`, `FindFirstFileExW`, `GetDiskFreeSpaceExW`, `GetDriveTypeW`, `GetEnvironmentVariableW`, `GetNumberFormatW`, `GetVersionExW`, `InitializeSListHead`, `IsProcessorFeaturePresent` (x86) | the other 17, among them the x64 unwinding trio: no exception was raised | 5 of 12: `GetPrivateProfileIntW`, `GetPrivateProfileStringW`, `SetFileAttributesW`, `SetUnhandledExceptionFilter`, `WritePrivateProfileStringW` |
| `gdi32` | `CreateDIBitmap`, `GetLayout` | `SetLayout` | |
| `advapi32` | `RegEnumKeyW`, `RegOpenKeyW` | the other 4 | (`RegDeleteKeyW` not reached) |
| `shell32` | `ExtractIconExW` (x64), #42 `IsLFNDriveW`, #66 `IsNetDrive` | `SHFormatDrive`, `ShellExecuteW` | |
| `shlwapi` | `StrCpyNW`, `StrRChrW` | the other 5 | |
| `comctl32` | all 4, both ordinals included | | |
| `version`, `oleaut32` | none | all | |
| C runtime | 26 of 56: `memcpy`, `memmove`, `memset`, `wcsrchr`; the start-up and exit of the UCRT (`_set_app_type`, `_configure_narrow_argv`, `_initialize_narrow_environment`, `_get_narrow_winmain_command_line`, `_initterm`, `_initterm_e`, `_crt_atexit`, `exit`; x86 `_controlfp_s`); `malloc`, `calloc`, `free`, `_set_new_mode`; `tolower`, `wcscpy_s`, `wcsncat_s`, `wcsncpy_s`, `wcstok_s`, `_wcslwr_s`; `__p__commode`, `_set_fmode`; `_configthreadlocale` | the exception helpers and frame handlers, `msvcp140`, `__stdio_common_vswprintf*`, `_wcsicmp`, `strcmp`, `wcsncmp`, `_callnewh`, `__setusermatherr`, the other exit paths | |

In all, 61 of the 130 missing names and 11 of the 21 declared ones are on
the path of an ordinary session. The ordinals are on it: the loader needs
ordinal exports for `comctl32` and `shell32` from the first window.

What else the trace shows:

- **File > Properties is the shell's property sheet.** On Windows 10 it is
  one `ShellExecuteExW` call (the Spanish "Propiedades de" sheet with its
  General, Security, Details and Previous Versions tabs), not a dialog of
  the program's own; `version` is not reached. On SSW that verb needs an
  answer of its own: a property sheet SSW draws, or the program's older
  dialog.
- **The Go To index walks the whole drive at start-up.** With "Create Goto
  Index on Launch" on, the default, a background thread enumerates all of
  `C:` from the first second: `FindFirstFileExW` 41,289 times in the x86
  run and 57,386 in the x64 one, each directory read inside a
  `Wow64DisableWow64FsRedirection`/`Wow64RevertWow64FsRedirection` pair
  (about 300,000 and 400,000 pairs), with hundreds of thousands of
  `malloc`, `free` and `memcpy` calls and millions of `tolower`. On SSW that
  is a start-up walk of the whole SxFS tree through `winhost`, and a load
  test of the directory calls under the kernel lock.
- **Eight threads** ran the program's code in each run, the main one and
  the background ones of [Threads](#threads), the Go To walker among them.
- **What is loaded at run time, and from where.** `GetModuleHandleW` of
  `kernel32` and `ntdll`, then `LoadLibraryW` with full paths under
  `C:\Windows\system32\`: `UxTheme.dll`, `mpr.dll`, `Ntshrui.dll` and
  `acledit.dll` within the first second, `comdlg32.dll` for the font
  dialog. All found, in both builds. Of the 23 names resolved
  with `GetProcAddress`, 9 are called: the WoW64 pair,
  `RtlSetProcessPlaceholderCompatibilityMode`, `WNetOpenEnumW`,
  `WNetEnumResourceW`, `WNetCloseEnum`, `WNetGetDirectoryTypeW`,
  `FMExtensionProcW` and `ChooseFontW`. `SetWindowTheme`,
  `CreateSymbolicLinkW`, the locale pair, `ShowShareFolderUI` and
  `GetOpenFileNameW` are resolved and not called in this session.
- **The UI language follows the program, the shell follows Windows.**
  File Manager's own menus and dialogs are in English in a Spanish Windows;
  the font dialog's style names and the property sheet are in Spanish.

The reference captures are 20 screenshots per build, one per step of the
session, plus the loader's error without the redistributable. They are kept
outside the repository with both logs, the tracer's source and the driver
scripts, under a manifest whose SHA-256 is
`225026f200ad8352bb55ad88b7567dae4c543e18e39aa16ebcb8472f3f076037`.

## The C runtime: decided (2026-12-16)

**SSW writes its own Universal CRT, Visual C++ runtime and C++ library, and
the profile runs the official binaries unchanged.** Building the program
from source against SSW's `msvcrt` was the alternative; it is set aside
because it breaks the rule that the user runs the binary they downloaded,
and because every program built with Visual Studio 2015 or later asks for
the same DLLs, Pinball's 1.2 builds included
([WIN32_PINBALL_PROFILE.md](WIN32_PINBALL_PROFILE.md)). None of
Microsoft's redistributables is copied in or required: the user does not
install the Visual C++ Redistributable on SavanXP, as they must on a clean
Windows 10.

The shape follows Wine's, which has run the same binaries for years
without Microsoft's files (read from Wine 11.23's DLLs on the build host):

- **One source, several DLLs.** Wine builds `msvcrt`, `msvcr80` to
  `msvcr120` and `ucrtbase` from the one C library in `dlls/msvcrt`, with
  the differences between versions under a version constant. SSW does the
  same with `subsystems/win32/dlls/msvcrt`: `ucrtbase` is built from it,
  with the UCRT's own entry points (the `__stdio_common_*` family, the
  `_initialize_*`/`_configure_*` start-up, `_crt_atexit`) and its
  behaviour where it differs from XP's `msvcrt` written behind the version
  test, not in a copy of the source. Wine's `ucrtbase` exports 2,488 names
  and imports only `kernel32` and `ntdll`; SSW's starts from what the
  traces reach.
- **`vcruntime140` is mostly forwarders.** 53 of the 75 exports of Wine's
  are forwarders to `ucrtbase` (`memcpy`, `_CxxThrowException`,
  `__C_specific_handler`...), because the C++ exception support lives in
  the shared library. SSW's `msvcrt` has the x86 part of it already
  (`_CxxThrowException` and `__CxxFrameHandler` over the VC6 and VC8
  tables, in `cxxexception.c`), and SSW's loader already follows
  `DLL.Name` forwarders, so the x86 `vcruntime140` is a `.def` of
  forwarders plus what is its own (`__CxxFrameHandler3`,
  `_except_handler4_common`). The x64 side, `__C_specific_handler` and
  `__CxxFrameHandler4` in `vcruntime140_1`, is new and comes with PE32+
  ([What x64 adds](#what-x64-adds)). As built in WF1, the exception
  functions are linked into `vcruntime140` from the same sources rather
  than forwarded: `lld-link` gives a forwarded `stdcall` name a `cdecl`
  symbol in the import library ([WIN32.md](WIN32.md#the-c-runtimes)).
- **`msvcp140` stays small.** Wine builds it from a separate shared C++
  library. Here only the `std::_X*` throw helpers are imported, and no
  trace reaches them: they are written as the throws they are, and the C++
  library grows with the first program that needs more of it.
- **API set names are a table in the loader**, not one forwarder DLL per
  name. Wine ships no `api-ms-win-*` files at all: an `apisetschema.dll`
  carries the schema (`api-ms-win-crt-runtime-l1-1-0` to `ucrtbase.dll`,
  and hundreds more), and its loader consults it when it resolves an
  import, as Windows 10 does. SSW's loader gets the same rule at the point
  where it looks a DLL name up (step 1 of
  [the loader](WIN32.md#the-loader--subsystemswin32loader)): a name that
  starts with `api-` or `ext-` is mapped through a fixed table before the
  search, and an unknown one fails like a missing DLL. The table holds the
  `api-ms-win-crt-*` names first and grows with the consumers.

What is written first is what the traces reach, not the whole import list:
26 of the 56 C runtime names in winfile's session and 42 of 71 in
Pinball's, together the UCRT start-up and exit, the heap, some string and
`stdio` calls, `rand` and the per-build maths. The rest of the imported
names are exported as declared entry points
([WIN32.md](WIN32.md#declared-entry-points)) until something reaches them.

## Decisions this inventory left open

- **Whether winfile is the next profile**, and in what order: decided in
  [the roadmap](../roadmaps/open/WIN32_WINFILE_ROADMAP.md#winfile-is-the-next-profile-x86-first-2026-12-16),
  x86 first, then x64.
- **Ordinal exports** in SSW's `.def` files, for the six functions imported
  by ordinal: planned in
  [WF2](../roadmaps/open/WIN32_WINFILE_ROADMAP.md#wf2--loading-winfile-x86).
- **Where the reference comes from.** Windows XP cannot run these builds
  (subsystem 6.0, UCRT); the reference is Windows 10, taken on 2026-12-16
  ([Run-time trace](#run-time-trace)).
