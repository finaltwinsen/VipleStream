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
7. **NVENC 並行管線（R2）**：`d3d_base_encode_device::convert()` 只執行色彩轉換、`Flush()` 並呼叫 `vr_mv.stage()` 暫存 SRV 與姿態（不立即 compute／readback）；`nvenc_base::encode_frame()` 在 `nvEncEncodePicture` 非同步送出硬體編碼後、進入 `wait_for_async_event`／`nvEncLockBitstream` 之前，透過 `on_submitted` 回呼呼叫 `vr_mv_run_staged()`（`dispatch_staged()` 派發 D3D11 compute Pass 1..5 與 staging copy 並 `Flush()`，接著 `finish_staged()` 讀回並 LZ4 壓縮），與獨立的 NVENC 硬體編碼重疊執行，**不增加 1 幀延遲**。`video.cpp` 持有 `active_img` 至 `encode()` 返回，確保並行期間 `capture_texture` 不會被覆寫；D3D11 timestamp 查詢（3-slot ring）另行觀測純 GPU compute 耗時（`gpu_q_avg`）。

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
| server | `Sunshine/src/nvenc/nvenc_base.{h,cpp}`、`Sunshine/src/platform/common.h`、`Sunshine/src/platform/windows/display_vram.cpp`、`Sunshine/src/video.{h,cpp}`、`stream.cpp` | `convert()` 後 `Flush()`＋`stage()`、`nvEncEncodePicture` 送出後透過 `on_submitted` 並行執行 `vr_mv_run_staged()`、持圖 `active_img` 至編碼完成、編碼後取向量附掛到 `packet->vr_meta.game_mv` |
| server | `Sunshine/src/vr/vr_session.{h,cpp}`、`nvhttp.cpp`、`config.{h,cpp}` | `vrSrvFruc` 協商、`vr_fruc_srv` 設定、session 協商結果 |
| server | `Sunshine/src/platform/common.h`、`video.h` | `vr_mv_*` 幾何參數與 `set_vr_mv_enc_div()`／`vr_mv_take()` 介面 |
| client | `moonlight-qt/app/streaming/vr/vrgamemv.{h,cpp}` | 解析 `k_flag_server_assist`／`k_flag_host_off`／`k_flag_head_rot_subtracted` |
| client | `moonlight-qt/app/streaming/xr/xrvideo.{h,cpp}` | `tryFastServerMv()`、RG16F 上傳（含零向量快速路徑）、`kCombineFastBody`／`kTilesSynthFastHead` 無深度 4-tap RG16F 前景選格、ATW 退回 |
| client | `moonlight-qt/app/streaming/vr/vrlaunchparams.{h,cpp}`、`session.cpp`、`cli/commandlineparser.cpp`、`settings/streamingpreferences.h` | `vrSrvFruc=1`、`--vr-synth-mode auto\|server\|local\|game`、預設唯一化 |
| 單元測試 | `Sunshine/tests/unit/test_vr_fruc_srv.cpp` | 低信心判定（含 1/8 網格）、冷卻、標頭旗標（含 1/8 codec round-trip） |

## 9. 已知限制與後續

- **Windows host only**：Linux VR server（CachyOS 的 `vr_linux_capture`）尚未實作。工作量評估：需要把
  `vr_mv_cs.hlsl` 移植成 Vulkan compute（或重用 §FLAT-FRUC-SRV 的 Linux 後端）、接上 Linux VR ring／
  tile 擷取與 `vr_linux_capture` 的姿態資料，預估 2～3 個工作天；使用者主力在 Linux，列為下一步。
- **需要 multilink**：目前 server 只在 `multilink=1` 的場次協商，單路徑舊流程不送。這是沿用 §VR-GAME-MV
  的通道；若未來要支援單路徑，要另開資料通道。
- **R2 真頭盔 GPU 時脈未採樣**：300 秒穩態測試期間 sysfs 時脈路徑未成功讀到數值（90s／300s 功耗、GPU 毫秒數、MTP 與頻寬皆已實測取得）。
- **10-bit／4:4:4**：沿用 §VR-GAME-MV 的 8-bit 管線；VR 目前預設 8-bit。
- **auto 模式下 server 不支援**：只做 runtime ATW，不再跑本地光流。這是刻意的安全退回；畫面會像「半速＋
  重投影」，不會破圖，但快速物件不會被補出中間位置。介面目前仍以「Half with synthesized in-between frames」
  表示，文件與 release notes 會說明主機需 2.0.386 以上才有 server 向量。
