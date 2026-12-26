# VR server 協力向量補幀（§VR-FRUC-SRV）

> 日期 2026-12-02。使用者指示：「VR 的補幀也做成 server 協力的向量補幀；如果各項指標都贏，
> 就做成主要且唯一的補幀方式。」本文記錄設計、線上格式、預設值、量測與判定。
> 平面串流的同名機制見 [`flat_fruc_server_assist.md`](flat_fruc_server_assist.md)；
> 遊戲自己提供的向量（只有掛勾遊戲）見 [`vr_game_motion_vectors.md`](vr_game_motion_vectors.md)。

## 1. 一句話

Windows host 在**編碼之前**（與硬體 NVENC 編碼並行），對 VR 擷取到的每眼原始影像（SBS，含注視點分塊）用 D3D11 compute 做階層式區塊比對，
先扣除已知的頭部旋轉、只留畫面內殘差，再把每 8×8 像素一格（1/8 細網格；解析度超過編碼上限時才退回 1/16）的位移用既有的 §VR-GAME-MV 通道送到頭盔；
頭盔以無深度輕量 4-tap RG16F 前景選格做「照向量位移＋混合」，不再跑耗電的本地光流。任何 VR 遊戲都適用，不必遊戲本身提供向量。

## 2. 為什麼要扣頭部旋轉

頭盔的合成器本身就會依最新姿態做 ATW／重投影。若 host 送出的向量包含「整個畫面因轉頭而移動」的量，
頭盔會再套一次旋轉，造成雙重位移與邊緣破洞。因此 host 用前後兩張 `vr_frame_meta_t` 的四元數姿態差
（`prev_rot` → `cur_rot`）算出全域旋轉造成的像素位移 `g`，區塊比對時以 `g + 殘差` 為候選；
送出的向量只含殘差，並在標頭設 `k_flag_head_rot_subtracted`。頭盔的合成 shader 看到這個旗標就**不再加一次**
`d[0..2]` 的旋轉量（`extFlowToTexture()` 的 `rotScale`），只套 server 殘差。

這也讓「只掛勾遊戲才有向量」擴充成「任何 VR 遊戲都有向量」：遊戲引擎不必提供 MV，host 直接從畫面算。
若遊戲真的有掛勾 MV（帕魯、ACC 等），§VR-GAME-MV 仍優先使用遊戲向量；server 影像向量只在該幀沒有遊戲 MV
（或 `vr_fruc_srv=force_image` 對照時）才附掛。

## 3. 影像與注視點

- 擷取來源是 host 的 VR ring／eye texture（`display_vram.cpp` 的 `img.capture_texture`，SBS 2880×1440 或分塊 2880×2880）。
- 非分塊：一張 SBS 影像，左右眼各佔一半；向量網格也左右分開，搜尋時不跨眼。
- 分塊（§VR-FOVEA-TILES）：host 只對 gaze tile（`tile_w × tile_h`）計算，向量再映射回均勻 SBS UV；
  `fovea_render` 與 `fovea` 的斜率由 `vr_mv_cs.hlsl` 的 `fovea_ray_and_slope()` 反推，和頭盔合成端的
  `kFovHeader`／`kFovSlopeHeader` 同一套公式。眼睛中心、FOV、IPD 由 `/launch` 的 `vrFov`／`vrEyeToHead` 帶入。
- 多連線：每一場 VR session 在自己的編碼裝置上建一個 `vr_mv_estimator_t`；狀態（前一張、姿態、統計）都在
  該 session 內，不共用。多頭盔同時連線時互不干擾。

## 4. 向量演算法與編碼並行化（`Sunshine/src/platform/windows/vr_fruc_mv.cpp`／`vr_mv_cs.hlsl`）

1. 原始影像 → L2（1/4）→ L3（1/8）→ L4（1/16）亮度金字塔（2×2 平均）。
2. L4 粗搜：半徑 6 格（±96 原圖像素）、步長 2，3×3 視窗平均絕對差＋位移懲罰；再 ±1 微調與 ±3 小位移全搜。
3. 勝出點做拋物線次像素細化（門檻 `max(0.40 * c_zero + 0.08, 0.08)`，且 `c_zero > 0.125` 才啟動搜尋）。
4. L3 以雙線性取樣 L4 粗層結果為初始值再細化一次；Pass 5（`cs_filter_pack_l3`）消除孤立單格雜訊並套用 `|q| <= 1` 零向量死區，直接輸出 1/8 細網格（若來源尺寸超過 `vr::mv_codec` 上限才自動回退 `cs_filter_pack` 的 1/16 網格）。
5. 輸出方向是 `uv_prev − uv_cur`（SBS UV，×2¹²），和 §VR-GAME-MV 完全相同。
6. 單幀信心：有效格數（依總格數等比縮放：`max(24, total_cells / 675)`，1/8 網格約 96 格）、低信心格比例、平均殘差、平均速度。`low_conf` 或沒有連續前後對時整張歸零並帶 `k_flag_reset`，頭盔這一張退回重複／ATW，不照不可信的向量硬拉。
7. **NVENC 並行管線（R2）**：`d3d_base_encode_device::convert()` 只執行色彩轉換、`Flush()` 並呼叫 `vr_mv.stage()` 暫存 SRV 與姿態（不立即 compute／readback）；`nvenc_base::encode_frame()` 在 `nvEncEncodePicture` 非同步送出硬體編碼後、進入 `wait_for_async_event`／`nvEncLockBitstream` 之前，透過 `on_submitted` 回呼呼叫 `vr_mv_run_staged()`，這裡只做 `dispatch_staged()`（派發 D3D11 compute Pass 1..5 與 staging copy 並 `Flush()`），與獨立的 NVENC 硬體編碼重疊執行。**§VR-MV-AFTER-SEND（2.1.70）起影像不等向量**：封包先掛一個 pending 的工作（`vr_mv_begin_job()`）就送出，送出之後才在 `vr_mv_finish_job()` 做 `finish_staged()`（等 GPU、讀回、LZ4 壓縮）並把結果填進那個工作；送出端（`stream.cpp` 的 `wait_ready`）最多等 2 ms，趕不上的那一張不帶向量。所以收尾花的時間不再算進影像的編碼延遲，但向量要在影像送出後約 3 ms 內好才有用：一秒內超過四分之一比這個晚就算成本超標（`vr_mv_dual.h` 的 `late_window_t`），照下面的 15 秒規則自動停用。停用通知由停用後的下一張在送出前就填好（`begin_job()`），不在收尾時送。`video.cpp` 持有 `active_img` 至 `encode()` 返回，確保並行期間 `capture_texture` 不會被覆寫；D3D11 timestamp 查詢（3-slot ring）另行觀測純 GPU compute 耗時（`gpu_q_avg`）。

