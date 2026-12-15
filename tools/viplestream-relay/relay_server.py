#!/usr/bin/env python3
"""
VipleStream Signaling Relay Server
===================================
Lightweight WebSocket signaling server for NAT traversal.
Clients (Sunshine/Moonlight) register with their UUID and exchange STUN endpoints.

NO streaming data passes through this server — only signaling messages (< 1KB each).

Usage:
    python relay_server.py --psk mykey --tls cert.pem key.pem       # public relay (PSK + TLS)
    python relay_server.py --host 127.0.0.1 --psk mykey             # behind Cloudflare Tunnel / nginx (TLS upstream)
    python relay_server.py --host 127.0.0.1 --allow-open            # local testing only

§REVIEW-1213 H2：a relay reachable from other machines must run with --psk and with TLS (--tls, or bind to
loopback behind a TLS-terminating proxy). Without them anyone who knows a host's UUID can talk to the host.
--allow-open / --allow-plaintext turn the checks off explicitly.

Protocol:
    1. Client connects via WebSocket to ws://relay:9999/
    2. Sends REGISTER: {"type":"register","uuid":"...","role":"server|client","psk_hash":"..."}
    3. Server sends ENDPOINT_UPDATE: {"type":"endpoint","uuid":"...","stun_ip":"...","stun_port":N}
    4. Client sends LOOKUP: {"type":"lookup","target_uuid":"..."}
    5. Relay responds with target's last known endpoint (if registered)
    6. Both sides do hole-punching directly (no relay of actual data)

Requires: Python 3.7+ (uses asyncio). Optional: websockets (pip install websockets)
Falls back to built-in asyncio if websockets not available.
"""

import asyncio
import base64
import hashlib
import hmac
import ipaddress
import json
import os
import struct
import time
import argparse
import logging
import socket
import ssl
import sys
from typing import Dict, Optional, Set

logger = logging.getLogger("relay")

# §REVIEW-1213 H2：同一個 UUID 的舊連線超過這麼久沒有任何訊框，就讓新的註冊接手（host 每 25 秒送 ping）
STALE_TAKEOVER_S = 60.0
# §REVIEW-1213 M3：資源上限
MAX_FLOWS_PER_PEER = 8            # 每個 peer（以請求者計）同時存在的 UDP flow
MAX_PENDING_PROXY_PER_PEER = 32   # 每個請求者還沒收到回應的 http_proxy
PROXY_PENDING_TTL_S = 120.0       # 沒回應的 http_proxy 記錄保留多久
SEND_TIMEOUT_S = 5.0              # 轉送給別的 peer 時等它的 TCP 緩衝消化的上限
MAX_ID_LEN = 128                  # uuid／request_id 等字串欄位的長度上限

# ============================================================
# Registry: tracks connected peers and their endpoints
# ============================================================

class Peer:
    __slots__ = ("uuid", "role", "stun_ip", "stun_port", "nat_type",
                 "writer", "last_seen", "extra", "udp_flows", "resume_token", "real_ip")

    def __init__(self, uuid: str, role: str, writer, real_ip: str = ""):
        self.uuid = uuid
        self.role = role  # "server" or "client"
        self.stun_ip = ""
        self.stun_port = 0
        self.nat_type = "unknown"
        self.writer = writer
        self.last_seen = time.time()
        self.extra = {}
        self.udp_flows: Set[int] = set()  # flow_ids owned by this peer (for cleanup)
        # §REVIEW-1213 H2：註冊成功時發給這條連線的接手憑證。同一個 UUID 在線時，只有拿得出它的新連線
        # （同一個 host 斷線重連）才能接手；別人用同一個 UUID 註冊會被拒絕。
        self.resume_token = os.urandom(16).hex()
        # 對方的真實 IP（在 loopback 反向代理後面時取 CF-Connecting-IP／X-Forwarded-For）。UDP 隧道用來辨認是哪一端。
        self.real_ip = real_ip


class UdpFlow:
    """A relay-mediated tunnel between two peers.

    Each side can reach the relay via either direct UDP (fastest) or a WebSocket
    binary frame fallback (when UDP cannot reach the relay — e.g. ISP blocks
    inbound UDP). An endpoint is a tuple:
        ("udp", (ip, port))   — peer sent a valid datagram from this addr
        ("ws",  writer)       — peer used a WS binary frame, routed via this WS
    Endpoints are pinned on first-valid-arrival. Subsequent traffic from a
    pinned endpoint is forwarded to the other side's pinned endpoint (which
    may be a different mode — i.e. UDP↔WS cross-mode routing is supported).

    Stats track mode combination and byte counters for diagnostic UI.
    """
    __slots__ = ("flow_id", "peer_a_uuid", "peer_b_uuid",
                 "endpoint_a", "endpoint_b", "token", "auto_a", "auto_b",
                 "bin_sent", "bin_dropped",
                 "created_at", "last_active",
                 "bytes_a_to_b", "bytes_b_to_a",
                 "pkts_a_to_b", "pkts_b_to_a",
                 "rx_a", "rx_b", "fwd_err")

    def __init__(self, flow_id: int, peer_a_uuid: str, peer_b_uuid: str, token: bytes):
        self.flow_id = flow_id
        self.peer_a_uuid = peer_a_uuid
        self.peer_b_uuid = peer_b_uuid
        self.endpoint_a = None  # ("udp", addr) or ("ws", writer)
        self.endpoint_b = None
        # §REVIEW-1213 H23：endpoint 是 relay 自己推定的（對面還沒送過任何封包、先綁到它的 WS）。
        # 之後那一端真的從 UDP 送來、HMAC 正確時可以改綁。
        self.auto_a = False
        self.auto_b = False
        self.token = token  # 16-byte random, shared by both peers
        self.created_at = time.time()
        self.last_active = self.created_at
        self.bytes_a_to_b = 0
        self.bytes_b_to_a = 0
        self.pkts_a_to_b = 0
        self.pkts_b_to_a = 0
        self.bin_sent = 0      # WS binary frames successfully written
        self.bin_dropped = 0   # WS binary frames dropped due to backlog
        # §WS-LOSS-1214：每一段的封包數，用來分辨丟包發生在哪一段（送進 relay 的、轉出去的、轉送失敗的）
        self.rx_a = 0          # 從 a 收到、HMAC 正確的封包
        self.rx_b = 0
        self.fwd_err = 0       # UDP 轉送丟出例外

    @property
    def mode_a(self) -> str:
        return self.endpoint_a[0] if self.endpoint_a else "-"

    @property
    def mode_b(self) -> str:
        return self.endpoint_b[0] if self.endpoint_b else "-"

    @property
    def mode_label(self) -> str:
        return f"{self.mode_a}<->{self.mode_b}"

    def stats_dict(self) -> dict:
        return {
            "flow_id": self.flow_id,
            "peer_a": self.peer_a_uuid[:8] + "..",
            "peer_b": self.peer_b_uuid[:8] + "..",
            "mode_a": self.mode_a,
            "mode_b": self.mode_b,
            "mode_label": self.mode_label,
            "bytes_a_to_b": self.bytes_a_to_b,
            "bytes_b_to_a": self.bytes_b_to_a,
            "pkts_a_to_b": self.pkts_a_to_b,
            "pkts_b_to_a": self.pkts_b_to_a,
            "age_s": int(time.time() - self.created_at),
            "idle_s": int(time.time() - self.last_active),
        }


