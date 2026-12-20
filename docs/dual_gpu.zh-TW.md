# 雙顯卡 VR 加速（異色瞳驅動 ODD-EYE DRIVE，2.1.1 起）

[English](dual_gpu.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。

Windows 或 Linux 主機有兩張 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼。這種做法 NVIDIA 稱為 VR SLI、AMD 稱為 Affinity Multi-GPU；這裡由主機上的 Vulkan layer 完成，遊戲本身不必支援。用不用兩張卡由頭盔的設定決定；主機只有在做不到、或這一場偵測到兩張卡行不通時才改回一張卡。用兩張卡開場時，頭盔會播「異色瞳驅動」過場，不是黑畫面。

- **Linux 主機：** 跟著 Linux 主機的 PC VR 一起提供（2.1.1 起）。
- **Windows 主機（2.1.1 起，預設啟用）：** 用兩張卡的場次，遊戲改跑在 VipleStream 自己的 OpenXR runtime 上、不經 SteamVR：OpenVR 遊戲經 OpenComposite，Direct3D 11 遊戲經 DXVK。這些元件（VipleStream 的 OpenXR runtime、雙顯卡 Vulkan layer、OpenComposite、DXVK 與 CUDA 轉色程式）由 server 安裝在安裝目錄的 `vr` 資料夾，授權見 `vr\LICENSE` 與 `vr\THIRD_PARTY_NOTICES.md`。只有一張卡的 Windows 主機，以及沒有用兩張卡的場次，照舊經 SteamVR。

## 選擇模式

在 Steam Frame 上：**設定 →「VR 串流（Steam Frame）」→「雙顯卡 VR 加速」**。

| 模式 | 做什麼 |
|---|---|
| **自動**（預設） | 主機有兩張合適的卡時用兩張卡，能用兩張卡跑的 VR 遊戲都算。略過以前用兩張卡失敗過的遊戲。Linux 上有反作弊的遊戲也維持一張卡。 |
| **啟用** | 一律用兩張卡，任何遊戲、任何兩張 NVIDIA 卡都用。只有主機做不到（見[需要什麼](#需要什麼)）、遊戲用兩張卡起不來、或這一場偵測到真的有問題時才用一張卡，頭盔會說明原因。 |
| **關閉** | 一律用一張卡。 |

「自動」與「啟用」只有在主機偵測到真的有問題時才改回一張卡：第二張卡出錯、沒有畫面、右眼一直空白或凍住、或遊戲分不開兩眼。右眼只有部分畫面不同（例如少了陰影）時，頭盔會顯示提示、照用兩張卡；這款遊戲請選「關閉」。自己用 Vulkan 繪圖的遊戲不在空白或凍住的檢查範圍內。幀率、分工比例與顯示卡溫度都不會讓一場改成一張卡；頭盔的串流狀態面板會顯示這些數字，遊戲用兩張卡變慢時可以自己選「關閉」。

主機網頁設定的 VR 頁有：

- **雙顯卡 VR 加速**：「自動（建議）」或「關閉」（`vr_dual_gpu`）。選「關閉」時所有用戶端都不用，不論頭盔怎麼設。
- 這台主機能不能用：「自動」會用兩張卡；只有頭盔選「啟用」才用兩張卡（附原因，例如兩張卡速度差太多）；或做不到（附原因）。

## 需要什麼

- **兩張 NVIDIA 顯示卡，每張都有 HEVC 編碼器。** 「啟用」只要這樣就可以。「自動」還要兩張卡合適：每張至少 4 GB 顯示記憶體，兩張同型號或速度相近（較慢的那張至少有較快那張的一半，以 CUDA 核心數 × 最高時脈計算），每張卡的 PCIe 頻寬有 3.0 GB/s 以上（例如 PCIe 3.0 x4）。主機網頁設定的 VR 頁會列出每張卡的鏈路，較窄的會標「可能偏慢」。內顯加一張 NVIDIA 卡不算。
- **經 Steam 啟動的 VR 遊戲。** 影像編碼由主機決定：兩張卡都能編 AV1、頭盔也能同時解兩路時用 AV1（2.1.68 起），其他情況用 HEVC。
- **Steam Frame**，用戶端 2.1.1 以上。
- **Linux：** Linux 主機跑 PC VR 本來就要的條件：NVIDIA 顯示卡與已登入的桌面工作階段（見[安裝](install.zh-TW.md)）。遊戲經 Steam 執行，含 Proton。
- **Windows：** 遊戲要能跑在 VipleStream 的 runtime 上，涵蓋 OpenVR 遊戲、直接用 OpenXR 的 Direct3D 11 遊戲，以及自己用 Vulkan 繪圖的遊戲，例如 Little Nightmares VR（2.1.28 起也包含用 OpenXR 的這類遊戲）。有反作弊的遊戲、只用 Direct3D 12 的遊戲、自帶 `d3d11.dll` 或 `dxgi.dll` 的遊戲，一律經 SteamVR 用一張卡。場次開始前你自己開了 SteamVR 的話，每一場也都經 SteamVR。

## 跟一張卡的場次有什麼不同

一張卡的場次有的功能，兩張卡也都有（2.1.63 起）：半速加補幀、主機協力算補幀用的向量、自動調整算圖比例、注視點串流，遊戲的選單與標誌這類平面圖層也是兩眼都畫。不同的是：

- **不能用 DLSS。** 分眼算圖時遊戲看不到 DLSS 需要的驅動功能，選單裡不會有這個選項，只剩遊戲自己的抗鋸齒。想用 DLSS 的遊戲請選「關閉」。
- **顯示記憶體以較小的那張為準。** 遊戲的貼圖與模型兩張卡各放一份，所以遊戲看到的大小是兩張裡較小的那張。

## 什麼時候改回一張卡

- **啟動當下。** 第二張卡出錯，或遊戲用兩張卡沒有畫面時，主機會結束遊戲，在同一次啟動裡改用一張卡重開，頭盔會說明原因。第二張卡中途出錯、或遊戲中途不再分眼時，第一張卡會當場接手兩隻眼，畫面不中斷。
- **不會因為速度或溫度改（2.1.28 起）。** 兩張卡比較慢、分工不平均或溫度高，主機都不會改成一張卡。頭盔的串流狀態面板會顯示目前用一張還是兩張卡，以及分工比例。
- **Windows：遊戲跑不了 VipleStream 的 runtime。** 那一次啟動會結束，頭盔自己再開一次遊戲，這次經 SteamVR（2.1.29 起，從頭盔的 VR 介面開的場次）。其他情況會顯示訊息；再開一次遊戲就會經 SteamVR。
- **頭盔斷線不算（2.1.27 起）。** 跟頭盔的連線中斷時，遊戲會繼續用兩張卡跑，60 秒內連回來就是同一場遊戲。
- **會記住。** 結果依遊戲與 Steam 版本（build）記下。「自動」下一次啟動會略過失敗過的方式（Windows 上兩張卡失敗過的遊戲，之後經 SteamVR）。「啟用」每次啟動都會再試兩張卡，除非這款遊戲在目前的 server 版本用兩張卡根本起不來。遊戲更新後，主機會再試一次最好的方式。
- **清除紀錄。** 主機網頁設定的 VR 頁，「**VR 遊戲相容性**」列出這些遊戲、哪種方式可用、哪種失敗過。按「**清除**」讓那款遊戲每種方式重新試，「**全部清除**」則是所有遊戲。

## 我們測過的遊戲

2026-12-16～17 用 2.1.19～2.1.23 開發版重測，每款跑 5 分鐘、中途轉頭換畫面，每眼 2160×2160、144 Hz。測試主機：**Linux** 是兩張 GeForce GTX 1660 Ti（同型號，適用「自動」），用模擬頭盔；**Windows** 是一張 GeForce RTX 5060 Ti 加一張 GeForce GTX 1660 Ti，多數用真頭盔，Dance Dash、Tiny Flock 與 DeoVR 用模擬頭盔。Windows 這兩張卡速度差很多，「自動」不會用，所以下面 Windows 的結果都是選「啟用」跑的。

### 有已知設定的遊戲

主機對這些遊戲有事先確認過的設定：Windows 主機 14 款、Linux 主機 16 款。其他遊戲「自動」也會用兩張卡，套用通用的設定。「已知設定」欄是在哪個系統；fps 是主機平均每秒送出的幀數。

| 遊戲 | Steam 程式編號 | 已知設定 | Linux 雙卡 | Windows 雙卡（「啟用」） |
|---|---|---|---|---|
| Eleven Table Tennis | 488310 | 兩個系統 | 142 fps | 142 fps |
| PowerBeatsVR | 810500 | 只有 Linux | 137 fps | 會用兩張卡，但遊戲裡的影片不會顯示 |
| Toy Trains | 2494440 | 兩個系統 | 141 fps | 141 fps |
| Tiny Flock | 3133010 | 兩個系統 | 144 fps | 142 fps |
| All-In-One Sports VR | 1514840 | 兩個系統 | 140 fps | 140 fps |
| Pixel Dungeon VR | 3063750 | 只有 Linux | 141 fps | 141 fps（2.1.69，遊戲裡的影片看得到） |
| Dance Dash | 2005050 | 兩個系統 | 138 fps | 127 fps |
| The Light Brigade: Definitive Edition | 1579880 | 兩個系統 | 140 fps | 108 fps |
| Hellsweeper VR | 1341490 | 兩個系統 | 137 fps | 143 fps |
| The Thrill of the Fight | 494150 | 兩個系統 | 139 fps | 144 fps |
| 劍途（Sword Trip） | 2899670 | 兩個系統 | 143 fps | 120 fps |
| Moss | 846470 | 兩個系統 | 130 fps | 120 fps |
| Moss: Book II | 2059670 | 兩個系統 | 106 fps | 88 fps |
| Little Nightmares VR: Altered Echoes | 2482940 | 兩個系統 | 144 fps | 144 fps |
| The Forest | 242760 | 兩個系統 | 144 fps | 143 fps |
| Arizona Sunshine Remake | 2897700 | 只有 Linux | 78 fps（單卡 41） | 60 fps，比較快的那張卡單獨跑（109）慢 |
| DeoVR Classic - VR Video Player | 837380 | 只有 Windows | 未測 | 140 fps |

這些場次從頭到尾都是每隻眼睛各用一張卡，兩眼畫面一致，截圖也用目視檢查過。大多停在遊戲的開場或選單畫面，進到關卡裡幀數可能較低；Little Nightmares VR 在 Windows 另外進到關卡裡測過，Eleven Table Tennis 有人戴著頭盔實際玩過。在某個系統沒有已知設定的遊戲，在那個系統上選「自動」或「啟用」一樣可以用兩張卡。

### 其他測過的遊戲

下面的結果只供參考，主機不會看它。選「自動」或「啟用」時，這些遊戲能用兩張卡跑的都會用，除非那一場偵測到問題。

| 遊戲 | Steam 程式編號 | Linux | Windows（「啟用」） |
|---|---|---|---|
| Tilt Brush | 327140 | 同右 | 畫面正確，但兩張卡幾乎全部都畫，用兩張卡幫助很小（頭盔顯示的分工比例很低） |
| Premium Bowling | 898580 | 單卡 87 fps、雙卡 67 fps | 只測過一張卡 |
| Assetto Corsa Competizione | 805550 | 雙卡 17 fps | 右眼少了陰影，而且比一張卡慢 |
| GRIP: Combat Racing | 396900 | 雙卡約 48 fps（只短暫測過） | 能用雙卡跑，但 36～48 fps 比一張卡（70）慢 |
| Half-Life: Alyx | 546560 | 分不開，改回一張卡，約 25 fps | 沒有用兩張卡測過（以前的版本一律經 SteamVR 用一張卡） |
| Rise of the Tomb Raider | 391220 | 未測 | 不經 SteamVR 時遊戲會自己結束，所以主機改經 SteamVR 用一張卡 |
| HITMAN World of Assassination | 1659040 | 不會自己進 VR；主機會回報「遊戲開了但沒有進入 VR」 | 會先停在主機桌面等你按 Enter 並接受隱私權政策，頭盔上看不到；之後要在遊戲裡切到 VR，這一步還沒測過 |
| Assetto Corsa | 244210 | 未測 | 要在遊戲裡切到 VR；測試時沒進到 VR |
| CarX Drift Racing Online | 635260 | 測試時沒有 VR 畫面 | 要在遊戲裡切到 VR；測試時沒進到 VR |
| PixARK | 593600 | 未測 | 要在遊戲裡切到 VR；測試時沒進到 VR |

雙卡不代表幀數一定比較高：速度由較慢的那張卡決定，所以兩張卡速度差很多時，遊戲用兩張卡可能比只用較快那張還慢，Arizona Sunshine Remake 在我們的 Windows 主機上就是這樣。主機不會因為速度改用一張卡，這種組合請維持「自動」（它不會用這種組合），或玩會變慢的遊戲時選「關閉」。

## 實測幀數

**2026-12-08，Linux 測試主機。** 每眼 2160×2160、144 Hz、HEVC，用真的 Steam Frame（沒有人戴，頭部由腳本左右轉動）。每場從啟動後第 100 秒起量 90 秒。「算圖」是遊戲交給 VR runtime 的幀數；「送出」是主機編碼並送到頭盔的幀數。

| 遊戲 | 單卡：算圖／送出 | 雙顯卡：算圖／送出 | 是否達到 144 |
|---|---|---|---|
| Eleven Table Tennis | 99.5／66.4 fps | 135.1／127.4 fps | 否，平均 135（遊戲的舊版，見下） |
| The Thrill of the Fight | 144.0／107.6 fps | 144.0／144.0 fps | 是 |
| PowerBeatsVR | 142.2／81.8 fps | 144.0／144.0 fps | 是 |

單卡時同一張卡還要編碼兩隻眼睛，就算遊戲本身算得到 144，送出的幀數也跟不上。

**之後，同一台主機：**
- Eleven Table Tennis 之後更新成一次畫兩眼。主機改成編碼這一張的同時轉下一張之後，兩張卡在 144 Hz 送出約 142 fps（真頭盔，2026-12-09；這一版遊戲沒有量單卡）。
- Moss 與 Moss: Book II 把兩眼並排畫在同一張圖上，現在也分得到兩張卡。模擬頭盔：Moss 單卡約 72 fps、雙卡 102～107；Moss: Book II 單卡約 62、雙卡約 107（2026-12-09 與 12-10）。
- 用兩張卡的場次，遊戲在主機桌面上的視窗（戴頭盔的人看不到）改成每秒更新 30 次，不再跟著遊戲幀率：Toy Trains 約多 9%（125 → 136.5 fps），Moss: Book II 約多 11%（96 → 107 fps）。

測試主機（參考）。Linux：Intel Xeon E3-1230 v3（4 核 8 緒，2013 年）、32 GB 記憶體、兩張 GeForce GTX 1660 Ti 6 GB、CachyOS（Linux 7.3）、遊戲經 Proton 執行、區域網路；2026-12-08 的表是 server 2.0.492、頭盔 client 2.0.493，這一節之後的數字用的是 2.1.1 的開發版。Windows：GeForce RTX 5060 Ti 與 GeForce GTX 1660 Ti、區域網路。遊戲測試用的版本與頭盔寫在[我們測過的遊戲](#我們測過的遊戲)。

## 場次期間主機會改什麼

- **Windows：** 系統的 OpenXR runtime、你使用者設定檔裡的 OpenVR runtime 路徑、只對那款遊戲生效的 Vulkan layer 登錄，以及遊戲需要時放在遊戲執行檔旁的 DXVK（不會蓋掉遊戲自己帶的檔案）。
- **Linux**（每一場 PC VR）：家目錄裡的 `active_runtime.json` 與 `openvrpaths.vrpath`、兩張卡的場次再加一個 Vulkan implicit layer，以及一個讓 Steam overlay 對這款遊戲關閉的 Vulkan loader 設定檔（你自己已經有 loader 設定檔時不動它，overlay 就維持開著）。

場次結束時全部改回；server 中途停掉的話，下次啟動時改回。期間被別的程式改過的東西維持原狀。
