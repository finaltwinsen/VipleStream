# Linux 虛擬螢幕（§LINUX-VDISP，2026-12-07）

Linux server 在 **KDE Plasma（KWin Wayland）** 上平面串流時，會像 Windows host 的 VDD 一樣：

- 每場平面串流建一個虛擬螢幕 `Virtual-VipleStream`，解析度與更新率照 client 要的；
- 串流期間只留它（設為主螢幕、放在 0,0），**實體螢幕停用**，所有視窗都在虛擬螢幕＝串流畫面裡；
- 串流結束後實體螢幕恢復原狀（開關、模式、位置、主螢幕、縮放、HDR／亮度），視窗回原位。

VR 場次不受影響（VR 走自己的擷取）。

## 怎麼關掉

`sunshine.conf`：

```
linux_virtual_display = disabled
```

預設 `auto`：環境支援就用（`capture` 沒設、`kwin_virtual`、`kms`、`portal` 時）；`capture` 設成 `wlr`、`x11`、`nvfbc`
時不用。不是 KWin（GNOME、wlroots、X11）、`kscreen-doctor` 不在 PATH、或任何一步失敗，都自動退回原本的擷取方式（KMS 等）。
擷取初始化失敗後 10 分鐘內不再試。

`capture = kwin_virtual`：編碼器探測也建虛擬螢幕（平常探測用實體螢幕的擷取；只有除了 XDG portal 之外沒有其他擷取來源時，
探測才會改用虛擬螢幕，避免 portal 跳權限對話框）。

## 怎麼做的

| 步驟 | 做法 |
|---|---|
| 建立 | KWin 的 `zkde_screencast_unstable_v1.stream_virtual_output_with_description`（v4+；v2–3 用 `stream_virtual_output`）。不跳對話框、系統服務也拿得到（KWin 只擋 flatpak／snap）。游標畫進畫面（embedded）。 |
| 擷取 | KWin 交出 PipeWire node，沿用 `portalgrab.cpp` 的 PipeWire→（DMA-BUF→CUDA／記憶體）→編碼路徑，只換「node 從哪來」。不送 maxFramerate。 |
| 更新率 | 協定沒有更新率參數（KWin 以 60 Hz 建立，PipeWire 的上限在串流建立時就固定），而且 KWin 依名稱記住上次的模式。建好後讀回模式，不對就：沒有這個模式時加自訂模式（`addCustomMode … reduced`）→ 切過去 → 關掉 → 同名再建，再讀回核對；仍不對就記 log、照實際模式串流。120 Hz 的 CVT reduced 實際是 119.88 Hz（差 0.5% 內算相符）。 |
| 只留虛擬螢幕 | `kscreen-doctor output.Virtual-VipleStream.priority.1 …position.0,0 output.<實體>.disable`。KWin 會把這組排列記在「有虛擬螢幕」的那組設定裡，之後建立虛擬螢幕時 KWin 自己就會先關實體螢幕。 |
| 輸入 | uinput 絕對座標照 kmsgrab 的做法：虛擬螢幕的位置＋所有開著的輸出的外框（串流期間它是唯一的螢幕，等於 0,0＋自己的大小）。 |
| 收尾 | 最後一個擷取者放開後 3 秒收掉（擷取重建、同模式重連不必重建）。關串流 → KWin 移除虛擬輸出並套用「只有實體螢幕」的排列 → 讀回和標記檔比對，不一致就用 `kscreen-doctor` 改回（模式用目前清單裡大小相同、更新率最接近的編號，KWin 增減輸出時會重編模式編號）。 |

## 實體螢幕一定要回來（三層保護）

1. **標記檔** `~/.config/sunshine/vdisplay_restore.json`（server 設定目錄）：建立虛擬螢幕**之前**寫好實體輸出的設定
   （fsync 後改名）。正常結束、server 正常停止都依它恢復後刪除；server 啟動時看到它（上次沒正常結束）也會先恢復，
   再偵測擷取來源。
2. **看門狗**：建立之前起一個 `/bin/sh` 子行程（`viple-vdisp-watchdog`），stdin 是 server 握著寫端的管道。
   server 被 kill／當掉 → 管道關掉 → 標記檔還在、server 也不在 → 1.5 秒後 `kscreen-doctor output.<實體>.enable …`。
   systemd 停止服務時整個 cgroup 會收到 SIGTERM：看門狗攔下 TERM，等 server 結束（最多 10 秒）再判斷。
   log 在 `~/.config/sunshine/vdisplay_watchdog.log`。
3. **KWin 本身**：server 的 Wayland 連線一斷，KWin 立刻收掉虛擬輸出，並套用「只有實體螢幕」那組排列（就是原狀）。

實測（CachyOS，KWin 6.8.4，兩台實體螢幕，常駐 server）：

| 情況 | 結果 |
|---|---|
| 串流正常結束 | 斷線後約 4 秒（3 秒寬限＋收尾）恢復，與串流前完全相同（含 HDR、亮度）；串流中拖動過的視窗回到原本的實體螢幕與位置 |
| `kill -9` server 主行程 | **約 0.3 秒內 KWin 自己恢復**實體螢幕；看門狗 2 秒後再下一次 enable（rc=0，無害）；systemd 重啟後啟動恢復核對一致並刪掉標記檔 |
| server 當掉（SIGSEGV，開發中遇到） | 同上：KWin＋看門狗恢復，重啟後核對一致 |
| `systemctl restart` 串流中 | 正常停止流程恢復（約 1 秒），標記檔刪除，看門狗沒有動作 |

## 已知限制

- 建立虛擬螢幕要 0.6–11 秒：KWin 先套用記住的排列（實體螢幕關掉要 modeset，實測一次約 4 秒），需要改更新率時還要再建一次。
  client 在這段時間等第一張畫面。
- 只支援 KWin；GNOME 要另做（Mutter 的 `RecordVirtual`）。鎖定畫面、沒有登入 session 時沒有 KWin，退回原本的擷取。
- KWin 會在 `~/.config/kwinoutputconfig.json` 記下 `Virtual-VipleStream` 的模式（含自訂模式）與「有虛擬螢幕時」的排列；
  這是 KWin 自己的紀錄，不影響平常的實體螢幕排列，不要手動刪改（KWin 執行中改檔會被覆蓋）。
- 雙卡：KWin 在哪張卡畫，DMA-BUF→CUDA 就要在那張卡匯入（`cuda.cpp` 用 CUDA 裝置 0）。沒編 CUDA 的建置走記憶體路徑
  （KWin 讀回 CPU、再轉 NV12），1440p 時轉換約 18 ms／幀，會限制到約 48 fps。
- 需要 `kscreen-doctor`（KDE 的 libkscreen 工具，Plasma 預設就有）。

## 程式位置

- `Sunshine/src/platform/linux/kwin_vdisplay.{h,cpp}`：Wayland 連線、建立／關閉、看門狗、標記檔、管理（租約、3 秒寬限）。
- `Sunshine/src/platform/linux/kwin_vdisplay_logic.{h,cpp}`：純邏輯（解析 `kscreen-doctor -j`、標記檔、恢復決策、模式核對、輸入外框），
  單元測試 `Sunshine/tests/linux_vdisplay/`（`bash build.sh`）。
- `portalgrab.cpp` 的 `kwin_virtual_display()`、`misc.cpp` 的 `display()`／`init()`。
- 協定 XML：`Sunshine/third-party/kde-protocols/zkde-screencast-unstable-v1.xml`（plasma-wayland-protocols，LGPL-2.1-or-later）。
- log：`[VIPLE-VDISP]`（見 `docs/log_tags.md`）。
