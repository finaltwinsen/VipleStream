#!/usr/bin/env python3
"""§REVIEW-1213 relay 安全修正的回歸測試（H2 UUID 冒用、H3 log、H23 UDP 隧道兩端辨認、M3 資源與路由）。

Run: python -I -X utf8 test_relay_security.py
"""
import asyncio
import base64
import hashlib
import hmac
import io
import json
import logging
import os
import struct
import sys
import time
import uuid as uuidlib
from typing import Optional

if sys.platform == "win32":
    asyncio.set_event_loop_policy(asyncio.WindowsSelectorEventLoopPolicy())

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import relay_server as rs  # noqa: E402

WS_PORT = 39999
UDP_PORT = 39998
PSK = "test-psk-sec"
HOST = "127.0.0.1"
MAGIC = b"VP"

failures = []


def check(cond: bool, label: str):
    print(f"[{'OK' if cond else 'FAIL'}] {label}")
    if not cond:
        failures.append(label)


def psk_hash(uid: str) -> str:
    return hmac.new(PSK.encode(), uid.encode(), hashlib.sha256).hexdigest()[:16]


def build_datagram(token: bytes, flow_id: int, payload: bytes) -> bytes:
    hdr = MAGIC + struct.pack("!HHH", flow_id, 0, 0)
    return hdr + hmac.new(token, hdr + payload, hashlib.sha256).digest()[:16] + payload


