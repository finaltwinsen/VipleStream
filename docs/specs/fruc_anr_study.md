# 協力補幀對照 Apex Neural Rendering（ANR）畫面生成

> 日期 2026-12-02。任務：參考 ANR 的公開演算法概念，看能不能改進平面與 VR 的協力補幀。
> 平面規格在 [`flat_fruc_server_assist.md`](flat_fruc_server_assist.md)，VR 在 [`vr_fruc_server_assist.md`](vr_fruc_server_assist.md)。
> 本文只使用公開說明。沒有把 ANR、OptiScaler 的程式或權重放進 repo，也沒有改正式補幀程式（F1 正在改平面協力）。
> 「量測」是這次離線原型或我們既有規格裡的數字；「推測」另標。

## 1. 結論

ANR FG 是**遊戲行程裡**的畫面生成。它接在 DLSS Frame Generation 的同一組輸入上（深度、稠密動態向量、可選的無 HUD 畫面與 UI 遮罩、相機矩陣），用很小的網路在 compute shader 裡生出中間幀。官方 repo 的畫面生成本體原始碼標成 coming soon，發行包透過 OptiScaler 換成遊戲的 `nvngx_dlssg.dll`。

這條路**不能取代**我們的串流協力補幀。我們的 host 在編碼前通常只有擷取到的畫面，平面路徑沒有深度、也沒有遊戲向量；client 必須在任何 GPU 上只做位移與混合。ANR 還要遊戲自己 present、自己交 HUD 分離緩衝。帕魯這類有掛勾的遊戲才同時有遊戲向量與深度，那是另一條既有通道，不是這次離線片段能驗證的。

值得借的是公開文獻裡同一類畫面生成已經講清楚的幾件事（ANR 自己的網路公式沒有公開，下面凡是 FSR／DLSS 的步驟都標了出處，不把它說成 ANR 的內部做法）：

1. 靜態介面不要跟著場景向量走。
2. 遮擋處不要把前後兩側平均成鬼影；有深度時用深度決定哪一側，沒有深度時只能用顏色是否對得上。
3. 細物體的向量洞可以用鄰近、且重新對得上亮度的向量補，不能無條件把高信心向量複製進洞。
4. 鏡頭切換要整張放棄插值。我們 2.0.383 的單幀低信心已經做過一版。
5. 延遲要靠少緩衝與限幀，不是靠把神經網路塞進 client。ANR 沒有公開自己的 Reflex。

F1 已經試過、這次不重做的：逐像素「雙向誤差太高就退回未位移的上一張／前後平均」，以及把預設網格改成 8 px。見 `temp/agents/1201/STATUS_F1.md`。本軌的單側取樣是另一個機制：仍使用勝出候選的位移，只是兩側對不上時改畫較銳的那一側。

離線原型（第 7 節，同一支 torch、不是正式 shader）裡，四個變體只有 **server 端的向量膨脹**有淨賺：七段 PSNR 中位數 27.821 → 27.827，文字段 +2.00 dB、補幀幀 VMAF +6.79，其餘段在 −0.02～+0.13 dB。靜態介面保留會打壞捲動文字（−6.6 dB）與慢速平移。遮擋改取單側、以及把內插時間偏向較銳的那張，都沒有讓 flick 贏過重複上一張。授權結論在第 2 節。

## 2. 授權

查核時間 2026-12-02。

| 項目 | 公開事實 | 我們的做法 |
|---|---|---|
| `apex-compute/ANR` | GitHub API `license` 為 `null`。repo 根目錄沒有被 GitHub 辨識的 LICENSE | 沒有複製任何檔案 |
| ANR FG 本體 | README：`Source code: coming soon`。官網比較圖標模型 `r2-w4g05-s0-w96k`，權重 0.17 MB（官網自列） | 不下載、不嵌入權重 |
| 發行包裡的 OptiScaler 原始碼 | README 寫 OptiScaler 為 GPL-3.0，每個 release 另附原始碼。FG V.B18 的資產名是 `anr-fg-V.B18-full-optiscaler-source.zip` | 沒有讀、沒有放進 repo |
| 本 repo 已公開的 `record/` | nr-record／FORMAT.md 描述「遊戲交給畫面生成的輸入」，README 寫 nr-record 本身不含畫面生成 | 只讀 FORMAT.md 的說明，不複製程式 |

沒有授權檔的公開 repo，不構成可以複製程式或權重的許可。媒體報導裡的 “open source” 不是授權條款。GPL-3.0 的 OptiScaler 原始碼不能併進這個專案。

## 3. ANR FG 公開資料整理

