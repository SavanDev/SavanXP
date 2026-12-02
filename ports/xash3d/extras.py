#!/usr/bin/env python3
"""Pack Xash3D's xash-extras checkout into extras.pk3.

The archive holds what upstream's 3rdparty/extras/wscript packs: every file
except scripts/, dotfiles and SVG sources (the PNGs rendered from them are
in the tree). It also leaves out what SavanXP may not or need not ship:
the touch controls (touch_default/ forbids redistribution; gfx/touch/ and
touch_presets/ belong to it) and logos/ (CC BY-NC-SA). The entries are
sorted and dated 1980-01-01, so the same checkout gives the same archive.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import zipfile

EXCLUDED_DIRS = ("scripts", "logos", "touch_default", "touch_presets", "gfx/touch")


def wanted(relative: Path) -> bool:
    text = relative.as_posix()
    if any(part.startswith(".") for part in relative.parts):
        return False
    if relative.suffix.lower() == ".svg":
        return False
    return not any(text == d or text.startswith(d + "/") for d in EXCLUDED_DIRS)


def pack(source: Path, output: Path) -> int:
    files = sorted(p for p in source.rglob("*") if p.is_file() and wanted(p.relative_to(source)))
    output.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as archive:
        for path in files:
            entry = zipfile.ZipInfo(path.relative_to(source).as_posix(), (1980, 1, 1, 0, 0, 0))
            entry.compress_type = zipfile.ZIP_DEFLATED
            entry.external_attr = 0o644 << 16
            archive.writestr(entry, path.read_bytes())
    return len(files)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="the xash-extras checkout")
    parser.add_argument("output", type=Path, help="the extras.pk3 to write")
    args = parser.parse_args()
    count = pack(args.source, args.output)
    print(f"xash3d: packed {count} files into {args.output.name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
