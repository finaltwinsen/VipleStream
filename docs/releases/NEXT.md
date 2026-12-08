<!--
2.1.1 的 release notes 草稿（2.0.417 之後的全部改動；版號從 2.0.x 跳到 2.1.x）。發佈時：
1. 定稿後存成 docs/releases/v2.1.1.md（格式見 v2.0.417.md：英文在前、`# 繁體中文` 分隔行不可改）；
2. 把這個檔清回只剩這段說明，給再下一版用。
每一條都要兩種語言對等，功能名稱照介面上的字。這個檔不是已發佈版本的紀錄，可以隨時改。
-->

## v2.1.1 — PC VR from Linux hosts, dual-GPU VR acceleration, security fixes

<a id="en"></a>**English** · [繁體中文](#zh-tw)

This release collects everything since 2.0.417 and starts the 2.1 series. A Linux host can now stream PC VR to the Steam Frame, and a Linux host with two NVIDIA cards of the same model can render and encode each eye on its own card. It also fixes a flaw in 2.0.417 that let any device on the local network, without pairing, crash the host again and again, so please update your host. The Windows client now uses OpenSSL for TLS, the headset takes you to the host desktop when Steam is waiting for an answer there, streams hold up better when the host's upload stalls, and the web UI and the Android app are translated into many more languages.

### Assets
Release files use one naming pattern: `VipleStream-<component>-<version>-<system>-<architecture>`. From this release the old short file names are no longer uploaded; see Upgrade.

| File | Description |
|---|---|
| `VipleStream-Server-2.1.1-windows-x64-setup.exe` | **Windows server installer (recommended for a first install)**: registers the service, adds firewall rules, installs ViGEmBus and the Steam Controller forwarding driver (selected by default, can be unticked), and asks once about anonymous logs |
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
- **PC VR from a Linux host**: a Linux host with an NVIDIA graphics card can now stream PC VR to the Steam Frame. It turns itself on when the host has an NVIDIA card (`vr_linux_capture = disabled` turns it off). The headset's game list shows the VR games in the host's Steam library, checked again every 15 seconds; games are started through Steam as usual (Proton games included) and closed when the session ends. Head and controller tracking, buttons and vibration reach the game, and OpenVR games connect through xrizer. The server package now carries everything this needs. Bitrate changes now reach the Linux VR encoder during a session; before, it stayed at the starting bitrate (150 Mbps by default) for the whole session.
- **Dual-GPU VR acceleration** (Linux host): with two NVIDIA cards of the same model (at least 4 GB each), each eye is rendered and encoded on its own card. It turns on by itself for the games on the list: Eleven Table Tennis, The Thrill of the Fight, PowerBeatsVR, Toy Trains, Tiny Flock and Sword Trip; other games use one card as before. Measured at 2160×2160 per eye and 144 Hz: Eleven Table Tennis went from 99.5 to 135.1 rendered fps, and The Thrill of the Fight and PowerBeatsVR reach 144. With one card the host sent fewer frames than the game rendered (66–108 fps); with two cards both numbers matched.
  - If a game turns out not to work across two cards, the first card takes over both eyes without breaking the picture and the headset shows "Dual-GPU VR acceleration: turned off (…)". If the second card itself fails, the session ends with a message. Either way the host remembers the game and uses one card for it until you clear the entry.
  - The VR page of the host's web settings has "Dual-GPU VR acceleration" ("Automatic (recommended)" / "Disabled"), "Try games that are not on the list", whether this host qualifies and why, and the failed games with "Clear". While the game starts, the headset shows the ODD-EYE DRIVE intro instead of a black screen. Details: [Dual-GPU VR acceleration](https://github.com/finaltwinsen/VipleStream/blob/main/docs/dual_gpu.md).
- **Security fixes**:
  - In 2.0.417 any device on the local network could make the host's server exit, without pairing, by disconnecting in the middle of a request to the HTTP, web UI or RTSP port: all streams dropped, the service restarted about 3 seconds later, and it could be repeated. Fixed, together with related hardening of the RTSP and web UI handling and of input checks.
  - "Receive file from client..." in the host's tray menu let the host browse the client's folders and take any file, without the client agreeing. Now the client opens its own file dialog and only the file you pick is sent.
  - Relay server: a connection that had not registered could overwrite another device's STUN endpoint, and WebSocket frames had no size limit (now 1 MiB). The Windows client now verifies the relay server's TLS certificate (system trust plus host name, or a pinned self-signed certificate).
  - From a full code review: the desktop client could read past a too-short pairing reply, a host ID could make the Android client write outside its cache folder, and several crashes in the server (stream shutdown, thumbnails, Linux virtual gamepads, Linux audio and NVFBC capture) are fixed.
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
- **Fixes**: the upstream "Featured Apps" page is removed from the host web UI (it downloaded a list from the upstream website); the tray menu's Donate links, which did nothing, are removed; USB controller rumble on Android no longer blocks the main thread, and the Android app no longer hangs when the launcher's shortcut list is full.

### Known limitations
- VR streams use HEVC (or H.264). AV1 in VR stays switched off, and Linux hosts do not offer it for VR either. Flat streams are not affected.
- Linux host PC VR needs an NVIDIA card and a signed-in desktop session, and uses HEVC only. With one card there is no foveated streaming.
- Dual-GPU VR acceleration works only on Linux hosts and only for the listed games. PowerBeatsVR, Toy Trains, Tiny Flock and Sword Trip have only had a five-minute smoke test on an emulated headset and use cautious settings in which both cards still draw most of the scene, so the gain comes from capturing and encoding each eye on its own card. Eleven Table Tennis averages about 135 fps, not 144. Foveated streaming with two cards has so far been checked only on an emulated headset, and the ODD-EYE DRIVE intro has only run on a headset nobody was wearing; its text is in English (Chinese plus English in the Chinese UI).
- Answering Steam dialogs from the headset has so far been tried with a headset only against a Linux host. If Steam does not carry on after you accept a license agreement, a Linux host starts the game again; that case could not be reproduced to test it again.
- If you walk out of the SteamVR boundary, the periphery shows your surroundings but the foveated centre still shows the game.
- A 2D session on a single network link still ends if the host's upload is completely blocked for about 5 seconds or more; multi-link sessions survive it.
- Remote VR bitrate was tuned with simulated links and a limited number of headset sessions; in some cases it can still climb back faster than the link allows.
- Most of the new web UI and Android translations are machine translations; only a few languages were spot-checked.
- One anonymous log from a Linux host still shows a session where audio sent over multipath QUIC did not arrive for a long time while video was fine; the cause is being investigated. Turning off "Enable MP-QUIC multipath transport" avoids it.
- The Windows builds are still not code-signed, and Microsoft Defender has occasionally flagged one version's `VipleStream.exe` by mistake. What to do is now written down: [If antivirus removes VipleStream on Windows](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.md#antivirus-en).

### Upgrade
- **Update the host**: 2.0.417 can be crashed by any device on the local network (see Security fixes). Windows server: run `VipleStream-Server-2.1.1-windows-x64-setup.exe`, or use "Check for updates..." in the tray menu.
- From 2.1.1 only the file names in the table above are uploaded. Installs still on v2.0.338 or earlier look for the old names and cannot update themselves to 2.1.1: install it by hand once ([Install](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.md)), and automatic updates work again from there.
- "Receive file from client..." works only when both the host and the client are 2.1.1: a new client refuses the old way of browsing its files. Update them together.
- Linux host: PC VR turns itself on when an NVIDIA card is present. During a VR session the server points `active_runtime.json` and `openvrpaths.vrpath` in your home folder (and, for dual-GPU sessions, a Vulkan implicit layer) at its own files and puts them back afterwards, unless something else changed them in the meantime; it does not switch them while your own SteamVR, Monado or WiVRn is running. On KDE, `linux_virtual_display = auto` switches the physical screens off during 2D streams; set it to `disabled` to keep the old behaviour.
- **Android, if your app is called "VipleStream (Debug)"**: that is the debug build that the 1.x releases shipped (package `com.piinsta.debug`). Since 2.0.0 the release APK is a different app, "VipleStream" (package `com.piinsta`), signed with a different key, so installing it does **not** upgrade the old one in place and the old one will never update itself. Install `VipleStream-Android-2.1.1-android-arm.apk`, pair it with each PC again (pairing is stored per app and cannot be carried over), then uninstall "VipleStream (Debug)". If your app is already called "VipleStream", it updates as usual.
- Other clients update themselves, the Steam Frame included. For a first install use one file per device: the `setup` installers on Windows, the `.deb` packages on Linux, the `.apk` on Android and the `.run` file on the Steam Frame.

---

<a id="zh-tw"></a>

# 繁體中文

## v2.1.1 — Linux 主機的 PC VR、雙顯卡 VR 加速、安全性修正

[English](#en) · **繁體中文**

這版收錄 2.0.417 之後的所有改動，版號進入 2.1。Linux 主機現在可以把 PC VR 串流到 Steam Frame；Linux 主機有兩張同型號的 NVIDIA 顯示卡時，每隻眼睛可以各用一張卡算圖與編碼。這版也修正 2.0.417 的一個漏洞：區網上任何裝置不用配對就能讓主機一再當掉，請更新主機。Windows client 改用 OpenSSL 處理 TLS；Steam 在主機上等你回答時，頭盔會帶你到主機桌面處理；主機上行卡住時串流撐得比較住；主機網頁介面與 Android App 多了很多語系的翻譯。

### Asset
發行檔名統一成 `VipleStream-<元件>-<版號>-<系統>-<架構>`。這版起不再上傳舊的短檔名，見 Upgrade。

| 檔案 | 說明 |
|---|---|
| `VipleStream-Server-2.1.1-windows-x64-setup.exe` | **Windows server 安裝程式（第一次安裝建議用這個）**：註冊服務、加防火牆規則、安裝 ViGEmBus 與 Steam Controller 轉發驅動（預設勾選，可取消），並詢問一次是否提供匿名 log |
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
- **Linux 主機的 PC VR**：有 NVIDIA 顯示卡的 Linux 主機現在可以把 PC VR 串流到 Steam Frame。主機有 NVIDIA 卡就會自動開啟（`vr_linux_capture = disabled` 可以關掉）。頭盔的遊戲清單會列出主機 Steam 收藏庫裡的 VR 遊戲，每 15 秒重新檢查；遊戲照常由 Steam 開啟（含 Proton 遊戲），場次結束時關閉。頭部與手把的追蹤、按鍵與震動都會傳到遊戲，OpenVR 遊戲經 xrizer 接上。server 安裝包現在附上需要的所有元件。串流中調整碼率現在真的會套用到 Linux 的 VR 編碼器；以前整場停在開場的碼率（預設 150 Mbps）。
- **雙顯卡 VR 加速**（Linux 主機）：有兩張同型號的 NVIDIA 顯示卡（各至少 4 GB）時，每隻眼睛各用一張卡算圖與編碼。清單上的遊戲會自動啟用：Eleven Table Tennis、The Thrill of the Fight、PowerBeatsVR、Toy Trains、Tiny Flock、Sword Trip；其他遊戲照舊用一張卡。每眼 2160×2160、144 Hz 實測：Eleven Table Tennis 的算圖幀數從 99.5 升到 135.1，The Thrill of the Fight 與 PowerBeatsVR 達到 144。單卡時主機送出的幀數比遊戲算出來的少（66～108 fps），雙顯卡時兩者一致。
  - 遊戲不適合分到兩張卡時，第一張卡會接手兩隻眼，畫面不中斷，頭盔顯示「雙顯卡 VR 加速：已停用（…）」；第二張卡本身出錯時，這一場會結束並顯示原因。兩種情況主機都會記下來，這款遊戲之後改用一張卡，直到你清除紀錄。
  - 主機網頁設定的 VR 頁有「雙顯卡 VR 加速」（「自動（建議）」／「關閉」）、「不在清單的遊戲也試用」、這台主機符不符合條件與原因，以及出錯過的遊戲與「清除」鈕。遊戲啟動期間頭盔會播 ODD-EYE DRIVE 過場，不是黑畫面。詳見[雙顯卡 VR 加速](https://github.com/finaltwinsen/VipleStream/blob/main/docs/dual_gpu.zh-TW.md)。
- **安全性修正**：
  - 2.0.417 的 HTTP、網頁管理、RTSP 三個埠，區網上任何裝置不用配對，只要在請求送到一半時斷線，就能讓主機的 server 結束：所有串流中斷，服務約 3 秒後重啟，而且可以一再重複。已修正，並一起補強 RTSP、網頁管理與輸入檢查。
  - 主機常駐圖示選單的「Receive file from client...」原本可以讓主機瀏覽 client 的資料夾、取走任意檔案，client 端不必同意。現在改由 client 開自己的選檔視窗，只會送出你選的那個檔案。
  - 中繼伺服器：沒有註冊的連線能改寫別台裝置的 STUN 端點，WebSocket frame 也沒有大小上限（現在是 1 MiB）。Windows client 現在會驗證中繼伺服器的 TLS 憑證（系統信任加主機名稱，或釘選自簽憑證）。
  - 全盤程式碼審查找到的問題：桌面 client 遇到過短的配對回應會越界讀取、主機 ID 能讓 Android client 寫到快取資料夾外面，以及 server 的幾個當機（結束串流、縮圖、Linux 虛擬手把、Linux 音訊與 NVFBC 擷取）都已修正。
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
- **修正**：主機網頁介面拿掉上游的「精選應用程式」頁（它會向上游網站下載清單）；常駐圖示選單裡點了沒反應的 Donate 連結拿掉；Android 的 USB 手把震動不再卡住主執行緒，桌面捷徑滿了時 App 也不會再卡住。

### 已知限制
- VR 串流用 HEVC（或 H.264）。VR 的 AV1 仍然關閉，Linux 主機的 VR 也不提供 AV1。平面串流不受影響。
- Linux 主機的 PC VR 需要 NVIDIA 顯示卡與已登入的桌面工作階段，只用 HEVC。單卡時沒有注視點串流。
- 雙顯卡 VR 加速只支援 Linux 主機與清單上的遊戲。PowerBeatsVR、Toy Trains、Tiny Flock、Sword Trip 只在模擬頭盔上做過五分鐘的冒煙測試，用的是保守設定，兩張卡仍然各自畫大部分的場景，好處來自每隻眼睛在自己那張卡上擷取與編碼。Eleven Table Tennis 平均約 135 fps，沒有到 144。雙顯卡下的注視點串流目前只在模擬頭盔上驗過，ODD-EYE DRIVE 過場也只在沒有人戴的頭盔上跑過；過場文字是英文（中文介面是中文加英文）。
- 在頭盔裡處理 Steam 對話框，目前只有連 Linux 主機時戴著頭盔用過。接受授權合約後 Steam 沒有繼續啟動時，Linux 主機會重新啟動遊戲；這個情況沒能再重現來測。
- 走出 SteamVR 邊界時，周邊會顯示現實環境，但中間的注視點仍是遊戲畫面。
- 只有一條網路連線的 2D 場次，主機上行完全卡住約 5 秒以上時仍會結束；多連線的場次撐得住。
- 外地 VR 的碼率控制是用模擬線路與有限的頭盔場次調的；某些情況下回升仍可能比線路承受得了的快。
- 主機網頁介面與 Android 新補的翻譯大多是機器翻譯，只抽查了少數幾個語系。
- 有一份 Linux 主機的匿名 log，音訊走 MP-QUIC 時有很長一段時間沒送到，影像正常；原因調查中。關掉「啟用 MP-QUIC 多路徑傳輸」可以避開。
- Windows 版仍然沒有程式碼簽章，Microsoft Defender 偶爾會把某一版的 `VipleStream.exe` 誤判成惡意程式。處理方式已寫成文件：[Windows 上被防毒軟體移走時](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.zh-TW.md#antivirus-zh)。

### Upgrade
- **請更新主機**：2.0.417 可以被區網上任何裝置弄當（見「安全性修正」）。Windows server：執行 `VipleStream-Server-2.1.1-windows-x64-setup.exe`，或用常駐圖示選單的「Check for updates...」。
- 2.1.1 起只上傳上表的檔名。還停在 v2.0.338 或更早的已安裝程式只會找舊檔名，沒辦法自動更新到 2.1.1：請手動安裝一次（[安裝說明](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.zh-TW.md)），之後就能照常自動更新。
- 「Receive file from client...」要主機與 client 都是 2.1.1 才能用：新版 client 會拒絕舊的瀏覽檔案方式。請一起更新。
- Linux 主機：有 NVIDIA 卡時 PC VR 會自動開啟。VR 場次期間，server 會把你家目錄裡的 `active_runtime.json`、`openvrpaths.vrpath`（雙顯卡場次還有一個 Vulkan implicit layer）指向自己的檔案，結束後改回來；中途被別的程式改過就不動。你自己的 SteamVR、Monado 或 WiVRn 正在跑時不會切換。KDE 上 `linux_virtual_display = auto` 會在 2D 串流期間關掉實體螢幕；想維持舊行為請設成 `disabled`。
- **Android：你的 App 名稱是「VipleStream (Debug)」時**：那是 1.x 版發佈的偵錯建置（套件名稱 `com.piinsta.debug`）。2.0.0 起發佈的 APK 是另一個 App「VipleStream」（套件名稱 `com.piinsta`），簽章金鑰也不同，所以安裝它**不會**原地升級舊的那一個，舊的也永遠不會自己更新。請安裝 `VipleStream-Android-2.1.1-android-arm.apk`，跟每一台電腦重新配對（配對資料跟著 App、帶不過去），再解除安裝「VipleStream (Debug)」。App 名稱已經是「VipleStream」的話，照常更新即可。
- 其他 client 會自動更新，Steam Frame 也是。第一次安裝每台裝置用一個檔案：Windows 用 `setup` 安裝程式、Linux 用 `.deb`、Android 用 `.apk`、Steam Frame 用 `.run`。
