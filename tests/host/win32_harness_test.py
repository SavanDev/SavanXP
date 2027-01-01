#!/usr/bin/env python3
"""Host test of the Win32 loader, gate and DLLs: run the PE32 fixtures
through win32-harness and compare their output bytes and exit status.

The expected bytes are the ones Windows XP produced for the same files,
kept in subsystems/win32/fixtures/expected/ (docs/userland/WIN32.md,
"Fixtures"). The harness prints the full 32-bit status on standard error and
exits with its low byte. A failed load must also name its cause; 124 means it
left a mapping or a file behind. startup.exe runs twice on one registry file:
the second run reads back what the first wrote. ucrt.exe, built as Visual
Studio 2015 and later build programs over the Universal CRT, is held to what
Windows 10 printed for it (WIN32_WINFILE_ROADMAP.md, WF1): Windows XP cannot
run it. missingapiset.exe imports from an API set the loader's table does
not hold, and its load must fail naming it. window.exe plays its input
script (fixtures/window/input.txt); the client area it dumps must match the
golden image, which equals Windows XP's outside the text box
(docs/userland/WIN32.md, "Fixtures"). dialog.exe plays its own, and dumps
its window with a menu open and its Settings dialog. controls.exe plays
fixtures/controls/input.txt and dumps its window with a drop-down list and
a context menu open. "clip.exe put" and "clip.exe get" share one
--clipboard file: get reads what put left, as two programs do on Windows XP.
"clip.exe drop" plays fixtures/clip/drop.txt, two files dragged onto its
window; an input script cannot drag from another program on Windows XP, so
clip-drop.out is the harness's, checked by hand against what Windows
documents for WM_DROPFILES, not recorded there. richedit.exe drives SSW's
RichEdit control by messages, and "richedit.exe input" by
fixtures/richedit/input.txt, dumping the control with a selection; both
outputs are Windows XP's, from Microsoft's msftedit.dll. richformat.exe asks
the control about character and paragraph formats: byte for byte against
richformat-savanxp.out, the harness's own, which win32test holds winhost to;
that file is held against richformat.out, Windows XP's, through
win32_richformat_compare: equal but for the height of a bulleted line, which
XP takes from Symbol (docs/userland/WIN32.md, "RichEdit"). richstream.exe
streams text and RTF in and out of the control, and "richstream.exe corpus"
reads the RTF documents of fixtures/richstream/corpus/ (written by Windows
XP's control and WordPad, and by hand), copied next to it, writes each back
and reads that again; both outputs are Windows XP's. richfind.exe finds and
replaces text, asks the control's IRichEditOle and logs what the control
asks of an OLE callback; its output is Windows XP's. With the argument "ole"
both initialize OLE first, as WordPad does; their outputs are Windows XP's
too, and differ only in that first line. statusbar.exe drives
comctl32's status bar and writes its pixels outside the text, and
"statusbar.exe ink" where its texts land in Liberation Sans; both outputs are
Windows XP's. commctrl.exe drives comctl32's image lists, toolbars and
tooltips in Liberation Sans, their pixels included; its output is Windows XP
RTM's. propsheet.exe drives comctl32's tab control and a property sheet,
modeless and modal, with MFC's page layout; its output is Windows XP RTM's.
finddlg.exe drives comdlg32's Find and Replace dialogs by pointer and by
keyboard; its output is Windows XP RTM's.
fontdlg.exe drives comdlg32's Font dialog from its hook, in the Liberation
faces; its output is Windows XP RTM's.
ole.exe asks ole32 and oledlg what WordPad and MFC ask of them, and
shell.exe shell32 and msvcrt's calendar; their outputs are Windows XP RTM's.
filedlg.exe drives comdlg32's Open and Save As dialogs and GetFileTitleW
from the hook's child dialog, in a folder it makes and removes; its output
is Windows XP RTM's.
printdlg.exe drives comdlg32's PrintDlgW, PrintDlgExW and PageSetupDlgW with
no printer installed, answering the question to install one and the Print
sheet, and comctl32's up-down control; its output is Windows XP RTM's.
dcstate.exe checks a device context's origins, clipping, SaveDC and
DEFAULT_GUI_FONT on a memory bitmap. toolbar.exe and toolbar6.exe, the
second with a manifest asking for comctl32 6 as WordPad's does, write where
toolbar buttons and their images land. Their outputs are Windows XP RTM's.
mdi.exe exercises WF3 (MDI frame, MDICLIENT, three children, maximize/restore,
cascade/tile, Window menu, toolbar/status bar with MenuHelp and
GetEffectiveClientRect, multi-select/multi-column ListBox, and user32/gdi32
helpers); its output is Windows 10 22H2's. wf4.exe exercises WF4 (drive types,
free space, FindFirstFileExW, CompareFileTime, CopyFileExW/CopyFileW,
SetFileAttributesW, GetNumberFormatW, WritePrivateProfileStringW, RegOpenKeyW/
RegEnumKeyW, StrCpyNW and StrRChrW); its output is Windows 10 22H2's.

With --cards FOLDER it runs only cards.exe, with the user's own cards.dll
from FOLDER copied next to it in a temporary folder; without the file it
exits 77, skipped.

With --solitaire FOLDER it runs the user's own sol.exe and cards.dll from
FOLDER twice on one fresh registry, with the clock fixed so the first deal
is always the same, playing fixtures/solitaire/input-1.txt and input-2.txt
(docs/userland/WIN32.md, "Solitaire"). The registry after the first run must
equal expected/solitaire.reg, and each image the scripts dump must have the
SHA-256 expected/solitaire.sha256 lists: the images show Microsoft's card
art, so only their hashes are kept. Without the files it exits 77.

With --wordpad FOLDER it starts the user's own wordpad.exe from FOLDER, with
mfc42u.dll and mfc42loc.dll from FOLDER/system32 beside the subsystem's DLLs,
and plays fixtures/wordpad/input.txt (WIN32_WORDPAD_ROADMAP.md, WP9): every
menu's dialogs opened and closed, a document saved and opened again, and an
exit answering No to saving. Every import must resolve, nothing may fault,
the program must exit with status 0, the document must be saved and the
registry must hold WordPad's options and its recent file. Then it plays the
WP10 session, fixtures/wordpad/session-1.txt and session-2.txt, on the
registry fixtures/wordpad/session.reg and a clipboard holding what win32test's
partner copies: three lines typed with accents and formatted, a tab stop
dragged, a replace, text and RTF pasted, saved as RTF and as text, opened
again, a second start that restores the bars, and a third given the RTF as
Files opens it (session-3.txt). The text saved must equal
expected/wordpad-session.txt, the RTF must hold its formats, and each dump,
its text left out (tools/win32_wordpad_masks.py), must have the SHA-256
expected/wordpad.sha256 lists; when FOLDER/wp10/reference holds Windows XP's
dumps of the same session, each must equal its own outside text. Without the
files it exits 77.

"text.exe liberation" runs with every other fixture: byte for byte against
text-savanxp.out, the harness's own, which win32test holds winhost to inside
SavanXP; and against expected/text-liberation.out, Windows XP RTM's, through
win32_text_compare:
metrics, widths, enumeration and pictures equal, the ink counts within a few
pixels (docs/userland/WIN32.md, "Text"). With --text FOLDER it runs plain
text.exe with the user's own Windows XP fonts from FOLDER/fonts and compares
it with FOLDER/x.out, what XP printed for it, a pixel of slack per glyph;
without them it exits 77.
"""

