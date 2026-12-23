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
建立或擷取初始化失敗後退回原本的擷取一段時間再試（連續失敗 1、3、10 分鐘；見下面「建不起來的時候」）。

`capture = kwin_virtual`：編碼器探測也建虛擬螢幕（平常探測用實體螢幕的擷取；只有除了 XDG portal 之外沒有其他擷取來源時，
探測才會改用虛擬螢幕，避免 portal 跳權限對話框）。

## 怎麼做的

| 步驟 | 做法 |
|---|---|
| 建立 | KWin 的 `zkde_screencast_unstable_v1.stream_virtual_output_with_description`（v4+；v2–3 用 `stream_virtual_output`）。不跳對話框、系統服務也拿得到（KWin 只擋 flatpak／snap）。游標畫進畫面（embedded）。 |
| 擷取 | KWin 交出 PipeWire node，沿用 `portalgrab.cpp` 的 PipeWire→（DMA-BUF→CUDA／記憶體）→編碼路徑，只換「node 從哪來」。不送 maxFramerate。取張對準畫面到達的時刻（虛擬螢幕的更新率是串流幀率的整數倍時；`portal_pace.h`，§PORTAL-PACE），對不上才照串流幀率的計時器。 |
| 更新率 | 協定沒有更新率參數（KWin 以 60 Hz 建立，PipeWire 的上限在串流建立時就固定），而且 KWin 依名稱記住上次的模式。建好後讀回模式，不對就：沒有這個模式時加自訂模式（`addCustomMode … reduced`）→ 切過去 → 核對 → 另外開一條串流錄這個輸出（見「換模式不重建」；開不起來才關掉、同名再建）；仍不對就記 log、照實際模式串流。120 Hz 的 CVT reduced 實際是 119.88 Hz（差 0.5% 內算相符）。 |
| 只留虛擬螢幕 | `kscreen-doctor output.Virtual-VipleStream.priority.1 …position.0,0 output.<實體>.disable`。KWin 會把這組排列記在「有虛擬螢幕」的那組設定裡，之後建立虛擬螢幕時 KWin 自己就會先關實體螢幕。 |
| 輸入 | uinput 絕對座標照 kmsgrab 的做法：虛擬螢幕的位置＋所有開著的輸出的外框（串流期間它是唯一的螢幕，等於 0,0＋自己的大小）。 |
| 收尾 | 最後一個擷取者放開後 3 秒收掉（擷取重建、同模式重連不必重建）。關串流 → KWin 移除虛擬輸出並套用「只有實體螢幕」的排列 → 讀回和標記檔比對，不一致就用 `kscreen-doctor` 改回（模式用目前清單裡大小相同、更新率最接近的編號，KWin 增減輸出時會重編模式編號）。 |

## 開場不卡（§LINUX-VDISP-ASYNC，2.0.464 起）

建立虛擬螢幕要 0.6–11 秒（KWin 先套用記住的「有虛擬螢幕」排列、關實體螢幕要 modeset 約 4 秒；2.1.188 以前更新率和上次不同時還要
改模式再重建一次）。2.0.462 在擷取執行緒上同步建立，這段時間編碼器建不起來、client 一張畫面都收不到；
moonlight-common-c 的首幀逾時是 10 秒（`FIRST_FRAME_TIMEOUT_SEC`），外網 client 會先斷線或使用者看著白色方塊自己按結束
（12-07 實例：CONNECTED 後 10.9 秒 DISCONNECTED；另一次 6 秒時使用者按 Ctrl+Alt+Shift+Q）。

現在需要新建或改模式時在背景執行緒建立，擷取端先照 client 要的大小、假設虛擬螢幕是唯一的螢幕（0,0）立刻回去，
編碼器照最低幀率送黑畫面；建好後才接 PipeWire。實際大小或輸入外框和假設不同（模式沒改成、實體螢幕沒關掉）時
重建一次 display（那時虛擬螢幕已在，接上是立刻的）。實測（CUDA 建置）：CLIENT CONNECTED → 第一張畫面（IDR）
**95–105 ms**；真正的桌面畫面約 4.5 秒後出現。

不採用「依模式取不同名稱」：實測 KWin 把所有虛擬輸出都對到同一筆沒有 EDID 的輸出紀錄（同一個 uuid），名稱不同
也套用上一次的模式與排列，無法每種模式各記一份。

## 換模式不重建（§KWIN-MODE-INPLACE，2.1.189 起）

開場的解析度或更新率和上次不同時，以前黑畫面平常 5–6 秒、最久看過 15 秒。時間線：

| 步驟 | 等什麼 | 是真的在等 KWin 嗎 |
|---|---|---|
| 等上一個虛擬螢幕收完（上一場剛結束時） | 管理者的鎖 | 是（KWin 移除輸出、打開實體螢幕） |
| 收掉舊模式的虛擬螢幕（3 秒寬限內換模式） | 輸出消失、實體螢幕恢復 | 是，但**不必要** |
| 讀輸出清單、寫標記、起看門狗 | `kscreen-doctor` 一次 | 是（幾十到幾百毫秒） |
| 建立虛擬輸出 | `created` 事件 | 是（KWin 關實體螢幕要 modeset，最久的一段） |
| 加自訂模式、切模式 | `kscreen-doctor` 二到三次 | 是（輕） |
| 關掉虛擬輸出、同名再建 | 輸出消失＋第二個 `created` | 是，但**不必要**：關掉的瞬間 KWin 打開實體螢幕，再建時又關一次，多兩次 modeset |
| 只留虛擬螢幕 | `kscreen-doctor` 至少一次 | 已經是這樣時不必要 |
| 接 PipeWire、等第一張畫面 | 協商、第一張影像 | 是（幾十毫秒） |

