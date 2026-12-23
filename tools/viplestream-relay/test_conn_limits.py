#!/usr/bin/env python3
"""§REVIEW-1223 R9-L10／L11：未註冊連線的期限與數量上限、密鑰來源。

不開任何連接埠：handle_client 直接接記憶體裡的串流。
Run: python -I -X utf8 test_conn_limits.py
"""
import asyncio
import hashlib
import hmac
import json
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import relay_server as rs  # noqa: E402

PSK = "test-psk-limits"
failures = []


def check(cond: bool, label: str):
    print(f"[{'OK' if cond else 'FAIL'}] {label}")
    if not cond:
        failures.append(label)


class FakeTransport:
    def __init__(self, owner):
        self.owner = owner

    def abort(self):
        self.owner.closed = self.owner.aborted = True
        self.owner.stuck.set()
        if self.owner.reader is not None and not self.owner.reader.at_eof():
            self.owner.reader.feed_eof()


class FakeWriter:
    def __init__(self, ip: str, reader=None, blocked: bool = False):
        self.ip = ip
        self.reader = reader
        self.out = bytearray()
        self.closed = False
        self.aborted = False
        self.blocked = blocked        # True＝對方不讀，drain() 一直等到連線被關掉
        self.stuck = asyncio.Event()
        self.transport = FakeTransport(self)

    def get_extra_info(self, name, default=None):
        return (self.ip, 5555) if name == "peername" else default

    def write(self, data):
        self.out += data

    async def drain(self):
        if self.blocked and len(self.out) > 200:
            await self.stuck.wait()
            raise ConnectionResetError

    def close(self):
        self.closed = True

    def is_closing(self):
        return self.closed


def ws(obj=None, opcode=0x1) -> bytes:
    payload = json.dumps(obj).encode() if obj is not None else b""
    head = bytes([0x80 | opcode])
    head += bytes([0x80 | len(payload)]) if len(payload) < 126 else bytes([0x80 | 126]) + struct.pack("!H", len(payload))
    return head + b"\0\0\0\0" + payload  # 遮罩全 0＝內容不變


class Conn:
    def __init__(self, ip: str, forwarded: str = "", blocked: bool = False):
        self.r = asyncio.StreamReader()
        self.w = FakeWriter(ip, self.r, blocked)
        extra = f"CF-Connecting-IP: {forwarded}\r\n" if forwarded else ""
        self.r.feed_data(f"GET / HTTP/1.1\r\nSec-WebSocket-Key: eA==\r\n{extra}\r\n".encode())
        self.task = asyncio.ensure_future(rs.handle_client(self.r, self.w, PSK))

    def register(self, uid: str):
        digest = hmac.new(PSK.encode(), uid.encode(), hashlib.sha256).hexdigest()[:16]
        self.r.feed_data(ws({"type": "register", "uuid": uid, "role": "client", "psk_hash": digest}))

    async def close(self):
        if not self.w.aborted:
            self.r.feed_eof()
        await asyncio.wait_for(self.task, 2)


async def test_deadline():
    rs.REGISTER_DEADLINE_S = 0.4
    idle = Conn("203.0.113.1")
    good = Conn("203.0.113.1")
    good.register("limits-good")
    # 一直送 ping 也不可以延長期限
    for _ in range(8):
        await asyncio.sleep(0.1)
        if not idle.w.closed:
            idle.r.feed_data(ws(opcode=0x9))
    check(idle.w.closed, "a connection that only pings is closed at the register deadline")
    check(not good.w.closed and b'"registered"' in good.w.out, "a registered connection stays open past the deadline")
    await good.close()
    await idle.task
    check(idle.w.aborted, "an unregistered connection is really closed, not only asked to close")
    # 對方不讀：處理的迴圈停在送出，期限也要有效
    for name, frame in (("ping frames", ws(opcode=0x9)), ("JSON messages", ws({"type": "lookup"}))):
        full = Conn("203.0.113.1", blocked=True)
        full.r.feed_data(frame * 200)
        await asyncio.sleep(0.3)
        check(not full.w.closed, f"not closed before the deadline ({name})")
        await asyncio.sleep(0.4)
        check(full.w.aborted and full.task.done(), f"closed at the deadline while sending is stuck ({name})")
        if not full.task.done():
            full.task.cancel()
    rs.REGISTER_DEADLINE_S = 15.0


