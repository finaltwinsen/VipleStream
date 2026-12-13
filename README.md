# VipleStream

<a id="en"></a><a id="zh-tw"></a>**English** · [繁體中文](README.zh-TW.md)

A self-hosted game-streaming stack for Windows, Linux, Android and the **Steam Frame** headset. It is a fork of [Sunshine](https://github.com/LizardByte/Sunshine) (host) and [Moonlight](https://github.com/moonlight-stream) (clients), extended with PC VR streaming to the Steam Frame, internet play without port forwarding, multi-path networking, frame interpolation and Steam integration. It stays wire-compatible with upstream Sunshine and Moonlight.

> **Download:** [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest). Every release ships all parts at one version number; update them together.

## What it adds

- **Steam Frame / VR** — PC VR streaming from Windows and Linux hosts, eye-tracked foveated streaming, dual-GPU VR acceleration (one graphics card per eye), and a full VR interface on the headset with one game list and a video player.
- **Networking** — internet play without port forwarding or a VPN, several network links at once on the local network, adaptive bitrate.
- **Image** — frame interpolation for flat streams, HDR on Android, the PyroWave low-latency codec for local networks.
- **Steam and host** — automatic Steam library import, automatic updates on every platform, 30 UI languages.

[Full feature list](docs/features.md) · [How it compares with Steam's built-in streaming and with upstream](docs/comparison.md)

## Quick start

1. **Install** one file on the host (the PC that runs your games) and one on each device you play on: [Install](docs/install.md).
2. **Pair** once with the 4-digit PIN the client shows, then pick an app: [Using it](docs/usage.md).
3. **On the Steam Frame**, VipleStream opens in its own VR interface: [Steam Frame user guide](docs/steam_frame_usage.md).

## If antivirus removes VipleStream

The Windows builds are not code-signed yet, and Microsoft Defender has a few times wrongly flagged `VipleStream.exe` some time after a self-update; VipleStream then stops starting or its shortcut points to a missing file. Install the latest release again first; only restore the file from quarantine after its SHA-256 matches the release page, and do not turn antivirus off. Step by step: [If antivirus removes VipleStream on Windows](docs/install.md#antivirus-en).

## Documentation

| Document | What is in it |
|---|---|
| [Install](docs/install.md) | Components and file names, host on Windows and Linux, clients, the Steam Frame headset, antivirus false positives, installing by hand |
| [Using it](docs/usage.md) | Pairing, streaming, ending a stream, playing from outside (Tailscale or the relay server) |
| [Steam Frame user guide](docs/steam_frame_usage.md) | What each tile does, video, Xbox controller mode, VR shortcuts, steering wheel, virtual keyboard, VR settings |
| [Dual-GPU VR acceleration](docs/dual_gpu.md) | Windows and Linux hosts with two NVIDIA cards, one card per eye: the three modes, what the host needs, tested games, measured frame rates |
| [Comparison](docs/comparison.md) | VipleStream next to Steam's built-in streaming and upstream Sunshine + Moonlight |
| [Features, architecture and security](docs/features.md) | Everything added on top of upstream, how the parts connect, security notes |
| [Version history](docs/version_history.md) | One line per release; full notes are on the [Releases](https://github.com/finaltwinsen/VipleStream/releases) page |
| [Setup guide](docs/setup_guide.md) · [Troubleshooting](docs/troubleshooting.md) | Configuration in detail; symptom, cause and fix |
| [Building](docs/building.md) · [Steam Frame client](docs/steam_frame_client.md) · [SteamVR driver](docs/steamvr_driver.md) · [VR architecture](docs/vr_architecture.md) | For developers (written in Chinese) |

## License

VipleStream is licensed under **GPL-3.0** ([LICENSE](LICENSE)), the same license as its upstream components:

- [Sunshine](https://github.com/LizardByte/Sunshine) — GPL-3.0
- [Moonlight](https://github.com/moonlight-stream/moonlight-qt) — GPL-3.0
- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — GPL-3.0

The server, Qt client, Android client, build scripts, relay server and the bundled `moonlight-common-c` are all GPL-3.0; other bundled third-party libraries keep their own licenses. The SteamVR driver's hand-skeleton code is adapted from Valve's OpenVR SDK sample (BSD-3-Clause).
