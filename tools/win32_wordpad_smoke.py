#!/usr/bin/env python3
"""The host half of the win32-wordpad smoke scenario (tools/smoke_catalog.py).

At "WIN32 WORDPAD READY" the guest runs the user's own wordpad.exe under
windowd, on a registry holding only its window rectangle and with the
Spanish keyboard layout, while win32test plays the SavanXP program on the
other side of the clipboard. WordPad draws no marker, so its window is found
by the white line under its menu bar, the first row of 632 white pixels, 21
rows below the top of the menu bar (the harness's window, at that
rectangle). This plays fixtures/wordpad/session-1.txt into it; at
"WIN32 WORDPAD RUN 2" on the serial log, session-2.txt into the second
start; and at "WIN32 WORDPAD RUN 3", session-3.txt into the third, which
win32test gives Sesion.rtf as Files does (WIN32_WORDPAD_ROADMAP.md, WP10).
Each dump the scripts take, its text left out (tools/win32_wordpad_masks.py),
must have the SHA-256 expected/wordpad.sha256 lists, which the host test
holds equal to Windows XP's; the guest checks the documents saved and the
registry.
"""

from __future__ import annotations

import argparse
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from qmp_client import QmpClient  # noqa: E402
import win32_input  # noqa: E402
import win32_wordpad_masks  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
FIXTURES = ROOT / "subsystems/win32/fixtures"
ANCHOR = "255,255,255:632:-21"
LATER = {2: "WIN32 WORDPAD RUN 2", 3: "WIN32 WORDPAD RUN 3"}


def wait_for_serial(token: str, timeout: float) -> None:
    """Until the guest's serial log holds token."""
    log = Path(os.environ["SAVANXP_SMOKE_SERIAL_LOG"])
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if log.is_file() and token in log.read_text(errors="replace"):
            return
        time.sleep(0.5)
    raise TimeoutError(f"{token!r} did not reach the serial log")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args, _ = parser.parse_known_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    with QmpClient(args.socket, timeout=10.0) as qmp:
        screen = win32_input.Screen(qmp)
        for run in (1, 2, 3):
            if run in LATER:
                wait_for_serial(LATER[run], 300.0)
            x, y, width, height = win32_input.wait_for_anchor(screen, 180.0, ANCHOR)
            print(f"win32-wordpad: run {run}, window at {x},{y} on a {width}x{height} screen", flush=True)
            player = win32_input.Player(qmp, screen, (x, y), (width, height), (632, 454), args.out_dir,
                                        accents="es")
            player.play(FIXTURES / f"wordpad/session-{run}.txt")
    wrong = []
    for line in (FIXTURES / "expected/wordpad.sha256").read_text().splitlines():
        digest, name = line.split()
        dump = args.out_dir / name
        if not dump.is_file():
            wrong.append(f"{name} missing")
        elif win32_wordpad_masks.digest(name, dump) != digest:
            wrong.append(f"{name} differs outside text")
    if wrong:
        print("win32-wordpad: " + "; ".join(wrong), flush=True)
        return 1
    print("win32-wordpad: every dump equals the reference outside text", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
