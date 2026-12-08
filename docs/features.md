# VipleStream — Features, architecture and security

**English** · [繁體中文](features.zh-TW.md)

Part of the [VipleStream README](../README.md). What VipleStream adds on top of Sunshine and Moonlight, how the parts connect, and security notes.

## Features beyond upstream

**Steam Frame / VR**
- PC VR streaming with its own SteamVR driver; pose prediction, latency-aware pacing, adaptive buffer (1 or 2 frames), eye-tracked foveated streaming (two pictures per eye, selectable size), automatic half rate on an unstable network, and frame interpolation in VR: at half rate the headset synthesizes the in-between frames from motion vectors computed by the host (Windows host, 2.0.417+), from the game's own motion vectors (UEVR plugin, built from source), or from its own optical flow.
- Multi-link: one full copy of the stream per network link (home Wi-Fi, the headset hotspot to the host's adapter, Ethernet), with repair requests that follow the measured round trip.
- Full VR interface on the headset with one game list (no mode to pick), a video player, Frame controllers exposed as Frame controllers (with hand skeleton, 2.0.68+), Xbox controller mode with steering-wheel emulation, headset microphone, a network test that chooses between home Wi-Fi and the adapter, low-battery icon.
- Coexists with Steam's own streaming: when Steam Link asks for SteamVR, the host hands it over.

**Networking**
- NAT traversal without port forwarding (STUN, relay signalling, RTSP-over-WebSocket, UDP hole punching, PSK).
- 2D streams on the local network use the same multi-link automatically (Windows host, PC and Steam Frame clients). MP-QUIC multi-path with failover and path regain is an option for the other cases (off by default); it falls back to ENet against upstream peers.
- Adaptive bitrate driven by delay trend and loss classification; Tailscale relay-to-direct recovery.

**Image**
- Frame interpolation for 2D streams (FRUC): "Server-assisted" (the host computes motion before encoding, light on any client GPU; the default interpolation method on Windows and Linux clients, an option on Android), plus the client's own engines on Windows (D3D11: generic compute, NVIDIA Optical Flow, DirectML / NCNN RIFE; Vulkan renderer), Linux (Vulkan) and Android (OpenGL ES; Vulkan is experimental).
- HDR on Android; PyroWave wavelet codec for very low latency on a local network (chosen by hand, never picked automatically; Windows, Linux and Steam Frame clients).

**Steam & host**
- Steam library auto-import with playtime and last-played sorting; switch the host's Steam account from the client.
- Ending an app closes the Steam game gracefully; Steam Controller native HID passthrough; automatic updates on every platform (host, PC, Android, Steam Frame); file transfer during a stream.
- 30 UI languages, including Traditional Chinese.

## Architecture

```
┌──────────────────────┐   direct, Tailscale or relay   ┌──────────────────────┐
│  VipleStream client  │ ◄────────────────────────────► │  VipleStream-Server  │
│  PC / Android /      │   1. STUN → public address     │  Windows / Linux     │
│  Steam Frame         │   2. relay lookup              │                      │
│                      │   3. HTTP proxy /launch        │  + SteamVR driver    │
│                      │   4. RTSP over WebSocket       │    (Windows, VR)     │
│                      │   5. UDP hole punch / MP-QUIC  │                      │
└──────────────────────┘                                └──────────────────────┘
                                      ▲
                                      │ WebSocket (ws:// or wss://)
                              ┌───────┴────────┐
                              │  Relay server  │
                              │ relay_server.py│
                              └────────────────┘
```

## Security notes

- **Pairing unchanged:** the PIN pairing flow and client certificate trust chain are the same as upstream.
- **Relay authentication:** when the relay is started with a PSK, every connection must present `HMAC-SHA256(psk, uuid)[:16]`. No keys or relay addresses are stored in the source.
- **Android relay TLS:** the relay connection is checked against the system CA store and host name; a self-signed relay certificate is pinned by SHA-256 on first use. The game stream itself keeps Moonlight's certificate pinning.
- **Steam credentials:** the host never sees your Steam password. Account switching only runs `steam.exe -login <account>`, which relies on Steam's own remembered sign-in.
- **Hotspot keys:** the headset passes its hotspot details to the host over the encrypted control channel; keys are never written to logs.
- **Web UI and launching (2.0.318):** first-time account setup follows `origin_web_ui_allowed` (default `lan`: not from the internet); repeated wrong logins from one address are locked out for a while; when two devices are waiting for a PIN at once the PIN is refused instead of guessed; the host's plain-HTTP `/applist`, `/launch`, `/resume` and `/cancel` only accept the host's own relay connection; when the host's `relay_psk` is empty, launching, resuming or quitting apps through the relay is refused.
