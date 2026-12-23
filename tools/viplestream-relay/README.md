# VipleStream Signaling Relay

Lightweight WebSocket signaling + UDP-tunnel relay that brokers NAT traversal
between a VipleStream Sunshine server and a Moonlight client.

## Contents

- `relay_server.py` — the relay process itself (pure stdlib asyncio, no external
  dependencies). Handles peer registration, UUID lookup, STUN endpoint exchange,
  HTTP proxying, TCP tunnel forwarding, and UDP tunnel allocation + forwarding
  with a WebSocket-binary-frame fallback.
- `test_udp_tunnel.py` — spins up a relay + two fake peers and verifies the
  full UDP tunnel datagram plane end-to-end.
- `test_ws_fallback.py` — same shape, but forces one peer onto the WS binary
  carrier to exercise the UDP↔WS cross-mode path.
- `test_udp_side_token.py` — the v2 datagram format (per-side keys and replay
  protection) over UDP and WS, and the fallback to v1.

## Running

A relay that other machines can reach must run with a pre-shared key and with
TLS. It refuses to start otherwise (since the 2.1.x security review):

```bash
# public relay with its own certificate
python3 relay_server.py --psk-file relay.psk --tls cert.pem key.pem

# typical production invocation behind Cloudflare Tunnel (TLS ends at
# cloudflared, which talks to the relay over loopback); the UDP tunnel
# plane only carries HMAC-authenticated datagrams and may stay public
python3 relay_server.py \
    --host 127.0.0.1 \
    --port 9999 \
    --udp-host 0.0.0.0 \
    --udp-port 9998 \
    --udp-advertise-host sunshine.example.com \
    --psk-file relay.psk

# local testing only
python3 relay_server.py --host 127.0.0.1 --allow-open
```

- A pre-shared key is required unless `--allow-open` is given. It is taken from `--psk`, then
  `--psk-file FILE`, then the environment variable `RELAY_PSK`. The file or the
  environment is recommended. Set the same key as
  `relay_psk` on every host and as *Relay PSK* in every client.
- On a non-loopback `--host`, `--tls CERT KEY` is required unless
  `--allow-plaintext` is given (only for a TLS proxy on another machine).
- A host UUID can be registered by one connection at a time. A second
  registration with the same UUID is refused while the first one is alive;
  the host proves a reconnect with the `resume_token` it got at registration,
  and a connection that has been silent for 60 s can be replaced.
- A connection that has not registered within 15 seconds is closed. At most 4096 connections (fewer
  if the open-file limit is lower) are accepted in total. With `--tls`, at most 32 connections per
  source address may also be waiting to register. Without it that limit is off, because behind a
  proxy all connections come from the same address; set a per-client limit in the proxy if you want
  one. With `--tls` the limits count from the end of the TLS handshake, which has its own limit of
  15 seconds.
- The relay logs message types and the first 8 characters of UUIDs only:
  no query strings (they carry the stream key), PSK hashes or tunnel data.

`viplestream-relay.service` is an example systemd unit. It runs the relay as an unprivileged user
(`DynamicUser=`) and passes the key with `LoadCredential=`. If you installed an earlier version of
the unit, it keeps working with the new `relay_server.py`; to switch, put the key alone in
`/etc/viplestream-relay.psk` (owned by root, mode 0600) and replace the unit.

Ports:

- `9999/tcp` — WebSocket signaling + WS-binary tunnel fallback. This is the
  only port that needs to be reachable from both peers; everything else can
  be stealth.
- `9998/udp` — direct UDP tunnel datagram plane. Optional: if UDP is blocked
  between a peer and the relay, that peer falls back to the WS binary carrier
  on 9999 automatically.

