#!/usr/bin/env python3
"""Serve a known HTTP body and drive the unmodified Alpine wget, Python or yt-dlp in xterm."""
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
        if self.path != "/payload" or self.headers["Host"] != self.server.expected_host:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(BODY)))
        self.end_headers()
        self.wfile.write(BODY[:513])
        self.wfile.flush()
        time.sleep(.2)
        self.wfile.write(BODY[513:])


def https_commands(socket: Path, out_dir: Path, log: Path, port: int, python: bool, ytdlp: bool = False) -> None:
    label = "LINUX YTDLP" if ytdlp else "LINUX PYTHON HTTPS" if python else "LINUX WGET HTTPS"
    # yt-dlp: the untrusted server, then the clip's URL, then its page.
    cases = (("rogue", "clip.webm"), ("good", "clip.webm"), ("good", "clip.html")) if ytdlp else \
        (("rogue", "blob.sha256"), ("wrongname", "blob.sha256"), ("good", "blob.sha256"))
    with QmpClient(socket, timeout=8) as qmp:
        screen = Screen(qmp)
        for case, (name, path) in enumerate(cases, 1):
            wait_serial(log, f"{label} READY {case}", 25)
            focus_terminal(qmp, screen)
            base = "/tmp/sx-https"
            url = f"https://{name}.tls.savanxp:{port}/{path}"
            if ytdlp:
                # yt-dlp has no CA option; OpenSSL's SSL_CERT_FILE makes the
                # fixture's root the only trust anchor. The status goes last:
                # the guest test reads the others once it exists.
                base = "/tmp/sx-ytdlp"
                type_command(qmp, f"SSL_CERT_FILE=/etc/sslx-smoke-ca.pem yt-dlp --no-progress "
                             f"-o '{base}-{case}.%(ext)s' {url} >{base}-log-{case} 2>&1; r=$?; "
                             f"tail -n 2 {base}-log-{case}; sha256sum {base}-{case}.webm 2>/dev/null | "
                             f"cut -c1-64 >{base}-sum-{case}; echo $r >{base}-status-{case}")
            elif python:
                # The default context verifies the chain and the name; the
                # fixture's root is its only trust anchor.
                type_command(qmp, "python3 -c \"import ssl,urllib.request as u;"
                             "c=ssl.create_default_context(cafile='/etc/sslx-smoke-ca.pem');"
                             f"open('{base}-body-{case}','wb').write(u.urlopen('{url}',context=c,timeout=60).read())\" "
                             f"2>{base}-log-{case}; r=$?; /bin/busybox tail -n 1 {base}-log-{case}; "
                             f"echo $r >{base}-status-{case}")
            else:
                type_command(qmp, f"/usr/bin/wget --no-config --no-proxy -t 1 "
                             f"--ca-certificate=/etc/sslx-smoke-ca.pem -O {base}-body-{case} {url} "
                             f"2>{base}-log-{case}; r=$?; /bin/busybox cat {base}-log-{case}; echo $r >{base}-status-{case}")
            try:
                wait_serial(log, f"{label} CASE {case}", 590 if ytdlp else 280 if python else 35)
            finally:
                width, height, rgb = screen.grab()
                Image.frombytes("RGB", (width, height), rgb).save(out_dir / f"https-{case}.png")
            qmp.chord("ctrl", "d")
            wait_serial(log, f"{label} CLEAN {case}", 20)
    print(f"{label.lower()}: chain rejection, hostname rejection and verified download passed", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    log = Path(os.environ["SAVANXP_SMOKE_SERIAL_LOG"])
    args.out_dir.mkdir(parents=True, exist_ok=True)
    if tls_port := int(os.environ.get("SAVANXP_SMOKE_TLS_PORT", "0")):
        text = log.read_bytes()
        https_commands(args.socket, args.out_dir, log, tls_port, b"LINUX PYTHON HTTPS READY 1" in text,
                       b"LINUX YTDLP READY 1" in text)
        return 0
    with ThreadingHTTPServer(("127.0.0.1", 0), Fixture) as server:
        dns = b"LINUX WGET DNS READY 1" in log.read_bytes()
        label = "LINUX WGET DNS" if dns else "LINUX WGET"
        host = "wget.sslx.test" if dns else "10.0.2.2"
        server.expected_host = f"{host}:{server.server_port}"
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with QmpClient(args.socket, timeout=8) as qmp:
                screen = Screen(qmp)
                for cycle, marker in enumerate(("a",) if dns else ("a", "b"), 1):
                    wait_serial(log, f"{label} READY {cycle}", 25)
                    focus_terminal(qmp, screen)
                    if dns:
                        type_command(qmp, f"/bin/busybox wget -O /tmp/sx-wget-missing "
                                     f"http://missing.sslx.test:{server.server_port}/payload; "
                                     f"echo $? > /tmp/sx-wget-negative")
                        wait_serial(log, "LINUX WGET DNS NXDOMAIN", 20)
                    type_command(qmp, f"/bin/busybox wget -O /tmp/sx-wget-{marker} "
                                 f"http://{host}:{server.server_port}/payload; "
                                 f"echo $? > /tmp/sx-wget-status-{marker}")
                    try:
                        wait_serial(log, f"{label} BODY {cycle}", 30)
                    finally:
                        width, height, rgb = screen.grab()
                        Image.frombytes("RGB", (width, height), rgb).save(args.out_dir / f"wget-{cycle}.png")
                    qmp.chord("ctrl", "d")
                    wait_serial(log, f"{label} CLEAN {cycle}", 20)
        finally:
            server.shutdown()
            thread.join()
    print(f"{label}: HTTP body and terminal cleanup passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
