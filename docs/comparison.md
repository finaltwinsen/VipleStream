# VipleStream — Comparison

**English** · [繁體中文](comparison.zh-TW.md)

Part of the [VipleStream README](../README.md).

How VipleStream compares with Steam's built-in streaming (Steam Link / Remote Play, including PC VR streaming to the Steam Frame) and with upstream Sunshine + Moonlight. Steam changes often; the Steam column is based on Valve's published pages and release notes, not our own tests. (As of 2026-11-05.)

| | VipleStream | Steam built-in | Sunshine + Moonlight |
|---|---|---|---|
| **Source / license** | Open source, GPL-3.0, self-hosted | Proprietary, needs a Steam account | Open source, GPL-3.0 |
| **Host OS** | Windows (2D + VR), Linux (2D; VR from 2.1.1) | 2D: Windows, macOS, Linux<br>VR to Steam Frame: Windows (desktop Linux "not fully supported" yet) | Windows, Linux, macOS 15+ |
| **Clients** | Windows, Linux x64, Android 8+, Steam Frame | Steam Link app: Windows, macOS, Linux, Android (incl. TV), iOS / Apple TV / Vision Pro, Raspberry Pi, Meta Quest; Steam Frame | Many platforms (incl. iOS, Apple TV, Chromebook, Raspberry Pi) |
| **PC VR to Steam Frame** | ✓ Windows hosts: own SteamVR driver; Linux hosts (2.1.1+): own OpenXR runtime | ✓ | — |
| **Eye-tracked foveated encoding** | ✓ | ✓ | — |
| **Dual-GPU VR acceleration** | ✓ Windows and Linux hosts with two NVIDIA cards: each eye is rendered and encoded on its own card. "Automatic" uses it when the cards are the same model or close in speed, with [any game that can run on two cards](dual_gpu.md); "On" uses two cards of any speed; both go back to one card only when a real problem is detected. 2.1.1+ | — | — |
| **Streams any app or the whole desktop** | ✓ | ✓ | ✓ |
| **Internet play without port forwarding or VPN** | ✓ relay + UDP hole punching; Tailscale-aware | ✓ 2D (Remote Play); VR: home network only (no official internet VR) | Needs port forwarding, UPnP or a VPN |
| **Several network paths at once** | ✓ 2D: one full copy per link on the local network (automatic; Windows or Linux hosts, PC and Steam Frame clients; from 2.1.205 a dual-adapter client on one subnet also uses the host's other address there), otherwise MP-QUIC multi-path when "Enable MP-QUIC multipath transport" is on (Windows host); VR: one full copy per link | ✓ VR: adapter + Wi-Fi | — |
| **Adaptive bitrate** | ✓ delay trend + loss type | ✓ automatic bitrate selection | — (fixed bitrate) |
| **Frame interpolation** | ✓ 2D, 2x or optional 3x at 90 FPS and above: Windows (D3D11 / Vulkan), Linux (Vulkan), Android<br>✓ VR: half-rate stream with the in-between frames synthesized on the headset | 2D: —<br>VR: not stated for streaming (SteamVR has Motion Smoothing; Valve does not say whether it applies when streaming to the Frame) | — |
| **Steam library auto-import, account switching** | ✓ | (native) | Manual app list |
| **Frame controllers as a gamepad in VR games that ignore VR controllers** | ✓ virtual Xbox 360 pad, chosen from the game's Steam store category, 2.0.68+ | ✓ generic gamepad, SteamVR 2.18+ (Oct 2026); Valve has not said how games are detected | — |
| **Video player in the headset (files, PC folders, URLs, YouTube; 2D/3D/180°/360°)** | ✓ PC folders with automatic quality on slow connections | No built-in player documented for the Frame (SteamVR Media Player is a PC feature); third-party apps exist | — |
| **Low-battery warning in the headset while streaming** | ✓ icon + beep at 15 %, 2.0.70+ | No in-VR warning documented; battery % in the dashboard bar | — |
| **Steam Controller passthrough (native HID)** | ✓ | ✓ | — |
| **Works with upstream Moonlight / Sunshine** | ✓ | — | ✓ |
| **UI languages** | 30 (incl. Traditional Chinese) | 29 | Moonlight-Qt 30; Sunshine web UI 19 |

## Which one should I use?

- **Steam built-in** is the zero-setup choice when you only play Steam games at home and are happy with what it offers.
- **VipleStream** fits when you want to play from outside without opening ports, use several networks at once, stream to Android or Linux devices, get frame interpolation in 2D and in VR, or watch videos in the headset. It also helps when you want to see and tune everything yourself (logs, host settings, source).
- **Sunshine + Moonlight** is the choice for the widest range of client devices (iOS, Apple TV, smart TVs). VipleStream clients and hosts interoperate with them.
