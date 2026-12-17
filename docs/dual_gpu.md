# Dual-GPU VR acceleration (ODD-EYE DRIVE, 2.1.1+)

**English** · [繁體中文](dual_gpu.zh-TW.md)

Part of the [VipleStream README](../README.md).

A Windows or Linux host with two NVIDIA graphics cards can render and encode each eye on its own card. NVIDIA calls this technique VR SLI and AMD calls it Affinity Multi-GPU; here a Vulkan layer on the host does it, so a game needs no support of its own. Not every game splits cleanly, so the host checks every session and goes back to one card when two cards do not work or do not help. When a session starts on two cards, the headset shows the ODD-EYE DRIVE intro instead of a black screen.

- **Linux host:** comes with PC VR from a Linux host (2.1.1+).
- **Windows host (2.1.1+, on by default):** a session on two cards runs the game on VipleStream's own OpenXR runtime instead of SteamVR: OpenVR games go through OpenComposite, Direct3D 11 games through DXVK. The server installs these parts (VipleStream's OpenXR runtime, the dual-GPU Vulkan layer, OpenComposite, DXVK and a CUDA colour-conversion kernel) in the `vr` folder of its install directory, with their licenses in `vr\LICENSE` and `vr\THIRD_PARTY_NOTICES.md`. A Windows host with one card, and every session that does not use two cards, goes through SteamVR as before.

## Choosing the mode

On the Steam Frame: **Settings → VR Streaming (Steam Frame) → Dual-GPU VR acceleration**.

| Mode | What it does |
|---|---|
| **Automatic** (default) | Uses two cards when the host has two suitable cards and the game is on the list below. Goes back to one card if two cards turn out slower than one, do not really share the work, or run into a problem. |
| **On** | Uses two cards whenever the host can, also for games that are not on the list and for two cards of different speed. Games marked "not suited to two cards" below still use one card. Goes back to one card only on errors. If a session still has to use one card, the headset says why. |
| **Off** | Always one card. |

On the host, the VR page of the web settings has:

- **Dual-GPU VR acceleration**: "Automatic (recommended)" or "Disabled" (`vr_dual_gpu`). "Disabled" turns it off for every client, whatever the headset is set to.
- **Try games that are not on the list** (`vr_dual_gpu_try_unlisted`): "Automatic" then also tries games that are not on the list (the cards still have to be suitable).
- Whether this host can do it, and the reason if it cannot.

## What it needs

- **Two NVIDIA cards.** For "Automatic" each needs at least 4 GB of video memory, and the two have to be the same model or close in speed (the slower one at least half as fast, counted as CUDA cores × top clock). "On" accepts any two NVIDIA cards. From 2.1.27 each card also needs a PCIe link of at least 3.0 GB/s (for example PCIe 3.0 x4); below that, two cards are not used, not even with "On". The VR page of the host's web settings shows the link of each card. An integrated GPU plus one NVIDIA card does not count.
- **A VR game started through Steam**, streamed as HEVC (the default for VR).
- **The Steam Frame** with the 2.1.1 client or newer.
- **Linux:** what PC VR from a Linux host needs anyway, an NVIDIA card and a signed-in desktop session (see [Install](install.md)). Games run through Steam, Proton included.
- **Windows:** the game has to run on VipleStream's runtime. That covers OpenVR games, Direct3D 11 games that use OpenXR directly, and from 2.1.27 Little Nightmares VR, which draws with Vulkan itself. Games with anti-cheat, games that only use Direct3D 12, games that ship their own `d3d11.dll` or `dxgi.dll`, and Half-Life: Alyx always run through SteamVR on one card. So does every session if you started SteamVR yourself before it.

## When it goes back to one card

