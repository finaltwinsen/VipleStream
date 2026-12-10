<!--
2.1.1 的 release notes 草稿（2.0.417 之後的全部改動，寫到 2.0.571；版號從 2.0.x 跳到 2.1.x）。發佈時：
1. 定稿後存成 docs/releases/v2.1.1.md（格式見 v2.0.417.md：英文在前、`# 繁體中文` 分隔行不可改）。
   語言切換連結已經照 CLAUDE.md（2026-11-27）寫成 v2.1.1.md 的完整網址，release 內文直接用；
   存成 v2.1.1.md 時可以照留，或像 v2.0.417.md 改成頁內的 #zh-tw／#en。
2. release 標題（--title）：v2.1.1 — Dual-GPU VR acceleration on Windows and Linux, PC VR from Linux hosts, security fixes ｜ Windows 與 Linux 的雙顯卡 VR 加速、Linux 主機的 PC VR、安全性修正
3. 發佈前要確認：Windows server 的安裝程式與 zip 真的帶了 vr\（OpenXR runtime、雙顯卡 layer、OpenComposite、DXVK、PTX 與授權檔）；
   已知限制裡寫「還沒在實機上驗」的項目，驗過就拿掉（Moss 系列在 Windows、GRIP、ACC 已在 12-10 重測並更新）。
4. 把這個檔清回只剩這段說明，給再下一版用。
每一條都要兩種語言對等，功能名稱照介面上的字。安全性修正只寫到影響與強化的層級，不寫觸發方式。這個檔不是已發佈版本的紀錄，可以隨時改。
-->

## v2.1.1 — Dual-GPU VR acceleration on Windows and Linux, PC VR from Linux hosts, security fixes

