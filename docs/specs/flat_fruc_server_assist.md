# 平面串流 server 協力補幀（§FLAT-FRUC-SRV）

> 日期 2026-12-01。起因：VR 的遊戲向量補幀（[`vr_game_motion_vectors.md`](vr_game_motion_vectors.md)）證明「向量在 host 端算、隨幀送、
> 頭盔只做位移」可行；使用者要平面（2D）串流也這樣做，而且 **client 不可以依賴 NVIDIA**（Intel／AMD 內顯也要能跑）。
> 量測數字與比較表在本文第 6 節；遠端驗測步驟在第 8 節。

## 1. 一句話

host 在**編碼之前**用擷取到的原始畫面（還沒壓縮）在 GPU 上做階層式區塊比對，得到每 16×16 像素一格的位移；
用 MED 預測＋Exp-Golomb 壓成約 1～5 Mbps，包成 SEI NAL（H.264／HEVC）或 `OBU_PADDING`（AV1）接在該張影像的位元流尾端；
client 在送進解碼器前剝掉、解碼成向量，補幀時只做「照向量位移＋混合」一個 compute pass——沒有任何比對搜尋，所以內顯也跑得動。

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
  `flatFrucSrv=1`（2.0.380 起另附可選 `flatFrucSrvCodec=<0|1|2|3>`）；server 接受時回 `<VipleStreamFlatFrucSrv>1</VipleStreamFlatFrucSrv>`，
  若不提供則可附加可選欄位 `<VipleStreamFlatFrucSrvReason>`（`disabled`／`codec`／`capture`／`vr`／`platform`；舊 client 自動忽略，不改既有欄位意義）。
- **只有協商成功的場次**，server 才在影像尾端接向量資料（內容格式見 [`Sunshine/src/flat_mv_wire.h`](/Sunshine/src/flat_mv_wire.h)／`moonlight-qt/app/streaming/video/flatmvwire.h`：16 B 標頭＋位元流）：
  - 標頭 `src_w×src_h`（與 `grid_w×grid_h`）在 §FLAT-MV-LAYOUT 起代表**轉正並補上黑邊零向量格之後**的來源尺寸，對齊整張編碼影像（`flat_mv_layout.h`）：螢幕有旋轉時先轉正（並改用 `網格 × cell` 的完整範圍），等比置中留黑邊時在兩側各補 `round(off / cell)` 格零向量並把 `src_w/src_h` 加上 `2·pad·cell`。client 不需修改，一律把標頭 `src_w×src_h` 當成鋪滿整張編碼影像換算。
  - H.264／HEVC：包成一個 SEI NAL（HEVC suffix SEI 40、H.264 SEI 6，user_data_unregistered，固定 16 B UUID `k_uuid`）。
  - AV1（2.0.380 起）：包成一個 **`OBU_PADDING`（`obu_type=15`，header `0x7A`，`obu_has_size_field=1`，不含 extension）**，酬載為 `k_uuid` (16 B)＋header＋位元流。
    選 `OBU_PADDING` 而非 `OBU_METADATA` 的理由：AV1 Spec §5.3.1/§5.7 明定所有合規解碼器對 `OBU_PADDING` 必須依 `obu_size` 直接跳過，
    不產生 `AVFrame` side_data、不觸發未知 metadata 警示；對 D3D11VA、dav1d、NVDEC、AMF、QSV 最安全。server 附加前會先走訪原始 OBU 鏈結，若最後一個 OBU 罕見缺少 `obu_has_size_field` 則自動補寫長度，畸形 AU 則放棄附加。
- **編碼選擇原則**：協力補幀不影響使用者的編碼選擇；「自動」時維持 **AV1 優先**（雙方支援且 client 可硬解時），H.264／HEVC／AV1 三種編碼皆支援協力向量。
- **無向量 2 秒自動退回**：若協商成功後連續 2 秒（且至少 10 幀）仍未收到任何向量，或 server 明確回傳不可用原因，client 自動熱切換為 `GenericFRUC` 並在資訊頁與 `[VIPLE-FRUC-SRV]` log 顯示原因（不支援／已停用／編碼或擷取不支援／超過 2 秒未送出向量）。
- 既有封包格式的意義完全不變：附加單位跟影像一起切片、加密、FEC；舊 client 不會要求，所以收不到。就算不剝除（例如舊 client 2.0.379 連新 server 2.0.380 的 AV1 場次），D3D11VA 硬解與 `libdav1d` 軟解皆可安全跳過不報錯。
- 新 client 連舊 server：若未宣告能力 → 直接退回 Generic；若宣告支援但連 AV1 舊 server（不送 AV1 向量）→ 2 秒後自動切換 Generic 並於資訊頁提示「主機超過 2 秒未送出向量」。
- 舊 client 連新 server：不會送 `flatFrucSrv` → server 不算、不附加，行為跟以前一樣；若舊 client（2.0.379）要求 `flatFrucSrv=1` 並走 AV1，D3D11VA 與 `libdav1d` 不剝 `OBU_PADDING` 亦不報錯。

### 4.1 預設值與自動停用（2.0.383 起）

- 新安裝／沒存過補幀方式的 client：`frucBackend` 預設 **`FB_SERVER_ASSIST`（主機協力、內插）**，Windows 與 Linux 相同。
  舊設定用 `defaultver` 遷移：值仍是舊預設 `FB_GENERIC`（0）的改成 4；手動選過 1～5 的其他方式保留。
  （舊版無法區分「沒設過」與「手動選 Generic」，這是取捨；已寫在 `streamingpreferences.cpp`。）
- **host 太慢會自己停用**：主機每幀量「向量工作成本＝同步等待／讀回＋GPU 計算」與實際出幀間隔，超過門檻連續 15 秒
  就停止算向量，並在每張影像帶 `k_flag_host_off`＋8 B `status_t`（gpu/cpu/budget ms、load%、原因）。
  client 收到後在同一個繪製執行緒內平順換回 Generic，不中斷串流；主機 60／180／300 秒後再試，穩定 60 秒才重置退避。
- **client 端體驗判斷**：連續兩個 10 秒窗口出現「真實出幀間隔 p95 > 目標 1.5 倍、而且收到的幀是準時的（本機跟不上）」或「補幀 GPU p95 > 輸出每幀預算 60%」
  或「向量可用率 < 60%」才停用，同樣 60／180／300 秒後再試。門檻理由：一般的 120 fps 輸出 p95 約 17～18 ms
  （目標 16.7 ms）不能誤判；Intel UHD 實測補幀 3.15 ms／8.33 ms＝38%，留到 60% 才擋掉真正跟不上的機器。
  收到的幀本來就慢（內容只有 20～24 fps、主機或網路慢）只記 log、不停用（2.1.164）：改用一般補幀不會讓幀變多，還會從三倍變兩倍。
