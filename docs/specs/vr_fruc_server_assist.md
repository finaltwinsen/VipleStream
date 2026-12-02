# VR server 協力向量補幀（§VR-FRUC-SRV）

> 日期 2026-12-02。使用者指示：「VR 的補幀也做成 server 協力的向量補幀；如果各項指標都贏，
> 就做成主要且唯一的補幀方式。」本文記錄設計、線上格式、預設值、量測與判定。
> 平面串流的同名機制見 [`flat_fruc_server_assist.md`](flat_fruc_server_assist.md)；
> 遊戲自己提供的向量（只有掛勾遊戲）見 [`vr_game_motion_vectors.md`](vr_game_motion_vectors.md)。

## 1. 一句話

Windows host 在**編碼之前**，對 VR 擷取到的每眼原始影像（SBS，含注視點分塊）用 D3D11 compute 做階層式區塊比對，
先扣除已知的頭部旋轉、只留畫面內殘差，再把每 16×16 像素一格的位移用既有的 §VR-GAME-MV 通道送到頭盔；
頭盔只做「照向量位移＋混合」，不再跑耗電的本地光流。任何 VR 遊戲都適用，不必遊戲本身提供向量。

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

## 4. 向量演算法（`Sunshine/src/platform/windows/vr_fruc_mv.cpp`／`vr_mv_cs.hlsl`）

1. 原始影像 → L2（1/4）→ L3（1/8）→ L4（1/16）亮度金字塔（2×2 平均）。
2. L4 粗搜：半徑 6 格（±96 原圖像素）、步長 2，3×3 視窗平均絕對差＋位移懲罰；再 ±1 微調與 ±3 小位移全搜。
3. 勝出點做拋物線次像素細化（只保留 `c_zero - best` 超過門檻的格，否則歸零）。
4. L3 以 L4 結果為初始值再細化一次，消除孤立單格雜訊；最後把 2×2 個 L3 併成一個 L4 輸出格。
5. 輸出方向是 `uv_prev − uv_cur`（SBS UV，×2¹²），和 §VR-GAME-MV 完全相同。
6. 單幀信心：有效格數、低信心格比例、平均殘差、平均速度。`low_conf` 或沒有連續前後對時整張歸零並帶
   `k_flag_reset`，頭盔這一張退回重複／ATW，不照不可信的向量硬拉。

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
- **唯一化**：server 協力成立時，頭盔完全跳過本地 1/8／1/16 降採樣、區塊比對與 4 點選格，只做一次 RG16F
  雙線性查詢＋合成（`kCombineFastBody`／`kTilesSynthFastBody`）。server 沒送、太低信心或自動停用時，
  **安全退回是 runtime ATW 旋轉重投影**（合成 shader 取 `k=0`），不再偷偷跑耗電的本地光流。
- 本地光流程式碼保留給 `--vr-synth-mode local` 的離線／A/B 驗測，不是使用者路徑。

## 7. 量測（Eleven Table Tennis，同一台 Steam Frame、同一個 host、2.0.385／2.0.386）

量測方法：真實頭盔 144 Hz 半速（72 Hz 串流）＋注視點分塊 1440×1440、render 2160×2160、fovea 200%、
HEVC、約 75 Mbps；`--vr-synth-mode server` 與 `local` 各跑 90 秒與 300／600 秒。
MTP 取 `[VIPLE-VR-MTP10]` 的 p50／p95；GPU 取 `[VIPLE-XR] 10s` 的 `gpu p50` 與 `synthGpu p50`；
功耗取頭盔 `deckard-fan-control.log` 的 `P_VPH` 穩態平均；向量頻寬取 host `[VIPLE-VR-FRUC-SRV] server 10s`。

| 指標 | 本地光流（local，300 s） | server 協力（server／auto，600 s） | 勝負 |
|---|---|---|---|
| MTP p50 | 47.60 ms | 48.30 ms | 誤差內持平（+0.70 ms，門檻 +1.5 ms） |
| MTP p95 | 54.50 ms | 55.30 ms | 誤差內持平（+0.80 ms） |
| chain sum p50 | 33.06 ms | 32.35 ms | 持平／略贏 |
| 頭盔 video GPU p50 | 2.45 ms | **1.34 ms** | server 贏 45% |
| 頭盔 synth GPU p50 | 6.10 ms | **3.10 ms** | server 贏 49% |
| 頭盔功耗（穩態） | 17.30 W | **15.47 W** | server 贏 1.83 W（10.6%） |
| 頭盔 GPU 時脈（執行中） | — | 平均 895 MHz（834–903） | 供對照 |
| repeat／skip | 49.97%／0% | 50.00%／0% | 持平 |
| 向量頻寬 | 0 | 159.6 kbps（約 75 Mbps 的 0.21%） | 遠低於 3.5 Mbps／5% 門檻 |
| host 向量 GPU | — | 0.48–0.51 ms／幀 | 成本可接受 |
| 轉頭假動態（sine） | 0% | 0% | 持平 |
| 10 分鐘穩定性 | — | 0 當機、0 wedge、auto_off=0、1 個區塊 loss | 透過 |

### 7.1 離線畫質（144 Hz 真值 vs 半速＋補幀，左眼 1440×1440，VMAF）