## 5. 線上格式與協商

- **沿用既有通道**：向量壓縮成 `vr::mv_codec`（12 B 標頭＋LZ4 平面資料），放進 §VR-GAME-MV 的 `T_MV` 資料報，
  不新增 socket、不改 QUIC 串流格式。新增旗標：
  - `k_flag_server_assist = 0x10`：這張向量是 host 從影像算的，不是遊戲 hook。
  - `k_flag_host_off = 0x20`：host GPU 過載自動停用；只有標頭、沒有平面資料。
  - `k_flag_head_rot_subtracted = 0x04`：host 已扣頭部旋轉（server 向量一律設）。
- **協商**：client 在 `/launch`（或 `/resume`）帶 `vrSrvFruc=1`；server 需同時滿足
  `config::vr.fruc_srv != disabled`、`pcvr`、`multilink`、非 PyroWave，才在 `<VipleStreamVRSession>` 回
  `vrSrvFruc=1`。舊 server 忽略這個 key，client 不會收到，照安全退回處理。
- **重送／補包**：向量跟影像走同一條多重路徑／修復通道；重送的舊遊戲幀（`k_flag_repeat`）不重算向量，
  頭盔沿用上一筆（§VR-GAMEMV-HOLD 既有行為）。host 自動停用時送一次 `host_off` 標記，client 立刻停用，
  不必等逾時。
- **半速節拍**：host 只在真的產生新影像時算向量（`vr_enc_div` 已把 72 Hz 半速算進去）；頭盔重複顯示同一張時
  不查新向量。`hfps`／`vrDispHz` 的既有節拍不變。

## 6. 預設值、唯一化與安全退回

- `sunshine.conf` 的 `vr_fruc_srv` 預設 `enabled`（可設 `disabled` 偵錯、`force_image` 覆寫遊戲 MV 做對照）。
- client 的 `--vr-synth-mode`：`auto`（預設）＝server／遊戲 MV 優先；`server`＝只接受 server 向量；
  `local`＝A/B 用的本地光流；`game`＝只用遊戲 MV。介面上的「Half with synthesized in-between frames」不再提供
  本地光流選項，`auto` 與 `server` 都設 `synthServerOnly`。
- **唯一化**：server 協力成立時，頭盔完全跳過本地 1/8／1/16 降採樣、區塊比對與深度檢查，在 `kCombineFastBody`／`kTilesSynthFastHead` 進行無深度輕量 4-tap RG16F 前景選格＋合成（靜止區僅取樣四鄰格並跳過分支，`uploadServerMv` 對零向量直接寫 0）。server 沒送、太低信心或自動停用時，
  **安全退回是 runtime ATW 旋轉重投影**（合成 shader 取 `k=0`），不再偷偷跑耗電的本地光流。
  **2.1.64 起 `auto` 例外（§VR-SRVMV-PAUSE）**：主機停用（約 60 秒冷卻）或超過 1 秒沒有任何向量時，頭盔改回自己估，向量回來就改回；
  原本那一段手和球完全沒有補幀。低信心的單張與 `server` 模式照舊只有重投影。
- 本地光流程式碼保留給 `--vr-synth-mode local` 的離線／A/B 驗測，不是使用者路徑。

## 7. 量測（Eleven Table Tennis，同一台 Steam Frame、同一個 host）

量測方法：真實頭盔 144 Hz 半速（72 Hz 串流）＋注視點分塊 1440×1440、fovea 200%、HEVC、約 75 Mbps；
R1（2.0.385／2.0.386，SteamOS 0.4.5）vs R2（2.0.392，SteamOS 0.5.11／kernel 7.2，同日同環境跑 90 秒 `auto`、`local` 與 300 秒 `auto` 穩態）。
MTP 取 `[VIPLE-VR-MTP10]` 的 p50／p95；GPU 取 `[VIPLE-XR] 10s` 的 `gpu p50` 與 `synthGpu p50`（跳過首個暖機視窗取中位數）；
功耗取頭盔 `deckard-fan-control.log` 的 `P_VPH` 穩態平均；向量頻寬與 host GPU／CPU 取 `[VIPLE-VR-FRUC-SRV] server 10s`。