### 3.1 它接在哪

README 的安裝方式：下載 `anr-fg-full`（遊戲還沒有 OptiScaler）或 `anr-fg-addon`（已經有），對遊戲 exe 所在資料夾跑安裝程式，然後在遊戲裡打開「有多個選項時的 NVIDIA 畫面生成」。Linux／Steam Deck 要設 `WINEDLLOVERRIDES="dxgi=n,b"`。也就是它活在遊戲進程裡，取代 DLSS-G 的 DLL。

支援的 GPU（README）：NVIDIA RTX 20 與之後、GTX 16；AMD RX 5000 與之後、Steam Deck；Intel Arc A／B。Windows 10／11，以及 Linux／SteamOS 的 Proton。官網另列 Apple M1 以後、macOS 26。跨廠商是因為它用 compute shader 跑自己的網路，不是因為它改寫了我們的串流路徑。

nr-record 可以把遊戲交給畫面生成的輸入無損錄下來，再用 ANR FG 或遊戲自帶的 `nvngx_dlssg.dll` 重放比較。錄製時遊戲只顯示真幀。

### 3.2 輸入

以下是 **遊戲交給 FG 的輸入**（`record/FORMAT.md`，來源 `ngx-dlssg`），不是 ANR 網路內部怎麼用它們。FG 每一張真幀可以有一次或多次呼叫（DLSS-G 每個生成幀一次）。

| 角色 | 必要性（FORMAT.md） | 內容 |
|---|---|---|
| `backbuffer` | 必要 | 含 UI 的畫面 |
| `hudless` | 遊戲有給才有 | 不含 UI 的畫面 |
| `ui`、`ui_alpha` | 遊戲有給才有 | UI 顏色與覆蓋率 |
| `depth` | 必要 | 繪製深度 |
| `motion` | 必要 | 動態向量 |

參數（同一份文件，對應 NGX 名稱）：生成幀的 `index`／`count`、`DLSSG.Reset`（歷史作廢，例如切鏡）、jitter、動態向量縮放與是否已含 jitter、深度是否反轉、near／far／FOV／aspect、相機位置與 up／right／fwd、`ClipToPrevClip`、`PrevClipToClip`、`ViewToClip`、`ClipToView`、HDR。

DLSS-G 整合文件（NVIDIA Streamline `ProgrammingGuideDLSS_G.md`）對這組輸入的公開要求與 FORMAT.md 一致：backbuffer、depth、含相機與動態物體的稠密動態向量是必要的；HUD 畫質依賴 Hudless 與 UI alpha。同一份文件要求畫面生成開啟時降低動態模糊、選單／切場景／改解析度要關掉畫面生成，並且要接 Reflex。Unreal 有 `r.Streamline.DilateMotionVectors`，用膨脹後的動態向量幫助細物體。這些是 NVIDIA 對 DLSS-G 的整合要求。ANR 透過同一個介面吃輸入，不代表它實作了同一套 Reflex。

### 3.3 光流與遊戲向量怎麼融合

**ANR 沒有公開這個公式。** 不可以把別家的步驟寫成 ANR 的做法。

同一類、而且步驟公開的是 AMD FSR 3 Frame Interpolation（GPUOpen FidelityFX Frame Interpolation 1.1.3）：

- 遊戲動態向量先做深度膨脹，再投影到插值幀。優先權：主／次向量、離相機遠近（近處優先）、前後畫面的顏色相似度。
- 另一條是 optical flow（8×8 區塊、亮度金字塔、場景變化旗標）。它的優先權用向量大小與顏色相似度。
- 兩條場各自有洞，用金字塔把鄰近向量補進去。
- 插值時先依去遮擋遮罩混合兩側顏色，再依「哪條向量讓前後顏色更像」在遊戲向量與光流之間混合。
- 剩下的洞用顏色金字塔修。HUD-less 模式會在最後把 UI 補回去。
- 第一張 reset 之後直接複製最新的 back buffer。

FSR 3 的 optical flow 公開說明（FidelityFX Optical Flow）：8×8 區塊、亮度金字塔、場景變化偵測，再沿金字塔搜尋。新的 FSR Frame Generation（RDNA4 的 ML 版，GPUOpen FSR Frame Generation 頁）改成模型預測逐像素運動與外觀，再與動態向量重投影混合。那是 AMD 的模型，同樣不能拿來當 ANR 的結構說明。

我們現在的平面協力只有一條向量：host 用兩張原始畫面做階層區塊比對（L3 窮舉 ±128 px、往上細化、3×3 中位數、16 px 一格）。client 用 6 個候選（4 近格、雙線性、零）選兩側亮度最接近的再平均。沒有第二條光流，也沒有深度。

