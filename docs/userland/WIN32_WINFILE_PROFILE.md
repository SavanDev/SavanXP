# Win32 profile: Windows File Manager (`winfile`)

> **Status: static inventory recorded (2026-12-13); run-time trace and
> reference captures pending (Windows 10 VM); no plan written, nothing
> implemented.** This is the W0 record of a candidate third Win32 profile,
> taken as
> [W7](../roadmaps/open/WIN32_SUBSYSTEM_ROADMAP.md#w7--later-profiles) asks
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
  its own, as it wrote `msvcrt`. See
  [Decisions this inventory left open](#decisions-this-inventory-left-open).
- **The API set names need a loader rule.** Windows 10 resolves
  `api-ms-win-crt-*-l1-1-0.dll` to `ucrtbase.dll` through its API set
  schema; SSW's loader has no such mapping.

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

From the source, not the import table. Every one is optional: the program
checks the result and disables the feature when it is absent.

| What | DLL | Used for |
| --- | --- | --- |
| `CreateSymbolicLinkW`, `GetLocaleInfoEx`, `LocaleNameToLCID`, `Wow64DisableWow64FsRedirection`, `Wow64RevertWow64FsRedirection` | `kernel32` (`GetModuleHandle`) | links, locale by name, and turning off WoW64 file-system redirection when the 32-bit build browses `System32` |
| `RtlSetProcessPlaceholderCompatibilityMode` | `ntdll` | cloud-file placeholders |
| `SetWindowTheme` | `uxtheme` | the tree and list views' Explorer theme |
| `ChooseFontW`, `GetOpenFileNameW` and others | `comdlg32` | font and file dialogs |
| `WNet*`, `ShareCreate`, `ShareStop` | `mpr`, `ntshrui` | network drives and shares |
| `FMExtensionProcW` | `acledit` | the Security menu |
| `Format`, `QuerySupportedMedia`, `SetLabel`, `DiskCopy` | `fmifs` | format and disk copy |
| `FMExtensionProcW` | any DLL listed in `winfile.ini` `[AddOns]` | File Manager extensions |
| `GetFileVersionInfo*` | `version` | the Properties dialog (also a load-time import) |

`Wow64DisableWow64FsRedirection` is the one place the program knows about
WoW64: the x86 build asks for it, and works without it.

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

Pending. The plan, as for the earlier profiles: run both official builds on
Windows 10 (x64, which also runs the x86 one under WoW64) with an API trace,
through a recorded session (start, browse a tree, open a directory window,
copy and delete a file, rename, search, properties, change the view, quit),
and record which of the names above are reached, and which DLLs the
`LoadLibrary` calls of the previous section find. The same session gives the
reference captures.

## Decisions this inventory left open

- **Whether winfile is the next profile**, and in what order: the x86 build
  on the existing PE32 path first, then the x64 build as the first PE32+
  consumer, is the order this document assumes.
- **The C runtime.** SSW writes `ucrtbase` (behind the API set names),
  `vcruntime140` and `msvcp140` itself, as it wrote `msvcrt`; or the profile
  is a build from source against SSW's `msvcrt` instead of the official
  binaries. The first keeps the rule that the user runs an unmodified
  binary, and every modern Windows program will ask for the same DLLs.
- **API set names**: a fixed table in the loader, or forwarder DLLs with
  those names.
- **Ordinal exports** in SSW's `.def` files, for the six functions imported
  by ordinal.
- **Where the reference comes from.** Windows XP cannot run these builds
  (subsystem 6.0, UCRT); the reference is Windows 10.