class Ws:
    def __init__(self, r, w):
        self.r, self.w = r, w

    @classmethod
    async def connect(cls):
        r, w = await asyncio.open_connection(HOST, WS_PORT)
        key = base64.b64encode(os.urandom(16)).decode()
        w.write((f"GET / HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        await w.drain()
        while True:
            line = await r.readline()
            if line in (b"\r\n", b""):
                break
        return cls(r, w)

    async def send(self, obj, opcode=0x1):
        payload = json.dumps(obj).encode() if opcode == 0x1 else obj
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytes([0x80 | opcode])
        if n < 126:
            hdr += bytes([0x80 | n])
        else:
            hdr += bytes([0x80 | 126]) + struct.pack("!H", n)
        self.w.write(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))
        await self.w.drain()

    async def recv(self, timeout=1.0):
        """下一個訊框：('text', dict) / ('bin', bytes) / None（逾時或關閉）"""
        try:
            b = await asyncio.wait_for(self.r.readexactly(2), timeout)
            n = b[1] & 0x7F
            if n == 126:
                n = struct.unpack("!H", await self.r.readexactly(2))[0]
            elif n == 127:
                n = struct.unpack("!Q", await self.r.readexactly(8))[0]
            p = await self.r.readexactly(n)
        except (asyncio.TimeoutError, asyncio.IncompleteReadError, ConnectionError):
            return None
        op = b[0] & 0x0F
        if op == 0x1:
            return ("text", json.loads(p.decode()))
        if op == 0x2:
            return ("bin", p)
        if op == 0x8:
            return None
        return ("other", p)

    async def recv_text(self, timeout=1.0) -> Optional[dict]:
        end = time.monotonic() + timeout
        while True:
            left = end - time.monotonic()
            if left <= 0:
                return None
            f = await self.recv(left)
            if f is None:
                return None
            if f[0] == "text":
                return f[1]

    async def register(self, uid, role="client", **extra):
        msg = {"type": "register", "uuid": uid, "role": role, "psk_hash": psk_hash(uid)}
        msg.update(extra)
        await self.send(msg)
        return await self.recv_text()

    def close(self):
        self.w.close()


class UdpQ(asyncio.DatagramProtocol):
    def __init__(self):
        self.q = asyncio.Queue()

    def datagram_received(self, data, addr):
        self.q.put_nowait(data)


async def test_uuid_takeover():
    uid = str(uuidlib.uuid4())
    host = await Ws.connect()
    r1 = await host.register(uid, "server")
    check(r1 and r1.get("type") == "registered" and r1.get("resume_token"), "H2 first register ok + resume_token")

    thief = await Ws.connect()
    raw = await thief.register(uid, "server")
    check(raw is not None and raw.get("type") == "error", "H2 same UUID while online is refused")
    check("registered" not in json.dumps(raw), "H2 refusal text has no 'registered' (old hosts/clients substring-match)")
    check(rs.registry.peers[uid].writer is not None and await host_alive(host), "H2 original connection kept")

    # 帶正確 resume_token 的重連可以接手
    again = await Ws.connect()
    r2 = await again.register(uid, "server", resume_token=r1["resume_token"])
    check(r2 and r2.get("type") == "registered", "H2 reconnect with resume_token takes over")
    check(await host.recv(1.0) is None, "H2 old connection closed after takeover")

    # 舊連線半開（很久沒有訊框）時，不帶 token 也能接手
    rs.registry.peers[uid].last_seen = time.time() - rs.STALE_TAKEOVER_S - 5
    late = await Ws.connect()
    r3 = await late.register(uid, "server")
    check(r3 and r3.get("type") == "registered", "H2 stale connection can be replaced")
    for c in (thief, again, late):
        c.close()


async def host_alive(ws: Ws) -> bool:
    await ws.send({"type": "ping"})
    return (await ws.recv_text()) == {"type": "pong"}


async def test_lookup_requires_register():
    c = await Ws.connect()
    await c.send({"type": "lookup", "target_uuid": "x"})
    r = await c.recv_text()
    check(r and r.get("error") == "register first", "M3 lookup before register is refused")
    c.close()


async def test_proxy_and_tunnel_routing(log_buf: io.StringIO):
    a_uid, b_uid, c_uid = (str(uuidlib.uuid4()) for _ in range(3))
    a, b, c = await Ws.connect(), await Ws.connect(), await Ws.connect()
    await a.register(a_uid)
    await b.register(b_uid, "server")
    await c.register(c_uid)

    # C 偽造 B 的回應給 A：A 不可以收到
    await c.send({"type": "http_proxy_response", "request_id": "r1", "from_uuid": a_uid, "status": 200, "body": "evil"})
    check(await a.recv_text(0.5) is None, "M3 forged http_proxy_response is dropped")

    # 正常的請求／回應
    await a.send({"type": "http_proxy", "target_uuid": b_uid, "request_id": "r1", "method": "GET",
                  "path": "/launch?rikey=SECRETRIKEY0123&appid=1"})
    req = await b.recv_text()
    check(req and req.get("type") == "http_proxy_request" and req.get("from_uuid") == a_uid, "M3 proxy request reaches target")
    # C 搶先回應同一個 request_id：還是不行（不是被請求的目標）
    await c.send({"type": "http_proxy_response", "request_id": "r1", "from_uuid": a_uid, "status": 200, "body": "evil"})
    check(await a.recv_text(0.5) is None, "M3 response from a non-target peer is dropped")
    await b.send({"type": "http_proxy_response", "request_id": "r1", "from_uuid": a_uid, "status": 200, "body": "ok"})
    resp = await a.recv_text()
    check(resp and resp.get("body") == "ok", "M3 genuine response is routed back")
    await b.send({"type": "http_proxy_response", "request_id": "r1", "from_uuid": a_uid, "status": 200, "body": "dup"})
    check(await a.recv_text(0.5) is None, "M3 second response for the same request is dropped")

    # tcp_tunnel：沒開過隧道的 client 收不到 server→client 的資料
    await c.send({"type": "tcp_tunnel_data", "tunnel_id": "t1", "from_uuid": a_uid, "data": "ZXZpbA=="})
    check(await a.recv_text(0.5) is None, "M3 forged tcp_tunnel_data is dropped")
    await a.send({"type": "tcp_tunnel_open", "target_uuid": b_uid, "tunnel_id": "t1", "target_port": 48010})
    check((await b.recv_text() or {}).get("type") == "tcp_tunnel_open", "M3 tunnel open reaches server")
    await b.send({"type": "tcp_tunnel_data", "tunnel_id": "t1", "from_uuid": a_uid, "data": "b2s="})
    check((await a.recv_text() or {}).get("data") == "b2s=", "M3 server->client tunnel data after open")
    await c.send({"type": "tcp_tunnel_data", "tunnel_id": "t1", "from_uuid": a_uid, "data": "ZXZpbA=="})
    check(await a.recv_text(0.5) is None, "M3 third peer still cannot inject into the tunnel")

    logs = log_buf.getvalue()
    check("SECRETRIKEY0123" not in logs, "H3 rikey not logged")
    check(psk_hash(a_uid) not in logs and "b2s=" not in logs, "H3 psk_hash / tunnel data not logged")
    check(a_uid not in logs, "H3 full UUIDs not logged")
    for x in (a, b, c):
        x.close()


async def test_flow_cap():
    a_uid, b_uid = str(uuidlib.uuid4()), str(uuidlib.uuid4())
    a, b = await Ws.connect(), await Ws.connect()
    await a.register(a_uid)
    await b.register(b_uid, "server")
    errors = 0
    for _ in range(rs.MAX_FLOWS_PER_PEER + 2):
        await a.send({"type": "udp_tunnel_allocate", "target_uuid": b_uid})
        r = await a.recv_text()
        if r and r.get("type") == "udp_tunnel_error":
            errors += 1
    check(errors == 2, f"M3 per-peer flow cap ({rs.MAX_FLOWS_PER_PEER}) enforced")
    a.close()
    b.close()


async def test_udp_b_first_with_ip_hint():
    """H23：B 先送 UDP。兩端註冊時的 IP 不同時，B 要被認成 b（原本被當成 a，封包經 WS 繞回 B 自己），兩個方向都要通。"""
    loop = asyncio.get_running_loop()
    try:
        b_tr, b_q = await loop.create_datagram_endpoint(UdpQ, local_addr=("127.0.0.2", 0))
    except OSError:
        print("[SKIP] cannot bind 127.0.0.2 on this machine")
        return
    a_tr, a_q = await loop.create_datagram_endpoint(UdpQ, local_addr=(HOST, 0))
    a_uid, b_uid = str(uuidlib.uuid4()), str(uuidlib.uuid4())
    a, b = await Ws.connect(), await Ws.connect()
    await a.register(a_uid)
    await b.register(b_uid, "server")
    rs.registry.peers[a_uid].real_ip = "127.0.0.1"
    rs.registry.peers[b_uid].real_ip = "127.0.0.2"
    await a.send({"type": "udp_tunnel_allocate", "target_uuid": b_uid})
    alloc = await a.recv_text()
    await b.recv_text()
    fid, token = alloc["flow_id"], bytes.fromhex(alloc["token"])
    relay = (HOST, UDP_PORT)

    b_tr.sendto(build_datagram(token, fid, b"B-first"), relay)
    got = await a.recv(1.0)  # A 還沒送過 UDP → 經 A 的 WS 收到
    check(got is not None and got[0] == "bin" and got[1].endswith(b"B-first"), "H23 B-first datagram goes to A, not back to B")
    check(await b.recv(0.3) is None, "H23 B does not receive its own datagram")
    flow = rs.registry.flows[fid]
    check(flow.mode_b == "udp" and flow.mode_a == "ws", "H23 B pinned as side b")

    a_tr.sendto(build_datagram(token, fid, b"A-udp"), relay)
    d = await asyncio.wait_for(b_q.q.get(), 1.0)
    check(d.endswith(b"A-udp"), "H23 A(UDP) -> B(UDP)")
    b_tr.sendto(build_datagram(token, fid, b"B-udp"), relay)
    d = await asyncio.wait_for(a_q.q.get(), 1.0)
    check(d.endswith(b"B-udp"), "H23 B(UDP) -> A(UDP) after A replaced its auto WS pin")
    check(flow.mode_label == "udp<->udp", "H23 both sides on UDP")
    a_tr.close()
    b_tr.close()
    a.close()
    b.close()


def test_exposure_checks():
    check(rs.check_exposure("0.0.0.0", "", False, False, False) != [], "H2 open public relay refused by default")
    check(rs.check_exposure("0.0.0.0", "k", False, False, False) != [], "H2 public plaintext relay refused by default")
    check(rs.check_exposure("0.0.0.0", "k", True, False, False) == [], "H2 PSK + TLS accepted")
    check(rs.check_exposure("127.0.0.1", "k", False, False, False) == [], "H2 loopback behind TLS proxy accepted")
    check(rs.check_exposure("127.0.0.1", "", False, True, False) == [], "H2 --allow-open accepted")


async def main() -> int:
    log_buf = io.StringIO()
    handler = logging.StreamHandler(log_buf)
    logging.getLogger("relay").addHandler(handler)
    logging.getLogger("relay").setLevel(logging.DEBUG)

    rs.UDP_TUNNEL_PORT = UDP_PORT
    rs.UDP_TUNNEL_ADVERTISE_HOST = HOST
    server_task = asyncio.create_task(rs.run_server(HOST, WS_PORT, PSK, udp_port=UDP_PORT))
    await asyncio.sleep(0.3)
    try:
        test_exposure_checks()
        await test_uuid_takeover()
        await test_lookup_requires_register()
        await test_proxy_and_tunnel_routing(log_buf)
        await test_flow_cap()
        await test_udp_b_first_with_ip_hint()
    finally:
        await asyncio.sleep(0.2)
        server_task.cancel()
        try:
            await asyncio.wait_for(server_task, 3)
        except (asyncio.CancelledError, asyncio.TimeoutError, Exception):
            pass
    print(f"[DONE] {len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