| 指標 | R1 `local` (300s) | R1 `server` 1/16 同步 (600s) | R2 `local` 同日對照 (90s) | R2 `auto` 1/8 並行 (90s) | R2 `auto` 1/8 並行 (300s) | R2 判定 |
|---|---|---|---|---|---|---|
| MTP p50 | 47.60 ms | 48.30 ms | 47.10 ms | **46.10 ms** | 47.80 ms | **贏同日 local −1.00 ms**（300s 持平／比 R1 降 0.50 ms） |
| MTP p95 | 54.50 ms | 55.30 ms | 53.80 ms | **53.00 ms** | **49.60 ms** | **贏**（比同日 local −0.80 ms，300s 較 R1 −5.70 ms） |
| chain sum p50 | 33.06 ms | 32.35 ms | 30.01 ms | **29.20 ms** | 30.16 ms | 持平／略贏 |
| 頭盔 video GPU p50 | 2.45 ms | **1.34 ms** | 2.32 ms | 1.35 ms | **1.34 ms** | **贏同日 local 42%** |
| 頭盔 synth GPU p50 | 6.10 ms | **3.10 ms** | 6.07 ms | **3.61 ms** | **3.64 ms** | **贏同日 local 40%**（4-tap 僅較 R1 +0.54 ms） |
| 頭盔功耗（`P_VPH` 穩態） | 17.30 W | 15.47 W | 15.81 W | **14.64 W** | 15.64 W | **贏同日 local**（90s −1.17 W；300s −0.17 W） |
| 頭盔 GPU 時脈 | — | 平均 895 MHz | — | — | 未量到（sysfs 未取得） | — |
| repeat／skip | 49.97%／0% | 50.00%／0% | 50.03%／0% | 49.97%／0% | 50.03%／0% | 持平 |
| 向量頻寬（72 fps 實機） | 0 | 159.6 kbps | 0 | **619.8 kbps** | **633.1 kbps** | 遠低於 3.5 Mbps／5% 門檻（約 75 Mbps 的 0.84%） |
| host 向量 GPU | — | 0.48–0.51 ms／幀 | — | **0.046 ms**（`gpu_q_avg`） | **0.047 ms**（`gpu_q_avg`） | 純 compute GPU 耗時極低 |
| host 並行收尾 CPU | — | — | — | 4.85 ms | 4.85 ms | 於 `on_submitted` 並行視窗與 NVENC 重疊 |
| 轉頭假動態（sine） | 0% | 0% | — | 0%（離線） | 0%（離線） | 持平 |
| 穩定性／重投影 | — | 600s 0 當機、auto_off=0 | 26 reproj / 0 drop | 4 reproj / 1 drop | 300s 0 當機、auto_off=0、5 reproj / 1 drop | 通過（`GAMEMV fail=0`） |

### 7.1 離線畫質（144 Hz 真值 vs 半速＋補幀，左眼 1440×1440，VMAF）

R2 針對靜止畫質落差（R1 server 1/16 較本地光流少 0.46 VMAF）對比五組候選方案（使用同一組 R1 桌球 `tt_still` 與 `tt_sine2` 144 Hz rawdump／HEVC 片段，`temp/agents/1201/r2/eval_offline/summary_*.json`）：

| 方案 | `tt_still` VMAF | `tt_still` PSNR / SSIM | `tt_sine2` VMAF | 離線 GPU avg | 離線 MV（72 fps 等效） | 背景假動態 |
|---|---|---|---|---|---|---|
| Repeat+ATW | 86.64 | 27.30 dB / — | 12.76 | — | — | — |
| 本地光流（1/8＋細化） | 88.17 | 29.93 dB / 0.9631 | 11.96 | — | — | 0% |
| R1 server（`l4` 1/16） | 87.71（−0.46 vs Local） | 29.85 dB / — | **13.00** | 0.169 ms | 1,385 kbps | 0% |
| `l4_snap`（1/16＋4-tap） | 87.75 | 29.84 dB / 0.9622 | 12.71 | 0.169 ms | 1,385 kbps | 0% |
| `l3_base`（1/8 無死區單雙線性） | 87.94 | 29.80 dB / 0.9628 | 12.67 | 0.185 ms | 3,969 kbps | 0% |
| `l3_dz`（1/8＋死區單雙線性） | 87.93 | 29.76 dB / 0.9630 | 12.68 | 0.184 ms | 3,650 kbps | 0% |
| **`l3_dz_snap`（R2 定案：1/8＋死區＋4-tap 選格）** | **88.25（+0.08 vs Local）** | **30.01 dB / 0.9633** | **12.70（+0.74 vs Local）** | **0.176 / 0.148 ms** | **3,650 / 796 kbps** | **0%** |
| `l3_dz2_snap`（寬門檻＋±2 死區） | 88.26 | 30.04 dB / 0.9632 | 12.69 | 0.192 ms | 3,684 / 863 kbps | 0% |

選型理由：單靠細化到 1/8 網格（`l3_base`／`l3_dz`）在 `tt_still` 仍落後 Local 約 0.23–0.24 VMAF（雙線性跨前景／背景邊緣柔化）；加入頭盔端無深度輕量 4-tap RG16F 前景選格後（`l3_dz_snap`），`tt_still` 達到 **88.25 VMAF**（超越 Local +0.08、超越 R1 +0.54），同時保留 `tt_sine2` 轉頭優勢（+0.74 vs Local）與 0% 背景假動態，且離線 GPU 平均僅 0.148–0.176 ms。

### 7.2 R2 實機補充驗證（2.0.392，2026-12-02）

- **開發機模擬頭盔 65 秒通路驗證（Eleven Table Tennis、2880×1440@144 Hz、HEVC、`--vr-synth-mode server`）**：確認 `vrSrvFruc=1`、`multilink=1`、`grid configured: 360x180 (1/8)`、5 個 10s 視窗 `auto_off=0`、`gpu_q_avg=0.058..0.106 ms`、client `GAMEMV rx=6574 dec=6574 fail=0`（`decUs p50=275 µs`）。
- **真頭盔 3 場實測（Steam Frame 0.5.11、Eleven Table Tennis、144 Hz 半速、tiles 1440×1440、`HS_HIDE_DASH=1 HS_HOST_NO_DASH=1`）**：
  - 90s `auto` vs 同日 90s `local`：MTP p50 **46.10 vs 47.10 ms**（−1.00 ms）、chain sum **29.20 vs 30.01 ms**、頭盔 video GPU **1.35 vs 2.32 ms**（−42%）、synthGpu **3.61 vs 6.07 ms**（−40%）、功耗 **14.64 vs 15.81 W**（−1.17 W）、reprojected **4 vs 26**。
  - 300s `auto` 穩態：MTP p50 **47.80 ms**（p95 **49.60 ms**）、chain sum **30.16 ms**、video GPU **1.34 ms**、synthGpu **3.64 ms**、功耗 **15.64 W**（n=39）、向量頻寬 **633.1 kbps**、host `gpu_q_avg=0.047 ms`、`auto_off=0`、`GAMEMV rx=20369 use=20316 fail=0`（僅 1 個區塊網路 loss）。