class Registry:
    def __init__(self):
        self.peers: Dict[str, Peer] = {}  # uuid -> Peer
        self.connections: Set = set()      # active writer set
        self.flows: Dict[int, UdpFlow] = {}  # flow_id -> UdpFlow
        self._next_flow_id = 1  # 0 reserved
        # §REVIEW-1213 M3：http_proxy 的回應只能由當初被請求的目標送回給請求者。
        # (requester_uuid, request_id) -> (target_uuid, 建立時間)
        self.pending_proxy: Dict[tuple, tuple] = {}
        # §REVIEW-1213 M3：tcp_tunnel 的 server→client 方向只能送給「先對它開過隧道」的 client。
        # (server_uuid, client_uuid) -> 最後使用時間
        self.tunnel_pairs: Dict[tuple, float] = {}

    def _drop_pairs(self, uuid: str):
        for key in [k for k in self.pending_proxy if k[0] == uuid or self.pending_proxy[k][0] == uuid]:
            del self.pending_proxy[key]
        for key in [k for k in self.tunnel_pairs if uuid in k]:
            del self.tunnel_pairs[key]

    def add_pending_proxy(self, requester: str, request_id: str, target: str) -> bool:
        now = time.time()
        for key in [k for k, v in self.pending_proxy.items() if now - v[1] > PROXY_PENDING_TTL_S]:
            del self.pending_proxy[key]
        if sum(1 for k in self.pending_proxy if k[0] == requester) >= MAX_PENDING_PROXY_PER_PEER:
            return False
        self.pending_proxy[(requester, request_id)] = (target, now)
        return True

    def take_pending_proxy(self, responder: str, requester: str, request_id: str) -> bool:
        entry = self.pending_proxy.get((requester, request_id))
        if not entry or entry[0] != responder:
            return False
        del self.pending_proxy[(requester, request_id)]
        return True

    def register(self, peer: Peer, resume_token: str = "") -> bool:
        """§REVIEW-1213 H2：同一個 UUID 已經在線就拒絕（原本直接關掉舊連線換新的：host 的 UUID 在精簡 /serverinfo 裡公開，
        任何人都能把 host 踢掉、改收它的 /launch）。例外：
          - 新連線帶了舊連線拿到的 resume_token（同一個 host 斷線重連，舊連線在 relay 上還沒逾時）；
          - 舊連線已經 STALE_TAKEOVER_S 秒沒有任何訊框（半開的 TCP；host 每 25 秒送一次 ping）。
        回傳 False＝拒絕。"""
        old = self.peers.get(peer.uuid)
        if old and old.writer != peer.writer:
            token_ok = bool(resume_token) and isinstance(resume_token, str) and \
                hmac.compare_digest(resume_token.encode(), old.resume_token.encode())
            stale = time.time() - old.last_seen > STALE_TAKEOVER_S
            if not token_ok and not stale:
                logger.warning(f"[REG] {peer.uuid[:8]}.. already online - new registration refused")
                return False
            logger.info(f"[REG] {peer.uuid[:8]}.. taken over by a new connection "
                        f"({'resume token' if token_ok else 'old connection stale'})")
            # 舊連線的 flow 屬於舊的 writer，一起收掉；舊連線的 finally 只會清 writer 對得上的項目
            for flow_id in list(old.udp_flows):
                self._close_flow(flow_id)
            self._drop_pairs(peer.uuid)
            try:
                old.writer.close()
            except Exception:
                pass
        self.peers[peer.uuid] = peer
        self.connections.add(peer.writer)
        logger.info(f"[REG] {peer.role} {peer.uuid[:8]}.. registered")
        return True

    def unregister(self, writer):
        self.connections.discard(writer)
        to_remove = [uuid for uuid, p in self.peers.items() if p.writer == writer]
        for uuid in to_remove:
            # Tear down any flows owned by this peer
            peer = self.peers[uuid]
            for flow_id in list(peer.udp_flows):
                self._close_flow(flow_id)
            self._drop_pairs(uuid)
            del self.peers[uuid]
            logger.info(f"[UNREG] {uuid[:8]}.. disconnected")

    def allocate_flow(self, peer_a_uuid: str, peer_b_uuid: str) -> UdpFlow:
        """Allocate a new UDP tunnel flow between two peers. Returns the flow."""
        # §REVIEW-1213 M3：已註冊的 peer 原本可以無限配置 flow，把 65535 個 flow_id 用完
        if sum(1 for f in self.flows.values() if f.peer_a_uuid == peer_a_uuid) >= MAX_FLOWS_PER_PEER:
            raise RuntimeError(f"too many UDP flows for this peer (max {MAX_FLOWS_PER_PEER})")
        # Find a free flow_id (wrap around, skip 0)
        for _ in range(65535):
            fid = self._next_flow_id
            self._next_flow_id = (self._next_flow_id + 1) & 0xFFFF
            if self._next_flow_id == 0:
                self._next_flow_id = 1
            if fid not in self.flows:
                break
        else:
            raise RuntimeError("No free UDP flow_id (65535 already in use)")

        token = os.urandom(16)
        flow = UdpFlow(fid, peer_a_uuid, peer_b_uuid, token)
        self.flows[fid] = flow
        for uuid in (peer_a_uuid, peer_b_uuid):
            p = self.peers.get(uuid)
            if p:
                p.udp_flows.add(fid)
        logger.info(f"[UDP-TUN] alloc flow={fid} {peer_a_uuid[:8]}..<->{peer_b_uuid[:8]}..")
        return flow

    def _close_flow(self, flow_id: int):
        flow = self.flows.pop(flow_id, None)
        if not flow:
            return
        for uuid in (flow.peer_a_uuid, flow.peer_b_uuid):
            p = self.peers.get(uuid)
            if p:
                p.udp_flows.discard(flow_id)
        logger.info(f"[UDP-TUN] closed flow={flow_id}")

    def close_flow(self, flow_id: int):
        self._close_flow(flow_id)

    def lookup(self, uuid: str) -> Optional[Peer]:
        return self.peers.get(uuid)

    def update_endpoint(self, uuid: str, stun_ip: str, stun_port: int, nat_type: str = ""):
        peer = self.peers.get(uuid)
        if peer:
            peer.stun_ip = stun_ip
            peer.stun_port = stun_port
            if nat_type:
                peer.nat_type = nat_type
            peer.last_seen = time.time()

    @property
    def stats(self):
        servers = sum(1 for p in self.peers.values() if p.role == "server")
        clients = sum(1 for p in self.peers.values() if p.role == "client")
        return {"servers": servers, "clients": clients, "total": len(self.peers)}


registry = Registry()

# ============================================================
# Authentication
# ============================================================

def verify_psk(psk: str, uuid: str, provided_hash: str) -> bool:
    """Verify PSK: client sends HMAC-SHA256(psk, uuid)[:16] as hex."""
    if not psk:
        return True  # No PSK configured = open relay
    expected = hmac.new(psk.encode(), uuid.encode(), hashlib.sha256).hexdigest()[:16]
    return hmac.compare_digest(expected, provided_hash)

# ============================================================
# Protocol handler (pure asyncio TCP + simple WebSocket frame)
# ============================================================

# Minimal WebSocket implementation (no external dependencies)
# Supports: text frames, ping/pong, close

# §REVIEW-1215 SV-R085：不修——這不是 RFC 6455 的 GUID（標準值結尾是 -C5AB0DC85B11），會驗 Sec-WebSocket-Accept 的
# 標準 client 握手會失敗。這是握手內容，改了要重新部署線上 relay 才生效，也沒有線上環境可驗；自家三個 client
# （server、Qt、Android）都因此不驗 Accept，要等 relay 換版後才能讓它們開始驗。
WS_MAGIC = b"258EAFA5-E914-47DA-95CA-5AB5AA86BE98"