import argparse
import gzip
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

import hashlib

import win32_richformat_compare
import win32_text_compare

STARTUP_ARGUMENTS = ["alpha", "two words", "3"]

# The clock sol.exe seeds its deal from (time() & 0x7fff), 2001-08-24 02:56 UTC.
SOLITAIRE_TIME = "998621760"

# (fixture, arguments, expected output file or None for no output, status,
#  a line standard error must hold, uses the registry, input script or None)
CASES = [
    ("hello.exe", [], "hello.out", 0x2A, None, False, None),
    ("exception.exe", [], "exception.out", 0, None, False, None),
    ("sehfail.exe", [], None, 0xE0421003, None, False, None),
    ("sehscope.exe", [], "sehscope.out", 0, None, False, None),
    ("cxxthrow.exe", [], "cxxthrow.out", 0, None, False, None),
    ("cxxfail.exe", [], None, 3, None, False, None),
    ("initorder.exe", [], "initorder.out", 0x7, None, False, None),
    ("missingdll.exe", [], None, 0xC0000135, "win32: missingdll.exe: missing DLL nosuch.dll", False, None),
    (
        "missingsym.exe",
        [],
        None,
        0xC0000139,
        "win32: missingsym.exe: kernel32.dll!MissingFunction is not exported",
        False,
        None,
    ),
    ("startup.exe", STARTUP_ARGUMENTS, "startup-1.out", 0x5, None, True, None),
    ("startup.exe", STARTUP_ARGUMENTS, "startup-2.out", 0x5, None, True, None),
    # WF1: a Visual Studio 2015 program over the Universal CRT; Windows 10's.
    ("ucrt.exe", STARTUP_ARGUMENTS, "ucrt.out", 0x9, None, False, None),
    (
        "missingapiset.exe",
        [],
        None,
        0xC0000135,
        "win32: missingapiset.exe: missing DLL api-ms-win-crt-nosuch-l1-1-0.dll",
        False,
        None,
    ),
    ("window.exe", [], "window.out", 0x3, None, False, "window/input.txt"),
    # The harness's own: the first close kept, the second one taken.
    ("window.exe", ["keep"], "window-keep.out", 0x3, None, False, "window/keep.txt"),
    ("resource.exe", [], "resource.out", 0x0, None, False, None),
    ("dialog.exe", [], "dialog.out", 0x5, None, False, "dialog/input.txt"),
    ("wstartup.exe", STARTUP_ARGUMENTS, "wstartup.out", 0x5, None, True, None),
    ("files.exe", [], "files.out", 0x0, None, False, None),
    ("memory.exe", [], "memory.out", 0x0, None, False, None),
    ("locale.exe", [], "locale.out", 0x0, None, False, None),
    ("threads.exe", [], "threads.out", 0x5, None, False, None),
    ("hooks.exe", [], "hooks.out", 0x0, None, False, None),
    ("controls.exe", [], "controls.out", 0x0, None, False, "controls/input.txt"),
    ("clip.exe", [], "clip.out", 0x0, None, False, None),
    ("clip.exe", ["put"], "clip-put.out", 0x0, None, False, None),
    ("clip.exe", ["get"], "clip-get.out", 0x0, None, False, None),
    ("clip.exe", ["drop"], "clip-drop.out", 0x0, None, False, "clip/drop.txt"),
    ("text.exe", ["liberation"], "text-savanxp.out", 0x0, None, False, None),
    ("richedit.exe", [], "richedit.out", 0x0, None, False, None),
    ("richedit.exe", ["input"], "richedit-input.out", 0x0, None, False, "richedit/input.txt"),
    ("richformat.exe", [], "richformat-savanxp.out", 0x0, None, False, None),
    ("richstream.exe", [], "richstream.out", 0x0, None, False, None),
    ("richfind.exe", [], "richfind.out", 0x0, None, False, None),
    ("richstream.exe", ["ole"], "richstream-ole.out", 0x0, None, False, None),
    ("richfind.exe", ["ole"], "richfind-ole.out", 0x0, None, False, None),
    ("statusbar.exe", [], "statusbar.out", 0x0, None, False, None),
    ("commctrl.exe", [], "commctrl.out", 0x0, None, False, None),
    ("propsheet.exe", [], "propsheet.out", 0x0, None, False, None),
    ("finddlg.exe", [], "finddlg.out", 0x0, None, False, None),
    ("fontdlg.exe", [], "fontdlg.out", 0x0, None, False, None),
    ("filedlg.exe", [], "filedlg.out", 0x0, None, False, None),
    ("dcstate.exe", [], "dcstate.out", 0x0, None, False, None),
    ("toolbar.exe", [], "toolbar.out", 0x0, None, False, None),
    ("toolbar6.exe", [], "toolbar6.out", 0x0, None, False, None),
    ("printdlg.exe", [], "printdlg.out", 0x0, None, False, None),
    ("ole.exe", [], "ole.out", 0x0, None, False, None),
    ("shell.exe", [], "shell.out", 0x0, None, False, None),
    ("statusbar.exe", ["ink"], "statusbar-ink.out", 0x0, None, False, None),
    # WF3: MDI frame, bars and helpers; Windows 10 22H2's.
    ("mdi.exe", [], "mdi.out", 0x0, None, False, None),
    # WF4: drives, files, numbers, ini, reg enum and shlwapi; Windows 10 22H2's.
    ("wf4.exe", [], "wf4.out", 0x0, None, True, None),
]

