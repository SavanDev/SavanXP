# Win32 profile: Space Cadet Pinball (`SpaceCadetPinball` 1.2)

> **Status: static inventory recorded (2026-12-13); run-time trace and
> reference captures taken on Windows 10 (2026-12-16); no plan written,
> nothing implemented.** This
> is the W0 record of a candidate Win32 profile, taken as
> [the profile rule](WIN32.md#profiles) asks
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
- **No delay imports, no TLS directory, no exports.** The source calls no
  `LoadLibrary`, but both binaries link the static HTML Help stub, which
  loads one DLL at run time (read with REA on 2026-12-17): it takes the
  path of `hhctrl.ocx` from the registry (`RegOpenKeyExA` and
  `RegQueryValueExA` on
  `HKCR\CLSID\{ADB880A6-D8FF-11CF-9377-00AA003B7A11}\InprocServer32`),
  loads it with `LoadLibraryExA`, falls back to the bare name
  `hhctrl.ocx`, and asks `GetProcAddress` for ordinal 14 (`HtmlHelpA`).
  When that fails it marks help unavailable and goes on. Apart from that
  DLL, the import table is the whole closure.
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
- **Optional paths:** help, out of scope as for WordPad: `HtmlHelpA` on
  `pinball.chm` (string resource 178) through the stub above, and
  `WinHelpA` on `pinball.hlp`; `WinExec` of a `Shell Exe` value from the
  registry (a hook of the original game, absent unless set);
  `CreateProcessA` of itself to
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

Taken on 2026-12-16 on the same Windows 10 22H2 VM as winfile's trace
(build 19045.2965, Spanish (Mexico), x64, QEMU/KVM at 1024x768), with an
Intel HD Audio device so that `winmm` has a real wave device and MIDI
mapper behind it. Both builds, each in a fresh boot from the same disk
snapshot. The tracer is
[winfile's](WIN32_WINFILE_PROFILE.md#run-time-trace): it counts the calls
the executable makes through its import table.

- **The game data** is the user's Windows XP Professional RTM (English)
  installation: `PINBALL.DAT`, `FONT.DAT`, `table.bmp`, `wavemix.inf`, the
  WAV files and the two MIDI files, copied next to the executable. Like the
  program's own binaries, it stays outside the repository.
- **The Visual C++ runtime is needed, as for winfile**: both builds import
  `MSVCP140` and `VCRUNTIME140` (x64 also `VCRUNTIME140_1`), and run with
  the 2015-2022 Redistributable 14.44.35211 installed.
- **The session**, the same in both builds: start; New Game (`F2`); hold
  the plunger (`Space`) and play with the flippers (`Z`, `M`) through a
  ball; launch the next and pause (`F3`) and resume; turn Music on; open
  Player Controls (`F8`) and cancel; open the Table Resolution and Window
  submenus and turn Alternative Rendering on; maximise the window and play
  in it; full screen (`F4`) and back; open High Scores; `Game > Exit`.
  Both exit with code 0.

### What the session reaches

The x86 build reaches 191 of its 278 imports, the x64 one 193 of 283; the
differences are the per-build maths of the import list, plus `SendMessageA`
and `Get`/`SetWindowLongPtrA` in the x64 build. Every first call came from
one thread, as the source says. Against what SSW lacks today:

| | Missing reached | Missing not reached | Declared reached |
| --- | --- | --- | --- |
| `user32` | 22 of 26: the ANSI window (`RegisterClassA`, `CreateWindowExA`, `DefWindowProcA`, `GetMessageA`, `PeekMessageA`, `DispatchMessageA`, `PostMessageA`, `Get`/`SetWindowLongA`, `UnregisterClassA`, x64 `SendMessageA` and `Get`/`SetWindowLongPtrA`), `AppendMenuA`, `ChangeDisplaySettingsA`, `GetKeyNameTextA` and `W`, `MapVirtualKeyA` and `W`, `LoadCursorA`, `RegisterWindowMessageA`, `wsprintfA` | `DialogBoxIndirectParamA`, `GetWindowTextA`, `SetWindowTextA`, `WinHelpA` | `SetCursor` (`MessageBoxA` not reached) |
| `kernel32` | 11 of 24: `OpenFile`, `_lopen`, `_lread`, `_hread`, `_lclose`, `FindResourceA`, `GetPrivateProfileIntA`, `lstrcpynA`, `InitializeSListHead`, `SetThreadUILanguage`, x86 `IsProcessorFeaturePresent` | `CreateFileA`, `CreateFileMappingA`, `MapViewOfFile`, `UnmapViewOfFile`, `CreateProcessA`, `WinExec`, `ExpandEnvironmentStringsA`, `_llseek`, `IsDebuggerPresent`, `SetThreadLocale`, the x64 unwinding trio | `SetUnhandledExceptionFilter` |
| `gdi32` | 5 of 8: `GetLayout`, `GetSystemPaletteEntries`, `ResizePalette`, `SetPaletteEntries`, `SetSystemPaletteUse` | `CreateDIBitmap`, `CreateFontA`, `SetLayout` | all 4: `CreatePalette`, `SelectPalette`, `RealizePalette`, `SetStretchBltMode` |
| `advapi32` | `RegCreateKeyExA`, `RegOpenKeyA`, `RegSetValueExA` | `RegQueryValueA` | |
| `imm32` | `ImmAssociateContext` | | |
| `winmm` | 21 of 29: all of wave output (`waveOutGetNumDevs`, `waveOutGetDevCapsA`, `waveOutOpen`, `waveOutClose`, `waveOutPrepareHeader`, `waveOutUnprepareHeader`, `waveOutWrite`, `waveOutPause`, `waveOutRestart`, `waveOutReset`, `waveOutGetPosition`), `sndPlaySoundA`, `mciSendCommandA`, all of `mmio`, `timeBeginPeriod`, `timeEndPeriod`, `timeGetTime` | the 8 MIDI stream and `midiOut` names | |
| C runtime | 42 of 71: `memcpy`, `memmove`, `memset`, `strstr`, `__RTDynamicCast`; the UCRT start-up and exit as in winfile; `malloc`, `calloc`, `realloc`, `free`, `_set_new_mode`; `fopen_s`, `fclose`, `__stdio_common_vsprintf_s`; `atoi`, `atol`, `_ltoa_s`; `rand`; `_strnicmp`, `isalnum`, `isspace`; `roundf` and the per-build `floor`, `sin`, `cos`, `acos` | the exception helpers and frame handlers, `msvcp140`, `__stdio_common_vsscanf`, `_itoa_s`, `isdigit`, `strcpy_s`, `wcscpy_s`, `sqrt` in both forms, `__setusermatherr`, the other exit paths | |

In all, 105 of the 163 missing names and 6 of the 9 declared ones are on
the path of an ordinary game.

What else the trace shows:

- **Music runs through MCI, not the MIDI stream.** `mciSendCommandA` is
  called from start-up (9 times in the x86 run, 13 in the x64 one); none
  of the MIDI stream names is, and neither is `CreateFileMappingA`, which
  only that path uses. The MCI sequencer is the one music path to answer,
  and it still needs a MIDI synthesizer behind it.
- **Sound is one wave device, written all the time.** Hundreds of
  `waveOutWrite` calls, about a thousand `waveOutGetPosition`, and a
  `waveOutPause`/`waveOutRestart` pair whenever the game stops and resumes;
  `sndPlaySoundA` once or twice. The WAV files are read with `mmio`.
- **The data file is read with the 16-bit file calls.** `PINBALL.DAT` goes
  through `OpenFile`, `_lopen`, `_lread` and `_hread` (thousands of reads),
  not `CreateFileA`. `wavemix.inf` is read with `GetPrivateProfileIntA`;
  settings are written to the registry (`RegCreateKeyExA`,
  `RegSetValueExA`).
- **Palette calls run every frame.** `SelectPalette`, `RealizePalette`,
  `SetStretchBltMode` and `GetLayout` about 10,000 times each in a few
  minutes of play; the palette itself is set up once
  (`GetSystemPaletteEntries`, `ResizePalette`, `SetPaletteEntries`,
  `SetSystemPaletteUse`).
- **Full screen changes the display mode.** `ChangeDisplaySettingsA` puts
  the screen at 640x480 and back: the full-screen capture is 640x480.
- **The dialogs are Unicode.** Player Controls and High Scores are
  `DialogBoxParamW` with `SendDlgItemMessageW`, inside an ANSI main window;
  `DialogBoxIndirectParamA` is not reached. The key names come from
  `GetKeyNameText` and follow Windows' language, not the program's: the
  English dialog shows "FLECHA ARRIBA" and "BARRA ESPACIADORA". The right
  flipper's default key is `M`.
- **Only 640x480 is offered** under Table Resolution with the XP data;
  800x600 and 1024x768 are greyed out, as they need *Full Tilt!*'s data.
- `WinHelpA`, `WinExec` and `CreateProcessA` stay unreached, as the source
  says they would without help, a registry hook or a change of data set.
  So does the HTML Help stub: `LoadLibraryExA` and `GetProcAddress` are
  never called.

The reference captures are 15 screenshots per build, one per step. They
are kept outside the repository with both logs and the driver scripts,
under a manifest whose SHA-256 is
`d19ad90a3ad16fe832d949b3d2cb43cc478ec7670d3b6b5ba85f763d417175f5`. The
game data is not kept with them, only its hashes.

## The C runtime: decided (2026-12-16)

**As for winfile**: SSW writes `ucrtbase` from the source of its `msvcrt`,
`vcruntime140` and `vcruntime140_1` mostly as forwarders to it, and a
small `msvcp140`; the API set names are a table in the loader; the
official binaries run unchanged and no Visual C++ Redistributable is
required. The reasons and the shape, taken from Wine's, are in
[WIN32_WINFILE_PROFILE.md](WIN32_WINFILE_PROFILE.md#the-c-runtime-decided-2026-12-16).

What this profile adds to winfile's part of it, all reached in the trace:
`fopen_s`, `fclose` and `__stdio_common_vsprintf_s`; `realloc`; `atoi`,
`atol` and `_ltoa_s`; `rand`; `_strnicmp`, `isalnum` and `isspace`;
`strstr` and `__RTDynamicCast` in `vcruntime140`; and the maths, which
differs by build: `roundf` in both, the SSE2 helpers
(`_libm_sse2_sin_precise`, `_cos_`, `_acos_`) and `floor` in the x86 one,
`sinf`, `cosf`, `acosf` and `floorf` in the x64 one.

## Decisions this inventory left open

- **Which binary**: this decompilation's 1.2 builds (x86 and x64), the XP
  `pinball.exe` unchanged, or both.
- **Music.** Without a MIDI synthesizer the game runs silent of music; the
  sound effects need only wave output. The trace shows the MCI sequencer is
  the path that runs, so the MIDI stream names may wait.