def ws_accept_key(key: str) -> str:
    h = hashlib.sha1(key.encode() + WS_MAGIC).digest()
    return base64.b64encode(h).decode()

def _real_ip(peername, headers: dict) -> str:
    """§REVIEW-1213 H23：對方的真實 IP。只有連線本身來自 loopback（本機的 TLS 反向代理，例如 cloudflared、nginx）時
    才信代理加的標頭。"""
    ip = peername[0] if isinstance(peername, tuple) and peername else ""
    try:
        is_loop = ipaddress.ip_address(ip).is_loopback
    except ValueError:
        is_loop = False
    if is_loop:
        # §REVIEW-1215 R085：不修——X-Forwarded-For 取第一段：前面的代理若是「附加」而不是「覆寫」，第一段是 client 自己
        # 填的。影響只到 UDP 隧道判斷哪一端（封包仍要過 flow token 的 HMAC）；要不要改取最後一段，得看實際部署的
        # 反向代理怎麼設，這裡看不到。走 cloudflared 時用的是 CF-Connecting-IP，不受影響。
        fwd = headers.get("cf-connecting-ip") or headers.get("x-forwarded-for", "").split(",")[0]
        fwd = fwd.strip()
        try:
            ipaddress.ip_address(fwd)
            return fwd
        except ValueError:
            pass
    return ip


async def ws_handshake(reader, writer) -> Optional[dict]:
    """Perform WebSocket upgrade handshake. Returns the request headers, or None on failure."""
    data = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), timeout=10)
    headers = {}
    # §REVIEW-1213 M3：原本 data.decode() 遇到非 UTF-8 的位元組會丟例外，這個例外在 handle_client 的 try/finally 之外
    for line in data.decode("latin-1").split("\r\n"):
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()

    ws_key = headers.get("sec-websocket-key", "")
    if not ws_key:
        return None

    accept = ws_accept_key(ws_key)
    response = (
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Accept: {accept}\r\n"
        "\r\n"
    )
    writer.write(response.encode())
    await writer.drain()
    return headers

MAX_FRAME_BYTES = 1024 * 1024