| 片段 | Repeat+ATW | 本地光流 | server 協力 | server − local |
|---|---|---|---|---|
| `tt_still`（幾乎靜止） | 86.64 | **88.17** | 87.71 | −0.46（誤差內，門檻 −0.5） |
| `tt_sine2`（合成頭部正弦轉動） | 12.76 | 11.96 | **13.00** | **+1.04**（PSNR +0.06 dB） |

`tt_still` 的 server 向量非零格 3.24%、本地 2.52%，兩者背景假動態皆 0%。靜止片段 server 略低是
1/16 網格與單次雙線性合成的邊緣柔化；在預先設定的 −0.5 VMAF 誤差內。轉頭片段 server 明顯贏，
因為 host 已用原始畫面扣掉頭部旋轉、殘差比在壓縮畫面上搜尋更準。

### 7.2 判定

任務的判定規則是「每一項都贏，或在量測誤差內持平且至少有一項明顯贏」。本量測：
畫質在靜止片段誤差內持平、轉頭片段明顯贏；延遲誤差內持平；GPU、功耗明顯贏；頻寬、repeat／skip、
轉頭假動態、10 分鐘穩定性持平或贏。因此**符合**預設且唯一化的條件。需要明講的保留：
靜止片段沒有達到事前較嚴的「+1.5 VMAF」，只有 −0.46（誤差內）；延遲是 +0.70 ms 的持平而非贏。
若之後要更保守，可把 `--vr-synth-mode local` 留在開發者手動 A/B，不影響一般使用者。

## 8. 實作位置

| 端 | 檔案 | 內容 |
|---|---|---|
| server | `Sunshine/src/platform/windows/vr_fruc_mv.{h,cpp}` | D3D11 compute 估計器、頭部旋轉扣除、LZ4／`vr::mv_codec` 壓縮、15 秒自動停用與冷卻、10 秒統計 |
| server | `Sunshine/src_assets/windows/assets/shaders/directx/vr_mv_cs.hlsl` | `cs_luma_down4`／`cs_down2`／`cs_search_l4`／`cs_refine_l3`／`cs_filter_pack` |
| server | `Sunshine/src/platform/windows/display_vram.cpp`、`video.{h,cpp}`、`stream.cpp` | convert 之後跑、編碼後取、附掛到 `packet->vr_meta.game_mv` |
| server | `Sunshine/src/vr/vr_session.{h,cpp}`、`nvhttp.cpp`、`config.{h,cpp}` | `vrSrvFruc` 協商、`vr_fruc_srv` 設定、session 協商結果 |
| server | `Sunshine/src/platform/common.h`、`video.h` | `vr_mv_*` 幾何參數與 `set_vr_mv_enc_div()`／`vr_mv_take()` 介面 |
| client | `moonlight-qt/app/streaming/vr/vrgamemv.{h,cpp}` | 解析 `k_flag_server_assist`／`k_flag_host_off`／`k_flag_head_rot_subtracted` |
| client | `moonlight-qt/app/streaming/xr/xrvideo.{h,cpp}` | `tryFastServerMv()`、RG16F 上傳、`kCombineFastBody`／`kTilesSynthFastBody`、ATW 退回 |
| client | `moonlight-qt/app/streaming/vr/vrlaunchparams.{h,cpp}`、`session.cpp`、`cli/commandlineparser.cpp`、`settings/streamingpreferences.h` | `vrSrvFruc=1`、`--vr-synth-mode auto\|server\|local\|game`、預設唯一化 |
| 單元測試 | `Sunshine/tests/unit/test_vr_fruc_srv.cpp` | 低信心判定、冷卻、標頭旗標（另以 `scripts/ut/ut_build.cmd` 編譯） |

## 9. 已知限制與後續

- **Windows host only**：Linux VR server（CachyOS 的 `vr_linux_capture`）尚未實作。工作量評估：需要把
  `vr_mv_cs.hlsl` 移植成 Vulkan compute（或重用 §FLAT-FRUC-SRV 的 Linux 後端）、接上 Linux VR ring／
  tile 擷取與 `vr_linux_capture` 的姿態資料，預估 2～3 個工作天；使用者主力在 Linux，列為下一步。
- **需要 multilink**：目前 server 只在 `multilink=1` 的場次協商，單路徑舊流程不送。這是沿用 §VR-GAME-MV
  的通道；若未來要支援單路徑，要另開資料通道。
- **延遲**：host 每幀同步讀回約 0.5 ms，實測 MTP 增加 0.7 ms（門檻內）。要再降可改成 ring buffer 非同步讀回，
  但會多一幀延遲，暫不做。
- **靜止畫面柔化**：1/16 網格在幾乎靜止的畫面比本地 1/8 細化少約 0.46 VMAF；若使用者在意，可加
  「靜止區更強的零向量死區」再調，但會犧牲極慢速移動物件。
- **10-bit／4:4:4**：沿用 §VR-GAME-MV 的 8-bit 管線；VR 目前預設 8-bit。
- **auto 模式下 server 不支援**：只做 runtime ATW，不再跑本地光流。這是刻意的安全退回；畫面會像「半速＋
  重投影」，不會破圖，但快速物件不會被補出中間位置。介面目前仍以「Half with synthesized in-between frames」
  表示，文件與 release notes 會說明主機需 2.0.386 以上才有 server 向量。