- **單幀信心**：主機用 L1 殘差（cs_refine 的 cost）＋殘差過高的格數比例判斷。`low_cell_ratio ≥ 35%`（新內容／遮擋／轉場）
  或 `mean_resid ≥ 0.06 且 mean_speed ≥ 3 px`（粒子、破圖邊緣）時帶 `k_flag_low_confidence`；client 對這一張
  重複上一張（外推時重複這一張）而不是照向量位移。門檻由離線 7 段調校（§6.7）。

## 5. 實作位置

| 端 | 檔案 | 內容 |
|---|---|---|
| server | `Sunshine/src/platform/windows/flat_fruc_mv.{h,cpp}`、`flat_mv_cs.hlsl` | 向量估計（D3D11 compute，在編碼裝置的 context 上）、讀回、編碼、10 秒統計 `[VIPLE-FRUC-SRV] server 10s`。`cs_pack` 綁 L1 亮度，3×3 中位數之後做鄰格重評分（§6.9） |
| server | `display_vram.cpp`、`video.{h,cpp}`、`stream.cpp` | convert 之後跑、編碼之後取、送出時接在位元流尾端 |
| server | `nvhttp.cpp`、`rtsp.{h,cpp}`、`config.{h,cpp}` | 能力位元、`flatFrucSrv` 協商、`sunshine.conf` 的 `flat_fruc_srv`（預設開；只有 client 要求的場次才做事） |
| server | `platform/linux/flat_fruc_mv_vk.{h,cpp}`、`src_assets/linux/assets/shaders/vulkan/flat_mv_*.comp` | **Linux server（2.0.395）** 自己的 Vulkan 1.1 compute 裝置（不綁 NVIDIA）。六段 GLSL 對齊 `flat_mv_cs.hlsl`（L4 起、16 或 32 px、`flat_mv_wire` v1）。`flat_mv_pack.comp` 另綁 L1，與 Windows 一樣在中位數之後重評分（§6.9；CachyOS 已安裝的 2.0.395 二進位還沒含這段）。優先把擷取 dmabuf 匯入後取樣；匯入失敗或沒有 fd 時，把 BGRA CPU 像素上傳（`path=dmabuf`／`path=upload`）。submit 與編碼重疊，`take()` 等 fence。沒有 Vulkan 裝置就不宣告能力位元 |
| server | `platform/linux/portalgrab.cpp`、`video.cpp` | 沒編 `SUNSHINE_BUILD_CUDA` 時 portal 不優先要 DMA-BUF（軟體 sws 只讀 `img->data`，空指標會讓整路沒有畫面）。DMA-BUF 若已被 `MAP_BUFFERS` 對到可讀位址，另留一份 CPU 複本，fd 仍給 Vulkan。軟體編碼裝置換掉原本的 encode device 時，要複製 `flat_mv_*`，否則協商成功但 `codec` 仍是 −1、向量不算 |
| client | `streaming/video/flatmvstore.{h,cpp}` | 解碼執行緒剝 SEI、解碼、以 rtpTimestamp 為鍵交給繪製端；統計與浮層文字 |
| client | `streaming/video/ffmpeg-renderers/srvfruc.{h,cpp}`、`srvwarp_layout.h`、`shaders/d3d11_srvfruc_warp.hlsl` | D3D11 後端：內插（6 候選加權）／外推。視窗比例跟串流不同時補幀貼圖含黑邊，向量、網格原點與取樣範圍以影片的矩形換算（測試 `moonlight-qt/tests/srvfruc_warp`、`tests/fruc_rules`） |
| client | `d3d11va.cpp` | 後端選擇、每張取向量（檢查幀號連續）、外推時先顯示真幀再顯示外推幀 |
| client | `streaming/video/ffmpeg-renderers/vkfruc.{h,cpp}` | **Linux（2.0.382；2.0.384 修硬解）** Vulkan 1.1 compute 後端：`kVkFrucSrvWarpShaderGlsl`（1:1 移植 D3D11 HLSL）、8-bit 上傳、內插與外推、`[VIPLE-FRUC-SRV] client 10s` 統計；2.0.384 起優先走 FFmpeg Vulkan 硬解，失敗才退回 CPU 上傳 |
| client | `streaming/video/ffmpeg.cpp`、`session.cpp` | **Linux（2.0.382；2.0.384 修硬解）** 路由到 VkFrucRenderer；server 協力優先 Vulkan 硬解，失敗才退回 CPU＋8-bit 上傳（2.0.382 的 QueueSubmit2 空指標已修）；無向量／主機不支援時退回 Generic 並寫原因 |
| client | `session.cpp`、`ffmpeg.cpp`、`settings/streamingpreferences.h`、`gui/SettingsView.qml`、`cli/commandlineparser.cpp` | 協商、剝除、浮層、設定頁兩個新選項（`FB_SERVER_ASSIST`＝4、`FB_SERVER_ASSIST_LL`＝5）、CLI `--fruc-backend server|server-ll` |
| 量測 | `cli/frucofflined3d11.{h,cpp}` | `VipleStream.exe fruc-offline d3d11 <seq> <out> <backend> <adapter> [shader_dir] [cell_log2]`：所有 D3D11 後端的離線補幀＋GPU 計時 |

選了「server 協力」時：Windows 這一場一律走 Direct3D 11 渲染；Linux 走 Vulkan compute（`VkFrucRenderer`），
2.0.384 起優先使用 FFmpeg Vulkan 硬解（失敗才退回 CPU 解碼＋8-bit 上傳），不依賴 NVOF／CUDA 等 NVIDIA 專屬功能。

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
- **AV1 `OBU_PADDING` 實測（2.0.380，2026-12-02，host RTX 5060 Ti → client Intel UHD `0x8086`，1080p120 目標／host 60 fps 桌面動態視窗 1480×860）**：
  - `--video-codec auto` 自動選到 AV1 HW，強制 AV1 連測 36 秒三段：`vectors=1806/1806 (100%)`、`decode_err=0`、`netDrop=0`；
  - 向量頻寬：`668～680 kbps`（host log `676 kbps`、`1406 bytes/frame`、`gpu_ms=0.517`）；
  - client 每幀 FRUC GPU（Intel UHD）：`2.12～3.54 ms`（平均 `2.72 ms`；`server-ll` 外推 `1.56 ms`）；`decode p50` `1.43～1.53 ms`（同環境 HEVC `1.42 ms`、H.264 `1.05 ms`），`render p50` `1.92～2.24 ms`。
  - 相容測試：舊 client `2.0.379` 連新 server `2.0.380`（AV1 帶 `OBU_PADDING` 不剝除）D3D11VA 硬解與 `libdav1d` 軟解皆正常出圖零錯；新 client `2.0.380` 連舊 server `2.0.379`（AV1 無向量）於 `2011 ms` 自動切換成 `GenericFRUC` 並於資訊頁顯示原因；`flat_fruc_srv=disabled` 時立即退回 `GenericFRUC` 並顯示原因。

### 6.4 頻寬

逐段 60 fps 換算 1.9～4.7 Mbps（中位數 2.3），佔 40 Mbps 影像約 6%；只在協商成功的場次送出。
32 px 網格可降到約 0.7 Mbps，代價是慢速平移約 −0.3 dB（原型量測）。

