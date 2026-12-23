# VipleStream — Features, architecture and security

**English** · [繁體中文](features.zh-TW.md)

Part of the [VipleStream README](../README.md). What VipleStream adds on top of Sunshine and Moonlight, how the parts connect, and security notes.

## Features beyond upstream

**Steam Frame / VR**
- PC VR streaming from Windows hosts (with its own SteamVR driver) and, from 2.1.1, from Linux hosts with an NVIDIA card (with its own OpenXR runtime); the headset's highest refresh rate by default (2.1.27+), pose prediction, latency-aware pacing, adaptive buffer (1 or 2 frames), eye-tracked foveated streaming (two pictures per eye, selectable size), automatic half rate on an unstable network, and frame interpolation in VR: at half rate the headset synthesizes the in-between frames from motion vectors computed by the host (2.0.417+), from the game's own motion vectors (UEVR plugin, built from source), or from its own optical flow. From 2.1.28 VR on one card uses AV1 on Windows hosts whose NVIDIA card can encode it, and from 2.1.69 HEVC sessions recover from lost packets by continuing from the last good picture.
- [Dual-GPU VR acceleration](dual_gpu.md) (2.1.1+): on a Windows or Linux host with two NVIDIA cards, each eye is rendered and encoded on its own card; "Automatic", "On" or "Off" in the headset. On Windows these sessions run on VipleStream's own OpenXR runtime (OpenVR games through OpenComposite, Direct3D 11 games through DXVK), OpenXR games included.
- Every PC VR launch falls back by itself when a way of running the game fails (two cards → one card → SteamVR on Windows), and the host remembers what works for each game and Steam build; the list can be cleared on the host's web page.
- Multi-link: one full copy of the stream per network link (home Wi-Fi, the headset hotspot to the host's adapter, Ethernet), with repair requests that follow the measured round trip.
- Full VR interface on the headset with one game list (no mode to pick), a video player that lowers the quality of videos shared by the PC when the connection is too slow, a stream status panel that explains stutters, Frame controllers exposed as Frame controllers (with hand skeleton, 2.0.68+), Xbox controller mode with steering-wheel emulation, headset microphone, a network test that chooses between home Wi-Fi and the adapter, low-battery icon.
- Coexists with Steam's own streaming: when Steam Link asks for SteamVR, the host hands it over.

**Networking**
- NAT traversal without port forwarding (STUN, relay signalling, RTSP-over-WebSocket, UDP hole punching, PSK).
- 2D streams on the local network use the same multi-link automatically (Windows host, PC and Steam Frame clients). MP-QUIC multi-path with failover and path regain is an option for the other cases (Windows hosts, off by default); it falls back to ENet against upstream peers, and when a stream stalls for about 6 seconds.
- Adaptive bitrate driven by delay trend and loss classification; Tailscale relay-to-direct recovery.

**Image**
- Frame interpolation for 2D streams (FRUC): "Server-assisted" (the host computes motion before encoding, light on any client GPU; the default interpolation method on Windows and Linux clients, an option on Android; on Windows with either the Direct3D 11 or the Vulkan renderer), plus the client's own engines on Windows (D3D11: generic compute, NVIDIA Optical Flow; Vulkan renderer), Linux (Vulkan) and Android (OpenGL ES; Vulkan is experimental). 2x by default, 3x as an option for 90 FPS and more ("Interpolation ratio" on the desktop, "Triple frame interpolation" on Android).
- HDR; 4:4:4 colour, also from Linux hosts with an NVIDIA card (HEVC and H.264); PyroWave wavelet codec for very low latency on a local network (chosen by hand, never picked automatically; Windows, Linux and Steam Frame clients).

**Steam & host**
- Steam library auto-import with playtime and last-played sorting; switch the host's Steam account from the client.
- Ending an app closes the Steam game gracefully; Steam Controller native HID passthrough; automatic updates on every platform (host, PC, Android, Steam Frame); file transfer during a stream.
- [Streaming in a web browser](usage.md#streaming-in-a-web-browser-cars-tvs-someone-elses-computer), for devices that cannot install a client (a car's browser, a TV): off by default; pairing with an 8-digit code, touch, keyboard and gamepads, a phone as the remote; video goes over HTTPS and moves to WebRTC when a direct path exists.
- A random shortcut or gesture tip while a stream starts or reconnects, chosen for the device in use (keyboard, gamepad, touch, glasses, headset controllers); in the headset it stays up on the loading screen (from 2.1.188).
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
                                      │ WebSocket (wss://; ws:// only on private networks)
                              ┌───────┴────────┐
                              │  Relay server  │
                              │ relay_server.py│
                              └────────────────┘
```

## Security notes

- **Pairing unchanged:** the PIN pairing flow and client certificate trust chain are the same as upstream. From 2.1.1 the host, like current upstream, accepts a client certificate only if it exactly matches a paired one.
- **Relay authentication:** from 2.1.27 the relay only starts with a PSK and TLS (except with options meant for testing or for a TLS proxy in front of it). With a PSK, every connection must present `HMAC-SHA256(psk, uuid)[:16]`. No keys or relay addresses are stored in the source. From 2.1.1, requests that reach the host through the relay (app list, launch, resume, quit, full host details) must also be signed by a paired client, as on a direct connection; older clients can still see the host through the relay but cannot start a stream. When the host, the PC client and the relay are all 2.1.139 or later, each side of a UDP tunnel has its own keys, and repeated packets are dropped.
- **Relay TLS:** the relay connection is checked against the system CA store and host name; a self-signed relay certificate is pinned by SHA-256 on first use. Android already did this; the Windows client does it from 2.1.1. From 2.1.27 clients refuse plain `ws://` relays unless the address is the same computer or an IP address in a private network or Tailscale. The game stream itself keeps Moonlight's certificate pinning; with MP-QUIC, the client also checks the host's QUIC certificate (2.1.27+ on both sides; not for sessions started through a relay).
- **Streams (2.1.139):** when both sides are 2.1.139 or later, an MP-QUIC connection has to prove which stream it belongs to, with a key exchanged over the paired connection; older clients can still connect without it. The control connection drops packets from other addresses while the real client is active.
- **Shared folders (2.1.139):** links inside a shared folder that lead outside it are not followed, for listing, playing, thumbnails and conversion.
- **Limits (2.1.1):** the host's HTTP ports limit request sizes, connections per address and connections in total.
- **Host privileges (2.1.1):** the Linux server keeps the extra permission that screen capture needs only on its capture thread; the Windows server no longer installs the Steam Controller forwarding driver by itself (the installer does, or `sc_hid_auto_install = enabled`).
- **VR sessions on VipleStream's runtime (2.1.1):** what the host switches for a session (the VR runtime settings, a Vulkan layer for that game only, DXVK next to the game on Windows) is put back when the session ends, or at the next start after a crash; files a game ships itself are never replaced. See [Dual-GPU VR acceleration](dual_gpu.md).
- **Steam credentials:** the host never sees your Steam password. Account switching only runs `steam.exe -login <account>`, which relies on Steam's own remembered sign-in.
- **Hotspot keys:** the headset passes its hotspot details to the host over the encrypted control channel; keys are never written to logs.
- **Web UI and launching (2.0.318):** first-time account setup is only accepted from the host computer itself (2.1.27; headless hosts use `--creds`); changes requested by other websites are refused (2.1.27); repeated wrong logins from one address are locked out for a while; when two devices are waiting for a PIN at once the PIN is refused instead of guessed; the host's plain-HTTP `/applist`, `/launch`, `/resume` and `/cancel` only accept the host's own relay connection; when the host's `relay_psk` is empty, launching, resuming or quitting apps through the relay is refused.
