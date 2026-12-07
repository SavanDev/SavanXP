#!/usr/bin/env python3
"""Exercise keyboard input and both exit paths in the actual xterm window."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import time

from PIL import Image

from linux_xclient_smoke import wait_serial
from qmp_client import QmpClient
from win32_input import Screen


def focus_terminal(qmp: QmpClient, screen: Screen) -> None:
    # The stock xterm has a large white canvas. Use pixels only to place focus;
    # the guest asserts command output and resource recovery independently.
    white = b"\xff\xff\xff" * 300
    deadline = time.monotonic() + 25
    while time.monotonic() < deadline:
        width, height, rgb = screen.grab()
        for y in range(36, height - 70, 6):
            row = rgb[y * width * 3:(y + 1) * width * 3]
            i = row.find(white)
            beneath = i + (y + 48) * width * 3
            if i >= 0 and not i % 3 and rgb[beneath:beneath + len(white)] == white:
                x = i // 3 + 150
                qmp.send_input([
                    {"type": "abs", "data": {"axis": "x", "value": x * 32767 // (width - 1)}},
                    {"type": "abs", "data": {"axis": "y", "value": (y + 48) * 32767 // (height - 1)}},
                ])
                for down in (True, False):
                    qmp.send_input([{"type": "btn", "data": {"button": "left", "down": down}}])
                return
        time.sleep(.15)
    raise AssertionError("xterm did not paint its terminal canvas")


def type_command(qmp: QmpClient, text: str) -> None:
    codes = {" ": "spc", "/": "slash", "-": "minus"}
    for key in text:
        if key == ">":
            qmp.chord("shift", "dot")
        else:
            qmp.tap(codes.get(key, key), hold=.035, pause=.055)
    qmp.tap("ret")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    log = Path(os.environ["SAVANXP_SMOKE_SERIAL_LOG"])
    args.out_dir.mkdir(parents=True, exist_ok=True)
    with QmpClient(args.socket, timeout=8) as qmp:
        screen = Screen(qmp)
        for cycle, marker in enumerate(("a", "b"), start=1):
            wait_serial(log, f"LINUX XTERM READY {cycle}", 22)
            focus_terminal(qmp, screen)
            type_command(qmp, f"/bin/busybox uname > /tmp/sx-xterm-{marker}")
            wait_serial(log, f"LINUX XTERM COMMAND {cycle}", 12)
            width, height, rgb = screen.grab()
            Image.frombytes("RGB", (width, height), rgb).save(args.out_dir / f"xterm-{cycle}.png")
            if cycle == 1:
                qmp.chord("ctrl", "d")
            else:
                qmp.chord("alt", "f4")
            wait_serial(log, f"LINUX XTERM CLEAN {cycle}", 15)
    print("linux-xterm: keyboard command, Ctrl+D and native close PASS", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
