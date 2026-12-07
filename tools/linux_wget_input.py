#!/usr/bin/env python3
"""Serve a known HTTP body and drive the unmodified Alpine wget in xterm."""
from __future__ import annotations

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import threading
import time

from PIL import Image

from linux_xclient_smoke import wait_serial
from linux_xterm_input import focus_terminal, type_command
from qmp_client import QmpClient
from win32_input import Screen


BODY = bytes((i * 17 + 3) & 255 for i in range(3072))


class Fixture(BaseHTTPRequestHandler):
    def do_GET(self) -> None:
        if self.path != "/payload":
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(BODY)))
        self.end_headers()
        self.wfile.write(BODY[:513])
        self.wfile.flush()
        time.sleep(.2)
        self.wfile.write(BODY[513:])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    log = Path(os.environ["SAVANXP_SMOKE_SERIAL_LOG"])
    args.out_dir.mkdir(parents=True, exist_ok=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with QmpClient(args.socket, timeout=8) as qmp:
                screen = Screen(qmp)
                for cycle, marker in enumerate(("a", "b"), 1):
                    wait_serial(log, f"LINUX WGET READY {cycle}", 25)
                    focus_terminal(qmp, screen)
                    type_command(qmp, f"/bin/busybox wget -O /tmp/sx-wget-{marker} "
                                 f"http://10.0.2.2:{server.server_port}/payload; "
                                 f"echo $? > /tmp/sx-wget-status-{marker}")
                    try:
                        wait_serial(log, f"LINUX WGET BODY {cycle}", 30)
                    finally:
                        width, height, rgb = screen.grab()
                        Image.frombytes("RGB", (width, height), rgb).save(args.out_dir / f"wget-{cycle}.png")
                    qmp.chord("ctrl", "d")
                    wait_serial(log, f"LINUX WGET CLEAN {cycle}", 20)
        finally:
            server.shutdown()
            thread.join()
    print("linux-wget: both xterm downloads and exits passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