# The RTF corpus richstream.exe reads, in this order, from its own folder.
CORPUS = ["XPFMT.RTF", "XPMORE.RTF", "EDGE.RTF", "WP1.RTF"]

# The fixtures that leave the clipboard to the next run: they share one
# --clipboard file, as two programs share it on Windows XP.
CLIPBOARD_RUNS = {("clip.exe", "put"), ("clip.exe", "get")}

# The images an input script dumps, each with a golden NAME.ppm.gz.
DUMPS = {
    "window/input.txt": ["window"],
    "dialog/input.txt": ["dialog-menu", "dialog-settings"],
    "controls/input.txt": ["controls-dropdown", "controls-menu"],
    "richedit/input.txt": ["richedit-selection"],
}


def run_corpus(args, expected_dir):
    """richstream.exe corpus, next to the documents; returns the failures."""
    corpus = expected_dir.parent / "richstream" / "corpus"
    with tempfile.TemporaryDirectory() as scratch:
        folder = pathlib.Path(scratch)
        shutil.copy(f"{args.fixtures}/richstream.exe", folder / "richstream.exe")
        for name in CORPUS:
            shutil.copy(corpus / name, folder / name)
        command = [args.harness, "--dlls", args.system32, str(folder / "richstream.exe"), "corpus"] + CORPUS
        result = subprocess.run(command, capture_output=True, timeout=60, cwd=scratch)
    expected = (expected_dir / "richstream-corpus.out").read_bytes()
    label = "richstream.exe corpus -> richstream-corpus.out"
    if result.stdout != expected or result.returncode != 0:
        print(f"FAIL {label}: status {result.returncode}, stdout {result.stdout[:200]!r}...")
        return 1
    print(f"ok   {label}")
    return 0