### 6.5 與原本方案的取捨（量測結論）

- 非 NVIDIA client：本功能在畫質與 GPU 成本都贏 Generic（VMAF 51.5 對 40.9、3.15 對 4.47 ms）。
- NVIDIA client：NVOF 在慢～中速略好（pan 55.3 對 51.5），但每幀 16 ms 且快甩常缺向量；
  本功能 0.20 ms、缺向量時退回重複前一張。
- 代價是 host GPU 與 2.3 Mbps，且快甩／粒子場景會比不補幀差。

### 6.6 Linux client 實測（2.0.382 CPU 解碼；2.0.384 硬解，2026-12-02）

環境：CachyOS 桌機、NVIDIA GTX 1660 Ti（driver 620.73.04）、client 1920x1080、host 60 fps→client 2x 120 fps、
Windows host（RTX 獨立 GPU）跑 Remnant: From the Ashes；畫面動態時量測。2.0.382 的 Linux 後端固定
CPU 解碼＋8-bit 上傳（見 §5）；2.0.384 §V1 修好 Vulkan 硬解後，同機 decode p50 降到 0.14～0.20 ms
（無補幀／一般補幀／主機協力各 3 分鐘），原 CPU 解碼為 3.7～7.7 ms。

| 編碼 | 向量（10 s） | 向量頻寬 | 補幀用向量／退回平均 | client GPU | decode p50 | render p50 |
|---|---|---|---|---|---|---|
| H.264（自動選到） | 600/600（100%） | 1294～1349 kbps | 591～600／0～9 | 0.35～0.38 ms | 3.7～5.2 ms | 1.16～1.50 ms |
| HEVC（強制，8-bit） | 600/600（100%） | 1207～1351 kbps | 591～601／0～9 | 0.37～0.39 ms | 7.1～7.7 ms | 0.72～0.97 ms |
| AV1（強制，8-bit，`OBU_PADDING`） | 599～601/600 | 986～1095 kbps | 590～601／0～10 | 0.36～0.39 ms | 5.8～6.7 ms | 1.19～1.47 ms |

- host 端同場 `[VIPLE-FRUC-SRV] server 10s`：`gpu_ms 0.519～0.523`、`kbps 1006～1096`、`zero_cells 95～99%`、
  `cpu_ms 0.10～0.14`。
- 主機 `flat_fruc_srv = disabled`：server 不再宣告能力（`VipleStreamVR 0xfeb`），client 記錄
  `reason=server_unsupported` 後立刻切回 `VkFruc-block-match`（Generic）；overlay 顯示
  「已改用一般補幀（主機不支援或設定已停用）」、輸出 120.2 fps、每幀 GPU 4.37 ms。
- 限制：2.0.384 起硬解優先；仍只要求 8-bit 4:2:0，4K／10-bit 未量；「已協商但完全沒向量」
  的 2 秒 timeout 這次沒有獨立觸發（需要會接受協商卻不送向量的 server），只驗到主機不支援／停用的立即退回。

### 6.7 自動停用與單幀信心（2.0.383，2026-12-02）

**主機門檻與量測**：每幀成本＝`take()` 的同步時間（Map staging＋編碼，實測 Intel UHD 71 ms、RTX 0.5 ms）
＋非同步 GPU 時間（`gpu_ms`）；預算＝1000／主機目標 fps（120 fps 目標時主機 60 fps → 16.67 ms）。
連續 15 秒（每秒一個窗口、前 3 秒暖機不計）平均成本 > 40% 預算，或實際出幀間隔 > 1.25 倍預算 → 停用。
40% 的理由：留 60% 給擷取／轉換／編碼；RTX 實測 0.5～1.5 ms（3～9%）絕不會誤判，Intel UHD 71 ms（426%）
一定停用；中階獨顯若吃到 6.7 ms 以上也該停。15 秒是為了擋掉載入／視窗切換的暫態。
**§FRUC-SRV-SEVERE（2026-12-19）**：平均成本整個超過一幀預算（load > 100%）連續 3 秒就停用，不等 15 秒——這時主機出幀一定被拖慢（Android 平板實測 72 fps 場次掉到 30～50 fps、主機延遲 p50 13→50～68 ms，每次重試卡約 20 秒）。內顯仍先加粗格子；來源慢（§FRUC-SRV-AUTO-SPLIT）只記錄，不算進停用。

**2026-12-03 更新（發佈前審查，2.0.414）**：「實際出幀間隔」原本把每一次 `take()` 的間隔都算進去，重複幀也算。
事件驅動的擷取（Linux portal）在畫面靜止時每秒只出一張，內容幀率低於場次幀率的遊戲（45 fps 配 60 fps 場次）
間隔也超過 1.25 倍預算，兩種都被誤判成主機太慢而停用。現在只計入「連續兩張都是新畫面」的間隔；
事件驅動的擷取另外標成 content-paced，完全不看間隔、只看成本。Linux 的成本也補上 `observe()` 的等待與上傳時間
（原本只算 `take()`），Windows 與 Linux 的判斷一致。

**驗證（host .226，RTX，2.0.383）**：
- 正常 5.5 分鐘（Desktop、1080p120 目標／HEVC 35 Mbps）：client 32 個 10 秒窗口都是 `vectors=600/600`、
  `gpu_ms=0.08`、`gap_p95=18.0 ms`（目標 16 ms），沒有停用；host `server 10s ... budget_ms=16.6667 auto_off=0`。
- 模擬慢主機：`sunshine.conf` 診斷參數 `flat_fruc_srv_test_delay_ms=80`、`flat_fruc_srv_test_delay_secs=25`
  （只在前 25 秒加延遲）。第 25 秒 host 量到 `gpu=0.55 ms + cpu=90.42 ms / 16.67 ms = 546%`，同幀帶 host_off；
  client 記錄「已自動停用（主機太慢）」並熱切回 Generic（不中斷串流），第 85 秒向量恢復後自動再試成功並切回
  主機協力。host log 有 `server auto-disabled ... retry in 60 s`、`server re-enabling vector work (retry #1)`。
  conf 用備份整檔還原，SHA256 與測試前相同（`42152D2D…B887`）。

**單幀信心（離線 7 段，RTX 3060，`fruc-offline d3d11 srvconf`）**：PSNR／SSIM（補幀幀）：
`particles 29.151/0.941`（與 srv 完全相同）、`slowpan 36.292/0.934`（同）、`pan 29.057/0.892`（同）、
`fastpan 23.038/0.801`（srv 23.119/0.803，−0.08 dB）、`flick 25.410/0.798`（同 srv）、
`text 20.537/0.938`（同）、`cut 28.130/0.900`（srv 27.891/0.893，+0.24 dB）。
低信心重複沒有讓任何一段變差超過 0.1 dB，轉場反而更好。**flick 段仍比 repeat 26.047 低**：離線分析顯示
flick 的災難幀（GT 中間幀幾乎等於上一張、但前後兩張差很多，運動快門／非線性）與其他正常幀的聚合訊號
（殘差、速度、方向反轉）完全重疊，主機端無法只靠聚合值分開。

