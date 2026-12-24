# VipleStream — 比較

[English](comparison.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。

VipleStream 與 Steam 內建串流（Steam Link／遠端暢玩，含串流到 Steam Frame 的 PC VR）以及原版 Sunshine＋Moonlight 的差異。Steam 常常更新；Steam 那欄依據 Valve 公開的頁面與更新說明，不是我們自己測的。（2026-11-05 的狀況）

| | VipleStream | Steam 內建串流 | Sunshine＋Moonlight |
|---|---|---|---|
| **原始碼／授權** | 開源 GPL-3.0、自架 | 封閉、需要 Steam 帳號 | 開源 GPL-3.0 |
| **主機系統** | Windows（2D＋VR）、Linux（2D；VR 自 2.1.1 起） | 2D：Windows、macOS、Linux<br>串流到 Steam Frame 的 VR：Windows（桌機 Linux 官方說「尚未完整支援」） | Windows、Linux、macOS 15 以上 |
| **用戶端** | Windows、Linux x64、Android 8 以上、Steam Frame | Steam Link app：Windows、macOS、Linux、Android（含電視）、iOS／Apple TV／Vision Pro、樹莓派、Meta Quest；Steam Frame | 平台很多（含 iOS、Apple TV、Chromebook、樹莓派） |
| **Steam Frame 的 PC VR** | ✓ Windows 主機：自帶 SteamVR driver；Linux 主機（2.1.1 起）：自帶 OpenXR runtime | ✓ | — |
| **眼動注視點編碼** | ✓ | ✓ | — |
| **雙顯卡 VR 加速** | ✓ Windows 與 Linux 主機有兩張 NVIDIA 顯示卡時，每隻眼睛各用一張卡算圖與編碼。兩張卡同型號或速度相近時，[能用兩張卡跑的遊戲](dual_gpu.zh-TW.md)在「自動」都會用；「啟用」不管兩張卡速度差多少都用。兩者都只有偵測到真的有問題才改回一張。2.1.1 起 | — | — |
| **串流任何程式或整個桌面** | ✓ | ✓ | ✓ |
| **外網免轉送連接埠、免 VPN** | ✓ 中繼＋UDP 打洞，認得 Tailscale | ✓ 2D（遠端暢玩）；VR 只在家用網路（官方沒有外網 VR） | 要轉送連接埠、UPnP 或 VPN |
| **同時走多條網路** | ✓ 2D：區域網路內自動每條連線各送一份（Windows 或 Linux 主機、電腦版與 Steam Frame 用戶端；2.1.208 起同網段的雙網卡用戶端也會用主機在那個網段的其他位址），其他情況可開啟「啟用 MP-QUIC 多路徑傳輸」走 MP-QUIC 多路徑（Windows 主機）；VR：每條連線各送一份 | ✓ VR：串流轉接器＋Wi-Fi | — |
| **自適應碼率** | ✓ 看延遲趨勢與丟包類型 | ✓ 自動選擇碼率 | —（固定碼率） |
| **補幀** | ✓ 2D，兩倍或 90 FPS 以上可選三倍：Windows（D3D11／Vulkan）、Linux（Vulkan）、Android<br>✓ VR：半速串流，由頭盔補出中間的畫面 | 2D：—<br>VR：官方資料沒有提到（SteamVR 有 Motion Smoothing，Valve 沒有說明串流到 Frame 時是否生效） | — |
| **自動匯入 Steam 遊戲、切換 Steam 帳號** | ✓ | （本來就是 Steam） | 手動加入程式 |
| **不用 VR 手把的 VR 遊戲把 Frame 手把當一般手把** | ✓ 虛擬 Xbox 360 手把，依遊戲的 Steam 商店分類自動判斷，2.0.68 起 | ✓ 通用手把，SteamVR 2.18 起（2026-10）；Valve 沒說明怎麼判斷遊戲 | — |
| **頭盔影片播放（本機、PC 資料夾、網址、YouTube；2D／3D／180°／360°）** | ✓ 播 PC 資料夾的影片時，連線不夠快會自動降低畫質 | 沒有 Frame 內建播放器的官方資料（SteamVR Media Player 是 PC 端功能）；有第三方 app | — |
| **串流中頭盔低電量提示** | ✓ 15% 顯示圖示並嘟一聲，2.0.70 起 | 沒有 VR 中低電量警告的官方資料；儀表板列會顯示電量百分比 | — |
| **Steam Controller 原生轉發** | ✓ | ✓ | — |
| **與原版 Moonlight／Sunshine 互通** | ✓ | — | ✓ |
| **介面語言** | 30 種（含繁體中文） | 29 種 | Moonlight-Qt 30 種；Sunshine 網頁介面 19 種 |

## 該用哪一個？

- **Steam 內建串流**：只在家玩 Steam 遊戲、現有功能就夠用時，免設定最省事。
- **VipleStream**：想從外面連回家又不想開連接埠、想同時用多條網路、要串流到 Android 或 Linux 裝置、2D 與 VR 都要補幀，或要在頭盔看影片時適合；想自己看 log、調主機設定、讀原始碼的也適合。
- **Sunshine＋Moonlight**：需要最多種用戶端（iOS、Apple TV、智慧電視）時。VipleStream 的主機與用戶端都能和它們互通。