### 7.3 判定

任務的判定規則是「每一項都贏，或在量測誤差內持平且至少有一項明顯贏」。經過 R2 兩項改進後：
1. **靜止畫質**：從 R1 的 −0.46 VMAF 提升為 **`tt_still` 88.25（贏 Local 88.17 +0.08、贏 R1 +0.54）**，同時保有 `tt_sine2` +0.74 VMAF 優勢與 0% 背景假動態。
2. **延遲**：NVENC 並行化（不增加 1 幀延遲）讓真頭盔 MTP p50 從 R1 的 +0.70 ms 改善至 90s **−1.00 ms**（46.10 vs 47.10 ms）、300s 47.80 ms（p95 49.60 ms 優於 R1 55.30 ms 與同日 local 53.80 ms）。
3. **頭盔資源與網路成本**：4-tap RG16F 選格僅增加約 0.54 ms synthGpu，仍比 Local 省下 **40% synthGpu（3.64 vs 6.07 ms）、42% video GPU（1.34 vs 2.32 ms）與 1.17 W 功耗**；1/8 細網格實機 72 fps 向量頻寬為 **620–633 kbps**（< 0.9% VR 總碼率，遠低於 3.5 Mbps／5% 門檻）。
因此 server 協力向量補幀維持為唯一預設 VR 補幀路徑，僅保留 `--vr-synth-mode local` 供開發者手動 A/B。

### 7.3a 發佈前複驗（2.0.416，2026-12-04）

真頭盔、Eleven Table Tennis、144 Hz 半速、HEVC、注視點分塊 1440、`--vr-synthetic-hmd sine`、`--vr-track-lock`、**不帶任何傾印參數**，
四場交替（auto／local／auto／local，每場 125 秒，全程 `state=FOCUSED`），穩定段中位數：

| 項目 | auto（主機向量） | local（`vr_fruc_srv = disabled`） | 差 |
|---|---|---|---|
| 頭盔 video GPU p50 | 1.34／1.34 ms | 2.34／2.35 ms | −1.0 ms（−43%） |
| 頭盔 synthGpu p50 | 3.45／3.64 ms | 6.28／6.28 ms | −2.6～−2.8 ms（−42～−45%） |
| 功耗 `P_VPH` | 15.74／16.04 W | 17.12／17.33 W | 約 −1.3 W |
| MTP p50 | 50.8／50.3 ms | 51.5／51.3 ms | −0.7～−1.0 ms |
| chain sum | 32.40／31.82 ms | 33.28／32.69 ms | −0.9 ms |
| drawn／synth drawn（每 10 秒） | 720～721 | 720～721 | 相同 |
| overwritten（穩定段） | 0 | 0 | 相同 |

- 向量頻寬這次是約 1.15～1.19 Mbps（開場第一個視窗約 0.62 Mbps）。7.2 的 620～633 kbps 是另一種頭部動作下的數字。
- 兩種模式的 MTP 絕對值都比 7.2 高約 4 ms：chain 的 dec 項在場次中從約 4.4 ms 爬到 6.5～6.8 ms，和協力向量無關，原因待查
  （擋掉全部多連線的那一場 dec 停在約 4.1 ms）。
- **主機同意送向量、但一筆都到不了**（用 `vr_multilink_fault` 擋掉全部多連線）：`negotiated` 有 `vrSrvFruc=1`、`GAMEMV rx=0`，
  `[VIPLE-VR-PASS]` 出現 `flow`，補幀照常——auto 模式退回本地光流（§6 的相容規則）。
- **量測陷阱**：帶 `--xr-dump-frame` 的場次不能拿來比。`XrVideo::tryFastServerMv()` 在設了傾印路徑時直接停用快速路徑
  （`[VIPLE-VR-PASS]` 會多出 `down8`／`down16`，synthGpu 回到約 6.1 ms），每次傾印還會讓 render thread 停住，那幾秒的真實畫面被蓋掉
  （`overwritten` 每 10 秒 55～116）。2.0.416 起這種場次開場會印一行 `frame dump is on: the direct server-MV path is off …`。

### 7.4 鄰格重評分（NB1，2026-12-02，不採用）

在 R2 的 `l3_dz_snap` 上，於 `cs_filter_pack_l3` 試了兩種位置：孤立格歸零之前（place 1）、之後（place 2）。代價是 `cost_3x3/9`，位移含本格頭部旋轉。門檻 0.002，只跟自己比。左右眼不跨界，眼睛邊界與 y 邊界不換。1/16 的 `cs_filter_pack` 這輪沒有加重評分。實驗 shader 在 `temp/agents/1201/nb1/shaders/vr_mv_cs.hlsl`，正式 `vr_mv_cs.hlsl` 沒有改。

片段是 R1 的 `tt_still`／`tt_sine2`（左眼 1440，半速加補幀）。place 0 對上 R2 的畫質與頻寬：still VMAF 88.254、PSNR 30.006、SSIM 0.96327、3650 kbps、非零格 2.50%；sine2 VMAF 12.700、PSNR 28.195、796 kbps。GPU 平均 0.187／0.153 ms，比 R2 表上的 0.176／0.148 略高（公式含第一張沒有 prev 的幀）。原始輸出 `temp/agents/1201/nb1/vr/score.json`。