### 3.4 遮擋與去遮擋

公開文獻裡的做法都靠深度：FSR 用膨脹深度估計插值幀的深度，再做兩張去遮擋遮罩（相對上一張、相對下一張），遮罩說某一側不能用就丟掉那一側。DLSS-G 的輸入本來就含深度。XeSS-FG 的公開整合討論同樣把深度當成必要、而且解析度要跟動態向量一致。

我們的平面路徑沒有深度。現有的代替品是 client 的雙向顏色一致性（兩側亮度差）和 2.0.383 的整張低信心（`low_cell_ratio ≥ 35%`，或 `mean_resid ≥ 0.06` 且 `mean_speed ≥ 3`）。F1 已量過：把「誤差高」再做成逐像素退回上一張，救不了 flick，因為那些幀的聚合訊號與正常幀重疊（`flat_fruc_server_assist.md` §6.7）。

### 3.5 介面與文字

三層，由遊戲是否把 UI 分開決定：

- 有 `hudless`：插值用無 UI 的畫面，最後把 UI 貼回去（FSR 文件寫在 inpainting 之後清理 UI；DLSS-G 文件把 Hudless 與 UI alpha 標成 HUD 畫質的關鍵）。
- 只有合成後的 backbuffer：UI 會跟著場景向量走，文字與準星出現重影。ANR issue #17（Stalker 2 準星）、#27（Cyberpunk 世界空間標記晃動）、#87（Cyberpunk HUD 晃動；提出者認為 HUD-less 時序不對，並說關掉 UI composition 可以避開）。
- 官方對時序的修正在發行說明，不在網路結構：FG V.B18 寫 nr-replay 會修正「HUD-less 顏色晚一張真幀」，讓重放不再落後一張真幀。這是錄製對齊，不是我們能在串流裡拿到的第二張緩衝。

我們拿不到 hudless。能做的近似只有：畫面座標上幾乎沒變的像素，不要用場景向量去拉。捲動文字像素會變，仍走向量。

### 3.6 時間穩定性與場景切換

- `DLSSG.Reset` 與 FSR 的 `reset`：不連續的相機運動時歷史作廢。FSR 在 reset 後的第一張直接複製 back buffer。我們的單幀低信心在 cut 段讓 PSNR 從 srv 的 27.891 升到 srvconf 的 28.130（§6.7，正式 shader）。
- FSR optical flow 另有場景變化偵測（整張亮度結構跳掉）。我們的低信心用的是區塊殘差比例，不是另一條光流。
- 多幀生成（3× 以上）會把同一對真幀拆成多個時間點。官網比較圖有 t = 1/3 與 t = 2/3。我們的產品是 2× 內插（或低延遲外推），沒有 3× 以上的呈現時序。

### 3.7 延遲

畫面生成要等下一張真幀，內插本身就多至少一幀緩衝。DLSS-G 用 Reflex 把 CPU 提交拉晚，抵銷這段緩衝。ANR README 與 FORMAT.md 都沒有描述自己的 Reflex 或 Anti-Lag。

使用者量測（issue #103，HITMAN，RTX 3070，1440p，ANR FG V.B18，PresentMon 2.6，同一地點轉鏡頭 10 秒）：未限幀時顯示約 225 fps、渲染約 113 fps、PC Latency 42.6 ms、GPU 95%；同一設定用 OptiScaler 限到 170 fps 後 PC Latency 27.7 ms、GPU 69%。提出者寫遊戲內 Reflex 開關在這組對照裡沒有拉開差距，並註明無法判斷是 ANR、OptiScaler 還是遊戲。這是單人、單場景的回報，不是我們的量測，也不能當成「ANR 一定把延遲加倍」的通則。

Digital Foundry（2026-11-21，Richard Leadbetter，Ryzen 7 9800X3D + RTX 5070 Ti）文章頁面這次被站台擋住，以下數字來自該文被搜尋索引擷取的段落：Spider-Man 開場 Apex 130.5 fps、DLSS 124.9 fps，PC Latency 41.1 ms（DLSS）對 43.1 ms（Apex）；Cyberpunk 光追 Overdrive 的 3×，DLSS 平均幀時間少 0.85 ms、Apex 的 1% low 少約 13%，PC Latency 50.4 ms（DLSS）對 51.1 ms（Apex）。兩組延遲是兩款遊戲，不是同一段互相矛盾。

我們的內插同樣多一幀。低延遲外推（`srvll`）不加這幀，VMAF（補幀幀）中位數 46.5，低於內插 51.5（§6.2）。這次不把神經網路或第二條光流放進 client，也就不在 client 上再加一整段 GPU 延遲。

