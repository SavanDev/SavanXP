#!/usr/bin/env python3
"""Write the toolbar strip commctrl.rc compiles into commctrl.exe.

One BITMAPINFOHEADER bitmap, 4-bit indexed color, 48x15: three 16x15 pictures, each a
solid field with a black one-pixel edge, so a button's bitmap index is
visible in its pixels. Classic XP toolbars expect a paletted strip.
Deterministic: the same bytes every build.
"""

import struct
import sys
from pathlib import Path

WIDTH = 48
HEIGHT = 15
PALETTE = [(0, 0, 0), (0, 0, 255), (0, 255, 0), (255, 0, 0)] + [(0, 0, 0)] * 12


def pixel(x, y):
    image = x // 16
    local_x = x % 16
    if local_x == 0 or y == 0 or local_x == 15 or y == HEIGHT - 1:
        return 0
    return image + 1


def main():
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(".")
    out.mkdir(parents=True, exist_ok=True)
    stride = ((WIDTH + 1) // 2 + 3) & ~3
    pixels = bytearray()
    for y in reversed(range(HEIGHT)):
        row = bytearray()
        for x in range(0, WIDTH, 2):
            row.append((pixel(x, y) << 4) | pixel(x + 1, y))
        row += bytes(stride - len(row))
        pixels += row
    header = struct.pack(
        "<IiiHHIIiiII",
        40,
        WIDTH,
        HEIGHT,
        1,
        4,
        0,
        len(pixels),
        2835,
        2835,
        0,
        0,
    )
    palette = b"".join(bytes((b, g, r, 0)) for r, g, b in PALETTE)
    offset = 14 + len(header) + len(palette)
    file_header = struct.pack("<2sIHHI", b"BM", offset + len(pixels), 0, 0, offset)
    (out / "strip.bmp").write_bytes(file_header + header + palette + bytes(pixels))


if __name__ == "__main__":
    main()
