#!/usr/bin/env python3
"""§VR-PLAYER-PIN 測試用的假主機：GET /viple/media/file，跟真的 server 一樣要用戶端憑證、每次最多回 8 MB 的 206。

用法：share_server.py <主機憑證名稱> <憑證資料夾> <影片> <輸出埠號的檔> [位址]
"""
import http.server
import os
import re
import ssl
import sys

NAME, CERTS, MEDIA, PORTFILE = sys.argv[1:5]
ADDR = sys.argv[5] if len(sys.argv) > 5 else "127.0.0.1"
CHUNK = 8 * 1024 * 1024
SIZE = os.path.getsize(MEDIA)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if not self.path.startswith("/viple/media/file"):
            self.send_error(404)
            return
        m = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", "bytes=0-"))
        start = int(m.group(1))
        end = min(int(m.group(2)) if m.group(2) else SIZE - 1, start + CHUNK - 1, SIZE - 1)
        self.send_response(206)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Range", f"bytes {start}-{end}/{SIZE}")
        self.send_header("Content-Length", str(end - start + 1))
        self.send_header("Connection", "close")
        self.end_headers()
        with open(MEDIA, "rb") as f:
            f.seek(start)
            left = end - start + 1
            while left > 0:
                data = f.read(min(65536, left))
                self.wfile.write(data)
                left -= len(data)
        print(f"served {start}-{end}", file=sys.stderr, flush=True)

    def log_message(self, *args):
        pass


class Server(http.server.ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        print("client went away:", sys.exc_info()[1], file=sys.stderr, flush=True)


ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(f"{CERTS}/{NAME}.crt", f"{CERTS}/{NAME}.key")
ctx.verify_mode = ssl.CERT_REQUIRED
ctx.load_verify_locations(f"{CERTS}/client.crt")
srv = Server((ADDR, 0), Handler)
srv.socket = ctx.wrap_socket(srv.socket, server_side=True, do_handshake_on_connect=False)
with open(PORTFILE + ".tmp", "w") as f:
    f.write(str(srv.server_address[1]))
os.replace(PORTFILE + ".tmp", PORTFILE)
srv.serve_forever()
