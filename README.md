# VipleStream

<a id="en"></a><a id="zh-tw"></a>**English** · [繁體中文](README.zh-TW.md)

A self-hosted game-streaming stack for Windows, Linux, Android and the **Steam Frame** headset. It is a fork of [Sunshine](https://github.com/LizardByte/Sunshine) (host) and [Moonlight](https://github.com/moonlight-stream) (clients), extended with PC VR streaming to the Steam Frame, internet play without port forwarding, multi-path networking, frame interpolation and Steam integration. It stays wire-compatible with upstream Sunshine and Moonlight.

> **Download:** [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest). Every release ships all parts at one version number; update them together.

**Contents:** [Comparison](#comparison) · [Components](#components) · [Install](#install) · [Using it](#using-it) · [Playing from outside](#playing-from-outside) · [Features](#features-beyond-upstream) · [Architecture](#architecture) · [Security](#security-notes) · [Version highlights](#version-highlights) · [License](#license)

## Comparison

How VipleStream compares with Steam's built-in streaming (Steam Link / Remote Play, including PC VR streaming to the Steam Frame) and with upstream Sunshine + Moonlight. Steam changes often; the Steam column is based on Valve's published pages and release notes, not our own tests. (As of 2026-11-05.)

| | VipleStream | Steam built-in | Sunshine + Moonlight |
|---|---|---|---|
| **Source / license** | Open source, GPL-3.0, self-hosted | Proprietary, needs a Steam account | Open source, GPL-3.0 |
| **Host OS** | Windows (2D + VR), Linux (2D) | 2D: Windows, macOS, Linux<br>VR to Steam Frame: Windows (desktop Linux "not fully supported" yet) | Windows, Linux, macOS 15+ |
| **Clients** | Windows, Linux x64, Android 9+, Steam Frame | Steam Link app: Windows, macOS, Linux, Android (incl. TV), iOS / Apple TV / Vision Pro, Raspberry Pi, Meta Quest; Steam Frame | Many platforms (incl. iOS, Apple TV, Chromebook, Raspberry Pi) |
| **PC VR to Steam Frame** | ✓ own SteamVR driver | ✓ | — |
| **Eye-tracked foveated encoding** | ✓ | ✓ | — |
| **Streams any app or the whole desktop** | ✓ | ✓ | ✓ |
| **Internet play without port forwarding or VPN** | ✓ relay + UDP hole punching; Tailscale-aware | ✓ 2D (Remote Play); VR: home network only (no official internet VR) | Needs port forwarding, UPnP or a VPN |
| **Several network paths at once** | ✓ 2D: one full copy per link on the local network (automatic; Windows host, PC and Steam Frame clients), otherwise MP-QUIC multi-path when "Enable MP-QUIC multipath transport" is on; VR: one full copy per link | ✓ VR: adapter + Wi-Fi | — |
| **Adaptive bitrate** | ✓ delay trend + loss type | ✓ automatic bitrate selection | — (fixed bitrate) |
| **Frame interpolation** | ✓ 2D: Windows (D3D11 / Vulkan), Linux (Vulkan), Android<br>✓ VR: half-rate stream with the in-between frames synthesized on the headset | 2D: —<br>VR: not stated for streaming (SteamVR has Motion Smoothing; Valve does not say whether it applies when streaming to the Frame) | — |
| **Steam library auto-import, account switching** | ✓ | (native) | Manual app list |
| **Frame controllers as a gamepad in VR games that ignore VR controllers** | ✓ virtual Xbox 360 pad, chosen from the game's Steam store category, 2.0.68+ | ✓ generic gamepad, SteamVR 2.18+ (Oct 2026); Valve has not said how games are detected | — |
| **Video player in the headset (files, PC folders, URLs, YouTube; 2D/3D/180°/360°)** | ✓ | No built-in player documented for the Frame (SteamVR Media Player is a PC feature); third-party apps exist | — |
| **Low-battery warning in the headset while streaming** | ✓ icon + beep at 15 %, 2.0.70+ | No in-VR warning documented; battery % in the dashboard bar | — |
| **Steam Controller passthrough (native HID)** | ✓ | ✓ | — |
| **Works with upstream Moonlight / Sunshine** | ✓ | — | ✓ |
| **UI languages** | 30 (incl. Traditional Chinese) | 29 | Moonlight-Qt 30; Sunshine web UI 19 |

### Which one should I use?

- **Steam built-in** is the zero-setup choice when you only play Steam games at home and are happy with what it offers.
- **VipleStream** fits when you want to play from outside without opening ports, use several networks at once, stream to Android or Linux devices, get frame interpolation in 2D and in VR, or watch videos in the headset. It also helps when you want to see and tune everything yourself (logs, host settings, source).
- **Sunshine + Moonlight** is the choice for the widest range of client devices (iOS, Apple TV, smart TVs). VipleStream clients and hosts interoperate with them.

## Components

| Component | Replaces | Platform | Download this | Installed to |
|---|---|---|---|---|
| **VipleStream-Server** | Sunshine | Windows x64 | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream-Server\` (service `VipleStreamServer`) |
| | | Linux x64 (Ubuntu 26.04) | `VipleStream-Server-X.Y.Z-linux-x64.deb` | `/usr/bin/viplestream-server` (systemd user service) |
| **VipleStream** (PC client) | Moonlight-Qt | Windows x64 | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream\` |
| | | Linux x64 (Ubuntu 26.04 or newer) | `VipleStream-Client-X.Y.Z-linux-x64.deb` | `/opt/viplestream` |
| **VipleStream Android** | Moonlight-Android | Android 9+ | `VipleStream-Android-X.Y.Z-android-arm.apk` (`com.piinsta`) | sideload |
| **VipleStream for Steam Frame** | — | Steam Frame (Linux arm64) | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | per-user Flatpak |
| **viplestream-relay** | — | any, Python 3.7+ | `tools/viplestream-relay/relay_server.py` (source only) | an always-on machine |

Each row is **one file** from the [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest). The release page also carries portable builds and separate parts (`.zip`, `.AppImage`, `.flatpak`, the Steam Frame install script, the Windows drivers); self-update uses those, and they are there if you prefer to install by hand — see [Installing by hand](#manual-en).

This release also ships the previous shorter names for the Windows portable zips, the Android apk, and the Steam Frame `.run` and install script. Those copies are the same bytes. Installs from v2.0.338 or earlier only look up the shorter names, so they can still update themselves.

The protocol (`_nvstream._tcp` mDNS, `/serverinfo`, `/launch`, `/applist`, RTSP, client certificates) is unchanged from upstream. VipleStream-only features are hidden automatically when the other side is plain Sunshine or Moonlight.

## Install

The **host** is the PC that runs your games; every device you play on is a **client**. Install one file on each.

### Host on Windows

Windows 10/11 with an NVIDIA, AMD or Intel GPU that has a hardware video encoder.

1. Run `VipleStream-Server-X.Y.Z-windows-x64-setup.exe`. It registers the service, adds firewall rules, installs ViGEmBus (for the Xbox controller mode) and the Steam Controller passthrough driver, and asks once about anonymous logs. Clearing the Steam Controller checkbox only skips it during setup: the server still installs the driver the first time a client forwards a Steam Controller.
2. Open `https://localhost:47990`, accept the self-signed certificate warning, and create the Web UI login.

Optional extras:

- *VR on the Steam Frame:* install Steam and SteamVR, and keep a Windows user signed in and unlocked (VR refuses to start on the lock screen or when nobody is at the console). The server installs and registers its own SteamVR driver when a VR session starts.

**Updating:** automatic by default. The server checks GitHub once a day and installs a new version, verified against its sha256, once nobody has streamed for 10 minutes. Change this under **Automatic updates** in the Web UI (General tab): off, notify only, or install automatically. You can also right-click the tray icon → **Check for updates...**.

### Host on Linux

Ubuntu 26.04 x64. 2D streaming only (VR streaming needs a Windows host).

```bash
sudo apt install ./VipleStream-Server-X.Y.Z-linux-x64.deb
```

The package enables a systemd user service for the installing user, and enables lingering; the unit is tied to the graphical session, so the server starts once that user is logged into a desktop session. The Web UI is at `https://localhost:47990`. On a headless GNOME/Wayland host, set `capture = kms`.

### Clients

| Device | Install |
|---|---|
| Windows | Run `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`. |
| Linux x64 (Ubuntu 26.04 or newer) | `sudo apt install ./VipleStream-Client-X.Y.Z-linux-x64.deb` |
| Android 9+ | Open `VipleStream-Android-X.Y.Z-android-arm.apk` on the device and allow the install (or `adb install -r`). |
| Steam Frame | One file, see below. |

Clients update themselves by default: on Windows and Linux (the `.deb` and the AppImage) they download, verify and install a new version when they start (never during a stream; the `.deb` asks for an administrator password to install it); Android downloads it on an unmetered network and asks you to tap **Install** (the first time, allow VipleStream to install apps). Change this under **App updates** in the settings.

<a id="antivirus-en"></a>
### If antivirus removes VipleStream on Windows

The Windows builds are not code-signed yet, and Microsoft Defender has a few times flagged `VipleStream.exe` by mistake some time after a self-update. Install the latest release again and compare the file's SHA-256 with the release page; the full steps are in [`docs/install.md`](docs/install.md#antivirus-en).

### Steam Frame headset

1. Copy `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` to the headset and open a terminal in that folder (desktop mode, or SSH with Developer Mode on).
2. Run it as your normal user (no `sudo`), with Steam running:
   ```bash
   bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run
   ```
   It installs the client, sets up and checks the launcher, and adds **VipleStream** to your Steam library. The first install also downloads the KDE runtime from Flathub.
3. Launch **VipleStream** from your Steam library inside the headset.

Do not install the `.flatpak` with `flatpak install` alone. That only gives you the virtual screen: Flatpak always runs apps in their own process-ID sandbox, and the headset's SteamVR cannot work with an app inside one, so VipleStream turns VR and Video off. The installer adds a launcher that drops only that one isolation (the rest of the Flatpak sandbox stays) and gives access to SteamVR.

**Updating:** automatic. The installer sets up a background check (every 6 hours) that downloads the new release, verifies it, and installs it while VipleStream is closed. To update right away, run the new release's `.run` file the same way. Choose **App updates** in VipleStream's settings to turn this off. **Removing:** `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run --uninstall`, then delete the shortcut from your Steam library.

<a id="manual-en"></a>
### Installing by hand

Only if you cannot or do not want to use the installers: a Windows host from the zip, portable clients, and the Steam Frame from its two separate files are in [`docs/install.md`](docs/install.md#manual-en).

## Using it

### Pair once

1. In the client, add the host. It usually appears by itself on the same network; otherwise press **+** (*Add PC manually*) and type the host's address.
2. The client shows a 4-digit PIN. On the host's Web UI (`https://<host>:47990`) open **PIN** and enter it.
3. The host appears with its apps; installed Steam games are listed automatically. Each device pairs once.

### Stream

Pick the host, then an app (**Desktop** streams the whole screen). Resolution, frame rate, bitrate, codec and frame interpolation are in **Settings**; the defaults are a good start.

| Input | End the stream |
|---|---|
| Keyboard | `Ctrl+Alt+Shift+Q` |
| Gamepad | hold `Start+Select+L1+R1` |
| Steam Frame controllers | hold `A+X+trigger+grip` (A and X are both on the right controller) |

### On the Steam Frame

VipleStream opens in its own VR interface (laser pointer: trigger = click, grip = right click, B = back). There is no mode to pick: choose a host and you get one list with its games, **Desktop**, **SteamVR Home** and a **Video** tile. What you pick decides how it opens.

What each kind of tile does, video controls, Xbox controller mode, VR shortcuts, the steering wheel, the virtual keyboard, VR settings and the low-battery warning are in the [Steam Frame user guide](docs/steam_frame_usage.md).

To leave a desktop or VR stream, hold **A+X+trigger+grip**; you return to the VipleStream interface. If SteamVR opens the Steam menu over a new session, press the Steam button to close it.

More: [`docs/setup_guide.md`](docs/setup_guide.md) (configuration and troubleshooting) · [`docs/steam_frame_client.md`](docs/steam_frame_client.md) (headset client) · [`docs/steamvr_driver.md`](docs/steamvr_driver.md) (VR on the host) · [`docs/steam_frame_usage.md`](docs/steam_frame_usage.md) (using the headset) · [`docs/install.md`](docs/install.md) (install details).

### One GPU per eye on a Linux host (ODD-EYE DRIVE, 2.0.490+)

A Linux host with two NVIDIA cards of the same model can render and encode each eye on its own card. It turns on by itself for the VR games on its list; the list, the host settings and measured frame rates are in [`docs/dual_gpu.md`](docs/dual_gpu.md).

## Playing from outside

- **Tailscale (recommended):** install Tailscale on the host and the client. The host advertises its Tailscale address, and clients remember it as a fallback, so the same pairing works at home and away. If the connection falls back to a Tailscale relay (DERP), VipleStream keeps streaming and switches back to a direct path when one becomes available.
- **Relay server (no VPN):** run `tools/viplestream-relay/relay_server.py` on an always-on machine with a public address (TLS can be terminated by Cloudflare Tunnel or nginx). Enter its address on the host (`relay_url`, web UI Network tab: *Signaling Relay URL*) and in the client's settings (desktop: *NAT Traversal (Signaling Relay)*; Android: *Relay Server URL*). The client then finds the host through the relay, tunnels the RTSP handshake over one WebSocket, and punches a direct UDP path for video, audio and input. Start the relay with a pre-shared key (`--psk`) and enter the same key on the host (`relay_psk`) and in the client (*Relay PSK*); without one the relay accepts anyone who knows the host's UUID, and the host will not launch apps through it.
- **VR over the internet:** works, but a relayed path adds latency; the client measures the round trip before entering VR and tells you when it is too slow.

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

## Version highlights

| Version | Highlights |
|---|---|
| **2.0.417** | Server-assisted frame interpolation for flat streams (the host computes motion before encoding, so any client GPU, integrated ones included, can interpolate; Windows, Linux and Android clients, Windows and Linux hosts; the default interpolation method on Windows and Linux clients and an option on Android; turns itself off when the host or client is too slow); server-assisted motion vectors for half-rate VR on the Steam Frame (lower headset GPU load and power); automatic per-game VR render scale; sharper upscaling of low-resolution streams chosen by measured GPU cost; resizable virtual screen and an on-screen shortcut list in headset 2D streaming; video mode detects the VR format from the picture; "Desktop mode" and "Report a problem" in the clients; the Linux host wakes sleeping screens before capture; fewer needless frame drops on connections that deliver packets out of order; release files switch to one naming pattern (old names uploaded once more) |
| **2.0.338** | One game list on the Steam Frame (no mode to pick first: VR-only games go into VR, games that work both ways ask once, the rest open on the virtual screen); flat games that become VR through an injector such as UEVR can be started from the headset (`vr_launch_hooks`, Touch-style controllers, the desktop game theater kept closed); VR frame synthesis with game motion vectors uses depth and keeps moving when the game is slower than the stream; flat-screen streams no longer send more frames than requested; both ends of a stream share an id in anonymous logs, and failed uploads are sent later |
| **2.0.318** | Game motion vectors for VR frame synthesis (the headset can use the game's own motion vectors for its in-between frames and keeps HUDs from smearing; needs the UEVR plugin built from `Sunshine/tools/uevr_mv_plugin`, not included in the release yet); flat-screen static pictures now reach the requested frame rate (64 → 144 fps); precise timers for delayed input work; a full security and robustness review (web UI first-time setup, login lockout, PIN with two pending pairings, launch only via relay token, relay PSK required to launch, encoder teardown and capture-error recovery, idle power use); **desktop client self-update was broken in 2.0.285 — update it by hand once**; anonymous logs mask user and device names more thoroughly. |
| **2.0.285** | VITURE Beast glasses on Android: SteamVR games in 3D side by side with head tracking from the glasses (no VRto3D needed), adaptive gyro drift and noise handling remembered per pair of glasses, head-pose prediction plus rotational timewarp on the phone, an on-screen trigger button; Meta Quest client groundwork; optional anonymous log upload (the host, Android and desktop clients ask once at first start); installers for the Windows server (registers the service, firewall rules and ViGEmBus), the Windows client and a Linux client .deb, and a single-file Steam Frame installer; automatic updates checked end to end; streaming after Remote Desktop was closed (the disconnected session is moved back to the console and locked); Intel QSV bitrate changes fixed; Steam Streaming Speakers installed automatically again. |
| **2.0.270** | A stream control menu on the host replaces the Windows power menu during flat-screen streams (disconnect, quit app, lock, sleep, shut down, restart), also for clicks coming from a Steam Controller; flat-screen streams re-request lost packets instead of freezing, send a key frame 250 ms after a loss and lower the bitrate from the host's own send statistics; flat-screen multi-link on the local network; VR at home raises the bitrate while the picture can still improve (100–150 Mbps in our test) and the headset sharpens the picture; the headset hotspot is opened when the app starts, reports its state both ways and backs off from hosts that cannot join; file management in video mode; headset keyboard with Caps lock, a number pad and a 中/英 key that switches the host's input method by state; Windows server download 39 → 22 MiB; three review rounds of fixes. |

Older versions: [`docs/version_history.md`](docs/version_history.md).

Full notes: [Releases](https://github.com/finaltwinsen/VipleStream/releases) and `git log`.

## License

VipleStream is licensed under **GPL-3.0** ([LICENSE](LICENSE)), the same license as its upstream components:

- [Sunshine](https://github.com/LizardByte/Sunshine) — GPL-3.0
- [Moonlight](https://github.com/moonlight-stream/moonlight-qt) — GPL-3.0
- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — GPL-3.0

The server, Qt client, Android client, build scripts, relay server and the bundled `moonlight-common-c` are all GPL-3.0; other bundled third-party libraries keep their own licenses. The SteamVR driver's hand-skeleton code is adapted from Valve's OpenVR SDK sample (BSD-3-Clause).