### 3.8 已知殘影與其他問題

分開列。原因欄若寫「推測」就不是文件或發行說明裡的句子。

| 現象 | 出處 | 可以確定的事 | 推測（未證實） |
|---|---|---|---|
| 蛛絲、欄杆鬼影比 DLSS 重；2D 元件較乾淨，因為那些元件維持較低更新率 | DF 2026-11-21 段落 | 評測者的目視比較 | 2D 元件可能是模型選擇不插，或是 HUD 遮罩沒覆蓋到 |
| 粒子（火花、葉、雨、煙）慢動作 | issue #85，Cyberpunk，GTX 1650 | 使用者描述 | 粒子沒被動態向量覆蓋，生成幀沿用了附近的慢速向量。ANR 沒有公開這個結構 |
| 準星、世界空間 UI、HUD 晃動 | #17、#27、#87 | 使用者描述；#87 提到 HUD-less 時序。V.B18 發行說明確認錄製裡 HUD-less 會晚一張真幀，重放端已修 | 遊戲本體的 HUD-less 仍可能對不齊 |
| 畫面兩側垂直殘影、角色鬼影、陰影棋盤格 | #50 黑神話、#51 FF16、#94 Forza、#7 飛行模擬器陰影比 XeFG 重 | 使用者描述 | 快甩超出向量、或陰影／反射沒有進動態向量 |
| 未限幀時 PC Latency 約加倍，限幀後回到接近一幀的成本 | #103 | 該使用者的 PresentMon 表 | 遊戲的 Reflex 標記沒進到驅動；提出者自己也說分不清責任 |

官網自測（8 段 4K，ANR 減 DLSS，95% 區間；這是廠商數字，不是我們量的）：

| 模式 | CGVQM-5 | ColorVideoVDP（JOD） | PSNR dB |
|---|---|---|---|
| 2× | +2.93 [1.23, 4.85] | +0.48 [0.18, 0.86] | +2.62 [1.36, 3.77] |
| 3× | +4.18 [1.84, 6.87] | +0.50 [0.19, 0.90] | +2.67 [1.41, 3.84] |
| 4× | +5.00 [2.19, 8.25] | +0.51 [0.19, 0.93] | +2.66 [1.42, 3.81] |
| 5× | +5.34 [2.37, 8.80] | +0.51 [0.19, 0.94] | +2.66 [1.42, 3.82] |
| 6× | +5.67 [2.44, 9.37] | +0.51 [0.19, 0.94] | +2.69 [1.44, 3.86] |

官網 GPU 時間（RTX 5090、3840×2160，廠商數字）：2× 每個生成幀 1.01 ms（DLSS 1.26 ms）；4× 每個生成幀平均 0.61 ms（DLSS 0.82 ms）。權重 0.17 MB。

FSR 3.1.6 記憶體（AMD 自列，RX 9070 XTX，不含 swapchain）：4K 457 MB、1440p 214 MB、1080p 124 MB。拿來對照「神經或光流 FG 的工作集」，不是 ANR 的數字。

## 4. 我們已經有的，以及這次故意不重做的

平面（§FLAT-FRUC-SRV）：host 在編碼前對原始畫面做階層區塊比對，16×16 一格，MED＋Exp-Golomb，約 1.9～4.7 Mbps（中位數 2.3）。client 只做 6 候選加權位移。離線 7 段中位數：內插 VMAF（補幀幀）51.5、PSNR 27.89；repeat 43.6／25.35。逐段弱點（補幀幀 VMAF）：flick 40.1（repeat 47.0）、fastpan 31.4（repeat 32.7）。正式 shader 的 flick PSNR 25.410，repeat 26.047。

VR（§VR-FRUC-SRV）：host 扣掉頭部旋轉後只送殘差，1/8 網格，頭盔無深度 4-tap。R2 離線：`tt_still` VMAF 88.25、`tt_sine2` 12.70。遊戲有掛勾向量時，遊戲向量優先。

F1（進行中，不重做）：逐像素遮擋門檻（誤差高就改畫上一張、前後平均或平滑混回）與 8 px 預設。實驗 shader 留在 `temp/agents/1201/f1/`，沒有進正式程式。整張聚合門檻也掃過，救不了 flick。

## 5. 可借鏡的技術

排序在第 7 節按這次原型的實測調整。下表的「預期」在量測完成前是推測；量到的數字以第 7 節為準。

### 5.1 靜態介面留在真實幀（`uihold`）