要重建的原因只有一個：串流的更新率上限在開始錄的那一刻固定。所以改成**虛擬輸出留著，改完模式後用
`zkde_screencast_unstable_v1.stream_output` 另外開一條串流錄這個輸出**，上限就是新的模式。建立虛擬輸出的那一條只負責讓輸出
存在（關了它 KWin 就收掉輸出），沒有人讀就不花力氣。3 秒寬限內換模式、而且沒有別的擷取者時也走這條路，實體螢幕不必打開又關掉。
還有別的擷取者時照舊收掉再建：KWin 會讓虛擬輸出跟著主串流的消費端改大小，舊的擷取者會把模式改回去。

不行的時候照舊關掉再建，client 只是多看一下黑畫面：KWin 明確拒絕、連續兩次沒有回應（每次最多 3 秒）、接不上 PipeWire、
或接上 5 秒沒有任何一張畫面。後兩種會重建一次擷取，不算虛擬螢幕失敗（不退回一般擷取）。確定不行之後，這個 server 行程就不再試。
規則在 `kwin_vdisplay_policy.h`（`inplace_t`）。

等輸出清單變成要的樣子時，兩次 `kscreen-doctor` 之間從 150 ms 改成 50 ms；建好就已經只剩虛擬螢幕時不再多讀一次。
KWin 真的慢的時候等待上限都和以前一樣。

剩下的黑畫面大半是第一次建立時 KWin 關實體螢幕的 modeset，我們縮短不了。看 `[VIPLE-KWIN-MODE] black=…` 一行就知道花在哪裡
（說明在 `docs/log_tags.md`）。

## 建不起來的時候（§LINUX-VDISP-FALLBACK，2026-12-19）

規則在 `kwin_vdisplay_policy.h`（純邏輯，`tests/unit/test_kwin_vdisplay_policy.cpp`）。

- **等 KWin 回 created 的上限會跟著量到的時間放寬**：`max(10 秒, 最近 8 次成功裡最慢那次 × 2 ＋ 2 秒)`，最多 25 秒。
  平常 1 秒建好的機器維持 10 秒；等 created 如果量到 7.5 秒，上限變成 17 秒。這個上限只管「等 created」那一段，不是 log 裡的 `ready in`
  （那是整個流程，還包含幾次 `kscreen-doctor`）；各段時間看 `[VIPLE-VDISP] setup phases` 那一行的 `created-wait`。
- **逾時就收乾淨再建一次**（上限再加 10 秒、最多 30 秒）；只有逾時才重試，KWin 明確拒絕、連線斷掉、其他步驟失敗都不重試，
  server 停止中或 client 已經斷線也不重試。重試期間 client 照樣收到黑畫面。逾時當下（關串流之前）先讀一次輸出清單印出來：
  虛擬輸出列出來了＝KWin 建了輸出但沒送 created，沒列出來＝請求還沒被處理；這段時間 created 到了就照常用它。
- **退回原本的擷取多久照連續失敗次數加長**：1 分鐘 → 3 分鐘 → 10 分鐘。虛擬螢幕真的接上擷取才歸零。
- **原本的擷取如果一張都匯入不了，退回提早結束**：退回開始之後匯入成功 0 張、失敗至少 8 張，而且已經過了最短間隔
  （連續失敗第 1 次 20 秒、第 2 次 40 秒 …，最多 2 分鐘），下一次建立擷取就再試虛擬螢幕。只要成功過一張就照原訂時間
  （時好時壞的不會來回切）。最短間隔是為了不要連續把實體螢幕關掉又打開，也讓 KWin 有時間忙完。
- 匯入成功／失敗的張數由編碼裝置累計（`capture_import_diag.h`）；匯入失敗時印 `[VIPLE-CAP-IMPORT]`，帶 fourcc、modifier、
  擷取與編碼各自開的 DRM 節點與「是不是同一個裝置」（第 1、2、4、8 … 次才印）。
- 退回期間用的是 KMS 擷取而且連續匯入失敗時，同一場會自己重建擷取（最多 2 次，規則見 `capture_heal_policy.h` 與 `docs/log_tags.md`
  的 `[VIPLE-CAP-IMPORT]`）；重建時會重新判斷要不要用虛擬螢幕，所以退回提早結束後不必等下一場。

看 log：

| 行 | 意思 |
|---|---|
| `no created event within … ms; virtual output listed=yes/no outputs now: …` | 逾時當下 KWin 的輸出清單（關串流之前讀的） |
| `created arrived late, … ms after the request` | 讀清單的那段時間 created 到了，照常使用 |
| `virtual output not created: timeout (waited … ms, limit … ms)` | 等 created 逾時；`limit` 是這一次的上限 |
| `create timed out on attempt 1/2; retrying once with a … ms limit` | 收乾淨後再建一次 |
| `setup gave up: reason=… attempts=…` | 放棄，接著退回原本的擷取 |
| `capture from the virtual display failed (consecutive failures=N); using the regular capture for the next … s` | 退回開始 |
| `fallback ended early after … s: the regular capture imported 0 frames and failed … times` | 原本的擷取沒有畫面，提早結束退回 |
| `fallback period over after … s` | 退回時間到 |
| `virtual display is capturing again; consecutive failures reset` | 成功，級數歸零 |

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

- 建立虛擬螢幕要 0.6–11 秒（見上一節）；這段時間 client 看到黑畫面，輸入座標暫時照「虛擬螢幕在 0,0」換算。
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
