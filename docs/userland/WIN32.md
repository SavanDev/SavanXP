# SSW — the Savan Subsystem for Windows

SSW is SavanXP's Win32 subsystem: it runs unmodified Windows programs. Win32
is the API it implements, as POSIX is the API of the POSIX subsystem; SSW is
the subsystem's name. Its source tree keeps the API's name
(`subsystems/win32/`), its code the `sxw_` prefix, and its host program is
`winhost`.

> **Status: W6 complete (2026-11-13). WordPad's WP6 complete (2026-11-26);
> WP7a, [RichEdit](#richedit)'s text, written (2026-11-27), and WP7b, its
> formats (2026-12-02).**
> The user's Windows XP [WordPad](#wordpad) and its MFC load and start up
> to their first window. SSW handles [software exceptions](#software-exceptions),
> runs [threads](#threads), and has [files](#files), heaps, atoms and
> [the locale](#the-locale) as Windows XP has them.
> This document describes what exists
> under `subsystems/win32/`. The architecture and the reasons behind it are
> in the [first roadmap](../roadmaps/done/WIN32_SUBSYSTEM_ROADMAP.md), closed;
> how SSW grows from here, profile by profile, is in [Profiles](#profiles).
> The API surface of the first profile is in
> [WIN32_SOLITAIRE_PROFILE.md](WIN32_SOLITAIRE_PROFILE.md).

A PE32 program runs on SavanXP: `winhost.sxe` loads it and its DLLs below
4 GiB and runs it as 32-bit code, and its top-level window is a `windowd`
window. The same loader and DLLs run on the build host in a harness, with
offscreen windows and scripted input, and the fixtures that check both give
the bytes, the messages and the pixels Windows XP gives. The user's own
Windows XP `cards.dll` draws every card here exactly as it does there, and a
program's menu bar, popup menus, dialogs, message boxes and the controls
Solitaire's dialogs hold behave, by pointer and by keyboard, as they do there.
The user's own Windows XP Solitaire runs unchanged and is played to a win
with the same pixels Windows XP shows (see [Solitaire](#solitaire)). A `.exe`
opens from Files through its association with `winhost`, and Solitaire has a
shortcut at the top of the Start menu. Nothing of the Windows API beyond what
`sol.exe` and the fixtures use is written; what Windows XP WordPad and its MFC
import beyond that is [declared](#declared-entry-points), so their imports
resolve.

```text
subsystems/win32/
  include/       windows.h (the subsystem's own), sxw_abi.h (host <-> DLLs)
  pe/            the PE32 parser and mapper, portable C
  loader/        the process loader, portable C
  dlls/          ntdll, kernel32, msvcrt, advapi32, gdi32, user32, shell32,
                 comctl32, ole32, comdlg32, shlwapi, msftedit (PE32); common/ holds the
                 code page, regions, memcpy and declared entry points they
                 share; declared.py generates those from each declared.txt
  fixtures/      hello, initorder (+ alpha.dll, beta.dll), missing, startup,
                 window (+ its input script), cards, resource (+ its .rc and
                 the script that writes its images), dialog (+ its .rc and
                 input script)
  harness/       win32-harness: the loader and gate on Linux x86-64
  host/          winhost.sxe: the loader and gate on SavanXP
  tests/         win32test.sxe: the runner of the win32 smoke scenarios
  Win32.cmake
```

On the disk image, under `/system/win/drive_c` (the guest's `C:`):

```text
windows/system32/   ntdll, kernel32, msvcrt, advapi32, gdi32, user32, shell32,
                    comctl32, ole32, comdlg32, shlwapi and msftedit .dll
tests/              the fixtures, when the test applications are built
```

## The PE32 parser — `subsystems/win32/pe/`

`pe.h` and `pe.c` are portable C with no library dependency: no allocation,
no libc, nothing outside the buffers the caller passes. The same two files
build for the host tests and, at the guest half of W1, for `winhost`.

### Stages

1. **`pe_parse()`** reads the headers of a file in memory and checks them. It
   keeps a pointer to the file, so the file must outlive the `pe_image`.
2. **`pe_map()`** lays the image out in a buffer of `size_of_image` bytes, the
   way it sits in guest memory: headers and section data copied, every other
   byte zero.
3. Everything after works **on the mapped buffer, by RVA**, and checks every
   RVA and length against it:
   - `pe_relocate()` applies the base relocations for a move to a new base;
   - `pe_for_each_imported_dll()` and `pe_for_each_import()` walk the import
     descriptors and the lookup tables, giving each symbol's name or ordinal
     and its IAT slot;
   - `pe_find_export_by_name()` and `pe_find_export_by_ordinal()` return an
     RVA or a forwarder string (`DLL.Name` or `DLL.#N`);
   - `pe_read_tls()` and `pe_tls_callback()` read the TLS directory and its
     callbacks, after relocation;
   - `pe_for_each_delay_imported_dll()` checks the delay-load descriptors
     and their name tables, and lists their DLLs;
   - `pe_protection_runs()` gives the page protection of each range (headers
     read-only, then each section as R, RW or RX, with equal neighbours
     merged), which is the list of views the loader maps.

Resolving a symbol, choosing a base, ordering `DllMain` calls and naming a
missing DLL are the loader's work, above this library.

### What it accepts

What a linker for Windows XP produces, and what the profile's two files need:

- i386 PE32, marked executable; an EXE or a DLL.
- Section alignment of a page or more, a power of two, at least the file
  alignment (512 bytes to 64 KiB). Low-alignment images are refused, because
  they map headers and code with one protection.
- An image base aligned to 64 KiB, with the image below 4 GiB and at most
  2 GiB long.
- Sections that follow the headers and each other with no gap, as the Windows
  loader requires. A section's extent is its virtual size rounded up to the
  section alignment; the bytes copied are its file data up to that extent, and
  a section with no file data (`cards.dll`'s `.data`) is all zero.
- Base relocations of type `HIGHLOW`, with `ABSOLUTE` as padding.
- Imports by name and by ordinal. A bound IAT (both profile files have one) is
  never read: every import is resolved again from the lookup table.
- Delay-load imports with RVAs, what every linker since Visual C++ 7 writes
  (`mfc42u.dll` has thirteen). They are checked, not bound: the image's own
  helper loads each DLL and fills its slots on the first call, through
  `LoadLibrary` and `GetProcAddress`, so a DLL that is never called need not
  exist.

### What it refuses, by name

Each refusal is a `pe_status` with the section, directory or descriptor index
and the offending value, and `pe_format_error()` turns it into a line such as
`section 2 is both writable and executable` or
`image must load at 0x01000000 and has no relocations`.

- Other machines, PE32+, a ROM or malformed optional header, data directories
  past the optional header.
- Truncation anywhere: headers, section table, section data.
- Zero or more than 96 sections; unaligned, overlapping or out-of-image
  sections; a gap between sections.
- **A section both writable and executable.** A view is never writable and
  executable at once, so no loader of this subsystem could map it.
- An entry point outside an executable section, or an EXE with none.
- A data directory outside the image. **CLR images** are refused outright,
  not ignored.
- Delay-load descriptors with VAs instead of RVAs, and descriptors whose
  name, module handle slot, IAT or name table lies outside the image.
- Moving an image whose relocations are stripped. `sol.exe` is one: it loads
  at `0x01000000` or not at all.
- Relocation blocks that are short, odd-sized or past their directory; other
  relocation types; a relocation that patches outside the image.
- Import descriptors with no IAT, bound descriptors with no lookup table,
  ordinals with stray bits, names that are empty, unterminated or longer than
  255 bytes.
- Export tables outside the image, an ordinal base above 65535, a forwarder
  without a dot.
- A TLS template that ends before it starts, an index slot or callback outside
  the image, a callback outside an executable section.

## The loader — `subsystems/win32/loader/`

Portable C like the parser, shared by the harness and `winhost`. Memory and
files come from a platform table (`map` at an exact address, `protect`,
`unmap`, `open_image`, `close_image`). Guest addresses are below 4 GiB and
both platforms map them at the same host address, so the loader writes guest
memory through plain pointers.

`sxw_load()` does, in order. The platform gives the lowest guest address it
can map (`guest_low`): `0x10000` in the harness, `0x400000` on SavanXP, where
the user half starts.

1. **Map the executable, then each DLL it imports, depth first.** An image
   goes at its preferred base when the range is free, otherwise at the first
   free 64 KiB step from `0x10000000`, and is relocated, and its delay-load
   descriptors are checked. It is mapped as one
   platform mapping per protection run (on SavanXP, one section each), so
   every run can take its own final access. Names are compared
   without case and opened lower-case: next to the executable first, then in
   the system folder. An [API set](#api-sets) name stands for its host
   DLL before any of that. `ntdll.dll` is always loaded.
2. **Bind every import** from the lookup table. A forwarder (`DLL.Name` or
   `DLL.#N`) loads its DLL if needed and is followed up to eight times.
3. **Order initialization**: `ntdll.dll` first, then a post-order walk from
   the executable, so every DLL comes after the ones it imports from (both
   the DLL an import names and the one a forwarder ends at). The executable
   is last.
4. **Set up static TLS**: one block per module that has a TLS directory,
   filled from its template, its index written into the image, and the
   pointer array in the TEB.
5. **Map the stack** (the executable's reserve, 64 KiB to 16 MiB, all
   committed: there are no guard pages before S2), **the TEB, the PEB and the
   start block**, one page each.
6. **Give each image its final protections**, one call per protection run.

A failure at any step releases every region and file taken so far and
leaves two things: a line that names the module and the cause, and the NT
status Windows XP ends the process with for the same failure.

| Failure | Diagnostic | Status |
| --- | --- | --- |
| A DLL is not found | `missingdll.exe: missing DLL nosuch.dll` | `0xC0000135` |
| An API set is not in the table | `missingapiset.exe: missing DLL api-ms-win-crt-nosuch-l1-1-0.dll` | `0xC0000135` |
| A function is not exported | `missingsym.exe: kernel32.dll!MissingFunction is not exported` | `0xC0000139` |
| An ordinal is not exported | `app.exe: foo.dll ordinal 7 is not exported` | `0xC0000138` |
| The parser refuses an image | `foo.dll: section 2 is both writable and executable` | `0xC000007B` |
| No guest address space left | `out of guest address space` | `0xC0000017` |

After a successful load the files are closed: nothing after the load reads
them.

### API sets

Programs built for Windows 7 and later import some DLLs by a contract name,
`api-ms-win-crt-runtime-l1-1-0.dll` and the like, which Windows resolves
through its API set schema to the DLL that hosts it. SSW keeps a fixed
table instead (`pe_api_set_host` in `pe/pe.c`): a name that starts with
`api-` or `ext-`, in any case, is never looked up as a file. It is compared
with the table up to its last hyphen, as Windows 10 does, so any last
version of a contract resolves; `.dll` is optional. A known contract loads
its host under the host's own name, so `GetModuleHandle` of either name
finds the same module. An unknown one fails like a missing DLL, naming
the contract. The table holds the Universal CRT's fifteen contracts, all
hosted by `ucrtbase.dll`, and grows with the programs that import more.
Like Wine, SSW ships no `api-ms-win-*` files.

## The gate and process start

`include/sxw_abi.h` is the private contract between the host and the DLLs,
versioned with `SXW_ABI_VERSION`. It is not the NT system call table.

- **TEB and PEB.** The host fills the fields the DLLs read: exception list
  head (`0xffffffff`), stack base and limit, self pointer, PEB pointer, TLS
  pointer, and at `0xC0`, Windows' `WOW32Reserved`, the address the guest
  calls to reach the host. The PEB holds the image base and points at the
  process parameters (below).
- **Services.** `ntdll!SxwService(number, arguments)` calls through that
  address with a flat array of 32-bit values. The host checks every guest
  address against the regions it mapped and never calls guest code. Version
  8 has forty-nine services covering process exit, standard I/O, debug
  output, time, heap regions given and taken back, module lookup and
  loading, symbol lookup, `GetModuleFileName`, exception handler validation,
  the registry, [handles and files](#files), and [threads](#threads) with
  the objects they wait on.
  The window services provide a millisecond clock and screen dimensions.
  They create, destroy, title and present top-level windows and wait for
  pointer, keyboard, resize and close events.
  A window is created as the program's main window, as a window owned by
  another (a dialog, which the host places), or as a popup at a point of its
  owner's client area (a menu: no frame, never the keyboard, closed by a
  press outside the program's windows). `loader/services.c` answers them for
  both hosts.
- **Process parameters.** `RTL_USER_PROCESS_PARAMETERS` sits in the PEB's
  page with the image path, the command line and the standard handles. A
  path under the host's `drive_c` folder is `C:\...`; any other is `Z:\...`,
  `Z:` being the host's root, as Wine names it. The command line is the
  quoted path followed by the arguments the host was given, each quoted
  when it holds a blank.
- **Process start.** The host enters the guest once, at
  `ntdll!SxwProcessStart`, with a start block listing every module in
  initialization order. `ntdll` runs, for each DLL, its TLS callbacks and
  `DllMain(DLL_PROCESS_ATTACH)` (a failure ends the process with
  `0xC0000142`), then the executable's TLS callbacks, then its entry point.
- **Process exit.** `kernel32!ExitProcess`, or the entry point returning,
  goes to `ntdll!RtlExitUserProcess`. Every DLL whose attach ran is detached
  in reverse order, its TLS callbacks and then `DllMain(DLL_PROCESS_DETACH)`
  with a non-null `lpReserved`; the executable's TLS callbacks come last.
  This order is the one Windows XP produced for `initorder.exe`. A DLL
  loaded at run time is detached first: it was initialized last.
- **The FPU.** `SxwProcessStart` loads the x87 control word `0x27F` (53-bit
  precision, every exception masked), what a Windows XP thread starts with;
  `_controlfp(0, 0)` reads `0x0009001F` there and here.

## The DLLs — `subsystems/win32/dlls/`

Each DLL is a directory with C sources and a `.def` file. They are built at
Windows XP's own bases (`ntdll.dll` at `0x7C900000`, `kernel32.dll` at
`0x7C800000`, `msvcrt.dll` at `0x77C10000`, `advapi32.dll` at `0x77DD0000`,
`gdi32.dll` at `0x77F10000`, `user32.dll` at `0x7E410000`, `shell32.dll` at
`0x7C9C0000`, `comctl32.dll` at `0x5D090000`, `ole32.dll` at `0x774E0000`,
`comdlg32.dll` at `0x763B0000`, `shlwapi.dll` at `0x77F60000`,
`msftedit.dll` at `0x4B460000`, `oledlg.dll` at `0x5EF50000`,
`version.dll` at `0x77C00000`, `oleaut32.dll` at `0x77120000`), so none of them relocates.
The [C runtimes](#the-c-runtimes) of Visual Studio 2015 and later, which
Windows XP never had, have bases of their own (`ucrtbase.dll` at
`0x79000000`, `vcruntime140.dll` at `0x79100000`, `msvcp140.dll` at
`0x79200000`). `include/windows.h` is the subsystem's own header;
it declares what the DLLs and fixtures use and grows with the W0 matrix.
`dlls/common/codepage.c`, compiled into the DLLs that need it, converts
between UTF-16 and the "ANSI" code page, Windows-1252, the one Windows XP uses
in Western European languages.

| DLL | Exports |
| --- | --- |
| `ntdll.dll` | `RtlExitUserProcess`; private: `SxwProcessStart`, `SxwService`, `SxwLoadLibrary`, `SxwGetProcAddress`, `SxwFindModule`, `SxwTime`, `SxwHeapAllocate`, `SxwHeapFree`, `SxwHeapSize`, `SxwHeapResize`, `SxwHeapIsBlock` |
| `kernel32.dll` | `ExitProcess`, `GetStdHandle`, `WriteFile`; Solitaire's nine (`GetModuleHandleA`, `GetStartupInfoA`, `GetCommandLineW`, `LocalAlloc`, `LocalFree`, `MulDiv`, `lstrlenW`, `LoadLibraryA`, `GetProcAddress`); and for WordPad's start-up: the last error, the version (`GetVersion`, `GetVersionExA`, `GetProcessVersion`), `SetErrorMode`, the current process and thread, `GetStartupInfoW`, the clocks (`GetTickCount`, `GetSystemTimeAsFileTime`, `QueryPerformanceCounter` and `Frequency`), TLS, critical sections, the three `Interlocked` functions, global and local memory with moveable blocks, the `lstr` family, `MultiByteToWideChar`, `WideCharToMultiByte`, modules (`GetModuleHandleW`, `LoadLibraryW`, `LoadLibraryExA` and `W`, `FreeLibrary`, `DisableThreadLibraryCalls`, `GetModuleFileNameW` and `A`, `GetSystemDirectoryA` and `W`), resources (`FindResourceW`, `FindResourceExW`, `LoadResource`, `LockResource`, `SizeofResource`, `FreeResource`) and the locale (`GetUserDefaultLCID`, `GetSystemDefaultLCID`, `GetThreadLocale`, `GetLocaleInfoW`); for WP3 and WP4, threads and the objects they wait on, private heaps, files, searches and paths, atoms, the calendar, the date and time formats, `CompareStringW` and win.ini; the full list is `dlls/kernel32/kernel32.def` |
| `msvcrt.dll` | Solitaire's eighteen; the Unicode start-up (`__wgetmainargs`, `_wcmdln`, `__p___argc`, `__p___wargv`), `_onexit`, `__dllonexit`, `setlocale`, `abort`, `_purecall`, `std::terminate`, `type_info`'s destructor; the heap (`malloc`, `calloc`, `realloc`, `free`, `_msize`, `_expand`) and the `mem` functions; wide strings, `wcstol`, `wcstoul`, `wcstod`, `_wtoi`, `_wtol`, `_itow`, `_ltow`, `_ultow`, `iswdigit`, `iswspace`, `strcmp`, `strcpy`; `abs`, `labs`, `fabs`, `floor`, `ceil`, `modf`, `_ftol`; `_vsnwprintf`, `_snwprintf`, `swprintf`, `vswprintf`; `gmtime`, `localtime` and `mktime` over `kernel32`'s calendar; the full list is `dlls/msvcrt/msvcrt.def` |
| `ucrtbase.dll` | The Universal CRT, built from `msvcrt`'s sources ([The C runtimes](#the-c-runtimes)): the start-up and exit of a program over it (`_configure_narrow_argv` and `_wide_argv`, `_initialize_narrow_environment`, the WinMain command lines, `_initterm_e`, the onexit tables, `_crt_atexit`, `_register_thread_local_exe_atexit_callback`, `_seh_filter_exe`, `_controlfp_s`, `_set_app_type`), the heap with `_callnewh` and `_set_new_mode`, the secure wide strings (`wcscpy_s`, `wcsncpy_s`, `wcsncat_s`, `_wcslwr_s`, `wcstok_s`), `tolower`, `__stdio_common_vswprintf` and its `_s` form, `_set_fmode`, `_configthreadlocale`; the full list is `dlls/msvcrt/ucrtbase.def` |
| `vcruntime140.dll` | C++ and structured exceptions built from `msvcrt`'s sources: `_CxxThrowException`, `__CxxFrameHandler3`, `_except_handler4_common`, `__current_exception` and its context, `__std_exception_copy` and `_destroy`, `__std_terminate`; the `mem` and wide string functions forward to `ucrtbase.dll` |
| `msvcp140.dll` | `std::_Xlength_error` and `std::_Xout_of_range`, which throw `std::length_error` and `std::out_of_range` laid out as Visual C++'s headers lay them out |
| `advapi32.dll` | Solitaire's six (`RegCreateKeyExW`, `RegOpenKeyExA`, `RegQueryValueExW`, `RegQueryValueExA`, `RegSetValueExW`, `RegCloseKey`) and `RegOpenKeyExW` |
| `gdi32.dll` | The matrix's twenty-seven: `GetStockObject`, `SelectObject`, `DeleteObject`, `CreateSolidBrush`, `SetBrushOrgEx`, `PatBlt`, `SetROP2`, `MoveToEx`, `LineTo`, `LineDDA`, `SetPixel`, `GetPixel`, `PtVisible`, `GetDeviceCaps`, `CreateFontW`, `TextOutW`, `SetTextColor`, `SetBkColor`, `GetTextExtentPoint32W`, `GetTextMetricsW`, `CreateCompatibleDC`, `DeleteDC`, `CreateCompatibleBitmap`, `BitBlt`, `StretchBlt`, `GetObjectA`, `GetDCOrgEx`; for WordPad, `GetObjectW` and `CreateFontIndirectW`; private: `SxwCreateSurfaceDC`, `SxwSurfaceOfDC`, `SxwCreateBitmapFromDIB`, `SxwSetBkMode` |
| `user32.dll` | The matrix's sixty-two: windows and messages (classes, creation and destruction, showing, moving, enabling, focus, the message calls, painting, capture, keys, timers, the rectangle helpers, `DrawTextW`, `FrameRect`, `InvertRect`, `GetSysColor`, `SetCursorPos`, `ShowCursor`), resources (`LoadBitmapA` and `W`, `LoadStringW`, `LoadStringA`, `LoadIconW`, `LoadCursorW`, `LoadImageW`, `LoadAcceleratorsW`, `TranslateAcceleratorW`), menus (`GetMenu`, `EnableMenuItem`), dialogs (`DialogBoxParamW`, `EndDialog`, `GetDlgItem`, `CheckDlgButton`, `IsDlgButtonChecked`, `CheckRadioButton`, `MessageBoxW`) and `WinHelpW`; for WordPad, `GetSystemMetrics`, `GetSysColorBrush`, `RegisterClipboardFormatW`, `FindWindowW`, `GetActiveWindow`, `GetCursorPos`, `wsprintfW` and the rest of the rectangle helpers; the full list is `dlls/user32/user32.def`. Private: `SxwDialogBoxIndirectParamW` |
| `shell32.dll` | `ShellAboutW`; dropped files (`DragAcceptFiles`, `DragQueryFileW`, `DragQueryPoint`, `DragFinish`); since WP9 `SHGetSpecialFolderPathW`, `SHGetSettings`, `SHGetFileInfoW`, `ShellExecuteExW` and `ExtractIconW` ([OLE and the shell](#ole-and-the-shell)) |
| `comctl32.dll` | `InitCommonControlsEx`; the classes are registered when it loads, the status bar since WP8a, the toolbar and the tooltip since WP8b, with image lists (`ImageList_*`), the tab control and `PropertySheetW` since WP8c, the list view and the up-down control (`CreateUpDownControl`) since WP8e ([Common controls](#common-controls)). Solitaire uses no common control; WF2 adds `declared.txt` with ordinal exports `#2` and `#4` |
| `ole32.dll` | Every function `wordpad.exe` and `mfc42u.dll` import. Working: COM and OLE initialization, `CoRegisterMessageFilter`, task memory, `CoLockObjectExternal`, `CoDisconnectObject`, the CLSID strings, `OleRegGetUserType`, drop targets, `ReleaseStgMedium`, file monikers, bind contexts and the running object table; the rest fails or is [declared](#declared-entry-points): the minimum WordPad and MFC need ([OLE and the shell](#ole-and-the-shell)) |
| `oledlg.dll` | The eight `OleUI*W` dialogs, which end as cancelled, `OleUIUpdateLinksW` and `OleUIAddVerbMenuW` ([OLE and the shell](#ole-and-the-shell)) |
| `shlwapi.dll` | `PathFindFileNameW` |
| `comdlg32.dll` | `FindTextW`, `ReplaceTextW` and `ChooseFontW` since WP8d; `GetOpenFileNameW`, `GetSaveFileNameW`, `GetFileTitleW`, and `PrintDlgW`, `PrintDlgExW` and `PageSetupDlgW` with no printer since WP8e ([Common dialogs](#common-dialogs)); `CommDlgExtendedError` ([WordPad](#wordpad)) |
| `msftedit.dll` | The `RICHEDIT50W` class, registered when it attaches, and `RichEditWndProc` ([RichEdit](#richedit)); the `IID_IRichEditOle`, `IID_IRichEditOleCallback`, `IID_ITextServices`, `IID_ITextHost` and `IID_ITextHost2` GUIDs |
| `version.dll` | Declared only (WF2): `GetFileVersionInfoSizeW`, `GetFileVersionInfoW`, `VerQueryValueW` |
| `oleaut32.dll` | Declared only (WF2): `VarDateFromStr` (#94), `VariantTimeToSystemTime` (#185) |

The table lists what is written. Each DLL also exports the entry points of
its `declared.txt`, below.

### Declared entry points

A program's imports must all resolve before it runs, including the many it
never calls in a given session: of the 599 functions `wordpad.exe` and
`mfc42u.dll` import at load time, a recorded session reached 385. A function
that is imported but not yet written is **declared**: it is a line in its
DLL's `declared.txt` (name, the argument bytes a `stdcall` function pops or
`cdecl`, the value it returns, and an optional `@ORDINAL` for ordinal
exports), and `dlls/declared.py` generates an
entry point for it and appends it to the DLL's exports. Called, a declared
entry point:

- writes `<dll>!<name> is only declared` on the debug output, the first time
  only (`win32: debug:` on the host's error stream);
- sets the last error to `ERROR_CALL_NOT_IMPLEMENTED` (120) when it is
  `stdcall`; the C runtime's functions have no last error;
- returns its table's value, which is the function's documented failure: 0
  for most, -1 where the failure is `INVALID_HANDLE_VALUE`, `WAIT_FAILED`,
  `CLR_INVALID` and the like, `E_NOTIMPL` for an `HRESULT`, 120 for a
  function that returns its error (the registry's).

A `data` line exports four zero bytes instead (`msvcrt.dll`'s `_wcmdln`).
A name may not be both written and declared: the generator refuses it, and
writing a function means removing its line. So `declared.txt` is, per DLL,
the list of what a program may import and still finds unimplemented, and the
debug output says which of those a run reached.

### What they do, and what they refuse

- **The C runtime's start-up.** `_acmdln` is the command line in the ANSI
  code page, made when `msvcrt.dll` attaches. `__getmainargs` splits it the
  way `msvcrt.dll` does (backslashes before a quote, `""` inside quotes) and
  gives an empty environment: there is no environment yet. `_initterm` calls
  every non-null pointer in its range. `_controlfp` maps its bits onto the
  x87 control word and back. `_adjust_fdiv` is 0.
- **Exceptions.** [`RaiseException`](#software-exceptions) walks the guest's
  x86 frame chain. `RtlUnwind`, `_except_handler3` and `__CxxFrameHandler`
  run the termination and cleanup code compiled into those frames.
- **The Unicode start-up.** `_wcmdln` is the command line as UTF-16, made
  with `_acmdln`; `__wgetmainargs` splits it by the same rules as
  `__getmainargs` and keeps argc and argv for `__p___argc` and `__p___wargv`,
  which MFC reads.
- **Exit.** `_onexit` registers functions (a C++ program's static
  destructors among them) that `exit` and `_cexit` run last first;
  `__dllonexit` grows a DLL's own table, which the DLL runs itself. `_exit`
  and `_c_exit` run nothing. There is no stdio to flush. `abort` ends the
  process with status 3 and `_purecall` with 255, each with a line on the
  debug output instead of Windows' message box.
- **The C locale only.** `setlocale` answers `"C"` to any query or request.
  The case-insensitive wide functions fold ASCII letters alone, as
  `msvcrt.dll` does in that locale (`L"Ñ"` and `L"ñ"` differ).
- **The wide printf family** (`dlls/common/wformat.c`, shared with
  `user32`) is `msvcrt.dll`'s, as Windows XP showed it to `wstartup.exe`:
  floating point keeps 17 significant digits and writes zeros after them
  (1e300 with `%.0f` ends in zeros), rounds half up on the decimal digits of
  the exact value (2.675 at two decimals is 2.67), prints a zero with no
  sign, and gives three-digit exponents; `ll` is `l`, the argument 32 bits,
  as `msvcrt.dll` of Windows XP reads it (`I64` is the 64-bit length);
  `_vsnwprintf` returns -1 and writes no terminator when the result does not
  fit.
- **`rand` and `srand`** are Microsoft's generator, `x * 214013 + 2531011`,
  bits 16 to 30: a seed deals the same cards here as on Windows. **`time`**
  returns a 32-bit `time_t` from the host's clock.
- **Global and local memory** (`dlls/kernel32/memory.c`) are one heap, as
  on Win32. A fixed block's handle is its address. A moveable block's handle
  is the address of an entry in a table of 8,192 whose first word is the
  block's address, as on Windows (`*(void **)handle` is the data); the block
  carries its handle in an 8-byte header, so `GlobalHandle` finds it from the
  data. `GlobalLock` counts locks, `GlobalFlags` reports them and
  `GMEM_DISCARDED`, `GlobalReAlloc` moves a moveable block and keeps its
  handle, a size of 0 discards it, and a fixed block grows in place only
  within the space it has unless `GMEM_MOVEABLE` lets it move. `LocalFree`
  of a pointer that is not a live block fails with `ERROR_INVALID_HANDLE`.
  The heap behind them is `ntdll`'s: first fit over 256 KiB arenas the host
  maps, 8-byte aligned blocks with a 16-byte header that keeps the size asked
  for (what `GlobalSize`, `LocalSize` and `_msize` answer, 10 for a request of
  10, as on Windows XP), free neighbours merged when they are in the same
  arena (two arenas the host maps side by side are still two regions, and a
  block across them would fail the host's range checks).
- **Threads** are [below](#threads). Thread-local storage has Windows XP's
  64 slots in each TEB (`TEB + 0xE10`); critical sections are `ntdll`'s,
  with Windows XP's fields and algorithm.
- **Heaps.** `HeapCreate` makes a heap with arenas of its own, which
  `HeapDestroy` gives back to the host (`SXW_SVC_FREE`); with a maximum size
  it holds no more than that. `HeapAlloc`, `HeapFree`, `HeapReAlloc` and
  `HeapSize` are `ntdll`'s `RtlAllocateHeap` and the rest, and like Windows
  XP's only a failed `HeapAlloc` sets the last error (8).
- **Atoms.** A local table and a global one, both this process's: Windows'
  global table is the session's, and nothing here uses DDE. Names of 1 to
  255 characters without case, reference counts, "#123" and `MAKEINTATOM`
  as integer atoms below `0xC000`, and Windows XP's errors.
- **The version** is Windows XP Professional SP3: `GetVersion` is
  `0x0A280105`, `GetVersionExA` 5.1.2600 "Service Pack 3".
- **Strings and code pages.** The ANSI and OEM code pages are both
  Windows-1252 (Windows XP in Spanish has 850 for OEM, which only console
  programs see); UTF-8 converts exactly. `lstrcmp` and `lstrcmpi` compare by
  code unit, `lstrcmpi` folding ASCII and Latin-1, where Windows uses the
  locale's collation ("a" sorts before "B" there, after it here).
- **The locale** is [below](#the-locale).
- **Modules.** `GetModuleFileNameW` asks the host for the module's path, so
  it is `C:\...` under the guest's drive and `Z:\...` anywhere else; cut
  short, it is not terminated and the last error is left alone, as on
  Windows XP. `LoadLibrary` of a Windows path (MFC loads
  `C:\WINDOWS\system32\MFC42LOC.DLL`) looks the file name up in the usual
  order. `LoadLibraryEx`'s flags are not honoured: a DLL asked for as a data
  file is loaded as a module. `FreeLibrary` succeeds and unloads nothing.
- **Resources** are found by `dlls/common/resource.c`, shared with `user32`:
  ids, names in any case, `"#123"` as an id, and a language (the first when
  the one asked for is not there). An `HRSRC` is the address of the
  resource's data entry, and the data never moves.
- **`GetObjectW`** answers a font's `LOGFONTW` as it was made. The stock
  fonts are the System font but `DEFAULT_GUI_FONT`, Windows XP's MS Shell
  Dlg at -11 (13 high, 5 wide on average on the strike), which WordPad sizes
  its format bar from. The System font's `tmAveCharWidth` is 6 where XP's is
  7, so a size made from it (a tab control's minimum tab width) comes out 6
  pixels narrower; `propsheet.exe` gives its tab controls Liberation Sans
  for that reason.
- **A device context's state** (WP10, `dcstate.exe`): `SetViewportOrgEx`,
  `OffsetViewportOrgEx`, `SetWindowOrgEx` and their `Get`s move where
  logical (0, 0) lands; `IntersectClipRect` and `ExcludeClipRect` cut a
  clipping region kept in device units, so a later origin does not move it;
  `GetClipBox` answers it in logical units with its complexity; `SaveDC` and
  `RestoreDC` keep the objects, colours, modes, origins and clip, by level
  from 1 or counting back. The clip calls answer the region's complexity, as
  documented; Windows XP answers `COMPLEXREGION` whatever it is, even empty,
  which is not copied. Region objects (`CreateRectRgn`, `SelectClipRgn`)
  stay [declared](#declared-entry-points).
- **`RegisterClipboardFormatW`** shares `RegisterWindowMessageW`'s table, as
  Windows' atom table: the same name gives the same number from either.
- **`GetSystemMetrics`** answers Windows XP's classic style at 96 dpi, and the
  screen's size from the host.
- **`MulDiv`** rounds half away from zero over a 64-bit product and answers
  -1 for a zero divisor or a result that does not fit, as Windows XP did for
  every case in `startup.exe`.
- **`GetStartupInfoA`** fills `cb` and nothing else: nothing asked for a
  window position, title or handles.
- **`GetModuleHandleA` and `LoadLibraryA`** add `.dll` to a name without an
  extension, as Windows does. `LoadLibraryA` and `GetProcAddress` run on the
  host's loader: a DLL loaded at run time maps and binds like one loaded with
  the process, and `ntdll` runs its `DllMain` with a null `lpReserved`. A DLL
  loaded at run time may not have a TLS directory (Windows XP loads one and
  its TLS does not work; this refuses it with `ERROR_DLL_INIT_FAILED`). A
  `DllMain` that refuses leaves its DLL mapped: there is no `FreeLibrary` yet.
  Errors are Windows': 126 for a missing module, 127 for a missing name or
  ordinal, 193 for a bad image.
- **The registry functions** reach the host's store (below). Volatile keys,
  a class and security attributes are not kept; `RegCreateKeyExW` accepts the
  default options only. The ANSI functions convert names and string data
  through Windows-1252.

## user32 and gdi32

`user32` is the window manager of the guest; the host's window manager only
frames its top-level windows. Everything is in guest memory: classes, the
window tree, the message queues, invalid regions, timers, focus, capture and
activation. A window belongs to the thread that made it: each thread has its
own queue for what is posted to it and its windows and for their input, its
windows' timers and paint come to it, and a message sent from another
thread waits in its queue until it looks there, as on Windows (see
[Threads](#threads)). Focus, capture and the active window are one for the
process.
The messages each call sends, and their order, are the ones Windows XP sent
`window.exe` (see [Fixtures](#fixtures)); among them:

- `CreateWindowEx` sends `WM_GETMINMAXINFO` (top-level only), `WM_NCCREATE`,
  `WM_NCCALCSIZE` and `WM_CREATE`. A child then gets `WM_SIZE` and `WM_MOVE`
  at once and its parent `WM_PARENTNOTIFY`; a top-level window gets them from
  `DefWindowProc`'s `WM_WINDOWPOSCHANGED` the first time it is shown.
- The first `ShowWindow` creates the host window and sends `WM_SHOWWINDOW`,
  `WM_WINDOWPOSCHANGING`, the activation (`WM_ACTIVATEAPP`, `WM_NCACTIVATE`,
  `WM_ACTIVATE`, whose default sets the focus), then erases the window and
  its children now (`WM_ERASEBKGND`), then `WM_WINDOWPOSCHANGED`.
- `GetMessage` takes posted messages, then `WM_QUIT`, then input, then
  `WM_PAINT` (parents before children), then `WM_TIMER`, and presents what
  was drawn before it waits. A mouse message, when it is taken, first sends
  `WM_NCHITTEST`, a click's `WM_PARENTNOTIFY` up the parents, a click's
  `WM_MOUSEACTIVATE` when its window is not the active one, and
  `WM_SETCURSOR`; none of them while the pointer is captured. `GetKeyState`
  changes as each input message is taken, not as it arrives.
- `TranslateMessage` posts `WM_CHAR` with the character the host typed for
  the key, in UTF-16; a key whose character has no virtual key here (`ñ`,
  an accented vowel) arrives as `VK_PACKET`, as Windows sends it
  ([INPUT.md](../kernel/INPUT.md#the-character-a-key-types)), and for F1 the undocumented `WM_KEYF1` (`0x004D`), which
  `DefWindowProc` turns into `WM_HELP` with a `HELPINFO` for the window, as
  Windows XP does and Solitaire expects; a double click is two presses within 500 ms and 2 pixels in a
  `CS_DBLCLKS` window.
- `DestroyWindow` hides the window, deactivates it (`WM_NCACTIVATE`,
  `WM_ACTIVATE`, `WM_ACTIVATEAPP`, `WM_KILLFOCUS`), then sends `WM_DESTROY`
  parents first and `WM_NCDESTROY` children first.
- The frame's close (its button, or Alt+F4, which the window manager keeps)
  arrives as an input `WM_SYSCOMMAND(SC_CLOSE)`; `DefWindowProc` makes it
  `WM_CLOSE`, and `WM_CLOSE` `DestroyWindow`. A program that keeps the window
  (`WM_CLOSE` without `DestroyWindow`, its user's Cancel to "save changes?")
  is seen when `DispatchMessage` returns from that `WM_SYSCOMMAND` with the
  window still there: user32 says so with `SXW_SVC_WINDOW_CLOSE_DECLINED`,
  and winhost turns the close down with `sxnwm_decline_close`, so the window
  is not shown as not responding, the next close reaches the program again
  (winhost hands over each numbered request once), and a session that was
  ending is not ended. windowd takes a declined close from a main window
  only: an owned window that keeps its close still waits for the window to
  go. `win32-window` closes `window.exe keep` twice.

**Frames.** A child with `WS_BORDER` has a one-pixel `COLOR_WINDOWFRAME`
border outside its client area, which `DefWindowProc` paints on
`WM_NCPAINT`; `BeginPaint` sends that first when the window was shown, moved
or resized since. A top-level window's frame is the window manager's, and a
disabled one draws its menu bar in `COLOR_GRAYTEXT`, flat, as Windows XP
does while a dialog or message box it owns is open. The program's main
window takes its class's small icon (`RegisterClassExW`'s `hIconSm`, else
its icon) to the host as 16x16 pixels (`SXW_SVC_WINDOW_ICON`), for its
caption and taskbar button.

**Drawing.** A top-level window's client area is a buffer in guest memory,
0x00RRGGBB per pixel, which every window of its tree draws on through a
device context: the window's origin on it and a clip region (inside its
ancestors, without its children when it has `WS_CLIPCHILDREN`, and inside
the update region for `BeginPaint`). gdi32 records what each call touched,
and user32 sends those rectangles to the host
(`SXW_SVC_WINDOW_PRESENT`), which copies them onto the window's surface;
copying, rather than mapping the surface a second time below 4 GiB, keeps
the guest out of `windowd`'s surface layout and costs no view. Regions are
up to 32 disjoint rectangles (`dlls/common/region.c`); `gdi32/raster.c`
fills under any ROP3 that reads no source, draws lines under any ROP2 with
the end point left out and a tie going to the smaller coordinate, the rule
Windows XP's lines follow in every octant, and draws glyphs.

**Text.** A font is drawn one of two ways (WP6).

- **The interface's faces** (System, MS Shell Dlg, MS Shell Dlg 2, MS Sans
  Serif, Microsoft Sans Serif, Tahoma) keep
  the platform's 13 px UI strike, MS Sans Serif
  ([UI_FONTS.md](../desktop/UI_FONTS.md)), compiled into `gdi32` from the
  same table the desktop uses. A weight of 600 or more, and the stock
  System font, are drawn twice one pixel apart with one more pixel of
  advance, as Windows emboldens a bitmap font. Their vertical metrics are
  the requested font's on Windows XP, because programs size windows from
  them: System is 16 pixels high with an ascent of 13; the others have
  Tahoma's proportions (2049 and 423 units of a 2048-unit em, 13 pixels at
  -11). They do not follow the Appearance tab, a gap kept on purpose: a
  Win32 dialog is laid out in those pixels.
- **Any other face** is a TrueType file the host opens with `libsxfont`
  ([FONT_LIBRARY.md](../desktop/FONT_LIBRARY.md#win32-through-winhost-wp6)):
  `winhost` lists `/system/fonts` and `C:\windows\fonts`, the harness
  `assets/fonts/liberation` and `assets/desktop/fonts` (or each `--fonts
  DIR`). Services 58 to 62 (`SXW_SVC_FONT_OPEN`, `_CLOSE`, `_ADVANCES`,
  `_GLYPH`, `_FACE`) open a font for a `LOGFONTW`, give its metrics and
  advances, a glyph's coverage, and the faces to enumerate. A family the
  host lacks takes its metric-compatible Liberation face (Arial, Times New
  Roman, Courier New), else the default for its pitch and family, as does
  a font made with no face.

The rules the host follows, each measured on Windows XP RTM with
`text.exe`:

- **Size.** An `lfHeight` of 0 is -16; a negative one is the em in pixels;
  a positive one is the cell, and the em is the one whose ascent and
  descent add up nearest to it, or, in a face with a `VDMX` table, the
  first record that equals it, else the last below it (Arial at 12 is
  9 ppem).
- **Metrics.** Ascent and descent from `VDMX` at that size, else from the
  scaled `usWinAscent` and `usWinDescent`. The rest of `TEXTMETRICW` and
  `OUTLINETEXTMETRICW` scale from font units by the em, or by the cell for
  a positive height in a face without `VDMX`, through a 16.16 factor
  rounded first; the enumeration's numbers are rounded once. The cap and x
  heights are half and a quarter of the em whatever OS/2 says, the caret
  slope is `hhea`'s, the italic angle is in tenths rounded down, and an
  underline or strike-out thinner than half a pixel reports 0 and is drawn
  a pixel thick. Weights 600 to 699 take the regular file with synthetic
  bold and report 700.
- **Advances** are the hinted ones (FreeType's v35 interpreter takes them
  from `hdmx` where the face has one); a fixed-pitch face has one advance,
  its `advanceWidthMax` scaled.
- **Drawing.** `ExtTextOutW` fills its rectangle (`ETO_OPAQUE`), clips to
  it (`ETO_CLIPPED`), takes per-character advances, the alignment
  (`TA_CENTER` leaves an odd width's spare pixel on the left),
  `TA_UPDATECP`, the background mode, and underline and strike-out bands.
  Grey edges are drawn where the face's `gasp` asks for them, in sixteenths
  of coverage blended in linear light with a gamma of 2.3, XP's standard
  smoothing; `SystemParametersInfoW` answers `SPI_GETFONTSMOOTHING` 1 and
  `SPI_GETFONTSMOOTHINGTYPE` `FE_FONTSMOOTHINGSTANDARD`, and
  `SPI_GETNONCLIENTMETRICS` Windows XP's classic metrics (borders 1, scroll
  bars 16, captions 18 and small ones 12 by 15, menus 18) with Tahoma at
  -11 for every font, bold for the captions, `DEFAULT_CHARSET`; a `cbSize`
  other than the structure's fails. MFC makes its status bar's font from
  `lfStatusFont`.
- **Enumeration.** `EnumFontFamiliesExW` gives one entry per charset the
  face's code-page ranges hold, in XP's order (Western, Hebrew, Arabic,
  Greek, Turkish, Baltic, Central European, Cyrillic, Vietnamese, ...),
  with English script names; its metrics are at an em of 32 pixels. A
  family's faces come by full name, as XP's Fonts key lists them; families
  by name. A signed file (`DSIG`) adds `NTM_DSIG` and `NTM_TT_OPENTYPE`.

What still parts from Windows XP: the ink of a glyph by a pixel or a few
(FreeType's rasterizer is not XP's), the advances of a few glyphs of
Microsoft's own faces by one pixel (Arial and Times New Roman at some
sizes; their hinting is not reproduced glyph for glyph), the order of the
families in a whole enumeration (XP lists them as they were installed), and
`AddFontResourceW`, which answers 0: fonts come from the directories only.
`TextOutW` is `ExtTextOutW` with no rectangle. `DrawTextW` breaks lines,
aligns them, draws `&` prefixes and computes rectangles, but does not clip
to its rectangle.

What is refused or bounded, and why:

- **One main window per process**, the `windowd` main window; every other
  top-level window (a dialog, a message box, a menu's popup) is a window it
  owns, since `windowd` owns windows only from a main one.
- **The window manager owns a top-level window's size and place.** A size
  it does not grant arrives as `WM_SIZE`; `MoveWindow` moves and sizes a
  child but only moves a top-level window, and `SetWindowPos` sizes one only
  until it is first shown (a property sheet grows in `WM_INITDIALOG`, before
  the window manager sees it); `ClientToScreen` counts from the
  position the program gave, since `windowd` does not say where it put the
  window. A dialog is placed by the window manager, centred over its owner,
  not where its template says.
- **`SetCursorPos` fails** with `ERROR_CALL_NOT_IMPLEMENTED`: the pointer is
  the window manager's. Only keyboard play in Solitaire calls it, to put the
  pointer on the selected card, and the game is complete with the mouse
  ([WIN32_SOLITAIRE_PROFILE.md](WIN32_SOLITAIRE_PROFILE.md#decisions)).
- `GetSysColor` answers Windows XP's classic colours.
- `GetDC(NULL)` answers `GetDeviceCaps` (the screen's size, 96 DPI, 32 bits)
  and draws nothing.

**Bitmaps.** A device-dependent bitmap is monochrome or in the screen's
32-bit format; both keep 0x00RRGGBB pixels, a monochrome one only black and
white. Each rule below was checked against Windows XP (`cards.exe`,
`resource.exe`):

- A memory device context starts with a stock 1x1 monochrome bitmap, so
  `CreateCompatibleBitmap` on a fresh one gives a monochrome bitmap; on any
  other device context, a colour one.
- `LoadBitmap` makes a monochrome bitmap of a one-bit DIB whose palette is
  black then white, and a colour one of anything else (cards.dll's red faces
  are one-bit DIBs too). `gdi32/dib.c` reads both header formats at 1, 4, 8,
  24 and 32 bits, bottom-up or top-down, uncompressed.
- `BitBlt` from monochrome to colour paints black as the destination's text
  colour and white as its background colour; from colour to monochrome, the
  source's background colour becomes white and the rest black. Any ROP3 is
  computed bit by bit.
- `StretchBlt`, when shrinking, ANDs the source pixels that fall on one
  destination pixel (`BLACKONWHITE`, the default mode), spreading them with a
  Bresenham walk from an error of `2 * destination - source` and dropping
  what is left over; when growing, each destination pixel takes the source
  pixel under its centre. Neither size may pass 4096 when they differ.
- `DeleteObject` on a selected bitmap succeeds, and the bitmap goes when it
  is deselected.
- `StretchDIBits` draws 1, 4, 8, 24 and 32-bit DIBs, bottom-up or
  top-down, at their size, grown, shrunk or in part, under any ROP3;
  `CreateBitmap` makes a monochrome or 32-bit bitmap from the caller's bits
  (another depth, a colour one left black). `CreatePen` gives a pen of any
  colour, drawn a pixel wide whatever its width, or `PS_NULL`; `LineTo` and
  `Rectangle` draw with it under any ROP2, `R2_XORPEN` the ruler's
  (`text.exe`, against Windows XP's CRCs).
- Not done: a solid colour brush on a monochrome bitmap is made the nearer of
  black and white, where Windows dithers it. Nothing in the profile draws
  one.

**Resources** are read from the loaded image: its resource directory, type
then name (an id, or a name compared without case) then the first language.
`LoadStringW` with no room returns a pointer into the resource;
`LoadStringA` converts through Windows-1252. An icon or a cursor group gives
the image nearest the size asked for (32x32 unless `LoadImageW` names one),
the deepest among equals; the handle keeps the resource. The system's own
cursors and icons, by id with a NULL instance, have handles and no image.
`TranslateAcceleratorW` sends `WM_COMMAND` with 1 in the high word for a
`WM_KEYDOWN` or `WM_SYSKEYDOWN` that matches a virtual-key entry with exactly
its Shift, Ctrl and Alt, or a `WM_CHAR` or `WM_SYSCHAR` that matches a
character entry. Files (`LR_LOADFROMFILE`) are refused.

## Menus, dialogs and controls

`dlls/user32/menu.c`, `dialog.c` and `controls.c`; what they share with
`user32.c` is in `user32_private.h`. The messages and their order are the
ones Windows XP sent `dialog.exe` (see [Fixtures](#fixtures)), whose output
is byte for byte Windows XP's.

**Menus.** A `MENU` resource (the classic format) becomes a menu bar when its
class names it, or when `CreateWindowEx` is given one. The bar is drawn on
the window's surface, 20 pixels above the client area, which the host's
frame does not know about; `AdjustWindowRect` and `WM_NCCALCSIZE` count 19
for it, as Windows XP does with a caption one pixel shorter than its metric.
A press on the bar is `WM_NCLBUTTONDOWN` with `HTMENU`, which
`DefWindowProc` turns into `WM_SYSCOMMAND(SC_MOUSEMENU)`; Alt or F10 pressed
and released alone, or Alt with a letter (`WM_SYSCHAR`), is
`WM_SYSCOMMAND(SC_KEYMENU)`. Either runs the menu loop:

- It captures the pointer for the owner and sends `WM_ENTERMENULOOP`,
  `WM_INITMENU`, then for each selection `WM_MENUSELECT` (the item's index
  on the bar, its id in a popup, with `MF_MOUSESELECT` when the pointer chose
  it) and for each popup shown `WM_INITMENUPOPUP` and, when it goes,
  `WM_UNINITMENUPOPUP` followed by the bar item's `WM_MENUSELECT` again.
  It ends with `WM_CAPTURECHANGED`, `WM_MENUSELECT` with `0xFFFF` and no
  menu, and `WM_EXITMENULOOP`; the chosen command is posted as `WM_COMMAND`.
- The pointer moves between bar items and over popup items; a release on an
  item chooses it, a press outside ends the loop. A grayed item can be
  selected but not chosen.
- Keys: arrows move along the bar and the popup (separators skipped), Enter
  chooses, Escape closes the popup and then the menu, Alt or F10 ends it,
  and a letter chooses the item whose mnemonic it is (`WM_MENUCHAR` when
  none is). Keys the menu acts on are not translated into characters. A menu
  entered by keyboard underlines its mnemonics; one entered by pointer does
  not.
- A popup is a host popup at the item's lower left: framed by a raised
  edge, items 17 pixels high, separators 9, as Windows XP's classic menus.
  Windows XP's drop shadow is not drawn.

`EnableMenuItem` answers the old state, or -1 for no such item, and redraws
nothing, as Windows waits for `DrawMenuBar`. `TranslateAcceleratorW`, for a
command the menu has, sends `WM_INITMENU` and `WM_INITMENUPOPUP` first,
nothing more when the item is grayed, and `WM_UNINITMENUPOPUP` after
`WM_COMMAND`. Releasing Alt is `WM_SYSKEYUP` only when no other key went
down or up while it was held; otherwise it is `WM_KEYUP`.

**Dialogs.** `DialogBoxParamW` reads a classic `DLGTEMPLATE`. Its font gives
the dialog base units, the alphabet's average width rounded as Windows does
and the font's height, 6 and 13 for `MS Shell Dlg` 8 here as on Windows XP,
so a dialog and its controls have Windows XP's sizes and places in pixels.
In Windows XP's order: the owner is disabled (`WM_CANCELMODE`,
`WM_KILLFOCUS`, `WM_ENABLE`), the dialog gets `WM_SETFONT`, its controls are
made (each with `WS_EX_NOPARENTNOTIFY` and `WM_SETFONT`), `WM_INITDIALOG`
names the first tab stop and, answered TRUE, focusing it activates the
dialog before it is visible; `WM_CHANGEUISTATE(UIS_INITIALIZE)` follows, and
the modal loop shows the dialog when its queue first runs dry and sends the
owner `WM_ENTERIDLE`. `EndDialog` enables the owner, gives the dialog itself
the focus, hides it without `WM_SHOWWINDOW` and activates the owner; the loop
then destroys it. The dialog manager's procedure erases with the
`WM_CTLCOLORDLG` brush, answers `DM_GETDEFID` with the template's default
button, saves and restores the focus on deactivation, and turns `WM_CLOSE`
into `IDCANCEL`.

The keyboard is the dialog manager's: Tab and Shift+Tab move through the tab
stops, arrows through a group (from a `WS_GROUP` control to the next), Enter
is the focused default button or `DM_GETDEFID`'s, Escape is `IDCANCEL`, and a
mnemonic, with or without Alt, clicks its button or focuses what follows its
static text or group box. A push button that gets the focus becomes the
default one while it has it. The dialog asks itself `DM_GETDEFID` when the
focus moves, except from one push button to another or onto a push button by
pointer, and the button that lost the focus is redrawn: Windows XP's order,
which shows in the messages. Keyboard cues (focus rectangles and mnemonic
underlines) start hidden in a dialog the pointer opened and shown in one the
keyboard opened, and appear with Tab, the arrows or Alt (`WM_CHANGEUISTATE`,
`WM_UPDATEUISTATE`).

A child dialog (`WS_CHILD`, made by `CreateDialog*`) stays inside the
window it is given, even when that window is a child itself, as the Print
dialog's lower part sits in its page; only a popup dialog is owned by the
top-level window.

`MessageBoxW` is a dialog built in memory, with an icon of its own drawing,
the text and its buttons (`OK`, `Cancel`, `&Yes`, `&No`, `&Abort`, `&Retry`,
`&Ignore`); Escape is `IDCANCEL` only when there is a Cancel button, or `IDOK`
for a lone OK. A lone OK button is numbered `IDCANCEL`, as Windows XP numbers
it (`fontdlg.exe` reads it), and the box still answers `IDOK`. Its children
come in Windows XP's order (`filedlg.exe` reads them): the buttons, the
first with `WS_GROUP`; then, with a sign, an `SS_ICON` static numbered 20
that only holds its place (there are no icon handles; the box draws the
sign); then the text, a static numbered -1 with `WS_GROUP`, `SS_EDITCONTROL`
and `SS_NOPREFIX`. `ShellAboutW` (`shell32`) is one too, built by `shell32` and
run through `SxwDialogBoxIndirectParamW`; it names SavanXP rather than show
Windows' own box. `WinHelpW` fails: there is no help engine, and Solitaire
shows its own message.

**Controls.** The `Button` and `Static` classes, with Windows XP's classic
look read back pixel by pixel: push and default push buttons, check boxes
(automatic or not), radio buttons (automatic or not), three-state boxes, group
boxes, owner-drawn buttons (`WM_DRAWITEM` with `ODA_DRAWENTIRE`, `ODA_FOCUS`
and `ODA_SELECT`, and the hidden cues as `ODS_NOFOCUSRECT` and `ODS_NOACCEL`),
and left-, centre- and right-aligned static text. A push or owner-drawn button
asks its parent for `WM_CTLCOLORBTN`, the others for `WM_CTLCOLORSTATIC`, and
paints the background the answer gives. A click presses a button while the
pointer is on it and notifies `BN_CLICKED` on release; Space does the same;
`BM_CLICK` too. An owner-drawn or radio button notifies a double click. A
radio button the keyboard moves to is clicked, and a checked radio button is
its group's tab stop. Group boxes and plain static text let the pointer
through to what is under them. State changes are painted at once, as Windows
paints them; a style change waits for the next `WM_PAINT`. The focus
rectangle is `DrawFocusRect`'s: the outline's pixels at odd x + y XORed with
the background colour, the others with the text colour.

**At run time (WP5).** Menus are also built and changed by program:
`CreateMenu`, `CreatePopupMenu`, `AppendMenuW`, `InsertMenuW`,
`ModifyMenuW`, `DeleteMenu`, `RemoveMenu`, `CheckMenuItem`,
`GetMenuState` (a popup's item count in the high byte), `GetMenuStringW`,
`GetSubMenu`, `SetMenu` and `DrawMenuBar`; a menu keeps its own copy of
each item's text. Owner-drawn items are measured and drawn through the
owner (`WM_MEASUREITEM`, `WM_DRAWITEM` with `ODT_MENU`), a checked item
shows Windows XP's 7-pixel tick in its 13-pixel check column, and
`TrackPopupMenu` runs the same loop for a popup on its own
(`TPM_RETURNCMD` answers the command instead of posting it).
`CreateDialogParamW`, `CreateDialogIndirectParamW` and
`DialogBoxIndirectParamW` take templates in both formats, the classic and
the extended (`DLGTEMPLATEEX`); a modeless dialog is a host window of kind
`SXW_WINDOW_MODELESS` (the owner stays enabled) and is shown with
`UpdateWindow` at once, as Windows XP paints it. `IsDialogMessageW` asks
the message filter hook first (`MSGF_DIALOGBOX`). The dialog class keeps
the 30 bytes of `DWL_MSGRESULT`, `DWL_DLGPROC` and `DWL_USER`, and
`DefDlgProc` answers what the procedure left in `DWL_MSGRESULT`.
`GetDialogBaseUnits` is 8 by 16, the system font's.

What is left out: the system menu's own items, submenus of a popup menu
and menu bars that wrap.

## Hooks and subclassing

`dlls/user32/hook.c` and `winpos.c`, checked by `hooks.exe` against
Windows XP (see [Fixtures](#fixtures)). MFC attaches its objects to windows
from a `WH_CBT` hook and subclasses every window it makes, so the order of
what these calls send is what matters.

- **Hooks.** `SetWindowsHookExW` installs `WH_CBT`, `WH_CALLWNDPROC`,
  `WH_CALLWNDPROCRET`, `WH_GETMESSAGE` and `WH_MSGFILTER` for one thread, or
  for every thread of the process when it names none and gives a module;
  others fail with error 1426, and a thread hook without a thread 1428. The
  newest hook of a kind runs first and `CallNextHookEx` passes on to the
  next older one; `UnhookWindowsHookEx` of a hook that is gone fails with
  1404.
- **Where they are called.** The CBT hook sees `HCBT_CREATEWND` before the
  window gets any message (with `hwndInsertAfter` `HWND_TOP`; a nonzero
  answer makes `CreateWindowEx` fail), `HCBT_ACTIVATE`, `HCBT_SETFOCUS`
  before the activation that a focus change brings, `HCBT_SYSCOMMAND`, and
  `HCBT_DESTROYWND` for a window given to `DestroyWindow` and the windows
  it owns, never for its children. The window procedure hooks see sent
  messages only, with wParam 0 from the same thread. The message hook may
  change the message it is given. The filter hook sees the dialog manager's
  messages (`MSGF_DIALOGBOX`), the menu loop's (`MSGF_MENU`) and a scroll
  bar's tracking (`MSGF_SCROLLBAR`).
- **Window longs.** `GetWindowLongW` and `SetWindowLongW` read and write
  `GWL_WNDPROC` (subclassing), `GWL_STYLE` and `GWL_EXSTYLE` (with
  `WM_STYLECHANGING` and `WM_STYLECHANGED`), `GWL_ID`, `GWL_USERDATA`,
  `GWL_HINSTANCE`, a dialog's `DWL_` values and the class's extra bytes;
  `CallWindowProcW` calls the procedure a subclass saved. The system classes
  keep Windows XP's class styles and extra bytes (Button 4, Static 4, Edit
  6, ListBox 4, ComboBox 4, ScrollBar 72, the dialog class 30).
- **Properties.** `SetPropW`, `GetPropW` and `RemovePropW`, by name or atom,
  over global atoms; a window's are freed with it.

## Positions

`SetWindowPos` sends what Windows XP sent `hooks.exe`: `WM_WINDOWPOSCHANGING`
always; `WM_NCCALCSIZE` when the size or the frame changes; then, when
anything changed at all, `WM_WINDOWPOSCHANGED` with `SWP_NOMOVE`,
`SWP_NOSIZE` and `SWP_NOZORDER` added for what did not change,
`SWP_NOCLIENTSIZE` (`0x800`) and `SWP_NOCLIENTMOVE` (`0x1000`) for the client
area, and `SWP_NOREDRAW` when the parent is hidden. `DefWindowProc` turns
`WM_WINDOWPOSCHANGED` into `WM_MOVE` and then `WM_SIZE`. `MoveWindow` and
`ShowWindow` go through it. A deferred set (`BeginDeferWindowPos`,
`DeferWindowPos`, `EndDeferWindowPos`) sends every `CHANGING` first and then
every `CHANGED`. A child shown or moved without `SWP_NOACTIVATE` gets
`WM_CHILDACTIVATE`; hiding a visible child erases its parent at once.

Activating or showing a top-level window brings up its whole owner group,
the top first: the window itself with its own flags, the others with
`0x13`. `SetParent` moves a child under another, hidden and shown again.
`CreateWindowEx` follows Windows XP's rules too: a visible child of a hidden
parent only gets `WM_SHOWWINDOW`, a popup gets `WM_SIZE` and `WM_MOVE` when
it is made, `WM_GETMINMAXINFO` goes only to overlapped and sizable windows,
a framed window gains `WS_EX_WINDOWEDGE`, a top-level one keeps
`WS_CLIPSIBLINGS`, and `WM_PARENTNOTIFY` goes to the immediate parent only.

The window tree (`GetWindow`, `GetTopWindow`, `IsChild`, `EnumChildWindows`,
`EnumWindows`), screen coordinates (`GetWindowRect`, `ScreenToClient`,
`MapWindowPoints`, `WindowFromPoint`, `ChildWindowFromPoint`) and
`GetWindowPlacement` and `SetWindowPlacement` are there for MFC's frames. A
popup with no caption, owned by another window, is drawn whole on its own
surface (a host popup), and the pointer is given to it across top-level
windows in screen coordinates while it has the capture: that is how a
combo box's list and a menu work.

## Carets

`dlls/user32/caret.c`: one caret for the process, owned by a window, with a
hide count. It is drawn by inverting its rectangle, so drawing it twice
takes it away; `BeginPaint` takes it off, and `EndPaint` puts it back at
once and starts its blink again, as Windows XP does, so the caret is on the
window after every paint. It blinks every `GetCaretBlinkTime` milliseconds,
530 unless the program sets another. The calls fail as Windows XP's did: no
caret is `ERROR_ACCESS_DENIED`, a window that does not own it fails without
an error, and a new caret keeps the old one's position. `controls.exe` sets
a blink of ten seconds while it runs, so the caret is on the screen at
every dump wherever its blink had come to on each system.

## Scroll bars

`dlls/user32/scroll.c`. A window with `WS_HSCROLL` or `WS_VSCROLL` has its
bars in its non-client area (`WM_NCCALCSIZE` makes room, `WM_NCHITTEST`
answers `HTVSCROLL` and `HTHSCROLL`), and the `ScrollBar` class is one as a
control. Both keep a range, a page and a position as Windows XP does: the
page is cut to the range, the position to what the page leaves, and a
window's bar is hidden when its page covers its range and shown again when
a range is set (`SetScrollInfo`, `SetScrollRange`, `SetScrollPos`,
`ShowScrollBar`, `EnableScrollBar`, the `SBM_` messages).

They look as Windows XP's classic bars do, read back pixel by pixel from
`controls.exe`: raised arrow buttons with a triangle 4 rows deep and 7
pixels wide in a 16-pixel button (the one pointing left a pixel further
left), a track of the highlight and face colours on alternate pixels with
the face colour where x + y is even, and a raised thumb as long as the page
takes of the track, placed and followed by rounding to the nearest, as
`MulDiv` does. A press on an arrow or the track repeats after 400 ms and
then every 50 ms; a press on the thumb sends `SB_THUMBTRACK` with the
position at once and on every move, then `SB_THUMBPOSITION` and
`SB_ENDSCROLL`. A scroll bar control takes the focus on a click only with
`WS_TABSTOP`. `ScrollWindowEx` moves the pixels on the surface and
invalidates what had no source.

## Edit, list box and combo box

`dlls/user32/edit.c`, `listbox.c` and `combo.c`, with the messages, the
notifications, their order and the pixels `controls.exe` got from Windows
XP, driven by its input script.

- **Edit** is single-line: typing and deleting, a selection by keyboard
  and pointer, a caret, horizontal scrolling, Cut, Copy and Paste, one
  level of undo, a limit (30,000 by default; 0 means `0x7FFFFFFE`) and the
  `EM_` messages. A control made with text tells its parent `EN_UPDATE` and
  `EN_CHANGE` from `WM_CREATE`. A replacement the limit cuts sends
  `EN_MAXTEXT` before `EN_UPDATE` and `EN_CHANGE`. Windows XP takes
  `WS_BORDER` out of the style and draws the line itself inside the client
  area, so the style a program reads back lacks it. Inside a combo box the
  control carries `ES_COMBO` (`0x200`), draws its text from its corner and
  hides its selection without the focus even with `ES_NOHIDESEL`.
- **ListBox** holds items with text and a value, sorted with
  `CompareStringW` ignoring case (a new item goes ahead of one that
  compares equal) or in the order given, one selection, a caret item, a top
  item, integral height and owner-drawn items, fixed or variable.
  `LB_INSERTSTRING` past the end and `LB_SETCURSEL` past the end fail and
  change nothing. Deleting an item sends `WM_DELETEITEM` whatever it holds;
  emptying or destroying the list sends it, from the last item, only for an
  owner-drawn one. `LBN_SELCHANGE` goes out only when the selection moved.
  Multiple selection is not written.
- **ComboBox**, simple, drop-down, drop-down list and owner-drawn, is an
  Edit control (id 1001) and a list box (id 1000, class `ComboLBox`): a
  child of a simple one, an owned popup with `WS_BORDER` for the others.
  Windows XP moves `WS_VSCROLL` from the combo box to its list, drops its
  `WS_BORDER` and adds `CBS_HASSTRINGS` when it is not owner-drawn. The field is as high as the
  font and two pixels, or what `WM_MEASUREITEM` answers for item -1 (it is
  offered the system font's height and two, since the measure comes before
  `WM_SETFONT`); the box is the field and six. A simple one's list is a
  whole number of items high under the box. The dropped list is as high as
  the height given at creation less the box at creation, and that is what
  `CB_GETDROPPEDCONTROLRECT` adds to the box. The button is 16 pixels wide
  inside a sunken edge, with the arrow of the scroll bars.
- **The combo box's order** is Windows XP's: a choice made in the list
  sends `CBN_SELENDOK`, then `CBN_CLOSEUP` when the list was down, then
  `CBN_SELCHANGE`; a move in the dropped list by keyboard sends only
  `CBN_SELCHANGE`; Enter sends `CBN_SELENDOK` and `CBN_CLOSEUP`; Escape and
  losing the focus send `CBN_SELENDCANCEL` (a simple one sends nothing
  there) and `CBN_CLOSEUP` when it was down. The field is drawn before the
  parent hears `CBN_SETFOCUS`, and again when the button comes up. An
  owner-drawn list draws `ODA_FOCUS` off and on around its items while it
  is down, for item -1 when nothing is chosen. What is typed in the edit
  control finds its item: chosen in a dropped list, only scrolled to in a
  closed one, whose selection goes. `WM_SETTEXT` reaches the edit control
  without a `CBN_EDIT` notification, and a drop-down list ignores it.
  `CB_SETCURSEL` scrolls the list to the item and leaves everything as it
  was for an index past the end. A simple combo box's list is always down
  (`CB_GETDROPPEDSTATE` is TRUE).

## The clipboard

`dlls/user32/clipboard.c` puts Win32's clipboard over SavanXP's
([CLIPBOARD.md](../desktop/CLIPBOARD.md)), through the `CLIPBOARD_SET`,
`INFO`, `FORMAT` and `GET` services (`loader/clipboard.c`): in `winhost`
over `/dev/clipboard` with SUN's typed calls (`sxn/sxnclip.h`), in the
harness over a set in memory that `--clipboard FILE` keeps between runs;
an input script's `clipsave FILE` and `clipload FILE` write that set to a
file and put one back, so a script plays the other program of a copy (the
WordPad session; `win32_input.py` skips them, the guest's own program
doing that part).

- **While a program is the owner**, its own handles are what
  `GetClipboardData` gives back. When it closes the clipboard after
  changing it, every format that is memory goes to the system's set:
  `CF_UNICODETEXT` (or the text made from `CF_TEXT` or `CF_OEMTEXT`) as
  UTF-8 with LF line ends, `Rich Text Format` as `text/rtf` without its
  NUL, `CF_HDROP` as `text/uri-list`, another registered format as
  `application/x-win32-NAME` and a numbered one as `application/x-win32-cfN`,
  in the program's order with RTF and file lists first after the text.
  GDI formats stay with the program.
- **Delayed rendering** (`SetClipboardData` with no handle) is rendered
  when the clipboard closes, and `WM_RENDERALLFORMATS` when its owner goes:
  the system's set is a value with no owner.
- **Made formats.** From any text format Windows XP makes `CF_LOCALE` and
  the other two text formats when the clipboard closes, listed after what
  was set: `CF_LOCALE`, then the others by number. `CF_OEMTEXT` is code page
  437, as an English Windows XP's (kernel32 converts `CP_OEMCP` with it).
- **Another program's set** is read when the clipboard is opened or asked
  about, each format only when it is asked for.
- **Sequence.** `GetClipboardSequenceNumber` is the system's sequence plus
  what this program counted: `EmptyClipboard`, every `SetClipboardData` and
  every format made at `CloseClipboard`, as Windows XP counts them, the
  system's own step at the close counting once. Programs compare
  differences, never values.
- `OpenClipboard` while another window has it open fails without an error
  code, as on Windows XP.

`clip.exe` checks all of it in one program and, with `put` and `get`, across
two: on SavanXP `win32test` reads what `put` left with SUN's calls, writes
the same set itself, and `get` must print what Windows XP printed.

## Drag and drop

`dlls/shell32/drop.c` reads a file list: the `DROPFILES` block a
`WM_DROPFILES` or the clipboard's `CF_HDROP` carries, wide or ANSI, with
`DragQueryFileW` (a name cut to the buffer still answers its whole length,
as Windows XP does), `DragQueryPoint` and `DragFinish`.
`DragAcceptFiles` sets or clears `WS_EX_ACCEPTFILES`. User32 makes such a
block from a `text/uri-list` (`make_drop`).

A drag over a window of the program is SavanXP's
([DRAG_AND_DROP.md](../desktop/DRAG_AND_DROP.md)): `winhost` turns
`windowd`'s drag records into `SXW_EVENT_DRAG` (phase, effects and effect in
`c`) and reads `/dev/dragdata` for `SXW_SVC_DRAG_FORMAT` and `_GET`.
User32 finds the window under the point, then the nearest one with
`WS_EX_ACCEPTFILES` from it up through its parents, as Windows looks; for an
enter or a move it answers copy through `SXW_SVC_DRAG_REPLY` when there is
one and the drag offers `text/uri-list`, and 0 otherwise. On the drop it
reads the list and posts that window `WM_DROPFILES` with the block, the
point in its client coordinates (outside the client area, the top-level
window with the non-client flag). The harness plays the drag with the input
script's `dragover X Y URI...` and `drop X Y`; `clip.exe drop` is the
fixture, in `win32-harness-test` and in the `win32-drop` scenario. A Win32
program as a drag source (`DoDragDrop`) and OLE's `RegisterDragDrop` targets
are not there yet.

## RichEdit

`dlls/msftedit/` is SSW's `msftedit.dll`, at Windows XP's base
(`0x4B460000`), with the `RICHEDIT50W` class WordPad's document is made of
([the plan's decision](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md#richedit-is-written-here-2026-11-21)).
WP7a, the text, WP7b, its formats, WP7c, its streams and RTF, and WP7d,
finding text and the OLE interfaces, are written: `text.c` keeps the text,
converts it in and out and finds in it, `format.c` keeps the formats,
`layout.c` breaks the text into lines, `undo.c` keeps undo and redo,
`rtf.c` reads and writes RTF, `ole.c` answers for OLE, and `msftedit.c` is
the window. Every rule below is what Microsoft's `msftedit.dll` answered
`richedit.exe`, `richformat.exe`, `richstream.exe` and `richfind.exe` on
Windows XP RTM,
and the fixtures' outputs are byte for byte that control's, but for one
difference of fonts (bullets, below).

- **The class.** Registered when the DLL attaches: `CS_GLOBALCLASS |
  CS_PARENTDC | CS_DBLCLKS`, four bytes of window extra, no cursor (the
  control sets the I-beam on `WM_SETCURSOR`), `COLOR_WINDOW` behind. Only
  `RICHEDIT50W`; `RichEdit20W` is `riched20.dll`'s, which nothing loads.
- **The text** is paragraphs ending in one CR, and the document ends in one
  more paragraph mark that is not part of the text: `WM_GETTEXTLENGTH` of
  "abc" is 3, but selecting everything gives 0 to 4, and `EM_GETLINE`
  returns each paragraph's last line with its CR, the last one included.
  Coming in (`WM_SETTEXT`, `EM_REPLACESEL`, a paste), CR LF and a lone LF
  are a CR and CR CR LF is a space; a single-line control keeps what comes
  before the first line break. RTF's `\line` is a soft line break inside a
  paragraph, a VT (U+000B) that ends its line on screen. Going out,
  `WM_GETTEXT` writes CR LF for each CR and VT;
  `EM_GETTEXTEX` and `EM_GETTEXTRANGE` write the CR alone unless asked
  (`GT_USECRLF`). `EM_GETTEXTLENGTHEX` is exact with `GTL_NUMCHARS`,
  `GTL_PRECISE` or no flag, twice the length otherwise, and
  `E_INVALIDARG` for characters and bytes together.
- **Lines** are as wide as the formatting rectangle (or as
  `EM_SETTARGETDEVICE` says: a width in twips on a device wraps there, a
  width of 1 without one stops wrapping, 0 wraps at the window), which is the client
  area less a pixel left and right (`EM_SETRECT` moves it and keeps it as
  insets from the client area's edges, so it follows a scroll bar that
  comes; `EM_SETRECTNP` only stores it for the next layout), less the
  selection bar's 8 pixels with `ECO_SELECTIONBAR`. With `WS_EX_CLIENTEDGE`
  the default starts a pixel down, and a rectangle set is a pixel larger
  left, up and right, kept inside the client area (WP10, `richedit.exe`'s
  edges). A control smaller than its parent answers its own area; Windows
  XP gives it a default the size of the parent's client area, which is not
  copied. A line breaks after a
  run of spaces, which stays at its end however wide, or after a hyphen; a
  word wider than the line breaks where it stops fitting. `EM_SETTARGETDEVICE`
  with a line width of 1 stops wrapping. Widths are `gdi32`'s
  (`GetCharWidthW`) in each character's own font, tabs stop at the
  paragraph's stops and then every 48 pixels, a line is as high as its
  highest ascent and deepest descent on one baseline, and `EM_CHARFROMPOS`
  gives the boundary nearest the point.
- **Character formats** (`EM_SETCHARFORMAT`, `EM_GETCHARFORMAT`, with
  `CHARFORMAT2W` or the first version) are kept per character, the final
  paragraph mark included, as indices into a table of the formats in use.
  Entry 0 is the default: text never formatted points at it, `SCF_DEFAULT`
  changes it in place, and `WM_SETFONT` and `WM_SETTEXT` bring all the text
  back to it. Every `CFM_` bit that names an effect copies its `CFE_` bit
  (`CFM_COLOR` the `CFE_AUTOCOLOR`, `CFM_BACKCOLOR` the `CFE_AUTOBACKCOLOR`);
  `CFM_BOLD` sets the weight to 700 or 400 and `CFM_WEIGHT` alone makes 550
  and up bold. A face set empty with `CFM_FACE`, as WordPad's default
  format is (its string for the face is missing), becomes the face a font
  asked for with none gets, read back with `GetTextFaceW` (Arial on Windows
  XP, Liberation Sans here; `richformat.exe`'s "empty face"), with that
  font's pitch and family.
  A range read back has its last character's values and a mask
  without what its characters disagree on, effect by effect. Text typed or
  put in takes the format of the selection's first character, or, at a
  collapsed selection, the one set on it with `SCF_SELECTION`, which any
  move forgets, or else the character's before it (after it at the start
  of a paragraph). `SCF_WORD` takes the run of one word class after the
  caret, without its spaces. A change through the selection sends
  `EN_SELCHANGE` though the selection stays, then `EN_CHANGE` unless it
  touched only paragraph marks; `SCF_ALL` sends `EN_CHANGE` alone and
  `SCF_DEFAULT` nothing. A `cbSize` of 0 is refused; any size but
  `CHARFORMAT2W`'s is the first version (`CHARFORMAT` has no
  `CFE_AUTOBACKCOLOR`).
- **Paragraph formats** (`EM_SETPARAFORMAT`, `EM_GETPARAFORMAT`) live on
  each paragraph's mark: a paragraph split in two keeps its format in both,
  and paragraphs joined by deleting the marks between them keep the first
  one's. A range read back has its first paragraph's values. The default
  is left-aligned with no indents, style -1 and outline level 1.
  `PFM_OFFSETINDENT` adds to the start indent and stops at 0; more than 32
  tab stops are 32 and a negative count is refused; an alignment outside 1
  to 4 is refused after `EN_CHANGE`. On screen the first line starts at the
  start indent and the others at the offset from it, the right indent
  narrows every line, centred and right-aligned lines leave out their
  trailing spaces (and keep the window's width when nothing wraps),
  justified ones are drawn flush left as Windows XP's control draws them,
  the space before and after a paragraph goes into its first and last
  lines' boxes (`EM_POSFROMCHAR` gives the box's top), and the line spacing
  rules stretch each line, the extra above its text.
- **Bullets** (`PFN_BULLET`) are Symbol's 0xB7 at the first character's
  pixel size, at the start indent; the text starts at the offset, or after
  the bullet and a quarter of its size, whichever is further, and the
  bulleted line holds Symbol's ascent and descent. SavanXP has no Symbol
  and no font with its metrics: without it the bullet is U+2022 in the
  text's own font, so the line does not depend on which face would stand in
  for Symbol, and a bulleted line is as high as its text, 2 pixels short of
  Windows XP's at 12 points. That is the one difference between
  `richformat.exe`'s output here and Windows XP's (`richformat-savanxp.out`
  and `richformat.out`, held together by `win32_richformat_compare.py`).
- **Selections** a program sets (`EM_EXSETSEL`, `EM_SETSEL`) return the
  new end: a negative start puts the caret at the end, a negative end runs
  past the last paragraph mark, which a collapsed selection cannot sit
  after; a range given backwards keeps its anchor at the higher end. The
  highlight is painted at once where the anchor moved and then where the
  caret moved (a selection that comes or goes, whole), and the view
  follows the caret. A selection the user makes is painted once. Shift+End
  takes the paragraph mark; a drag past the end of a paragraph's line takes
  it too. A double click selects the word and the spaces after it, and a
  press on the selection drags it: dropped elsewhere in the control, the
  text moves, as one undo, and stays selected.
- **Notifications.** `EN_CHANGE`, `EN_SELCHANGE` and `EN_VSCROLL` go out as
  `EM_SETEVENTMASK` asks; `EN_UPDATE` goes out with every paint whatever the
  mask, and `EN_MAXTEXT`, `EN_SETFOCUS`, `EN_KILLFOCUS` always. Their order
  is Windows XP's: a paint, then `EN_SELCHANGE`, then `EN_CHANGE`.
  `WM_SETTEXT` of empty text over empty text sends nothing; a paste sends
  `EN_SELCHANGE` even when the caret stays, and so do Delete and
  Backspace. A control destroyed while the clipboard holds its copy sends
  `EN_SAVECLIPBOARD`.
- **Undo** keeps 100 actions (`EM_SETUNDOLIMIT`), each with the formats of
  what it took out and put in; a change of formats is an action of its own,
  unnamed, and undoing or redoing it selects what it was made on.
  `EM_GETREDONAME` keeps naming the last action undone after there is
  nothing left to redo. Typing grows one action
  until something else happens or `EM_STOPGROUPTYPING`; `WM_SETTEXT` and an
  `EM_REPLACESEL` that is not undoable empty both lists. Undoing selects
  what comes back, except after Backspace, where the caret goes after it;
  redoing leaves the caret after what goes in again. `EM_GETMODIFY` answers
  -1 when modified.
- **The limit** is 32,767 characters, 65,536 for a limit of 0. Typing and
  pasting stop at it with `EN_MAXTEXT`; `EM_REPLACESEL` does not, and
  `WM_SETTEXT` raises it to the text's length.
- **Scrolling.** A window made with `WS_VSCROLL` loses it until its text is
  taller than the view; then the bar comes with a range of the text's
  height and a page of the view's, and goes when the text fits again,
  keeping its range. `EM_SETOPTIONS` writes the style back from the options
  with the `WS_VSCROLL` the window was made with, as a bit only, without
  recalculating the frame. Page Up and Page Down move the view a page less
  a line, Page Down as far as the last line at the top, and the caret as
  many lines as the view moved. `SB_THUMBPOSITION` scrolls to the pixel
  without `EN_VSCROLL`.
- **Words** (`EM_FINDWORDBREAK`, Ctrl with the arrows, Backspace and
  Delete): letters and digits, punctuation, the hyphen (which a line may
  break after), spaces, and the paragraph mark are each a class, and a word
  is a run of one class followed by its spaces.
- **The clipboard** is `user32`'s plain one, as Windows XP's control uses it
  in a process that has not initialized OLE: a copy puts `CF_UNICODETEXT`
  with CR LF and "Rich Text Format", the selection's RTF. A paste takes the
  RTF when there is one, formats, paragraphs and last paragraph mark
  included, and otherwise the text, dropping its last paragraph mark.
  `EM_PASTESPECIAL` pastes the format it is given, text or RTF, and answers
  0. With an OLE callback, both ask it first ([below](#finding-text-and-ole)).

### Streams and RTF

`EM_STREAMIN` and `EM_STREAMOUT` (WP7c) move the text through the
program's callback as text in Windows-1252 (`SF_TEXT`), as UTF-16
(`SF_UNICODE`) or as RTF (`SF_RTF`, `SF_RTFNOOBJS`; `SFF_PLAINRTF` writes
the same), all of it or the selection (`SFF_SELECTION`).

- **Reading.** Text is asked for in pieces of 4,094 bytes until the
  callback gives none, RTF in pieces of 4,092 until the document's group
  closes. Read whole, text replaces everything in the format of the first
  character, the final paragraph mark too; RTF replaces it in its own
  formats. Either way undo is forgotten, the caret goes to the start, the
  text counts as modified and `EN_CHANGE` follows (`EN_SELCHANGE` first if
  the selection moved). By selection, it replaces the selection as one
  undoable action, as `EM_REPLACESEL` does; its text starts in the format
  of the paragraph it lands in, without that paragraph's tabs and with its
  first-line indent folded into the left one (`richstream.exe`'s "in
  selection indented"), which is how WordPad pastes RTF. Text answers the bytes read, RTF
  the characters put in. A callback's error stops the reading where it is,
  in `dwError`; a stream that does not start with `{\rtf` (or is empty)
  reads nothing and leaves -16, read whole leaving the control empty; one
  that ends before its group closes keeps what it gave and leaves
  `0x80070026`.
- **The last paragraph.** Read whole, a document whose last paragraph ends
  in `\par` gives that mark to the final one; a document of one paragraph
  gives the final mark the formats it ended in; any other keeps the final
  mark as it was, its paragraph format included.
- **What the reader takes:** the font table (`\fnil` to `\fdecor`,
  `\fprq`, `\fcharset`; with a table, text starts in `\deff`'s font at 12
  points, without one in the control's default), the colour table, `\plain`,
  `\b`, `\i`, the underlines (`\ul`, `\ulw`, `\uldb`, `\uld`,
  `\ulnone`), `\strike`, `\protect`, `\v`, `\super`, `\sub`,
  `\nosupersub`, `\f`, `\fs` (`\fs0` included), `\cf`, `\highlight` and
  `\cb`, `\lang`; `\pard`, `\ql` to `\qj`, `\li`, `\ri`, `\fi`, `\sb`,
  `\sa`, `\sl` with `\slmult` (0 single, negative exact, positive at
  least, `\slmult1` multiple, in twelfths), the tab stops with their kind
  and leader, and the bullet of `{\*\pn\pnlvlblt}` (which also sets a
  numbering start of 1); `\par`, `\line`, `\tab`, the quotes, dashes and
  bullet by name, `\~`, `\-`, `\_`, `\'hh` in Windows-1252 (a Symbol font's
  bytes stay as they are), `\uN` with `\uc`'s fallback skipped, `\binN`
  skipped, and `\ansicpg` and `\deflang` for the header it writes. It skips
  `\pntext`, the style sheet, `\info`, field instructions, every `\*`
  group it does not know, and pictures. Windows XP's control asks the
  callback's `GetNewStorage` for each `\pict` and each `\object`, with
  OLE initialized or not, and keeps a picture only as a static object in
  the storage it gets; SSW has no structured storage until WP11, so it
  asks the same and drops the picture, as XP does when no storage comes
  (`richstream.exe ole` and `richfind.exe ole`, measured after
  `OleInitialize`). Of an `\object` only its `\result` is shown. Paragraph formats it
  makes are kept apart from equal ones the control made, so a paragraph
  after a read keeps its own `\pard` when it is written.
- **What the writer writes:** `{\rtf1\ansi`, `\ansicpg` and `\deflang` as
  the control has them (1252 and the user's language, until a document read
  whole gives its own: `\ansicpg`, or else its default font's code page,
  and `\deflang` or nothing), `\deff0`, the fonts the range uses in the
  order it uses them (Symbol last when a paragraph has a bullet), the
  colours likewise, then `\*\generator Msftedit 5.41.15.1515` and
  `\viewkind4` when the range holds a paragraph mark, and `\uc1`. Each
  paragraph whose format is another one than the paragraph's before starts
  with `\pard` and what differs from the default: the bullet's
  `{\pntext}` and `{\*\pn}` groups, `\fi`, `\li`, `\ri`, `\sb`, `\sa`,
  `\sl` and `\slmult` (rules 1 and 2 as `\sl0\slmult0`), the alignment, the
  tab stops; a bulleted paragraph without `\pard` repeats its `{\pntext}`.
  Each run writes what changes, in the order `\cf`, `\highlight`, `\lang`,
  the underline, `\super`/`\sub`, `\b`, `\i`, `\strike`, `\protect`,
  `\v`, `\f`, `\fs`; the first writes `\f` and `\fs` always. A character
  outside Windows-1252 is `\uN?`; `\par` is followed by CR LF, and the
  document ends with `}`, CR LF and a NUL, all of it in one call of the
  callback. Text out writes CR LF for each paragraph mark but the final
  one, leaves hidden text out, and writes `?` for what Windows-1252 lacks.
- **Not kept**, where Windows XP's control keeps them: Word's style sheets,
  fields, `\listtext`, `\keepn` and `\kerning`; the font binding that gives
  a character outside the font's code page a font of another character set
  (both on reading `\uN` and on `WM_SETTEXT`); `\'hh` in code pages other
  than 1252, which `kernel32` does not have; and Windows XP's handling of a
  `\uc` other than 1 inside a group, which skips one character whatever it
  says. `richstream.exe corpus` reads documents of none of these.

### Finding text and OLE

WP7d: what WordPad's Find and Replace boxes and MFC's `CRichEditView` ask
of the control besides text, formats and streams.

- **Finding.** `EM_FINDTEXT`, `EM_FINDTEXTW`, `EM_FINDTEXTEX` and
  `EM_FINDTEXTEXW` take the string as UTF-16 all four: in a `RICHEDIT50W`
  window Windows XP's control reads the A messages' string as wide too, and
  MFC's Unicode `CRichEditCtrl::FindText` sends `EM_FINDTEXTEX` with a wide
  string. They answer where the match starts, or -1; the EX messages write
  the match in `chrgText`, -1 and -1 when there is none. With `FR_DOWN` a
  match lies within `cpMin`..`cpMax`, -1 for the end, and the first is
  found; without it, within `cpMax`..`cpMin`, -1 for the start, and the
  one nearest `cpMin` is found. A range given the wrong way round, a
  negative `cpMin` and an empty string find nothing; the final paragraph
  mark can be found as a CR, and `\r\n` matches nothing. Case is ignored
  unless `FR_MATCHCASE`, for ASCII, Latin-1, Latin Extended-A, Greek and
  Cyrillic. `FR_WHOLEWORD` wants no letter or digit just before and just
  after the match: "cat" is a word in "x-cat", "cat_1", "(cat)" and
  "cat's", not in "cat2" or "écat".
- **A hidden selection** (`EM_HIDESELECTION`) is not drawn, and moving it
  paints nothing, so MFC's Replace All, which hides it and replaces in a
  loop of `EM_FINDTEXTEX`, `EM_EXSETSEL` and `EM_REPLACESEL`, sends only
  `EN_SELCHANGE` and `EN_CHANGE` until it shows it again.
- **`IRichEditOle`.** `EM_GETOLEINTERFACE` answers 1, with or without a
  pointer to fill, and hands out the same object each time with a
  reference for the caller. The control holds one more and drops it when
  its window goes; the object lives while anyone holds one. Its `IUnknown`
  is a pointer of its own sharing the count. It gives no other interface;
  Windows XP's also gives the Text Object Model's `ITextDocument`, which
  neither WordPad nor MFC asks for and which is not written. It holds no objects: `GetObjectCount` and
  `GetLinkCount` answer 0, `GetObject`, `ConvertObject`,
  `SetLinkAvailable`, `SetDvaspect`, `HandsOffStorage` and `SaveCompleted`
  answer `E_INVALIDARG` for every index, and `SetHostNames`,
  `InPlaceDeactivate` and `ContextSensitiveHelp` `S_OK`. `GetClientSite`
  makes a new client site each time, which does nothing. `InsertObject`,
  `ActivateAs`, `GetClipboardData` and `ImportDataObject` fail: they need
  OLE objects (WP9), and were not measured.
- **The callback.** `EM_SETOLECALLBACK` keeps a reference to the callback
  until the window goes and answers 1; given NULL it answers 0 and keeps
  the one it had. Windows XP's control calls it, where OLE is not
  initialized, at these points only, and SSW's does the same:
  - a copy or a cut calls `GetClipboardData` with the selection and
    `RECO_COPY` (a cut too); the control copies as it does without a
    callback, whatever it answers, since OLE's clipboard is not kept;
  - a paste and `EM_PASTESPECIAL` call `QueryAcceptData` with the
    clipboard as an `IDataObject`, the format asked for (0 for a paste),
    `RECO_PASTE` and `fReally` TRUE; anything but `S_OK` stops the paste,
    and the format the callback writes back is ignored, as on Windows XP.
    `EM_CANPASTE` calls it with `fReally` FALSE and answers 1 only when it
    accepts and the clipboard has the format. The `IDataObject` answers
    `QueryGetData` and `GetData` for `CF_UNICODETEXT`, `CF_TEXT`,
    `CF_OEMTEXT` and "Rich Text Format" on an `HGLOBAL` (a copy the caller
    frees), and `DV_E_CLIPFORMAT` for the rest;
  - `WM_CONTEXTMENU`, which `WM_RBUTTONUP` sends, calls `GetContextMenu`
    with the selection's type and range; a menu it gives is tracked with the
    parent as its owner (not measured) and destroyed, and the message goes
    no further. Without a callback it reaches the parent. The right button
    focuses the control and leaves the selection;
  - an `\object` read in calls `GetNewStorage`; the object is not loaded,
    which needs OLE (WP9), and its `\result` is shown.

  Taking and losing the focus call nothing.

Not there yet: pictures and objects, which wait for structured storage (WP11), horizontal
scrolling, and the I-beam pointer,
which waits for `SetCursor` (only declared). Inside WordPad's process the
DLL does not load yet: see [WordPad](#wordpad).

## Common controls

`dlls/comctl32/` is SSW's `comctl32.dll` (WP8), drawn as Windows XP's
version 5 draws them: the classic look a program without a manifest gets.
A program whose manifest (`RT_MANIFEST` 1) depends on
Microsoft.Windows.Common-Controls 6, as WordPad's does, gets version 6's
differences in the classic theme where they were measured (the toolbar's,
below), and `DllGetVersion` answers 6.0 to it and 5.82 to any other, build
2600, as Windows XP does; MFC reads it to lay out its bars.
The classes are registered when the DLL loads, as Windows XP's are, and
`InitCommonControlsEx` only checks its argument. A control asks its parent
`WM_NOTIFYFORMAT` (`NF_QUERY`) while it is created, and notifies with
`WM_NOTIFY` and the `NM_` codes. Each rule below is what Windows XP's
`comctl32.dll` answered and drew for the fixtures; their outputs, pixels
outside the text included, are byte for byte that DLL's.

### Status bar

`status.c`, `msctls_statusbar32` (WP8a), as `statusbar.exe` measured it.

- **Size and place.** The height follows the font: its line, its internal
  leading (2 without one) and a border above and below, at least a small
  icon's 16 rows with them and at least `SB_SETMINHEIGHT`'s, plus the two
  rows above the parts: 20 with the default font, Tahoma at -11 from
  `SPI_GETNONCLIENTMETRICS`, which `WM_GETFONT` answers. The bar sits along
  the parent's bottom (or top, `CCS_TOP`) across its whole width, when it
  is made, on `WM_SIZE` and on `WM_SETFONT`; `SB_SETMINHEIGHT` waits for the
  next `WM_SIZE`. With `CCS_NORESIZE` the program places it, as MFC's
  `CStatusBar` does.
- **Parts.** `SB_SETPARTS` takes 1 to 255 right edges (-1 for the right
  side) and forgets the texts of parts it drops; `SB_GETBORDERS` answers 0,
  2 and 2. A part starts two pixels after the one before and runs from row 2
  to the bottom; `SB_GETRECT` keeps it 15 pixels from the right side, grip
  or not, and fails in the simple mode. Each part is drawn with a thin
  sunken edge (`SBT_POPOUT`: `BDR_RAISEDINNER`, light above and shadow
  below; `SBT_NOBORDERS`: none), a part ending at -1 to the right side.
- **Texts.** `SB_SETTEXTW` (`WM_SETTEXT` for part 0) paints the part at
  once without erasing it, so a part that turns `SBT_NOBORDERS` keeps its
  old edge until the bar is erased, as on Windows XP. The text keeps two
  pixels from each side of the part, centred in its height; a tab moves
  what follows to the centre and a second to the right
  (`SBT_NOTABPARSING`: neither). `SB_GETTEXTW` and `SB_GETTEXTLENGTHW`
  answer the length and, above it, the type; an owner-drawn part
  (`SBT_OWNERDRAW`) answers its data, sends its parent `WM_DRAWITEM` with
  the part inside its edge as `rcItem` (`CtlType`, `itemAction` and
  `itemState` are not set on Windows XP), and its length is the type alone.
- **The simple mode** (`SB_SIMPLE`, MFC's menu help) draws one sunken part
  across the bar with the text of part 255 (`SB_SIMPLEID`), which is not
  read back; entering and leaving it sends `SBN_SIMPLEMODECHANGE`, and the
  parts keep their texts.
- **The grip**, a 12-pixel square of diagonals (one highlight pixel, two
  shadow, one face) in the bottom-right 13 pixels, is drawn with
  `SBARS_SIZEGRIP`, and without it when the parent can be resized and the
  bar sits in its bottom-right corner; not while the parent is maximized
  (not measured). Where it is drawn, the rightmost 14 pixels answer
  `WM_NCHITTEST` with `HTBOTTOMRIGHT`.
- **The pointer.** Releasing a button sends `NM_CLICK` or `NM_RCLICK`, a
  double click `NM_DBLCLK` or `NM_RDBLCLK`, with an `NMMOUSE` holding the
  part (255 in the simple mode, -2 past the last) and the point;
  `dwItemData` and `dwHitInfo` are not set on Windows XP.

Not written: icons in parts (`SB_SETICON`) and the tooltips of
`SBARS_TOOLTIPS`, which WordPad does not use.

### Toolbar, tooltips and image lists

`toolbar.c`, `tooltip.c` and `imagelist.c` (WP8b), as `commctrl.exe` measured
them on Windows XP RTM (`expected/commctrl.out`, byte for byte; SP3 answers
the same). The fixture gives every toolbar and tooltip Liberation Sans at -11
with `WM_SETFONT`, so sizes and pixels do not hang on the system's UI font,
and its button texts use glyphs SSW draws as XP does (see "Text": a round
capital such as O still parts by a pixel).

- **Layout.** A top margin of 2 on a classic bar of version 5, none on a
  flat one or on any of version 6, kept from when the bar was made (MFC
  makes its bars flat and then classic, so WordPad's start at the top;
  `toolbar.exe` and `toolbar6.exe`); a button is 7 pixels wider than the wider
  of its text and its bitmap, and 6 taller than the bitmap, plus the text's
  height and one more when a button has text (16x15 bitmaps make 23x21
  buttons without text). A separator's width is kept in `iBitmap` (8 when
  it is given 0, else what it is given, as MFC's format bar makes room for
  its combo boxes; `iString` -1); a hidden button has an empty rect; with `CCS_NORESIZE`
  `TB_AUTOSIZE` lays the buttons out but leaves the window alone.
- **Answers.** The button getters answer the state itself, not a BOOL
  (`TB_ISBUTTONENABLED` is `TBSTATE_ENABLED`, 4); `TB_GETBUTTONTEXTW`
  copies the text and answers its length. `TB_MAPACCELERATORW` asks the
  parent first (`TBN_MAPACCELERATOR`), then looks for the letter after `&`,
  then for a text's first letter, where two buttons sharing it send
  `TBN_DUPACCELERATOR` and the first wins; it answers TRUE and stores the
  command.
- **Bitmaps.** `TB_ADDBITMAP` with `hInst` NULL takes `nID` as the
  `HBITMAP` itself and leaves it the program's, as MFC's `CToolBar` hands
  it over; `TB_REPLACEBITMAP` swaps a strip in place. A strip loaded from a
  resource takes the system colours (black, dark grey, light grey and white
  as `CreateMappedBitmap` maps them, and pure blue to `COLOR_HIGHLIGHT`),
  and a strip's colour at (0,0) is drawn as nothing.
- **Drawing.** Classic buttons: highlight above and left, dark shadow
  below and right, shadow inside; a checked or pressed one sunken (dark
  shadow and shadow above and left, highlight below and right) with its
  bitmap and text one pixel down and right (only right in version 6), a
  checked one over a one-pixel
  highlight dither; a disabled one embossed (highlight one pixel down and
  right, shadow over it, for every pixel that is neither face nor
  highlight). The bitmap sits 3 below the top, centred across, the text
  centred under it. A classic toolbar's separators are empty; a drop-down
  button has no arrow without `TBSTYLE_EX_DRAWDDARROWS`.
- **Notifications.** `NM_CUSTOMDRAW` `CDDS_PREPAINT` once per `WM_PAINT`
  when the bar has buttons (per button and after when the answer asks;
  `CDDS_PREERASE` only with `TBSTYLE_CUSTOMERASE`); `TB_CHANGEBITMAP` paints
  at once. Pressing a button paints it and sends `TBN_BEGINDRAG` and
  `NM_LDOWN`; releasing sends `NM_RELEASEDCAPTURE`, `TBN_ENDDRAG`, the
  `WM_COMMAND` and `NM_CLICK`, then the button paints twice. A drop-down
  button sends `TBN_DROPDOWN`, paints, `NM_LDOWN`, and `NM_CLICK` when
  released. `TB_DELETEBUTTON` sends `TBN_DELETINGBUTTON`. Only a
  `TBSTYLE_FLAT` toolbar sends `TBN_HOTITEMCHANGE`.
- **Its tooltip.** With `TBSTYLE_TOOLTIPS` the tooltip is made when first
  needed (the first mouse message, or `TB_GETTOOLTIPS`) and announced with
  `NM_TOOLTIPSCREATED`. Its first tool is the toolbar window
  (`TTF_IDISHWND`, no text); each button's is a callback, and
  `TTN_GETDISPINFOW` comes to the toolbar, which passes it to its parent
  with the command as `idFrom`.

An image list's `rcImage` is the image's place in the strip (`i * cx`),
`ImageList_SetIconSize` drops the images, as version 5 does,
`ImageList_AddMasked` turns the image's transparent pixels black, and a
normal draw with the background `CLR_NONE` goes through the mask like
`ILD_TRANSPARENT`.

The tooltip setters answer 0, `TTM_GETTEXTW` fills the text and answers 0,
`TTM_HITTESTW` looks the tool up by window and id, `TTM_TRACKACTIVATE`
answers 1 when it activates, and `TTM_DELTOOLW` answers 0 after deleting
and keeps the current tool. Every tool added with `TTM_ADDTOOLW` carries
the flag 0x40, as XP's do. A tool's notifications go to the window that
holds it, with its id as `idFrom`. A callback's answer may come in `szText`
alone (MFC writes it there), through `lpszText`, or as a string resource; a
tool's text may be a resource id with `hinst`. A tool whose text is empty
is never shown and does not become the current tool. The tip is a popup
with a one-pixel `WS_BORDER`, its text 2 from the client's left and 1 from
its top, the window 6 wider and 4 taller than the text and the margins;
`TTM_ADJUSTRECT` answers -3,-2,+2,+1, which is not that geometry, as on XP.
The tooltip takes `WM_SETFONT`. Showing a tip asks the text,
`NM_CUSTOMDRAW` (measuring), `TTN_SHOW`, then the text and `NM_CUSTOMDRAW`
for every paint: three the first time its window shows, one after.

Not written: the standard strips (`HINST_COMMCTRL`), customization, the
hot and disabled image lists' drawing, balloon tips and titles.

### Tab control and property sheets

`tab.c` and `propsheet.c` (WP8c), as `propsheet.exe` measured them on
Windows XP RTM (`expected/propsheet.out`, byte for byte), with the pages
passed as MFC 4.2 passes them: an array of 40-byte `PROPSHEETPAGEW`, stepped
through by each page's `dwSize`.

- **Tab layout.** Tabs start at 2,2; a row is the font's `tmHeight` + 5
  tall; a tab is its text plus 12 wide, at least 6 average characters plus
  12 (`TCM_SETMINTABWIDTH` answers that minimum; -1 restores it). The text
  sits 6 from the left and 3 from the top, the selected tab's 2 higher. With
  `TCS_MULTILINE` rows fill left to right up to the width less 2; when there
  is more than one, each row's spare width is shared among its tabs (the
  first take the remainder) and the rows turn so the selected one is at the
  bottom. The display rect is 4 in from the sides and the bottom and 2
  below the rows. The control always has `WS_CLIPSIBLINGS`.
- **Tab answers.** `TCM_SETCURSEL` answers the old selection and notifies
  nothing; the first insert selects tab 0; `TCM_GETITEMW` reports
  `TCIS_BUTTONPRESSED` on the selected tab; an index out of range gets rect
  0,0,0,row height. A click sends `TCN_SELCHANGING` (which may refuse),
  `TCN_SELCHANGE` and always `NM_CLICK`; a key sends `TCN_KEYDOWN` first.
  The selected tab is drawn last, two pixels larger, and its focus
  rectangle in black dots.
- **The sheet.** Its template is comctl32's dialog 1006 (1020 for wizards),
  copied before `PSCB_PRECREATE`. `PSCB_INITIALIZED` comes once the title
  and the tabs are in, before the layout and before any page exists. Pages
  are made when first shown, hidden, from their template with `WS_CAPTION`,
  `WS_DISABLED`, `DS_MODALFRAME` and `DS_CONTEXTHELP` taken off (the last
  two from `printdlg.exe`'s page) and `WS_TABSTOP`, `DS_CONTROL`,
  `DS_3DLOOK` and `WS_EX_CONTROLPARENT` put on; their `WM_INITDIALOG` names
  no focus.
  The sheet grows by what the tab control needs to hold the largest page and
  moves the buttons down; they are right-aligned, Help, Apply, Cancel, OK, 6
  pixels from the edge, and hidden ones sit at the client's width. Help
  stays hidden and enabled without `PSH_HASHELP`.
- **Order of notifications.** Changing pages sends `PSN_KILLACTIVE` (which
  may refuse), `PSN_SETACTIVE`, then `PSN_QUERYINITIALFOCUS` when the page
  has a tab stop and the tab control lacks the focus. Apply sends
  `PSN_KILLACTIVE`, `PSN_APPLY` to every made page in order,
  `PSN_SETACTIVE` again and `PSN_LASTCHANCEAPPLY` in reverse; OK the same
  with `lParam` 1, then ends the sheet; Cancel sends `PSN_QUERYCANCEL` and
  `PSN_RESET`. Destroying the sheet sends `PSPCB_RELEASE` to every page in
  reverse, made or not. The page shown goes on top; the one hidden goes to
  the bottom only when the tabs changed it.
- **Keys.** `PSM_ISDIALOGMESSAGE` sends `PSN_TRANSLATEACCELERATOR` to the
  current page for a key inside it, then lets the sheet's dialog handle it:
  Tab goes through the page's controls in place of the page (any child with
  `WS_EX_CONTROLPARENT`, in `user32` too), then the buttons and the tabs.

In a dialog with `DS_3DLOOK`, an edit control's `WS_BORDER` becomes
`WS_EX_CLIENTEDGE`, as XP draws a page's.

Not written: wizards (`PSH_WIZARD` answers -1), Ctrl+Tab and Ctrl+PgUp/PgDn
between pages (not measured), vertical and button tabs, tab images, and
help. Windows XP sends `PSN_KILLACTIVE` to the owner when a page before the
current one is removed; the fixture avoids that and SSW does not copy it.

### List view

`listview.c` (WP8e), the `SysListView32` the Open and Save As dialogs show
their folder in, as `filedlg.exe` read it back on Windows XP RTM. Only the
list view (`LV_VIEW_LIST`) is written: items with text, an image, a state
and a param, laid out in columns top to bottom with a horizontal scroll
bar; an item is the larger of the font and the small icon plus 1 tall, a
column the widest label plus the icon and 14. One item is selected at a
time. Clicks, the arrows, Home, End, PgUp, PgDn, Space, Enter and typing
the start of a name move the selection, with `LVN_ITEMCHANGING`,
`LVN_ITEMCHANGED`, `LVN_KEYDOWN` and the `NM_` codes. Not written: the
icon, small icon, report and tile views, headers, multiple selection,
label editing, sorting callbacks and drag and drop.

### Up-down control

`updown.c` (WP8e), `msctls_updown32`, as `printdlg.exe` drove it on Windows
XP RTM. It starts with the range 100 down to 0 at 0. `UDS_AUTOBUDDY` takes
the window before it as its buddy; `UDS_ALIGNRIGHT` and `UDS_ALIGNLEFT`
place it against the buddy's edge, as tall as the buddy and 17 pixels wide
whatever width it was made with, overlapping a buddy with an edge by 2.
`UDS_SETBUDDYINT` writes the position into the buddy as soon as it is
joined (with thousands separators unless `UDS_NOTHOUSANDS`, "0x" and four
hex digits in base 16) and reads it back for `UDM_GETPOS`, whose high word
is 1 when the text is no number. A step sends `UDN_DELTAPOS` (which may
refuse it), then `WM_VSCROLL` (`WM_HSCROLL` with `UDS_HORZ`)
`SB_THUMBPOSITION` even when the position stays at the end of the range;
a reversed range turns the direction, `UDS_WRAP` goes round. The pointer's
steps repeat while held and end with `SB_ENDSCROLL`; the buddy's Up and
Down keys (`UDS_ARROWKEYS`) send none. Not written: acceleration over time
(`UDM_SETACCEL` keeps the table; only its first step is used), hot
tracking, and a list box buddy.

### MDI and frame bars (WF3)

WF3 adds Multiple Document Interface support (`subsystems/win32/dlls/user32/mdi.c`)
and the frame bars and helpers used by `Winfile.exe`, matched byte for byte
against Windows 10 22H2 via `fixtures/mdi/mdi.exe` (`expected/mdi.out`):

- **MDI (`user32`):** `MDICLIENT` window class, `DefFrameProcW`,
  `DefMDIChildProcW`, `TranslateMDISysAccel`, child caption drawing and
  hit-testing, Z-order `WM_MDINEXT` (moving the current child to
  `HWND_BOTTOM` on next) and `WM_MDIDESTROY` activation, Window menu child
  list with checkmarks, uniform floor-divided `WM_MDITILE` and
  `WM_MDICASCADE` (`cw - 3 * step`, `ch - 3 * step`), and maximized child
  title (`Frame - [Child]`) plus 4 `MF_BITMAP` items merged into the frame's
  menu bar (`mdi_menu_set_merged`).
- **Bars (`comctl32`):** `CreateToolbarEx` (sizing non-`CCS_NORESIZE` bars
  to the parent client width), `CreateStatusWindowW`, `MenuHelp` (ordinal
  `#2`, sending `SB_SETTEXTW` before `SB_SIMPLE(TRUE)`), and
  `GetEffectiveClientRect` (ordinal `#4`, checking the `WS_VISIBLE` style
  bit rather than `IsWindowVisible`).
- **Helpers and list boxes:** `gdi32!GetLayout` (LTR = 0);
  `user32!DrawFrameControl`, `CharLowerW`, `CharUpperBuffW`,
  `GetDoubleClickTime`, `InternalGetWindowText`, `DestroyIcon`, `SetCursor`,
  and `wvsprintfW`; and `LBS_MULTIPLESEL`/`LBS_EXTENDEDSEL`/`LBS_MULTICOLUMN`
  support in `listbox.c` (`LB_GETSEL`, `LB_SETSEL`, `LB_GETSELCOUNT`,
  `LB_GETSELITEMS`, `LB_SELITEMRANGE`, `LB_SELITEMRANGEEX`,
  `LB_SETANCHORINDEX`, `LB_GETANCHORINDEX`, `LB_SETCOLUMNWIDTH`).
- **`advapi32` declared return:** `RegEnumKeyExW` remains declared-only
  until WF4, returning `259` (`ERROR_NO_MORE_ITEMS`) instead of `120` so
  enumeration loops terminate (`RegOpenKeyW` and `RegEnumKeyW` moved into
  `advapi32.c` in WF4).

### Drives, files and WF4 helpers

WF4 bumps `SXW_ABI_VERSION` to `13u` with three host services:
`SXW_SVC_PATH_SET_WRITABLE` (`67`, toggling writable mode bits on files via
`chmod` or `sxn_set_file_mode`), `SXW_SVC_VOLUME_SPACE` (`68`, querying
available/total/free bytes via `statvfs` or `sxn_storage_snapshot`), and
`SXW_SVC_REG_ENUM_KEY` (`69`, enumerating unique immediate child subkeys of
`HKEY_CURRENT_USER` via `sxw_reg_enum_key` and returning `ERROR_NO_MORE_ITEMS`
for `HKCR`/`HKLM`). The fixture `fixtures/wf4/wf4.exe` matches Windows 10 22H2
byte for byte (`expected/wf4.out`), in `win32-harness-test`, and in
`win32-hello`:

- **`kernel32`:** `GetDriveTypeW` (`DRIVE_FIXED` for `C:`/`Z:`,
  `DRIVE_NO_ROOT_DIR` otherwise), `GetDiskFreeSpaceExW`, `FindFirstFileExW`
  (`FindExInfoStandard`/`FindExInfoBasic`; `FindExSearchLimitToDirectories`
  is advisory as on NTFS), `CompareFileTime`, `CopyFileExW` (64 KiB chunks,
  `CALLBACK_STREAM_SWITCH`, `CALLBACK_CHUNK_FINISHED`, `PROGRESS_CANCEL`/
  `STOP`/`QUIET`, `pbCancel`, `COPY_FILE_FAIL_IF_EXISTS`), `CopyFileW`,
  `SetFileAttributesW`, `GetNumberFormatW` (en-US defaults and custom
  `NUMBERFMTW` with half-up rounding, `Grouping`, `LeadingZero`, and
  `NegativeOrder` 0–4), and `WritePrivateProfileStringW` (ANSI/UTF-16LE).
- **`shell32`, `advapi32`, `shlwapi`:** `IsLFNDriveW` (ordinal `#42`,
  returning `TRUE` when `GetVolumeInformationW` fails as on Windows 10),
  `IsNetDrive` (ordinal `#66`, returning `0`), `RegOpenKeyW`, `RegEnumKeyW`,
  `StrCpyNW`, and `StrRChrW`.

### Background threads and change notifications (WF5)

WF5 bumps `SXW_ABI_VERSION` to `14u` with `SXW_OBJECT_CHANGE` (`7`) and four
host services: `SXW_SVC_CHANGE_OPEN` (`70`), `SXW_SVC_CHANGE_NEXT` (`71`,
re-arm or validate and close), `SXW_SVC_MSG_WAIT` (`72`, returning
`SXW_MSG_WAIT_TIMEOUT`/`_OBJECT`/`_EVENT`/`_WOKEN`), and
`SXW_SVC_SWITCH_THREAD` (`73`, yielding the turn when another guest thread
is queued):

- **Change notifications:** `FindFirstChangeNotificationW`,
  `FindNextChangeNotification` and `FindCloseChangeNotification` expose
  manual-reset waitable handles over SUN's `sxn_dir_watch_open`/
  `sxn_dir_watch_reset` in `winhost` and Linux `inotify` (with recursive
  subdirectory watches for `bWatchSubtree`) in `win32-harness`. Successful
  in-process file mutations call `sxw_wake_waiters()`, and both hosts use a
  race-free per-thread wake event/`eventfd` before parking on watches.
- **`MsgWaitForMultipleObjects` and `SwitchToThread`:** `user32` supports
  `nCount` in `0..63`, `fWaitAll`, `dwWakeMask` filtering, `receive_sent()`
  dispatch, timers, and `present_all()`. When a thread owns a host window,
  `SXW_SVC_MSG_WAIT` polls `wait_event` a `SLICE_MS` (20 ms) slice at a time
  so background threads and input scripts stay responsive while `try_wait`
  still prioritizes ready handles. `wf5.exe` covers the full WF5 surface in
  `win32-harness-test` and `win32-hello`; `x86/Winfile.exe` exits with status
  `0x00000000` and zero declared calls on both preferred base and
  `--relocate`.

## Common dialogs

`dlls/comdlg32/` is SSW's `comdlg32.dll` (WP8d, WP8e). Its templates are Windows
XP's (`comdlg32.rc`, read back by the fixtures), and each rule below is what
Windows XP RTM's `comdlg32.dll` answered for them, byte for byte.

### Find and Replace

`finddlg.c`, as `finddlg.exe` measured it (`expected/finddlg.out`).

- **Checks.** In order: `lStructSize` (`CDERR_STRUCTSIZE`), the owner
  (`CDERR_DIALOGFAILURE`), the find buffer (`FRERR_BUFFERLENGTHZERO`), the
  hook (`CDERR_NOHOOK`). A replace buffer of length 0 is not refused.
- **The dialog.** Modeless, from template 1540 or 1541 (or the program's,
  `FR_ENABLETEMPLATE` or `FR_ENABLETEMPLATEHANDLE`), owned by `hwndOwner`,
  shown and active, with `WS_EX_CONTROLPARENT`. The hook gets
  `WM_INITDIALOG` with the program's own `FINDREPLACEW` while the dialog is
  still hidden, then every message before the dialog, but nothing after
  Cancel. `FR_HIDE*` hides and disables a control (the Direction group
  only hides), `FR_NO*` disables it; Help is hidden and disabled without
  `FR_SHOWHELP`. Find Next, Replace and Replace All are disabled while the
  find box is empty. The edit boxes keep the default limit, 30000.
- **The owner.** Find Next, Replace and Replace All update the program's
  struct (`FR_FINDNEXT`, `FR_REPLACE` or `FR_REPLACEALL`, the check boxes,
  and Up or Down in Find only; the texts cut to the buffers' lengths) and
  send `FINDMSGSTRING` with `wParam` 0 and the struct; a click reaches it
  even on a disabled button. Cancel, Escape and the close box send it with
  `FR_DIALOGTERM` while the dialog still exists, then destroy it. Help sends
  `HELPMSGSTRING` with the dialog in `wParam`.

`user32` gained what the dialogs showed: the dialog manager selects an edit
control's whole text when it gives it the focus (first focus, Tab,
mnemonics), a clicked automatic radio button unchecks the rest of its
group, and Up and Down move like Left and Right in an edit control.

### Font

`fontdlg.c`, as `fontdlg.exe` measured it (`expected/fontdlg.out`), in the
Liberation faces it gives Windows XP with `AddFontResourceW`.

- **Checks.** In order: `lStructSize` (`CDERR_STRUCTSIZE`), the hook
  (`CDERR_NOHOOK`), the template (`CDERR_FINDRESFAILURE`).
- **The dialog.** Modal, from template 1543 (or the program's), owned by
  `hwndOwner`, with `WS_EX_CONTROLPARENT`. The hook gets `WM_INITDIALOG`
  with the program's own `CHOOSEFONTW`, then every message before the
  dialog, `WM_DESTROY` included; a message it posts itself arrives before
  the dialog is first shown. Apply without `CF_APPLY`, Help without
  `CF_SHOWHELP` and the Effects group without `CF_EFFECTS` are hidden and
  disabled. The first focus is the face box's edit.
- **The lists.** Faces once each, from `EnumFontFamiliesExW`, sorted, and
  filtered by `CF_TTONLY`, `CF_FIXEDPITCHONLY`, `CF_SCALABLEONLY` and
  `CF_NOVERTFONTS`; always the four styles Regular, Italic, Bold and Bold
  Italic; the sizes 8 to 72 in order, cut by `CF_LIMITSIZE`; with
  `CF_EFFECTS`, the sixteen colours with their `COLORREF` as data; the
  chosen face's scripts, first selected, none without a face. A face picked
  keeps the style and the size typed or chosen.
- **The start.** `CF_INITTOLOGFONTSTRUCT` chooses the program's face, style
  (Bold from weight 700), size, effects and script; `CF_USESTYLE` chooses
  the style `lpszStyle` names instead. Without it the dialog starts with no
  face, Regular and 10 points, and writes that into the program's
  `LOGFONTW` at once. `CF_NOFACESEL`, `CF_NOSTYLESEL` and `CF_NOSIZESEL`
  leave their box empty.
- **What it hands back.** `WM_CHOOSEFONT_GETLOGFONT` and OK fill a
  `LOGFONTW`: the size's height at the screen's DPI (10 points when the box
  holds no number), weight 400 or 700, `lfItalic` 255 for an italic style,
  the effects, and with a face its script, `OUT_STROKE_PRECIS`,
  `CLIP_STROKE_PRECIS`, `DRAFT_QUALITY` and the enumeration's pitch and
  family. Each sets or clears `CF_NOFACESEL`, `CF_NOSTYLESEL` and
  `CF_NOSIZESEL` in the program's flags. OK also writes `iPointSize`, the
  colour, `nFontType` (`SCREEN_FONTTYPE` and the face's type with a face,
  then `BOLD_FONTTYPE`, `ITALIC_FONTTYPE` or `REGULAR_FONTTYPE`) and, with
  `CF_USESTYLE`, the style's name. With `CF_LIMITSIZE` a size out of range,
  or not a number, keeps the dialog open behind an information box, "Size
  must be between 10 and 14 points." Cancel answers 0 with no error and
  writes nothing more.
- **Owner drawing.** The face, size, colour and script lists are
  owner-drawn: Windows XP measures their items at the dialog font's height
  and their selection fields a pixel more, then gives the face and size
  boxes a plain combo box's edit and shortens them to their lists' bottom.
  SSW draws the items' text and the colours' swatches, and the sample in
  the font chosen; Windows XP's TrueType mark in the face list is not drawn.

Not measured: `WM_CHOOSEFONT_SETLOGFONT` (Windows XP's answer changed only
the style, and neither MFC nor WordPad sends it) and
`WM_CHOOSEFONT_SETFLAGS`, which SSW leaves unanswered; the size box's
message without `CF_LIMITSIZE`; printer fonts, which SSW has none of.

### Open and Save As

`filedlg.c` (WP8e), as `filedlg.exe` measured it (`expected/filedlg.out`).
SSW draws them itself (D2): there is no shell namespace behind them, only
the drives and folders `kernel32` lists. The toolbar's and the list's
pictures are SSW's own, drawn by `images.py` at build time.

- **Checks.** `lStructSize` must be 76 or 88 (`CDERR_STRUCTSIZE`).
  `OFN_FILEMUSTEXIST` adds `OFN_PATHMUSTEXIST` at once. `OFN_ENABLEHOOK`
  with no hook still opens the dialog.
- **The dialog.** Template 1547, Explorer style, for both sizes of the
  struct: no places bar and no `ComboBoxEx32` (Windows XP drops `cmb13`
  for the 76-byte struct, the one MFC 4.2 passes), so the name goes in
  `edt1`. The dialog gets `WS_EX_CONTROLPARENT`, hides Open as read-only
  with `OFN_HIDEREADONLY` and Help without `OFN_SHOWHELP`, and ends 8
  pixels below its lowest visible control. A toolbar (id 0x440: Back, Up
  One Level, Create New Folder, the view menu) sits after `stc1`; the
  folder is a `SysListView32` (id 1, "FolderView") inside a
  `SHELLDLL_DefView` (id 0x461) over the hidden `lst1`, folders first, then
  names without case. Look in is owner-drawn: Desktop, My Computer, the
  drive ("Local Disk (C:)" or its label), then the folders down to the one
  shown. The hook's child dialog is id 0, behind the controls, the
  client's full height; with a template (`DEFAULTFORMATDIALOG` in WordPad)
  its controls move below the dialog's and the dialog grows to hold them.
- **Notifications.** The hook gets `WM_INITDIALOG` while the dialog is
  hidden, then `CDN_INITDONE` and `CDN_FOLDERCHANGE`, after which the
  starting name is put in the name box (an existing file without its
  extension; `CDM_GETSPEC` and OK still take it whole, whatever type is
  picked later, and the program's `lpstrFile` loses the extension too). OK
  on an empty name, a folder or a wildcard sends `CDN_FOLDERCHANGE` and
  `CDN_SELCHANGE`. A type
  picked from the dropped list sends `CDN_TYPECHANGE` twice and then,
  posted, `CDN_SELCHANGE`, which a Save sent first stands for. A type with
  one extension (`*.txt`) becomes the extension appended, until
  `CDM_SETDEFEXT`. The starting name is selected, so typing replaces it;
  both lists have the extended UI, so Down drops them and F4 does nothing. `CDN_FILEOK` comes with the struct filled; a
  nonzero answer keeps the dialog open.
- **Boxes.** A missing file with `OFN_FILEMUSTEXIST`: "*name*\nFile not
  found.\nPlease verify the correct file name was given.", OK with a
  warning sign. Save over a file with `OFN_OVERWRITEPROMPT`: "*path*
  already exists.\nDo you want to replace it?", Yes and No, No the
  default. Both come after `CDN_SELCHANGE` and take the dialog's title.
- **`CDM_*`.** `CDM_GETSPEC` answers its length plus 1 and cuts the text to
  a short buffer; `CDM_GETFILEPATH` and `CDM_GETFOLDERPATH` answer the same
  and write nothing to a short one; `CDM_GETFILEPATH` with no name answers
  the folder. `CDM_SETCONTROLTEXT` leaves OK's text alone. `CDM_SETDEFEXT`
  changes the extension appended, but `OFN_EXTENSIONDIFFERENT` is still
  measured against the program's `lpstrDefExt`. `CDM_HIDECONTROL` hides
  and disables.
- **What it hands back.** The path, `nFileOffset`, `nFileExtension`, the
  title, `nFilterIndex`, `OFN_EXTENSIONDIFFERENT` and `OFN_READONLY`. A
  `lpstrFile` too short gets the room it needs in its first `WCHAR` and
  `FNERR_BUFFERTOOSMALL`, with no `CDN_FILEOK`; the title and the offsets
  are still written. The current directory moves to the file's folder
  without `OFN_NOCHANGEDIR`, even when the buffer was short; Cancel leaves
  it.
- **`GetFileTitleW`.** Only '\\' and ':' end a folder ('/' belongs to the
  name); a trailing '\\' or "\\." is dropped; "C:\\" answers -1 and ""
  -10; a NULL or short buffer answers the length plus 1, else 0.

Windows XP hides the extension of a registered type (".txt") in the list,
the name box and `GetFileTitleW`; SSW's registry has no types, so it never
does, and the fixture names its files with types nobody registers.

WordPad's hook, told the type changed, renames the file after it
(`CDM_SETCONTROLTEXT` with `Sesion.txt`), so picking Documento de texto
saves a text file on SSW. On Windows XP the same keys leave the name box at
`Sesion`, and Save asks to replace `Sesion.rtf`: why its hook does not rename
was not found, and is not copied. The WP10 session types the name with its
extension, which both save alike.

Not written: multiple selection, the old non-Explorer dialogs, `stc32` in a
hook template, the views other than List, the places bar and the 88-byte
struct's own fields, and the shell's namespace (network places, special
folders). Not measured: what the 88-byte struct changes on Windows XP.

### Print and Page Setup

`printdlg.c` (WP8e), as `printdlg.exe` measured it on a Windows XP RTM with
no printer installed (`expected/printdlg.out`): SavanXP has none (D3).

- **The question.** "Before you can perform printer-related tasks such as
  page setup or printing a document, you need to install a printer. Do you
  want to install a printer now?", Yes and No with a question sign, Yes
  the default. A yes installs nothing; Windows XP would start its wizard.
- **`PrintDlgW`.** In order: `lStructSize` (`CDERR_STRUCTSIZE`), a hook
  asked and not given (`CDERR_NOHOOK`), `PD_RETURNDEFAULT`
  (`PDERR_RETDEFFAILURE` with a `hDevMode` or `hDevNames`, else
  `PDERR_NODEFAULTPRN`, never a question). With an owner and no hook,
  template or `PD_PRINTSETUP` it shows the Print sheet below and answers
  FALSE with no error. Otherwise it asks twice (once for `PD_PRINTSETUP`;
  never with `PD_NOWARNING`), titled as the owner or "Printing Error"
  without one, and fails with `PDERR_NODEFAULTPRN`.
- **`PageSetupDlgW`.** `CDERR_STRUCTSIZE`, then `CDERR_NOHOOK`, then one
  question without `PSD_NOWARNING`, even for `PSD_RETURNDEFAULT`, and
  `PDERR_NODEFAULTPRN`. The struct is left as it was.
- **`PrintDlgExW`.** It answers in its `HRESULT` and leaves
  `CommDlgExtendedError` alone: `E_INVALIDARG` for a bad size, a
  `dwResultAction` that is not 0, a page range outside `nMinPage` to
  `nMaxPage` (0-0 included) or a start page with no pages to start on;
  `E_HANDLE` without an owner; `E_FAIL` for `PD_RETURNDEFAULT`. Otherwise
  it shows the Print sheet and answers `S_OK` with `PD_RESULT_CANCEL`.
- **The Print sheet.** A property sheet titled "Print" that clips its
  children, its OK button renamed "&Print" and disabled, Apply hidden for
  `PrintDlgW` and disabled for `PrintDlgExW`, the program's pages after
  General. The General page is template 100 (101 with
  `PD_USELARGETEMPLATE`): the printer list is a `SHELLDLL_DefView` (1001)
  over the hidden list box, first in the page's order, holding a list view
  "FolderView" with Add Printer alone and the hidden "Select Printer" label
  1011; Print to file and Preferences disabled, Print to file hidden with
  `PD_HIDEPRINTTOFILE`. Its lower part, template 1549 or the program's, is a
  child dialog over group 1073: the range buttons, the ranges box
  ("2-3", from `nFromPage` and `nToPage` or the `PRINTPAGERANGE`s), the
  copies box and its up-down (9999) and Collate, all disabled, the tab stop
  on the chosen range button, and the help line for one range or for
  several (`nMaxPageRanges` above 1), none with `PD_NOPAGENUMS`. Without
  `PD_NOWARNING` the question comes over the sheet once it is shown,
  titled "Print", and Print stops being the default button. The focus ends
  in the list.

Not written: the old Print and Print Setup dialogs (1538, 1539) and Page
Setup's (1546), which Windows XP never shows without a printer; the
list view's icon view, so Add Printer is laid out as a list; the collate
picture; Find Printer, which does nothing; `IPrintDialogCallback`, which is
never called; hooks and templates of the old dialogs beyond refusing a
missing hook.

## OLE and the shell

WP9: what WordPad and MFC ask of `ole32`, `oledlg` and `shell32` besides
start-up, each as Windows XP RTM answered `ole.exe` where the fixture covers
it. SavanXP has no OLE servers and no structured storage, so what would
need one fails with an error `HRESULT`, which MFC tolerates everywhere but
in the two places below.

- **Initialization.** `CoInitialize` and `OleInitialize` count their calls
  and answer `S_FALSE` after the first; `OleInitialize` initializes COM too.
- **Class identifiers.** `StringFromGUID2` wants 39 characters and answers
  0 with fewer; `StringFromCLSID` answers task memory. `CLSIDFromString`
  reads only the braced form, field by field as XP does, so a text that
  goes wrong part of the way leaves the fields before it written; a text
  without a brace would be a ProgID, none is registered, and the class
  comes back null with `CO_E_CLASSSTRING`. `OleRegGetUserType` reads
  `HKCR\CLSID\{...}` (`AuxUserType\N` for the other forms), which is empty
  ([The registry](#the-registry)).
- **Monikers and the running object table.** MFC registers every document
  it opens or saves in the table under a file moniker, and says
  "Imposible registrar el documento" when either fails, so both work: a
  file moniker keeps its path, compares without case, reduces to itself and
  gives its display name, both only through a bind context
  (`CreateBindCtx`), and binds to nothing. The table is one per process,
  of 64 registrations: a second registration of a name answers
  `MK_S_MONIKERALREADYREGISTERED` with a cookie of its own, and the object
  is held only with `ROTFLAGS_REGISTRATIONKEEPSALIVE`. Nothing is shared
  with other processes.
- **Drop targets.** `RegisterDragDrop` keeps a reference to the target
  until `RevokeDragDrop`; before `OleInitialize` it answers
  `CO_E_NOTINITIALIZED`. Nothing calls the targets yet: dragging between
  programs is the desktop's drag and drop, and `DoDragDrop` becomes a
  bridge onto it when that exists.
- **Clipboard and mediums.** Nothing is put on OLE's clipboard, so
  `OleIsCurrentClipboard` answers `S_FALSE` and `OleFlushClipboard`
  `E_FAIL`; `OleGetClipboard` fails. `ReleaseStgMedium` frees what holds
  the data, or releases its owner instead, and marks the medium empty with
  its handle left as it was.
- **`oledlg`.** Insertar objeto, Pegado especial and the other six
  `OleUI*W` dialogs answer `OLEUI_CANCEL`, or `OLEUI_ERR_STRUCTURENULL`
  for no structure. `OleUIAddVerbMenuW` puts back a grayed "&Object" item
  in place of the one at its position and answers FALSE with no submenu,
  as XP's does when there is no object.
- **`shell32`.** `SHGetSpecialFolderPathW` knows `CSIDL_PERSONAL`, the
  profile: the folder that holds the registry file's folder
  (`/users/user` under `winhost`), from the host (`SXW_SVC_PROFILE`).
  `SHGetSettings` gives the classic shell's defaults, with extensions
  shown. `SHGetFileInfoW` gives a file's display name and its type name
  ("RTF File", "File Folder"), from the file or, with
  `SHGFI_USEFILEATTRIBUTES`, from its name alone, and no icons.
  `ShellExecuteExW` finds no association (`SE_ERR_NOASSOC`): nothing is
  started from a Windows program yet. Windows XP offers its "Open With"
  dialog instead for a type no program registers, even with
  `SEE_MASK_FLAG_NO_UI`, and answers that it succeeded. `ExtractIconW` answers no icon.
- **Help.** WordPad loads `hhctrl.ocx` itself with `LoadLibraryA`; when that
  fails it marks Help unavailable and answers 0, showing nothing. That is
  what Ayuda > Temas de ayuda and F1 do here, and what WordPad does on a
  Windows without HTML Help.

## The registry

`HKEY_CURRENT_USER` is one text file per user, kept by the host
(`loader/registry.c`): changes stay dirty in memory and are written whole once
after 2 s of idle in `winhost` and on process exit (avoiding per-key
synchronous flushes when a program saves many values on shutdown). It lives at
`/users/user/Settings/win32.reg` under `winhost`, or the file `--registry`
names under either host. `HKEY_CLASSES_ROOT` and `HKEY_LOCAL_MACHINE` exist and are
empty: opening a subkey of either finds nothing, creating one is refused with
`ERROR_ACCESS_DENIED`. That is what Solitaire's Help path meets: the HTML Help
control is not registered, so it shows its own error; and what
`OleRegGetUserType` meets for every class (`REGDB_E_CLASSNOTREG`).
`HKCU\Software` always exists on Windows, and MFC opens it without creating
it before it writes a program's settings: opening it creates it when the
file does not have it yet.

```text
SavanXP registry 1
[Software\Microsoft\Solitaire]
"Opciones"=dword:00000035
"Atrás"=dword:00000001
"Name"=hex(1):41,00,00,00
@=hex(3):
```

Names are UTF-8 in the file and compare without case for ASCII letters. A
`REG_DWORD` of four bytes is written as `dword:`, anything else as
`hex(type):` bytes. The store holds 64 keys, 256 values and 16 KiB of data; a
value that does not fit is refused with `ERROR_NOT_ENOUGH_MEMORY` and changes
nothing. A file that does not parse is reported and replaced by the next
change.

## Build

`Win32.cmake` compiles each source with the project's Clang for
`i686-pc-windows-msvc` (`-ffreestanding -fno-builtin -fno-stack-protector`)
and links with `lld-link /nodefaultlib /Brepro`. Every image declares
subsystem version 5.01, below which Windows XP refuses to load it, and
`/Brepro` makes the build reproducible, so a fixture has the same hash on
every machine. The outputs, under the build directory:

- `win32/system32/`: the subsystem's DLLs;
- `win32/fixtures/`: the fixtures and the DLLs only a fixture uses;
- `win32/stubs/`: DLLs built only for their import libraries, never
  installed (`nosuch.dll`, and a `kernel32.dll` that exports a function the
  real one does not).

A fixture with resources has a script compiled by `llvm-rc` (`/C 65001`: the
scripts are UTF-8) and linked with its objects. `resource.exe`'s images are
written into the build directory by `fixtures/resource/images.py`, so no
binary image is kept in the tree.

The target is `savanxp_win32`; `./build.sh test` builds it.

## Fixtures

Each fixture is built here and runs unchanged on Windows XP.

| Fixture | What it checks | Output and status on Windows XP |
| --- | --- | --- |
| `hello.exe` | An imported `GetStdHandle` and `WriteFile`; `ExitProcess` | `Hello from a PE32 executable.\r\n`, status 42 |
| `exception.exe` | `RaiseException` visits two SafeSEH-listed registrations from inner to outer, passes the exception arguments and x86 context, and resumes when the outer handler asks to continue | `expected/exception.out`, status 0 |
| `sehfail.exe` | An uncaught noncontinuable software exception | No output, status `0xE0421003` |
| `sehscope.exe` | x86 `__except` filters that search, continue a nested exception, or select a handler, `__finally` in two frames, and explicit `RtlUnwind` to a target registration | `expected/sehscope.out`, status 0 |
| `cxxthrow.exe` | A throw across three frames with destructors, catch by reference and by value, a rethrow, `catch (...)` inside another catch, and destruction of the caught copy and original exception object | `expected/cxxthrow.out`, status 0 |
| `cxxfail.exe` | An uncaught C++ exception | No output, CRT termination status 3 |
| `ucrt.exe` | WF1: a program built as Visual Studio 2015 and later build them, its start-up written out over the Universal CRT through the `api-ms-win-crt-*` names, `vcruntime140.dll` and `msvcp140.dll`. `_set_fmode`, `_commode`, `_configthreadlocale`, `_controlfp_s`, `_initterm` and `_initterm_e` stopping at a failure; argv narrow and wide and both WinMain command lines; the heap and the new mode; the secure wide strings, truncation included; `__stdio_common_vswprintf` under each option (strings legacy and ISO, integers, every length, floats and their exponents, infinity, both roundings, exact digits, every truncation rule) and its `_s` form; an SEH4 scope written out as Visual C++ compiles one, a `__finally` inside an `__except`, raised to the handler and continued; a C++ `int` caught by type with `__current_exception`; `std::_Xlength_error` and `_Xout_of_range` caught by reference, by value and as `std::exception`; `__std_exception_copy`; then the onexit tables, `_crt_atexit` and the `thread_local` callback in the order `exit` runs them | Windows 10's, not XP's: XP cannot run it. Run as `ucrt.exe alpha "two words" 3`: `expected/ucrt.out`, status 9 |
| `missingapiset.exe` | An import from an API set the loader's table does not hold | No output, status `0xC0000135` |
| `initorder.exe` | Imports from `alpha.dll` and `beta.dll`, which share a preferred base so one is relocated; `alpha.dll` imports from `beta.dll`; static TLS with two callbacks and no C runtime | The attach and detach order below, status 7 |
| `missingdll.exe` | An import from a DLL that is not installed | No output, status `0xC0000135` |
| `missingsym.exe` | An import `kernel32.dll` does not export | No output, status `0xC0000139` |
| `startup.exe` | It starts the way `sol.exe` does: the same runtime imports, an SEH frame at `fs:[0]` with `_except_handler3`, C and C++ initializers through `_initterm`, `__getmainargs`, the tail of `_acmdln`, a `WinMain`. Then every non-GUI function of the matrix, failure paths included: `rand` after two seeds, `MulDiv`'s rounding and overflow, a missing module and procedure, `beta.dll` loaded at run time and found by name and ordinal, 115 `LPTR` blocks, and the registry (a counter, `ERROR_MORE_DATA`, a size query, an ANSI read, the value name `Atrás`, a missing value and key) | Run twice as `startup.exe alpha "two words" 3`: `expected/startup-1.out` then `startup-2.out`, where the counter reads back the first run's 1 as 2; status 5 |
| `window.exe` | A top-level window with a child, painted with the matrix's drawing calls (`PatBlt` with `PATCOPY`, `BLACKNESS` and `DSTINVERT`, `FrameRect`, `InvertRect`, lines in every octant under `R2_COPYPEN` and `R2_NOT`, `SetPixel`, `TextOutW`, a bold `CreateFontW`, `DrawTextW`), two chained timers (one with a timer procedure), and its input script: clicks, a double click, a right click, a click on the child, a captured drag, keys with Shift, an invalidated rectangle, and the frame's close. It writes the messages it gets (the list it keeps is in `logged()`) and, on the key P, its client area outside the text box as runs of colour read back with `GetPixel` | `expected/window.out`, status 3 |
| `cards.exe` | Loads the user's own `cards.dll` from its folder with `LoadLibraryA` and draws, with `cdtInit`, `cdtDrawExt` and `cdtTerm`, the 52 faces and 12 backs at 71x96 on Solitaire's green, the other modes (inverted, the empty pile's marks, X, O) on a few cards, and the 12 backs at 33x62 as the Deck dialog does. It writes a CRC-32 of each drawing's pixels read back with `GetPixel`, or, with the argument `pixels`, the pixels themselves | `expected/cards.out`, status 0. The pixel listing describes Microsoft's art and is kept with the user's files, never here |
| `wstartup.exe` | It starts as `wordpad.exe` does, a Unicode program over `msvcrt.dll` (`__wgetmainargs`, `_wcmdln`, `_onexit`), then checks what WordPad's and MFC's start-up need, failure paths included: moveable and fixed global memory, local memory, the C heap, TLS, critical sections, the interlocked functions, the version, `lstr` functions, code pages (1252 and UTF-8, a default character), the wide C strings, number conversions both ways, `floor`, `ceil` and `modf`, the wide printf family (integers, strings, floating point with its edges, lengths, truncation), module paths cut short, resources by id, `"#100"` and name, rectangles, registered clipboard formats, a font's `LOGFONTW`, the registry, `OleInitialize` twice, `wsprintfW` and its limit, `PrintDlgW` with no printer and `__dllonexit`. It prints no path, handle, TLS index, locale or screen size | Run as `wstartup.exe alpha "two words" 3`: `expected/wstartup.out`, status 5 |
| `files.exe` | WP4: in its own folder, `CreateFileW` with every disposition, reads, writes, `SetFilePointer` past the end and before the start, `SetEndOfFile`, `GetFileTime` against the clock, share modes, another spelling of a name, folders, `FindFirstFileW` with masks, deletes and moves, full paths, the current directory, the volume, and the file-time conversions at their limits. It prints no handle, time, drive letter or serial | Run from a folder on C:: `expected/files.out`, status 0 |
| `memory.exe` | WP4: the process heap, private heaps (growing, zeroing, in place, a fixed maximum), moveable memory shared for DDE, and local and global atoms (integer atoms, case, references, the name length limits) | `expected/memory.out`, status 0 |
| `locale.exe` | WP4: every value `GetLocaleInfoW` has for English (United States), dates and times from the locale's pictures and others with every flag, their enumerations, `CompareStringW` on pairs with each flag, and win.ini's defaults | `expected/locale.out`, status 0 |
| `threads.exe` | WP3, with `tlog.dll` and `tquiet.dll`: a thread started suspended, suspend counts, TLS slots and static TLS with its callbacks, thread notifications in order and `DisableThreadLibraryCalls`, events, mutexes, semaphores and waits, a contended critical section, `_beginthreadex` with a priority, a message-only window on the second thread taking sent, posted and thread messages, and a thread left waiting as the process ends | `expected/threads.out`, status 5 |
| `resource.exe` | Its own resources (`resource.rc`): strings, bitmaps in both header formats at 1, 4 and 24 bits, an icon, a cursor and an accelerator table. It loads them as `sol.exe` does, and bitmaps with `LoadBitmapW` too, then copies, converts and stretches the bitmaps (grown by 2, grown to odd sizes, shrunk), and drives the accelerators with posted keys | `expected/resource.out`, status 0 |
| `dialog.exe` | A menu of two popups with separators and an accelerator shown after a tab, an accelerator table, and two dialogs built from the same resource types and styles as `sol.exe`'s (`dialog.rc`): one of owner-drawn buttons with a default and a cancel button, like Deck, and one of group boxes, radio buttons the program checks itself, automatic check boxes and static text left and right, like Options; then `MessageBoxW`, `ShellAboutW` and `InitCommonControlsEx`. Its input script uses the menus by pointer and by keyboard alone, a grayed item, both dialogs by pointer and by keyboard (Tab, arrows, Space, mnemonics, Enter, Escape), an accelerator for a menu command and one for a command no menu has. It writes the messages its procedures get (the list is in `logged()`), where each control is, the buttons' states, and pixels of the controls outside their text | `expected/dialog.out`, status 5 |
| `hooks.exe` | WP5, what MFC does to every window: the CBT, window procedure, message and filter hooks with their codes and order, `CallNextHookEx` and unhooking; subclassing with `SetWindowLongW` and `CallWindowProcW`, window longs, the system classes and properties; the window tree; positions, deferred positions, `SetParent`, non-client edges and scroll bars, show and focus; carets; `ScrollWindowEx`; menus built and changed at run time; a modeless and a modal dialog built in memory, driven through `IsDialogMessageW`. It needs no input, writes the messages its procedures and hooks get (the list is in `logged()`) and prints no handle or screen position | `expected/hooks.out`, status 0 |
| `controls.exe` | WP5: Edit, ListBox, ComboBox (simple, drop-down, drop-down list, owner-drawn) and ScrollBar controls asked every message the profile uses, then driven by its input script (typing, selections, clicks, double clicks, keys, the lists dropped and chosen from, the scroll bars' arrows, track and thumb, a context menu); it writes their notifications, owner-drawn measures and drawings, styles, sizes and final state, and on F2 the controls' pixels outside their text. It dumps the window with a drop-down list open and with the context menu open | `expected/controls.out`, status 0 |
| `clip.exe` | WP5: the clipboard calls refused while it is closed; text, Rich Text Format and a format of its own set and read back; the formats Windows makes and their order, the owner, the sequence, a format rendered when asked for, `WM_DESTROYCLIPBOARD`; a file list read with `DragQueryFileW` and `DragQueryPoint`, wide and ANSI, and `DragAcceptFiles`. With `put` it leaves text, RTF and its own format; with `get` it writes what another program left. With `drop` it shows a window that takes files, with a child that does not, and writes the first `WM_DROPFILES` it gets: the names with `DragQueryFileW` and the point with `DragQueryPoint` | `expected/clip.out`; run as `clip.exe put` then `clip.exe get`: `clip-put.out` and `clip-get.out`; status 0. `clip-drop.out` is the harness's: an input script cannot drag from another program on Windows XP |
| `text.exe` | WP6: with `liberation`, the three Liberation families added with `AddFontResourceW`; without it, Arial, Times New Roman and Courier New. Per face, style and size (-8 to -72, 0, 12, 20): `GetTextMetricsW`, `GetCharWidthW` over ASCII, an extent, `GetOutlineTextMetricsW`, `GetTextCharsetInfo`; the faces substituted for missing families, weights, ANSI and wide widths, three enumerations; then pictures read back with `GetPixel`: the ink's box and count for opaque, clipped, aligned, positioned, underlined and transparent text, the grey levels of a smoothed line, and CRCs of `StretchDIBits` (4, 8 and 24 bits), `R2_XORPEN` lines, `Rectangle`, `CreateBitmap` blits and `PATCOPY`. It prints the screen's depth and `SPI_GETFONTSMOOTHING` first | `expected/text-liberation.out`, Windows XP RTM's, compared through `tests/host/win32_text_compare.py` (ink counts within 3%, grey levels within one, family lines in any order, the faces substituted for missing families skipped: XP has Arial there); `text-savanxp.out`, the harness's own, byte for byte, which `win32test` holds `winhost` to outside the substituted faces. Plain `text.exe` against XP's output is `win32-text-xp-test`, with the user's own XP fonts (`SAVANXP_WIN32_TEXT`), a pixel per glyph of slack |

| `richedit.exe` | WP7a: `RICHEDIT50W` from `msftedit.dll` next to it, at Liberation Sans -13 (given to Windows XP from the files beside it). Without arguments: the class, the control's defaults, then text set and read back with every length and text message, selections, replacements, undo and redo, `WM_CHAR`, the limit, lines and positions both ways, the formatting rectangle, wrapping, the options, scrolling, every `EM_FINDWORDBREAK` code at every position, the clipboard, read-only and a single-line control, with every `WM_COMMAND` and `WM_NOTIFY` its parent gets. With `input`, driven by its input script: typing, the caret and selections by keyboard, deleting, undo, the clipboard, clicks, a double click, drags that select and one that moves text, scrolling by typing and by page; F2 writes the state, and a dump holds the control with a selection, where no caret blinks; WP10: six controls with and without a client edge and the selection bar, `EM_SETRECT` and `EM_GETRECT` | Microsoft's own `msftedit.dll` on Windows XP RTM: `expected/richedit.out` and, run as `richedit.exe input`, `richedit-input.out`; status 0 |
| `richformat.exe` | WP7b: `RICHEDIT50W` as for `richedit.exe`, every structure it fills first filled with `0x5a`. The default formats before and after `WM_SETFONT`; sizes of `CHARFORMAT2W`, `CHARFORMATW` and `PARAFORMAT2` that are refused or taken; character formats set by range and read back character by character as runs, ranges that disagree, the format at each caret position, `SCF_DEFAULT`, `SCF_ALL` and `SCF_WORD`; undo and redo of format changes and of formatted text; the format typed, replaced and set at a collapsed selection; paragraph formats set and read per paragraph, split and joined; then where each line lands with sizes, alignment, indents, tab stops, a bullet, spacing and the three wrap modes, with every `WM_COMMAND` and `WM_NOTIFY` its parent gets | Microsoft's own `msftedit.dll` on Windows XP RTM: `expected/richformat.out`, status 0. The harness and `winhost` print `richformat-savanxp.out`, the same but for the bulleted lines (Symbol, see [RichEdit](#richedit)), which `win32_richformat_compare.py` holds to it |
| `richstream.exe` | WP7c: `RICHEDIT50W` as for `richformat.exe`, with `WM_SETFONT`'s Liberation Sans. Text, UTF-16 and RTF streamed out, whole, by selection and to a callback that fails; text streamed in whole over formatted text, in pieces that split a CR LF, as UTF-16 and Windows-1252, by selection and undone, from a callback that fails, empty; RTF out of formatted text (every effect at once, the line spacing rules, a bullet, hidden text, a soft line break), whole and by selection; RTF documents read and shown (text, runs, paragraphs, the RTF written back): fonts and colours, escapes, groups to skip, paragraphs, a picture, an object, text that is not RTF, a document cut short, `\deff`, nothing, in pieces, and by selection; copy and paste of RTF. Each callback call is written with its size. "`richstream.exe corpus` FILES" reads each file as RTF, shows it, writes it and reads and writes that again | Microsoft's own `msftedit.dll` on Windows XP RTM: `expected/richstream.out` and, with the corpus of `fixtures/richstream/corpus/` (documents Windows XP's control and WordPad wrote, and one by hand), `expected/richstream-corpus.out`, status 0 |
| `richfind.exe` | WP7d: `RICHEDIT50W` as for `richstream.exe`, without a font, the clipboard emptied first. Text found by `EM_FINDTEXT`, `EM_FINDTEXTW`, `EM_FINDTEXTEX` (with an ANSI and a wide string) and `EM_FINDTEXTEXW`, down and up, by case and whole word, in ranges of every shape, and every match in turn; Find Next, Replace and Replace All as MFC's `CRichEditView` does them, with `EM_EXGETSEL`, `EM_GETSELTEXT`, `EM_HIDESELECTION` and `EM_REPLACESEL`, and undo after; `EM_GETOLEINTERFACE`'s object, its references, interfaces and methods, kept past the window's end; a logging `IRichEditOleCallback` set, set again and set to NULL, through focus, copy, cut, paste, `EM_CANPASTE`, `EM_PASTESPECIAL`, pastes the callback refuses, the right button, `WM_CONTEXTMENU`, an `\object` read in and the window's end, the clipboard's `IDataObject` asked for its formats. The parent writes the notifications | Microsoft's own `msftedit.dll` on Windows XP RTM: `expected/richfind.out`, status 0 |
| `statusbar.exe` | WP8a: `SPI_GETNONCLIENTMETRICS`; `msctls_statusbar32` in a resizable window, aligned by the control, at the top, without the grip style, placed as MFC places it, and in a child window the program resizes. Parts set and read back (borders, rectangles, texts and their types, past the end, none, too many), texts of every kind (plain, `SBT_NOBORDERS`, `SBT_POPOUT`, tabs, `SBT_NOTABPARSING`, owner-drawn), `WM_SETTEXT`, the simple mode, `SB_SETMINHEIGHT`, a font, `WM_NCHITTEST` across the grip, both buttons clicked and double-clicked on each part (mouse messages posted to it), and the control's pixels row by row with its texts empty. With `ink`, Liberation Sans at -11 and -20 in it and the box of each text's ink, left, centred, right, in three places, without tabs and in the simple mode. The parent writes `WM_NOTIFYFORMAT`, `WM_NOTIFY` and `WM_DRAWITEM` | Windows XP RTM's own `comctl32.dll`: `expected/statusbar.out` and `expected/statusbar-ink.out`, status 0 |
| `commctrl.exe` | WP8b: Liberation Sans at -11 given to every toolbar and tooltip. Image lists: create, add a strip, draw normal and transparent, background, image info, icon size, duplicate, remove, and `ImageList_AddMasked` drawn both ways. `ToolbarWindow32`: bitmaps by resource and by handle (`TB_REPLACEBITMAP`), strings, buttons of every style, their rects, sizes and states, insert and delete, hide, `TB_CHANGEBITMAP`, `TB_MAPACCELERATORW`, clicks on a button and a drop-down (mouse messages posted to it), the whole bar's pixels with a plain, a checked, a disabled and a drop-down button, a bar drawn from an image list, and its tooltip's tools. `tooltips_class32`: tools by rect and callback, their info, texts, colours, delays, hit test, `TTM_ADJUSTRECT`, tracked tips and their pixels, texts answered in `szText` alone, by resource and empty, and the current tool kept across a delete. The parent writes `WM_COMMAND` and `WM_NOTIFY` | Windows XP RTM's own `comctl32.dll`: `expected/commctrl.out`, status 0 |
| `propsheet.exe` | WP8c: comctl32's templates 1006 and 1020 read back. `SysTabControl32`: inserts, `TCM_SETITEMW`, `TCM_SETCURSEL`, `TCM_HITTEST`, `TCM_ADJUSTRECT` both ways, item rects, extra bytes and states, its pixels plain and focused, clicks with a refused `TCN_SELCHANGING`, keys, deletes, a multiline control with six tabs, the minimum tab width and the rects of controls made like the sheet's, in Liberation Sans. `PropertySheetW`, modeless, with four MFC-style 40-byte pages and the sheet subclassed as MFC does: the callbacks, the template given to `PSCB_PRECREATE`, the layout, each page's styles and `WM_INITDIALOG`, `PSM_CHANGED`, apply, `PSM_SETCURSEL`, clicks and keys on the tabs (one refused), Tab through `PSM_ISDIALOGMESSAGE`, `PSM_SETTITLEW`, `PSM_ADDPAGE` of a `CreatePropertySheetPageW` page, `PSM_REMOVEPAGE`, OK and `DestroyWindow`, with the z-order and focus after each step; then modal, ended by Cancel and by OK through `PSM_PRESSBUTTON` | Windows XP RTM's own `comctl32.dll`: `expected/propsheet.out`, status 0 |
| `fontdlg.exe` | WP8d: comdlg32's template 1543 read back; owner-drawn combo boxes measured apart from the dialog; `ChooseFontW` refused for each bad argument; the dialog as WordPad opens it, its window, controls, lists' geometry and focus, then a style, a size, the effects and a colour chosen; a face changed and a size typed; no starting font and Cancel; a mixed selection with Help, OK as it is and after choosing; `CF_LIMITSIZE` with sizes out of range and not a number, whose message box is read and clicked; fixed-pitch TrueType faces; `CF_USESTYLE`. Every step runs from the hook, inside the dialog's own loop, and only the Liberation faces are written | Windows XP RTM's own `comdlg32.dll`: `expected/fontdlg.out`, status 0 |
| `finddlg.exe` | WP8d: comdlg32's templates 1540 and 1541 read back; `FindTextW` and `ReplaceTextW` refused for each bad argument; the Find dialog as WordPad opens it, its window, controls and focus, then clicks on Find Next, the check boxes and Up, the find box emptied and refilled, typing, Enter, Tab round the dialog, Down, mnemonics and Escape; the flags that hide and disable, Help, a short buffer; a hook that keeps a click; the Replace dialog clicked, typed into, tabbed through, with mnemonics and closed by `WM_CLOSE`. The owner writes every `FINDMSGSTRING` and `HELPMSGSTRING`, keys going through `IsDialogMessageW` | Windows XP RTM's own `comdlg32.dll`: `expected/finddlg.out`, status 0 |
| `filedlg.exe` | WP8e: comdlg32's template 1547 read back; `GetFileTitleW` on twenty names; `GetOpenFileNameW` refused for a bad size, with no hook and with no hook asked; in a folder of its own: a name typed, a folder opened (toolbar and Look in read back), a missing file and its box, a wildcard, the type changed from the dropped list, a starting name, a short buffer; Save As over a file and its box, a new name, another extension, WordPad's `DEFAULTFORMATDIALOG` template with `CDM_*`; Cancel; WP10's: a type's extension appended, a starting name selected and both lists' extended UI, a type picked over a starting name with each struct size, sizing and a template, over an existing file and over one shown without its extension, asked and renamed. Each step runs from the hook's child dialog, with every `CDN_*` and `CDM_*` answer, the window, controls and the folder list written | Windows XP RTM's own `comdlg32.dll`: `expected/filedlg.out`, status 0 |
| `printdlg.exe` | WP8e, with no printer installed: comdlg32's templates 100, 101 and 1549 read back; comctl32's up-down control made both ways, aligned right and left, driven by keys and clicks, at the end of its range, reversed, wrapping, in base 16 and with a buddy that is no number; `PrintDlgW` refused for each bad argument, for the default printer, with hooks, without an owner and for Print Setup; its Print sheet; `PageSetupDlgW`; `PrintDlgExW` before and after `OleInitialize`, with bad arguments and page ranges. A timer writes every window a call opens and answers No, else Cancel | Windows XP RTM's own `comdlg32.dll` and `comctl32.dll`: `expected/printdlg.out`, status 0 |
| `ole.exe` | WP9: COM and OLE initialized twice; class identifiers to text and back, eight texts read; `OleRegGetUserType` for a class not registered; a drop target registered before and after `OleInitialize`, twice, and revoked; OLE's clipboard asked and flushed; `ReleaseStgMedium` with and without an owner; file monikers compared, reduced and named with and without a bind context; the running object table: registered twice, asked, revoked, revoked again; `OleUIAddVerbMenuW` with no object, and `OleUIInsertObjectW` and `OleUIPasteSpecialW` with no structure | Windows XP RTM's own `ole32.dll` and `oledlg.dll`: `expected/ole.out`, status 0 |
| `shell.exe` | WP9: `SHGetFileInfoW`'s display and type names for files of types no program registers, a file without an extension and a folder, by name alone and from the file, and a missing file; `gmtime` of four times; `mktime` of a day past its month's end | Windows XP RTM's own `shell32.dll` and `msvcrt.dll`: `expected/shell.out`, status 0 |
| `dcstate.exe` | WP10: a 64x48 memory bitmap drawn under the viewport and window origins, set and offset; `IntersectClipRect`, `ExcludeClipRect` and `GetClipBox`, a clip under one origin read under another, an empty one; `SaveDC` and `RestoreDC` back one level, to level 1, with nothing saved and past the newest; `DEFAULT_GUI_FONT`'s `LOGFONTW` and metrics. Where the ink lands, row by row | Windows XP RTM's own `gdi32.dll`: `expected/dcstate.out`, status 0 (the clip calls' answers only checked not to fail) |
| `toolbar.exe`, `toolbar6.exe` | WP10: a classic, a flat and a flat-then-classic toolbar, each button plain, checked, pressed and both; its rectangle, and on the classic bar where its image's first pixel lands; `DllGetVersion`. `toolbar6.exe` carries a manifest asking for Common-Controls 6, as WordPad's does | Windows XP RTM's own `comctl32.dll`, 5.82 and 6.0: `expected/toolbar.out` and `expected/toolbar6.out`, status 0 |
| `cmdline.exe` | WP10: its command line past the program and whether its first argument is a folder, run by `win32test` under `winhost` with `/system/win/drive_c/tests`, `/system` and `/p` | SavanXP's own: `expected/cmdline.out`, status 0 |

The bytes Windows XP wrote are kept in `subsystems/win32/fixtures/expected/`
(`-text` in `.gitattributes`: CRLF and Windows-1252 as they came). Both hosts'
tests compare against them.

`initorder.exe` writes, on Windows XP and in the harness, byte for byte:

```text
beta: attach, static load, pointers agree
alpha: attach, beta says 7, pointers agree
initorder: TLS callback 1, reason 1
initorder: TLS callback 2, reason 1
initorder: entry, thread value 7, alpha says 3, beta says 7
alpha: detach, process ending
beta: detach, process ending
initorder: TLS callback 1, reason 0
initorder: TLS callback 2, reason 0
```

"Pointers agree" means a pointer stored in the DLL's data, which only a base
relocation can make right, equals the address the code computes. The
thread value is the template's 5 plus one from each callback.

Windows XP shows a message box when a console program fails to load, and
its text does not describe the failure (for the missing function it said
"terminated by Ctrl+C"). The status the command prompt received is the
reference: `-1073741515` (`0xC0000135`) and `-1073741511` (`0xC0000139`).

Recorded on 2026-11-12, on the user's Windows XP SP3 virtual machine, from
these files built with Clang and lld 23.1.4:

| File | SHA-256 |
| --- | --- |
| `hello.exe` | `8ced2cebedac96a1585a877257265fce06a44a6b452da031be24a5a98c27b8d3` |
| `initorder.exe` | `a3d7c11df9db3fa33f680d70f3c67ab64b7bc6d58719ccc661c2e51203c8e9b5` |
| `alpha.dll` | `8f01657090eb24064b09da6711bc9ae50af97bdb1317427bf26d15423d917198` |
| `beta.dll` | `2ee1d8a68606b23b5986cb1d707cdcf7e832b7f836207f9383f3571d6163e79a` |
| `missingdll.exe` | `0e81e4bea9b9d08b4fb6fad7b1864e428f86f42207eb40c8567df83d1ad045cf` |
| `missingsym.exe` | `43d78fd4b444d7fee9df762b429e4681a39439ed886637e6a071d799ba5b7b9c` |
| `startup.exe` | `e1d9283206f99e0748495794d9df3a1cc7b1c529a7fb1b4079cc21fe5d7ad9ba` |
| `window.exe` | `1ec8351db7662ff5471b7bd587ef1734da6fca73416def7e4d39b91875e30dba` |
| `cards.exe` | `940f7be09e9f614497ef2b889bebab73233dccdbf8c37b9d68e190c1e60cbcca` |
| `resource.exe` | `2734d6053b6276d50ba277448a49cb2153cd59fe5dc07eb33135b74c46b251fc` (2026-11-27) |
| `dialog.exe` | `2378b6b12d0b486e7cf59fffca46ce2ef137f909905824dec91d5e9fe57836e8` |
| `wstartup.exe` | `d8ca7ac3c0e6b8c9a92032585a053d627f44d0553175f920d52c889a0b6bbe2a` (2026-11-27; its `PrintDlgW` line on the English Windows XP, which has no printer) |
| `files.exe` | `893a956e8b18a9f809136feba5d97ede2121317a420004c0ebc65fd2b1dd2554` (2026-11-25) |
| `memory.exe` | `8be7fbf78b8ede6d847b70234e9c9645a831fad0918fc892f5d576e18aca06d1` (2026-11-25) |
| `locale.exe` | `ca1fc79771bd4d8f5476107f7dc377170d7c8cbfee89dbad978e70c21722c493` (2026-11-26, on the English Windows XP) |
| `threads.exe` | `4d55ea8c3684da784e93499a1fc51e5a60f525969f9f46bea7178f2988e9235a` (2026-11-25) |
| `tlog.dll` | `e3dba5a8e2d46e32b345029bb6fe844a0169ea279e113414588892a6188d541b` (2026-11-25) |
| `tquiet.dll` | `bacb05d74ff972ee18001a7925c70cfeb76d11a5cc91c84cd8598a0fc89e8697` (2026-11-25) |
| `hooks.exe` | `44c41cea36ae717d97af9e482120ae967274c8bd0f129d23d0a44f9518ef724f` (2026-11-25) |
| `controls.exe` | `d3479f319704dcfdfa1e2b8fe8e7f509705eebe46f21dbb02284423cfd2212ca` (2026-11-25) |
| `clip.exe` | `a38ab7dcfa1c567eaedadd5fbf4698fc7f45c31b30cd48c8ee466d4b28506e9a` (2026-11-25) |
| `richedit.exe` | `51040e3815c9c17544ea5166ab2cf0e2634c6d57282d440c67ff6d0b9e1f624f` (2026-12-09, on the English Windows XP RTM, with the user's `msftedit.dll` and the two Liberation Sans files beside it) |
| `richformat.exe` | `f90a75647f68f6a3870541740b062b03f9b58c860f64216ee01a689d5735181e` (2026-12-09, on the English Windows XP RTM, with the user's `msftedit.dll` and the two Liberation Sans files beside it) |
| `richstream.exe` | `75c399ab8ce341acac939d5f1621bcecc907a1d240a8022289781021b007a9e0` (2026-12-09, on the English Windows XP RTM, plain and with `ole`, with the user's `msftedit.dll` beside it; the corpus run is 2026-12-02's) |
| `richfind.exe` | `414a8930205bf378cc00ae753c8ec31e2d5b9d2f7d74afa2a49329aff44b1537` (2026-12-09, on the English Windows XP RTM, plain and with `ole`, with the user's `msftedit.dll` beside it) |
| `statusbar.exe` | `176aa18a84c4773fad113016f08c62052e01c99efd644457375a244573fd5a11` (2026-12-03, on the English Windows XP, its own `comctl32.dll`, with `LSANS.TTF` beside it) |
| `commctrl.exe` | `1f0f3ece284f1c69766f8e8c05fb1fadfddc97678a92f822c9ca31f8491c7a17` (2026-12-09, on the English Windows XP RTM, its own `comctl32.dll`, with `LSANS.TTF` beside it) |
| `propsheet.exe` | `d3dc6c53c82718fae55559513f1ac6962c36c098cf77a50fdbaca9487208be6a` (2026-12-07, on the English Windows XP RTM, its own `comctl32.dll`, with `LSANS.TTF` beside it) |
| `finddlg.exe` | `3a6f6bc84110236e0f59fef0e291035ddba54cffe612a7d2af19b31d98bbb792` (2026-12-08, on the English Windows XP RTM, its own `comdlg32.dll`) |
| `fontdlg.exe` | `4d11c1a3a451c8082616764782838e96d437df49f911acb0c002c017696ac3c9` (2026-12-08, on the English Windows XP RTM, its own `comdlg32.dll`, with the twelve Liberation files beside it) |
| `filedlg.exe` | `ce363e3e51bd3ba4fb855b48a6ce349fa2af2885586056dc21c9b1bb13c49439` (2026-12-09, on the English Windows XP RTM, its own `comdlg32.dll`) |
| `printdlg.exe` | `a926bf73b7db5f888404a2ccc0ed87eb0a4ec63ab31060bb3598d83c840c4a35` (2026-12-08, on the English Windows XP RTM with no printer, its own `comdlg32.dll` and `comctl32.dll`) |
| `ole.exe` | `3db6f22beefd5dbaea8839494b49ce28ed305e98455720293d1a61c4b11a3884` (2026-12-09, on the English Windows XP RTM, its own `ole32.dll` and `oledlg.dll`) |
| `shell.exe` | `a1b18d5468836a0aea7c47dd3c4a5d585975b471cf3348a8ed245b95d9176563` (2026-12-09, on the English Windows XP RTM, its own `shell32.dll` and `msvcrt.dll`) |
| `dcstate.exe` | `02922f46150bc4431fc987352ec7d7620d517f88e6ee3f6934f2623cdb3b352f` (2026-12-09, on the English Windows XP RTM, its own `gdi32.dll`) |
| `toolbar.exe` | `579629d63c222d4fc284961fda96773724b651cdefc3715535a56a4ae5f98e3f` (2026-12-09, on the English Windows XP RTM, its own `comctl32.dll` 5.82) |
| `toolbar6.exe` | `3e9e40533041a03c0b93e89cc37cf0805106855c4544ed4500ae3d77e39d74e8` (2026-12-09, on the English Windows XP RTM, its own `comctl32.dll` 6.0 through the manifest) |

A different compiler version may change the bytes, not the behaviour; when
a fixture changes, it is run on Windows XP again and this table follows. The
files went to the machine on a USB disk image the batch file wrote its
output and `%errorlevel%` back to. The first run showed the one difference
the harness had: Windows XP detaches on exit, which `RtlExitUserProcess` now
does. `startup.exe` was run the same way; the batch file puts its redirection
first (`>s1.out startup.exe ...`), because `cmd` keeps the blank before a
trailing `> file` in the program's command line.

`window.exe` was driven by its input script over QMP (`tools/win32_input.py`)
on the same machine, in the classic style, once with the argument `all`,
which writes every message, and once without. What `all` showed decided the
list the fixture keeps: it leaves out the hit tests and cursor queries every
pointer move brings, the pointer moves themselves (how many a drag makes
depends on the device), the frame's own messages (`WM_NCPAINT`,
`WM_GETICON`, `WM_NCACTIVATE`, the input method's), `WM_MOVE` (the window
manager places the window) and the keys that close it, which differ by
environment while the `WM_SYSCOMMAND` they produce does not.
`expected/window.ppm.gz` is the client area the harness dumps at the end of
the script; outside the text box it is pixel for pixel the one on Windows
XP's screen.

`cards.exe` ran on the same machine with the user's `cards.dll` next to it,
once writing CRCs and once writing pixels; here both are identical, every
pixel of every drawing. Its 71x96 drawings also equal the W0 captures of
Solitaire's own screen ([WIN32_SOLITAIRE_PROFILE.md](WIN32_SOLITAIRE_PROFILE.md#reference-captures))
except the twelve corner pixels `cdtDrawExt` leaves alone, which show the
table there and the fixture's own fill here. `resource.exe` ran three times
there: what it first showed decided the stretch rules and the deferred
delete above, and that a colour brush is dithered on a monochrome bitmap.

`dialog.exe` was driven by its input script on the same machine, once with
the argument `all` and once without, and its output here is identical.
What `all` showed decided the list it keeps: it leaves out what the
window manager decides (`WM_NCPAINT`, `WM_NCACTIVATE`, `WM_GETTEXT` for the
caption, the `WM_WINDOWPOS*` pairs, the input method's), what timing
decides (`WM_ENTERIDLE`, pointer moves, hit tests and cursor queries), paint
messages (on Windows XP the main window repaints where a dialog covered it;
on SavanXP nothing covers it), and `WM_CTLCOLOR*`, which come with every
paint. Screenshots of both dialogs and both menus were compared there too:
the frames, glyphs, edges, separators, focus rectangles and the group boxes'
labels are Windows XP's, pixel for pixel, outside the text.
`expected/dialog-menu.ppm.gz` (the Help menu open) and
`expected/dialog-settings.ppm.gz` (the Settings dialog) are the harness's
images; SavanXP's screen must equal them.

`hooks.exe`, `controls.exe` and `clip.exe` ran on the same machine, one
after the other from one batch file (`clip.exe`, `clip.exe put`, `clip.exe
get`, `hooks.exe`, `controls.exe`), the last driven by its input script.
`controls.exe` writes, besides the messages, the pixels of each control
outside its text; what Windows XP showed decided the controls' look, from
the scroll bars' arrows to the combo box's button. Its measure of a fixed
list's height prints no item: Windows XP leaves `itemID` as it finds it.
`expected/controls-dropdown.ppm.gz` (the drop-down list open) and
`expected/controls-menu.ppm.gz` (the context menu open) are the harness's
images; outside the text, the caret's blink and the menu's drop shadow they
are Windows XP's screen.

Since 2026-11-26 the locale is the English one (see [The locale](#the-locale)),
and what depends on it comes from a second machine, an English Windows XP
(RTM) set to English (United States): `expected/locale.out`, and
`expected/clip.out`, whose only change was the clipboard's `CF_LOCALE`
(`0x0409`). `clip.exe put` and `clip.exe get` wrote there byte for byte what
they had written on the Spanish machine.

## Input scripts

A fixture with a window comes with an input script, played the same way in
every environment: by the harness itself (`--input`), and over QMP into
Windows XP and into SavanXP (`tools/win32_input.py`, which finds the client
area on a screenshot by the fixture's marker, a 4x4 magenta square at its
top-left corner, and needs an absolute pointer). One action per line, in the
main window's client coordinates (the menu bar is above them, at y < 0), or
a dialog's after `window 1`, found by its cyan marker:

```text
move X Y                 the pointer moves
down|up left|right X Y   a button goes down or up there
keydown VK [CHAR]        a key goes down: virtual key, and the UTF-16
keyup VK                 character it types (numbers in C syntax)
wait MS                  nothing happens for MS milliseconds
close                    the frame's close (Alt+F4 over QMP)
window N                 the N-th dialog open from here on; 0 the main window
dump FILE [WxH]          the client area, W x H or the whole, saved as a
                         binary PPM with any popup over it
```

`clipsave FILE` and `clipload FILE` save the harness's clipboard and set it
from a file (see [The clipboard](#the-clipboard)). A character above 0x7f on
a key is typed over QMP the guest's way: `win32_input.py --accents altnum`
holds Alt and types its Windows-1252 code on the keypad (Windows XP),
`--accents es` uses the Spanish layout's dead acute and its ñ key
(SavanXP, after `INPUT_IOC_SET_LAYOUT`).

The harness counts coordinates from each window's marker too, gives the
pointer to a popup it is over, and keys to the newest dialog, as a window
manager would. Without a marker it counts them from the window's top-left
corner, the menu bar's when it has one.

A program that draws no marker, Solitaire, is found by its client area
instead: `win32_input.py --anchor R,G,B:WIDTH:DY` takes the first row of the
screen with a run of exactly WIDTH pixels of that colour and moves DY rows
(`0,128,0:585:-20`: the green board, the menu bar above it), and
`window N WIDTH` finds a dialog by a run of WIDTH pixels of `COLOR_BTNFACE`
along its client top (the harness ignores WIDTH).

In the harness the guest's millisecond clock is virtual: it moves only
through `wait`, and an action is given only when the guest waits for input,
so timers fire at the same point of every run and a program that only polls
sees no input.

## The host harness — `subsystems/win32/harness/`

`savanxp-win32-harness [--dlls DIR] [--registry FILE] [--time SECONDS]
[--input SCRIPT] [--clipboard FILE] program.exe [arguments...]` runs a
fixture on the
Linux x86-64 build host through the same loader and DLLs as `winhost`. The
guest's standard output is the harness's; the guest's 32-bit exit status, or
the load failure's NT status, is printed as `win32: exit status 0x...` and
its low byte is the harness's exit status.

The gate uses Linux's own selectors: `0x23` for 32-bit code, `0x2b` for data,
`0x33` for 64-bit code. FS holds an LDT entry (`modify_ldt`), one per guest
thread, whose base is the thread's TEB while guest code runs; glibc's FS base is put back with `arch_prctl`
before any host C code runs. The 32-bit halves of each transition, and the
64-bit landings they far-jump to, live in a page at `0x7FFE0000`, since a
32-bit far jump cannot reach the harness's own code. A fault in guest code
prints its address and ends the harness with 125.

## winhost — `subsystems/win32/host/`

`winhost.sxe [--dlls DIR] [--registry FILE] [--time SECONDS]
/path/to/program.exe [arguments...]` is a SUN program in `/system`. `--time`
fixes the guest's clock at that second, so a program that seeds `srand` from
`time` repeats its run however long its start takes; the millisecond clock
still runs. DLLs are looked up next to the executable, then in `DIR`, by
default `/system/win/drive_c/windows/system32`. The guest's standard output
and error are `winhost`'s; its exit status is the guest's full 32-bit status,
or the NT status of a failed load, with `win32: exit status 0x...` and any
diagnostic on standard error. A failed load is also checked to have released
every section and file; if not, `winhost` exits with 124.

An argument that names an existing file or folder of SavanXP, as Files and
the desktop pass the document they open, goes in the command line as the
path the program sees: `C:\...` under `drive_c`, `Z:\...` for the rest, in
quotes when it holds a blank; any other argument, a switch such as
WordPad's `/p` among them, goes as it is (`cmdline.exe`). The shell starts
a document whose associated program is not one of SavanXP's by that
program's own association, with the document after it: `.rtf` opens with
`wordpad.exe` (`/system/assoc.ini`), which `winhost.sxe` runs
(`file_assoc_runner_for_program`); while the file is missing, the document
opens as one nobody claims.

It is the same loader as the harness over a different platform:

- **Memory.** Each region is its own section, granted read, write and execute
  and viewed at its address with `SXN_SYS_MAP_VIEW_AT`; the section's handle
  is closed right after, since the view keeps the section. An image run is
  filled through the read-write view, then made read-only or read-execute
  with `SXN_SYS_PROTECT_VIEW`. No view is ever writable and executable, and
  a region costs a view (`kMaxSectionViews`, 256) but no descriptor.
- **Files.** `sxn_query_path`, `sxn_open_file` and `sxn_read`, the whole file
  read into the native heap and freed once the load ends.
- **The gate.** The 32-bit code segment is `0x2b`, 64-bit code `0x23`, data
  `0x1b` ([ARCH.md](../kernel/ARCH.md#segments)). `winhost` loads the data
  selector into DS, ES and FS once per thread, then sets FS's base to that
  thread's TEB with `sxn_set_thread_base`, and never switches them again:
  the native runtime does not use FS, and the kernel keeps all three per
  thread. Each guest thread is a SUN thread with a 256 KiB native stack per
  thread slot, reused once the slot's last thread has ended. The 32-bit
  halves of each transition live in a section at `0x7FFE0000`, as in the
  harness.
- **Services** come from `loader/services.c`, shared with the harness.
- **Windows** are `windowd`'s, through `sxnwm` (SUN's windowing layer). The
  first top-level window connects; the title and the guest's icon go in its
  presentation, the
  client size is asked for and waited on for up to a second, and a size the
  window manager gives later, or its close, becomes an event. Every other
  window is an owned window of that connection (`sxnwm_window_open_ex`): a
  dialog with its title, a menu as a popup that a press elsewhere dismisses,
  which arrives as the popup's close. Presenting copies the guest's
  rectangles onto the right surface and submits them. Input comes from the
  native ring for the main window and from the event pipe for the others:
  pointer records as they are, keys as Windows virtual keys with the
  character the keyboard layout typed (none with Ctrl held), the window
  manager's own shortcuts (Alt+F4, Alt+Tab) never reaching the guest. A
  modeless dialog is an owned window with `SAVANXP_WM_WINDOW_MODELESS`. A key
  arrives as the character it typed, so Shift and a digit are mapped back to
  the digit's key by the layout the kernel applies (`INPUT_IOC_GET_LAYOUT`):
  Alt+Shift+2 is the accelerator Solitaire knows in Spanish and in English.
  The guest's millisecond clock is the native one.
- **The clipboard** is `/dev/clipboard`, opened for each call with SUN's
  typed calls (`sxn/sxnclip.h`), whose first consumer `winhost` is.

`winhost` itself is linked at `0x400000` and ends near `0x48A000`, well
below `0x01000000`, where `sol.exe` must load. A fixture that prefers
`0x400000` is relocated.

**Views.** The kernel gives a process 128 section views
([SECTIONS.md](../kernel/SECTIONS.md#the-budget)). `hello.exe` uses 14: three
images of about five protection runs each (headers, code, read-only data,
data, relocations), the stack, the TEB block and the trampoline.
`initorder.exe` uses 29. A window adds `windowd`'s two (surface and input
ring) and the region of its pixel buffer when it is larger than a heap
arena; an open dialog or menu adds the view of its surface. Solitaire's ten
images need about 50.

## Threads

WP3 of [WIN32_WORDPAD_ROADMAP.md](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md).
A guest thread is a host thread: under `winhost` a SUN thread with its own
selectors and FS base and a native stack, in the harness a POSIX thread with
its own LDT entry. Its guest memory is one region: the stack (`CreateThread`'s
size, or the executable's reserve), the TEB, and its static TLS copied from
each image's template (`sxw_new_thread`). The gate finds a thread's state by
the index the host keeps in its TEB at `0xFF0`, past every field of Windows
XP's TEB.

**They take turns.** One thread holds the turn and runs guest code; it gives
the turn up while it waits on an object, sleeps or waits for input, and at a
call to the host while another thread is ready (a ticket lock, so each gets
its turn in order). SSW's DLLs need no locks of their own, and a run repeats
itself at any number of processors; two guest threads never use two
processors at once, and a thread that spins in guest code without calling
the host keeps the others waiting. The decision and its reasons are in the
roadmap ([Guest threads take turns](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md#guest-threads-take-turns-2026-11-25)).

- **Start and end.** A new thread enters the guest at
  `ntdll!SxwThreadStart`, which runs `DLL_THREAD_ATTACH`: each DLL in the
  order it attached, its TLS callbacks then `DllMain`, skipping those that
  called `DisableThreadLibraryCalls`, and the executable's TLS callbacks
  last. `ExitThread`, or the thread function returning, runs
  `DLL_THREAD_DETACH` in reverse order, the executable last, under the loader
  lock as the attach. The host then gives back the thread's region. The last
  thread to end ends the process.
- **ExitProcess** stops every other thread where it is before any DLL
  detaches, and they get no detach, as Windows XP does
  (`SXW_SVC_END_OTHER_THREADS`).
- **Suspending.** `CreateThread` with `CREATE_SUSPENDED` holds the thread
  before its first instruction; `SuspendThread` on a running thread stops
  it at its next call to the host (Windows stops it at once). Priorities
  are kept and answered; the host does not schedule by them.
- **Objects.** Events, mutexes (with abandonment), semaphores and threads,
  named or not within the process, are handles of the host's table, with
  files. `WaitForSingleObject` and `WaitForMultipleObjects` (any or all, up
  to 64) take what they wait for atomically. Handles are `0x40` and up.
- **Critical sections** are Windows XP's: `LockCount` -1 when free and
  counting the waiters, an auto-reset event in `LockSemaphore` made by the
  first thread that has to wait.
- **The C runtime** keeps no data per thread: `_beginthreadex` starts a
  kernel32 thread and `_endthreadex` ends it; `rand` has one seed for the
  whole process, where msvcrt.dll has one per thread.
- **user32** keeps a queue per thread (above). Another thread's
  `SendMessageW` waits in the window's thread's queue, and that thread calls
  the window procedure when it next looks at its messages; meanwhile the
  sender takes the messages sent to it. A posted or sent message wakes the
  thread from its wait for input (`SXW_SVC_WAKE_THREAD`). `DestroyWindow`
  refuses another thread's window, and an `HWND_MESSAGE` window is never
  shown. Input from the host goes to the thread that made the host window.

## Files

WP4. `kernel32` makes every path full before the host sees it, as
`GetFullPathNameW` does (the current directory, "." and "..", '/' as '\',
and the dots and blanks at the end of the last name dropped); the current
directory starts as the executable's folder, as Explorer starts a program.
The host maps `C:\` to its `drive_c` folder and `Z:\` to its root (in the
harness, `Z:` alone), finds every component without case as NTFS does, and
keeps each file's position in its handle.

- `CreateFileW` with every disposition, `ReadFile`, `WriteFile`,
  `SetFilePointer` (past the end, and a gap written later reads as zeros),
  `GetFileSize`, `SetEndOfFile`, `FlushFileBuffers`, `GetFileTime`,
  `CloseHandle`; share modes between the opens of the process, a file open
  without `FILE_SHARE_DELETE` refused to `DeleteFileW` and `MoveFileW`.
- `GetFileAttributesW` answers `FILE_ATTRIBUTE_DIRECTORY`, or
  `FILE_ATTRIBUTE_ARCHIVE` with `READONLY` for a file that cannot be written.
- `GetLogicalDrives` answers C: and Z:, the two drives SSW maps.
- `FindFirstFileW` lists a folder in NTFS's order, "." and ".." first in any
  folder but a drive's root, with '*' and '?' without case and "*.*" for
  everything.
- `CreateDirectoryW`, `RemoveDirectoryW`, `DeleteFileW`, `MoveFileW` (onto
  nothing that exists), `GetCurrentDirectoryW`, `SetCurrentDirectoryW`,
  `GetVolumeInformationW` (no label, a fixed serial, 255-character names
  whose case is kept, "SxFS").
- **One time per file.** The hosts keep a file's last write, in seconds; it
  answers for its creation and last access too. **A file's time cannot be
  set**: neither SUN nor POSIX has a way to on SavanXP, so `SetFileTime`
  stays [declared](#declared-entry-points).
- `FileTimeToSystemTime`, `SystemTimeToFileTime` and `GetSystemTime`, with
  Windows XP's limits (1601 to 30827). `GetLocalTime`,
  `FileTimeToLocalFileTime`, `LocalFileTimeToFileTime` and
  `GetTimeZoneInformation` follow the system's `TZ` string
  ([TIMEZONE_ROADMAP.md](../roadmaps/open/TIMEZONE_ROADMAP.md) T6), and the
  registry answers `RealTimeIsUniversal` from the RTC mode. **Pending:**
  `SetSystemTime`, `SetLocalTime` and `SetTimeZoneInformation`. SUN and POSIX
  can set the date and the zone; Win32 gets them when a profile program
  needs them.
- **Pending: append-only handles.** `FILE_APPEND_DATA` is taken as write
  access, and each handle writes at the position it keeps. A handle with
  `FILE_APPEND_DATA` and no `FILE_WRITE_DATA`, whose every write goes to the
  end, is not offered yet; SUN (`SXN_FILE_APPEND`), POSIX and Linux
  (`O_APPEND`) have it, so the host can open such a file with
  `SXN_FILE_APPEND` once a profile program needs it.

Under `winhost` they stand on SUN's file calls, `sxn_seek_file`,
`sxn_set_file_size`, `sxn_query_file` and `sxn_delete_directory` among them
([SUN.md](SUN.md#files-and-small-profile-saves)); in the harness on POSIX's.

## The locale

One locale, English (United States), LCID `0x0409`, the language the rest
of SavanXP speaks: SavanXP has no regional setting yet. Its values are
Windows XP's own, taken from what `locale.exe` printed on an English Windows
XP (RTM) test machine. Until 2026-11-26 it was Spanish (Argentina), the
locale of the machine the profiles were taken from; it was switched so the
whole system shows one language.

- `GetLocaleInfoW` answers every value Windows XP has for it, in text or
  with `LOCALE_RETURN_NUMBER`, but `LOCALE_FONTSIGNATURE`; another locale
  is `ERROR_INVALID_PARAMETER`, another value `ERROR_INVALID_FLAGS`.
- `GetDateFormatW` and `GetTimeFormatW` format from the locale's pictures or
  the caller's, with Windows' letters and quoting and the time flags, which
  drop a field with the text before it. `EnumDateFormatsW` and
  `EnumTimeFormatsW` list Windows XP's pictures, the default first.
- `CompareStringW` sorts by letters (ñ is n with a tilde), then accents,
  then case (lower first); symbols sort before digits and letters,
  and in a word sort the hyphen and the apostrophe count only last.
  `NORM_IGNORECASE`, `NORM_IGNORENONSPACE`, `NORM_IGNORESYMBOLS` and
  `SORT_STRINGSORT` as on Windows.
- **win.ini** is not there: `GetProfileIntW` and `A`, `GetProfileStringW` and
  `GetProfileSectionW` answer as Windows XP answers for a name its win.ini
  lacks, with the default given.

### The C runtimes

Windows XP has one C runtime, `msvcrt.dll`. A program built with Visual
Studio 2015 or later asks for three others: `ucrtbase.dll` (the Universal
CRT, through [API set](#api-sets) names), `vcruntime140.dll` and
`msvcp140.dll`. SSW writes them as it wrote `msvcrt`, and never needs
Microsoft's redistributable
([WIN32_WINFILE_PROFILE.md](WIN32_WINFILE_PROFILE.md#the-c-runtime-decided-2026-12-16)).

- **`ucrtbase.dll` is `msvcrt`'s sources linked again**, with a `.def` of
  its own and `dlls/msvcrt/ucrt.c` for the entry points only the UCRT
  has. Both DLLs share the code, so a fix in one reaches the other. The
  UCRT's behaviour lives in those entry points: `__stdio_common_vswprintf`
  passes the shared printf engine its options word (below), `_crt_atexit`
  fills the table `exit` already runs, and the main thread's
  `thread_local` callback runs first, as the UCRT runs it. So far no
  function both DLLs export behaves differently in each. When one has to,
  the difference goes behind a version test in the shared source, never
  into a copy.
- **`vcruntime140.dll` links `msvcrt`'s exception sources**
  (`exception.c`, `cxxexception.c`) and forwards the rest to `ucrtbase`.
  The exception functions cannot be forwarded: `_CxxThrowException` is
  `stdcall`, and `lld-link` decorates a forwarded name as `cdecl` in the
  import library, so a caller would not link. `__CxxFrameHandler3` is
  `__CxxFrameHandler`, which already reads the VC8 descriptors.
- **`msvcp140.dll` is C++** compiled here with the classes laid out as
  `vcruntime_exception.h` and `stdexcept` lay them out, so a program's
  catch by type, its `what()`, copy and destructor meet what they expect.
  It grows with the first program that reaches more of the C++ library.

`__stdio_common_vswprintf` takes the options word of
`corecrt_stdio_config.h`. In every case `ll` and `j` are 64 bits, `hh` a
`char`, `z` and `t` 32 bits, `%F` is upper-case `%f`, a float is written
with every digit asked for (`%.20f` of 0.1 is `0.10000000000000000555`,
where `msvcrt` stops at 17 significant digits), an exponent has at least two
digits, and infinity is `inf`. `_CRT_INTERNAL_PRINTF_LEGACY_WIDE_SPECIFIERS`
makes `%s` and `%c` wide and `%S` and `%C` narrow, as in `msvcrt`; without
it they are ISO's, the other way round. The legacy options bring back three
digit exponents and `1.#INF00`, and `STANDARD_ROUNDING` takes an exact tie
to even (`%.0f` of 2.5 is `2`, not `3`). A result that does not fit gives
-1 under `LEGACY_VSPRINTF_NULL_TERMINATION`, with nothing written past the
count; otherwise the last unit becomes the terminator, and the call returns
the whole length under `STANDARD_SNPRINTF_BEHAVIOR` and -2 without it. With
no buffer it only counts. The `_s` form and every secure string function
treat a bad argument as an invalid parameter: no handler can be set yet,
so the process ends at once with `0xC0000409`, the status `__fastfail`
leaves on Windows 10.

Per-thread data is still one per process here, as in `msvcrt`:
`_configthreadlocale`'s answer and the exception `__current_exception`
returns.

## Software exceptions

`kernel32!RaiseException` builds an `EXCEPTION_RECORD` and calls
`ntdll!RtlRaiseException`. The dispatcher captures the x86 integer and
control context and visits the current thread's registrations at `fs:[0]`,
youngest first. It checks that each record fits in the thread's stack and
that the chain advances toward its top. The host checks that the handler
points into executable guest image code, honours `NO_SEH`, and checks a
SafeSEH table when the image supplies one. The guest calls the handler.

`ExceptionContinueSearch` advances to the next frame, and
`ExceptionContinueExecution` resumes from the saved integer registers,
flags, instruction pointer, and stack pointer. A request to continue a
noncontinuable exception raises `EXCEPTION_NONCONTINUABLE_EXCEPTION`.
An uncaught software exception ends the guest with its full 32-bit status.
The dispatcher registers a guard for each handler call. An exception raised
inside a handler can search the enclosing registrations with the nested
call flag set. The unwind walk uses the same guards to identify an unwind
interrupted by another unwind.

`RtlUnwind` runs each younger handler with `EXCEPTION_UNWINDING` and
removes its registration. The target registration stays at `fs:[0]`.
The requested return value is in the unwind context's EAX. `_except_handler3`
uses compiler scope tables to run filters and `__finally` blocks before
entering a selected `__except` body. `_XcptFilter` continues the search.

`_CxxThrowException` raises a noncontinuable software exception with the
thrown object and its type descriptor. `__CxxFrameHandler` reads the classic
Microsoft x86 exception tables used by WordPad and MFC. It finds typed
catches, adjusts or copies their arguments, and calls cleanup funclets on
the way to a catch. The active catch's registration keeps the exception
object alive for `throw;` and destroys it when the last catch finishes.
The CRT terminates an uncaught C++ exception with status 3, as on XP.
While a catch block runs, `__current_exception` and
`__current_exception_context` point at its exception record and context.

`_except_handler4_common` (`vcruntime140.dll`) is SEH4, the scopes of Visual
C++ 2005 and later. The image's own `_except_handler4` passes it the
image's security cookie and its `__fastcall` check. The scope table is
stored XORed with the cookie and begins with the offsets of the frame's GS
and EH cookies, which are checked before any filter, handler or
`__finally` runs. The outermost level is -2, and a filter's negative result
continues execution. Otherwise it walks the scopes as `_except_handler3`
does.
Hardware faults stay in the kernel (S3).

## WordPad

The second profile ([WIN32_WORDPAD_PROFILE.md](WIN32_WORDPAD_PROFILE.md),
planned in [WIN32_WORDPAD_ROADMAP.md](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md)).
After WP1 the user's `wordpad.exe`, with their `mfc42u.dll` and
`mfc42loc.dll` in the system folder, loads with every import resolved (599
at load time, most of them [declared](#declared-entry-points)), runs MFC's
initialization and the C runtime's Unicode start-up, and runs WordPad's own
start-up through OLE's initialization and its settings in the registry. It
stops where the plan expects: WordPad cannot load `MSFTEDIT.DLL`, the
RichEdit control of WP7, and says so in its own message box ("No se puede
cargar la DLL del control RichEdit..."), its first window. Closing the box
reaches MFC's delay-load lookup for `ole32!CoFreeUnusedLibraries` (WP9). The
missing export raises a software exception, and the guest exits with
`0xc06d007f`.

Since WP7a the DLL is there, and WordPad loads it. The loader keeps up to
256 mapped regions (`SXW_MAX_REGIONS`), one per protection run of each image
plus stacks and heaps; WordPad holds 104 once the control is in, which the
64 the table had before could not hold. Each region costs `winhost` a view
and no handle (`SXN_SYS_PROTECT_VIEW`), and a process has 256 views. With
the control loaded WordPad formats with `wsprintfW`, loads its bitmaps with
`LoadBitmapW`, and asks its delay-loaded `comdlg32!PrintDlgW` for the
default printer, which SavanXP does not have (D3: `PDERR_NODEFAULTPRN`, as
Windows XP answers with none installed).

Since WP8b its first window is its own main window: the menus, the toolbar,
the format bar, the ruler, the empty document and the status bar. What
stood in the way was MFC's `CToolBar`, which hands `TB_ADDBITMAP` the strip
as an `HBITMAP` (`hInst` NULL); while the toolbar refused it, the frame
failed and MFC said "Imposible crear el documento vacío". The empty
document, a `COleServerDoc`, then locks itself with the delay-loaded
`ole32!CoLockObjectExternal`, which `ole32` keeps as Windows' stub manager
does for an object no other apartment knows: one strong reference while it
has external locks, told to its `IExternalConnection`, dropped on the last
unlock that asks for it or by `CoDisconnectObject`.

What the run reaches and is only declared is on the debug output. Up to
the main window it is `ole32!StringFromCLSID`, `user32!SetCursor`,
`kernel32!GetShortPathNameW`, `kernel32!FormatMessageW` and
`user32!AdjustWindowRectEx`, then, painting the bars,
`gdi32!ExcludeClipRect`, `IntersectClipRect`, `SaveDC`, `SetViewportOrgEx`
and `RestoreDC`. WordPad's look for its Word converters next to
it (`GetFileAttributesW`) finds none, and it goes on without them.

Since WP9 it does what a session asks of it short of printing and objects:
every menu opens, and so does every dialog behind them (Nuevo, Abrir,
Guardar como, Imprimir and Vista preliminar's Print sheet, Configurar
página's question to install a printer, Buscar, Reemplazar, Opciones, Fecha
y hora, Fuente, Párrafo, Tabulaciones, Acerca de); Pegado especial is
grayed, as with nothing to paste on XP, and Objeto, Viñeta and Ayuda open
none ([OLE and the shell](#ole-and-the-shell)). It saves and opens RTF,
keeps its recent files, and on exit writes its options and bars under
`HKCU\Software\Microsoft\Windows\CurrentVersion\Applets\Wordpad`. What
it asks of OLE beyond start-up is the running object table, where MFC
registers each document under a file moniker, and `oledlg`, which MFC
delay-loads for the Edición menu. Its format bar shows the face WordPad's
empty default resolves to, Liberation Sans. Still only declared on the way:
`gdi32`'s clip and DC-state calls above, `FormatMessageW`,
`GetShortPathNameW`, `SetCursor` and `advapi32!RegDeleteKeyW`, which fails
and which MFC tolerates.

Since WP10 it plays a recorded session whose captures equal Windows XP
RTM's outside text. `fixtures/wordpad/session.py` writes three input
scripts: `session-1.txt` types three lines with accents, formats them from
the keyboard, the bars and the Fuente and Párrafo dialogs, sets a tab stop
on the ruler and drags it, replaces a word everywhere, pastes the text a
SavanXP program copied, copies everything and pastes the RTF that program
answers, saves as RTF, saves as text (typing `Sesion.txt`: see [Open and
Save As](#open-and-save-as)), opens the RTF again and exits;
`session-2.txt` is a second start, its window and bars as the first left
them; `session-3.txt` a third given `Sesion.rtf` as Files gives it. They
start on a registry holding only `FrameRect`
(`fixtures/wordpad/session.reg`), so the window is 640x480 and the dumps
632x454 wherever they run. `tools/win32_wordpad_masks.py` leaves the text
out of a dump (the menu bar, the format bar's combo boxes, the ruler's
numbers, the document, the status bar's text and panes): the faces differ
from XP's, nothing else does. `win32-wordpad-test` plays them in the harness
and checks the documents, the registry and each dump's SHA-256 outside text
(`expected/wordpad.sha256`), and with the user's Windows XP dumps in
`wp10/reference` beside their WordPad, each dump against XP's; the
`win32-wordpad` smoke plays them on SavanXP with the Spanish layout, while
`win32test --wordpad` copies and answers on the clipboard, and checks the
same hashes. `win32-wordpad-shell` installs the user's files in the
smoke's disposable disk and starts WordPad from its Start menu row and from
Files on an `.rtf`, asking the window manager which windows came up.

What it took: comctl32 6 for WordPad's manifest, `gdi32`'s DC state and
`DEFAULT_GUI_FONT` ([user32 and gdi32](#user32-and-gdi32)), RichEdit's
client edge and RTF pasted into a paragraph, the Save As dialog's
selection, type extension and extended UI, `winhost`'s Windows paths for
SavanXP ones, and the shell's chain from `.rtf` to `wordpad.exe` to
`winhost`. It is installed as Solitaire is, by copying `wordpad.exe` to
`/system/win/drive_c/program files/wordpad/` and `mfc42u.dll` and
`mfc42loc.dll` to the system folder or beside it; the build never touches
that folder. A new profile's Start menu gets `WordPad.sxlnk`, shown with
WordPad's icon once the file is there; an existing profile pins it from
Files ([START_MENU.md](../desktop/START_MENU.md#shortcuts)). Its settings
are `HKCU\Software\Microsoft\Windows\CurrentVersion\Applets\Wordpad` in
the user's `win32.reg`; they and the documents survive `./build.sh build`
(`tools/verify_doom_persistence.sh` checks stand-ins for all three, or with
`--wordpad DIR --documents DIR` the user's own files and what WordPad
wrote, in its temporary copy of the image).

## Solitaire

The first profile's application: the user's own Windows XP `sol.exe` and
`cards.dll` (WIN32_SOLITAIRE_PROFILE.md), unchanged. They are installed by
copying them, by hand or with Files, to
`/system/win/drive_c/program files/solitaire/`, in lower case; the build
never touches that folder, so they survive `./build.sh build`. From there:

- **Launching.** `winhost.sxe` declares `ext_open=.exe` in its `.sxres`
  (`host/winhost.sxres`), so Files and the desktop open a `.exe` with it
  through `file_assoc`. The build installs `/system/start/Solitaire.sxlnk`,
  whose target is that `sol.exe`, as a default pin copied into the user's
  `Start Menu` folder; the Start menu lists it at the top, with
  the program's own icon read from its PE resources, once the file is there
  ([START_MENU.md](../desktop/START_MENU.md#shortcuts)). Under the window
  manager the window shows the same icon, from the class `sol.exe` registers.
- **Settings** are the registry's, `HKCU\Software\Microsoft\Solitaire`
  (`Atrás` for the deck, `Opciones` for the options), in the user's
  `win32.reg`, so they persist from one run, and one boot, to the next.
- **What runs** is everything Solitaire does: dealing, the stock, moves by
  click, drag and double click, the outline dragging of the options, Undo,
  both menus, Deck, Options, About, the end-of-game animation and its
  message box, Help's error message. Moving, covering, minimizing and
  restoring the window need no repaint, since `windowd` keeps its surface;
  resizing it repaints.

**The same game as on Windows XP.** Solitaire seeds every deal with
`srand(time() & 0x7fff)`. With the clock fixed at 998621760 (2001-08-24
02:56 UTC: `winhost --time`, the harness's `--time`, and on Windows XP a
launcher that sets the clock before starting `sol.exe`), the first deal is
the same everywhere. `fixtures/solitaire/input-1.txt` wins it in 98 moves by
pointer, found by a solver, with every click 600 ms after the last so that
no two make a double click on one system and not on the other; then it stops
the end-of-game animation, answers No, picks a deck and options and exits.
`input-2.txt` starts again on the same registry: the deck and options read
back, a card drawn alone, a dragged card as an outline, Undo, About, and the
frame's close. Played on Windows XP, every board those scripts dump (15)
equals the harness's outside the pointer and the menu bar's text, the Deck
dialog does outside its buttons' text, and the registry holds the same two
values. The images show Microsoft's card art, so only their SHA-256 are
kept (`expected/solitaire.sha256`), with the registry after run 1
(`expected/solitaire.reg`).

**Limits.** `MessageBoxW` lays its box out from a dialog template in dialog
units, so it is a pixel wider than Windows XP's here and its buttons are
labelled in English. `windowd` does not tell a program its window was
minimized: `IsIconic` stays false and no `WM_SIZE(SIZE_MINIMIZED)` arrives.
`SetCursorPos` fails, so keyboard play leaves the pointer where it is. Help
reports that it cannot load, as it does on a Windows without HTML Help.

## Profiles

SSW grows one application at a time. Its
[first roadmap](../roadmaps/done/WIN32_SUBSYSTEM_ROADMAP.md) chose the
architecture and carried it to the first application, Windows XP Solitaire
(W0-W6), and was closed on 2026-12-13. There is no standing "later profiles"
phase: each further application is a named profile, and it is added this
way:

1. **It names its consumer:** one unmodified program, supplied by the user
   or pinned from a known release.
2. **Its inventory comes before any code:** a `WIN32_<NAME>_PROFILE.md`
   beside this document, with hashes, headers, every import by DLL, the
   resources, and a trace of what a run reaches, classified by what first
   needs it.
3. **A plan follows from the inventory**, with a "Done when" checked by its
   own test or smoke scenario. A profile that needs phases gets a roadmap of
   its own in `roadmaps/open/`, which closes when they land.

The rules of the first roadmap hold for every profile. A function exists
because an inventory names it; an import that is not implemented fails the
load by name and never becomes a stub. No Windows concept enters the kernel,
and no call is added to SUN because Windows has one. Microsoft's files stay
out of the repository and the build. A profile closes on its "Done when",
with hashes and logs, not on a window that opened once.

| Profile | State |
| --- | --- |
| Windows XP Solitaire | Done (W6, 2026-11-13): [inventory](WIN32_SOLITAIRE_PROFILE.md), [as built](#solitaire) |
| Windows XP WordPad | In progress: [roadmap](../roadmaps/open/WIN32_WORDPAD_ROADMAP.md), [inventory](WIN32_WORDPAD_PROFILE.md), [as built](#wordpad) |
| File Manager (`winfile`), x86 and x64 | Planned (2026-12-16): [roadmap](../roadmaps/open/WIN32_WINFILE_ROADMAP.md), [inventory](WIN32_WINFILE_PROFILE.md). The first consumer of PE32+ |
| Space Cadet Pinball decompilation 1.2, x86 and x64 | Candidate after `winfile`, inventory (2026-12-13) and Windows 10 trace (2026-12-16): [WIN32_PINBALL_PROFILE.md](WIN32_PINBALL_PROFILE.md). Adds `winmm`, palettes and ANSI windows |

Other applications of the same era are candidates too; those that also use
`cards.dll` are the cheapest.

### Waiting for a consumer

None of this is built until a profile needs it:

| Capability | Until then |
| --- | --- |
| S1, the launch contract: a program that starts a PE through `spawn` | The shell's file association |
| S2, reserve, commit, protect and query: `VirtualAlloc` and `VirtualProtect` with their real semantics, guard pages, large heaps | The heap sits on section-backed arenas |
| S3, user delivery of hardware faults | [Software exceptions](#software-exceptions) are dispatched in the guest; a fault ends the process with the kernel's `user: exception` line |
| PE32+ on the same host, where the gate becomes an ordinary call | The [parser](#what-it-refuses-by-name) refuses PE32+ by name |
| Further DLLs: more of `comctl32` and the common dialogs, `winmm` through the audio service, networking | An import outside the declared set fails the load by name |

### The long-term target

**A modern browser** (decided 2026-11-21): an unmodified Firefox or Chromium
for Windows running under SSW. The modern web is a compatibility goal shared
with [SSLX](LINUX.md#the-long-term-target), with the native Web Viewer left
to grow at its own pace
([WEBVIEWER_ROADMAP.md](../roadmaps/open/WEBVIEWER_ROADMAP.md#direction)). It
needs far more of Win32 and NT than any profile so far (threads,
synchronization, virtual memory, sockets, PE32+ and the browser's own
sandbox), so it is approached by applications of growing size, each with its
own inventory first. Whichever subsystem gets there first serves the goal.

Not promised without a separate decision: general Windows compatibility,
16-bit and DOS programs, kernel drivers, .NET, DirectX, COM at large,
installers.

## Tests

`win32-pe-test` (in `./build.sh test`) is built with the address and
undefined-behaviour sanitizers. It:

- builds a small DLL in memory, with imports by name and ordinal, exports with
  a forwarder, base relocations and a TLS directory with two callbacks, and
  checks every stage against it, including the relocated TLS addresses;
- runs the malformed corpus: one mutation of that image for each refusal above,
  each expecting its own status and a message;
- applies 20,000 random byte changes and truncations to the image and runs
  every stage on each, so a read outside a buffer fails the test.

`win32-hello` (`./build.sh smoke win32-hello`) boots SavanXP and runs
`win32test.sxe`, a SUN parent that starts `winhost` with each fixture,
captures its standard output through a pipe and compares the bytes and the
32-bit exit status with Windows XP's. Each case is a line in the system log.
Run it under `--accel kvm` as well: QEMU's TCG does not fault on a null data
selector in 32-bit code, so only KVM or hardware catches a lost one. With
`threads.exe` among its fixtures, run it at `--smp 1` and `--smp 4` too:
the threads' output must not depend on the number of processors.

`win32-registry-test` checks the store alone, with the sanitizers on: every
error the registry services return, the file's round trip, malformed files,
and compaction when values are replaced again and again.

`win32-harness-test` runs the fixtures through the harness and
compares the output bytes and the full 32-bit status with what Windows XP
produced for the same files. A failed load must also name its cause and
release every mapping and file. `window.exe`, `dialog.exe` and
`controls.exe` play their input scripts, and what they dump must equal the
golden images (`expected/window.ppm.gz`, `dialog-menu.ppm.gz`,
`dialog-settings.ppm.gz`, `controls-dropdown.ppm.gz`, `controls-menu.ppm.gz`),
as must `richedit.exe input`'s (`richedit-selection.ppm.gz`);
`richformat.exe` is compared with `richformat-savanxp.out`, which in turn
is held to Windows XP's `richformat.out` outside the bulleted lines;
`richstream.exe corpus` runs next to the files of
`fixtures/richstream/corpus/`;
`clip.exe put` and `clip.exe get` share one `--clipboard` file;
a different one is kept in the build directory as `win32-NAME-actual.ppm`.

`win32-window-test` checks the pure parts of `user32` and `gdi32` with the
sanitizers on: regions against a brute-force set of pixels, including what
happens at the 32-rectangle bound; every ROP2 and ROP3 against its truth
table; 3,000 random lines against the rule above; clipped fills and glyphs;
DIBs in both header formats, the monochrome rule and every refusal; and
blits: both format conversions, a source outside its bitmap, overlapping
copies both ways, and the stretch rules on the cases Windows XP showed.

`win32-window` (`./build.sh smoke win32-window`) boots SavanXP with a USB
tablet and runs `win32test.sxe --window`, which starts `compositord` and
`windowd` with no desktop, then `window.exe` under `winhost`, and logs
`WIN32 WINDOW READY`. The host (`tools/win32_window_smoke.py`) then plays
the input script over QMP and compares the client area of its `dump` with
the golden image, while the guest compares the messages and the status
with Windows XP's. Run it under `--accel kvm` as well.

After the console fixtures `win32test.sxe` starts `windowd` and runs the
windowed ones, `hooks.exe`, `clip.exe`, `richedit.exe`, `richformat.exe`
(against `richformat-savanxp.out`), `richstream.exe` and `richfind.exe`,
then the clipboard across
subsystems: `clip.exe put` leaves its formats, `win32test` checks the set on
`/dev/clipboard` with SUN's calls and writes the same set itself, and
`clip.exe get` must print what Windows XP printed after `put`; then
`statusbar.exe`, plain and with `ink`.

`win32-dialog` (`./build.sh smoke win32-dialog`) does the same with
`dialog.exe` (`win32test.sxe --dialog`, `tools/win32_dialog_smoke.py`): its
menus and dialogs as `windowd` owned windows, its messages against Windows
XP's, and the menu and the Settings dialog on the screen against their
golden images. When an output differs, `win32test` logs the first line that
does, both ways. `win32-controls` does it with `controls.exe`
(`win32test.sxe --controls`, `tools/win32_controls_smoke.py`): its edit,
list and combo boxes and scroll bars driven by its script, a drop-down list
and a context menu open against their golden images. `win32-drop`
(`win32test.sxe --drop`, `tools/win32_drop_smoke.py`) runs `clip.exe drop`
and, once its window is up, a small SUN window the host presses on to start
a drag of two files, then drags onto `clip.exe`'s window and releases:
`clip.exe` must write `clip-drop.out` and the source hear that the drop
took a copy ([DRAG_AND_DROP.md](../desktop/DRAG_AND_DROP.md)).
`win32-richedit` (`win32test.sxe --richedit`, `tools/win32_richedit_smoke.py`)
runs `richedit.exe input`: the control driven by its script, what its parent
hears against Windows XP's, and its dump against the golden image.

`win32-wordpad-test` starts the user's `wordpad.exe` through the harness,
with `mfc42u.dll` and `mfc42loc.dll` from `SAVANXP_WIN32_WORDPAD/system32`
beside the subsystem's DLLs, on a fresh registry, and plays
`fixtures/wordpad/input.txt`: it types, opens and closes every menu's
dialogs, saves the document, opens it again from the recent files and exits
answering No to saving. Every import must resolve, nothing may fault, the
program must exit with 0, the document must hold the text typed and the
registry WordPad's options and recent file. Nothing is compared with an
image: the windows show Microsoft's text. Without the files it is reported
as skipped.

`win32-wordpad` (`./build.sh smoke win32-wordpad`) does the same on SavanXP
under `windowd`: the runner copies the three files from
`SAVANXP_WIN32_WORDPAD` (a `wordpad:` name in `win32_files`) to
`program files/wordpad` in the disposable disk, `win32test.sxe --wordpad`
runs WordPad on `C:\wordpad.reg` and checks the status, the document in the
profile that gives (`/system/win/Documento.rtf`) and the registry, and the host (`tools/win32_wordpad_smoke.py`) finds the
window by the white line under its toolbar and plays the script.

`win32-cards-test` runs `cards.exe` through the harness with the user's
`cards.dll`, from the folder named by `SAVANXP_WIN32_FIXTURES`, copied next to
it in a temporary folder, and compares the output with Windows XP's. Without
the file it is reported as skipped.

`win32-cards` (`./build.sh smoke win32-cards`) does the same on SavanXP. The
scenario names the user's files it needs (`win32_files` in
`tools/smoke_catalog.py`); the runner copies them from
`SAVANXP_WIN32_FIXTURES` into the disposable copy of the disk the scenario
boots, under `/system/win/drive_c/tests`, never into the build or
`build/disk.img`, and exits with 77, skipped, without them. `win32-hello`
runs `resource.exe` with the other fixtures.

`win32-solitaire-test` runs the user's `sol.exe` and `cards.dll` from
`SAVANXP_WIN32_FIXTURES` through the harness twice, on one fresh registry
and with the clock fixed, playing `fixtures/solitaire/input-1.txt` and
`input-2.txt`; the registry after run 1 and the SHA-256 of every image they
dump must be the expected ones. Without the files it is reported as skipped.

`win32-solitaire` (`./build.sh smoke win32-solitaire`) does the same on
SavanXP under `windowd`: the runner copies the two files to
`program files/solitaire` in the disposable disk (`NAME@DIR` in
`win32_files`), `win32test.sxe --solitaire` runs `sol.exe` twice from there
and checks the statuses and the registry, and the host
(`tools/win32_solitaire_smoke.py`) finds the board by its colour, plays both
scripts and compares the hashes.

`pe-icon-test` checks the shell's readers of a `.exe` with the sanitizers
on. The icon (`sxgfx/pe_icon.h`): `resource.exe`'s at 32 and 16 pixels
against known checksums. The version strings (`sxgfx/pe_version.h`): those
of a minimal PE the test writes itself, so no fixture changes and none needs
a new run on Windows XP, and, with `SAVANXP_WIN32_FIXTURES`, `sol.exe`'s
"Juego Solitario". Also a program with neither, and 20,000 random byte
changes and truncations of each file.

`win32-pe-fixtures-test` reads the user's Windows XP `sol.exe` and `cards.dll`
from the folder named by `SAVANXP_WIN32_FIXTURES`, as an environment or CMake
cache variable, and verifies the W0 hashes. It then checks what the profile
records: bases, sizes, entry points, `sol.exe`'s 122 imports from eight DLLs,
its refused move, `cards.dll`'s six exports by name and ordinal, its zero-filled
`.data` and a relocation moved by the right delta. Without the folder it is
reported as skipped. The files never enter the tree or the build.

`win32-winfile-test` reads the official x86 `Winfile.exe` v10.4.0.0 from
`SAVANXP_WIN32_WINFILE` (`Winfile_v10.4.0.0.zip` or `x86/Winfile.exe`),
verifies its SHA-256, runs `win32-pe-test --winfile` (367 imports, 6 by
ordinal, relocation, 8 SafeSEH handlers, CFG ignored), and runs it under
`win32-harness` both at `0x00400000` and with `--relocate`, asserting that
`user32.dll!DefFrameProcW` is the first declared entry point reached. Locally
it is skipped when the variable is unset; CI fetches the pinned MIT release
zip into `/tmp/winfile` and verifies its SHA-256.
