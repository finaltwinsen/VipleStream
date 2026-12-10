# 雙顯卡 VR 加速（異色瞳驅動 ODD-EYE DRIVE，2.1.1 起）

[English](dual_gpu.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。

Windows 或 Linux 主機有兩張 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼。這種做法 NVIDIA 稱為 VR SLI、AMD 稱為 Affinity Multi-GPU；這裡由主機上的 Vulkan layer 完成，遊戲本身不必支援。不是每款遊戲都分得乾淨，所以主機每一場都會檢查，兩張卡跑不起來或沒有幫助時就改回一張卡。用兩張卡開場時，頭盔會播「異色瞳驅動」過場，不是黑畫面。

- **Linux 主機：** 跟著 Linux 主機的 PC VR 一起提供（2.1.1 起）。
- **Windows 主機（2.1.1 起，預設啟用）：** 用兩張卡的場次，遊戲改跑在 VipleStream 自己的 OpenXR runtime 上、不經 SteamVR：OpenVR 遊戲經 OpenComposite，Direct3D 11 遊戲經 DXVK。這些元件（VipleStream 的 OpenXR runtime、雙顯卡 Vulkan layer、OpenComposite、DXVK 與 CUDA 轉色程式）由 server 安裝在安裝目錄的 `vr` 資料夾，授權見 `vr\LICENSE` 與 `vr\THIRD_PARTY_NOTICES.md`。只有一張卡的 Windows 主機，以及沒有用兩張卡的場次，照舊經 SteamVR。

## 選擇模式

在 Steam Frame 上：**設定 →「VR 串流（Steam Frame）」→「雙顯卡 VR 加速」**。

| 模式 | 做什麼 |
|---|---|
| **自動**（預設） | 主機有兩張合適的卡、遊戲在下面的清單上時用兩張卡。兩張卡比一張慢、沒有真的分擔工作或出問題時，改回一張卡。 |
| **啟用** | 主機能用就用，不在清單上的遊戲、速度不同的兩張卡也用。只有出錯才改回一張卡。這一場還是只能用一張卡時，頭盔會說明原因。 |
| **關閉** | 一律用一張卡。 |

主機網頁設定的 VR 頁有：

- **雙顯卡 VR 加速**：「自動（建議）」或「關閉」（`vr_dual_gpu`）。選「關閉」時所有用戶端都不用，不論頭盔怎麼設。
- **不在清單的遊戲也試用**（`vr_dual_gpu_try_unlisted`）：「自動」也會試不在清單上的遊戲（顯示卡仍然要合適）。
- 這台主機能不能用，不能用時的原因。

## 需要什麼

- **兩張 NVIDIA 顯示卡。** 「自動」要每張至少 4 GB 顯示記憶體，而且兩張同型號或速度相近（較慢的那張至少有較快那張的一半，以 CUDA 核心數 × 最高時脈計算）。「啟用」只要是兩張 NVIDIA 卡就可以。內顯加一張 NVIDIA 卡不算。
- **經 Steam 啟動的 VR 遊戲**，影像用 HEVC（VR 的預設）。
- **Steam Frame**，用戶端 2.1.1 以上。
- **Linux：** Linux 主機跑 PC VR 本來就要的條件：NVIDIA 顯示卡與已登入的桌面工作階段（見[安裝](install.zh-TW.md)）。遊戲經 Steam 執行，含 Proton。
- **Windows：** 遊戲要能跑在 VipleStream 的 runtime 上，涵蓋 OpenVR 遊戲，以及直接用 OpenXR 的 Direct3D 11 遊戲。有反作弊的遊戲、只用 Direct3D 12 的遊戲、自帶 `d3d11.dll` 或 `dxgi.dll` 的遊戲，以及 Half-Life: Alyx，一律經 SteamVR 用一張卡。場次開始前你自己開了 SteamVR 的話，每一場也都經 SteamVR。

## 什麼時候改回一張卡

- **啟動當下。** 第二張卡出錯或過熱，或遊戲用兩張卡起不來、沒有畫面時，主機會結束遊戲，在同一次啟動裡改用一張卡重開，頭盔會告訴你。遊戲中途不再分眼時，第一張卡會接手兩隻眼，畫面不中斷。
- **比一張卡慢（只有「自動」）。** 主機拿兩張卡的幀率跟它記下的同一版遊戲的單卡幀率比，兩張卡比較慢或工作沒有真的分開時，改回一張卡。還沒有那一版的單卡幀率時，維持兩張卡。
- **Windows：遊戲跑不了 VipleStream 的 runtime。** 那一次啟動會結束並顯示訊息；再開一次遊戲就會經 SteamVR。
- **會記住。** 結果依遊戲與 Steam 版本（build）記下。下一次啟動會略過失敗過的方式（Windows 上兩張卡失敗過的遊戲，之後經 SteamVR）；遊戲更新後，主機會再試一次最好的方式。
- **清除紀錄。** 主機網頁設定的 VR 頁，「**VR 遊戲相容性**」列出這些遊戲、哪種方式可用、哪種失敗過。按「**清除**」讓那款遊戲每種方式重新試，「**全部清除**」則是所有遊戲。

## 我們測過的遊戲

測試主機：**Linux** 是兩張 GeForce GTX 1660 Ti（同型號，適用「自動」），用模擬頭盔、每眼 2160×2160、144 Hz，在遊戲選單畫面測（2026-12-10，整個遊戲庫）；**Windows** 是一張 GeForce RTX 5060 Ti 加一張 GeForce GTX 1660 Ti，用真頭盔。Windows 這兩張卡速度差很多，「自動」不會用，所以下面 Windows 的結果都是選「啟用」跑的，清單上的遊戲也一樣。

### 在清單上：「自動」會用兩張卡

「自動」在 Windows 主機用 9 款、在 Linux 主機用 12 款。「清單」欄是這款遊戲在哪個系統的清單上。

| 遊戲 | Steam 程式編號 | 清單 | 驗證方式 | Linux | Windows（「啟用」） |
|---|---|---|---|---|---|
| Eleven Table Tennis | 488310 | 兩個系統 | 戴頭盔實際玩過 | 雙卡 | 雙卡 |
| PowerBeatsVR | 810500 | 兩個系統 | 冒煙測試 | 雙卡 | 雙卡 |
| Toy Trains | 2494440 | 兩個系統 | 冒煙測試 | 雙卡 | 雙卡 |
| Tiny Flock | 3133010 | 兩個系統 | 冒煙測試 | 雙卡 | 雙卡 |
| All-In-One Sports VR | 1514840 | 兩個系統 | 冒煙測試 | 雙卡 | 雙卡 |
| Pixel Dungeon VR | 3063750 | 兩個系統 | 冒煙測試 | 雙卡 | 雙卡 |
| Dance Dash | 2005050 | 兩個系統 | 冒煙測試 | 雙卡 | 雙卡 |
| The Light Brigade: Definitive Edition | 1579880 | 兩個系統 | 冒煙測試 | 雙卡 | 雙卡 |
| The Thrill of the Fight | 494150 | 只有 Linux | 模擬頭盔，兩眼畫面逐像素比對 | 雙卡 | 不在清單：OpenComposite 在 VipleStream 的 runtime 上會中止，改經 SteamVR |
| 劍途（Sword Trip） | 2899670 | 只有 Linux | 冒煙測試 | 雙卡 | 不在清單：遊戲幾秒後自己結束 |
| Moss | 846470 | 只有 Linux | 冒煙測試 | 雙卡 | 不在清單：雙卡畫面錯誤，2.0.566 已修，Windows 還沒實測 |
| Moss: Book II | 2059670 | 只有 Linux | 冒煙測試 | 雙卡 | 不在清單：同 Moss |
| DeoVR Classic - VR Video Player | 837380 | 只有 Windows | 冒煙測試 | 未測 | 雙卡 |

「驗證方式」是這款遊戲進清單的依據。冒煙測試是指：用模擬頭盔跑五分鐘，兩張卡都有出幀、沒有掉幀、沒有顯示卡錯誤，畫面只用目視檢查。不在某個系統清單上的遊戲，在那個系統上仍可以選「啟用」來試。

### 測過、不在清單上：要選「啟用」

| 遊戲 | Steam 程式編號 | Linux | Windows（「啟用」） |
|---|---|---|---|
| Arizona Sunshine Remake | 2897700 | 雙卡會被判定退回一張卡 | 分得開，但在較弱的那張卡上比一張卡慢，不划算 |
| Hellsweeper VR | 1341490 | 單卡與雙卡都能出畫面（2.0.566 起） | 經 SteamVR 正常；選「啟用」時遊戲會自己開 SteamVR、場次隨即結束，之後的啟動改走 SteamVR |
| Tilt Brush | 327140 | 未測 | 中途改回一張卡 |
| Half-Life: Alyx | 546560 | Linux 主機跑不起來 | 不支援，一律經 SteamVR 用一張卡 |
| HITMAN World of Assassination | 1659040 | Linux 主機跑不起來 | 要在遊戲裡切到 VR；測試時沒進到 VR |
| The Forest | 242760 | 畫面上下顛倒（之後處理） | 經 SteamVR 正常；選「啟用」時雙卡與我們 runtime 的單卡都沒有畫面 |
| GRIP: Combat Racing | 396900 | 未測 | 2.0.565 修了執行檔判斷，還沒重測 |
| Assetto Corsa Competizione | 805550 | 未測 | 2.0.565 修了執行檔判斷，還沒重測 |
| Assetto Corsa | 244210 | 未測 | 要在遊戲裡切到 VR；測試時沒進到 VR |
| CarX Drift Racing Online | 635260 | 未測 | 要在遊戲裡切到 VR；測試時沒進到 VR |
| PixARK | 593600 | 未測 | 要在遊戲裡切到 VR；測試時沒進到 VR |

「雙卡」是指遊戲以每隻眼睛各用一張卡的方式跑起來，我們檢查時畫面看起來正確，不代表幀數比較高：速度由較慢的那張卡決定，所以兩張卡速度差很多時，遊戲用兩張卡可能比只用較快那張還慢，Arizona Sunshine Remake 在我們的 Windows 主機上就是這樣。這種組合請維持「自動」（它不會用這種組合），或對變慢的遊戲選「關閉」。Half-Life: Alyx 與 HITMAN 在 Linux 主機上跑不起來，而且 Linux 沒有 SteamVR 可以退。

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

測試主機（參考）。Linux：Intel Xeon E3-1230 v3（4 核 8 緒，2013 年）、32 GB 記憶體、兩張 GeForce GTX 1660 Ti 6 GB、CachyOS（Linux 7.3）、遊戲經 Proton 執行、區域網路；2026-12-08 的表是 server 2.0.492、頭盔 client 2.0.493，之後的數字與遊戲測試用的是 2.1.1 的開發版。Windows：GeForce RTX 5060 Ti 與 GeForce GTX 1660 Ti、2.1.1 的開發版、真頭盔、區域網路。

## 場次期間主機會改什麼

- **Windows：** 系統的 OpenXR runtime、你使用者設定檔裡的 OpenVR runtime 路徑、只對那款遊戲生效的 Vulkan layer 登錄，以及遊戲需要時放在遊戲執行檔旁的 DXVK（不會蓋掉遊戲自己帶的檔案）。
- **Linux**（每一場 PC VR）：家目錄裡的 `active_runtime.json` 與 `openvrpaths.vrpath`、兩張卡的場次再加一個 Vulkan implicit layer，以及一個讓 Steam overlay 對這款遊戲關閉的 Vulkan loader 設定檔（你自己已經有 loader 設定檔時不動它，overlay 就維持開著）。

場次結束時全部改回；server 中途停掉的話，下次啟動時改回。期間被別的程式改過的東西維持原狀。