**F1（2026-12-02）量過、不採用的三條**（離線 RTX 3060 Laptop，同一 7 段、奇數幀 n=29；端到端是 CachyOS GTX 1660 Ti → host .226 Desktop 1920×1080、`--fps 60` 所以 server 30 fps／2x。開發機 Intel client 這次沒能量：本機憑證不在 host 已配對清單，HTTPS 被 `chain_verify_fail` 拒絕，沒有 CSV）：

- **逐像素遮擋門檻不採用。** 在現有 6 候選光度誤差上試了硬切上一張、軟混、以及「誤差高且向量大才退回」。flick 最好的一檔只從 25.410 到 25.488，仍低於 repeat 26.047；把門檻拉嚴會讓 particles 掉 1 dB 以上。災難幀的前後兩張彼此一致（殘差 0.01～0.03，和好幀重疊），端點看不見「中間幀是停格」。再掃一輪聚合門檻也是 0 命中。shader 維持原本的 6 候選，沒有改 Linux GLSL。
- **8 px 不改預設。** 16 px：flick 25.410、中位向量 2311 kbps（最大 4729）。8 px：flick 25.293（更差）、中位 7060 kbps（最大 12944）。text 多約 0.6 dB，不值得。碼率低於 15 Mbps 維持既有 32 px（flick 25.533、中位 696 kbps，text 比 16 px 少 1.4 dB）。
- **向量與 NVENC 並行不採用。** 2.0.393 同步：`convertMs` p50 0.03、`encodeMs` p50 3.33、client 看到的 host p50 5.10～5.20／p95 5.50～5.70、0 drop、向量 300/300、host `cpu_ms` 0.27、`gpu_ms` 0.55。2.0.395 把 dispatch 挪到 `nvEncEncodePicture` 之後：`convertMs` 0.12、`encodeMs` 3.24、host p50 仍是 5.10～5.20、0 drop，但 `cpu_ms` 變成 2.58。加總沒有變小。程式已從原始碼拿掉；host 上的 2.0.395 仍含這次實驗（能看、0 drop），下一版建置才會沒有它。退回 host 二進位：改部署 `VipleStream-Server-2.0.394.zip`。

### 6.8 Linux server（2.0.395，2026-12-02，CachyOS）

主機是一台 CachyOS 桌機（GTX 1660 Ti，KDE Wayland，三個螢幕合成 4560×1080）。這一節先記 portal 那一場：測試二進位沒有檔案權限（`cap_sys_admin`），KMS 拿不到 framebuffer handle，落到 XDG portal。同日稍晚使用者跑完一次性設定，system unit 帶著 `CAP_SYS_ADMIN`，擷取改走 KMS，數字在 §6.8.1。這次建置 `--skip-cuda`（機器上沒有 nvcc），FFmpeg `hevc_nvenc` 仍在，但編碼前的色彩轉換是 CPU `sws`。portal 因此用記憶體緩衝，向量路徑是 `path=upload`，不是 dmabuf 匯入。Vulkan 裝置有建立，log 是 `Linux Vulkan compute ready: NVIDIA GeForce GTX 1660 Ti dmabuf=1 modifier=1`（擴充功能在，這場沒有拿 dmabuf 畫面來匯入）。

> **`pipe=` 的意思在 2.1.47 改過，本節（§6.8、§6.8.1）的量測都是舊版。** 這個欄位只有 Linux 的 `server 10s` 有（Windows 沒有）。
>
> | 版本 | 欄位 | 意思 |
> |---|---|---|
> | 2.1.46 以前 | `pipe=overlap` | `take()` 的時候這一張的 GPU 工作已經送出；只看 10 秒窗裡的最後一張。**不代表**向量是在編碼期間取的 |
> | 2.1.46 以前 | `pipe=sync` | 沒有已送出的 GPU 工作；2.1.47 起這個值不再出現 |
> | 2.1.47 起 | `pipe=overlap｜after-encode｜mixed｜none` | 這 10 秒的向量是什麼時候取的：都在硬體編碼期間先取好／都在編碼完成後才取（Linux 的 FFmpeg 編碼一律是這個）／兩種都有／沒有取 |
> | 2.1.47 起 | `gpu_pending=` | 取的時候 GPU 工作已經送出的張數，等於舊 `pipe=overlap` 的意思，但逐張累計 |
>
> 所以同一條路徑現在重跑，印的會是 `pipe=after-encode gpu_pending=<張數>`，不是變慢了。和新版 log 比較時拿 `gpu_pending=` 對舊的 `pipe=overlap`。

Client 是開發機 `VipleStream.exe` 2.0.393，`--resolution 1920x1080 --video-codec HEVC --fps 60 --frame-interpolation --fruc-backend server`。實測協商成 **1920×1080 HEVC @ 30 fps**（`--fps 60` 被當成 2× 補幀，server 出 30）。解碼器選到 NVIDIA GeForce RTX 3060 Laptop GPU（vendor 0x10de），不是 Intel 內顯。補幀貼圖 1465×824。

Server 連續兩個 10 秒窗（`[VIPLE-FRUC-SRV] server 10s`，畫面 4560×1080、格子 32 px、grid 143×34、`pipe=overlap`〔舊語意：GPU 工作已送出〕）：

| 窗 | frames | static | kbps | bytes/frame | gpu_ms | cpu_ms | prep_ms | zero_cells | low_conf | auto_off |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 300 | 0 | 302 | 1260 | 8.56 | 1.59 | 4.86 | 99% | 0% | 0 |
| 2 | 301 | 0 | 302 | 1260 | 8.42 | 1.54 | 4.74 | 99% | 0% | 0 |

同一場 client（`client 10s`）：vectors 305/305 然後 300/300，kbps 393 然後 378，interp_used 301 然後 300，interp_lowconf 0，interp_blend_fallback 2 然後 0，client gpu_ms 0.05，gap_p95 39 然後 38（expected 33），decode_err 0，static 0。沒有切回 Generic。

桌面幾乎靜止（zero_cells 99%），所以這組數字是「靜態桌面仍每幀送向量、client 每幀拿去補」的成本，不是遊戲快甩的畫質。編碼執行緒上多出來的時間是量到的 prep_ms（上傳）加 cpu_ms（等 fence）；GPU 工作在編碼之前就送出（當時的 `pipe=overlap` 只證明這一點，不是在編碼期間取向量），`take()` 在編碼完成後才取，cpu_ms 只有約 1.5 ms，代表大部分 GPU 工作在 `take()` 之前已經做完，也就是和編碼同時進行。把「使用者多等的時間 ≈ prep+cpu ≈ 6.4 ms」當成推論，不是另一支時鐘量到的玻璃到玻璃延遲。

稍早同一支程式、同一台、30 fps 預算 33.3 ms：暖機後有 **1 秒** `over budget`（cost avg 18.33 ms、load 55%、frame_interval 33.30 ms），下一窗回到約 10 ms、`auto_off=0`。沒有連續 15 秒，所以沒有誤停用。

