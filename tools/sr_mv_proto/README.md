# Server 動態向量時間性超解析度離線原型 (`tools/sr_mv_proto`)

用於驗證「server 端編碼前計算動態向量 + 低解析度子像素抖動 + client 端 TAAU 時間累積超解析度」之畫質、頻寬與壓縮衝擊的離線原型工具。

## 檔案說明
- `sr_mv_proto.py`：PyTorch (CUDA) + ffmpeg 離線原型與評測腳本。包含：
  - 1080p -> 720p 子像素抖動降採樣（`none` / `halton8` / `qpel4`；`bicubic` 抗鋸齒核 / `sharp` 點對齊核）。
  - Server 端原始畫面階層區塊比對動態向量估計（與 `Sunshine/src_assets/windows/assets/shaders/directx/flat_mv_cs.hlsl` 一致）及 `flat_mv_wire.h` 位元精確 SEI 位元組估算。
  - Client 端 TAAU 時間累積超解析度（Catmull-Rom anti-ringing 重投影、un-jittered 雙三次重建、YCoCg Variance Clipping、切鏡與遮蔽重設）。
  - 統一透過 ffmpeg BT.709 管線計算 `vmaf_v0.6.1`、`vmaf_v0.6.1neg` 與 `psnr_y`。

## 執行方式
請使用專案的基準測試虛擬環境並以低優先權執行（所有路徑相對於 repo 根目錄）：

```powershell
# 1. 無壓縮上界診斷 (Sanity Check)
& scripts\benchmark\.venv\Scripts\python.exe scripts\benchmark\layered\lowprio.py tools\sr_mv_proto\sr_mv_proto.py sanity

# 2. 抖動對編碼器碼率的影響 (ConstQP)
& scripts\benchmark\.venv\Scripts\python.exe scripts\benchmark\layered\lowprio.py tools\sr_mv_proto\sr_mv_proto.py jitter-codec

# 3. 同總碼率端到端主實驗 (hevc_nvenc)
& scripts\benchmark\.venv\Scripts\python.exe scripts\benchmark\layered\lowprio.py tools\sr_mv_proto\sr_mv_proto.py e2e --vis-dir temp\sr_mv\vis
```
