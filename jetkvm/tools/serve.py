#!/usr/bin/env python3
"""Static server for the JetKVM Mini web page, with the headers it needs:
cross-origin isolation (COOP/COEP, for QEMU's threads) and no caching.

usage: serve.py PORT DIR [BIND_ADDRESS]
"""
import functools
import sys
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer


class Handler(SimpleHTTPRequestHandler):
    extensions_map = {**SimpleHTTPRequestHandler.extensions_map,
                      ".wasm": "application/wasm", ".js": "text/javascript",
                      ".gz": "application/octet-stream"}

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()

    def log_message(self, *args):
        pass


port, root = int(sys.argv[1]), sys.argv[2]
bind = sys.argv[3] if len(sys.argv) > 3 else "127.0.0.1"
ThreadingHTTPServer((bind, port), functools.partial(Handler, directory=root)).serve_forever()