2 秒退回：`sunshine.conf` 設 `flat_fruc_srv_test_suppress = true`（只讓 `take()` 不附 SEI，協商仍接受）後，client log：`no motion vectors received after 2000 ms (61 frames, codec=1, auWithout=62, reason=no_vectors_timeout)`，接著 `switched to GenericFRUC (1465x824)`。測完已拿掉這個鍵。

AV1 NVENC 在這張 1660 Ti 上 `Codec not supported`，這場用 HEVC。

### 6.8.1 KMS 單螢幕（同日，一次性設定之後）

已安裝的 server 仍是 2.0.395，沒有換二進位。system unit `viplestream-server-kms.service` 在跑，user unit 沒在跑。MainPID 的 `CapPrm`／`CapAmb` 是 `0xa00000`（`CAP_SYS_ADMIN|CAP_SYS_NICE`），`CapEff` 在 ioctl 之後是 0。`sunshine.conf` 是 `capture = kms`。服務重啟不用 sudo。

`output_name` 是「有 framebuffer、而且不是游標」的 DRM plane，依 `/dev/dri` 的 readdir 順序編號，不是 Wayland 的 connector 編號。現場兩張 NVIDIA 卡，順序是 card2 然後 card1。量到的對應：

| output_name | card | connector | 螢幕 | 模式 |
|---:|---|---|---|---|
| 0 | card2 plane 65 | 781 DP-2 | Acer KG241Y P3 | 1920×1080@180 |
| 1 | card2 plane 242 | 785 HDMI-A-4 | Philips PHILIPSHT3120 | 720×480@60 |
| 2 | card1 plane 65 | 776 HDMI-A-1 | MSI MP251 E2 | 1920×1080@120 |

設定原本是 `output_name = 1`，啟動 log 是 connector 785，擷到的是 Philips。已改成 `0` 再重啟。之後每一場（含下面兩場）都是 `Screencasting with KMS`、connector 781、cursor plane 195。沒有 `Probably not permitted`。KMS 的 monitor 清單仍然是空的：Wayland 的 connector 名稱是每張卡自己編的，程式用的是跨卡的出現次數，對不起來。這沒有擋住單一 CRTC 擷取，這次沒有改對應程式。

協力補幀那場的 server log：`server motion field 1920x1080 -> grid 120x68 (cell 16 px, ... path=upload)`，RTSP viewport `1920x1080 @ 30 fps`。client 是開發機已安裝的 2.0.392（RTX 3060 Laptop），參數與 portal 基準相同：`--resolution 1920x1080 --video-codec HEVC --fps 60 --frame-interpolation --fruc-backend server`。格子是 16 px 不是 portal 的 32 px，因為這台 client 存著 28000 kbps（高於 15 Mbps 的 32 px 門檻）。畫面內容是 Acer 上一個置頂、靜音、循環的 mpv 視窗（ffmpeg `testsrc2`，720×405，位置 +80+80），桌面其餘部分是使用者本來開著的東西。`zero_cells` 97%，所以這是小塊動態，不是整畫面在動。

Server 協力補幀，暖機後 7 個 10 秒窗（第一窗 gpu_ms 5.35 不算進這個範圍）：frames 300–301、static 0、向量 kbps 534–536、bytes/frame 2228–2234、gpu_ms 4.38–4.50、cpu_ms 0.70–0.74、prep_ms 1.08–1.40、zero_cells 97%、low_conf 0%、auto_off 0、`pipe=overlap`〔舊語意〕、`path=upload`。同一場 `[VIPLE-CAP]`：encodeMs p50/p95 2.79–2.85／2.95–3.04，convertMs p50 10.83–11.15，fps 30.0，dup 0，popTimeout 0。行程 CPU 用 `/proc/pid/stat` 的 utime+stime 差（CLK_TCK 100）除以牆鐘：82.81 秒 CPU／82 秒＝一個核心的 101%。convertMs 約 11 ms，比向量的 gpu+cpu+prep 大。

同一場 client：vectors 300/300–301/301、向量 kbps 690–699、gap_p95 36–37、gpu_ms 0.06、interp_lowconf 0。`[VIPLE-2D-PERF]` 穩態 host p50 18.3–20.0／p95 20.5–20.8，decode p50 0.67–0.69，render p50 0.79–0.82，netDrop 0，暖機後 pacerDrop 0。`total(recv->present)` 印出來是 `n/a`：這支 client 的程式在 FFmpeg 7 拿掉 `AVFrame.reordered_opaque` 之後沒有填這個欄位，不是這場沒量到。音訊：client `Received first audio packet after 300 ms`，server 第一個音訊封包 320 bytes。沒有播測試音。

接著同一解析度、同一 HEVC、`--fps 60 --no-frame-interpolation`，內容同一個 mpv 視窗。client log 是 `FRUC disabled — requesting 60 FPS`。server 沒有 `server 10s`。8 個 10 秒窗：copied 600–602、fps 60.0–60.2、encodeMs p50/p95 2.05–2.08／2.15–2.27、convertMs p50 大多 9.37–9.67（兩窗 6.70 與 7.19）、dup 0、popTimeout 0。client 穩態 host p50 17.7–17.9（一窗 15.2）、decode p50 0.44–0.46，`total` 仍是 `n/a`。音訊同樣是 300 ms 收到第一個封包。行程 CPU 149.0 秒／83 秒牆鐘＝一個核心的 180%。

和 portal 基準並排時，像素、格子、動態都不一樣，不能把 gpu_ms 變小讀成「KMS 比較快」：

| | portal 基準 | KMS 協力補幀 | KMS 不補幀 |
|---|---|---|---|
| 擷取 | portal 記憶體，4560×1080 | KMS connector 781，1920×1080 | 同左 |
| 出幀 | 30 fps | 30 fps | 60 fps |
| 格子 | 32 px，143×34 | 16 px，120×68 | 不算向量 |
| path | upload | upload | — |
| gpu_ms | 8.42–8.56 | 4.38–4.50 | — |
| cpu_ms | 1.54–1.59 | 0.70–0.74 | — |
| prep_ms | 4.74–4.86 | 1.08–1.40 | — |
| server 向量 kbps | 302 | 534–536 | — |
| encodeMs p50／p95 | 這場沒記 | 2.79–2.85／2.95–3.04 | 2.05–2.08／2.15–2.27 |
| 行程 CPU | 這場沒記 | 101% × 1 核心 | 180% × 1 核心 |
| client total | 未記 | n/a（程式沒填） | n/a（程式沒填） |

推論，不是另一支時鐘：KMS 這場使用者多等的編碼執行緒時間大約是 prep+cpu ≈ 1.8–2.1 ms；gpu_ms 與編碼重疊。portal 那次的對應推論是約 6.4 ms，但是 4560×1080、32 px、幾乎全靜止。不補幀的行程 CPU 比較高，是因為 60 fps 的擷取與編碼張數約是補幀那場的兩倍，不是「補幀比較省 CPU」的測量。沒有玻璃到玻璃延遲。

