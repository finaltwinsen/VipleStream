# Dual-GPU VR acceleration on a Linux host (ODD-EYE DRIVE, 2.1.1+)

**English** · [繁體中文](dual_gpu.zh-TW.md)

Part of the [VipleStream README](../README.md).

A Linux host with two NVIDIA cards of the same model can render and encode each eye on its own card. NVIDIA calls this technique VR SLI and AMD calls it Affinity Multi-GPU; here a Vulkan layer on the host does it, so a game needs no support of its own, but each game has to be checked first. It turns on by itself for a VR game on the list below; any other game runs on one card as before. When a session starts in this mode the headset shows the ODD-EYE DRIVE intro instead of a black screen. If the game turns out not to work split across two cards, the first card takes over both eyes and the session carries on, with a notice in the headset. If the second card itself fails, the session ends with a message. Either way the host remembers it, and that game uses one card from then on until you clear the entry on the host's web page.

Host settings (`sunshine.conf`): `vr_dual_gpu = auto` (default) or `disabled`; `vr_dual_gpu_try_unlisted = enabled` also tries games that are not on the list, with the cautious settings.

| Game | Steam app | Checked how |
|---|---|---|
| Eleven Table Tennis | 488310 | Played on the headset |
| The Thrill of the Fight | 494150 | Emulated headset, both eyes compared pixel by pixel |
| PowerBeatsVR | 810500 | Smoke test |
| Toy Trains | 2494440 | Smoke test |
| Tiny Flock | 3133010 | Smoke test |
| Sword Trip | 2899670 | Smoke test |

A smoke test means five minutes on an emulated headset with both cards producing frames, no dropped frames and no GPU errors; the picture was only checked by eye. These games use cautious settings in which both cards still draw most of the scene, so the gain comes from capturing and encoding each eye on its own card.

**Measured frame rates (2026-12-08).** 2160×2160 per eye at 144 Hz, HEVC, on a real Steam Frame left unworn with a scripted head turning left and right. Each run is measured for 90 seconds, starting 100 seconds after launch. *Rendered* is what the game delivers to the VR runtime; *sent* is what the host encodes and sends to the headset.

| Game | One card: rendered / sent | Two cards: rendered / sent | Reaches 144 |
|---|---|---|---|
| Eleven Table Tennis | 99.5 / 66.4 fps | 135.1 / 127.4 fps | No, 135 on average |
| The Thrill of the Fight | 144.0 / 107.6 fps | 144.0 / 144.0 fps | Yes |
| PowerBeatsVR | 142.2 / 81.8 fps | 144.0 / 144.0 fps | Yes |

With one card the same card also encodes both eyes, and the stream did not keep up with the game even where the game itself reached 144.

Test host, for reference: Intel Xeon E3-1230 v3 (4 cores / 8 threads, 2013), 32 GB RAM, two GeForce GTX 1660 Ti 6 GB, CachyOS (Linux 7.3), games through Proton, server 2.0.492, headset client 2.0.493 on the local network.
