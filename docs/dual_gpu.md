# Dual-GPU VR acceleration (ODD-EYE DRIVE, 2.1.1+)

**English** · [繁體中文](dual_gpu.zh-TW.md)

Part of the [VipleStream README](../README.md).

A Windows or Linux host with two NVIDIA graphics cards can render and encode each eye on its own card. NVIDIA calls this technique VR SLI and AMD calls it Affinity Multi-GPU; here a Vulkan layer on the host does it, so a game needs no support of its own. The headset's setting decides whether two cards are used; the host goes back to one card only when it cannot do it or detects that two cards do not work in that session. When a session starts on two cards, the headset shows the ODD-EYE DRIVE intro instead of a black screen.

- **Linux host:** comes with PC VR from a Linux host (2.1.1+).
- **Windows host (2.1.1+, on by default):** a session on two cards runs the game on VipleStream's own OpenXR runtime instead of SteamVR: OpenVR games go through OpenComposite, Direct3D 11 games through DXVK. The server installs these parts (VipleStream's OpenXR runtime, the dual-GPU Vulkan layer, OpenComposite, DXVK and a CUDA colour-conversion kernel) in the `vr` folder of its install directory, with their licenses in `vr\LICENSE` and `vr\THIRD_PARTY_NOTICES.md`. A Windows host with one card, and every session that does not use two cards, goes through SteamVR as before.

## Choosing the mode

On the Steam Frame: **Settings → VR Streaming (Steam Frame) → Dual-GPU VR acceleration**.