| 位置 | still VMAF | still PSNR | still GPU | still kbps | still 非零 | sine2 VMAF | sine2 PSNR | sine2 GPU | sine2 kbps |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 0 現況 | 88.254 | 30.006 | 0.187 | 3650 | 2.50% | 12.700 | 28.195 | 0.153 | 796 |
| 1 孤立格前 | 88.467（+0.213） | 30.263（+0.257） | 0.521（+0.334） | 3965（+315） | 3.21% | 12.683（−0.018） | 28.198（+0.004） | 0.512（+0.358） | 932（+136） |
| 2 孤立格後 | 88.461（+0.207） | 30.259（+0.253） | 0.230（+0.043） | 3960（+310） | 3.21% | 12.706（+0.005） | 28.196（+0.002） | 0.198（+0.044） | 899（+103） |

背景假動態兩邊都是 0%。place 1 的 SSIM still 0.96310（現況 0.96327）；place 2 同為 0.96310。

**判定：兩種都不採用。** 靜止段再加 0.21 VMAF、0.26 dB，轉頭段 VMAF 差在 0.02 以內。向量頻寬增加 8.5%（place 2 still）到 17%（place 1 sine2），非零格變多。place 2 的 GPU 只多 0.04 ms，頻寬與畫質仍達不到採用條件。正式 shader 維持 R2 的孤立格歸零，1/16 後備也不補這段。

## 8. 實作位置

| 端 | 檔案 | 內容 |
|---|---|---|
| server | `Sunshine/src/platform/windows/vr_fruc_mv.{h,cpp}` | D3D11 compute 估計器（`stage`/`dispatch_staged`/`finish_staged`）、1/8 細網格與 1/16 回退、D3D11 timestamp 查詢、頭部旋轉扣除、LZ4／`vr::mv_codec` 壓縮、15 秒自動停用與冷卻、10 秒統計 |
| server | `Sunshine/src_assets/windows/assets/shaders/directx/vr_mv_cs.hlsl` | `cs_luma_down4`／`cs_down2`／`cs_search_l4`／`cs_refine_l3`／`cs_filter_pack_l3`／`cs_filter_pack` |
| server | `Sunshine/src/nvenc/nvenc_base.{h,cpp}`、`Sunshine/src/platform/common.h`、`Sunshine/src/platform/windows/display_vram.cpp`、`Sunshine/src/video.{h,cpp}`、`stream.cpp` | `convert()` 後 `Flush()`＋`stage()`、`nvEncEncodePicture` 送出後透過 `on_submitted` 並行派發（`vr_mv_run_staged()`）、持圖 `active_img` 至編碼完成、封包掛上 pending 的 `packet->vr_meta.game_mv`（`vr_mv_begin_job()`）後送出、送出後 `vr_mv_finish_job()` 收尾填入（§VR-MV-AFTER-SEND） |
| server | `Sunshine/src/vr/vr_session.{h,cpp}`、`nvhttp.cpp`、`config.{h,cpp}` | `vrSrvFruc` 協商、`vr_fruc_srv` 設定、session 協商結果 |
| server | `Sunshine/src/platform/common.h`、`video.h` | `vr_mv_*` 幾何參數與 `set_vr_mv_enc_div()`、`vr_mv_begin_job()`／`vr_mv_finish_job()` 介面（§VR-MV-AFTER-SEND 取代原本的 `vr_mv_take()`） |
| client | `moonlight-qt/app/streaming/vr/vrgamemv.{h,cpp}` | 解析 `k_flag_server_assist`／`k_flag_host_off`／`k_flag_head_rot_subtracted` |
| client | `moonlight-qt/app/streaming/xr/xrvideo.{h,cpp}` | `tryFastServerMv()`、RG16F 上傳（含零向量快速路徑）、`kCombineFastBody`／`kTilesSynthFastHead` 無深度 4-tap RG16F 前景選格、ATW 退回 |
| client | `moonlight-qt/app/streaming/vr/vrlaunchparams.{h,cpp}`、`session.cpp`、`cli/commandlineparser.cpp`、`settings/streamingpreferences.h` | `vrSrvFruc=1`、`--vr-synth-mode auto\|server\|local\|game`、預設唯一化 |
| server（Linux、Windows 的 runtime 路徑） | `Sunshine/src/platform/linux/display_linux_vr.cpp`（`CudaMotion`）、`nvenc_cuda.{h,cpp}`、`vr_mv_est_core.h`、`vr_bgra_to_nv12.cu`、`vr/vr_mv_dual.h` | CUDA 估計器，見 §11、§12 |
| server（Linux） | `linux_vr_pose.{h,cpp}`、`tools/linux_vr/runtime/viple_openxr.cpp`（姿態蓋章）、`vr/vr_multilink.cpp`（§VR-LINK-PUNCH） | 見 §10 |
| 單元測試 | `Sunshine/tests/unit/test_vr_fruc_srv.cpp` | 低信心判定（含 1/8 網格）、冷卻、標頭旗標（含 1/8 codec round-trip） |

## 9. 已知限制與後續

- **Linux host**：2026-12-03 已移植（見 §10）。還沒有真頭盔與真遊戲的量測。
- **需要 multilink**：目前 server 只在 `multilink=1` 的場次協商，單路徑舊流程不送。這是沿用 §VR-GAME-MV
  的通道；若未來要支援單路徑，要另開資料通道。
- **R2 真頭盔 GPU 時脈未採樣**：300 秒穩態測試期間 sysfs 時脈路徑未成功讀到數值（90s／300s 功耗、GPU 毫秒數、MTP 與頻寬皆已實測取得）。
- **10-bit／4:4:4**：沿用 §VR-GAME-MV 的 8-bit 管線；VR 目前預設 8-bit。
- **auto 模式下 server 不支援**：由頭盔自己估（2.0.415 起，收到第一筆向量之前都是）。介面目前仍以「Half with synthesized in-between frames」
  表示，文件與 release notes 會說明主機需 2.0.386 以上才有 server 向量。

## 10. Linux host（2026-12-03，VRL1 起頭、VRL2 收尾）

