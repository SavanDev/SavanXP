#!/usr/bin/env python3
"""The text in the WP10 session's dumps of the user's WordPad
(subsystems/win32/fixtures/wordpad/session.py), as rectangles to leave out of
a comparison (docs/userland/WIN32.md, "WordPad").

Outside text a dump of SavanXP's WordPad equals Windows XP's. Text is drawn
with other fonts (Liberation, and the Win32 UI's own strike), so it is left
out: the menu bar, the format bar's three combo boxes, the ruler's numbers,
the document, and the status bar's text with the panes MFC sizes to the
width of the strings it shows there. The pointer is moved over the document
before each dump, as Windows XP draws it into the screen.

    win32_wordpad_masks.py A.ppm B.ppm   # the pixels that differ outside text

A dump is 632x454, menu bar included. The document starts below the last
bar shown: the ruler, the format bar or, for a text document, the toolbar.
"""

from __future__ import annotations

import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import win32_input  # noqa: E402

WIDTH, HEIGHT = 632, 454

# The document's first row under each set of bars.
DOCUMENT_TOP = {"ruler": 109, "format": 82, "text": 52}

# Which bars each dump shows.
LAYOUT = {
    "01-start.ppm": "ruler",
    "02-typed.ppm": "ruler",
    "03-bars.ppm": "ruler",
    "06-tabs.ppm": "ruler",
    "08-pasted.ppm": "ruler",
    "09-text.ppm": "text",
    "10-reopened.ppm": "ruler",
    "11-noruler.ppm": "format",
    "12-second.ppm": "ruler",
    "13-ruler.ppm": "format",
    "14-opened.ppm": "format",
}

DUMPS = tuple(LAYOUT)


def masks(name: str) -> list[tuple[int, int, int, int]]:
    """The rectangles (x0, y0, x1, y1, ends excluded) of text in the dump
    called name."""
    layout = LAYOUT[name]
    rects = [(0, 0, WIDTH, 20)]  # the menu bar
    if layout in ("ruler", "format"):
        # The face, size and script combo boxes' text.
        rects += [(6, 58, 150, 76), (175, 58, 205, 76), (233, 58, 335, 76)]
    if layout == "ruler":
        # The numbers at each inch, 96 pixels apart from the ruler's zero.
        rects += [(16 + 96 * inch - 6, 84, 16 + 96 * inch + 6, 102) for inch in range(1, 7)]
    rects.append((2, DOCUMENT_TOP[layout], WIDTH - 2, 436))
    rects.append((0, 437, 616, HEIGHT))  # the status bar's text and panes
    return rects


def blanked(name: str, data: bytes) -> bytes:
    """The dump with its text set to black."""
    out = bytearray(data)
    for x0, y0, x1, y1 in masks(name):
        for y in range(y0, y1):
            out[(y * WIDTH + x0) * 3:(y * WIDTH + x1) * 3] = bytes((x1 - x0) * 3)
    return bytes(out)


def digest(name: str, path: Path) -> str:
    """The SHA-256 of a dump outside its text."""
    width, height, data = win32_input.read_ppm(path)
    if (width, height) != (WIDTH, HEIGHT):
        raise ValueError(f"{path} is {width}x{height}, not {WIDTH}x{HEIGHT}")
    return hashlib.sha256(blanked(name, data)).hexdigest()


def differences(name: str, a: Path, b: Path) -> list[tuple[int, int]]:
    """The pixels where two dumps differ outside text."""
    wa, ha, da = win32_input.read_ppm(a)
    wb, hb, db = win32_input.read_ppm(b)
    if (wa, ha) != (WIDTH, HEIGHT) or (wb, hb) != (WIDTH, HEIGHT):
        raise ValueError(f"{a} or {b} is not {WIDTH}x{HEIGHT}")
    da, db = blanked(name, da), blanked(name, db)
    return [(i // 3 % WIDTH, i // 3 // WIDTH) for i in range(0, len(da), 3) if da[i:i + 3] != db[i:i + 3]]


if __name__ == "__main__":
    first, second = Path(sys.argv[1]), Path(sys.argv[2])
    found = differences(first.name, first, second)
    print(f"{len(found)} pixels differ outside text", *found[:20])
    sys.exit(1 if found else 0)