- **During a launch.** If the second card fails or gets too hot, or the game does not start or show a picture on two cards, the host closes the game and starts it again on one card in the same launch; the headset tells you. If the game stops splitting partway through, the first card takes over both eyes and the picture carries on.
- **Slower than one card ("Automatic" only).** The host compares the frame rate on two cards with the one-card frame rate it has recorded for the same version of the game, and goes back to one card when two cards are slower or the work is not really shared. Until it has a one-card frame rate for that version, it keeps two cards.
- **Windows, the game cannot run on VipleStream's runtime.** That launch ends with a message; start the game again and it runs through SteamVR.
- **Not when the headset drops out (2.1.27+).** If the connection to the headset breaks, the game keeps running on two cards; reconnect within 60 seconds and you are back in the same game.
- **It remembers.** The result is kept for each game and Steam build. The next launch skips what failed (on Windows, a game that failed on two cards then runs through SteamVR), and after the game updates the host tries the best way once more.
- **Clearing.** The VR page of the host's web settings lists these games under **VR game compatibility**, with what works and what failed. **Clear** lets one game try every way again; **Clear all** does it for every game.

## Games we have tested

Tested again on 2026-12-16 and 17 with development builds 2.1.19 to 2.1.23: five minutes per game, turning the head to change the view, 2160×2160 per eye at 144 Hz. Test hosts: **Linux**, two GeForce GTX 1660 Ti (the same model, so "Automatic" applies) with an emulated headset. **Windows**, a GeForce RTX 5060 Ti and a GeForce GTX 1660 Ti, mostly with a real headset; Dance Dash, Tiny Flock and DeoVR used an emulated one. The two Windows cards are far apart in speed, so "Automatic" does not use them: every Windows result below was run with "On", the games on the list included.

### On the list: "Automatic" uses two cards

"Automatic" uses 14 games on a Windows host and 16 on a Linux host. "List" says where a game is on the list; fps is the average number of frames per second the host sent.

| Game | Steam app | List | Linux, two cards | Windows, two cards ("On") |
|---|---|---|---|---|
| Eleven Table Tennis | 488310 | Both | 142 fps | 142 fps |
| PowerBeatsVR | 810500 | Linux only | 137 fps | Not suited to two cards: its in-game videos do not show, so it uses one card |
| Toy Trains | 2494440 | Both | 141 fps | 141 fps |
| Tiny Flock | 3133010 | Both | 144 fps | 142 fps |
| All-In-One Sports VR | 1514840 | Both | 140 fps | 140 fps |
| Pixel Dungeon VR | 3063750 | Linux only | 141 fps | Not suited to two cards: its in-game videos do not show, so it uses one card |
| Dance Dash | 2005050 | Both | 138 fps | 127 fps |
| The Light Brigade: Definitive Edition | 1579880 | Both | 140 fps | 108 fps |
| Hellsweeper VR | 1341490 | Both | 137 fps | 143 fps |
| The Thrill of the Fight | 494150 | Both | 139 fps | 144 fps |
| Sword Trip | 2899670 | Both | 143 fps | 120 fps |
| Moss | 846470 | Both | 130 fps | 120 fps |
| Moss: Book II | 2059670 | Both | 106 fps | 88 fps |
| Little Nightmares VR: Altered Echoes | 2482940 | Both | 144 fps | 144 fps |
| The Forest | 242760 | Both | 144 fps | 143 fps |
| Arizona Sunshine Remake | 2897700 | Linux only | 78 fps (one card: 41) | Not on the list: 60 fps, slower than the faster card alone (109) |
| DeoVR Classic - VR Video Player | 837380 | Windows only | Not tested | 140 fps |

In these runs each eye stayed on its own card from start to finish, both eyes matched, and the screenshots were also checked by eye. Most runs stayed on the game's opening or menu screen, so frame rates can be lower inside a level; Little Nightmares VR was also tested inside a level on Windows, and Eleven Table Tennis has been played on the headset. A game that is not on the list for a system can still be tried there with "On".

### Tested, not on the list

Games marked "not suited to two cards" use one card even with "On". The others can be tried with "On".

