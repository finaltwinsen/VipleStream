# VipleStream on the Steam Frame — user guide

**English** · [繁體中文](steam_frame_usage.zh-TW.md)

Part of the [VipleStream README](../README.md). Installing on the headset is in [Install](install.md#steam-frame-headset); building and debugging the headset client is in [`steam_frame_client.md`](steam_frame_client.md).

VipleStream opens in its own VR interface (laser pointer: trigger = click, grip = right click, B = back). There is no mode to pick: choose a host and you get one list with its games, **Desktop**, **SteamVR Home** and a **Video** tile. What you pick decides how it opens.

| You pick | What happens |
|---|---|
| A VR-only game, or **SteamVR Home** | Goes straight into VR: the host starts SteamVR and the game. Before starting, the client measures the round trip and waits if the connection is too slow for VR. If the host cannot stream VR right now, you are told why and the game is not started. |
| A game that works both flat and in VR | Asks once, **Play in VR** or **Play on virtual screen**, and remembers the answer for that game. |
| Any other game, or **Desktop** | Opens on a large virtual screen. |
| **Video** | Flat, 3D side-by-side / top-bottom, 180° and 360° videos from the headset, a URL, folders shared by a paired PC (turn off with `media_share = disabled`), or YouTube through the built-in browser's **Play in VR**. Built-in file manager: new folder, copy, move and delete on the headset and, when the PC allows it (`media_write = enabled`), in the shared folders (drives shared with `media_dirs = *` stay read-only). |

**When the host has gone to sleep (2.1.27+):** VipleStream says that it is offline and offers **Wake PC**; once the host is awake you are back in its game list. Wake-on-LAN has to be enabled on the host. A Windows host does not go to sleep while you watch its videos or browse its games.

**Video controls:** A play/pause · B exit · trigger control bar · grip recentre · stick left/right ±10 s · stick up/down nearer/farther.

**Xbox controller mode (2.0.68+):** some VR games (for example Assetto Corsa, Assetto Corsa Competizione, GRIP) only read a gamepad or wheel, so VR controllers do nothing in them. When the running game's Steam store page does not list *Tracked Controller Support*, the host plugs in a virtual Xbox 360 controller and drives it from both Frame controllers (right A/B/X/Y, left d-pad, bumpers → LB/RB, triggers → LT/RT, sticks → LS/RS, right menu → Start, left view → Back). Hold **both menu buttons for 2 seconds** to switch by hand; the choice is remembered per game. Needs ViGEmBus on the host; turn it off with `vr_padmode = disabled`.

**VR shortcuts:** a Steam game that is not in Steam's VR list can still be started as VR. On the host, set `vr_shortcuts` (web UI, VR tab, or `sunshine.conf`). Entries are separated by semicolons: `<app id>[,auto|vr|xbox] [arguments]`, for example `593600,vr -pixarkvr`. `auto` uses the controller check above; `vr` always uses VR controllers; `xbox` always uses the virtual pad. Arguments are passed only for the VR launch (`steam.exe -applaunch`). The game's normal 2D launch is unchanged.

**Steering wheel (2.0.75+):** in Xbox controller mode you can steer by turning the two controllers like a wheel; the angle replaces the left stick's left/right. Turn it on in the settings, or press and hold both thumbsticks for 1.5 seconds during a stream, and pick the steering range (180° to 900°).

**Virtual keyboard and flat-screen streams (2.0.175+):** in a VR stream, hold **menu + grip on one hand for 1 second** to open a keyboard in front of you; point and pull the trigger to type on the host, and drag the white bar under it to move it. While it is open, controller buttons are not sent to the game. In a flat-screen stream on the headset the same two gestures as in VR work: both menu buttons for 2 seconds turns the controllers into an Xbox controller instead of a laser mouse, both thumbsticks for 1.5 seconds switches the steering wheel. Some racing games need their own input setting changed first (Assetto Corsa Competizione: Options → Controls → Driving control → gamepad). The **?** button in the toolbar lists every shortcut.

**VR settings:** from 2.1.27, VR runs at the headset's highest refresh rate (up to 144 Hz) by default. From 2.1.28 a VR session on one graphics card is streamed as AV1 when the host's NVIDIA card can encode AV1 and the headset can decode it; a session on two cards uses AV1 only when both cards can encode it (2.1.68+), and HEVC otherwise. To use HEVC instead, choose HEVC as the video codec in the client settings.
- **Sharper where you look (foveated streaming)** — Off / Small / Medium / Large. Each eye is sent as a reduced picture of the whole view plus a full-detail picture that follows your gaze (it stays straight ahead without eye tracking). Small is the default and draws the least headset power; a larger size keeps more detail away from where you look, at the cost of bandwidth, power and a little delay. From 2.1.27 a Windows host skips it when the game does not render more detail than the stream can carry, because it would only make the picture blurrier. Needs a 2.0.122 host.
- **Frame rate** — Automatic (half rate while the network is unstable, back to full by itself), Full, Half, or Half with synthesized in-between frames.
- **Dual-GPU VR acceleration (2.1.1)** — Automatic / On / Off. On a host with two NVIDIA cards, each eye is rendered and encoded on its own card. Automatic uses two cards when they suit each other, and skips games that failed on two before; On always uses two cards and goes back to one only if the game cannot run on two or a real problem is detected, with the reason shown in the headset; Off never. Frame rate and card temperature never switch it. See [Dual-GPU VR acceleration](dual_gpu.md).
- **Stream status panel (2.1.28)** — Automatic / Always show / Off. See [Stream status panel](#stream-status-panel) below.
- **Headset network during VR** — with the streaming adapter plugged in, the picture is sent over home Wi-Fi and the adapter at the same time (2.1.27+), and a link that gets bad is paused by itself. *Use the network test result* (default), *Always keep home Wi-Fi*, or *Pause home Wi-Fi while streaming* to use the adapter only.
- **Test network** — streams a fixed clip from the host at rising resolutions, three ladders at 144 Hz (home Wi-Fi plus the adapter, adapter only, then home Wi-Fi plus the adapter again), and remembers whether to keep home Wi-Fi or use the adapter only. The host needs a test clip (`vr_netbench_clip`); none is shipped.
- **Send the headset microphone to the PC** — your voice arrives on the host's *Steam Streaming Microphone* device; select it in the game or voice chat app.
- **Recentre** — a SteamVR recentre (hold the Steam button) also re-places the VipleStream panels; in the VipleStream interface, hold the menu button for 1 second.

### Stream status panel

During VR a small panel at the upper left of your view shows the video codec and frame rate (actual / set), the per-eye and render resolution, foveation, whether one or two graphics cards are in use (with the reason and the split), and the bitrate, latency and connection type. Settings > VR > Stream status panel: Automatic (10 seconds when the game appears, then 6 seconds whenever something changes by itself), Always show, or Off. In any mode, hold Menu and press the stick on the same controller for 1 second to show or hide it (Ctrl+Alt+Shift+S on a keyboard or Back+LB+RB+X on a gamepad also work); this only affects the current session. An amber mark on the left means that item has just changed; amber text means something was asked for but is not in effect, or the session changed to one graphics card.

**Low battery (2.0.70+):** while streaming, a small battery icon appears at the top right of your view at 15 % or less (not charging), with one beep. Note that under a heavy streaming load the Frame can power off well above 15 % (see [SteamOS#3040](https://github.com/ValveSoftware/SteamOS/issues/3040)); keep a power bank at hand for long sessions.

To leave a desktop or VR stream, hold **A+X+trigger+grip**; you return to the VipleStream interface. If SteamVR opens the Steam menu over a new session, press the Steam button to close it.

**Game opens on the host but stays in an empty SteamVR scene:** some games wait for a prompt on the host desktop (for example pressing Enter or accepting a policy) or require turning VR on inside the game's settings. When a Windows host using SteamVR sees the game window stay open without entering VR, the headset shows a notice. If the game isn't still loading: end the stream (the host closes the game too), open **Desktop**, start the game from Steam there, answer its prompt or turn on VR in its settings, then close it and start it again from VR.