def run_cards(args, expected_dir):
    folder = pathlib.Path(args.cards) if args.cards else None
    if folder is None or not (folder / "cards.dll").is_file():
        print("skipped: needs the user's cards.dll in SAVANXP_WIN32_FIXTURES")
        return 77
    with tempfile.TemporaryDirectory() as scratch:
        shutil.copyfile(pathlib.Path(args.fixtures) / "cards.exe", pathlib.Path(scratch) / "cards.exe")
        shutil.copyfile(folder / "cards.dll", pathlib.Path(scratch) / "cards.dll")
        result = subprocess.run([args.harness, "--dlls", args.system32, str(pathlib.Path(scratch) / "cards.exe")],
                                capture_output=True, timeout=120)
    want = (expected_dir / "cards.out").read_bytes()
    if result.stdout != want or result.returncode != 0:
        got = result.stdout.decode(errors="replace").splitlines()
        wanted = want.decode().splitlines()
        differ = [g for g, w in zip(got, wanted) if g != w]
        print(f"FAIL cards.exe: status {result.returncode}, {len(differ)} lines differ, first {differ[:3]!r}; "
              f"stderr {result.stderr.decode(errors='replace')!r}")
        return 1
    print("ok   cards.exe -> cards.out")
    return 0


def run_solitaire(args, expected_dir):
    folder = pathlib.Path(args.solitaire) if args.solitaire else None
    if folder is None or not all((folder / name).is_file() for name in ("sol.exe", "cards.dll")):
        print("skipped: needs the user's sol.exe and cards.dll in SAVANXP_WIN32_FIXTURES")
        return 77
    wanted = {}
    for line in (expected_dir / "solitaire.sha256").read_text().splitlines():
        digest, name = line.split()
        wanted[name] = digest
    problems = []
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        for name in ("sol.exe", "cards.dll"):
            shutil.copyfile(folder / name, scratch / name)
        registry = scratch / "hkcu.reg"
        for run in (1, 2):
            script = expected_dir.parent / f"solitaire/input-{run}.txt"
            result = subprocess.run([args.harness, "--dlls", args.system32, "--registry", str(registry),
                                     "--time", SOLITAIRE_TIME, "--input", str(script), str(scratch / "sol.exe")],
                                    capture_output=True, timeout=300, cwd=scratch)
            errors = result.stderr.decode(errors="replace").splitlines()
            if result.returncode != 0 or "win32: exit status 0x00000000" not in errors:
                problems.append(f"run {run}: status {result.returncode} {errors[-3:]!r}")
            if run == 1 and registry.read_bytes() != (expected_dir / "solitaire.reg").read_bytes():
                problems.append(f"the registry after run 1 is {registry.read_text()!r}")
        for name, digest in wanted.items():
            dump = scratch / name
            if not dump.exists():
                problems.append(f"{name} was not written")
            elif hashlib.sha256(dump.read_bytes()).hexdigest() != digest:
                kept = pathlib.Path.cwd() / f"win32-solitaire-{name}"
                kept.write_bytes(dump.read_bytes())
                problems.append(f"{name} differs; it is kept as {kept}")
    if problems:
        print("FAIL sol.exe: " + "; ".join(problems))
        return 1
    print(f"ok   sol.exe: {len(wanted)} images")
    return 0


