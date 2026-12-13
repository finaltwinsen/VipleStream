#!/usr/bin/env python3
"""§REVIEW-1213 H23／RELAY-BIND：UDP 隧道兩端各自綁定（換邊）的單元測試。

直接呼叫 relay_server._pin_and_forward，不開 socket。涵蓋：
  - 兩端 IP 不同：client 先送、server 先送兩種順序；
  - 兩端 IP 相同（同一個 NAT 後面、本機測試）：client 先送、server 先送；
  - 一端走 WebSocket（client 的 UDP 到不了 relay）、另一端走 UDP。
最後兩端都要是對的 UDP（或 WS）端點，而且之後的封包不再經 WebSocket 繞。

Run: python -I test_udp_pinning.py
"""
import asyncio
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import relay_server as rs  # noqa: E402

IP_CLIENT = "client-net"   # 只拿來比對字串，不必是真的位址
IP_SERVER = "server-net"


class FakeTransport:
    def __init__(self):
        self.sent = []

    def sendto(self, data, addr):
        self.sent.append((data, addr))

    def get_write_buffer_size(self):
        return 0


class FakeWriter:
    def __init__(self, name):
        self.name = name
        self.frames = []
        self.transport = FakeTransport()

    def write(self, frame):
        self.frames.append(frame)


failures = 0


def check(cond, msg):
    global failures
    print(("[OK]   " if cond else "[FAIL] ") + msg)
    if not cond:
        failures += 1


def setup(ip_client, ip_server):
    rs.registry = rs.Registry()
    cw, sw = FakeWriter("client-ws"), FakeWriter("server-ws")
    client = rs.Peer("client-uuid", "client", cw, real_ip=ip_client)
    server = rs.Peer("server-uuid", "server", sw, real_ip=ip_server)
    rs.registry.register(client)
    rs.registry.register(server)
    flow = rs.registry.allocate_flow("client-uuid", "server-uuid")  # a＝client（要求者）、b＝server
    udp = FakeTransport()
    rs.UDP_TRANSPORT_REF = udp
    return flow, cw, sw, udp


async def send_udp(flow, addr, payload=b"x"):
    rs._pin_and_forward(flow, payload, sender_endpoint=("udp", addr), sender_uuid=None)
    await asyncio.sleep(0)  # 讓 call_soon 的 WS 寫入跑完


async def send_ws(flow, writer, uuid, payload=b"x"):
    rs._pin_and_forward(flow, payload, sender_endpoint=("ws", writer), sender_uuid=uuid)
    await asyncio.sleep(0)


def endpoints(flow):
    return flow.endpoint_a, flow.endpoint_b


async def case_udp_both(name, ip_client, ip_server, server_first):
    flow, cw, sw, udp = setup(ip_client, ip_server)
    c_addr, s_addr = (ip_client, 50001), (ip_server, 50002)
    if server_first:
        await send_udp(flow, s_addr, b"s1")
        await send_udp(flow, c_addr, b"c1")
    else:
        await send_udp(flow, c_addr, b"c1")
        await send_udp(flow, s_addr, b"s1")
    # 兩端都綁好之後：c→s 要走 UDP 到 server、s→c 走 UDP 到 client，WS 不再收到東西
    cw.frames.clear(); sw.frames.clear(); udp.sent.clear()
    await send_udp(flow, c_addr, b"c2")
    await send_udp(flow, s_addr, b"s2")
    check(udp.sent == [(b"c2", s_addr), (b"s2", c_addr)],
          f"{name}: steady state is UDP<->UDP (sent={[(d, a) for d, a in udp.sent]})")
    check(not cw.frames and not sw.frames, f"{name}: nothing goes through the WebSockets afterwards")
    ends = {flow.endpoint_a, flow.endpoint_b}
    check(ends == {("udp", c_addr), ("udp", s_addr)} and not flow.auto_a and not flow.auto_b,
          f"{name}: both ends pinned to their own UDP address")
    if ip_client != ip_server:
        check(flow.endpoint_a == ("udp", c_addr) and flow.endpoint_b == ("udp", s_addr),
              f"{name}: sides follow the registered IPs (a=client, b=server)")


async def case_client_ws_server_udp():
    flow, cw, sw, udp = setup(IP_CLIENT, IP_SERVER)
    s_addr = (IP_SERVER, 50002)
    await send_ws(flow, cw, "client-uuid", b"c1")   # client 的 UDP 到不了 relay，走 WS
    check(len(sw.frames) == 1, "client(ws) first: server receives it over its WS (auto-pinned)")
    await send_udp(flow, s_addr, b"s1")             # server 走 UDP 回
    check(len(cw.frames) == 1, "server(udp) reply reaches the client over its WS")
    sw.frames.clear(); cw.frames.clear(); udp.sent.clear()
    await send_ws(flow, cw, "client-uuid", b"c2")
    check(udp.sent == [(b"c2", s_addr)] and not sw.frames,
          "client(ws) -> server now goes over UDP (server end re-pinned from auto WS)")


async def main():
    await case_udp_both("different IPs, client first", IP_CLIENT, IP_SERVER, server_first=False)
    await case_udp_both("different IPs, server first", IP_CLIENT, IP_SERVER, server_first=True)
    await case_udp_both("same IP, client first", IP_CLIENT, IP_CLIENT, server_first=False)
    await case_udp_both("same IP, server first", IP_CLIENT, IP_CLIENT, server_first=True)
    await case_client_ws_server_udp()


if __name__ == "__main__":
    asyncio.run(main())
    print("FAILED" if failures else "ALL PASSED", f"({failures} failures)")
    sys.exit(1 if failures else 0)
