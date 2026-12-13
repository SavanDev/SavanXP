# Win32 profile: Space Cadet Pinball (`SpaceCadetPinball` 1.2)

> **Status: static inventory recorded (2026-12-13); run-time trace and
> reference captures pending; no plan written, nothing implemented.** This
> is the W0 record of a candidate Win32 profile, taken as
> [W7](../roadmaps/open/WIN32_SUBSYSTEM_ROADMAP.md#w7--later-profiles) asks
> before any code. It is a candidate to follow the File Manager
> ([WIN32_WINFILE_PROFILE.md](WIN32_WINFILE_PROFILE.md)). None of the files
> below, nor any capture, log or game data taken from them, is in this
> repository.

The API surface of the profile is what the files below import and what a
recorded session calls. A function that is not in this document is not
written.

## The program

[k4zmu2a/SpaceCadetPinball](https://github.com/k4zmu2a/SpaceCadetPinball) is
a decompilation of *3D Pinball for Windows – Space Cadet*, built from the
Windows XP `pinball.exe` and its public symbols. The repository is published
under the MIT licence; the game's data (`PINBALL.DAT`, the sounds, the MIDI
music) is Microsoft's and is not included.

The project has two lines, and only one is a Win32 profile:

- **1.x** (to `Release_1.2`, 2021-12-19) is the decompiled Win32 program:
  GDI with an 8-bit palette, `winmm` for sound and music, ANSI windows. It
  is the one recorded here.
- **2.x** (from `Release_2.0`) moved to SDL2 and SDL2_mixer. On Windows its
  surface is SDL's (Direct3D or OpenGL, WASAPI or DirectSound, raw input),
  which the subsystem roadmap does not promise. It belongs to a native port
  or to SSLX, not to SSW.

The XP `pinball.exe` itself is the other candidate for this profile, a third
unmodified Windows XP binary like `sol.exe`. It is not inventoried here.

## The files

`SpaceCadetPinballx86.zip` and `SpaceCadetPinballx64.zip` from
`Release_1.2`. Read with `llvm-readobj`; nothing was executed. The release
also carries ARM, ARM64 and `WinXp` builds, not read.

| | `x86/SpaceCadetPinball.exe` | `x64/SpaceCadetPinball.exe` |
| --- | --- | --- |
| SHA-256 | `8182936249b87bfa6e6c3f489bcd7f10bf4c578d92ede68dba43b0242482e4cb` | `bd7b020e9bc3ad723d5021e49a667668b5ea4fbb452990304362489007ed2ac7` |
| Size | 688,128 bytes | 739,840 bytes |
| Format | PE32, i386 | PE32+, AMD64 |
| Link time | 2021-12-19 | 2021-12-19 |
| Linker | MSVC 14.29 (Visual Studio 2019) | same |
| Subsystem | GUI 6.0 (Vista) | GUI 6.0 |
| Image base | `0x00400000`, dynamic base | `0x140000000`, dynamic base, high-entropy VA |
| Sections | `.text .rdata .data .rsrc .reloc` | the same plus `.pdata` |

What the loader must honour:

- **Both images have relocations** and ask for a dynamic base. The x86 one
  prefers `0x00400000`, where `winhost` is linked, and moves.
- **No delay imports, no TLS directory, no exports**, and no `LoadLibrary`
  in the source: the import table is the whole closure.
- **A load configuration in both.** The x86 one has a SafeSEH table of 21
  handlers. Control Flow Guard is not set (`GuardFlags 0x100`).
- **The x64 image has `.pdata`**, as winfile's does.
- **A manifest.**

## Imports

19 DLLs in the x64 build, 18 in the x86 one; 278 functions (x86) and 283
(x64), 292 distinct names together. Against what SSW exports today
(**written** in the DLL's `.def`, **declared** in its `declared.txt`,
[WIN32.md](WIN32.md#declared-entry-points)):

| DLL | x86 | x64 | Written | Declared | Missing |
| --- | --- | --- | --- | --- | --- |
| `user32` | 87 | 89 | 61 | 2 | 26 |
| `kernel32` | 63 | 66 | 39 | 3 | 24 |
| `gdi32` | 25 | 25 | 13 | 4 | 8 |
| `winmm` (new DLL) | 29 | 29 | | | 29 |
| `advapi32` | 9 | 9 | 5 | | 4 |
| `imm32` (new DLL) | 1 | 1 | | | 1 |
| `comctl32` | 1 | 1 | 1 | | |
| `shell32` | 1 | 1 | 1 | | |
| `vcruntime140` (new DLL) | 13 | 12 | | | 14 |
| `vcruntime140_1` (new DLL, x64) | | 1 | | | 1 |
| `msvcp140` (new DLL) | 1 | 1 | | | 2 |
| `api-ms-win-crt-runtime-l1-1-0` | 17 | 16 | | | 17 |
| `api-ms-win-crt-math-l1-1-0` | 7 | 7 | | | 12 |
| `api-ms-win-crt-string-l1-1-0` | 6 | 7 | | | 7 |
| `api-ms-win-crt-heap-l1-1-0` | 6 | 6 | | | 6 |
| `api-ms-win-crt-stdio-l1-1-0` | 6 | 6 | | | 6 |
| `api-ms-win-crt-convert-l1-1-0` | 4 | 4 | | | 4 |
| `api-ms-win-crt-locale-l1-1-0` | 1 | 1 | | | 1 |
| `api-ms-win-crt-utility-l1-1-0` | 1 | 1 | | | 1 |
| **Total** | **278** | **283** | **120** | **9** | **163** |

What the table says:

- **The C runtime is the same front as winfile's.** 71 of the 163 missing
  names are the Universal CRT, `vcruntime140` and `msvcp140`, behind the
  same API set names. Most of them are the ones winfile needs too; this
  program adds `stdio` file access (`fopen_s`, `fclose`,
  `__stdio_common_vsscanf`), `rand`, and single-precision maths.
- **It is an ANSI program.** SSW's `user32` writes the Unicode side of
  windows and messages; of its ANSI functions it exports only
  `LoadBitmapA`, `LoadStringA` and `SystemParametersInfoA`. Missing here
  are `RegisterClassA`, `CreateWindowExA`, `DefWindowProcA`,
  `GetMessageA`, `PeekMessageA`, `DispatchMessageA`, `SendMessageA`,
  `PostMessageA`, `Get`/`SetWindowLongA` and `DialogBoxIndirectParamA`:
  a window class registered as ANSI, whose procedure receives ANSI
  messages, converted on the way in and out. That is new work in `user32`,
  not a list of wrappers.
- **`winmm` is all new.** Wave output with a window callback, the MCI
  sequencer and MIDI streams, `mmio` RIFF reading, and the multimedia timer.
- **Palette GDI.** `CreatePalette`, `SelectPalette`, `RealizePalette` and
  `SetStretchBltMode` are declared today; `ResizePalette`,
  `SetPaletteEntries`, `GetSystemPaletteEntries` and `SetSystemPaletteUse`
  are missing.

### What each build imports alone

| Only x86 | Only x64 |
| --- | --- |
| `vcruntime140!__CxxFrameHandler3`, `_except_handler4_common` | `vcruntime140!__C_specific_handler`, `vcruntime140_1!__CxxFrameHandler4` |
| `api-ms-win-crt-runtime!_controlfp_s` | `kernel32!RtlCaptureContext`, `RtlLookupFunctionEntry`, `RtlVirtualUnwind` |
| `api-ms-win-crt-math!_libm_sse2_acos_precise`, `_cos_`, `_sin_`, `_sqrt_precise`, `floor` | `api-ms-win-crt-math!acosf`, `cosf`, `sinf`, `sqrtf`, `floorf` |
| | `user32!GetWindowLongPtrA`, `SetWindowLongPtrA` |
| | `api-ms-win-crt-string!strcmp` |
| `msvcp140!?_Xlength_error@std@@YAXPBD@Z` | the same with `PEBD` |

The exception model differs exactly as in winfile. The maths differs too:
the x86 compiler calls the CRT's SSE2 helpers, the x64 one the plain
`float` functions.

### Missing and declared, by DLL

| DLL | Missing | Declared, would have to be written if reached |
| --- | --- | --- |
| `user32` | `AppendMenuA`, `ChangeDisplaySettingsA`, `CreateWindowExA`, `DefWindowProcA`, `DialogBoxIndirectParamA`, `DispatchMessageA`, `GetKeyNameTextA`, `GetKeyNameTextW`, `GetMessageA`, `GetWindowLongA`, `GetWindowTextA`, `LoadCursorA`, `MapVirtualKeyA`, `MapVirtualKeyW`, `PeekMessageA`, `PostMessageA`, `RegisterClassA`, `RegisterWindowMessageA`, `SendMessageA`, `SetWindowLongA`, `SetWindowTextA`, `UnregisterClassA`, `WinHelpA`, `wsprintfA`; x64 only `GetWindowLongPtrA`, `SetWindowLongPtrA` | `MessageBoxA`, `SetCursor` |
| `kernel32` | `CreateFileA`, `CreateFileMappingA`, `MapViewOfFile`, `UnmapViewOfFile`, `CreateProcessA`, `WinExec`, `ExpandEnvironmentStringsA`, `FindResourceA`, `GetPrivateProfileIntA`, `OpenFile`, `_lopen`, `_lread`, `_hread`, `_llseek`, `_lclose`, `lstrcpynA`, `InitializeSListHead`, `IsDebuggerPresent`, `IsProcessorFeaturePresent`, `SetThreadLocale`, `SetThreadUILanguage`; x64 only `RtlCaptureContext`, `RtlLookupFunctionEntry`, `RtlVirtualUnwind` | `SetUnhandledExceptionFilter`, `TerminateProcess`, `UnhandledExceptionFilter` |
| `gdi32` | `CreateDIBitmap`, `CreateFontA`, `GetLayout`, `SetLayout`, `GetSystemPaletteEntries`, `ResizePalette`, `SetPaletteEntries`, `SetSystemPaletteUse` | `CreatePalette`, `RealizePalette`, `SelectPalette`, `SetStretchBltMode` |
| `advapi32` | `RegCreateKeyExA`, `RegOpenKeyA`, `RegQueryValueA`, `RegSetValueExA` | |
| `imm32` | `ImmAssociateContext` | |
| `winmm` | `waveOutGetNumDevs`, `waveOutGetDevCapsA`, `waveOutOpen`, `waveOutClose`, `waveOutPrepareHeader`, `waveOutUnprepareHeader`, `waveOutWrite`, `waveOutPause`, `waveOutRestart`, `waveOutReset`, `waveOutGetPosition`, `sndPlaySoundA`, `mciSendCommandA`, `midiStreamOpen`, `midiStreamClose`, `midiStreamOut`, `midiStreamProperty`, `midiStreamRestart`, `midiOutPrepareHeader`, `midiOutUnprepareHeader`, `midiOutReset`, `mmioOpenA`, `mmioClose`, `mmioDescend`, `mmioAscend`, `mmioRead`, `timeBeginPeriod`, `timeEndPeriod`, `timeGetTime` | |

The C runtime's missing names:

- **`vcruntime140`**: `_CxxThrowException`, `__RTDynamicCast`,
  `__current_exception`, `__current_exception_context`,
  `__std_exception_copy`, `__std_exception_destroy`, `__std_terminate`,
  `memcpy`, `memmove`, `memset`, `strstr`, and the frame handlers above.
- **`msvcp140`**: `std::_Xlength_error`.
- **`api-ms-win-crt-runtime`**: the same UCRT start-up and exit as
  winfile's, without `_invalid_parameter_noinfo_noreturn`.
- **`api-ms-win-crt-math`**: `__setusermatherr`, `roundf` and the per-build
  functions above.
- **`api-ms-win-crt-string`**: `_strnicmp`, `isalnum`, `isdigit`,
  `isspace`, `strcmp`, `strcpy_s`, `wcscpy_s`.
- **`api-ms-win-crt-heap`**: `malloc`, `calloc`, `realloc`, `free`,
  `_callnewh`, `_set_new_mode`.
- **`api-ms-win-crt-stdio`**: `fopen_s`, `fclose`,
  `__stdio_common_vsprintf_s`, `__stdio_common_vsscanf`, `__p__commode`,
  `_set_fmode`.
- **`api-ms-win-crt-convert`**: `atoi`, `atol`, `_itoa_s`, `_ltoa_s`;
  **`-locale`** `_configthreadlocale`; **`-utility`** `rand`.

## What the source says

From the `Release_1.2` source, read without building it:

- **One thread.** No `CreateThread`. The game loop runs in `WinMain`:
  `PeekMessageA`, then a physics and drawing step timed with
  `timeGetTime` after `timeBeginPeriod(1)`, then `Sleep` to the next frame.
  It asks for a millisecond clock and short sleeps, not for threads.
- **Sound** is a reimplementation of WaveMix (`WaveMix.cpp`), which mixes
  channels itself and writes to one `waveOut` device opened with
  `CALLBACK_WINDOW`: buffers come back as `MM_WOM_DONE` to the main window.
  It plays PCM at 11,025, 22,050 or 44,100 Hz, 8-bit mono by default.
- **Music** takes one of two paths: the MCI sequencer
  (`mciSendCommandA(MCI_OPEN)` on the MIDI file, notification by
  `MM_MCINOTIFY`), or a MIDI stream it builds itself from the file mapped
  with `CreateFileMappingA` (`midiStreamOpen` with a function callback).
  Either needs a MIDI synthesizer, which SavanXP does not have
  ([SOUND.md](../media/SOUND.md)).
- **Drawing** is a 256-colour palette realised on the window's DC and
  `StretchDIBits` of the table and sprites, with the system palette taken
  over (`SetSystemPaletteUse`). Full screen is
  `ChangeDisplaySettingsA(CDS_FULLSCREEN)`.
- **Data files** are opened by name next to the executable: `PINBALL.DAT`
  (or `CADET.DAT` from *Full Tilt! Pinball*), its WAV files and MIDI music.
- **Optional paths:** `WinHelpA` on `pinball.hlp` (help is out of scope, as
  for WordPad); `WinExec` of a `Shell Exe` value from the registry (a hook
  of the original game, absent unless set); `CreateProcessA` of itself to
  restart after a change of data set; `ImmAssociateContext` to turn the
  input method off.

## Resources

Both builds carry the same resources in 24 languages, Spanish (`0x0C0A`)
among them, as the original game did.

| Type | Count (all languages) |
| --- | --- |
| `STRINGTABLE` | 336 |
| `DIALOG` | 48 (plus 42 `AFX_DIALOG_LAYOUT`) |
| `MENU` | 24 |
| `ICON` | 9 (1 group) |
| `BITMAP`, `RCDATA`, `MANIFEST` | 1 each |

## Against winfile

The two inventories overlap in the C runtime and in the PE32+ work, and
differ in almost everything else:

| | winfile | Pinball 1.2 |
| --- | --- | --- |
| Distinct imports | 377 | 292 |
| Missing in SSW | 130 | 163 |
| Character set | Unicode | ANSI |
| Threads | up to 7 | 1 |
| New areas | file system, drives, change notification, MDI, shell, `version` | `winmm` (wave, MCI, MIDI streams), palettes, full screen, ANSI windows |
| Runs in CI | yes, from source (no game data) | no: needs Microsoft's data, like `sol.exe` |

So after winfile, with the CRT and PE32+ in place, this profile is mostly
`winmm` over the audio service, the ANSI half of `user32` and palette
`gdi32`.

## Run-time trace

Pending, on the Windows 10 VM, both builds, with the user's `PINBALL.DAT`
and sounds: start, launch a ball, play, pause, change options and the
window size, toggle full screen, quit. The trace says which names are
reached and which music path runs.

## Decisions this inventory left open

- **Which binary**: this decompilation's 1.2 builds (x86 and x64), the XP
  `pinball.exe` unchanged, or both.
- **Music.** Without a MIDI synthesizer the game runs silent of music; the
  sound effects need only wave output.
- **The C runtime and API set names**, shared with winfile.