- 原理：畫面座標上 |上一張 − 下一張| 很小的像素，直接抄上一張真幀。對應「UI 不進插值」在沒有 HUD 緩衝時的近似。捲動文字的像素會變，仍走位移。
- 輸入：server 與 client 都有的兩張畫面。不需要深度。
- 改哪裡：client。零額外頻寬。
- 預期：靜態字幕、準星、血條少鬼影。
- 成本：每個像素一次絕對差，相對現有 warp 可忽略。
- 風險：慢速平移的平坦區會被誤判成靜止，貼住上一張。門檻要小（這次試 4／8／12，8-bit）。

### 5.2 遮擋時改畫較銳的那一側（`oneside`）

- 原理：6 候選軟混合照舊。勝出候選的兩側亮度差超過 τ 時，不平均，改畫梯度較大的那一側。這和 F1 的「退回沒有位移的上一張」不同：物體仍停在插值位置，只是不把露出的背景和前景拌在一起。
- 輸入：兩張畫面。沒有深度，所以不能做 FSR 那種近處優先。
- 改哪裡：client。零額外頻寬。
- 預期：遮擋邊緣的半透明鬼影減少。flick 不一定變好，因為那裡的問題是中間真幀接近上一張、而不是兩側拌在一起。
- 成本：多一次梯度取樣。正式 shader 裡應只在誤差超過 τ 的像素做。
- 風險：兩側都銳時選錯邊；粒子這種兩邊都不穩的區域可能更碎。τ 試了 0.08 與 0.12（亮度 0..1）。

### 5.3 用亮度重新打分的向量膨脹（`dilate`）

- 原理：FSR／DLSS 會把動態向量往遮擋洞膨脹。我們沒有深度，不能「近處覆蓋遠處」。代替做法：每一格看自己和 8 個鄰格，在 L1（1/2 解析度、8×8 視窗）重算代價，只有鄰格明顯更低（差超過 0.002）才採用。邊界一圈不動，卷繞過來的對側向量不參與。
- 輸入：host 已經有的兩張原始畫面與同一張向量格。
- 改哪裡：server。網格仍是 16 px，量化與封包格式不變。頻寬會變，因為向量值變了。
- 預期：細桿、遮擋邊界少幾個整格的錯向量。
- 成本：每對多一次 9 候選的 L1 視窗。正式 compute shader 應遠小於再跑一層金字塔。頻寬見第 7 節。
- 風險：平滑區的代價打平，膨脹把正確的小向量換成鄰格的大向量。門檻就是為了這個。

### 5.4 高頻能量把內插時間偏離 0.5（`blurbias`）

- 原理：flick 的災難幀是運動模糊不對稱（中間真幀幾乎等於較銳的那張）。若上一張的高頻能量明顯高於下一張，把 t 從 0.5 往上一張偏（係數 0.35，夾在 0.15～0.85；|平衡| < 0.08 則維持 0.5）。
- 輸入：兩張畫面的全圖高頻能量。client 或 server 都算得了。這次放在 client，不送額外資料。
- 預期：只有在「repeat 贏過 base 的幀」與「base 贏的幀」的平衡值分開時才有用。若重疊，就和 F1 的聚合訊號一樣不能當閘門。
- 成本：兩次 5×5 盒狀濾波。
- 風險：正常平移被拉向某一側，整段 PSNR 下降。

### 5.5 有掛勾時用遊戲深度與遊戲向量（這次沒有原型）

- 原理：帕魯這類掛勾已經能送遊戲向量與深度。那時候才做得到 FSR 的近處優先膨脹與去遮擋遮罩，而不是第 5.2、5.3 節的顏色近似。
- 輸入：遊戲向量、深度。平面 7 段與這次的 VR rawdump 都沒有。
- 改哪裡：server 估計改為「遊戲向量優先、區塊比對補洞」；client 的選格改看深度。VR 規格已寫遊戲向量優先。
- 預期：遮擋邊緣與細物體。快甩若遊戲向量本身正確，搜尋半徑不再是上限。
- 成本：深度若逐像素送出，頻寬遠高於現在的向量格。實務上只在 host 用深度做膨脹，線上仍只送向量。
- 風險：遊戲向量的座標與我們的方向約定不一致會整段拉錯。要有該遊戲的離線片段才做。

### 5.6 不採用的

