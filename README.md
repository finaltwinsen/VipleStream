# VipleStream

<a id="en"></a>**English** · [繁體中文](#zh-tw)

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

The Windows builds are not code-signed yet, and Microsoft Defender has a few times flagged `VipleStream.exe` as malware some time after a self-update. These were machine-learning verdicts (the name ends in `!ml`, for example `Trojan:Win32/Bearfoos.A!ml`) on one file of one version, and they have been false positives. The usual sign is that VipleStream no longer starts, or its shortcut points to a file that is gone. If that happens:

1. **Install the latest release again.** Download `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` from the [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest) and run it over the old install. A verdict applies to one version; a newer build is normally not affected. Paired PCs and settings are kept: they live in your Windows user profile, not in the install folder.
2. **Check that the file is ours** before you allow anything. The release page shows a `sha256` for every file; compare it with `Get-FileHash .\VipleStream-Client-X.Y.Z-windows-x64-setup.exe` in PowerShell. Only use files from this repository's release page.
3. **If the newest release is the one being removed**, open **Windows Security → Virus & threat protection → Protection history**, select the entry, and choose **Actions → Restore** (or **Allow on device** if the file was blocked but not removed). Do this only after step 2 matched. Do not turn antivirus off.
4. **Tell us.** Open an [issue](https://github.com/finaltwinsen/VipleStream/issues) with the detection name, the file name, the VipleStream version and the SHA-256. You can also report the file to Microsoft as incorrectly detected at <https://www.microsoft.com/wdsi/filesubmission>; each report helps the verdict get cleared for everyone.

Other antivirus products can do the same to new, unsigned programs; the same steps apply, using that product's quarantine and false-positive report.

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

You only need this if you cannot or do not want to use the installers.

<details>
<summary>Windows host from the zip</summary>

1. Extract `VipleStream-Server-X.Y.Z-windows-x64.zip` to `C:\Program Files\VipleStream-Server\`.
2. In an **Administrator** PowerShell, register the service and allow it through the firewall:
   ```powershell
   cd "C:\Program Files\VipleStream-Server"
   New-Item -ItemType Directory tools -Force | Out-Null
   Copy-Item viplestream-svc.exe tools\      # the service wrapper lives one folder below
   New-Service -Name VipleStreamServer -DisplayName "VipleStream Server" -StartupType Automatic `
     -BinaryPathName '"C:\Program Files\VipleStream-Server\tools\viplestream-svc.exe"'
   New-NetFirewallRule -DisplayName "VipleStream Server" -Direction Inbound -Action Allow `
     -Program "C:\Program Files\VipleStream-Server\viplestream-server.exe"
   Start-Service VipleStreamServer
   ```
3. Open `https://localhost:47990` and create the Web UI login. Settings are stored in `config\sunshine.conf`.
4. The Xbox controller mode needs [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases) on the host (the installer adds it for you; the zip does not).
5. You do not need to install the Steam Controller passthrough driver by hand. The server installs it the first time it sees a Steam Controller. To install it beforehand, run `.\Install-VipleSCHid.ps1` from that folder in an Administrator PowerShell.

</details>

<details>
<summary>Portable clients</summary>

- Windows: extract `VipleStream-Client-X.Y.Z-windows-x64.zip` anywhere and run `VipleStream.exe` (no admin rights).
- Linux x64: `chmod +x VipleStream-Client-X.Y.Z-linux-x64.AppImage` and run it.

</details>

<details>
<summary>Steam Frame from the two separate files</summary>

Put `VipleStream-Client-X.Y.Z-linux-arm64.flatpak` and `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` in the same folder on the headset and run `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` as your normal user. This is what the `.run` file does for you. The same script is also attached as `VipleStream-SteamFrame-Install-X.Y.Z.sh`.

</details>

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

| You pick | What happens |
|---|---|
| A VR-only game, or **SteamVR Home** | Goes straight into VR: the host starts SteamVR and the game. Before starting, the client measures the round trip and waits if the connection is too slow for VR. If the host cannot stream VR right now, you are told why and the game is not started. |
| A game that works both flat and in VR | Asks once, **Play in VR** or **Play on virtual screen**, and remembers the answer for that game. |
| Any other game, or **Desktop** | Opens on a large virtual screen. |
| **Video** | Flat, 3D side-by-side / top-bottom, 180° and 360° videos from the headset, a URL, folders shared by a paired PC (turn off with `media_share = disabled`), or YouTube through the built-in browser's **Play in VR**. Built-in file manager: new folder, copy, move and delete on the headset and, when the PC allows it (`media_write = enabled`), in the shared folders (drives shared with `media_dirs = *` stay read-only). |

**Video controls:** A play/pause · B exit · trigger control bar · grip recentre · stick left/right ±10 s · stick up/down nearer/farther.

**Xbox controller mode (2.0.68+):** some VR games (for example Assetto Corsa, Assetto Corsa Competizione, GRIP) only read a gamepad or wheel, so VR controllers do nothing in them. When the running game's Steam store page does not list *Tracked Controller Support*, the host plugs in a virtual Xbox 360 controller and drives it from both Frame controllers (right A/B/X/Y, left d-pad, bumpers → LB/RB, triggers → LT/RT, sticks → LS/RS, right menu → Start, left view → Back). Hold **both menu buttons for 2 seconds** to switch by hand; the choice is remembered per game. Needs ViGEmBus on the host; turn it off with `vr_padmode = disabled`.

**VR shortcuts:** a Steam game that is not in Steam's VR list can still be started as VR. On the host, set `vr_shortcuts` (web UI, VR tab, or `sunshine.conf`). Entries are separated by semicolons: `<app id>[,auto|vr|xbox] [arguments]`, for example `593600,vr -pixarkvr`. `auto` uses the controller check above; `vr` always uses VR controllers; `xbox` always uses the virtual pad. Arguments are passed only for the VR launch (`steam.exe -applaunch`). The game's normal 2D launch is unchanged.

**Steering wheel (2.0.75+):** in Xbox controller mode you can steer by turning the two controllers like a wheel; the angle replaces the left stick's left/right. Turn it on in the settings, or press and hold both thumbsticks for 1.5 seconds during a stream, and pick the steering range (180° to 900°).

**Virtual keyboard and flat-screen streams (2.0.175+):** in a VR stream, hold **menu + grip on one hand for 1 second** to open a keyboard in front of you; point and pull the trigger to type on the host, and drag the white bar under it to move it. While it is open, controller buttons are not sent to the game. In a flat-screen stream on the headset the same two gestures as in VR work: both menu buttons for 2 seconds turns the controllers into an Xbox controller instead of a laser mouse, both thumbsticks for 1.5 seconds switches the steering wheel. Some racing games need their own input setting changed first (Assetto Corsa Competizione: Options → Controls → Driving control → gamepad). The **?** button in the toolbar lists every shortcut.

**VR settings (2.0.122):**
- **Sharper where you look (foveated streaming)** — Off / Small / Medium / Large. Each eye is sent as a reduced picture of the whole view plus a full-detail picture that follows your gaze (it stays straight ahead without eye tracking). Small is the default and draws the least headset power; a larger size keeps more detail away from where you look, at the cost of bandwidth, power and a little delay. Needs a 2.0.122 host.
- **Frame rate** — Automatic (half rate while the network is unstable, back to full by itself), Full, Half, or Half with synthesized in-between frames.
- **Test network** — streams a fixed clip from the host at rising resolutions, three ladders at 144 Hz (home Wi-Fi plus the adapter, adapter only, then home Wi-Fi plus the adapter again), and remembers whether to keep home Wi-Fi or use the adapter only. The host needs a test clip (`vr_netbench_clip`); none is shipped.
- **Send the headset microphone to the PC** — your voice arrives on the host's *Steam Streaming Microphone* device; select it in the game or voice chat app.
- **Recentre** — a SteamVR recentre (hold the Steam button) also re-places the VipleStream panels; in the VipleStream interface, hold the menu button for 1 second.

**Low battery (2.0.70+):** while streaming, a small battery icon appears at the top right of your view at 15 % or less (not charging), with one beep. Note that under a heavy streaming load the Frame can power off well above 15 % (see [SteamOS#3040](https://github.com/ValveSoftware/SteamOS/issues/3040)); keep a power bank at hand for long sessions.

To leave a desktop or VR stream, hold **A+X+trigger+grip**; you return to the VipleStream interface. If SteamVR opens the Steam menu over a new session, press the Steam button to close it.

More: [`docs/setup_guide.md`](docs/setup_guide.md) (configuration and troubleshooting) · [`docs/steam_frame_client.md`](docs/steam_frame_client.md) (headset client) · [`docs/steamvr_driver.md`](docs/steamvr_driver.md) (VR on the host).

### One GPU per eye on a Linux host (ODD-EYE DRIVE, 2.0.490+)

A Linux host with two NVIDIA cards of the same model can render and encode each eye on its own card. It turns on by itself for a VR game on the list below; any other game runs on one card as before. When a session starts in this mode the headset shows the ODD-EYE DRIVE intro instead of a black screen. If the second card fails during a session, the host falls back to one card and remembers it for that game.

Host settings (`sunshine.conf`): `vr_dual_gpu = auto` (default) or `disabled`; `vr_dual_gpu_try_unlisted = enabled` also tries games that are not on the list, with the cautious settings.

| Game | Steam app | Checked how |
|---|---|---|
| Eleven Table Tennis | 488310 | Played on the headset |
| The Thrill of the Fight | 494150 | Emulated headset, both eyes compared pixel by pixel |
| Moss | 846470 | Smoke test |
| Moss: Book II | 2059670 | Smoke test |
| PowerBeatsVR | 810500 | Smoke test |
| Toy Trains | 2494440 | Smoke test |
| Tiny Flock | 3133010 | Smoke test |
| Sword Trip | 2899670 | Smoke test |

A smoke test means five minutes on an emulated headset with both cards producing frames, no dropped frames and no GPU errors; the picture was only checked by eye. These games use cautious settings in which both cards still draw most of the scene, so the gain comes from capturing and encoding each eye on its own card.

**Measured frame rates (2026-12-08).** 2160×2160 per eye at 144 Hz, HEVC, on a real Steam Frame left unworn with a scripted head turning left and right. Each run starts with both cards below 62 °C and is measured for 90 seconds, starting 100 seconds after launch. *Rendered* is what the game delivers to the VR runtime; *sent* is what the host encodes and sends to the headset.

| Game (scene measured) | One card: rendered / sent | One card per eye: rendered / sent | Reaches 144 |
|---|---|---|---|
| Eleven Table Tennis (practice room) | 99.5 / 66.4 fps | 135.1 / 127.4 fps | No, 135 on average |
| The Thrill of the Fight (gym, before a fight) | 144.0 / 107.6 fps | 144.0 / 144.0 fps | Yes |
| PowerBeatsVR (opening scene, before a song) | 142.2 / 81.8 fps | 144.0 / 144.0 fps | Yes |

With one card the same card also encodes both eyes, and the stream did not keep up with the game even where the game itself reached 144. The other five games on the list have not been measured in both modes yet.

Test host, for reference: Intel Xeon E3-1230 v3 (4 cores / 8 threads, 2013), 32 GB RAM, two GeForce GTX 1660 Ti 6 GB, CachyOS (Linux 7.3), games through Proton, server 2.0.492, headset client 2.0.493 on the local network. During these runs the cards sat at 84–90 °C and the driver reported thermal slowdown in most samples, so read the numbers as a lower bound for this hardware.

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
| **2.0.206** | VR from outside over a VPN: lost packets re-requested on remote paths, packets spread out on lines with short gaps, half rate getting its full bitrate, the idle headset hotspot paused; controllers predicted to the displayed frame (bat path error 1.39 → 0.34 mm median over the VPN) with a trigger-held hand left steady; sharp centre and periphery moving together; at home the local address is preferred from the start, the headset hotspot switches on and off by itself and the host joins it in about 6 s instead of 20–30; a start-up crash on the headset fixed. |
| **2.0.175** | Virtual keyboard inside VR streams (draggable); Xbox controller and steering wheel modes for flat-screen streams on the Steam Frame; the slight picture shift every second or two in VR is gone; fewer bits spent on the periphery (32 Mbps per link in our table tennis test, headset decode 3.2 → 2.0 ms); shortcut list in the toolbar; a full code review worked through, with unpaired `/serverinfo` reduced to pairing fields, Steam account switching limited to the session owner, video sharing limited to one folder by default and updates verified by sha256; QUIC stalls on large frames fixed. |
| **2.0.122** | Steam Frame foveation rebuilt as two pictures per eye (a reduced full view plus a full-detail picture that follows the gaze) with an Off / Small / Medium / Large setting, taking headset power from about 13 W to under 10 W in our test; automatic half rate when the network is unstable; "Test network" in the headset settings; background Wi-Fi scans blocked while streaming; steering-wheel emulation; headset microphone; automatic updates on every platform; 2D bitrate fixes for congestion and a relative mouse that survives packet loss. |
| **2.0.63** | Automatic bitrate that adapts to the network (delay trend, loss type, QP-based cap); Tailscale relay-to-direct recovery during a stream; headset buffer fixed and switching between 1 and 2 frames automatically; a large batch of review fixes; Android minimum is now Android 9; Linux .deb depends on Ayatana AppIndicator. |
| **2.0.31** | Eye-tracked foveated encoding on the Steam Frame; faster pacing lock at session start; worn-tested VR settings become the defaults; links added mid-stream join multi-link; redundant haptics. |
| **2.0.25** | Fast VR bitrate drop and recovery on weak signal; Frame controllers exposed as Frame controllers; real play area and seated height; coexistence with Steam's built-in streaming. |
| **2.0.22** | Ending an app closes the Steam game; multi-path stability fixes; Android translations completed. |
| **2.0.9 – 2.0.11** | Full VR interface on the headset; VR-controller exit combo; reach the host from outside via its Tailscale address; video thumbnails; 30 languages. |
| **2.0.0 – 2.0.2** | Steam Frame client (VR, desktop and video mode) with the host's own SteamVR driver; headset installer script. |
| **1.x** | NAT traversal, MP-QUIC multi-path, FRUC, Steam library import and account switching, Steam Controller passthrough, Linux and Android ports. |

Full notes: [Releases](https://github.com/finaltwinsen/VipleStream/releases) and `git log`.

## License

VipleStream is licensed under **GPL-3.0** ([LICENSE](LICENSE)), the same license as its upstream components:

- [Sunshine](https://github.com/LizardByte/Sunshine) — GPL-3.0
- [Moonlight](https://github.com/moonlight-stream/moonlight-qt) — GPL-3.0
- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — GPL-3.0

The server, Qt client, Android client, build scripts, relay server and the bundled `moonlight-common-c` are all GPL-3.0; other bundled third-party libraries keep their own licenses. The SteamVR driver's hand-skeleton code is adapted from Valve's OpenVR SDK sample (BSD-3-Clause).

---

<a id="zh-tw"></a>

# 繁體中文

[English](#en) · **繁體中文**

自架的遊戲串流套件，支援 Windows、Linux、Android 與 **Steam Frame** 頭盔。以 [Sunshine](https://github.com/LizardByte/Sunshine)（主機端）與 [Moonlight](https://github.com/moonlight-stream)（用戶端）為基礎分支，加上 Steam Frame 的 PC VR 串流、不必設定連接埠轉送的外網連線、多路徑傳輸、補幀與 Steam 整合，並維持與原版 Sunshine／Moonlight 的通訊協定相容。

> **下載：** [最新版](https://github.com/finaltwinsen/VipleStream/releases/latest)。每次發佈的所有元件都是同一個版號，請一起更新。

**目錄：** [比較](#比較) · [元件](#元件) · [安裝](#安裝) · [使用](#使用) · [從外面連回家](#從外面連回家) · [功能](#比上游多的功能) · [架構](#架構) · [安全](#安全) · [版本摘要](#版本摘要) · [授權](#授權)

## 比較

VipleStream 與 Steam 內建串流（Steam Link／遠端暢玩，含串流到 Steam Frame 的 PC VR）以及原版 Sunshine＋Moonlight 的差異。Steam 常常更新；Steam 那欄依據 Valve 公開的頁面與更新說明，不是我們自己測的。（2026-11-05 的狀況）

| | VipleStream | Steam 內建串流 | Sunshine＋Moonlight |
|---|---|---|---|
| **原始碼／授權** | 開源 GPL-3.0、自架 | 封閉、需要 Steam 帳號 | 開源 GPL-3.0 |
| **主機系統** | Windows（2D＋VR）、Linux（2D） | 2D：Windows、macOS、Linux<br>串流到 Steam Frame 的 VR：Windows（桌機 Linux 官方說「尚未完整支援」） | Windows、Linux、macOS 15 以上 |
| **用戶端** | Windows、Linux x64、Android 9 以上、Steam Frame | Steam Link app：Windows、macOS、Linux、Android（含電視）、iOS／Apple TV／Vision Pro、樹莓派、Meta Quest；Steam Frame | 平台很多（含 iOS、Apple TV、Chromebook、樹莓派） |
| **Steam Frame 的 PC VR** | ✓ 自帶 SteamVR driver | ✓ | — |
| **眼動注視點編碼** | ✓ | ✓ | — |
| **串流任何程式或整個桌面** | ✓ | ✓ | ✓ |
| **外網免轉送連接埠、免 VPN** | ✓ 中繼＋UDP 打洞，認得 Tailscale | ✓ 2D（遠端暢玩）；VR 只在家用網路（官方沒有外網 VR） | 要轉送連接埠、UPnP 或 VPN |
| **同時走多條網路** | ✓ 2D：區域網路內自動每條連線各送一份（Windows 主機、電腦版與 Steam Frame 用戶端），其他情況可開啟「啟用 MP-QUIC 多路徑傳輸」走 MP-QUIC 多路徑；VR：每條連線各送一份 | ✓ VR：串流轉接器＋Wi-Fi | — |
| **自適應碼率** | ✓ 看延遲趨勢與丟包類型 | ✓ 自動選擇碼率 | —（固定碼率） |
| **補幀** | ✓ 2D：Windows（D3D11／Vulkan）、Linux（Vulkan）、Android<br>✓ VR：半速串流，由頭盔補出中間的畫面 | 2D：—<br>VR：官方資料沒有提到（SteamVR 有 Motion Smoothing，Valve 沒有說明串流到 Frame 時是否生效） | — |
| **自動匯入 Steam 遊戲、切換 Steam 帳號** | ✓ | （本來就是 Steam） | 手動加入程式 |
| **不用 VR 手把的 VR 遊戲把 Frame 手把當一般手把** | ✓ 虛擬 Xbox 360 手把，依遊戲的 Steam 商店分類自動判斷，2.0.68 起 | ✓ 通用手把，SteamVR 2.18 起（2026-10）；Valve 沒說明怎麼判斷遊戲 | — |
| **頭盔影片播放（本機、PC 資料夾、網址、YouTube；2D／3D／180°／360°）** | ✓ | 沒有 Frame 內建播放器的官方資料（SteamVR Media Player 是 PC 端功能）；有第三方 app | — |
| **串流中頭盔低電量提示** | ✓ 15% 顯示圖示並嘟一聲，2.0.70 起 | 沒有 VR 中低電量警告的官方資料；儀表板列會顯示電量百分比 | — |
| **Steam Controller 原生轉發** | ✓ | ✓ | — |
| **與原版 Moonlight／Sunshine 互通** | ✓ | — | ✓ |
| **介面語言** | 30 種（含繁體中文） | 29 種 | Moonlight-Qt 30 種；Sunshine 網頁介面 19 種 |

### 該用哪一個？

- **Steam 內建串流**：只在家玩 Steam 遊戲、現有功能就夠用時，免設定最省事。
- **VipleStream**：想從外面連回家又不想開連接埠、想同時用多條網路、要串流到 Android 或 Linux 裝置、2D 與 VR 都要補幀，或要在頭盔看影片時適合；想自己看 log、調主機設定、讀原始碼的也適合。
- **Sunshine＋Moonlight**：需要最多種用戶端（iOS、Apple TV、智慧電視）時。VipleStream 的主機與用戶端都能和它們互通。

## 元件

| 元件 | 取代 | 平台 | 下載這個 | 安裝位置 |
|---|---|---|---|---|
| **VipleStream-Server** | Sunshine | Windows x64 | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream-Server\`（服務 `VipleStreamServer`） |
| | | Linux x64（Ubuntu 26.04） | `VipleStream-Server-X.Y.Z-linux-x64.deb` | `/usr/bin/viplestream-server`（systemd 使用者服務） |
| **VipleStream**（電腦版用戶端） | Moonlight-Qt | Windows x64 | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream\` |
| | | Linux x64（Ubuntu 26.04 以上） | `VipleStream-Client-X.Y.Z-linux-x64.deb` | `/opt/viplestream` |
| **VipleStream Android** | Moonlight-Android | Android 9 以上 | `VipleStream-Android-X.Y.Z-android-arm.apk`（`com.piinsta`） | 側載 |
| **VipleStream for Steam Frame** | — | Steam Frame（Linux arm64） | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | 個人 Flatpak |
| **viplestream-relay** | — | 任何系統，Python 3.7 以上 | `tools/viplestream-relay/relay_server.py`（只有原始碼） | 一台常開的機器 |

每一列都是[最新 release](https://github.com/finaltwinsen/VipleStream/releases/latest) 裡的**一個檔案**。release 頁面上另外還有免安裝版與拆開的元件（`.zip`、`.AppImage`、`.flatpak`、Steam Frame 安裝腳本、Windows 驅動程式）：自動更新會用到它們，想手動安裝也可以用，見[手動安裝](#manual-zh)。

這一版也附上 Windows 免安裝 zip、Android apk、Steam Frame 的 `.run` 與安裝腳本的舊短檔名，內容與正規名相同。v2.0.338 與更早的已安裝程式只會找那些短檔名，所以仍能自動更新。

通訊協定（`_nvstream._tcp` mDNS、`/serverinfo`、`/launch`、`/applist`、RTSP、用戶端憑證）與上游相同。對方是原版 Sunshine 或 Moonlight 時，VipleStream 專屬功能會自動隱藏。

## 安裝

**主機（host）**是跑遊戲的電腦；你拿來玩的每台裝置都是**用戶端（client）**。每一台各裝一個檔案。

### Windows 主機

Windows 10／11，顯示卡（NVIDIA、AMD 或 Intel）要有硬體影像編碼器。

1. 執行 `VipleStream-Server-X.Y.Z-windows-x64-setup.exe`。它會註冊服務、加防火牆規則、安裝 ViGEmBus（Xbox 手把模式要用）與 Steam Controller 轉發驅動，並詢問一次是否提供匿名 log。取消勾選 Steam Controller 轉發驅動只是安裝時先不裝；之後第一次有用戶端轉發 Steam Controller 時，server 仍會自己安裝。
2. 開啟 `https://localhost:47990`，接受自簽憑證的警告，建立 Web UI 的帳號密碼。

選用項目：

- *要在 Steam Frame 玩 VR：* 裝好 Steam 與 SteamVR，並保持有 Windows 使用者登入且未鎖定（鎖定畫面或主控台沒有使用者時 VR 會拒絕開始）。VR 串流開始時，server 會自己部署並註冊 SteamVR driver，不必手動安裝。

**更新：** 預設自動更新。server 每天向 GitHub 檢查一次，有新版就在連續 10 分鐘沒有人串流時下載、用 sha256 驗證後安裝。可以在 Web UI 的 General 分頁「**自動更新**」改成關閉、只通知或自動安裝；也可以在系統匣圖示按右鍵 →「**Check for updates...**」手動檢查。

### Linux 主機

Ubuntu 26.04 x64，只支援 2D 串流（VR 串流需要 Windows 主機）。

```bash
sudo apt install ./VipleStream-Server-X.Y.Z-linux-x64.deb
```

安裝時會替安裝者啟用 systemd 使用者服務，並開啟 linger；這個服務掛在圖形工作階段上，要等該使用者登入桌面才會啟動。Web UI 在 `https://localhost:47990`。沒接螢幕的 GNOME／Wayland 主機請設 `capture = kms`。

### 用戶端

| 裝置 | 安裝 |
|---|---|
| Windows | 執行 `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`。 |
| Linux x64（Ubuntu 26.04 以上） | `sudo apt install ./VipleStream-Client-X.Y.Z-linux-x64.deb` |
| Android 9 以上 | 在裝置上開啟 `VipleStream-Android-X.Y.Z-android-arm.apk` 並允許安裝（或用 `adb install -r`）。 |
| Steam Frame | 一個檔案，見下方。 |

用戶端預設會自動更新：Windows 與 Linux（`.deb` 與 AppImage）啟動時下載、驗證並安裝新版（串流中不會；`.deb` 安裝時會要求輸入系統管理員密碼）；Android 在不計流量的網路下載好之後，請你按「**安裝**」（第一次要允許 VipleStream 安裝應用程式）。可以在設定的「**軟體更新**」修改。

<a id="antivirus-zh"></a>
### Windows 上被防毒軟體移走時

Windows 版目前還沒有程式碼簽章。Microsoft Defender 有幾次在自動更新之後一段時間，把 `VipleStream.exe` 判成惡意程式。這些都是機器學習的判定（名稱結尾是 `!ml`，例如 `Trojan:Win32/Bearfoos.A!ml`），只針對某一版的某一個檔，而且都是誤判。常見的狀況是 VipleStream 突然開不起來，或捷徑指到的檔案不見了。遇到時：

1. **重新安裝最新版。** 從[最新 release](https://github.com/finaltwinsen/VipleStream/releases/latest) 下載 `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`，直接裝在原本的位置上。判定只針對某一版，新版通常不受影響。已配對的電腦與設定存在 Windows 使用者設定檔裡，不在安裝資料夾，會保留。
2. **先確認檔案是我們發佈的**，再決定要不要放行。release 頁面上每個檔案都有 `sha256`；在 PowerShell 用 `Get-FileHash .\VipleStream-Client-X.Y.Z-windows-x64-setup.exe` 比對。只使用這個 repo 的 release 頁面提供的檔案。
3. **被移走的就是最新版時**，開啟「**Windows 安全性 → 病毒與威脅防護 → 保護歷程記錄**」，點那一筆，選「**動作 → 還原**」（檔案只是被擋下、沒有被移走時選「**允許在裝置上**」）。第 2 步比對相符才這樣做。不要關閉防毒軟體。
4. **告訴我們。** 開一個 [issue](https://github.com/finaltwinsen/VipleStream/issues)，附上偵測名稱、檔名、VipleStream 版號與 SHA-256。也可以到 <https://www.microsoft.com/wdsi/filesubmission> 向 Microsoft 回報誤判；每一筆回報都有助於讓所有人的判定解除。

其他防毒軟體也可能這樣對待新的、沒有簽章的程式；處理方式相同，改用該軟體的隔離區與誤判回報。

### Steam Frame 頭盔

1. 把 `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` 放到頭盔上，在那個資料夾開終端機（桌面模式，或開啟開發者模式後用 SSH）。
2. Steam 開著的情況下，以一般使用者執行（不要 `sudo`）：
   ```bash
   bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run
   ```
   它會安裝用戶端、設定並檢查啟動器，然後把 **VipleStream** 加進 Steam 收藏庫。第一次安裝會從 Flathub 下載 KDE runtime。
3. 在頭盔裡從 Steam 收藏庫開啟 **VipleStream**。

不要只用 `flatpak install` 裝 `.flatpak`。那樣只能用虛擬螢幕：Flatpak 一定會把程式放進獨立的行程 ID 沙盒，頭盔的 SteamVR 無法跟沙盒裡的程式合作，VipleStream 就會停用 VR 與影片。安裝程式會加一個啟動器，只拿掉這一項隔離（Flatpak 其他隔離不變），並開放 SteamVR 的存取。

**更新：** 自動更新。安裝程式會設定一個背景檢查（每 6 小時），在 VipleStream 關著時下載新版、驗證後安裝。想馬上更新就用同樣方式執行新版的 `.run`。在 VipleStream 的設定裡「**軟體更新**」可以關掉。**移除：** 執行 `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run --uninstall`，再從 Steam 收藏庫刪掉捷徑。

<a id="manual-zh"></a>
### 手動安裝

不能或不想用安裝程式時才需要看這一段。

<details>
<summary>用 zip 安裝 Windows 主機</summary>

1. 把 `VipleStream-Server-X.Y.Z-windows-x64.zip` 解壓縮到 `C:\Program Files\VipleStream-Server\`。
2. 用**系統管理員**身分開 PowerShell，註冊服務並允許通過防火牆：
   ```powershell
   cd "C:\Program Files\VipleStream-Server"
   New-Item -ItemType Directory tools -Force | Out-Null
   Copy-Item viplestream-svc.exe tools\      # 服務程式要放在下一層
   New-Service -Name VipleStreamServer -DisplayName "VipleStream Server" -StartupType Automatic `
     -BinaryPathName '"C:\Program Files\VipleStream-Server\tools\viplestream-svc.exe"'
   New-NetFirewallRule -DisplayName "VipleStream Server" -Direction Inbound -Action Allow `
     -Program "C:\Program Files\VipleStream-Server\viplestream-server.exe"
   Start-Service VipleStreamServer
   ```
3. 開啟 `https://localhost:47990`，建立 Web UI 的帳號密碼。設定存在 `config\sunshine.conf`。
4. 「Xbox 手把模式」需要在主機裝 [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases)（安裝程式會幫你裝，zip 不會）。
5. Steam Controller 轉發驅動不必手動裝。server 第一次遇到 Steam Controller 時會自己安裝。想先裝好，可以在這個資料夾用系統管理員 PowerShell 執行 `.\Install-VipleSCHid.ps1`。

</details>

<details>
<summary>免安裝的用戶端</summary>

- Windows：把 `VipleStream-Client-X.Y.Z-windows-x64.zip` 解壓縮到任何資料夾，執行 `VipleStream.exe`（不需要系統管理員權限）。
- Linux x64：`chmod +x VipleStream-Client-X.Y.Z-linux-x64.AppImage` 後直接執行。

</details>

<details>
<summary>用拆開的兩個檔案安裝 Steam Frame</summary>

把 `VipleStream-Client-X.Y.Z-linux-arm64.flatpak` 和 `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` 放在頭盔上的同一個資料夾，以一般使用者執行 `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh`。`.run` 做的就是這件事。同一份腳本也以 `VipleStream-SteamFrame-Install-X.Y.Z.sh` 再附一次。

</details>

## 使用

### 第一次配對

1. 在用戶端加入主機。同一個網路通常會自動出現；沒有的話按 **+**（手動新增電腦）輸入主機位址。
2. 用戶端會顯示 4 位數 PIN 碼，到主機的 Web UI（`https://<主機>:47990`）的 **PIN** 頁輸入。
3. 主機和它的程式會出現，已安裝的 Steam 遊戲會自動列出。每台裝置只要配對一次。

### 開始串流

選主機、再選程式（**Desktop** 是整個桌面）。解析度、更新率、碼率、編碼格式與補幀在**設定**裡，預設值就能用。

| 輸入 | 結束串流 |
|---|---|
| 鍵盤 | `Ctrl+Alt+Shift+Q` |
| 手把 | 按住 `Start+Select+L1+R1` |
| Steam Frame 手把 | 按住 `A+X+扳機+握把`（A 與 X 都在右手） |

### 在 Steam Frame 上

VipleStream 會開在自己的 VR 介面裡（雷射指標：扳機＝點選、握把＝右鍵、B＝返回）。不用先選模式：選好主機後只有一份清單，裡面有它的遊戲、**Desktop**、**SteamVR Home** 和一塊「**影片**」。點哪一個，就決定怎麼開。

| 你點的 | 會發生什麼 |
|---|---|
| 只能 VR 的遊戲，或 **SteamVR Home** | 直接進 VR：主機會啟動 SteamVR 和遊戲。開始前會先量往返時間，連線太慢時會先等。主機當下不能串 VR 時會顯示原因，不會啟動遊戲。 |
| 平面與 VR 都能玩的遊戲 | 問一次要「**在 VR 中遊玩**」還是「**在虛擬螢幕上遊玩**」，並記住這款遊戲的選擇。 |
| 其他遊戲，或 **Desktop** | 開在大型虛擬螢幕上。 |
| **影片** | 播放平面、3D 左右／上下、180°、360° 影片；來源可以是頭盔本機、網址、配對 PC 分享的資料夾（`media_share = disabled` 可關閉），或內建瀏覽器的「**在 VR 中遊玩**」（YouTube 等）。內建檔案管理：頭盔本機可新增資料夾、複製、移動、刪除；PC 允許時（`media_write = enabled`）分享的資料夾也可以（用 `media_dirs = *` 分享的磁碟機仍是唯讀）。 |

**影片的操作：** A 播放／暫停 · B 離開 · 扳機叫出控制列 · 握把重新置中 · 搖桿左右快轉 ±10 秒 · 搖桿上下調遠近。

**Xbox 手把模式（2.0.68 起）：** 有些 VR 遊戲（例如 Assetto Corsa、Assetto Corsa Competizione、GRIP）只讀手把或方向盤，VR 手把在裡面完全沒反應。執行中的遊戲在 Steam 商店沒有標「Tracked Controller Support」時，主機會插上一支虛擬 Xbox 360 手把，用兩支 Frame 手把操作（右手 A／B／X／Y、左手十字鍵、肩鍵→LB／RB、扳機→LT／RT、搖桿→LS／RS、右手 menu→Start、左手 view→Back）。**兩支選單鍵同時按住 2 秒**可以手動切換，每款遊戲會記住你的選擇。主機要裝 ViGEmBus；用 `vr_padmode = disabled` 可以關閉。

**VR 捷徑：** 不在 Steam VR 清單裡的 Steam 遊戲也可以當成 VR 啟動。在主機設定 `vr_shortcuts`（網頁設定的 VR 頁，或 `sunshine.conf`）。以分號分隔，每項 `<app id>[,auto|vr|xbox] [參數]`，例如 `593600,vr -pixarkvr`。`auto` 照上面的手把判斷；`vr` 一律用 VR 手把；`xbox` 一律用虛擬手把。參數只在 VR 啟動時經 `steam.exe -applaunch` 帶上，這個遊戲的一般 2D 啟動不變。

**方向盤（2.0.75 起）：** Xbox 手把模式下，可以把兩支手把像握方向盤一樣轉動來轉向，角度取代左搖桿的左右。在設定頁打開，或串流中同時按住兩支搖桿 1.5 秒切換；轉向角度可選（180°～900°）。

**虛擬鍵盤與 2D 串流（2.0.175 起）：** VR 串流中**同一手的選單鍵＋握把按住 1 秒**，面前會出現鍵盤；指著鍵扣扳機就是在主機上打字，拖鍵盤下方的白條可以移動它。鍵盤開著時控制器的按鍵不會送給遊戲。頭盔上的 2D 串流用和 VR 相同的兩個操作：兩支選單鍵 2 秒把控制器從雷射滑鼠變成 Xbox 手把，兩支搖桿 1.5 秒切換方向盤。有些賽車遊戲要先改遊戲自己的輸入設定（Assetto Corsa Competizione：選項 → 控制 → DRIVING CONTROL → 手柄）。工具列的 **?** 鍵會列出所有快捷鍵。

**VR 設定（2.0.122）：**
- **視線所在更清晰（注視點串流）**——關閉／小／中／大。每隻眼睛送兩張畫面：整個視野縮小的一張，加上跟著視線走、保留完整細節的一張（沒有眼動追蹤時固定在正前方）。預設「小」，頭盔最省電；選大一點，視線以外的地方也比較清楚，代價是流量、耗電和一點延遲。主機要 2.0.122。
- **幀率**——自動（網路不穩時降到半速，穩定後自己回來）、全速、半速、半速加補幀。
- **測試網路**——主機播放固定的片段，解析度一階一階往上，以 144 Hz 跑三輪（家用 Wi-Fi＋轉接器、只用轉接器、再一次家用 Wi-Fi＋轉接器），記住要保留家用 Wi-Fi 還是只用轉接器。主機上要放測試片段（`vr_netbench_clip`），安裝包沒有附。
- **傳送頭盔麥克風至電腦**——聲音會出現在主機的「Steam Streaming Microphone」裝置，在遊戲或語音軟體裡選它。
- **重新置中**——SteamVR 的重新置中（長按 Steam 鍵）也會重擺 VipleStream 的面板；在 VipleStream 介面裡長按選單鍵 1 秒。

**低電量（2.0.70 起）：** 串流時電量 ≤ 15% 且沒在充電，視野右上角會出現小電池圖示並嘟一聲。注意：高負載串流時 Frame 可能在電量遠高於 15% 時就斷電（見 [SteamOS#3040](https://github.com/ValveSoftware/SteamOS/issues/3040)），長時間遊玩建議準備行動電源。

要離開桌面或 VR 串流，按住 **A+X+扳機+握把**，會回到 VipleStream 介面。新場次開始時如果 SteamVR 的 Steam 選單蓋在上面，按 Steam 鍵關掉即可。

更多：[`docs/setup_guide.md`](docs/setup_guide.md)（設定與疑難排解）· [`docs/steam_frame_client.md`](docs/steam_frame_client.md)（頭盔用戶端）· [`docs/steamvr_driver.md`](docs/steamvr_driver.md)（主機端 VR）。

### Linux 主機一卡一眼（異色瞳驅動 ODD-EYE DRIVE，2.0.490 起）

Linux 主機有兩張同型號的 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼。下表的 VR 遊戲會自動啟用，其他遊戲照舊用一張卡。用這個模式開場時，頭盔會播「異色瞳驅動」過場，不是黑畫面。場次中第二張卡出錯時，主機會退回單卡，並記住這款遊戲之後用單卡。

主機設定（`sunshine.conf`）：`vr_dual_gpu = auto`（預設）或 `disabled`；`vr_dual_gpu_try_unlisted = enabled` 會讓不在表上的遊戲也用保守設定試用。

| 遊戲 | Steam 程式編號 | 驗證方式 |
|---|---|---|
| Eleven Table Tennis | 488310 | 戴頭盔實際玩過 |
| The Thrill of the Fight | 494150 | 模擬頭盔，兩眼畫面逐像素比對 |
| Moss | 846470 | 冒煙測試 |
| Moss: Book II | 2059670 | 冒煙測試 |
| PowerBeatsVR | 810500 | 冒煙測試 |
| Toy Trains | 2494440 | 冒煙測試 |
| Tiny Flock | 3133010 | 冒煙測試 |
| 劍途（Sword Trip） | 2899670 | 冒煙測試 |

冒煙測試是指：用模擬頭盔跑五分鐘，兩張卡都有出幀、沒有掉幀、沒有顯示卡錯誤，畫面只用目視檢查。這幾款用的是保守設定，兩張卡仍然各自畫大部分的場景，所以好處來自每隻眼睛在自己那張卡上擷取與編碼。

**實測幀數（2026-12-08）。** 每眼 2160×2160、144 Hz、HEVC，用真的 Steam Frame（沒有人戴，頭部由腳本左右轉動）。每場開始前兩張卡都降到 62 °C 以下，啟動後第 100 秒起量 90 秒。「算圖」是遊戲交給 VR runtime 的幀數；「送出」是主機編碼並送到頭盔的幀數。

| 遊戲（量測的場景） | 單卡：算圖／送出 | 一卡一眼：算圖／送出 | 是否達到 144 |
|---|---|---|---|
| Eleven Table Tennis（練習房） | 99.5／66.4 fps | 135.1／127.4 fps | 否，平均 135 |
| The Thrill of the Fight（拳館，開賽前） | 144.0／107.6 fps | 144.0／144.0 fps | 是 |
| PowerBeatsVR（開場場景，進歌曲前） | 142.2／81.8 fps | 144.0／144.0 fps | 是 |

單卡時同一張卡還要編碼兩隻眼睛，就算遊戲本身算得到 144，送出的幀數也跟不上。表上另外五款還沒有兩種模式都量過。

測試主機（參考）：Intel Xeon E3-1230 v3（4 核 8 緒，2013 年）、32 GB 記憶體、兩張 GeForce GTX 1660 Ti 6 GB、CachyOS（Linux 7.3）、遊戲經 Proton 執行、server 2.0.492、頭盔 client 2.0.493、區域網路。量測期間兩張卡在 84–90 °C，多數取樣時驅動回報溫控降頻，所以這些數字可以當成這組硬體的下限。

## 從外面連回家

- **Tailscale（建議）：** 主機和用戶端都裝 Tailscale。主機會公告自己的 Tailscale 位址，用戶端記下來當備用，在家和出門用同一組配對。連線退到 Tailscale 中繼（DERP）時，串流不中斷，有直連路徑時會自動換回直連。
- **中繼伺服器（不用 VPN）：** 在一台有公網位址、常開的機器跑 `tools/viplestream-relay/relay_server.py`（TLS 可交給 Cloudflare Tunnel 或 nginx）。把它的位址填到主機（`relay_url`，網頁設定 Network 頁的「Signaling Relay URL」）和用戶端的設定（電腦版：「NAT 穿透 (訊令中繼)」；Android：「中繼伺服器 URL」）。之後用戶端經中繼找到主機，RTSP 握手走一條 WebSocket，影音與輸入再用 UDP 打洞直連。請用預先共享的金鑰啟動中繼（`--psk`），主機（`relay_psk`）和用戶端（「中繼 PSK」）都填同一把；沒有金鑰時，知道主機 UUID 的人都能連上中繼，主機也不會經它啟動 App。
- **外網玩 VR：** 可以，但走中繼會增加延遲；進 VR 前用戶端會先量往返時間，太慢時會明確告訴你。

## 比上游多的功能

**Steam Frame／VR**
- 自帶 SteamVR driver 的 PC VR 串流；姿態預測、依延遲調整的節拍、自動 1／2 格緩衝、眼動注視點串流（每眼兩張畫面，大小可選）、網路不穩時自動半速，以及 VR 補幀：半速串流時由頭盔補出中間的畫面，動態向量來自主機（Windows 主機，2.0.417 起）、遊戲本身（UEVR 外掛，要自行建置）或頭盔自己的光流。
- 多連線：每條網路連線（家用 Wi-Fi、頭盔熱點到主機網卡、有線）各送一份完整串流，補包時機跟著實測往返時間走。
- 頭盔全 VR 介面、單一遊戲清單（不用選模式）、影片播放、Frame 手把以 Frame 手把身分出現（含手部骨架，2.0.68 起）、Xbox 手把模式（含方向盤模擬）、頭盔麥克風、在家用 Wi-Fi 與轉接器之間選擇的網路測試、低電量圖示。
- 與 Steam 內建串流共存：Steam Link 要用 SteamVR 時，主機會讓出來。

**網路**
- 免轉送連接埠的 NAT 穿越（STUN、中繼信令、RTSP 經 WebSocket、UDP 打洞、PSK 驗證）。
- 區域網路內的 2D 串流自動用同一套多連線（Windows 主機、電腦版與 Steam Frame 用戶端）；其他情況可開啟 MP-QUIC 多路徑（預設關閉），含故障轉移與路徑回歸，對方是上游版本時退回 ENet。
- 依延遲趨勢與丟包分類的自適應碼率；Tailscale 中繼自動恢復直連。

**畫面**
- 2D 串流的補幀：「主機協力」（主機在編碼前算動態向量，對任何用戶端 GPU 都很輕；Windows 與 Linux 用戶端預設的補幀方式，Android 可另外勾「主機協力補幀」），以及用戶端自己算的引擎：Windows（D3D11：通用運算、NVIDIA Optical Flow、DirectML／NCNN RIFE；Vulkan 繪製器）、Linux（Vulkan）與 Android（OpenGL ES；Vulkan 是實驗性選項）。
- Android HDR；PyroWave 小波編碼，給區域網路的超低延遲用（只能手動選，「自動」不會選它；Windows、Linux 與 Steam Frame 用戶端）。

**Steam 與主機**
- 自動匯入 Steam 遊戲庫，可依遊玩時間、最近遊玩排序；從用戶端切換主機的 Steam 帳號。
- 結束程式會正常關閉 Steam 遊戲；Steam Controller 原生 HID 轉發；各平台自動更新（主機、電腦、Android、Steam Frame）；串流中傳檔。
- 30 種介面語言，含繁體中文。

## 架構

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

## 安全

- **配對流程不變：** PIN 配對與用戶端憑證信任鏈跟上游相同。
- **中繼驗證：** 中繼以 PSK 啟動時，每條連線都要提供 `HMAC-SHA256(psk, uuid)[:16]`；原始碼裡沒有任何金鑰或中繼位址。
- **Android 中繼 TLS：** 中繼連線先用系統信任庫與主機名稱驗證；自簽的中繼憑證在第一次連線時以 SHA-256 釘選。遊戲串流本身仍是 Moonlight 的憑證綁定。
- **Steam 帳密：** 主機不會看到 Steam 密碼；切換帳號只執行 `steam.exe -login <帳號>`，靠 Steam 自己記住的登入。
- **熱點金鑰：** 頭盔經加密控制通道把熱點資訊交給主機，金鑰不會寫進任何 log。
- **網頁介面與啟動（2.0.318）：** 第一次設定帳密依 `origin_web_ui_allowed`（預設 `lan`：外網不行）；同一位址連續登入錯誤會暫時鎖住；同時有兩台裝置在等 PIN 時會拒絕、不再猜是哪一台；主機明文 HTTP 的 `/applist`、`/launch`、`/resume`、`/cancel` 只接受主機自己的中繼連線；主機的 `relay_psk` 沒設定時，經中繼開始、接續或結束 App 會被拒絕。

## 版本摘要

| 版本 | 重點 |
|---|---|
| **2.0.417** | 2D 串流的主機協力補幀（主機在編碼前先算動態，任何 client GPU 含內顯都補得動；Windows、Linux、Android client，Windows 與 Linux 主機；Windows 與 Linux client 預設的補幀方式改成它，Android 可另外勾選；主機或 client 太慢時自動停用）；Steam Frame 半速 VR 改用主機算的動態向量（頭盔 GPU 負擔與耗電降低）；VR 依遊戲自動調整算圖比例；低解析度串流依實測 GPU 成本選更清楚的放大器；頭盔 2D 串流的虛擬螢幕可調大小、螢幕下方列出快捷鍵；影片模式從畫面判斷 VR 格式；client 加「桌面模式」與「問題回報」；Linux 主機擷取前會叫醒休眠的螢幕；封包會亂序到達的連線上，不必要的掉幀變少；發行檔名統一（舊名再傳最後一次） |
| **2.0.338** | Steam Frame 只有一份遊戲清單（不用先選模式：只能 VR 的直接進 VR、兩種都能玩的問一次、其餘開虛擬螢幕）；靠 UEVR 這類注入器變成 VR 的平面遊戲可以從頭盔開（`vr_launch_hooks`、Touch 型別手把、關掉桌面遊戲劇院）；用遊戲動態向量的 VR 補幀加入深度判斷，遊戲比串流慢時會繼續往前推；2D 串流不再送出超過設定的幀數；匿名 log 兩端有共用的串流編號，上傳失敗會補送 |
| **2.0.318** | VR 補幀可用遊戲自己的動態向量（頭盔補出的中間幀更準、HUD 不再被拖花；要自行從 `Sunshine/tools/uevr_mv_plugin` 建 UEVR 外掛，發佈檔還沒附）；2D 靜態畫面達到要求的幀率（64 → 144 fps）；延遲輸入改用精確計時；完整的安全與穩健性審查（網頁首次設定、登入鎖定、兩台同時等 PIN、啟動只認中繼憑證、中繼要 PSK 才能啟動、編碼器拆除與擷取錯誤的恢復、閒置耗電）；**2.0.285 的桌面 client 自動更新壞了，請手動更新一次**；匿名 log 更徹底遮掉使用者與裝置名稱。 |
| **2.0.285** | Android 支援 VITURE Beast 眼鏡：SteamVR 遊戲以左右並排 3D 顯示、頭部追蹤用眼鏡的感測器（不需要 VRto3D），陀螺儀零偏與雜訊自動適應並依眼鏡記住，手機端姿態預測與時間扭曲，畫面上有扳機按鈕；Meta Quest client 骨架；可選擇匿名上傳 log（主機、Android 與桌面 client 第一次啟動時詢問）；Windows server（註冊服務、防火牆、ViGEmBus）、Windows client、Linux client .deb 安裝包，Steam Frame 單檔安裝；自動更新端到端驗過；關掉遠端桌面後也能串流（已中斷的工作階段接回主控台並鎖定）；修正 Intel QSV 改碼率；Steam Streaming Speakers 恢復自動安裝。 |
| **2.0.270** | 2D 串流時主機畫的串流控制選單取代 Windows 的電源選單（中斷串流、結束 App、鎖定、睡眠、關機、重新啟動），Steam Controller 點的也算；2D 串流掉封包時重新要求而不凍結、丟包後 250 ms 補關鍵幀、主機依自己的送出統計降碼率；區域網路的 2D 多連線；在家的 VR 在畫質還能變好時繼續加碼率（實測 100～150 Mbps），頭盔端加銳化；頭盔熱點在 App 啟動時就開、兩端互相回報狀態、對連不上的主機退避；影片模式的檔案管理；頭盔鍵盤加上 Caps 鎖定、數字鍵盤，「中/英」鍵由主機依輸入法狀態切換；Windows server 下載檔 39 → 22 MiB；三輪審查修正。 |
| **2.0.206** | 在外面經 VPN 玩 VR：遠端路徑也會重新要求掉的封包、線路有短空檔時封包攤開送、半速拿到完整碼率、閒置的頭盔熱點自動暫停；手把預測到畫面顯示的那一刻（經 VPN 的球拍軌跡誤差中位數 1.39 → 0.34 mm），扳機按著的手保持穩定；清楚的中央和周邊一起動；在家一開始就優先用區域網路位址，頭盔熱點自動開關、主機約 6 秒連上（原本 20～30 秒）；修掉頭盔啟動 VR 時的當機。 |
| **2.0.175** | VR 串流裡的虛擬鍵盤（可拖動）；Steam Frame 2D 串流的 Xbox 手把與方向盤模式；VR 畫面每一兩秒輕微挪動的問題消失；周邊少花位元（桌球實測每條連線 32 Mbps、頭盔解碼 3.2 → 2.0 ms）；工具列的快捷鍵列表；整份程式碼審查逐項處理，未配對的 `/serverinfo` 只回配對欄位、Steam 帳號切換限 session 擁有者、影片分享預設只開一個資料夾、更新核對 sha256；QUIC 大畫面停頓已修。 |
| **2.0.122** | Steam Frame 注視點改成每眼兩張畫面（整個視野縮小的一張＋跟著視線、保留完整細節的一張），設定頁可選關閉／小／中／大，實測頭盔耗電從約 13 W 降到 10 W 以下；網路不穩時自動半速；頭盔設定頁「測試網路」；串流時擋掉 Wi-Fi 背景掃描；方向盤模擬；頭盔麥克風；各平台自動更新；2D 塞車時的碼率修正、相對滑鼠不怕掉包。 |
| **2.0.63** | 碼率依網路自動調整（延遲趨勢、丟包類型、以 QP 決定上限）；串流中 Tailscale 從中繼自動恢復直連；頭盔緩衝修好並自動在 1／2 格之間切換；大批程式碼審查修正；Android 最低改為 Android 9；Linux .deb 改依賴 Ayatana AppIndicator。 |
| **2.0.31** | Steam Frame 眼動注視點編碼；開場更快鎖定節拍；配戴驗過的 VR 設定改為預設；串流中新增的連線自動加入多連線；震動冗餘發送。 |
| **2.0.25** | 訊號差時 VR 快速降碼與回升；Frame 手把以 Frame 手把身分出現；正確的遊玩區與坐姿高度；與 Steam 內建串流共存。 |
| **2.0.22** | 結束程式會關閉 Steam 遊戲；多路徑穩定性修正；Android 翻譯補齊。 |
| **2.0.9 – 2.0.11** | 頭盔全 VR 介面；VR 手把結束串流；離開區網也能用 Tailscale 位址連主機；影片縮圖；30 種語言。 |
| **2.0.0 – 2.0.2** | Steam Frame 用戶端（VR、桌面、影片模式）與主機自帶的 SteamVR driver；頭盔安裝腳本。 |
| **1.x** | NAT 穿越、MP-QUIC 多路徑、補幀、Steam 遊戲庫匯入與帳號切換、Steam Controller 轉發、Linux 與 Android 版。 |

完整說明見 [Releases](https://github.com/finaltwinsen/VipleStream/releases) 與 `git log`。

## 授權

VipleStream 採用 **GPL-3.0**（[LICENSE](LICENSE)），與上游元件相同：

- [Sunshine](https://github.com/LizardByte/Sunshine) — GPL-3.0
- [Moonlight](https://github.com/moonlight-stream/moonlight-qt) — GPL-3.0
- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — GPL-3.0

server、Qt 用戶端、Android 用戶端、建置腳本、中繼伺服器與內附的 `moonlight-common-c` 都是 GPL-3.0；其他內附的第三方函式庫維持各自的授權。SteamVR driver 的手部骨架程式改寫自 Valve OpenVR SDK 範例（BSD-3-Clause）。