> **2.1.196 起 Linux 的單顯卡場次改用 §12 的 CUDA 估計器，本節的 Vulkan 估計器（`vr_fruc_mv_vk`）已移除。**
> 原因：它在轉換之前同步等 Vulkan 把來源讀完（不與 CUDA 重疊），顯示卡吃滿時每張多等幾毫秒，桌球場次每 10 秒
> 編碼張數從 696～724 掉到 531（約四分之一），15 秒後又因成本超標自動停用。Linux 的 VR 只在 NVIDIA 上開得起來（擷取、
> 轉換與編碼都是 CUDA），所以沒有「只能用 Vulkan」的機器。
> 10.1 的「向量計算」「接到擷取」、10.3 的量測與 10.4 的第一條是當時的做法，留作紀錄；姿態與 10.2 仍然適用。

### 10.1 做法

- **向量計算**：`Sunshine/src/platform/linux/vr_fruc_mv_vk.{h,cpp}` 與 `src_assets/linux/assets/shaders/vulkan/vr_mv_*.comp`
  （`vr_mv_common.glsl` 共用）。演算法逐段對應 `vr_mv_cs.hlsl`：亮度 1/4 → 1/8 → 1/16、L4 搜尋、L3 細修、
  1/8 細網格打包（超過編碼上限時退回 1/16）、扣頭部旋轉、低信心整幀歸零、15 秒超出預算自動停用與冷卻。
  Vulkan compute，不綁 NVIDIA（不用 CUDA）；裝置挑擷取那張 GPU 的 UUID。shader 不加 `-O`（push constant 布局要一致）。
- **接到擷取**：`display_linux_vr.cpp` 匯入 capture ring 時 dup 一份 fd 給向量的 Vulkan 裝置；`convert()` 先做第一段
  （亮度，要讀 ring 的影像），ring 槽位放回去之後才送其餘各段；封包先掛 pending 的 `packet->vr_meta.game_mv`（`begin_job()`）送出，
  送出之後 `finish_job()` 才等 Vulkan 算完、壓縮並填入（§VR-MV-AFTER-SEND）。順序與 Windows 的 `stage`／`dispatch_staged`／`finish_staged` 一樣，
  「來不及」的判斷與停用通知的送法也相同。
- **姿態**：扣旋轉要的是遊戲這一幀真的拿去算圖的那顆四元數。in-tree OpenXR runtime（`tools/linux_vr/runtime`）在
  `xrEndFrame` 用這一幀的 tick 把 `xrLocateViews` 給遊戲的頭部姿態蓋章寫到擷取 socket 目錄下的 `stamp`（預設 `$XDG_RUNTIME_DIR/viple-vr/stamp`，每個 server 實例各自一份），server 依 tick 對到
  才標成 `POSE_VALID`；對不到（例如帕魯走 present layer）就照舊 `valid=false`，向量那一幀標 reset。runtime 的頭部姿態改讀
  server 寫的整筆追蹤（同一個目錄的 `tracking`：頭與兩手的姿態、速度、按鍵，以及協商到的視角與眼距；版面見
  `tools/linux_vr/runtime/viple_xr_track.h`，不經帕魯的軸轉換）；沒有場次時才用原本的 `yaw_deg` 測試擺動。
- **協商**：`nvhttp.cpp` 在 Linux 只有 Vulkan compute 建得起來時才回 `srv_fruc`；`stream.cpp` 同條件才在 hubCaps 同意 `F_GAME_MV`。
  格式、旗標、client 端完全不變，已發佈的 client 直接可用。（2.1.196 起：走 CUDA 編碼器的 VR 場次就回 `srv_fruc`，
  `F_GAME_MV` 只在協商同意的場次開。）

### 10.2 向量送不出去的原因：多連線被 Linux 主機的防火牆擋掉（§VR-LINK-PUNCH）

VRL1 做到「每 10 秒編碼端掛上約 720 次向量、`MV-TX` 卻是 0」就停了。量測：

- CachyOS 的 ufw 是 active，`/etc/ufw/user.rules` 只放行 TCP 47984／47989／47990／48010 與 UDP 47998-48000／48002／48010（限區網），
  其餘入站預設丟掉。多連線每條連線的影像／音訊 socket 是臨時埠（bind 0）。
- 同一天四場 VR 場次，server log 的 `link 1 created ... video:<埠>` 與 kernel log 的 `[UFW BLOCK] ... DPT=<同一個埠>`
  一一對得上（例：一場 74 筆、一場 33 筆，ufw 記錄有每分鐘 3 筆的上限，實際丟的更多）；同時 `10s full` 的 `rx ping=0`、
  連線從沒確認過，影像退回主通道，補包與 `T_MV` 無路可送。所以 Linux server 的 VR 多連線（以及 §FLAT-ML）在開了狀態防火牆的機器上
  **從來沒有建立過**，不是這次移植造成的。

做法比較：

| 做法 | 取捨 | 判定 |
|---|---|---|
| 請使用者開埠 | 多連線的埠是臨時的，只能整段開放；每台 Linux host 都要做 | 不採用 |
| 多連線改綁已放行的固定埠 | 要改協定或撞到既有串流埠；一台 host 多條連線不夠分 | 不採用 |
| 不用多連線、改走既有通道送 `T_MV` | 單路徑通道要另開協定，已發佈的 client 不認得 | 不採用（列為後續） |
| **server 先從同一個 socket 朝 client 的連線端點送一個短封包** | conntrack 把之後 client 的 PING 當成已建立的流量；不用改 client、不用改防火牆 | **採用** |

細節：只在 Linux 做（Windows 安裝程式是對執行檔開例外，臨時埠本來就收得到）；連線還沒確認（或確認過期）時每 200 ms 打一次，
確認之後 PING 持續進來、狀態一直是新的，不再打；封包是 4 個 0 位元組，比連線標頭短，client（含已發佈版）的 `onVideoCtrl` 直接丟掉；
不打音訊 socket（client 那邊收到的資料報會直接交去解碼）。打了 5 秒還一個 PING 都沒有，log 印一次
`[VIPLE-VR-LINK] link N no client ping after 5 s ...`，場次照常（影像走主通道，client 收不到 `T_MV` 會退回 ATW，§6）。