- 把 ANR 或任何神經 FG 放進 client：沒有授權、權重不能複製、client 的預算是內顯一個 warp pass。官網 0.17 MB 是權重大小，不是執行時的工作集；FSR 3 在 1080p 就要 124 MB 量級的緩衝。
- 在沒有姿態的片段上重做「相機矩陣當搜尋原點」。VR 已經扣頭部旋轉。平面快甩可能超出 ±128 px，但 flick 的真值常常更接近上一張，把搜尋起點再往運動方向推，推測會更差。這次不做成原型。
- 讀 OptiScaler 來抄 HUD 修復或注入方式。不做遊戲注入，也不做反作弊規避。

## 6. 離線原型

腳本：`tools/fruc_anr_proto.py`。結果：`tools/fruc_anr_proto_results.json`。不改 `srvfruc_proto.py`、不改 shader、不跑 `fruc-offline`（會碰到 F1 正在改的建置）。

做法：匯入現有 torch 區塊比對後把網格設為 16 px、L3 搜尋 ±16（全解析度 ±128 px），量化之後才位移。位移是與正式 shader 同一類的 6 候選軟混合（誤差用半解析度亮度，σ = 0.03），不是 D3D11 shader 的逐位元復刻。PSNR／SSIM 用 `fruc_metrics` 的 uint8、255 尺度，幀窗是奇數幀 3、5、…、n−2（61 張時 29 張），與 `srvfruc_eval.py` 相同。

VMAF 用 libvmaf、120 fps、yuv420p。整段重建＝偶數張用真幀、奇數張用該方法的結果、沒有合成的奇數張（第 1 張）重複前一張。`vmaf_interp` 只平均幀號落在評分窗裡的逐幀分數；`vmaf_seq` 是含真幀的整段平均，數字會比較高。正式表上的「VMAF（補幀幀）」對這次的 `vmaf_interp`，「VMAF（整段）」對 `vmaf_seq`。torch 與 D3D11 的絕對值可以差零點幾 dB，解讀用同一支腳本裡的差值。

四個變體都在第 5 節。`match_ms`／`warp_ms` 是這支 Python 在開發機上的牆鐘，不是 shader 的 GPU timestamp。頻寬是量化後走與線上相同的差分＋ZigZag＋LZ4，換算 60 fps 的 kbps。

VR：`temp/agents/1201/r1/offline/` 的 `tt_still` 與 `tt_sine2` rawdump，左眼縮到 720×720，預設 12 對，不算 VMAF。dump 沒有姿態，**沒有扣頭部旋轉**。`tt_sine2` 的數字不能跟 R2 的 12.70 VMAF 比。`tt_still` 才是頭部靜止的對照，而且解析度也不同，只看同一支腳本裡的差值。

開發機 RTX 3060。行程優先權 Below Normal，torch 執行緒不超過一半核心。沒有使用 host。

## 7. 原型量測

2026-12-02，開發機 RTX 3060，`tools/fruc_anr_proto_results.json`。裝置 `cuda`，網格 16，L3 ±16，每段 29 張補幀幀。整段牆鐘 3293 秒（含 6 次 VMAF × 7 段，以及 VR）。`match_ms` 平均 137～144（只有區塊比對）。`warp_ms` 平均 115～117，裡面含這支腳本的三次全圖位移（單側路徑、膨脹、模糊偏向），不是正式 shader 的一次 pass，也不能拿來跟規格裡的 0.20 ms／2.5 ms 比。

### 7.1 原型對得上既有評分的程度

重複上一張的補幀幀 VMAF 與 `round-1201-fruc-srv/report.md` 逐段到小數點後一位都相同（particles 43.59、slowpan 59.88、pan 35.56、fastpan 32.69、flick 47.00、text 0.00、cut 43.68）。flick 的 repeat PSNR 26.047 與 §6.7 的正式 shader 數字相同。評分窗與 VMAF 算法對得上。

同一支腳本的 base（軟混合）對正式 shader 的 srv 補幀幀 VMAF：particles 58.38（shader 59.8）、slowpan 74.86（72.9）、pan 54.41（51.5）、fastpan 31.28（31.4）、flick 40.18（40.1）、text 79.67（52.6）、cut 49.46（49.3）。除了文字段，差距大約 ±3。文字段這支 torch 軟混合比正式 shader 高很多（PSNR 24.840 對 shader 的 20.537）。原因沒有在這次拆開；可能差在 shader 的硬選候選與 3×3 中位數。下面的差值都是相對這支腳本的 base，不是相對正式 shader。

torch `srvbm` 沒有正式 shader 的 3×3 中位數。向量較碎，這支腳本算出的線上 kbps 是 2.4～16.7 Mbps，高於規格的中位數 2.3 Mbps。**頻寬只比較同一張向量膨脹前後**，不拿這個絕對值當線上預估。

### 7.2 七段畫質