client 視窗截圖被本機其他視窗和 Windows 防火牆同意畫面的全螢幕遮罩蓋住，沒有拿來當擷取證明。擷取證明是 connector 781 與 1920×1080 的 motion field。

音訊與「有收到絕對滑鼠封包」有 log。滑鼠移動沒有證實：短串流裡 server 的 debug log 只有固定座標 `603 572`、範圍 `1464×823`，沒有跟著四個注入點改變。原因是本機防火牆同意 UI 的 `Shell_SystemDim` 蓋住整個畫面，串流視窗不是命中測試的對象；passthrough 的 evdev 節點是 `root:input` 模式 `0660`，登入帳號不在 `input` 群組，讀不到桌面指標（errno 13）。沒有點「允許」或「取消」。debug 的 `min_log_level` 測完已拿掉並重啟。沒有改輸入程式。

### 6.8.2 向量運算有沒有擋住編碼（§REVIEW-1224 P2-7，還沒量）

Linux 在色彩轉換之前送出向量運算，用的是同一個 GPU 佇列；Windows 是先轉換再算。驅動如果依序做，轉換與編碼都要等向量做完，
慢的卡（1660 Ti、1080p，向量約 4.4 ms）每張最多晚 2.5 ms；如果是切時間片輪流做，順序幾乎沒有差別。沒有實測之前不改。

2.1.197 起 `[VIPLE-CAP]` 行尾有 `srvMv=`（這一行裡附了向量的張數），一場就比得出來：

1. 同一台主機、同一個一直在動的視窗、**同樣的串流幀率**。每張多久跟幀率有關（顯示卡會依負載升降頻率），30 fps 與 60 fps 不能互比。
2. 協力補幀開、關各 60 秒，丟掉每段的第一行。
3. 比 `convertMs` p50＋`encodeMs` p50 的**和**，不要只看一個：`[VIPLE-FLAT-NVENC] … sync=gpu` 時轉換的等待算在 `encodeMs`。
4. 差距接近同一段 `[VIPLE-FRUC-SRV] server` 行的 `gpu_ms`＝被擋住；差距小於 0.3 ms＝沒有，結案。

被擋住時的改法：在 GL 轉換 flush 之後、`cuGraphicsMapResources` 之前送出向量。只對調 `video.cpp` 那兩行不夠，
map 會等 GL 做完，向量就晚了一整段轉換才開始，慢的卡 `rb_late` 會增加。

### 6.9 鄰格重評分（NB1，2026-12-02）

區塊比對與 3×3 分量中位數之後，每一個輸出格再比一次：把八個鄰輸出格的向量套到本格的 L1 亮度視窗，整數 `winCost`（k＝8、平均絕對差、沒有 lam）比自己的向量好超過 0.002 才換。位移是 `round(v/2)`。越界鄰格跳過。輸出格邊界一圈不換。量化仍是 `round(v/step)`，線上格式沒改。沒有執行期開關，也沒有用環境變數。

代價沿用正式 shader 的整數視窗，不是研究原型的雙線性取樣。原型在沒有 3×3 中位數的 torch 路徑上量到文字段約 +2 dB；那個數字不是這一節的結果，不能寫進版本說明。

量測在開發機 RTX 3060 Laptop（vendor 0x10DE）。程式是獨立的 `nb1_flat_bench`：幀序、`flat_mv_wire`、client warp（sigma＝0.05、t＝0.5、6 候選）對齊 `fruc-offline d3d11` 的 srv 路徑。官方 `fruc-offline` 的 `cs_pack` 原本不綁 L1，也沒有位置開關，所以對照用這支 bench。評分窗與 `srvfruc_eval.py` 相同（奇數幀 3..n−2，n＝29；缺的 gt 59 用上一張重複，七段、三種做法都是 missing＝1）。VMAF 用整段 120 fps 重建，來源一律存成 8-bit RGB 再送 libvmaf（`vmaf_interp_n＝29`）。`server_gpu_ms` 是 timing 列的中位數，含 CopyResource。向量 kbps＝`mean(wire_bytes)×8×60/1000`。原始輸出在 `temp/agents/1201/nb1/off/`。

兩種位置都量了。PRE 是每個 8 px 細格先重評分，再做中位數與併格。POST 是先算中位數加平均的 float，再對輸出格重評分。採用的是 POST，而且正式 shader 永遠做 POST，不再讀 flags。

**POST 相對現況（m0＝改前的 pack 迴圈）**

| 段 | 補幀幀 VMAF | 整段 VMAF | PSNR dB | host GPU ms | 向量 kbps @60 |
|---|---|---|---|---|---|
| particles | 42.57→42.78（+0.20） | 71.61→71.72（+0.11） | 11.264→11.265（+0.001） | 2.477→2.651（+0.174） | 1941→2038（+97） |
| slowpan | 63.09→63.23（+0.14） | 81.58→81.66（+0.08） | 23.101→23.101（−0.001） | 2.468→2.617（+0.149） | 2157→2187（+30） |
| pan | 42.87→43.21（+0.34） | 71.89→72.05（+0.16） | 15.142→15.141（−0.000） | 2.505→2.655（+0.150） | 2595→2606（+11） |
| fastpan | 28.56→28.69（+0.13） | 65.15→65.23（+0.08） | 14.181→14.187（+0.006） | 2.707→2.879（+0.172） | 4729→4787（+58） |
| flick | 36.11→36.13（+0.02） | 67.94→67.94（+0.01） | 16.230→16.230（−0.000） | 2.720→2.863（+0.143） | 4729→4807（+78） |
| text | 50.36→69.87（+19.51） | 75.60→85.20（+9.60） | 20.081→23.186（+3.105） | 2.442→2.605（+0.162） | 1884→1517（−367） |
| cut | 38.42→38.68（+0.26） | 69.74→69.87（+0.12） | 13.836→13.835（−0.000） | 2.470→2.631（+0.162） | 2312→2366（+54） |

text 的 SSIM 0.9308→0.9625。其他段 SSIM 差在 ±0.002。client warp GPU 中位數約 0.13–0.19 ms，POST 與現況差在 0.01 ms 以內。

**PRE（不採用）**：文字段補幀幀 VMAF 64.98（+14.62）、整段 82.78（+7.18）、PSNR 22.267（+2.186）、SSIM 0.9559、GPU 5.853（+3.411 ms）、向量 1582 kbps（−301）。其他六段的 PSNR 與現況差在 ±0.006 dB（fastpan +0.006，其餘 −0.003～0），GPU 多 2.75–3.37 ms。這六段沒有用修正後的 8-bit 管線重跑 VMAF；早先一份混了 16-bit PNG 的 VMAF 無效，沒有採用。

對照：text 段上，改前 shader（repo）與 m0 的 29 幀 `wire_bytes` 相同；正式 shader（永遠 POST、忽略 flags）與實驗 m2 的 29 幀 `wire_bytes` 相同。