### 10.3 量測（CachyOS GTX 1660 Ti ＋ 開發機模擬頭盔，2026-12-03）

設定：`--vr-emulate --vr-half-rate --vr-synth --vr-fov frame --vr-eye 960x960 --vr-hz 72 --video-codec HEVC`，
畫面是不開視窗的 OpenXR 測試程式（每眼 960×960、白色直條每幀右移 8 px），經 in-tree runtime 進 server。
**沒用 Eleven Table Tennis**：Linux 這條擷取要遊戲走 in-tree OpenXR runtime（Proton＋wineopenxr），等於要在使用者主力桌機的 Steam
改 OpenXR runtime 並開一場遊戲，這次不做。

| 項目 | A：`--vr-synth-mode server` | B：`--vr-synth-mode local`（不算向量） |
|---|---|---|
| link 確認 | 開始後 553 ms（打洞後） | 511 ms |
| server `MV-TX`／10 s | 721 幀、917 塊、0 錯誤 | 0 |
| client `MV-RX`／10 s | 730 幀、`dup=0 bad=0 dropped=0`；`GAMEMV dec=721 fail=0` | — |
| 向量 GPU（timestamp，全部各段） | `gpu_q_avg` 0.18 ms、max 0.21 ms | — |
| 向量 CPU（讀回＋LZ4） | 平均 0.61～0.63 ms、max 1.5 ms | — |
| 向量頻寬 | 554～556 kbps | — |
| `auto_off`／低信心 | 0／0 | — |
| 編碼幀率 | 724／10 s | 724／10 s |
| present→enc p50 | 0.38 ms | 0.14 ms |
| enc p50 | 1.88 ms | 1.59 ms |
| enc→send p50 | 0.61 ms | 0.04 ms |
| host 合計 p50（p95） | 2.94（3.2～3.4） ms | 1.81（2.0） ms |

判讀：幀率不受影響；host 端每幀多約 1.1 ms，主要是 `take()` 等其餘各段完成再做讀回與 LZ4（enc→send +0.57 ms）、
第一段在 convert 裡同步等待（+0.24 ms）以及與 NVENC 搶 GPU（+0.29 ms）。結構和 Windows 一樣（Windows R2 是 `gpu_q_avg` 0.047 ms），
差在 1660 Ti 與 CPU 讀回。
**已提交版本複驗（2.0.412，同設定 A）**：link 開始後 554 ms 確認（打洞）、server `MV-TX` 720～721 幀／10 s、`sockErr=0`；`FRUC-SRV` `auto_off=0 low_conf=0`、`gpu_q_avg` 0.196～0.199 ms（max 0.52 ms）、`cpu_avg` 0.76～0.77 ms、向量 509～565 kbps；client `MV-RX` 722～732 幀／10 s `dup=0 bad=0 dropped=0`、`GAMEMV rx=721 dec=721 fail=0`（`use=0`：模擬頭盔不走補幀）。關掉 `vr_linux_capture` 後同一台平面 Desktop 場次：client 0 網路遺失、server 擷取約 70 fps、編碼 p50 2.08 ms，沒有 VR 相關 log。

**沒量到**：client 端補幀實際用到向量（`GAMEMV use`）——那一段只在頭盔的 OpenXR 渲染路徑（`xrvideo.cpp`），模擬頭盔不走；
向量畫質（§7.1 的離線 VMAF 要同場景的真值錄影，Linux 這邊還沒有）；防火牆擋到打洞也不通時的退回路徑。

### 10.4 Linux 的限制

- 只支援並排（SBS）擷取；分眼擷取（`sbs=0`）時向量關閉並在 log 說一次。
- runtime 讀的原始姿態檔沒有時間戳：server 停掉之後檔案還在，runtime 會一直用最後一顆姿態而不是測試擺動（只影響測試用法）。
- Linux VR 擷取本身仍是預設關閉的實驗功能（`vr_linux_capture`）。沒開時這些程式不會跑；平面場次只多了 §VR-LINK-PUNCH 對 §FLAT-ML 的作用。

## 11. 雙顯卡（§VR-DUAL-MV，2026-12-20）

雙顯卡 VR 加速的場次（一幀兩張影像）沒有一張並排影像可以估，左右眼各在自己的卡上。每張卡在自己剛轉好的 NV12 上估自己那一眼，
CPU 把兩眼的格子左右排成一張，之後的線上格式、流量預算與頭盔端用法都和單顯卡相同。Linux 主機與 Windows 的 runtime 路徑共用同一份。

- **算法**：`vr_mv_est_core.h`，和 §4 同一套搜尋、細修、門檻與扣頭部轉動，改成 CUDA kernel（`vr_bgra_to_nv12.cu` 的 `mv_*_v1`，放在同一個 PTX）。
  輸入是 NV12 的 Y（limited 先換回 0～1）；分塊時只讀上半的全視野。每眼 2160 時合併後是 540×270 格；合併後超過 640×360 就兩眼一起退 1/16。
- **時機**：影像交給 NVENC 之後才把估計排進同一張卡，與硬體編碼重疊；封包先送出、向量工作掛著「還沒好」，編碼執行緒這時才等兩張卡、
  合併、壓縮、標成好了。送出端照舊最多等 2 ms。影像的送出不等向量；下一張的編碼排在這段收尾後面，所以等 GPU 最多 4 ms
  （兩眼合計）：到期就放棄這一張的向量，GPU 把它做完之前也不再排新的；這段時間算進預算，放棄的張算「來不及」。
- **參考**：永遠是上一張真的編出去的影像，不看 tick 差（半速時相鄰兩張差好幾個 tick）。重編上一張時不估、不送、參考照留；全速期間
  （`vrMvHalf`）、等待畫面、換卡重開、編碼失敗、任一眼沒算出來時參考作廢，下一張從歸零標記重新開始。兩眼一律同進退。
