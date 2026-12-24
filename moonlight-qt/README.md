# VipleStream (PC) — moonlight-qt fork

This directory contains the PC / desktop client build of VipleStream,
a fork of Moonlight's Qt client.

**Project:** [finaltwinsen/VipleStream](https://github.com/finaltwinsen/VipleStream)

**Upstream (GPL-3.0 attribution):** [moonlight-stream/moonlight-qt](https://github.com/moonlight-stream/moonlight-qt)

**VipleStream additions:**
- `app/backend/relaylookup.cpp/.h` — Relay server lookup + HTTP proxy
- `app/backend/relaytcptunnel.cpp/.h` — RTSP TCP tunnel via relay (native sockets)
- `app/streaming/video/ffmpeg-renderers/srvfruc.cpp/.h` — Host-assisted frame interpolation (Direct3D 11 backend)
- `app/streaming/video/ffmpeg-renderers/vkfruc.cpp/.h` — Vulkan renderer with host-assisted frame interpolation
- `app/streaming/frucsession.h` — State machine for sessions that cannot interpolate (switch to full frame rate)
- `app/shaders/d3d11_srvfruc_warp.hlsl`, `app/shaders/vkfruc/srv_warp.comp` — Interpolation warp shaders
- `app/settings/streamingpreferences.cpp/.h` — relay_url, relay_psk, frame interpolation settings
- `app/streaming/session.cpp` — STUN IP / relay fallback for stream connect
- `moonlight-common-c/src/Connection.c` — RtspAddrString global (RTSP host override)
- `moonlight-common-c/src/RtspConnection.c` — Use RtspAddrString for tunnel connect

See the [root README](../README.md) for full project documentation and build instructions.