**判定：平面採用 POST（Windows 建置 2.0.398）。** 文字段補幀幀 VMAF +19.51、PSNR +3.11 dB，其他六段補幀幀 VMAF 都是上升（+0.02～+0.34），PSNR 在 ±0.006 dB。host GPU 每段多 0.14–0.17 ms。向量在文字段少 367 kbps，其他段多 11–97 kbps。PRE 的文字段增益小於 POST，GPU 多約 3 ms，不留在正式 shader。

推測（沒有另做實驗證明）：POST 比 PRE 好，是因為換掉的向量發生在中位數之後，不會再被 3×3 中位數洗掉。量到的是結果，不是這個機制。

Linux：`flat_mv_pack.comp` 與 `flat_fruc_mv_vk.cpp` 的 pack descriptor 已改成四個 binding（L1 cur、L1 prev、coarse、quant）。本機 `glslc` 不加 `-O` 編成 SPIR-V（13560 bytes）。Windows 的 `build_sunshine.cmd` 不會編這支 shader。CachyOS 已安裝的 server 仍是 2.0.395，二進位不含這次重評分；這次沒有換那台。

Windows host 已部署 2.0.398（服務 Running，部署當下 `SUNSHINE_SERVER_FREE`、`currentgame=0`，套件內的 `flat_mv_cs.hlsl` 含 `nb1Post`）。開發機 client 對這台 host 的 `list` 回未配對；host log 在 23:26–23:30 是 `[VIPLE-VERIFY] DENY chain_verify_fail`（self-signed certificate）。這與 F1 記的「開發機憑證不在配對清單」相同。沒有開 REMNANT 場次，沒有量到線上 gpu_ms 或向量。沒有改配對。

### 6.10 flick 的中間幀相位（FL2，2026-12-03，不改程式）

沒有找到能讓 flick 不輸 repeat、同時其他六段不退步的做法。沒有改 shader、沒有建置、沒有部署。評分窗與 `srvfruc_eval.py` 相同（奇數幀 3..n−2，n＝29；缺的最後一張奇數幀當成重複上一張）。srv 圖用 §6.7 的 `temp/agents/1201/d1/eval/<段>/srv`。七段 PSNR 與 §6.7 一致：flick 的 srv 25.410、repeat 26.047；particles 29.151／25.349、slowpan 36.292／31.745、pan 29.057／24.439、fastpan 23.119／21.143、text 20.537／12.942、cut 27.891／25.860。NB1 的 POST 在 flick 那一列的 PSNR 差值是 −0.000 dB（§6.9；那張表的絕對值是另一支 bench 的尺），補不回這 0.64 dB。

**現象。** 令 half ＝上一張到真值中間幀的平均亮度差，除以「這段差＋真值到下一張的差」。half 小，真值就靠近上一張。flick 上 repeat 比 srv 高超過 0.5 dB 的有 10 張，half 在 0.044～0.267（中位 0.226）；srv 高超過 0.5 dB 的有 18 張，half 在 0.384～0.966（中位 0.567）。兩群沒有重疊。fastpan、pan、slowpan 也一樣：repeat 贏的 half 最高 0.319，srv 贏的 half 最低 0.401。

用 half＜0.35 就把該張改成重複上一張（這個判斷用了真值，不能上線）：flick 25.410→28.448，等於逐幀在 repeat 與 srv 裡取較高者。其他六段是 +0～+1.170 dB（slowpan +1.170、fastpan +1.237、cut +0.648、pan +0.410、particles 與 text 為 0）。若還能在「重複上一張／重複下一張／srv」裡取最高，flick 到 30.582，其他段仍不降。上限在。缺的是不看真值也能算出 half 的訊號。

**端點為什麼不夠。** pan 穩態的壞幀（half 約 0.30，repeat 較高）`mean_speed` 是 4.93～5.06；好幀是 4.02～11.10，壞幀整段落在好幀的範圍裡。120 fps 相鄰幀的亮度差在 pan 前段交替，約 3 與 7，兩步相加約 10（幀 2→3 是 3.08、3→4 是 7.04、4→5 是 6.83、5→6 是 2.93，之後同一節奏維持一段）。抽成偶數幀後，每一段接收幀的位移都是 3+7 或 7+3。half 卻是 0.30 或 0.70。N−2、N−1、N、N+1 這四張接收幀的速度因此幾乎一樣。pan 上用三個接收幀做等加速度、投影到目前位移，得到的 t 是 0.49～0.50；同一段對真值最好的全域平移 t 在 0 與 1 之間交替。加速度看不見這個相位。

純平移時，前後兩張沿位移取樣會對到同一個地方，t 換了仍然對得上。光度一致性對 t 不敏感。這和 F1 的結果同一件事：災難幀的前後兩張殘差 0.010～0.029，和好幀的 0.009～0.031 重疊。

**這次掃過、沒有採用的閘門。** 超過就整張改重複上一張，否則留 srv。特徵只用兩張接收幀和 §6.7 已經在算的向量統計。完整輸出在 `temp/agents/1201/fl2/sweep_fast.log`，逐幀表在 `frames_fast.json`。

| 做法 | flick PSNR | 其他段 |
|---|---:|---|
| srv（現況） | 25.410 | 基準 |
| repeat | 26.047 | particles −3.80、slowpan −4.55、pan −4.62、fastpan −1.98、text −7.60、cut −2.03 |
| 前後平均 | 26.066 | text −5.81、pan −2.53、slowpan −2.61、fastpan −0.74 |
| 高頻平衡 bal＜−0.13 才重複 | 25.741 | 沒有段掉超過 0.05；fastpan +0.07、cut +0.24。仍低於 repeat 0.31 dB |
| bal＜−0.08 且 speed＞10 才重複 | 25.745 | fastpan +1.24，其餘不掉。仍低 0.30 dB |
| temporal_delta＞20 才重複 | 26.047 | fastpan −2.58 |
| 高頻能量和＜6 且 speed＞8 才重複 | 26.059 | pan −1.68、fastpan −1.77 |

高頻平衡 bal＝(上一張高頻−下一張高頻)／兩者之和，高頻是亮度減 5×5 盒狀。flick 兩群重疊：repeat 贏的是 −0.196～0.184（中位 −0.107），srv 贏的是 −0.266～0.316（中位 0.041）。只在 \|上一張−下一張\|＞8 的像素上算，仍然重疊（−0.425～0.234 對 −0.396～0.424）。fastpan 上 repeat 贏的 bal 擠在 −0.137～−0.104，但 srv 贏的最糊一側到 −0.239，比災難幀更糊。大位移加低高頻會把 pan 的正常幀一起改掉。

`mean_speed`、上一間隔的 speed、兩者比值（1.5／2／3／5 倍）、`temporal_delta`、`mean_resid`、`low_ratio` 在 flick 的兩群都重疊。speed：repeat 贏 0.73～24.4（中位 13.0），srv 贏 1.03～21.9（中位 14.0）。residual：0.010～0.029 對 0.009～0.031。

檔案索引的相位（第 i 張 mod 4）不是線上有的訊號。硬套到七段：i%4＝3 時重複，flick 降到 24.594；i%4＝1 時重複，flick 26.863，其他段掉 1 dB 以上。

