# Linux VR P1：擷取環與 CUDA NVENC

這是 server 端骨架，還沒接進 `Sunshine/CMakeLists.txt`，也還沒改 `video.cpp`。頭盔與 client 都不在這次範圍。

## 建置與測試

```bash
./Sunshine/tests/linux_vr/build.sh
```

`build.sh` 用系統的 gtest，分別以 `g++` 與 `clang++` 各編一次（`nice -n 15`、`-j 4`），跑完單元測試後，再用 GPU 1 做最多 28 秒的整合測試。

單元測試不開 GPU，涵蓋：

- `InitMsg`／`FrameMsg`／`AckMsg` 與 `Sunshine/tools/linux_vr/runtime/viple_xr_proto.h` 的大小、偏移一致
- `reserved == 0` 一律當成 OpenXR runtime 的左右並排；version >= 1 才認得 present layer 與兩眼分開
- slot 沒 ack 不能重用、重複 ack 不送第二次、斷線後重連換 epoch
- HEVC 碼率、GOP、`forceIntraRefreshWithFrameCnt` 的參數組裝
- §VR-IPC（`test_ipc.cpp`）：控制協定編解碼、握手（版本不符、uid、fd 數）、memfd 封印與傳遞、abstract 擷取 socket、runtime 的擷取轉接。
  只用 abstract socket 與 memfd；`RuntimeClientRealName` 在同一個帳號有 server 正在 VR 場次時自動跳過

- §DUAL-BFAIL（`test_bfail.cpp`）：第二張卡中途壞掉時 layer 的決策（等多久算卡住、停分眼之後哪幾幀不送、立即重連、命令與注入的解析）

`layer_fail_it.sh <layer 輸出目錄> [情境…]` 是 §DUAL-BFAIL 的實機小程式，`build.sh` 不會跑它：用兩張實體卡與真的 layer，注入
第二張卡裝置遺失／卡住／配置失敗、server 命令停分眼，逐像素核對送出的每一張影像，並量畫面停了多久。另有三組變化：第一張卡吃滿（`_busy`）、
停分眼前後每幀停 650 ms（`_hitch`）、壞在載入畫面（`_load`：只送出、不交 XR 幀，要在那段時間內就回報 server）。不開視窗、不用遊戲；
跑在私有的 network namespace，不會碰到同一個帳號的常駐 server。每個情境約 9 秒。

整合測試的外部程式路徑預設是空的。三個都有值才會跑，否則跳過並印出指定方式：

- 環境變數（只有 `build.sh` 會讀）：`VIPLE_SYNTH`、`VIPLE_XR_RUNTIME_A`、`VIPLE_XR_RUNTIME_B`
- CMake cache：`-DVIPLE_SYNTH=`、`-DVIPLE_XR_RUNTIME_A=`、`-DVIPLE_XR_RUNTIME_B=`
- 命令列：`viple_vr_linux_it --synth <viple_synth> --runtime-a <json> --runtime-b <json>`（蓋過 CMake 的預設值）

有路徑時，整合測試會聽一個私人的 `XDG_RUNTIME_DIR`，跑 `viple_synth --mode single`，在 GPU 1 把 SBS 畫面編成約 10 秒的 HEVC。`timeout 28` 只包編碼行程。行程結束、CUDA 關掉之後，`build.sh` 再用 `ffprobe`／`ffmpeg` 檢查尺寸、關鍵幀與解碼錯誤。成品留在系統暫存目錄的 `b6-linux-vr-it-<pid>/capture.hevc`。編碼器要在 synth 還活著時關掉；對方先結束的話，匯入的 Vulkan 記憶體會被抽走，`cuCtxDestroy` 可能卡住。

## 線上協定

Socket：`$XDG_RUNTIME_DIR/viple-vr/capture.sock`，`AF_UNIX` `SOCK_SEQPACKET`。接收端 listen。

`InitMsg` 72 bytes、`FrameMsg` 40 bytes、`AckMsg` 8 bytes，magic `0x56585231`（VXR1）。連線時用 `SCM_RIGHTS` 送 3 個 opaque fd。像素留在 GPU。

`InitMsg.reserved` 的切法（大小不變，舊 runtime 的 0 仍可用）：

| 位元 | 意義 |
| --- | --- |
| 7:0 | version。0 強制 OpenXR + SBS，忽略其他位元 |
| 11:8 | 來源。0 OpenXR runtime，1 present layer |
| 15:12 | 配置。0 一張 SBS，1 這張圖是單眼 |
| 16 | 單眼時 1 代表右眼 |

比 72 bytes 更長的 Init 只讀前 72 bytes。Frame 必須剛好 40 bytes。

P1 仍把整張圖編成一條 HEVC。來源與眼別是後續 `video.cpp` 的中繼資料，這裡不裁切。

## 怎麼接 video.cpp

Windows 的 `display_vr_t::capture()`（`src/platform/windows/display_vr.cpp`）是：

1. `pull_free_image_cb` 拿一張 `img_t`
2. 等 fence，確認 GPU 寫完才 `CopyResource`
3. 填 `img_t::vr`（`video::vr_frame_meta_t`）
4. `push_captured_image_cb`
5. `encode_run` 自己決定 IDR、intra refresh、碼率

Linux 對應關係：

- `CaptureServer::wait_event()` 看到 `Ring`：用 `device_uuid` 找 CUDA 裝置，`NvencCuda::import_ring()`。來源跟編碼尺寸不同時，轉 NV12 順便縮放；換 GPU 才回 `capture_e::reinit`。
- 看到 `Frame`：`pull` 一張圖，把 tick、display time、source、layout 留在平台延伸。slot 保持佔用，不要在 `capture()` 裡 ack。
- encode device 的 `convert()` 呼叫 `convert_slot()`，同步完再 `release()`。這等同 Windows 的 consumed fence。
- 接著 `encode_copied(..., force_idr, force_intra_refresh_frames)`。這兩個旗標仍由 `encode_run` 決定。

不要在 `capture()` 裡直接編碼，否則會繞過 `video.cpp` 的 W-3／V-1。

## 跟規格書的差異

- 線上格式是現有 runtime 的 VXR1（3 個 fd），不是規格書裡未來的 18 fd socket，也沒有 semaphore fd。`cuWaitExternalSemaphoresAsync` 等訊息真的帶 semaphore 再加。
- `NvencCuda` 沒有繼承 `nvenc_base`。參數組裝對齊它的 VR intra refresh，之後要接進 Sunshine 時再把同一組欄位送進 `nvenc_base`。
- 實際編碼只吃 NV12（PTX 轉換）。ARGB／ABGR／ABGR10 只在參數組裝出現，`open()` 會拒絕。
- 這一層還沒進主 CMake，`vr_stub.cpp` 也還沒換掉。換掉 stub 會讓平台回報支援 PCVR，必須跟 `video.cpp` 一起做。