PSNR 是補幀幀平均。VMAF 是補幀幀平均（`vmaf_interp`）。Δ 相對 base。

| 段 | repeat PSNR／VMAF | base PSNR／VMAF | ui8 ΔPSNR／ΔVMAF | oneside08 ΔPSNR／ΔVMAF | dilate ΔPSNR／ΔVMAF | blurbias ΔPSNR／ΔVMAF |
|---|---|---|---|---|---|---|
| particles | 25.349／43.59 | 28.573／58.38 | −0.028／+0.34 | −0.377／−0.46 | −0.007／+0.02 | 0／0 |
| slowpan | 31.745／59.88 | 36.626／74.86 | −1.781／−5.15 | −0.047／−0.01 | +0.037／+0.08 | −0.140／−0.33 |
| pan | 24.439／35.56 | 29.794／54.41 | −1.023／−4.93 | −0.068／−0.09 | +0.126／+0.34 | −0.005／−0.06 |
| fastpan | 21.143／32.69 | 23.093／31.28 | −0.185／−0.27 | −0.210／−0.01 | +0.062／+0.17 | −0.035／−0.07 |
| flick | 26.047／47.00 | 25.379／40.18 | −0.038／−0.23 | −0.124／+0.01 | −0.023／−0.01 | −0.069／+0.06 |
| text | 12.942／0.00 | 24.840／79.67 | −6.644／−52.85 | −0.030／0.00 | **+2.001／+6.79** | 0／0 |
| cut | 25.860／43.68 | 27.821／49.46 | −0.124／−0.36 | −0.249／−0.21 | +0.006／+0.04 | −0.041／+0.01 |

七段 PSNR 中位數：base 27.821，dilate 27.827，ui8 27.697，oneside08 27.572。補幀幀 VMAF 中位數：base 54.41，dilate 54.75，repeat 43.59。中位數幾乎不動。膨脹的收益集中在文字段。

門檻 4 與 12 的靜態保留、τ = 0.12 的單側，方向與上表相同，幅度介於「更嚴」與「更鬆」之間（ui4 在 text 仍是 −6.59 dB）。完整格子在 JSON。

膨脹換掉的格子比例：text 23.2%，fastpan 9.0%，flick 8.2%，其餘段 4.0～5.0%。觸發單側（τ = 0.08）的像素：fastpan 3.1%，cut 1.7%，particles 1.2%，flick 1.5%，pan／text 0.2%，slowpan 0.02%。不是沒觸發。

### 7.3 頻寬與 flick 的模糊假說

原型 kbps（60 fps，同一套差分＋LZ4；膨脹沒有加欄位）：

| 段 | base | dilate |
|---|---|---|
| particles | 9592 | 9557 |
| slowpan | 12704 | 12641 |
| pan | 13539 | 13423 |
| fastpan | 16671 | 16547 |
| flick | 16353 | 16284 |
| text | 2358 | 2211 |
| cut | 11481 | 11428 |

膨脹後每一段都略低，沒有多送資料。絕對值偏高的原因見 7.1。

flick 有 10／29 張是 repeat 的 MSE 低於 base。這些張的高頻平衡中位數 −0.105，base 贏的張是 +0.059（正值代表上一張比較銳）。兩群分得開，所以「模糊不對稱」這個訊號存在。把 t 偏向較銳的那張之後，flick PSNR 27 張平均從 25.379 降到 25.310，VMAF 40.18 → 40.24，仍然低於 repeat 的 26.047／47.00。訊號在，方向不對：災難幀的真值靠近比較糊的上一張，不是比較銳的下一張。fastpan 也分得開（repeat 贏的中位數 −0.120），整段一樣沒有賺。這是量到的否定，不是門檻沒掃完。

### 7.4 VR（12 對、左眼 720、未扣頭部旋轉、無 VMAF）

只看同一支腳本的差。不能跟 R2 的 `tt_still` 88.25、`tt_sine2` 12.70 比（那個是 1440、有扣旋轉、整段 VMAF）。

| 片段 | repeat | base | ui8 Δ | oneside08 Δ | dilate Δ |
|---|---|---|---|---|---|
| tt_still | 33.124 | 42.491 | −0.380 | −0.216 | +0.119 |
| tt_sine2 | 31.638 | 44.247 | −3.861 | −0.081 | +0.412 |

`tt_sine2` 的畫面裡仍含頭部旋轉。靜態保留在整片一起動的時候掉 3.9 dB，和平面慢速平移的失敗是同一類。膨脹在這 12 對上仍是正的。樣本只有開頭 12 對。

### 7.5 量測結論