**時間戳。** 這七段是連號 PNG，目錄裡沒有 QPC 或 Present 時間。評分把檔案索引當成等距的 120 fps，所以兩張接收幀的時間比例就是 0.5。若遊戲 Present 也是等距，時間比例補不出 half＝0.3 的那張。若 3 與 7 的交替其實是不等距 Present、存檔時把時間丟了，缺的是被跳過的那一張的時間：留下的兩張接收幀位移和都約 10 px，看不出中間 8 ms 落在前半還是後半。這次沒有新的實機擷取，沒有量到「按真實時間比例補」的增益。後兩句是推論，用來說明現有片段為什麼證不了這條。

**建議。**

1. 兩張接收幀上的光度、高頻、速度、加速度，再掃門檻也不會讓 flick 追平 repeat 又不傷其他段。half 已經說明該重複的是哪些張；那個事實要看真值中間幀才知道。
2. 若要再試，擷取端要留下每一張 Present 的時間，而且要比編碼更密，看得到被跳過的那張。新片段要同時存畫面與 QPC，先看 half 和時間比例是否一致。不一致，時間戳解不了這批片段上的問題。
3. 出貨維持現狀。flick 這段協力補幀仍比重複上一張低 0.64 dB。不為了這段改壞平移、文字、粒子。

沒有重跑 VMAF：沒有一個不看真值的候選同時跨過「flick ≥ repeat」和「其他段退步 ≤ 0.05 dB」。沒有跑 `fruc-offline`。全域平移的變 t 只在 pan 上對過相位；flick 的全圖位移掃描中途停下，沒有七段數字，不引用。

## 7. 弱點

1. **host 要有獨立 GPU**（實測 RTX 3060 2.5 ms／幀、Intel UHD 71 ms／幀）。2.0.383 起會依量到的成本／出幀間隔
   自動停用並在條件解除後再試（§6.7）；但停用後該場就回到 client 自己的補幀，畫質是 Generic 等級。
2. **快甩／大量新內容仍可能比不補幀差**。2.0.383 的單幀信心會處理殘差高／遮擋／轉場（cut +0.24 dB、其他段不變差）。
   flick 的中間真值靠近上一張或下一張，half 分得開，但兩張接收幀的速度、殘差、高頻、加速度都分不開（FL2，§6.10：不退步的最佳門檻只到 25.745，repeat 是 26.047）。
   捲動文字是另一件事：NB1 在中位數之後換鄰格向量，文字段補幀幀 VMAF +19.51（§6.9）。
3. **+1.9～4.7 Mbps** 向量頻寬；有黑邊或旋轉時，向量頻寬隨補格數增加（每格每張約 2 bit），上傳吃緊的網路會有感。
4. **Android client 沒有後端**；Linux client 2.0.382 起有後端，2.0.384 起優先 Vulkan 硬解（仍固定 8-bit；10-bit／4:4:4 未做）。**Linux server 2.0.395 起有 Vulkan compute**（§6.8）。沒有檔案權限時走 portal 記憶體緩衝而上傳，不走 dmabuf；portal 擷到的是整面虛擬桌面，和 client 要求的 16:9 解析度比例不同時，編碼會留黑邊；§FLAT-MV-LAYOUT 起主機端會先對齊轉正與在黑邊兩側補上零向量格（並更新標頭的 `grid_w/grid_h/src_w/src_h`），client 不改、直接按標頭換算（`vulkan` 編碼器直接吃 dmabuf（`vk_vram_t`、`rgb2yuv.comp`）時是拉伸，不補格；退回軟體 `sws` 上傳時照等比置中補格；補格後總格數超過已發佈 Vulkan client 格數上限時不補格，旋轉照做）。
5. **沒有主觀體感資料**（沒有人眼評分、沒有玻璃到玻璃延遲）；只有客觀指標與分段量測。
7. 外推（低延遲）在遮擋邊緣／轉場會破；`srvll` 的 VMAF 46.5 明顯低於內插 51.5。
8. 「server 端開著對沒協商的 client 零成本」是設計與 log 驗證（沒有 dispatch、沒有附加 SEI），
   尚未做長時間待機的功耗量測。

## 8. 遠端驗測步驟

前置：host 已部署 `VipleStream-Server-2.0.379`、開發機 client 已部署 `2.0.379`；host 必須有獨立 GPU。

1. **切模式**：client 開串流 → 設定（齒輪）→「Frame interpolation (FRUC)」打勾 → 展開「進階設定」→
   「補幀方式」選 **Server-assisted (host computes motion; light on any GPU)**，或
   **Server-assisted, low latency (extrapolate; no added delay)**。選了之後：Windows 這一場自動改用
   Direct3D 11 渲染；Linux（2.0.382）走 Vulkan compute，並自動要求 8-bit；2.0.384 起優先 Vulkan 硬解，失敗才 CPU 上傳。
   Linux CLI 例：`VipleStream-Client-*-linux-x64.AppImage stream <host> Desktop --renderer vulkan
   --frame-interpolation --fruc-backend server --fps 120 --resolution 1920x1080 --performance-overlay`。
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

- Linux client 的 Vulkan compute 後端已於 2.0.382 完成（`vkfruc.cpp` 的 `kVkFrucSrvWarpShaderGlsl`，1:1 移植
  `d3d11_srvfruc_warp.hlsl`）；目前固定 8-bit／CPU 解碼，10-bit、4:4:4 與硬解（Vulkan video／VAAPI DMA-BUF）
  尚未接通。2 秒「已協商但完全沒向量」的 timeout 已在 Linux server 用 `flat_fruc_srv_test_suppress` 驗過（§6.8：2000 ms、61 幀、`auWithout=62`，切到 Generic）。
- Android client 還沒有後端：線上格式與 `flatmvstore` 都是可攜 C++，下一步是 GLES 版 warp。
- Linux server 2.0.395 起用 Vulkan compute（§5、§6.8）。portal 那一場是記憶體緩衝＋CPU 上傳。KMS 權限裝上之後（§6.8.1）擷到單一 1920×1080 CRTC，向量路徑仍是 `path=upload`：這台沒有 CUDA，KMS 畫面在 RAM，沒有量到 `path=dmabuf`。沒有檔案權限時才退回 portal。
- AV1 已支援以 `OBU_PADDING` 夾帶向量（2.0.380）；server GPU 太慢的自動停用與 cut／遮擋的單幀信心已於 2.0.383 完成（§6.7）。
  後續：Android client 後端、主觀體感與玻璃到玻璃延遲。flick 的逐像素雙向 warp 已於 F1 量過，不採用（見 §6.7）。FL2 再量過時間比例、高頻與多幀加速度，端點上沒有能用的閘門（§6.10）。
- 鄰格重評分的 GLSL 已在 `flat_mv_pack.comp`（§6.9）。CachyOS 已安裝的 2.0.395 是移植前的二進位，這次沒有替換；下次 Linux 建置才會帶上。本機 glslc（不加 `-O`）已編成 SPIR-V。
