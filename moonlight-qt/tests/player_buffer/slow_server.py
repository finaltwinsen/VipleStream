#!/usr/bin/env python3
"""§VR-PLAYER-BUF：限速的檔案伺服器，扮演主機的 /viple/media/file（只聽 127.0.0.1）。

  python3 slow_server.py <資料夾> <埠> <速率表> [--tls 憑證 私鑰] [--rtt 毫秒] [--whole]

速率表：「秒:Mbps,秒:Mbps,…」，從第一個請求算起；只寫一個數字＝固定速率；0＝整個停住。例：20,10:0,25:20
跟主機一樣：HTTP Range、每次最多回 8 MB、回完就關連線。--rtt 在每個請求回應之前等這麼久（換一段的來回時間）。
--whole＝要多少回多少（一般的網站）。
"""
import http.server
import os
import ssl
import sys
import threading
import time

ROOT, PORT, RATES = sys.argv[1], int(sys.argv[2]), sys.argv[3]
TLS = sys.argv[sys.argv.index("--tls") + 1:sys.argv.index("--tls") + 3] if "--tls" in sys.argv else None
RTT = float(sys.argv[sys.argv.index("--rtt") + 1]) / 1000.0 if "--rtt" in sys.argv else 0.0
MAX_CHUNK = 1 << 40 if "--whole" in sys.argv else 8 * 1024 * 1024
TABLE = []
for part in RATES.split(","):
    at, _, mbps = part.rpartition(":")
    TABLE.append((float(at or 0), float(mbps) * 1e6 / 8))
lock = threading.Lock()
start = None
credit_at = 0.0


def rate_at(t):
    now = TABLE[0][1]
    for at, r in TABLE:
        if t >= at:
            now = r
    return now


def take(n):
    """所有連線共用同一條「線路」：排隊拿 n 個位元組的時間"""
    global credit_at
    while True:
        with lock:
            t = time.monotonic()
            r = rate_at(t - start)
            if r > 0:
                credit_at = max(credit_at, t - 0.02) + n / r
                wait = credit_at - t
                break
        time.sleep(0.05)
    if wait > 0:
        time.sleep(wait)


class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def do_GET(self):
        global start
        if start is None:
            start = time.monotonic()
        if RTT > 0:
            time.sleep(RTT)
        # /viple/media/file?root=0&path=<檔名> 或直接 /<檔名>
        name = self.path.split("path=")[-1] if "path=" in self.path else self.path.split("?")[0]
        p = os.path.join(ROOT, os.path.basename(name))
        if not os.path.isfile(p):
            self.send_error(404)
            return
        size = os.path.getsize(p)
        b, e = 0, size - 1
        rng = self.headers.get("Range", "")
        if rng.startswith("bytes="):
            s, _, t = rng[6:].partition("-")
            b = int(s or 0)
            e = int(t) if t else size - 1
        e = min(e, size - 1, b + MAX_CHUNK - 1)
        if b >= size:
            self.send_error(416)
            return
        self.send_response(206)
        self.send_header("Content-Range", "bytes %d-%d/%d" % (b, e, size))
        self.send_header("Content-Length", str(e - b + 1))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True
        with open(p, "rb") as f:
            f.seek(b)
            left = e - b + 1
            while left > 0:
                buf = f.read(min(16384, left))
                take(len(buf))
                try:
                    self.wfile.write(buf)
                except OSError:
                    return
                left -= len(buf)


class S(http.server.ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 64

    def get_request(self):
        sock, addr = super().get_request()
        sock.setsockopt(__import__("socket").SOL_SOCKET, __import__("socket").SO_SNDBUF, 65536)
        return sock, addr

    def handle_error(self, request, client_address):
        pass


srv = S(("127.0.0.1", PORT), H)
if TLS:
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(TLS[0], TLS[1])
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True, do_handshake_on_connect=False)
print("serving %s on %d (%s)" % (ROOT, PORT, RATES), flush=True)
srv.serve_forever()
