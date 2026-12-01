# 平面串流 server 協力補幀（§FLAT-FRUC-SRV）

> 日期 2026-12-01。起因：VR 的遊戲向量補幀（[`vr_game_motion_vectors.md`](vr_game_motion_vectors.md)）證明「向量在 host 端算、隨幀送、
> 頭盔只做位移」可行；使用者要平面（2D）串流也這樣做，而且 **client 不可以依賴 NVIDIA**（Intel／AMD 內顯也要能跑）。
> 量測數字與比較表在本文第 6 節；遠端驗測步驟在第 8 節。

## 1. 一句話

host 在**編碼之前**用擷取到的原始畫面（還沒壓縮）在 GPU 上做階層式區塊比對，得到每 16×16 像素一格的位移；
用 MED 預測＋Exp-Golomb 壓成約 1～5 Mbps，包成一個 SEI NAL 接在該張影像的位元流尾端；client 在送進解碼器前剝掉、
解碼成向量，補幀時只做「照向量位移＋混合」一個 compute pass——沒有任何比對搜尋，所以內顯也跑得動。

## 2. 為什麼這樣分工

| | 現有 client 端補幀（Generic／NVOF／DirectML／NCNN RIFE） | server 協力 |
|---|---|---|
| 向量來源 | client 用**解碼後**（已壓縮失真）的畫面估 | host 用**原始**畫面估（沒有壓縮雜訊、全解析度） |
| client GPU 工作 | 比對搜尋（Generic）、硬體光流（NVOF，只有 NVIDIA）、神經網路（RIFE，要強 GPU） | 只有位移＋混合 |
| 需要的硬體 | NVOF＝NVIDIA RTX；RIFE＝Tensor Core 等級才跟得上 | 任何 D3D11 GPU |
| 代價 | client GPU 時間、品質受壓縮影響 | 多 1～5 Mbps 頻寬、host 多約 1 ms GPU |

## 3. 向量來源的選擇（量測見第 6.1 節）

候選與結論：

1. **自寫 compute shader 區塊比對（採用）**：`Sunshine/src_assets/windows/assets/shaders/directx/flat_mv_cs.hlsl`。
   任何廠商的 server GPU 都能跑（server 沒有 NVIDIA 也一樣），品質在平移／轉鏡最好、亂流（粒子）時靠 client 的候選選擇退回平均。
2. **編碼器的動態估計**（用 NVENC H.264 編、解碼時匯出 MV 量）：品質比 1 略差（以位元率最佳化為目的的向量不是真運動），
   而且要另開 NVENC 的 ME-only 工作階段、只有 NVIDIA → 不採用。
3. **NVIDIA 硬體光流（NVOFA）**：只有 NVIDIA server 有；離線沒有在 server 角色量到（見第 9 節的已知限制），第一版不做，
   留作「server 是 NVIDIA 時的升級選項」。
4. 遊戲自己提供的向量（palvr 那條）：不是這次的重點。

演算法（每一步都有 torch 版逐步對照：`scripts/benchmark/srvfruc_proto.py`，本機工具）：
- 亮度金字塔：L1＝1/2、L2＝1/4、L3＝1/8（2×2 平均）。
- L3 窮舉 ±16（L3 像素，＝全解析度 ±128 px），5×5 視窗平均絕對差＋位移懲罰；8×8 一組、groupshared 磚。
- L2（6×6 視窗）、L1（8×8 視窗）各細化一次：自己與 8 個鄰格的上一層結果各 ±1（81 個候選）。
- L1 拋物線次像素。
- 3×3 中位數去掉單格雜訊後，併成 16 px（或 32 px）一格、以 1 px 為單位量化。

## 4. 線上格式與相容性

- 能力協商（跟 §FLAT-ML 同一套）：`/serverinfo` 的 `<VipleStreamVR>` 多一個位元 `VIPLE_VR_SERVER_CAP_FLAT_FRUC_SRV = 0x1000`
  （三份 `VipleVr.h` 一致）；client 只在使用者選了「server 協力」、補幀開著、server 宣告支援、不是 VR 時，`/launch`（或 `/resume`）帶
  `flatFrucSrv=1`；server 接受時回 `<VipleStreamFlatFrucSrv>1</VipleStreamFlatFrucSrv>`。
- **只有協商成功的場次**，server 才在 H.264／HEVC 影像尾端接一個 SEI（HEVC suffix SEI 40、H.264 SEI 6，user_data_unregistered，
  UUID 固定）。內容格式見 [`Sunshine/src/flat_mv_wire.h`](/Sunshine/src/flat_mv_wire.h)（client 有一份相同的
  `moonlight-qt/app/streaming/video/flatmvwire.h`）：16 B 標頭（版本、旗標、格大小、量化步距、格數、擷取解析度、位元數）＋位元流。