When fronted by Cloudflare Tunnel, `--udp-advertise-host` should point to the
public hostname peers should try for direct UDP before falling back to WS —
Cloudflare Tunnel does not proxy UDP, so in that deployment the UDP leg is
typically unreachable. Peers do not probe the UDP leg: when `--udp-advertise-host` is set they
use it, so only set it when 9998/udp really reaches the relay. When it is empty both peers use the
WS carrier; video then starts at 1.5 Mbps and follows what the connection can carry (it stays at
1.5 Mbps if the host or the client is older than 2.1.129). With UDP there is no fixed cap (§REVIEW-1213).

## Protocol

See the docstring at the top of `relay_server.py` for the on-wire message
shapes, and the comment above `UdpRelayProtocol` for both UDP-tunnel datagram
header formats.

### UDP tunnel datagrams: v1 and v2 (§RELAY-UDP-V2)

A peer that supports v2 sends `"caps": ["udp-side-token-v2"]` in `register`.
The relay picks the version per flow when it is allocated:

| Peers | `udp_tunnel_allocated` carries | Datagrams |
| --- | --- | --- |
| both have the cap | `"proto": 2`, `"send_token"`, `"recv_token"` (different for each side), no `"token"` | v2, magic `VQ` |
| anything else | `"token"` (the same for both sides), no `"proto"` | v1, magic `VP` |

v2 header, 32 bytes, big endian, 2048 bytes at most including the payload:

| Offset | Field |
| --- | --- |
| 0 | `VQ` |
| 2 | version, `0x02` |
| 3 | reserved, must be 0 |
| 4 | flow_id (u16) |
| 6 | src_port (u16) |
| 8 | dst_port (u16) |
| 10 | seq (u48): one counter per side and flow, starts at 1, shared by the UDP and WS carriers |
| 16 | `HMAC-SHA256(key, bytes[0:16] + payload)[:16]` |
| 32 | payload |

- A peer signs with its `send_token` and verifies with its `recv_token`. The
  relay forwards the header and payload unchanged and only replaces the tag, so
  neither peer ever holds a key that would let it pose as the other one.
- On UDP the relay tells the two sides apart by the key that verifies, not by
  the source address. Two peers behind one public IP work, and a peer whose NAT
  port changes keeps its flow: the newest valid packet moves the endpoint.
- Repeated packets, and packets 2048 or more sequence numbers behind the newest
  one, are dropped. Receivers must do the same check.
- A flow never changes version: `VP` on a v2 flow and `VQ` on a v1 flow are dropped.
- `udp_tunnel_stats` reports `proto`, `replay_dropped_a`, `replay_dropped_b` and
  `rejected` (wrong key, version or format); the `[TUN/STATS]` log line has the
  same counters.

### Upgrade order

Any order works: update the relay first or the peers first. An older relay
ignores `caps` and allocates v1, and an updated relay allocates v1 as long as one
of the two peers is older. v2 starts with the first flow allocated once the
relay, the host and the client are all updated; no setting is involved.

## Tests

Run all six after every change to `relay_server.py` (isolated mode, UTF-8 output):

```bash
python3 -I -X utf8 test_udp_tunnel.py
python3 -I -X utf8 test_ws_fallback.py
python3 -I -X utf8 test_udp_pinning.py
python3 -I -X utf8 test_relay_security.py
python3 -I -X utf8 test_udp_side_token.py
python3 -I -X utf8 test_conn_limits.py
```

The scripts run a relay in-process and exit 0 on success.
`test_conn_limits.py` covers the connection limits and where the PSK comes from, and opens no ports.
`test_udp_tunnel.py` covers UDP↔UDP forwarding, `test_ws_fallback.py` covers WS↔WS and
UDP↔WS, `test_udp_pinning.py` covers how v1 flows tell the two sides apart,
`test_relay_security.py` covers UUID takeover, forged proxy and tunnel
responses, log redaction, the per-peer flow cap and side detection when the second peer
sends first, and `test_udp_side_token.py` covers v2: key and format checks, replay,
NAT rebinding, carrier switching and mixed old and new peers.
