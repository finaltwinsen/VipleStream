# VipleStream — Using it

**English** · [繁體中文](usage.zh-TW.md)

Part of the [VipleStream README](../README.md). Pairing, streaming, the Steam Frame, dual-GPU VR acceleration, and playing from outside your home network.

## Pair once

1. In the client, add the host. It usually appears by itself on the same network; otherwise press **+** (*Add PC manually*) and type the host's address.
2. The client shows a 4-digit PIN. On the host's Web UI (`https://<host>:47990`) open **PIN** and enter it.
3. The host appears with its apps; installed Steam games are listed automatically. Each device pairs once.

## Stream

Pick the host, then an app (**Desktop** streams the whole screen). Resolution, frame rate, bitrate, codec and frame interpolation are in **Settings**; the defaults are a good start.

| Input | End the stream |
|---|---|
| Keyboard | `Ctrl+Alt+Shift+Q` |
| Gamepad | hold `Start+Select+L1+R1` |
| Steam Frame controllers | hold `A+X+trigger+grip` (A and X are both on the right controller) |

## On the Steam Frame

VipleStream opens in its own VR interface (laser pointer: trigger = click, grip = right click, B = back). There is no mode to pick: choose a host and you get one list with its games, **Desktop**, **SteamVR Home** and a **Video** tile. What you pick decides how it opens.

What each kind of tile does, video controls, Xbox controller mode, VR shortcuts, the steering wheel, the virtual keyboard, VR settings and the low-battery warning are in the [Steam Frame user guide](steam_frame_usage.md).

To leave a desktop or VR stream, hold **A+X+trigger+grip**; you return to the VipleStream interface. If SteamVR opens the Steam menu over a new session, press the Steam button to close it.

More: [`docs/setup_guide.md`](setup_guide.md) (configuration and troubleshooting) · [`docs/steam_frame_client.md`](steam_frame_client.md) (headset client) · [`docs/steamvr_driver.md`](steamvr_driver.md) (VR on the host) · [`docs/steam_frame_usage.md`](steam_frame_usage.md) (using the headset) · [`docs/install.md`](install.md) (install details).

## Dual-GPU VR acceleration (ODD-EYE DRIVE, 2.1.1+)

A Windows or Linux host with two NVIDIA cards can render and encode each eye on its own card. On the Steam Frame, choose **Settings → VR Streaming (Steam Frame) → Dual-GPU VR acceleration**: **Automatic** (default) uses two cards for the games on its list when the host's cards are suitable, **On** also tries other games and cards of different speed, **Off** always uses one card. If a game does not work or is slower on two cards, the host goes back to one card by itself and remembers it; the VR page of the host's web settings lists these games under **VR game compatibility**, where **Clear** lets a game try again. The list, the games we tested, what the host needs and measured frame rates are in [`docs/dual_gpu.md`](dual_gpu.md).

## Playing from outside

- **Tailscale (recommended):** install Tailscale on the host and the client. The host advertises its Tailscale address, and clients remember it as a fallback, so the same pairing works at home and away. If the connection falls back to a Tailscale relay (DERP), VipleStream keeps streaming and switches back to a direct path when one becomes available.
- **Relay server (no VPN):** run `tools/viplestream-relay/relay_server.py` on an always-on machine with a public address (TLS can be terminated by Cloudflare Tunnel or nginx). Enter its address on the host (`relay_url`, web UI Network tab: *Signaling Relay URL*) and in the client's settings (desktop: *NAT Traversal (Signaling Relay)*; Android: *Relay Server URL*). The client then finds the host through the relay, tunnels the RTSP handshake over one WebSocket, and punches a direct UDP path for video, audio and input. Start the relay with a pre-shared key (`--psk`) and enter the same key on the host (`relay_psk`) and in the client (*Relay PSK*); without one the relay accepts anyone who knows the host's UUID, and the host will not launch apps through it. From 2.1.1 the host also requires every request that arrives through the relay (app list, launch, resume, quit, full host info) to be signed with the key of a paired client, so pair the client on the local network first and update the clients together with the host; older clients can still see the host through the relay but cannot start a stream through it.
- **VR over the internet:** works, but a relayed path adds latency; the client measures the round trip before entering VR and tells you when it is too slow.