def run_text(args, arguments, fonts, expected, widths, substitutes, label):
    """text.exe through the harness, compared with what Windows XP printed."""
    command = [args.harness, "--dlls", args.system32]
    for folder in fonts:
        command += ["--fonts", str(folder)]
    command += [f"{args.fixtures}/text.exe"] + arguments
    with tempfile.TemporaryDirectory() as scratch:
        result = subprocess.run(command, capture_output=True, timeout=60, cwd=scratch)
    errors = result.stderr.decode(errors="replace").splitlines()
    problems = []
    if result.returncode != 0 or "win32: exit status 0x00000000" not in errors:
        problems.append(f"status {result.returncode} {errors[-3:]!r}")
    problems += win32_text_compare.compare(expected.read_text(encoding="latin-1"),
                                           result.stdout.decode("latin-1"), widths=widths, substitutes=substitutes)
    if problems:
        print(f"FAIL {label}: " + "; ".join(problems[:10]))
        return 1
    print(f"ok   {label}")
    return 0


def run_text_xp(args):
    folder = pathlib.Path(args.text) if args.text else None
    if folder is None or not (folder / "x.out").is_file() or not list((folder / "fonts").glob("*.ttf")):
        print("skipped: needs Windows XP's x.out and the user's XP fonts in SAVANXP_WIN32_TEXT")
        return 77
    liberation = pathlib.Path(__file__).resolve().parents[2] / "assets/fonts/liberation"
    return run_text(args, [], [folder / "fonts", liberation], folder / "x.out", 1, False,
                    "text.exe with the XP fonts -> x.out")


def run_wordpad(args):
    """The user's WordPad through fixtures/wordpad/input.txt: every menu's
    dialogs, a document saved and opened again, and an exit answering No to
    saving (WIN32_WORDPAD_ROADMAP.md, WP9)."""
    folder = pathlib.Path(args.wordpad) if args.wordpad else None
    files = ["wordpad.exe", "system32/mfc42u.dll", "system32/mfc42loc.dll"]
    if folder is None or not all((folder / name).is_file() for name in files):
        print("skipped: needs the user's wordpad.exe and MFC in SAVANXP_WIN32_WORDPAD")
        return 77
    problems = []
    script = pathlib.Path(__file__).resolve().parents[2] / "subsystems/win32/fixtures/wordpad/input.txt"
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        (scratch / "app").mkdir()
        (scratch / "system32").mkdir()
        shutil.copyfile(folder / "wordpad.exe", scratch / "app/wordpad.exe")
        for dll in pathlib.Path(args.system32).glob("*.dll"):
            shutil.copyfile(dll, scratch / "system32" / dll.name)
        for name in ("mfc42u.dll", "mfc42loc.dll"):
            shutil.copyfile(folder / "system32" / name, scratch / "system32" / name)
        # The registry's folder is the profile, where Save As starts.
        result = subprocess.run([args.harness, "--dlls", str(scratch / "system32"), "--registry",
                                 str(scratch / "hkcu.reg"), "--input", str(script), str(scratch / "app/wordpad.exe")],
                                capture_output=True, timeout=300, cwd=scratch)
        errors = result.stderr.decode(errors="replace").splitlines()
        for line in errors:
            if "is not exported" in line or "missing DLL" in line or "guest fault" in line:
                problems.append(line)
        if result.returncode != 0 or "win32: exit status 0x00000000" not in errors:
            problems.append(f"status {result.returncode}, {errors[-3:]!r}: did not exit")
        document = scratch / "Documento.rtf"
        if not document.is_file() or b"Hola" not in document.read_bytes():
            problems.append("Documento.rtf was not saved with the text typed")
        registry = (scratch / "hkcu.reg").read_text(encoding="utf-8") if (scratch / "hkcu.reg").is_file() else ""
        if "Applets\\Wordpad\\Options]" not in registry or '"File1"' not in registry:
            problems.append("WordPad's options and recent file were not written to the registry")
    if problems:
        print("FAIL wordpad.exe: " + "; ".join(problems))
        return 1
    print("ok   wordpad.exe: every dialog, a document saved and opened, exit with No")
    return run_wordpad_session(args, folder)