<a id="en"></a>**English** · [繁體中文](https://github.com/finaltwinsen/VipleStream/blob/main/docs/releases/v2.1.1.md#zh-tw)

This release collects everything since 2.0.417 and starts the 2.1 series. A host with two NVIDIA graphics cards can now render and encode each eye on its own card, on Windows and on Linux ("Dual-GPU VR acceleration"); a new headset setting chooses Automatic, On or Off. A Linux host can now stream PC VR to the Steam Frame. When a way of running a VR game does not work, the host now falls back by itself and remembers what works for that game. Security fixes tighten pairing, the host's HTTP ports, QUIC and the relay. 2.0.417 could be crashed by a device on the local network without pairing, so please update the host, and update the clients with it: connections through a relay now need a paired client's signature. The Windows client now uses OpenSSL for TLS, the headset takes you to the host desktop when Steam is waiting for an answer there, streams hold up better when the host's upload stalls, and the web UI and the Android app are translated into many more languages.

### Assets
Release files use one naming pattern: `VipleStream-<component>-<version>-<system>-<architecture>`. From this release the old short file names are no longer uploaded; see Upgrade.

| File | Description |
|---|---|
| `VipleStream-Server-2.1.1-windows-x64-setup.exe` | **Windows server installer (recommended for a first install)**: registers the service, adds firewall rules, installs ViGEmBus and the Steam Controller forwarding driver (selected by default, can be unticked), and asks once about anonymous logs. Also installs the parts that dual-GPU VR acceleration needs on Windows |
| `VipleStream-Client-2.1.1-windows-x64-setup.exe` | Windows client installer |
| `VipleStream-Client-2.1.1-windows-x64.zip` | Windows client (portable) |
| `VipleStream-Server-2.1.1-windows-x64.zip` | Windows server (portable; also used by self-update) |
| `VipleStream-Android-2.1.1-android-arm.apk` | Android client (Android 9 or later) |
| `VipleStream-Client-2.1.1-linux-x64.deb` | Linux x64 client package (Ubuntu 26.04 or newer; installs to `/opt/viplestream`) |
| `VipleStream-Client-2.1.1-linux-x64.AppImage` | Linux x64 client (portable) |
| `VipleStream-Server-2.1.1-linux-x64.deb` | Linux x64 server (now includes what PC VR needs) |
| `VipleStream-SteamFrame-2.1.1-linux-arm64.run` | **Steam Frame installer in one file** (install script plus client) |
| `VipleStream-Client-2.1.1-linux-arm64.flatpak` | Steam Frame client on its own |
| `VipleStream-SteamFrame-2.1.1-linux-arm64-install.sh` | Steam Frame install script on its own |
| `VipleStream-Drivers-2.1.1-windows-x64.zip` | Windows drivers on their own (same content as in the Server zip, with a README) |

### What's new
- **Dual-GPU VR acceleration** (Windows and Linux hosts): with two NVIDIA graphics cards, each eye is rendered and encoded on its own card. A Vulkan layer on the host does this, so games need no support of their own. On a Linux host it comes with PC VR (below); on a Windows host it is new and on by default.
  - New headset setting **"Dual-GPU VR acceleration"** (under "VR Streaming (Steam Frame)"): **"Automatic"** (default) uses two cards when the host has two suitable cards (at least 4 GB each, the same model or close in speed) and the game is on the list of checked games, and goes back to one card if two cards are slower or something goes wrong. **"On"** uses two cards whenever possible, also for games that have not been checked and for two cards of different speed, goes back only on errors, and tells you when a session still has to use one card. **"Off"** always uses one card. On the host, "Dual-GPU VR acceleration" set to "Disabled" on the VR page of the web settings turns it off for every client.
  - The list of checked games depends on the system. On both: Eleven Table Tennis, PowerBeatsVR, Toy Trains, Tiny Flock, All-In-One Sports VR, Pixel Dungeon VR, Dance Dash, The Light Brigade: Definitive Edition and Hellsweeper VR. Linux only: The Thrill of the Fight, Sword Trip, Moss and Moss: Book II. Windows only: DeoVR Classic - VR Video Player. "Automatic" therefore uses 10 games on a Windows host and 13 on a Linux host. With "On" we also ran other games on two cards. Which games ran on which system, and what the host needs: [Dual-GPU VR acceleration](https://github.com/finaltwinsen/VipleStream/blob/main/docs/dual_gpu.md).
  - **Windows host**: a session on two cards runs the game on VipleStream's own OpenXR runtime instead of SteamVR, with OpenVR games going through OpenComposite and Direct3D 11 games through DXVK. Games that use OpenXR directly work too, and the host finds each game's real executable and graphics API in its Steam folder, so games that are not on the list can be tried with "On". The server now installs these parts (VipleStream's OpenXR runtime, the dual-GPU Vulkan layer, OpenComposite and DXVK) in the `vr` folder of its install directory, with their licenses. A Windows host with one card, and every session that does not use two cards, goes through SteamVR as before.
  - On our Linux test host (two GTX 1660 Ti, 2160×2160 per eye, 144 Hz, real headset), The Thrill of the Fight and PowerBeatsVR send 144 fps on two cards against 108 and 82 fps on one, and Eleven Table Tennis (after its latest update) about 142 fps. Moss and Moss: Book II, Unreal Engine games that draw both eyes into one side-by-side picture, split across the two cards as well: on an emulated headset about 72 → 102–107 fps and 62 → 107 fps. During these sessions the game's window on the host desktop, which nobody in the headset sees, is refreshed 30 times a second instead of at the game's frame rate, which gave about 9–11% more frames in Toy Trains and Moss: Book II.
  - While the game starts, the headset shows the ODD-EYE DRIVE intro instead of a black screen.
- **VR games fall back by themselves and remember what works**: each PC VR launch starts with the best way the host has for the game (two cards, then one card on VipleStream's own VR runtime, then SteamVR on Windows) and steps down when a check fails: the game does not connect or shows no picture, the picture stays black, the second card fails or gets too hot, or, with "Automatic", two cards turn out slower than one or do not really share the work. Going from two cards to one happens in the same launch: the first card takes over both eyes without a break, or the game is started again on one card and the headset says so. On Windows, a game that cannot run on VipleStream's runtime ends that launch with a message and runs through SteamVR from the next launch. The host keeps the result for each game and Steam build, skips what failed next time, and tries the best way again after the game updates. The VR page of the host's web settings lists these games under "VR game compatibility", with "Clear" and "Clear all". If you share anonymous logs, each PC VR launch adds one line with the game's Steam ID and build, how it ended up running and why (no names or paths).
- **PC VR from a Linux host**: a Linux host with an NVIDIA graphics card can now stream PC VR to the Steam Frame. It turns itself on when the host has an NVIDIA card (`vr_linux_capture = disabled` turns it off). The headset's game list shows the VR games in the host's Steam library, checked again every 15 seconds; games are started through Steam as usual (Proton games included) and closed when the session ends. Head and controller tracking, buttons and vibration reach the game, and OpenVR games connect through xrizer. The server package now carries everything this needs. Bitrate changes now reach the Linux VR encoder during a session; before, it stayed at the starting bitrate (150 Mbps by default) for the whole session. During a VR session Steam's overlay is turned off for the game: it could freeze some games (Moss: Book II among them) right after the first frame, and it cannot be seen in the headset anyway.
- **Security fixes**:
  - A flaw in 2.0.417 let a device on the local network crash the host's server without pairing. Fixed; please update the host.
  - Stricter checks of paired client certificates, limits on request size and on connections for the host's HTTP ports, and stricter checks of data that arrives over QUIC, the control connection, RTSP and mDNS. These come from a full code review and a review of the third-party code we ship.
  - **Connections through a relay now need a paired client's signature**: requests that reach the host through a relay (app list, launch, resume, quit, full host details) must be signed by a paired client, as on a direct connection, and the Windows client now verifies the relay server's TLS certificate. **Older clients can still see the host through a relay but cannot start a stream: update the clients together with the host.** The relay server (`relay_server.py`) also checks what it receives more strictly.
  - "Receive file from client..." in the host's tray menu now asks the client: the client opens its own file dialog, and only the file you pick is sent.
  - The Linux server keeps the extra permission that screen capture needs only on its capture thread; the `.deb` sets this up when it installs.
  - The Windows server no longer installs the Steam Controller forwarding driver by itself when it is missing; the installer does (see Upgrade).
  - The headset's built-in browser only opens YouTube and Google sign-in pages.
- **Windows client uses OpenSSL for TLS**: an anonymous log showed a Windows client crashing inside Windows' own TLS library (Schannel) while idle. The Windows client now uses OpenSSL, like the Linux client and the headset; pairing, HTTPS requests to the host, certificate pinning for file transfer and the update check were tested with it, and relay certificate checks with a test program. If the OpenSSL plug-in is missing it falls back to Schannel.
- **Windows client starts on a clean Windows install**: the client zip and installer now carry the Microsoft Visual C++ runtime files they need (`vcruntime140.dll`, `vcruntime140_1.dll`, `msvcp140.dll` and the others the program imports). Before, a PC that never had the "Visual C++ Redistributable" installed showed a missing-DLL error when starting VipleStream. Nothing changes if you already had it; the download grows by under 1 MB.
- **Steam dialogs on the host while you wear the headset**: the first time a game starts, Steam may show a dialog on the host desktop (for example a license agreement) that you cannot see in the headset. The host now notices it, and the headset shows the game and what Steam is asking, then opens the host desktop after 3 seconds ("Open now" or "Cancel") so you can answer with the laser pointer; VR comes back by itself when you are done. Desktop and Android clients explain what to do instead. On Linux hosts, games that offer a choice of launch modes start in their VR mode directly, and Steam's first-time shader processing is no longer taken for a dialog.
- **VR sessions end more clearly**: when the game crashes on the host, the headset says "The game crashed on …" instead of just ending the stream, and the Android client now shows messages for a crashed game, a waiting Steam dialog and a failed second graphics card instead of a bare error code. A game that keeps running after leaving VR without exiting now ends the session instead of leaving you in an empty SteamVR scene.
- **Windows host, VR**: VR-only games no longer appear in the app list of flat clients and cannot be started from one. The VR list follows Steam every 15 seconds, so a newly installed VR game starts in VR. Starting a VR game right after the last session ended no longer fails as busy, and a quick relaunch reuses the idle SteamVR instead of restarting it (both checked with an emulated headset).
- **Steam games survive a dropped client**: if a client was gone for 60 seconds while streaming a Steam game, the host let go of the game but left it running. Now it keeps the game so you can resume or quit it, and the device that resumes it becomes its owner.
- **Network**:
  - When the host's upload stalls, flat multi-link sessions no longer freeze (in our test, choking the host's upload froze the picture for 141 seconds; now a block of about 6 seconds recovers in 0.3–1 s), the control connection is back 1.3–1.4 s after the line clears (was 19–23 s), and sound returns within a second. Single-link 2D streams no longer leave the video stuck behind a full send buffer.
  - Multipath QUIC could starve the audio when a path was congested, leaving a session silent or without sound after heavy loss. That case is fixed (see Known limitations).
  - 2D streams over Tailscale now ask for lost packets to be resent.
  - Remote VR: bitrate control for links with long round trips was reworked. It starts at 20 Mbps, cuts once per congestion event and stops climbing while frames keep waiting for repairs; in headset sessions at 144 fps, frames that could not be recovered dropped from 158 to 11–21. Frame-synthesis motion vectors now scale with the video bitrate (0.4–1.4 Mbps with 6–19 Mbps video).
  - Home Wi-Fi: packet loss that does not depend on the bitrate no longer drags the VR bitrate down step by step; such cuts stop at 10 Mbps or half of the last rate that was proven to get through, whichever is higher.
- **Linux host**:
  - On KDE Plasma each 2D stream gets its own virtual display at the client's resolution and refresh rate. The physical screens are switched off during the stream and come back afterwards, also if the server is killed. The first frame arrives at once and the desktop about 4.5 seconds later. `linux_virtual_display = disabled` turns it off.
  - Release builds include CUDA, so captured frames go straight to the NVIDIA encoder instead of through system memory (which cost about 18 ms per frame at 1440p).
- **Headset**: half-rate VR with frame synthesis no longer flashes a whole wrong frame now and then (confirmed on the local network; not yet over a remote link).
- **Desktop client**: command-line options (`--quic`, `--video-codec`, frame interpolation, `--display-mode` and others) apply to that session only and are no longer saved as your settings. Server-assisted interpolation that switched off because frames arrived late is retried only once frames arrive on time again. On a PC whose graphics driver has no HEVC decoder, the client no longer spends 340–570 ms on HEVC at every start before using H.264. The Windows client updates itself without running a PowerShell script: it checks the sha256, replaces the files itself and restores the old version if anything fails.
- **Translations**: the 18 client strings that were English in every language in 2.0.417 are translated into all 30 languages. The host web UI got 143 more strings in each of 18 languages and the Android app 154 in each of 25 languages.
- **Fixes**: the Windows server could crash now and then when one of its threads ended (for example at the end of a PC VR session); a VR game whose Steam name ends with a space (Dance Dash) did not start from the headset and showed no error; the upstream "Featured Apps" page is removed from the host web UI (it downloaded a list from the upstream website); the tray menu's Donate links, which did nothing, are removed; USB controller rumble on Android no longer blocks the main thread, and the Android app no longer hangs when the launcher's shortcut list is full.

### Known limitations
- VR streams use HEVC (or H.264). AV1 in VR stays switched off, and Linux hosts do not offer it for VR either. Flat streams are not affected.
- Linux host PC VR needs an NVIDIA card and a signed-in desktop session, and uses HEVC only. With one card there is no foveated streaming.
- Dual-GPU VR acceleration needs two NVIDIA cards; an integrated GPU plus one NVIDIA card does not count. "Automatic" uses it only for the games on the list (10 on Windows, 13 on Linux), and all of them except Eleven Table Tennis and The Thrill of the Fight got on the list with a smoke test of a few minutes in the game's menus.
- The slower card sets the pace, so with two cards of very different speed a game can run slower on two cards than on the faster card alone: Arizona Sunshine Remake did on our Windows test host (an RTX 5060 Ti and a much slower GTX 1660 Ti). The Windows results only show that the games run correctly on two cards. "Automatic" does not use such a pair; "On" does not go back to one card for speed, so choose "Automatic" or "Off" for games that get slower.
- Windows host: Half-Life: Alyx always runs through SteamVR. The Thrill of the Fight is not on the Windows list: OpenComposite aborts on VipleStream's runtime, so it runs through SteamVR. Tilt Brush goes back to one card partway through. GRIP runs on two cards, but the cards do not split the work. Assetto Corsa Competizione runs on two cards with the right eye clearly darker than the left. Assetto Corsa, CarX, HITMAN and PixARK have to be switched to VR inside the game, and our test did not get into VR. Moss and Moss: Book II are only on the Linux list: on Windows the picture on two cards is right, but the cards do not split the work, so they run slowly. Sword Trip is Linux only as well: on Windows the game closes by itself within seconds on two cards, and the next launch runs through SteamVR. Games with anti-cheat, games that only use Direct3D 12 and games that ship their own `d3d11.dll` or `dxgi.dll` are not run on VipleStream's runtime.
- Going back to one card because two cards are slower needs a one-card frame rate for the same version of the game, recorded in earlier sessions. Until the host has one, it keeps two cards.
- Linux host: Half-Life: Alyx and HITMAN do not run, and Linux has no SteamVR to fall back to. The Forest shows its picture upside down; this is to be fixed. Arizona Sunshine Remake is judged not to benefit on two cards and goes back to one.
- Foveated streaming with two cards has so far been checked only on an emulated headset, and the ODD-EYE DRIVE intro has only run on a headset nobody was wearing; its text is in English (Chinese plus English in the Chinese UI).
- Answering Steam dialogs from the headset has so far been tried with a headset only against a Linux host. If Steam does not carry on after you accept a license agreement, a Linux host starts the game again; that case could not be reproduced to test it again.
- If you walk out of the SteamVR boundary, the periphery shows your surroundings but the foveated centre still shows the game.
- A 2D session on a single network link still ends if the host's upload is completely blocked for about 5 seconds or more; multi-link sessions survive it.
- Remote VR bitrate was tuned with simulated links and a limited number of headset sessions; in some cases it can still climb back faster than the link allows.
- Most of the new translations (the client in 30 languages, the host web UI and the Android app) are machine translations; only a few languages were spot-checked.
- One anonymous log from a Linux host still shows a session where audio sent over multipath QUIC did not arrive for a long time while video was fine; the cause is being investigated. Turning off "Enable MP-QUIC multipath transport" avoids it.

### Upgrade
- **Update the host and the clients together**: 2.0.417 can be crashed by a device on the local network without pairing (see Security fixes), and through a relay a 2.1.1 host only starts streams for 2.1.1 clients. Windows server: run `VipleStream-Server-2.1.1-windows-x64-setup.exe`, or use "Check for updates..." in the tray menu. If you run your own relay server, replace `relay_server.py` with the one from this release.
- From 2.1.1 only the file names in the table above are uploaded. Installs still on v2.0.338 or earlier look for the old names and cannot update themselves to 2.1.1: install it by hand once ([Install](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.md)), and automatic updates work again from there.
- "Receive file from client..." works only when both the host and the client are 2.1.1. Update them together.
- **Steam Controller forwarding driver (Windows host)**: the server no longer installs it by itself. If you unticked it when you installed the server, run the installer again and keep it ticked, run `Install-VipleSCHid.ps1` from the install folder in an Administrator PowerShell, or set `sc_hid_auto_install = enabled`.
- **Windows host with two NVIDIA cards**: dual-GPU VR acceleration is on by default for the games on the list when the two cards are the same model or close in speed. During such a session the server points the system's OpenXR runtime and your OpenVR runtime path at its own files, registers its Vulkan layer for that game only, and puts DXVK next to the game's executable when the game needs it (it never replaces files the game ships). Everything is put back when the session ends, or at the next start if the server stopped in between. To keep the old behaviour, choose "Off" in the headset, or set "Dual-GPU VR acceleration" to "Disabled" on the host.
- Linux host: PC VR turns itself on when an NVIDIA card is present. During a VR session the server points `active_runtime.json` and `openvrpaths.vrpath` in your home folder (and, for sessions on two cards, a Vulkan implicit layer) at its own files, and adds a Vulkan loader settings file that turns Steam's overlay off for the game; it puts them back afterwards, unless something else changed them in the meantime. It does not switch them while your own SteamVR, Monado or WiVRn is running, and it leaves a loader settings file of your own alone. On KDE, `linux_virtual_display = auto` switches the physical screens off during 2D streams; set it to `disabled` to keep the old behaviour.
- **Android, if your app is called "VipleStream (Debug)"**: that is the debug build that the 1.x releases shipped (package `com.piinsta.debug`). Since 2.0.0 the release APK is a different app, "VipleStream" (package `com.piinsta`), signed with a different key, so installing it does **not** upgrade the old one in place and the old one will never update itself. Install `VipleStream-Android-2.1.1-android-arm.apk`, pair it with each PC again (pairing is stored per app and cannot be carried over), then uninstall "VipleStream (Debug)". If your app is already called "VipleStream", it updates as usual.
- Other clients update themselves, the Steam Frame included. For a first install use one file per device: the `setup` installers on Windows, the `.deb` packages on Linux, the `.apk` on Android and the `.run` file on the Steam Frame.

---

<a id="zh-tw"></a>

# 繁體中文

## v2.1.1 — Windows 與 Linux 的雙顯卡 VR 加速、Linux 主機的 PC VR、安全性修正

[English](https://github.com/finaltwinsen/VipleStream/blob/main/docs/releases/v2.1.1.md#en) · **繁體中文**

這版收錄 2.0.417 之後的所有改動，版號進入 2.1。主機有兩張 NVIDIA 顯示卡時，現在可以讓每隻眼睛各用一張卡算圖與編碼，Windows 與 Linux 都支援（「雙顯卡 VR 加速」）；頭盔設定多了自動、啟用、關閉三種選擇。Linux 主機現在可以把 PC VR 串流到 Steam Frame。VR 遊戲某種跑法不行時，主機現在會自己退到可行的跑法，並記住這款遊戲用哪種可以。安全性修正收緊了配對、主機的 HTTP 埠、QUIC 與中繼（relay）的檢查。2.0.417 在區網上不用配對就能被弄當，請更新主機，也請一起更新 client：經中繼的連線現在需要已配對 client 的簽章。Windows client 改用 OpenSSL 處理 TLS；Steam 在主機上等你回答時，頭盔會帶你到主機桌面處理；主機上行卡住時串流撐得比較住；主機網頁介面與 Android App 多了很多語系的翻譯。

### Asset
發行檔名統一成 `VipleStream-<元件>-<版號>-<系統>-<架構>`。這版起不再上傳舊的短檔名，見 Upgrade。

| 檔案 | 說明 |
|---|---|
| `VipleStream-Server-2.1.1-windows-x64-setup.exe` | **Windows server 安裝程式（第一次安裝建議用這個）**：註冊服務、加防火牆規則、安裝 ViGEmBus 與 Steam Controller 轉發驅動（預設勾選，可取消），並詢問一次是否提供匿名 log。也會安裝 Windows 上雙顯卡 VR 加速需要的元件 |
| `VipleStream-Client-2.1.1-windows-x64-setup.exe` | Windows client 安裝程式 |
| `VipleStream-Client-2.1.1-windows-x64.zip` | Windows client（免安裝） |
| `VipleStream-Server-2.1.1-windows-x64.zip` | Windows server（免安裝；自動更新也用這個） |
| `VipleStream-Android-2.1.1-android-arm.apk` | Android client（Android 9 以上） |
| `VipleStream-Client-2.1.1-linux-x64.deb` | Linux x64 client 安裝包（Ubuntu 26.04 以上；裝到 `/opt/viplestream`） |
| `VipleStream-Client-2.1.1-linux-x64.AppImage` | Linux x64 client（免安裝） |
| `VipleStream-Server-2.1.1-linux-x64.deb` | Linux x64 server（現在附 PC VR 需要的元件） |
| `VipleStream-SteamFrame-2.1.1-linux-arm64.run` | **Steam Frame 單一檔安裝程式**（安裝腳本加 client） |
| `VipleStream-Client-2.1.1-linux-arm64.flatpak` | Steam Frame client 本體 |
| `VipleStream-SteamFrame-2.1.1-linux-arm64-install.sh` | Steam Frame 安裝腳本本體 |
| `VipleStream-Drivers-2.1.1-windows-x64.zip` | Windows 驅動程式獨立包（內容與 Server zip 裡的相同，附 README） |

### What's new
- **雙顯卡 VR 加速**（Windows 與 Linux 主機）：有兩張 NVIDIA 顯示卡時，每隻眼睛各用一張卡算圖與編碼。這由主機上的 Vulkan layer 完成，遊戲本身不必支援。Linux 主機跟著 PC VR 一起提供（見下）；Windows 主機是新功能，預設啟用。
  - 頭盔新設定**「雙顯卡 VR 加速」**（在「VR 串流（Steam Frame）」裡）：**「自動」**（預設）在主機有兩張合適的卡（每張至少 4 GB、同型號或速度相近）、遊戲在驗證清單上時用兩張卡，兩張卡比較慢或出問題時改回一張卡。**「啟用」**能用就用，沒驗證過的遊戲、速度不同的兩張卡也用，只有出錯才改回，這一場還是只能用一張卡時會告訴你原因。**「關閉」**一律用一張卡。主機網頁設定 VR 頁的「雙顯卡 VR 加速」設成「關閉」時，所有 client 都不用。
  - 驗證清單依系統而不同。兩個系統都有：Eleven Table Tennis、PowerBeatsVR、Toy Trains、Tiny Flock、All-In-One Sports VR、Pixel Dungeon VR、Dance Dash、The Light Brigade: Definitive Edition、Hellsweeper VR。只有 Linux：The Thrill of the Fight、劍途（Sword Trip）、Moss、Moss: Book II。只有 Windows：DeoVR Classic - VR Video Player。所以「自動」在 Windows 主機用 10 款、在 Linux 主機用 13 款。選「啟用」時也用兩張卡跑過其他遊戲。哪些遊戲在哪個系統跑過、主機需要什麼：[雙顯卡 VR 加速](https://github.com/finaltwinsen/VipleStream/blob/main/docs/dual_gpu.zh-TW.md)。
  - **Windows 主機**：用兩張卡的場次，遊戲改跑在 VipleStream 自己的 OpenXR runtime 上、不經 SteamVR；OpenVR 遊戲經 OpenComposite，Direct3D 11 遊戲經 DXVK。直接用 OpenXR 的遊戲也可以；主機會從遊戲的 Steam 資料夾找出實際的執行檔與繪圖 API，所以不在清單上的遊戲也能選「啟用」試。server 現在會把這些元件（VipleStream 的 OpenXR runtime、雙顯卡 Vulkan layer、OpenComposite、DXVK）連同授權裝在安裝目錄的 `vr` 資料夾。只有一張卡的 Windows 主機，以及沒有用兩張卡的場次，照舊經 SteamVR。
  - 我們的 Linux 測試主機（兩張 GTX 1660 Ti、每眼 2160×2160、144 Hz、真頭盔）：The Thrill of the Fight 與 PowerBeatsVR 用兩張卡送出 144 fps，單卡時是 108 與 82 fps；Eleven Table Tennis（最近一次更新後）約 142 fps。把兩眼並排畫在同一張圖上的 Unreal Engine 遊戲 Moss 與 Moss: Book II 也分得到兩張卡：模擬頭盔上約 72 → 102～107 fps 與 62 → 107 fps。這些場次裡，遊戲在主機桌面上的視窗（戴頭盔的人看不到）改成每秒更新 30 次，不再跟著遊戲幀率，Toy Trains 與 Moss: Book II 因此多了約 9～11% 的幀數。
  - 遊戲啟動期間頭盔會播 ODD-EYE DRIVE 過場，不是黑畫面。
- **VR 遊戲會自己退到可行的跑法，並記住**：每次啟動 PC VR 遊戲，都先用主機能用的最好跑法（兩張卡，再來是一張卡跑 VipleStream 自己的 VR runtime，最後是 SteamVR（Windows）），檢查沒過就往下退：遊戲沒接上或沒有畫面、畫面一直全黑、第二張卡出錯或過熱，或在「自動」下兩張卡反而比一張慢、工作沒有真的分開。從兩張卡退到一張在同一次啟動裡完成：第一張卡接手兩隻眼、畫面不中斷，或改用一張卡重開遊戲並在頭盔上說明。Windows 上跑不了 VipleStream 的 runtime 的遊戲，那一次啟動會結束並顯示訊息，下一次啟動起經 SteamVR。主機依遊戲與 Steam 版本（build）記下結果，下次略過失敗過的跑法，遊戲更新後再試一次最好的跑法。主機網頁設定的 VR 頁在「VR 遊戲相容性」列出這些遊戲，有「清除」與「全部清除」。有提供匿名 log 的話，每次啟動 PC VR 遊戲會多一行：遊戲的 Steam 編號與版本、最後用哪種跑法、為什麼（不含名稱與路徑）。
- **Linux 主機的 PC VR**：有 NVIDIA 顯示卡的 Linux 主機現在可以把 PC VR 串流到 Steam Frame。主機有 NVIDIA 卡就會自動開啟（`vr_linux_capture = disabled` 可以關掉）。頭盔的遊戲清單會列出主機 Steam 收藏庫裡的 VR 遊戲，每 15 秒重新檢查；遊戲照常由 Steam 開啟（含 Proton 遊戲），場次結束時關閉。頭部與手把的追蹤、按鍵與震動都會傳到遊戲，OpenVR 遊戲經 xrizer 接上。server 安裝包現在附上需要的所有元件。串流中調整碼率現在真的會套用到 Linux 的 VR 編碼器；以前整場停在開場的碼率（預設 150 Mbps）。VR 場次期間，這款遊戲的 Steam overlay 會關掉：它可能讓部分遊戲（例如 Moss: Book II）在第一張畫面之後就凍住，而且戴頭盔本來就看不到。
- **安全性修正**：
  - 2.0.417 有一個漏洞，區網上的裝置不用配對就能讓主機的 server 當掉。已修正，請更新主機。
  - 更嚴格地檢查已配對 client 的憑證、限制主機 HTTP 埠的請求大小與連線數，並更嚴格地檢查經 QUIC、控制連線、RTSP 與 mDNS 收到的資料。這些來自全盤程式碼審查，以及對隨附第三方程式碼的審查。
  - **經中繼的連線現在需要已配對 client 的簽章**：經中繼送到主機的請求（App 清單、啟動、繼續、結束、完整的主機資訊）都要由已配對的 client 簽章，條件跟直連相同；Windows client 現在也會驗證中繼伺服器的 TLS 憑證。**舊版 client 經中繼仍看得到主機，但無法開始串流：請和主機一起更新 client。** 中繼伺服器（`relay_server.py`）本身對收到的資料也檢查得更嚴格。
  - 主機常駐圖示選單的「Receive file from client...」現在會先問 client：由 client 開自己的選檔視窗，只會送出你選的那個檔案。
  - Linux server 只在擷取畫面的執行緒保留擷取需要的額外權限；`.deb` 安裝時會自動設定。
  - Windows server 不會再在缺少 Steam Controller 轉發驅動時自己安裝，改由安裝程式安裝（見 Upgrade）。
  - 頭盔內建的瀏覽器只開 YouTube 與 Google 登入頁。
- **Windows client 改用 OpenSSL 處理 TLS**：匿名 log 裡有一次 Windows client 閒置時在 Windows 內建的 TLS 函式庫（Schannel）裡當掉。Windows client 現在和 Linux client、頭盔一樣用 OpenSSL；配對、對主機的 HTTPS、檔案傳輸的憑證比對與更新檢查都用它實際測過，中繼連線的憑證檢查用測試程式驗過。OpenSSL 外掛不在時會退回 Schannel。
- **Windows client 在全新安裝的 Windows 上也開得起來**：client 的 zip 與安裝程式現在自帶需要的 Microsoft Visual C++ 執行元件（`vcruntime140.dll`、`vcruntime140_1.dll`、`msvcp140.dll`，以及程式匯入的其他幾個）。以前沒裝過「Visual C++ 可轉散發套件」的電腦，啟動 VipleStream 會跳出找不到 DLL 的錯誤。原本就裝過的電腦沒有差別；下載檔多不到 1 MB。
- **戴著頭盔處理主機上的 Steam 對話框**：第一次開某款遊戲時，Steam 可能在主機桌面跳出對話框（例如授權合約），戴著頭盔看不到。現在主機會偵測到，頭盔顯示遊戲名稱與 Steam 在問什麼，3 秒後開啟主機桌面（可按「立即開啟」或「取消」），讓你用雷射指標處理；處理完會自動回到 VR。桌面與 Android client 則會說明該怎麼做。Linux 主機上，有多種啟動方式可選的遊戲會直接用 VR 模式開啟，Steam 第一次處理著色器也不會再被當成對話框。
- **VR 場次結束時說得更清楚**：遊戲在主機上當掉時，頭盔會顯示「…上的遊戲當掉了」，不再只是串流結束；Android client 遇到遊戲當掉、Steam 對話框等待處理、第二張顯示卡出錯時，也會顯示說明，不再只有錯誤碼。離開 VR 後一直不結束的遊戲，現在會結束這一場，不會讓你停在空的 SteamVR 場景。
- **Windows 主機的 VR**：純 VR 遊戲不再出現在平面 client 的 app 清單，也不能從平面 client 啟動。VR 清單每 15 秒跟 Steam 同步一次，新裝的 VR 遊戲會以 VR 啟動。上一場剛結束就再開 VR 遊戲不會再回報忙碌；短時間內重開時沿用閒置的 SteamVR，不再重新啟動（兩者都用模擬頭盔驗過）。
- **client 斷線時保留 Steam 遊戲**：串流 Steam 遊戲時 client 斷線 60 秒，主機會放掉這款遊戲、卻讓它繼續跑。現在主機會保留遊戲，讓你接回或結束；接回的那台裝置會成為它的擁有者。
- **網路**：
  - 主機上行卡住時，平面多連線場次不再凍結（測試中掐住主機上行，畫面原本會凍結 141 秒；現在卡約 6 秒也在 0.3～1 秒內恢復），線路恢復後 1.3～1.4 秒控制連線就接回（原本 19～23 秒），聲音一秒內回來。單一連線的 2D 串流，影像也不會再卡在塞滿的送出緩衝後面。
  - MP-QUIC 在某條路徑塞住時可能讓音訊送不出去，整場沒有聲音，或丟包嚴重之後聲音再也沒回來。這個情況已修正（見已知限制）。
  - 經 Tailscale 的 2D 串流現在也會要求補送遺失的封包。
  - 外地 VR：往返時間長的線路，碼率控制整組重做。起始 20 Mbps、同一次塞車只降一刀，畫面一直在等補包時就停止回升；頭盔 144 fps 的場次中，救不回的畫面從 158 張降到 11～21 張。補幀用的動態向量依影像碼率調整（影像 6～19 Mbps 時向量 0.4～1.4 Mbps）。
  - 家用 Wi-Fi：跟碼率無關的丟包不再一刀一刀壓低 VR 碼率；這類降碼最低只到 10 Mbps 與最近確認送得動的碼率的一半兩者中較高的那個。
- **Linux 主機**：
  - 在 KDE Plasma 上，每場 2D 串流會建一個照 client 解析度與更新率的虛擬螢幕。串流期間實體螢幕關閉，結束後恢復，server 被強制結束時也一樣。第一張畫面立刻送出，桌面約 4.5 秒後出現。`linux_virtual_display = disabled` 可以關掉。
  - 發佈版帶 CUDA，擷取的畫面直接交給 NVIDIA 編碼器，不再繞經系統記憶體（1440p 時每幀約多花 18 ms）。
- **頭盔**：半速 VR 補幀時不再偶爾閃一整張錯的畫面（區網上戴著頭盔確認過，外地線路還沒）。
- **桌面 client**：命令列參數（`--quic`、`--video-codec`、補幀、`--display-mode` 等）只用在那一場，不會再被存成你的設定。主機協力補幀因為收到的幀太慢而停用後，要等收幀恢復準時才會再試。顯示卡驅動沒有 HEVC 解碼的電腦，每次啟動不再先花 340～570 ms 試 HEVC 才改用 H.264。Windows client 自動更新不再執行 PowerShell 腳本：由程式自己核對 sha256、換檔，任何一步失敗就還原舊版。
- **翻譯**：2.0.417 在所有語系都顯示英文的 18 句 client 字串，30 個語系都補齊了。主機網頁介面 18 個語系各補 143 句，Android App 25 個語系各補 154 句。
- **修正**：Windows server 在某個執行緒結束時偶爾會當掉（例如 PC VR 場次結束時）；Steam 上名稱結尾多一個空白的 VR 遊戲（Dance Dash）從頭盔開不起來，也沒有任何錯誤；主機網頁介面拿掉上游的「精選應用程式」頁（它會向上游網站下載清單）；常駐圖示選單裡點了沒反應的 Donate 連結拿掉；Android 的 USB 手把震動不再卡住主執行緒，桌面捷徑滿了時 App 也不會再卡住。

### 已知限制
- VR 串流用 HEVC（或 H.264）。VR 的 AV1 仍然關閉，Linux 主機的 VR 也不提供 AV1。平面串流不受影響。
- Linux 主機的 PC VR 需要 NVIDIA 顯示卡與已登入的桌面工作階段，只用 HEVC。單卡時沒有注視點串流。
- 雙顯卡 VR 加速需要兩張 NVIDIA 顯示卡，內顯加一張 NVIDIA 卡不算。「自動」只對清單上的遊戲使用（Windows 10 款、Linux 13 款）；除了 Eleven Table Tennis 與 The Thrill of the Fight，其餘都是憑在遊戲選單跑幾分鐘的冒煙測試進清單的。
- 速度由較慢的那張卡決定，所以兩張卡速度差很多時，遊戲用兩張卡可能比只用較快那張還慢：Arizona Sunshine Remake 在我們的 Windows 測試主機（一張 RTX 5060 Ti 加一張慢很多的 GTX 1660 Ti）上就是這樣。Windows 的結果只證明了這些遊戲能正確地用兩張卡跑。「自動」不會用這種組合；「啟用」不會因為速度改回一張卡，變慢的遊戲請選「自動」或「關閉」。
- Windows 主機：Half-Life: Alyx 一律經 SteamVR。The Thrill of the Fight 不在 Windows 的清單上：OpenComposite 在 VipleStream 的 runtime 上會中止，改經 SteamVR。Tilt Brush 會中途改回一張卡。GRIP 能用雙卡跑，但兩張卡沒有分工。Assetto Corsa Competizione 能用雙卡跑，但右眼明顯比左眼暗。Assetto Corsa、CarX、HITMAN、PixARK 要在遊戲裡切到 VR，測試時沒進到 VR。Moss 與 Moss: Book II 只在 Linux 的清單上：Windows 雙卡的畫面正確，但兩張卡沒有分工，跑得很慢。劍途（Sword Trip）也只在 Linux 的清單上：Windows 雙卡時遊戲幾秒後自己結束，下一次啟動改走 SteamVR。有反作弊的遊戲、只用 Direct3D 12 的遊戲，以及自帶 `d3d11.dll` 或 `dxgi.dll` 的遊戲，不會跑在 VipleStream 的 runtime 上。
- 因為兩張卡比較慢而改回一張卡，需要同一版遊戲在之前的場次記下的單卡幀率；還沒有時維持兩張卡。
- Linux 主機：Half-Life: Alyx 與 HITMAN 跑不起來，而且 Linux 沒有 SteamVR 可以退。The Forest 的畫面上下顛倒，之後處理。Arizona Sunshine Remake 被判定雙卡沒有好處，會退回一張卡。
- 雙顯卡下的注視點串流目前只在模擬頭盔上驗過，ODD-EYE DRIVE 過場也只在沒有人戴的頭盔上跑過；過場文字是英文（中文介面是中文加英文）。
- 在頭盔裡處理 Steam 對話框，目前只有連 Linux 主機時戴著頭盔用過。接受授權合約後 Steam 沒有繼續啟動時，Linux 主機會重新啟動遊戲；這個情況沒能再重現來測。
- 走出 SteamVR 邊界時，周邊會顯示現實環境，但中間的注視點仍是遊戲畫面。
- 只有一條網路連線的 2D 場次，主機上行完全卡住約 5 秒以上時仍會結束；多連線的場次撐得住。
- 外地 VR 的碼率控制是用模擬線路與有限的頭盔場次調的；某些情況下回升仍可能比線路承受得了的快。
- 新補的翻譯（client 30 個語系、主機網頁介面、Android）大多是機器翻譯，只抽查了少數幾個語系。
- 有一份 Linux 主機的匿名 log，音訊走 MP-QUIC 時有很長一段時間沒送到，影像正常；原因調查中。關掉「啟用 MP-QUIC 多路徑傳輸」可以避開。

### Upgrade
- **請一起更新主機與 client**：2.0.417 在區網上不用配對就能被弄當（見「安全性修正」），而 2.1.1 的主機經中繼只會替 2.1.1 的 client 開始串流。Windows server：執行 `VipleStream-Server-2.1.1-windows-x64-setup.exe`，或用常駐圖示選單的「Check for updates...」。自己架中繼伺服器的話，`relay_server.py` 也換成這一版的。
- 2.1.1 起只上傳上表的檔名。還停在 v2.0.338 或更早的已安裝程式只會找舊檔名，沒辦法自動更新到 2.1.1：請手動安裝一次（[安裝說明](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.zh-TW.md)），之後就能照常自動更新。
- 「Receive file from client...」要主機與 client 都是 2.1.1 才能用。請一起更新。
- **Steam Controller 轉發驅動（Windows 主機）**：server 不會再自己安裝。安裝 server 時取消勾選過的話，請再執行一次安裝程式並保持勾選、在安裝資料夾用系統管理員 PowerShell 執行 `Install-VipleSCHid.ps1`，或設定 `sc_hid_auto_install = enabled`。
- **有兩張 NVIDIA 顯示卡的 Windows 主機**：兩張卡同型號或速度相近時，清單上的遊戲預設會用雙顯卡 VR 加速。這種場次期間，server 會把系統的 OpenXR runtime 與你的 OpenVR runtime 路徑指向自己的檔案、只替那款遊戲登錄自己的 Vulkan layer，遊戲需要時在遊戲執行檔旁放 DXVK（不會蓋掉遊戲自己帶的檔案）。場次結束時全部改回；server 中途停掉的話，下次啟動時改回。想維持舊行為，在頭盔選「關閉」，或在主機把「雙顯卡 VR 加速」設成「關閉」。
- Linux 主機：有 NVIDIA 卡時 PC VR 會自動開啟。VR 場次期間，server 會把你家目錄裡的 `active_runtime.json`、`openvrpaths.vrpath`（兩張卡的場次還有一個 Vulkan implicit layer）指向自己的檔案，並加一個讓 Steam overlay 對這款遊戲關閉的 Vulkan loader 設定檔；結束後改回來，中途被別的程式改過就不動。你自己的 SteamVR、Monado 或 WiVRn 正在跑時不會切換；你自己已經有 loader 設定檔時也不動它。KDE 上 `linux_virtual_display = auto` 會在 2D 串流期間關掉實體螢幕；想維持舊行為請設成 `disabled`。
- **Android：你的 App 名稱是「VipleStream (Debug)」時**：那是 1.x 版發佈的偵錯建置（套件名稱 `com.piinsta.debug`）。2.0.0 起發佈的 APK 是另一個 App「VipleStream」（套件名稱 `com.piinsta`），簽章金鑰也不同，所以安裝它**不會**原地升級舊的那一個，舊的也永遠不會自己更新。請安裝 `VipleStream-Android-2.1.1-android-arm.apk`，跟每一台電腦重新配對（配對資料跟著 App、帶不過去），再解除安裝「VipleStream (Debug)」。App 名稱已經是「VipleStream」的話，照常更新即可。
- 其他 client 會自動更新，Steam Frame 也是。第一次安裝每台裝置用一個檔案：Windows 用 `setup` 安裝程式、Linux 用 `.deb`、Android 用 `.apk`、Steam Frame 用 `.run`。