- 既有封包格式的意義完全不變：附加的 SEI 是影像位元流的一部分，跟影像一起切片、加密、FEC；舊 client 不會要求，所以收不到。
  就算哪天沒剝掉，解碼器也會把 user_data_unregistered SEI 當成無害資料略過。
- AV1 沒有 SEI：server 不附加，client 收不到向量 → 以零向量（＝平均）補幀並在 log 寫明；設定頁說明建議用 HEVC。
- 新 client 連舊 server：server 不宣告能力 → client 不要求 → 補幀照原本的順序退回 Generic（log 一行）。
- 舊 client 連新 server：不會送 `flatFrucSrv` → server 不算、不附加，行為跟以前一樣。

## 5. 實作位置

| 端 | 檔案 | 內容 |
|---|---|---|
| server | `Sunshine/src/platform/windows/flat_fruc_mv.{h,cpp}` | 向量估計（D3D11 compute，在編碼裝置的 context 上）、讀回、編碼、10 秒統計 `[VIPLE-FRUC-SRV] server 10s` |
| server | `display_vram.cpp`、`video.{h,cpp}`、`stream.cpp` | convert 之後跑、編碼之後取、送出時接在位元流尾端 |
| server | `nvhttp.cpp`、`rtsp.{h,cpp}`、`config.{h,cpp}` | 能力位元、`flatFrucSrv` 協商、`sunshine.conf` 的 `flat_fruc_srv`（預設開；只有 client 要求的場次才做事） |
| client | `streaming/video/flatmvstore.{h,cpp}` | 解碼執行緒剝 SEI、解碼、以 rtpTimestamp 為鍵交給繪製端；統計與浮層文字 |
| client | `streaming/video/ffmpeg-renderers/srvfruc.{h,cpp}`、`shaders/d3d11_srvfruc_warp.hlsl` | D3D11 後端：內插（6 候選加權）／外推 |
| client | `d3d11va.cpp` | 後端選擇、每張取向量（檢查幀號連續）、外推時先顯示真幀再顯示外推幀 |
| client | `session.cpp`、`ffmpeg.cpp`、`settings/streamingpreferences.h`、`gui/SettingsView.qml`、`cli/commandlineparser.cpp` | 協商、剝除、浮層、設定頁兩個新選項（`FB_SERVER_ASSIST`＝4、`FB_SERVER_ASSIST_LL`＝5）、CLI `--fruc-backend server|server-ll` |
| 量測 | `cli/frucofflined3d11.{h,cpp}` | `VipleStream.exe fruc-offline d3d11 <seq> <out> <backend> <adapter> [shader_dir] [cell_log2]`：所有 D3D11 後端的離線補幀＋GPU 計時 |

選了「server 協力」時，這一場一律走 Direct3D 11 渲染（Vulkan 渲染器的內建補幀不吃外部向量）。

## 6. 量測

原始數據：`scripts/benchmark/results/round-1201-fruc-srv/`（`summary.json` 逐段數字、`report.md` 表格與讀法）、
`temp/agents/1201/J_compare.md`（給使用者的比較表）。離線序列是 REMNANT 在 host 上 1080p120 HEVC 擷取的
61 張真值 ×7 段；端到端是 `test_fruc_30s.ps1`（120 fps 目標＝server 60 fps＋2x、HEVC 40 Mbps、35 s＋8 s 暖機）。

### 6.1 向量來源的比較（演算法選擇依據）

| 來源 | particles PSNR | pan PSNR | slowpan PSNR | 結論 |
|---|---|---|---|---|
| 自寫金字塔區塊比對（採用；原型 `scripts/benchmark/srvfruc_proto.py`） | 28.6 | 29.4 | 36.7 | 品質最好，任何廠商 GPU 都能跑 |
| NVENC H.264 的動態估計（ME-only） | 27.4 | 28.5 | 34.6 | 向量為壓縮最佳化、不是真運動；且只有 NVIDIA |
| NVIDIA 硬體光流（NVOFA）當 server 來源 | 沒量到 | 沒量到 | 沒量到 | 只有 NVIDIA，第一版不做 |

原型另外量到：向量 3×3 中位數可去掉單格雜訊（particles 29.3 > blend）；16 px 一格與 8 px 幾乎同分，
32 px 慢速平移少約 0.3 dB；編碼用 MED 預測＋Exp-Golomb 後，16 px 約 1.8～4.6 Mbps、32 px 約 0.4～1.4 Mbps。