# What win32test's partner program copies (tests/win32test.c): a text, then
# Rich Text with its text.
PARTNER_TEXT = "Texto copiado en SavanXP, con acentos: canci\u00f3n.".encode()
PARTNER_RTF = (b"{\\rtf1\\ansi\\ansicpg1252\\deff0{\\fonttbl{\\f0\\fswiss\\fcharset0 Arial;}}\\f0\\fs20 Texto con "
               b"\\b negrita\\b0  y \\i cursiva\\i0  desde SavanXP.\\par}")
PARTNER_RTF_TEXT = b"Texto con negrita y cursiva desde SavanXP."

# Words the RTF WordPad saves must hold: each line's formats and the pastes.
SESSION_RTF = (b"\\b\\f0\\fs20 Primera \\b0 fila", b"\\qc\\ul\\i Segunda fila", b"\\li1440\\tx2880\\tx3600",
               b"\\tab Tercera fila, a\\'f1o nuevo.\\par", b"canci\\'f3n", b"Texto con \\b negrita\\b0  y \\i cursiva")


def clipboard_file(entries):
    """The harness's clipboard file (harness.c): the count, then each format's
    name and data, both after their length."""
    out = struct.pack("<I", len(entries))
    for name, data in entries:
        out += struct.pack("<I", len(name)) + name + struct.pack("<I", len(data)) + data
    return out


def run_wordpad_session(args, folder):
    """The WP10 session (WIN32_WORDPAD_ROADMAP.md, WP10)."""
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "tools"))
    import win32_wordpad_masks as masks
    expected_dir = pathlib.Path(args.expected)
    here = expected_dir.parent / "wordpad"
    wanted = {}
    for line in (expected_dir / "wordpad.sha256").read_text().splitlines():
        digest, name = line.split()
        wanted[name] = digest
    reference = folder / "wp10" / "reference"
    problems = []
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        (scratch / "app").mkdir()
        (scratch / "system32").mkdir()
        shutil.copyfile(folder / "wordpad.exe", scratch / "app/wordpad.exe")
        for dll in pathlib.Path(args.system32).glob("*.dll"):
            shutil.copyfile(dll, scratch / "system32" / dll.name)
        for name in ("mfc42u.dll", "mfc42loc.dll"):
            shutil.copyfile(folder / "system32" / name, scratch / "system32" / name)
        shutil.copyfile(here / "session.reg", scratch / "hkcu.reg")
        text = clipboard_file([(b"text/plain;charset=utf-8", PARTNER_TEXT)])
        (scratch / "clip.bin").write_bytes(text)
        (scratch / "clip-text.bin").write_bytes(text)
        (scratch / "clip-rtf.bin").write_bytes(clipboard_file([(b"text/rtf", PARTNER_RTF),
                                                                (b"text/plain;charset=utf-8", PARTNER_RTF_TEXT)]))
        # The third start is given the document, as Files opens it: Z: is
        # the harness's root.
        document = "Z:" + str(scratch / "Sesion.rtf").replace("/", "\\")
        for run in (1, 2, 3):
            result = subprocess.run([args.harness, "--dlls", str(scratch / "system32"), "--registry",
                                     str(scratch / "hkcu.reg"), "--clipboard", str(scratch / "clip.bin"), "--input",
                                     str(here / f"session-{run}.txt"), str(scratch / "app/wordpad.exe")] +
                                    ([document] if run == 3 else []),
                                    capture_output=True, timeout=600, cwd=scratch)
            errors = result.stderr.decode(errors="replace").splitlines()
            if result.returncode != 0 or "win32: exit status 0x00000000" not in errors:
                problems.append(f"session run {run}: status {result.returncode}, {errors[-3:]!r}")
        copied = scratch / "clip-wordpad.bin"
        if not copied.is_file() or b"text/rtf" not in copied.read_bytes():
            problems.append("WordPad's copy did not reach the clipboard as RTF")
        saved = scratch / "Sesion.txt"
        if not saved.is_file() or saved.read_bytes() != (expected_dir / "wordpad-session.txt").read_bytes():
            problems.append("Sesion.txt differs from expected/wordpad-session.txt")
        rtf = (scratch / "Sesion.rtf").read_bytes() if (scratch / "Sesion.rtf").is_file() else b""
        for words in SESSION_RTF:
            if words not in rtf:
                problems.append(f"Sesion.rtf lacks {words!r}")
        registry = (scratch / "hkcu.reg").read_text(encoding="utf-8") if (scratch / "hkcu.reg").is_file() else ""
        for words in ('"BarState0"', '"File1"', "Wordpad\\RTF]", "Wordpad\\Text]"):
            if words not in registry:
                problems.append(f"the registry lacks {words}")
        for name, digest in wanted.items():
            dump = scratch / name
            if not dump.is_file():
                problems.append(f"{name} was not dumped")
                continue
            got = masks.digest(name, dump)
            if got != digest:
                problems.append(f"{name} outside text is {got}")
            if (reference / name).is_file():
                found = masks.differences(name, reference / name, dump)
                if found:
                    problems.append(f"{name}: {len(found)} pixels differ from Windows XP's outside text, {found[:4]}")
    if problems:
        print("FAIL wordpad.exe session: " + "; ".join(problems))
        return 1
    checked = "and Windows XP's" if reference.is_dir() else "(no Windows XP reference)"
    print(f"ok   wordpad.exe session: three runs, RTF and text saved, dumps equal outside text {checked}")
    return 0


