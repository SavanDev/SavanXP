#!/usr/bin/env python3
"""Convert the pinned X.Org cursor BDF to top-down bit rows for x11d."""
import sys
from pathlib import Path

source = Path(sys.argv[1]).read_text(encoding="ascii")
glyphs = {}
for body in source.split("STARTCHAR ")[1:]:
    fields = body.splitlines()
    idx = int(next(line for line in fields if line.startswith("ENCODING ")).split()[-1])
    width, height, left, bottom = map(int, next(line for line in fields if line.startswith("BBX ")).split()[1:])
    advance = int(next(line for line in fields if line.startswith("DWIDTH ")).split()[1])
    rows = fields[fields.index("BITMAP") + 1:fields.index("ENDCHAR")]
    assert 0 < width <= 32 and 0 < height <= 32 and len(rows) == height and idx not in glyphs
    # BDF pads on the right to a byte boundary. Make bit 0 the left pixel.
    values = [int(f"{int(row, 16):0{4 * len(row)}b}"[:width][::-1], 2) for row in rows]
    glyphs[idx] = (width, height, left, bottom, advance, values)
assert sorted(glyphs) == list(range(154))
print("/* Generated from vendor/x11-cursor/cursor.bdf; see its COPYING. */")
print("static const struct cursor_glyph cursor_glyphs[] = {")
for idx, (w, h, x, y, advance, rows) in sorted(glyphs.items()):
    mask = ", ".join(f"0x{row:x}u" for row in rows)
    print(f"    [{idx}] = {{{w}, {h}, {x}, {y}, {advance}, {{{mask}}}}},")
print("};")