def _unmask(payload: bytes, mask: bytes) -> bytes:
    """§REVIEW-1213：原本逐位元組在 Python 裡 XOR（隧道熱路徑，20 Mbps 約每秒 250 萬次迴圈），改成整段大整數 XOR。"""
    n = len(payload)
    if n == 0:
        return payload
    key = (mask * ((n + 3) // 4))[:n]
    return (int.from_bytes(payload, "big") ^ int.from_bytes(key, "big")).to_bytes(n, "big")


async def ws_recv_frame(reader) -> Optional[tuple]:
    """Read one WebSocket frame. Returns (opcode, payload_bytes) or None.

    Handled opcodes (payload meaning varies):
        0x1 Text   — payload is UTF-8 bytes
        0x2 Binary — payload is raw bytes
        0x8 Close  — returns None (end of stream)
        0x9 Ping   — handled here, returns (0x9, b"") for caller to pong
        0xA Pong   — ignored (caller sees 0xA, can no-op)
    """
    try:
        b0 = await reader.readexactly(2)
    except (asyncio.IncompleteReadError, ConnectionError):
        return None

    opcode = b0[0] & 0x0F
    masked = bool(b0[1] & 0x80)
    length = b0[1] & 0x7F

    if length == 126:
        length = struct.unpack("!H", await reader.readexactly(2))[0]
    elif length == 127:
        length = struct.unpack("!Q", await reader.readexactly(8))[0]

    # §REVIEW-1207：長度原本完全信任對方（最多 2^64），還沒 register 的連線就能讓 relay 讀進並逐 byte 解遮罩
    # 幾百 MB。訊號是小 JSON、tunnel 是 MTU 大小的資料報，超過上限就斷線。
    if length > MAX_FRAME_BYTES:
        logger.warning(f"[WS] frame too large ({length} bytes) - closing")
        return None

    if masked:
        mask = await reader.readexactly(4)
    else:
        mask = None

    payload = await reader.readexactly(length)

    if masked and mask:
        payload = _unmask(payload, mask)

    if opcode == 0x8:  # Close
        return None
    return (opcode, payload)


# Backward-compat: ws_recv returns str for text frames, "__PING__" for ping,
# None on close/unsupported. Used by existing JSON-signaling callers.
async def ws_recv(reader) -> Optional[str]:
    frame = await ws_recv_frame(reader)
    if frame is None:
        return None
    opcode, payload = frame
    if opcode == 0x9:  # Ping
        return "__PING__"
    if opcode == 0x1:  # Text
        return payload.decode("utf-8", errors="replace")
    # Binary / Pong / other → caller of this legacy helper ignores it
    return None

def ws_frame(data: str) -> bytes:
    """Encode a WebSocket text frame (server→client, unmasked)."""
    payload = data.encode("utf-8")
    frame = bytearray()
    frame.append(0x81)  # FIN + text opcode
    length = len(payload)
    if length < 126:
        frame.append(length)
    elif length < 65536:
        frame.append(126)
        frame.extend(struct.pack("!H", length))
    else:
        frame.append(127)
        frame.extend(struct.pack("!Q", length))
    frame.extend(payload)
    return bytes(frame)

def ws_pong() -> bytes:
    return bytes([0x8A, 0x00])  # FIN + pong, no payload

async def ws_send(writer, data: str):
    writer.write(ws_frame(data))
    # §REVIEW-1213（R085 medium）：轉送給別的 peer 時，對方不讀就會一直卡在 drain()，送件者整個迴圈跟著停。
    # 等太久就把那條連線關掉（它的 handler 會收尾）。
    try:
        await asyncio.wait_for(writer.drain(), timeout=SEND_TIMEOUT_S)
    except asyncio.TimeoutError:
        logger.warning("[SEND] peer not reading - closing its connection")
        try:
            writer.close()
        except Exception:
            pass
        raise ConnectionError("peer send timeout")


def ws_frame_binary(data: bytes) -> bytes:
    """Encode a WebSocket binary frame (server→client, unmasked)."""
    frame = bytearray()
    frame.append(0x82)  # FIN + binary opcode
    length = len(data)
    if length < 126:
        frame.append(length)
    elif length < 65536:
        frame.append(126)
        frame.extend(struct.pack("!H", length))
    else:
        frame.append(127)
        frame.extend(struct.pack("!Q", length))
    frame.extend(data)
    return bytes(frame)


async def ws_send_binary(writer, data: bytes):
    """Send a WebSocket binary frame carrying a tunnel datagram."""
    writer.write(ws_frame_binary(data))
    await writer.drain()

# ============================================================
# Client handler
# ============================================================

def _short(uuid) -> str:
    """log 只記 UUID 前 8 碼。"""
    return (uuid[:8] + "..") if isinstance(uuid, str) and uuid else "?"


def _path_only(path) -> str:
    """§REVIEW-1213 H3：/launch 的 query 帶 rikey（串流金鑰），log 只記 ? 之前。"""
    if not isinstance(path, str):
        return "?"
    return path.split("?", 1)[0][:64]


# §REVIEW-1215 R085：不修——這裡不濾控制字元，type／uuid／nat_type 帶換行時可以在 log 多出假的一行。在這裡擋會改變
# 對既有欄位的驗證（已部署的 client 送什麼要逐一確認）；log 只給維運看，判讀時以每行開頭的時間戳為準。
def _str_field(data: dict, key: str, default: str = "") -> str:
    """§REVIEW-1213（R085 low）：欄位型別不對（數字、清單…）原本會丟例外把整條連線斷掉；一律當成沒給。"""
    v = data.get(key, default)
    if not isinstance(v, str) or len(v) > MAX_ID_LEN:
        return default
    return v


async def _forward(writer, text: str) -> bool:
    """轉送給別的 peer。對方的連線有問題只影響它自己，不能讓送件者這條連線跟著斷。"""
    try:
        await ws_send(writer, text)
        return True
    except Exception as e:
        logger.warning(f"[FWD] forward failed: {type(e).__name__}")
        return False


async def handle_client(reader, writer, psk: str):
    addr = writer.get_extra_info("peername")
    logger.info(f"[CONN] New connection from {addr}")

    peer_uuid = None
    try:
        # Disable Nagle. The tunneled WS carrier ships per-packet RTP
        # through this connection; batching inflates latency by hundreds
        # of ms. Has to happen before the handshake so the first binary
        # frames aren't stuck.
        sock = writer.get_extra_info("socket")
        if sock is not None:
            try:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError as e:
                logger.debug(f"[CONN] {addr} TCP_NODELAY set failed: {e}")

        # §REVIEW-1213 M3：握手放進 try/finally。原本握手失敗或逾時（例外在 try 之外）連線不會被關，
        # 未驗證的連線可以一直累積 socket。
        headers = await ws_handshake(reader, writer)
        if headers is None:
            logger.warning(f"[CONN] {addr} WebSocket handshake failed")
            return
        real_ip = _real_ip(addr, headers)
        logger.info(f"[CONN] {addr} WebSocket handshake OK")

        while True:
            frame = await asyncio.wait_for(ws_recv_frame(reader), timeout=120)
            if frame is None:
                break
            opcode, payload = frame

            # §REVIEW-1213 H2：任何訊框都算存活（原本只有文字 ping 才更新），接手判斷才看得出舊連線是不是半開
            if peer_uuid:
                me = registry.peers.get(peer_uuid)
                if me is not None and me.writer is writer:
                    me.last_seen = time.time()

            if opcode == 0x9:  # Ping
                writer.write(ws_pong())
                await writer.drain()
                continue
            if opcode == 0xA:  # Pong — ignore
                continue
            if opcode == 0x2:  # Binary — WS-mode tunnel datagram
                # Peer is sending a tunnel packet over the WS control connection
                # because direct UDP to the relay is blocked.
                if not peer_uuid:
                    # Binary frames before register are rejected.
                    continue
                flow = _verify_tunnel_packet(payload)
                if flow is None:
                    continue
                _pin_and_forward(flow, payload,
                                 sender_endpoint=("ws", writer),
                                 sender_uuid=peer_uuid)
                continue
            if opcode != 0x1:  # Not Text — unknown/unsupported
                continue

            # Text frame — JSON signaling (existing flow)
            msg = payload.decode("utf-8", errors="replace")
            try:
                data = json.loads(msg)
            except json.JSONDecodeError:
                logger.warning(f"[RECV] {addr} invalid JSON ({len(msg)} bytes)")
                continue
            if not isinstance(data, dict):
                continue

            msg_type = _str_field(data, "type")
            # §REVIEW-1213 H3：原本用 INFO 把整則訊息記下來：/launch 的 rikey、可重放的 psk_hash、隧道資料全進 log。
            # 只記類型與自己的 UUID 前 8 碼；隧道資料不逐則記。
            if msg_type != "tcp_tunnel_data":
                logger.info(f"[RECV] {addr} type={msg_type} from={_short(peer_uuid)}")

            # §REVIEW-1127 server_net #1：PSK 只在 register 驗證；原本 http_proxy 不看這條連線有沒有 register，
            # 任何連得上 relay、又知道 host UUID 的人都能送 proxy 請求（from_uuid 是空字串）。
            # 代理與 TCP 通道都要求先 register 成功；Qt／Android client 與 host 本來就會先 register，相容。
            # §REVIEW-1213 M3：lookup 也一樣（原本不用註冊就能查任何 UUID 的公網位址與在線狀態，繞過 PSK）。
            if not peer_uuid and msg_type in ("http_proxy", "http_proxy_response", "lookup",
                                              "tcp_tunnel_open", "tcp_tunnel_data", "tcp_tunnel_closed",
                                              "tcp_tunnel_reconnect", "tcp_tunnel_close_all"):
                logger.warning(f"[AUTH] {addr} sent {msg_type} before register - rejected")
                if msg_type == "http_proxy":
                    await ws_send(writer, json.dumps({
                        "type": "http_proxy_response",
                        "request_id": _str_field(data, "request_id"),
                        "status": 403,
                        "body": "register first"
                    }))
                elif msg_type == "lookup":
                    await ws_send(writer, json.dumps({
                        "type": "lookup_result",
                        "target_uuid": _str_field(data, "target_uuid"),
                        "stun_ip": "",
                        "stun_port": 0,
                        "error": "register first"
                    }))
                else:
                    await ws_send(writer, json.dumps({"type": "error", "msg": "register first"}))
                continue

            if msg_type == "register":
                uuid = _str_field(data, "uuid")
                role = _str_field(data, "role", "client")
                psk_hash = _str_field(data, "psk_hash")

                if not uuid:
                    await ws_send(writer, json.dumps({"type": "error", "msg": "missing uuid"}))
                    continue
                if peer_uuid and uuid != peer_uuid:
                    # 一條連線只能代表一個 UUID
                    await ws_send(writer, json.dumps({"type": "error", "msg": "connection bound to another uuid"}))
                    continue
                if peer_uuid == uuid and registry.peers.get(uuid) is not None and registry.peers[uuid].writer is writer:
                    # 同一條連線重送 register：沿用原本的登記（不要換掉 Peer、弄丟它的 flow）
                    await ws_send(writer, json.dumps({"type": "registered", "uuid": uuid, "stats": registry.stats,
                                                      "resume_token": registry.peers[uuid].resume_token}))
                    continue

                if not verify_psk(psk, uuid, psk_hash):
                    await ws_send(writer, json.dumps({"type": "error", "msg": "auth failed"}))
                    logger.warning(f"[AUTH] Failed for {_short(uuid)} from {addr}")
                    break

                peer = Peer(uuid, role, writer, real_ip)
                if not registry.register(peer, _str_field(data, "resume_token")):
                    # 注意：錯誤訊息不可以含 "registered" 這個子字串——舊版 host（relay.cpp）與 Qt client
                    # （relaylookup.cpp）用子字串判斷註冊成功
                    await ws_send(writer, json.dumps({"type": "error", "msg": "uuid_in_use"}))
                    continue
                peer_uuid = uuid

                resp = {"type": "registered", "uuid": uuid, "stats": registry.stats,
                        "resume_token": peer.resume_token}
                await ws_send(writer, json.dumps(resp))
                logger.info(f"[SEND] {addr} -> registered {_short(uuid)}")

            elif msg_type == "endpoint":
                # §REVIEW-1207：只能更新自己（已 register、PSK 驗過）的端點。原本沒 register 也能
                # 帶任意 uuid 覆寫別人的 stun_ip／port，讓 lookup 的人連到攻擊者那裡。
                uuid = _str_field(data, "uuid", peer_uuid or "")
                if not peer_uuid or uuid != peer_uuid:
                    logger.warning(f"[ENDPOINT] rejected from {addr}: not registered as {_short(uuid)}")
                    continue
                stun_ip = _str_field(data, "stun_ip")
                stun_port = data.get("stun_port", 0)
                if not isinstance(stun_port, int) or not 0 <= stun_port <= 65535:
                    stun_port = 0
                nat_type = _str_field(data, "nat_type")

                if uuid:
                    registry.update_endpoint(uuid, stun_ip, stun_port, nat_type)
                    logger.info(f"[ENDPOINT] {_short(uuid)} updated ({nat_type})")

            elif msg_type == "lookup":
                target_uuid = _str_field(data, "target_uuid")
                target = registry.lookup(target_uuid)
                logger.info(f"[LOOKUP] {addr} looking for {_short(target_uuid)} -> "
                            f"{'FOUND' if target else 'NOT FOUND'}")

                if target:
                    # Return result even without STUN endpoint — the client
                    # can still use http_proxy and tcp_tunnel through the relay
                    resp = {
                        "type": "lookup_result",
                        "target_uuid": target_uuid,
                        "stun_ip": target.stun_ip or "",
                        "stun_port": target.stun_port or 0,
                        "nat_type": target.nat_type or "unknown",
                        "role": target.role,
                        "age_s": int(time.time() - target.last_seen),
                        "online": True
                    }
                    await ws_send(writer, json.dumps(resp))
                else:
                    resp = {
                        "type": "lookup_result",
                        "target_uuid": target_uuid,
                        "stun_ip": "",
                        "stun_port": 0,
                        "error": "not_found"
                    }
                    await ws_send(writer, json.dumps(resp))
                    # §REVIEW-1213 H3：原本這裡把所有在線的 UUID 列進 log

            elif msg_type == "http_proxy":
                # Client wants to send an HTTP request to a server via relay
                target_uuid = _str_field(data, "target_uuid")
                request_id = _str_field(data, "request_id")
                target = registry.lookup(target_uuid)

                if target and target.writer:
                    logger.info(f"[PROXY] {addr} -> {_short(target_uuid)} {_str_field(data, 'method', 'GET')} "
                                f"{_path_only(data.get('path', '/'))}")
                    # §REVIEW-1213 M3：記下這筆請求，回應只接受由這個目標送回給這個請求者
                    if not registry.add_pending_proxy(peer_uuid, request_id, target_uuid):
                        await ws_send(writer, json.dumps({
                            "type": "http_proxy_response",
                            "request_id": request_id,
                            "status": 429,
                            "body": "too many pending relay requests"
                        }))
                        continue
                    # Forward the proxy request to the target server
                    data["type"] = "http_proxy_request"  # rename for server side
                    data["from_uuid"] = peer_uuid or ""
                    if not await _forward(target.writer, json.dumps(data)):
                        registry.take_pending_proxy(target_uuid, peer_uuid, request_id)
                        await ws_send(writer, json.dumps({
                            "type": "http_proxy_response",
                            "request_id": request_id,
                            "status": 502,
                            "body": "relay forward failed"
                        }))
                else:
                    logger.warning(f"[PROXY] Target {_short(target_uuid)} not connected")
                    await ws_send(writer, json.dumps({
                        "type": "http_proxy_response",
                        "request_id": request_id,
                        "status": 504,
                        "body": "server not connected to relay"
                    }))

            elif msg_type == "http_proxy_response":
                # Server responding to a proxy request — route back to the requesting client
                # §REVIEW-1213 M3：原本完全相信 from_uuid，任何已註冊的 peer 都能偽造 host 的回應。
                # 現在只接受「被請求的目標」對「還沒回應過的那一筆請求」的回應。
                from_uuid = _str_field(data, "from_uuid")
                request_id = _str_field(data, "request_id")
                if not registry.take_pending_proxy(peer_uuid, from_uuid, request_id):
                    logger.warning(f"[PROXY] {addr} unsolicited response for {_short(from_uuid)} dropped")
                    continue
                requester = registry.lookup(from_uuid)
                if requester and requester.writer:
                    logger.info(f"[PROXY] {addr} -> {_short(from_uuid)} response ({data.get('status', '?')})")
                    await _forward(requester.writer, json.dumps(data))
                else:
                    logger.warning(f"[PROXY] Can't route response to {_short(from_uuid)} (not connected)")

            elif msg_type in ("tcp_tunnel_open", "tcp_tunnel_data", "tcp_tunnel_closed",
                              "tcp_tunnel_reconnect", "tcp_tunnel_close_all"):
                # TCP tunnel: bidirectional forwarding between client and server
                target_uuid = _str_field(data, "target_uuid")
                from_uuid = _str_field(data, "from_uuid")

                if target_uuid:
                    # Has target: Client → Server (or explicit routing)
                    target = registry.lookup(target_uuid)
                    if target and target.writer:
                        # §REVIEW-1213 M3：記下 (server, client) 配對，反方向只送給開過隧道的 client
                        registry.tunnel_pairs[(target_uuid, peer_uuid)] = time.time()
                        data["from_uuid"] = peer_uuid or ""
                        if await _forward(target.writer, json.dumps(data)):
                            if msg_type == "tcp_tunnel_open":
                                logger.info(f"[TUNNEL] {addr} -> {_short(target_uuid)} open port {data.get('target_port')}")
                            elif msg_type == "tcp_tunnel_reconnect":
                                logger.info(f"[TUNNEL] {addr} -> {_short(target_uuid)} reconnect port {data.get('target_port')}")
                elif from_uuid:
                    # No target but has from_uuid: Server → Client (response)
                    # §REVIEW-1213 M3：原本任何已註冊的 peer 都能指定 from_uuid 把資料塞給任何 client
                    if (peer_uuid, from_uuid) not in registry.tunnel_pairs:
                        logger.warning(f"[TUNNEL] {addr} -> {_short(from_uuid)} refused (no tunnel from that client)")
                        continue
                    registry.tunnel_pairs[(peer_uuid, from_uuid)] = time.time()
                    dest = registry.lookup(from_uuid)
                    if dest and dest.writer:
                        await _forward(dest.writer, json.dumps(data))
                    else:
                        logger.warning(f"[TUNNEL] Can't route to {_short(from_uuid)} (not found)")

            elif msg_type == "udp_tunnel_allocate":
                # Requester asks the relay to mint a UDP tunnel flow between
                # itself and target_uuid. Both peers receive `udp_tunnel_allocated`
                # with the same flow_id/token but a "role" marker ("a" or "b").
                target_uuid = _str_field(data, "target_uuid")
                request_id = _str_field(data, "request_id")
                if not peer_uuid:
                    await ws_send(writer, json.dumps({
                        "type": "udp_tunnel_error",
                        "msg": "register first"}))
                    continue
                target = registry.lookup(target_uuid)
                if not target or target_uuid == peer_uuid:
                    await ws_send(writer, json.dumps({
                        "type": "udp_tunnel_error",
                        "target_uuid": target_uuid,
                        "msg": "target not online"}))
                    continue
                try:
                    flow = registry.allocate_flow(peer_uuid, target_uuid)
                except RuntimeError as e:
                    await ws_send(writer, json.dumps({
                        "type": "udp_tunnel_error",
                        "msg": str(e)}))
                    continue

                base = {
                    "type": "udp_tunnel_allocated",
                    "flow_id": flow.flow_id,
                    "token": flow.token.hex(),
                    "relay_udp_port": UDP_TUNNEL_PORT,
                    "relay_udp_host": UDP_TUNNEL_ADVERTISE_HOST,
                }
                # Tell requester it's side "a" (and echo their request_id so
                # the response-matching logic in the client wrapper works),
                # target it's side "b" (no request_id — they didn't ask).
                requester_msg = dict(base, role="a", remote_uuid=target_uuid,
                                     request_id=request_id)
                target_msg    = dict(base, role="b", remote_uuid=peer_uuid)
                await ws_send(writer, json.dumps(requester_msg))
                if not await _forward(target.writer, json.dumps(target_msg)):
                    logger.warning(f"[UDP-TUN] Notify target failed")
                    registry.close_flow(flow.flow_id)
                    continue
                logger.info(f"[UDP-TUN] allocated flow={flow.flow_id} "
                            f"{_short(peer_uuid)}(a)<->{_short(target_uuid)}(b)")

            elif msg_type == "udp_tunnel_stats":
                # Query: return stats for flows this peer is part of, or all
                # if no flow_ids filter. Useful for UI connection-type display.
                wanted = data.get("flow_ids")  # optional list[int]
                if not isinstance(wanted, list):
                    wanted = None
                if peer_uuid is None:
                    await ws_send(writer, json.dumps({
                        "type": "udp_tunnel_stats_result",
                        "flows": []}))
                    continue
                flows = []
                for fid, fl in registry.flows.items():
                    if peer_uuid not in (fl.peer_a_uuid, fl.peer_b_uuid):
                        continue
                    if wanted is not None and fid not in wanted:
                        continue
                    s = fl.stats_dict()
                    # Tell THIS peer which side they are (a/b) so they can
                    # pick the right byte counters for local display.
                    s["my_side"] = "a" if peer_uuid == fl.peer_a_uuid else "b"
                    flows.append(s)
                await ws_send(writer, json.dumps({
                    "type": "udp_tunnel_stats_result",
                    "flows": flows}))

            elif msg_type == "udp_tunnel_close":
                try:
                    flow_id = int(data.get("flow_id", 0))
                except (TypeError, ValueError):
                    continue
                flow = registry.flows.get(flow_id)
                if flow and peer_uuid in (flow.peer_a_uuid, flow.peer_b_uuid):
                    registry.close_flow(flow_id)
                    # Notify the other peer so it can tear down its tunnel endpoint
                    other_uuid = flow.peer_b_uuid if peer_uuid == flow.peer_a_uuid else flow.peer_a_uuid
                    other = registry.lookup(other_uuid)
                    if other:
                        await _forward(other.writer, json.dumps({
                            "type": "udp_tunnel_closed",
                            "flow_id": flow_id,
                            "reason": "peer_closed"}))

            elif msg_type == "ping":
                await ws_send(writer, json.dumps({"type": "pong"}))
                logger.debug(f"[PING] {addr} ({_short(peer_uuid)})")

    except asyncio.TimeoutError:
        logger.info(f"[TIMEOUT] {addr} (idle 120s or handshake timeout)")
    except (ConnectionError, OSError, asyncio.IncompleteReadError, asyncio.LimitOverrunError) as e:
        logger.info(f"[ERROR] {addr} {type(e).__name__}")
    finally:
        uuid_str = _short(peer_uuid) if peer_uuid else "unknown"
        registry.unregister(writer)
        try:
            writer.close()
        except Exception:
            pass
        logger.info(f"[DISC] {addr} (uuid={uuid_str}, remaining peers={registry.stats})")

# ============================================================
# UDP tunnel relay (datagram plane)
# ============================================================
#
# Packet format (network byte order):
#     [0:2]  magic 'VP' (0x56, 0x50)
#     [2:4]  flow_id (uint16)
#     [4:6]  src_port (uint16) — opaque to relay, interpreted by peers
#     [6:8]  dst_port (uint16) — opaque to relay, interpreted by peers
#     [8:24] HMAC-SHA256(token, magic||flow_id||src_port||dst_port||payload)[:16]
#     [24:]  payload (UDP datagram)
#
# Both peers share the same 16-byte token (handed out via WS allocate). The
# relay verifies HMAC, pins sender address on first-valid-arrival (side a/b),
# and forwards the packet as-is (token is symmetric → receiver verifies too).
# UDP_TUNNEL_PORT / UDP_TUNNEL_ADVERTISE_HOST are set by main() before run.

UDP_TUNNEL_MAGIC = b"VP"
UDP_TUNNEL_HEADER_LEN = 24  # magic(2) + flow_id(2) + src/dst port(2+2) + hmac(16)
UDP_TUNNEL_PORT: int = 9998
UDP_TUNNEL_ADVERTISE_HOST: str = ""  # what we tell peers to connect to


class UdpRelayProtocol(asyncio.DatagramProtocol):
    """Relay UDP datagrams between two pinned peer endpoints, keyed by flow_id.

    Also handles cross-mode routing: if the sender is on UDP but the other
    peer is pinned as WS, the datagram is forwarded as a WS binary frame.
    """

    def __init__(self):
        self.transport: Optional[asyncio.DatagramTransport] = None

    def connection_made(self, transport):
        self.transport = transport
        global UDP_TRANSPORT_REF
        UDP_TRANSPORT_REF = transport
        sockname = transport.get_extra_info("sockname")
        logger.info(f"[UDP-TUN] relay UDP datagram plane listening on {sockname}")

    def datagram_received(self, data: bytes, addr):
        flow = _verify_tunnel_packet(data)
        if flow is None:
            return
        _pin_and_forward(flow, data, sender_endpoint=("udp", addr),
                         sender_uuid=None)  # identify sender by endpoint match


# Shared helpers — used by both UDP plane and WS binary-frame path
# --------------------------------------------------------------------------
UDP_TRANSPORT_REF: Optional[asyncio.DatagramTransport] = None


def _verify_tunnel_packet(data: bytes) -> Optional["UdpFlow"]:
    """Parse + HMAC-verify a tunnel packet. Returns the flow or None."""
    if len(data) < UDP_TUNNEL_HEADER_LEN or data[0:2] != UDP_TUNNEL_MAGIC:
        return None
    flow_id = struct.unpack("!H", data[2:4])[0]
    flow = registry.flows.get(flow_id)
    if not flow:
        return None
    recv_hmac = data[8:24]
    payload = data[24:]
    expected = hmac.new(flow.token, data[0:8] + payload, hashlib.sha256).digest()[:16]
    if not hmac.compare_digest(expected, recv_hmac):
        logger.debug(f"[TUN] bad HMAC flow={flow_id}")
        return None
    return flow


def _pin_and_forward(flow: "UdpFlow", data: bytes,
                     sender_endpoint: tuple, sender_uuid: Optional[str]):
    """Pin the sender's endpoint to side a/b (if not yet), then forward the
    packet to the other side. Supports cross-mode (UDP<->WS) forwarding.

    sender_endpoint: ("udp", (ip, port)) or ("ws", writer)
    sender_uuid:     required for WS mode; None for UDP (identified by addr)
    """
    # 1. Determine which side the sender belongs to.
    def _matches(ep, sender):
        if ep is None or sender is None:
            return False
        return ep[0] == sender[0] and ep[1] == sender[1]

    def _pin(which: str, ep: tuple, auto: bool, why: str):
        if which == "a":
            flow.endpoint_a, flow.auto_a = ep, auto
        else:
            flow.endpoint_b, flow.auto_b = ep, auto
        label = ep[1] if ep[0] == "udp" else "ws"
        logger.info(f"[TUN] flow={flow.flow_id} pinned {which}={ep[0]}({label}){' auto' if auto else ''} ({why})")

    side = None
    if sender_uuid is not None:
        # WS mode — uuid tells us unambiguously which side（永遠以 uuid 為準）
        if sender_uuid == flow.peer_a_uuid:
            side = "a"
        elif sender_uuid == flow.peer_b_uuid:
            side = "b"
        else:
            return  # not a peer of this flow
        cur = flow.endpoint_a if side == "a" else flow.endpoint_b
        cur_auto = flow.auto_a if side == "a" else flow.auto_b
        if not _matches(cur, sender_endpoint) or cur_auto:
            _pin(side, sender_endpoint, False, "ws uuid")
    elif flow.endpoint_a is not None and not flow.auto_a and _matches(flow.endpoint_a, sender_endpoint):
        side = "a"
    elif flow.endpoint_b is not None and not flow.auto_b and _matches(flow.endpoint_b, sender_endpoint):
        side = "b"
    else:
        # UDP mode, sender not pinned yet.
        # §REVIEW-1213 H23：原本「第一個空位」TOFU，加上下面的自動綁 WS：A 先送 → a=A、b 自動綁成 B 的 WS；
        # 之後 B 從 UDP 送來，兩邊都綁了、對不上 → 全丟（UDP↔UDP 只剩單向）。B 先送時更糟：B 被當成 a，
        # 自己的封包經 WS 繞回給自己。改成：
        #   (1) 來源 IP 只對得上其中一端註冊時的 IP → 就是那一端（可改綁，涵蓋 NAT 換埠）；
        #   (2) 否則有空位就 TOFU；
        #   (3) 否則改綁「relay 自己推定的（auto）」那一端——對面已經真的送過了，剩下的就是這一個。
        src_ip = sender_endpoint[1][0] if isinstance(sender_endpoint[1], tuple) else ""
        pa = registry.peers.get(flow.peer_a_uuid)
        pb = registry.peers.get(flow.peer_b_uuid)
        ip_a = bool(pa and pa.real_ip and pa.real_ip == src_ip)
        ip_b = bool(pb and pb.real_ip and pb.real_ip == src_ip)
        if ip_a != ip_b:
            side = "a" if ip_a else "b"
            _pin(side, sender_endpoint, False, "source ip")
        elif flow.endpoint_a is None or flow.auto_a and flow.endpoint_b is not None and not flow.auto_b:
            side = "a"
            _pin(side, sender_endpoint, False, "tofu" if flow.endpoint_a is None else "replaces auto")
        elif flow.endpoint_b is None or flow.auto_b:
            side = "b"
            _pin(side, sender_endpoint, False, "tofu" if flow.endpoint_b is None else "replaces auto")
        else:
            # §REVIEW-1215 R085：不修——兩端在同一個公網 IP、其中一端 NAT 換埠時走到這裡，那個方向要等 idle 回收才恢復。
            # 只憑來源 IP 分不出是哪一端；放寬成「拿最新的埠改綁」等於讓任何拿到 token 的人搶走一端，這是 §REVIEW-1213 H23
            # 定下的綁定規則，要改得在線上 relay 用兩台同 NAT 的機器實測。
            return  # both sides pinned by real traffic and sender unknown

    flow.last_active = time.time()
    if side == "a":
        flow.rx_a += 1
    else:
        flow.rx_b += 1

    # 2. Forward to the other side.
    other = flow.endpoint_b if side == "a" else flow.endpoint_a
    if other is None:
        # The other side hasn't sent anything yet, so it's not pinned.
        # If the other peer is known WS-registered (typical: Sunshine
        # keeps a persistent WS up and the client just allocated against
        # its uuid), auto-pin endpoint to that writer so we don't
        # deadlock waiting for a packet that can only arrive AFTER this
        # one is delivered. UDP-pin still requires TOFU from an actual
        # datagram since we don't know the source addr in advance.
        # §REVIEW-1213 H23：標成 auto，對面之後真的從 UDP 送來時可以改綁。
        other_uuid = flow.peer_b_uuid if side == "a" else flow.peer_a_uuid
        other_peer = registry.lookup(other_uuid) if other_uuid else None
        if other_peer is not None and other_peer.writer is not None:
            pinned = ("ws", other_peer.writer)
            _pin("b" if side == "a" else "a", pinned, True, "via registry")
            other = pinned
        else:
            return
    kind, val = other
    size = len(data)
    if kind == "udp":
        if UDP_TRANSPORT_REF is not None:
            try:
                UDP_TRANSPORT_REF.sendto(data, val)
                _account(flow, side, size)
            except Exception as e:
                flow.fwd_err += 1
                logger.debug(f"[TUN] UDP forward error flow={flow.flow_id}: {e}")
    elif kind == "ws":
        # val is the peer's WS writer. We defer the actual write to the next
        # event-loop iteration via call_soon. Calling val.write() directly
        # from within a datagram_received callback on Windows SelectorEventLoop
        # has been observed not to propagate bytes to the peer until the loop
        # processes other I/O — deferring via call_soon makes it reliable.
        try:
            loop = asyncio.get_running_loop()
        except RuntimeError:
            logger.warning(f"[TUN] no running loop flow={flow.flow_id}")
            return
        frame = ws_frame_binary(data)

        def _do_write(_val=val, _frame=frame, _flow=flow, _side=side, _size=size):
            try:
                # Backpressure: asyncio's StreamWriter.write() has no
                # flow control — without this check it will buffer
                # data indefinitely if the peer TCP isn't draining,
                # trading memory for latency (we saw multi-second
                # visible lag on 5 Mbps video bursts). Drop the frame
                # once the transport-level write buffer is already
                # behind by more than 128 KB. RTP / audio / ENet all
                # handle loss better than they handle head-of-line
                # blocking.
                transport = _val.transport
                if transport is not None:
                    buf_size = transport.get_write_buffer_size()
                    if buf_size > 128 * 1024:
                        _flow.bin_dropped += 1
                        return
                _val.write(_frame)
                _flow.bin_sent += 1
                _account(_flow, _side, _size)
            except Exception as e:
                logger.debug(f"[TUN] WS write error flow={_flow.flow_id}: {e}")

        loop.call_soon(_do_write)


def _account(flow: "UdpFlow", side: str, size: int):
    if side == "a":
        flow.bytes_a_to_b += size
        flow.pkts_a_to_b += 1
    else:
        flow.bytes_b_to_a += size
        flow.pkts_b_to_a += 1


async def _ws_forward_safe(writer, data: bytes, flow: "UdpFlow", side: str, size: int):
    try:
        await ws_send_binary(writer, data)
        _account(flow, side, size)
    except Exception as e:
        logger.debug(f"[TUN] WS forward error flow={flow.flow_id}: {e}")


async def _udp_flow_reaper(idle_timeout: float = 300.0, interval: float = 30.0):
    """Reap UDP flows that have been idle for too long."""
    while True:
        await asyncio.sleep(interval)
        now = time.time()
        for fid in [fid for fid, f in registry.flows.items()
                    if now - f.last_active > idle_timeout]:
            logger.info(f"[UDP-TUN] reap idle flow={fid}")
            registry.close_flow(fid)


async def _flow_stats_reporter(interval: float = 10.0):
    """Periodically report per-flow WS forward stats so we can see
    whether backpressure drops are actually firing during a stream."""
    # §WS-LOSS-1214：另外記兩個方向各自收到幾個、轉出去幾個（a＝先配到的一端，通常是 client），
    # 跟 host 的 [TUNNEL/STATS]、client 的統計對得起來，才分得出丟包是在 relay 之前、relay 裡面還是之後。
    last = {}
    while True:
        await asyncio.sleep(interval)
        for fid, f in list(registry.flows.items()):
            cur = (f.bin_sent, f.bin_dropped, f.rx_a, f.rx_b, f.pkts_a_to_b, f.pkts_b_to_a, f.fwd_err)
            prev = last.get(fid, (0,) * len(cur))
            last[fid] = cur
            d = [c - p for c, p in zip(cur, prev)]
            if not any(d):
                continue
            d_sent, d_drop = d[0], d[1]
            total = d_sent + d_drop
            pct = (d_drop * 100 // total) if total > 0 else 0
            logger.info(
                f"[TUN/STATS] flow={fid} {f.mode_label} fwd sent={d_sent} "
                f"dropped={d_drop} ({pct}%) "
                f"cum sent={cur[0]} drop={cur[1]} | "
                f"a->b rx={d[2]} out={d[4]} b->a rx={d[3]} out={d[5]} udp_err={d[6]}"
            )


# ============================================================
# Server main
# ============================================================

async def run_server(host: str, port: int, psk: str,
                     certfile: str = "", keyfile: str = "",
                     udp_port: int = 9998, udp_host: Optional[str] = None):
    ssl_ctx = None
    if certfile and keyfile:
        ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ssl_ctx.load_cert_chain(certfile, keyfile)
        logger.info(f"TLS enabled: {certfile}")

    async def client_cb(reader, writer):
        try:
            await handle_client(reader, writer, psk)
        except Exception as e:
            logger.error(f"Handler error: {e}")

    server = await asyncio.start_server(client_cb, host, port, ssl=ssl_ctx)
    addrs = ", ".join(str(s.getsockname()) for s in server.sockets)

    # UDP datagram plane (tunnel data).
    loop = asyncio.get_running_loop()
    udp_transport, _ = await loop.create_datagram_endpoint(
        lambda: UdpRelayProtocol(),
        local_addr=(udp_host if udp_host else host, udp_port),
    )
    udp_sockname = udp_transport.get_extra_info("sockname")

    # Idle flow reaper
    reaper_task = asyncio.create_task(_udp_flow_reaper())
    stats_task = asyncio.create_task(_flow_stats_reporter())

    logger.info("=" * 50)
    logger.info("  VipleStream Signaling Relay")
    logger.info("=" * 50)
    logger.info(f"  WS listening:  {addrs}")
    # §REVIEW-1215 R085：不修——udp_tunnel_allocated 通告的是模組全域 UDP_TUNNEL_PORT／UDP_TUNNEL_ADVERTISE_HOST，
    # 不是這裡的參數（main() 會先設好）。udp_host 是綁定位址、不是對外通告的位址，不能直接同步；直接呼叫 run_server
    # 的人（兩支測試）要像 main() 一樣先設全域。
    logger.info(f"  UDP tunnel:    {udp_sockname}  (advertise={UDP_TUNNEL_ADVERTISE_HOST or '<dynamic>'})")
    logger.info(f"  PSK auth:      {'enabled' if psk else 'disabled (open)'}")
    logger.info(f"  TLS:           {'enabled' if ssl_ctx else 'disabled'}")
    logger.info("=" * 50)

    try:
        async with server:
            await server.serve_forever()
    finally:
        reaper_task.cancel()
        stats_task.cancel()  # §REVIEW-1215 R085：原本只取消 reaper，統計 task 會留在 event loop 裡
        udp_transport.close()

def check_exposure(host: str, psk: str, tls: bool, allow_open: bool, allow_plaintext: bool) -> list:
    """§REVIEW-1213 H2：啟動前的安全檢查，回傳問題清單（空＝可以啟動）。只綁 loopback 時視為在本機 TLS 反向代理
    （cloudflared、nginx）後面，不要求 --tls。"""
    problems = []
    try:
        loopback_only = ipaddress.ip_address(host).is_loopback
    except ValueError:
        loopback_only = host == "localhost"
    if not psk and not allow_open:
        problems.append("no --psk given. Without a PSK anyone who knows a host's UUID can register as it or talk to it. "
                        "Pass --psk (and set the same relay_psk on hosts and clients), or --allow-open for testing.")
    if not tls and not loopback_only and not allow_plaintext:
        problems.append(f"listening on {host} without TLS. Use --tls CERT KEY, or bind --host 127.0.0.1 behind a "
                        "TLS-terminating proxy (Cloudflare Tunnel, nginx), or pass --allow-plaintext.")
    return problems


def main():
    # Windows asyncio's default ProactorEventLoop has known limitations with
    # datagram_received for UDP sockets. Force the selector loop so UDP
    # tunnel forwarding works on Windows dev/test hosts. No-op on Linux.
    if sys.platform == "win32":
        asyncio.set_event_loop_policy(asyncio.WindowsSelectorEventLoopPolicy())

    parser = argparse.ArgumentParser(description="VipleStream Signaling Relay Server")
    parser.add_argument("--host", default="0.0.0.0", help="Bind address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=9999, help="WS listen port (default: 9999)")
    parser.add_argument("--udp-port", type=int, default=9998,
                        help="UDP tunnel listen port (default: 9998)")
    parser.add_argument("--udp-host", default="",
                        help="Bind address for the UDP tunnel plane (default: same as --host). The UDP plane carries "
                             "only HMAC-authenticated tunnel datagrams, so it may listen publicly while the WS port "
                             "stays on loopback behind a TLS proxy.")
    parser.add_argument("--udp-advertise-host", default="",
                        help="Hostname/IP peers send UDP tunnel datagrams to. Empty (default) = the UDP plane is "
                             "not advertised and both peers carry tunnel packets over the WebSocket instead "
                             "(Qt client, Android and the host all fall back to WS when this is empty). "
                             "Set it to the relay's public name/IP to get the UDP carrier.")
    parser.add_argument("--psk", default="", help="Pre-shared key for authentication (required unless --allow-open)")
    parser.add_argument("--tls", nargs=2, metavar=("CERT", "KEY"), help="TLS cert and key files")
    parser.add_argument("--allow-open", action="store_true",
                        help="Run without a PSK (anyone who knows a host UUID can reach it). Testing only.")
    parser.add_argument("--allow-plaintext", action="store_true",
                        help="Accept plain ws:// on a non-loopback address (TLS terminated elsewhere on another machine)")
    parser.add_argument("--verbose", action="store_true", help="Enable debug logging")
    args = parser.parse_args()

    # §REVIEW-1213 H2：對外的 relay 預設要求 PSK 與 TLS。原本預設完全開放：任何人都能用公開的 host UUID 註冊、查詢、
    # 送代理請求；明文 ws:// 時 /launch 的 rikey 也在路上看得到。要關掉檢查得明確帶旗標。
    problems = check_exposure(args.host, args.psk, bool(args.tls), args.allow_open, args.allow_plaintext)
    if problems:
        for p in problems:
            print(f"relay_server: {p}", file=sys.stderr)
        sys.exit(2)

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s [%(levelname)s] %(message)s",
        datefmt="%H:%M:%S"
    )

    certfile, keyfile = (args.tls[0], args.tls[1]) if args.tls else ("", "")

    # Export UDP tunnel config so handle_client can include it in allocated messages.
    global UDP_TUNNEL_PORT, UDP_TUNNEL_ADVERTISE_HOST
    UDP_TUNNEL_PORT = args.udp_port
    UDP_TUNNEL_ADVERTISE_HOST = args.udp_advertise_host

    try:
        asyncio.run(run_server(args.host, args.port, args.psk, certfile, keyfile,
                               udp_port=args.udp_port, udp_host=args.udp_host or None))
    except KeyboardInterrupt:
        logger.info("Relay server stopped.")

if __name__ == "__main__":
    main()