WINFILE_X86_SHA256 = "996a1d1adee3497ac3dc29f2582029f2784fd4eeda39d90ad7c133038cd80205"
WINFILE_ZIP_MEMBER = "Winfile_v10.4.0.0/x86/Winfile.exe"


def run_winfile(args):
    """WF2: load the official x86 Winfile.exe v10.4.0.0 with every import
    resolved, run PE/SafeSEH/relocation checks, and run it in win32-harness
    both at its preferred base and relocated (0x00400000 occupied)."""
    raw = args.winfile if args.winfile else os.environ.get("SAVANXP_WIN32_WINFILE", "")
    folder = pathlib.Path(raw) if raw else None
    if folder is None or not folder.is_dir():
        print("skipped: needs Winfile_v10.4.0.0.zip or x86/Winfile.exe in SAVANXP_WIN32_WINFILE")
        return 77
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        exe = None
        for candidate in (folder / "x86" / "Winfile.exe", folder / "Winfile.exe"):
            if candidate.is_file():
                exe = scratch / "Winfile.exe"
                shutil.copyfile(candidate, exe)
                break
        if exe is None:
            archive = folder / "Winfile_v10.4.0.0.zip"
            if not archive.is_file():
                print("skipped: needs Winfile_v10.4.0.0.zip or x86/Winfile.exe in SAVANXP_WIN32_WINFILE")
                return 77
            with zipfile.ZipFile(archive) as zf:
                exe = scratch / "Winfile.exe"
                exe.write_bytes(zf.read(WINFILE_ZIP_MEMBER))
        digest = hashlib.sha256(exe.read_bytes()).hexdigest()
        if digest != WINFILE_X86_SHA256:
            print(f"FAIL winfile.exe: SHA-256 {digest}, expected {WINFILE_X86_SHA256}")
            return 1
        if args.pe_test:
            pe = subprocess.run([args.pe_test, "--winfile", str(exe)], capture_output=True, text=True, timeout=60)
            if pe.returncode != 0:
                print(f"FAIL winfile.exe PE check (status {pe.returncode}): {pe.stdout}{pe.stderr}")
                return 1
        problems = []
        script = scratch / "winfile-close.txt"
        script.write_text("wait 300\nclose\nwait 200\nkeydown 0x0d\nkeyup 0x0d\nwait 200\n", encoding="ascii")
        for label, extra in (("preferred base", []), ("relocated", ["--relocate"])):
            cmd = [args.harness, "--dlls", args.system32, "--input", str(script)] + extra + [str(exe)]
            result = subprocess.run(cmd, capture_output=True, timeout=60, cwd=scratch)
            errors = result.stderr.decode(errors="replace").splitlines()
            for line in errors:
                if ("missing DLL" in line or "is not exported" in line or "guest fault" in line or
                        ("ordinal " in line and "is only declared" not in line)):
                    problems.append(f"{label}: {line}")
            status_lines = [line for line in errors if line.startswith("win32: exit status 0x")]
            if result.returncode != 0 or not status_lines or status_lines[-1] != "win32: exit status 0x00000000":
                problems.append(f"{label}: expected clean exit 0 (got rc={result.returncode}, {errors[-5:]!r})")
            declared = []
            prefix = "win32: debug: "
            suffix = " is only declared"
            for line in errors:
                if line.startswith(prefix) and line.endswith(suffix):
                    declared.append(line[len(prefix):-len(suffix)])
            if "kernel32.dll!FindFirstChangeNotificationW" not in declared:
                problems.append(f"{label}: did not reach kernel32.dll!FindFirstChangeNotificationW (declared: {declared!r})")
            elif declared[0] != "kernel32.dll!FindFirstChangeNotificationW":
                problems.append(f"{label}: declared call before FindFirstChangeNotificationW: {declared[0]} (all: {declared!r})")
        if problems:
            print("FAIL winfile.exe: " + "; ".join(problems))
            return 1
        print("ok   winfile.exe (x86): PE/SafeSEH, preferred base and relocated run through WF4, exit 0, first declared FindFirstChangeNotificationW")
        return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--harness", required=True)
    parser.add_argument("--pe-test", help="path to savanxp-win32-pe-test for --winfile")
    parser.add_argument("--system32", required=True)
    parser.add_argument("--fixtures", required=True)
    parser.add_argument("--expected", required=True)
    parser.add_argument("--cards", help="the folder holding the user's cards.dll")
    parser.add_argument("--solitaire", help="the folder holding the user's sol.exe and cards.dll")
    parser.add_argument("--wordpad", help="the folder holding the user's wordpad.exe and system32/mfc42u.dll")
    parser.add_argument("--text", help="the folder holding XP's x.out and the user's XP fonts in fonts/")
    parser.add_argument("--winfile", help="the folder holding Winfile_v10.4.0.0.zip or x86/Winfile.exe")
    args = parser.parse_args()
    expected_dir = pathlib.Path(args.expected)
    if args.cards is not None:
        return run_cards(args, expected_dir)
    if args.solitaire is not None:
        return run_solitaire(args, expected_dir)
    if args.wordpad is not None:
        return run_wordpad(args)
    if args.text is not None:
        return run_text_xp(args)
    if args.winfile is not None:
        return run_winfile(args)

    failures = 0
    with tempfile.TemporaryDirectory() as scratch:
        registry = str(pathlib.Path(scratch) / "hkcu.reg")
        clipboard = str(pathlib.Path(scratch) / "clipboard")
        for name, arguments, expected_file, status, stderr_line, uses_registry, script in CASES:
            command = [args.harness, "--dlls", args.system32]
            if uses_registry:
                command += ["--registry", registry]
            if (name, arguments[0] if arguments else "") in CLIPBOARD_RUNS:
                command += ["--clipboard", clipboard]
            if script:
                command += ["--input", str(expected_dir.parent / script)]
            command += [f"{args.fixtures}/{name}"] + arguments
            result = subprocess.run(command, capture_output=True, timeout=30, cwd=scratch)
            stdout = (expected_dir / expected_file).read_bytes() if expected_file else b""
            errors = result.stderr.decode(errors="replace").splitlines()
            problems = []
            if result.stdout != stdout:
                problems.append(f"stdout {result.stdout!r}, expected {stdout!r}")
            status_line = f"win32: exit status 0x{status:08x}"
            if result.returncode != status & 0xFF or status_line not in errors:
                problems.append(f"status {result.returncode} {errors!r}, expected {status_line}")
            if stderr_line is not None and stderr_line not in errors:
                problems.append(f"stderr {errors!r} lacks {stderr_line!r}")
            for stem in DUMPS.get(script, []):
                dump = pathlib.Path(scratch) / f"{stem}.ppm"
                golden = gzip.decompress((expected_dir / f"{stem}.ppm.gz").read_bytes())
                if not dump.exists():
                    problems.append(f"{dump.name} was not written")
                elif dump.read_bytes() != golden:
                    kept = pathlib.Path.cwd() / f"win32-{stem}-actual.ppm"
                    kept.write_bytes(dump.read_bytes())
                    problems.append(f"{dump.name} differs from the golden image; it is kept as {kept}")
            label = f"{name} -> {expected_file}" if expected_file else name
            if problems:
                failures += 1
                print(f"FAIL {label}: " + "; ".join(problems))
            else:
                print(f"ok   {label}")
    failures += run_corpus(args, expected_dir)
    failures += run_text(args, ["liberation"], [], expected_dir / "text-liberation.out", 0, True,
                         "text.exe liberation -> text-liberation.out")
    problems = win32_richformat_compare.compare((expected_dir / "richformat.out").read_text(encoding="latin-1"),
                                                (expected_dir / "richformat-savanxp.out").read_text(encoding="latin-1"))
    if problems:
        failures += 1
        print("FAIL richformat-savanxp.out against richformat.out: " + "; ".join(problems[:5]))
    else:
        print("ok   richformat-savanxp.out against richformat.out")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
