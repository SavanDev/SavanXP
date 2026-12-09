#!/usr/bin/env python3
"""The host half of the win32-wordpad smoke scenario (tools/smoke_catalog.py).

At "WIN32 WORDPAD READY" the guest runs the user's own wordpad.exe under
windowd on a fresh registry. WordPad draws no marker, so its window is found
by the white line under its toolbar, the first row of 632 white pixels, 51
rows below the top of its menu bar (the harness's window, at the size
WordPad picks on a fresh registry). This plays fixtures/wordpad/input.txt
into it, as tests/host/win32_harness_test.py does in the harness
(WIN32_WORDPAD_ROADMAP.md, WP9). The guest checks the exit status, the
document saved and the registry; nothing here is compared with an image.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from qmp_client import QmpClient  # noqa: E402
import win32_input  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "subsystems/win32/fixtures/wordpad/input.txt"
ANCHOR = "255,255,255:632:-51"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args, _ = parser.parse_known_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    with QmpClient(args.socket, timeout=10.0) as qmp:
        screen = win32_input.Screen(qmp)
        x, y, width, height = win32_input.wait_for_anchor(screen, 180.0, ANCHOR)
        print(f"win32-wordpad: window at {x},{y} on a {width}x{height} screen", flush=True)
        player = win32_input.Player(qmp, screen, (x, y), (width, height), (632, 454), args.out_dir)
        player.play(SCRIPT)
    return 0


if __name__ == "__main__":
    sys.exit(main())
