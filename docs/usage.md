# VipleStream — Using it

**English** · [繁體中文](usage.zh-TW.md)

Part of the [VipleStream README](../README.md). Pairing, streaming, the Steam Frame, dual-GPU VR acceleration, and playing from outside your home network.

## Pair once

1. In the client, add the host. It usually appears by itself on the same network; otherwise press **+** (*Add PC manually*) and type the host's address.
2. The client shows a 4-digit PIN. On the host's Web UI (`https://<host>:47990`) open **PIN** and enter it.
3. The host appears with its apps; installed Steam games are listed automatically (on Linux hosts too starting with 2.1.310). Each device pairs once.

If the host's identity changes (its certificate was recreated, for example after its settings were reset), the paired devices no longer trust it: the host shows as unpaired (a lock icon), and selecting it explains why. Choose **Pair Again** there (**Pair with PC** on Android) and enter the new PIN. After a complete reinstall the host appears as a new, unpaired entry instead: pair that one and delete the old one, which stays offline.

## Stream

Pick the host, then an app (**Desktop** streams the whole screen). If the host has gone to sleep, the desktop and Steam Frame clients say so and offer **Wake PC** (2.1.27+; Wake-on-LAN has to be enabled on the host). With **Auto Wake-on-LAN: ON** in the host's menu, opening the host list wakes it by itself. Resolution, frame rate, bitrate, codec and frame interpolation are in **Settings**; the defaults are a good start. 4:4:4 colour is behind **Show advanced and experimental options**. From 2.1.205, on a direct connection with both sides at that version or later, the stream setup is overlapped and the stream starts one round trip sooner.

**Only use the desktop?** From 2.1.310, turn on **Default to desktop mode** in the settings of the desktop app, the Android app or the browser page. Picking a PC then starts streaming its desktop right away, without the app list, and you return to the list of PCs afterwards. **View All Apps** in the PC's menu still opens the app list. The browser page belongs to one PC, so it shows a single button, **Stream the desktop**. In the desktop app you can also turn it on for one PC only: right-click the PC and choose **Desktop mode**. The headset keeps its own list.

| Input | End the stream |
|---|---|
| Keyboard | `Ctrl+Alt+Shift+Q` |
| Gamepad | hold `Start+Select+L1+R1` |
| Steam Frame controllers | hold `A+X+trigger+grip` (A and X are both on the right controller) |

`Ctrl+Alt+Shift+S` shows or hides the performance stats (on Android from 2.1.139). From 2.1.205 the Android client also fixes starting on Android 8 to 10, falls back to H.264 when a vendor decoder fails its capability check, and handles touch cancel events correctly on Android 12 and older.

**Keyboard on an Android device:** from 2.1.310, **Settings** → **Input Settings** → **Capture system keyboard shortcuts** (on by default) sends Alt+Tab, Win and Esc to the host instead of letting the device handle them. Alt+Tab and Win need Android 16 QPR2 or later. Keyboards that send Back for their Esc key work too. Turn it off if you want the keyboard's Back key to leave the stream; `Ctrl+Alt+Shift+Z` releases or captures the keyboard and mouse while streaming.

**Touch on Android:** from 2.1.310, the app asks how touch should work the first time you stream. To change it later, tap the picture with four fingers, or go to **Settings** → **Input Settings** → **Touchscreen**. There are three ways:

**Smoothness or delay on Android:** **Settings** → **Basic Settings** → **Video frame pacing** decides when each picture goes to the screen. **Prefer lowest latency** (the default) shows a picture as soon as it can. **Balanced** holds one picture so the motion is even. On a Pixel 9 streaming at 120 fps without frame interpolation, Balanced lit 119 pictures a second instead of 113, and each picture reached the screen about 12 ms later. With frame interpolation on, the two behave the same.

- **Trackpad** (preselected on phones and tablets): slide to move the pointer, tap for a left click, tap with two fingers for a right click, slide two fingers to scroll.
- **Mouse:** click where you touch, hold for a right click. Use this for games that only understand a mouse.
- **Direct touch** (preselected on touchscreens that stay in one place, such as TVs, whiteboards and car units): your fingers work on the host as they do on a tablet, with scrolling and pinch to zoom. The host needs Windows 10 1809 or later, or Linux; with a host that takes no touch input, the app switches to **Mouse** by itself.

