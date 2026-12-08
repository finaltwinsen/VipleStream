# VipleStream

[English](README.md) · **繁體中文**

自架的遊戲串流套件，支援 Windows、Linux、Android 與 **Steam Frame** 頭盔。以 [Sunshine](https://github.com/LizardByte/Sunshine)（主機端）與 [Moonlight](https://github.com/moonlight-stream)（用戶端）為基礎分支，加上 Steam Frame 的 PC VR 串流、不必設定連接埠轉送的外網連線、多路徑傳輸、補幀與 Steam 整合，並維持與原版 Sunshine／Moonlight 的通訊協定相容。

> **下載：** [最新版](https://github.com/finaltwinsen/VipleStream/releases/latest)。每次發佈的所有元件都是同一個版號，請一起更新。

**目錄：** [比較](#比較) · [元件](#元件) · [安裝](#安裝) · [使用](#使用) · [從外面連回家](#從外面連回家) · [功能](#比上游多的功能) · [架構](#架構) · [安全](#安全) · [版本摘要](#版本摘要) · [授權](#授權)

## 比較

VipleStream 與 Steam 內建串流（Steam Link／遠端暢玩，含串流到 Steam Frame 的 PC VR）以及原版 Sunshine＋Moonlight 的差異。Steam 常常更新；Steam 那欄依據 Valve 公開的頁面與更新說明，不是我們自己測的。（2026-11-05 的狀況）

| | VipleStream | Steam 內建串流 | Sunshine＋Moonlight |
|---|---|---|---|
| **原始碼／授權** | 開源 GPL-3.0、自架 | 封閉、需要 Steam 帳號 | 開源 GPL-3.0 |
| **主機系統** | Windows（2D＋VR）、Linux（2D） | 2D：Windows、macOS、Linux<br>串流到 Steam Frame 的 VR：Windows（桌機 Linux 官方說「尚未完整支援」） | Windows、Linux、macOS 15 以上 |
| **用戶端** | Windows、Linux x64、Android 9 以上、Steam Frame | Steam Link app：Windows、macOS、Linux、Android（含電視）、iOS／Apple TV／Vision Pro、樹莓派、Meta Quest；Steam Frame | 平台很多（含 iOS、Apple TV、Chromebook、樹莓派） |
| **Steam Frame 的 PC VR** | ✓ 自帶 SteamVR driver | ✓ | — |
| **眼動注視點編碼** | ✓ | ✓ | — |
| **串流任何程式或整個桌面** | ✓ | ✓ | ✓ |
| **外網免轉送連接埠、免 VPN** | ✓ 中繼＋UDP 打洞，認得 Tailscale | ✓ 2D（遠端暢玩）；VR 只在家用網路（官方沒有外網 VR） | 要轉送連接埠、UPnP 或 VPN |
| **同時走多條網路** | ✓ 2D：區域網路內自動每條連線各送一份（Windows 主機、電腦版與 Steam Frame 用戶端），其他情況可開啟「啟用 MP-QUIC 多路徑傳輸」走 MP-QUIC 多路徑；VR：每條連線各送一份 | ✓ VR：串流轉接器＋Wi-Fi | — |
| **自適應碼率** | ✓ 看延遲趨勢與丟包類型 | ✓ 自動選擇碼率 | —（固定碼率） |
| **補幀** | ✓ 2D：Windows（D3D11／Vulkan）、Linux（Vulkan）、Android<br>✓ VR：半速串流，由頭盔補出中間的畫面 | 2D：—<br>VR：官方資料沒有提到（SteamVR 有 Motion Smoothing，Valve 沒有說明串流到 Frame 時是否生效） | — |
| **自動匯入 Steam 遊戲、切換 Steam 帳號** | ✓ | （本來就是 Steam） | 手動加入程式 |
| **不用 VR 手把的 VR 遊戲把 Frame 手把當一般手把** | ✓ 虛擬 Xbox 360 手把，依遊戲的 Steam 商店分類自動判斷，2.0.68 起 | ✓ 通用手把，SteamVR 2.18 起（2026-10）；Valve 沒說明怎麼判斷遊戲 | — |
| **頭盔影片播放（本機、PC 資料夾、網址、YouTube；2D／3D／180°／360°）** | ✓ | 沒有 Frame 內建播放器的官方資料（SteamVR Media Player 是 PC 端功能）；有第三方 app | — |
| **串流中頭盔低電量提示** | ✓ 15% 顯示圖示並嘟一聲，2.0.70 起 | 沒有 VR 中低電量警告的官方資料；儀表板列會顯示電量百分比 | — |
| **Steam Controller 原生轉發** | ✓ | ✓ | — |
| **與原版 Moonlight／Sunshine 互通** | ✓ | — | ✓ |
| **介面語言** | 30 種（含繁體中文） | 29 種 | Moonlight-Qt 30 種；Sunshine 網頁介面 19 種 |

### 該用哪一個？

- **Steam 內建串流**：只在家玩 Steam 遊戲、現有功能就夠用時，免設定最省事。
- **VipleStream**：想從外面連回家又不想開連接埠、想同時用多條網路、要串流到 Android 或 Linux 裝置、2D 與 VR 都要補幀，或要在頭盔看影片時適合；想自己看 log、調主機設定、讀原始碼的也適合。
- **Sunshine＋Moonlight**：需要最多種用戶端（iOS、Apple TV、智慧電視）時。VipleStream 的主機與用戶端都能和它們互通。

## 元件

| 元件 | 取代 | 平台 | 下載這個 | 安裝位置 |
|---|---|---|---|---|
| **VipleStream-Server** | Sunshine | Windows x64 | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream-Server\`（服務 `VipleStreamServer`） |
| | | Linux x64（Ubuntu 26.04） | `VipleStream-Server-X.Y.Z-linux-x64.deb` | `/usr/bin/viplestream-server`（systemd 使用者服務） |
| **VipleStream**（電腦版用戶端） | Moonlight-Qt | Windows x64 | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream\` |
| | | Linux x64（Ubuntu 26.04 以上） | `VipleStream-Client-X.Y.Z-linux-x64.deb` | `/opt/viplestream` |
| **VipleStream Android** | Moonlight-Android | Android 9 以上 | `VipleStream-Android-X.Y.Z-android-arm.apk`（`com.piinsta`） | 側載 |
| **VipleStream for Steam Frame** | — | Steam Frame（Linux arm64） | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | 個人 Flatpak |
| **viplestream-relay** | — | 任何系統，Python 3.7 以上 | `tools/viplestream-relay/relay_server.py`（只有原始碼） | 一台常開的機器 |

每一列都是[最新 release](https://github.com/finaltwinsen/VipleStream/releases/latest) 裡的**一個檔案**。release 頁面上另外還有免安裝版與拆開的元件（`.zip`、`.AppImage`、`.flatpak`、Steam Frame 安裝腳本、Windows 驅動程式）：自動更新會用到它們，想手動安裝也可以用，見[手動安裝](#manual-zh)。

這一版也附上 Windows 免安裝 zip、Android apk、Steam Frame 的 `.run` 與安裝腳本的舊短檔名，內容與正規名相同。v2.0.338 與更早的已安裝程式只會找那些短檔名，所以仍能自動更新。

通訊協定（`_nvstream._tcp` mDNS、`/serverinfo`、`/launch`、`/applist`、RTSP、用戶端憑證）與上游相同。對方是原版 Sunshine 或 Moonlight 時，VipleStream 專屬功能會自動隱藏。

## 安裝

**主機（host）**是跑遊戲的電腦；你拿來玩的每台裝置都是**用戶端（client）**。每一台各裝一個檔案。

### Windows 主機

Windows 10／11，顯示卡（NVIDIA、AMD 或 Intel）要有硬體影像編碼器。

1. 執行 `VipleStream-Server-X.Y.Z-windows-x64-setup.exe`。它會註冊服務、加防火牆規則、安裝 ViGEmBus（Xbox 手把模式要用）與 Steam Controller 轉發驅動，並詢問一次是否提供匿名 log。取消勾選 Steam Controller 轉發驅動只是安裝時先不裝；之後第一次有用戶端轉發 Steam Controller 時，server 仍會自己安裝。
2. 開啟 `https://localhost:47990`，接受自簽憑證的警告，建立 Web UI 的帳號密碼。

選用項目：

- *要在 Steam Frame 玩 VR：* 裝好 Steam 與 SteamVR，並保持有 Windows 使用者登入且未鎖定（鎖定畫面或主控台沒有使用者時 VR 會拒絕開始）。VR 串流開始時，server 會自己部署並註冊 SteamVR driver，不必手動安裝。

**更新：** 預設自動更新。server 每天向 GitHub 檢查一次，有新版就在連續 10 分鐘沒有人串流時下載、用 sha256 驗證後安裝。可以在 Web UI 的 General 分頁「**自動更新**」改成關閉、只通知或自動安裝；也可以在系統匣圖示按右鍵 →「**Check for updates...**」手動檢查。

### Linux 主機

Ubuntu 26.04 x64，只支援 2D 串流（VR 串流需要 Windows 主機）。

```bash
sudo apt install ./VipleStream-Server-X.Y.Z-linux-x64.deb
```

安裝時會替安裝者啟用 systemd 使用者服務，並開啟 linger；這個服務掛在圖形工作階段上，要等該使用者登入桌面才會啟動。Web UI 在 `https://localhost:47990`。沒接螢幕的 GNOME／Wayland 主機請設 `capture = kms`。

### 用戶端

| 裝置 | 安裝 |
|---|---|
| Windows | 執行 `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`。 |
| Linux x64（Ubuntu 26.04 以上） | `sudo apt install ./VipleStream-Client-X.Y.Z-linux-x64.deb` |
| Android 9 以上 | 在裝置上開啟 `VipleStream-Android-X.Y.Z-android-arm.apk` 並允許安裝（或用 `adb install -r`）。 |
| Steam Frame | 一個檔案，見下方。 |

用戶端預設會自動更新：Windows 與 Linux（`.deb` 與 AppImage）啟動時下載、驗證並安裝新版（串流中不會；`.deb` 安裝時會要求輸入系統管理員密碼）；Android 在不計流量的網路下載好之後，請你按「**安裝**」（第一次要允許 VipleStream 安裝應用程式）。可以在設定的「**軟體更新**」修改。

<a id="antivirus-zh"></a>
### Windows 上被防毒軟體移走時

Windows 版目前還沒有程式碼簽章，Microsoft Defender 有幾次在自動更新之後一段時間，把 `VipleStream.exe` 誤判成惡意程式。先重新安裝最新版，並拿檔案的 SHA-256 跟 release 頁面比對；完整步驟在 [`docs/install.md`](docs/install.zh-TW.md#antivirus-zh)。

### Steam Frame 頭盔

1. 把 `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` 放到頭盔上，在那個資料夾開終端機（桌面模式，或開啟開發者模式後用 SSH）。
2. Steam 開著的情況下，以一般使用者執行（不要 `sudo`）：
   ```bash
   bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run
   ```
   它會安裝用戶端、設定並檢查啟動器，然後把 **VipleStream** 加進 Steam 收藏庫。第一次安裝會從 Flathub 下載 KDE runtime。
3. 在頭盔裡從 Steam 收藏庫開啟 **VipleStream**。

不要只用 `flatpak install` 裝 `.flatpak`。那樣只能用虛擬螢幕：Flatpak 一定會把程式放進獨立的行程 ID 沙盒，頭盔的 SteamVR 無法跟沙盒裡的程式合作，VipleStream 就會停用 VR 與影片。安裝程式會加一個啟動器，只拿掉這一項隔離（Flatpak 其他隔離不變），並開放 SteamVR 的存取。

**更新：** 自動更新。安裝程式會設定一個背景檢查（每 6 小時），在 VipleStream 關著時下載新版、驗證後安裝。想馬上更新就用同樣方式執行新版的 `.run`。在 VipleStream 的設定裡「**軟體更新**」可以關掉。**移除：** 執行 `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run --uninstall`，再從 Steam 收藏庫刪掉捷徑。

<a id="manual-zh"></a>
### 手動安裝

不能或不想用安裝程式時才需要：用 zip 安裝 Windows 主機、免安裝的用戶端、用拆開的兩個檔案安裝 Steam Frame，都在 [`docs/install.md`](docs/install.zh-TW.md#manual-zh)。

## 使用

### 第一次配對

1. 在用戶端加入主機。同一個網路通常會自動出現；沒有的話按 **+**（手動新增電腦）輸入主機位址。
2. 用戶端會顯示 4 位數 PIN 碼，到主機的 Web UI（`https://<主機>:47990`）的 **PIN** 頁輸入。
3. 主機和它的程式會出現，已安裝的 Steam 遊戲會自動列出。每台裝置只要配對一次。

### 開始串流

選主機、再選程式（**Desktop** 是整個桌面）。解析度、更新率、碼率、編碼格式與補幀在**設定**裡，預設值就能用。

| 輸入 | 結束串流 |
|---|---|
| 鍵盤 | `Ctrl+Alt+Shift+Q` |
| 手把 | 按住 `Start+Select+L1+R1` |
| Steam Frame 手把 | 按住 `A+X+扳機+握把`（A 與 X 都在右手） |

### 在 Steam Frame 上

VipleStream 會開在自己的 VR 介面裡（雷射指標：扳機＝點選、握把＝右鍵、B＝返回）。不用先選模式：選好主機後只有一份清單，裡面有它的遊戲、**Desktop**、**SteamVR Home** 和一塊「**影片**」。點哪一個，就決定怎麼開。

各種項目點下去會怎樣、影片的操作、Xbox 手把模式、VR 捷徑、方向盤、虛擬鍵盤、VR 設定與低電量提示，都在 [Steam Frame 使用說明](docs/steam_frame_usage.zh-TW.md)。

要離開桌面或 VR 串流，按住 **A+X+扳機+握把**，會回到 VipleStream 介面。新場次開始時如果 SteamVR 的 Steam 選單蓋在上面，按 Steam 鍵關掉即可。

更多：[`docs/setup_guide.md`](docs/setup_guide.md)（設定與疑難排解）· [`docs/steam_frame_client.md`](docs/steam_frame_client.md)（頭盔用戶端）· [`docs/steamvr_driver.md`](docs/steamvr_driver.md)（主機端 VR） · [`docs/steam_frame_usage.md`](docs/steam_frame_usage.zh-TW.md)（頭盔的使用說明）· [`docs/install.md`](docs/install.zh-TW.md)（安裝細節）。

### Linux 主機一卡一眼（異色瞳驅動 ODD-EYE DRIVE，2.0.490 起）

Linux 主機有兩張同型號的 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼，清單上的 VR 遊戲會自動啟用。清單、主機設定與實測幀數在 [`docs/dual_gpu.md`](docs/dual_gpu.zh-TW.md)。

## 從外面連回家

- **Tailscale（建議）：** 主機和用戶端都裝 Tailscale。主機會公告自己的 Tailscale 位址，用戶端記下來當備用，在家和出門用同一組配對。連線退到 Tailscale 中繼（DERP）時，串流不中斷，有直連路徑時會自動換回直連。
- **中繼伺服器（不用 VPN）：** 在一台有公網位址、常開的機器跑 `tools/viplestream-relay/relay_server.py`（TLS 可交給 Cloudflare Tunnel 或 nginx）。把它的位址填到主機（`relay_url`，網頁設定 Network 頁的「Signaling Relay URL」）和用戶端的設定（電腦版：「NAT 穿透 (訊令中繼)」；Android：「中繼伺服器 URL」）。之後用戶端經中繼找到主機，RTSP 握手走一條 WebSocket，影音與輸入再用 UDP 打洞直連。請用預先共享的金鑰啟動中繼（`--psk`），主機（`relay_psk`）和用戶端（「中繼 PSK」）都填同一把；沒有金鑰時，知道主機 UUID 的人都能連上中繼，主機也不會經它啟動 App。
- **外網玩 VR：** 可以，但走中繼會增加延遲；進 VR 前用戶端會先量往返時間，太慢時會明確告訴你。

## 比上游多的功能

**Steam Frame／VR**
- 自帶 SteamVR driver 的 PC VR 串流；姿態預測、依延遲調整的節拍、自動 1／2 格緩衝、眼動注視點串流（每眼兩張畫面，大小可選）、網路不穩時自動半速，以及 VR 補幀：半速串流時由頭盔補出中間的畫面，動態向量來自主機（Windows 主機，2.0.417 起）、遊戲本身（UEVR 外掛，要自行建置）或頭盔自己的光流。
- 多連線：每條網路連線（家用 Wi-Fi、頭盔熱點到主機網卡、有線）各送一份完整串流，補包時機跟著實測往返時間走。
- 頭盔全 VR 介面、單一遊戲清單（不用選模式）、影片播放、Frame 手把以 Frame 手把身分出現（含手部骨架，2.0.68 起）、Xbox 手把模式（含方向盤模擬）、頭盔麥克風、在家用 Wi-Fi 與轉接器之間選擇的網路測試、低電量圖示。
- 與 Steam 內建串流共存：Steam Link 要用 SteamVR 時，主機會讓出來。

**網路**
- 免轉送連接埠的 NAT 穿越（STUN、中繼信令、RTSP 經 WebSocket、UDP 打洞、PSK 驗證）。
- 區域網路內的 2D 串流自動用同一套多連線（Windows 主機、電腦版與 Steam Frame 用戶端）；其他情況可開啟 MP-QUIC 多路徑（預設關閉），含故障轉移與路徑回歸，對方是上游版本時退回 ENet。
- 依延遲趨勢與丟包分類的自適應碼率；Tailscale 中繼自動恢復直連。

**畫面**
- 2D 串流的補幀：「主機協力」（主機在編碼前算動態向量，對任何用戶端 GPU 都很輕；Windows 與 Linux 用戶端預設的補幀方式，Android 可另外勾「主機協力補幀」），以及用戶端自己算的引擎：Windows（D3D11：通用運算、NVIDIA Optical Flow、DirectML／NCNN RIFE；Vulkan 繪製器）、Linux（Vulkan）與 Android（OpenGL ES；Vulkan 是實驗性選項）。
- Android HDR；PyroWave 小波編碼，給區域網路的超低延遲用（只能手動選，「自動」不會選它；Windows、Linux 與 Steam Frame 用戶端）。

**Steam 與主機**
- 自動匯入 Steam 遊戲庫，可依遊玩時間、最近遊玩排序；從用戶端切換主機的 Steam 帳號。
- 結束程式會正常關閉 Steam 遊戲；Steam Controller 原生 HID 轉發；各平台自動更新（主機、電腦、Android、Steam Frame）；串流中傳檔。
- 30 種介面語言，含繁體中文。

## 架構

```
┌──────────────────────┐   direct, Tailscale or relay   ┌──────────────────────┐
│  VipleStream client  │ ◄────────────────────────────► │  VipleStream-Server  │
│  PC / Android /      │   1. STUN → public address     │  Windows / Linux     │
│  Steam Frame         │   2. relay lookup              │                      │
│                      │   3. HTTP proxy /launch        │  + SteamVR driver    │
│                      │   4. RTSP over WebSocket       │    (Windows, VR)     │
│                      │   5. UDP hole punch / MP-QUIC  │                      │
└──────────────────────┘                                └──────────────────────┘
                                      ▲
                                      │ WebSocket (ws:// or wss://)
                              ┌───────┴────────┐
                              │  Relay server  │
                              │ relay_server.py│
                              └────────────────┘
```

## 安全

- **配對流程不變：** PIN 配對與用戶端憑證信任鏈跟上游相同。
- **中繼驗證：** 中繼以 PSK 啟動時，每條連線都要提供 `HMAC-SHA256(psk, uuid)[:16]`；原始碼裡沒有任何金鑰或中繼位址。
- **Android 中繼 TLS：** 中繼連線先用系統信任庫與主機名稱驗證；自簽的中繼憑證在第一次連線時以 SHA-256 釘選。遊戲串流本身仍是 Moonlight 的憑證綁定。
- **Steam 帳密：** 主機不會看到 Steam 密碼；切換帳號只執行 `steam.exe -login <帳號>`，靠 Steam 自己記住的登入。
- **熱點金鑰：** 頭盔經加密控制通道把熱點資訊交給主機，金鑰不會寫進任何 log。
- **網頁介面與啟動（2.0.318）：** 第一次設定帳密依 `origin_web_ui_allowed`（預設 `lan`：外網不行）；同一位址連續登入錯誤會暫時鎖住；同時有兩台裝置在等 PIN 時會拒絕、不再猜是哪一台；主機明文 HTTP 的 `/applist`、`/launch`、`/resume`、`/cancel` 只接受主機自己的中繼連線；主機的 `relay_psk` 沒設定時，經中繼開始、接續或結束 App 會被拒絕。

## 版本摘要

| 版本 | 重點 |
|---|---|
| **2.0.417** | 2D 串流的主機協力補幀（主機在編碼前先算動態，任何 client GPU 含內顯都補得動；Windows、Linux、Android client，Windows 與 Linux 主機；Windows 與 Linux client 預設的補幀方式改成它，Android 可另外勾選；主機或 client 太慢時自動停用）；Steam Frame 半速 VR 改用主機算的動態向量（頭盔 GPU 負擔與耗電降低）；VR 依遊戲自動調整算圖比例；低解析度串流依實測 GPU 成本選更清楚的放大器；頭盔 2D 串流的虛擬螢幕可調大小、螢幕下方列出快捷鍵；影片模式從畫面判斷 VR 格式；client 加「桌面模式」與「問題回報」；Linux 主機擷取前會叫醒休眠的螢幕；封包會亂序到達的連線上，不必要的掉幀變少；發行檔名統一（舊名再傳最後一次） |
| **2.0.338** | Steam Frame 只有一份遊戲清單（不用先選模式：只能 VR 的直接進 VR、兩種都能玩的問一次、其餘開虛擬螢幕）；靠 UEVR 這類注入器變成 VR 的平面遊戲可以從頭盔開（`vr_launch_hooks`、Touch 型別手把、關掉桌面遊戲劇院）；用遊戲動態向量的 VR 補幀加入深度判斷，遊戲比串流慢時會繼續往前推；2D 串流不再送出超過設定的幀數；匿名 log 兩端有共用的串流編號，上傳失敗會補送 |
| **2.0.318** | VR 補幀可用遊戲自己的動態向量（頭盔補出的中間幀更準、HUD 不再被拖花；要自行從 `Sunshine/tools/uevr_mv_plugin` 建 UEVR 外掛，發佈檔還沒附）；2D 靜態畫面達到要求的幀率（64 → 144 fps）；延遲輸入改用精確計時；完整的安全與穩健性審查（網頁首次設定、登入鎖定、兩台同時等 PIN、啟動只認中繼憑證、中繼要 PSK 才能啟動、編碼器拆除與擷取錯誤的恢復、閒置耗電）；**2.0.285 的桌面 client 自動更新壞了，請手動更新一次**；匿名 log 更徹底遮掉使用者與裝置名稱。 |
| **2.0.285** | Android 支援 VITURE Beast 眼鏡：SteamVR 遊戲以左右並排 3D 顯示、頭部追蹤用眼鏡的感測器（不需要 VRto3D），陀螺儀零偏與雜訊自動適應並依眼鏡記住，手機端姿態預測與時間扭曲，畫面上有扳機按鈕；Meta Quest client 骨架；可選擇匿名上傳 log（主機、Android 與桌面 client 第一次啟動時詢問）；Windows server（註冊服務、防火牆、ViGEmBus）、Windows client、Linux client .deb 安裝包，Steam Frame 單檔安裝；自動更新端到端驗過；關掉遠端桌面後也能串流（已中斷的工作階段接回主控台並鎖定）；修正 Intel QSV 改碼率；Steam Streaming Speakers 恢復自動安裝。 |
| **2.0.270** | 2D 串流時主機畫的串流控制選單取代 Windows 的電源選單（中斷串流、結束 App、鎖定、睡眠、關機、重新啟動），Steam Controller 點的也算；2D 串流掉封包時重新要求而不凍結、丟包後 250 ms 補關鍵幀、主機依自己的送出統計降碼率；區域網路的 2D 多連線；在家的 VR 在畫質還能變好時繼續加碼率（實測 100～150 Mbps），頭盔端加銳化；頭盔熱點在 App 啟動時就開、兩端互相回報狀態、對連不上的主機退避；影片模式的檔案管理；頭盔鍵盤加上 Caps 鎖定、數字鍵盤，「中/英」鍵由主機依輸入法狀態切換；Windows server 下載檔 39 → 22 MiB；三輪審查修正。 |

更早的版本：[`docs/version_history.md`](docs/version_history.zh-TW.md)。

完整說明見 [Releases](https://github.com/finaltwinsen/VipleStream/releases) 與 `git log`。

## 授權

VipleStream 採用 **GPL-3.0**（[LICENSE](LICENSE)），與上游元件相同：

- [Sunshine](https://github.com/LizardByte/Sunshine) — GPL-3.0
- [Moonlight](https://github.com/moonlight-stream/moonlight-qt) — GPL-3.0
- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — GPL-3.0

server、Qt 用戶端、Android 用戶端、建置腳本、中繼伺服器與內附的 `moonlight-common-c` 都是 GPL-3.0；其他內附的第三方函式庫維持各自的授權。SteamVR driver 的手部骨架程式改寫自 Valve OpenVR SDK 範例（BSD-3-Clause）。