| Mode | What it does |
|---|---|
| **Automatic** (default) | Uses two cards when the host has two cards that suit each other, with any VR game that can run on two cards. Skips games that failed on two cards before. It also measures each game on one and on two cards, and uses two only when they are faster (see [Is two cards faster?](#is-two-cards-faster)). On Linux, games with anti-cheat also stay on one card. |
| **On** | Always uses two cards, with any game and with any two NVIDIA cards. Uses one card only if the host cannot do it (see [What it needs](#what-it-needs)), the game cannot run on two cards, or a real problem is detected during the session; the headset says why. |
| **Off** | Always one card. |

In "Automatic" and "On", a session goes back to one card only when the host detects a real problem: the second card fails, there is no picture, the right eye stays blank or frozen, or the game cannot be split. If only part of the right eye's picture differs, such as missing shadows, the headset shows a hint and both cards stay in use; choose "Off" for that game. The blank-or-frozen check does not cover games that draw with Vulkan themselves. Frame rate, how the work is split and card temperature never do; the headset's stream status panel shows them, so you can choose "Off" for a game that runs slower on two cards.

On the host, the VR page of the web settings has:

- **Dual-GPU VR acceleration**: "Automatic (recommended)" or "Disabled" (`vr_dual_gpu`). "Disabled" turns it off for every client, whatever the headset is set to.
- Whether this host can do it: "Automatic" uses two cards; two cards are used only when the headset chooses "On" (with the reason, for example cards that differ too much in speed); or it is not possible (with the reason).

## What it needs

- **Two NVIDIA cards, each with an HEVC encoder.** "On" accepts any two such cards. For "Automatic" the two also have to suit each other: each needs at least 4 GB of video memory, the two have to be the same model or close in speed (the slower one at least half as fast, counted as CUDA cores × top clock), and each needs a PCIe link of at least 3.0 GB/s (for example PCIe 3.0 x4). The VR page of the host's web settings shows the link of each card and flags a narrower one as possibly slow. An integrated GPU plus one NVIDIA card does not count. A pairing where the first card has Resizable BAR enabled and the second card does not is also supported. If the second card still fills up, what does not fit goes to system memory: slower, but the session keeps both cards.
- **A VR game started through Steam.** The host picks the video codec: on Windows, AV1 when both cards can encode it and the headset can decode two AV1 streams at once (2.1.68+); HEVC otherwise, and always on Linux.
- **The Steam Frame** with the 2.1.1 client or newer.
- **Linux:** what PC VR from a Linux host needs anyway, an NVIDIA card and a signed-in desktop session (see [Install](install.md)). Games run through Steam, Proton included.
- **Windows:** the game has to run on VipleStream's runtime. That covers OpenVR games, Direct3D 11 games that use OpenXR directly, and games that draw with Vulkan themselves, such as Little Nightmares VR (from 2.1.28 this includes OpenXR games). Games with anti-cheat, games that only use Direct3D 12, and games that ship their own `d3d11.dll` or `dxgi.dll` always run through SteamVR on one card. So does every session if you started SteamVR yourself before it.

## Two cards of very different speed

When the slower card is less than half as fast, it would need longer for one eye than the faster card needs for both. With "On" the host then shares the work in another way (2.1.306+): the faster card draws both eyes and the slower one only encodes the right eye.

- It helps most at a high resolution per eye, where one encoder cannot keep up. On our Windows host (GeForce RTX 5060 Ti with a GeForce GTX 1660 Ti, Premium Bowling, three runs each):

  | Per eye | One card | Slower card encodes | Added delay |
  |---|---|---|---|
  | 2880×2880 | 98 fps | 125 fps | 3 ms |
  | 3400×3400 | 76 fps | 108 fps | 2 ms |

- In a game that already keeps the faster card busy with drawing, it brings little and adds about 10 ms.
- If the slower card fails, the faster one takes over its eye at once and the session carries on.

## How it differs from a one-card session

What a one-card session can do, a two-card session can do as well (2.1.63+): half rate with frame interpolation (the host computes the motion vectors), automatic render scale and foveated streaming; flat layers such as a game's menus and logos are drawn for both eyes too. What is different:

- **No DLSS.** While each eye is rendered on its own card, the game does not see the driver features DLSS needs, so the option is missing from its menu and only the game's own anti-aliasing is left. For a game you want to play with DLSS, choose "Off".
- **The smaller card's video memory counts.** Both cards hold a copy of the game's textures and models, so the game sees the size of the smaller one, minus up to 512 MB kept for capturing and encoding.

## When it goes back to one card

- **During a launch.** If the second card fails, or the game shows no picture on two cards, the host closes the game and starts it again on one card in the same launch; the headset tells you why. If the second card fails partway through, or the game stops splitting, the first card takes over both eyes at once and the picture carries on.
- **Not because of speed or heat (2.1.28+).** The host does not switch to one card because two cards are slower, share the work unevenly or run hot. The headset's stream status panel shows whether one or two cards are in use, and how the work is split.
- **Windows, the game cannot run on VipleStream's runtime.** That launch ends and the headset opens the game again by itself, this time through SteamVR (2.1.29+, started from the headset's VR interface). Otherwise you see a message; start the game again and it runs through SteamVR.
- **Not when the headset drops out (2.1.27+).** If the connection to the headset breaks, the game keeps running on two cards; reconnect within 60 seconds and you are back in the same game.
- **It remembers.** The result is kept for each game and Steam build. With "Automatic" the next launch skips what failed (on Windows, a game that failed on two cards then runs through SteamVR). With "On" the host tries two cards again at every launch, unless the game could not start at all on two cards with this version of the server. After the game updates, the host tries the best way once more.
- **Clearing.** The VR page of the host's web settings lists these games under **VR game compatibility**, with what works and what failed. **Clear** lets one game try every way again; **Clear all** does it for every game.

## Games we have tested

Tested again on 2026-12-16 and 17 with development builds 2.1.19 to 2.1.23: five minutes per game, turning the head to change the view, 2160×2160 per eye at 144 Hz. Test hosts: **Linux**, two GeForce GTX 1660 Ti (the same model, so "Automatic" applies) with an emulated headset. **Windows**, a GeForce RTX 5060 Ti and a GeForce GTX 1660 Ti, mostly with a real headset; Dance Dash, Tiny Flock and DeoVR used an emulated one. The two Windows cards are far apart in speed, so "Automatic" does not use them: every Windows result below was run with "On".

### Games with known settings

The host has settings checked in advance for these games: 14 on a Windows host and 16 on a Linux host. "Automatic" also uses two cards with other games, with general settings. "Known settings" says on which system; fps is the average number of frames per second the host sent.

| Game | Steam app | Known settings | Linux, two cards | Windows, two cards ("On") |
|---|---|---|---|---|
| Eleven Table Tennis | 488310 | Both | 142 fps | 142 fps |
| PowerBeatsVR | 810500 | Linux only | 137 fps | Uses two cards, but its in-game videos do not show |
| Toy Trains | 2494440 | Both | 141 fps | 141 fps |
| Tiny Flock | 3133010 | Both | 144 fps | 142 fps |
| All-In-One Sports VR | 1514840 | Both | 140 fps | 140 fps |
| Pixel Dungeon VR | 3063750 | Linux only | 141 fps | 141 fps (2.1.69, in-game videos show) |
| Dance Dash | 2005050 | Both | 138 fps | 127 fps |
| The Light Brigade: Definitive Edition | 1579880 | Both | 140 fps | 108 fps |
| Hellsweeper VR | 1341490 | Both | 137 fps | 143 fps |
| The Thrill of the Fight | 494150 | Both | 139 fps | 144 fps |
| Sword Trip | 2899670 | Both | 143 fps | 120 fps |
| Moss | 846470 | Both | 130 fps | 120 fps |
| Moss: Book II | 2059670 | Both | 106 fps | 88 fps |
| Little Nightmares VR: Altered Echoes | 2482940 | Both | 144 fps | 144 fps |
| The Forest | 242760 | Both | 144 fps | 143 fps |
| Arizona Sunshine Remake | 2897700 | Linux only | 78 fps (one card: 41) | 60 fps, slower than the faster card alone (109) |
| DeoVR Classic - VR Video Player | 837380 | Windows only | Not tested | 140 fps |

In these runs each eye stayed on its own card from start to finish, both eyes matched, and the screenshots were also checked by eye. Most runs stayed on the game's opening or menu screen, so frame rates can be lower inside a level; Little Nightmares VR was also tested inside a level on Windows, and Eleven Table Tennis has been played on the headset. A game without known settings on a system can use two cards there too, with "Automatic" as well as "On".

### Other games we tested

These results are only for reference: the host does not look at them. It uses what it has measured itself.

| Game | Steam app | Linux | Windows ("On") |
|---|---|---|---|
| Tilt Brush | 327140 | Same as Windows | The picture is right, but both cards draw almost everything, so two cards hardly help (the work split shown in the headset stays low) |
| Premium Bowling | 898580 | 87 fps on one card, 67 on two | Tested on one card only |
| Assetto Corsa Competizione | 805550 | 17 fps on two cards | Slower than one card (the missing shadows in the right eye are fixed since 2.1.76) |
| GRIP: Combat Racing | 396900 | About 48 fps on two cards (short test only) | Runs on two cards, but at 36–48 fps it is slower than one card (70) |
| Half-Life: Alyx | 546560 | Cannot be split, so it goes back to one card; about 124 fps in the main menu. The game starts on a black screen: pull a trigger once to get to the menu | Not tested on two cards (earlier versions always ran it through SteamVR on one card) |
| Rise of the Tomb Raider | 391220 | Not tested | The game closes by itself without SteamVR, so the host runs it through SteamVR on one card |
| HITMAN World of Assassination | 1659040 | Does not enter VR by itself; the host reports that the game opened but did not enter VR | First waits on the host's desktop for Enter and for you to accept the privacy policy, which the headset does not show; after that it has to be switched to VR inside the game, which we have not tested |
| Assetto Corsa | 244210 | Not tested | Has to be switched to VR inside the game; the test did not get into VR |
| CarX Drift Racing Online | 635260 | No VR picture in the test | Has to be switched to VR inside the game; the test did not get into VR |
| PixARK | 593600 | Not tested | Has to be switched to VR inside the game; the test did not get into VR |

Two cards do not always mean more frames: the slower card sets the pace, so with two cards of very different speed a game can run slower on two cards than on the faster card alone, as Arizona Sunshine Remake did on our Windows host. "Automatic" takes care of this for you; with "On" the host keeps two cards even when that is slower.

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

## Is two cards faster?

"Automatic" decides per game, on your own host:

- It measures how much picture the host draws per second and how long a head movement takes to reach the finished picture. A session counts after a minute of steady play.
- Two cards are used when they draw over 5% more and the delay grows by no more than 1 ms plus the time saved per frame. A game that already runs at the full refresh rate on one card stays on one.
- When the two cards suit each other, the host tries one session each way by itself. When they differ too much, it never tries two cards on its own; choose "On" once or twice and "Automatic" uses two cards from then on if they were faster.
- It measures again after a change of graphics card, driver, game version, refresh rate or picture size.
