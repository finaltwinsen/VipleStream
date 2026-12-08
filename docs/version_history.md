# VipleStream — Version history

<a id="en"></a>**English** · [繁體中文](#zh-tw)

Part of the [VipleStream README](../README.md#en). One line per release, newest first. The README shows only the newest 5.

| Version | Highlights |
|---|---|
| **2.0.417** | Server-assisted frame interpolation for flat streams (the host computes motion before encoding, so any client GPU, integrated ones included, can interpolate; Windows, Linux and Android clients, Windows and Linux hosts; the default interpolation method on Windows and Linux clients and an option on Android; turns itself off when the host or client is too slow); server-assisted motion vectors for half-rate VR on the Steam Frame (lower headset GPU load and power); automatic per-game VR render scale; sharper upscaling of low-resolution streams chosen by measured GPU cost; resizable virtual screen and an on-screen shortcut list in headset 2D streaming; video mode detects the VR format from the picture; "Desktop mode" and "Report a problem" in the clients; the Linux host wakes sleeping screens before capture; fewer needless frame drops on connections that deliver packets out of order; release files switch to one naming pattern (old names uploaded once more) |
| **2.0.338** | One game list on the Steam Frame (no mode to pick first: VR-only games go into VR, games that work both ways ask once, the rest open on the virtual screen); flat games that become VR through an injector such as UEVR can be started from the headset (`vr_launch_hooks`, Touch-style controllers, the desktop game theater kept closed); VR frame synthesis with game motion vectors uses depth and keeps moving when the game is slower than the stream; flat-screen streams no longer send more frames than requested; both ends of a stream share an id in anonymous logs, and failed uploads are sent later |
| **2.0.318** | Game motion vectors for VR frame synthesis (the headset can use the game's own motion vectors for its in-between frames and keeps HUDs from smearing; needs the UEVR plugin built from `Sunshine/tools/uevr_mv_plugin`, not included in the release yet); flat-screen static pictures now reach the requested frame rate (64 → 144 fps); precise timers for delayed input work; a full security and robustness review (web UI first-time setup, login lockout, PIN with two pending pairings, launch only via relay token, relay PSK required to launch, encoder teardown and capture-error recovery, idle power use); **desktop client self-update was broken in 2.0.285 — update it by hand once**; anonymous logs mask user and device names more thoroughly. |
| **2.0.285** | VITURE Beast glasses on Android: SteamVR games in 3D side by side with head tracking from the glasses (no VRto3D needed), adaptive gyro drift and noise handling remembered per pair of glasses, head-pose prediction plus rotational timewarp on the phone, an on-screen trigger button; Meta Quest client groundwork; optional anonymous log upload (the host, Android and desktop clients ask once at first start); installers for the Windows server (registers the service, firewall rules and ViGEmBus), the Windows client and a Linux client .deb, and a single-file Steam Frame installer; automatic updates checked end to end; streaming after Remote Desktop was closed (the disconnected session is moved back to the console and locked); Intel QSV bitrate changes fixed; Steam Streaming Speakers installed automatically again. |
| **2.0.270** | A stream control menu on the host replaces the Windows power menu during flat-screen streams (disconnect, quit app, lock, sleep, shut down, restart), also for clicks coming from a Steam Controller; flat-screen streams re-request lost packets instead of freezing, send a key frame 250 ms after a loss and lower the bitrate from the host's own send statistics; flat-screen multi-link on the local network; VR at home raises the bitrate while the picture can still improve (100–150 Mbps in our test) and the headset sharpens the picture; the headset hotspot is opened when the app starts, reports its state both ways and backs off from hosts that cannot join; file management in video mode; headset keyboard with Caps lock, a number pad and a 中/英 key that switches the host's input method by state; Windows server download 39 → 22 MiB; three review rounds of fixes. |
| **2.0.206** | VR from outside over a VPN: lost packets re-requested on remote paths, packets spread out on lines with short gaps, half rate getting its full bitrate, the idle headset hotspot paused; controllers predicted to the displayed frame (bat path error 1.39 → 0.34 mm median over the VPN) with a trigger-held hand left steady; sharp centre and periphery moving together; at home the local address is preferred from the start, the headset hotspot switches on and off by itself and the host joins it in about 6 s instead of 20–30; a start-up crash on the headset fixed. |
| **2.0.175** | Virtual keyboard inside VR streams (draggable); Xbox controller and steering wheel modes for flat-screen streams on the Steam Frame; the slight picture shift every second or two in VR is gone; fewer bits spent on the periphery (32 Mbps per link in our table tennis test, headset decode 3.2 → 2.0 ms); shortcut list in the toolbar; a full code review worked through, with unpaired `/serverinfo` reduced to pairing fields, Steam account switching limited to the session owner, video sharing limited to one folder by default and updates verified by sha256; QUIC stalls on large frames fixed. |
| **2.0.122** | Steam Frame foveation rebuilt as two pictures per eye (a reduced full view plus a full-detail picture that follows the gaze) with an Off / Small / Medium / Large setting, taking headset power from about 13 W to under 10 W in our test; automatic half rate when the network is unstable; "Test network" in the headset settings; background Wi-Fi scans blocked while streaming; steering-wheel emulation; headset microphone; automatic updates on every platform; 2D bitrate fixes for congestion and a relative mouse that survives packet loss. |
| **2.0.63** | Automatic bitrate that adapts to the network (delay trend, loss type, QP-based cap); Tailscale relay-to-direct recovery during a stream; headset buffer fixed and switching between 1 and 2 frames automatically; a large batch of review fixes; Android minimum is now Android 9; Linux .deb depends on Ayatana AppIndicator. |
| **2.0.31** | Eye-tracked foveated encoding on the Steam Frame; faster pacing lock at session start; worn-tested VR settings become the defaults; links added mid-stream join multi-link; redundant haptics. |
| **2.0.25** | Fast VR bitrate drop and recovery on weak signal; Frame controllers exposed as Frame controllers; real play area and seated height; coexistence with Steam's built-in streaming. |
| **2.0.22** | Ending an app closes the Steam game; multi-path stability fixes; Android translations completed. |
| **2.0.9 – 2.0.11** | Full VR interface on the headset; VR-controller exit combo; reach the host from outside via its Tailscale address; video thumbnails; 30 languages. |
| **2.0.0 – 2.0.2** | Steam Frame client (VR, desktop and video mode) with the host's own SteamVR driver; headset installer script. |
| **1.x** | NAT traversal, MP-QUIC multi-path, FRUC, Steam library import and account switching, Steam Controller passthrough, Linux and Android ports. |

Full notes: [Releases](https://github.com/finaltwinsen/VipleStream/releases) and `git log`.

---

<a id="zh-tw"></a>

# VipleStream — 版本紀錄

[English](#en) · **繁體中文**

[VipleStream README](../README.md#zh-tw) 的一部分。每次發佈一列，新的在上面。README 只列最新的 5 列。

| 版本 | 重點 |
|---|---|
| **2.0.417** | 2D 串流的主機協力補幀（主機在編碼前先算動態，任何 client GPU 含內顯都補得動；Windows、Linux、Android client，Windows 與 Linux 主機；Windows 與 Linux client 預設的補幀方式改成它，Android 可另外勾選；主機或 client 太慢時自動停用）；Steam Frame 半速 VR 改用主機算的動態向量（頭盔 GPU 負擔與耗電降低）；VR 依遊戲自動調整算圖比例；低解析度串流依實測 GPU 成本選更清楚的放大器；頭盔 2D 串流的虛擬螢幕可調大小、螢幕下方列出快捷鍵；影片模式從畫面判斷 VR 格式；client 加「桌面模式」與「問題回報」；Linux 主機擷取前會叫醒休眠的螢幕；封包會亂序到達的連線上，不必要的掉幀變少；發行檔名統一（舊名再傳最後一次） |
| **2.0.338** | Steam Frame 只有一份遊戲清單（不用先選模式：只能 VR 的直接進 VR、兩種都能玩的問一次、其餘開虛擬螢幕）；靠 UEVR 這類注入器變成 VR 的平面遊戲可以從頭盔開（`vr_launch_hooks`、Touch 型別手把、關掉桌面遊戲劇院）；用遊戲動態向量的 VR 補幀加入深度判斷，遊戲比串流慢時會繼續往前推；2D 串流不再送出超過設定的幀數；匿名 log 兩端有共用的串流編號，上傳失敗會補送 |
| **2.0.318** | VR 補幀可用遊戲自己的動態向量（頭盔補出的中間幀更準、HUD 不再被拖花；要自行從 `Sunshine/tools/uevr_mv_plugin` 建 UEVR 外掛，發佈檔還沒附）；2D 靜態畫面達到要求的幀率（64 → 144 fps）；延遲輸入改用精確計時；完整的安全與穩健性審查（網頁首次設定、登入鎖定、兩台同時等 PIN、啟動只認中繼憑證、中繼要 PSK 才能啟動、編碼器拆除與擷取錯誤的恢復、閒置耗電）；**2.0.285 的桌面 client 自動更新壞了，請手動更新一次**；匿名 log 更徹底遮掉使用者與裝置名稱。 |
| **2.0.285** | Android 支援 VITURE Beast 眼鏡：SteamVR 遊戲以左右並排 3D 顯示、頭部追蹤用眼鏡的感測器（不需要 VRto3D），陀螺儀零偏與雜訊自動適應並依眼鏡記住，手機端姿態預測與時間扭曲，畫面上有扳機按鈕；Meta Quest client 骨架；可選擇匿名上傳 log（主機、Android 與桌面 client 第一次啟動時詢問）；Windows server（註冊服務、防火牆、ViGEmBus）、Windows client、Linux client .deb 安裝包，Steam Frame 單檔安裝；自動更新端到端驗過；關掉遠端桌面後也能串流（已中斷的工作階段接回主控台並鎖定）；修正 Intel QSV 改碼率；Steam Streaming Speakers 恢復自動安裝。 |
| **2.0.270** | 2D 串流時主機畫的串流控制選單取代 Windows 的電源選單（中斷串流、結束 App、鎖定、睡眠、關機、重新啟動），Steam Controller 點的也算；2D 串流掉封包時重新要求而不凍結、丟包後 250 ms 補關鍵幀、主機依自己的送出統計降碼率；區域網路的 2D 多連線；在家的 VR 在畫質還能變好時繼續加碼率（實測 100～150 Mbps），頭盔端加銳化；頭盔熱點在 App 啟動時就開、兩端互相回報狀態、對連不上的主機退避；影片模式的檔案管理；頭盔鍵盤加上 Caps 鎖定、數字鍵盤，「中/英」鍵由主機依輸入法狀態切換；Windows server 下載檔 39 → 22 MiB；三輪審查修正。 |
| **2.0.206** | 在外面經 VPN 玩 VR：遠端路徑也會重新要求掉的封包、線路有短空檔時封包攤開送、半速拿到完整碼率、閒置的頭盔熱點自動暫停；手把預測到畫面顯示的那一刻（經 VPN 的球拍軌跡誤差中位數 1.39 → 0.34 mm），扳機按著的手保持穩定；清楚的中央和周邊一起動；在家一開始就優先用區域網路位址，頭盔熱點自動開關、主機約 6 秒連上（原本 20～30 秒）；修掉頭盔啟動 VR 時的當機。 |
| **2.0.175** | VR 串流裡的虛擬鍵盤（可拖動）；Steam Frame 2D 串流的 Xbox 手把與方向盤模式；VR 畫面每一兩秒輕微挪動的問題消失；周邊少花位元（桌球實測每條連線 32 Mbps、頭盔解碼 3.2 → 2.0 ms）；工具列的快捷鍵列表；整份程式碼審查逐項處理，未配對的 `/serverinfo` 只回配對欄位、Steam 帳號切換限 session 擁有者、影片分享預設只開一個資料夾、更新核對 sha256；QUIC 大畫面停頓已修。 |
| **2.0.122** | Steam Frame 注視點改成每眼兩張畫面（整個視野縮小的一張＋跟著視線、保留完整細節的一張），設定頁可選關閉／小／中／大，實測頭盔耗電從約 13 W 降到 10 W 以下；網路不穩時自動半速；頭盔設定頁「測試網路」；串流時擋掉 Wi-Fi 背景掃描；方向盤模擬；頭盔麥克風；各平台自動更新；2D 塞車時的碼率修正、相對滑鼠不怕掉包。 |
| **2.0.63** | 碼率依網路自動調整（延遲趨勢、丟包類型、以 QP 決定上限）；串流中 Tailscale 從中繼自動恢復直連；頭盔緩衝修好並自動在 1／2 格之間切換；大批程式碼審查修正；Android 最低改為 Android 9；Linux .deb 改依賴 Ayatana AppIndicator。 |
| **2.0.31** | Steam Frame 眼動注視點編碼；開場更快鎖定節拍；配戴驗過的 VR 設定改為預設；串流中新增的連線自動加入多連線；震動冗餘發送。 |
| **2.0.25** | 訊號差時 VR 快速降碼與回升；Frame 手把以 Frame 手把身分出現；正確的遊玩區與坐姿高度；與 Steam 內建串流共存。 |
| **2.0.22** | 結束程式會關閉 Steam 遊戲；多路徑穩定性修正；Android 翻譯補齊。 |
| **2.0.9 – 2.0.11** | 頭盔全 VR 介面；VR 手把結束串流；離開區網也能用 Tailscale 位址連主機；影片縮圖；30 種語言。 |
| **2.0.0 – 2.0.2** | Steam Frame 用戶端（VR、桌面、影片模式）與主機自帶的 SteamVR driver；頭盔安裝腳本。 |
| **1.x** | NAT 穿越、MP-QUIC 多路徑、補幀、Steam 遊戲庫匯入與帳號切換、Steam Controller 轉發、Linux 與 Android 版。 |

完整說明見 [Releases](https://github.com/finaltwinsen/VipleStream/releases) 與 `git log`。