In all three, tapping with three fingers shows or hides the keyboard. **Enable Mouse Input** in the host's settings covers touch as well: when it is off, touch does nothing. With both sides at 2.1.310 or later, the app tells you which inputs the host has turned off when a stream starts.

**Finding a game in a long list:** from 2.1.310, when a host lists 12 games or more, tabs and a search box appear above the list.

- **VR** and **Flat screen** appear only on devices that can start VR. A game that supports both is in both. **Recent** is games played in the last 30 days, and **Not played** is games you have never started. A tab that would show everything or nothing is left out, and a running game is in every tab.
- Search ignores case, accents and punctuation, and the words can be in any order: `half life` finds `Half-Life`. Esc or Back clears the search first.
- Steam games can also be found by their names in other languages, such as Chinese or Japanese, when the publisher provides one. Traditional and Simplified Chinese find each other. The host reads the names from Steam's files on that PC.
- With a controller, the left and right shoulder buttons change tabs. Press up from the top row to reach the tabs and search.
- The app remembers **VR** or **Flat screen** for each host. The rest is cleared when you leave the list. The browser remembers nothing.

## When the host is older than the app

From 2.1.196, the app marks a host that runs an older VipleStream Server than the app itself: its card shows **Update the host to use new features** and the version number turns amber. Opening such a host shows a reminder, once per host each time you run the app. Streaming keeps working; only the features that need a newer server are missing. A host that is offline or runs Sunshine is not marked.