### 6.2 離線畫質與每幀成本（7 段中位數）

| 方法 | PSNR dB | SSIM | VMAF（補幀幀） | client GPU ms（Intel UHD） | client GPU ms（RTX 3060） | server GPU ms | 向量 kbps @60fps |
|---|---|---|---|---|---|---|---|
| repeat（不補幀） | 25.35 | 0.789 | 43.6 | 0 | 0 | — | 0 |
| blend（前後平均） | 26.52 | 0.821 | 41.3 | 0 | 0 | — | 0 |
| Generic | 26.55 | 0.827 | 40.9 | 4.47 | 0.54 | — | 0 |
| NVOF | 26.96 | 0.883 | 50.7 | — | 16.16 | — | 0 |
| 本功能（內插） | 27.89 | 0.893 | 51.5 | **3.15** | **0.20** | 2.5（RTX）／71.3（Intel） | 2311 |
| 本功能（外推 srvll） | 26.02 | 0.866 | 46.5 | 1.26 | 0.10 | 同上 | 2311 |

逐段 VMAF 與端到端表格在 `round-1201-fruc-srv/report.md`。重點：
- 內插在平移／轉鏡／捲動文字大幅勝過 Generic 與 blend（pan 51.5 對 34.4、text 52.6 對 0.0），
  particles 與慢平移跟 NVOF 同級；甩鏡頭（flick 40.1）與快平移（fastpan 31.4）比不補幀差（47.0／32.7）。
- **client 端的成本與 GPU 廠牌無關**：同一組向量在 Intel UHD 3.15 ms、RTX 3060 0.20 ms；
  沒有任何 NVIDIA API（D3D11 compute 而已）。
- server 的成本與 GPU 強相關：離線 harness 在 RTX 3060 量到 2.5 ms／幀（含等 GPU），host 端 log 的
  `server 10s ... gpu_ms` 是 0.52 ms（非同步 dispatch 計時）；Intel UHD 71 ms／幀 → **host 必須有獨立 GPU**。

### 6.3 端到端（host 跑 REMNANT）

| client | 設定 | FPS | frame p95 ms | dropped% | host p50 ms | decode p50 | render p50/p95 ms | FRUC ME/WARP ms | 向量 kbps |
|---|---|---|---|---|---|---|---|---|---|
| Intel UHD | off | 120.05 | 9.37 | 0 | 3.72 | 0.58 | 0.81/1.46 | — | — |
| Intel UHD | Generic | 120.03 | 17.49 | 0 | 3.88 | 0.63 | 1.27/2.26 | 0.63/4.32 | — |
| Intel UHD | 本功能 | 120.11 | 17.34 | 0 | 4.86 | 0.95 | 0.89/1.71 | 0.00/4.62 | 3024（600/600） |
| Intel UHD | 本功能・低延遲 | 120.03 | 17.34 | 0 | 4.86 | 0.95 | 0.97/1.77 | 0.00/1.57 | 3144（600/600） |
| RTX 3060 | NVOF | 118.95 | 17.69 | 0 | 4.04 | 0.45 | 14.65/16.82 | — | — |
| RTX 3060 | 本功能 | 60.02 recv | （該場 PresentMon 停頓，不採信） | 0 | 4.78 | 0.94 | 0.86/1.64 | 0.00/0.18 | 3638（601/601） |

- 120 fps 目標的 frame p95 被呈現節拍主導（≈17.3 ms），方案差異要看 host p50、decode、render。
- 本功能的 host p50 比 Generic 多約 1 ms（向量計算與編碼重疊後剩下的）、decode 多約 0.3 ms（剝 SEI）。
- 向量每 10 秒統計：`[VIPLE-FRUC-SRV] client 10s: vectors=.../... kbps=... interp_used=... gpu_ms=...`
  （overlay 同步顯示）；實測 kbps 依內容 1.1～3.6 Mbps、client GPU 1.65～3.05 ms。

### 6.4 頻寬

逐段 60 fps 換算 1.9～4.7 Mbps（中位數 2.3），佔 40 Mbps 影像約 6%；只在協商成功的場次送出。
32 px 網格可降到約 0.7 Mbps，代價是慢速平移約 −0.3 dB（原型量測）。

### 6.5 與原本方案的取捨（量測結論）

- 非 NVIDIA client：本功能在畫質與 GPU 成本都贏 Generic（VMAF 51.5 對 40.9、3.15 對 4.47 ms）。
- NVIDIA client：NVOF 在慢～中速略好（pan 55.3 對 51.5），但每幀 16 ms 且快甩常缺向量；
  本功能 0.20 ms、缺向量時退回重複前一張。
