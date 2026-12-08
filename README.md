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

Windows 版目前還沒有程式碼簽章，Microsoft Defender 有幾次在自動更新之後一段時間，把 `VipleStream.exe` 誤判成惡意程式。先重新安裝最新版，並拿檔案的 SHA-256 跟 release 頁面比對；完整步驟在 [`docs/install.md`](docs/install.md#antivirus-zh)。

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

不能或不想用安裝程式時才需要：用 zip 安裝 Windows 主機、免安裝的用戶端、用拆開的兩個檔案安裝 Steam Frame，都在 [`docs/install.md`](docs/install.md#manual-zh)。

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

各種項目點下去會怎樣、影片的操作、Xbox 手把模式、VR 捷徑、方向盤、虛擬鍵盤、VR 設定與低電量提示，都在 [Steam Frame 使用說明](docs/steam_frame_usage.md#zh-tw)。

要離開桌面或 VR 串流，按住 **A+X+扳機+握把**，會回到 VipleStream 介面。新場次開始時如果 SteamVR 的 Steam 選單蓋在上面，按 Steam 鍵關掉即可。

更多：[`docs/setup_guide.md`](docs/setup_guide.md)（設定與疑難排解）· [`docs/steam_frame_client.md`](docs/steam_frame_client.md)（頭盔用戶端）· [`docs/steamvr_driver.md`](docs/steamvr_driver.md)（主機端 VR） · [`docs/steam_frame_usage.md`](docs/steam_frame_usage.md#zh-tw)（頭盔的使用說明）· [`docs/install.md`](docs/install.md#zh-tw)（安裝細節）。

### Linux 主機一卡一眼（異色瞳驅動 ODD-EYE DRIVE，2.0.490 起）

Linux 主機有兩張同型號的 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼，清單上的 VR 遊戲會自動啟用。清單、主機設定與實測幀數在 [`docs/dual_gpu.md`](docs/dual_gpu.md#zh-tw)。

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

更早的版本：[`docs/version_history.md`](docs/version_history.md#zh-tw)。

完整說明見 [Releases](https://github.com/finaltwinsen/VipleStream/releases) 與 `git log`。

## 授權

VipleStream 採用 **GPL-3.0**（[LICENSE](LICENSE)），與上游元件相同：

- [Sunshine](https://github.com/LizardByte/Sunshine) — GPL-3.0
- [Moonlight](https://github.com/moonlight-stream/moonlight-qt) — GPL-3.0
- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — GPL-3.0

server、Qt 用戶端、Android 用戶端、建置腳本、中繼伺服器與內附的 `moonlight-common-c` 都是 GPL-3.0；其他內附的第三方函式庫維持各自的授權。SteamVR driver 的手部骨架程式改寫自 Valve OpenVR SDK 範例（BSD-3-Clause）。