- **向量膨脹**：唯一通過「沒有一段 PSNR 退超過 0.10 dB」的變體。文字段是實質收益。flick、fastpan 的 VMAF 仍然低於 repeat（40.17 對 47.00、31.45 對 32.69）。
- **靜態介面保留**：捲動文字、慢平移、平移、未扣旋轉的轉頭都變差。畫面座標上的小差異蓋不住「看起來沒動、其實在捲」的像素。
- **單側取樣**：有觸發，PSNR 每段都略降，flick 沒有因此贏過 repeat。
- **模糊偏向**：flick 的高頻平衡分得開，偏向較銳的一側沒有提高 PSNR。

## 8. 建議下一步

依第 7 節的實測，效益高的在前：

1. **等 F1 的正式程式落地後，在 server 的區塊比對末尾加「鄰格 L1 重打分」**，再交 `fruc-offline` 重測文字段與另外六段。這次的 +2 dB 是在沒有 3×3 中位數的 torch 向量上量的；shader 已經做過中位數，文字段的正式數字（VMAF 52.6）也比這支 torch 的 base（79.67）低，所以增益能不能留下要重測，不能把 26.841 寫進版本說明。線上格式不用改。重測時同時看 kbps，這次原型是略降。
2. **不要做靜態像素保留、不要做這次的單側取樣、不要做全圖模糊偏向。** 三個都量過，沒有一段值得換進 shader。F1 的逐像素退回與這次的單側都沒有讓 flick 贏過 repeat。FL2（2026-12-03，`flat_fruc_server_assist.md` §6.10）接著量了高頻平衡、運動區高頻、多幀加速度與時間比例：真值相位（half）分得開，兩張接收幀上的訊號分不開。不退步的最佳門檻 flick 只到 25.745，repeat 是 26.047。這批片段沒有 Present 時間戳，時間比例沒有可採用的實測。
3. **帕魯（或任何有掛勾的遊戲）另錄一段帶深度與遊戲向量的離線片段**，再試近處優先的膨脹與去遮擋。這次的七段與兩段 VR dump 都沒有這些輸入。深度留在 host，線上仍只送向量格。
4. **不把神經畫面生成放進 client。** 沒有可用的授權，權重不能複製，client 的預算仍是任何 GPU 的一次位移。

不部署、不改 host／頭盔／CachyOS 上已安裝的版本。這次沒有拿 host.lock。

## 9. 資料來源

- ANR repo README：<https://github.com/apex-compute/ANR>
- 授權欄位（GitHub API，2026-12-02，`license` 為 null）：<https://api.github.com/repos/apex-compute/ANR>
- 輸入格式：<https://github.com/apex-compute/ANR/blob/main/record/FORMAT.md>
- 官網（畫質表、GPU 時間、權重 0.17 MB、模型標籤）：<https://apexcompute.com/neural-rendering>
- FG V.B18 發行說明（HUD-less 晚一幀、OptiScaler 原始碼標 GPL-3.0）：<https://github.com/apex-compute/ANR/releases/tag/FG-V.B18>
- Issues：[#17](https://github.com/apex-compute/ANR/issues/17)、[#27](https://github.com/apex-compute/ANR/issues/27)、[#50](https://github.com/apex-compute/ANR/issues/50)、[#51](https://github.com/apex-compute/ANR/issues/51)、[#85](https://github.com/apex-compute/ANR/issues/85)、[#87](https://github.com/apex-compute/ANR/issues/87)、[#94](https://github.com/apex-compute/ANR/issues/94)、[#103](https://github.com/apex-compute/ANR/issues/103)
- Digital Foundry，2026-11-21：<https://www.digitalfoundry.net/features/apex-neural-rendering-can-independent-devs-beat-dlss>（本文第 3.7、3.8 節的 DF 數字來自該文被索引的段落；頁面本身這次沒有取回全文）
- NVIDIA Streamline DLSS-G 程式指南：<https://github.com/NVIDIAGameWorks/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md>
- AMD FSR 3 Frame Interpolation：<https://gpuopen.com/manuals/fidelityfx_sdk/techniques/frame-interpolation/>
- AMD FSR 3 Optical Flow：<https://gpuopen.com/manuals/fidelityfx_sdk/techniques/optical-flow/>
- AMD FSR 3.1.6 記憶體表：<https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation/>
- FSR Frame Generation（ML 版）說明：<https://gpuopen.com/amd-fsr-framegeneration/>
- 我們的量測：`docs/specs/flat_fruc_server_assist.md` §6、`docs/specs/vr_fruc_server_assist.md` §7、`scripts/benchmark/results/round-1201-fruc-srv/report.md`
