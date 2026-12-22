#!/usr/bin/env python3
"""§RELAY-UDP-V2（每一側各自的收送金鑰＋序號）的測試：in-process relay，兩端都從 127.0.0.1 連，
所以「兩端同一個對外 IP」是每個案例的前提。

Run: python -I -X utf8 test_udp_side_token.py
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

if sys.platform == "win32":
    asyncio.set_event_loop_policy(asyncio.WindowsSelectorEventLoopPolicy())

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import relay_server as rs  # noqa: E402

WS_PORT = 49899
UDP_PORT = 49898
PSK = "test-psk-side-token"
HOST = "127.0.0.1"
RELAY_UDP = (HOST, UDP_PORT)
CAP = "udp-side-token-v2"
WINDOW = 2048

checks = 0
failures = []


def check(cond: bool, label: str):
    global checks
    checks += 1
    print(f"[{'OK' if cond else 'FAIL'}] {label}")
    if not cond:
        failures.append(label)


# --- 封包格式：照協定自己寫一份，不用 relay_server 的函式，兩邊寫錯才看得出來 ---

def build_v2(key: bytes, flow_id: int, seq: int, payload: bytes, version=2, reserved=0, src=47998, dst=47999) -> bytes:
    header = b"VQ" + struct.pack("!BBHHH", version, reserved, flow_id, src, dst) + struct.pack("!Q", seq)[2:]
    assert len(header) == 16
    return header + hmac.new(key, header + payload, hashlib.sha256).digest()[:16] + payload


def build_v1(token: bytes, flow_id: int, payload: bytes) -> bytes:
    header = b"VP" + struct.pack("!HHH", flow_id, 47998, 47999)
    return header + hmac.new(token, header + payload, hashlib.sha256).digest()[:16] + payload


def flip_bit(packet: bytes, offset: int) -> bytes:
    return packet[:offset] + bytes([packet[offset] ^ 1]) + packet[offset + 1:]


class UdpSock(asyncio.DatagramProtocol):
    """一個來源埠。換一個 UdpSock 就等於 NAT 換埠。"""

    def __init__(self):
        self.q = asyncio.Queue()

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, addr):
        self.q.put_nowait(data)

    @classmethod
    async def open(cls):
        _, proto = await asyncio.get_running_loop().create_datagram_endpoint(cls, local_addr=(HOST, 0))
        return proto

    def send(self, data: bytes):
        self.transport.sendto(data, RELAY_UDP)

    async def recv(self, timeout=1.0):
        try:
            return await asyncio.wait_for(self.q.get(), timeout)
        except asyncio.TimeoutError:
            return None

    def close(self):
        self.transport.close()


class Peer:
    """一條已註冊的 WS 連線。收到的文字、二進位訊框分開放。"""

    @classmethod
    async def connect(cls, role: str, caps=None):
        self = cls()
        self.uuid = str(uuidlib.uuid4())
        self.texts, self.bins = asyncio.Queue(), asyncio.Queue()
        self.r, self.w = await asyncio.open_connection(HOST, WS_PORT)
        key = base64.b64encode(os.urandom(16)).decode()
        self.w.write((f"GET / HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        await self.r.readuntil(b"\r\n\r\n")
        self.task = asyncio.ensure_future(self._reader())
        msg = {"type": "register", "uuid": self.uuid, "role": role,
               "psk_hash": hmac.new(PSK.encode(), self.uuid.encode(), hashlib.sha256).hexdigest()[:16]}
        if caps is not None:
            msg["caps"] = caps
        self.send_json(msg)
        reply = await self.text()
        assert reply and reply["type"] == "registered", reply
        return self

    async def _reader(self):
        try:
            while True:
                b = await self.r.readexactly(2)
                n = b[1] & 0x7F
                if n == 126:
                    n = struct.unpack("!H", await self.r.readexactly(2))[0]
                p = await self.r.readexactly(n)
                if b[0] & 0x0F == 0x1:
                    self.texts.put_nowait(json.loads(p.decode()))
                elif b[0] & 0x0F == 0x2:
                    self.bins.put_nowait(p)
        except (asyncio.IncompleteReadError, ConnectionError):
            pass

    def _send(self, opcode: int, payload: bytes):
        n, mask = len(payload), os.urandom(4)
        header = bytes([0x80 | opcode]) + (bytes([0x80 | n]) if n < 126 else b"\xfe" + struct.pack("!H", n))
        self.w.write(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def send_json(self, obj):
        self._send(0x1, json.dumps(obj).encode())

    def send(self, data: bytes):
        self._send(0x2, data)

    async def text(self, timeout=1.0):
        try:
            return await asyncio.wait_for(self.texts.get(), timeout)
        except asyncio.TimeoutError:
            return None

    async def recv(self, timeout=1.0):
        try:
            return await asyncio.wait_for(self.bins.get(), timeout)
        except asyncio.TimeoutError:
            return None

    async def stats(self, flow_id: int) -> dict:
        self.send_json({"type": "udp_tunnel_stats", "flow_ids": [flow_id]})
        return (await self.text())["flows"][0]

    async def close(self):
        self.w.close()
        await self.task


class Flow:
    """配置好的 flow：a、b 是配置訊息，ka／kb 是 (send, recv) 金鑰。"""

    @classmethod
    async def allocate(cls, pa: Peer, pb: Peer):
        self = cls()
        pa.send_json({"type": "udp_tunnel_allocate", "target_uuid": pb.uuid, "request_id": "rq"})
        self.a, self.b = await pa.text(), await pb.text()
        self.id = self.a["flow_id"]
        if self.a.get("proto") == 2:
            self.ka = (bytes.fromhex(self.a["send_token"]), bytes.fromhex(self.a["recv_token"]))
            self.kb = (bytes.fromhex(self.b["send_token"]), bytes.fromhex(self.b["recv_token"]))
        return self

    def from_a(self, seq, payload, **kw):
        return build_v2(self.ka[0], self.id, seq, payload, **kw)

    def from_b(self, seq, payload, **kw):
        return build_v2(self.kb[0], self.id, seq, payload, **kw)

    def at_a(self, seq, payload, **kw):
        """a 應該收到的位元組：標頭不變、用 a 的 recv 金鑰算 tag"""
        return build_v2(self.ka[1], self.id, seq, payload, **kw)

    def at_b(self, seq, payload, **kw):
        return build_v2(self.kb[1], self.id, seq, payload, **kw)


async def pin_udp(fl: Flow, pa: Peer, pb: Peer):
    """兩端各送 seq 1，讓 relay 知道兩端的 UDP 位址。b 還沒出現時，a 的第一包會先經 b 的 WS 送到。"""
    ua, ub = await UdpSock.open(), await UdpSock.open()
    ua.send(fl.from_a(1, b""))
    assert await pb.recv() == fl.at_b(1, b""), "first packet should reach b over its WebSocket"
    ub.send(fl.from_b(1, b""))
    assert await ua.recv() == fl.at_a(1, b"")
    return ua, ub


# --- 案例 ---

def case_window():
    w = rs.ReplayWindow()
    check(w.accept(1) is True and w.accept(1) is None, "window: first use accepted, repeat refused")
    check(w.accept(5) is True and w.accept(3) is False and w.accept(3) is None, "window: late packet accepted once")
    w = rs.ReplayWindow()
    w.accept(1), w.accept(5000)
    check(w.accept(5000 - WINDOW + 1) is False and w.accept(5000 - WINDOW) is None,
          f"window: exactly {WINDOW} sequence numbers wide")
    t0 = time.monotonic()
    check(w.accept(2 ** 48 - 1) is True and time.monotonic() - t0 < 0.1 and w.accept(5000) is None
          and w.bitmap == 1, "window: jump to the largest 48-bit sequence is cheap and clears the window")
    w = rs.ReplayWindow()
    order = [s for base in range(1, 6001, 100) for s in reversed(range(base, base + 100))]
    check(all(w.accept(s) is not None for s in order) and all(w.accept(s) is None for s in order[-1500:])
          and w.bitmap.bit_length() <= WINDOW, "window: reordered stream passes once, repeats do not")


async def case_allocate():
    pa, pb = await Peer.connect("client", [CAP, "something-new"]), await Peer.connect("server", [CAP])
    fl = await Flow.allocate(pa, pb)
    check(all(m["type"] == "udp_tunnel_allocated" and m["proto"] == 2 and "token" not in m
              and m["relay_udp_host"] == HOST and m["relay_udp_port"] == UDP_PORT for m in (fl.a, fl.b)),
          "both sides v2: allocated message has proto 2, the old fields and no shared token")
    check(fl.a["role"] == "a" and fl.b["role"] == "b" and fl.a["remote_uuid"] == pb.uuid
          and fl.b["remote_uuid"] == pa.uuid and fl.a["request_id"] == "rq" and "request_id" not in fl.b,
          "both sides v2: role, remote_uuid and request_id unchanged")
    check(len(set(fl.ka + fl.kb)) == 4 and all(len(k) == 16 for k in fl.ka + fl.kb),
          "both sides v2: four different 16-byte keys")
    fl2 = await Flow.allocate(pa, pb)
    check(fl2.id != fl.id and not set(fl.ka + fl.kb) & set(fl2.ka + fl2.kb), "a second flow gets new keys")
    await pa.close()
    await pb.close()


async def case_udp_udp():
    pa, pb = await Peer.connect("client", [CAP]), await Peer.connect("server", [CAP])
    fl = await Flow.allocate(pa, pb)
    # b 先送：同一個 IP 時 v1 會把它當成 a；v2 由金鑰決定
    ua, ub = await UdpSock.open(), await UdpSock.open()
    ub.send(fl.from_b(1, b"hello"))
    check(await pa.recv() == fl.at_a(1, b"hello"), "same IP, target sends first: it reaches the requester, not itself")
    ua.send(fl.from_a(1, b"A1"))
    check(await ub.recv() == fl.at_b(1, b"A1"), "UDP->UDP a->b: header kept, tag made with b's receive key")
    ub.send(fl.from_b(2, b"B2", src=5, dst=6))
    check(await ua.recv() == fl.at_a(2, b"B2", src=5, dst=6), "UDP->UDP b->a: header kept, tag made with a's receive key")

    biggest = b"z" * (2048 - 32)
    ua.send(fl.from_a(2, biggest))
    check(await ub.recv() == fl.at_b(2, biggest), "2048-byte packet passes")

    # 全部都要丟。每一包後面跟一包正常的：b 下一個收到的必須就是那一包
    good = fl.from_a(1000, b"payload")
    bad = {
        "key of the other side's receive hop": build_v2(fl.kb[1], fl.id, 1000, b"payload"),
        "own receive key": build_v2(fl.ka[1], fl.id, 1000, b"payload"),
        "random key": build_v2(os.urandom(16), fl.id, 1000, b"payload"),
        "bit flipped in src_port": flip_bit(good, 7),
        "bit flipped in seq": flip_bit(good, 15),
        "bit flipped in tag": flip_bit(good, 16),
        "bit flipped in last tag byte": flip_bit(good, 31),
        "bit flipped in payload": flip_bit(good, 32),
        "seq 0": fl.from_a(0, b"payload"),
        "reserved byte set": fl.from_a(1000, b"payload", reserved=1),
        "version 1": fl.from_a(1000, b"payload", version=1),
        "version 3": fl.from_a(1000, b"payload", version=3),
        "2049 bytes": fl.from_a(1000, biggest + b"z"),
        "header cut short": good[:31],
        "magic only": b"VQ",
        "unknown flow": build_v2(fl.ka[0], fl.id ^ 0x4000, 1000, b"payload"),
        "v1 packet with a zero token": build_v1(bytes(16), fl.id, b"payload"),
        "v1 packet with a's send key": build_v1(fl.ka[0], fl.id, b"payload"),
    }
    seq = 2
    for name, packet in bad.items():
        seq += 1
        marker = b"after " + name.encode()
        ua.send(packet)
        ua.send(fl.from_a(seq, marker))
        check(await ub.recv() == fl.at_b(seq, marker), f"dropped: {name}")
    ua.send(good)
    check(await ub.recv() == fl.at_b(1000, b"payload"), "rejected packets did not use up the sequence number")

    st = await pa.stats(fl.id)
    # 太短的兩個與不存在的 flow 算不到這條 flow 上
    check(st["proto"] == 2 and st["mode_label"] == "udp<->udp" and st["rejected"] == len(bad) - 3
          and st["replay_dropped_a"] == 0 and st["replay_dropped_b"] == 0,
          f"stats: proto 2, udp<->udp, rejected={st['rejected']}")
    for s in (ua, ub):
        s.close()
    await pa.close()
    await pb.close()


async def case_replay():
    pa, pb = await Peer.connect("client", [CAP]), await Peer.connect("server", [CAP])
    fl = await Flow.allocate(pa, pb)
    ua, ub = await pin_udp(fl, pa, pb)
    ua.send(fl.from_a(3000, b"x"))
    await ub.recv()
    for _ in range(3):
        ua.send(fl.from_a(3000, b"x"))
    ua.send(fl.from_a(3000 - WINDOW, b"too old"))
    ua.send(fl.from_a(3000 - WINDOW + 1, b"oldest ok"))
    check(await ub.recv() == fl.at_b(3000 - WINDOW + 1, b"oldest ok"),
          "replays and a packet older than the window dropped, the oldest one inside passes")
    pa.send(fl.from_a(3000, b"x"))  # 換 carrier 重送也一樣
    pa.send(fl.from_a(3001, b"next"))
    check(await ub.recv() == fl.at_b(3001, b"next"), "replay over the other carrier dropped (one window per side)")
    ub.send(fl.from_b(3000, b"b side"))
    check(await pa.recv() == fl.at_a(3000, b"b side"), "the other side's sequence numbers are independent")
    ub.send(fl.at_b(3001, b"next"))  # 把收到的封包原樣送回去
    ub.send(fl.from_b(3001, b"b again"))
    check(await pa.recv() == fl.at_a(3001, b"b again"), "a received packet cannot be sent back into the relay")
    st = await pa.stats(fl.id)
    check((st["replay_dropped_a"], st["replay_dropped_b"], st["rejected"]) == (5, 0, 1),
          f"stats: replay_dropped_a={st['replay_dropped_a']} b={st['replay_dropped_b']} rejected={st['rejected']}")
    for s in (ua, ub):
        s.close()
    await pa.close()
    await pb.close()
    return fl.id


async def case_nat_rebind():
    pa, pb = await Peer.connect("client", [CAP]), await Peer.connect("server", [CAP])
    fl = await Flow.allocate(pa, pb)
    ua, ub = await pin_udp(fl, pa, pb)
    ua2 = await UdpSock.open()
    ua2.send(fl.from_a(10, b"new port"))
    check(await ub.recv() == fl.at_b(10, b"new port"), "NAT rebind: packet from the new port accepted")
    ub.send(fl.from_b(2, b"r2"))
    check(await ua2.recv() == fl.at_a(2, b"r2") and ua.q.empty(), "NAT rebind: replies go to the new port only")
    ua.send(fl.from_a(9, b"late"))
    check(await ub.recv() == fl.at_b(9, b"late"), "late packet from the old port is still delivered")
    ub.send(fl.from_b(3, b"r3"))
    check(await ua2.recv() == fl.at_a(3, b"r3") and ua.q.empty(), "late packet does not pull the endpoint back")
    # 擷取到的封包從別的位址重送、偽造的封包：端點都不能動
    thief = await UdpSock.open()
    thief.send(fl.from_a(10, b"new port"))
    thief.send(build_v2(os.urandom(16), fl.id, 99, b"forged"))
    thief.send(build_v2(fl.kb[0], fl.id, 4, b"b moved"))  # 對照：真的有 b 的金鑰就換 b 的端點
    check(await ua2.recv() == fl.at_a(4, b"b moved"), "a packet with b's key counts as b whatever address it uses")
    ua2.send(fl.from_a(11, b"to b"))
    check(await thief.recv() == fl.at_b(11, b"to b") and ub.q.empty(), "both ends behind one IP rebind independently")
    check(ua.q.empty() and ua2.q.empty(), "replay or forgery from another address moved nothing")
    for s in (ua, ub, ua2, thief):
        s.close()
    await pa.close()
    await pb.close()


async def case_cross_carrier():
    pa, pb = await Peer.connect("client", [CAP]), await Peer.connect("server", [CAP])
    fl = await Flow.allocate(pa, pb)
    ua = await UdpSock.open()
    ua.send(fl.from_a(1, b"u1"))
    check(await pb.recv() == fl.at_b(1, b"u1"), "UDP->WS: b gets it over its WebSocket")
    pb.send(fl.from_b(1, b"w1"))
    check(await ua.recv() == fl.at_a(1, b"w1"), "WS->UDP: a gets it over UDP")
    st = await pa.stats(fl.id)
    check(st["mode_label"] == "udp<->ws", f"stats: mode {st['mode_label']}")
    pb.send(build_v2(fl.ka[0], fl.id, 2, b"as a"))  # WS 的 side 由 UUID 決定，拿 a 的金鑰也不行
    pb.send(fl.from_b(2, b"w2"))
    check(await ua.recv() == fl.at_a(2, b"w2"), "WS frame with the other side's key dropped")
    # 同一端換 carrier，序號接著用
    pa.send(fl.from_a(2, b"ws now"))
    check(await pb.recv() == fl.at_b(2, b"ws now"), "WS->WS after a switches carrier")
    pb.send(fl.from_b(3, b"w3"))
    check(await pa.recv() == fl.at_a(3, b"w3") and ua.q.empty(), "replies follow a to its WebSocket")
    ua.send(fl.from_a(3, b"udp again"))
    await pb.recv()
    pb.send(fl.from_b(4, b"w4"))
    check(await ua.recv() == fl.at_a(4, b"w4"), "and back to UDP")
    # 第三個已註冊的 peer：就算拿到金鑰，也不能從它的 WS 送進別人的 flow
    pc = await Peer.connect("client", [CAP])
    pc.send(fl.from_a(50, b"intruder"))
    await asyncio.sleep(0.1)
    ua.send(fl.from_a(50, b"mine"))
    check(await pb.recv() == fl.at_b(50, b"mine"), "a peer outside the flow cannot inject over its WebSocket")
    ua.close()
    for p in (pa, pb, pc):
        await p.close()


async def case_legacy():
    """一新一舊、宣告格式不對、兩端都舊：都走 v1，而且真的通。"""
    combos = [
        ("new client, old host", [CAP], None), ("old client, new host", None, [CAP]), ("both old", None, None),
        ("caps is a string", [CAP], CAP), ("caps is an object", [CAP], {CAP: True}),
        ("caps has a number in it", [CAP], [CAP, 1]), ("caps has a list in it", [CAP], [[CAP]]),
        ("only unknown caps", [CAP], ["udp-side-token-v3"]),
    ]
    for name, caps_a, caps_b in combos:
        pa, pb = await Peer.connect("client", caps_a), await Peer.connect("server", caps_b)
        fl = await Flow.allocate(pa, pb)
        v1 = all(len(m.get("token", "")) == 32 and not {"proto", "send_token", "recv_token"} & set(m)
                 for m in (fl.a, fl.b)) and fl.a["token"] == fl.b["token"]
        token = bytes.fromhex(fl.a["token"])
        ua, ub = await UdpSock.open(), await UdpSock.open()
        ua.send(build_v1(token, fl.id, b"1"))
        first = await pb.recv()
        ub.send(build_v1(token, fl.id, b"2"))
        back = await ua.recv()
        ua.send(build_v1(token, fl.id, b"3"))
        check(v1 and first == build_v1(token, fl.id, b"1") and back == build_v1(token, fl.id, b"2")
              and await ub.recv() == build_v1(token, fl.id, b"3"), f"v1 flow works unchanged: {name}")
        if name == "new client, old host":
            ua.send(build_v2(token, fl.id, 1, b"v2"))
            pa.send(build_v2(token, fl.id, 2, b"v2"))
            await asyncio.sleep(0.1)
            ua.send(build_v1(token, fl.id, b"4"))
            check(await ub.recv() == build_v1(token, fl.id, b"4") and pb.bins.empty(), "v1 flow drops VQ packets")
            st = await pa.stats(fl.id)
            check(st["proto"] == 1 and st["rejected"] == 2, "stats: proto 1, rejected=2")
        ua.close()
        ub.close()
        await pa.close()
        await pb.close()


async def run_test() -> int:
    rs.UDP_TUNNEL_PORT = UDP_PORT
    rs.UDP_TUNNEL_ADVERTISE_HOST = HOST
    log = io.StringIO()
    handler = logging.StreamHandler(log)
    rs.logger.addHandler(handler)
    rs.logger.setLevel(logging.DEBUG)
    rs.logger.propagate = False

    issued = []  # 發出去的所有金鑰與 UUID，最後確認都沒進 log
    original = Flow.allocate.__func__

    async def recording(cls, pa, pb):
        fl = await original(cls, pa, pb)
        issued.extend(m[k] for m in (fl.a, fl.b) for k in ("token", "send_token", "recv_token") if k in m)
        issued.extend((pa.uuid, pb.uuid))
        return fl
    Flow.allocate = classmethod(recording)

    server = asyncio.ensure_future(rs.run_server(HOST, WS_PORT, PSK, udp_port=UDP_PORT))
    await asyncio.sleep(0.3)
    try:
        case_window()
        await case_allocate()
        await case_udp_udp()
        replay_flow = await case_replay()
        await case_nat_rebind()
        await case_cross_carrier()
        v2_log = log.getvalue()
        await case_legacy()

        text = log.getvalue()
        check(issued and not any(s in text for s in issued), "log has no token and no full UUID")
        check(not any(HOST in line for line in v2_log.splitlines() if line.startswith("[TUN]")),
              "v2 tunnel log lines have no address")
        lines = [ln for ln in text.splitlines() if f"flow={replay_flow} replayed" in ln]
        check(len(lines) == 1, "first replay drop is logged, the following ones are throttled")
        check(not rs.registry.flows, "all flows released when the peers disconnect")
    finally:
        rs.logger.removeHandler(handler)
        server.cancel()
        try:
            await server
        except (asyncio.CancelledError, Exception):
            pass

    print(f"[DONE] {checks - len(failures)}/{checks} checks passed")
    for f in failures:
        print(f"  FAILED: {f}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(asyncio.wait_for(run_test(), 50)))
