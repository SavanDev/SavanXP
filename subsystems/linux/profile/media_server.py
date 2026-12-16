#!/usr/bin/env python3
"""HTTPS media server for the yt-dlp profile trace (LINUX_YTDLP_PROFILE.md).

    media_server.py DIR PKI LOG   -> prints "good-port rogue-port"

good: leaf from the test root; rogue: a self-signed leaf the client does not
trust. Every request line and its headers go to LOG.
"""
import functools
import http.server
import ssl
import sys
import threading

directory, pki, log = sys.argv[1:4]
journal = open(log, "a", buffering=1)


class Handler(http.server.SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def handle_one_request(self):
        super().handle_one_request()
        if getattr(self, "requestline", ""):
            journal.write(f"{self.server.server_port} {self.requestline}\n")
            for key, value in (self.headers or {}).items():
                journal.write(f"    {key}: {value}\n")


def serve(cert, key):
    server = http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), functools.partial(Handler, directory=directory))
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(f"{pki}/{cert}", f"{pki}/{key}")
    server.socket = context.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server.server_port


good = serve("leaf.pem", "leaf.key")
rogue = serve("rogue.pem", "rogue.key")
print(good, rogue, flush=True)
threading.Event().wait()
