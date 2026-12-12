# enc_offload_probe（§VR-ENC-OFFLOAD M1）

在雙 NVIDIA 卡（RTX 5060 Ti 強卡＋GTX 1660 Ti 弱卡）上量「強卡右眼 → 跨卡 →
1660 Ti NVENC」的延遲與吞吐量。**這支程式不碰 server 程式**，只是獨立的量測工具。

## 建置

```bash
bash Sunshine/tools/enc_offload_probe/build.sh
```

- 使用 `build-config.local.cmd` 裡設定的 MSYS2 UCRT64 g++（腳本不會印出也不會改那個檔）。
- NVENC 標頭用 `Sunshine/third-party/nv-codec-headers/include/ffnvcodec/nvEncodeAPI.h`。
- 產出：`temp/dual1212/m1/enc_offload_probe.exe`（靜態連結 C++ runtime）。
- 連結 `d3d12`、`d3d11`、`dxgi`、`d3dcompiler`；NVENC 以 `LoadLibrary nvEncodeAPI64.dll` 載入。

## 用法

```
enc_offload_probe.exe --mode offload|strong|move --format bgra|nv12 --fps 90|120|144
                      --seconds 30 | --frames N [--warmup 30] [--ring 4]
                      [--bitrate-mbps 60] [--preset p1|p2] [--out result.json]
```

- `offload`：強卡編左眼（async），右眼經暫存環＋D3D12 COPY queue 搬進
  cross-adapter shared heap，弱卡只取最新完成的一格、複製成 NVENC 材質後編 HEVC。
- `strong`：基準組，兩眼都在強卡上編（兩個 NVENC session 同時在飛）。
- `move`：只跑搬移與接收，不開 NVENC（用來單獨看 DMA）。
- 選卡：DXGI 列舉、排除 `DXGI_ADAPTER_FLAG_SOFTWARE` 與 VendorId `0x1414`，
  以名稱（預設 `5060`／`1660`）找強弱卡；LUID 只用於記憶體比對、不輸出也不存檔。
  `--strong-index`／`--weak-index`／`--weak-any-vendor` 是除錯用覆寫。

## 量測定義

| 欄位 | 定義 |
|---|---|
| `move_ms_qpc` | 強卡 COPY queue 送出搬移（QPC）→ 跨卡 fence 完成（QPC，獨立監看執行緒） |
| `move_ms_gpu` | COPY queue timestamp query 量到的 GPU 端搬移時間（若驅動支援） |
| `weak_copy_ms` | 跨卡 fence 完成 → 弱卡把共享格複製成 NVENC 材質完成 |
| `weak_encode_ms` | 弱卡 NVENC 送出 → bitstream 取回 |
| `weak_fence_to_output_ms` | 跨卡 fence 完成 → 弱卡 NVENC 輸出（含消費者挑格與複製） |
| `strong_encode_ms` | 強卡左眼 NVENC 送出 → 輸出（送出後才等，與弱卡工作重疊） |
| `e2e_ms` | 來源完成（強卡暫存環 fence）→ 弱卡編碼完成 |
| `dropped` | 「只處理最新一格」跳過的幀數 |
| `header.*` | 64 B slot 標頭的 magic／幀號／尺寸／格式／pitch／CRC 驗證次數與失敗數 |

## 已知限制（**重要**）

跨卡線路固定是 **BGRA8**。D3D12 對 NV12 材質的 placed-footprint 搬移在本機與
測試驅動上不可用：

- `GetCopyableFootprints()` 對 2160×2160 NV12 只回報 **5,529,200 B**
  （pitch 2560 × 2160），小於 NV12 的最小需求 **6,998,400 B**；
- 用這個 footprint 做 `CopyTextureRegion()` 一律 `E_INVALIDARG`（Close 時才回報）；
- D3D12 建立的 NV12 共享材質也無法被 D3D11 `OpenSharedResource1()` 開啟。

因此 `--format nv12` 的量測流程是：BGRA8 跨卡搬移 → 弱卡用 shader 轉成 NV12 →
NVENC 編 NV12。`wire_format`／`encode_format`／`note` 三個 JSON 欄位會把這件事寫清楚，
**不能**把 `move_ms_*` 當成 NV12 的搬移時間（它是 18.80 MB 的 BGRA8 搬移）。

## 授權

- 本目錄程式原創部分：MIT。
- 跨卡共享 heap／fence、暫存環與「只取最新一格」的概念移植自
  [neural-coprocessor](https://github.com/)（MIT，Copyright (c) 2026 Marcelo Guibout）。
  相關檔案的檔頭都有 `SPDX-License-Identifier: MIT` 與修改說明；
  授權全文見 `LICENSE-neural-coprocessor.txt`。