- 代價是 host GPU 與 2.3 Mbps，且快甩／粒子場景會比不補幀差。

## 7. 弱點

1. **host 要有獨立 GPU**（實測 RTX 3060 2.5 ms／幀、Intel UHD 71 ms／幀）。目前不會自動偵測 server GPU
   太慢就停用，只看使用者設定；Intel host 開了會拖垮整場。
2. **快甩／大量新內容比不補幀差**（flick VMAF 40.1 < repeat 47.0）。沒有整張的「信心不足就重複」判斷。
3. **+1.9～4.7 Mbps** 向量頻寬；上傳吃緊的網路會有感。
4. **AV1 沒有 SEI**：不送向量，client 以平均補幀並在 log 寫明（建議 HEVC）。
5. **Linux／Android client 沒有後端**；**Linux server 沒有實作**（能力位元只在 Windows 宣告）。
6. **沒有主觀體感資料**（沒有人眼評分、沒有玻璃到玻璃延遲）；只有客觀指標與分段量測。
7. 外推（低延遲）在遮擋邊緣／轉場會破；`srvll` 的 VMAF 46.5 明顯低於內插 51.5。
8. 「server 端開著對沒協商的 client 零成本」是設計與 log 驗證（沒有 dispatch、沒有附加 SEI），
   尚未做長時間待機的功耗量測。

## 8. 遠端驗測步驟

前置：host 已部署 `VipleStream-Server-2.0.379`、開發機 client 已部署 `2.0.379`；host 必須有獨立 GPU。

1. **切模式**：client 開串流 → 設定（齒輪）→「Frame interpolation (FRUC)」打勾 → 展開「進階設定」→
   「補幀方式」選 **Server-assisted (host computes motion; light on any GPU)**，或
   **Server-assisted, low latency (extrapolate; no added delay)**。選了之後這一場會自動改用 Direct3D 11 渲染
   （Vulkan 渲染器的內建補幀不吃外部向量）。
2. **看 overlay**：串流中按 overlay 快捷鍵（預設 `Ctrl+Alt+Shift+F`，或設定頁的顯示統計）→ 找 `FRUC` 那一行：
   - 方案名稱應顯示 server 協力；`FRUC` 後面的 ms 是本幀補幀成本（Intel 內顯約 1～4 ms、NVIDIA <1 ms）。
   - 向量狀態：`vec` 每 10 秒的 `recv/total`（正常 100%）。
3. **看 log**（client）：
   - `[VIPLE-FRUC-SRV] server-assisted interpolation selected ...`＝已選；
   - `[VIPLE-FRUC-SRV] client 10s: ... kbps=... vec=...`＝正在收向量；
   - `... not available ... the client interpolates on its own`＝主機不支援（自動退回，屬正常）。
4. **看 log（host）**：`ssh <user>@<host>` 後
   `Select-String -Path 'C:\Program Files\VipleStream-Server\config\sunshine.log' -Pattern 'VIPLE-FRUC-SRV'`
   → 應有 `this session computes motion vectors on the server` 與每 10 秒的 `server 10s: frames=... kbps=... gpu_ms=...`。
5. **A/B**：同一場把補幀方式切回 Generic（或 NVOF）各跑 30 秒，比 overlay 的 `FRUC` ms 與畫面
   （快甩、平移、捲動文字）。要更客觀可跑 `scripts\benchmark\test_fruc_30s.ps1 -HostAddr <host> -Configs "off,generic_b,nvof,srv,srvll"`。
6. **收 log 給我看**：client log 整個檔案＋host `sunshine.log` 中 `[VIPLE-FRUC-SRV]`、`[VIPLE-2D-PERF]` 的行。
7. **退回原本**：設定頁改回 Generic 即可；server 端 `sunshine.conf` 的 `flat_fruc_srv` 關掉（預設開）就完全不算向量。

## 9. 已知限制與下一步

- Linux（Vulkan／VAAPI 渲染）與 Android client 還沒有 server 協力後端：線上格式（`flatmvwire.h`）與 `flatmvstore` 都是可攜 C++，
  下一步是把 `d3d11_srvfruc_warp.hlsl` 移植成 Vulkan compute（VkFruc 的 warp 階段已有同型的取樣）與 GLES（Android）。
- Linux server 沒有實作（擷取路徑不是 D3D11）；能力位元只在 Windows 宣告。
- AV1 不送向量（沒有 SEI；要改用 OBU metadata）。