- **Update the host:** on the host, open the menu of the VipleStream icon in the notification area and choose **Check for updates...**. When a new version is found, the item changes to **Install update**; choose it again. Or download the latest version from the [releases page](https://github.com/finaltwinsen/VipleStream/releases). A host also updates by itself unless you turned that off, see [Install](install.md#host-on-windows). **How to Update the Host** in the host's menu (right-click, long press, or grip in the headset) shows these steps.
- **See the versions:** the host's version is at the bottom of its card (on Android below its name). The app's version is at the top of the **Settings** page; on Android it is under **VipleStream** at the top of the host list (in landscape, below the **+** button on the left), and **App version** in the settings next to **App updates**.

## On the Steam Frame

VipleStream opens in its own VR interface (laser pointer: trigger = click, grip = right click, B = back). There is no mode to pick: choose a host and you get one list with its games, **Desktop**, **SteamVR Home** and a **Video** tile. What you pick decides how it opens.

What each kind of tile does, video controls, Xbox controller mode, VR shortcuts, the steering wheel, the virtual keyboard, VR settings and the low-battery warning are in the [Steam Frame user guide](steam_frame_usage.md).

To leave a desktop or VR stream, hold **A+X+trigger+grip**; you return to the VipleStream interface. If SteamVR opens the Steam menu over a new session, press the Steam button to close it.

More: [`docs/setup_guide.md`](setup_guide.md) (configuration and troubleshooting) · [`docs/steam_frame_client.md`](steam_frame_client.md) (headset client) · [`docs/steamvr_driver.md`](steamvr_driver.md) (VR on the host) · [`docs/steam_frame_usage.md`](steam_frame_usage.md) (using the headset) · [`docs/install.md`](install.md) (install details).

## Dual-GPU VR acceleration (ODD-EYE DRIVE, 2.1.1+)

A Windows or Linux host with two NVIDIA cards can render and encode each eye on its own card. On the Steam Frame, choose **Settings → VR Streaming (Steam Frame) → Dual-GPU VR acceleration**: **Automatic** (default) uses two cards when the host's two cards suit each other, **On** always uses two cards with any game and any two NVIDIA cards, **Off** always uses one card. In Automatic and On the host goes back to one card only when it cannot do it or detects a real problem in the session (the second card fails, there is no picture, the right eye is blank or frozen, the game cannot be split), never because of frame rate or card temperature; the headset says why. Failures are remembered: Automatic skips them next time, On tries two cards again at every launch unless the game could not start at all. The VR page of the host's web settings lists these games under **VR game compatibility**, where **Clear** lets a game try again. The rules, the games we tested, what the host needs and measured frame rates are in [`docs/dual_gpu.md`](dual_gpu.md).

## Streaming in a web browser (cars, TVs, someone else's computer)

Devices that cannot install a client can stream in their web browser. This is off by default and has not been tested in a moving car: use it while parked or charging.

1. On the host, open the **PIN** page of the web settings, turn on **Browser streaming** and press **Create pairing code**. On a Linux host without a desktop, `viplestream-server --browser-code` prints a code too.
2. On a device in the same network, open `https://<host address>:48019/`, enter the code and pick an application. Without your own certificate the browser shows a certificate warning the first time; continue past it. A code works once and expires after 10 minutes; a paired browser does not need it again, and you can remove it on the same page. You can also ask for a code from an authenticator app every time, see below.
3. Touch, mouse, a physical keyboard and gamepads all work. The toolbar on the picture has a trackpad, a key bar, text input, gamepad, settings and leave. A second paired device, such as a phone, can open `/remote.html` and act as a remote control (trackpad, keyboard, virtual gamepad). From 2.1.182 a physical mouse, keyboard or gamepad connected to the phone works too; keep the phone on this page with the screen on. For a keyboard on the phone, tap the full-screen button at the top right (from 2.1.310): only then do Esc, Alt+Tab and Win reach the host. Hold Esc to leave full screen.

**Asking for a code every time:** from 2.1.310 a paired browser can be asked for the 6-digit code from Google Authenticator or a similar app each time it is used. Pairing itself always uses the 8-digit pairing code. This is off by default. (From 2.1.193 to 2.1.306 the app's code was another way to pair. If you set it up then, it is now asked for every time.)

- **Set it up:** under **Browser streaming** on the **PIN** page, press **Set up an authenticator app**, scan the QR code with the app (or enter the key by hand), then enter the 6 digits the app shows and press **Turn on**. The QR code and the key are shown only this once.
- **Use it:** open the page and enter the app's current 6 digits. Each code works only once, so after setting up or signing in, wait for the next one before signing in on another browser. You are asked again in a new tab, after the browser was closed, when the host restarts, and when nothing has been used for 10 minutes. A stream never stops for it, and a short disconnection does not ask again.
- **If codes are never accepted:** check that the time on the host and on the phone is correct; more than about half a minute apart is too much. If the host's clock was ahead and has since been corrected, press **Create a new key**.
- After 30 wrong codes in a row, sign-in is locked for every browser and the PIN page says so; press **Unlock** there. Browsers already signed in keep working. **Create a new key** replaces the old one once you confirm it with a code, and **Turn off** deletes the key, so paired browsers open straight away again.

**Resolution and frame rate:** from 2.1.310 both default to **Match screen** (up to 4K and 240 frames), but never more than the host's screen can give. A host that can only encode on its CPU uses 720p at 60. If the device can't keep up, the page lowers them by itself and remembers that for 7 days; pick a value in the settings to fix it. Settings saved as the old default (720p, 60) move to the new one. On a device whose browser decodes fine but draws too slowly, such as a TV box, the page plays the video directly instead of lowering anything, and remembers that for 7 days; frame generation is off while it does. Choose **4K** to ask for 4K on a TV that reports a 1080p screen. The game list shows the host's version under its name.

**Older browsers:** from 2.1.198, a browser without WebCodecs (such as the Firefox 98 built into a TV) is sent to a compatibility page by itself; there is nothing to set up. Picture and sound work, and so do mouse, keyboard, touch and gamepad; the arrow keys of a TV remote pick an application. Under **Touch input** on the application list (or the matching button in the toolbar) you can choose **Direct touch** (the default; a small dot shows where you touched) or **Trackpad** (drag to move, tap for left click, two-finger tap for right click, two-finger drag to scroll, tap then hold to drag). The choice is saved for this browser. It starts at 1080p when the screen has it. The delay is higher (about 0.1 to 0.3 seconds more, about 0.5 at 4K; the sound waits for the picture), it is H.264 only, 1080p60 by default, and there is no frame generation. If the picture is not smooth or freezes, the page asks the host for a new key frame and, if it still cannot keep up, lowers the frame rate to 30 and then the resolution for that stream by itself; this does not change your saved settings. Choose **4K** on the application list for 4K. It is 30 frames unless the device can decode more: with 60 frames selected, the list page plays a two-second hidden, silent clip once to measure this, and offers 60 only if the device keeps up (the result is kept for 30 days). Wait about five seconds on the list the first time; starting an application earlier uses 30 frames and measures again next time. From 2.1.205 the compatibility page also avoids features that Chrome 60 and Safari 11 lack (not yet tried on those browsers), and a device that recovers from lost packets is no longer mistaken for a slow one. On an Android TV, the Android client works better.

**The address bar in a car:** from 2.1.181 the application list shows a **Full screen** button in a car's browser. It opens YouTube's redirect page, which leads back here, and the car then hides the address bar. YouTube first asks whether you want to leave; choose to go to the site. Your address passes through YouTube, without pairing codes or sign-in data. This full-screen window does not share the sign-in of the normal window, so pair once more the first time.

**Bitrate and frame generation:** from 2.1.182 the bitrate is fully automatic and needs no limit. **Frame generation** (off by default) has the host send half of the frames while this device fills in the rest: clearer on slow networks, with about 0.02 s more delay. It turns itself off on a device that is too slow.
From 2.1.186 the bitrate limit is higher when connected directly to the host than through a domain (about 31 Mbps at 1080p60); it climbs there within about a minute. On a screen with a high enough refresh rate, 90 and 120 frames per second can be chosen. Frame generation asks the host for half of the chosen number: 60 means 30 filled in to 60, 120 means 60 filled in to 120.

**Resolution:** with **Match screen**, a computer uses the resolution of the whole screen from 2.1.187 (up to 3440x1440; a 4K screen uses 2560x1440). Starting in a window and switching to full screen later fills the screen without reconnecting. Phones, tablets and cars stay at about 1080p, and so does a computer whose graphics card cannot decode more.

**Mouse in games:** from 2.1.185, clicking the picture in a game or in full screen keeps the mouse inside it, away from the edges and the toolbar. `Ctrl+Alt+Shift+Z` releases or locks it, and `Ctrl+Alt+Shift+X` toggles full screen. Use full screen for games that need Esc (Firefox: version 151 or newer and a host from 2.1.232; hold Esc to leave full screen): in a window the browser releases the mouse when you press Esc, and the next key or click locks it again. For games started from the desktop: from 2.1.188, clicking the picture also locks the mouse while the game hides the cursor, and the mouse is released when the cursor comes back (a menu, or the desktop); click again to continue. This works on Windows hosts and on Linux hosts that capture with KMS or X11. On other hosts, switch to full screen first or press `Ctrl+Alt+Shift+Z` once.

**Shortcuts in the browser:** from 2.1.188 they match the desktop client, all `Ctrl+Alt+Shift+` plus a letter: `Z` releases or locks the mouse, `Q` ends the stream (the app keeps running on the host), `S` shows or hides the status, `X` toggles full screen and `V` types the clipboard text on the host. On devices with a mouse, `Z` and `Q` are shown faintly in the lower left; turn off "Show shortcut hints" in the settings to hide them. The waiting screen before a stream shows one of them at random.
Pressing Alt+F4 on the desktop of a Windows host, or clicking the power icon in its Start menu, opens the "Stream menu" instead of shutting down right away. In a window, Alt+F4 belongs to the browser, which asks before closing the page; it reaches the host only in full screen.

**When the network drops:** from 2.1.181 a notice with **Leave** appears after about 2.5 seconds without data. After 1 minute without a connection the stream is left by itself, and the application list comes back when the network does.

**From outside (always the case in a car):** a car's browser cannot reach the addresses in your home network, so you need an HTTPS address that leads to port 48019 of the host.

- **Cloudflare Tunnel:** add a hostname to your tunnel with the service `https://<host address>:48019` and turn on **No TLS Verify** (or run cloudflared on the host itself with the service `http://127.0.0.1:48019`). No router port has to be opened.
- **Reverse proxy or port forwarding:** use your own certificate (*Browser streaming certificate* and *Browser streaming private key* in the web settings).
- The picture starts over this HTTPS connection and moves to WebRTC (UDP), which has less delay, when the browser can reach the host directly. Forwarding UDP 48019 to the host makes that more likely (turning on *UPnP* in the web settings does it for you if your router supports it); it also works without it.

Do not expose port 47990 (the web settings) to the internet; browser streaming does not need it.

## Playing from outside

- **Tailscale (recommended):** install Tailscale on the host and the client. The host advertises its Tailscale address, and clients remember it as a fallback, so the same pairing works at home and away. On a Windows host, turn on **Preferences > Run unattended** in the Tailscale tray menu; otherwise Tailscale disconnects when the PC is locked or signed out. If the connection falls back to a Tailscale relay (DERP), VipleStream keeps streaming and switches back to a direct path when one becomes available; from 2.1.27 the host also tries this while you look at the host list or watch a video.
- **Relay server (no VPN):** run `tools/viplestream-relay/relay_server.py` on an always-on machine with a public address (TLS can be terminated by Cloudflare Tunnel or nginx). Enter its address on the host (`relay_url`, web UI Network tab: *Signaling Relay URL*) and in the client's settings (desktop: *NAT Traversal (Signaling Relay)*; Android: *Relay Server URL*). Use a `wss://` address: from 2.1.27 clients accept `ws://` only for the same computer, or when it is an IP address in your home network or Tailscale. The client then finds the host through the relay, tunnels the RTSP handshake over one WebSocket, and punches a direct UDP path for video, audio and input. Running your own relay:
  - From 2.1.27 the relay will not start unless it is protected by a pre-shared key (`--psk`) and TLS. For TLS, either give it a certificate (`--tls CERT KEY`), or bind it to loopback (`--host 127.0.0.1`) behind a TLS proxy on the same machine (Cloudflare Tunnel, nginx). Enter the same key on the host (`relay_psk`) and in the client (*Relay PSK*). Example commands are in `tools/viplestream-relay/README.md`.
  - `--allow-open` starts the relay without a key, and `--allow-plaintext` accepts plain `ws://` on an address other than loopback (only for a TLS proxy on another machine). Use `--allow-open` only for testing: without a key anyone who knows the host's UUID can reach it, and the host will not launch apps through such a relay.
  - `--udp-host` sets the address of the UDP tunnel port (`--udp-port`, default 9998) separately from the WebSocket port (`--port`, default 9999). The UDP port carries only authenticated tunnel packets, so it can stay public while the WebSocket port listens on loopback behind the proxy. When UDP cannot get through, clients fall back to the WebSocket connection by themselves; the stream then starts at 1.5 Mbps and follows what that connection can carry, up to your bitrate setting (with an older version on either side it stays at 1.5 Mbps). Over UDP it uses the full bitrate (2.1.27+). Update `relay_server.py` together with the host and the clients to get the newer UDP tunnel (2.1.139), which also works when both sides share one public address or a port changes; the order does not matter.
  - Only one connection at a time can register a host's UUID; another registration with the same UUID is refused, so nobody can take the host's place on the relay. When the host reconnects, it proves it is the same host with the `resume_token` the relay gave it when it registered. The token is kept only in memory, so if the host restarts while its old connection to the relay has not closed cleanly (for example after a network drop), the relay accepts the host again once the old connection has been silent for 60 seconds: the host can take up to about a minute to appear through the relay.
  - The relay logs only message types and the first 8 characters of UUIDs (no stream keys, key hashes or tunnel data).
  - From 2.1.1 the host also requires every request that arrives through the relay (app list, launch, resume, quit, full host info) to be signed with the key of a paired client, so pair the client on the local network first and update the clients together with the host; older clients can still see the host through the relay but cannot start a stream through it.
- **VR over the internet:** works, but a relayed path adds latency; the client measures the round trip before entering VR and tells you when it is too slow.

**Using several networks at once:** when the device has more than one way to reach the host (Wi-Fi and Ethernet, two VPNs, or Wi-Fi and mobile data on Android), turn on **Enable MP-QUIC multipath transport** (hosts allow it by default from 2.1.310; on older ones add the line `mpquic_enabled = enabled` to `sunshine.conf`). **When there is more than one network path** then chooses how they are used:

- **One path at a time** (the default) switches when the path in use fails.
- **Send on all paths at once** keeps the picture and sound going when one path stalls or drops, and sends a full copy on every path: two paths use twice the data, three paths three times. If the connection is too slow for that, only key frames and sound are sent twice until there is room again. Needs 2.1.310 on both the client and the host.
- On Android, mobile data carries only key frames and sound while Wi-Fi works. **Mobile network data cap per session** sets how much one stream may use.
- On Android, while a VPN such as Tailscale is on, mobile data cannot be added as a second path: the VPN does not let other apps go around it. The stream then uses the VPN only.
- An adapter that cannot reach the host directly tries hole punching. Some mobile networks block it; then the path only works if the host's QUIC port (UDP 48010 by default) is reachable from the internet.

If the network drops for more than about 10 seconds the stream ends. The client then waits up to 30 seconds for the host and reconnects by itself when the application is still running; press Back or Esc to stop waiting. This applies to flat-screen streams of 30 seconds or longer: on Android from 2.1.172, on Windows and Linux from 2.1.176, and on the Steam Frame from 2.1.178. From 2.1.193 all of them also try the other known addresses of the PC while waiting, so the stream can come back after you change networks (for example from home Wi-Fi to a phone hotspot, reaching home through Tailscale).