async def test_registered_close():
    rs.SEND_TIMEOUT_S = 0.3
    c = Conn("203.0.113.1")
    c.register("limits-close")
    await asyncio.sleep(0.05)
    await c.close()
    check(c.w.closed and not c.w.aborted, "a registered connection gets time to send its last message")
    await asyncio.sleep(0.4)
    check(c.w.aborted, "and is closed for good after that")
    # 已註冊、但對方不讀
    slow = Conn("203.0.113.1", blocked=True)
    slow.register("limits-slow")
    await asyncio.sleep(0.05)
    slow.r.feed_data(ws(opcode=0x9) * 200)
    await asyncio.sleep(0.8)
    check(slow.w.aborted and slow.task.done(), "a registered connection that never reads is closed")
    if not slow.task.done():
        slow.task.cancel()
    rs.SEND_TIMEOUT_S = 5.0


async def test_per_source():
    rs.limiter = rs.ConnLimiter(total=100, per_source=2)
    first = [Conn("203.0.113.2") for _ in range(2)]
    await asyncio.sleep(0.05)
    third = Conn("203.0.113.2")
    other = Conn("203.0.113.3")
    await asyncio.sleep(0.05)
    check(third.w.closed, "the third unregistered connection of one source is refused")
    check(not other.w.closed and not first[0].w.closed, "other sources and earlier connections are unaffected")
    first[0].register("limits-a")
    await asyncio.sleep(0.05)
    fourth = Conn("203.0.113.2")
    await asyncio.sleep(0.05)
    check(not fourth.w.closed, "registering frees the slot")
    # 反向代理後面：不套每來源上限，轉送的位址標頭也不拿來計數
    behind = [Conn("127.0.0.1", "198.51.100.7") for _ in range(3)]
    anonymous = [Conn("127.0.0.1") for _ in range(4)]
    await asyncio.sleep(0.05)
    check(not any(c.w.closed for c in behind), "behind a local proxy the forwarded address is not counted")
    check(not any(c.w.closed for c in anonymous), "a proxy that forwards no address is not treated as one source")
    for c in first + [third, other, fourth] + behind + anonymous:
        await c.close()
    check(rs.limiter.open == 0 and not rs.limiter.pending, "all counters return to zero")
    # 中繼不是自己接 TLS（代理在別台或在容器裡，來源不是 loopback）：run_server 把每來源上限關掉
    rs.limiter = rs.ConnLimiter(total=100, per_source=0)
    remote = [Conn("192.0.2.1") for _ in range(40)]
    await asyncio.sleep(0.05)
    check(not any(c.w.closed for c in remote), "with the per-source limit off, one address can hold many connections")
    for c in remote:
        await c.close()


async def test_total():
    rs.limiter = rs.ConnLimiter(total=3, per_source=10)
    held = [Conn(f"203.0.113.{10 + i}") for i in range(3)]
    await asyncio.sleep(0.05)
    extra = Conn("203.0.113.99")
    await asyncio.sleep(0.05)
    check(extra.w.closed and not extra.w.out, "connections over the total are refused before the handshake")
    await held[0].close()
    again = Conn("203.0.113.99")
    await asyncio.sleep(0.05)
    check(not again.w.closed, "a closed connection makes room")
    for c in held[1:] + [again]:
        await c.close()
    await extra.task
    check(extra.w.aborted, "a refused connection is closed at once")
    check(rs.limiter.open == 0, "the total returns to zero")
    check(16 <= rs.connection_cap() <= rs.MAX_CONNECTIONS, "the total follows the open-file limit")


def test_psk_sources():
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "psk")
        with open(path, "w", encoding="utf-8") as f:
            f.write("from-file\n")
        bom = os.path.join(d, "bom")
        with open(bom, "w", encoding="utf-8-sig") as f:
            f.write("from-file\n")
        check(rs.resolve_psk("", bom, False, {}) == "from-file", "a byte order mark is not part of the key")
        empty = os.path.join(d, "empty")
        open(empty, "w").close()
        env = {"RELAY_PSK": "from-env"}
        check(rs.resolve_psk("from-arg", path, False, env) == "from-arg", "--psk still works and wins")
        check(rs.resolve_psk("", path, False, env) == "from-file", "--psk-file is read without the newline")
        check(rs.resolve_psk("", "", False, env) == "from-env", "RELAY_PSK is the fallback")
        check(rs.resolve_psk("", "", True, env) == "", "--allow-open ignores the environment")
        check(rs.resolve_psk("", "", False, {}) == "", "no source means no key, which check_exposure refuses")
        for bad in (empty, os.path.join(d, "missing")):
            try:
                rs.resolve_psk("", bad, False, env)
                check(False, "an empty or missing PSK file is an error")
            except (OSError, ValueError):
                check(True, "an empty or missing PSK file is an error")


async def main() -> int:
    await test_deadline()
    await test_per_source()
    await test_total()
    await test_registered_close()
    test_psk_sources()
    print(f"[DONE] {len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