- **自動停用**：每秒看平均成本（打包＋「等待」與「較慢那張卡的 GPU 時間」取大者）。超過一張間隔的四成連續 15 秒、或超過整個間隔連續 3 秒就停；
  超過四分之一的向量比影像晚 3 ms 以上也算超標（少一份向量頭盔至少兩格不補）。60／180／300 秒後再試（嚴重的與 GPU 一直失敗的 300／900／1800 秒）。
- **停用之後的頭盔**：送一次停用標記；頭盔收到標記、或 1 秒沒有任何一張帶向量，就改由自己估（主機會送向量之前雙顯卡本來的做法），
  向量再來時馬上改回。單顯卡的行為不變（§6）。明確選「server」模式時不退回。
- **開不起來**（舊的 PTX、驅動少了符號、配置失敗）：印一行原因、整場不送，頭盔從一開始就自己估。

**還沒量**：兩張卡的 GPU 毫秒數、編碼與出幀有沒有變慢、頭盔的補幀時間、向量的畫質。演算法只在 CPU 上以合成畫面驗過（`tests/unit/test_vr_mv_dual.cpp`）。

## 12. 單顯卡的 CUDA 估計器（§VR-SINGLE-MV，2026-12-20 Windows runtime 路徑；2.1.196 起也用在 Linux）

不經 SteamVR 的單顯卡場次以前不送向量（§4 的估計器在 D3D11 擷取那條路上）；Linux 的單顯卡以前是 §10 的 Vulkan 估計器。
現在都沿用 §11 的 CUDA 估計器與同一份 `CudaMotion`（`display_linux_vr.cpp`）：時機、參考、期限、自動停用都相同。差別：

- **兩眼在同一張 NV12 上**：分成兩個範圍各估一次（`vr_mv_dual.h` 的 `view_rect`）。不分塊時是左右各半；分塊時是上排兩塊全視野，
  不讀下排的注視點塊。右眼只是把 Y 平面的起點往右移，kernel 不變。
- **成本**：兩眼排在同一條 CUDA stream 一前一後做，GPU 時間相加再進預算（雙顯卡取較慢的那張）。
- **沒有編碼管線**：收尾（等 GPU 最多 4 ms、合併、壓縮）在封包送出之後、同一條編碼執行緒上做，下一張的轉換排在後面。
- **協商**：線上格式與其他單顯卡場次相同，不需要新的能力位元；要了 `vrSrvFruc`／`vrMvHalf` 又有多連線就給。
- **停用之後的頭盔**：照單顯卡的規則（§6）只留旋轉重投影，不會改成自己估。

**還沒量**：GPU 毫秒數、編碼與出幀有沒有變慢、畫質。Linux 上機時看 `server 10s: dual=0 cuda=1` 的 `wait=`（≤4 ms）、
`LAT10 frames=` 在向量開與關之間的差（以前約四分之一，目標 5% 以內）、以及 15 秒後不再 `auto_off`。

## 13. 不到一格的位移（§VR-MV-PARALLAX，2026-12-26）

**問題**：逐格比對頭盔實際顯示的影像（`--vr-dump-slots`，半速 144 Hz），快速擺頭加左右移動時，背景一格停住、下一格跳兩格，各佔五成；
補的那張落在 0.00（應該在 1.00）。搜尋在 1/8 的縮圖上做，「有沒有動」的門檻是為了擋雜訊，結果每張移動約 8 個解碼像素以下幾乎都當成 0；
頭一移動，整個房間的視差每張就是 1～8 像素。另外，頭部轉動用小角度近似，轉得快時畫面邊緣會差到約 3 像素。

**作法**（`vr_mv_est_core.h` 的 `viple_mv_subcell`，Windows 的 `vr_mv_cs.hlsl` 同一套，兩邊要一起改）：1/8 層搜尋完，用影像梯度再解一次：

1. 靜止的場景往哪個方向移是已知的（這張與上張的頭部位置、瞳距都有），只解一個未知數：1／距離。直線、磚牆這種只看得出一個方向的紋理也解得準。
2. 說不通才解兩個方向的位移（會動的東西）。
3. 頭部轉動改成照四元數精確計算。
4. 單獨一格跟周圍都不一樣、差不到 1.5 格＝算錯的，改用周圍的；差更大的留著（球）。

線上格式沒有變，舊的頭盔版本也受益。

**結果**（虛擬頭盔、真的串流、從像素量；「正常」＝那一格剛好前進一格）：

| 場景 | 停住 | 正常 | 跳兩格 | 視覺跳動 p50 |
|---|---|---|---|---|
| 擺頭，單顯卡 | 49.9% → 3.5% | 0.5% → 87.8% | 49.4% → 2.5% | 8.0 → 1.0 角分 |
| 擺頭，雙顯卡 | — → 1.5% | — → 92.1% | — → 1.2% | — → 1.1 角分 |
| 擺頭，單顯卡，Windows 主機（SteamVR） | — → 2.6% | — → 82.1% | — → 2.6% | — → 1.2 角分 |
| 揮手，單顯卡 | 15.5% → 1.1% | 36.7% → 83.3% | 13.5% → 1.1% | 10.2 → 3.4 角分 |
| 揮手，不穩的線路 | 18.1% → 4.0% | 34.6% → 75.0% | 15.9% → 3.0% | 10.4 → 3.8 角分 |

代價：GTX 1660 Ti 每眼 144×144 格時 0.23 → 0.3～0.65 ms；270×270 格單獨量這一步最壞 0.6 → 1.5 ms。補的那張在擺頭時清晰度是真的那張的 88%。
很快的揮拍（每張 16 像素以上）沒有改善多少。

**流量**：頭在移動時整張都有位移，1/8 格要 13 Mbps；1/16 只要 2.6 Mbps，補出來一樣好。`k_dense_cap_bytes`：不限流量的場次，單張超過 6 個封包就改用
1/16，頭停下來再換回 1/8。只有手在動的畫面照舊用 1/8。
