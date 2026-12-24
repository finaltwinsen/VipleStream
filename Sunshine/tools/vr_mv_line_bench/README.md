# 主機向量細線離線基準（vr_mv_line_bench）

不連網路、不開 GPU，只用 `Sunshine/src/platform/linux/vr_mv_est_core.h` 的 CPU 路徑，在
2304×2304 的程式產生畫面上比較四種做法。主機 CUDA 與 Windows D3D11 shader 用的是同一套
估計核心（單顯卡走 CUDA，SteamVR D3D11 那條路走 `vr_mv_cs.hlsl`）。

## 場景

- 每眼 2304×2304，低對比紋理背景（值雜訊，幅度 `bg_amp`，預設 0.20）＋淡色細線（1.5 px 厚、
  幅度 `line_amp`，預設 0.15），細線斜率可設 0～10 度。
- 背景與細線分開移動（預設背景每格 (16,16) px、細線 (16,8) px）。
- 每格加上像素高斯雜訊與 8×8／16×16 區塊誤差，再量化成 8-bit（`noise=1/2/3` 三級）。
- 量測格是 1/8 亮度網格；評估時細線格取目前這張細線經過的列，背景排除細線上下各 1 格與邊界。

## 建置與執行

```bash
export PATH=/c/msys64/ucrt64/bin:$PATH
g++ -O2 -std=c++17 Sunshine/tools/vr_mv_line_bench/bench.cpp -o bench.exe
./bench.exe <slope_deg> <noise 0..3> <line_amp> <bg_amp> <bg_dx> <bg_dy> <line_dx> <line_dy> [runs] [ridge_th] [noise_ref] [noise_k] [scene]
```

`scene` 省略或填 `line` 是淡色細線；`text`（密集文字筆畫）、`grass`（細碎草地紋理）、
`fence`（密集水平橫桿與垂直木條）是候選格壓力場景，整張畫面照 `bg_dx/bg_dy` 移動，
輸出只看 `bgOK%`、`costCalls` 與 `cand%`。

例如主要情境（斜率 0 度、noise 1、背景 (16,16)、細線 (16,8)）：

```bash
./bench.exe 0 1 0.15 0.20 16 16 16 8 1 0.008 0.015 2.0
```

## 四種變體

- `base`：修改前的整格 L3 細修（指數 ±2/±3 格、步長 1 格、拋物線取樣距 1 格）。
- `A_noise`：依局部雜訊調整對比門檻（乾淨列估局部粗糙度，低雜訊區同時降低進場與接受門檻）。
- `B_quarter`：只在細線候選格（5 格亮脊 > 0.008 且 ≥ 2×局部雜訊，且局部雜訊 ≤ 0.02）改用 1/4 格網格
  （先 0.5 格掃 ±2 格、再 ±0.25 格微調），其他格維持原路徑；與現行核心逐格核對相同。
- `C_grad`：細線候選格改沿梯度法向量搜尋，沿線分量取鄰格。

## 輸出欄位

- `lineOK%`：細線格向量（L3 格）誤差 ≤ 0.75 格的比例。
- `lineBr%`：扣掉沿線（法向）位移誤差 > 0.5 格的比例（細線斷裂比例）。
- `lineZ%` / `lineBG%`：細線格輸出零向量 / 被背景向量拉走而錯的比例。
- `bgOK%` / `bgBad%` / `bgNZ%`：背景格向量正確、錯誤、非零的比例（背景靜止時 `bgNZ` 就是背景誤動）。
- `msCPU`：單眼估計在 CPU 上的毫秒（只是相對成本參考，非 GPU 時間）。
- `costCalls`：本格所有 `cost_3x3`（每次 9 個取樣）呼叫次數，和 GPU 取樣量成正比。
- `cand%`：細線候選格比例。

工具內註解說明了每一種變體的實作；`B_quarter` 與正式核心的差異會印在 stderr。
