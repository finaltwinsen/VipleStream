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

## Running

A relay that other machines can reach must run with a pre-shared key and with
TLS. It refuses to start otherwise (since the 2.1.x security review):

```bash
# public relay with its own certificate
python3 relay_server.py --psk "$RELAY_PSK" --tls cert.pem key.pem

# typical production invocation behind Cloudflare Tunnel (TLS ends at
# cloudflared, which talks to the relay over loopback); the UDP tunnel
# plane only carries HMAC-authenticated datagrams and may stay public
python3 relay_server.py \
    --host 127.0.0.1 \
    --port 9999 \
    --udp-host 0.0.0.0 \
    --udp-port 9998 \
    --udp-advertise-host sunshine.example.com \
    --psk "$RELAY_PSK"

# local testing only
python3 relay_server.py --host 127.0.0.1 --allow-open
```

- `--psk` is required unless `--allow-open` is given. Set the same key as
  `relay_psk` on every host and as *Relay PSK* in every client.
- On a non-loopback `--host`, `--tls CERT KEY` is required unless
  `--allow-plaintext` is given (only for a TLS proxy on another machine).
- A host UUID can be registered by one connection at a time. A second
  registration with the same UUID is refused while the first one is alive;
  the host proves a reconnect with the `resume_token` it got at registration,
  and a connection that has been silent for 60 s can be replaced.
- The relay logs message types and the first 8 characters of UUIDs only:
  no query strings (they carry the stream key), PSK hashes or tunnel data.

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
WS carrier and the client caps video at 1.5 Mbps; with UDP there is no fixed cap (§REVIEW-1213).

## Protocol

See the docstring at the top of `relay_server.py` for the on-wire message
shapes and the UDP-tunnel datagram header format.

## Tests

Run all three after every change to `relay_server.py` (isolated mode, UTF-8 output):

```bash
python3 -I -X utf8 test_udp_tunnel.py
python3 -I -X utf8 test_ws_fallback.py
python3 -I -X utf8 test_relay_security.py
```

The scripts run a relay in-process and exit 0 on success.
`test_udp_tunnel.py` covers UDP↔UDP forwarding, `test_ws_fallback.py` covers WS↔WS and
UDP↔WS, and `test_relay_security.py` covers UUID takeover, forged proxy and tunnel
responses, log redaction, the per-peer flow cap and side detection when the second peer
sends first.