| Game | Steam app | Linux | Windows ("On") |
|---|---|---|---|
| Tilt Brush | 327140 | Not suited to two cards (see right) | Not suited to two cards: the picture is right, but both cards draw almost everything twice, so it uses one card |
| Premium Bowling | 898580 | Not suited to two cards: 87 fps on one card, 67 on two | Not suited to two cards, so it uses one card |
| Assetto Corsa Competizione | 805550 | Not suited to two cards: 17 fps | Not suited to two cards: the right eye loses shadows, and it is slower than one card |
| GRIP: Combat Racing | 396900 | About 48 fps on two cards (short test only) | Runs on two cards, but at 36–48 fps it is slower than one card (70) |
| Half-Life: Alyx | 546560 | Cannot be split, so it goes back to one card, about 25 fps | Not supported: always SteamVR on one card |
| Rise of the Tomb Raider | 391220 | Not tested | The game closes by itself without SteamVR, so it always uses SteamVR on one card |
| HITMAN World of Assassination | 1659040 | Cannot start in VR on a Linux host | First waits on the host's desktop for Enter and for you to accept the privacy policy, which the headset does not show; after that it has to be switched to VR inside the game, which we have not tested |
| Assetto Corsa | 244210 | Not tested | Has to be switched to VR inside the game; the test did not get into VR |
| CarX Drift Racing Online | 635260 | No VR picture in the test | Has to be switched to VR inside the game; the test did not get into VR |
| PixARK | 593600 | Not tested | Has to be switched to VR inside the game; the test did not get into VR |

Two cards do not always mean more frames: the slower card sets the pace, so with two cards of very different speed a game can run slower on two cards than on the faster card alone, as Arizona Sunshine Remake did on our Windows host. With a pair like that, keep "Automatic" (which does not use it), or choose "Off" for games that get slower.

## Measured frame rates

**2026-12-08, Linux test host.** 2160×2160 per eye at 144 Hz, HEVC, on a real Steam Frame left unworn with a scripted head turning left and right. Each run is measured for 90 seconds, starting 100 seconds after launch. *Rendered* is what the game delivers to the VR runtime; *sent* is what the host encodes and sends to the headset.

| Game | One card: rendered / sent | Two cards: rendered / sent | Reaches 144 |
|---|---|---|---|
| Eleven Table Tennis | 99.5 / 66.4 fps | 135.1 / 127.4 fps | No, 135 on average (older version of the game, see below) |
| The Thrill of the Fight | 144.0 / 107.6 fps | 144.0 / 144.0 fps | Yes |
| PowerBeatsVR | 142.2 / 81.8 fps | 144.0 / 144.0 fps | Yes |

With one card the same card also encodes both eyes, and the stream did not keep up with the game even where the game itself reached 144.

**Later, same host:**
- Eleven Table Tennis has since been updated and now draws both eyes in one pass. With the host converting the next frame while it encodes the current one, two cards send about 142 fps at 144 Hz (real headset, 2026-12-09; one card was not measured on this version).
- Moss and Moss: Book II, which draw both eyes into one side-by-side picture, now split across the two cards as well. On an emulated headset: Moss about 72 fps on one card and 102–107 on two; Moss: Book II about 62 on one card and about 107 on two (2026-12-09 and 12-10).
- In sessions on two cards, the game's own window on the host desktop, which nobody in the headset sees, is refreshed 30 times a second instead of at the game's frame rate: about 9% more frames in Toy Trains (125 → 136.5 fps) and 11% in Moss: Book II (96 → 107 fps).

Test hosts, for reference. Linux: Intel Xeon E3-1230 v3 (4 cores / 8 threads, 2013), 32 GB RAM, two GeForce GTX 1660 Ti 6 GB, CachyOS (Linux 7.3), games through Proton, local network; the 2026-12-08 table with server 2.0.492 and headset client 2.0.493, the later numbers in this section with development builds of 2.1.1. Windows: GeForce RTX 5060 Ti and GeForce GTX 1660 Ti, local network. The builds and headsets used for the game tests are given under [Games we have tested](#games-we-have-tested).

## What the host changes during a session

- **Windows:** the system's OpenXR runtime, the OpenVR runtime path in your user profile, a Vulkan layer registration that applies to that game only, and DXVK next to the game's executable when the game needs it (never over files the game ships itself).
- **Linux** (every PC VR session): `active_runtime.json` and `openvrpaths.vrpath` in your home folder, a Vulkan implicit layer for sessions on two cards, and a Vulkan loader settings file that turns Steam's overlay off for the game (a loader settings file of your own is left alone, and the overlay then stays on).

Everything is put back when the session ends, or at the next start if the server stopped in between. Anything that another program changed in the meantime is left as it is.
