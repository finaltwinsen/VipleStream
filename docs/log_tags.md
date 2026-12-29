# VipleStream Client Log Tag 字典

Client log 位置：`%TEMP%\VipleStream-*.log`（檔名的數字是啟動時的 Unix epoch）。

**重要：log 行首的 `HH:MM:SS` 是「程式啟動後經過的時間」，不是牆鐘時間。**
超過 24 小時的 session 會繞回 `00:00:00`，跨場比對時要注意。

一份 log 可能含**多場串流**（使用者退出再重連）。跨場分析請先用
`[VIPLE-SESSION]` 切段，否則場與場之間的閒置會被誤算成串流中斷。

主機 log（`sunshine.log`）裡的系統錯誤訊息一律為 `<類別>:<數值> <UTF-8 訊息>`（Windows 字碼頁轉成 UTF-8，轉換失敗只留 `<類別>:<數值>`）。

分析工具：`scripts\benchmark\analyze_client_log.ps1`（見本文件最後一節）。

---

## 1. 場次識別

### `[VIPLE-SESSION]`
`session.cpp:2507`

```
[VIPLE-SESSION] host=%s app=%d fps=%d bitrate=%d codecs=0x%x
```

每場串流開始時印一次。設計目的是讓每秒遙測行（不帶 host/codec）能在事後
歸戶。**v1.5.268 才加入**，更早的 log 要改用 `Video stream is WxHxFPS` 當起點。

| 欄位 | 意義 |
|---|---|
| `host` | 連線目標位址 |
| `app` | 應用程式 ID |
| `fps` | 向 server 要求的 fps |
| `bitrate` | 設定碼率（kbps） |
| `codecs` | 視訊格式 bitmask（`0x1000`=AV1、`0x200`=HEVC 等） |

### `[VIPLE-RES]` / `[VIPLE-NAT]` / `[VIPLE-FRUC]`（啟動階段）
這三個都在**串流真正開始之前**印，切段時要往前回看才抓得到：

- `[VIPLE-RES] Stream config requested: WxH; host advertises max: WxH (switchable max|current mode)`
  （`session.cpp` 的 §H.4 clamp）。`switchable max`＝host 回了 `<DisplayModeSwitchable>1`，max 是 host
  串流前可切到的最高模式；`current mode`＝舊 host 或沒開 dd，max 是 host 目前模式。
- `[VIPLE-RES] auto display mode: resolution=auto|manual fps=auto|manual local=WxH@Hz (...) host=... -> stream WxH@N (bitrate decided after the host display clamp: follows default|--bitrate|user setting)`
  —— §H.4-AUTO：「自動（本機螢幕最佳）」解析結果（本機串流視窗所在螢幕的桌面模式；XR 桌面固定 2560x1440）
  與 host 可切換最高模式取小。2.0.258 起這一行不再帶碼率（舊版的 `bitrate K kbps (default, recomputed|user setting kept)` 已拿掉），碼率看下面兩行。
- **§RES-BITRATE（2.0.258～2.0.260）：自動解析度／自動幀率下的碼率重算**。開場先決定「碼率跟不跟著預設值」：帶了 `--bitrate` 照它；
  CLI 改了解析度或幀率而重算過照預設值；`autoAdjustBitrate` 關著照使用者的值；其餘看存的碼率**是否等於目前這一組解析度與幀率的預設值**
  （`StreamingPreferences::bitrateLooksDefault()`，和設定頁「使用預設值」按鈕同一個條件；旗標開著但值對不上時當成使用者的值保留）。
  跟著預設值時，每個改寫串流解析度或幀率的地方（`initial`、`GFE 4K limit`、`XR desktop auto fps`、`WS tunnel`、`no 4:4:4 this session`）都用
  實際串流的寬高、幀率重算一次；4:4:4 全幀（補幀＋4:4:4 且 host 支援）時預設碼率照全幀算（不砍半）。場次**不再**把解析結果與 CLI 的解析度、
  幀率、碼率存回設定（存檔時寫回套用 CLI 之前的值）；CLI 只切 4:4:4、補幀等開關而碼率原本跟著預設值時，存回的碼率跟著那組開關重算。
  log：每個改寫點一行 `[VIPLE-RES] bitrate A -> B kbps (<原因>; WxH@N, yuv444=0|1 fruc=0|1, …)`，送出前 `[VIPLE-RES] final: stream WxH, host fps N (display fps M), bitrate K kbps (default|user setting|--bitrate|VR[, capped])`；
  值對不上預設時另印 `[VIPLE-RES] bitrate: autoAdjustBitrate is on but the stored N kbps is not the default of the saved mode … keeping it as a user setting`。
  相關檔案：`moonlight-qt/app/streaming/session.cpp`（`decideBitrateFollowsDefault`、`refreshSessionBitrate`）、`app/settings/streamingpreferences.cpp`、
  `app/cli/commandlineparser.cpp`、`app/gui/SettingsView.qml`。PCVR 用自己的碼率、不重算。
- `[VIPLE-FRUC] display X Hz, N presents per host frame -> capture rate hint R fps`（2.1.196 起，client，平面補幀開場一行）：
  螢幕實際更新率（小數）與請主機照著送的幀率（協定的 `clientRefreshRateX100`，在要求的幀率 1% 以內主機才採用）。`0.00 fps (not needed)`＝螢幕
  跟得上整數幀率、不用送；`0.00 fps (exact refresh rate unknown)`＝查不到（Linux 走 XWayland 時從顯示卡目前輸出的模式找，兩台螢幕分不出來就當不知道）。
- `[VIPLE-RES] auto fps (XR desktop): runtime X Hz, host max N Hz -> stream WxH@N (was M)` —— XR 桌面自動
  更新率在 XrContext bring-up 後（/launch 之前）換成 runtime 實際顯示更新率。
- `[VIPLE-FLAT-SYNTH] plan: panel <hz> Hz, host max <hz>, user <fps|auto> -> host <fps> fps, full <fps> (interpolate=0|1)`
  —— §FLAT-SYNTH（2026-12-27）：頭盔虛擬螢幕的平面補幀在 XrContext bring-up 後、`/launch` 之前決定幀率。`panel` 是量到的
  頭盔面板更新率（量不到或 XR video 不可用時是 `0.00`）、`host max` 是主機可切換的最高更新率（`0`＝不知道）、`user` 是
  手動幀率或 `auto`；`interpolate=1` 時 `host`＝一半、`full`＝面板，`0` 時改收完整幀率。無法量測時另有
  `[VIPLE-FLAT-SYNTH] cannot measure the headset panel (xr=… video=…) - receiving the full frame rate` 或
  `[VIPLE-FLAT-SYNTH] headset panel refresh rate unknown - receiving the full frame rate`。
- server 端：`[VIPLE-RES] /serverinfo advertising switchable max of \\.\DISPLAYn: WxH @ NHz (K modes[, cached])`
  （開了 dd、`output_name` 對得到已啟用裝置；列舉結果快取 10 秒）或
  `[VIPLE-RES] /serverinfo advertising primary display current mode: WxH @ NHz`（原本行為）；目標裝置未啟用時先印
  `dd target '...' not active/enumerable; falling back ...`。
- server 端 `[VIPLE-FRUC-HOSTHZ]`（§FRUC-HOSTHZ，Windows 2.1.232 起、Linux 的虛擬螢幕 2.1.273 起；兩倍補幀的場次，更新率設定為自動時）：主機螢幕要不要開到送出幀率的兩倍。
  只看「一個遊戲」的項目；Desktop 與 Steam Big Picture 裡會換不同的遊戲，不學也不開
  - `frame interpolation session: this game is unknown|raise|full[ (reconnected, same choice as before)], asking for twice the stream rate|keeping the stream rate`（開場）：
    `raise`＝上次看到顯示卡有餘裕；`full`＝開過兩倍但顯示卡吃滿、或顯示器設不上去，30 天內不再試。斷線接回還在跑的遊戲沿用原本的決定，不換模式
  - `the display did not accept twice the stream rate; using the stream rate`：設不上去，改套一倍
  - `session over: display at 1x|2x, gpu load every 10 s [..], learned A -> B`（結束）：前兩個數字是啟動與載入，不算；一場不到 60 秒不下結論
  - 真的開了會有 `[VIPLE-RES] frame interpolation session: display refresh NHz for a M fps stream`；結論存在設定資料夾的 `fruc_display_rate.json`
- server 端：`[VIPLE-RES] dd refresh snap: WxH @ XHz not in \\.\DISPLAYn mode list; setting display to NHz (encode fps unchanged)`
  —— §H.4-SNAP：要求的更新率不在目標顯示器該解析度的模式表裡（XR runtime 72／20 Hz 等），改把顯示器設成
  ≥ 要求值的最小可用 Hz（沒有就最高），否則 Windows 設模式失敗（1610）連解析度都不切；編碼 fps 不變。
- server 端（Info，僅 Windows）：`[VIPLE-RES] dd mode fallback: applied WxH @ NHz instead of WxH @ XHz (attempt K)`
  —— §RES-FALLBACK（LD-012）：`applySettings` 回 `DisplayModePrepFailed` 後，從模式表排除已試過的模式重試成功（最多試 3 個；裝置原本沒啟用時先只套拓撲打開再列模式重試）。
- server 端（Info，僅 Windows）：`[VIPLE-RES] dd mode fallback: 10 s limit reached after K fallback attempt(s); applying the topology only`
  —— §RES-FALLBACK（LD-012）：備選模式尚未試完但已達 10 秒上限時，停止嘗試新模式並改套拓撲（接著若成功會再印下面的 `keeping the display's own mode`）。
- server 端（Info，僅 Windows）：`[VIPLE-RES] dd mode fallback: keeping the display's own mode; the stream is scaled (requested WxH @ XHz)`
  —— §RES-FALLBACK（LD-012）：備選模式都失敗、沒模式可試或超過 10 秒上限時，改套不含解析度與更新率的拓撲設定，保留顯示器目前的模式並讓顯示器維持啟用，畫面改由串流端縮放。
- `[VIPLE-NAT] Skipping hole punch: direct private address ...` ＝ LAN 直連；
  `Attempting hole punch to ...` ＝ 遠端（`session.cpp:2304` 一帶）
- `[VIPLE-FRUC] FRUC disabled — requesting N FPS from server (pass-through)`
- `[VIPLE-FRUC-SLOW] client interpolation cannot keep up: real_fps=… host_fps=… ratio=… gpu_wait_ms=…`（2.1.273 起，Android）：補幀跟不上，這一場停用並請主機改送完整張數；連續 3 秒真畫面不到主機張數的 80% 而且等 GPU 佔 25% 以上才算。同一個 tag 的 `… was too slow for interpolation earlier`：之前記下同樣或較輕的設定補不動，開場就不補（3 天、App 更新或重新切換補幀設定後重試）
  → FRUC 關掉時請主機直接送 N FPS。

### 非 tag 但關鍵的啟動行
- `Interface MTU: N` —— `nvcomputer.cpp:563`。**只在 NIC 簽章變動時印一次**
  （`logOnceOnChange`），所以同一份 log 的第 2 場之後看不到，要往前找。
  ⚠ `nvcomputer.cpp:572`：**MTU < 1500 會被判定成 VPN**，連帶讓
  `session.cpp:2259` 把 `packetSize` 壓到 1024 並標記 `STREAM_CFG_REMOTE`。
- `V-sync %s`（`session.cpp:358`）—— 每次 `chooseDecoder` 都印，含 testOnly 探測，
  所以一場會出現多次。
- `Frame pacing disabled: target %d Hz with %d FPS stream`（`pacer.cpp:314`）
  或 `Frame pacing: target ...`（`pacer.cpp:272`）—— **每場只印一次**
  （Pacer 只在非 testOnly 建立），是判斷節拍有沒有生效的唯一依據。

---

## 2. 網路與解碼統計

### `[VIPLE-NET]` —— 每秒統計（**v1.5.268 起只在異常秒才印**）
`ffmpeg.cpp:3007`（`logNetSecondLine`）

```
[VIPLE-NET] %sreceived=%u decoded=%u networkDropped=%u total=%u decodeMeanMs=%.2f hostLatencyAvgMs=%s%s
```

| 欄位 | 意義 |
|---|---|
| 前綴 `%s` | 空 = 異常秒本身；`(pre) ` = 進入異常時回補的前 3 秒；`(tail) ` = 收尾時沖出的殘餘 |
| `received` | 該秒從網路收到的幀數 |
| `decoded` | 該秒成功解碼的幀數 |
| `networkDropped` | **幀號 gap 計數，不是封包遺失**（`du->frameNumber` 的跳號） |
| `total` | received + dropped |
| `decodeMeanMs` | 該秒平均解碼耗時 |
| `hostLatencyAvgMs` | 主機端處理延遲；無回報印 `n/a`（用 -1 哨兵與真 0.00 區分） |
| 後綴 `%s` | ` warmup` = 前 2 個視窗，含 init 佇列假值，**不進 ring、不計彙總** |

**異常判定**（`ffmpeg.cpp:3086`）：`received < 0.8×fps` 或 `networkDropped > 0`
或 `decodeMeanMs > 8.0` 或 `hostLat > 3×近期中位數`。

> ⚠ **這個 tick 是由 `submitDecodeUnit()` 驅動的**（`ffmpeg.cpp:3041`），不是計時器。
> 真正凍結（沒有幀抵達）時**完全不會印任何統計行** —— 這正是偵測停擺的依據。

### `[VIPLE-NET10]` —— 10 秒彙總（正常時的主要輸出）
`ffmpeg.cpp:3163`

```
[VIPLE-NET10] secs=%d received=%u decoded=%u networkDropped=%u decodeMeanMs p50=%.2f max=%.2f hostLatencyAvgMs p50=%.2f max=%.2f recvPct min=%.0f avg=%.0f fmt=0x%x dups=%u|n/a unused=%u
```

| 欄位 | 意義 |
|---|---|
| `secs` | 本批涵蓋的統計秒數（穩態恆為 10） |
| `received`/`decoded`/`networkDropped` | 10 秒**總和**（不是平均） |
| `decodeMeanMs p50/max` | 10 個秒級樣本的中位數與最大值 |
| `hostLatencyAvgMs p50/max` | 同上；全無回報則整段印 `n/a` |
| `recvPct min/avg` | 每秒 `received / fps × 100`。**`min` 是最有價值的欄位** —— 平均漂亮但 min 掉到 70 幾就代表有短促的收幀凹陷 |
| `fmt` | 視訊格式 bitmask |
| `dups`（2026-11-27 §LOGHYG-NET10） | 這 10 秒 host **重送上一張**的幀數：host 把「畫面沒更新」編成新幀時不帶 `frame_timestamp`，header 的 `frame_processing_latency` 就是 0（`Sunshine/src/stream.cpp` 的 `frame_is_dupe`）。這個 session 的 host 從沒報過非 0 延遲（舊 host／不報延遲的擷取路徑整場都是 0）就印 `n/a`——「0」不能當重複幀。靜態桌面／遊戲畫面暫停時 `dups≈received` 是正常的 |
| `unused` | 這 10 秒 client **自己丟掉**的幀數（Pacer 佇列追不上時的主動捨棄，＝`pacerDroppedFrames`）。`received` 有到但 `decoded`/呈現少掉的部分先看這裡 |

**停擺重建法**：NET10 每 10 個「視窗翻轉」印一次，而翻轉由幀抵達驅動，
所以健康串流兩行相距 ~10 秒。超出的部分就是停擺：
`stall = (t_n − t_{n−1}) − secs_n`（`failover_flap_test.ps1` 用的就是這個）。

### `[VIPLE-RATIO10]` —— FRUC 狀態與倍率
`ffmpeg.cpp`（`[VIPLE-NET10]` 之後）

```
[VIPLE-RATIO10] mode=OFF|ACTIVE ratio=%dx server_fps=%d recvPct min=%.0f avg=%.0f
```

`RATIO10` 在模式、倍率或主機幀率改變時印，沒變每 60 秒一次（§LOGHYG-RATIO10，2.1.187 起；之前每 10 秒）；每 10 秒的
`recvPct` 看同一時刻的 `NET10`，是同一個數。`mode=OFF` 包含停補與暫停，此時 `ratio=1x`；`server_fps` 是主機現在應該送的幀率。

### `[VIPLE-RATIO-WARN]` —— ACTIVE 低收警告
`ffmpeg.cpp:3374`。60 秒滑動視窗內 `recv<80%` 達 42/60 秒才觸發，冷卻 300 秒。

- `cause=SERVER_LIMITED` —— 丟包 < 0.5%，代表 **server 根本沒產那麼多幀**
  （不等於主機跟不上：事件驅動擷取在畫面不動時本來就只送很少張。看同一段時間 host 的 `[VIPLE-CAP] … eventDriven= verdict=`，
  `content_slow`／`ok_dup` 是畫面更新慢，`encode_slow`／`host_stall` 才是主機的問題。）
  （遊戲效能不足、靜態畫面省流，或擷取／編碼跟不上），靠補幀也救不了。
  2026-11-27 起（§LOGHYG-NET10）用同一份 60 秒視窗裡的 `hostRepeatFrames` 分辨：
  多數（≥50%）是 host 重送的幀就當成**靜態畫面省流**，文案明講、也不跳畫面通知；
  這個 host 不報延遲（`dups=n/a` 的情況）則不下結論，文案保持中性。
- `cause=CONTENT_SLOW`（§LOWRECV-HOST，2.1.187 起，Info）—— 丟包 < 0.5%，而且低收的那些秒至少一半主機自己都判定「新畫面不足」
  （`content_slow` 或 `ok_dup`，見下面的 `[VIPLE-SRV-CAP]`）、也多過判定主機慢的秒數：遊戲或桌面本身更新慢，不是主機或網路的問題，
  不跳畫面通知。以前這種場次（事件驅動擷取的 Linux 主機最常見）都記成 `SERVER_LIMITED`。
- `cause=NETWORK` —— 真的是網路收幀不足。
- 2.1.187 起原因後面多一欄 `host=content:%d,slow:%d,ok:%d/%d`：低收的秒數（最後一個數）裡，主機當時判定內容慢／主機慢／正常的
  各幾秒；加起來不到總數的部分是沒有判定（舊主機）或判定超過 30 秒沒更新。沒有判定時分類與以前相同。

### `[VIPLE-SRV-CAP]` —— 主機自己的擷取／編碼判定（client `ControlStream.c`，§SRV-LIMIT，2.1.14 起）

```
[VIPLE-SRV-CAP] verdict=unknown|ok|ok_dup|content_slow|encode_slow|host_stall newFps=%u.%u sentFps=%u.%u target=%u busyP95Ms=%u.%u eventDriven=0|1
```

主機每 10 秒用控制訊息 0x5511 送一則（平面場次才有；判定規則在 `Sunshine/src/cap_verdict.h`）。判定改變時印，`content_slow` 以上不變時
約每 60 秒重印。`ok_dup`＝新畫面不足、用重複幀補滿；`content_slow`＝新畫面不足、編碼有餘裕；`encode_slow`／`host_stall`＝主機跟不上。

### `[VIPLE-DEC-DEPTH]` —— 解碼器背壓
`ffmpeg.cpp`（`decDepthLog` 事件；2026-11-27 起沒有 heartbeat 分支）

```
[VIPLE-DEC-DEPTH] queueDepth=%d frameLatencyUs=%lld latRingMaxMs=%.2f
```

- `queueDepth` > 0 代表**背壓**（送進解碼器但還沒取回）。HEVC 期望 ~1，
  AV1 期望 ~12 屬 pipeline-deep，不算異常。
- 只在 `queueDepth>0` 或 `latRingMaxMs>8ms` 時印（§LOGHYG-A4 改成事件驅動，同況每秒最多 1 行）。
  **2026-11-27（§LOGHYG-DECDEPTH）起移除每 60 秒一筆的 `heartbeat`**：一位使用者 7 小時只印了 28 行、
  零資訊；整場沒有這一行就代表沒有背壓。
- 2026-11-14 起這一行在這一幀交給 Pacer 之後才印（數值是交出去之前抄的），內容與出現條件不變。

### `[VIPLE-DEC-NOMEM]` —— 硬體解碼器配置不到記憶體（2026-11-23；2026-11-24 縮短等待）
`streaming/video/ffmpeg.cpp`（ENOMEM、提前重置）、`streaming/session.cpp`（放棄或重建失敗後結束這一場）

```
[VIPLE-DEC-NOMEM] hardware decoder reported out of memory during %s
[VIPLE-DEC-NOMEM] decoder out of memory on frame %d (decoder=%s %dx%d) attempt=%d
[VIPLE-DEC-NOMEM] early reset after %d failed decodes (no frame decoded yet)
[VIPLE-DEC-NOMEM] giving up after %d failed decoder starts - ending the session
[VIPLE-DEC-NOMEM] decoder could not be created - ending the session
```

- **什麼時候印**：只算硬體解碼器（`FFmpegVideoDecoder::isHardwareAccelerated()`；`hevc_v4l2m2m` 走 `AV_CODEC_CAP_HARDWARE`，沒有 hwaccel）。軟體解碼的 ENOMEM、丟包造成的一般解碼錯誤，不印這些行，重置與 IDR 照舊。
- `during %s`（warning）：這個**行程**第一次有硬體解碼器在 `avcodec_open2`（`open`）、測試解碼的 `avcodec_send_packet`／`avcodec_receive_frame`（`test decode`）、或串流中的送出／取出（`decode`）回 `AVERROR(ENOMEM)`。之後同一個行程不再重複印。有硬體解碼器成功交出第一張才把這個紀錄清掉；軟體解碼成功不清。
- `on frame`（warning）：這個解碼器實例**第一次**串流中 `avcodec_send_packet` 或 `avcodec_receive_frame` 回 `AVERROR(ENOMEM)`。`attempt` 從 1 起算。同一個實例後面多半變成 `Device or resource busy`，不再重複印。
- 「開不起來」＝這個實例一張都沒解出來，而且連續失敗達到重置門檻（`Resetting decoder due to consistent failure`），這一輪又出現過 ENOMEM。門檻：這種情況是 **3** 次（接著印 `early reset after`），否則仍是 20 次。3 次是因為失敗被 IDR 請求間隔卡住（約 0.85 秒一次），20 次要約 17 秒、兩輪約 34 秒才看得到錯誤。計數在 Session，解碼器重建不會把它清掉。連續 **2** 次就不再重建。中間只要成功解出過任何一張，次數歸零。同一個實例只推一次 `SDL_RENDER_DEVICE_RESET`。
- `giving up`（error）：第二次開不起來。串流結束，使用者看到「硬體視訊解碼器配置不到記憶體，請重新啟動這台裝置後再試」。啟動時的 1280x720 測試解碼**成功**不計入（那一張成功擋不住真正解析度的配置失敗）；測試解碼本身回 ENOMEM 仍會計入上面的 `during test decode`。
- `decoder could not be created`（error）：重建解碼器失敗（`Failed to recreate decoder after reset`），而且這個行程的硬體解碼器出現過 ENOMEM。同一句使用者訊息。XR 場次不再退回軟體解碼時，多半走這裡而不是再解一輪。
- **處理方式**：重新啟動這台裝置（解碼器所在的那一台，例如 Steam Frame 頭盔），再重連。這不是調低碼率或重送 IDR 能解的。

### `[VIPLE-DEC-NOSW]` —— XR 場次不退回軟體解碼（2026-11-24）
`streaming/video/ffmpeg.cpp`（`initializeInternal` 的軟體解碼器迴圈）

```
[VIPLE-DEC-NOSW] no hardware decoder for an XR session (format=0x%x %dx%d@%d nomem=%d) - not falling back to software decoding
```

- **什麼時候印**（error）：`params->xr != nullptr` 且解碼器選擇是自動（`VDS_AUTO`），硬體解碼器都失敗，而且「這個行程的硬體解碼器回過 ENOMEM（`nomem=1`）」或「像素率超過 1080p120」。整段軟體解碼器迴圈跳過，接著印既有的 `Unable to find working decoder`。
- **為什麼**：頭盔的 CPU 解不動每眼 2304 的 144 fps（2026-11-24 實測每張 8～65 ms），畫面不能用。直接報錯。低像素率的虛擬螢幕仍可退回軟體解碼。
- 使用者明確選「強制軟體解碼」（`VDS_FORCE_SOFTWARE`）時不印、仍走軟體解碼。能力探測（`testOnly`）的 `params->xr` 一律是 nullptr，不受影響。

---

## 3. 呈現節奏（判斷「順不順」的主要依據）

### `[VIPLE-PRESENT-Stats]`
`d3d11va.cpp:1482`，每 **5 秒**一批。

**Linux PlVk**（`plvk.cpp` `recordPresentStats`，§SF-PRESENT-STATS，2026-09-28 起）印同樣格式、只有 `real`：間隔取相鄰兩次
`pl_swapchain_submit_frame` 成功的時間差，`call_*` 是 submit 本身花的時間。Steam Frame 的 stutter 指標來自這裡；EGL／SDL
前端沒有這一行。

```
[VIPLE-PRESENT-Stats] real|interp n=%zu fps=%.2f ft_mean=%.3fms p50=%.3f p95=%.3f p99=%.3f p99.9=%.3f call_mean=%.3fms p95=%.3f
[VIPLE-PRESENT-Stats] cumul real=%u [interp=%u]
```

`cumul` 第一次印、之後每 60 秒一次（§LOGHYG-PRESENT-CUMUL，2.1.187 起；之前每 5 秒）。同一版起 D3D11 的 `[VIPLE-FRUC-Stats]` 開場
一分鐘每 5 秒、之後沒有新的 skip 就 30 秒一行（§LOGHYG-FRUC-STATS）；單幀快照 `[VIPLE-FRUC-Pace]` 是第 120 幀與每 1800 幀。
D3D11 在視窗最小化或被完全遮住（§FRUC-SESSION／§D3D11-OCCLUDED）期間跳過 Present；進出隱藏、換螢幕、改大小與 HDR／SDR 切換時
清掉這一輪樣本與間隔起點（§D3D11-PRESENT-RESET，累計 `cumul` 保留），中斷時間不會被算成一次幀間隔。

`[VIPLE-FRUC-QUEUE] skipped interp=N in total, queued min=M threshold=T, stats known K/F frames, display X Hz, H refresh(es) per frame`（2.1.196 起，只有 D3D11、有補幀的場次；和 `cumul` 一起印）：
送出佇列墊高時少送補幀的累計張數、最近 30 張來源畫面裡「已送出、還沒亮」的最小值、現在的門檻，以及交換鏈統計可用的比例。`N` 是整場累計，要跟上一行相減（2.1.273 起才寫 `in total`；曾被誤當成每分鐘的張數）。正常：每分鐘增加不到 10；
`queued min` 視窗外 0～1、視窗模式 2。`threshold=3`＝學到平常值就是 2（桌面合成），`4`＝等於停用。`known` 一直是 0＝拿不到統計（視窗被蓋住、虛擬螢幕），這條規則不動作。
`display`＝視窗所在螢幕的實際更新率（0＝查不到）；`H`＝補幀（外推時是真幀）每張亮幾格：240 Hz 螢幕、60 張補成 120 是 2，螢幕剛好等於補幀後的張數是 1，關掉 V-Sync 的
內插模式固定 1。後面有 `(longer holds backed the queue up, off)`＝多亮幾格反而讓佇列墊高兩次，已退回 1。

| 欄位 | 意義 |
|---|---|
| label | `real` = 真實幀；`interp` = FRUC 內插幀（§LOGHYG-A6：整場沒有 interp 時會抑制該行） |
| `n` | 該 5 秒內的 Present 次數 |
| `fps` | `1000 / ft_mean`，**有效呈現速率** |
| `p50/p95/p99/p99.9` | **inter-Present 間隔**（幀間隔）的分位數 —— 卡頓看這裡 |
| `call_mean` / 末尾 `p95` | `Present()` 呼叫本身阻塞的時間。⚠ 末尾那個 `p95` 是 **callLat 的 p95**，與前面 interval 的 p95 同名不同義 |

**判讀**：p99 幀間隔 > 33.3ms ＝ 60Hz 下連掉兩幀，是常用的「看得出來卡」門檻。
Vulkan 對應版是 `[VIPLE-VKFRUC-Stats]`（client `vkfruc.cpp`，格式刻意鏡像）。

---

## 4. 遺失、FEC 與凍結

### `[VIPLE-DEPACK]`
`VideoDepacketizer.c`

- `:1258` `notifyFrameLost: frame=%u spec=%d (+%u more since last log, frames %u..%u)`
  —— §LOG-NFL-AGG 節流：每秒最多一筆 + 區間彙總。`spec` = speculative。
- `:144` `dropFrameState #%u from L%d: strict=%d idrProc=%d wasWait=%d → idr=%d rfi=%d consec=%u`
- `:834` `§FRZ-WATCHDOG: frame number resync %u → %u`
- `:1245` `notifyFrameLost: stale frame=%u (start=%u) — ignored`（§FRZ-B2 防幀號倒帶；
  §F1-DBG-ASSERT 起這道防衛排在所有 assert 之前，Android debug native 不再先 SIGABRT。
  同時段常伴隨 `[VIPLE-CTRL]` 的三行幀號倒帶防衛，見第 5 節）
- `VideoStream.c` -101 回報點前一行（§M01-D，只記錄）：
  `§M01-D no decodable frame: firstFrameIndex=<N|none> queueFrame=%u stalePkts=%u far=%u pkts/%u frames (frames <a..b|->, maxLag=%u) enc=%d decryptFail=%u preDecryptStale=%u preDecryptFar=%u`
  —— 判讀：`stalePkts` 含正常的尾端 FEC parity（一幀收齊 data 就完成，之後到的 parity
  一定被當成過期），**不能拿來判斷殭屍**；要看 `far`（落後超過 64 幀的封包）與 `maxLag` 的
  量級。殭屍 session 的特徵是 `far` 數百、`maxLag` 約等於舊 session 已跑的幀數（數萬）；
  bufferbloat 嚴重時 `far` 也可能 > 0，但 `maxLag` 只有數百。加密串流（`enc=1`）改看
  `preDecryptFar`／`decryptFail`（落後封包在解密前就被丟掉，佇列的計數一律是 0）。

### `§FRZ-WATCHDOG` / `§FRZ-ESCALATE`（`[VIPLE-VIDEO]`）
`VideoStream.c:332` / `:383`

```
[VIPLE-VIDEO] §FRZ-WATCHDOG: packets flowing but no decode unit for %.1fs (queue frame=%u, pkts last 1s=%u) — resetting RTP queue and requesting IDR
[VIPLE-VIDEO] §FRZ-ESCALATE: %u consecutive ineffective resets, sentinel unclaimed — escalating IDR via QUIC marker
```

`pkts last 1s` 用來區分兩種凍結：**有流量組不出幀**（毒化）vs **幾乎無流量**（斷流）。
連續 fire 且 `pkts last 1s` 仍有值 ＝ reset 沒救到。**§M01-B（2026-09-23）以前**這幾乎都是
reset 本身的 bug：reset 把 RTP 序號基準清成 0，序號 ≥ 32768 的封包全被當成過期，要等
16-bit 序號繞回才解開（凍結 20 秒到數分鐘，約一半的 reset 會中）。修正後 reset 由第一個
合法封包重新對齊序號基準，會印：

```
[VIPLE-VIDEO] §M01-B: RTP seq baseline re-anchored after queue reset (seq=%u lowest=%u frame=%u)
[VIPLE-VIDEO] §M01-B: seq jumped half-window (seq=%u nextContig=%u frame=%u) — re-anchored
[VIPLE-VIDEO] §M01-B: %u consecutive in-block packets behind nextContig=%u (seq=%u frame=%u)
```

第一行是正常的 reset 後恢復；第二、三行出現代表序號仍在大幅跳動，要對照 host 的 failover
與 QUIC path 事件看。修正後若仍連續 fire 且有流量、又沒有 re-anchored 行，才代表根因不在佇列。

### `[VIPLE-FREEZE]` —— 解碼／render 凍結診斷（§SF-FREEZE，2026-09-28 起；Windows 自 2.1.187 起，只記錄）
`ffmpeg.cpp`（watchdog 執行緒 `FreezeWD`）＋`pacer.cpp`（render 相位）

```
[VIPLE-FREEZE] no decoded frame for %llu ms: dec=<相位> %llu ms in=%d out=%d liveFrames=%d | render=<相位> %llu ms renderQueue=%d
[VIPLE-FREEZE] recovered after %llu ms (liveFrames=%d)
[VIPLE-FREEZE] decoder stuck submitting a packet for %llu ms (in=%d out=%d) - recreating the decoder (attempt N of 4)   ← §DEC-STUCK-RESET（2026-11-11）
[VIPLE-FREEZE] decoder stuck submitting a packet again after 4 recreations - giving up
FFmpeg: [hevc_v4l2m2m …] capture buffer N outside draining: last=1 bytesused=0 -> decoder START sent, empty buffer returned to the driver
                                                                                    ← 我們補在 FFmpeg 的那一段（§DEC-STUCK-RESET 的根因修正）：開場的來源變更交握走到會卡死的那個順序、已經接回去
[VIPLE-VR-SYNTH] tiles: <原因> - frame synthesis off for this session                  ← 分塊畫面的補幀失敗（之後照舊重送真的那一張）
[VIPLE-FREEZE] (dev) injected: decoder thread hangs on packet N                       ← `--vr-inject-dec-stuck N`
[VIPLE-FREEZE] beat liveFrames=%d max=%d in=%d out=%d
```

- **Windows（§FREEZE-WIN）只印「no decoded frame／no first frame yet／recovered」**：不自動重建解碼器、不印 `beat`，`liveFrames` 固定 -1；
  `dec=waitInput`（主機沒送新畫面）時 30 秒才重印一次。`dec=receiveFrame`／`submitPacket` 久留＝卡在顯示卡的解碼驅動，
  `dec=toPacer`＋`render=renderFrame` 久留＝卡在繪製（Present／鎖）。
- 超過 1.5 s 沒有解出新幀就印第一行，之後每 5 s 重印；恢復時印 `recovered`；平常每 10 s 一行 `beat`。
- `dec` 相位：`waitInput`（等 host 送幀）、`submitPacket`（`avcodec_send_packet`）、`receiveFrame`（`avcodec_receive_frame`）、
  `toPacer`；`render` 相位：`waitToRender`（renderer 的 `waitToRender()`，PlVk 是 swapchain）、`waitQueue`（等幀）、`renderFrame`。
- `liveFrames`：目前還活著的解碼幀（標記串在 `opaque_ref` 上，libplacebo 的 clone、renderer 扣著的都算）。**判讀**：凍結時
  `liveFrames` 接近 v4l2m2m capture buffer 總數（10）＝ app 扣住或漏掉 buffer；很低（1～2）而 `dec=submitPacket`／`receiveFrame`
  長時間不動 ＝ 硬體解碼器自己停了（Steam Frame 2026-09-28 的參數集改變事故就是這個樣子，見 `steam_frame_client.md` §7.5）。
- 純診斷：不改變解碼或渲染行為。

### `[VIPLE-VR-DECHANG]` —— 頭盔解碼器卡住：自己回來的次數、不回來時重建（client `ffmpeg.cpp`，§VR-DEC-HANG，2.1.187 起）
只在 VR 場次＋v4l2m2m 解碼器（頭盔；AV1 與 HEVC 都算）。判斷在 `streaming/vr/vrdechang.h`。

```
[VIPLE-VR-DECHANG] decoder came back by itself after <ms> ms (longest packet submit <ms> ms, sent=<n>, queued=<n>) at frame <n> codec=<名稱> (#<n> this session)
[VIPLE-VR-DECHANG] decoder hung: <stuck submitting a packet|stuck receiving a frame|takes packets but outputs nothing> for <ms> ms, inFlight=<n> sent=<n> queued=<n> liveFrames=<n> - <recreating the decoder and asking for a keyframe|giving up> (attempt <n> of 4, #<n> this session)
[VIPLE-VR-DECHANG] first frame after the rebuild request: <ms> ms later
[VIPLE-VR-DECHANG] closing the hung decoder did not finish within 1000 ms - leaving it behind
[VIPLE-VR-DECHANG] session so far: came back by itself=<n> rebuilds=<n> longest=<ms> ms
```

- 第一行：100 ms 以上才回來的每一次（已知的短卡約 205 ms）。`longest packet submit` 接近總時間＝整段卡在驅動裡；
  `sent`＝上一張輸出之後送進去幾張；`queued`＝恢復當下還堆在解碼佇列的張數。**統計 205 ms 的發生率數這一行**：
  `[VIPLE-VR-LOSS] decoder stall` 只算「後面有堆積、不是關鍵幀、不在冷卻期」的那些，而且只有 AV1。
- 第二行：800 ms 沒有進展（開場第一張之前是 3 秒）。重建之間至少隔 10 秒；連續 4 次都沒有解出任何一張就 `giving up`。
  `inFlight`＝送進去還沒出來的張數（含卡住的那一張）。之後若接著 `decoder came back by itself`，代表門檻設太低。
- 第四行：解碼器連關閉都不回來，留著不等；那一場結束後行程會直接離開（同 §DEC-ABANDON-EXIT）。
- 最後一行在每個解碼器結束時印，數字是整場累計；都是 0 時不印。

### 非 tag 的 FEC 證據行
```
Unrecoverable frame %d: %d+%d=%d received < %d needed
```
`X+Y=Z`：X = 收到的 data shard，**Y = 收到的 parity shard**，Z = 合計，
需要 W 個才能重建。`Y=0`（parity0）大量出現代表 parity 整批遺失。
`Z/W` 就是 shard 到達率 —— 這是判斷 FEC 夠不夠力的直接指標。

**2026-11-14 起逐筆行有限流，行數不再等於事件數。** `Unrecoverable frame …`（三種：單一 block 的幀、
`(block i of n)`、`lost FEC blocks a to b`）與 `Network dropped …`（兩種）五種行共用一個額度：一口氣 20 行、
之後每秒 5 行；能印出來的行格式不變。事件數看彙總行：
```
[VIPLE-VIDEO] loss 10s: secs=N unrecoverable=N (frame=N block=N lostBlocks=N) shards=H/W minPct=P parity0=N netDropped=F/E lines=N suppressed=N recovered=B/S[ (final)]
```
- `RtpVideoQueue.c`，影像接收執行緒。這一窗第一個事件起算滿 10 秒後印；沒有事件的 10 秒不印。每場結束時印最後一窗，行尾 ` (final)`
  （在 `Stopping video stream` 之後）。
- `secs`：這一窗第一個事件到印出的秒數（丟失停了一陣子才印時會大於 10）。
- `unrecoverable`＝`frame`＋`block`＋`lostBlocks`，對應上面三種 `Unrecoverable frame` 行。
- `shards=H/W`、`minPct`、`parity0` 只算 `frame` 那一種：各次的 Z 合計／W 合計（整體 shard 到達率）、Z/W 最低的一次（%）、Y=0 的次數。
- `netDropped=F/E`：`Network dropped` 跳過的幀數／次數。`lines`：這一窗印出的逐筆行；`suppressed`：被壓掉的。
- `scripts/benchmark/analyze_client_log.ps1` 與 `scripts/vr/s0_ml.sh` 已改讀這一行；其他靠數 `Unrecoverable frame` 行數的舊工具
  （例如 `scripts/benchmark/results/round-m0-game-20260923/tools/analyze_round.py`）要改讀它。
- `recovered=B/S`（2.1.169 起）：靠 FEC 救回來的 block 數／補回的 data shard 數。只有救回來、沒有救不回來的那 10 秒也會印這一行
  （`unrecoverable=0`），所以看到這一行不等於畫面有掉；FEC 有沒有用看 `recovered` 與 `unrecoverable` 的比例。
- §FRZ-WATCHDOG 重設佇列時被打斷的那個 block 也算進 `unrecoverable`（佇列確實放棄了它）。

> QUIC 層另有獨立的 FEC decoder，目前是**編譯期固定 RS 4+2**
> （`QuicTransport.c:382-384`），不隨丟包自適應。

### 控制通道 RTT（非 tag，但很重要）
```
Control message took over 10 ms to send (net latency: %u ms | packet loss: %f%%)
```
`ControlStream.c:1032`。⚠ **只在送出 >10ms 時才印，是偏誤取樣** ——
`min` 不代表健康基線，不能拿來當倍率分母。RTT 數百 ms 以上代表管線積壓
（bufferbloat）。要做真正的 RTT 基線追蹤請用
`LiGetEstimatedRttInfo()`（`ControlStream.c:2453`，讀 `peer->roundTripTime`）。

### 2D 丟包後的恢復：§IDR-FAST、§P2、§FLAT-REPAIR、§IDR-RETRY、§FRZ-WD-RTT（2.0.245～2.0.260，2026-11-20）

五項都只作用在**平面（2D）session**；VR session 有自己的 300 ms 冷卻、intra refresh 與補包規則，行為不變。
都沒有設定項（數值寫死）。整體順序：丟了一部分封包 → 先補傳（§FLAT-REPAIR）→ 補不回來才要 IDR（client §IDR-RETRY 計時重試）
→ host 的 IDR 閘門照壅塞等級決定多快放行（§IDR-FAST／§P2）→ 一直組不出幀時由凍結看門狗清佇列再要（§FRZ-WD-RTT）。

#### §IDR-FAST：桌面 IDR 冷卻與延後補送（host，`Sunshine/src/video.cpp` encode_run）

- **為什麼**：舊的 §S.19 冷卻固定 1500 ms，落在冷卻裡的請求直接丟掉。同一陣丟包 45～60 ms 後再丟一張時，第二次請求被丟、
  client 等滿連續丟幀上限（約 1 秒）再要還在冷卻裡，第三次才過——網路上只丟兩張卻凍結 2.3 秒（頭盔經 Wi-Fi 連開發機實測）。
- **規則**：
  - 「平常」＝最近 10 秒（`kIdrCalmWindow`）送出的 IDR 不到 3 張（`kIdrCalmMax`）：最短間隔 250 ms（`kDesktopIdrFastGapMs`）。
  - 「丟包連發」＝10 秒內已送 3 張：間隔回到 1500 ms（`kDesktopIdrCooldownMs`）。IDR 頻率上限（§S.19 要擋的風暴）不變。
  - 兩種狀況下落在間隔內的請求都**不丟**，記成延後、間隔一到就補送一張（間隔每一輪重算，等待期間變成連發就改等 1500 ms）。
  - 開場 f=1 那一張不啟動冷卻（§IDR-OPEN）；同一幀只記一張（RFI 退回的 IDR、閘門放行、延後補送、降碼強制以幀號去重）。
  - 同日審查拿掉兩條規則：「距上一張不到 35 ms 的請求當成成對請求丟掉」（IDR 本身丟了時 client 的再請求 15～30 ms 就到，凍結約 1 秒）、
    「丟包連發時丟掉請求」。
- **log**（sunshine.log）：`[VIPLE-QLOG] IDR-DEFER f=N (X ms after the last one, calm|burst|congested, gap G ms)`＝延後；
  `IDR-EMIT f=N (deferred request)`＝到期補送；`IDR-EMIT f=N (cooldown OK)`＝直接放行；
  `IDR-DEFER skipped f=N (congested, the RFI fallback IDR of this frame covers the request)`＝壅塞中這一幀本來就是 IDR，不另排。
  桌面 session 不再印 `IDR-SUPPRESS`（只剩 VR 會印）。
- **已知限制**：「平常」只看 IDR 張數，不看網路；壅塞時的長間隔由下面的 §P2 提示接手。

#### §P2：2D 壅塞分級（host，`Sunshine/src/abr_congestion.h`，用在 `stream.cpp` 的 `run_abr_aimd`／`abr_on_idr_request`）

- **為什麼**：RTT 幾秒的時候 client 每秒都在要 IDR，§IDR-FAST 讓壅塞開頭 10 秒內 250 ms 一張連出 3 張，全部排進同一條已經滿的佇列；
  舊的延遲降碼每刀都是 ×0.85、冷卻 5 秒，碼率 20 Mbps、瓶頸 5 Mbps 時要約 18 秒才降得到；快回升又會在瓶頸附近鋸齒。
- **四個等級**（每輪 ABR 約 500 ms 算一次；沒有 RTT 樣本＝固定 L0、所有新規則不動作，行為和以前相同）：

  | 等級 | 條件 | 動作 |
  |---|---|---|
  | L0 | 乾淨 | 無 |
  | L1 | 暫停回升的條件（趨勢過載或剛過載、排空中、RTT ≥ 2 倍且多 50 ms、QUIC 背壓） | 暫停回升；**不改 IDR 間隔**（Wi-Fi 一陣丟包時 RTT 常短暫翻倍，那正是要快速補送的時候） |
  | L2 | 延遲趨勢過載，或 RTT ≥ 4 倍基線且多 200 ms 連 2 輪 | 趨勢 ×0.85、嚴重膨脹 ×0.70；兩刀間隔 ≥ 2 秒；IDR 間隔提示 1500 ms |
  | L3 | RTT 高出基線 ≥ max(500 ms, min(8 × 壅塞前抖動, 1000 ms))，連 2 輪且 ≥ 450 ms；高出不到 300 ms 連 2 輪且 ≥ 450 ms 才退出（先落到 L2） | 緊急降碼 ×0.50，3 秒內最多一次；IDR 間隔提示 clamp(1.5 × RTT＋500, 1500, 6000) ms |

  - 往下掉（L2→L1→L0）要連續 1 秒都在較低的等級；往上升立刻生效。
  - L3 門檻用的「壅塞前抖動」只在完全乾淨的輪次更新，往上調要先連續乾淨 10 秒（第三輪審查 C01，延遲逐漸升高時 1～2 秒內介入）。
  - **排空中不追加**：緊急降碼後 RTT 比基準低一成以上＝佇列在排空，緊急降碼與嚴重膨脹（×0.70）都不再追加；基準每 3 秒往前推一格，
    停在平台上最慢約 6 秒就不算排空。離開 L3 或沒有樣本時基準作廢。
- **IDR 間隔提示**：只在「L2 以上**而且** RTT ≥ 150 ms（遲滯到 100 ms 以下關）」時給（`congested_for_recovery()`；
  §FLAT-REPAIR 的拒補用同一個條件）。給了就不走 250 ms、間隔＝提示值（不短於冷卻、不長於 6 秒）。提示是行程內唯一一份 atomic，
  2 秒沒更新就失效；同時超過一場 session 時一律寫 0（兩場都回到 §IDR-FAST 的規則）。
- **IDR 請求觸發的緊急降碼**：收到 client 的 IDR 請求（ENet、RFI 退回、QUIC 三個入口）時，若等級是 2 秒內算的、L2 以上、RTT ≥ 150 ms、
  不在排空中、距上次緊急降碼 ≥ 3 秒，當場 ×0.50 並進 L3。乾淨網路上單獨的 IDR 請求（L0）一律不降。
- **塞車點**：真的降了碼時記下降碼前的碼率（5 秒內的後續刀不覆寫；已在下限、沒有真的降時不記）。30 秒沒再到 L2 以上就清掉；
  有塞車點時快回升（§LAT-2D 的 1.5 秒 +15%）最多到它的 9 成，之後改回 5 輪 +5% 的慢爬。
- **RTT 樣本**：超過 3 秒沒更新視為沒有樣本；但在 ENet 重傳可能擋住 ping 的範圍內（max(3 秒, min(4 × RTT, 4 秒)＋1 秒)，最長 5 秒）
  狀態維持、不做新動作，超過才歸零。丟包分支與延遲建議同一輪都要降時取降得多的那一個，且只要真的降了就記帳（冷卻、塞車點起算）。
- **log**：`[VIPLE-ABR] cong level La->Lb rtt= base= jit= calmJit= deepAt=+… trend= hold= severe= idrReq= action= idrGap= applied= (src=…)`
  （等級改變時）；`[VIPLE-ABR] cong level La->L3 … action=emergency-cut (idr request via enet|rfi|quic) A->B kbps[ (already at the floor)] idrGap=…`；
  `[VIPLE-ABR] cong cut action=cut-trend|cut-severe|emergency-cut x0.NN … congestedAt=…kbps`；`[VIPLE-ABR] cong level held|hold ended: ENet RTT sample N ms old …`；
  `[VIPLE-ABR] cong point cleared: N kbps (no cut-level congestion for 30 s)`；`[VIPLE-ABR] cong ramp capped at N kbps (90% of the congestion point …)`；
  `[VIPLE-ABR-RTT] rtt= baseline= inflation= rounds= cong=<動作> level=Ln`、`[VIPLE-ABR-RTT] action=NO-SAMPLE heartbeat …`；
  編碼執行緒 `[VIPLE-QLOG] IDR-GAP congestion hint on (min gap N ms, fast path off)|off (back to the normal gap)`。
- **相關檔案**：`Sunshine/src/abr_congestion.h`（純邏輯，單元測試 `Sunshine/tests/unit/test_abr_congestion.cpp`）、`Sunshine/src/stream.cpp`、`Sunshine/src/video.cpp`。
- **已知限制**：只靠 ENet 的 RTT；只走 QUIC、沒有 ENet RTT 樣本的場次固定 L0。IDR 提示只有一份，多場並存時停用。

#### §FLAT-REPAIR：2D 丟包補傳（client common-c＋host，重用 VR 的補包）

- **為什麼**：一張畫格只丟幾個封包時，原本只能凍結到 IDR 進來（區網實測約 270 ms 起跳）。補傳只晚一次往返。
- **協商**：2D 場次走 §FLAT-ML 的多連線 hub 時，client 在 `LINK_HELLO` 提 `VIPLE_VR_LINK_F_REPAIR_FLAT 0x40`；server 回
  `F_CTRL｜F_REPAIR｜F_REPAIR_FLAT` 三個一起才成立，少一個就整組不用（`docs/vr_protocol.md` §4.2、§4.10）。任一端是 2.0.249 以前的版本就不用。
  為了讓單一連線也能補，**單網卡的區網 2D 場次也要求多連線**（`&flatMl=1`）——條件：host 位址和本機某張網卡同網段、不是經 VPN、
  而且這一場本來就不會走 MP-QUIC（會走 MP-QUIC 的單路徑場次維持原樣）。連線上的控制訊息只載 NACK／REPAIR_GONE。
- **client 規則**（`VideoStream.c`、`RtpVideoQueue.c`）：
  - 等待上限＝兩個幀週期，夾在 8～25 ms（VR 是一個幀週期、4～14 ms，不變）。
  - 往返門檻：訊號＝最近一筆連線 PING 往返（250 ms 一筆）與最近 8 筆中位數取小。開著時「訊號＋2 ms 超過上限」才算該關；
    關著時要「訊號＋2 ms＋margin ≤ 上限」才算該開（margin＝上限的四分之一、最多 3 ms）；兩個方向都要連續站滿 500 ms 才換邊。
    60 fps 約往返 ≤ 23 ms、120 fps 約 ≤ 14 ms 才補。
  - 已經回報過的 block 等到它結束（門檻中途關掉也不放棄，但不對新 block 開始回報）；逾時或 server 回 `REPAIR_GONE` 才走原本的 IDR 流程。
- **host 規則**（`stream.cpp` `flat_handle_c2s_from_link`、`vr_multilink.cpp`）：補送量上限＝影像封包率的 15%（token bucket、最多存 600 個；
  平面場次用實際量到的封包率、下限 100 pps）；`congested_for_recovery()`（L2 以上且 RTT ≥ 150 ms）時一律回 GONE（拒補）；
  封包倉留三個幀週期。往返時間的補包規則（`repair_rtt`／`repair_far`）在平面場次不用。
- **log**：client `[VIPLE-FLAT-REPAIR] flat (2D) session: N network interface(s) … multi-link requested with a single link …`、
  `loss repair for this flat (2D) session: on (…)|off (the server did not agree)`、`wait limit X ms (2 frame periods, 8-25 ms); repair turns off when …`、
  `repair initially on|off: link RTT …`、`repair on|off: link RTT … (last … ms, median … ms), wait limit …`；
  host `[VIPLE-VR-LINK] … [flat session: loss repair on|off - the client did not offer it]`、`[VIPLE-FLAT-REPAIR] first resend this session: N packets (M needed …)`、
  `first refusal this session: congestion level Ln rtt=…`、`[VIPLE-FLAT-REPAIR] 10s: nack= rounds= pkts= gone= (expired= budget= unknown=) … | congested=N ageMaxMs=…`
  （格式同 `[VIPLE-VR-REPAIR] 10s`，行尾多 `congested`＝因壅塞拒補的份數）。
  2.0.438 起 client 另有 `[VIPLE-FLAT-REPAIR] early loss report on|off (repair on|off, one link|two links carrying video)`（§FLAT-SPEC-LOSS，見檔尾 2026-12-06 一節）。
- **實測**：頭盔經 Wi-Fi 連開發機 5 分鐘（113 fps）：5 次丟包全補回、沒有要 IDR、0 丟幀。
- **已知限制**：只在區網、host 位址和本機同網段時啟用；經 VPN、會走 MP-QUIC 的單路徑場次不用。多連線的場次 common-c 不做推測式丟幀回報，
  補包沒在用時（舊 host、往返超過門檻）RFI／IDR 最多晚一個幀週期。

#### §IDR-RETRY：client 等 IDR 的計時重試（common-c `VideoDepacketizer.c`、`ControlStream.c`）

- **為什麼**：原本送出一次請求後要等連續丟滿 `CONSECUTIVE_DROP_LIMIT` 張（60 fps 是 2 秒）才再要；請求或 IDR 本身丟了就白等。
- **規則**：等 IDR 期間每收到一張（要丟掉的）完整幀檢查一次：距上一次請求（任何來源）300 ms 沒等到就再要，之後 600、1200 ms，1200 ms 封頂；
  等到 IDR 重置。間隔另有下限 2 × RTT＋100 ms（RTT 封頂 4000 ms；RTT ≤ 100 ms 時不影響）。RTT 來源依序 ENet → 多連線控制 PONG →
  QUIC active 路徑最小 smoothed RTT → 這一場最後一個有效值（`vipleRecoveryRtt()`），都沒有才用 300／600／1200。
  連續丟幀上限留著當後備，但下限內已經要過就不再送（不和計時重試成對送出）。VR、PyroWave 不走。
- **log**：`[VIPLE-DEPACK] §IDR-RETRY: no IDR N ms after last request — retry #K (interval I ms, frame F, rtt R ms enet|link|quic|cached|none)`；
- **§IDR-RETRY-OPEN（2.1.199 起）**：同一行也會在開場印出來——第一張還沒解出來時，收到第一個影像封包之後改由計時器檢查（以前要收到一張完整的畫面才檢查，第一張缺一段就等不到）。正常開場不會出現。
  `Reached consecutive drop limit (IDR requested N ms ago, within W ms, not requesting again)`。
- **已知限制**：完全沒有完整幀進來時計時重試不會跑（交給下面的看門狗與「no video packets」那條路）。限流仍在 host。

#### §FRZ-WD-RTT：凍結看門狗的門檻跟著 RTT 放寬（common-c `VideoStream.c`）

- **為什麼**：RTT 很長（塞車、遠端）時 2 秒內 IDR 根本到不了，固定門檻會把還在路上的 IDR 連同佇列一起清掉再要一張，每秒重來一次。
- **規則**：starve（多久沒有完整幀就觸發）＝clamp(2 × RTTq＋500, 2000, 8000) ms，RTTq＝RTT 向上取到 250 ms 的倍數（封頂 4000）；
  refire（兩次觸發的最短間隔）＝starve。RTT ≤ 750 ms、沒有樣本或 VR session 時維持原本的 2000／1000 ms。RTT 來源與 §IDR-RETRY 相同。
- **log**：`[VIPLE-VIDEO] §FRZ-WD-RTT: watchdog threshold A -> B ms (refire R ms, rtt=N ms <來源>)`（門檻改變時）；觸發行仍是上面的 `§FRZ-WATCHDOG`。
- **已知限制**：上限 8 秒——佇列被毒化時的凍結仍然有界，但遠端路徑上最壞要等到 8 秒才清。

---

## 5. 其他

| Tag | 位置 | 用途 |
|---|---|---|
| `[VIPLE-DIAG]` | `session.cpp` / `d3d11va.cpp` | 解碼器探測與 init 里程碑；`handleKeyEvent` 那組是 IME 調查遺留，量很大 |
| `[VIPLE-LOCNAMES] N of M Steam games have localized names (parse T ms)` | **host** `platform/windows/steam_scanner.cpp`、`platform/linux/vr_linux_steam.cpp`＋`process.cpp` | §LOCNAMES（2.1.273）：主機掃完 Steam 收藏庫後附加 appinfo.vdf 各語言名稱的摘要；N＝整理後（`locnames_policy`）至少剩一個別名的遊戲數、M＝掃到的遊戲數、T＝讀＋解析 appinfo 的毫秒數（檔案簽名快取命中時 0）。只有 (N, M) 變了才印，不印任何遊戲名稱。看這行判斷覆蓋率：N 一直是 0＝這台的 appinfo 沒有可用的本地化名稱（或檔案讀不到、格式不支援）；Windows 在掃描器內印，Linux 由 `process.cpp` 在 Steam snapshot 後印 |
| `[VIPLE-XFER]` | `filetransferclient.cpp` | 檔案傳輸（poll / download / upload）。`FileTransferClient start — host <位址> port <埠> interval=<N>ms` 帶輪詢間隔（2026-11-14）；`poll firing url=…` 是 debug，`viple.xfer` 分類的預設等級是 Info，所以預設不寫進 log。`download finished … ok=<0/1> webmark=<0/1>` 的 webmark＝收到的檔已標記成來自網路（只有 Windows；存不了標記的磁碟是 0）（2.1.197 起）。host 端同名 tag 的取樣規則見文末「2026-11-13～14 新增」 |
| `[VIPLE-OVERLAY]` | `overlaymanager.cpp` | CJK 字型載入；§OVERLAY-ASYNC 起效能統計的文字排版在 `OverlayManager` 自己的背景執行緒（`background text worker unavailable …` 只在執行緒建不起來、退回呼叫端同步排版時印一次） |
| `[VIPLE-INPUT]` | `input.cpp:421` / `mouse.cpp:311` | 滑鼠擷取狀態、指標區域鎖定 |
| `[VIPLE-CACHE]` | `session.cpp:1733` | 同一場內的解碼器探測快取命中（`format=0x… WxH@Nfps vds=…`；§REVIEW-1204 起不跨場、鍵含寬高與幀率） |
| `[VIPLE-DEC-PROBE]` | `session.cpp`（`decprobestore.h`） | §DEC-PROBE-STORE（2026-12-23，只有頭盔）：解碼器探測結果跨場保存。`HARDWARE, saved (N entries)`＝這一場探測成功、存下來；`HARDWARE from a previous session, not probed`＝沿用，不再建測試解碼器（每次省約 190 ms，那一次就沒有 `chooseDecoder testOnly=1`）；`saved probe results dropped (<原因>) - probing again next time`＝解碼器建不起來或自己要求重建，整份丟掉。鍵含 client 版本、系統映像與核心版本、格式、寬高、幀率與會改變解碼器選擇的設定；失敗與軟體解碼不存 |
| `[VIPLE-VK-VIDEO]` | `vulkanvideo.cpp` | Vulkan Video 解碼路徑 |
| `[VIPLE-PREFS]` | 多處 | 設定載入／存檔 |
| `AutoUpdateChecker` / `[AutoUpdateChecker]` | `backend/autoupdatechecker.cpp` | §UPDATE-HEAD 自動更新檢查（每次啟動、5 分鐘 debounce）：`HEAD https://github.com/…/releases/latest` → `HEAD 302 → …/releases/tag/vX`（免 API 配額）→ `up to date` / `update available (head)`；HEAD 失敗才退回 REST API：`GET … (If-None-Match)` → `API 200 OK` / `API 304 Not Modified`（**匿名 304 仍計入 60 次/小時/IP 配額**）/ `API rate limited … back-off until <epoch>`；不打網路時（`debounce`／`back-off`／`error`）用上次快取判斷。發佈當天第一次啟動就該看到 `update available`；沒有就看是哪一行。`--dev-update-url <base>`（只這次執行、不寫設定、不讀環境變數）改打 `<base>/releases/latest`，log：`dev GET …`、`[VIPLE-UPDATE] dev update url …`；不走 debounce、不寫 `autoupdate/*`、失敗不退回 GitHub 快取 |
| `[SC-HID]` | `streaming/input/sc_hid.cpp` | Steam Controller 原生 HID 轉發（見下節；host 端同 tag） |
| `[VIPLE-INPUT-STALL]` | `session.cpp`（watchdog 執行緒，**2.0.249 起只在 Windows**） | 主迴圈（鍵鼠唯一入口）停頓 ≥50 ms 且期間有使用者輸入（`GetLastInputInfo`）、本視窗在前景才記（每 10 ms 檢查）；`phase=SDL_WaitEventTimeout`＝卡在 SDL 內部，`phase=event 0x…`＝我們的 handler，`phase=loop-top`＝迴圈頂端。以前非 Windows 一律當作有輸入而誤報，2.0.249 起 watchdog 整段只在 Windows 編譯，其他平台不再印。**§INPUT-STALL 證據保存（2.0.249）**：停頓 300 ms 與 1000 ms 各抄一次主執行緒堆疊（暫停期間只複製堆疊，恢復後才展開；每格 `模組+RVA (符號+disp)`，最多 32 格；暫停當下迴圈已恢復時註明 `this stack is past the stall`），並抄 WCT 等待鏈（標出 `DEADLOCK CYCLE`；COM 等待只看得到停在 COM 節點）。行：`stall #N: main loop unresponsive N ms so far (phase=…)`、`main thread stack K at N ms (…):`、`wait chain (…)`、`recovered: main loop was unresponsive N ms (phase=…) #N`。**§LOGHYG-STALL（2026-11-27）**：完整堆疊只在這次執行第一次停頓、之後每 60 秒最多一筆；其餘停頓只印觸發行（`[VIPLE-INPUT-STALL] main loop unresponsive N ms with user input pending (phase=…) #N`）與 `recovered` 行，`input-stall.log` 也只收真的有抄堆疊的那幾筆（實測 90 分鐘 19 次、單檔 454 行 → 約 50 行）。同樣內容另存不輪替的 `input-stall.log`（log 目錄，Windows 是 `%TEMP%`；上限 1 MB，超過留後半 512 KB 並加 `[older entries trimmed]`），一般 log 輪替掉之後還找得到。手把熱插拔收掉 SC-HID 改成不阻塞主執行緒（`ScHidPassthrough::stopNonBlocking()`，讀取執行緒 1 秒內沒退出就遺棄）。**§LOGFIX-1215 LD-040（2.1.14）**：匿名 log 顯示舊判定幾乎都是誤報——「有輸入」看的是整台電腦的最後輸入，游標沒被串流視窗抓住時主迴圈只是閒置等待。現在等待相位要停滯超過「等待上限＋50 ms」（Windows 66 ms）才記，其他相位照舊 50 ms；游標是否在本視窗只印成 `inputForUs=`、不拿來擋。行改成恢復時一行 `main loop blocked N ms (phase=…, reported at N ms) #N phaseStalls= inputForUs= wake= … displayChange=`（超過 1 秒未恢復先印 `stall #N: main loop blocked N ms so far`）；閒置等待的堆疊只印一行、其餘只印到第一格 Qt（完整的仍在 `input-stall.log`）；第 10 筆後改成每 60 秒摘要。**§INPUT-STALL-DISPLAY**：透過 `SDL_AddEventWatch` 記錄最近一次 `SDL_DISPLAYEVENT`（任何非 NONE 子型別，含 CONNECTED／DISCONNECTED／ORIENTATION／MOVED 與 sdl2-compat 轉送的模式變更）或 `SDL_WINDOWEVENT_DISPLAY_CHANGED` 的時間，停頓開始後有收到時行尾印 `displayChange=1`（否則 `0`）；照舊抄堆疊與列印，只是 60 秒 `summary:` 不把螢幕變更停頓計入（同一窗另有一般停頓時行尾附 `(excluded N displayChange)`）。另加 `[VIPLE-INPUT-WAKE] late=N (sdlQueue= winQueue=) samples= maxQueued= relMouse= waitCap=`：主迴圈等待逾時回來時佇列裡已有輸入的次數（SDL 沒把迴圈叫醒），每 60 秒有變化才印、場次結束一律印一行。影像由 Pacer 執行緒繪製，所以「畫面正常但鍵鼠斷續」要看這行 |
| `[VIPLE-D3D11] display adapter` | client `d3d11va.cpp`（僅 Windows） | §DXGI-ADAPTER-FALLBACK：格式 `[VIPLE-D3D11] display adapter: index=<n> via=<sdl\|displayconfig\|unknown> display=<\\.\DISPLAYn>`，只在結果與上一次不同時印。先呼叫 `SDL_DXGIGetOutputInfo()`（`via=sdl`）；混合顯卡筆電列不出輸出時退回用 `MonitorFromWindow`→`GetMonitorInfoW`→`QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS)`→LUID 比對 `EnumAdapters1`（`via=displayconfig`）；仍找不到則 `index=-1 via=unknown`，`initialize()` 不放棄 D3D11、改走既有逐張卡嘗試迴圈，`notifyWindowChanged()` 在 `m_Factory->IsCurrent()` 為真且上次與這次皆為 `-1` 時視為未變、不反覆重建 |
| `[VIPLE-LOGFILE] state=open keep=N` | client `main.cpp` | §LOGFIX-1215 LD-042：這次執行有沒有寫 log 檔（Qt 版 Android 2.1.14 起也寫，保留 5 份；其他平台 10 份）。匿名 log 讀不到檔時內文是 `[VIPLE-LOGDROP] log unavailable: <原因碼>`（`stderr-redirected`、`create-failed`、`no-file-log-build`、`file-missing`、`open-failed`、`seek-failed`、`no-path`、`not-started`；上一輪的是 `previous log unavailable: …`） |
| `[VIPLE-LOGDROP] exit marker bg=none\|idle\|stream` | client `backend/logdrop.cpp`（只在 Android） | §LOGFIX-1215 LD-042：app 離開前景時在執行中標記記下當時有沒有在串流。之後行程被系統收掉：`bg=idle` 視為正常關閉、不上傳；`bg=stream` 以 `trigger=killed-in-background` 上傳（不算當機）；沒有 `bg=` 才是當機 |
| `[VIPLE-LOGDROP] exit verdict kind=… cause=… stage=… ran_s=… svc=… upload=…` | **host** `logdrop.cpp`、`logdrop_exitkind.h`、`tools/sunshinesvc.cpp` | §LOGFIX-1215 LD-005：上一輪停在啟動階段時的判定。服務包裝程式每次結束 server 都在 `config\logdrop_svc_exit` 留一筆（原因、方式、結束碼），啟動初期另掛暫時的停止處理（`stop requested during startup`）。正常被要求停止＝不上傳；分不出原因＝`trigger=startup-interrupted`（不算當機）；結束碼是存取違規等＝照舊 `crash` |
| `[VIPLE-STARTUP-STOP] stop requested during <step> - skipping the rest of startup`／`stop requested while the tray icon was being created` | **host** `main.cpp`、`video.cpp`、`upnp.cpp`、`system_tray.cpp` | §STARTUP-STOP（LD-005）：啟動途中收到停止要求時跳過後續耗時步驟並照做既有資源釋放（顯示設定還原、`nvprefs` 還原、虛擬裝置釋放、`task_pool` 收尾）。`<step>` 為固定英文短字：`encoder-probe`、`mdns`、`upnp`、`servers`。第二種（2.1.163 起）是停止剛好落在建立托盤圖示的那幾毫秒：圖示建好後自己收掉，以前主迴圈收不到通知、10 秒後被強制結束 |
| `[VIPLE-AUTO-WAKE] host offline on first poll - wake packet sent\|failed`、`… no MAC address known, cannot wake` | **client** `computermanager.cpp` | §AUTO-WAKE：開了自動喚醒時，每一輪輪詢（程式啟動、進主機清單、結束串流回來）第一次確認主機離線就送一次喚醒封包；同一輪只送一次。沒有這行而主機離線＝自動喚醒沒開，或這一輪已經送過。 |
| `[VIPLE-VR-DUAL] eye_state is in use by pid=<n> - this instance (pid=<m>) leaves it alone until it opens a session`、`… eye_state taken over from pid=<n> by pid=<m> (session created)` | **host** VR runtime（`viple_openxr.cpp`，寫在 runtime 自己的 log） | §EYE-STATE-OWNER：別的行程（例如 Steam 用戶端的探測）在遊戲進行中建立 instance 時，不再清掉遊戲正在用的眼別狀態；真的開圖形 session 才接手。修正前這種探測會讓分眼擷取停住、11 秒後判 `frames_stalled` 退回單顯卡。 |
| `[VIPLE-VKFRUC-SIZE] hw\|vaapi frame WxH larger than allocated WxH, dropped (#N)` | client `vkfruc.cpp` | §REVIEW-1215 H5：解碼幀比開場配置的補幀緩衝區大，這一幀不畫（前 3 次與之後每 600 次印一行）。正常串流不該出現 |
| `[VIPLE-VKFRUC-GPUPICK] PD[i] drm render=M:m primary=M:m desktop=M:m[ <- desktop GPU]`、`… using PD[i]: the desktop renders on it` | client `vkfruc.cpp`（只在 Linux） | 兩張以上顯卡時，選桌面（X／XWayland）正在用的那一張，避免每幀跨顯卡複製（兩張同型號 NVIDIA 實測每幀 30 ms、只剩 33 fps）。`desktop=` 是 DRI3 回報的裝置編號。看到 `using PD` 那張和 KWin 主卡不同，或沒有任何一張被標 `<- desktop GPU`（這時沒有 `using PD` 那一行、照舊選第一張獨顯），就會出現高延遲與大量丟幀。注意：NVIDIA 在 X 之下只有一張卡能顯示時，這個選擇救不了，要把合成器的主卡固定在那一張 |
| `[VIPLE-VKFRUC-QUEUE] skipped interp=N in 10s (total=T), queued last=Q min=M threshold=K, estimate=present_wait\|acquire_wait, display=XHz source=Yfps presents=P, observed=F frames (eligible=E)` | client `vkfruc.cpp` | §FRUC-VK-QUEUE：Vulkan 補幀場次（FIFO／FIFO_RELAXED）每 10 秒一行，有補幀畫面才印。`skipped interp` 是這 10 秒少送的補幀張數與累計；`queued last/min` 是估計送出佇列深度（已送出還沒亮的張數）最近值與每 30 張來源畫面一段的最小值；`threshold` 是學到的門檻（3 以上代表視窗合成平常就多一格、4＝停用）。`estimate=present_wait` 用 `VK_KHR_present_id`＋`VK_KHR_present_wait` 的實際未亮張數；`acquire_wait` 是驅動沒支援時的替代（acquire 被擋時間換算）。`display` 是查到的螢幕更新率、`source` 是主機來源幀率、`presents` 是正常節奏每張要送幾張；`eligible` 是其中符合套用條件（更新率跟得上送出張數、非 VRR／MAILBOX／IMMEDIATE）的張數。正常不該一直跳；一直跳或 `threshold=4` 代表佇列或更新率設定有問題 |
| `[VIPLE-VKFRUC-PACE] present_wait enabled\|unavailable, using acquire wait estimate (present_id=N present_wait=N features=N/N)` | client `vkfruc.cpp` | §FRUC-VK-QUEUE：初始化裝置時一行，說明這個驅動有沒有接到 `VK_KHR_present_id`／`VK_KHR_present_wait` 並拿來量未亮張數；沒有就退回 acquire 等待時間推估。`vkWaitForPresentKHR` 失敗時另有 `[VIPLE-VKFRUC-PACE] vkWaitForPresentKHR(id) returned N — falling back to acquire wait` |
| `[VIPLE-WEBAUTH] first-time credential setup refused: not from this computer` | **host** `confighttp.cpp` | §REVIEW-1215 H1：還沒設 Web UI 帳密時，從主機以外的位址送首次設定被拒（403）。在主機上開 `https://localhost:47990`，或用 `--creds` |
| `[VIPLE-LAUNCH-FAIL] code=N reason=…` / `[VIPLE-LAUNCH-FAIL-UI] dialog shown\|toast shown` | Android `NvConnection.java`、`Game.java`、`vr/VrStreamActivity.java` | §LOGFIX-1215 LD-010：host 用 HTTP 拒絕啟動（403、503、400…）時記下代碼與 host 給的原因（限長、遮掉別台裝置的名稱）；失敗對話框現在顯示 host 的原因與一句說明，Quest 改成先提示再退出 |
| `[VIPLE-VR-NOTICE] code=<c> reason=<r>` / `unknown code=<c> reason=<r>` / `ignored: payload too short (len=N)` | Android `jni/viple-openxr/qxr_vrmsg.cpp`、`Game.java`、`vr/VrStreamActivity.java` | §VR-NOTICE：只有 VR 場次（Quest 的 `VrStreamActivity`；Game 的 `vr_emulate`／`glasses_vr` 走同一個 message sink）會收到 host 的 S2C NOTICE（0x0A，`{u8 code}` 或 `{u8 code, u8 reason}`）；平面場次沒有 vrFlags，common-c 直接忽略。原生日誌記 code 與 reason（沒有第二個 byte 時 reason=0），再經 JNI `onVrNotice` 回主執行緒用 Toast 顯示（不搶焦點、不結束串流）。同一則 code＋reason 的 reliable 重傳由原生去重，畫面端另在 5 秒內不重複顯示；payload 0 byte 忽略並記 `ignored`。不認得的 code 只記 `unknown` 不顯示，不當成場次結束（Qt client 仍記在 `[VIPLE-VR-PADMODE] server notice <c>`） |
| `[VIPLE-INPUT-GAP]` / `[VIPLE-INPUT-QUEUE-LAG]` / `[VIPLE-INPUT-SENDINPUT-SLOW]` | **host** `stream.cpp` / `input.cpp` / `platform/windows/input.cpp` | 輸入封包到達間隔 >150 ms（前 1 秒 ≥30 包才算；2026-12-23 起 10 秒最多一行，`skipped= skippedMax=`＝上一行之後略過幾次與其中最長的毫秒數）／task_pool 排隊 ≥50 ms／`SendInput` ≥20 ms（被其他行程的 low-level hook 卡住）。四者對時可分辨停頓在 client、傳輸還是 host 注入 |
| `[VIPLE-QLOG] §S.19 cooldown armed f=N (K.14 pending\|skipped)` / `IDR-REQ` / `IDR-EMIT` / `IDR-SUPPRESS` | **host** `video.cpp` encode_run | IDR cooldown 閘門：`armed` 標示本 encoder 生命期起點（`K.14 skipped: rebuilt encoder`＝顯示拓樸切換後重建）；client 要 IDR 卻只見 SUPPRESS、無 EMIT 就是 §S.19-INIT-FIX 修掉的永久凍結型態。`IDR-EMIT f=1 (opening, cooldown not started)`＝session 開場 host 自己要的那一張，不啟動冷卻（§IDR-OPEN，2026-11-14）；`§K.14` 第 16 幀的重送同樣不重設冷卻。開場之後 client 的第一個 `IDR-REQ` 應該緊接同一幀的 `IDR-EMIT … (cooldown OK)`。**2.0.245 起（§IDR-FAST）桌面 session 不再丟請求**：平常最短間隔 250 ms、10 秒內送滿 3 張後 1500 ms，落在間隔內的印 `IDR-DEFER …`、到期印 `IDR-EMIT … (deferred request)`；壅塞提示另印 `IDR-GAP congestion hint on|off`（§P2）。`IDR-SUPPRESS` 只剩 VR session 會印。細節見第 4 節「2D 丟包後的恢復」 |
| `[VIPLE-UPDATE]` | **host** `self_update.cpp` / `system_tray.cpp` | §SELF-UPDATE 常駐圖示兩段式「Check for updates...」→「Install update vX」與 CLI `--check-update`／`--self-update [--force] [package]`：`latest via HEAD: X`（github.com 302 取 tag，免 API 配額）／`falling back to API`／`up to date`／`update available: A → B`／`downloaded … bytes`／`sha256 verified`（GitHub asset digest，拿不到就拒裝）／`updater launched (pid N) … service=1`（Windows：PowerShell 腳本在 `<install>/config/update`，停 service→rename .old→覆蓋→啟 service，失敗回滾；細節在 `config/self_update.log`）／`sudo path rc=` `pkexec path rc=`（Linux：helper 有 apt-get 時先 `apt-get -s install` 模擬，不行就不安裝、不動舊檔，也不再退回 `dpkg -i`；沒有 apt 才比對 Depends＋`dpkg --dry-run` 後用 dpkg。helper 結束碼 7＝這台裝不了（相依不滿足，舊檔完整保留），2＝安裝失敗（可能暫時性），5＝裝好但起不來；失敗原因在 `~/.config/sunshine/self_update.log`、主機 log 的 `[VIPLE-UPDATE]` 與 `<config>/self_update.result` 第一行 `FAILED …`；`self_update.bad` 第三欄 install／start 讓自動更新不再重下載同一版，手動仍可重試。細節在 `~/.config/sunshine/self_update.log`）／`self-update completed: now running X` 或 `last self-update failed: …`（重啟後讀 result 檔）。**§UPDATE-NOTES-TRAY（2.0.252）**：常駐圖示的「有新版」通知多一行這一版的標題——每個新版號在一個行程裡只多查一次 `releases/tags/v<ver>`（逾時 10 秒；查失敗也算查過，不重查，保住匿名 API 配額），依 web 設定頁的語系（`locale` 以 `zh` 開頭取中文段）在 release notes 的 `# 繁體中文` 分隔行切段、取該段第一個 `## ` 標題（沒有分隔行就用唯一的那段，選定那段沒標題就退回另一段），截到 120 字元、通知內文放不下就不接：`release notes summary for vX (zh\|en): …\|<none>`／`release notes for vX not available (…)`；查詢期間按「Install update」會回 `Still finishing the update check. Try again in a moment.`。**Linux 更新授權（2.0.252）**：.deb 附固定路徑的 helper `<prefix>/libexec/viplestream-server/self-update` 與 polkit 政策 `<datadir>/polkit-1/actions/app.viplestream.server.self-update.policy`（action `app.viplestream.server.self-update`，三種情境都是 `auth_admin`），pkexec 的授權對話框顯示看得懂的說明；helper 必須是 root 擁有、group／other 不可寫才用，否則退回寫到使用者目錄的內嵌腳本：`installer: helper …\|embedded script …`。prefix 不是 `/usr` 時政策檔不生效（pkexec 顯示預設提示）；FreeBSD、AppImage、Flatpak 不用 helper。**自我更新強化**：Windows 提權前先重驗腳本與 zip 的 sha256；提權的子行程不直接執行 `%LOCALAPPDATA%` 的腳本，改跑寫在命令列的開機程式，把腳本複製到 `<install>\config\update\elevated-*`（只有 Admin/SYSTEM 可寫）驗過雜湊才執行複本（不符結束碼 6、無法複製 7）；zip 不在 `config\update` 底下時同樣先複製再驗；逾時只有 `phase=starting` 會結束腳本，`replacing` 之後留著並寫 `self_update.timeout`；服務 `ImagePath` 指到自己的 `tools\viplestream-svc.exe` 時補成加引號的形式 |
| `[VIPLE-UI-NAV]` | `gui/sdlgamepadkeynavigation.cpp` | 介面（不是串流中）的手把導覽，§UI-SCROLL（2026-10-11）。每次啟用手把導覽（啟動、串流或 VR 子行程結束回到介面）各印一行：`enabled: N gamepad(s): <名稱…>` = 介面行程看到的手把；`polling started (window has focus)` = 視窗拿到焦點、開始輪詢（沒有這一行＝視窗沒有焦點，手把在介面裡不會有反應）；`first gamepad input: button N (uiNav=0\|1)` = 第一個按鍵進來了（`uiNav=1`＝設定頁的 Tab 導覽模式）；`right stick scroll in use (axis=N)` = 第一次用右搖桿捲設定頁。另有 `gamepad added: <名稱> (now N)` = 啟用之後才接上的手把。使用者回報「手把在介面裡沒反應」時，先看有沒有前兩行、手把的名稱是什麼。影片模式選片頁（捲動模式）另印 `10s input: wheel=N keys=N clicks=N`：雷射指標模式實測只有 clicks，搖桿到不了視窗。`gamepad navigation not started: this process has no window to navigate`（每個行程最多一行，2026-11-14）＝頭盔 VR 介面（`--vr-shell`）與 Qt 用 offscreen 的串流子行程不開介面的手把導覽，這些行程不會有 `enabled: …`；串流本身的手把（`SdlInputHandler`）不受影響 |
| `[VIPLE-UI-HOST]` | `gui/PcView.qml`、`gui/appmodel.cpp`、`backend/computermanager.cpp`、`backend/hostwake.cpp` | 介面與主機的上下線、喚醒。點主機：`activate host=… via=… online=…`；等它上線：`waking host=…`、`host online after wait host=… woke=… ms=…`、`wait gave up …`、`wait cancelled … reason=…`。**§HOST-ASLEEP（2026-12-17，主機閒置睡著）**：`host went offline host=… on=app-list\|video\|desktop-launch wakeable=…` ＝ 在那台的頁面上發現它離線，回到主機清單並開「離線、要不要喚醒」的對話框（不會自動喚醒）；`back to the app list host=…` ＝ 喚醒後回到遊戲清單；`check before launch host=… answered\|no answer ms=N` ＝ 開串流前的 TCP 確認（沒回應約 4 秒、不送 `/launch`；接著就會有 `host went offline`）；`user activity hint on\|off host=…` ＝ 對這台的 `/serverinfo` 輪詢開始／停止帶 `vipleactive=1`（頁面開著而且 60 秒內有輸入；主機端對應 `[VIPLE-MEDIA] keep-awake`），頭盔放著卻一直沒有 `off` 就是把抖動當成輸入了；`video: the PC stopped answering, waking host=…` ＝ 播影片時連不上，播放器送了喚醒封包（之後重試 60 秒，看 `[VIPLE-PLAYER] reconnected …`）；`video: no wake-up available for this PC (<原因>)` ＝ 這支影片的主機沒辦法喚醒（不在存檔清單、位址分不出是哪一台、沒有 MAC） |
| `[VIPLE-HOST-OUTDATED]` | `gui/computermodel.cpp`（規則在 `backend/hostoutdated.h`；Android 印同一行） | §HOST-OUTDATED（2.1.196 起）：`server=<主機版號> client=<app 版號>`。在線上的 VipleStream 主機比這個 app 舊，主機清單的卡片有「更新主機以使用新功能」的標記。每台主機每次執行只記一次，不寫主機名稱。`server=?` ＝主機沒有回報版號（還不會回報的舊版）。版號格式看不懂、離線、版號相同或較新、原版 Sunshine 都不標也不記 |
| `[VIPLE-SRV-VER]` | `session.cpp`（桌面 2.0.409 起）；`NvConnection.java`（Android 2.1.198 起） | §VIPLE-SRV-VER：每場開場取得 `/serverinfo` 後一行 `viplestream=<主機 VipleStream 版號或 none> gfe=<點換成底線的 GFE 版號> platform=<windows\|linux\|macos\|unknown> (pcvr=<0\|1> switchable=<0\|1> viple=<0\|1>)`。資料來源同 `[VIPLE-HOST-OUTDATED]`，不含位址與主機名稱。沒有版號的舊主機 `viplestream=none`；GFE 點換底線避免匿名化當成 IPv4。平台缺欄位時只有 `DisplayModeSwitchable=1` 推成 `windows`，否則 `unknown`。重新連線與經中繼開場同樣各印一次 |
| `[VIPLE-HID]` | `backend/hidprobe.cpp` + 四個閘控點（`gamepad.cpp` getUnmappedGamepads / `sdlgamepadkeynavigation.cpp` enable / `input.cpp` SdlInputHandler ctor / `sc_hid.cpp` prepare） | 啟動前與每場開始前的 HID 探測（§HID-PROBE，2026-09-19 Puck 卡死事故）。`probe (startup\|refresh) OK: N HID interface(s) responded in X ms (slowest VID:PID Y ms, limit 1000 ms)` = 正常；`UNRESPONSIVE <name> vid= pid= stuck_at=<CreateFile\|HidD_GetAttributes\|HidD_GetProductString\|enumeration> path=` = 該裝置無回應 → 手把偵測、手把 UI 導覽、串流手把與 SC-HID 停用，各閘控點各印一行 `skipped/refused`；重插裝置後下一次 refresh（開串流／回 UI）自動恢復，不必重啟。**刻意比 SDL 保守**：對所有 HID 介面查字串，卡死的普通鍵鼠也會觸發。`(simulated via VIPLE_HID_PROBE_SIMULATE_HANG, dev-only)` = 測試注入（`VID:PID` 直接注入；`VID:PID:stall` 對實體介面真的卡在字串查詢；`enumerate:stall` 整個列舉逾時），不是真故障 |
| `[VIPLE-CTRL]` | `ControlStream.c`（common-c，Q／A 兩份相同） | 控制通道的防衛，四種行都代表防衛生效（拒送、改送 IDR 或忽略），不是崩潰。**§F2**（`sendMessageEnet` 加密分支）：`§F2 payload too large (ptype=0x%04x len=%d) — limit 251, dropped (count=N)` ＝ 明文超過 256 B stack buffer（payload 上限 251 B）被拒送、回傳 false；前 10 次都印、之後每 1000 次一筆。現有呼叫端都是固定長度（最大是 input 132 B），**1.5.x 正常 log 不該出現**；出現代表有新呼叫端（2.0 VR 送出 API）組出超長封包。**§F1-DBG-ASSERT**（幀號狀態倒帶，三行都改送 IDR）：`Invalid frame loss range (%u to %u) — requesting IDR frame instead`（`queueFrameInvalidationTuple`，每秒最多 1 筆）、`Non-monotonic RFI ranges (start %u, last end %u) — requesting IDR frame instead`（`referenceFrameControlFunc` 聚合時）、`connectionSawFrame: stale frame=%u (lastSeen=%u) — ignored`（倒退幀號不計入統計，每秒最多 1 筆）。這三行與 `[VIPLE-DEPACK] notifyFrameLost: stale` 同時出現＝§FRZ-WATCHDOG 哨兵重置後採納了 failback 殘留的 stale 幀；舊版 Android（debug native、assert 生效）會在這裡 SIGABRT 閃退 |
| `[VIPLE-MPQUIC] §M01-C …` | `ControlStream.c`（common-c，Q／A 兩份相同） | §M01-C ENet 斷線後的重連。以前 §Q-ENET-RECONNECT 只在找到有線網卡時才重連，只有 Wi-Fi 的裝置（手機、筆電）斷線後永遠不重連、120 秒後放棄輸入。現在改看「到 host 的路由是否可用」：`route to host available (local=…)` / `route to host lost` / `route to host now via local=… (was …) — backoff reset`（換了出口介面就重設退避）；`host rejected ENet reconnect (stale peer?)` 是 host 端舊 peer 還在，會繼續重試；重連後約 5 秒印 `ENet healthy rtt=…`（或 `NOT healthy`）。`ENet still down after 120 s … input via QUIC datagram (unreliable), still retrying` 代表輸入暫時走 QUIC datagram、不保證送達；`QUIC transport dead while ENet down — terminating` 是兩條都斷、結束連線 |
| `[VIPLE-MPQUIC] §Q.path-recovery: thread …` | `QuicTransport.c`（common-c，Q／A 兩份相同） | §M01-E 路徑復原執行緒的生命週期：`thread started` → `thread exiting` → `thread joined`。**每個用過 QUIC 的 session 收尾時都要有一行 `thread joined`**，包括 QUIC 閒置逾時或 path 全滅走 `§K.13 IO loop bail` 的情況。2026-09-26 以前 bail 路徑會跳過 join：debug 版在 `Platform.c` 的 `activeThreads == 0` assert 中止，release 版洩漏執行緒。有 `thread started` 卻沒有 `thread joined` 就是 regression |
| `[VIPLE-MPQUIC] §MP-ONLINK …`、`§MP-BINDDEV …` | `Connection.c`、`QuicTransport.c`、`PlatformNetIf.c`（common-c，Q／A 兩份相同） | 多路徑配對。`§MP-ONLINK: if <n> '<name>' /<prefix> shares subnet with peer <i> (-2=primary) — pairing only that peer (added\|failed)`：server 有位址和這張網卡同子網路時只配那一個（例：Steam Frame 的 `wlanap` 10.35.78.1/24 只配 host 適配器的 10.35.78.x），不再拿主位址、Tailscale、公網位址去試。以前 Linux（weak host）會形成上行走家用 Wi-Fi、下行走適配器的不對稱路徑，還吃光 picoquic 的 path ID，真正的對稱位址落得 `probe_new_path failed (1088)`（PATH_ID_BLOCKED）。`§MP-BINDDEV: SO_BINDTODEVICE '<name>' failed (errno N)`（僅 Linux／Android）＝ subflow socket 綁網卡失敗、退回舊行為；注意綁定後 Linux 對沒有路由的目的地會假設 on-link，connect() 仍會通過，所以配對正確性靠 §MP-ONLINK |
| `[VIPLE-MPQUIC] §Q-DEAD-IF: if <n> '<名稱>' path died (<次數> in a row, received=yes/no); next try in <秒> s`／`… never reached the host in <次數> tries; waiting for a network change` | `QuicTransport.c`（common-c，Q／A 兩份相同） | 反覆建不起來的網卡退避重試：這條連線裡從沒收到封包的 10→160 秒共 5 次後停到網卡或位址改變；曾經通過的第一次馬上重建、之後最多隔 60 秒。 |
| `[VIPLE-MPQUIC] §Q-PATH-BUDGET: <n> extra paths used on this connection; …` | `QuicTransport.c`（common-c，Q／A 兩份相同） | 每條連線最多建 20 條新路徑（對端的舊版 picoquic 在第 21 次刪除時會弄壞主路徑）。每條連線最多印一次；平常有退避，看到它代表網路切換很頻繁。 |
| `[VIPLE-MPQUIC] §MP-ROUTECHK …` | `QuicTransport.c`（common-c，Q／A 兩份相同；只在非 Android 的 Linux 生效） | `§MP-ROUTECHK: if <n> '<name>' has no route to peer in main table; skipping path`：主路由表（/proc/net/route）裡這張網卡沒有任何路由通往 peer（連預設路由都沒有），不建路徑。例：Steam Frame 的 host 適配器沒連上時，wlanap 只剩 10.35.78.0/24，對 server 的 LAN／Tailscale／公網位址都會被跳過；以前這些組合會變成死路並吃掉 path ID。VPN 介面（Tailscale 用 table 52）與讀不到 /proc/net/route 時不套用 |
| （無專屬 log）§MP-VERIFIED | **host** `quic_server.cpp` | 影像路徑選擇：path 1+ 必須 `first_tuple->challenge_verified`（路徑驗證完成）才能載視訊或被緊急升級；第一次選路（`_lastVideoPath == -2`）直接用健康的 path 0。觀察點是既有的 `§Q-PATH-SWITCH: bestVideoPath -2(...) -> 0(...)`：多路徑 session 的第一次切換應該是到 0；若是到其他 path 就是 regression。起因：Steam Frame 上未驗證的新路徑（初始 cwin 69 KB）贏過剛被 §K.14 重置到 59 KB 的 path 0，3 秒丟 1680 包 |
| `[VIPLE-MPQUIC] §Q-DGRAM-RETRY: requeue flow=<1 影像｜2 聲音｜3 控制> len=<n> ret=<n> attempt=<n>` | host `quic_server.cpp`、`datagram_retry.h` | 2.1.199 起：picoquic 暫時不收的封包放回佇列最前面、下一輪再送，最多 4 次（整個行程只印前 20 行）。總數看 `§K.10` 每條 flow 的 `REQ=`（重排）與 `DROP=`（最後丟掉） |
| `[VIPLE-MPQUIC] §Q-ACCT …` | **host** `quic_server.cpp`、client `QuicTransport.c`（common-c，Q／A 兩份相同） | QUIC 影像逐序號對帳（2026-09-29 用來抓出 §Q-MTU-PIN）。client：`§K.10 path[i] … rxPkts=N`（socket 取得的原始封包）、`§Q-ACCT client: pqRecv= pqSent=`（picoquic 成功處理／送出）、`§Q-ACCT skip seq=S count=N sinceDeliver=… buffered=…`（抖動緩衝逾時跳過的序號，每行程最多 30 行）。host：`§Q-ACCT server <addr>: pqSent= pqRecv= retx= spurious=`（5 秒一行）、每條連線每 10 秒檢查一次 `§Q-ACCT dgram: queued-only= acked= lost= spurious=`＋`§Q-ACCT lost seqs:`＋`§Q-ACCT queued-never-acked seqs:`（2026-12-23 起：有新的遺失或連線結束時三行都印；沒有新遺失時只有 dgram 那一行、60 秒一次）（picoquic datagram_acked／lost／spurious 回呼逐序號記帳）。判讀：client 的 skip 序號若出現在 host 的 queued-never-acked＝資料報排入 picoquic 後沒被送出；出現在 lost＝真的網路遺失；host 標 acked＝client 內部丟掉。queued-only 少量（1～2）是統計當下仍在途 |
| `[VIPLE-MPQUIC] §Q-LOSS-RXCHECK: subflow N … send loss=X% but downstream healthy (rx …, base …) — not demoting`、`§Q-LOSS-DEMOTE: subflow N … loss=X% sustained …`；`§K.10 … path[i] … loss= sent= lost= timerLost= spur= ackOnly=` | `QuicTransport.c`、`QuicLossPolicy.h`、`QuicAckOnlyWatch.h`（common-c，Q／A 兩份相同） | client **送出**封包的丟包率（§Q-LOSS-ACKONLY，2026-12-20 改算法）。`sent`／`lost` 是 picoquic 的原始累積值，含純 ACK 封包；對方不會為純 ACK 封包回 ACK，計時到期就被記成 `lost`，多半不會再算進 `spur`，所以**沒丟包的連線 `lost` 也會有 `sent` 的四到七成，不可以直接拿來當丟包率**。`ackOnly`＝這種不知道結果的封包數（兩條以上路徑時，探測逾時整批移走的純 ACK 之後會算進 `spur`，不算在這裡）；`loss=` 與上面兩行的百分比是 `(lost − spur − ackOnly) / (sent − ackOnly)`，累積 20 個（顯示）／50 個（降級判斷）才更新。路徑連續兩次以上探測沒回應時，純 ACK 封包照樣算遺失。**沒有 `ackOnly=` 欄位的舊 log，百分比含純 ACK 封包，沒丟包也可能印幾十趴**；有這個欄位的 log 還印出幾十趴，才要當成真的丟包查。 |
| `[VIPLE-MPQUIC] jitter resync …`、`recovered alt-peer subflow …`、`ICMP probe … no reply (treated as reachable)`；`[VIPLE-VR-LINK] … pausing this link's receive side for 2000 ms` | `QuicTransport.c`、`VrMultiLink.c`（common-c，Q／A 兩份相同） | 2.0.12 依雲端審查（PR #4）修正。`jitter resync flow=F expected=E got=G idle=Nms`：中斷太久、序號前進超過半圈（int16 diff 變負）時重新對齊，以前恢復後的封包會全被當遲到丟掉。`recovered alt-peer subflow`：只能走 alt peer（Tailscale／WAN 位址）的網卡，路徑被刪後依原 peer 重建。Linux／Android 的 ICMP 探測改成真的送 echo；收不到回應仍當可達（Windows host 預設不回 echo），只有 kernel 回報到不了才 `FAILED`。多連線某條 socket 收到非暫時性錯誤時改成暫停 2 秒再試（以前整場停收）|
| `[VIPLE-MPQUIC] §Q-PROBE-TCP: ICMP failed, TCP probe OK/FAILED`、`§Q-ENET-RECONNECT: lossStats thread restarted`；`§K.17 grace: … giving up (timeout\|budget)` | `QuicTransport.c`、`ControlStream.c`、`RtpVideoQueue.c`（common-c，Q／A 兩份相同） | 2.0.16。可達性探測 ICMP 失敗時改用 TCP 連 host 的 RTSP 埠再確認（Windows host 預設不回 ping：以前 Phase B 拒掉能通的第二路徑、failover 後 REGAIN 存活章永遠蓋不到）。§Q-LOSS-DEMOTE 的 loss 改扣掉 picoquic 的假丟包（spurious）並累積 50 個送出封包才判一次：以前 LAN 上每場第 36 秒誤判 40～71% 丟包、把影像踢到 Tailscale。ENet 重連成功後重開 lossStats 執行緒（以前整場沒有 FEC 狀態與定期 ping）。§K.17 延後的下一幀封包最多等 10 ms（`timeout`），以前要等 host 再送下一個封包 |
| `[VIPLE-MPQUIC] §Q-CTRL-FRAMING …`、`§Q-SOCK-NONBLOCK …`、`§Q-VIDEOPATH-ID …`、`§Q-SINGLE-SURVIVOR …`、`§Q-GRACE-CAP …` | **host** `quic_server.cpp` | 2.0.18 依雲端審查 PR #6。`CTRL-FRAMING: unknown stream #0 marker`＝stream #0 出現不認得的標記（stream #0 現在依 I／P 各 1 byte、U＋FEC 狀態 22 bytes 切訊息，以前合併送達時只處理第一則）。`SOCK-NONBLOCK: sendto would block — dropped N`＝送出緩衝滿（多半某張網卡卡住）丟包，IO 迴圈不再被卡住。`VIDEOPATH-ID: video path id=… index a -> b\|gone`＝picoquic 刪路徑壓縮陣列後重新換算影像路徑。`SINGLE-SURVIVOR`＝載影像的路徑被刪、改在唯一剩下的路徑上繼續（發 light IDR，不算全斷）。`GRACE-CAP: … not re-arming`＝換路振盪時 grace 已連續 20 s，不再重設（§Q-STALE 才會恢復）。failover 期間 reinject 的 IDR 改走 cnx-level queue（`§Q-REINJECT … [cnx-fallback]` 不再出現 path≥0） |
| `[VIPLE-MPQUIC] §Q-MEDIA-UDP-FALLBACK …`（client）；`§AUDIO-PORT-LEARN: learned client audio port N`、`[PUNCH] rate limit: suppressed N`、`[VIPLE-FEC] FEC status (enet-fec\|quic-fec)`（host） | `VideoStream.c`、`AudioStream.c`（common-c）；**host** `stream.cpp` | 2.0.20／2.0.21 依雲端審查 PR #7。client：QUIC 中途死掉時影像／音訊改讀 RTP/UDP（server 每幀重新判斷、會改送 UDP，以前 client 只讀 QUIC ring 永久凍結）。host：R.1 略過音訊 ping 時背景學 client 的音訊 port，退回 UDP 才送得到（以前送 port 0）；打洞封包每秒最多回 20 個 ACK、印 5 行；ENet 斷線後 ABR 不再沿用凍結的 RTT；§Q-SERVER-GRACE 改每次延 5 s（正常結束不再多撐 30 s）；安靜期也推進 FEC 窗起點；ENet／QUIC 兩份 FEC 狀態處理合成 `on_fec_status_locked` |
| `[VIPLE-MPQUIC] §MP-SINGLE-AVAIL: path id=… became available while video is on path N — set back to backup` | **host** `quic_server.cpp` | server 端只讓影像路徑是 available（根因已由 picoquic fork §MP-PERPATH-WAKE／§MP-PERPATH-DG 修掉，此守衛保留為保守設計）。**原缺陷**：兩條以上 available 時，影像所在（非最低 RTT）路徑的 per-path queue 會被餓死——路徑有被選中、pacing／cwin 都放行，卻組不出資料封包（inFlight=0、佇列一路漲；client 16 s 無幀後自行斷線）。新路徑本來就設 backup，但 client 之後的 PATH_AVAILABLE 會蓋掉，這裡設回去。寬限：該路徑持續 available ≥ 0.5 s、影像路徑一直非 backup、距上次非初次換路 ≥ 3 s（client §Q-LOSS-DEMOTE 同時送 AVAILABLE＋BACKUP，先到的不可被立刻打回）。曾試過 server 主動把 backup 改 available 做探測（§MP-PROBE）與尊重 client 狀態（§MP-PEER-STATUS），都會觸發此缺陷，已移除 |
| `[VIPLE-MPQUIC] §MP-SCHED-DIAG video path N queue>500 with nothing in flight \| i<k> id= bk= cwin= inTr= poll= paced= cong= sel= …` | **host** `quic_server.cpp` | 上述餓死特徵（影像路徑佇列 > 500 且 inFlight=0）出現時才印各路徑 picoquic 排程計數增量，10 s 節流。picoquic fork 修正後不應再出現；出現就是 §MP-PERPATH-WAKE／DG regression |
| （無專屬 log）§MP-PERPATH-WAKE／§MP-PERPATH-DG | picoquic fork `sender.c`、`paths.c` | 多 available 路徑時 per-path datagram 佇列的排程修正：`picoquic_prepare_packet_ex` 設定喚醒時間前，若有可用、已驗證、未壅塞路徑的 per-path 佇列還有資料，就在 pacing 允許時立即喚醒；`picoquic_sort_available_paths` 優先選這種路徑，ACK 搭在任一路徑的封包上。修正前排程器每次挑最低 RTT 路徑回 ACK、沒東西送就按那條路徑的計時器長睡（約 70 次 prepare/s），影像路徑佇列餓死 |
| `[VIPLE-MPQUIC] §MP-FAST-STALL: subflow N (if M) carried X Mbps, nothing received for Ys while subflow K is alive` | client `QuicTransport.c`（common-c，Q／A 兩份相同） | 正在載影像（上個統計週期 ≥ 1 Mbps）的路徑完全收不到 max(5×RTT, 1 s) 即判停滯（原 3 s），條件：有替代路徑（3 s 內有收的活躍路徑，或 ICMP 探測 25 s 內新鮮、且 10 s 內沒被標 INACTIVE 的 standby）、本路徑升級已滿 3 s。Frame 斷路接手 1.07～2.0 s（基準 3.87 s）；替代路徑的活性判斷不到時退回 3 s 規則（實測 3.1～3.5 s） |
| `[VIPLE-MPQUIC] §Q-STALL-FALLBACK: …`（client 與 **host**） | client `QuicTransport.c`（common-c，Q／A 兩份相同）；**host** `stream.cpp`、`quic_server.cpp` | 2.1.29。QUIC 停住、ENet 控制連線還通時提早退回 UDP（以前要等 picoquic 30 秒閒置逾時）。條件都是：QUIC ready 滿 10 秒、ENet 最近 2 秒內有收到、且 6 秒沒收到 QUIC。client 看的是 **datagram**（影像／音訊；§Q-STALL-DGRAM，ACK、PING 這類控制封包不算）：`no QUIC datagram from the host for N ms while the ENet control connection is answering (last ACK N ms ago) - closing QUIC, the stream continues over UDP`，接著 `§Q-MEDIA-UDP-FALLBACK`；ENet 也安靜時改印 `… but the ENet control connection is quiet too … - not falling back`（每 10 秒最多一行，交給原本的斷線流程）。host 看 picoquic 的收包時間（§Q-STALL-RXFRESH：每次 drain 更新；以前藏在每 500 次非空 drain 才跑的統計裡，靜止桌面約 8 秒更新一次，6 秒門檻會誤判並收掉正常的 QUIC）：`no QUIC packet from the client for N ms while its ENet control connection answers (last ACK N ms ago) - retiring QUIC, video and audio continue over UDP`，接著 `§M01-D retired …`，並要一張 IDR。VR 多連線、2D 多連線的場次兩端都不套用。實際上靠影像判斷（host 靜止畫面也照幀率送；音訊沒聲音時不送），所以 host 自己的影像停 6 秒以上時也會退回 UDP（串流照常、只是不再用 QUIC）。12-18 Pixel 9 經 Tailscale、host 單向擋 QUIC 入口 20 秒：host 6.2 秒、client 約 7 秒退回，影像接著走 UDP |
| `[VIPLE-MPQUIC] §Q-RTT-PICK: control reconnect via <位址> (fastest live path, <N> ms)`／`control connection is at <N> ms while another path is at <N> ms - moving it there` | client `ControlStream.c`、`QuicRttPick.h`（common-c，Q／A 兩份相同） | 2.1.273。控制連線（鍵盤滑鼠）依 QUIC 量到的延遲挑路：重連時直接連最快那條路的 host 位址；平常比最快的路慢 30 ms 以上而且超過四成、持續 10 秒就搬過去，兩次至少隔 60 秒。以前只照系統路由，影像換到好的路時控制連線仍接回壞的那條。同一個門檻也用在 `§Q-STANDBY-REGAIN`：同等級的路徑（例如兩條都是 VPN）連續 3 次探測都明顯比較快就換回來，以前永遠不換 |
| `[VIPLE-MPQUIC] §Q-VPN-ONLY-PEER: if N '<名稱>' is not the VPN and the host address is only reachable through it; skipping path` | client `QuicTransport.c`（common-c，Q／A 兩份相同） | 2.1.29。第一條路徑走 VPN、host 位址又是 Tailscale 的位址（100.64.0.0/10、fd7a:115c:a1e0::/48）時，不在實體網卡上建到那個位址的路徑（到 host 公網、區網位址的路徑照舊）。以前 Android 收不到 ICMP 回覆就當可達，在行動網路上建了一條到 100.x 的路徑：從沒收到封包、統計停滯，§Q-DEAD-IF 每 20 秒重建一次。每次執行最多 4 行 |
| `[VIPLE-MPQUIC] §Q-SEND-ERR: sendto failed (error N, len=N, if N, N failure(s) since the last line)` | client `QuicTransport.c`（common-c，Q／A 兩份相同） | 2.1.29。QUIC 的 UDP 送出失敗（以前完全沒有紀錄）。第一次與之後每 5 秒一行。一個方向的 QUIC 停住時，沒有這行＝本機送出成功、封包是在路上掉的 |
| `[VIPLE-CTRL-ADDR] control connection moved to … (verified; changes=N foreign_dropped=N)`、`[VIPLE-CTRL-ADDR] a control packet from the new address failed verification - went back to the previous address, session kept` | **host** `stream.cpp`；enet `protocol.c`、`peer.c`（三份逐位元組相同） | 2.1.29 §ENET-SRC-CHECK（審查 R076）。ENet 以前不檢查來源位址，任何人送一個封包就能把控制連線搶走。現在目前位址還有在收（1 秒內）時，別的位址來的封包直接丟掉（`foreign_dropped` 計數）；目前位址安靜滿 1 秒才採用新位址（NAT 重綁定、換網卡），而且要等第一個通過解密的控制訊息才確認，解密失敗就退回原位址、不結束場次 |
| `[VIPLE-CTRL-BYE]` | **host** `stream.cpp`（規則 `bcast_guard.h`）；client `Misc.c`、`ControlStream.c`、`Connection.c`、`VrMultiLink.c`、`StreamGuards.h`（common-c，Q／A 兩份相同） | §CTRL-BYE：`[VIPLE-CTRL-BYE] client ended the session - closing now`（info；ENet 斷線路徑）；若 ENet 已斷／重連中／已由 QUIC failover 繞道而改走替代通道，則印同一行並附後綴 ` (via quic)`、` (via multilink)`（或經加密控制通道送達的 ` (via enet)`）。client 主動呼叫 `LiStopConnection` 正常離開時，ENet 斷線附帶識別值 `0x56504C51`（`VIPLE_ENET_BYE_USER`）；ENet 不可用時改送加密控制訊息 `0x5513`（`VIPLE_CTRL_BYE_PTYPE`，payload 為 little-endian `0x56504C51`），經 QUIC 控制備援（`QUIC_FLOW_INPUT`，須 `controlProtocolType == 13` 通過 `IDX_ENCRYPTED` 驗證與防重放）或 VR／平面多連線（`VIPLE_VR_LINK_T_DATA`，經 AES-GCM 驗證與防重放，不依賴 `F_CTRL`）非阻塞盡力送出。主機辨識後跳過所有保留場次分支（§VR-LINK-GRACE、§CTRL-PING-GRACE、§Q-SERVER-GRACE、§CTRL-FLAT-GRACE）立即結束場次，縮短緊接下一場的等待時間。連線途中失敗的清理與非主動斷線仍帶 `0` 且不送替代通道訊息，行為不變 |
| `[VIPLE-ENC-PICK]` | **host** `video.cpp` | 影像執行緒要編碼器時，別的 client 剛好讓 host 重新探測、選中的編碼器暫時是空的：`encoder detection is running; the video starts when it is done`（info）→ `encoder detection finished; starting the video`（info）。等 10 秒還是沒有：`no encoder is available; ending the stream`（error，這一場結束） |
| （無專屬 log）§MP-RTO2 | **host** `quic_server.cpp` | sticky 判定「目前影像路徑已死」由 `nb_retransmit > 0` 改為 `≥ 2`：Wi-Fi 上單次 RTO 常見，舊規則讓健康路徑換路＋IDR。真的斷線由 client §MP-FAST-STALL＋§MP-BACKUP-FLIP 處理 |
| （無專屬 log）§MP-MEASURE | **host** `quic_server.cpp` | §Q-STICKY-ESCAPE 的量測改為比例式：每 500 ms 視窗以 `bytes_sent/send_mtu` 估封包數、`nb_losses_found − nb_spurious` 算真實 loss；< 30 包的視窗記為「未量測」，≥ 2% 才算 lossy。候選須 6 視窗中 ≥ 4 個有樣本、0 個 lossy、loss 比例 ≤ 目前路徑一半、RTT 不差超過 1 ms、非 backup（§MP-SINGLE-AVAIL 下備援路徑沒有樣本，escape 目前等同停用；品質換路改由 client §Q-LOSS-DEMOTE／§MP-FAST-STALL 觸發）。`§Q-STICKY-ESCAPE: leaving path …` 行尾會印 `loss X‰ vs Y‰`。起因：閒置路徑沒樣本卻被當成「6 視窗零 loss」，M7 把影像切到 −73 dBm 的家用 Wi-Fi 後 ABR 從 17 Mbps 砍到 1.8 Mbps |
| `[VIPLE-MPQUIC] §Q-SEVERE-ESCAPE: video path N lost P% over the last 3 s - moving to standby path M …` | **host** `quic_server.cpp`、`quic_last_resort.h` | 2.1.160 起。影像路徑連續 3 秒都有遺失、合計四成以上，而 §Q-STICKY-ESCAPE 又找不到「量得到、比較好」的候選（備援沒有流量，平常量不到）時，直接改走已驗證的備援：不走 VPN 的優先，再比往返時間；離開的那條 60 秒內不再選。換路後 10 秒內不會再換。2.1.162 起遺失用位元組算；備援若其實早就斷了、又回到壞的那條，印 `§Q-SEVERE-ESCAPE: back on the bad path id=… standby id=… did not hold`，那條備援 60 秒不選、3 秒後改試別條 |
| `[VIPLE-MPQUIC] §Q-PARITY-HOLD: repair packets paused - the line is full, not lossy (sent=N lost=N)`、`… back on …` | **host** `quic_server.cpp` | 2.1.232 起。主機因為佇列塞滿丟過影像、線路本身又幾乎沒有掉封包（每秒不到 0.5%）時，QUIC 影像先不附 4+2 的補償封包，讓最低碼率放得進窄線路；最後一次丟影像之後 10 秒恢復，量到掉封包時 5 秒內照附 |
| `[VIPLE-MPQUIC] §Q-GRACE-BOUND: N video datagrams queued during path-switch grace (cap M) - dropping new ones`、`§Q-KEYFRAME-FIRST: key frame while the queue is backed up - dropped N older video datagrams` | **host** `quic_server.cpp` | 線路比碼率窄、QUIC 佇列塞住時：換路寬限期間（含開場約 9 秒）最多堆 0.3 秒，完整畫面進來時清掉它前面的舊影像。丟掉的都算進 stale，自動碼率會直接降到線路實際送得到的量（`Bitrate: … staleDrops=N`）。一直出現代表碼率沒有降下來。各每 2 秒最多一行 |
| `[VIPLE-MPQUIC] §MP-PURGE: dropped N stale video datagrams queued on old path id=…` | **host** `quic_server.cpp` | 影像換路時清掉舊路徑 per-path queue 裡的影像資料報並扣回 approxVQ。舊路徑被 client 標成 backup 後 picoquic 不再從它送 datagram，裡面的幾千個影像會一直讓 §Q-STALE 誤判而每 ~6 s 觸發安全閥 |
| `[VIPLE-MPQUIC] §MP-BACKUP-FLIP: video path id=… flipped to backup by peer — back to cnx-level queue, purged N video datagrams` | **host** `quic_server.cpp` | per-path 模式下目前影像路徑被 peer 的 PATH_BACKUP 翻成 backup：退回 cnx-level queue（3 s 後才可 resume）並清掉卡住的影像。client 的 REGAIN 駐留期間常見 |
| `[VIPLE-MPQUIC] §Q-DUP: on (client asked)`、`§Q-DUP: light/full (reason=… leastQueueingUs=… primaryQueueingUs=… primary=… allDropped=… probeWaitUs=…)`、`§Q-DUP 10s: path <id> copies=… … lightSkip=… state=… primary=…` | **host** `quic_server.cpp`、`quic_dup_policy.h` | 2.1.273，沒協商 `quicDup` 不進這條路。dup 時影像/聲音每條合格路徑一份，全丟才計 `allDropped`；10s 的 `copies` 漲＝有送、`capDrop` 只漲一條＝該條塞、`lightSkip`＝LIGHT 故意不送。LIGHT：每條路排隊超自己門檻（max(25ms, rtt_min/4) 上限 60ms）約 1 秒，或 allDropped 2 秒＋16，非關鍵幀只走主載。回 FULL：`probe_calm`（待滿 probeWait，失敗加倍）、`probe_forced`（超 max(60 秒, 2×probeWait) 且最後 10 秒 allDropped 沒增加）、`primary_gone`/`primary_stalled`（主載離開/停住 300–700ms，換主載回 FULL 並要 IDR） |
| `[VIPLE-MPQUIC] §CELL-BIND: path id=<id> peer standby latched …`、`path id=<id> peer available again, standby latch cleared` | **host** `quic_server.cpp`、`quic_dup_policy.h` | 2.1.273 §CELL-BIND：dup 場次裡 client 把計量（行動）路徑標 picoquic backup 時 host latch 成 standby（已升回 available 又被標，只可能是對方事後送的 PATH_BACKUP）：只送關鍵幀（含關鍵幀群組 parity）與聲音，FULL 也一樣，永遠不當 LIGHT 主載；10s 行新增 `standby=`（身分）與 `standbySkip=`（故意不送的非關鍵幀數）。主載消失只剩 standby 時走 `primary_gone` 救援（換主載回 FULL 並要 IDR）。沒協商 quicDup 不進這條路 |
| `[VIPLE-MPQUIC] §Q-MISSED-ALT: retry if <n> '<name>' … joined／still no answer` | **client** `QuicTransport.c`：開場探測逾時的替代位址（常見於閒置過的 VPN）在開場後約 1 秒重試，之後跟著路徑復原週期，第三次起每 60 秒一次。`joined`＝那條路徑補回來了 |
| `[VIPLE-MPQUIC] §CELL-BIND: '<if>' bound to network metered=<0/1>`、`'<if>' failed errno=<n>` | **client** `QuicTransport.c`（common-c，Q／A 兩份相同） | 2.1.273 §CELL-BIND（Android）：替代／探測 socket 在 bind 前先 `android_setsocknetwork` 綁到該介面的 Network，成功印 bound（只記真正的 subflow socket，探測 socket 成功不記），失敗印 failed 並整條路放棄（綁不到還硬送會從 Wi-Fi 出去）。`failed` 一直出現＝Network handle 已失效或被系統拒絕。目的地是私有位址又走行動／計量網路時直接略過該路徑，只記一次 `… private address; skipping path` |
| `[VIPLE-MPQUIC] §CELL-CAP: … reached the cap (<used>/<cap> bytes) - closing this path…`、`used <n> bytes at the cap <cap> but it is the only live path - notifying once` | **client** `QuicTransport.c`（common-c，Q／A 兩份相同） | 2.1.273 §CELL-CAP：計量路徑收＋送（picoquic 逐路徑 bytes_sent+bytes_received）達到 Android 上限就關掉（INACTIVE＋`picoquic_abandon_path`，這場不再重連）並 Toast 一次；只剩這條活著時不關只提示一次；整場只有行動網路不套用。dup 時計量路徑另標 standby，host 只送關鍵幀與聲音 |
| `[VIPLE-MPQUIC] §Q-DUP: on／off (asked=… scheduler=… …)`、`§Q-DUP 10s: first=[<路徑>:<數> …] dup=… lateFill=… lagP95=…ms wait=…ms timedOut=…` | **client** `session.cpp`、`QuicTransport.c`、`QuicDup.h` | 2.1.273 §Q-DUP 收端。每 10 秒一行，除 `lagP95`／`wait` 外都是這 10 秒的增量：`first`＝各路徑先到的封包數（哪條在當主力）、`dup`＝第二份（正常複本，不算亂序或掉包）、`lateFill`＝缺口由另一條補上、`timedOut`＝等不到而跳過。缺口等待＝近 3 秒兩份到達差的 p95＋5 ms，只在有缺口時才等；落後 120 ms 以上就不等那條，只剩一條在送時用平常的等待。沒開時沒有 10s 行 |
| `[VIPLE-MPQUIC] §Q-DUP-INPUT: on`、`§Q-DUP-INPUT 10s: quicFirst=… enetFirst=… dupDrop=… staleDrop=… timeoutRelease=…`（**host**）；`§Q-DUP-INPUT: on`、`§Q-DUP-INPUT 10s: enetSent=… quicCopies=… fallback=…`（**client**） | host `stream.cpp`、`input_dup_filter.h`；client `ControlStream.c`、`QuicTransport.c`（common-c，Q／A 兩份相同） | 2.1.273 §Q-DUP-INPUT：每條路同時送的場次，client 把控制訊息（輸入、ping、loss stats…）除了 ENet 也在每條 QUIC 路徑各送一份；START 前、斷線類與 VR 的不複製。host 以加密 seq 去重，先到先用、只執行一次。有序輸入缺號最多等 300 ms（緩衝 256 則），逾時就放行；之後才到的放開類仍執行，手把狀態只在同一支沒有更新的時候執行，其餘丟掉。quicFirst／enetFirst＝哪條先到、dupDrop＝第二份、staleDrop＝丟掉的過舊輸入、timeoutRelease＝逾時跳過缺號的次數（一直增加＝兩邊都在掉）。client 的 quicCopies＝排進 QUIC 的份數、fallback＝ENet 不可用只走 QUIC 的則數。不記按鍵內容 |
| `[VIPLE-MPQUIC] §Q-PUNCH: on (client asked)`（host）／`§Q-PUNCH: on`（client）；`§Q-PUNCH: if '<名稱>' start`、`joined mapped=… symmetric=… elapsed=N ms`、`failed reason=… mapped=… symmetric=… elapsed=N ms` | **host** `quic_server.cpp`、`quic_punch_policy.h`；client `QuicTransport.c`、`QuicPunch.h`（common-c，Q／A 兩份相同） | 2.1.260 §Q-PUNCH：網卡所有位址建不成路徑、主連線還通時經主連線打洞加路。`symmetric=yes`＝兩台 STUN 對外埠不同（仍試一次）；`reason=stun/no_response/probe_timeout` 等是失敗處。host 另有 `request accepted/response sent/host probes sent`。沒協商 `quicPunch` 不進這條路；不印 IP 位址 |
| （無專屬 log）§MP-REJOIN | **host** `quic_server.cpp` | 單路徑期間 `_lastVideoPath = -1`（走 cnx-level）；第二條路徑加入時比照初次選路：path 0 未 demoted／backup 就留著，它暫時 RTO 時只有其他路徑已暖（cwin ≥ 64 KB）才讓出。觀察點：`§Q-PATH-SWITCH: bestVideoPath -1(...) -> <idx>` 若切到 cwin 很小的新路徑就是 regression。起因：M9 path 0 載了 30 s，家用 Wi-Fi 子流重新加入瞬間被選中（cwin 15 KB），凍結 16 s |
| `[VIPLE-MPQUIC] Connection closed (<transport\|application>) local=0x… remote=0x… app=0x… paths=N` | client `QuicTransport.c`（common-c，Q／A 兩份相同） | §MP-CLOSE-DIAG：QUIC 連線關閉原因（picoquic local／remote／application error）。三個都 0 且是 session 結束時＝正常關閉 |
| `[VIPLE-MPQUIC] §K.11 drain: pending=… approxVQ=… batch=… path=… cwnd=… inFlight=… headroom=… losses=… retx=… lostB=… stale=N staleAt=A/B` | **host** `quic_server.cpp` | 每 500 次送出印一行。`stale`：主機自己丟掉的過時影像 datagram（累計）；`staleAt`（§Q-STALE-RATE，2.1.170 起）＝現在佇列堆到多深才丟：線路塞住時 A 個（約 0.1 秒份量）、不論塞不塞 B 個（約 0.2 秒），下限 60／240。以前固定 60／240，40 Mbps 時不到一張，手機背景掃描 Wi-Fi 就會把每張切掉一截。`stale` 一直漲而 client 的 `recovered` 沒動＝線路真的比碼率窄 |
| （無專屬 log）§Q-MTU-PIN | **host** `quic_server.cpp`＋picoquic fork `loss_recovery.c`、`picoquic_internal.h` | boost 到 1500 的路徑設 `viple_mtu_pinned`，picoquic 因遺失（多為 PTO／RACK 誤判）重置 MTU 時跳過；§K.9 takeover／PAROLE 判定黑洞時解除，§K.9-TS6（2026-11-13）的 Tailscale IPv6 路徑一開始就不設。以前 MTU 被打回 1232 到下次 drain 重新 boost 之間，佇列開頭 >1232B 的影像資料報會在 `picoquic_format_first_datagram_frame`（§K.11）被無聲刪除。觀察點：`§Q-ACCT queued-never-acked` 應只剩在途的 1～2 個；成段缺號就是 regression |
| （無專屬 log）§DG-FAIR | picoquic fork `sender.c`、`viple_dg_sched.h`、`picoquic_internal.h`（host 與 Qt client 共用同一份原始碼） | 2026-12-06：準備封包時，路徑專屬佇列（§5d，多路徑時的影像）和連線層佇列（音訊、控制 datagram）**兩個都有東西就輪流送**，先選的那個放不下這個封包就試另一個。以前路徑專屬佇列嚴格優先：影像路徑受 cwnd／pacing 限制時 §Q-STALE 讓那個佇列一直維持在門檻深度、永遠不空，音訊整場送不出去（client 音訊計數停住、影像照跑；§AUD-Q-TRIM 只是一直淘汰舊音訊）。路徑專屬佇列是空的時候（單一路徑、client 端）行為和以前完全相同。觀察點：多路徑丟包期間 client `§K.10 RECV … AUDIO` 每 5 秒的增量不該掉到 0；host 不該出現 `[VIPLE-AUDIO-QSTARVE]` |
| `[VIPLE-AUDIO-QSTARVE] no audio datagram left the QUIC queue for N ms: queued=… trimmed=… inQueue=… nbPaths=… videoPath=… videoPathQueue=… failoverCnxQ=…` | **host** `quic_server.cpp`（判斷在 `quic_audio_starve.h`） | 2026-12-06 防線：音訊一直進連線層佇列（5 秒內 ≥ 50 個），卻 5 秒沒有任何一個離開佇列（＝入隊−§AUD-Q-TRIM 淘汰−佇列增量為 0）。持續時每 30 秒再印一次；恢復時印一次 `audio datagrams leaving the queue again after N ms`。每秒最多走訪一次連線層佇列。`trimmed≈queued` 且 `videoPathQueue` 很深＝排程又把連線層佇列餓死了（§DG-FAIR 失效）；`nbPaths=1` 時＝整條連線都送不動（影像也一樣卡）。**正常場次一筆都不該有** |
| `[VIPLE-AUDIO-HB] class=silent\|ok\|send-drop\|host-queue-starve\|lost\|capture-dead\|none` | client `QuicTransport.c`／`ControlStream.c`（Qt 與 Android 兩份） | §LOGFIX-1215 LD-038／LD-007（2.1.14）：host 每 2 秒用控制訊息 0x5512 送音訊狀態（擷取狀態、擷取迴圈多久沒轉、已編碼／交給 QUIC／被拒收／丟棄／離開佇列的累計數），client 跟自己收到的音訊封包數比對後分類。只在分類改變時與每 60 秒印一次。`silent`＝主機沒有聲音（Windows 主機沒有程式播放時本來就不送音訊）、`none`＝舊 host 沒有心跳。分類是 `silent` 時 `[VIPLE-AUDIO-RX]` 不再警告。舊 client 收到 0x5512 直接略過。§AUDIO-HB-UDP（2.1.187 起）：音訊走 UDP（`flags` 沒有 QUIC 位元）時 `clientRecv` 改用接收執行緒讀到的封包數、也會判 `lost`；以前 UDP 時一律印 `n/a`、判不出來 |
| `Received first audio packet after N ms`／`Initial audio resync period: N milliseconds` | common-c `AudioStream.c`（Qt 與 Android 兩份） | N 2.1.187 起是真正等了多久（以前走 QUIC 時固定 0）。§AUDIO-FIRST-KEEP：主機安靜 2 秒以上才來的第一個聲音不再丟開頭 500 ms，這時第二行是 `0 milliseconds` |
| `[VIPLE-AUDIO-TX] dropped …` | **host** `stream.cpp` | §LOGFIX-1215：音訊封包在送出端被丟掉（查不到 QUIC 連線、位址未知等）時記錄，10 秒限頻。以前這幾處不留 log |
| `[VIPLE-AUD-MON] capture error …` | **host** `audio.cpp` | §LOGFIX-1215 LD-007：音訊擷取迴圈遇到錯誤改成 1／2／5／10 秒退避後重建（以前直接結束、整場沒聲音也不通知）；連續第 3 次失敗起送 0x5510 stalled 給 client |
| `[VIPLE-AUD-MON] reconnected to the audio service`／`the audio service is not reachable`／`the sound device is not back yet, trying again` | **host** `platform/linux/audio.cpp` | §AUDIO-RECONNECT：Linux 的音訊服務（PipeWire／PulseAudio）重啟後控制連線已斷，重連、重建虛擬喇叭並切回這一場用的那個；連不上就等下一次重試（以前同一條死連線一直用，整場沒聲音、結束時預設喇叭也還原不了）。主機同時播放時，原本的裝置還沒回來就先等、不綁到虛擬喇叭 |
| `[VIPLE-AUDIO] §M01-A …` | `RtpAudioQueue.c`、`AudioStream.c`（common-c，Q／A 兩份相同） | §M01-A 音訊佇列對網路輸入的檢查。上游用 `LC_ASSERT_VT`，debug 建置（Android `com.piinsta.debug`、Qt Debug 組態）遇到異常封包直接 SIGABRT（2026-09-23 20:06:43 Pixel 5 AudioRecv 在 block size 檢查 abort）；§M01-A 起改成與 release 相同的 runtime 處理，加上這組 log（每個呼叫點每秒最多 1 筆，行為都是「丟包或照常繼續」，不是崩潰）。根因是 QUIC 接收 ring（`quicAudioRing`／`quicVideoRing`）在 ARM64 缺記憶體屏障、讀到 slot 上一輪殘留的 len，同版已修（`Limelight-internal.h` 的 `QUIC_RING_*_FENCE`）。**release 也會印**：`corrupt audio shard length (seq=%u pt=%u len=%u) — dropped, FEC kept` ＝ 音訊有加密（AES-CBC＋PKCS7，密文必為 16 的倍數）但 shard 長度不是 16 的倍數，必定是 client 端毀損，只丟這包、不停用 FEC；`block size mismatch detail: seq=%u pt=%u len=%u blockSize=%u enc=%d block=%u (had data=%u fec=%u)` ＝ 緊接在上游 `Audio block size mismatch (got X, expected Y)` 之後、`Audio FEC has been disabled due to an incompatibility with your host's old software!` 之前，每場最多一次（之後整場停用音訊 FEC）；判讀規則：**enc=1 且 blockSize%16≠0 ⇒ client 端毀損；enc=1 且 blockSize%16==0 ⇒ host 真的送了變長封包**（GFE 3.13、舊 Sunshine）；enc=0 無法只靠長度判斷；`FEC header mismatch in block %u (seq=%u pt=%u len=%u): pt a/b ts a/b ssrc a/b` ＝ 同一 FEC block 的封包 header 不一致，以最先到的封包為準照常收。**只在 debug**：`FEC block %u (ts size pt ssrc) inconsistent with block %u (…)` ＝ 佇列內各 block 的 timestamp／長度／pt／ssrc 不一致；`FEC validation mismatch: block %u shard %u, N byte errors (first at K), total failures M — keeping received packet` ＝ FEC_VALIDATION_MODE 合成丟包後的重建結果與實收封包不同（host parity 與 data 對不上、實收封包毀損，或我們的 RS 重建有 bug），改交付實收封包；`first Opus TOC byte is 0x00 (seq=%u), baseline deferred`／`unexpected Opus TOC byte 0x%02x (expected 0x%02x, seq=%u)` ＝ Opus TOC 一致性檢查（host 是 Sunshine 時只檢查第一包）。上游不帶 tag 的 `Failed to decrypt audio packet (sequence number: %u)` 在 debug 版也不再 abort。**一般串流、failover、outage 都不該出現任何 §M01-A 行**；測試時 grep `[VIPLE-AUDIO]`，連同 `Audio block size mismatch`、`Audio FEC has been disabled`、`Failed to decrypt audio packet` 都應為 0 |
| `[VIPLE-CTRL-TX]` | **host** `stream.cpp`（`control_server_t::send`） | §F4 server 控制訊息可指定 channel／flags：`§F4: channel N >= peer channelCount M, falling back to channel 0` ＝ 要求的 ENet channel 超過該 client 協商的 channel 數（舊 client），改走 channel 0、flags 不變；整個程序只記前 5 次。1.5.x 沒有呼叫端送非 0 channel（M1a 的 VR 訊息才會），**目前不該出現** |
| `[VIPLE-CTRL-THROTTLE]` | client `ControlStream.c`（common-c，Q／A 兩份相同） | §F5／§REVIEW-1224 P5-1：`ENet throttle configured (interval=5000 accel=2 decel=0)`——控制連線的 ENet 節流設成只升不降。連上 Sunshine 系列的 host 之後、以及每次 ENet 重連後各一行，平面與 VR 都有（v2.1.195 以前只有 VR，標籤是 `[VIPLE-VR-SESSION]`）。連 GFE 時不會有。平面場次沒有這一行時，往返有起伏就可能出現 `Control message took over 10 ms to send`，host 端 `[VIPLE-INPUT10]` 的 `over20ms=` 也會升高 |
| `[VIPLE-MPQUIC] §F3 …` | **host** `stream.cpp` | §F3 QUIC recv handler 提早註冊（只在開 mpquic 的 session）：`§F3 recv handler registered at session start (via=session-start\|quic-ready, peer=…)` 每條 session 一次，一般順序（RTSP 握手後才連 QUIC）是 `via=quic-ready`；同一條 session 因 QUIC 重連換了 QuicSession 時印 `§F3 recv handler re-registered on new QUIC session (via=…)`。`§Q-IDR-VIA-QUIC: recv handler registered on QUIC session via video loop (§F3 safety net — early registration missed, peer=…)` ＝ 兩個提早註冊點都漏接、由 video 迴圈補上，**不該出現**，出現就是 F3 有漏洞。開 mpquic 的 session 若三行都沒有，client 在 QUIC fallback 期間送的 IDR／FEC／input 會被丟掉 |
| `[VIPLE-MULTI] §M01-D …` / `[VIPLE-MPQUIC] §M01-D …` | **host** `rtsp.cpp`（`clear_for_client`、`session_raise`）/ `stream.cpp`（`recv_ping`）/ `quic_server.cpp`（`retireSession`） | §M01-D 同一個 client（同一張 TLS 憑證）被強制關閉後立刻重開：/resume、/launch 先收掉它自己殘留的 stream session（2026-09-23 事故：殭屍 session 的 P-frame 經同 IP 的新 QUIC 連線灌給新 client → `Network dropped 69411 frames` → -101）。`superseded N stale session(s) of uuid=… before /resume\|/launch (active before=M)` ＝ 收掉 N 條；單一 client 時之後應依序出現 `Listener stopped` → `Listener started` → `New streaming session started [active sessions: 1]` → `Session stored` → `§F3 … via=quic-ready`，**不該**再有 `active sessions: 2`、`§F3 safety net`、重連後的 `ping timeout suppressed`。`stale session of uuid=… has not started yet — marked superseded, not joined` ＝ 殘留的那條還在 `session::start` 中途，只標記、交給 ping timeout（極少見）。`replaced stale pending launch of same client (old id=… new id=…)` ＝ client 在 /resume 之後、ENet 連上之前被殺又重開，pending launch 換成新的（否則 RTSP 會拿到舊 rikey／ping payload）。`[VIPLE-MPQUIC] §M01-D retired QUIC connection of superseded session (peer=…)` ＝ 被取代的 session 擁有的 QUIC 連線從 listener map 移除（cnx 交給 picoquic 30 s idle 回收）。`recv_ping aborted — session stopping before first video\|audio ping` ＝ 被收掉的 session 還在等第一個 UDP ping，立刻放棄（否則 /resume 會被拖到 ping_timeout）。一般串流、failover、outage 都**不該出現任何 §M01-D 行**。B 線（縱深防禦：`claimed by another session — not extending grace`／`dropping stale-session frames\|audio`／`QUIC owned by older session — falling back`）尚未合入，目前版本不會出現 |
| `[VIPLE-DEVENV]` | `wm.cpp`（`Utils::logDevEnvOverride`）／**host** `config.cpp` | 環境變數覆寫了行為（環境變數只准當 dev-only 偵錯開關）。client：`dev-only override NAME=value`（SDL warn，每個名稱每個行程一次），涵蓋 `PREFER_VULKAN`、`GL_IS_SLOW`、`VULKAN_IS_SLOW`、`MATCH_DISPLAY_MODE_TO_VIDEO`、`SEPARATE_TEST_DECODER`、`FORCE_QT_GLES`、`VIPLE_USE_VK_DECODER`、`VIPLE_VK_FRUC_GENERIC`、`VIPLE_VKFRUC_*`、`*_AVOPTIONS`、`*_DECODER_HINT`。host（sunshine.log，啟動時一次，§F7）：`dev-only override VIPLE_SMOOTH_PACING=<v> （…smooth_pacing=<cfg> 被覆寫，生效值=<eff>…）`，優先序 env > `sunshine.conf` 的 `smooth_pacing` > 預設 false。**分析使用者回報的 log 前先 grep 這個 tag**：有這行就代表行為被環境變數改過，要先排除 |
| `[VIPLE-ABR] NvEnc: pinned …` | **host** `nvenc/nvenc_base.cpp`（`pin_level_for_reconfigure`） | §SF-PARAMSETS：encoder 初始化後讀回 NVENC 自動選的 level（HEVC 另加 tier），固定進 ABR reconfigure 的設定，讓整個 session 的 VPS／SPS 不變。`pinned HEVC level_idc=%u tier=high\|main for mid-stream reconfigure`、`pinned H.264 level_idc=%u …`；失敗時 `NvEncGetSequenceParams() failed, level not pinned`／`SPS not found in sequence header (N bytes), level not pinned`（ABR 照常，只是參數集可能改變）。AV1 尚未處理 |
| `[VIPLE-LNXFE]` | （僅 Linux）`settings/streamingpreferences.cpp`、`wm.cpp`、`ffmpeg.cpp`、`session.cpp` | §F6 Linux renderer 決策。`linuxVideoFrontend=auto\|vulkan\|egl -> frontend=PlVk-first\|legacy-order (reason=aarch64\|zink\|default\|user isGpuSlow=N)`（設定或結果改變時才印）；`DRM driver probe: [<driver>] (source=libdrm\|sysfs)`（決定 isGpuSlow；msm 判為不慢）；`EGL probe: vendor='…' driver='…' zink=N`（x86 AUTO 第一次選 renderer 時探一次 Zink）；G-α 驗收摘要 `decoder=%s fmt=%s frontend=%s backend=%s isGpuSlow=%d`、`windowMode=%d fullscreenFlag=FULLSCREEN\|FULLSCREEN_DESKTOP\|NONE isGpuSlow=%d`、`matchVideo=%d (isGpuSlow=%d videoDriver=%s)`。Steam Frame 預期：`DRM driver probe: [msm]`、`reason=aarch64`、`fmt=DRM_PRIME frontend=PlVk isGpuSlow=0`、`fullscreenFlag=FULLSCREEN_DESKTOP`、`matchVideo=0`。**§SF-DRMSPLIT**（PlVk，每個 renderer 印一次）：`DRM_PRIME layout: layers=%d planes0=%d fourcc=0x%08x objects=%d mod=0x%llx -> split into per-plane layers\|as-is\|unsupported multi-plane fourcc\|split failed (alloc)`；Steam Frame 的 iris 預期 `layers=1 planes0=2 fourcc=0x3231564e`（NV12）`-> split`。**§SF-PARAMSETS**（v4l2m2m）：`parameter sets changed on IDR frame %d (<decoder>, %d -> %d bytes); recreating the decoder instead of feeding it to the running instance` ＝ host 換了 VPS／SPS／PPS（例如 ABR 降碼讓 NVENC 改 tier），client 主動重建 decoder；server 修正（`[VIPLE-ABR] NvEnc: pinned …`）部署後不該再出現。**§SF-DMABUF-CACHE**（PlVk）：`dmabuf cache: entries=%zu imports=%llu hits=%llu`（約每 1800 幀一行）、`dmabuf cache cleared (<reason>): …`（解碼器換 hw_frames_ctx 或 renderer 銷毀）；Steam Frame 每場 imports 應停在 6～8，imports 持續增加代表快取沒命中（又回到每幀匯入，會再踩 msm 核心錯誤）。`dmabuf cache not applicable, using pl_map_avframe_ex` 只印一次＝退回 libplacebo 路徑。**§SF-PITCHCLAMP**：`dmabuf plane %d width %d exceeds pitch %lld; clamped to %d (frame=%dx%d)`（每個 renderer 一次；GUI 啟動探測的 1280x720 測試幀在 iris 上會出現）；`dmabuf plane %d rejected: …` 另同步寫 stderr，出現代表描述子不合法、該幀映射失敗。Windows 不印 |
| `[VIPLE-UPDATE]`（client updater） | `backend/updater.cpp`（決策在 `backend/updateassetrules.h`） | §F9 更新對話框的「立即更新」路徑（版本檢查本身是上面的 `AutoUpdateChecker`）。啟動時 `platform <os>/<arch> (cpu …, build …, appimage\|flatpak\|deb\|plain[, emulated]) install mode = auto-install\|notify-only\|unsupported`，模擬執行另印 `running under emulation — cpu X build Y; assets follow the build architecture`；只通知的平台按下更新印 `startUpdate refused — install mode …`。抓到 release 後逐筆 `skip asset <檔名> — <原因>`，接著 `matched asset <檔名> action = auto-install\|notify-only release tag vX` 或 `no asset for <platform> — plan not-newer\|no-assets\|no-match\|missing-tag\|bad-tag release tag … current … among …`；`fetched release vX differs from the version offered in the UI Y` ＝ UI 顯示的版號已過時，改裝抓到的 tag；之後 `selected asset … → <url>`、`install dir …`，失敗統一 `failed: …`。判讀：`plan not-newer` ＝ GitHub API 快取落後 HEAD 302，幾分鐘後再試；`no-match` ＝ 這個 release 沒有本架構的檔或檔名版號對不上 tag。Linux `.deb`（執行檔在 `/opt/viplestream/`）排程安裝時印 `scheduling deb install via pkexec`；結果在 `~/.cache/viplestream/update.log`（或 `XDG_CACHE_HOME`） |
| `[VIPLE-COMMONC-SYNC]` | **build** `moonlight-qt/moonlight-common-c/check_commonc_sync.ps1`（本機 `build_moonlight.cmd`／`build_sunshine.cmd`／`build_android.cmd` 第一步呼叫） | §F1 三份 common-c 同步檢查（規則見 `docs/vr_protocol.md` §4.8），**是 build log，不是 runtime log**。`[ERROR] (1) Q/A …`（Qt 與 Android 兩份 `src/`、`enet/` 必須一致）／`[ERROR] (2) Q/S3 …`（server 實際編譯的指定檔必須一致）→ build 以 `[ERROR] moonlight-common-c sync check failed (rc=N)` 停下，發生在版號步驟之前，不會吃掉版號；`[WARN]` 只提示（未 stage 的刪除、Q/S3 其餘漂移）；結尾一行 `PASS：…` 或 `FAIL：…` |
| `[VIPLE-VR-LINKCAP] … L<n> deliv=… rtt=… up+Nms` | **host** `src/stream.cpp` | `up+Nms`（§VR-UPLINK-DELAY）＝這條連線的上行比平常慢 N ms（10 ms 以上才印），`rtt` 已經扣掉這一段：上行慢不算影像送不到 |
| `[VIPLE-VR-LINK] 10s: … L<n> … usoTx=… usoFallback=…` | **host** `src/vr/vr_multilink.cpp` | 這條連線這段時間用整批送出（`vr_multilink_uso`，預設關）送了幾次、幾次改回逐包送。開著時 `usoTx` 要持續增加、`usoFallback` 是 0 |
| `[VIPLE-VR-RADIO-BUDGET] … uplink gap N ms … video on time` | **host** `src/vr/vr_radio_budget.h` | 上行停了 N ms 但影像都準時到，只算輕微訊號（5 秒內兩次才砍），不當強證據 |
| `[VIPLE-VR-RADIO-BUDGET] raise … taking back one cut` | **host** `src/vr/vr_radio_budget.h` | §VR-RADIO-BUDGET-CLIMB：連砍兩刀以上才變好的一串，每乾淨一段時間（預設 20 秒）收回一刀，直到這串開始前的預算 |
| `[VIPLE-VR-DUAL-CADENCE]` | **host** `src/platform/linux/display_linux_vr.cpp`（累積器在 `src/vr/vr_dual_cadence.h`；Windows 與 Linux 雙顯卡路徑共用） | §VR-ARRIVAL-JITTER：每 10 秒（依 `steady_clock`，無樣本不印）量測雙顯卡主機出幀節奏與相位抖動，只記 log、不改行為。格式：`[VIPLE-VR-DUAL-CADENCE] 10s: n=<n> hz=<hz> \| interval us p50/p95/max: submit=<…> ready=<…> done=<…> \| phaseR submit=<r> ready=<r> done=<r> \| submit->ready us p50/p95/max=<…> ready->done=<…> \| gaps=<g> gapMax=<gm> us[ capped=1]`。`submit`＝擷取端佔到 slot、`ready`＝兩眼畫面寫完、`done`＝兩段編碼完成；`phaseR`＝對週期取模後的平均單位向量長度（0＝散開、1＝同相，與 `lockR` 同定義；週期用這個視窗實測的平均值，相位鎖定調整週期造成的漂移不算成抖動）；`gaps`／`gapMax`＝`done` 間隔超過 1.5 個串流週期的次數與最大值（µs）；單視窗樣本上限 2048 筆，超過後不再收並附 `capped=1`。跳過 `pattern`、非 `fresh`（逾時重編）與時間戳或週期 ≤0 的幀；單顯卡路徑不印 |
| `[VIPLE-DUAL-TIMING]` | **host** `viple_layer.log`（非 `sunshine.log`）；`Sunshine/tools/linux_vr/dualgpu/viple_layer.cpp`（純計算在 `viple_layer_timing.h`） | §VR-ARRIVAL-JITTER 第二步：只加診斷 log、不改送出順序與等待行為。開場第一張完成送出後印一次 `[VIPLE-DUAL-TIMING] path: cap=… split=… out=… proto=… mp=… sbs=… mvs=… nvk=… bsync=… brec=… defer=… b_hook=… b_wait=… route=… join=… xq=… wp=… quad=… cap_on_b=… split_off=… rptime=…`（記錄這一場走的分支與旗標）。之後每 10 秒（依 `now_ns()`，無樣本不印，單視窗每段上限 2048 筆，滿了不再收）印一行並清空：`[VIPLE-DUAL-TIMING] 10s n=<n> \| A us p50/p95/max: claim->submit=<…> submit->done=<…> \| B: claim->park=<…> park->submit=<…> submit->done=<…> done->seen=<…> \| pair claim->both=<…> \| b_submit_phase R=<r\|-> \| who_last A/B=<a>/<b>`。各段為 µs nearest-rank p50/p95/max，量不到印 `-`：`OUT=local` 正式路徑沒有 `g.park`，因此 `B claim->park` 與 `B park->submit` 印 `-`；驅動層分不開 GPU fence 完成與 CPU 看到完成的時刻，因此 `B done->seen` 恆印 `-`。`b_submit_phase R` 以視窗實測平均間隔（名目週期＝相鄰正間隔中位數，週期數＝`(最後−第一)÷名目週期` 四捨五入，平均間隔＝`(最後−第一)÷週期數`）取餘數計算平均單位向量長度，避免週期微調 ±350 ppm 在 10 秒內漂移；`who_last A/B` 為兩眼中較晚完成的張數 另有 `slow B submit->done=… ms (A … ms) wall_ms=… age_ms=…`：第二張卡單張超過 10 ms 時記一行（每 10 秒最多 8 行），`wall_ms` 減 `age_ms` 是完成時刻（UTC 毫秒），用來和主機 log 對時間。 |

### `[SC-HID]` —— Steam Controller 原生 HID 轉發（§SC-HID Round 1，2026-09-02 起）
client：`streaming/input/sc_hid.cpp`；host 端 `Sunshine/src/input.cpp` 與
`sc_hid_driver/VipleSCHid.cpp` 用同一個 tag（sunshine.log）。Round 1 起 client 的所有
`[SC-HID]` 行都走 `SDL_LOG_CATEGORY_APPLICATION`（舊碼把「非 0x45 丟棄」印在
INPUT 類別，app 從未設該類別等級，所以**永遠不會出現在 log**——別拿舊 log 推論
「沒有丟棄」）。下表格式以 Round 1 實際碼為準；欄位名是判讀依據。

**host 行（§SC-HID-GATE，2026-11-18）**

| 行 | 何時印 | 判讀 |
|---|---|---|
| `[SC-HID] startup: virtual Steam Controller disabled until a client brings a real one (result=N; …)` | service 啟動（`input::init()`） | 虛擬裝置平常是停用的（Steam 看不到）。`1`＝停用了、`2`＝本來就停用、`0`＝CM_* 失敗、`-1`＝driver 沒安裝 |
| `[SC-HID] client has a Steam Controller - virtual device enabled (result=N; …)` | 這一場第一次收到 client 的 feature 回應或 input report | client 有實體手把（睡著的也會回暖機查詢）。整場沒有這一行＝client 沒有手把在回應，虛擬裝置沒啟用；手把按了沒反應先看這一行有沒有 |
| `[SC-HID] session ended - virtual Steam Controller disabled again (result=N)` | 啟用過虛擬裝置的場次結束（沒有別的場次在用） | — |

`controller = disabled` 時 SC 的 report 與 feature 回應都不處理、輪詢也不開，所以「virtual device enabled」與「Session ended, final write stats」都不會出現；VR 場次也不會切到虛擬 Xbox 手把
（印 `[VIPLE-VR-PADMODE] controller input is disabled in the settings; no virtual Xbox pad`，接著是一般的配置失敗 warning）。

**client 行**

| 行 | 何時印 | 判讀 |
|---|---|---|
| `Opened N Steam Controller vendor interface(s) (prepared; SDL ignore list = 0x28DE/0x1302,…)` ＋ 每介面 `dev=%d pid=0x%04x …path=…` | `prepare()`（`Session::start()`，建 SdlInputHandler 之前；§SC-THREAD-OWNER 2026-09-19） | Puck（PID 0x1304）開 4 個 slot；USB 直連（0x1302）1 個 |
| `passthrough prepared - SDL gamepad path disabled for 0x28DE/0x1302,0x28DE/0x1303,0x28DE/0x1304,0x28DE/0x1305 this session` | `SdlInputHandler` 建構（`input.cpp`），prepare 有開到介面時 | SC 家族已進 SDL 忽略清單（SDL 3.4.2 在 `SDL_hid_open_path` 之前就擋）；**沒這行**＝這場 SC 當一般 SDL 手把（沒插、或 Linux 沒 hidraw 權限） |
| `Steam Controller passthrough started (normalize42=1, gen=N, all hidapi calls on the SC-HID thread)` | `start()`（LiStartConnection 之後） | `gen` 每場 +1；被遺棄的舊執行緒看到世代不符會自行退出 |
| `Steam Controller passthrough stopped (read thread joined in N ms)` | `stop()` 正常路徑 | 健康裝置 ≤ ~150 ms（feature 輪詢上限 100 ms） |
| `[VIPLE-HID] [SC-HID] stop(): read thread did not exit within 1000 ms - stuck in <呼叫> for N ms …; thread + N HID handle(s) abandoned, not closed` | `stop()` 逾時 | 裝置**串流中**卡死（同 §HID-PROBE 的 Puck 事故）；執行緒與 handle 遺棄、session 照常收尾；重插後下一場 `HidProbe::refresh()` 重測。行程結束可能殘留到重插（troubleshooting.md） |
| `feature queue full (24) - dropped oldest request (dropped=N); is the read thread stuck?` | host 的 feature 請求排不進佇列 | 讀取執行緒沒在消化（通常緊接著上面的 stop() 逾時）；`qdrop=` 累計在 rx stats。括號裡是佇列格數：2.1.47 以前是 8，2.1.48 起 24——開場時 Steam 約 100 ms 內連送二十多個請求，其中一個等滿 100 ms 沒回應就會把 8 格擠滿（實機兩場各丟 9、7 個，讀取執行緒沒有卡住） |
| `First report id=0x%02x on dev=%d (%d bytes): <全部 bytes hex>` | 每個 report id 首見（每場重置） | `0x42`＝controller state（Puck／USB 都是它）、`0x45`＝BLE-style state、`0x43`＝電量、`0x7B`＝遙測、`0x46/0x79`＝無線狀態、`0x47`＝帶時戳 state（佈局不同，本輪不轉發） |
| `rx stats(5s\|heartbeat\|final): total= fwd= norm42= drop= sendErr= \| id42= id45= id43= id7B= id47= other= \| feat req= ok= stolen= empty= cache= qdrop= lat avg/max=/ ms \| active= \| dev rx/fwd: dev0=rx/fwd …` | 每 5 s 有變才印（`5s`）；沒變則定期 `heartbeat`；`stop()` 印 `final` | **G1／G2 依據**：`id42 ≥ 500`／場、`fwd ≈ id42`；`norm42`＝0x42 改標成 0x45 轉發的筆數（`kNormalize42`）；`sendErr`＝`LiSendScHidInputReport` 非 0；`active`＝最近吐 state 的 slot；`final` 與 host `Session ended, final write stats` 對帳。行尾的 `feat noReply= pumped=`（§SC-HID-NOREPLY）：`noReply`＝SET 成功、控制器醒著，但裝置沒有回應資料（設定類請求在 USB 直連時的正常情況，不算進 `empty`）；`pumped`＝等 feature 回應期間讀到並轉發的手把狀態份數 |
| `No input report from any of %d dev(s) in %u ms — controller asleep (press the Steam button) or not paired to an opened slot` | 啟動後仍 `total=0`，一次 | 按 Steam 鍵喚醒 |
| `Feature req[ (warm-up)] id=0x%02x op=SET\|GET seq=%u type=0x%02x → resp type=0x%02x n=%d lat=%u ms dev=%d src=… stolen=%u cand=%d sent=%d` | 每次 host 轉來的 feature 請求（與 `start()` 暖機） | **G4 依據**：`lat` 應落在 13～21 ms；`resp type` 必須等於 `type`；`stolen`＝撿到 type 不符的回應（本機 Steam 搶走／未請求的 `0x87` ack）；`src`＝回應來源（live／client 端快取／empty）；`n=0`＝回零 |
| `Feature req … type=0x%02x → accepted, device returned no data (waited N ms, sent=1)[ — treating this type as ack-only, short wait from now on]`（§SC-HID-NOREPLY） | 每個 type 每場最多兩行（第一次、確認時） | 正常。USB 直連（0x1302）時 0x87／0x81 這類設定請求裝置只給 ACK，GET（report id 0x01）一律 STALL；host 的 Steam 送完也不讀。連續兩次之後只短等（8～40 ms，依本場最久的回應時間），每 60 秒再用完整 100 ms 試一次。仍看到 `no response` 才是異常：SET 失敗（`sent=0`）、控制器睡著，或本場回應過的 type 這次沒等到（回應掉了或被本機 Steam 拿走） |
| `Proactive cache prime sent (dev=%d, GET_ATTRIBUTES): …` ／ `Warm-up GET_ATTRIBUTES got no response on %d dev(s) — …` | 暖機（`start()` 排入佇列、讀取執行緒第一輪代跑） | 全失敗＝控制器睡眠或本機 Steam 獨占；握手仍會即時代理 |
| `forwardFeatureRequest: no device open (id=0x.. op=SET\|GET seq=)`（每場前 3 筆）／`forwardFeatureRequest: no device open xN in the last S s (T in total)`（之後每 60 秒一行，場次結束時補印；2026-11-14） | host 轉來 feature 請求、但這台沒有開著的 Steam Controller | warning；請求被丟掉。host 的 Steam 等不到回應會每秒重送 5～24 筆，屬正常；N 與 host `write stats(10s)` 的 `featureEvtsS` 同量級。原本每筆一行 |

**host 行（sunshine.log，同 tag）**

| 行 | 判讀 |
|---|---|
| `Polling thread started, handle open` ／ `Virtual Steam Controller device not found` | **G0**：driver 綁上與否（`Sunshine\src\platform\windows\sc_hid_driver\diag\sc_hid_host_check.ps1` 的 `bound`／`driverVersion` 同義） |
| `Polling thread: device NOT open (retry with backoff): <探測軌跡>`（刻意不含 `Polling thread started`，G0 可用兩個互斥字串直接判讀） |
| *(Android client，logcat tag `LimeLog`)* `[SC-HID] Steam Controller passthrough started (N HID interface(s), M input endpoint(s), normalize42=1)`／`First report id=0x.. on endpoint= iface= (n bytes): <hex>`／`rx stats(5s|heartbeat|final): total= fwd= norm42= drop= sendErr= \| id42= id45= id43= id7B= id47= \| feat req= ok= stolen= empty= cache= lat avg/max= \| active= \| ep rx/fwd: …`／`Feature req[ (warm-up)] id=0x01 op=SET|GET seq= type=0x.. -> resp type=0x.. lat= ms iface= src=live|cache stolen= cand= sent= poll= ms`／`No input report from any of N endpoint(s) in 3 s`／`Bluetooth Steam Controller detected as InputDevice ... Android blocks raw HID over GATT` | 與桌面 client 同語義（USB-C／Puck OTG 才會出現前四種；藍牙只會出現最後一行＋toast） | warning；poll thread 起來了但開不到虛擬裝置（每個失敗 streak 首次印，之後退避靜默）。舊碼這種情況零 log（F10）。看軌跡分「沒列舉到」（driver 沒綁）vs「開啟失敗 err=」（權限／獨占） |
| `First report injected (id=0x…)` | 本場第一筆**真實**（非 keepalive）report 進虛擬裝置；只在寫入真的到裝置（`wr==1`）時印 |
| `Keepalive active (4Hz idle replay of last real report, id=0x…; suppressed while real input flows)` | 本場首次進入 keepalive（500 ms 無真實注入 → 4 Hz 重放最後一筆真實 report 的原 id；尚無真實資料時重放零值 0x45）。整場只有這行、沒有 `First report injected`＝client 從未轉發任何 state（G2 失敗） |
| `Skipped undeclared report id=0x%02x` | 節流 warning；descriptor 沒宣告的 id（`VipleSCHidWrite` 回 2） |
| `write stats(10s): session okS= skippedS= failedS= featureEvtsS= responsesS= keepalive= \| process ok= skipped=(lastId=) failed= lastErr= featureEvts= responses= pollErrs= \| drvSet= drvGet= drvGated= drvGetEvt= drvDelivered= drvZeroDrop= drvPending= drvReady= drvLastId=0x.. drvRing= drvVer=1.5`（driver < 1.0.5.0 時最後一段為 `drv=n/a(err=N)`） | 每 10 s 有變才印。**G3**：用 **per-session 差值欄位** `okS − keepalive`＝真實注入數（`ok`／`skipped`／`failed` 是 process 級累計、跨 session 不歸零）、`skipped=0`、`failed=0`；**G4**：`drvSet>0`＝host Steam 的 SET 真的進了 driver ring（來自 driver **Feature 0x05 統計** report；0x03 自 driver 1.0.5.0 起是純事件、不再帶統計尾段；driver < 1.0.5.0 不宣告 0x05 → 恆 0） |
| `Session ended, final write stats: …` | session 解構時的同格式總結，與 client `rx stats(final)` 對帳 |
| `Steam feature op → client: op=…`（input 路徑 piggyback）／ `Poll-thread: Steam feature → client: op= reportId=0x… seq=`（20 ms poll thread） | host Steam 的 SET／GET 事件從 driver ring 轉發給 client；兩條路徑二選一出現，grep 用 `Steam feature (op )?→ client`。要與 `Feature response delivered: seq=…` 成對；只有前者＝client 沒回或回零（driver 會把全零回應忽略、`zeroDropped++`）。2026-11-14 起 poll thread 這一行每次 `Device reconnect result=` 之後只逐筆印前 32 筆（G4 要對帳的握手都在這 32 筆裡）；client 有實體 SC 在回應（`responses` 在動）或 5 秒內有真實 report 注入時配額隨時補滿、逐筆照印。`Sending feature request to client: reportId=0x… op= seq=`（control 執行緒）已降為 debug，不要拿來對帳 |
| `Poll-thread: per-op lines muted after 32 ops with no feature response or input report from the client (totals stay in write stats: featureEvtsS)`／`Poll-thread: N Steam feature ops forwarded with per-op lines muted since the last reconnect (last op= reportId=0x… seq=)` | 2026-11-14：前一行的配額用完時一行，之後每 1000 筆一行累計。出現＝client 沒有實體 SC 在回答（Steam 對虛擬裝置每秒重送 5～24 筆），轉送本身照常；總數看 `write stats(10s)` 的 `featureEvtsS`。有 SC／Puck 在回應的場次不該出現 |
| `Feature response delivered: seq=…` | client 的實體 SC 回應已 WriteFile(0x04) 進 driver；G4 成對條件的後半 |
| `Write fatal, reopening: …` | 寫入遇到 fatal 錯誤碼（含 433／55）→ 重開 handle |

---

## 5b. VR（2.0 §VR，M1a 起）

VR 相關 tag 只在 VR session 出現：client 帶 `--display-target pcvr`，而且 server 回了
`<VipleStreamVRSession>`。一般 session 一行都不會有；一般 session 出現這些 tag 就是 regression
（不變式 5）。協定細節見 `docs/vr_protocol.md`（M1a 定案在 §4.9）。

### client 端

#### `[VIPLE-VR-RATE]` —— 自動幀率（§VR-RATE-AUTO，2026-11-08）

全速串流時網路不穩就要求 host 中途改半速（每兩張送一張、頭盔每張顯示兩格），穩了再試著升回。設定「幀率＝自動」（`vrrateauto`，預設開；`--vr-rate-auto`）。

- client：`automatic frame rate on: 120 Hz, drops to 60 Hz ...`（開場）；`request div=<1|2> seq=<n> (<原因>): short repeats last 15 s=<格> (headset <格>), last 5 s=<格> stalls=<次> lateHost=<格> (15 s, not counted); next try after <秒> s`；
  `host applied|refused div=<n> (seq=<n>): stream <full rate|half rate, …>`（半速那一段照實寫：`half rate, each frame shown twice`＝每張顯示兩格、沒有補幀；`half rate, each frame shown twice - no frame synthesis: <原因>`＝開了補幀、但一卡一眼（雙顯卡）的場次這時補不了（原因同 `[VIPLE-VR-SYNTH] unavailable`；2026-12-20 以前雙顯卡一律不補，印 `(no frame synthesis: one stream per eye)`）；`half rate, the frame in between is synthesized`＝開了補幀或自動補幀，中間那一格是補出來的。2.1.47 以前一律印第一種）；host 不回時 `automatic frame rate is off for this session`。
  `[VIPLE-VR-MTP10]` 尾端 `| rate div=<1|2> short15s=<格> downs= ups= probeFails= outageSkips= lateNet= lateHeadset= lateHost= fnBreaks=a/b`（outageSkips＝最近有中斷而沒判斷降速的次數；
  fnBreaks＝幀號不連號的組數／全部組數，累計）。
- 判斷（`streaming/xr/xrrateauto.h`）：只算預期外、連續不超過 6 格的重複（更長的是斷流，半速救不了）。5 秒一個視窗；
  降＝最近 3 個視窗合計 ≥ 45 且至少 2 個視窗各 ≥ 10、而且 3 個都不是中斷（斷流 ≥ 3 次的視窗＝網路中斷，不觸發降速；試升失敗也不看它）；升＝半速滿 60 秒（試升失敗後加倍，上限 10 分鐘）且最近 30 秒每個視窗 ≤ 10、每 15 秒合計 ≤ 22、沒有斷流；
  升回後 30 秒內最新視窗 ≥ 12 且和前一個合計 ≥ 22 就退回半速。半速且自動緩衝 2 格時鎖住每張顯示兩格（節奏鎖）。開場 15 秒、每次切換後 4 秒不判斷。
- §VR-RATE-CAUSE（2026-11-09）：每個預期外的重複格分成網路（影格還沒到）與頭盔端（解碼器裡有一張收齊超過兩格還沒解出、或解出後超過一格還沒發布）。
  降速時頭盔端佔最近 3 個視窗 ≥ 70% 就記成 `(headset cannot keep up (frames arrive but are shown late))`、試升等 5 分鐘起算；
  `request` 行多 `(headset <格>)`；`[VIPLE-VR-MTP10]` 尾端多 `lateNet=<累計> lateHeadset=<累計>`。
- server：`[VIPLE-VR-RATE] request div=<n> seq=<n> reason=auto-down|auto-up|manual (was <n>)`、`refused ...`、
  `ignored auto-down: <原因> (seq=<n>, staying at div=<n>)`（原因：`compat-relaunch`／`orchestrator-not-active`／`waiting-pattern`／`capture-hold`／`no-capture-source`；主機無遊戲畫面期間忽略自動降半速，回覆 accepted=1 維持原分頻以免鎖死或停用整場自動幀率）、
  `reset to full rate after relaunch (was div=<n>, session=<guid>)`（相容性退回重啟完成且新擷取已有幀後，把先前自動降下的半速重設回全速重新評估；手動半速不動）、
  `applied div=<n> from f=<幀號> (stream <fps> fps, skipped so far <n>)`；`[VIPLE-VR-TX] 10s` 尾端 `rateDiv=<n> skipped=<累計>`。
- server（§VR-RATE-ENC，2026-11-14）：`[VIPLE-VR-RATE] encoder bitrate setting rescaled for 1/<n> rate (target <kbps> kbps)`（分頻變了）；
  編碼器在半速期間重建時是 `… rescaled for 1/<n> rate (new encoder starts from the session bitrate <kbps> kbps, setting <kbps> kbps; the controller value is re-sent only when it changes)`
  ——交給編碼器的碼率設定值乘上分頻（＝min(目標 × n, max(session 碼率, 目標))）。半速時每 n 張只編一張，編碼器的碼率控制卻照
  建立時的幀率分每一張的位元，不換算的話實際輸出只有目標的一半（11-14 配戴場次：72 fps 時實際是目標的 42%，全速時 66～89%）。
  之後 `[VIPLE-VR-ABR-FAST] 10s` 的 `enc=` 在半速時是 `applied` 的 n 倍（上限是 session 建立時的碼率），這是正常的。
- server（2.0.259 起）：半速時控制器的上限夾在**設定碼率 ÷ 分頻**，降碼每一刀都有效；升回全速從實際送出量逐步爬升、不再翻倍。
  `[VIPLE-VR-RATE] bitrate controller cap <kbps> kbps for 1/<n> rate (…), applied …`／`… (full rate again: ramping from <kbps> kbps, not jumping)`；
  目標超過半速送得出的量時 `[VIPLE-VR-RATE] target <kbps> kbps is above what 1/<n> rate can send (<kbps> kbps): the controller caps it on its next tick (<= 500 ms)`
  （`vr_abr_fast` 關著時行尾改說沒有控制器會夾）。
- **§VR-RATE-CAUSE-HOST：分辨「host 沒出畫格」（client，`streaming/xr/xrrateauto.h` 的 `HostCadence`，2.0.258～259）**。
  遊戲或 host 擷取端沒出新畫格時，頭盔上看到的也是重複格，但降半速救不了（反而少一半畫格）。所以每段預期外的重複先扣掉 host 的份，剩下的才分短重複、
  補包、斷流：
  - 一般影像：和上一張（不是 REPEATED 的那張）**幀號連號**，而且 Present 間隔 ≥（張數 × 分頻＋0.75）格，就記 host 少出 round(間隔)−張數 × 分頻 格。
    幀號不連號、或拿不到幀號（PyroWave）一律不算 host。
  - host 重送的那一張（REPEATED）：不當 Present 基準；不是關鍵幀、而且比上一張晚到 ≥ 80 ms 時記 floor(100 ms ÷ 週期)−分頻 格，下一張真影像再補差額。
    **關鍵幀的 REPEATED 不記**（host 回應 IDR 請求而重編上一張，不是沒出畫格，2.0.259）。
  - host 的格數只記錄（`lateHost`），不進降速與試升失敗的判斷。最近 15 秒 host ≥ 45 格而且佔七成以上時印
    `host is not producing frames (lateHost <格> slots in 15 s, network+headset <格>): not counted as network trouble, rate stays at div=<n>`；
    降到 22 格以下、而且有 3 個新視窗後印 `host is producing frames again (…)`。
  - 已知限制：跨 5 秒視窗邊界的那一段分不出是不是 host，照舊算網路（可能記一次斷流，只影響試升）。

#### `[VIPLE-VR-MODE]` —— 自動場次的模式表（§VR-MODES，2026-12-05；12-06 加行尾欄位與三種新訊息）

只有 client 印（Steam Frame／模擬頭盔的 VR 場次、設定是「自動」、而且 host 回了更新率的查詢）。模式＝`<面板 Hz>/<串流 fps>`，
半速補幀寫成 `144/72+synth`、半速不補幀 `144/72 plain`。規則與量測在 `docs/steam_frame_client.md` §16；
面板與 host 更新率切換的細節仍在 `[VIPLE-VR-HZ]`，分頻的要求在 `[VIPLE-VR-RATE]`。

```
[VIPLE-VR-MODE] modes for this session (best first): 144/144 > 120/120 > 144/72+synth > 90/45+synth | session 144.0 Hz, panel can switch=1, frame synthesis=1, host half rate=1, host vectors follow the refresh rate=1
                                                                 ← 這一場用得到的模式（能力變了會再印一次）。行尾可能有「; dev schedule - automatic decisions are off」
[VIPLE-VR-MODE] <from> -> <to> (<原因>[, during the trial of the higher mode: straight back]): <訊號>, encoder QP <a> -> predicted <b>; panel changes|no panel change; <from> not retried for <N> s
                                                                 ← 往下的決定。原因：repeated frames（1:1：晚到的格）／visible stalls while synthesizing（補幀：長停頓或沒有補幀的格）／
                                                                    headset cannot keep up／picture quality too low。訊號：1:1 是「short repeats last 15 s=N (headset N)」；
                                                                    補幀是「last 15 s: long holds=N, slots with no synthesized frame=N (late repeats N, not judged)」
[VIPLE-VR-MODE] <from> -> <to> (calm and quality has headroom, trying the next mode up): last 30 s calm (<訊號>), worst encoder QP <a> -> predicted <b>; …; back to <from> directly if it does not hold
                                                                 ← 試升。之後 30 秒（不換面板）／60 秒（換面板）是試升期
[VIPLE-VR-MODE] <from> -> <to> (stepping down did not improve the picture, back to the previous mode): encoder QP <a> before the step, <b> after <N> s (needs to be at least 1.5 better); …; picture quality no longer moves the mode down in this session
                                                                 ← 12-06：因畫質往下的那一步到位約 20 秒後 QP 沒有變好——回原模式，這一場停用「畫質往下」。
                                                                    同一刻 [VIPLE-VR-HZ] 會寫成「trying a higher rate」（它只認得那幾個原因），以這一行為準
[VIPLE-VR-MODE] the step down for picture quality helped: encoder QP <a> -> <b> after <N> s at <mode>
                                                                 ← 12-06：同一個核對、通過
[VIPLE-VR-MODE] first window after the panel change is not judged (the host is still re-locking its frame timing): rep=N holds=N bare=N stalls=N (<N> skipped this session)
                                                                 ← 12-06：面板換過之後第一個算數的 5 秒視窗不拿來判斷（host 換更新率後約 10 秒在重新鎖定節拍）。每次換面板一行
[VIPLE-VR-MODE] step: refresh rate <a> -> <b> Hz at div=<n> (towards <mode>)[ - not started (busy or not possible); will retry]
[VIPLE-VR-MODE] step: stream divider <a> -> <b> at <Hz> Hz (towards <mode>)[ - not queued (busy or refused); will retry]
                                                                 ← 一次切換的每一步（兩樣都要換時有兩行）
[VIPLE-VR-MODE] switched to <mode> (<原因>) in <ms> ms, panel changed|no panel change; this session downs=N ups=N probeFails=N panel switches=N cheap switches=N
                                                                 ← 到位。括號裡是 the higher mode did not hold, back to the previous one 時＝試升失敗
[VIPLE-VR-MODE] switch to <mode> did not complete in 60 s: staying at <Hz> Hz div=<n>      ← 一次切換沒走完，以實際的狀態為準
[VIPLE-VR-MODE] at the lowest mode <mode> and it is still not holding (…): nothing below, staying (<N> times this session)   ← 在底還撐不住；每分鐘最多一行
[VIPLE-VR-MODE] the panel refresh rate was changed on the headset to <Hz> Hz: keeping it for this session   ← 使用者自己在頭盔上改了更新率：這一場不再換面板
[VIPLE-VR-MODE] dev schedule step <i>/<n> at <s> s: <Hz> Hz div=<n> -> started|skipped (already there) (…)   ← --vr-test-panel-hz
[VIPLE-VR-MODE] 10s mode=<mode> (<i> of <n>)[ (switching)] actual=<Hz> Hz div=<n> qp5s=<QP> win5s rep=N holds=N bare=N stalls=N | downs=N ups=N probeFails=N bottomHolds=N panelSwitches=N cheapSwitches=N stepFails=N lastSwitch=<ms> ms probing=0|1 | bareBy10s vectors=N pending=N skipped=N other=N | panelSkips=N qualityDown=on|checking|off qualityReverts=N | reuse=N bareReuse5s=N
```

每 10 秒那一行的欄位：

| 欄位 | 意思 |
|---|---|
| `mode`、`(i of n)`、`(switching)` | 目標模式、它在這一場的模式裡排第幾、是不是正在切換 |
| `actual`、`div` | host 現在的串流更新率與已套用的分頻（切換途中和 `mode` 不同） |
| `qp5s` | 模式表最近一個視窗的編碼器平均 QP（host 每秒回報；剛切換完的 5 秒不算，那時印 0.0） |
| `win5s rep` | 最近一個 5 秒視窗的晚到的格（預期外的重複格）。1:1 的模式用它判斷；補幀的模式不看 |
| `win5s holds` | 同一個視窗裡一張影像多停 ≥ 4 格的段數。補幀的模式用它判斷（15 秒 15 段） |
| `win5s bare` | 同一個視窗裡正在補幀、卻沒有補出來的影像可顯示的格（真的畫面多停一格）。補幀的模式用它判斷（15 秒 45 格）。長停頓裡只數前幾格。2.0.437 起不含 §VR-SWAP-REUSE 的格（那些在 `bareReuse5s`） |
| `win5s stalls` | 同一個視窗的斷流次數（≥ 3 次的視窗不拿來判斷） |
| `downs`／`ups`／`probeFails`／`bottomHolds` | 這一場往下、試升、試升失敗、在底仍撐不住的次數 |
| `panelSwitches`／`cheapSwitches`／`stepFails`／`lastSwitch` | 換面板的切換、不換面板的切換、沒走完的切換、最近一次切換花多久 |
| `probing` | 1＝在試升期內 |
| `bareBy10s`（12-06） | 最近 **10 秒**沒有補幀可顯示的格，分原因。`vectors`＝host 的協力向量沒到（這一張的沒收到，或前一張的沒收到所以這一張沒得核對）；`pending`＝補幀那一批還沒做完（影像到得晚、或運算趕不上這一格）；`skipped`＝影像擠在一起到所以這一張決定不補（`[VIPLE-XR] 10s video` 的 `busySkip`／`reuseSkip`）；`other`＝其餘（兩張不連續、轉頭太多、暖機、host 表示這一張不給向量、上傳或 shader 失敗）。`pending`＋`skipped`＝因影像晚到。2.0.437 起四欄的格都進模式表判斷（不分原因），只有行尾的 `reuse` 不進；2.0.436 是只給人看、不進判斷。每一格都數，所以和 `win5s bare`（只有最近 5 秒、長停頓只數前幾格）不會相同 |
| `panelSkips`（12-06） | 換面板後沒拿來判斷的視窗數（累計） |
| `qualityDown`（12-06） | `on`＝畫質可以讓模式往下；`checking`＝剛因畫質往下、正在等核對；`off`＝核對不過，這一場不再因畫質往下 |
| `qualityReverts`（12-06） | 畫質往下沒有用而回原模式的次數 |
| `reuse`（2.0.437） | 最近 **10 秒**沒有補幀可顯示的格裡，原因是 §VR-SWAP-REUSE 的那些（補幀那一半要用的 swapchain 影像剛被送出去，這一張決定不補；`[VIPLE-XR] 10s video` 的 `reuseSkip` 是張數，這裡是格數）。和 `bareBy10s` 的四欄同一個算法（每一格都數）、互不重疊：10 秒內沒有補幀可顯示的格總數＝`vectors`＋`pending`＋`skipped`＋`other`＋`reuse`。**唯一不進模式表判斷的原因**：往下、往上的平靜、試升失敗都不看它 |
| `bareReuse5s`（2.0.437） | 同一種格在最近一個 5 秒視窗裡的數字（和 `win5s bare` 同一個算法：長停頓裡只數前幾格）。`win5s bare`＋`bareReuse5s`＝2.0.436 以前的 `win5s bare` |

2.0.437 的語意變更（client 端，來源 `xrcontext.cpp`、`xrmodes.h`）：
- `bareBy10s` 的 `skipped` 只剩「下一張已經在等所以這一張決定不補」（§VR-SYNTH-BUSY，`busySkip`）；2.0.436 的 log 裡它是 `busySkip` 與 `reuseSkip` 兩種的合計。
  `bareBy10s` 四欄的格都進判斷（不分原因），只有行尾的 `reuse` 不進。
- 補幀模式的訊號文字（往下、試升、在底撐不住三種行）多一段：
  `last 15 s: long holds=N, slots with no synthesized frame=N (late repeats N, not judged; own swapchain skips N, not judged)`。
  `slots with no synthesized frame` 不含 §VR-SWAP-REUSE 的格（判斷用的數字）；`own swapchain skips`＝同一段 15 秒裡 §VR-SWAP-REUSE 自己決定不補的格，
  只印出來、不進判斷。照 `long holds=`、`slots with no synthesized frame=` 找的解析不受影響；照整段括號比對的要改。
- 判讀：2.0.436 的場次，144/72＋補幀的 `bareBy10s skipped` 大半是 §VR-SWAP-REUSE（同一段 `[VIPLE-XR] 10s video` 的 `reuseSkip` 18～88 張、`busySkip` 0～20 張）；
  要把舊 log 的 `skipped` 拆開，用同一個 10 秒的 `busySkip`：`reuseSkip` 比例估。2.0.437 起 `reuse` 很大、`win5s bare` 不大而模式留在 144/72＋補幀＝這次修正
  在作用；`reuse` 大表示影像常常擠在一起到（兩張間隔不到一個顯示週期），使用者看到的仍是真的畫面多停一格，要減少它得從影像到達的節拍下手，不是模式表。
  沒有 `reuse=` 的每 10 秒行＝2.0.436 或更早的 client。

注意：`win5s` 的三個數字是 AutoRate 最近結算的那個視窗，切換途中或剛切換完時是切換前（或切換中）的視窗——模式表不拿那幾個判斷。
`(switching)` 那一行與緊接在 `switched to` 之後的那一行不要拿來算各模式的平均。

#### `[VIPLE-XR] 10s video` 行尾（§VR-SYNTH-SRVREF、§VR-SWAP-REUSE，2026-12-06；只有補幀的配置才有 `| synth …` 這一段）

```
[VIPLE-XR] 10s video … | synth gap=N gapNoRef=N busySkip=N tCheck=N srvDrop=N srvNoRef=N srvRingRef=N reuseSkip=N reuseEarly=N/<µs>us reuseGap=a,b,c,d
```

| 欄位 | 意思 |
|---|---|
| `srvNoRef` | host 的協力向量在、但沒有 host 前一張的向量可以核對，所以這一張沒補的張數（那一格重複顯示真的影像） |
| `srvRingRef` | 核對用的那一份是從收包的環裡查回來的張數（上一張被略過、被蓋掉、或它的向量晚到） |
| `reuseSkip` | 補幀那一半要用的 swapchain 影像距離「最後一次可能被送出去」不到一個顯示週期，所以這一張沒補的張數（§VR-SWAP-REUSE 的規則動作的次數） |
| `reuseEarly=N/<µs>us` | 真的那一半拿到影像時同樣不到一個顯示週期、但照樣畫了的次數／離一個顯示週期最多還差幾 µs。只量測、沒有處理 |
| `reuseGap=a,b,c,d` | 要改寫的那一塊距離「最後一次可能被送出去」不到 0.5／0.75／1／1.25 個顯示週期的次數（各級不重疊；規則動作之前量的）。`a+b+c`＝`reuseSkip`＋`reuseEarly`；`d` 是差一點就會踩到的 |

怎麼讀（§VR-SWAP-REUSE 是「帶量測的試驗性規則」，根因——swapchain 影像送出後太快被改寫——還沒有證實）：

- 半速＋補幀的場次這幾欄整場都是 0 → 這一場沒有走補幀的配置，或影像從來沒有擠在一起到；先看 `synth drawn` 是不是有數字。
- 配戴時「一兩秒閃一格、位移很多」消失，而 `reuseSkip` 每 10 秒幾十 → 推論成立；`reuseEarly` 不為 0 而且還看得到殘留 → 是三張擠在一起的那一種，
  要改成補幀那一半用自己的一條 swapchain。
- 閃格還在，`reuseGap` 前三級與 `reuseEarly` 都接近 0 → 不是這個原因。
- `synth drawn` 比沒有這條規則時每 10 秒少超過一百 → 規則放掉太多補幀，門檻要往下調或改做獨立 swapchain。

#### `[VIPLE-VR-RSCALE]` —— 依實測自動調整算圖比例（§VR-RSCALE-AUTO，2026-12-02）

server 量到遊戲撐不住這一場的目標幀率（落後格數、沒交新畫格的比例）時，把「這款遊戲的建議算圖比例」降一階並記住；
有餘裕再慢慢升回。只改遊戲算圖尺寸，串流尺寸／位元率／延遲不變。設定 `vr_render_scale_auto`（預設 enabled）與
`vr_render_scale_pct`（50–250，自動模式的上限），每款遊戲的記憶在設定目錄的 `vr_render_scale.json`。

- server：`session app=<app id> base=<%> start=<%> target=<Hz> mode=auto|fixed reason=none|remembered|fixed|clamped`（場次開始）；
  `down <舊>% -> <新>% (window: late <a>% missed <b>% submit <c>%, target <Hz>) next launch`、
  `up <舊>% -> <新>% (...)`、`revert <舊>% -> <新>% (...); next raise waits <秒>s`、
  `at-min 50% (...): the server cannot hold the target; the client frame-rate auto is the next lever`（每 120 秒最多一次）；
  `session end app=<id> applied=<%> next=<%>`；`session info applied=<%> next=<%> base=<%> mode=... reason=...`（送給 client 的那一筆）。
- 判斷（`src/vr/vr_render_scale_auto.h`）：10 秒一個視窗，開場 20 秒不判斷；有效視窗要有預期張數的四分之一以上。
  降＝連續 2 個視窗 late ≥ 5% 且 missed ≥ 3%，或 submit/present < 97%；升＝連續 6 個視窗 late ≤ 1%、missed ≤ 0.5%、
  submit ≥ 99.5%。試升後 40 秒內又撐不住就退回，下一次等待加倍（60→120→240→480→600 秒）。下限 50%。
- client：`applied=<%> next=<%> base=<%> mode=auto|fixed reason=...`；場次開始顯示一次提示，VR 說明面板的標題列
  顯示 `Render <a>% · Screen <b>%`。場次中途又改了下一場的比例會再提示一次。
- **§VR-RSCALE-RT（走我們自己的 runtime 的場次：Linux、Windows runtime 路徑，單顯卡與一卡一眼）**：
  - `launch path=runtime-one-gpu|runtime-two-gpus configured=<%> base=<%> use=<%>[ (raised for foveation tiles, one GPU per eye)]`：/launch 協商時定的比例。
  - `render <W>x<H> per eye (<%>), stream <w>x<h>, whole pictures|foveation tiles <w>x<h> - fixed for this session; a change takes effect the next time the game starts`：
    下發給遊戲的尺寸（取代舊的 `[VIPLE-VR-DUAL] render …`、`[VIPLE-VR-FOVEA] single encoder tiles: render …`）。
  - `session …` 多 `path=steamvr|runtime-one-gpu|runtime-two-gpus`；`(not measured: this launch was restarted on one GPU)`＝一卡一眼退成單卡重開，不拿來學。
  - `down`／`down-tight`／`up`／`revert` 的括號多 `slower GPU <a> ms of <b> ms, slower eye L/R <n>/<n>`：較慢那張顯示卡做完一張的平均時間、一個週期多長、哪一眼較慢各幾張。
  - `down-tight`（§VR-RSCALE-TIGHT）：尚未掉幀，但較慢那張顯示卡平均連續 3 個視窗（30 秒）占到目標週期的 72% 以上，降一階；試升中量到則走 `revert`。
  - §VR-TILES-LEARN（2.1.130）：`launch …` 尾巴是 `(foveation needs a larger render; it is raised at the next launch if the GPU has room)`＝頭盔要了注視點、設定的比例分不了塊：
    上限放到 150%（受 `vr_render_target_max` 限制）、從設定值開始量；`session …` 多 `tiles_goal=<最低>-<目標>%`。放得下時一次 `up 100% -> 150%`（或 125%），
    下一次啟動生效；同一場在 `up` 之後量到遊玩的負載放不下（標題選單很輕、進遊戲才重），會再印一行 `revert 150% -> 100% …; next raise waits <秒>s`，
    還沒生效就撤回。從高於設定值的比例 `down`／`down-tight` 時直接回到設定值，尾巴一樣帶 `next raise waits <秒>s`（加倍）。
    高於設定值的比例撐過 40 秒的確認時，等待時間不回到 60 秒（撐過的可能只是選單），所以反覆失敗會一路累積到 600 秒。
    `vr_render_scale.json` 多兩個欄位：`from`（當時使用者設的比例，等於 `base` 時不寫）、`eye_w`（當時的每眼寬度）。設定改了就重新學；
    設定沒改、只是開關注視點或換每眼尺寸時，不高於設定值的紀錄沿用，高於設定值的從設定值重新量。
  - `hold-not-gpu`：掉幀但顯示卡平均不到半個週期，降算圖沒有用（CPU 或遊戲自己限速），每 120 秒最多一行。
  - `hold-no-room`：照像素數推算再升一階會吃緊（達目標週期的 72% 以上），不再試，每場一行。
  - `paused app=<id> until the session ends: <原因>`：中途兩眼都移到一張顯示卡，之後不量。

#### `[VIPLE-VR-NETBENCH]`（client）—— 設定頁「測試網路」（§VR-NETBENCH，2026-11-09）

- GUI：`start: host=<位址> loc=<地點雜湊>`、`state B|C: pausing home Wi-Fi|giving home Wi-Fi back|no switch needed`、
  `state <B|C> eye=<寬> exit=<碼> held=<0|1> deficit=<%> rep10= run= half= mtp95= recv=<Mbps> lateNet= lateHeadset=`（每一階）、
  `result: adapter only|keep home Wi-Fi (basis: <哪一項分出勝負>, level <寬>) top B=<寬> C=<寬> B2=<寬>`、`ended without a result: <原因>`。
- 子行程（`--vr-netbench <檔>`）：`step eye=<寬> windows=<n> deficit= rep10= run= half= mtp50= mtp95= recv= lateNet= lateHeadset= held= headsetLimited= -> written`。
- GUI 啟動子行程：`[VIPLE-VR-LAUNCHER] launching network test step: eye=<WxW> secs=<n> host=<位址>`。

#### `[VIPLE-VR-SESSION]` —— 協商與 session 狀態

```
[VIPLE-VR-SESSION] requesting PCVR (emulated pose): eye=1728x1728 hz=90 serverCaps=0x23
[VIPLE-VR-SESSION] VR request: stream 3456x1728@90 (FRUC off)
[VIPLE-VR-SESSION] negotiated: proto=1 packed=3456x1728 hz=90 codec=hevc layout=sbs overscan=0 recovery=intra irFrames=8 transport=rtp mode=stub session=…
[VIPLE-VR-SESSION] VR session: vrFlags=0x3 (recovery=intra)                    ← common-c，LiStartConnection
[VIPLE-VR-SESSION] VR session: video over RTP/UDP (QUIC kept for control/tracking)
[VIPLE-VR-SESSION] server state=3 progress=100 code=0                          ← 0x5508 STATE（3＝STUB_ECHO）
```

`serverCaps` 是 `/serverinfo` 的 `<VipleStreamVR>`：0x01 PROTO_V1、0x02 PCVR、0x20 RECOVERY_INTRA。
退回平面時一律印 WARN，原因分別是：
- `needs an XR runtime`：沒帶 `--vr-emulate`；
- `host does not offer PCVR`：server 沒有 PCVR bit，也就是 `vr_pcvr=disabled`、Linux server 或舊 server；
- `server did not confirm a VR session`：舊 server 忽略了 `vr=1`；
- WARN `host became reachable only via relay after the VR session was set up`：開場後才變成只剩中繼，VR 需要直接連線，啟動失敗（不會退回平面串流）；
- ERROR `relay launch refused for a VR session (the relay can only stream flat)`：不該出現，出現代表有新的呼叫點漏擋；
- `no 8-bit HEVC/H.264 decoder`。

server 拒絕時，launch 會以「Host returned error: VR_BUSY: …」之類的錯誤結束，錯誤碼見 `VipleVr.h`。

#### `[VIPLE-VR-POSE]` —— tracking 上行（0x5506）

```
[VIPLE-VR-POSE] tracking sender started: 180 Hz (display 90 Hz × 2), motion=sine
[VIPLE-VR-POSE] 10s: sent=1800 (180.0/s) fail=0 late=0 lastId=…
[VIPLE-VR-POSE] (final) sent=… (…/s over … s) fail=… late=… lastId=…
[VIPLE-VR-POSE] tracking send failing — backing off 1000 ms (sent=… dropped=…)   ← common-c
[VIPLE-VR-POSE] relay thinning on: sending 1 of 4 ticks (Tailscale path is on a DERP relay, single link)   ← 2026-11-14
[VIPLE-VR-POSE] relay thinning off after N.N s (K ticks skipped)
```

- `late`：送出執行緒落後超過一個週期、直接跳到下一個格點的次數。舊樣本沒有價值，所以不補發。
- ENet 和 QUIC 都送不出去時，連續 3 次就暫停 1 秒，所以斷線期間每秒最多一行 backoff。
- `relay thinning on`：session 位址那條 Tailscale 路徑走 DERP 中繼（TCP 轉送）、而且多連線的連線數 ≤1 時，姿態上行從
  顯示 Hz × 4 降到顯示 Hz（每 4 拍送 1 拍）。跳過的拍子不取樣、不遞增 sampleId，也不算進 `noPose`。封包格式與 host 都沒有改。
- `relay thinning off`：回到直連、改走 UDP peer relay、連線數變成 2 條以上、連續兩輪讀不到 tailscaled 的狀態，或串流換了監看對象。
  N.N＝降頻持續的秒數，K＝這段期間跳過的拍數。回直連後最多晚一個輪詢週期（5 s）才會印；當輪的 restun／ping 比 5 s 久時，是動作做完再 1 s。
- 降頻期間 `[VIPLE-VR-POSE] 10s: sent=…` 約為顯示 Hz × 10，host `[VIPLE-VR-LINK] 10s` 的 `trk=` 與 `[VIPLE-VR-POSE-RX] 10s: rx=`
  同步降到約 1/4。這是預期的，不是上行丟失；用 client `sent` 對 host `rx` 算上行丟失的方法不受影響。
- 直連、非 Tailscale 位址、UDP peer relay、兩條以上的連線、2D 串流都不降頻（開發機和 host 同子網路時會有第二條連線，要驗降頻得關掉多連線）。

#### `[VIPLE-VR-TRACK]` —— 開發用上行重播（§VR-UPLINK-REPLAY）

```
[VIPLE-VR-TRACK] uplink replay: seq=a base=40 ms (82 rows, min extrapolation 74 ms)
[VIPLE-VR-TRACK] uplink replay 10s: seq=a base=40 held max=34 releases=5670 batchMax=9
```

- `--vr-synthetic-uplink-replay <a|b>[:<D>]`（dev，不存檔；和 `--vr-synthetic-uplink-gap` 同時給會報錯）：
  a／b 是 `Sunshine/tests/unit/vr_head_replay_data.h` 量到的外地線路外插長度序列，D 是固定延遲（0～40 ms，預設 40）。
  把序列減去最小值得到每張畫面的額外樣本年齡 `age(τ)`，`R(τ)=τ−age(τ)` 是 τ 時刻已送達的最新樣本時刻；取樣時刻 s 的樣本
  最早在 `R(now−D) ≥ s` 時放行。區網串流帶這個參數就能照外地線路的抖動與停頓重播上行樣本。
- 開場一行 `uplink replay:`（序列、固定延遲、列數、最小外插長度）；之後每 10 秒一行 `uplink replay 10s:`：
  `held max` 是這 10 秒佇列最多壓著幾筆（上限 512）、`releases` 是這 10 秒送出幾筆、`batchMax` 是單一拍整批放行的最多筆數。
  只影響 client 端的開發重播，封包內容（sampleTimeNs、predictNs、按鍵）和順序都不變。
- 這是開發場次：`/launch` 的 `vrDev` 帶 `0x100`，host 不把這場學到的姿態預測時間寫回。

#### `[VIPLE-VR-FRAME]` —— 解出的幀與 0x81 metadata 的配對

```
[VIPLE-VR-FRAME] pts-keyed metadata pairing enabled (injectDropEvery=0 injectLossSec=0)
[VIPLE-VR-FRAME] 10s: decoded=… submitted=… hit=… miss=0 noHeader=0 echoMatched=…/… (100.00%) echoKnown=… fallback=0 refreshDone=… fifoMismatch=… fifoSkipped=… injectedDrops=… injectedLoss=… ptsMissing=0 echoAge p50=…ms p95=…ms max=…ms
[VIPLE-VR-FRAME] (final) …（整場累計，decoder 解構時印；decoder 重建時會提前印一次）
[VIPLE-VR-FRAME] meta-miss: pts=… slot=… used=…
[VIPLE-VR-FRAME] meta-miss: frame pts=… not in the meta map|has no 0x81 VR header — dropped (total N)   ← M4a R1：PCVR 接 XR 時才丟幀
[VIPLE-VR-FRAME] decoder did not carry pts — falling back to FIFO pairing
```

判讀：
- **echo 命中率** = `echoMatched / (hit − noHeader)`，M1a 門檻 ≥ 99%。`echoKnown` 是 echoSampleId 還查得到取樣時間的幀數。
- **`echoAge`** = 解出這一幀的時間 − 它回聲的 tracking 樣本的取樣時間（client 時鐘）。M1a 的 stub
  沒有遊戲 render，這個值約等於上行、server 等下一幀、編碼、下行、解碼的總和，可當作之後 MTP 的下限參考。
- **`miss` 必須是 0**。`fifoMismatch` 是「還用 FIFO 配對的話會配錯幾次」，只在 decoder 吞幀或
  `--vr-inject-drop` 注入時才會大於 0；`fifoSkipped` 是因此從 FIFO 丟掉的項目數。M1a 的驗收條件
  「decoder 丟一幀注入後 0 不一致」＝ `injectedDrops>0`、`fifoMismatch>0`，而且 `miss=0`。
- `ptsMissing>0` 代表這顆 decoder 沒把 pts 帶回來，配對退回 FIFO，PCVR 在這種 decoder 上不可靠。
- `(final)` 在同一場裡印了很多次，代表 decoder 一直被重建，要找 `Resetting decoder` 的原因。
- M4a R1：PCVR 走 XR projection 時（decoder 有 XrContext），查不到 meta 或沒有 0x81 header 的幀直接丟（沒有 render pose
  無法正確投影）；查到的 meta 以最終 pts（rtpTimestamp）放進 `VrRenderMetaRing` 交給 XrVideo。`--vr-emulate`（平面）不丟。

#### `[VIPLE-VR-LOSS]` —— recovery=intra 的恢復狀態機（common-c／decoder）

```
[VIPLE-VR-LOSS] 10s: lossEvents=… sends=… resends=… refreshRx=… stale=… recovered=… idrFallback=… lossToRefresh avg=…ms max=…ms recover avg=…ms max=…ms
[VIPLE-VR-LOSS] (final) lossEvents=… recovered=… idrFallbacks=… refreshRx=… tracking sent=… dropped=…
[VIPLE-VR-LOSS] hold begin f=<幀號>: nothing goes to the decoder until the next IDR     ← §VR-AV1-LOSS：協商回應帶 lossHold=1 的場次丟幀後開始停送
[VIPLE-VR-LOSS] hold end: IDR f=<幀號> after <n> ms, <n> frames withheld (from f=<幀號>)  ← 等到 IDR，停送結束；ms＝畫面凍結多久
[VIPLE-VR-LOSS] hold begin f=<幀號>: nothing goes to the decoder until the next IDR or RFI frame   ← §VR-AV1-RFI：協商回應另帶 holdRfi=1 的場次
[VIPLE-VR-LOSS] hold end: RFI f=<幀號> after <n> ms, <n> frames withheld (from f=<幀號>)  ← §VR-AV1-RFI：由作廢參考之後的第一張結束停送（它只參考丟幀之前那張）；解碼器出過錯之後的那一輪只會是 IDR
[VIPLE-VR-LOSS] (final) hold events=<n> withheld=<n> maxMs=<n>[ (ended while holding)]  ← 只有 lossHold 的場次才印
[VIPLE-VR-LOSS] no refresh response — falling back to IDR (lost a..b)
[VIPLE-VR-LOSS] frame N unrecoverable — reporting LOSS (…)                ← depacketizer（取代 RFI 那一行）
[VIPLE-VR-LOSS] injected LOSS for frame N (test)                            ← --vr-inject-loss
[VIPLE-VR-LOSS] 3 consecutive decode errors — requesting IDR (frame N)       ← Qt decoder
[VIPLE-VR-LOSS] decoder output check: frames swallowed after the recovery point (frames a..b, recovery point p) — reporting LOSS
[VIPLE-VR-LOSS] decoder output check: no output after the recovery point (frames p..b, recovery point p) — reporting LOSS
[VIPLE-VR-LOSS] decoder output check: still failing after 3 recovery points (<原因>, frames a..b) — requesting IDR
                                                                            ← §VR-AV1-LOSS（Qt decoder）：恢復點（IDR 或 intra refresh 波的最後一張）送進 decoder 之後，
                                                                              還有幀被吞、或連續 12 張沒有任何輸出＝狀態機以為恢復了、decoder 其實沒有。同一個恢復點只報一次
[VIPLE-VR-LOSS] (final) decoder output check: swallowed=<n> unexpected=<n> stalls=<n> lossReports=<n> idrRequests=<n>
                                                                            ← swallowed＝decoder 吞掉的幀（含丟幀後預期內的）；unexpected／stalls＝上面兩種事件的次數；正常場次後四項都是 0
[VIPLE-VR-LOSS] failed to create VrSend thread — LOSS will be sent synchronously
[VIPLE-VR-LOSS] decoder stall: no output for <n> ms (threshold <n> ms) until frame N, <n> frames queued behind it — reporting LOSS|LOSS already reported, dropping them and waiting for a keyframe (#<n>)
[VIPLE-VR-LOSS] decoder stall: dropping the backlog from frame N (<n> queued) and waiting for a keyframe
                                                                            ← §VR-DEC-STALL（Qt decoder，只在 VR＋av1_v4l2m2m）：解碼器手上有幀卻超過門檻
                                                                              （max(30 ms, 4 個幀週期)）沒有輸出、後面又堆了 ≥2 張沒送進去的幀時，
                                                                              報 LOSS（輸出核對這一步已報就不重報），下一張回 DR_NEED_IDR 讓 common-c
                                                                              清掉堆積、等關鍵幀——恢復後直接跳到現在，不再快轉追舊畫面。
                                                                              豁免：解碼器出第一張或輸出尺寸變了之後 3 秒、關鍵幀本身、觸發後 2 秒冷卻
```

- 10 秒統計只在有動靜時印。2026-11-14 起不在恢復狀態機的鎖內印：鎖內只把數字抄出來並歸零，放掉鎖之後才印；
  VrSend 那一側等 LOSS、退回動作、收包報告都送出去之後才印。欄位與出現條件不變。
- `lossToRefresh` ＝ 送出 LOSS 到收到對應 REFRESH_START 的時間。server 接受 LOSS 當下就回覆，所以
  約等於 1 RTT（M1a 在 LAN 實測 ≤ 1 ms）。
- `recover` ＝ 從掉幀到收到帶 `REFRESH_DONE` 的幀（或 IDR）的時間。主要是 wave 本身的長度：
  8 幀在 64 fps 下約 125 ms。
- `stale` 約等於 `refreshRx`：server 每個 REFRESH_START 都送 2 份（第二份晚一個 control tick），第二份一定被當成過期。
- `resends>0` 代表 REFRESH_START 在 2×RTT+20 ms 內沒到。`idrFallback>0` 代表 server 沒回應 LOSS，
  重送 3 次或等了 500 ms 才退回 IDR，要對照 server 端的 `[VIPLE-VR-LOSS]`。

#### `[VIPLE-VR-STATS]` —— server 統計的 10 秒區間（client 端印）

```
[VIPLE-VR-STATS] server 10.0s (10 msgs): poseRx=… ooo=… gap=… tagged=… fallback=… lossRx=… waves=… | refreshStartRx=…
```

server 的 STATS 計數欄位是累計值，這一行印的是兩筆之間的差。`poseRx` 應約等於同一區間 client
`[VIPLE-VR-POSE]` 的 `sent`，兩者的差距就是上行丟失（M1a 門檻 ≤ 0.5%）。`tagged` 應約等於解出的幀數。

### server 端（sunshine.log）

```
[VIPLE-VR-SESSION] accepted /launch caller=… eye=1728x1728 hz=90 … -> proto=1;packed=…;mode=stub (serverIntra=true safetyMs=2000)[ dispHz=120]
                                                                                    ← 行尾的 dispHz=<n>：client 帶了 vrDispHz 才有（半速串流：頭盔的顯示更新率和 hz 不同）；沒帶時這一行和以前一樣
[VIPLE-VR-SESSION] /launch: skipping configure_display (stub captures the current desktop)
[VIPLE-VR-SESSION] av1 policy=idr_hold recovery=intra lossHold=1 (development switch vr_av1 is on)
                                                                                    ← §VR-AV1-LOSS：只有協商成 AV1 的場次才印（設定 vr_av1 = enabled 才可能）；policy＝vr_av1_recovery 的值，
                                                                                      idr_wait 時 recovery=idr（client 丟幀後停送到 IDR），idr_feed／idr_hold／wave 時 recovery 照一般規則；
                                                                                      idr_hold 時 recovery=intra 後面多 lossHold=1（協商回應也帶，client 丟幀後回報 LOSS 並停送到 IDR）
[VIPLE-VR-SESSION] rejected /launch: 503 VR_BUSY: another device's VR session is active on this host (caller uuid=…)
[VIPLE-VR-SESSION] RTSP ANNOUNCE session=… vrProfile=1 irFrames=8 irPeriodFrames=180 enableIntraRefresh=1 recovery=intra encode=3456x1728@90
[VIPLE-VR-SESSION] stream session start session=… mode=stub codec=hevc recovery=intra loopTimeout=4ms
[VIPLE-VR-SESSION] control connected, STATE stub-echo queued (session=…)
[VIPLE-VR-SESSION] (final) session=… frames tagged=… fallback=… loss=… waves=… latch=… timing=… otherC2S=… truncatedC2S=… s2cDropped=…
[VIPLE-VR-ENC] intra refresh: codec=hevc cnt=8 period=180 singleSlice=1        ← encoder 建立時一次；不支援時 "intra refresh unsupported"
[VIPLE-VR-ENC] idr reason=request|startup-retry|refresh-fallback|refresh-fallback-retry f=…
[VIPLE-VR-ENC] idr reason=refresh-fallback deferred f=… (VR cooldown active)  ← encoder 沒有 IR、IDR 在冷卻：冷卻一到補送
[VIPLE-VR-ENC] refresh wave f=… cnt=8 reason=loss (+N suppressed)            ← 每秒最多一行
[VIPLE-VR-TX] transport=rtp (VR video forced to RTP/UDP; QUIC session present, kept for control fallback)
[VIPLE-VR-POSE-RX] 10s: rx=1800 (180.0/s) ooo=0 gap=… viaQuic=… bad=0 lastId=… | frames tagged=… fallback=0 | c2s loss=… waves=… latch=… timing=… other=…
[VIPLE-VR-POSE-RX] (final) rx=… ooo=… gap=… viaQuic=… bad=… resets=… lastId=…
[VIPLE-VR-UPLINK] 10s: arrivalMaxMs=… gt2T=N | ctrl loop bodyMaxUs=… cbMaxUs=… cbMaxType=0x<type> slowCb=N events=N
                                                                              ← 2026-10-05：server 收到 tracking 樣本的最大間隔與 > 2 個顯示週期的次數；控制執行緒
                                                                                 迴圈本體與單一 callback 的最長耗時（≥ 2 ms 算 slowCb）。和 driver 的 tracking 10s
                                                                                 arrivalMaxMs 對照：server 端就大＝網路／client；只有 driver 端大＝server 轉送
[VIPLE-VR-LINK] multi-link ready: video=auto|all|primary maxAgeMs=…               ← §VR-MULTILINK（2026-10-06）：session 協商了多連線
[VIPLE-VR-LINK] link N created: server <addr> video:<port> audio:<port> <-> client <addr> video:<port> audio:<port>
[VIPLE-VR-LINK] link N confirmed (both directions pass)                       ← 第一次收到帶 CONFIRMED 的 PING
[VIPLE-VR-LINK] link N cannot keep up - video paused on it for [at least ]S s (…) ← 飽和偵測：1 s 視窗內至少 24 個批次、其中 40% 以上送不完；
                                                                                 auto 時退回探測（at least）
[VIPLE-VR-LINK] link N measured X Mbps (need Y) - video starts on it          ← auto：探測中的連線連續 2 次量到夠快
[VIPLE-VR-LINK] link N measured faster than measurable (need Y Mbps) - video starts on it
                                                                              ← auto：頭盔回報 65535（整個探測幀同一瞬間到）連續 2 次
[VIPLE-VR-LINK] hold 10s: waits=N recovered=N expired=N heldPkts=N maxWaitMs=… limitMs=… | nack=N repaired=N gone=N
                                                                              ← client（§VR-MULTILINK-HOLD）：下一幀先到時，等落後那條連線補齊這一幀的次數、
                                                                                 等到／等不到的次數、排過隊的封包數、最長等待與上限；沒有等待也沒有回報就不印。
                                                                                 至少兩條連線實際在送影像、或 server 會補包時才會等。
                                                                                 nack／repaired／gone（§VR-LINK-REPAIR）＝送出的缺包回報數、回報之後收齊的
                                                                                 block 數、server 回「補不了」的次數。可以補包時 maxWaitMs 可能大於 limitMs：
                                                                                 等待期間前面的 block 收齊過，期限會從那一刻起再延一個幀週期（上限兩個）。
                                                                                 照 §VR-REPAIR-RTT 的規則跑過的視窗行尾多一段 ` | rtt …`（見 5b-5）
[VIPLE-VR-LINK] link features: ctrl=on|off repair=on|off repairRtt=on|far|off hotadd=on|off (client offered 0x.., server ctrl=… repair=… repairRtt=enabled|disabled repairFar=enabled|disabled hotadd=…)
                                                                              ← repairRtt=far（§VR-REPAIR-WAN，2026-11-15）：往返時間的補包規則只用在原本規則不補的路徑上
                                                                                 （預設：`vr_multilink_repair_far` 開著、client 有提 0x20）；on＝到處都用（`vr_multilink_repair_rtt`）
                                                                              ← server（2026-10-07）：這個 session 協商出來的連線層功能
                                                                                 （§VR-LINK-CTRL／§VR-LINK-REPAIR／§VR-REPAIR-RTT；`vr_multilink_ctrl`、
                                                                                 `vr_multilink_repair`、`vr_multilink_repair_rtt` 開著、而且 client 支援）
[VIPLE-VR-LINK] link features agreed by the server: ctrl=… repair=… repairRtt=on|far paths only|off   ← client：同上（LINK_READY 尾端的 hubCaps）
[VIPLE-VR-LINK] client links P and N share one Wi-Fi radio - video and repairs on one of them only, starting with the session link (P); the other carries tracking, control and audio. The video link follows measured uplink loss, round trip and first delivery (clearly better for 3 s to switch; switches at once if it stops working)
[VIPLE-VR-LINK] client links no longer share a Wi-Fi radio - video back to vr_multilink rules
                                                                              ← server §VR-LINK-RADIO（2026-12-07）：LINK_HELLO 尾端（epoch 之後）的 radio[count] 說主連線和另一條
                                                                                 是同一顆 Wi-Fi 無線電（頭盔的 wlan0 與 wlanap 同一個 phy）。auto／all／always 時同一時間只有一條送
                                                                                 影像與補包，其餘的 10s 行 tx 只剩音訊與控制（約 0.1 Mbps 以下）；選到的那條不能用時其餘連線照原本
                                                                                 模式接手。設定 primary 時不印（本來就只走主連線）。舊 client 不附＝不啟用
[VIPLE-VR-LINK] shared radio: video moves from link A to link B (<理由>) | link 1: uplink U% first F% rtt R.Rms | link 2: …
                                                                              ← server §VR-LINK-RADIO-PICK（2026-12-07）：每秒看一次同一顆無線電上各條的實測狀態再決定走哪條。
                                                                                 uplink＝上一秒追蹤／控制資料在這條收到的份數 ÷ 不重複的總份數（丟包）；first＝其中這條最先到的比例；
                                                                                 rtt＝client 在 PING 回報的往返時間（? 是還沒量到）；資料少於 20 份時 uplink／first 印 −1（不看）。
                                                                                 理由：less uplink loss（多 5 個百分點以上）、shorter round trip（短 2 ms 且 30% 以上）、
                                                                                 delivers tracking first more often（前兩項相當時多 30 個百分點）——要連續 3 秒都成立才換；
                                                                                 current link not usable（最近 0.7 s 沒 PING 或被暫停）立刻換。帶 (not usable) 的是那一刻不能用的連線
[VIPLE-VR-LINK] links on one Wi-Fi radio: 1+2(phy0) - told the server (it sends video on one of them only, picked by measured link state; the others carry tracking and control)
[VIPLE-VR-LINK] no two links share a Wi-Fi radio
                                                                              ← client（common-c，Q／A 兩份相同）§VR-LINK-RADIO：Linux（含 Android）讀 /sys/class/net/<網卡>/phy80211；
                                                                                 內容變了才印（HELLO 重送不重印）。Windows、讀不到 sysfs、selftest 一律報 0（照舊）
[VIPLE-VR-LINK] link N '<if>' on standby: a direct link to the host is up, no video over the VPN
[VIPLE-VR-LINK] link N '<if>' back in use: no direct link to the host
                                                                              ← client §VR-LINK-STANDBY（2.0.99）：走 Tailscale（host 位址在 100.64.0.0/10）的那一條，在有
                                                                                 區網直連或轉接器連線時 PING 不帶 CONFIRMED，host 不在上面送影像、也不算它活著（以前同一張
                                                                                 網卡上的隧道與直連各收一份，空中流量變兩倍）；10 s 行的狀態欄顯示 standby。直連都 1 s 收不到
                                                                                 PONG 就回來
[VIPLE-VR-LINK] control route: lost <addr> (no route, or no answer on its link); reconnecting the control connection now (<addr> is up)
                                                                              ← client §VR-CTRL-ROUTE（2.0.99；2.0.100 加上連線回應）：ENet 連的 host 位址連續兩次（500 ms 一次）
                                                                                 沒有路由、或連到同一個位址的那條連線 1 s 收不到 PONG，就直接進重連，改連另一條連線的 host 位址
                                                                                 （以前要等 ENet 10 秒逾時，自動網路選擇暫停家用 Wi-Fi 時控制通道斷 18～25 秒）
[VIPLE-VR-LINK] control connection back: N haptic event(s) went over the links meanwhile, M reliable message(s) held and sent now (K over the limit dropped), J real-time message(s) dropped
                                                                              ← host §VR-CTRL-DOWN-S2C（2.0.100）：ENet 斷線、多連線還活著的期間，震動照樣走連線，可靠訊息留著
                                                                                 （上限 256）等 ENet 回來補送，其餘即時訊息丟掉。以前整段卡住，回來才一次送、多半過期
                                                                                 無人場次要驗這條路：host 設 vr_dev_haptic_every_ms = N（dev，預設關），每 N 毫秒送一次短震動
[VIPLE-VR-NETSEL] test: smooth with home Wi-Fi; not switching (adapter-only could not win by enough)
[VIPLE-VR-NETSEL] test: not smooth, but this location was already tested and home Wi-Fi won; not switching again
                                                                              ← client（2.0.100）：只有不順時才測。B 缺額 < 0.5% 就不暫停家用 Wi-Fi（暫停再接回會讓頭盔 Steam
                                                                                 登出再登入，觸發 steamwebhelper 崩潰）
[VIPLE-VR-NETSEL] asked the host not to cut the bitrate for N s while home Wi-Fi pauses|reconnects
[VIPLE-VR-NETSEL] headset is pausing home Wi-Fi|reconnecting home Wi-Fi: no network-driven bitrate cuts for N ms (now K kbps)
                                                                              ← §VR-NETSEL-HOLD（2.0.99）：client（第一行）切網路前送 C2S 0x0F；host（第二行）收到後這段時間
                                                                                 丟包、延遲、送達率都不降碼，隨機丟包不計數（解碼過載照常）；擋下的次數在
                                                                                 `[VIPLE-VR-ABR-FAST] 10s` 的 `netSwitchSkips=`
[VIPLE-VR-ABR-FAST] 10s: cuts=… ramps=… target=… cap=… … lastCong=A/B owdStall=N netSwitchSkips=N … recv/send=…kbps[ outage=refK/cleanN/quietMs/progressMs[/restored]] qp=…
                                                                              ← host：VR 快速碼率控制每 10 秒一行。`owdStall`（§ABR-OWD-STALL，2.0.98）＝延遲趨勢判過載、但最近 8 張
                                                                                 已回到基準（Wi-Fi 停頓）而不降的次數；`netSwitchSkips`（2.0.99）見上；`outage=`（2.0.99，只在斷訊
                                                                                 事件進行中）＝要拉回的值／之後的乾淨視窗數／距最後一個斷訊訊號／距 LATCH 幀號最後一次前進（−1＝從沒收過），
                                                                                 拉回要 clean≥2、quiet≥1000、progress≤300。
                                                                                 2026-11-14 起行尾加 `applied=<kbps> enc=<kbps|->`：applied＝已套用的碼率；enc＝編碼器回報實際
                                                                                 在用的目標碼率（NVENC：建立時的值，之後每次 reconfigure 成功更新；-＝編碼器不回報，目前
                                                                                 AVCodec／PyroWave 的 VR 場次都是 -）。兩個對不上＝決定沒有進編碼器
                                                                                 （例外：§VR-RATE-ENC——自動半速期間 enc 是 applied 乘上分頻，見 `[VIPLE-VR-RATE]`）
[VIPLE-VR-ABR-FAST] cut|ramp reason=<r> from=A to=B state=<s> by=<fast|aimd> loss=N staleDrops=N in=<ms>ms src=<src>[ lossPct=x.xx[(est)]]
                                                                              ← host，VR＋`vr_abr_fast`：2026-11-14 起每套用一步只印這一行（不再另印 `[VIPLE-ABR] Bitrate` 與 NvEnc 的
                                                                                 smooth 行）。行首到 `state=` 不變。by=fast＝控制器決定；by=aimd＝舊 AIMD 的斷訊級降碼、斷訊拉回
                                                                                 或 FEC 上限移動。2.0.445 之後 by=aimd 的 reason=：斷訊拉回照印控制器設的 outage-restore…；
                                                                                 舊 AIMD 自己降的是 aimd-outage-loss（VR 斷訊級丟包砍半）／aimd-loss／aimd-rtt；上限移動是 cap；
                                                                                 其餘是 aimd（之前一律印控制器上一次的理由，斷訊級砍半會標成 ramp-clean）。loss／staleDrops／in／src／lossPct 同原本的
                                                                                 Bitrate 行。`vr_abr_fast = disabled` 的 VR 與 2D 仍印 `[VIPLE-ABR] Bitrate`
[VIPLE-LAN-PREF] <name> reachable on the LAN - using it instead of the VPN address
                                                                              ← 2.0.206 起行程剛啟動（目前位址還是空的）時也先探區網：原本第一輪照存檔順序
                                                                                 選到 Tailscale 位址就直接開始串流，在家整場走 VPN 位址（封包縮小、host 不連頭盔熱點）
                                                                              ← client §LAN-PREF（2.0.99）：目前位址是 Tailscale、host 的 /serverinfo 有廣告
                                                                                 `VipleStreamLanAddress`，每 15 秒用 400 ms 的 TCP 連線探一次，通了就改走區網
[VIPLE-VR-REPAIR] nack frame=F block=B have=N/T (data D) attempt=K (…)[ SEND FAILED][ eta=… idle=…]
                                                                              ← client：回報正在等的 FEC block 缺 shard。have＝手上有幾個／這個 block 共幾個；
                                                                                 0/0＝一個封包都沒收到。括號是觸發原因：tail seen（最後一個 shard 到了還不夠）、
                                                                                 idle（3 ms 沒有新封包）、next frame waiting（下一幀到了）、every link passed
                                                                                 （兩條以上在送：每條都送過這個 block 了）、slower link overdue（較慢那條超過
                                                                                 平常的時間差還沒送到）、retry。每場前 12 筆照印，之後每 50 筆一筆。
                                                                                 照 §VR-REPAIR-RTT 的規則送出的行尾多 ` eta=… idle=…`（毫秒；見 5b-5）
[VIPLE-VR-REPAIR] gave up frame=F block=B (wait expired|hold full): nacks=N refunds=N, … ms since the last one (rto … ms), have=N/D, first packet … ms ago, gone=0|1
                                                                              ← client：回報過、還是等不到，放棄這個 block（接著會報 LOSS）。refunds＝鏈路空檔後
                                                                                 退還的回報次數；first packet＝這個 block 第一個封包多久以前到的（−1＝一個都
                                                                                 沒到）；gone＝server 回了「補不了」。自己的節流：每場前 30 筆，之後每 20 筆一筆
[VIPLE-VR-POSE] dev: --vr-synthetic-hmd - the head pose sent to the host is synthetic (…)   ← client（warning）：dev 選項，真的 XR 連線上
                                                                                 頭的姿態改送合成運動（無人配戴的測試用）；tracking sender 的 source 會印
                                                                                 `xr+synthetic-hmd`。2026-10-10 起送的是「取樣時間＋predictNs 那一刻」的合成姿態
                                                                                 （和真的樣本同一個語意）；之前送的是取樣當下的姿態卻帶著 predictNs，host 少外插
                                                                                 這麼多，算繪姿態在合成軌跡上固定落後一個 predictNs（頭盔上約 26 ms）
[VIPLE-VR-POSEERR] dev: pose error and lag are measured against the synthetic head pose (--vr-synthetic-hmd)
                                                                              ← client（warning，2026-10-10）：`--vr-synthetic-hmd` 開著時，`[VIPLE-VR-POSEERR]` 與 CLIENT_TIMING
                                                                                 的 poseLag 兩個欄位改拿「合成軌跡在該幀顯示時刻的頭部姿態」當基準（10 s 行的行尾多
                                                                                 ` ref=synthetic`）。原本比的是頭盔真的姿態——沒有人戴、放著不動，位置誤差一兩公尺、
                                                                                 落後 0 筆，host 的 §VR-PREDICT 整場不動。顯示出去的東西（projection 的姿態、重投影、
                                                                                 LATCH、MTP）不受影響。樣本和基準走的是同一條合成軌跡、同一個時鐘：host 預測得剛好時
                                                                                 量到的落後是 0（host 會照它調 §VR-PREDICT，學到的值留給之後的場次，和配戴的場次一樣）
[VIPLE-VR-POSEERR] dev: --vr-synthetic-hmd without an XrTime conversion (frameloop tracking) - …
                                                                              ← client（warning）：runtime 沒有時間換算擴充，顯示時刻只有估計值，對不準合成軌跡上的時刻：
                                                                                 基準不換，照舊拿頭盔真的姿態比（量不到落後）
[VIPLE-VR-INPUT] dev: --vr-synthetic-menu-at - the left MENU button is pressed N s after tracking starts (toggles the host's SteamVR dashboard)[; on a real XR runtime …]
                                                                              ← client（warning）：dev 選項，追蹤開始後第 N 秒在左手按一下 MENU（150 ms；host 當成
                                                                                 系統鍵）。只是「切換」儀表板，關掉之後的時序和配戴不同，不要用來做直通的驗測。
                                                                                 沒有帶 --vr-synthetic-hands 時行尾會提醒：真的 XR 連線上左手沒被追蹤，host 會忽略這一下
[VIPLE-VR-REPAIR] nack frame=F block=B age=…ms have=N/T (data D) attempt=K round=R[ eta=N] -> resend N pkts|GONE reason=R|nothing to send
                                                                              ← server：收到一則回報與處置。age＝這個 block 第一批送出到現在；GONE reason
                                                                                 1＝太舊（超過三個幀週期；帶 §VR-REPAIR-RTT 旗標的回報是超過 100 ms，
                                                                                 這種回報另印 client 的 eta，毫秒）、2＝補包額度用完、3＝封包倉裡沒有這個 block；
                                                                                 nothing to send＝client 其實已經夠還原，或缺的剛補過還在路上。
                                                                                 「太舊」與「額度用完」另外節流（每場前 30 筆、之後每 20 筆一筆），格式是
                                                                                 `age=…ms attempt=K rounds=R[ wanted=N pkts, budget left M] -> GONE reason=1|2`
[VIPLE-VR-REPAIR] link N sent K/M repair pkts, queued … ms, sending took … ms  ← server：一批補包在這條連線送出的情況（queued＝在補包佇列等了多久；
                                                                                 K < M＝等過頭或送到一半過期，沒送的算進下一行的 late）
[VIPLE-VR-REPAIR] 10s: nack=N rounds=N pkts=N gone=N (expired=N budget=N unknown=N) nothingToSend=N exhausted=N | L1 tx=N late=N queuedMaxMs=… | L2 …[ | rtt=N ageMaxMs=…]
                                                                              ← server：10 秒彙總（有回報才印）。rounds／pkts＝補了幾輪、共幾個封包（每條連線
                                                                                 各送一份只算一次）；exhausted＝同一個 block 補滿 5 輪還缺。
                                                                                 協商了 §VR-REPAIR-RTT 時行尾多：rtt＝帶旗標的回報份數、ageMaxMs＝這 10 秒
                                                                                 年齡最大的一份回報（block 第一批送出到收到回報）
[VIPLE-ABR] ramp held: N shards repaired in M ms (P% of the video packets; src=…)
                                                                              ← server：補包救回來的缺包佔 3% 以上，這一輪不回升位元率（也不降；補得回來的
                                                                                 不算丟包）。每 5 秒最多一行
[VIPLE-VR-LINK] skipping '<if>' (USB network link is not used for multi-link)  ← client：USB 網路 gadget 不當連線
[VIPLE-VR-LINK] pacing: each frame's packets are spread over P% of the stream frame period (vr_pace_spread_pct)  ← server：§VR-PACE 固定開著（session 開始時一行）
[VIPLE-VR-LINK] pacing: auto (vr_pace_spread_pct) - spreads each frame over about 6.5 ms while …            ← server：§VR-PACE-AUTO（預設），session 開始時一行
[VIPLE-VR-LINK] pacing auto: on|off (<原因>) spread=P% of T ms, unrecovered blocks in the last 10 s=N resend requests=N switches=N
                                                                              ← server：自動開關切換的當下。開：只有一條連線、救不回的 block
                                                                                 （FECSTAT 的 failed＋wholeFrame）連續兩個視窗 ≥ 4，而且那兩個視窗的補包請求都不到 20 份；
                                                                                 關：連續 12 個視窗 ≤ 1、補包請求連續兩個視窗 ≥ 20 份（補包真的在用，區網是 50～190 份）、
                                                                                 或出現第二條連線（規則在 src/vr/vr_pace_auto.h）。resend requests＝這 10 秒收到的補包請求份數
                                                                                 （2026-11-14 加；原本只要有一份就關，外地每 10 秒 1～5 份時會來回切換）
[VIPLE-VR-LINK] pacing A/B: on (P%), switching every N s (vr_pace_ab_s)    ← server：§VR-PACE-AB（對照測試用）第一個 10 秒統計之後；
[VIPLE-VR-LINK] pacing A/B: on|off                                          ←   之後每 N 秒切換一次，緊接在 10s 統計那一行之後
[VIPLE-VR-LINK] 10s: trkFirst enet=N | L1 up|down[(probing)][(paused Ns)] tx=N (… Mbps) dropAge=N dropBlock=N dropFull=N paused=N standby=N fault=N err=N
                     sendMaxMs=… audio=N/N mutes=N probes=N starts=N forced=N deliv=P%|- rx ping=N trk=N dup=N bad=N trkFirst=N ctl=N s2c=N/N client rx=N used=N rttMs=… gapMaxMs=N burstMbps=N
                     epoch=N rebinds=N paceGapUs=N paceLate=N paceFrames=N | L2 …
                                                                              ← 每條連線一段。dropAge＝出列時已超過兩個幀週期；dropBlock＝送到一半
                                                                                 期限到了；paused／standby＝暫停期間或 video=primary 時沒送的；
                                                                                 trkFirst＝這條連線先送到的追蹤樣本；client …＝頭盔端在 PING 回報的
                                                                                 收到／被採用封包數、往返時間、最大到達間隔與最近一串封包的到達速率；
                                                                                 probes／starts＝累計送出的探測批數與「量到夠快而開始送影像」的次數；
                                                                                 forced＝沒有任何連線在送影像時，保底在這條連線送出的封包數（累計）；
                                                                                 deliv＝送達率（頭盔在 PING 回報的累計收到數 ÷ server 的累計送出數，約每秒結算；還不知道時印 -）；
                                                                                 ctl＝這條連線先送到的 0x5507（LOSS／LATCH／NACK）則數、s2c＝送出／送不出去的
                                                                                 T_S2C（§VR-LINK-CTRL）。
                                                                                 paceGapUs＝§VR-PACE 最近一幀用的封包間隔（µs，0＝這 10 秒沒有攤開送）；
                                                                                 paceLate＝比排定時刻晚 1 ms 以上才送出的封包數（計時器睡過頭、或上一幀
                                                                                 還沒送完；晚了的會立刻連續送出追上）；paceFrames＝這 10 秒實際攤開送完的幀數
                                                                                 （探測中、退回原本 socket、封包不到 3 個或間隔不到 20 µs 的幀不攤開，不算）。
                                                                                 client 端的同名 10s 行另有每條連線的 lagMs（這條比最先送到的那條平常晚多久，
                                                                                 §VR-LINK-REPAIR 決定回報時機用）與結尾的 ctl tx／drop、s2c rx／dup／bad
[VIPLE-VR-LINK] 10s: …原樣… | dup10s L1 first=N uniq=N late=N solo=N/M[ L2 first=…]
                                                                              ← client（`VrMultiLink.c`，2026-11-14，量測第二份副本的貢獻）：兩條以上的連線才有這一段。
                                                                                 first＝這條送來「第一份」的影像封包數（同一批收進來時是先讀到的那個 socket）；
                                                                                 uniq＝其中，別條在一個幀週期內沒有送到同一個封包的（只靠這一條才到的封包）；
                                                                                 late＝這條送來的那一份比第一份晚超過一個幀週期（對佇列來說等於沒到）；
                                                                                 solo=N/M＝這條最先送到的 M 幀裡，一個幀週期內沒有別條送到同一幀的有 N 幀。「最先」＝先讀到的
                                                                                 那個 socket（同 first）；另一條的核心時戳比較早時算同到，不算 solo。
                                                                                 一個幀週期＝1e6／fps，夾在 4～14 ms；半速時佇列實際等得比較久，uniq／late 會略高估。
                                                                                 近似值：solo 晚 8 幀結算，10 秒邊界上的封包可能算到隔壁那一窗。
                                                                                 解讀：要對照 server 10 秒行的 standby／paused／repaired（只有一條在送時它每幀都是 solo）。
                                                                                 單一無線電上雙送量到的數字不能預測待命後的結果，最後仍要用 `vr_multilink = primary` 同場 A/B
[VIPLE-VR-CLK] 10s: offset=±N rttMin=N src=<enet|quic|none> jitter95=N skew=±P steps=N transport=<enet|quic> ready=<0|1> switches=N outliers=N levelResets=N clockResets=N clamped=N
                                                                              ← server：頭盔時鐘 → host 時鐘的對映（µs）。offset＝2 s 內最小的「到達 − 取樣時刻」再扣 rttMin 的一半；
                                                                                 rttMin＝往返時間來源 10 s 內的最小值。src=enet 時來源是 ENet 的毫秒值：4 ms 以下當 0、8 ms 以上照實、
                                                                                 中間線性接上（§VR-CLK-RTT-CONT；2.1.197 以前的門檻是 8 與 16，因為 Windows 的 ENet 時鐘那時 15.6 ms 才跳一格；
                                                                                 更早是 16 以下一律當 0，基線在 16 上下時 offset 一次跳 8～10 ms）；
                                                                                 steps＝暖機後 offset 一次改超過 5 ms 的次數（每跳一次，頭和手的姿態時刻一起移）；jitter95＝上行抖動的 p95
[VIPLE-VR-CLK] step=±Nus offset=…us suppressed=N session=…                 ← 發生一次跳的當下（每秒最多一行，其餘計入 suppressed）
[VIPLE-VR-LOSS] rx first=… last=… reason=… -> new_wave|absorbed|duplicate|idr (+N suppressed, total=…)   ← duplicate 只在 50 ms 內、RESEND 不算
```

- 一般情況下 `viaQuic` 應該是 0（tracking 走 ENet VR channel）。持續大於 0 代表 client 的 MP-QUIC 判定
  failover、Fix L 把控制訊息轉去 QUIC，要看 client 的 `§Q-FAILOVER-BYPASS`、`marked INACTIVE`。VR
  session 的視訊走 RTP，QUIC 上平常沒有流量；client 每 500 ms 在 QUIC 送 `'P'` 讓路徑保持活躍，
  少了這個就會被判 stall。
- `gap` 是 sampleId 跳號累計，也就是上行丟失的估計；`ooo` 是倒退或重複。
- VR session 的 control 迴圈每 4 ms 醒一次，只有 VR session 如此。
- **M1b 起的 log 衛生**：VR 相關行的 session GUID 只印前 8 hex（`::vr::log_guid`）；寫給 client 的
  `<VipleStreamVRSession>` 仍是完整值。
- `[VIPLE-VR-CAP] qpc-guard: frame timestamp in the future, replaced with now (future=N stale=M)`（warning）／
  `… older than 1s …`（debug）：擷取的 QPC 時間戳不可信時改用 now 並計數，兩類各自每 10 s 最多一行。
  M1b 修正 `qpc_time_difference`（舊版小 10⁴ 倍）後才有意義；桌面 session 正常情況下不會出現 warning。
- `[VIPLE-VR-CAP] init_device: no adapter selected`：`display_base_t::init_device` 收到空 adapter（DDA／WGC 不會走到）。
- **M1b V3（VR 擷取，`display_vr_t`）**：
  - `[VIPLE-VR-CAP] init adapter=<desc> luid=<match|n/a> size=<W>x<H>@<hz> mode=<probe|live>`：建立時一次。選卡（K22）只收非軟體、VendorId≠0x1414、能建 FL 11_0、而且 `D3DKMT` ADAPTERTYPE 不是間接顯示（IddCx，例：MTT VDD 會在 DXGI 裡冒充成同名實體卡）的 adapter；`adapter_name` 有設時只留符合的。多張候選改依 `vr_adapter_rank.h`（§VR-ADAPTER-RANK）自動挑選，不再因多卡而 fail closed（僅 0 張可用硬體卡或 `adapter_name` 無符合卡時回 `VR_DISABLED`）。
  - `[VIPLE-VR-CAP] opened gen=<n> ring=<W>x<H> released=<k>` / `first frame gen=<n> …` / `frame source gen=<n> is on a different adapter; reinit` / `ring … != display …; reinit` / `open gen=<n> failed: <open-texture[i]|open-shared-fence|open-consumed-fence>`。driver generation 換了只重開 ring，不重建 encoder。`released`（§VR-RING-RELEASE，2.0.0）＝開 ring 時直接交還 driver、沒複製的幀數：同一個 generation 換消費者（例：VR 斷線後 `/resume`），上一個消費者停掉後 driver 發布的最後幾幀（最多 3 個 slot）不論是否過期都放回；舊版用 read_latest() 排空，停過 1 s 以上那一筆會被 §B.8 時間窗判不合格而不交還，driver 沒有 slot 可用、只剩 10 fps 重送幀。
  - `[VIPLE-VR-CAP] 10s: gen= copied= skipped= fenceTimeout= invalid= stale= black= released= evtToPush p50/p95 presentToPush p50/p95 echoAge p50/p95`：健康時 invalid／stale／fenceTimeout 為 0，`released` 只在換消費者或等幀逾時 100 ms 時才可能非 0（交還曾被判不合格、沒複製的幀）。`echoAge`（V6 起）＝echo 樣本發布到 tracking ring → app Present，涵蓋延遲預算第 3＋4＋5 項，只算 ECHO_MATCHED 的幀（S3-09 用）。`black` 只在 driver 回報 HMD_PRESENTING 前（10 fps 黑幀）。
    - **evtToPush 的健康門檻是有條件的**（2026-10-09 更正）：p95 ≤ 1.5 ms 只在**沒有遊戲負載**時成立（V3 host 實測 0.33 ms）；SteamVR 儀表板開著（第 0 層是合成器自己的貼圖）時也會隨遊戲負載升高（每眼 4328 時 p50 1.4／p95 3.1 ms）。遊戲貼圖直接當第 0 層（直通）時，driver 的合成排在遊戲這一幀的 GPU 工作之後，等 fence 就是在等遊戲算完：**直通加上有負載的遊戲，p50 2～3 ms 是正常的**（2026-10-09 那一場事件前 20 個視窗 p50 1.70～2.44、p95 2.07～2.72 ms），而且跟著遊戲每一幀的 GPU 負載走（2026-10-10：解析度倍率 300%、遊戲仍是每秒 120 幀時 p50 5.8 ms）。沒有人配戴的場次（模擬頭盔、Monado、頭盔放著）host 的儀表板多半整場開著，走不到直通。要量和配戴相同的直通，場次前在 `<host>` 的 `steamvr.vrsettings` 加 `dashboard.enableDashboard=false`、結束後還原（`steam_frame_client.md`「無人驗測和實際遊玩不一樣的地方」）；不要用 `--vr-synthetic-menu-at`——它只是切換，關掉之後是另一種時序（evtToPush 約 0.2 ms、echoAge 多一格），量到的不是這裡說的 2～3 ms。
    - **§VR-FENCE-LATE（2026-10-09）起行尾多的欄位**（前面的欄位名稱、順序、格式都沒有動；開關開或關都會印）：`late=<n> fenceWait p50=<ms>ms p95=<ms>ms max=<ms>ms teardownReq=<n> overload=<0|1> budgetMs=<n> presentToFence p50=<ms>ms p95=<ms>ms max=<ms>ms overPeriod=<n>`。`late`＝第一段等待逾時、之後在等待預算內到值而照樣複製的張數（已含在 `copied` 裡；`vr_capture_late = disabled` 時恆為 0）；`fenceWait`＝複製成功的每一張從被叫醒到 CPU 端確認 fence 到值的時間（含準時的）；`presentToFence`＝同一批影像從 driver 的 Present 時刻（descriptor 的 `present_qpc`）到 fence 到值的時間；`overPeriod`＝複製成功的張數裡 `fenceWait` 達到一個顯示週期的（已含在 `copied` 裡）；`teardownReq`＝擷取迴圈這 10 秒要求拆線幾次（下面 `teardown request` 的各種 why 合計；descriptor 連續不合格那一種是 reader 自己拆的，不算在這裡）；`overload`＝發布給 LATCH／PREDICT 看的過載旗標；`budgetMs`＝目前的等待預算（3 個發布間隔，夾在 3 個顯示週期與 `vr_capture_late_max_ms` 之間；開關關著印 0）。開關開著時 `fenceTimeout` 只算「等到預算用完而放棄」的張數。健康時（Present 之後的 fence 等待短於第一段等待）late／teardownReq／overload／overPeriod 都是 0。fence 等待超過第一段等待（120 Hz 是 5 ms）時 late 就不是 0，即使遊戲仍然跑滿更新率（2026-10-10 實測解析度倍率 300%：copied 1200、late 600～1010）；重到掉出更新率時 late 接近 copied、copied 跟著遊戲實際的幀率走，這是預期的（變慢但不斷）。
    - **第一段等待的界線不是剛好 `firstWaitMs`**：等待以 1 ms 為單位醒來、醒來先看有沒有到值再看期限，實際落在 `firstWaitMs` 到 `firstWaitMs`＋約 1.8 ms 之間（舊規則 74 次第一次逾時的 `waitedMs` 是 5.0～6.8 ms），`fenceWait` 另外含讀 descriptor 的時間；所以準時（不算 `late`）的影像 `fenceWait` 可以略大於 `firstWaitMs`。
    - **這幾個數字怎麼讀**：「發布後實際晚多久」看 `presentToFence`（`presentToPush` 是它再加約 0.1～0.3 ms 的複製；編碼端回堵、影像池滿的時候還會多出等影像池的時間）。`fenceWait` 只在晚到不超過一個發布間隔時才等於它：晚到超過一個發布間隔時 server 還在等上一張，下一張被取用的時刻就是上一張做完的時刻，`fenceWait` 會貼在發布間隔上（模型：發布間隔 10.4 ms，發布後晚 12 ms 與晚 20 ms，`fenceWait` p50 都是 10.4 ms）——**`fenceWait` 接近發布間隔表示已經飽和，不代表只晚那麼多**。有沒有跳過已完成的影像看 `skipped` 與 driver 的 `noslot`。`budgetMs` 用的發布間隔是以實際發布的張數算的：server 佔著 slot 等、driver 走 `noslot` 時，間隔會被 server 自己拉長（模型裡晚 40 ms 時是 50 幾而不是 31），fence 完全不動時頂到上限，它不等於 3 個遊戲幀。要評估 `vr_capture_late_max_ms` 的預設或取用順序，以 `presentToFence` 為準。（`overPeriod`＋`fenceTimeout`）÷（`copied`＋`fenceTimeout`）是「過載的條件收窄成等超過一個顯示週期才算」時會看到的比例（見下面 `overload` 的已知限制）。
    - **§VR-CADENCE（2026-10-10）起行尾再多的欄位**（前面的欄位一個字都沒有動；兩個開關怎麼設都會印）：`ovlMode=<late|cadence> cadence=<unknown|locked|slip|unsure> slips10=<n> abandonOvl=<0|1> latchHold=<0|1> predictHold=<0|1> cadHold=<0|1>`。印的都是**已發布**的值：`ovlMode`＝`vr_capture_overload`；`cadence`＝已發布的快照裡擷取端用的 Present 節拍（bridge 回報的狀態；確定的值在報告中斷後沿用 2 s，所以和 `[VIPLE-VR-DRV] timing 10s` 的 `cadence` 可能差那 2 s；快照每秒發布一次，旗標沒有跟著變的時候最多再慢 1 s。和下面 `cadence` 行的限速無關：那一行來不及印的時候，這裡已經是新的值）；`slips10`＝最近一次讀到的摘要的「最近 10 s 滑動數」（含卡頓後 3 s 內的，封頂 32）；`abandonOvl`＝放棄的影像 ≥ 30% 的旗標（和 `overload` 同一套 30%／5%／2 s 的規則，只算放棄的）；`latchHold`／`predictHold`＝發布給 stream.cpp 的兩個決定（LATCH 走不走 hold、§VR-PREDICT 取不取樣）；`cadHold`＝`cadence` 模式會怎麼決定 LATCH；`overload`（前面既有的欄位）仍是晚到的旗標。**怎麼讀**：預設（`ovlMode=late`）下 `latchHold`、`predictHold` 永遠等於同一行的 `overload`，`cadHold` 只是影子——拿它和 `latchHold` 對照就是「開了 `cadence` 會差在哪」（跑滿更新率、每一張都晚的遊戲是 `overload=1 latchHold=1 cadHold=0`）。`ovlMode=cadence` 時 `cadHold` 等於 `latchHold`，那種遊戲是 `overload=1 latchHold=0 predictHold=1`。`vr_capture_late = disabled`，或目前發布的是預設快照（沒有 frame source、generation 還沒開起來）時，新欄位是 `cadence=unknown slips10=0 abandonOvl=0 latchHold=0 predictHold=0 cadHold=0`。
  - `[VIPLE-VR-CAP] capture late=<on|off> firstWaitMs=<ms> maxWaitMs=<ms> backoffStep=<k> overloadMode=<late|cadence>`（§VR-FENCE-LATE）：每次進擷取迴圈印一行實際生效的設定（每個 display 物件一次，`capture_e::reinit` 重建之後也會再印）：開關、第一段等待（`fence_wait_ms`）、`vr_capture_late_max_ms`、接手的退避階梯（0＝從頭開始）。行尾的 `overloadMode`（§VR-CADENCE，2026-10-10）＝`vr_capture_overload` 的設定值；只在 `late=on` 時有作用。
  - `[VIPLE-VR-CAP] first fence timeout gen=<n> frame=<frame_id> expected=<descriptor 的 fence 值> completed=<當下的完成值> waitedMs=<ms> mode=<legacy|late>[ result=error]`（§VR-FENCE-LATE）：每個 generation 第一次第一段等待（`fence_wait_ms`，120 Hz 是 5 ms）逾時時印一次（數字是逾時當下的；這一行等那一張處理完、slot 交還之後才印）。`mode=late`＝之後會繼續等（`vr_capture_late = enabled`）；`legacy`＝這一張直接丟。`expected − completed` 是那一刻還有幾張沒做完。行尾多了 `result=error` 表示不是逾時，而是 CPU 端的 fence waiter 本身出錯（建不出 event）：那時沒有真的等、也沒有讀完成值（`completed=0` 沒有意義），這一張照逾時處理、不會繼續等。
  - `[VIPLE-VR-CAP] teardown request gen=<n> why=<legacy-1s|stall|starve|device-lost> expected=… completed=… sinceAdvanceMs=… sinceCopyMs=… published=… copied=… nextAllowedMs=…`（warning，§VR-FENCE-LATE）：擷取端每次要求拆線印一行（緊接著會有 `[VIPLE-VR-IPC] teardown gen=<n> reason=requested bye=4`，device-lost 是 `bye=5`）。`why`：`legacy-1s`＝舊規則（開關關著：連續逾時、距第一次逾時滿 1 s）；`stall`＝完成值連續 3 s 沒有增加（從沒前進的第一張起算，之後中間有沒有影像的空檔也照算）；`starve`＝連續沒有一張複製成功、累計滿 5 s（完成值在動但追不上 descriptor 寫的值；只累計有影像在來的時間——相鄰兩張之間最多算 0.5 s，沒有影像的空檔不算）；這兩種都要連續失敗的期間 driver 發布了 ≥ 30 張（第一張之前發布的不算）。`device-lost`＝完成值讀到 UINT64_MAX 而自己的 device 沒事。`sinceAdvanceMs`＝完成值上一次前進（讀到的值創新高，或有一張複製成功）到現在；`sinceCopyMs`＝上一次複製成功到現在（牆上時間，含沒有影像的空檔，所以 `why=starve` 時可能遠大於 5000）；這個 generation 還沒有過就從開 ring 算起。`published`／`copied`＝這個 generation 累計發布（依 frame_id 的差，含被 latest-wins 跳過的）／複製成功的張數；`nextAllowedMs`＝下一次最早多久以後才會再拆（5000／15000／30000；legacy-1s 與 device-lost 沒有退避，印 0）。**分辨「晚到」與「不動」**：`sinceAdvanceMs` 很小而 `sinceCopyMs` 很大＝fence 一直在前進、只是每一張都比等待上限晚（2026-10-09 的事故，開關開著就不會拆）；兩個都大＝fence 真的不動。
  - `[VIPLE-VR-CAP] teardown deferred gen=<n> why=<stall|starve> allowedInMs=<ms> backoffStep=<k>`：卡死／餓死的判定成立，但距上一次拆線還在退避期內（每個 generation 只印一次；時間到了才印上面的 `teardown request`）。退避期內每一張都放棄、沒有影像可交，擷取迴圈仍然每 100 ms 讓擷取執行緒檢查一次停止，session 可以照常結束。`[VIPLE-VR-CAP] teardown backoff reset gen=<n> (10 s healthy)`：拆過線之後連續 10 s 健康，退避的階梯歸零。健康＝每秒複製成功的張數 ≥ 發布張數的一半，以對齊整秒的一秒格逐格判、開頭不滿一秒的那一格不算，所以實際是 10～11 s；這一行可能緊接在一張放棄的影像之後（一半放棄、一半複製的串流也算健康）。階梯另外在行程裡留一份備份，跨得過 display 的重建與 60 s 內接著開的下一場；隔更久的下一場從頭開始（看 `capture late=` 那一行的 `backoffStep`）。
  - `[VIPLE-VR-CAP] overload <on|off> gen=<n> latePermille=<‰> fps=<n> budgetMs=<n> waitMaxMs=<ms> why=<late-frames|recovered|no-frame-source|new-generation|capture-exit>`（§VR-FENCE-LATE，只有 `vr_capture_late = enabled` 會出現）：過載旗標變化各一行。`on`＝連續看滿 1 s 的影像後（generation 剛開、或視窗空了——整整 1 s 沒有影像——之後都要重新看滿），最近 1 s「晚到＋放棄」≥ 被取用張數的 30%（而且至少 3 張）；`off`＝降到 5% 以下持續 2 s（`recovered`），或 frame source 沒了、換 generation（新的還沒開起來也算）、離開擷取迴圈。`latePermille`／`fps`＝最近 1 s 晚到＋放棄的千分比與推給編碼器的張數（視窗實際涵蓋 0.9～1.0 s，`fps` 會比真正的每秒張數少最多約一成；要精確的張數看 10 s 行的 `copied`）；`waitMaxMs`＝最近 1 s 單張等 fence 最久多久。**旗標設著的期間**（預設的 `vr_capture_overload = late`；`cadence` 見下面），server 不把 LATCH 樣本餵給頻率鎖（見下方 `[VIPLE-VR-LATCH] 10s` 的 `overloadHeld`），§VR-PREDICT 也不取樣（那段時間沒有 `[VIPLE-VR-PREDICT] 10s` 行、也不會更新下一場的起始值）。**已知的限制**：「晚到」的定義是第一段等待逾時（120 Hz 是 5 ms）。一幀的 GPU 時間穩定落在第一段等待與一個顯示週期之間、仍然跑滿更新率的遊戲，每一張都算晚到，旗標會在開場約 1 s 後設起來、整場不清——LATCH 與 §VR-PREDICT 整場不追蹤（那種遊戲的樣本其實可用；LATCH 那時只照已經學到的時鐘差走）。看得出來的樣子：`late` 佔 `copied` 的五成以上、`overPeriod` 接近 0、`copied` 仍然跟著更新率（120 Hz 是每 10 秒約 1200）、`overload=1`。2026-10-10 量到了（解析度倍率 300%：每秒 120 幀、每 10 秒 1200 張裡 600～1010 張算晚到、`overPeriod` 0～1、`overload=1`）。**§VR-CADENCE（2026-10-10）**：這個旗標本身的定義沒有改；`vr_capture_overload = cadence` 收窄了 LATCH 的條件（預設仍是 `late`，也就是上面說的行為）——LATCH 只在合成器的 Present 鎖不住虛擬 vsync（`cadence=slip`）或放棄的影像 ≥ 30%（`abandonOvl=1`）時不追；§VR-PREDICT 仍看這個旗標，另外加上 `slip`（它要的是絕對延遲穩定，每一張都晚的時候送出時刻是差一格的雙峰）。三個詞不要混：`overload`＝晚到（這個旗標，下文稱 late 旗標）；`cadence=slip`＝Present 鎖不住虛擬 vsync（看 driver 回報的「每次 Present 跨了幾個虛擬 vsync 格」）；`cadence=unsure`／`unknown`＝說不準，一律照 late 旗標。門檻還沒有逐幀的實測，`cadence` 還沒驗過配戴，預設仍是 `late`（見 `steam_frame_client.md`「已知的限制」）。
  - `[VIPLE-VR-CAP] cadence <unknown|locked|slip|unsure> gen=<n> why=<none|marginal|heavy|recovering|recent|fraction|suspect|proving|no-report|no-frame-source|new-generation|capture-exit> div=<d> slips10=<n> applied=<0|1>[ skipped=<n>]`（§VR-CADENCE，只有 `vr_capture_late = enabled` 會出現）：擷取端用的 Present 節拍狀態變化各一行。狀態：`locked`＝確定鎖得住（每 `div` 格一次 Present，而且已經連續觀察滿 10 s）；`slip`＝確定鎖不住；`unsure`＝有紀錄但下不了結論；`unknown`＝沒有報告。`why`：`slip` 的原因是 `marginal`（10 s 內有 4 個不屬於卡頓的滑動；之後 12 s 沒有才清。很快就結束的短過載也是這一種——120 Hz 下湊不滿 24 個滑動、大約不到 1.7 s 的——所以每一次都要 12 s 才清，不是 3 s）、`heavy`（3 s 內的滑動達格數的 1/15：120 Hz 24 個、90 Hz 18 個、60 Hz 12 個）、`recovering`（重度剛結束，3 s 沒有滑動就清）；`unsure` 的原因是 `recent`（最近 12 s 內有「卡頓後 3 s 內的滑動」——分不出是卡頓的餘波還是被卡頓蓋住的持續滑動）、`fraction`（穩定在更新率的整數分之一，但 driver 回報的節流值 nFramesToThrottle 解釋不了：連續 24 張都跨同樣的格數而節流值對不上；或是已經採用的節拍（`div` ≥ 2）之後累計 24 張節流值對不上——SteamVR 不再節流，而遊戲剛好還留在那個速度附近自由跑）、`suspect`（timing 紀錄裡有不可能的值，另見 `[VIPLE-VR-DRV] cadence input suspect`）、`proving`（連續觀察還不滿 10 s：連線剛開起來，或紀錄中斷超過 2 s、連續 12 筆沒有輸出目標而從頭來過之後）；`no-report`＝沒有夠新的摘要（bridge 超過 1 s 沒更新，或確定的狀態在報告中斷後沿用的 2 s 過了；這時 `div`／`slips10` 印 0）；`no-frame-source`／`new-generation`／`capture-exit`＝快照被清成預設的原因。卡頓＝一次 Present 比節拍多跨至少 2 格、而且至少多 16 ms；多跨 1 格是滑動。`div`＝目前的節拍（每幾格一次 Present；SteamVR 把遊戲固定在半速而且紀錄裡的節流值對得上時是 2）、`slips10`＝最近 10 s 的滑動數（封頂 32）。`applied`＝這個狀態有沒有拿來做決定：1＝`vr_capture_overload = cadence`，0＝只是影子（決定仍照 late 旗標）。同一秒內最多一行：來不及印的，下一次發布時狀態仍和上一行印的不同才補印（只是晚印）。行尾的 `skipped=<n>`（不是 0 才印）＝上一行之後還有幾次狀態變化完全沒有印出來——例如同一秒內 locked → unsure → slip，印出來的是 `cadence slip … skipped=1`；變了又變回上一行印的狀態時沒有東西可印，那兩次算在之後的下一行。清除的那一行（`why` 是後三種）與它之後的第一行不受限速，沒印出來的變化也不帶到下一個 generation。這一行只看得到快照發布當下的狀態：旗標沒有跟著變的時候最多比實際的變化晚 1 s（快照每秒發布一次），兩次發布之間變了又變回來的看不到。連線開起來的頭 10 s 是 `unsure why=proving`；遊戲載入的卡頓與之後 12 s 內多半是 `unsure why=recent`。
  - `[VIPLE-VR-CAP] hold latch=<0|1> predict=<0|1> gen=<n> cadence=<unknown|locked|slip|unsure> overload=<0|1> abandonOvl=<0|1> why=<update|no-frame-source|new-generation|capture-exit>[ skipped=<n>]`（§VR-CADENCE，只有 `vr_capture_overload = cadence` 會出現）：發布給 stream.cpp 的兩個決定（`latch`＝LATCH 走 hold、`predict`＝§VR-PREDICT 不取樣）變了就一行，附上當下決定它們的三個量。`late` 模式下兩者就是 `overload on／off`，不另外印。和 `cadence` 行一樣同一秒內最多一行、同樣的 `skipped`（上一行之後還有幾次變化完全沒有印出來）：決定本身是一變就發布的，被限速的只有這一行——要看每 10 秒實際擋了幾則 LATCH，看 `[VIPLE-VR-LATCH] 10s` 的 `overloadHeld`。`skipped` 常常不是 0 表示決定來回得很快（例如節拍在 `locked` 與 `unsure why=fraction` 之間換，而每一張都晚到）。怎麼來的：`cadence=slip` → 兩個都是 1；`cadence=locked` → `latch`＝`abandonOvl`、`predict`＝`overload`；`unsure`／`unknown` → 兩個都等於 `overload`。所以 `latch=1` 時 `predict` 一定是 1。跑滿更新率、每一張都晚的遊戲，節拍被判定鎖住之後是 `hold latch=0 predict=1 … cadence=locked overload=1`。`why=update` 以外的三種是快照被清成預設（`latch=0 predict=0`）。
  - **§VR-RUNTIME-HEALTH（2026-12-20，runtime 路徑：一卡一眼、Linux 全部、Windows 的 runtime 單卡；`display_linux_vr.cpp`）**：以前這條路徑不發布擷取健康，
    過載時照樣拿姿態落後去調追蹤的提前量。量的是每張影像「送出擷取複製 → GPU 做完」，兩眼取較慢的一眼；門檻是**比這一場最近約 2 秒的平均**晚了超過 `marginMs`
    （不是上面的固定 5 ms：這條路徑的常態就是 5 ms 上下，穩定的延遲不算過載）。
    - `[VIPLE-VR-CAP] runtime health: late=<on|off> fps=<n> marginMs=<2–6> over the recent average overloadMode=<late|cadence>`：每次進擷取迴圈一行。`late=off`（`vr_capture_late = disabled`）＝只記數，旗標恆為 0。這條路徑沒有 Present 節拍，`cadence` 時也照晚到的旗標。
    - `[VIPLE-VR-CAP] runtime 10s: path=<single|pair|sbs|mono|hold|pattern> images=<n> late=<n> lost=<n> noTime=<n> waitMs avg/max=<a>/<b> baseMs=<ms> slowerEye L/R=<n>/<n> latePermille=<‰> overload=<0|1> latchHold=<0|1> predictHold=<0|1> offGrid=<n>/<n> fg=<game|steam|shell|self|other|none>`：每 10 秒一行（有影像才印）。`fg`（2.1.83，§VR-ARRIVAL-JITTER 的診斷）＝主機桌面的前景視窗屬於哪一類，只記分類不記程式名稱（`game`＝執行檔在 Steam 收藏庫的 `steamapps\common` 底下；Linux 恆為 `none`）。`offGrid`＝沒趕上虛擬 vsync 格線的影像／有資料的影像（§VR-LATCH-ONTIME）。`lost`＝等不到另一隻眼而退回的；`noTime`＝擷取端沒給時間、當成準時的（佔多數＝這一場等於沒有在判）；`slowerEye`＝哪一張卡拖慢的張數。**一般場次 `overload` 應該幾乎都是 0**，整場是 1 就是門檻不對。
    - `[VIPLE-VR-CAP] overload <on|off> path=runtime/<…> latePermille=<‰> fps=<n> abandonOvl=<0|1> baseMs=<ms> waitMaxMs=<ms> why=<late-frames|recovered|no-frame-source|new-generation|capture-exit>`：旗標變化各一行。設著的期間 §VR-PREDICT 的 `[VIPLE-VR-PREDICT] runtime 10s` 行尾是 `hold=1`、提前量不動。
  - `[VIPLE-VR-CAP] gpu-priority=high|realtime (was realtime|high)[ vr_gpu_priority=realtime] auto=<…> path=<steamvr|runtime|runtime-dual|clip>[ set-failed]`：
    每次進擷取迴圈一行，擷取期間行程的 GPU 優先權（2.1.197 起 runtime 路徑也有，Windows 才有）。括號裡是擷取結束後還原的值；
    硬體加速 GPU 排程開著而且 `nvenc_realtime_hags` 關著時兩個都是 high。`vr_gpu_priority = high` 時恆為 high、沒有中間那一段。
    `auto`（§VR-GPU-PRIO-AUTO，規格 `docs/specs/vr_gpu_priority_auto.md`）：`off`＝不自動（設成 high、不能用 realtime、不是 NVIDIA、
    網路測試的片段）；`watch`＝從 realtime 開始觀察；`high-last-session`＝這個行程之前的場次確認過 high 有好轉、影像大小與幀率也一樣，直接從 high 開始；
    `off-last-session`＝之前的場次降了反而慢或沒有好轉，整場 realtime；`resumed`＝同一場重新進擷取迴圈，接著算。
  - `[VIPLE-VR-CAP] gpu-priority auto: realtime -> high why=stalls game=<n>% stalls=<次數>/<秒數>s lane=<convert-L|convert-R|encode> max=<ms>ms usual=<ms>ms send p50/p95=<a>/<b>ms[ set-failed]`：
    那一條平常只要 `usual`（中位數），最近這幾秒卻停了幾次超過 4 ms 的，降成 high。`game`＝遊戲的 GPU 時間佔一個更新週期多少，
    超過 80% 就不降（high 要跟遊戲排隊）。`send`＝降之前「影像可用 → 第一個封包」的時間
    （不含遊戲自己的繪圖時間，所以比 `presentToFirstPkt` 短；SteamVR 路徑的 `lane` 恆為 `encode`，轉色停住算在 NVENC 呼叫裡）。
  - `[VIPLE-VR-CAP] gpu-priority auto: high -> realtime why=<slower|no-gain> game=<n>% stalls=… send p50/p95=<a>/<b>ms before=<a>/<b>ms; staying realtime[ set-failed]`：
    `slower`＝連續兩個 10 秒視窗的 p50 比 `before` 多 2 ms 以上或 p95 多 4 ms 以上；`no-gain`＝降了照樣停。這一場不再換，之後的場次也不再試；
    但 `slower` 而且 `game` 超過 80% 的只算這一場，下一場重新觀察。
  - `[VIPLE-VR-CAP] gpu-priority auto: high kept why=confirmed game=<n>% stalls=… send p50/p95=… before=…; later sessions start high`：
    降了約兩分鐘停頓不見了、送出沒有變慢。一場最多一行。
  - `[VIPLE-VR-GPU-STATE] uptime=<小時> nvlddmkm=<筆> last=<分鐘前|none> ids=<前三種 EventID|none>[ query-failed]`（§VR-GPU-STATE，Windows，2.1.199 起）：
    判定反覆停頓、要把 GPU 優先權從 realtime 降成 high 的那一刻，在背景查一次、每場最多一次，不卡擷取或編碼執行緒。`uptime`＝開機幾小時（一位小數）；
    `nvlddmkm`＝開機以來系統事件記錄裡 `nvlddmkm` 提供者或 `Display` 4101 的筆數（最多看 200 筆、2 秒，超過只算看到的）；
    `last`＝其中最後一筆距今幾分鐘（沒有＝`none`）；`ids`＝出現次數最多的前三種 EventID（由多到少，沒有＝`none`）。不印任何事件內文；
    `query-failed`＝wevtapi 載不到或查詢失敗（筆數與 ID 記 0／`none`，不建議重開機）。
  - `[VIPLE-VR-GPU-STATE] hint: recurring stalls lowered the GPU priority to high after graphics driver errors since boot; restarting the host usually fixes this state`（warning）：
    上面查詢成功、開機以來有驅動錯誤、最後一筆在 24 小時內（`k_reboot_hint_max_age_min`），而且這一場確實因停頓降級（套用成功）才印；建議使用者重新啟動主機。
    目前只寫 host log：client 的 NOTICE 需要新增代碼（協定）並改 client，托盤／網頁也沒有免改檔案的通用通知介面。
  - 桌面擷取的初始化在 VR 擷取期間只登記它要的值，那一行會是 `Using <high|realtime> GPU priority after the running VR capture ends`。
  - `[VIPLE-GPU] adapter=<n> name="<顯示卡名稱>" hags=<enabled|disabled|unknown>`（§REVIEW-1224 P4v-2，2.1.197 起，Windows）：每張實體顯示卡一行，
    一個行程只印一次（虛擬顯示卡不算）。硬體加速 GPU 排程是每張卡各自一個開關；雙顯卡看停頓或 `gpu-priority` 時要看第二張是不是也開著。
    桌面擷取用的那張另有 `Active GPU has HAGS <enabled|disabled|unknown>`，每次開擷取都印。`unknown`＝驅動或系統不回答，當成關著。
  - `[VIPLE-VR-CAP] capture ctx mixed sources; using newest (source=…)`：前一個桌面擷取執行緒還沒結束就接上 VR ctx，強制重建成 display_vr_t。`sync capture path does not support captureSource=1`＝防呆（Windows 走不到）。
  - `[VIPLE-VR-ENC] desktop probe state saved|restored (source=…)`：VR 探測（`vr_probe_scope`）前後保存／還原桌面探測結果，`/serverinfo` 前後必須逐字相同（selftest T1b）；`probe shape codec=… <W>x<H>@<hz> ir=<n>` 與 `intra refresh: …` 是 VR 形狀的探測結果。
  - `[VIPLE-VR-TX] 10s: frames=… presentToFirstPkt p50/p95 transport=rtp`：VR session 的 Present→首封包（§8.3 量測點）。
  - `[VIPLE-VR-SESSION] rtsp override field=<f> client=<v> negotiated=<v>`：pcvr 模式以協商值覆寫 client 帶來的 HDR／解析度／fps／slices／numRefFrames（V5 才會出現；numRefFrames 只在協商啟用 RFI 的場次覆寫成 0）。
  - selftest：`T1.init|probe|vr-intra-refresh|restore …`、`T1b.serverinfo result=PASS identical bytes=N`（`T1b.launch-exits` 到 V5 才跑）、`T2.live … consumption= evtToPushMs p50/p95/max`（門檻 ≥ 99%、p95 ≤ 1.5 ms）。

### 5b-1. 機密與權限（M1b 起，Windows server）

- `config: 'relay_psk' = <redacted len=N>`：`config::is_secret_key()` 為真的鍵（`relay_psk`、`relay_url`、2.1.196 起加上值是指令列的 `global_prep_cmd`、`vr_launch_hooks`、結尾
  `_psk`／`_password`／`_secret`／`_token`／`_key`）在 config dump 一律遮蔽；兩個輸出點（`apply_config` 與
  `main.cpp` 重印）都遮。
- 指令的寫法（§REVIEW-1224，2.1.196 起）：`Executing: […]`、`Executing Do Cmd: […]`、`Executing Undo Cmd: […]`、`Spawning […]`、
  `Couldn't run […]`、`… running with PID <pid>`、`Resolved user-provided command '…' to '…'` 只留程式名稱與其餘長度，例如
  `[curl.exe +84 chars]`；網址只留協定（`[steam://... +20 chars]`），認不出檔名的印 `<command>`。完整指令列與工作目錄在 debug 等級的同名行
  （`… [<完整指令>] in [<目錄>]`、`PID <pid> command [<完整指令>]`）。格式在 `src/loggable_command.h`。
- 匿名 log 的第二道遮罩（`src/logdrop_credential_mask.h`，§REVIEW-1224，2.1.196 起）：`password=`／`secret=`／`api_key=`、`--password …`、
  `Authorization:`、`Bearer …`、超過 12 個字元的 `token=`（我們自己印的前 8 碼留著）換成 `<redacted>`；網址的 `使用者:密碼@` 換成
  `<redacted>@`、`?` 之後換成 `<query>`；`account=`、`persona=` 與 `owner=` 一樣換成 `<name>`。
- `[steam-switch] task=<編號> …`（切換 Steam 帳號，Windows 主機；§REVIEW-1224，2.1.196 起）：不印登入帳號、暱稱與 SteamID，只有工作編號、
  `state=…` 與目前登入的是不是目標帳號（`active account: none|another account`、`SUCCESS signed in to the target account`）。
  client 的 `[H.4] switch start` 也不再帶帳號。
- `Saving an application; the list has <n> entries`：網頁介面儲存一個應用程式（原本印整份清單）。
- `config: … vr_launch_hooks: entry <n> <原因>`：那一項寫錯被略過；只說第幾項，不印內容。
- `[RELAY] Target: wss://<host#xxxxxxxx>:443`：relay 連線 log 不印 host 原文，改印 SHA-256 前 8 hex。
- `[VIPLE-SEC] config-acl tightened files=N skipped=M`：server（SYSTEM）啟動時把 `config\` 頂層的
  `sunshine.conf`、conf 備份、`sunshine*.log*`、`viplestream-svc.log`、`sunshine-cli.log`、`sunshine_state.json`
  、`browser_otp.json`、`browser_tls.json` 與 `credentials\` 底下的檔案設成 protected DACL `O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)`（一般使用者不可讀）；
  目錄本身的 DACL 不動。`[VIPLE-SEC] webui-port publish failed step=… err=…`：`config\webui_port`（給
  `--shortcut` 用的非機密 port 號）寫入失敗。
- CLI 模式（`--version`、`--creds`、`--vr-selftest` 等任何 `--<command>`）的 log 寫到同目錄的 `sunshine-cli.log`，
  **不再截斷** service 使用中的 `sunshine.log`。service 自己的 stdout log 由 `%SystemRoot%\Temp\viplestream.log`
  搬到 `<install>\config\viplestream-svc.log`（protected DACL）。

---

### 5b-2. VR IPC 與 selftest（M1b V2 起，Windows server）

```
[VIPLE-VR-IPC] pipe ready session=<N> dacl=system-only                    ← service 啟動；使用者 ACE 另外補
[VIPLE-VR-IPC] user-ace set sid=*<RID>                                    ← 只印 RID，不印完整 SID
[VIPLE-VR-IPC] user-ace reapplied | user-ace reapply failed               ← 核對時發現 pipe 少了使用者 ACE
[VIPLE-VR-IPC] handshake gen=<G> driver=<ver> abi=<N> vrserver-pid=<pid> iface=IVRDriverDirectModeComponent_009 ring=<W>x<H> luid=set identity=<身分> caps=0x…
[VIPLE-VR-BUILDID] mismatch server=<id> driver=<id|unreported> - restart SteamVR or restage the driver
[VIPLE-VR-IPC] rejected reason=<原因> …                                    ← 映像路徑經 loggable_path 過濾（空白、`=`、`[` 會變成 `?`）
[VIPLE-VR-IPC] host image set before handshake image=<路徑>                ← §VR-IPC-1126：開 pipe 或驗證前補上還沒填的宿主路徑
[VIPLE-VR-IPC] driver-heartbeat grace gen=<G> hbAgeMs=<ms> waitedMs=<ms> capMs=15000
[VIPLE-VR-IPC] driver-hung gen=<G> heartbeat=<stale|none> hbAgeMs=<ms|none> waitedMs=<ms>
[VIPLE-VR-ADMIN] pipe ready
[VIPLE-VR-ADMIN] selftest accepted run=<UTC 時間戳> (detached; …)
[VIPLE-VR-ADMIN] result rc=<N> state=done|running|interrupted run=<…> pass=<N> fail=<N> notRun=<N> source=memory|file
[VIPLE-VR-ADMIN] summary written | summary-skip <原因> | status from saved summary | saved summary unreadable
[VIPLE-VR-SELFTEST] T<n>.<情境> result=PASS|FAIL|INFO|NOT-RUN <細節>
[VIPLE-VR-SELFTEST] T<n> end pass=<N> fail=<N> notRun=<N> ms=<N>
[VIPLE-VR-SELFTEST] (final) pass=<N> fail=<N> notRun=<N> rc=<N> ms=<N>
```

- 執行：以管理員身分跑 `viplestream-server.exe --vr-selftest [--detach] --only T0,T2,T6`（由執行中的 service 以 SYSTEM 代跑），
  `--vr-status` 讀進度或結果，`--vr-abort` 中止。結果另存 `config\steamvr\selftest\<run>\summary.json`（service 重啟後
  `--vr-status` 以 `source=file` 讀回；跑到一半重啟會回 `state=interrupted`、rc=6）。
- `result=NOT-RUN`：這一版還不能跑的情境（例如 V2 的 `T2.gpu-hold`、`T2.live` 要到 V3），計入 `notRun=`，不影響 rc。
  rc=0 不代表所有情境都驗過，要看 `notRun`。
- 2026-09-28 `<host>` 實測：T0＋T2 `pass=29 fail=0 notRun=2`、T6 `pass=30`；`T2.second-instance` 的 SYSTEM 探測在實例已滿時回
  ERROR_PIPE_BUSY（231），和 ERROR_ACCESS_DENIED（5）同樣算通過。
- **§VR-IPC-1126（2026-11-26）**
  - `driver-hung` 多了 `hbAgeMs`（上次心跳距今；沒有心跳是 `none`）與 `waitedMs`（從 welcome 起已等的時間）。
    這一代的心跳還沒建立（看到一筆屬於這一代的心跳之後，又看到更新的一筆）之前，不以 `heartbeat=stale` 拆線，
    從 welcome 起最多 15 秒；第一次因此放過時印一行 info `driver-heartbeat grace`（每個 gen 一次）。
    完全沒有心跳仍是 3 秒（`heartbeat=none`）。貼圖已送出時，5 秒的 ready-timeout 仍會拆線。
  - `host image set before handshake`：pipe 在服務啟動就建好，編排器往往還沒把合法 vrserver 路徑寫進來。
    開 pipe 成功、以及每次驗證映像之前，若路徑還是空的，用執行中的 vrserver（否則快取的 runtime）補上。
  - `rejected reason=image … expected=<none>` 且行尾 `host-image-unset=1 logged-once-per-gen=1 backoff=0`：
    補完仍是空的。這不是異常，降為 info、每個 generation 只印一次、不累加 streak、不退避。
    expected 有值但路徑不同仍是 Warning，streak 與退避（1、2、4、8、10 秒）照舊。
- **§VRDUAL-7A**：握手成功之後才比 build id（hello／welcome 的 `reserved[0]`，0＝對方沒填）。不一致只印上面那一行 Warning，不拆連線、不改 ABI。
  `<id>` 是 12 碼 hex、`hex-dirty`（工作區有已追蹤的修改）、或 `unknown`（兩邊都讀不到 git，視為相同）。`unreported`＝對方留下 0（舊版）。
  server 這行在 sunshine.log 保持 `[VIPLE-VR-BUILDID]`。driver 同一句經 `[VIPLE-VR-DRV]` 轉進 sunshine.log 時，內文的 `[` 改成 `(`，
  所以是 `[VIPLE-VR-DRV] (VIPLE-VR-BUILDID] mismatch …`。vrserver.txt 仍是帶括號的原文。grep `VIPLE-VR-BUILDID` 兩種檔都找得到。

### `[VIPLE-DUAL-CONSIST]`（server，一卡一眼的兩眼一致性檢查，§VR-DUAL-CONSIST）
`Sunshine/src/vr/vr_dual_consist.h`（純邏輯）、`Sunshine/src/vr/vr_compat.cpp`（取樣進來之後的比對與 log）

server 每 2 秒把左右眼各縮成 64×64 灰階比一次；場次開頭 20 秒另外逐幀比（`opening` 開頭的行，只統計、不進判定）。
**只記錄，不會退回單卡**；結果進 `[VIPLE-VR-COMPAT] outcome` 的 `consist=`（`ok`／`warn`＝零星不一致／`bad`＝曾連續 N 次，或驅動層核對連續兩次確認第二張卡畫錯（與狀態面板 `EYES-DIFFER` 同條件）／`cleared`＝同 `bad`（縮圖連續 N 次），但之後驅動層用第一張卡重畫核對為相同，2.1.64 起；`cleared` 不列入 `checks=`）。`bad`（含連續兩次確認畫錯）皆會加入 `checks=dual_inconsistent`，但僅寫進 outcome log 與摘要，不會寫入相容失敗紀錄檔、不影響下一場自動選卡。

```
[VIPLE-DUAL-CONSIST] shift window: center=-11 search=-17..-9 (from session FOV)
[VIPLE-DUAL-CONSIST] sample: <狀態> ratio=0.98 corr=0.64 grad=0.06 shift=-11 mean=152/150 blk=0.25 blk50=0.45 streak=0 thumb=0.31ms std=41.2/40.8 edge=- win=-17..-9 gblk=12 frozen=-
[VIPLE-DUAL-CONSIST] 10s: samples=5 ok=5 bad=0 ratio=… corr=… grad=… blk=… shift=-11..-11 thumb=…ms warnings=0 unsure=1
[VIPLE-DUAL-CONSIST] warning: the eyes disagree for 5 samples in a row (reason=… …; recording only, not falling back)
[VIPLE-DUAL-CONSIST] drift: the eyes look less alike than earlier in this session (corr 0.96 -> 0.83, needs -0.06; grad 0.83 -> 0.55, needs -0.14; median of the last 5 samples against the 15 before) - asking the driver layer to check the second GPU (1 this session, next no sooner than 60 s)
[VIPLE-DUAL-CONSIST] opening: tick=… t=+…ms <狀態> ratio=… corr=… grad=… shift=… mean=…/… std=…/… edge=…
[VIPLE-DUAL-CONSIST] opening summary: 20s pairs=… bad=… (black=… uniform=… ratio=… structure=…) … one_eye_jumps=… jump_ticks=…
[VIPLE-DUAL-CONSIST] opening one-eye jump: tick=… eye=L|R mad prev/next/skip=… other eye prev/next=…
```

`sample` 行：不一致的樣本一律印（info）；一致的樣本只有 `vr_dual_consist_log_samples=enabled` 才印在 info，否則是 debug。

`drift` 行（§DUAL-CONSIST-DRIFT，2.1.73 起）：樣本都還判 ok，但比這一場自己先前的水準明顯變差。面積平均的縮圖讓正常畫面的數值高而且穩，
第二張卡的右眼少畫一部分時 `corr`／`grad` 明顯掉下來卻還在絕對門檻（0.50／0.20）之上，光靠門檻整場都是 `bad=0`。這裡拿最近 5 個可用樣本的中位數
跟再之前最多 15 個的平均比（`corr a -> b`＝基準平均 → 最近的中位數），掉超過 `needs` 就印一行並請驅動層核對一次（接著會有一行
`[VIPLE-VR-DUAL] two-eye check went bad (the eyes look less alike than earlier in this session; …)` 與驅動層的 `[VIPLE-DUAL-VERIFY] … (server seq=…)`）。
`needs`＝基準標準差的 3 倍，下限是 corr 0.06、grad 0.12；畫面本來就忽高忽低的遊戲標準差大，門檻自己放寬。暗場、太平、`unsure`、`bad` 的樣本不算。
這一行**不代表畫錯**（換場景也會掉），核對的結果才算數；不改 `bad` 的計數，也不進 `consist=`。兩次之間至少隔 60 秒，之後每次加倍、最長 10 分鐘
（行尾的 `next no sooner than`）；回報之後以新的水準當基準。

| 欄位 | 意義 |
|---|---|
| `ratio` | 右眼平均亮度／左眼平均亮度 |
| `corr` | 2×2 低通後、最佳水平位移下的整體相關係數 |
| `grad` | 4×4 低通後梯度的 16×16 區塊相關（每塊在最佳位移 ±3 內各自對齊）的第 25 百分位 |
| `shift` | 最佳位移（左眼 x 對右眼 x+shift；負值＝右眼的內容在左邊，視差越大越負） |
| `mean` | 左／右眼平均亮度（limited range，黑＝16） |
| `blk`、`blk50` | 強度區塊相關的 p25、p50（只記錄，不參與判定） |
| `streak` | 目前連續不一致的次數（`unsure` 不加也不清） |
| `std` | 左／右眼 2×2 低通後的標準差（2026-12-16 起） |
| `edge` | 最佳位移是否貼在搜尋範圍邊界：`near`＝近物端（最負的一端）、`far`、`-`（2026-12-16 起） |
| `win` | 這次搜尋的位移範圍（2026-12-16 起） |
| `gblk` | 梯度的有效區塊數；不到 4 塊不判梯度（2026-12-16 起） |
| `frozen` | 一眼停格：`L`／`R`／`-`（2026-12-16 起） |

**位移搜尋範圍（§DUAL-CONSIST-FOV，2026-12-16）**：頭盔視錐不對稱時，無限遠的點在兩眼縮圖上本來就有位移
（Steam Frame 約 −11 px；每眼的橫向位置是 `tanLeft/(tanLeft+tanRight)`，兩眼相減乘 64）。有場次 FOV 時搜尋
`[center−6, center+2]`，每場第一次比對印一行 `shift window:`；對稱 FOV 的 center 是 0。這一場有注視點變形或分塊
（縮圖不是整眼的線性畫面）時，與舊的 ±10 取聯集（行尾 `foveated/tiled: union with the default range`）。
拿不到 FOV 時不印這一行，範圍是舊的 ±10（`win=-10..10`）。

**狀態與判定順序**（`judge_consist()`；門檻在 `consist_limits_t`）：

| 狀態 | 條件 | 算不一致 |
|---|---|---|
| `ok` | 兩眼平均都 ≤24（載入畫面）；兩眼都是單色；或以下都沒中 | 否 |
| `one_eye_black` | 一眼平均 ≤24，而且另一眼 >40 | 是 |
| `one_eye_uniform` | 只有一眼是單色（最大−最小 ≤3）。暗場裡一眼純黑由這一條抓 | 是 |
| `ratio` | 不是暗場、兩眼平均差 ≥12 階，而且比值 <`vr_dual_consist_min_ratio`（0.85）或 >1/0.85 | 是 |
| `structure` | `corr` <`vr_dual_consist_min_corr`（0.50）；或不是暗場、`gblk` ≥4、`grad` <0.20 而且 `edge` 不是 `near` | 是 |
| `unsure` | `corr` 過、只有 `grad` 不過，而且 `edge=near`（多半是位移還沒對齊）。不算不一致，也不清 `streak` | 否 |
| `one_eye_frozen` | 一眼連續 3 個樣本（約 4 秒）完全相同，另一眼兩次的平均絕對差都 ≥2.0；原本沒有其他原因時才改成這個狀態 | 是 |

- 暗場＝兩眼平均都 ≤40：只判 `corr`，不判全黑、亮度比、梯度。
- 太平＝兩眼的 `std` 都 <6：`corr` 與 `grad` 都不判（回 `ok`）。只有一眼平仍然照判。
- 開場逐幀的行沒有 `one_eye_frozen`（逐幀時一眼重複一幀是正常的）；`opening summary` 的括號只列 black／uniform／ratio／structure。
- 離線重算：`mean`、`std`、`corr`、`grad`、`gblk`、`edge` 就是 `judge_consist()` 的全部輸入（「是否單色」除外：log 沒有印最大−最小，只能從 `one_eye_uniform` 的狀態看）。
- 2026-12-20（§DUAL-CONSIST-AREA）起縮圖是每格的面積平均（128 列），`grad` 的正常值從約 0.5 升到約 0.8；`opening` 只有開場 20 秒逐張檢查，之後每 2 秒一張，不能拿兩段的次數互比。

## 5c. Steam Frame 探測與執行環境（2.0 §SF，M2a 起）

探測動作（`xr-probe`、`v4l2-probe`、`decode-bench`）的用法、選項、結束碼與 JSON 見
`docs/steam_frame_client.md` §6；這裡只列 log 行格式。探測輸出的每一行同時印到 stdout（不帶 tag）。

**log 位置**：Linux release 建置寫 `~/.cache/VipleStream/VipleStream/logs/`；Flatpak 是
`~/.var/app/io.github.finaltwinsen.VipleStream/cache/VipleStream/VipleStream/logs/`；Windows 同本文件開頭。
探測動作另寫 `probe-<action>-<epochMs>-<pid>.log`，只把 `probe-*.log` 修到最新 50 份，**不動**
`VipleStream-*.log`（連跑幾十次探測也不會把串流 log 擠掉）。

### 5b-3. SteamVR driver（M1b V4 起；寫在 SteamVR 的 `vrserver.txt`，不在 sunshine.log）

```
Loaded server driver viplestream … \config\steamvr\<ver>\viplestream\bin\win64\driver_viplestream.dll   ← SteamVR 自己的行
driver viplestream implements interfaces … IVRDriverDirectModeComponent_009 …                  ← 必須有 _009
[VIPLE-VR-DRV] init ver=<ver> ms=<N> …                                                          ← Init 一律回 None（不讓 SteamVR 進 safe mode）
[VIPLE-VR-DRV] ipc handshake gen=<G> … armed=<0|1>  →  hmd leave-standby
[VIPLE-VR-DRV] pipe lost gen=<G> reason=<…> -> standby (hmd stays connected)                   ← server 消失；pose 約 33 ms 內失效
[VIPLE-VR-DRV] swapset create pid=<pid> fmt=<dxgi> size=<W>x<H> samples=<n> …                  ← P-B3：app 每眼一組、vrcompositor 系統層另有
[VIPLE-VR-DRV] timing 10s: … acqTimeout=<n> … keyedMutex=yes syncOk=<n> releaseFailed=<n>      ← U13：acqTimeout 應為 0
[VIPLE-VR-DRV] space-delta=<yaw>/<pitch>/<roll>deg pos=<x>,<y>,<z>mm trigger=<still|event:<name>>  ← S2-06：採用新的 SteamVR↔client 空間差（V6 起）
[VIPLE-VR-DRV] controller activate hand=<left|right> index=<n>  /  controller deactivate hand=…   ← S2-09 最小 Touch 控制器（V6 起）
[VIPLE-VR-DRV] controller hand=<left|right> render model=<name> (client profile <n>)   ← M4a 收尾：依 0x5506 input.profile 選外觀（Touch／Index／Frame）
[VIPLE-VR-DRV] controller hand=<…> render model <name> not installed - using Touch
[VIPLE-VR-DRV] controller hand=<left|right> <out-of-range|tracking> age_ms=<n>                   ← 控制器狀態切換（沒資料、active=0、> 100 ms）
[VIPLE-VR-DRV] tracking 10s: new=N staleSends=N stale=N oor=N invalid=N torn=N offsetUs min=… max=… p50=… ctrlOffUs p50=… p95=…
               arrivalMaxMs=… gt2T=N hold=N holdExpired=N poseFlags=0x<n> blendRecoveries=N
[VIPLE-VR-DRV] tracking 10s ctrl: predUs=N ctrlKeepMs=N ctrlBackUs=N ctrlKeepNowUs=N predict=<0|1> accMax=N accRamped=N
                                                                                    ← accRamped（§VR-RECOVER-SMOOTH，2026-12-07）：上行停頓恢復後 60 ms 內 a·K 打了折的控制器樣本數
                                                                                    ← 緊接在上一行之後（另外一行：上一行已接近 driver log 單行長度上限）
                                                                                    ← 2026-10-05 起尾端加：HMD offset 中位數、控制器 offset（§VR-CTRL-OFFSET 開才有值）、
                                                                                       driver 收到新樣本的最大間隔與 > 2T 次數、§VR-STALE-HOLD 次數與超過 100 ms 的次數、
                                                                                       pose_flags（bit0 控制器 offset、bit1 stale hold、bit2 角速度轉機體座標、
                                                                                       bit3 stale blend、bit4 stale coast——coast 時 bit3 也會設，例 0x1d；
                                                                                       bit5 ctrlPredict（§VR-CTRL-PREDICT）、bit6 headPredict（§VR-HEAD-PREDICT，vr_head_smooth））；
                                                                                       blendRecoveries＝stale 之後恢復、而且把落差平順消掉的次數（blend／coast）。
                                                                                       coast 時 staleSends 會多很多：stale 期間每 5 ms 重送一次（其餘政策每 25 ms）；
                                                                                       predUs＝SteamVR 最近幾幀的姿態預測時間（scene 層提交時給的值，1/8 平滑；0＝還沒有畫面）。
                                                                                       SteamVR 對拍子的外插量約＝predUs − ctrlOffUs；
                                                                                       ctrlKeepMs／ctrlBackUs＝§VR-CTRL-EXTRAP（vr_ctrl_extrap_ms）：外插上限（−1＝unlimited，不限制；auto 是 20）、
                                                                                       控制器最近一筆回報因此被往回推了多久（約＝predUs − ctrlOffUs − 上限；
                                                                                       2026-11-14 起是約 2 秒的平滑值，各筆共用——§VR-CTRL-EXTRAP-SMOOTH）；
                                                                                       predict／ctrlKeepNowUs／accMax＝§VR-CTRL-PREDICT（2026-11-15，vr_ctrl_extrap_ms = auto）：
                                                                                       predict=1 時控制器預測到顯示時刻（速度與位置用加速度修正，ctrlKeepMs 不看）；
                                                                                       ctrlKeepNowUs＝最近一筆保留的預測長度（平常＝SteamVR 會外插的整段，例 50000；
                                                                                       扳機按著的手降到 0），ctrlBackUs＝那隻手比顯示時刻晚多久（平常 0；扳機按著時＝整段），
                                                                                       accMax＝這 10 秒估到的最大加速度（m/s²）。predict=0 時 ctrlKeepNowUs＝設定的上限（−1＝不限制）
[VIPLE-VR-DRV] tracking 30s head: predict=<0|1> extrapMs p50/p95=<a>/<b> accMax=N offMm p95=<x> preShiftMs p95=<y> angAccMax=N
                                                                                       ← §VR-HEAD-PREDICT（2026-12-27，vr_head_smooth；旗標 VRIPC_POSE_F_HEAD_PREDICT 0x40）：
                                                                                       predict=1＝HMD 走 hmd_predictor_t；extrapMs p50/p95＝新鮮樣本的
                                                                                       SteamVR 外插長度 E＝pred−offset（夾值前，毫秒）的直方圖分位數；
                                                                                       accMax＝這 30 秒估到的最大頭部線加速度（m/s²，乘上比例之前）；
                                                                                       offMm p95＝樣本替換接軌平滑位移長度的 p95（毫米）；
                                                                                       preShiftMs p95＝E>90 ms 時先把姿態往前推 s 秒的 s p95（毫秒）；
                                                                                       angAccMax＝這 30 秒估到的最大頭部角加速度長度（rad/s²，乘上比例之前）。
                                                                                       這一行獨立成行（與 ctrl 行同理由：主行接近單行長度上限）。
[VIPLE-VR-DRV] [VIPLE-VR-STALE] <hmd|ctrl left|ctrl right> enter age=…ms off0=…ms v=…m/s       ← 進入 stale（每秒最多 5 行，三個裝置共用）
[VIPLE-VR-DRV] [VIPLE-VR-STALE] <hmd|ctrl left|ctrl right> recover gap=…ms jumpMm=… blend=<0|1>  ← 恢復；jumpMm＝恢復那一刻的落差。blend 是「重送的姿態」到新樣本的距離；
                                                                                       coast 是「SteamVR 顯示出來的位置」的落差（含它照速度外插的那一段），等速運動時接近 0。
                                                                                       控制器行尾 recMs=N（§VR-RECOVER-SMOOTH，2026-12-07）：coast 的落差用多久消掉＝clamp(jumpMm／1 m/s, 40, 100) ms；
                                                                                       恢復期間仍晚到的樣本（offset 比準時的小 3 ms 以上）各自重新接軌、從那一筆起算，不另印一行
                                                                                       §VR-IPC-1126（2026-11-26）：上面兩行是 vrserver.txt 的原文。轉進 sunshine.log 時
                                                                                       driver 內文的 `[` 改成 `(`（不用 `?`：`?VIPLE-VR-STALE]` 搜不到；不用 `‹`：非 ASCII 會再變成 `?`；
                                                                                       不拿掉行首的 `[`：行中間仍可再寫一個 `[VIPLE-VR-IPC]`）。
                                                                                       sunshine.log 是 `[VIPLE-VR-DRV] (VIPLE-VR-STALE] …`。grep `VIPLE-VR-STALE` 兩種檔案都找得到；
                                                                                       這一行拼不出以 `[` 開頭的伺服器 tag。rejected 的映像路徑仍走 loggable_path，`[`、空白、`=` 還是 `?`。
[VIPLE-VR-DRV] [VIPLE-VR-MONO] layer 0 missing one eye SRV, copied the other eye (count=N)  ← §VRDUAL-1A：layer 0 只有一眼有 SRV，缺的那眼改畫另一眼（第一次與每 300 次）。
                                                                                       vrserver.txt 是這一行。sunshine.log 把內文 `[` 改成 `(`：`[VIPLE-VR-DRV] (VIPLE-VR-MONO] layer 0 missing one eye SRV, copied the other eye (count=N)`。
                                                                                       grep `VIPLE-VR-MONO` 兩種檔都找得到。
[VIPLE-VR-DRV] tracking recovered gap_ms=… total_ms=… hold=<0|1>                  ← stale 之後收到新樣本；gap_ms＝距上次 stale 重送、total_ms＝整段空窗（2026-10-05 起）
[VIPLE-VR-EDGE] a button or trigger change arrived N ms later than usual: the game gets the hands as they were at that moment for H ms
                (so far this session: N times, N samples skipped)                    ← server（§VR-EDGE-HOLD，2026-11-14，`vr_edge_hold_ms`，每秒最多一行）：
                                                                                       按鍵或扳機／握把的變化比平常晚 12 ms 以上到（上行空窗後成批到達），那一筆寫給
                                                                                       driver 之後 H ms 內不寫沒有變化的樣本，遊戲下一格同時讀到變化和當時的手。
                                                                                       規則在 `src/vr/vr_edge_hold.h`
```

- 選卡（K22）：`<install>\config\steamvr\state.json` 的 `vrcompositor_adapter` 以 **LUID** 記錄 vrcompositor 實際使用的卡（`<host>` 上 IddCx 虛擬卡與實體卡同名，不能用名稱比對）。
- selftest T4（只在 `--vr-selftest --manual-steamvr`）：`T4.readback result=PASS|FAIL compared=<n> mismatch=<n> eyeDisagree=<n> … echoMatched=<n> maxAngleDeg=…`、`T4.consume … consumption=<比例> …`。已知限制：vrcompositor 自己重畫第 0 層（系統面板顯示時）的 session 圖案解不出來，`compared`≈0、`decodeFail` 高，不代表傳錯畫面（見 TODO V4）。

### 5b-4. SteamVR 編排器（M1b V5 起；`vr_pcvr = enabled`，Windows server）

```
[VIPLE-VR-ORCH] start app="<name>" …                         ← /launch mode=pcvr 後背景啟動
[VIPLE-VR-ORCH] env installed=<0|1> …                          ← Steam／SteamVR 探索（維護 tick 每 60 s 也會做一次）
[VIPLE-VR-ORCH] step=<precheck|deploy|register|conflict|guard|arm|launch-steamvr|wait-hmd|launch-app|disarm|prune|quit-vrmonitor|unregister-other> result=…
[VIPLE-VR-ORCH] prewarm: environment probed ahead of PRECHECK ms=<N>   ← §PREWARM（2026-11-14）：/launch（pcvr）通過檢查後，編排執行緒先把環境探測一次，
                                                                          和 HTTP 執行緒上的編碼器探測並行
[VIPLE-VR-ORCH] step=precheck result=ok reason=prewarmed ms=<N>      ← PRECHECK 沿用同一次 /launch 的預先探測，只補查使用者／鎖定／session／pipe，ms 只有幾毫秒。
                                                                          沒有 reason=prewarmed＝沒沿用（job 比預先探測先到、隔超過 5 秒、或這次啟動沒有自己的
                                                                          預先探測，例如 selftest），照舊完整探測
[VIPLE-VR-ORCH] state <ORCHESTRATING|HMD_ACTIVE|ERROR…> code=<n> …   ← 同一份 STATE 推給 client（0x5508 STATE）
[VIPLE-VR-ORCH] error code=<n> …                               ← code 見 VipleVr.h（4–29，例 7=HMD_TIMEOUT、16=OPENXR_RUNTIME_OTHER 為警告、29=家庭同享的遊戲正被別的帳號玩，Steam 回 AppError_33）
[VIPLE-VR-ORCH] deploy-refused reason=…                        ← secure_fs 檢查不過（owner／DACL／reparse／hash），fail closed
[VIPLE-VR-ORCH] guard-restore skipped key=…                    ← vrserver 還在跑時不還原設定，下次 tick／啟動再補
[VIPLE-VR-ORCH] safe-mode unblocked ver=…                      ← guard 套用時清掉 blocked_by_safe_mode（vrserver 不在跑時）
[VIPLE-VR-ORCH] step=quit-settle waitedMs=<N> …                ← §QUIT-SETTLE：vrserver 起來未滿 20 s，先等滿才結束 SteamVR
[VIPLE-VR-ORCH] step=wait-driver result=fail reason=safe-mode-blocked retry=1   ← §SAFE-RETRY：SteamVR 以 safe mode 啟動、擋掉 driver
[VIPLE-VR-ORCH] safe-mode: SteamVR blocked our driver at launch … restarting SteamVR once   ← 接著 quit-steamvr、guard、再啟動一次；仍被擋回 code 2
[VIPLE-VR-ORCH] pose flags ctrlOffset=<0|1> stalePolicy=<blend|legacy|hold|coast> angvelLocal=<0|1> ctrlExtrapMs=<auto(20)|unlimited|0..50>
                                                                ← 每次組 session config 一次（vr_ctrl_pose_offset／vr_stale_policy／vr_angvel_local → driver pose_flags）
[VIPLE-VR-LINK] ENet disconnected but a link is still alive - keeping the session, waiting for the control channel to reconnect   ← §VR-LINK-GRACE（server）
[VIPLE-VR-LINK] control ping timeout suppressed - a link is still alive, extending 5 s                                             ← 同上，ENet 還沒重連時每 5 s 一行
[VIPLE-VR-SESSION] half-rate: display D Hz, stream S Hz                              ← §VR-HALF-RATE（client）：串流跑顯示更新率的一半
[VIPLE-VR-SYNTH] texture setup failed|flow pass failed|combine pass failed - frame synthesis off for this session   ← §VR-SYNTH（client）：合成失敗，這個 session 改回重送
[VIPLE-XR] 10s video … synth drawn=N shown=N[ (FAILED: off)]                          ← §VR-SYNTH：這 10 s 合成了幾張、顯示了幾次合成的那一格
[VIPLE-VR-ENC] periphery qp delta=+N rows=R/H block=B map=WxH avgShift=S           ← §VR-FOVEA-QP（2026-11-11，host）：分塊時上半張
                                                                                    （全視野那一塊）QP 加 N；rows＝加粗的區塊列數／總列數，avgShift＝回報給 ABR 時扣掉的平均值。
                                                                                    行尾有 device=<n>＝CUDA 那份編碼器（Linux 全部、Windows 的 runtime 路徑，2026-12-20 起）；
                                                                                    一卡一眼每隻眼（每張卡）各一行，W 是整張的一半、R/H 相同
[VIPLE-VR-ENC] periphery qp off on device=<n>: the encoder only opened without the QP map   ← warning（同上）：帶差分圖開不起來、不帶才開得起來，這一場四塊一樣細
[VIPLE-VR-MTP10] … mismatch=N… synthGuard=N                                           ← §VR-SYNTH（2026-10-10，開著補幀才印）：這一格要顯示合成那一半，但 xrEndFrame 之前
                                                                                    又 release 了下一張的第一次發布（它的下半不是合成畫面）→ 改顯示上半的次數；穩態每 10 s 0～1
[VIPLE-VR-ENC] probe: HEVC 10-bit supported|not supported                              ← §VR-10BIT：VR 探測（來源 display_vr）測 HEVC 10-bit 的結果
[VIPLE-VR-ENC] probe cache not used (no session adapter yet)                           ← §VR-PROBE-CACHE（2026-11-14，host `video.cpp` probe_encoders）：VR /launch、/resume 的編碼器
[VIPLE-VR-ENC] probe cache miss (not cached|adapters changed) shape=<W>x<H>@<hz> irFrames=<n> codecs=0x<mask>
[VIPLE-VR-ENC] probe cache stored shape=<W>x<H>@<hz> irFrames=<n> entries=<N>
[VIPLE-VR-ENC] probe cache hit encoder=<name> codec=hevc|h264 intraRefresh=0|1 hevc10bit=0|1 ms=<N> shape=<W>x<H>@<hz> irFrames=<n> codecs=0x<mask>
[VIPLE-VR-ENC] probe cache hit but the VR shape no longer validates; running the full probe ms=<N> shape=…      ← warning
[VIPLE-NVENC-SPLIT] requested=<值> applied=<mode> api=13.0 codec=hevc|av1 size=<W>x<H> engines=<N>   ← §NVENC-SPLIT（2026-11-26，host `nvenc_base.cpp`，
                                                                                    nvenc_split_encode 不是 disabled 才印）：每建立一次 NVENC 編碼器一行（編碼器探測也算）；applied＝送出的
                                                                                    NV_ENC_SPLIT_ENCODE_MODE（0 auto、1 auto_forced、2 two、3 three、15 native_off）、engines＝NV_ENC_CAPS_NUM_ENCODER_ENGINES
[VIPLE-NVENC-SPLIT] requested=<值> applied=none api=11.0|12.0 codec=… size=… reason=…   ← 沒有啟用的原因（H.264、驅動 API < 13.0 等），照舊用 11.0／12.0 結構
[VIPLE-NVENC-SPLIT] NvEncInitializeEncoder() rejected split-frame: requested=… mode=… api=… codec=… size=… error=…   ← error：驅動拒絕
[VIPLE-NVENC-SPLIT] encoder creation with split-frame failed (…), retrying without split   ← warning：13.0 結構建立的任一步失敗，整個重來一次（等同 disabled）
[VIPLE-VR-ENC] probe cache cleared (<原因>, entries=<N>)
                                                                                    探測結果在行程內依「形狀＋session config 的 adapter LUID＋指定的編碼器＋hevc_mode」快取（最多 8 筆）。
                                                                                    not used＝還沒有 session config（服務啟動後的第一場、selftest 之後的第一場），照舊完整探測、不存。
                                                                                    Linux（2.1.196 起）也有這份快取：鍵用「CUDA 裝置＠PCI 位址＋全部顯示卡與核心驅動版本」代替 LUID，
                                                                                    沒有 adapters changed（卡或驅動變了就是 not cached）；說不出身分時先印
                                                                                    `[VIPLE-VR-LINUX] encoder probe cache unavailable: <原因>`，再印 not used。
                                                                                    hit＝套回存下來的結果，只用 VR 形狀真的開一次編碼器確認（ms 是這一次花的時間）；這時不會再印
                                                                                    `probe: HEVC 10-bit …`、`probe shape codec=…`、`intra refresh: … supported=…`、`Found … encoder`。
                                                                                    adapters changed＝DXGI 的 adapter 列舉變過，全部作廢。cleared 的原因有兩種：
                                                                                    `the stream could not create its encoder`、`the stream could not create its encode device`
                                                                                    （VR 串流建不出編碼器，下一次 /launch 重新完整探測）。VR 探測一律不測 AV1（VR session 期間
                                                                                    /serverinfo 的 AV1 位元為 0，結束時還原）。selftest T1／T1b 不使用快取。
                                                                                    服務重開後要到第 3 場 VR 才會出現 hit（第 1 場沒有 session config、第 2 場 miss 後存）
[VIPLE-VR-SESSION] 10-bit HEVC (Main10, SDR) requested by the client                    ← §VR-10BIT（server）：這個 VR session 用 10-bit 編碼
[VIPLE-VR-SESSION] 10-bit was requested (vr10bit) but this device's hardware decoder path only outputs 8-bit - streaming 8-bit   ← client（Frame）：不要求 10-bit
[VIPLE-VR-LDIAG] client cfg: latchDelay=… ms trackLock=… halfRate=… synth=… fovea=… overscan=… jitter=<spec|off> trackRelock=… latchRelatch=… latchWait=… ms abSec=… flight=… ms
                                                                                    ← client，PCVR 第一次建立 XR 時印一次：這一場 client 端的設定值（2026-10-09 起；之前的 log 查不到延後挑影像是幾毫秒）。
                                                                                       行尾的 flight＝§VR-LATCH-FLIGHT 的設定值（2026-10-11 起，見 5b-7）
[VIPLE-VR-LDIAG] 10s late=N lateShift=N gap=N early=N catchup=N lateMax=N us | held=N heldMiss=N rtyp=N us pubLag p50/p95=… us | wake2latch p50/p95/max=… us latchPhase p50=… us | age p50/p95/p99=… ms | slackPub(250us)=n0,n1,…[ wait=… ms waited=N saved=N timeout=N] | events=N …（2026-10-11 起，見 5b-6）[ | flight=… …（設了 vrlatchflightms 才有，見 5b-7）][ ab=<0|1>]
                                                                                    ← client 每 10 s，緊接在 [VIPLE-VR-MTP10] 之後（視窗相同）。量測一律開著，不改變呈現。
                                                                                       late＝有影像但沒趕上自己那一格、被下一張蓋掉（串流幀數）；lateShift＝整條對位晚幾格（顯示格數）；
                                                                                       gap＝那一格根本沒有影像（host 沒出、掉包，或到了 client 沒發布——對照 10s video 的 overwritten／errors）；
                                                                                       early＝影像提早搶了前一格；catchup＝從晚幾格回到原位；lateMax＝晚到最多多久。
                                                                                       全速時「多出來的重複格數」≈ late＋lateShift＋gap＋early；半速時 late 與 gap 要乘 2。
                                                                                       held／heldMiss＝等 GPU 比平常（rtyp）多 1 ms 以上的張數／其中剛錯過的；pubLag＝GPU 做完到真正發布；
                                                                                       wake2latch＝xrWaitFrame 返回到 latch；latchPhase＝latch 落在顯示格點之後多久；
                                                                                       age＝每個顯示格的內容年齡（**含重複的那幾格**，MTP10 不含）；
                                                                                       slackPub＝每張發布的影像到「第一個挑得到它的 latch」還有多久的直方圖（每格 250 µs；0 附近＝險過，接近一個週期＝剛錯過）；
                                                                                       wait…＝§VR-LATCH-WAIT 開著時：實際上限、等了幾格、等到幾張、逾時幾次；ab＝同場 A/B（vrlatchabsec／--vr-latch-ab）是哪一邊。
                                                                                       分類用每張影像的 pts（host 的 Present 時刻）：Present 間隔偏離半格以上的那幾次可能多算 gap 1＋early 1
[VIPLE-VR-LDIAG] 60s gpu-by-phase (250 us bins after the display grid; n/avgUs/maxUs) <相位 ms>:<張數>/<平均 µs>/<最大 µs> …
                                                                                    ← client 每 60 s：影像 render thread 開始處理的時刻落在顯示格點之後多久 → 那一格的平均／最大處理時間。
                                                                                       某一段的平均明顯較長＝頭盔 GPU 的忙碌期；那幾格的最大值＝被卡住的影像最晚多久做完
[VIPLE-VR-LDIAG] wait paused N s (predictAhead … ms, missed N)                         ← §VR-LATCH-WAIT 的 runtime 防護：predictAhead 連 2 s 高過半個週期、或 10 s 內 XR 漏 3 幀 → 暫停等待（60 s 起加倍、上限 480 s，自動恢復）
[VIPLE-VR-LDIAG] latch wait … ms ignored on this platform: …                            ← Windows 的定時等待太粗，守不住「延後＋等待 ≤ 6 ms」：等待不作用（頭盔上不會出現）
[VIPLE-VR-POSE] tracking phase: N% of frames use the previous sample at the locked phase - searching again   ← §VR-TRACK-RELOCK（vrtrackrelock）：鎖相維持中連 5 s 有 15% 以上的幀用到前一筆樣本 → 重新搜尋
[VIPLE-VR-MTP10] … mismatch=N[ relatch=N][ | trk … researches=N[ prev=P%]][ ab=<0|1>]      ← relatch＝§VR-LATCH-RELATCH 救回來的次數（不算進 mismatch）；prev＝用到前一筆樣本的幀（不含晚一格顯示的）
[VIPLE-XR] 10s video … jit n=N p95=… ms                                                 ← dev：--vr-test-jitter 開著時，這個視窗被延後的張數與延後時間
[VIPLE-XR-PROBE] selftest-latch <PASS|FAIL> <案例> …／selftest-latch: N case(s), N failure(s)   ← `VipleStream.exe xr-probe --selftest-latch`（不需要 XR runtime；全過 rc 0、有失敗 14）
[VIPLE-VR-POSE] tracking phase locked: phase=P ms (sample interval T ms, MTP A -> B ms at the edge) #N   ← §VR-TRACK-LOCK（client）：找到邊界，退 2 ms 維持
[VIPLE-VR-POSE] tracking phase: MTP A ms is above the locked level B ms - searching again              ← §VR-TRACK-LOCK：連 3 秒偏高，重新找
[VIPLE-VR-MTP10] … | trk search|hold phase=P ms late=L% researches=N                                 ← §VR-TRACK-LOCK 開著時多的欄位（late＝用到前一筆樣本的幀）
[VIPLE-VR-LINK] control reconnect: no answer|no route after N attempt(s) on A - trying host address B (another link's address|the session address again)   ← §VR-LINK-REHOME（client）：ENet 重連換目標位址
[VIPLE-VR-LINK] control connection re-homed to host address B (local=L)                ← §VR-LINK-REHOME：控制連線連到了不是 session 位址的 host 位址
[VIPLE-VR-ORCH] foveated encoding: centre density P% of uniform (edge E%)              ← §VR-FOVEA：這次編排開了注視點編碼（client 要求的強度）
[VIPLE-VR-SESSION] /resume: foveation stays at P% (running orchestration; client asked for Q%)   ← §VR-FOVEA：/resume 沿用進行中的強度
[VIPLE-VR-SESSION] /resume: display rate for pose prediction stays at D Hz (running orchestration; client reported E Hz)   ← §VR-PREDICT：/resume 帶的 vrDispHz 和進行中的編排不同時沿用進行中的
[VIPLE-VR-FOVEA] unwarp pass failed - showing the stream without undoing the foveated encoding for this session   ← client：還原失敗，這個 session 的畫面是壓縮過的樣子
[VIPLE-VR-ORCH] … step=precheck … console session is locked (sign-in or lock screen)   ← §VR-HOST-LOCKED：host 停在登入／鎖定畫面，VR session 不啟動（STATE ERROR code 22）
[VIPLE-VR-ORCH] render scale P% (recommended render target WxH per eye, stream WxH)   ← §VR-RENDER-SCALE：`vr_render_scale_pct` 不是 100 時印
[VIPLE-VR-ORCH] step=arm result=ok reason=rearm                 ← §VR-REARM：HMD 在 standby、VR 遊戲還在跑，不重啟 SteamVR、直接重新 arm
[VIPLE-VR-ORCH] rearm from standby ok (VR app kept running) ms=<N>   ← 重新 arm 後 vrcompositor 恢復 Present
[VIPLE-VR-ORCH] step=conflict result=ok reason=running=1 restart=0 kind=none force=0 reuse=rearm-idle   ← §VR-REUSE-IDLE：reuse=none|presenting|rearm-game|rearm-idle
[VIPLE-VR-ORCH] reuse-idle check: standbyAgeMs=<N> failedBefore=0|1 game=0|1 presenting=0|1 differs=0|1 -> reuse|restart   ← 上一場乾淨 standby 的同一個 SteamVR 才印
[VIPLE-VR-ORCH] step=arm result=ok reason=rearm-idle            ← §VR-REUSE-IDLE：沒有遊戲、短時間內重開，沿用 SteamVR
[VIPLE-VR-ORCH] rearm from standby ok (SteamVR reused, no restart) ms=<N>
[VIPLE-VR-ORCH] step=arm result=fail reason=rearm-idle: driver not ready - restarting SteamVR      ← 沿用失敗，同一場改走重啟
[VIPLE-VR-ORCH] step=wait-hmd result=fail reason=rearm-idle: no present - restarting SteamVR
[VIPLE-VR-ORCH] step=arm result=ok reason=launch (reuse-idle fallback)
[VIPLE-VR-ORCH] step=wait-hmd result=fail reason=rearm: no present   ← 10 s 內沒有 Present → error code 19（STEAMVR_RESTART_REQUIRED）
[VIPLE-VR-ORCH] step=launch-steamvr result=fail reason=steam not signed in (no saved login)   ← §STEAM-LOGIN：Steam 沒登入又沒記住帳號，立刻回 code 17（不再白等 60 s）
[VIPLE-VR-ORCH] steam not running (saved login) - started=<0|1>   ← §STEAM-LOGIN：記住了帳號但 Steam 沒在跑，先以使用者身分 `steam.exe -silent`
[VIPLE-VR-ORCH] step=driver-lost result=ok reason=steamvr closed on host - ending session   ← §VR-EXIT：使用者在 host 關掉 SteamVR，正常結束 session（不再自動重開 SteamVR）
[steam-watchdog <appid>] game exited (RunningAppID=…); ending stream   ← §VR-EXIT：PCVR 的 Steam 遊戲結束也會收掉串流（graceful，client 不跳錯誤）
[VIPLE-VR-ORCH] step=idle-quit-steamvr result=ok reason=no VR app, HMD in standby   ← §VR-RESTORE-IDLE：session 結束、沒有遊戲、HMD standby 滿 30 s，結束 SteamVR 以還原 host 設定
[VIPLE-VR-ORCH] stop reason=…
```

- guard 只以使用者 token 修改 `steamvr.vrsettings`（`forcedDriver=viplestream`、`driver_vrlink.enable=false`），留 marker；vrserver 沒在跑時才還原，server 啟動或維護 tick 看到 marker 會補還原。
- 已知限制（V5）：driver 進入 standby 後再 arm，vrcompositor 可能不再 Present（與 V4 的 `AcquireSync` 逾時同源），目前遇到「我們的 HMD 在 standby 且沒有 VR app」時直接重啟 SteamVR 迴避。

### 5b-5. §VR-REPAIR-RTT：補包的量測與「跟著往返時間走」的規則（2026-10-10）

規則本身見 `docs/vr_protocol.md` §4.10 的「§VR-REPAIR-RTT」。這裡分兩種行：**量測**（協商了補包就印，不管 host 的
`vr_multilink_repair_rtt` 開著沒有，也不改變任何行為）與**規則**（照新規則跑的時候才有）。新欄位一律加在既有行的行尾。

```
量測（client）
[VIPLE-VR-LINK] 10s: …原樣… | rtt10s L1 n=40 min=7.9 avg=10.1 max=38.3 win=8.1/9.6/10.9[ L2 n=…]
                                                                              ← 每條連線這 10 秒的往返時間：樣本數、最小／平均／最大，與最近 8 筆的
                                                                                 最小／中位數／第二大（新規則看的是 win 這一組；前面的 rttMs 只是最近一筆）。
                                                                                 這 10 秒沒有樣本的連線只印 `L<id> n=0`
[VIPLE-VR-REPAIR] gate 10s: rules=legacy|rtt|mixed on=NN% flips=N paused=N | lost=N (nacked=N unasked=N whole=N) repaired=N used=N
                  | rtt lo=… mid=… hi=… eta=… try=… cap=… | lateDone 5/10/20/33/+=a/b/c/d/e never=N | stall 4/6/8/12/+=a/b/c/d/e
                                                                              ← 每 10 秒（協商了補包、而且有影像封包在來）。
                                                                                 rules＝這 10 秒照哪一套規則（legacy＝原本的、rtt＝跟著往返時間走的、mixed＝兩種都有）；
                                                                                 on＝補包開著的時間比例（以相鄰兩個影像封包的間隔加權；影像停超過 1 秒的那一段只算 1 秒）；
                                                                                 flips＝補包開／關翻了幾次；paused＝保險觸發了幾次。
                                                                                 lost＝沒收齊就被跳過的幀，括號裡是分類：nacked＝回報過、等到期限還是放棄；
                                                                                 unasked＝收到一部分、沒回報過就放棄；whole＝一個封包都沒到、也沒回報過（含連續掉好幾幀時
                                                                                 佇列沒等過就跳過的）。三類加起來比 lost 少的部分＝回報過、後來因為後面缺太多幀而放棄的。
                                                                                 repaired＝回報之後收齊的 block；used＝其中補包真的用上的（不是它自己晚到的封包剛好湊齊）。
                                                                                 預先報過、補包在輪到之前就先排著、輪到時直接收齊的幀也算在這兩欄裡。
                                                                                 rtt …＝印的這一刻正在送影像的連線的往返（最近 8 筆的最小／中位數／第二大）與照它算出來的
                                                                                 eta／etaTry／等待上限（毫秒）——新規則沒開的時候也印，方便事先看它會怎麼訂；沒有樣本印 `-`。
                                                                                 lateDone＝回報過才放棄的 block，放棄之後多久才到齊（≤5／≤10／≤20／≤33／>33 ms）；never＝60 ms
                                                                                 內沒到齊。放棄前手上已經有的 shard 再到一份（上一輪補包晚到、兩條連線各送一份）不算進度。
                                                                                 server 回了 `REPAIR_GONE`（或回報送不出去）的 block 不追蹤，兩欄都不含它——所以 never 是
                                                                                 「server 補了、60 ms 內卻沒到齊」，補包在路上掉了才會這樣；server 沒補的看它那一側
                                                                                 `[VIPLE-VR-REPAIR] 10s` 的 `gone (expired=… budget=…)`。同時最多追蹤 4 個 block；影像有應用層
                                                                                 加密時晚到的封包在解密前就丟了，只能以幀為單位計數（看不到序號、不去重），這時的數字偏樂觀。
                                                                                 stall＝同一個 block 相鄰兩個封包的到達間隔（3～4／4～6／6～8／8～12／≥12 ms）。不算的兩種：
                                                                                 回報過、隔了一個往返才到的（當成補包）；序號跳號之後才到的（中間掉了一段，那段間隔是
                                                                                 掉的那幾個封包佔的時間，不是鏈路自己的停頓）。
                                                                                 **救回率的分母用 lost＋used**（補包救回來的＋沒救回來的），不要用 repaired：它含自己晚到湊齊的
[VIPLE-VR-MTP10] … | seg p50 s2d/d2r/r2g/g2l/l2p=a/b/c/d/e ms | buf lag1=N lag0=N   ← 行尾新增（2.1.205，§VR-MTP-SPLIT）。同一批影像的五段中位數：頭部取樣→解碼完成、→開始轉色、→GPU 做完、→這一格挑到它、→預計顯示。
                                                                                 MTP 高低兩群比這五段：差 6.94 ms 的那一段就是多的一格（緩衝多排一張會在 g2l）。buf＝同一段時間顯示的不是最新／是最新的張數
[VIPLE-VR-MTP10] … | repRun max=N ge3=N ge5=N latchSkip=N rr=0|1|m          ← 行尾新增。repRun＝同一張影像連續重複顯示幾格：這 10 秒的最大值（還沒結束的那一段也算）、
                                                                                 長度達到 3 格與 5 格的段數（一段在下一張新影像出現時結算）。半速＋補幀時每張真的影像平常就
                                                                                 重複 1 格，判讀時扣掉。latchSkip＝被補包拖晚的幀剛放行（60 ms 內）、沒有拿來更新 LATCH 樣本的
                                                                                 新影像張數（「拖晚」＝補包用上才收齊、或跨幀等待結束才放行；報了但自己收齊的不算）。
                                                                                 半速場次驗收時看它佔 `frames new` 的比例；rr＝這 10 秒補包照哪一套規則（0 原本的、1 新的、
                                                                                 m 兩種都有）
量測（server）
[VIPLE-VR-FECSTAT] 10s: recovered=N (shards=N max=N) failed=N wholeFrame=N | fec=P% elevatedUse=N nearMiss=N[ | episode peak=P% dur=S.Ss elevatedUse=a/b fixableFailed=c/d lastUse=<S.Ss|-> nackHolds=N]
                                                                              ← VR session 每 10 秒（這 10 秒有收到 client 的 FEC status 才印；2026-11-14 起 FEC 高於基準時
                                                                                 即使一份都沒有也印——代表多送的 parity 完全沒用到）。recovered＝靠 FEC 還原成功的
                                                                                 block 數（括號：一共還原了幾個 data shard、單一 block 最多幾個；補包補到夠還原的也算在
                                                                                 這裡，還原的個數是還原當下還缺的）；failed＝收到的不夠還原；
                                                                                 wholeFrame＝client 依幀號跳號合成的回報**份數**（收到的欄位都是 0）：每次沒收齊就換幀都有
                                                                                 一份——收到一部分才放棄的那一幀也有（它另外算一筆 failed），而連續好幾幀沒到只有一份。
                                                                                 所以它不是「一個封包都沒到的幀數」，那個數看 client `gate 10s` 的 whole；
                                                                                 fec＝目前的 FEC 百分比。只是計數，不影響自動位元率。
                                                                                 elevatedUse（2026-11-14）＝recovered 之中缺的 data 片數超過基準 FEC 的 parity 片數的（基準一定
                                                                                 救不回；下界）；nearMiss＝failed 之中 FEC 再高一級（+10%、上限 40%）、多送的 parity 全到就夠
                                                                                 還原的（上界；已在上限時恆 0）。episode 段只在 FEC 高於基準時出現，欄位同
                                                                                 `[VIPLE-FEC] VR episode`。FEC 停在高檔不動時（遠端場次常見）沒有變動行，就看這一段

規則（client；host 開了 vr_multilink_repair_rtt、而且只有一條連線在送影像時）
[VIPLE-VR-SESSION] repair options: rtt=offer|off hold=auto|N ms ab=N s idle=auto|fixed|frame|learned|size ahead=on|off
                                                                              ← 協商了多連線的 VR session 開始時一行：client 這一邊的選項（rtt=offer＝願意用新規則，
                                                                                 用不用由 host 決定；hold＝等待上限；ab／idle／ahead 是開發用的命令列選項）
[VIPLE-VR-REPAIR] nack … (…)[ SEND FAILED] eta=15.6 idle=8.3                 ← 照新規則送出的回報：這份回報用的 eta、這個 block「多久沒有新封包才回報」（毫秒）
[VIPLE-VR-REPAIR] nack frame=F block=0 have=0/0 (data 0) attempt=1 (whole frame missing behind frame N) eta=…
                                                                              ← 預先回報：第 N 幀報過之後，替它後面整幀沒到的第 F 幀送的（total＝0）
[VIPLE-VR-REPAIR] skipped frame=F block=B (too late to ask|after a loss): try x ms, cap y ms, have=N/D
                                                                              ← 沒回報就放棄：too late to ask＝現在報也趕不上期限；after a loss＝剛放棄過前面的 block，
                                                                                 intra refresh 還沒到，這段時間不回報、不等（從那一輪第一次放棄起算「最短往返＋一個幀週期
                                                                                 ＋2 ms」，中間再放棄的不延長）。和 gave up 共用節流（每場前 30 筆、之後每 20 筆一筆）
[VIPLE-VR-REPAIR] skipped frame=F (+N whole frames missing behind it: too many to repair in time): cap … ms, about N pkts/frame, pkt gap N us
                                                                              ← 後面整幀沒到的幀多到補不完：這一段全部不補、不等，立刻放棄
[VIPLE-VR-REPAIR] rtt: paused N ms (level L)                                  ← 保險觸發：回報過卻連續救不回，新規則暫停這麼久（期間不回報、不等）；level＝退避的級數
[VIPLE-VR-REPAIR] ab -> rtt|legacy frame=N                                    ← --vr-repair-ab：換邊（從 legacy 開始）
[VIPLE-VR-REPAIR] ab: arm=rtt|legacy secs=N on=NN% lost=N (nacked=N unasked=N whole=N) repaired=N used=N nack=N spurious=N late=N tooMany=N fixMs avg=… max=…
                                                                              ← --vr-repair-ab：剛結束的那一邊的小結（串流結束時再印最後那一邊）。nack＝送出的回報；
                                                                                 spurious＝報早了的回報：報完、補包還不可能到（距第一份回報不到一個最短往返），這個 block
                                                                                 自己的封包又到了，每個 block 只算一次。之後補包有沒有用上不看——真的缺包、只是報早了的
                                                                                 也算；要數「整份白報」用 repaired − used。late／tooMany 同下一行；
                                                                                 fixMs＝第一份回報到收齊（含補包沒用上、自己收齊的 block）
[VIPLE-VR-LINK] hold 10s: …原樣… | rtt eta=… try=… cap=… idle=… late=N afterLoss=N tooMany=N spurious=N used=N ahead=N fixMs avg=… max=… hist=a/b/c/d/e/f held hist=a/b/c/d/e/f
                                                                              ← 照新規則跑過的視窗才有這一段。eta／try／cap／idle＝最近一次用的值（毫秒）；
                                                                                 late／afterLoss＝沒回報就放棄的兩種（同上面的 skipped）；afterLoss 成串出現＝連續好幾幀都受損
                                                                                 （成串掉包），每放棄一次之後暫停裡的兩三幀都不補；tooMany＝後面缺太多幀而整段不補的次數；
                                                                                 spurious＝報早了的回報（定義同上一行的 ab 小結）；used＝回報之後才到、而且被採用的**封包**數
                                                                                 （gate 10s 的 used 是 block 數）；ahead＝預先回報的份數（已含在 nack 裡）；
                                                                                 fixMs 與 hist＝第一份回報到收齊（≤8／≤12／≤16／≤20／≤25／>25 ms；含自己收齊的 block）；
                                                                                 held hist＝被壓住的幀從它第一個封包到達到放行 ≤4／≤8／≤12／≤17／≤25／>25 ms

規則（server）
[VIPLE-VR-LINK] vr_multilink_repair_rtt needs vr_multilink_repair and vr_multilink_ctrl = enabled - it stays off   ← warning：只設了主開關
[VIPLE-VR-LINK] link features: … repairRtt=on|off (client offered 0x07, server … repairRtt=enabled|disabled)       ← 見上面的 link features
[VIPLE-VR-REPAIR] nack frame=… eta=N -> …／[VIPLE-VR-REPAIR] 10s: … | rtt=N ageMaxMs=…                             ← 見上面兩行的說明
```

- 沒開主開關的 host、舊 host、兩條以上連線在送影像：只有「量測」那幾行，`rules=legacy`、`rr=0`、`latchSkip=0`，
  `hold 10s` 沒有 ` | rtt …` 那一段。
- 開發用的故障注入 `vr_multilink_fault` 的 `d<linkId>:<ms>` 現在也把這條連線收到的回報晚這麼久才處理（之前只有
  PONG 晚兩趟、補包只晚一趟，本機模擬會高估補包趕得上的機率）。延後排在去重之後：同一則控制訊息兩條連線各送
  一份時，被延後的那條若先收到，整則訊息就照它晚處理（另一條的那一份被當成重複）——兩條連線的場次不要拿它量
  「控制訊息走快的那條」的時間。

### 5b-6. 頭盔端管線的量測（2026-10-11）

PCVR 走真 XR 時 client 這一側的量測：一律開著、不改變任何一格的呈現，既有欄位的定義、位置、數值都不變，只在既有行的
行尾加欄位、另加幾種新行。之後要調頭盔端管線的每一步都拿它們當儀表。

```
同場切換（§VR-LATCH A/B）
[VIPLE-VR-LDIAG] client cfg: …原樣… abSec=N                                   ← 既有欄位，現在印的是實際生效的值：`--vr-latch-ab <秒>`（dev，0 或 20～600；只覆寫這一次、
                                                                                 不存設定，0＝這一場不切換）優先，沒帶才用保存的 `vrlatchabsec`
[VIPLE-VR-LDIAG] ab: N switches are armed and will toggle together: latchRelatch, latchWait
                                                                              ← warning，bring-up 時一次：開了同場切換、會跟著切的開關卻有兩個以上——分不出是誰的效果，
                                                                                 要比哪一個就只開那一個。名單裡可能出現的名稱：latchRelatch、latchWait、latchFlight（5b-7）
[VIPLE-XR] 10s video …原樣… ab=<0|1|m>                                        ← 行尾新增（開了同場切換才印）：這個視窗 99% 以上的格跑在哪一邊；m＝兩邊混在一起（換邊落在
                                                                                 視窗中間），不拿來比。這一行的 10 秒視窗是它自己的計時，但和 [VIPLE-VR-MTP10]／[VIPLE-VR-LDIAG]
                                                                                 的視窗一樣從第一格起算，整場只差幾格，所以平常和同一輪的 LDIAG 標的是同一邊：每一邊的最後
                                                                                 一個視窗標那一邊，換邊後的第一個視窗標新的那一邊（還沒穩下來的那一個，比的時候照樣丟掉）。
                                                                                 兩種視窗差到 1% 以上（120 Hz 是 12 格）的時候，換邊的那個視窗才會標 m

frame loop（XR 桌面也有）
[VIPLE-XR] 10s frames=… …原樣… stale=N discarded=N                            ← 行尾新增：這 10 秒 xrBeginFrame 回 XR_FRAME_DISCARDED 的次數（正常是 0）
[VIPLE-XR] xrBeginFrame returned XR_FRAME_DISCARDED (N so far)                ← warning，一場最多 10 行：前一格 begin 之後沒有 xrEndFrame 就又 begin，runtime 把前一格作廢。
                                                                                 它是成功碼，流程照常；以前只檢查失敗碼，這個結果看不到
[VIPLE-VR-XRLOOP] 10s order=legacy | wakePhase p50/p95/max=…/…/… us | latchLead p50/p05=…/… ms endLead p50/p05/min=…/…/… ms | span p50/p95/max=…/…/… us | beginCall max=… us endCall p50/p95/max=…/…/… us | ahead p50/min/max=…/…/… ms[ (approx)] | waitShort=N | chain dec/render/slack/lead p50=…/…/…/… ms sum=… ms | tail p50/max=…/… us logCost ldiag/loop/stats=…/…/… us statsBy xr/video/pcvr/input=…/…/…/… us[ ab=<0|1>]
                                                                              ← PCVR，每 10 秒一行，和 [VIPLE-VR-LDIAG] 10s 同一格印、排在它後面（視窗與 ab 都相同）。
                                                                                 每第 6 個視窗兩行中間隔著一行 [VIPLE-VR-LDIAG] 60s gpu-by-phase，所以要把兩行配成一對就找
                                                                                 「前一行 LDIAG 10s」，不要找「上一行」。相位是 LDIAG 相位。
                                                                                 order＝frame loop 的呼叫順序，目前固定是 legacy；
                                                                                 wakePhase＝xrWaitFrame 返回的相位（預期：120 Hz 約 4840，也就是距 vblank 0.22 ms）。p50 是
                                                                                 環狀的中位數；p95、max 是從 p50 往晚的方向數的，不折回——晚到繞過格點的那一格會讓 max 超過
                                                                                 一個週期（例：p50 4840、max 8540＝有一格晚了 3.7 ms 才返回），而不是折成一個很小的數字。
                                                                                 晚超過半個週期的分不出是晚還是早，那種格看 ahead 的 min；
                                                                                 latchLead／endLead＝挑影像／xrEndFrame 返回的那一刻，到這一格的預測顯示時刻還有多久
                                                                                 （p05、min＝最晚的那幾格；預期延後 6 ms 時 latchLead 約 22.3 ms）；
                                                                                 span＝xrWaitFrame 返回到 xrEndFrame 返回（SteamVR 自己記的 ApplicationTime CPU 最貼近這一段）；
                                                                                 beginCall／endCall＝xrBeginFrame、xrEndFrame 這兩個呼叫本身花多久；
                                                                                 ahead＝這一格的預測顯示時刻 − 返回當下，逐格的值（`10s pcvr` 的 predictAhead 是平滑過的）。
                                                                                 max 多出一個週期＝runtime 把預測往後推了一格；沒有時間換算擴充時是估計值，標 (approx)
                                                                                 （有擴充、某一格卻換不出來時，那一格的 wakePhase／latchLead／endLead／ahead 都不記）；
                                                                                 waitShort＝相鄰兩次 xrWaitFrame 返回的間隔不到半格的次數（正常是 0）；
                                                                                 chain＝延遲鏈：dec（解碼：DU 進佇列到解出）＋render（影像 render thread 開始處理到 GPU 做完）
                                                                                 ＋slack（GPU 做完到挑影像，可以是負的）＋lead（挑影像到預測顯示時刻）各自的 p50 與四項的和。
                                                                                 沒有含的只有解碼幀轉手與在 mailbox 裡等的時間。這個視窗沒有樣本的那一項印 `-`（沒有解碼樣本的
                                                                                 dec；一張新影像都沒挑到時的 render 與 slack；預測顯示時刻都換算不出來時的 lead），少任何一項
                                                                                 sum 也印 `-`——不會印成一條少了幾毫秒、看起來正常的鏈。
                                                                                 **同一場裡比延遲看 chain**，不要看 [VIPLE-VR-MTP10] 的 p50（鎖相開著時它只會一次跳半個週期）；
                                                                                 tail＝上一格的 xrEndFrame 返回到這一格呼叫 xrWaitFrame——frame thread 在兩格之間記帳、印 log、
                                                                                 處理事件花多久（預期 p50 約 0.2 ms）。它吃掉的是「回到 xrWaitFrame 到下一次放行」的餘裕
                                                                                 （頭盔上 p50 約 1.7 ms、最少約 1.1 ms）：max 接近這個數字＝那一格晚放行，量測本身擠到呈現了。
                                                                                 2026-10-17 頭盔 B1（每眼 2160）：p50 約 70 µs、印 10 s 行那一格的 max 常 0.9 ms 以上、一次 1.43 ms。
                                                                                 §VR-LOGSPLIT（2026-10-18）起兩組 10 s 行錯開在不同格印：這一格印了 LDIAG／XRLOOP 這一組，
                                                                                 maybeLogStats 那一組（[VIPLE-XR] 10s、10s video、pose、input）滿了也留到下一格；
                                                                                 logCost＝印 10 s 行時 xrEndFrame 之後各組花多久：ldiag＝pcvrLatchDiagLog（這一次的）、
                                                                                 loop＝pcvrLoopDiagLog、stats＝maybeLogStats 印的那一格（這兩個是上一次的，印這一行時還沒量完）；
                                                                                 §VR-LOGASYNC（2026-10-18）起這幾組 10 s 行（含 [VIPLE-VR-MTP10]）frame thread 只組字串，交給另一條執行緒
                                                                                 呼叫 SDL_LogInfo（log 時間戳記會晚幾毫秒）；logCost 量的只剩排序與組字串。佇列滿了（64 行）會丟、
                                                                                 結束時印 `[VIPLE-VR-LOGASYNC] dropped N line(s) (queue full)`；
                                                                                 statsBy＝stats 拆成四段：[VIPLE-XR] 10s（含 cpu 排序）、10s video（XrVideo::takeStatsDeferred：只量換出資料，排序與組字串在 log 執行緒）、
                                                                                 pcvr＋POSEERR（POSEERR 同樣只換出資料）、input（也是上一次的值）；
                                                                                 每 10 秒印這幾行的那一格工作最多，它的 tail 算在**下一行**的 max 裡；只算緊鄰的兩圈
                                                                                 （session 沒在跑、xrWaitFrame／xrBeginFrame 失敗的圈之後那一格不算）

逐張的晚到計數（PCVR；不看分類器的基準）
[VIPLE-VR-LDIAG] 10s …原樣…[ wait=…] | events=N stride=N waitNew=N waitBy(us<250,500,750,1000,1500,2500,4000,+)=n,n,n,n,n,n,n,n waitSlots(1,2,3+)=n,n,n resc=N rescBy(us<250,500,750,1000,1500,+)=n,n,n,n,n,n flip=N[ | flight=…（5b-7）][ ab=<0|1>]
                                                                              ← 行尾新增（排在 wait=… 之後、ab= 之前）。
                                                                                 events＝多出來的重複顯示格數＝lateShift＋early＋stride×(late＋gap)。**流暢度看它**：late／lateShift／
                                                                                 early 怎麼分要靠分類器的基準，基準要連 120 張正常才更新，每場開頭與事件多的場次可能整場停在
                                                                                 另一邊（晚到的影像全記成 early、lateMax 是 0），這個總和不受影響；
                                                                                 stride＝串流一幀佔幾個顯示格（全速 1、半速 2）；
                                                                                 下面幾欄用「等待格」（已經輪到下一張影像、它卻還沒發布的重複格）與影像的送出時刻，不看基準：
                                                                                 waitNew＝有等待格之後才顯示的新影像張數；waitBy＝它比最後一個等待格的 latch 晚多久才發布
                                                                                 （µs，分八格）；waitSlots＝它等了 1／2／3 格以上；
                                                                                 resc＝其中在那個 latch 當下已經送出的（GPU 工作都送出去了，比 latch 早 150 µs 以上）——那一格就
                                                                                 發布的話顯示得到；rescBy＝它們晚多久（前兩格≈多等一下就等得到的張數）；
                                                                                 flip＝沒有等待格、但上一格的 latch 當下已經送出的新影像——一送出就發布的話會早一格顯示、搶掉
                                                                                 前一張的格（半速＋補幀時搶掉的是合成的那一格）。它數的是張數，不是會多搶的格數：整條對位
                                                                                 晚一格的那段期間，每一張都在上一格的 latch 之前就送出了，所以每一張都算一次（數字會接近
                                                                                 影像的張數）——那種狀態下一送出就發布只是整條早一格、少一個重複格。數字大＝對位停在晚的
                                                                                 那一邊；要不要做提早發布只看 resc。
                                                                                 讀法：waitBy 落在後面幾格（≥2500）的不一定是晚到，前一張提早搶格之後照原本節拍來的下一張也
                                                                                 落在那裡——不拿 waitBy 的總數當晚到張數，看前面幾格的形狀。waitNew − resc 裡有一塊是補包拖晚的幀，
                                                                                 大小看同一輪 [VIPLE-VR-MTP10] 的 latchSkip。frame thread 沒回報的格之後的那一張、開場的第二張
                                                                                 影像不計。自洽：rescBy 各格相加＝resc；waitBy、waitSlots 各格相加＝waitNew；resc ≤ waitNew

影像 render thread（XR 桌面也有；沒有顯示格點時相位與比例印 -。顯示格點只有 PCVR、而且那一格的預測顯示時刻換算得出來才有：
                   沒有時間換算擴充、或那一格換算失敗時，那幾張影像不記相位——不拿「返回後兩個週期」的估計值充數）
[VIPLE-XR] 10s video …原樣… | mbox p50/p95=…/… ms swWait p95/max=…/… ms swNotOk=N rel max=… us | sub/done p50=…/… us coll=P% queued=P%[ synthSub/synthDone p50=…/… us][ ab=<0|1|m>]
                                                                              ← 行尾新增。mbox＝解碼幀在 mailbox 裡等多久（放進去到影像 render thread 取出；延遲鏈沒有含的
                                                                                 那一段。補幀開著時影像 render thread 還在做補幀那一批，新的一幀進不來，p95 會比較長）。
                                                                                 只記畫出來並發布的那幾張：沒有 meta 被丟的、stall 測試丟掉的、acquire／render 失敗的幀不在
                                                                                 裡面（它們算在同一行的 noMetaDropped／stallDropped／errors）；
                                                                                 swWait＝xrWaitSwapchainImage 這個呼叫花多久；swNotOk＝它回的不是 XR_SUCCESS 的次數（等滿
                                                                                 100 ms 回 XR_TIMEOUT_EXPIRED 也算；正常是 0。只量，流程不看它）；
                                                                                 rel＝xrReleaseSwapchainImage 這個呼叫的最大值；
                                                                                 sub／done＝送出（這張影像最後一筆 GPU 工作送出去）與 GPU 做完的相位（LDIAG 相位）的 p50；
                                                                                 coll／queued＝送出的相位換成 vblank 相位後落在 2.0～3.6 ms（做到一半會被頭盔合成器插隊）
                                                                                 ／3.6～5.2 ms（排在合成器後面）的比例——不必擷取 gpu-trace 就看得到的合成器干擾。這兩段是
                                                                                 全速量的（半速＋補幀時被擋的那一段早 0.25～0.5 ms）；顯示不是 120 Hz 時印 -；
                                                                                 synthSub／synthDone＝補幀開著時，補幀那一批送出與做完的相位。
                                                                                 這四個相位的 p50 是**環狀的中位數**（見下面第二點），不是照數值的大小取的

每個 pass 的 GPU 時間（PCVR）
[VIPLE-VR-PASS] 60s convert0:n/avgUs/minUs/maxUs[ convert1:…] direct:… unwarp:… down8:… down16:… flow:… combine:…[ other:…]
                                                                              ← 影像 render thread 每 60 秒一行，只列這 60 秒有樣本的名稱（不分同場切換的哪一邊）。每一欄＝
                                                                                 次數／平均／最小／最大（µs）。convert<n>＝解碼出來的影像轉成 RGB（libplacebo 的 pl_render_image；
                                                                                 n 是它在那一次算繪裡的第幾個 pass，3 以上併在 convert3；補幀開著時每張影像做兩次）；
                                                                                 direct＝沒有注視點時直接從 YUV 畫的真幀（§VR-YUV-DIRECT，取代 convert0／convert1；補幀開著時
                                                                                 每張影像做兩次）；
                                                                                 unwarp＝注視點還原；down8／down16＝補幀用的 1/8、1/16 縮圖；flow＝位移估計（粗、細兩層記在
                                                                                 一起）；combine＝補幀的合成；other＝認不得的 pass（不該出現）。
                                                                                 數字是 libplacebo 每個 pass 本來就帶的 GPU 計時，這裡只是接出來：被頭盔合成器插隊的那一次會含
                                                                                 被擋住的時間（看 min 與 avg 差多少）；結果晚幾格才查得到，個別樣本可能重複或漏掉，60 秒的平均
                                                                                 與極值可以用。
                                                                                 行尾 `eyes=2 (per draw, each eye drawn separately)`＝一卡一眼的場次（2026-12-20）：convert／unwarp／
                                                                                 down8／combine 每隻眼各畫一趟，次數是單顯卡的兩倍、時間是一趟的；要整張的時間就乘 2，
                                                                                 或看 `slots 5s` 的 synth gpu
[VIPLE-VR-PASS] pass timers unavailable on this driver                        ← 開場 60 秒一筆結果都沒有（這顆驅動的佇列不支援時間戳查詢），只印一次

decoder 執行緒（VR 走真 XR 才有）
[VIPLE-VR-DECPOLL] 10s frames=N recvWait p50/p95/max=…/…/… us polls=N pollUs=0 mixed=0
                                                                              ← decoder 執行緒自己每 10 秒印（視窗和別的行不是同一個）。frames＝這 10 秒取到的解碼輸出幀數；
                                                                                 recvWait＝取到輸出的那一刻，距最近一次把輸入交給解碼器多久。沒有輸出、也沒有新輸入時迴圈睡 1 ms
                                                                                 再問，所以這個數字是 1 ms 一格的（預期多數落在 1.1 ms 附近、少數 2.1 ms）；polls＝這樣去睡的次數；
                                                                                 pollUs＝輪詢的間隔（目前沒有另外設，固定印 0）；mixed＝這個視窗裡間隔有沒有變過（目前固定 0）

自測
[VIPLE-XR-PROBE] selftest-latch <PASS|FAIL> <案例> (…)                        ← `xr-probe --selftest-latch` 現在依序跑八個純邏輯 header 的自測、一共 134 個案例
                                                                                 （前三個 header 的 71 個是 5b-6 這一批的，輸出不變；xrflight.h 26 個與 xrguard.h 14 個是 5b-7 加的；
                                                                                 xrasynclog.h 2 個是 §VR-LOGASYNC 的：`logasync-order-flush`（照順序、stop 印完、長行、stop 後重起）、
                                                                                 `logasync-drop-full`（印的執行緒卡住時佇列滿了丟、計數、stop 補一行））。
                                                                                 playerformat.h 15 個與 playersync.h 6 個是 §VR-PLAYER 的（檔名標記、名稱來回、判斷順序、中繼資料、
                                                                                 每眼比例；24／25／30／60／120 fps 的格數分布、時鐘抖動下的鎖相、交出／丟掉／等待的判斷）。
                                                                                 xrlatchstats.h：原有的 27 個（輸出不變），加上 `latch-wait-…`／`latch-flip-…`／
                                                                                 `latch-half-wait-…`／`latch-half-flip-…` 15 個（不看基準的晚到計數：差一點、真的晚、150 µs 的
                                                                                 邊界、半速、基準過期、兩張擠在同一格、沒有送出時刻、分格的邊界、隨機腳本的自洽）；
                                                                                 xrphase.h 的 19 個：`phase-…` 17 個（LDIAG 相位 ↔ vblank 相位、120 Hz 的判斷、交出相位的
                                                                                 分類、延遲鏈與 events 的算式，以及相位的環狀中位數：橫跨接縫的一群、整群轉任何角度、
                                                                                 散滿整圈的視窗、離群值、不折回的 p95／max、邊界）、`rank-scan-matches-sort`（10 秒行那些
                                                                                 分位數的取法，逐一和排序的結果比對）與 `ab-window-side`（同場切換時一個視窗算哪一邊）；
                                                                                 xrvideostats.h 的 10 個：`video-…` 7 個（`10s video` 行尾那一段：空的視窗、全速、補幀那一批
                                                                                 橫跨接縫、沒有顯示格點、別的更新率、分位數的位置、視窗的輪替）與 `pass-…` 3 個
                                                                                 （[VIPLE-VR-PASS]：pass 的名稱怎麼認、60 秒那一行、沒有計時只說一次）；
                                                                                 xrflight.h 的 20 個（`flight-…`，§VR-LATCH-FLIGHT 的判斷：四個條件各自的邊界與先後順序、
                                                                                 半速＋補幀逐格、印 10 秒行的那一格、開場、顯示紀錄跟著 frame thread 走一段、GPU 時間
                                                                                 典型值的估計、10 秒行那一段的計數與字串）；
                                                                                 xrguard.h 的 12 個（`guard-…`，runtime 防護：基準從哪一秒起算、兩種觸發、只偏高一秒、
                                                                                 另一邊發生的不算、冷卻加倍到上限、次數上限、漏幀的 10 秒視窗、嚴格大於的邊界）
```

- 相位有兩種座標：這份文件裡 `latchPhase`、`gpu-by-phase` 與這一節新增的相位欄位都是 **LDIAG 相位**（原點是預測顯示時刻的
  格點）；頭盔上 gpu-trace 的時間軸是 **vblank 相位**。在 Steam Frame 的 120 Hz 量到預測顯示時刻落在 vblank 之後 3.716 ms，
  所以 vblank 相位＝(LDIAG 相位＋3716) 對週期取餘（例：latch 的 LDIAG 相位 2750 µs＝距 vblank 6.47 ms）。這個常數只量過
  120 Hz，別的更新率不適用。
- 相位是環，`sub`／`done`／`synthSub`／`synthDone`（與 `[VIPLE-VR-XRLOOP]` 的 `wakePhase`）的 p50 取的是**環狀的中位數**：
  到所有樣本的環上距離總和最小的位置，也就是前半圈、後半圈各有一半樣本的那一點（做法：把環從這個視窗的中心的
  正對面切開，再照順序取中間那一筆）。不可以照數值的大小取——影像做完的相位散滿整圈、補幀那一批做完的時刻又正好
  橫跨 0／週期的接縫，照數值取的中位數看接縫落在哪裡會差一到四毫秒（拿既有場次的資料重建：`done` 差 0.8 ms 上下，
  `synthDone` 多數視窗差 1 ms 以上）。資料散得很開時這個數字每個視窗會差幾百微秒，比兩邊時看多個視窗的中位數。
  `latchPhase` 是既有欄位，仍是照數值取的（它只擠在一小段，沒有差別）。

### 5b-7. 等在途的幀（§VR-LATCH-FLIGHT，2026-10-11）

PCVR 的 frame thread 挑影像之前，如果有一張串流影像已經送進 GPU、只差一點就做完，多等它最多 `vrlatchflightms` 毫秒
（保存鍵，0～1.0，預設 0＝關；`--vr-latch-flight <ms>` 只覆寫這一次、不存設定）。**已實作、預設關；還沒有經過正式建置，
也還沒有在頭盔上跑過**——判斷條件與驗收場次見 `steam_frame_client.md`「頭盔端管線下一輪」裡「等在途的幀」那一項。
沒設定時下面這些行與欄位都不出現、既有各行逐字不變，唯一的例外是 `client cfg` 行尾固定多一欄。

```
[VIPLE-VR-LDIAG] client cfg: …原樣… abSec=N flight=F ms                       ← 行尾新增（一律印）：flight＝這一場的設定值（毫秒；`--vr-latch-flight` 優先）。
                                                                                 設了 flight 時 `latchWait=` 印 0.00：§VR-LATCH-WAIT 不作用，兩種等待不疊加
[VIPLE-VR-LDIAG] latch flight F ms ignored: <原因>                             ← warning：設定了卻不作用。bring-up 時印的兩種是整場不作用——
                                                                                 `timed waits on this platform are too coarse`（Windows：定時等待是毫秒級的）、
                                                                                 `the latch delay of D ms leaves no room before the 6.5 ms limit`（延後＋0.1 ms ≥ 6.5 ms）。
                                                                                 跑起來之後印的 `the display period is P us, not 120 Hz (…)` 一場最多一次：連續 600 格的
                                                                                 顯示週期不在 8.17～8.50 ms。那個 6.5 ms 只在 120 Hz 量過，別的更新率一律不等；
                                                                                 每一格都重新判斷，回到 120 Hz 就照常作用
[VIPLE-VR-LDIAG] latch wait ignored: latch flight is set                       ← warning，bring-up 時一次：同時設了 `vrlatchwaitms`（而且補幀沒開），它不作用
[VIPLE-VR-LDIAG] flight paused N s (predictAhead … ms, missed N)               ← warning：runtime 防護觸發。規則同 `wait paused`：predictAhead 連 2 s 高過基準半個週期
                                                                                 （基準＝bring-up 3 s 之後看過的最小值），或 10 s 內 XR 漏 3 幀 → 暫停 N 秒（60 起每次加倍、
                                                                                 上限 480），到時自動恢復、不另外印。同場切換的另一邊、暫停期間發生的不算。
                                                                                 這一行在觸發的那一格送出去（xrEndFrame）之後才印
[VIPLE-VR-LDIAG] 10s …原樣… flip=N | flight=F ms waited=N got=N timeout=N gate=N far=N noRoom=N wait p50/max=…/… us guard=<ok|paused> busy=N gTyp=… us quick=N toLate p50/max=…/… us missBy p50/p90/max=…/…/… us n=N unk=N farBy p50/p90/max=…/…/… us n=N unk=N[ ab=<0|1>]
                                                                              ← 行尾新增（排在 flip= 之後、ab= 之前；設了 `vrlatchflightms` 才印，整場不作用時照印、數字都是 0）。
                                                                                 視窗和這一行的其他欄位相同，ab 也是同一個。
                                                                                 flight＝實際生效的上限（整場不作用、或這個視窗最後的顯示不是 120 Hz 時 0.00）；
                                                                                 waited＝這 10 秒等了幾格（＝got＋timeout）；got＝等到新影像的格數；**got − quick 是主指標**
                                                                                 ——不等就會重複上一張、它晚一格才出現的影像（quick 見下面）；timeout＝等到截止時刻的；
                                                                                 gate／far／noRoom／busy 只數「有一張在途、卻因為那個條件沒有等」的格，照這個順序判斷，
                                                                                 兩個條件同時不成立時記前面那一個：
                                                                                 gate＝這一格不是重複格——最新發布的那一張還沒顯示過，或半速時它才顯示了一格（補幀開著時
                                                                                 那一格要顯示合成的那一半，等到新影像會把它跳掉）；
                                                                                 far＝剛送出，照典型的 GPU 時間（gTyp）上限之內做不完；或送出之後已經超過 gTyp＋16 ms
                                                                                 還沒做完（當成卡住，不等）；
                                                                                 noRoom＝離「xrWaitFrame 返回後 6.5 ms」不到 20 µs（延後量太大，或顯示不是 120 Hz），
                                                                                 或這一格的 xrWaitFrame 擋住不到 150 µs 就返回（上一格晚回，這一格返回的時刻本身就晚，
                                                                                 等滿會超出量過的範圍）；
                                                                                 busy＝本來會等，但這一格在 xrEndFrame 之後要印 10 秒行，所以沒等（那一格回到 xrWaitFrame
                                                                                 本來就最晚）。用兩個 10 秒視窗的起點往前看一個顯示週期預測，每個視窗有 2～4 格受影響，
                                                                                 這個數字是其中本來會等的；
                                                                                 wait p50/max＝等過的那幾格實際等了多久（等到的也算；一次都沒等印 0/0），從判斷點起算——
                                                                                 判斷點在延後睡醒、控制器快照之後，所以不能拿「6.5 ms − 延後」去減它；
                                                                                 guard＝印這一行的當下防護是不是暫停中；
                                                                                 gTyp＝frame thread 最近一次判斷時用的 GPU 時間典型值：影像 render thread 每 64 張取一次
                                                                                 「送出 → 做完」的中位數、和舊值做 1／4 的平滑，夾在 300～5000 µs，起始 1500（0＝還沒判斷過）；
                                                                                 quick＝got 裡等不到 150 µs 就等到的。判斷點到挑影像之間本來就還有 0.1～0.15 ms，
                                                                                 這種多半不等也趕得上這一格，所以效果看 got − quick（quick 也會含少數真的救回的，偏保守）；
                                                                                 toLate p50/max＝逾時的那幾次醒來比截止時刻晚多少（定時等待準不準；2026-10-17 頭盔上 max 77～253 µs）；
                                                                                 missBy（2026-10-18，量測）＝逾時的那一張後來發布的時刻 − 截止時刻：差多少才等得到；
                                                                                 farBy＝判成 far（照 gTyp 上限內做不完；卡住的那一種不算）的那一張發布的時刻 −（判斷時刻＋上限），
                                                                                 0＝其實上限內就做完了（F3 估得太保守）。p90 是第 n*9/10 個；n＝對到的筆數；unk＝50 ms 內在
                                                                                 發布紀錄裡找不到（只留 64 張，或那一張沒發布），或還沒對到就又記了新的一筆
```

- 開著時既有欄位的定義不變，數值會跟著變：等過的那幾格晚一點才挑影像（最多晚一個上限），所以 `wake2latch` 的 max、
  `[VIPLE-VR-XRLOOP]` 的 `span max` 變大、`endLead min` 變小；被救回的影像在 `slackPub` 由最後幾格搬到第 0 格（生效的直接
  證據）；`resc`／`rescBy` 變小（被救回的不再有等待格）——預測救得到幾張要看關的那一邊的 `rescBy`；送給 host 的 LATCH slack
  對被救回的影像是很小的正值。
- `got` 略為低估：截止時刻剛好落在「影像已經交還給 runtime、還沒發布」的那幾十微秒時記成 timeout，那一格其實挑得到它。
- 影像那一側的 GPU 工作卡住時（等超過 1 秒才判定，接著 session 當成 lost），在途的標記會一直掛著；送出之後超過
  gTyp＋16 ms 的那一張不再等（記在 `far`），所以只有最初那十幾毫秒的一兩格會等滿。
- 同時設了 `vrlatchwaitms` 與 `vrlatchflightms` 時，一行裡有兩組 `waited=`／`timeout=`（前一組是 §VR-LATCH-WAIT 的，恆為 0）：
  解析 flight 的欄位要從 ` | flight=` 之後找。

### 探測的開始與結束行

`cli/probeutil.cpp`（`beginProbe`／`finish`）。tag 依動作而定：`xr-probe` → `[VIPLE-XR-PROBE]`、`v4l2-probe` →
`[VIPLE-V4L2-PROBE]`、`decode-bench` → `[VIPLE-V4L2] bench:`。

```
[VIPLE-XR-PROBE] xr-probe: VipleStream <版號> <平台> pid=<pid>            ← 平台例：linux-arm64 flatpak、winnt-x86_64 plain、
                                                                          linux-x86_64 plain (running on arm64)
[VIPLE-V4L2] bench: decode-bench: VipleStream <版號> <平台> pid=<pid>
…
[VIPLE-V4L2-PROBE] v4l2-probe: done rc=<rc> json=<JSON 路徑>
[VIPLE-XR-PROBE] xr-probe: done rc=15 json=(none)                         ← JSON 寫不出來：只有原本 rc=0 才改成 15
```

每個探測一定有一對開始／結束行；只有開始行代表行程在探測中途被殺或崩潰（v4l2 ioctl、`xrCreateInstance` 卡死時看
最後一行停在哪）。stdout 的第一行是 `<action>: VipleStream <版號> <平台>`，stderr 的最後一行是 `json: <路徑>`。

### `[VIPLE-SF-ENV]` —— 執行環境摘要

`backend/sfenv.cpp`（`logOnce`）、`streaming/session.cpp`。**只在 Linux 印**，其他平台是 no-op。

```
[VIPLE-SF-ENV] pkg=flatpak id=<app-id> runtime=<runtime ref> flatpak=<ver> [commit=<app commit 前 12 碼>] app=<版號> arch=<build>/<current>[(emulated)] host-os=<ID>/<VERSION_ID>[,variant=…][,build=…] runtime-os=<…> kernel=<…> devices=<…> fs=<…>
[VIPLE-SF-ENV] pkg=appimage|plain app=<版號> arch=<build>/<current>[(emulated)] os=<ID>/<VERSION_ID>[,…] kernel=<…>      ← 非 Flatpak 的第一行
[VIPLE-SF-ENV] session=<XDG_SESSION_TYPE> desktop=<XDG_CURRENT_DESKTOP> wayland=<WAYLAND_DISPLAY> display=<DISPLAY> qpa=<原始>[-><目前>] sdl=<原始>[-><目前>] gamescope=0|1(env=…,gamescope-0) steam-env=<N> video=[<node>:<sysfs name>,…] drm=[<driver>,…] xr-env=<XR_RUNTIME_JSON> xr-json=<路徑>(<source>,loader=0|1)|none
[VIPLE-SF-ENV] session: pkg=<…> arch=<…> os=<…> kernel=<…> gamescope=0|1 video=<N> drm=[<driver>,…] xr=<source>|none sdl-driver=<SDL 實際 driver>|none sdl-app-id=<SDL_APP_ID>|unset
```

- **何時印**：前兩行在啟動時印一次（SDL video driver 決定、DRM hooks 之後；`list` 動作不印）；探測動作在派發時印。
  `session:` 行接在 `[VIPLE-SESSION]` 之後，每場一次。
- **只收便宜的資訊**：讀 `/.flatpak-info`、os-release、sysfs、環境變數白名單、DRM driver 名稱、OpenXR runtime JSON
  路徑；不 dlopen Vulkan、不對 `/dev/video*` 做 ioctl。完整版（Vulkan 裝置、V4L2 QUERYCAP）只在探測 JSON 的 `env`。
- 未設的環境變數印 `unset`、空字串印 `""`；`qpa`、`sdl` 被 `main.cpp` 改寫過時印 `原始->目前`（例如 SSH 下
  `--help` 的 `unset->offscreen`）。
- `pkg`：`flatpak`／`appimage`／`plain`。`arch` 是 build／current，`(emulated)`＝在 qemu 之類的模擬下執行。
- `host-os`／`runtime-os`：Flatpak 內 host 的 `/run/host/os-release` 與 runtime 的 `/etc/os-release`。
- `devices`、`fs`：`/.flatpak-info` 的 `[Context]`（`fs` 截到 240 字）。
- `gamescope=1`：`GAMESCOPE_WAYLAND_DISPLAY` 有值，或 `$XDG_RUNTIME_DIR/gamescope-0` 存在（Flatpak 要有
  `xdg-run/gamescope-0` 權限才看得到）。
- `steam-env`：`STEAM*` 環境變數的**個數**，名稱與值都不印（可能含 token）。
- `video`：sysfs 的 video4linux 節點（最多 16 個），不開裝置；`drm`：`WMUtils::getDrmDriverNames()`，Frame 預期 `msm`。
- `xr-json`：`XrRuntimeJson::resolveActive()` 的結果；`loader=0`＝OpenXR loader 自己找不到（Flatpak 內 host 的
  `~/.config/openxr`），`xr-probe` 會在行程內設 `XR_RUNTIME_JSON`。
- `sdl-driver`、`sdl-app-id` 在 session 開場時才現取（SDL 自己的值，不是 env）。Wayland 下 `sdl-app-id` 應等於 desktop id
  （Flatpak 是 app-id，其他是 `viplestream`），xcb 下是 `viplestream`；其他 Qt 平台（eglfs 等）`main.cpp` 不設，通常是 `unset`。
- **連帶變化**：Linux 啟動時 SfEnv 就會呼叫 `WMUtils::getDrmDriverNames()`（只開 render node，不牽涉 DRM master），
  所以 `[VIPLE-LNXFE] DRM driver probe` 從 M2a 起提前在啟動時出現，判讀 F6 時不要當成 session 內的探測。

### `[VIPLE-V4L2-PROBE]` —— `v4l2-probe`

`cli/v4l2probe.cpp`、`streaming/video/v4l2/v4l2caps.cpp`

```
[VIPLE-V4L2-PROBE] sysfs: N video node(s): video0="<name>" …
[VIPLE-V4L2-PROBE] nodes: N /dev/video* node(s), M /dev/media* node(s)[ (inside Flatpak)]
[VIPLE-V4L2-PROBE] device: <path> (--device)
[VIPLE-V4L2-PROBE] dev=<path> open=ok driver=<…> card="<…>" bus=<…> version=<x.y.z> caps=0x<…> m2m=1 mplane=0|1 legacyCaps=0|1 role=decoder|non-video-decoder|encoder|converter[ kind=stateful|stateless|mixed|unknown] coded=[<fourcc>,…][ otherCoded=[<fourcc>,…]]
[VIPLE-V4L2-PROBE] dev=<path> open=ok driver=<…> … m2m=0 role=not-m2m
[VIPLE-V4L2-PROBE] dev=<path> open=failed <errno> <stat> groups=[…][ hint=…]
[VIPLE-V4L2-PROBE] dev=<path> open=ok querycap=<errno> (not a V4L2 device?) <stat>
[VIPLE-V4L2-PROBE] dev=<path> coded=<fourcc>(<名稱>) flags=<…> size=<…> capture=[<fourcc>,…] profiles=[…] levelMax=<…> vr90=ok|no(need <level>) vr72=ok|no(need <level>) tiers=[…] minBufCapture(static)=N|?
[VIPLE-V4L2-PROBE] dev=<path> coded=<fourcc>(<名稱>) … s_fmt=<errno>|substituted(<fourcc>)
[VIPLE-V4L2-PROBE] dev=<path> decoderCmd stop=<…> start=<…> g_parm output=<…> capture=<…> queueCaps output=[…]|skipped(legacy-caps) capture=[…]|skipped(legacy-caps)
[VIPLE-V4L2-PROBE] dev=<path> header-test codec=<名稱> 1280x720 sourceChange=<ms>[(nextAu)]|none(<ms>ms) capture=<fourcc> WxH visible=<…> minBufCapture=N|? [expbuf=<…>] firstFrame=<ms> out=immediate|nextAu|drain errFlag=0|1 result=ok|frame-with-error-flag|<失敗原因>
[VIPLE-V4L2-PROBE] dev=<path> header-test codec=<名稱> 1280x720 … firstFrame=none[(<原因>)] result=no-frame|source-change-during-capture
[VIPLE-V4L2-PROBE] dev=<path> header-test codec=h264|hevc skipped: <原因>
[VIPLE-V4L2-PROBE] m2m decoders: N: <path> driver=<…> kind=<…>[(legacy-caps)] coded=[…] statefulVideo=[<codec>,…]; …
[VIPLE-V4L2-PROBE] stateful video decoder: yes (<path>=[<codec>,…]; …)                     ← 有 decoder 時才印這行或下一行
[VIPLE-V4L2-PROBE] stateful video decoder: no (no H264/HEVC/AV1/VP9 stateful decoder; the app's v4l2m2m path cannot use these decoders)
[VIPLE-V4L2-PROBE] no m2m decoder visible (<原因>)                        ← rc=13
[VIPLE-V4L2-PROBE] v4l2-probe: not available in this build (V4L2 needs Linux with <linux/videodev2.h>)   ← rc=10
```

- **decoder**＝m2m，且 OUTPUT 至少有一個 compressed 的**視訊**格式（`role=decoder`）。JPEG、MJPEG、PJPG、JPGL、DV、MPEG
  多工容器這類非視訊格式（kernel 會自動加 COMPRESSED 旗標）不算，列在 `otherCoded=[…]`；只有這類格式的節點是
  `role=non-video-decoder`（例如 mtk-jpeg、mxc-jpeg），不算 decoder。`legacyCaps=1`＝只宣告舊式 CAPTURE＋OUTPUT 旗標的 driver。
- `kind` 只看已知 codec 表內的格式：`stateful`、`stateless`（Request API）、`mixed`；只有表外格式（例如還沒查證的 AV1
  fourcc）時是 `unknown`，不預設成 stateful。`kind=stateless` 也算 decoder，但 app 的 v4l2m2m 路徑只能用 stateful。
- **app 能不能用，看 `stateful video decoder:` 那一行**（JSON 的 `summary.hasStatefulVideoDecoder`）：只有 H.264／HEVC／
  AV1／VP9 的 stateful decoder 算 `yes`；`statefulVideo=[…]` 是每個 decoder 的清單。stateless decoder 與 vicodec 的 FWHT
  讓結束碼是 0，這行卻是 `no`。G-α 的替代路徑條件與 PoC-0 看這一行，**不看結束碼**。rc=13 時沒有這行。
- `queueCaps`：`REQBUFS(0)` 只對 decoder 做；舊式旗標判定的節點印 `skipped(legacy-caps)`（`exclusive_caps=0` 的
  v4l2loopback 會被舊式旗標判成 m2m，REQBUFS 會打斷正在讀它的程式）。
- `vr90`／`vr72`：和 3456×1728 所需 level 比對（HEVC 90 Hz 要 5.2、72 Hz 要 5.1；H.264 90 Hz 要 6.0、72 Hz 要 5.2）。
- header-test 的 `sourceChange`：STREAMON 前只入列一份 AU。`<ms>(nextAu)`＝1 秒內沒等到 `SOURCE_CHANGE`，補送第二份 AU
  之後才等到；`none(<ms>ms)` 的數字是總共等了多久（1000 或 2000），之後照舊式流程繼續設定 CAPTURE（JSON
  `captureSetupWithoutSourceChange`）。
- header-test 的 `out=`（JSON `firstFrame.outputAfter`）：
  - `immediate`＝只有一份 AU、不 drain 就吐幀。**只有這個代表沒有額外的幀延遲**。
  - `nextAu`＝補送第二份 AU 才吐幀，串流時每幀至少多等一個幀間隔（90 Hz 約 11 ms）。第二份和第一份是同一張 IRAP
    （IDR／CRA），不是 P 幀，所以這是**樂觀的下限**。等 `SOURCE_CHANGE` 時已經補送過第二份的話，第一段出幀也記這個。
  - `drain`＝送 `DEC_CMD_STOP` 之後才吐幀；串流路徑從不 drain，照現況不能用。
  - `firstFrame=<ms>` 從 CAPTURE STREAMON 起算，不是單幀解碼延遲。
- `firstFrame=none(…)` 的括號：`(drained, no frame)`＝`DEC_CMD_STOP` 成功送出後仍沒有幀；`(source change, capture needs
  reconfig)`＝CAPTURE 串流中途收到 `SOURCE_CHANGE` 又拿到空的 LAST buffer，是解析度變更、CAPTURE 要重新配置；
  `(source change during capture)`＝收到 `SOURCE_CHANGE`、沒有 LAST；`(LAST without drain)`＝沒送 `DEC_CMD_STOP` 卻拿到
  LAST；沒有括號＝三段都逾時。沒有幀而且中途收到 `SOURCE_CHANGE` 時 `result=source-change-during-capture`，否則 `no-frame`。
- **真正的每幀延遲不看 header-test**（測試幀的 SPS 也不是 Sunshine 的串流參數）：以 `decode-bench <Sunshine 錄的樣本>
  --fps 90` 的 `lat p99` 與 `eagainMax` 為準（下一節）。每個 header-test 最壞約 4 秒。**header-test 失敗不改結束碼。**
- `open=failed`：看 errno、`<stat>`（mode／owner）與 `groups=`，SSH 下沒有 active seat 時可能拿不到 uaccess；
  `no m2m decoder visible` 的括號內會說明是沒有節點、開檔失敗、節點都不是 decoder，還是只有非視訊格式（JPEG 等）。

### `[VIPLE-V4L2] bench:` —— `decode-bench`

`cli/decodebench.cpp`。tag 是 `[VIPLE-V4L2]`，每一行都以 `bench: ` 開頭。

```
[VIPLE-V4L2] bench: input file=<檔名> codec=h264|hevc|av1 container=annexb|ivf aus=N keyframes=N WxH bytes=N[ truncatedTail=1]
[VIPLE-V4L2] bench: compare-sw reference=<decoder> frames=N grid=WxH step=N              ← --compare-sw
[VIPLE-V4L2] bench: candidate <label> (sw|v4l2m2m|hwaccel|hw): ok|<失敗原因>              ← auto 時逐一列；指定 decoder 只在失敗時印
[VIPLE-V4L2] bench: decoder=<label> kind=<kind> threads=N open=X.Xms[ outBufs=N capBufs=N]
[VIPLE-V4L2] bench: map-vulkan device="<GPU>"                                            ← --map-vulkan
[VIPLE-V4L2] bench: progress sent=N/M out=N errFlag=N stall=N                            ← 每 10 秒
[VIPLE-V4L2] bench: first-frame WxH fmt=<pix_fmt> sw=<sw_format>|- drm=<layer>[+<layer>…]/mod=0x<…>/objs=N/pitch=<p>[,<p>…]|- afterMs=X.XX
[VIPLE-V4L2] bench: decoder=<label> out=<pix_fmt> drm=<同上> WxH fps=N n=N lat p50=… p95=… p99=… max=… errFlag=N stall=N eagainMax=N
[VIPLE-V4L2] bench: sendBlock p50=… p95=… max=… sendEagain=N sendErr=N recvErr=N ptsMismatch=N skipped=N flushes=N throughput=X.Xfps wall=Nms
[VIPLE-V4L2] bench: drop|corrupt|error=<k> errFrames=N missing=N stallMs=X.X healFrames=N|n/a (psnr>40dB) idrNeeded=0|1|inconclusive|n/a[ merged=N]
[VIPLE-V4L2] bench: ... N more event(s) in the JSON                                       ← 事件行最多 20 行
[VIPLE-V4L2] bench: events=N selfHealed=N needIdr=N healMax=N healMean=X.X inconclusive=N merged=N   ← 有事件且帶 --compare-sw
[VIPLE-V4L2] bench: compare-sw ref=<decoder> compared=N psnr min=… mean=… below40=N failures=N[ firstFailure=…]
[VIPLE-V4L2] bench: map-vulkan device="<GPU>" mapped=N map p50=… p95=… max=… fail=N unsupported=N
[VIPLE-V4L2] bench: ABORTED <原因>                                                       ← rc=14
[VIPLE-V4L2] bench: error: <訊息>
[VIPLE-V4L2] bench: unavailable (this build has no FFmpeg)                               ← rc=10
```

- 延遲（ms）＝送出到收到同一幀；`sendBlock`＝`send_packet` 本身的阻塞時間。`eagainMax`＝送出後、下一張幀輸出之前
  累積的最長封包數（約等於管線深度）；`stall`＝有 `--fps` 時超過 3 個幀間隔、否則超過 100 ms 沒有輸出。
- **量每幀延遲一律帶 `--fps`**（Frame 用 90）：連發模式下一個封包立刻就送，看不出「要等下一個 AU 才出幀」的延遲。
  header-test 的 `out=` 判讀要拿這一輪的 `lat p99`、`eagainMax` 佐證。
- `drm=`：每個 layer 的格式都列（VAAPI 匯出的 NV12 是 `R8+GR88` 兩個 layer，只看第一個會誤判成單平面），`mod` 是第一個
  object 的 modifier，`pitch` 依序列出每個 plane。硬體幀不是 DRM_PRIME 時（例如 VAAPI）另外 `av_hwframe_map` 一次只為描述；
  拿不到描述（SW 幀、匯出失敗）時印 `-`。完整描述在 JSON 的 `firstFrame.drm.layers[]`（`drmVia` 記來源）。
- 事件行的 `<k>` 是**檔內幀號**（0 起算）。`healFrames`＝事件後到 PSNR 穩定回到 40 dB 以上的幀數（要 `--compare-sw`，
  否則 `n/a`）；`idrNeeded=1`＝視窗內沒恢復，或是靠 keyframe 才恢復。PoC-3b 看這組。
- **事件視窗**：注入事件（drop／corrupt）的視窗到下一個注入事件（或結尾）為止，不被中間的 error 事件切斷。視窗內、
  PSNR 癒合點之前（沒癒合就是整個視窗）的 error 事件是同一次注入的後果，併進注入事件：不另成一行、不計入
  `selfHealed`／`needIdr`，事件行尾的 `merged=N` 是併進來幾個。癒合之後才出現的 error 事件自己成一行。error 事件的
  視窗到下一個事件（任何種類）為止。
- `idrNeeded=inconclusive`：視窗被下一個事件截斷時 PSNR 還沒回到 40 dB，判斷不出再等下去會不會自己好。彙總行另計
  `inconclusive`，不算進 `needIdr`。`--drop-every` 很密、decoder 又不會自己好時大多是這個，判讀時一起看 JSON 的
  `windowFrames`。
- 彙總行：`events` 是全部事件數（含被併的），`merged` 是被併的個數；`selfHealed`、`needIdr`、`inconclusive` 只算沒被併的
  事件。
- JSON：`events[]` 依全域幀號 `g` 排序（最多 2000 筆，超過時 `eventSummary.jsonTruncated=true`）。被併的 error 事件緊接在
  所屬的注入事件之後，只帶 `mergedInto`（注入事件的 `g`），沒有視窗欄位；注入事件帶 `mergedErrors`。視窗被截斷時
  `idrNeeded` 是 `null`、`truncated` 是 `true`；沒有 PSNR 時 `healFrames`、`idrNeeded` 也是 `null`，但沒有 `truncated`。
  `eventSummary` 另有 `merged`，`--compare-sw` 生效時另有 `inconclusive`。
- `--compare-sw`、`--map-vulkan` 會擾動延遲與吞吐，量延遲的那一輪不要帶。

### `[VIPLE-XR]` —— XrContext（M3a β，XR 虛擬螢幕）

`streaming/xr/xrcontext.cpp`、`streaming/session.cpp`（只在 `CONFIG+=openxr` 建置；Windows 本機 `build_moonlight.cmd --openxr`）

```
[VIPLE-XR] instance: runtime="<名稱>" ver=<x.y.z> …                    ← 擴充先列舉後啟用；缺 XR_KHR_vulkan_enable2 即失敗
[VIPLE-XR] system: "<名稱>" …
[VIPLE-XR] vulkan: gpu="<GPU>" …                                        ← Vulkan instance／device 經 xrCreateVulkan*KHR 建立
[VIPLE-XR] vulkan: the runtime changed the device feature chain it was given - restored to our own structures
                                                                        ← §XR-FEATCHAIN：xrCreateVulkanDeviceKHR 改了我們交給它的 feature 鏈的 pNext
                                                                           （Frame 上的 SteamVR 會把它 stack 上的結構接在鏈尾、返回後不拿掉），已照自己的
                                                                           結構重新串好。沒有這一步的版本（2.0.188 以前）之後交給 libplacebo／FFmpeg 的
                                                                           鏈尾是失效的指標，會不會當掉看運氣
[VIPLE-XR] session created: spaces=[VIEW,LOCAL,STAGE,LOCAL_FLOOR] refresh=<Hz>
[VIPLE-XR] session state <舊> -> <新>                                   ← 要看到 FOCUSED；null HMD 進 standby 會退回 SYNCHRONIZED
[VIPLE-XR] bring-up OK in <ms> ms: session begun, frame thread started
[VIPLE-XR] bring-up failed: <原因>
[VIPLE-XR] 10s frames=N missed=N (x.xx%) notRendered=N …                ← frame thread 每 10 s；前 2 s 暖機另計 warmupMissed
[VIPLE-XR] 10s video recv=N drawn=N overwritten=N render p50=<ms> p95=<ms> …   ← X2：影像 mailbox 與 XR thread 畫出統計
[VIPLE-XR] 10s d3d11-readback frames=N failed=N p50=<ms> p95=<ms> (sw=<fmt> WxH)   ← Windows XR＋D3D11VA：幀搬到系統記憶體再上傳
[VIPLE-XR] test map via d3d11 readback: ok|failed
[VIPLE-XR] frame thread exit: frames=N missed=N (x.xx%) …
[VIPLE-XR] xr-desktop unavailable (<原因>) - falling back to the flat window   ← 不變式 5：/launch 前失敗退回平面
[VIPLE-XR] xr-desktop requested but this build has no OpenXR - falling back …
[VIPLE-XR] session did not reach STOPPING within 3 s; forcing frame thread stop
[VIPLE-XR] session ended by the runtime: loss|exit                     ← X5：非 shutdown() 的結束（LOSS_PENDING／instance loss／SESSION_LOST，或 runtime 發起的 EXITING）
[VIPLE-XR] XR session lost - rebuilding (up to 3 attempts); video paused
[VIPLE-XR] XR session rebuilt (attempt n/3)                            ← 之後 Recreating renderer by internal request（decoder 重建、要 IDR）
[VIPLE-XR] XR rebuild attempt n/3 failed: <原因>                        ← 退避 0.5／1／2 s
[VIPLE-XR] giving up on XR after 3 attempts - falling back to the flat window
[VIPLE-XR] runtime ended the XR session (EXITING) - continuing in the flat window
[VIPLE-XR] xrWaitFrame: <XrResult> - treating as session loss
[VIPLE-XR] no Wayland/X11 display - using the SDL offscreen video driver   ← Linux 無頭；VAAPI 另印 `VAAPI: offscreen video driver - using a DRM render node display`
[VIPLE-XR] main loop waits on its own condition variable (SDL video driver offscreen|dummy, cap N ms)
                                                                                    ← §XR-LOOP-WAIT：SDL offscreen／dummy driver 沒有平台事件等待，原本 SDL_WaitEventTimeout 每 1 ms 醒一次輪詢（待機約 1.4% 單核心）；XR 主迴圈改等自己的條件變數（SDL event watch 叫醒），最久 cap ms；接著 SDL 手把時仍用 SDL_WaitEventTimeout。其他 driver 維持 SDL_WaitEventTimeout，不印此行
[VIPLE-XR] … SDL offscreen video driver (PCVR under gamescope: headless, no flat window)   ← §VR-HEADLESS：Frame 上 PCVR 刻意不開平面視窗（否則 Frame 加回手把模式＋雷射滑鼠）
[VIPLE-XR] test: simulating LOSS_PENDING|a runtime-initiated exit (--xr-test-fail)   ← dev
[VIPLE-XR] test: simulating a GPU wait timeout (--xr-test-fail gpuwedge)              ← dev（M4a 收尾）
[VIPLE-XR] GPU wait timed out (<原因>) - treating the XR context as lost              ← M4a 收尾：render 等 1 s／拆除等 2 s 逾時；之後走 loss 流程
[VIPLE-XR] video: GPU wedged - leaking libplacebo objects and N in-flight frame(s)
[VIPLE-XR] GPU wedged - leaking the Vulkan device instead of waiting for it
[VIPLE-XR] display refresh rates=[72.0,90.0,120.0] current=<Hz> -> requested <Hz> (want 90.0): XR_SUCCESS   ← PCVR（M4a 收尾）
[VIPLE-XR] display refresh (running, try N) rates=[…] measured=<Hz> want=<Hz> -> requested <Hz>: XR_SUCCESS | keeping the measured rate (nothing closer)
                                                                                    ← §XR-REFRESH-LATE：session 跑起來、週期穩定後不是想要的更新率時再要求一次（最多 2 次）
[VIPLE-XR] display refresh rate changed <舊> -> <新> Hz                             ← XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB
[VIPLE-XR] refresh mismatch: runtime reports <Hz> (requested <Hz>) but predictedDisplayPeriod=<ms> (<Hz>) - using the measured period
[VIPLE-XR] predictedDisplayPeriod did not settle within <ms> ms (last <ms>) - using it anyway
[VIPLE-XR] destroyed
[VIPLE-XR-WATCHDOG] xrWaitFrame|xrBeginFrame|xrEndFrame has not returned for <ms> ms - ending the stream (no process restart)
[VIPLE-XR-WATCHDOG] frame thread still inside xrWaitFrame|xrBeginFrame|xrEndFrame - detaching it so shutdown can finish
[VIPLE-XR-WATCHDOG] leaking the OpenXR instance and Vulkan device; the frame thread is still inside the runtime
[VIPLE-XR-WATCHDOG] leaking the OpenXR instance, Vulkan device and video; the video render thread is still running
[VIPLE-XR-WATCHDOG] XR context destroyed while a thread is detached - the owner should have kept it alive   ← §REVIEW-1215 R072／§XR-OWNER：擁有者在 frame 或影像 render thread 被放生後仍刪了 XrContext（正常場次不該出現）
[VIPLE-XR-WATCHDOG] bring-up refused: a previous XR session left a thread stuck in the runtime - restart VipleStream to use VR again
[VIPLE-XR-WATCHDOG] keeping the XR context alive: a thread was detached
[VIPLE-XR-WATCHDOG] keeping the failed XR context alive: a thread was detached during bring-up
[VIPLE-XR-WATCHDOG] exiting with a detached XR thread - skipping teardown (contexts=<n>)
[VIPLE-XR-EXIT] video render thread did not stop within <ms> ms - detaching it
[VIPLE-XR-SHELLUP] uploads=<N> full=<N> partial=<N> skipped=<N> rows=<N>
```

- **§VRDUAL-11A**：`xrWaitFrame`／`xrBeginFrame`／`xrEndFrame` 超過 3 秒沒返回，看門狗印第一行並走既有的結束串流（`onEnded` → PCVR 顯示錯誤並 `SDL_QUIT`，非 PCVR 最多重建 3 次）。不 `execv`、不在看門狗裡 `xrDestroyInstance`。
  卡住的執行緒若關不掉，shutdown 印第二行並 detach，第三行表示 OpenXR instance 與 Vulkan device 刻意留下（那條執行緒還在 runtime 裡）。
  行首時間是程式啟動後經過的時間，不是牆鐘（見本文件開頭）。頭盔休眠讓這三個呼叫堵住超過 3 秒時，也會結束這場串流。
- **§VRDUAL-5A**：只有 VR Shell 的上傳會印 `[VIPLE-XR-SHELLUP]`，約 10 秒一次。`uploads`＝`full`＋`partial`＋`skipped`；`rows` 是實際複製的列數（整張算全部列，沒變是 0）。
  沒變的畫面不佔上傳槽。部分列假設 acquire 之後的 layout 是 `COLOR_ATTACHMENT_OPTIMAL`；第一次寫入仍整張、`UNDEFINED`。swapchain 超過 4 張就每次整張複製、不記快照。
- **§VRDUAL-2B**：貼圖上傳有兩組 command buffer／fence／staging。兩組都還在 GPU 上時，沿用原本那一行（只印一次，完成後再印 resume）：
  `[VIPLE-XR] upload command buffer still pending after <ms> ms (vk=<n>) - not reusing it, uploads skipped until it completes`，
  接著 `[VIPLE-XR] upload command buffer completed, uploads resume`。

- M4a 收尾（CLI `stream`，main.cpp）：session 建立後的錯誤印 `Stream error: <訊息>`／`Stream error: starting <stage> failed (error <n>)…` 到 stderr，CLI 以 rc 1 結束（不開對話框）；建立前的錯誤仍是 `Stream failed: …`。

- `--display-target xr-desktop` 在 `startConnectionAsync` 開頭（`/launch` 與 relay 之前）bring-up，逾時 5 s；拆除在 decoder 刪除之後、`SDL_DestroyWindow` 之前。
- 沒有影像時畫 loading quad（前方 1.5 m、寬 60°、深灰）；X2 起影像由 XrRenderer（frontend，只放 mailbox）交給 XR thread，用 `pl_vulkan_import` 共用 XrContext 的 VkDevice（queue lock 同一把）以 libplacebo 畫進影像 quad swapchain。testRenderFrame 在 XR 的 pl_gpu 上實際 map 一次，失敗退回平面。
- dev：`--vr-dump-slots <path>[,<第幾秒開始>[,<張數>]]`（預設第 25 秒、700 張）：量「補幀順不順」用。每一張發布的影像（真的、補一格、
  往前多推的）左眼縮一半留在 GPU，錄滿才寫 `<path>.raw`（RGB888，一張接一張）與 `<path>.txt`（每張一行：寬 高 pts 步數 算圖姿態的方向 xyzw 位置 xyz）；
  不會關掉任何一條路（`--xr-dump-frame` 會關掉多推與主機向量的快速路徑，錄到的不是平常的畫面）。印 `[VIPLE-XR] slot dump: …`。分塊時錄左上那塊（左眼全視野）。
  平面桌面（§FLAT-SYNTH）錄整張，`.txt` 每行最後多一欄＝往前推了幾個向量，另存 `<path>.mv`（每張真的影像用的主機向量，格式見 `slotFlush`）。
- dev：`--xr-dump-frame <path>` 把第 300 幀的影像 quad 讀回存 PNG（最長邊 ≤ 1280）。補幀（§VR-SYNTH）開著時改成從第 2400 張起
  每 480 張存一組、一共六組：`<path>` 是第二次發布的那一張（上半真的、下半合成），`<path 去掉副檔名>-first.png` 是第一次
  發布的那一張；第 2 組起檔名在副檔名之前加 `-2`、`-3`…。兩張的上半必須逐像素相同（2026-10-10 的畫面錯亂就是先發布的
  那一張畫錯、只存第二張看不出來）。log：`[VIPLE-XR] frame dump: <檔名> (WxH from WxH, mode=…)`。
- X3：螢幕依頭部水平朝向擺在正前方 1.5 m（第一次 FOCUSED 時；Ctrl+Alt+Shift+R recenter，log `placement(recenter)`）；有 `XR_KHR_composition_layer_cylinder` 送 cylinder，否則 quad。影像在獨立 render thread 畫（XR thread 只送最後 release 的影像＝最後一幀複本），stale 狀態 `no-video/live/stale/lost`：1 s 沒新幀疊橘色狀態條、5 s 改 loading。10s 統計分 XR thread cpu 與 render thread cpu／gpu 等待。dev：`--xr-test-stall-ms`、`--xr-test-recenter-sec`。
- S2（Windows SteamVR null driver）注意：OpenXR app 只會拉起 vrserver，要先完整啟動 SteamVR（否則 `xrGetVulkanGraphicsDevice2KHR` 回 RUNTIME_FAILURE）；null HMD 不動會進 standby、沒有控制器時 dashboard 搶焦點（停在 VISIBLE），驗測前要關 standby 與 dashboard。
- `xr-probe --session [--duration N]`：B 段用 XrContext 實跑 session 與 frame loop，回報最高狀態、幀數、miss%、refresh、每眼 FOV、reference space；rc 0 成功、13 runtime 載不起來、14 runtime 錯誤。

### `[VIPLE-XR]` pcvr —— PCVR 走真 XR（M4a R1）

`streaming/session.cpp`（`setupXrPcvr`）、`streaming/xr/xrcontext.cpp`

```
[VIPLE-VR-SESSION] PCVR XR measured: space=<STAGE|LOCAL_FLOOR|LOCAL> tracking=<thread|frameloop> hz=<x>[ (clamped)] period=<ns>
                   recommended=<w>x<h> ipd=<mm> fov L[l r u d] R[l r u d] deg -> launch eye=<w>x<h> hz=<n>
[VIPLE-VR-SESSION] PCVR: XR runtime unavailable (<原因>) - streaming flat (invariant 5)
[VIPLE-XR] bring-up OK in … (… pcvr space=STAGE tracking=thread)
[VIPLE-XR] pcvr projection: <w>x<h> per eye from <2w>x<h> SBS, space=…, first render pose (x, y, z | qx, qy, qz, qw) echo=<sampleId>
[VIPLE-XR] pcvr video state <no-video|live|fade|loading> -> <…> (age <ms>)   ← §VR-STALE：>500 ms 疊半透明黑、>2000 ms 改 loading quad（2026-10-03 前是 100／250 ms）
[VIPLE-XR] 10s pcvr projection=N noMeta=N state=<0..3> space=… tracking=… predictAhead=<ms> hmd=(x, y, z | qx, qy, qz, qw)
[VIPLE-VR-SESSION] XR session <lost|exited> after the VR session started - ending the stream (invariant 5)   ← M4a 收尾：同時顯示錯誤並以正常退出送 /cancel
[VIPLE-VR-SESSION] bitrate <kbps> kbps (<VR default|--bitrate>; <w>x<h>@<hz>, flat setting <kbps> kbps / flat default <kbps> kbps ignored, ABR on|off)
                                                                                    ← §VR-BITRATE：VR 不再參考平面位元率偏好，只有 CLI --bitrate 才覆寫 VR 預設
[VIPLE-VR-SESSION] PCVR: MP-QUIC off for this session (preference unchanged)       ← §VR-LAUNCHER：PCVR 執行期不開 QUIC，偏好設定不動
[VIPLE-VR-LAUNCHER] mode=<vr|desktop>                                              ← Frame GUI 的模式選單（steam_frame_client.md §8.6）
[VIPLE-VR-LAUNCHER] launching VR stream: app="<name>"[ (takeover)]                 ← GUI 另開 `stream --display-target pcvr [--takeover] -- <位址> <app>` 子行程
[VIPLE-VR-LAUNCHER] stream process finished exit=<rc> status=<0 正常|1 崩潰>[ error=<給使用者看的原因>]
[VIPLE-VR-LAUNCHER] launching=<1|0> (<原因>)                                        ← §VR-SHELL-LAUNCHING（2026-10-22）：頭盔 VR 介面的「啟動中」遮罩；1＝按下串流，0＝子行程 XR 接手／結束／取消／沒開成
[VIPLE-VR-LAUNCHER] failed to start the stream process                             ← error
[VIPLE-VR-LAUNCHER] child XR session <VISIBLE|FOCUSED>                             ← 子行程（播放器）stderr 的 VIPLE-XR-STATE 轉過來；FOCUSED＝拿到手把輸入
[VIPLE-VR-LAUNCHER] child started: window mode=<now|never|minimize|focused>        ← 開子行程後主視窗怎麼讓開（dev `hide=` 實驗用，預設 now）
[VIPLE-VR-LAUNCHER] could not take the single-instance lock back                   ← warning：子行程結束後 GUI 拿不回單一實例鎖（別的實例趁隙拿走）
[VIPLE-VR-LAUNCHER] waiting for the VR stream process to finish                    ← GUI 結束時子行程還在跑：先等 8 s，再 SIGTERM，最後 SIGKILL
[VIPLE-VR-LAUNCHER] preflight: checking the round trip to the host (tcp port <埠>)  ← §VR-PREFLIGHT：開子行程前先量到主機的往返時間（下面說明）
[VIPLE-VR-LAUNCHER] preflight: sample <i>/3: <ms> ms | no answer (<原因>)           ← 開頭最多量 3 次；原因＝timeout／refused／…
[VIPLE-VR-LAUNCHER] preflight: launch: <ms> ms <= 60 ms (sample <i> of 3, <ms> ms after the request)   ← 決定：夠快，直接開
[VIPLE-VR-LAUNCHER] preflight: unmeasured: no answer on 3 samples (<原因>, …) - launching as before     ← 決定：量不到，照原本的方式開
[VIPLE-VR-LAUNCHER] preflight: unmeasured: no address or port to probe - launching as before
[VIPLE-VR-LAUNCHER] preflight: wait: best of 3 samples is <ms> ms > 60 ms (<a>, <b>, <c>) - asking the user, probing every 2 s   ← 決定：太慢，跳對話框
[VIPLE-VR-LAUNCHER] preflight: probe <n>: <ms> ms[ (fast enough <k>/3)] | no answer (<原因>)[ (<m> similar probes not logged)]   ← 對話框開著時每 2 秒一次
[VIPLE-VR-LAUNCHER] preflight: auto-start after <秒> s: 60 ms or less on 3 probes in a row (last <ms> ms)   ← 決定：連續 3 次夠快，自己開
[VIPLE-VR-LAUNCHER] preflight: override: the user chose to start anyway after <秒> s (last <ms> ms | last no answer (…) | nothing measured yet)
[VIPLE-VR-LAUNCHER] preflight: cancel: <the user|mode changed> after <秒> s (…)     ← 決定：這一次不開
[VIPLE-VR-LAUNCHER] preflight: launch dropped (no longer in VR mode, or a stream is already running)   ← warning：檢查通過時狀態已經變了
[VIPLE-VR-LAUNCHER] preflight: dev --vr-test-preflight "<腳本>": scripted samples replace the measurement (dev-only, not saved)
[VIPLE-VR-SESSION] PCVR has no flat window to fall back to: <原因>                  ← error：無頭 PCVR 不退回平面，以啟動錯誤結束
[VIPLE-VR-POSE] tracking sender started: <Hz> …, source=<xr-thread|xr-frameloop|sine|…>
[VIPLE-VR-POSE] 10s: sent=… fail=… late=… noPose=…    ← noPose：XR 還沒有有效 HMD pose 的拍數（不送）
[VIPLE-VR-POSE] dev: uplink gap test - tracking samples are held back for G ms out of every P ms and sent together afterwards
                                                     ← dev（`--vr-synthetic-uplink-gap P:G`，2026-11-14）：重現上行空窗後樣本成批晚到；session 開始時一行
[VIPLE-VR-TRACK] uplink replay: seq=<a|b> base=<D> ms (<列數> rows, min extrapolation <ms> ms)
[VIPLE-VR-TRACK] uplink replay 10s: seq=<a|b> base=<D> held max=<n> releases=<n> batchMax=<n>
                                                     ← dev（`--vr-synthetic-uplink-replay <a|b>[:<D>]`，2026-12-26）：照量到的外地線路外插長度序列
                                                       重播追蹤樣本的到達；每 10 秒一行（`held max` 是這 10 秒佇列最多壓著幾筆、`releases` 是送出幾筆、
                                                       `batchMax` 是單一拍整批送出的最多筆數）。`base` 是固定延遲 D（0～40 ms，預設 40）
```

- `--display-target pcvr` 不帶 `--vr-emulate` 時，XrContext 在 `initialize()` bring-up（串流尺寸決定之前）並量每眼 FOV、
  eyeToHead（以 VIEW space locate）、period 填 `/launch`；每眼解析度用 `--vr-eye`（預設 2160²，2026-10-03 前是 1728²）。Hz 夾在 60–144（Monado
  null compositor 固定 20 Hz）。tracking：有 XrTime 換算（Linux `XR_KHR_convert_timespec_time`、Windows
  `XR_KHR_win32_convert_performance_counter_time`）時送出執行緒當下 `xrLocateSpace`（thread 模式，`vrCaps` 帶
  TRACK_THREAD），沒有時沿用 frame loop 最近一次 locate（frameloop 模式）。
- projection：單一 2W×H swapchain，左右眼各取一半 imageRect；view pose＝0x81 帶回的 renderPose（追蹤參考空間）∘
  eyeToHead，fov 用量測值（＝協商值，overscan 0）。
- XR 在 VR session 建立之後失效：先停 tracking、拆 XR、結束串流（`/cancel` 與 UI 錯誤訊息待後續切片）。
- `[VIPLE-VR-LAUNCHER] preflight:`（§VR-PREFLIGHT，`backend/vrpreflightcheck.cpp`、規則在 `backend/vrpreflight.h`）：GUI 行程印的，
  每一場 VR 啟動一組。量的是對主機目前的位址與 HTTP 埠做一次 TCP 連線的時間（一次握手＝一次往返），log 不印位址。
  怎麼讀：
  - `sample` 之後一定接著一行決定：`launch`（夠快，≤ 60 ms）、`unmeasured`（每一次都量不到，照常開）或 `wait`（最小值
    超過 60 ms，介面跳出對話框）。第一次就夠快時只有一行 `sample 1/3`，不會量滿三次。
  - `wait` 之後是 `probe <n>`（每 2 秒），最後以 `auto-start`、`override`（使用者選「仍要開始」）或 `cancel` 結束；
    「after <秒> s」從使用者按下 app 起算。看到 `wait` 而後面的串流破圖，表示使用者選了 `override`。
  - `probe` 行有省略：前 30 次每次都印，之後每 15 次印一次，另外夠快的、以及跟上一次不同類（夠快／太慢／量不到）
    的照印，並帶出中間省略了幾次（`similar probes not logged`）。
  - `no answer (timeout)` 不代表連線好：往返超過 1 秒的路徑每一次都逾時，結果是 `unmeasured`、照常開。
  - 用 `--vr-test-preflight` 時第一行是 `checking the round trip to the host (scripted samples, dev)`，數字來自腳本、不是量的。

### `[VIPLE-VR-INPUT]`／`[VIPLE-VR-HAPTIC]` —— PCVR 控制器與震動（M4a R2）

`streaming/xr/xrvrcontrollers.cpp`、`streaming/xr/xrcontext.cpp`、`streaming/session.cpp`（`handleVrMessage`）

```
[VIPLE-VR-INPUT] bindings accepted: <profile> (N)             ← 完整清單被拒時：… full binding list rejected, retrying core set
[VIPLE-VR-INPUT] interaction profile L|R: <profile> (wire profile <n>)   ← M4a 收尾：0x5506 input.profile（1 Touch、2 Index、3 Frame、4 其他）
[VIPLE-VR-INPUT] 10s L active=0|1 edges=N pressCtr=0x… | R active=… | focused=0|1 systemCombos=N focusLoss=N | haptic applied=N failed=N dropped=N[ | kbd open|closed keys=N]
[VIPLE-VR-KBD] keyboard opened|closed (menu+grip|close key|request|dev test)   ← §VR-KBD：VR 串流的虛擬鍵盤（同一手 menu＋grip 1 s）
[VIPLE-VR-KBD] keyboard placed (yaw <deg> deg, 0.32 m below the eyes)         ← 打開那一刻擺在頭部前下方（追蹤空間）
[VIPLE-VR-KBD] keyboard moved (left|right hand), now at (x, y, z)              ← §VR-KBD-DRAG：放開白條那一刻記一次（追蹤空間，公尺）
[VIPLE-VR-KBD] dev move: keyboard centre -> (x, y, z)                         ← dev 自測：按完鍵後把鍵盤移一次；結尾的 dev test done 行印最後位置
[VIPLE-VR-KBD] dev key vk=0x.. down|up mods=0x..                              ← 只有 dev --xr-test-keyboard 逐鍵記錄；一般只在 10s 行記數量
[VIPLE-VR-KBD] keyboard placed at the remembered spot (this session|saved: right <m>, up <m>, forward <m> m; yaw <deg> deg)[ (clamped into range)]  ← §VR-KBD-REMEMBER：打開時擺回記住的位置（相對頭部水平朝向，xrkbplace.h）
[VIPLE-VR-KBD] keyboard placed (yaw <deg> deg, 0.32 m below the eyes) - remembered spot ignored: <reason>  ← 記住的位置不合理（not finite／too close／too far／out of view…），回預設擺法
[VIPLE-VR-KBD] keyboard position saved (right <m>, up <m>, forward <m> m)    ← 拆 XrContext 時存這一場最後拖到的位置（QSettings 根層 vrkbplace）
[VIPLE-VR-KBD] keyboard position cleared (last moved out of range)          ← 最後一次拖到不合理的地方（背後、丟到遠處）＝刪掉存檔，下次回預設
[VIPLE-VR-KBD] dev session: keyboard position not saved                     ← 開發用場次（vrDev 遮罩、--xr-test-keyboard、--vr-test-input）不寫存檔
[VIPLE-VR-KBD] saved keyboard position unreadable (<value>) - using the default  ← 存檔格式不對（不是 "1,<右mm>,<上mm>,<前mm>"）
[VIPLE-VR-VIEWS] per-eye views locked for this session: L fov …/…/…/… R fov …/…/…/… deg (left/right/up/down), eye separation <mm> mm
[VIPLE-VR-VIEWS] runtime now reports different per-eye views than the locked ones: fov <deg> deg, eye position <mm> mm, eye rotation <deg> deg (largest; N of M checks); moved between checks K times (up to <deg> deg) - projection keeps the locked values
                                                                               ← §VR-VIEWS-LOCK：第一次量到的每眼視角／眼位（＝協商給 host 的）整場不變；之後每秒比對，有差才印（最多 10 s 一行）
[VIPLE-VR-HAPTIC] rx=N queued=N device=1|2 dur=<us> freq=<Hz> amp=<0-1> id=N   ← 前 3 則與每 50 則印一次
[VIPLE-VR-HAPTIC] xrApplyHapticFeedback(L|R): <XrResult>        ← 前 3 次失敗
```

- PCVR 取代 β 的 XrInput（一個 session 只 attach 一組 action set）：grip pose（含速度）→ 0x5506 `pose[LEFT/RIGHT]`
  （server 自己套 raw_from_grip）；按鍵依 `docs/vr_protocol.md` 的按鍵 bit 填 `buttons／touches`，`pressCtr` 每鍵 2 bit
  按下邊緣計數；trigger／grip 0–65535、搖桿 ±32767、battery 255（未知）；`flags` b0 active（pose 有效）、b1 focused。
- 綁定：simple（select 當 trigger）、Oculus Touch（左 x/y/menu、右 a/b/system，trigger／squeeze 以 0.70 推 click）、
  Valve Index（兩手 a/b、system、trigger click）、Frame（`frame_controller_valve`：右 a/b/menu；左 dpad_down→A/X、
  dpad_up→B/Y、view→MENU，**左手幾何待實機確認**）。
- 沒有 FOCUSED：按鍵與類比值全部放開（pressCtr 不動）。同一手 menu＋trigger 按住 1 s → SYSTEM（期間遮掉 MENU 與
  TRIGGER），`systemCombos` 計數。
- haptic：0x5508/01 在 main thread 解析 → `XrContext::queueHaptic` → XR frame thread `xrApplyHapticFeedback`
  （duration 0＝最短、freq 0＝未指定）。**server 目前沒有送 HAPTIC**：driver 已把 SteamVR 的震動推進 IPC，但
  `vr::set_haptic_sink` 沒有人註冊（待做）。
- dev：`stream --vr-test-input`（8 s 一輪合成按鍵：右 A、B、trigger 漸進、搖桿；左 grip、menu＋trigger 1.4 s →
  SYSTEM）、`--vr-test-haptic`（每 3 s 本地注入一則 HAPTIC，走 clVrMessage 同一路徑）。

### M4a R4 補充（真 driver 端到端）

- `[VIPLE-XR] 10s video … stallDropped=N noMetaDropped=N`：PCVR 時沒有 0x81 render pose 的幀在 acquire 前丟棄的累計數（正常應為 0；非 0 代表 decoder 與 render 之間 meta 查不到）。`10s pcvr … noMeta=N` 暖機後也應為 0。
- `[VIPLE-XR-INPUT] keyboard disabled (no QGuiApplication, e.g. xr-probe)`：xr-probe（QCoreApplication）不畫虛擬鍵盤，屬正常。
- `[VIPLE-VR-CAP] adapter auto-pick: <名稱> (<理由>) of <n>`：server 多張硬體顯示卡時依 §VR-ADAPTER-RANK 自動選卡。
  `<理由>` 依序為：`NVIDIA discrete`／`AMD discrete`／`Intel discrete`／`integrated GPU`／`hardware GPU`（廠商與獨顯／內顯層級）、`only display output`（同級中只有一張接顯示器）、`last used`（同級且輸出相同，與上次成功用過的硬體身分相同）、`larger VRAM`（專用顯示記憶體較大）、`first enumerated`（DXGI 列舉順序在前）。
  同一個選卡結果（同一張卡、同樣理由與候選數）會去重，不再每 60 秒或每次 PRECHECK 重複印出；舊格式為 `adapter auto-pick: the only one of N hardware adapters driving a display: <GPU>`。
- driver（`Steam\logs\vrserver.txt`）：`[VIPLE-VR-DRV] pipe lost gen=N reason=… -> standby (hmd stays connected)`＝server 消失後進 standby（R4 實測 kill server 後 89 ms）；`ipc handshake gen=N … idle=1 armed=0`＝新 server 重新握手。

### `[VIPLE-VR-MTP10]`／`[VIPLE-VR-LATCH]`／`[VIPLE-VR-TIMING]` —— 延遲與頻率鎖（M4a R3）

client `streaming/xr/xrcontext.cpp`；server `stream.cpp`、`vr/vr_latch.cpp`

```
[VIPLE-VR-MTP10] n=N p50=… p95=… p99=… ms noSample=N | latch sent=N (x/s) lastSlack=… us | timing sent=N   ← client 10 s；沒有時間換算擴充時行尾註明 approx
[VIPLE-VR-POSEERR] 10s n=N pos p50=… p95=… mm rot p50=… p95=… deg | lag n=N p05=… p50=… p95=… ms (+behind/-ahead, head moving)
                                                                                    ← client 10 s（§VR-POSEERR）：0x81 算繪姿態對「該幀實際顯示時的頭部姿態」的差。pos 是頭盔
                                                                                       重投影修不掉的平移偏差；lag 是算繪位置在頭部軌跡上對應的時間差（延後 100 ms 估，正＝落後），
                                                                                       只算頭部 ±50 ms 內移動 ≥ 10 mm、而且是第一次顯示的幀（同一張影像重複顯示時誤差照算、不估 lag）。
                                                                                       行尾有 ` ref=synthetic`（dev `--vr-synthetic-hmd`，2026-10-10）＝這一行是對合成的頭部軌跡量的，
                                                                                       不是頭盔真的姿態：pos／rot 是「host 預測到顯示時刻準不準」，不是重投影要補的量（rot>…、edge
                                                                                       也不代表露邊）。合成運動要有位移才估得出 lag：sine 約 67% 的新影像、fast 約 99%、tilt30yaw
                                                                                       約 41%（集中在某幾秒），yaw30／still 沒有位移＝0 筆
[VIPLE-VR-PREDICT] session start vsync_to_photons_us=N (<來源>) stream=X.XHz display=Y.YHz minSamples=K
                                                                                    ← server（§VR-PREDICT）。<來源>＝fixed by config｜learned｜converted from the value learned at X Hz
                                                                                       ｜default: period + 30 ms，2026-10-10 起多兩種：same display rate: value learned at X Hz stream、
                                                                                       default: display period + 30 ms（右括號之前的格式沒變，新欄位都加在後面）。
                                                                                       換算的來源是半速那一筆時寫成 converted from the value learned at X Hz display, Y Hz stream。
                                                                                       2026-10-05 起學到的值依更新率分開存；這個更新率沒學過時由最接近的更新率換算
                                                                                       （v' = 14 ms + (v − 14 ms)·T'/T）。2026-10-10 起比的是頭盔的顯示更新率（半速串流時 host 的週期
                                                                                       加倍、顯示週期沒變）：學到的值依（串流, 顯示）存；顯示更新率相同、只是串流幀率不同（全速↔半速）
                                                                                       的值直接沿用（same display rate…，X＝那個值是在多少 Hz 的串流學到的），不同才換算（converted…
                                                                                       的 X 是來源的顯示更新率，全速時和以前印的一樣）；沒學過任何值時是顯示週期＋30 ms
                                                                                       （半速印 display period，38.3 ms；之前用 host 的週期是 46.7 ms）。
                                                                                       stream／display＝host 串流與頭盔顯示的更新率（client 沒帶 vrDispHz 時兩個相同）；minSamples＝
                                                                                       這一場一個 1 s 視窗至少要幾筆樣本才採用：串流半秒的幀數，夾在 20～60（120 Hz 60、90 Hz 45、
                                                                                       72 Hz 36、60 Hz 30）。2026-10-10 之前固定 60，半速每秒只有 41～45 筆，整場不調整
[VIPLE-VR-PREDICT] probe: vsync_to_photons_us A -> B (pose lag mean of 3 windows x.x ms)   ← 探測：session 開頭 10 個可靠視窗（≥ minSamples 筆樣本）先丟掉（暖機），之後 3 個視窗
                                                                                       平均 ≥ 1.5 ms、且 3 個視窗最大差 ≤ 6 ms 時往補償方向改 8～10 ms
[VIPLE-VR-PREDICT] SteamVR applies mid-session changes (pose lag x.x -> y.y ms after A -> B us); tracking
                                                                                    ← 探測後 2 s 再取 3 個視窗平均，落後往預期方向移動 ≥ 步長一半：之後改追蹤（同一個行程的下一個 session 直接追蹤）
[VIPLE-VR-PREDICT] SteamVR did not apply the mid-session change (pose lag x.x -> y.y ms); keeping A us, next session starts at B us; <will probe again next session|second time in a row - later sessions only measure>
                                                                                    ← 探測沒效果：退回起始值、本 session 停調，下一個 session 從「起始值＋探測前後平均」開始；
                                                                                       2026-10-05 起連續兩個 session 都這樣才不再探測（舊版判一次就整個行程放棄）
[VIPLE-VR-PREDICT] probe inconclusive (pose lag windows spread x.x ms); back to A us, measuring again
                                                                                    ← 2026-10-05：探測後 3 個視窗最大差 > 6 ms（載入、掉拍），退回起始值重量，不算一次「不採用」
[VIPLE-VR-PREDICT] measured pose lag x.x ms at A us (no probe: SteamVR ignores mid-session changes); next session starts at B us
                                                                                    ← 2026-10-05：已知不採用時只量（舊版借用上面「did not apply」的訊息，看起來像又探測了一次）
[VIPLE-VR-PREDICT] 10s: vsync_to_photons_us=N (min A max B) pose lag ema=x.x ms updates=K windows=W
                                                                                    ← 追蹤階段的 10 s 摘要：落後的移動平均（α 0.25）≥ 1 ms 時補一半、每秒 ≤ 3 ms；session 內 ±40 ms；
                                                                                       每個視窗先夾到 ±20 ms。健康時 min／max 差幾 ms、ema 在 ±1 ms 附近
[VIPLE-VR-PREDICT] driver not connected; vsync_to_photons_us stays A                    ← warning：bridge 沒連線，這次不算調整（探測會重新量）
[VIPLE-VR-LATCH] pacing ppm=N slackEma=…us target=…us (applied|stub: log only)   ← server：前 5 次；之後變化 ≥ 50 ppm 且距上次 ≥ 5 s 才印
[VIPLE-ABR] Bitrate: A -> B kbps (cut|ramp, loss=N staleDrops=N in <ms>ms, src=…, vr lossPct=x.xx)
                                                                                    ← §VR-ABR-RATIO：VR session 的 cut 依丟包比例（1～3% −10%、3～8% −25%、>8% 砍半）；
                                                                                       <1% 當成零丟包（不加 FEC、不降碼、不擋回升）。桌面 session 沒有 vr lossPct、行為不變。
                                                                                       lossPct 的分母是照位元率估的影像封包數（不含 FEC），斷訊時回報的缺包可能超過它：> 100 時加註 `(est)`。
                                                                                       2026-11-14 起只有 2D 與 `vr_abr_fast = disabled` 的 VR session 印這一行；VR＋vr_abr_fast 看
                                                                                       `[VIPLE-VR-ABR-FAST] cut|ramp`（同一步只印那一行）。
[VIPLE-ABR] NvEnc: bitrate reconfigured to N kbps (vbv=…, smooth|reset+IDR)        ← 2026-11-14 起 smooth 的成功行降為 debug（VR 回升時每秒數次；2D 也一樣，2D 仍有 Bitrate 行）；
                                                                                       reset+IDR、失敗與 level pin 的行仍是 info／warning／error
[VIPLE-ABR] VR outage (src=…): will restore N kbps once the link is clean again   ← §VR-ABR-OUTAGE：丟包 ≥ 30% 的視窗或 client 回報連掉 3 幀以上（src=client-loss）＝斷訊。
                                                                                       記下斷訊前的位元率；斷訊期間照常降碼
[VIPLE-ABR] VR link clean again: restoring A -> N kbps (pre-outage bitrate)[ - no stable value yet, held before the outage]
                                                                                    ← 最後一個斷訊訊號後安靜 1 s、2 個乾淨視窗、client LATCH 幀號 300 ms 內有前進（沒 LATCH 的舊 client
                                                                                       不看）、參考值高於 target → 直接拉回（每次斷訊只拉一次）。修正前約 3 分 40 秒才回到 129 Mbps。
                                                                                       行尾那句（2.0.445 之後）＝§VR-ABR-STARTUP-HELD：還沒有穩定值，靠「斷訊前撐住 3 秒」拉回
[VIPLE-ABR] VR outage again right after restoring (src=…): restore target lowered to N kbps
                                                                                    ← 拉回後 5 s 內又斷、且這次事件在低位元率（≤ 參考值一半）時沒斷過：參考值打 75 折（連線可能已變窄）；
                                                                                       低位元率也斷過＝閃斷，不打折。client 重送的 LOSS 只延長事件；30 s 沒有斷訊訊號就結束
[VIPLE-FEC] VR unrecoverable frame, FEC: A% -> B%                                  ← §VR-FEC-LOSS：client 回報 LOSS、掉的是 1～2 幀 → +10%（上限 40%）
[VIPLE-FEC] VR outage (N frames lost), FEC stays A%                                ← 連掉 3 幀以上＝斷線，FEC 補不回來：不加，只把回降往後延
[VIPLE-FEC] VR no unrecoverable frame for a while, FEC: A% -> B%                   ← 30 s 沒有 LOSS、也沒有缺包 ≥1% 的視窗 → 每 5 s −5%，降回 fec_percentage
                                                                                       VR 的 FEC status（缺包 ≥1%）不再加 FEC，只延後回降；FEC 高於基準時影像位元率上限
                                                                                       ＝設定值 ×(100+基準)/(100+FEC)，上限移動時 [VIPLE-ABR] 立即套用（不受 10% 防抖動帶限制）
[VIPLE-FEC] VR episode: fec=P% peak=P% dur=S.Ss elevatedUse=a/b fixableFailed=c/d lastUse=<S.Ss|-> nackHolds=N[ (ended)]
                                                                                    ← 2026-11-14，量測（調整規則不看它）。VR 的 FEC 百分比每次變動（升或降）之後一行；第一次升高那次不印；
                                                                                       降回基準時尾端 (ended)。episode＝FEC 高於基準的一段期間：peak＝到過的最高值、dur＝已持續多久、
                                                                                       elevatedUse=a/b＝期間 b 個還原成功的 block 裡有 a 個是基準救不回的、fixableFailed=c/d＝期間 d 個
                                                                                       放棄的 block 裡有 c 個再高一級就救得回、lastUse＝距最後一次 elevatedUse（-＝還沒有過）、
                                                                                       nackHolds＝期間因補包而把回降往後延的次數。FEC 停在高檔不動時看 [VIPLE-VR-FECSTAT] 10s 的 episode 段
[VIPLE-FEC] FEC status (<src>): N lost in Mms, FEC: A% -> B%                       ← 2D（桌面 session）的上升：每次 +10%，上限 50%（`fec_percentage` 設得比 50 高時以設定值為上限）
[VIPLE-FEC] ignoring N missing packets of M (<src>): the links deliver out of step, the best one of K delivers P%
                                                                                     ← §ML-PHANTOM-LOSS（2.1.159）：2D 多連線、最好的一條送達率 ≥ 97% 時，缺包只是兩條到達順序不同，
                                                                                       不升 FEC、不降碼率。缺三成以上照樣當真。最多 10 秒一行
[VIPLE-FEC] No loss for Ns, FEC: A% -> B%                                          ← 2D 的回降（2026-11-14 補上；原本走 RTP 時升到 50% 就不會降）：距最後一次丟包跡象滿 6 秒、
                                                                                       連續 3 輪沒有缺包之後，每 500 ms −5%，降回 fec_percentage。「沒有缺包的一輪」主要來自 ping tick
                                                                                       （client 沒有缺包時不送 FEC status）；ping tick 排到殘留缺包（src=ping-tick-residual）時只把
                                                                                       回降往後延、不加 FEC。規則在 `Sunshine/src/desktop_fec.h`
[VIPLE-VR-LATCH] 10s: rx=N slackEma=…us target=…us ppm=N haptics=N err=…us integ=… slips=N dropped=N mode=<legacy|v2>
                                                                                    ← server 10 s（haptics＝累計排入的 HAPTIC）。2026-10-05 起尾端加：平滑後的誤差、積分項（ppm）、
                                                                                       累計相位滑移（相鄰兩筆新量測跳 > 0.6 週期）、v2 丟掉的樣本（重複 frameId、|slack| > 1.5 週期）
[VIPLE-VR-LATCH] controller mode=<legacy|v2> targetPct=N hostPeriod=…ms            ← session 開始一次（§VR-LATCH-V2，設定 vr_latch_mode／vr_latch_target_pct）
[VIPLE-VR-TIMING] 10s: presented=N xrMissed=N metaMiss=N period=…ms decode p50/p95=… render p50/p95=… slack p50/p05=… mtp p50/p95=…ms
```

2026-10-09 起（§VR-LATCH-V3、§VR-LATCH-ACQ 與量測；既有欄位的順序不變，新欄位都加在行尾）：

```
[VIPLE-VR-LATCH] controller mode=<legacy|v2|v3> targetPct=N hostPeriod=…ms integSeed=<ppm|none> ab=<off|秒:模式:pct> acquire=<0|1> est=<mean|median>
                                                                                    ← targetPct 印生效值（v3 且 vr_latch_target_v3_pct > 0 時是它）；integSeed＝v3 從上一個 session
                                                                                       學到的積分（兩端的時鐘差）起步；acquire＝這個 session 會不會用到定時步進（v2 與 v3 都計入）
                                                                                       §VR-LATCH-CENTER（2026-12-20）起行尾加 est＝相位的估計方法（印設定的模式，vr_latch_ab 的另一段不另外印）：
                                                                                       legacy＝mean（slack 的 EMA）；v2、v3＝median（最近 7 筆相位取模 0～T 的環狀中位數，到目標的最短路徑）。
                                                                                       v2 以前是「每一筆各自折返再 EMA」（est 沒有這個欄位，等同 mean）：約兩成影像剛好錯過 latch、量成 T−δ，
                                                                                       和主群抵銷，控制器停在假的平衡點。同日起 v2 預設 targetPct 由 40 改 55（2.1.78 先用 50，同場切換比過後 2.1.79 定 55）（可設 25～65）。
                                                                                       v2 的 slackEma 不再是 EMA：＝目標＋最近 7 筆（不足就用現有的筆數）的環狀中位數到目標的最短路徑
                                                                                       （過方向鎖存之後，同 v3），err＝那個最短路徑；換更新率、過場重置、LATCH 停 2 s、過載 hold、
                                                                                       開場一次對準之後、影像長時間沒趕上格線之後，這 7 筆樣本都重收，舊樣本不和新的一起取中位數
[VIPLE-VR-LATCH] 10s: … mode=v3 st=<wait|measure|burst|track> gate=<0|1> steps=N bad=N
                                                                                    ← v3：st＝wait（節拍閘門關著：黑幀、host 沒在出幀、影像停住，輸出只剩積分）／measure（收 5 筆）／
                                                                                       burst（定時步進與它的盲區）／track（PI 追蹤）；steps＝累計步進次數；bad＝失敗的輪數。
                                                                                       v3 的 slackEma＝目標＋誤差，err＝最近 7 筆的環狀中位數到目標的最短路徑
[VIPLE-VR-LATCH] step why=<acq|trim|reacq> err=…us center=…us target=…us burst=…ppm x …ms base=…ppm
                                                                                    ← §VR-LATCH-ACQ：開始一次定時步進（err 正值＝影像太早到；burst＝這段時間的週期修正與長度；base＝結束後改回的值）
[VIPLE-VR-LATCH] step result: moved=…us of …us err=…us -> <track|trim|backoff>         ← 那一步量完的結果：開始追蹤／再補一步／這一輪失敗（退避 5 s 起加倍、上限 60 s）
[VIPLE-VR-LATCH] step result: moved=n/a of …us err=n/a -> void                          ← 那一步量不到結果（量完之前 host 掉拍、影像停住或 LATCH 停了）：不算成敗
[VIPLE-VR-LATCH] opening acquire closed after N s (phase settled)                       ← v2：開場的一次對準收工，之後只靠 PI
[VIPLE-VR-LATCH] opening acquire closed after N s (arrival jitter: the steps kept reversing) ← 開場滿 30 秒後對準的方向又反過來 3 次：那是到達抖動，不是還沒收斂
[VIPLE-VR-LATCH] intro reset: host phase became <ontime|late> integWas=…              ← v2：連續 unknown 滿 2 秒後首度出現 host 判定，重置積分與 EMA 並重開 acquire
[VIPLE-VR-LATCH] period reset: old=…ms new=…ms integWas=…                             ← 顯示週期連續 5 筆偏離 > 2% 且彼此差 ≤ 2%，確認換更新率並重置
[VIPLE-VR-LATCH] ab -> mode=… targetPct=N                                               ← vr_latch_ab 的同場 A/B 每次切換（切換後第一個 10 s 視窗不要算）
[VIPLE-VR-LATCH] trace arm=<a|b> dt=100ms n=N ph=… ppm=…                                ← §VR-LATCH-CENTER：只在設了 vr_latch_ab 的場次每 10 s 一行；64 格字元（A–Z a–z 0–9 +/），ph＝slack 取模 0～T（沒採計印 .），ppm＝當下送出值（−320～+320 夾住），最多 256 筆
[VIPLE-VR-LATCH] vr_latch_ab could not be parsed (…) - ignored                          ← 格式錯：當成沒設
[VIPLE-VR-KICK] dev: PostPresent free-run for N ms                                      ← server（dev，`vr_dev_kick_every_s`，2026-10-10）：把 driver 的節拍模式暫時改成
                                                                                           「PostPresent 立即返回」N 毫秒的那一刻。host 直通落在多一格的時序（B）時，這一下會把它
                                                                                           推回等遊戲這一格（A）；本來就在 A 時狀態不變、那 10 秒多 3～4 張幀
                                                                                           （`steam_frame_client.md`「host 直通時的兩種時序」）。多出來的那幾張在 timing ring 裡
                                                                                           是「跨 0 格」的紀錄：server 知道這一段是自己開的，節拍偵測器不把它們當成不可能的值，
                                                                                           另外計在下面 `timing 10s` 行尾的 `freeRun`（不影響 `cadence`，也不會有 suspect 警告）
[VIPLE-VR-KICK] one period behind the game (presentPhase p50=… p90=… ms over N frames, echoAge p10/p50=…/… ms over M frames, period … ms): free-run for … ms (#n)
                                                                                    ← server（§VR-DIRECT-KICK，`vr_direct_kick = enabled`，2026-10-10；echoAge 是 2026-10-11 加的）：host 直通
                                                                                       落在多一格的時序（B）連續 3 秒，自動做一次 kick 的那一刻。判定為 B 要最近 1 秒的兩個量都成立
                                                                                       （每 100 ms 評估一次）：presentPhase 至少 24 張、p50 < 1.15 ms、p90 < 2.2 ms（印的 p50／p90／N 就是
                                                                                       那一秒的）；回聲年齡至少 24 筆、p50 ≥ 5.5 ms＋半個週期（60 Hz 是 13.8 ms、72 Hz 12.4、90 Hz 11.1；
                                                                                       印的 echoAge p50／M 就是那一秒的）。echoAge 的 p10＝同一秒的第 10 百分位，只印不判：判定只比中位數
                                                                                       的下限，追蹤樣本一陣一陣到（相鄰兩批隔 22 ms 以上）時沒有多一格的畫面 p50 也會過門檻，那時 p10
                                                                                       還是只有幾毫秒；真的多一格時每一張都舊一格，p10 照理和 p50 差不多（還沒有實際的數據，收到再決定
                                                                                       要不要把 p10 加進判定）。回聲年齡＝[VIPLE-VR-CAP] 10s 行的 echoAge 同一個量（影像 Present
                                                                                       的時刻減掉它用的姿態被發布給 driver 的時刻），擷取端每收下一張對到姿態的影像交一筆。60 Hz 量到
                                                                                       等遊戲這一格（A）4.4～7.7 ms、B 17.7～20.7 ms：B 多 13.0～13.3 ms，不是整整一個週期（B 的 Present
                                                                                       在格內也早 2～3 ms），所以 13.8 ms 的門檻離 A 的上緣 6.1 ms、離 B 的下緣只有 3.9 ms；72／90 Hz
                                                                                       沒有量測，照同樣的差外推，B 的下緣離門檻只剩約 2.4 與 1.0 ms。
                                                                                       只看 presentPhase 會誤判：2026-10-11 遊戲還在載入、第 0 層是合成器自己的畫面的那一兩分鐘連推三次
                                                                                       都沒有變化（當下 presentPhase p50 0.79～1.00 ms）。對照 log，那三次都在 client 不在的時候——斷線後
                                                                                       沒有追蹤樣本、影像都對不到姿態，或沒有串流在擷取——判定的視窗裡一筆回聲年齡都沒有；同一段載入、
                                                                                       追蹤樣本還在到的視窗，回聲年齡 p50 是 2.7～5.2 ms（presentPhase p50 1.17～2.13 ms）。兩種現在都不推：
                                                                                       沒有回聲年齡、或回聲年齡沒有多一格，就不會有這一行；頭部靜止的無人場次回聲年齡不可靠，也可能
                                                                                       不會有。presentPhase 像 B 而回聲年齡不成立的時候，印的是下面的 not kicking 行。
                                                                                       period＝host 的顯示週期；free-run＝PostPresent 立即返回多久（週期 × 1.25，夾在 20～40 ms）；
                                                                                       #n＝這個 generation 的第幾次。只在 host 週期 ≥ 11 ms（約 90 Hz 以下）時會有；握手後前 5 秒不評估；
                                                                                       離上一次 kick（含 dev 的）至少 5 秒。當下做不了的（另一段定時步進還沒結束）不印，B 再連續成立
                                                                                       3 秒才再試
[VIPLE-VR-KICK] result: waits for the game again (presentPhase p50 … -> … ms, echoAge p50 … -> … ms)
                                                                                    ← 那一次的結果（kick 之後 2 秒出來：前 500 ms 的樣本不看，接著 1.5 秒的 presentPhase p50 ≥ 2.0 ms）：
                                                                                       回到等遊戲這一格（A）。兩組數＝kick 之前、之後的 p50。成不成功只看 presentPhase；echoAge 只是印出來
                                                                                       對照（回到 A 應該少將近一個週期：60 Hz 約 13 ms），那 1.5 秒的回聲年齡不到 24 筆時箭頭後面印 n/a
[VIPLE-VR-KICK] result: no change (presentPhase p50=… ms, echoAge p50=… ms); next try in … s
                                                                                    ← 沒有變化（那 1.5 秒的 presentPhase p50 < 2.0 ms：還是 B，或剛好開了儀表板）。下一次最早要等
                                                                                       10／30／90／300 s（之後都是 300；成功一次就歸零），而且那時還要是 B（兩個量都成立）才會做。
                                                                                       presentPhase p50=n/a＝那 1.5 秒不到 24 張（幾乎沒有 Present），量不出來，照沒有變化退避；
                                                                                       echoAge p50＝同一段的回聲年齡（不到 24 筆印 n/a），只是印出來對照
[VIPLE-VR-KICK] the game's frame takes most of the period (presentPhase p90=… of … ms): leaving the timing alone from now on
                                                                                    ← 跟在 result: waits for the game again 後面：回到 A 之後那 1.5 秒的 p90 超過週期的 80%（遊戲一幀
                                                                                       佔掉大半個週期，留在 B 不一定比較差，而我們推不回 B）。這個 generation 之後不再 kick
[VIPLE-VR-KICK] 20 tries on this connection: leaving the timing alone from now on       ← 跟在第 20 次的 result 後面：一個 generation 最多 20 次，用完了，之後不再 kick
                                                                                       （那一行如果是 no change，它的 next try 不會發生）。driver 重連（新的 generation）才重新算
[VIPLE-VR-KICK] not kicking: presentPhase p50=… p90=… ms over N frames looks one period behind, but echoAge p10/p50=…/… ms over M frames does not (needs p50 >= … ms over >= 24 frames)
                                                                                    ← server（2026-10-11）：只有 presentPhase 那一邊像多一格——已經連續 3 秒，只看它的舊規則這時就 kick 了——
                                                                                       回聲年齡卻不成立，所以不推。數字＝這一次評估的那 1 秒視窗；needs＝回聲年齡的門檻（5.5 ms＋半個週期）與
                                                                                       筆數下限。M=0 時 echoAge 印 n/a：一筆回聲年齡都沒有（沒有串流在擷取、client 斷線沒有追蹤樣本、影像
                                                                                       都沒有對到姿態）。0 < M < 24 時數值照印，擋下來的是筆數。怎麼讀：
                                                                                       ・M 接近每秒的張數、p50 只有幾毫秒＝合成器自己的畫面（遊戲還在載入）之類，本來就沒有多一格；
                                                                                       ・M=0 而同一段 [VIPLE-VR-CAP] 10s 的 echoAge 有數值＝回聲年齡沒有交到偵測器（交接壞了）；
                                                                                       ・p50 離門檻很近、或 M 在 24 上下＝可能真的多一格卻推不出去（頭不動、對到姿態的影像不到四成；
                                                                                         72／90 Hz 的門檻是外推的）。
                                                                                       一條連線（generation）最多每 60 秒一行；不看退避與 5 秒的間隔（它說的是判定，不是 kick）；等結果的
                                                                                       那 2 秒與「leaving the timing alone」之後不評估，不會有。這一行不改變任何狀態
[VIPLE-VR-KICK] echo ages are arriving from the capture thread (first: … ms)            ← server（2026-10-11）：這條連線第一次收到擷取端交來的回聲年齡（每個 generation 一行）。整場都在等遊戲
                                                                                       這一格、沒有 kick 也沒有 not kicking 行的時候，靠它知道擷取端 → bridge 的交接是通的；數值應該和
                                                                                       [VIPLE-VR-CAP] 10s 的 echoAge 差不多。只在偵測器會動作的 generation（host 週期 ≥ 11 ms）才收，所以
                                                                                       120 Hz 不會有這一行
[VIPLE-VR-DRV] timing 10s: recs=… posehistMiss=N periodPpm min/max=a/b presentPhase p50/p95/p99/max=… ms bursts=N[ kicks=N]
                                                                                    ← periodPpm＝driver 這個視窗實際採用的週期相對標稱值（v2 在 ±350 內；有步進的視窗約 ±4000）；
                                                                                       presentPhase＝每一幀的 Present 落在虛擬 vsync 格內的位置（遊戲算完的時刻的抖動就在這裡）；
                                                                                       bursts＝走完的定時步進數（kick 結束時也算一次）；kicks＝這個視窗裡開始了幾次 kick（dev 的定時與
                                                                                       自動的都算）。kicks 這一欄只在 `vr_direct_kick = enabled` 或 `vr_dev_kick_every_s` 不是 0 時才有
[VIPLE-VR-TIMING] 10s: … mtp p50/p95=…ms newPer10s=N                                    ← client 這 10 s 顯示了幾張新影像（和 client 的 MTP10 frames new 對照）
[VIPLE-VR-LATCH] 10s: … mode=<legacy|v2|v3>[ st=… gate=… steps=… bad=…] overloadHeld=N   ← §VR-FENCE-LATE（2026-10-09）：行尾再加 overloadHeld＝這 10 s 走 hold（沒有餵進控制器）的 LATCH 筆數
                                                                                       （含在 rx 裡）。走不走 hold 看擷取端發布的決定：預設（vr_capture_overload = late）就是過載旗標（[VIPLE-VR-CAP] overload on），cadence 時見 [VIPLE-VR-CAP] hold 行。
                                                                                       那段期間三種模式的 ppm 都只剩積分（比例項拿掉）、integ 不動，也不會被當成 LATCH 停了而
                                                                                       衰減；legacy／v2 的 err 印 0（v2 的 slackEma 因此等於目標），v3 是 st=wait gate=0。
                                                                                       vr_capture_late = disabled 時恆為 0
```

2026-10-10 起（§VR-CADENCE；既有欄位的順序不變，新欄位都加在行尾）：

```
[VIPLE-VR-DRV] timing 10s: recs=… bursts=N cadence=<unknown|locked|slip|unsure> why=<none|marginal|heavy|recovering|recent|fraction|suspect|proving> div=<d> slips=<n> masked=<n> hitches=<n> skipped=<n> early=<n> slipSecs=<n> burstMax=<n> slipGapMaxMs=<ms> edge=<n> thrMax=<n> noTgt=<n> zeros=<n> negative=<n> restarts=<n> orphans=<n> freeRun=<n>
                                                                                    ← server 那一行（recs= 開頭的）行尾加 Present 節拍偵測器的結果。擷取端的兩個開關怎麼設都印；這個 generation 沒有 session config 時不印。
                                                                                       訊號是 timing ring 的 VRIPC_TE_VSYNC_VIRTUAL.arg1＝這次 PostPresent 跨了幾個虛擬 vsync 格，**準時是 1**（vr_ipc_abi.h 那一行的註解寫的是
                                                                                       「跳過的 vsync 數」，實際的值是跨的格數；那個檔和 driver 共用，等下次動 driver 一起改）。比節拍多跨 1 格＝滑動；多跨 2 格以上而且至少多 16 ms＝卡頓。
                                                                                       cadence／why／div＝印的當下偵測器的狀態（意思同 [VIPLE-VR-CAP] cadence 行；div＝每幾格一次 Present，unknown 時是 0）。
                                                                                       其餘是這 10 s 的計數：slips＝不屬於卡頓的滑動；masked＝卡頓後 3 s 內的滑動；hitches＝卡頓；skipped＝所有可用紀錄多跨的格數合計；
                                                                                       early＝比節拍少跨（div ≥ 2 才有）；slipSecs＝有 slips 的整秒數；burstMax＝單一整秒內最多幾個 slips；slipGapMaxMs＝這個視窗內
                                                                                       相鄰兩個 slips 最久隔多久；edge＝在節拍上、但 Present 落在格內最後 14% 的張數（只印不判）；thrMax＝看到的最大 nFramesToThrottle；
                                                                                       noTgt＝沒有輸出目標的紀錄；zeros／negative＝有輸出目標而跨 0 格／負值；restarts＝一次跨超過 2 s；orphans＝配不到同一幀其他紀錄的
                                                                                       VSYNC_VIRTUAL（紀錄掉了，不用）。欄位名刻意不和 driver 自己那一行（presents=… missed=… noTarget=…）重複。
                                                                                       freeRun＝有輸出目標而跨 0 格、但落在 server 自己把節拍模式寫成「PostPresent 不等虛擬 vsync」的那一段
                                                                                       （含寫回之後的 100 ms）的筆數：dev 的 vr_dev_kick_every_s 每次約 20 ms（[VIPLE-VR-KICK]）與 selftest 的節拍實驗。
                                                                                       那時合成器在同一格裡多跑幾輪，多出來的幾輪就是跨 0 格——合法的，不算進 zeros、不算不可能的值；
                                                                                       每個格點仍然恰好有一筆跨 1 格的紀錄，所以節拍的判定不受影響。沒開那兩種東西時恆為 0。
                                                                                       鎖住時：cadence=locked why=none div=1，slips／masked／hitches／skipped／zeros／negative／restarts／orphans 都是 0。
                                                                                       div=1、沒有卡頓時 skipped 應等於 driver 那一行的 missed（兩行的視窗錯開約 1～4 s）；對不上就是組幀或 arg1 的語意有問題。
[VIPLE-VR-DRV] cadence input suspect gen=<n>: impossible values in the timing records; Present cadence not used (the late-frame flag decides)
                                                                                    ← warning，每條連線一次：10 s 內有 3 筆不可能的值（跨 0 格或負值、一次跨超過 2 s）。這段期間偵測器報 unsure why=suspect，
                                                                                       擷取端照 late 旗標決定；10 s 內不到 3 筆才恢復。看同一段時間 timing 10s 行的 zeros／negative／restarts。
                                                                                       最可能的原因是 driver 與 server 的版本不一致（arg1 的語意不是「準時＝1」）。
                                                                                       dev 的 vr_dev_kick_every_s 不會觸發它（那一段的 0 計在 freeRun）；開著 kick 還看到這一行，照樣是上面的原因。
[VIPLE-VR-LATCH] 10s: … overloadHeld=N lockR=<0.00～1.00|n/a> lockRmin=<…|n/a> lockRmax=<…|n/a> lockN=<n>
                                                                                    ← lockR＝LATCH 樣本的相位一致性：最近 40 筆（8 s 內）的 slack 取模一個週期之後各當成一個單位向量，平均向量的長度。
                                                                                       0＝均勻散開（樣本沒有眾數）、1＝全部同相；不到 20 筆印 n/a。lockR／lockRmin／lockRmax＝這個視窗最後一次、最小、最大的值；
                                                                                       lockN＝這個視窗收的樣本數（重複的 frameId、|slack| 超過 1.5 個週期的不算）。被 hold 的樣本也算在裡面。只是診斷，不參與任何決定。
                                                                                       取模用的週期＝host 虛擬 vsync 週期與顯示週期的較小值（半速串流是顯示的那一個）；被 hold 的 LATCH 用那一則自己帶的顯示週期，
                                                                                       所以從第一則起就被擋、或擋著的時候換更新率，數字也是對的。
                                                                                       參考值（由頭盔 log 的直方圖換算，母體是所有發布的影像，和每 100 ms 一筆的 LATCH 不完全相同）：鎖住的視窗 0.31～0.80（中位數 0.63），
                                                                                       解析度倍率 400% 0.08～0.30。v3 有定時步進的視窗 lockRmin 會偏低（相位是被刻意移動的）；vr_latch_ab 切換之後重新收樣本。
```

- **沒趕上格線的影像不採計（§VR-LATCH-ONTIME，2026-12-20）**：只有走自己 runtime 的場次（Linux 主機、Windows 雙顯卡）有資料；SteamVR 的場次、舊 runtime 照原本的做法。
  runtime 在 `xrWaitFrame` 算這一幀的放行時刻離虛擬 vsync 的格線多遠，隨算圖姿態的戳記交給 server；超過 0.5 ms 的影像（以及緊接在後面的第一張、
  重送的舊畫面）相位是任意的，量到它的 LATCH 不進比例項、積分與一次對準。連續 0.5 秒沒有可用的樣本就只輸出積分（積分不動），滿 10 秒則恢復後
  重新開放一次對準。有資料的場次，最近 20 筆樣本的一致性低於 0.7 時積分也不動。client 的 LATCH 沒有帶 host 幀號（舊版）時，
  看最近 150 ms 送出的影像，至少一半沒趕上才不採計。
  - `[VIPLE-VR-LATCH] 10s: … lockN=<n> lateSkips=<累計> lockC=<0.00～1.00|n/a> host=<unknown|ontime|late> cohFrozen=<累計> perJump=<累計>`：`lateSkips`＝這一場累計沒有採計的 LATCH；
    `lockC`＝只看採計的樣本的 `lockR`（**遊戲會掉拍時看這個**，`lockR` 含掉拍的樣本，本來就低）；`host`＝最近一則的判定；
    `cohFrozen`＝累計因一致性不足（`lockR < 0.7`）而擋下積分的筆數；`perJump`＝累計因未確認的顯示週期跳動而被忽略的筆數。
    `lateSkips` 一直增加、`lockC=n/a`＝遊戲每一格都趕不上，這時沒有相位可鎖，`ppm` 應該等於 `integ` 而且兩個都不動。
  - `[VIPLE-VR-CAP] runtime 10s: … offGrid=<沒趕上格線的影像>/<有資料的影像>`：`0/0`＝runtime 沒有交資料（舊版 runtime、或節拍不是跟著 server）。
- **過載時不採計（§VR-FENCE-LATE）**：host 擷取端的過載旗標設著時（fence 等待超過第一段等待、影像晚到；不一定是 GPU 壓滿），LATCH 量到的 slack 與 CLIENT_TIMING
  回報的姿態落後反映的是 GPU 排隊，不是節拍或預測時間。2026-10-09 的事故裡（舊規則的拆線循環，頭盔每秒只收到約 10 張黑幀）v2 的 ppm 頂到 +200、積分累積到 +118。
  旗標設著的期間：LATCH 樣本不進控制器（`overloadHeld`），輸出只留積分（學到的時鐘差）——旗標要看滿一段時間才設，設起來之前漏進去的
  幾筆已經把比例項帶偏（v2 三筆就頂到 ±200 ppm），所以不照原樣凍結；§VR-PREDICT 把那一秒當成沒有樣本（不探測、不追蹤、不更新下一場的
  起始值）。
  旗標清掉後 legacy／v2 的平滑值從第一筆新樣本重新開始，v3 重新收滿節拍閘門再量相位。
  §VR-CADENCE（2026-10-10）：以上是預設的 `vr_capture_overload = late`。`cadence` 時 LATCH 與 §VR-PREDICT 分開判（`[VIPLE-VR-CAP]` 的 `hold` 行）：
  跑滿更新率、只是每一張都晚的遊戲，LATCH 照常進控制器（它要的是影像到達的相位取模一個週期之後穩定），§VR-PREDICT 仍不取樣（它要的是絕對延遲穩定）；
  Present 鎖不住虛擬 vsync 時兩者都不取樣，即使沒有一張影像晚到。
  還沒處理的：旗標設起來之前的那一個 CLIENT_TIMING 視窗仍會被 §VR-PREDICT 採計；探測走到一半遇到過載時，前後的視窗會隔著過載相比。
- client 每 100 ms 送 0x5507/08 LATCH、每 1 s 送 0x5507/06 CLIENT_TIMING（都走 ch 0x07 unsequenced）；定義見 `vr_protocol.md` §4.5。
- `decode p50/p95`：2026-10-05 起是 decoder 執行緒記的單幀解碼延遲（DU 進佇列到解出，與統計浮層同定義；`VrDecodeTiming`），
  之前的 client 一律填 0。
- client 的 `[VIPLE-VR-MTP10]` 尾端（2026-10-05 起）：`frames new=N repeat=N skip=N mismatch=N`——新影像、latch 時沒有新影像
  （重複幀）、兩次 latch 之間到了兩張以上而沒顯示的、xrEndFrame 時 runtime 會用的影像不是 projection 姿態所屬那張（錯配一幀）。
- client 的 `[VIPLE-VR-POSEERR] 10s` 尾端：`rot>1deg=…% >3deg=…% edge(>Xdeg overscan)=…%`——旋轉誤差超過 overscan 的幀
  會在重投影時露出沒畫面的邊（dev `--vr-overscan` 0 時任何誤差都會露）。2026-10-10 起，dev `--vr-synthetic-hmd` 的場次
  在最後面再接 ` ref=synthetic`（整行改對合成的頭部軌跡量，見上面 `[VIPLE-VR-POSEERR]` 的說明）；沒開時這一行不變。
- client 的 `[VIPLE-VR-INPUT] 10s` 尾端：`vel L n=… linValid=…% angValid=…% |v|max=… |w|max=…`（右手同），runtime 回報的
  控制器速度有效率與最大值（無效時送 0，SteamVR 就不外插拍子）。
- pcvr 才把 ppm 寫進 driver pacing；stub 只記錄。

### `[VIPLE-VR-HOTSPOT]` —— host 自動連頭盔熱點與看門狗（§VR-HOTSPOT-AUTO／§VR-HOTSPOT-WATCHDOG，2026-10-31）
伺服器端（`Sunshine/src/platform/windows/misc.cpp`）。SSID 只印前 3 字元、金鑰只印長度。
```
[VIPLE-VR-HOTSPOT] received ssid=abc*** keylen=%d band=6GHz
[VIPLE-VR-HOTSPOT] profile set | already connected - ensuring the reconnect profile | connect failed err=…
[VIPLE-VR-HOTSPOT] watchdog: adapter disconnected from the headset hotspot
[VIPLE-VR-HOTSPOT] watchdog: disconnected for %d s - restarting the adapter (n/max)
[VIPLE-VR-HOTSPOT] watchdog: adapter restart done|failed
[VIPLE-VR-HOTSPOT] watchdog: adapter connected again after %d s
[VIPLE-VR-HOTSPOT] watchdog: still disconnected after %d restart(s) - giving up for this session; unplug and replug the adapter
[VIPLE-VR-HOTSPOT] watchdog: adapter not present - not restarting (query err=…)
[VIPLE-VR-HOTSPOT] watchdog: adapter present but never joined in this round - retrying slowly, no adapter restart
```
  - 看門狗監看送過熱點資訊的那一場（VR，以及 §HOTSPOT-FLAT 的平面場次）；**這一輪連上過**、之後斷線連續 30 s 才重啟，每場最多
    `vr_hotspot_restart_max` 次（預設 2）、間隔至少 2 min。這一輪從沒連上過不為它重啟（提早重啟那一次除外，見下面 §HOTSPOT-ADAPT）。
    舊版的 `connect ok` 那一行已經沒有了。

host（§VR-HOTSPOT-FASTJOIN，2026-11-16）：熱點資訊到達後 40 秒內，網卡是「未連線」就每 2 秒再連一次
（頭盔在串流開始時才開熱點，約 3 秒後才出現；只靠 Windows 的自動連線要 20～30 秒，主動重試後約 6 秒）：
```
[VIPLE-VR-HOTSPOT] joined the headset hotspot N ms after the hotspot info (K extra connect attempt(s))
[VIPLE-VR-HOTSPOT] not joined after N s (fast-join window W s[, adapter back B s after the hotspot info]; …) - no verdict; retrying slower (5/10/20/40/60 s), no adapter restart unless it joins first
```
（2.0.249 起；舊版是 `not joined after 40 s … - leaving it to the automatic reconnect`。提早重啟後介面晚回來時快速加入的期限會延長，最晚到第 60 秒。）
host（§VR-HOTSPOT-YIELD，2.0.207）：這張網卡上有別的程式在連（host 的 Steam 開著時它自己一直用暫時設定檔連，而且會中斷
不是它發起的連線）就退讓，不再自己連；收到熱點資訊後先聽 3 秒（上一場看過別人時 11 秒），沒有別人才照 FASTJOIN 連。
`joined …` 那一行的括號改成 `(K connect attempt(s) of ours[; the connection was left to the other program])`：
```
[VIPLE-VR-HOTSPOT] another program (usually Steam) is connecting this adapter N ms after the hotspot info - leaving the connection to it (K attempt(s) of ours so far)
[VIPLE-VR-HOTSPOT] the other program stopped connecting this adapter - connecting it ourselves
```
host（§VR-HOTSPOT-OTHER-SSID）：host 的 Steam 處在讀不到網卡序號的狀態時，會每約 43 秒用暫時設定檔連一個和頭盔熱點
不同名稱的 SSID，約 2 秒失敗、卻先切掉已經連好的連線。看門狗用通知（`WLAN_CONNECTION_NOTIFICATION_DATA`）裡的
`dot11Ssid` 和這一輪 arm 的熱點 SSID 比對：同名（或 SSID 空白＝不知道）照舊退讓；不同名不更新上面的退讓安靜時間，
等它那一次結束（最多 4 秒）就立刻自己連（看門狗會被通知提早叫醒，不等 5 秒輪詢與 5 秒重連間隔）；
快速加入階段只看到不同名時也照沒有別人處理，但它還在連時不發我們的連線。別人用不同名稱成功連上（使用者把這張卡
連去別的網路）時照舊退讓，不搶回來。接回失敗之後照舊每 5 秒重連；這一條快速接回不重啟網卡、不計入重啟次數。
診斷行第一次看到時印、之後每 60 秒最多一行；不含 SSID、密碼、BSSID：
```
[VIPLE-VR-HOTSPOT] another program keeps trying a different network on this adapter - this session N cut(s), average recovery N s
```
host（§VR-HOTSPOT-RESTART-EARLY，2.0.233）：熱點資訊到達 12 秒後還沒連上，就重啟這張網卡一次（算進 `vr_hotspot_restart_max`）。
閒置一段時間之後 Windows 會一直回報找不到這個網路，等不到頭盔 45 秒的期限；重啟後約 6～10 秒連上
（2026-11-19 實測：閒置兩小時後 12 秒重啟、23 秒連上）。`joined …` 那一行的括號會多 `after an early adapter restart`：
```
[VIPLE-VR-HOTSPOT] not joined 12 s after the hotspot info - restarting the adapter early (n/max)
[VIPLE-VR-HOTSPOT] early adapter restart done|failed
```

§FLAT-ML（2.0.213 起，平面／2D 場次的多連線：每張網卡一條 UDP、影像與音訊各送一份）。log 沿用 `[VIPLE-VR-LINK]`
（每條連線的 10 秒統計、`link N confirmed`、`hot-add` 都和 VR 相同），另外多這幾行：
```
client  [VIPLE-VR-LINK] flat (2D) session: the server accepted multi-link - video and audio go over every usable network interface (MP-QUIC stays off for this session)
client  [VIPLE-VR-LINK] flat (2D) session: only N network interface(s) can reach the host and MP-QUIC is in use - multi-link not requested
client  [VIPLE-VR-LINK] flat (2D) session: the host address in use is not on a subnet of any of this device's network interfaces - multi-link not requested
client  [VIPLE-VR-LINK] flat (2D) session: the host is reached through a VPN - multi-link not requested
host    [VIPLE-VR-LINK] flat (2D) session: multi-link negotiated (fps=N, loss repair offered - on only if the client asks for it)
```
（2.0.251 起：單一網卡、不走 MP-QUIC 的區網場次也要求多連線，好讓 §FLAT-REPAIR 補傳；條件改看「host 位址和本機網卡同網段」，不再看是不是私有位址。
舊版的 `only N network interface(s) can reach the host - multi-link not requested` 與 host 的 `repair=off, ctrl=off` 已不再出現，見第 4 節「2D 丟包後的恢復」。）

§ML-LINUX（2026-12-06，2.0.451 之後的版本）：Linux 主機也宣告平面多連線（`FLAT_ML`；macOS 照舊不宣告），上面那幾行在 Linux 主機同樣會出現。
Linux 主機另外把非主連線的 socket 綁到擁有那個 server 位址的網卡（`SO_BINDTODEVICE`）——只在那張卡和另一張非 VPN 網卡同網段時；
主連線、單一網段、VPN 位址都不綁也不記。VR 與平面場次共用（Windows 不做這件事）：
```
host    [VIPLE-ML-BIND] link N bound to <ifname> (server <addr>; rp_filter=R arp_ignore=A)
host    [VIPLE-ML-BIND] link N SO_BINDTODEVICE <ifname> failed: <strerror> - sending follows the route table (it may leave through another card)   (warning)
host    [VIPLE-ML-BIND] link N server <addr> (<ifname>): not bound - arp_ignore=0 arp_filter=F/F, another card may answer ARP for this address so packets can arrive elsewhere; sending follows the route table
host    [VIPLE-ML-BIND] link N on <ifname>: rp_filter=1 (strict) - the kernel may drop this link's PINGs … (set net.ipv4.conf.<ifname>.rp_filter=2 to allow it)   (warning)
host    [VIPLE-ML-BIND] link N audio rebuild: SO_BINDTODEVICE <ifname> failed: <strerror>   (warning；§AUDIO-TX-GUARD 只重建音訊 socket 時)
```
- 判讀：兩張卡同網段、client 把某條連線配到第二張卡的位址時才會有 `bound to`；那一行之後兩張卡的 `/sys/class/net/<卡>/statistics/tx_bytes` 都該有量。
  `not bound - arp_ignore=0`：多數發行版的預設，綁了反而可能收不到（ARP flux），這時照舊走路由表。
- 設定頁「網路」分頁的「多連線」＝`vr_multilink`（自動＝`auto`、關閉＝`disabled`；`all`／`always`／`primary` 只能寫在設定檔，頁面照原值顯示）；
  旁邊列出 `/api/net-interfaces` 回的本機網卡（和 `/serverinfo` 的 `<NetworkInterface>` 同一份清單）。

控制連線換路（§CTRL-TAKEOVER、§CTRL-LINK-LOCAL、§CTRL-REGAIN，VR 與平面共用）：
```
host    [VIPLE-VR-LINK] control connection taken over by a new connection from the same client (<ip>:<port>) - the old one is dropped
client  [VIPLE-VR-LINK] control reconnect: the link on <local> gets no answer - using the interface of another live link (<local> '<ifname>')
client  [VIPLE-VR-LINK] control connection now on interface '<ifname>' (local=<ip>)
client  [VIPLE-VR-LINK] control connection: the session interface has been answering for 15 s - moving back to it
```
換路花多久看 client 的 `§Q-ENET-RECONNECT: ENet reconnected! (§M01-C after N ms, attempts=…, rejects=…)`。

§HOTSPOT-FLAT（2.0.210，平面／2D 場次也用頭盔熱點當第二條路徑）：host 在 `<VipleStreamVR>` 多宣告 `0x200`
（`VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT`），平面場次的 0x5507 只認 HOTSPOT_INFO（2.0.252 起另認 HOTSPOT_STATE；§FLAT-ML 的 LINK_HELLO 也收）、其餘照舊丟掉；client 在「不是經 VPN、這一場有
MP-QUIC、host 有這個能力」時照 VR 場次一樣開熱點、送熱點資訊，並把熱點上的裝置位址交給 MP-QUIC 當 alt peer
（開場時一次，之後每 5 秒補）。熱點的 log 沿用 `[VIPLE-VR-HOTSPOT]`，路徑看 `[VIPLE-MPQUIC] §MP-ONLINK`／`§Q.path-recovery`：
```
[VIPLE-MPQUIC] §HOTSPOT-FLAT: alt peer <ip>:48010 added mid-session (path is built by the next recovery pass)
```

host（§VR-HOTSPOT-PROFILE，2.0.209）：設定檔名稱改成熱點的 SSID、手動連線（以前 `VipleStream-Frame`、自動）。host 的 Steam 用
SSID 當名稱認連線，名稱不對會切掉我們的連線、甚至停止連線（它的紀錄：Steam 的 `logs/remote_connections.txt`，
`Incorrect profile connected`／`Connect event`／`RTK_VRFeatureConfig`）。別人的連線改用連線模式（暫時設定檔）分辨；
斷線後沒有別人在連時看門狗每 5 秒自己重連。
```
[VIPLE-VR-HOTSPOT] removed the old auto-connect profile (VipleStream-Frame)
[VIPLE-VR-HOTSPOT] already connected - ensuring the reconnect profile
```

client（§FRAME-HOTSPOT-EARLY，2.0.208，`framehotspot.h`＋`vrlauncher.cpp`；App 看到已配對、能跑 VR 的 host 用區網位址上線時
就先開熱點，讓 host 的 Steam 在選遊戲的時候連好；60 秒內沒有裝置連上、也沒有場次接手就關，場次開始時照 AUTO 再開）：
```
[VIPLE-VR-HOTSPOT] app: a paired host is online on the local network and the streaming adapter hotspot was off - switched it on ahead of the first game; it is switched off again if nothing joins within 60 s, and when the app exits
[VIPLE-VR-HOTSPOT] app: a device joined the hotspot after about N s - keeping it on
[VIPLE-VR-HOTSPOT] app: nothing joined the hotspot within 60 s - switched off again (a game on the local network switches it on again)
[VIPLE-VR-HOTSPOT] app: softapmanager did not accept create - hotspot left off
[VIPLE-VR-HOTSPOT] auto: the hotspot was switched on when the app started (a device is already connected to it|nothing connected to it yet - waiting for the host)   ← 場次接手
```

client（§FRAME-HOTSPOT-AUTO，2026-11-15～16，同一個檔；區網的 VR 場次、熱點關著時自動開，host 沒連上就關）：
```
[VIPLE-VR-HOTSPOT] auto: the host is on the local network and the streaming adapter hotspot was off - switched it on; it is switched off again if the host does not join within about 45 s (up to 75 s while the host reports it is still connecting), and when this session ends | and when the app exits (it stays on between games)
[VIPLE-VR-HOTSPOT] auto: the host joined the hotspot after N s - keeping it on (…)
[VIPLE-VR-HOTSPOT] auto: <原因> - hotspot switched off again
[VIPLE-VR-HOTSPOT] auto: the session ended - hotspot left on until the app exits        ← 串流行程是 App 開的：留給下一個遊戲
[VIPLE-VR-HOTSPOT] auto: the session ended - hotspot switched off again                  ← 直接從命令列跑的串流：自己就是 App
[VIPLE-VR-HOTSPOT] auto: the hotspot is still on from the previous session with this host (host connected|waiting for the host again)
[VIPLE-VR-HOTSPOT] auto: the hotspot is on from a session with another host - waiting about 45 s (up to 75 s while the host reports it is still connecting) for this host to join (N device(s) of the previous one ignored)
[VIPLE-VR-HOTSPOT] auto: the app is exiting - hotspot switched off again
[VIPLE-VR-HOTSPOT] auto: hotspot switched off (the app that switched it on ended without switching it off)
[VIPLE-VR-HOTSPOT] auto: remote session and the hotspot we switched on earlier has nothing on it - switched off
[VIPLE-VR-HOTSPOT] auto: softapmanager did not accept create - hotspot left off
```
頭盔上常駐的 `update-hotspot.sh`（`journalctl --user -u viplestream-hotspot.service`）：
```
[VIPLE-VR-HOTSPOT] hotspot is off - kept the paired credentials from the Steam settings (ssid=abc*** keylen=N)
[VIPLE-VR-HOTSPOT] the app that switched the hotspot on is gone - hotspot switched off     ← 標記檔 120 秒沒被更新
```

client（§FRAME-HOTSPOT-PAUSE，2026-11-14，`moonlight-qt/app/streaming/framehotspot.h`；只在 Steam Frame 上有作用）：
```
[VIPLE-VR-HOTSPOT] streaming adapter hotspot paused for this remote session (…); interface down after N ms
[VIPLE-VR-HOTSPOT] streaming adapter hotspot restored
[VIPLE-VR-HOTSPOT] streaming adapter hotspot restored (a previous run paused it and ended without restoring)
[VIPLE-VR-HOTSPOT] streaming adapter hotspot was left paused by a previous run - keeping it paused for this remote session and restoring it at the end
[VIPLE-VR-HOTSPOT] remote session, but a device is connected to the headset hotspot - leaving it on
[VIPLE-VR-HOTSPOT] the hotspot is running but its create command cannot be read - leaving it on
[VIPLE-VR-HOTSPOT] softapmanager did not accept teardown - hotspot left on
[VIPLE-VR-HOTSPOT] could not restore the streaming adapter hotspot now - it will be retried; …
```
  - 暫停的條件：這一場經 VPN 連到 host、熱點正在運作、熱點上沒有任何對端（ARP 表）。使用者自己在 Steam 設定關掉的不碰，也不會被打開。
  - 沒有任何一行＝條件不成立（區網場次、熱點本來就關著、不是 Frame、沙箱沒有那兩個路徑）。
  - 這些行都不含 SSID 與金鑰。

#### 熱點自動啟閉的驗證、退避與狀態回報（§HOTSPOT-VERIFY、§HOTSPOT-ADAPT、§HOTSPOT-MISSING，2.0.245～2.0.260）

**為什麼**：頭盔自動開的熱點以前只看「熱點上有沒有裝置」決定留不留，掛著別台裝置時整場開著（熱點和家用 Wi-Fi 共用頭盔唯一的無線電，
開著就有丟包）；host 連不上時要等滿 45 秒，下一場又照樣開；host 這一端每場多重啟一次網卡、網卡重啟後查不到介面就整場放棄。

**§HOTSPOT-VERIFY（client，`moonlight-qt/app/streaming/framehotspot.h`）**
- 保留熱點的依據是**這一場有一條已確認的多連線走熱點**（`LiVrLinkOnDedicated()`：一條 ready 的連線、介面是 `wlanap*`、1 秒內收過 PONG）。
  熱點上的其他裝置不算數。沒有多連線的場次（`-1`）才看熱點上有沒有出現 host 自己的位址、host 回報 JOINED、或新裝置。
- 讀數是「沒有」時，要到期限而且讀數已連續 ≥ 10 秒才關。期限：舊 server 或還沒收到回報 45 秒；host 回報 JOINED＝連上時刻＋20 秒（夾在 45～75 秒）；
  host 回報 TRYING 且帶 SEEN 或 RESTARTED 旗標＝75 秒。會回報的 server 5 秒內沒有任何一則就退回 45 秒。
- 還在等 host 時每 1 秒輪詢一次，其餘每 5 秒。

**§HOTSPOT-ADAPT（client＋host；線上格式見 `docs/vr_protocol.md` §4.5.1）**
- client 沒開熱點或已關掉時不再把熱點資訊送給 host（`the hotspot is not on for this session - no (more) hotspot info is sent to the host`）；
  關熱點時送 C2S `HOTSPOT_STATE CLOSED`，host 立刻停止重試。開熱點（softapmanager 的 status＋create）在背景執行緒做，不卡主迴圈（§HOTSPOT-REOPEN-ASYNC）。
- **client 的失敗紀錄**：存在資料目錄的 `hotspot-nojoin`（每台 host 一行，最多 8 台，超過丟最舊的；權限 0600，暫存檔再 rename；7 天沒更新視為沒有）。
  - R 類（連不到）：連續失敗 1／2／3／≥4 次後各隔 10 分鐘／30 分鐘／90 分鐘／4 小時才再為這台開熱點；熱點關掉之後 host 才回報 JOINED 時次數降回 1。
  - S 類（host 的靜態原因：UNSUPPORTED、DISABLED、NO_ADAPTER）不走時間退避：下一場熱點關著時只送 `QUERY`，5 秒內沒答案就這一場不開，回 READY 才清紀錄並開熱點。
    DISABLED 一律延後關、其他兩種只在熱點上已有新裝置時延後，延後 20 秒內沒有連線才關。DISABLED 的紀錄照 R 類的時間退避會過期（再回 DISABLED 時不刷新時刻）。
  - App 啟動時（§FRAME-HOTSPOT-EARLY），**所有已知 host 都在退避中**才不先開（已知 host＝設定裡有伺服器憑證的那些；清單空的照常開；60 秒後再查一次）。
- **client 怎麼用 host 的回報**：UNREACHABLE／FAILED＝立刻關、記 R 類、送 CLOSED；REMOTE＝關但不記；JOINED／TRYING 只延長期限。已確認過連線之後否定的回報一律不理。
- **host**（`Sunshine/src/platform/windows/misc.cpp`）：快速加入（先聽 3 秒／11 秒、退讓、每 2 秒連一次、第 12 秒提早重啟）不變；
  - **判定連不上**：arm 後滿 22 秒（上一場看過別人在連時 30 秒）、這一輪從沒連上、看到的連線失敗 ≥ 4 次、這時沒有別人在連；提早重啟做過時另要
    介面回來後滿 8 秒、回來後自己連過一次、回來後新增 ≥ 2 次失敗、網卡是「未連線也沒在連」（§HOTSPOT-VERDICT-AFTER-RESTART）。介面晚回來時快速加入的期限延到
    min(回來＋18 秒, arm＋60 秒)。最後一次失敗的原因碼落在「看得到熱點」那一段就報 FAILED（帶 SEEN），否則 UNREACHABLE。
  - 判定之後重試 15 → 30 → 60 秒（之後每 60 秒）；沒判定的慢速重試 5 → 10 → 20 → 40 → 60 秒。**這一輪從沒連上過不重啟網卡**。
    連上過後斷線照舊每 5 秒重連、照舊重啟；記了放棄之後改成每 60 秒。
  - 每一則 INFO／QUERY 開新的一輪（世代號，§HOTSPOT-REQ-GEN），過期請求的結果不 arm、不回報；看門狗只替自己 arm 的那一場續命。
  - 狀態回報：變了就送，之後每 5 秒重送同一則；`vr_hotspot_autoconnect = disabled` 回 DISABLED、非 Windows 回 UNSUPPORTED。
- **§HOTSPOT-MISSING（host）**：重啟網卡後 30 秒內查不到介面就留在原階段等它回來；查不到持續 10 秒就重開 WLAN 控制代碼並重新註冊通知，
  重啟後 90 秒內每 10 秒一次，之外 20 → 40 → 60 秒；設定檔建不起來時報 FAILED（附原因碼）而不是 NO_ADAPTER；介面回來馬上重連。
- **log**（tag 都是 `[VIPLE-VR-HOTSPOT]`，不含 SSID 與金鑰）：
```
host    verdict: failed (hotspot seen, cannot connect)|unreachable N ms after the hotspot info (… last reason=0x.. <名稱> …) - next retry in 15 s, then 30 s, then every 60 s; no adapter restart unless it joins first
host    slow retry #n (never joined, N s after the hotspot info, after the verdict|no verdict; connect rc=…, last reason=…) - next in N s
host    joined the headset hotspot N ms after the hotspot info (late, after n slow retries …)
host    adapter not found for N s (query err=…) - reopened the WLAN handle (rc=…, #n, next in N s)
host    adapter is back after N s
host    no free interface, and the adapter of the previous round is not listed (probably restarting) - waiting up to N s
host    received state=closed|query from the client / the client closed its hotspot - … / query: … / status sent state=N …
host    a newer hotspot request (info, query or close) arrived … - this result is not reported
client  status state=N flags=0x.. attempts=N restarts=N elapsed=N.Ns reason=0x..
client  auto: this session has a link to the host over the hotspot (N s) - keeping it on
client  auto: no link to this host over the hotspot after N s (N other device(s) on it do not count); N time(s) in a row - not tried again for this host for N min
client  auto: the host reports it cannot reach the hotspot (state N: …) / … reports it will not join the hotspot by itself (state N, N s) - …
client  auto: no link over the hotspot after N s, but the host reports it is still getting there … waiting until N s
client  auto: no status from the host after N s - falling back to the N s wait
client  auto: this host could not join the hotspot a short while ago (N time(s) in a row) - … / this host reported it has no way to join the hotspot (N time(s)) - …
client  auto: switching the hotspot on in the background / softapmanager did not give a usable status - hotspot not switched on
client  sent hotspot state=closed|query to the host
client  app: every known host could not join the hotspot a short while ago - not switching it on ahead of the first game …
```
- **已知限制**：舊 server 收不到 CLOSED，照舊重試到它自己的期限；介面反覆閃斷只會讓判定往後延；已知 host 清單分不出哪些 host 會用熱點，
  不用熱點的 host 也算一台（結果是照常開）。2.0.245 commit 訊息寫的「記住這台 host 30 分鐘」已被上面的退避表取代。

Linux host（§HOTSPOT-LINUX，2.0.466，`Sunshine/src/platform/linux/vr_linux_hotspot.cpp`；說明與權限見 `docs/linux_hotspot.md`）：
```
[VIPLE-VR-HOTSPOT] joining the headset hotspot on wlanX (temporary in-memory connection, no default route) | already connected on wlanX
[VIPLE-VR-HOTSPOT] wlanX: state=N flags=0x.. nm_reason=N attempts=N after N s[ - joined the headset hotspot]
[VIPLE-VR-HOTSPOT] wlanX: stream ended or the headset closed its hotspot - left the hotspot and removed the temporary connection
[VIPLE-VR-HOTSPOT] no free wireless interface (busy=N unavailable=N band_mismatch=N) - interfaces already connected to another network are left alone
[VIPLE-VR-HOTSPOT] NetworkManager does not allow this server to add and activate a connection (...) - see docs/linux_hotspot.md for the polkit rule
[VIPLE-VR-HOTSPOT] NetworkManager refused the temporary connection on wlanX: <錯誤>
[VIPLE-VR-HOTSPOT] leftover marker from the previous run: removed the temporary connection | the temporary connection was already gone
[VIPLE-VR-HOTSPOT] query: state=N[; stopped the previous round]
[VIPLE-VR-HOTSPOT] wlanX cannot use the 6 GHz headset hotspot (channel N, N MHz): <原因> - not joining; asking the headset to switch its hotspot to 5 GHz (§HOTSPOT-5G-FALLBACK)
[VIPLE-VR-HOTSPOT] the hotspot moved (band 6 channel N -> band 5 channel N) - left the previous connection
[VIPLE-VR-HOTSPOT] the previous round is still giving its interface back | the only usable wireless interface is still connecting - waiting up to 20 s before joining
[VIPLE-VR-HOTSPOT] waited N s for a wireless interface to settle | no usable wireless interface: it was still connecting after 20 s
```
- §HOTSPOT-5G-FALLBACK（2026-12-22）：`cannot use the 6 GHz` 之後應有 `status sent state=8 flags=0x8 … reason=0x4e4d0004`，client 換好熱點後
  再來一行 `received … band=5GHz` 與 `joining the headset hotspot on wlanX … pinned to channel N`。沒有後面兩行＝client 是舊版或沒有換成功。
  原因是「VLP 熱點不允許」「頻道被法規關掉」「網卡沒有這個頻道」三種之一。
- `state` 是 VIPLE_VR_HS_*（7＝JOINED、8＝UNREACHABLE、9＝FAILED、10＝LEFT、11＝GAVE_UP）；`nm_reason` 是 NetworkManager 的裝置狀態原因碼
  （53＝找不到 SSID、7＝金鑰被拒）。不重啟網卡，所以沒有 `watchdog: adapter restart` 那幾行。

### `[VIPLE-PORTAL]` —— Linux 擷取權限對話框被拒（§PORTAL-DENY-BACKOFF，2026-11-01）
伺服器端（`Sunshine/src/platform/linux/portalgrab.cpp`）。使用者在 XDG portal 的權限對話框按取消（回應碼 1）後，
擷取重試迴圈原本每 ~200 ms 就再開一次對話框。
```
[VIPLE-PORTAL] permission dialog cancelled by the user (CreateSession|SelectDevices|SelectSources|Start) - not asking again for %d s
[VIPLE-PORTAL] skipping portal request, user cancelled %d s before the retry window ends
```
  - 冷卻 30 s 起、連續取消每次加倍、上限 10 min；授權成功就歸零。
  - 對話框要顯示程式名稱，systemd 單元必須叫 `app-app.viplestream.server.service`（portal 用 cgroup 單元名稱找 app ID）。

### `[VIPLE-KWIN-MODE]` —— Linux 虛擬螢幕開場與換模式的黑畫面（§KWIN-MODE-INPLACE，2.1.189 起）
伺服器端（`portalgrab.cpp`、`kwin_vdisplay.cpp`）。做法與時間線見 `docs/linux_virtual_display.md`「換模式不重建」。
```
[VIPLE-KWIN-MODE] black=%d ms: ready=%d (lock=%d teardown=%d setup=%d) connect=%d first-frame=%d path=fresh|inplace|recreate|reuse WxH@Hz
[VIPLE-KWIN-MODE] the virtual output did not take the new mode in place; recreating it
[VIPLE-KWIN-MODE] cannot capture the virtual output in place: failed: …|timeout|closed|output not announced|wayland connection lost|aborted (server stopping) (waited %d ms)
[VIPLE-KWIN-MODE] in-place mode change is off for this server run; the virtual output is recreated instead
[VIPLE-KWIN-MODE] in-place mode change gave no usable stream (cannot connect to PipeWire|negotiation failed|no frame|cannot attach); recreating the virtual output for mode changes from now on
```
  - `black` 每次在背景建立虛擬螢幕（或換模式）之後、第一張真正的畫面出來時印一行（info），從擷取建立起算，單位都是毫秒：
    - `ready`＝虛擬螢幕準備好；括號裡 `lock` 是等上一個虛擬螢幕收完、`teardown` 是收掉舊模式的虛擬螢幕、`setup` 是建立與對模式（細分看同一時間的 `[VIPLE-VDISP] setup phases`）。
    - `connect`＝接 PipeWire 與格式協商，`first-frame`＝接上之後到第一張畫面。
  - `path`：`fresh` 建立一次就是要的模式；`inplace` 改模式、不重建；`recreate` 改模式後關掉再建（以前的做法，多兩次實體螢幕 modeset）；`reuse` 沿用 3 秒寬限內的、模式本來就相符。
  - 換了解析度的場次應該是 `path=inplace`。看到 `recreate` 就往上找原因那一行。
  - 已有虛擬螢幕、直接接上的場次（同模式重連、大小不同而重建擷取）不印 `black`。

### `[VIPLE-VDISP]` —— Linux 虛擬螢幕（§LINUX-VDISP，2026-12-07）
伺服器端（`Sunshine/src/platform/linux/kwin_vdisplay.cpp`）。KDE Plasma 上平面串流擷取 KWin 虛擬螢幕、串流期間關實體螢幕，
說明見 `docs/linux_virtual_display.md`。
```
[VIPLE-VDISP] KWin zkde_screencast_unstable_v1 v%d available | compositor has no zkde_screencast_unstable_v1 …
[VIPLE-VDISP] outputs before: [<name> on|off WxH@Hz pos=x,y prio=n scale=s]…
[VIPLE-VDISP] watchdog pid=%d armed: <kscreen-doctor 參數>
[VIPLE-VDISP] virtual output came up as WxH@Hz, want WxH@Hz      ← KWin 套用了上次的模式，接著改模式（2.1.189 起不重建，見 [VIPLE-KWIN-MODE]）
[VIPLE-VDISP] virtual output mode verified: WxH@Hz | mode mismatch: got … wanted … -- streaming the actual mode
[VIPLE-VDISP] ready in %d ms: node=%u WxH@Hz exclusive=0|1 input offset=x,y desktop=WxH zkde v%d
[VIPLE-VDISP] capturing virtual output WxH node=%u input offset=x,y desktop=WxH
[VIPLE-VDISP] physical outputs restored (<原因>, attempt n): …      ← 原因：idle、mode change、server shutdown、startup、setup failed…
[VIPLE-VDISP] could not restore physical outputs (…) -- marker kept at <path>
[VIPLE-VDISP] found <marker> from pid %d (server did not stop cleanly); restoring physical outputs
[VIPLE-VDISP] virtual display unavailable; falling back to the regular capture
[VIPLE-VDISP] setup phases (ms since start): outputs-read=%d created=%d listed=%d mode=%d exclusive=%d; created-wait=%d ms over N create(s), limit %d ms (slowest of last K: %d ms), attempt n/2; path=fresh|inplace|recreate|reuse mode-set=%d
[VIPLE-VDISP] no created event within %d ms; virtual output listed=yes|no|unknown outputs now: …
[VIPLE-VDISP] created arrived late, %d ms after the request (limit %d ms); using it
[VIPLE-VDISP] virtual output not created: timeout|failed: …|wayland connection lost|closed|aborted (server stopping) (waited %d ms, limit %d ms)
[VIPLE-VDISP] create timed out on attempt 1/2; retrying once with a %d ms limit
[VIPLE-VDISP] setup gave up: reason=timeout|failed|closed|connection-lost|aborted|other attempts=n/2[ (server stopping or capture cancelled)]
[VIPLE-VDISP] capture from the virtual display failed (consecutive failures=N); using the regular capture for the next %d s; ends after %d s if the regular capture imports no frame at all
[VIPLE-VDISP] fallback ended early after %d s: the regular capture imported 0 frames and failed N times; trying the virtual display again (consecutive failures=N, early ends=N)
[VIPLE-VDISP] fallback period over after %d s (regular capture imported N frames, failed N); the virtual display may be used again
[VIPLE-VDISP] virtual display is capturing again; consecutive failures reset (was N)
```
  - 看門狗的 log 在設定目錄的 `vdisplay_watchdog.log`（`[VIPLE-VDISP] watchdog: server %d gone, restoring physical outputs: …`）。
  - **§LINUX-VDISP-FALLBACK（2.1.47 起，`setup phases` 以下那幾行；規則在 `kwin_vdisplay_policy.h`）**：
    - `setup phases`：每次建立成功印一行（info）。前五個數字是各階段結束時距開始的毫秒；`created-wait` 是等 KWin 回 created 的時間（`ready in` 是整個流程，還含幾次 `kscreen-doctor`）。
      `limit` 是這一次等 created 的上限＝max(10000, 最近 8 次成功裡最慢的 created-wait × 2 ＋ 2000)，最多 25000；重試那次再加 10000、最多 30000。
      `created-wait` 貼近 `limit` 就是快逾時了；`attempt 2/2` 表示這次是逾時重試後才成功。
    - `no created event within …`：逾時當下、關串流之前讀的輸出清單。`listed=yes`＝KWin 已經建了虛擬輸出但沒送 created，`no`＝請求還沒被處理，`unknown`＝清單讀不到。
      接著若印 `created arrived late`，表示讀清單那段時間 created 到了，照常使用。
    - `virtual output not created: …`：2.1.47 起行尾多 `(waited … ms, limit … ms)`；`aborted (server stopping)` 是等待中 server 停止、立刻放棄（不重試）。
    - `create timed out on attempt 1/2; retrying once`：只有逾時才重試一次；KWin 明確拒絕、連線斷掉、server 停止中、client 已斷線都不重試，直接 `setup gave up: reason=…`。
    - `capture from the virtual display failed (consecutive failures=N); using the regular capture for the next … s`：退回一般擷取。時間照連續失敗次數 60 → 180 → 600 秒
      （2.1.46 以前這一行固定是 `… for the next 10 minutes`，找舊字串的檢查要改）。`ends after … s if …` 是提早結束的最短間隔（20、40、60… 秒，最多 120）。
    - `fallback ended early`：退回期間一般擷取匯入成功 0 張、失敗至少 8 張（計數來自 `[VIPLE-CAP-IMPORT]` 那一邊），而且過了最短間隔，下一次建立擷取就再試虛擬螢幕。
      只在建立擷取時判斷，所以通常是下一場才看到。`fallback period over` 是照原訂時間到期（info）。
    - `virtual display is capturing again; consecutive failures reset (was N)`：虛擬螢幕真的接上擷取，級數歸零；沒失敗過不印。

### `[VIPLE-VR-GAZE]` —— 眼動追蹤與動態注視點（§VR-GAZE-FOVEA，2026-10-31）

用戶端（`moonlight-qt/app/streaming/xr/xrcontext.cpp`）與伺服器端驅動程式（`Sunshine/src/platform/windows/steamvr_driver/direct_mode.cpp`），每 10 秒輸出彙總：

```
[VIPLE-VR-GAZE] client: valid=%.1f%% (%u/%u) sampleAge p50=%u ms p95=%u ms
[VIPLE-VR-GAZE] host: cxL=(%.2f,%.2f) cxR=(%.2f,%.2f) frozen=%u clamped=%u fallback=%u (N=%u)
```

- 用戶端：
  - `valid`：定位成功且帶有有效方向（`ORIENTATION_VALID_BIT`）的樣本百分比與樣本數；
  - `sampleAge`：`XrEyeGazeSampleTimeEXT` 取樣時間換算年齡之中位數（p50）與 95 百分位數（p95）。
- 伺服器端：
  - `cxL/cxR`：左右眼注視點中心於影像座標系之平均值與標準差；
  - `frozen`：saccade 跳動期間（角速度 > 250°/s）凍結中心更新的幀數；
  - `clamped`：受限於邊界夾制（`[0.15, 0.85]`）的幀數；
  - `fallback`：gaze 失效時平滑退回光軸之幀數；
  - `N`：這 10 秒內合成的總幀數。

### `[VIPLE-XR-INPUT]` —— XR 控制器射線滑鼠（M3a X4）

`streaming/xr/xrinput.cpp`、`streaming/xr/xrkeyboard.cpp`、`streaming/input/mouse.cpp`（`handleXrPointer/Button/Scroll/Key`）

```
[VIPLE-XR-INPUT] bindings accepted|rejected: <profile> (N)       ← SteamVR 2.17.10 接受 simple、oculus touch、valve index、valve/frame_controller_valve
[VIPLE-XR-INPUT] interaction profile <hand> -> <profile>
[VIPLE-XR-INPUT] 10s frames=N hit=<%> moves=N buttons=N scrolls=N hand=<left|right> filterLatency~<ms> keyboard=<open|closed> keys=N sticky=0x<mods>
[VIPLE-XR-INPUT] keyboard opened|closed (<hotkey|controller|close key|dev test|focus lost>)
[VIPLE-XR-INPUT] keyboard keys and modifiers released (<why>)          ← 關鍵盤或失去 FOCUSED 時放開按住的鍵與黏滯修飾鍵
[VIPLE-XR-INPUT] <profile>: retrying without the keyboard toggle (<path>)   ← 鍵盤開關鍵的路徑不被 runtime 認得時，去掉它重送
[VIPLE-XR] keyboard texture ready in <ms> ms (first render warms up fonts)   ← 背景執行緒畫貼圖；Windows 首次畫字約 0.5～3 s
[VIPLE-XR] keyboard texture upload failed (format N)                      ← swapchain 不是 8-bit RGBA／BGRA，鍵盤不顯示
[VIPLE-XR-INPUT] dev key vk=0xNN down|up mods=0xN                        ← 只有 dev --xr-test-keyboard 才逐鍵記錄
[VIPLE-XR-INPUT] dev test keyboard done: N presses, N keys sent
[VIPLE-XR-INPUT] keyboard moved (left|right hand), now at (x, y, z)       ← §XR-KBD-DRAG：拖鍵盤下方的白條，放開那一刻記一次（LOCAL 空間，公尺）
[VIPLE-XR] keyboard back under the screen (recenter)                     ← §XR-KBD-DRAG：重置視角，拖過的鍵盤回到螢幕下方（沒拖過不印）
[VIPLE-XR] dev keyboard dump WxH -> <path> (ok|FAILED)
```

- 射線與 quad／cylinder 求交得 UV，One-Euro 濾波後經 `SDL_CODE_XR_POINTER/BUTTON/SCROLL`（108–110）送到 main thread，以串流解析度送絕對滑鼠座標。trigger＝左鍵、squeeze 或 B＝右鍵、搖桿 Y 捲動；按下只在命中時送、放開隨時送；失去 FOCUSED 放開全部；XR FOCUSED 期間忽略平面視窗滑鼠。
- dev：`stream --xr-test-pointer` 合成射線（每 4 s 一圈、圓頂按一次 trigger）；`xr-probe --selftest-ray` 求交自測（全過 rc 0、有失敗 14）。
- 虛擬鍵盤：US QWERTY 五列（含 Esc、Tab、Bksp、Del、Enter、左右 Shift、Ctrl、Win、Alt、方向鍵、「中/英」、✕）。開關：Touch 左 menu、Index 左 thumbstick click、Frame 左 view（不被接受時自動去掉）、熱鍵 Ctrl+Alt+Shift+K、鍵盤上的 ✕。鍵盤優先於影像螢幕求交，命中時不送滑鼠。trigger 按下／放開＝按鍵按下／放開（host 端自己連發）；Shift／Ctrl／Alt／Win 黏滯一次，送出順序模擬實體鍵盤（修飾鍵先按、一般鍵、修飾鍵後放），經 `SDL_CODE_XR_KEY`（113）送 `LiSendKeyboardEvent`。「中/英」＝Shift 單擊（Windows 注音預設的中／英切換；Win+Space 是切換鍵盤配置，不是同一件事）。一般模式不記錄按了哪些鍵，只記數量。
- dev：`stream --xr-test-keyboard "<文字>"`（鍵盤出現後合成射線逐鍵點擊，大寫與 Shift 字元自動先點 Shift；文字裡的 `{drag}`＝在那裡先把鍵盤往右上拖一次，後面的字打在新位置）、`--xr-dump-keyboard <path>`（貼圖 PNG；PNG 編碼在 XR thread，會讓那一刻漏幾幀，量效能時不要帶）。

### `[VIPLE-XR-PROBE]` —— `xr-probe`

`cli/xrprobe.cpp`、`streaming/xr/xrprobe_instance.cpp`（只在 `CONFIG+=openxr` 建置）

```
[VIPLE-XR-PROBE] env: <SfEnv 兩行合併的摘要>
[VIPLE-XR-PROBE] env: vulkan[i] "<GPU>" type=<…> driver=<…> <driverInfo> api=<x.y.z>      ← 或 env: vulkan unavailable (<原因>)
[VIPLE-XR-PROBE] override: XR_RUNTIME_JSON=<path> (--xr-runtime-json, in-process only)
[VIPLE-XR-PROBE] override: XR_LOADER_DEBUG=all (--loader-debug; loader output goes to stderr)
[VIPLE-XR-PROBE] xr-probe: this build has no OpenXR (CONFIG+=openxr)                     ← rc=10
[VIPLE-XR-PROBE] xr-probe: --session (B stage: …) requires M3a (XrContext); …              ← rc=12
[VIPLE-XR-PROBE] runtime-json candidate: <path> source=<…> exists=0|1 readable=0|1[ symlink-><target>[ (dangling)]]
[VIPLE-XR-PROBE] runtime-json: N candidate path(s) checked, M present
[VIPLE-XR-PROBE] runtime-json: active=<path> source=<…> name="<…>" library=<path> libExists=0|1 loaderWouldFind=0|1[ parseError=…]
[VIPLE-XR-PROBE] runtime-json: none found (no active_runtime json in any searched path)
[VIPLE-XR-PROBE] runtime-json: set XR_RUNTIME_JSON=<path> in-process (host-config (sandbox XDG_CONFIG_HOME hides host ~/.config/openxr))
[VIPLE-XR-PROBE] loader: OpenXR headers <x.y.z>
[VIPLE-XR-PROBE] api-layer: <name> spec=<x.y.z>
[VIPLE-XR-PROBE] ext: <name> v<N>[ [enabled]]
[VIPLE-XR-PROBE] valve-ext: <name>
[VIPLE-XR-PROBE] required: vulkan_enable2=0|1 vulkan_enable=0|1 convert_timespec=0|1 -> tracking=thread|frameloop graphics=enable2|enable|none
[VIPLE-XR-PROBE] instance: runtime="<name>" ver=<x.y.z> api=<1.1|1.0> exts=N enabled=N     ← 或 instance: xrCreateInstance failed (<XrResult>)
[VIPLE-XR-PROBE] timespec: roundtrip=<ns>ns xr-mono=<ns>ns toXr=<us>us toTs=<us>us
[VIPLE-XR-PROBE] system: name="<…>" vendor=0x<…> maxSwapchain=WxH layers=N orient=0|1 pos=0|1 eyeGaze=<…>   ← 或 system: HMD unavailable (<XrResult>); …
[VIPLE-XR-PROBE] viewconfig: types=[…]
[VIPLE-XR-PROBE] viewconfig PRIMARY_STEREO: views=N <每眼建議尺寸> fovMutable=0|1|? blend=[…]
[VIPLE-XR-PROBE] vulkan: path=enable2|enable minApi=<…> maxApi=<…> device="<GPU>" vendor=0x<…> id=0x<…> api=<…> (index i of N)
[VIPLE-XR-PROBE] note: refresh rate, FOV and reference spaces need a session (xr-probe --session, M3a)
[VIPLE-XR-PROBE] instance: destroyed (<XrResult>)
[VIPLE-XR-PROBE] runtime-lib: dlopen(<path>) failed: <dlerror>[ elf=<machine>]           ← rc=13 時的診斷
[VIPLE-XR-PROBE] runtime-lib: dlopen(<path>) ok, xrNegotiateLoaderRuntimeInterface=0|1 (library loads; the failure is inside the runtime or its IPC)
[VIPLE-XR-PROBE] result: no usable OpenXR runtime (rc=13; …)
[VIPLE-XR-PROBE] result: runtime reported INSTANCE_LOST/RUNTIME_FAILURE during the probe (rc=14)
```

- `required:` 行是 PoC-2 的核心：`convert_timespec=0` 時 tracking 要改用 frameloop 模式；`graphics=none` 表示 runtime 兩種
  Vulkan 擴充都沒有（G-β 的替代路徑）。
- `runtime-json: set XR_RUNTIME_JSON=… in-process` 只在 loader 自己找不到、而 host 路徑找得到時出現；使用者自己設了
  `XR_RUNTIME_JSON` 就不會改。
- rc=13 時先看 `runtime-lib:`：`dlopen … failed` 是 runtime 的 `.so` 在沙箱內載不起來（缺函式庫或架構不符，PoC-F 的答案）；
  `dlopen … ok` 代表失敗在 runtime 內部或它的 IPC。要 loader 的細節時加 `--loader-debug`（輸出在 stderr）。

### `[VIPLE-BSDUMP]` —— `stream --dump-bitstream`（dev-only）

`streaming/video/bitstreamdump.cpp`

```
[VIPLE-BSDUMP] armed base=<路徑，不含副檔名> ext=auto|<ext> (dev-only, not persisted)
[VIPLE-BSDUMP] open <path> codec=h264|hevc|av1(0x<videoFormat>) WxH
[VIPLE-BSDUMP] progress frames=N bytes=N                                                 ← 每 10 秒
[VIPLE-BSDUMP] closed frames=N bytes=N path=<path> reason=decoder-destroyed|format-change|set-path|write-error
[VIPLE-BSDUMP] extension .<ext> does not match codec <codec>; writing .<ext> instead
[VIPLE-BSDUMP] cannot open <path>: <原因>
[VIPLE-BSDUMP] cannot write IVF header to <path>: <原因>
[VIPLE-BSDUMP] write failed on <path>: <原因>
[VIPLE-BSDUMP] dump disabled for the rest of this process
[VIPLE-BSDUMP] unsupported videoFormat 0x<…>
```

- `reason=format-change` 之後會再有一行 `open <base>-<n>.<ext>`（decoder 重建、格式或解析度改變）。
- 開檔或寫檔失敗就整個停用（`dump disabled …`），不會每幀刷錯誤。一般 session 沒帶 `--dump-bitstream` 時一行都不會有。

### `[VIPLE-PLAYER-DETECT]` —— 影片模式自動判斷 VR 格式（§VR-PLAYER-DETECT，2026-12-01）

```
[VIPLE-PLAYER-DETECT] before picture analysis: <格式> conf=<0..1> (<各項加分>)[ folder-pref]   ← 開片時（中繼資料＋檔名＋資料夾）
[VIPLE-PLAYER-DETECT] <N> stills in <ms> ms (seek|from start); picture: aspect=<a> LR=<相似度> TB=<相似度> corner=<單眼/左/上>
    pole=<…> wrap=<…> -> <格式> conf=<0..1> (<各項加分>)                                          ← 畫面分析完
[VIPLE-PLAYER-DETECT] format <舊> -> <新>                     ← 當場換格式（有把握，或原本只是預設）
[VIPLE-PLAYER-DETECT] not applied: the format was chosen by hand
[VIPLE-PLAYER-DETECT] picture analysis unavailable: <原因>
[VIPLE-PLAYER-DETECT] MV-HEVC spatial video: the decoder gives the left view only, showing it in 2D
```
加分項的縮寫：`meta-proj`／`meta-stereo`／`meta-mono`（中繼資料）、`name-proj`／`name-stereo`／`name-180-stereo`（檔名）、`folder`（同資料夾選過的）、
`aspect`、`simLR`／`simTB`／`mono`（兩半相似度）、`fisheye`／`circle`（圓形遮罩）、`pole`／`pole-flat`（極區）、`wrap`（360° 左右接縫）、`prior`。

### `[VIPLE-XR-HOTKEYS]` —— 頭盔 2D 串流的螢幕大小與快捷鍵說明（§XR-SCREEN-SIZE／§XR-HOTKEYS，2026-12-01）

```
[VIPLE-XR-HOTKEYS] xr-desktop hotkeys on: screen <N>%, help mode <0 自動|1 一律|2 關>[ (rebuild)]
[VIPLE-XR-HOTKEYS] help panel: <vr-controller|vr-padmode|gamepad|steam-controller|keyboard>, screen <N>%   ← 換了內容（輸入工具或大小）
[VIPLE-XR-HOTKEYS] help panel shown|hidden
[VIPLE-XR-HOTKEYS] help panel shown: <寬> x <高> m under the screen        ← XrContext 第一次畫
[VIPLE-XR-HOTKEYS] help panel hidden|pinned by <輸入工具>                   ← 開關組合鍵
[VIPLE-XR-HOTKEYS] screen size <舊>% -> <新>% (<輸入工具>)
[VIPLE-XR-HOTKEYS] Detected screen size combo (Ctrl+Alt+Shift+<+|->)、Detected hotkey help combo (Ctrl+Alt+Shift+H)
[VIPLE-XR-HOTKEYS] <gamepad|vr-padmode|steam-controller> combo: action <n>、virtual keyboard combo: action <n>
[VIPLE-XR-HOTKEYS] help table out of sync: Ctrl+Alt+Shift+<c> is listed but not handled   ← 說明表和組合鍵表對不上（不該出現）
[VIPLE-XR] screen size <N>% (<度> deg at <m> m)、screen geometry applied: <寬> m wide at <m> m (<N>% of <寬> m)
[VIPLE-XR-INPUT] menu + stick up|down: screen size、menu + stick click: hotkey help
```
action 的數字：1 結束串流、2 重新置中、3 放大、4 縮小、5 開關說明。

### `[VIPLE-PLAYER]` —— 頭盔影片模式（§VR-PLAYER，2026-10-19）

```
[VIPLE-PLAYER] opened in <ms> ms: container=<c> video=<codec>/<profile> <bits>bit <W>x<H> aspect=<a> fps=<f> decoder=<name>(hw|sw) audio=<codec|none> duration=<s> s seekable=<0|1> start=<s> s
[VIPLE-PLAYER] web resolved in <ms> ms: <single stream|video+audio>[ (live)][ - title known]   ← YouTube 等網站經 yt-dlp
[VIPLE-PLAYER] format <name> (from user|metadata|filename|default)       ← 名稱見 playerformat.h（flat、flat-sbs、360-tb…）
[VIPLE-PLAYER] 10s pos=<s>/<dur> <playing|paused|ended> submitted=<n> (<fps>) dropped=<n> late=<n> preview=<n> slots(0,1..6,7+)=… leadMin=<ms> | decoded=<n> decErr=<n> decMax=<µs> seekDrop=<n> | clkErr=<ms> underrun=<n> buffered=<s> fq=<n> rx=<Mbps> | hz=<Hz>[ (approx)] | need=<Mbps> holds=<n> (<s> s) | panel=<n>
[VIPLE-PLAYER] final …                                                   ← 同上，結束時那一段
[VIPLE-PLAYER] pause|play at <s> s / seek to <s> s / format -> <name> (user) / screen <S|M|L> (<m>, <deg>) / exit requested
[VIPLE-PLAYER] immersive swapchain <W>x<H> fmt=<vk> linear=<0|1> images=<n>   ← 180°／360° 第一次畫
[VIPLE-PLAYER] reached the end (<s> s) / stopped at <s> s (rc=<n>) / XR session ended (lost|exit)
[VIPLE-PLAYER] open failed (<原因>): resolving the page again           ← 網站來源開不了（YouTube 偶發 403）：重新解析再開一次
[VIPLE-PLAYER] screen <S|M|L> depth <+n> (<m>, <deg>)                   ← 搖桿上下調遠近（平面＝距離、180°／360°＝每眼外轉）
[VIPLE-PLAYER] lost the PC's shared folder at <offset>, retrying for up to <n> s / reconnected to the PC's shared folder after <n> tries   ← 網路斷一下或主機睡著；平常撐 30 秒，送了喚醒封包（`[VIPLE-UI-HOST] video: …`）後從那一刻起 60 秒。印的是剩下幾秒
[VIPLE-PLAYER] browser play in VR: page=<網址> videoSrc=<網頁 video 的網址前 80 字>   ← 內建瀏覽器按下「Play in VR」（GUI 行程，Qt Warning）
[VIPLE-PLAYER] browser load status=<0 開始|2 成功|3 失敗> <網址>[ error=…] / browser render process terminated: …
[VIPLE-PLAYER] dev video page: tab=… / dev grab … / dev: opening PC …    ← --dev-video（無人驗測）
```
- `submitted`：交給 XrVideo 的幀；`dropped`：輪不到的幀（幀率比顯示高、或晚了而且下一張也晚了）；`late`：交出時已經過了
  「挑影像前 2.5 ms」（可能晚一格出現）。`slots`：相鄰兩張相差幾個顯示格的分布——24 fps 在 120 Hz 應該全部是 5，30 fps
  全部是 4；0 是同一格或倒退（seek 之後），7+ 是中間斷了。`leadMin`：交出時距離挑影像最少還有多久。
- `decMax`：一個封包送進解碼器到幀出來最長多久（不含等佇列空位）；`seekDrop`：seek 之後在目標時間之前、丟掉的幀。
- `clkErr`：聲音回呼量到的時刻和平滑後的時鐘差最多多少（大＝音訊回呼抖動大）；`underrun`：播放中聲音不夠（網路卡住）；
  `buffered`：讀取領先播放位置幾秒；`rx`：讀進來的位元率。`hz`：XR 的顯示更新率（`--no-xr` 時 0）。
- `panel`（2.1.196 起）：這 10 秒控制列畫了幾次。內容沒變就不畫（§REVIEW-1224 P7-7）：暫停不動時約 2（每 5 秒重送一次），
  之前固定約 40；播放中控制列收起後是 0。
- 結束碼：0 正常（播完、離開、XR session 由使用者結束）、2 XR 起不來、3 影片開不了或讀取失敗、4 XR session 中途失效。
  錯誤原因同時印在 stderr（`Play error: …`），GUI 的對話框顯示它。

### `[VIPLE-SHELL]` —— 頭盔全 VR 介面（§VR-SHELL，2026-10-20）

```
[VIPLE-SHELL] UI loaded (1280x800, GL <major>.<minor>[ ES])            ← VrShell.qml 已載入離屏畫面
[VIPLE-SHELL] XR up in <ms> ms                                       ← 介面的 XR session 起來了（之後是 [VIPLE-XR] shell layer: quad …）
[VIPLE-SHELL] could not start the VR interface (<原因>); using the window   ← 退回平面視窗
[VIPLE-SHELL] 10s: <n> frames, render+readback avg <ms> ms           ← 介面重畫（最多 30 張／秒）
[VIPLE-SHELL] text field focused: opening the keyboard / text field unfocused
[VIPLE-THUMB] generated ok=<n> failed=<n> (last: <local|host|youtube> <ok|failed>)   ← §VR-PLAYER-THUMB（2026-10-23）：影片格狀檢視的縮圖，每 20 張印一次
[VIPLE-THUMB] <local|host|youtube>: no thumbnail (<原因>)        ← 每個回應第一次拿不到時；host 回「bad image data」＝那台主機的 server 太舊（沒有 /viple/media/thumb）
[VIPLE-VR-INPUT] exit combo (A+X+trigger+grip)                   ← §VR-EXIT-COMBO：VR 串流（PCVR）裡偵測到結束組合鍵（XR 桌面是 [VIPLE-XR-INPUT] exit combo）
[VIPLE-SHELL] stick scroll -> <類別> "<objectName>"                     ← §VR-SHELL-SCROLL（2026-10-22）：XR 搖桿直接捲游標底下的 Flickable（換了對象才印一次）；沒有這行＝游標底下沒有可捲的清單，退回送滾輪事件
[VIPLE-SHELL] starting the video player in this XR session / video player finished (rc=<n>)
[VIPLE-SHELL] VR stream process starting: keeping the shell XR session until it takes over / the VR stream process took over the headset
[VIPLE-SHELL] <the VR stream process is handing the headset back|the VR stream process ended|desktop stream ended>: reopening the shell XR session
[VIPLE-SHELL] desktop stream starting: closing the shell XR session
[VIPLE-XR] handing the headset back to the VR interface / the VR interface took over after <ms> ms / … did not take over within <ms> ms   ← 子行程（--xr-handback）
[VIPLE-SHELL] XR session ended (lost|exit); quitting                 ← 使用者從 SteamVR 離開＝程式結束
[VIPLE-SHELL] dev step <n>: … / dev dump …                           ← --vr-shell 的 test=／dump=
```
- 同時會有 `[VIPLE-VR-LAUNCHER] video player started in the VR interface`／`video player (in the VR interface) finished exit=<n>`
  與 `[VIPLE-PLAYER] using the VR interface's XR session`。

### `[VIPLE-MEDIA]` —— host 的影片分享（server，§VR-PLAYER V3）

```
[VIPLE-MEDIA] serving root=<n> size=<bytes>           ← 某個檔案第一次從頭讀（之後的範圍請求不印）
[VIPLE-MEDIA] keep-awake on: … / keep-awake released: …   ← §MEDIA-AWAKE／§STREAM-AWAKE（Windows／Linux）：有人在用影片模式（最後一次請求後留 10 分鐘）、在選單裡操作（/serverinfo 帶 vipleactive=1）、剛開始串流（/launch、/resume，2.1.53 起）或串流進行中（VR 與平面場次皆然，由 `stream.cpp` 每 60 秒續期一次；留 5 分鐘，全數結束後到期自動放掉）時擋住閒置睡眠；只在狀態改變時印 log，Windows `powercfg /requests` 看得到；Linux 尾端加 `(via org.freedesktop.PowerManagement|org.gnome.SessionManager|logind)`，三個介面都失敗時印一次 `keep-awake unavailable` warning 並冷卻 10 分鐘
[VIPLE-MEDIA] file denied root=<n> (<原因>)            ← 路徑跑出分享資料夾、不存在、不是檔案或不是影片檔（`not a file`）
[VIPLE-MEDIA] shared folder root=<n> is not used: it is (or is inside) a link to another folder. …   ← Windows（warning）：`media_dirs` 第 n 個（0 起算；沒設時是預設資料夾）本身或上層是連結，這一個不分享；改填實際的資料夾就好。狀態改變時才印一次，不印路徑
[VIPLE-MEDIA] thumb denied root=<n> (<原因>) / thumb unavailable root=<n>: <原因>   ← §VR-PLAYER-THUMB：縮圖的路徑不對，或系統拿不到縮圖（Windows Shell／Linux 快取與 ffmpeg 都沒有）；成功的只在 debug 等級印耗時。2.1.123 起縮圖與轉檔都先用已驗證的 handle 開檔：Linux 給外部程式繼承的 /proc/self/fd/3，Windows 用 handle 查出的真實路徑並在 handle（含上層目錄）不允許刪除／改名期間讀取；log 錯誤摘要裡的輸入一律換成 <file>。主機另在記憶體留一份有上限的縮圖快取（成功最多 64 張、16 MiB，失敗只留 10 秒；key 帶檔案身分、大小與修改時間，剛寫入 120 秒內的檔案不存，同一個檔同時被要只轉一次），命中時省掉轉檔、debug 耗時會明顯變短，分享根、路徑與 handle 檢查每次都照做
[VIPLE-MEDIA] op=<mkdir|delete|copy|move> root=<n> [droot=<n>] result=<ok|cancelled|busy|exists|read-only|not found|bad name|bad request|into itself|no space|failed: …>
                                                      ← §MEDIA-FILEOPS（2.0.231 起）：每個檔案操作一行，不印路徑。copy／move／delete 是背景工作，這一行在工作結束時才印
```
- §MEDIA-FILEOPS：`/viple/media/op`、`/opstatus`、`/opcancel` 只在 `media_write = enabled` 時能改東西（預設關，回 `read-only`）；
  同時只跑一個背景工作（第二個回 `busy`）、不覆蓋既有項目（`exists`）、不跟隨連結、整台 PC 模式的磁碟機一律唯讀。
  取消或失敗時這次建立的目的項目會被刪掉。
- 只有 HTTPS、配對過的 client。`media_dirs` 沒設時根是預設資料夾（2.0.134 起；Windows「公用影片」、Linux `~/Videos`，`folder`）；
  `media_dirs = *` 時是整台 PC 的磁碟機（`<Kind>drive</Kind>`，編號＝磁碟機代號 A＝0…；Linux 是 `/`）；其他值是那些資料夾（`folder`）；`media_share = disabled` 時 `/viple/media/roots` 回空清單、其他回 404。

### `[VIPLE-HOST-STALL]` —— 主機哪一段停住（server，§HOST-STALL，2.1.205 起）

```
[VIPLE-HOST-STALL] #<n> stage=<段|uncertain range=<首段>..<末段>> gap=…ms limit=…ms period=…ms | prev f=… cap= cv= pre= enc= q= pkt= tx= total= | cur … | events idr= bitrate= rscale= pose=
[VIPLE-HOST-STALL] session end total=<次數> printed=<行數> frames=<張數>
```
- 兩張相鄰的新影格送出間隔超過 max(30 ms, 3 個影格週期) 才印，每場最多 20 行；`session end` 每場一行。靜止畫面不算。
- `cap`＝畫面產生到主機拿到、`cv`＝轉色、`pre`＝轉色完到開始編碼、`enc`＝編碼、`q`＝排隊等送、`pkt`＝切封包到第一包、`tx`＝第一包到最後一包（ms）。
- `stage=<段>` 是確定歸屬的階段（`capture`／`convert`／`pre_encode`／`encode`／`queue`／`packetize`／`send`）。
- `stage=uncertain range=<首段>..<末段>`：第一個超過門檻的邊界之前有時間點缺漏（封包沒帶、或編碼端環狀紀錄已被較新影格覆寫），不能斷定停在哪一段；`range` 是含首尾的可能範圍。例：`stage=uncertain range=capture..encode` 表示停頓可能落在 capture、convert、pre_encode 到 encode 任一段；`capture..queue` 表示連排隊都算在內。讀法先看 `range` 兩端縮小可疑範圍，再比對同一個 `prev`／`cur` 的 `cap/cv/pre/enc/q/pkt/tx` 與 `events`（`idr`／`bitrate`／`rscale`／`pose`）找那一張的事件。各段時間點齊全時一定印確定階段；只有真的沒有任何資料才印 `uncertain`。

### `[VIPLE-XR-EXIT]` —— 頭盔場次的收尾（client，§XR-EXIT-LOG，2.1.205 起）

- 每場一行。`prep_frames=送出/預計` 是結束前的空畫面，`prep_skip` 不是 `none` 就是跳過的原因；`last_layers` 是最後 8 張各有幾層，**空畫面之後不可以再出現大於 0 的數字**。
- `req_to_stop_ms`＝要求結束到 runtime 回 STOPPING，`last_pic_to_end_ms`＝最後一張有內容的畫面到 `xrEndSession`，`gpu_idle` 不是 `ok` 代表顯示卡沒做完。runtime 事後當掉時拿這行跟正常場次比。
- `gpu_idle`／`gpu_idle_ms`：停完影像 render thread、釋放影像前的第一次 queue idle 探測；值是 `skip`（沒跑）、`ok`、`timeout`、`failed`。`gpu_idle2`／`gpu_idle2_ms` 是正常釋放影像後的第二次探測（同一組值；沒釋放影像時是 `skip`，耗時 -1）。逾時或失敗代表顯示卡沒做完。
- `video_stop_ms`：有期限停止影像 render thread 的耗時（上限 2000 ms；停不下來就放生它，`flags` 加 2，整條 runtime／Vulkan／影像都不再碰）；`video_ms` 是釋放影像資源的耗時。
- `flags` 是位元欄位：bit 0（值 1）＝frame thread 卡在 runtime 裡被放生，OpenXR instance／Vulkan device／影像都洩漏；bit 1（值 2）＝影像 render thread 停不下來被放生，連影像物件都留著；`3`＝兩者都發生。`detached` 只指 frame thread；只有影像 render thread 被放生時是 `detached=0`、`flags=2`。
- `detached=1` 時，frame thread 寫的欄位（`state_at_req`、`prep_skip`、`prep_frames`、`prep_ms`、`prep_stopped`、`prep_idle`、`req_rc`、`req_ms`、`req_to_stop_ms`、`req_to_end_ms`、`end_call_ms`、`end_forced`、`last_pic_to_end_ms`、`last_frame_to_end_ms`、`last_layers`、`end_to_thread_ms`）一律印 `unknown`，不印成 `none` 或 0；主執行緒自己記的 `state_end`、`wait_thread_ms`、`gpu_idle`／`gpu_idle_ms`、`gpu_idle2`／`gpu_idle2_ms`、`video_stop_ms`、`video_ms`、`objects_ms`、`session_ms`、`vk_ms`、`xrinst_ms`、`destroy_ms`、`flags`、`total_ms` 照實際值印（沒做的步驟耗時是 -1）。

### `[VIPLE-VR-RELAUNCH]`／`[VIPLE-VR-LAUNCH-DIAG]` —— 上一場還沒收完就再開（server，2.1.205 起）

- `RELAUNCH`：Steam 的 content_log 還把這款標成執行中，最多等 10 秒；等不到照常送出啟動。
- `LAUNCH-DIAG … why=`：啟動送出後遊戲沒起來時印一行，寫 Steam 當時的狀態。

### `[VIPLE-PRESENT-HOLD]` —— 桌面補幀每張停多久（client，量測用）

- `VIPLE_VKFRUC_PRESENT_HOLD=1` 才有，每 10 秒一行：真幀與補幀各停多久，`ratio` 接近 1 表示兩種一樣久。

### 開場同時送三條 SETUP（client，2.1.205 起）

- 主機在 DESCRIBE 帶 `x-ss-general.setupWithoutSession:1` 才會用。`RTSP SETUP streamid=… rejected without Session` 代表主機不收、已帶 Session 重送。

### 多連線的主機位址（client，§ML-PAIR，2.1.205 起）

```
[VIPLE-VR-LINK] link <n>: '<網卡>' paired to a different server address <位址> (old pairing <位址>); falls back if unreachable
[VIPLE-VR-LINK] link <n>: server <位址> unreachable; PING paused, fallback to old pairing <位址> after <ms> ms
[VIPLE-VR-LINK] link <n>: PONG arrived while waiting to fall back; keeping the paired address
[VIPLE-VR-LINK] link <n>: fallback to old pairing <位址> attempt <n>/4 (epoch=<n>)
[VIPLE-VR-LINK] link <n>: could not start fallback rebind to old pairing <位址> (attempt <n>/4); will retry
[VIPLE-VR-LINK] link <n>: could not start fallback rebind to old pairing <位址> (attempt <n>/4); giving up
[VIPLE-VR-LINK] link <n>: fallback attempt <n>/4 to old pairing <位址> failed; retrying in <ms> ms
[VIPLE-VR-LINK] link <n>: giving up fallback to old pairing <位址> after <n> attempt(s)
[VIPLE-VR-LINK] link <n>: fallback to old pairing <位址> succeeded
```
- 主要那條不動；其他網卡優先用主機還沒用到的同網段位址。主機沒宣告能中途換位址時直接用舊配法。
- 新配對位址等 1.5 秒收不到 PONG（或主機直接拒絕）就停送舊位址的 PING，等最後一次 PING 後 2.5 秒（主機要求 2 秒沒有 PING，留 500 ms）才送退回的 HELLO；等待期間收到 PONG 就取消退回、繼續送 PING。
- 送出退回 HELLO 失敗或被拒絕時，依 2、4、8 秒遞增間隔重試，最多 4 次（第一次＋3 次重試）；用完印 giving up。`<位址>` 在這幾行是 8 碼十六進位（`%08x`，其餘行是 IPv4 文字）。

### `[VIPLE-STEAM-QUIT]` —— 「結束 APP」關掉 Steam 遊戲（server，§STEAM-QUIT，2.0.22）

```
[VIPLE-STEAM-QUIT] <遊戲>: asking <n> process(es) to close: taskkill.exe /PID ...   ← /cancel 時找到安裝資料夾底下的程式，以登入使用者身分請它們正常關閉
[VIPLE-STEAM-QUIT] <遊戲>: closed gracefully                                      ← 10 秒內全部關掉
[VIPLE-STEAM-QUIT] <遊戲>: graceful close timed out — force-terminated <n> process(es)   ← 10 秒沒關的強制結束
[VIPLE-STEAM-QUIT] <遊戲>: no running process under install dir                   ← 遊戲早已結束
[VIPLE-STEAM-QUIT] refusing unexpected install dir: <路徑>                        ← 防呆：不在 steamapps\common 底下、或是 SteamVR
```
- 只在 /cancel（使用者按「結束 APP」）觸發；斷線、快捷鍵中斷串流、閒置收尾都不會關遊戲。

### `[VIPLE-STEAM-RELAUNCH]` —— 結束 Steam 遊戲後馬上又開同一款（server，§STEAM-RELAUNCH，2026-12-04）

```
[VIPLE-STEAM-RELAUNCH] <遊戲>: the previous run is still closing - the game starts once it is gone   ← 平面：/launch 照常回應、串流照常開，啟動指令先不跑
[VIPLE-STEAM-RELAUNCH] app=<appid>: the previous run has closed - starting the game now (waited <ms> ms)   ← 看門狗在舊的行程消失後才跑啟動指令（下一行是 Executing: [steam://... +<n> chars]）
[VIPLE-STEAM-RELAUNCH] <遊戲>: the previous run is still closing - VR startup waits for it        ← VR：編排器停在 PRECHECK 等，等完印下一行
[VIPLE-VR-ORCH] step=previous-run-closed result=ok|fail reason=timeout ms=<等了多久>
```
- 起因：上面的「結束 APP」最多要等 10 秒才強制結束，而且在背景做。舊的還活著時請 Steam 啟動同一款，Steam 只等舊的一下子
  （約 1.4 秒內消失才會開），等不到就放棄；看門狗又把舊的那一個當成這一場的遊戲，它一結束就把新場次收掉（client 收到 0x80030023）。
- 舊的消失之後 Steam 的「執行中」旗標還會停 2～3 秒；這段時間（關完後 5 秒內）看門狗不把「執行中」算成這一場的遊戲，
  所以快速重開時 `[steam-watchdog <appid>] game running` 會比啟動晚幾秒才出現。
- 只有 /cancel（或串流控制選單的「結束 App」）關過的 Steam 遊戲會這樣；斷線重連、接手還開著的遊戲、Desktop、非 Steam 的 app 都不受影響。

### `[VIPLE-STEAM-HUSK]` —— Steam 只剩空殼，結束它再開新的（server Windows，§STEAM-HUSK，2026-12-26）

```
[VIPLE-STEAM-HUSK] Steam had signed out and closed its windows but never exited - ended <n> leftover process(es) so that a new one can start
[VIPLE-STEAM-HUSK] Steam did not start signing in - restarted it once (ended <n>, started=<0|1>)   ← VR：我們啟動的 Steam 25 秒還沒登入
[VIPLE-STEAM-HUSK] Steam closed by itself before signing in - restarted it once (ended 0, started=<0|1>)   ← VR：我們啟動的 Steam 在登入前自己當掉，行程不見滿 4 秒
```
- 2026-12-24 起的 Steam 關閉時偶爾不會結束（Windows 重新啟動、`-shutdown` 各遇過一次；後者看到主執行緒卡在 `steamclient64.dll` 等一把鎖）：已經登出、關掉介面，`steam.exe` 卻留著。之後再開 Steam 只會把命令交給它就離開：
  桌面串流的 Steam 遊戲不會開，VR 等 60 秒後回「Steam 尚未登入」。
- 從 Steam 啟動遊戲之前檢查：`steam.exe` 活了 15 秒以上、載入過 `steamui.dll`（還在自我更新的沒有）、沒有 `steamwebhelper.exe`、登錄 `ActiveProcess` 的 `pid` 與 `ActiveUser` 都是 0，
  而且持續 4 秒，才結束它；接下來的啟動會開一個新的（有記住帳號就自己登入）。正常執行的 Steam 只多讀一次登錄。

### `[VIPLE-VR-SHORTCUT]` —— 不在 Steam VR 清單的遊戲當成 VR，並帶啟動參數（server，§VR-SHORTCUT，2026-11-23）

`src/vr/vr_shortcuts.h` 解析 `vr_shortcuts`；`process.cpp` 的 Steam 自動匯入套到遊戲清單；`vr_platform_win.cpp` 的 `launch_vr_app` 負責啟動。
格式：以 `;` 分隔，每項 `<appid>[,auto|vr|xbox] [參數]`。`auto`（預設）照 §VR-PADMODE；`vr` 一律 VR 手把；`xbox` 一律虛擬 Xbox 手把。

```
[VIPLE-VR-SHORTCUT] ignored entry "<原文前 40 字>": <原因>          ← 套用設定時整項略過。原因：invalid app id｜invalid pad｜invalid characters in args｜args longer than 200
[VIPLE-VR-SHORTCUT] app=<id> "<名稱>" pad=<auto|vr|xbox> args="<參數>"   ← 每次重掃清單，這筆 shortcut 套到已安裝的遊戲
[VIPLE-VR-SHORTCUT] app=<id> "<名稱>" skipped: a manual app has the same name   ← 手動 app 同名，Steam 那筆沒進清單，shortcut 也沒套上
[VIPLE-VR-SHORTCUT] app=<id> not installed                               ← 設定裡有、這次掃描沒看到已安裝。同一次重掃每個 id 一行
[VIPLE-VR-SHORTCUT] launch app=<id> via steam -applaunch args="<參數>"   ← VR 啟動改走 steam.exe -applaunch
[VIPLE-VR-SHORTCUT] launch app=<id> failed: steam.exe not found; falling back to vr_launch_url   ← 找不到 steam.exe，退回原本的 steam:// 網址
[VIPLE-VR-SHORTCUT] launch app=<id> failed: no console user; falling back to vr_launch_url
[VIPLE-VR-SHORTCUT] launch app=<id> failed (<系統錯誤>); falling back to vr_launch_url   ← CreateProcess 那一步失敗
[VIPLE-VR-SHORTCUT] launch rejected: app id or args failed validation; falling back to vr_launch_url   ← 啟動前再驗不合法，不印參數原文
```

手把覆寫記在既有的 `[VIPLE-VR-PADMODE]`（這份文件先前沒有獨立章節）：

```
[VIPLE-VR-PADMODE] <appid>: shortcut override: vr controllers
[VIPLE-VR-PADMODE] <appid>: shortcut override: xbox pad
[VIPLE-VR-PADMODE] session shortcut: shortcut override: vr controllers   ← 場景行程對不到 Steam app id，用這一場啟動的 shortcut
[VIPLE-VR-PADMODE] xbox pad mode ON (shortcut)                            ← 覆寫成手把時；切回 VR 手把不另外提示
```

- 參數只影響 VR session 的啟動。一般 2D 仍是 `steam://rungameid/<id>`。
- 不合法的項目整項略過。同一個 app id 重複時取第一個，不另外警告。
- 清單重掃不再印語法警告（那一行只在套用設定時出現一次，並寫進 sunshine.log）。
- 場景 pid 是 0 時不套用手把覆寫，遊戲結束仍會關掉虛擬手把。

### `[VIPLE-IME]` —— 頭盔鍵盤的「中/英」由 host 依輸入法狀態切換（server，§KBD-IME-STATE，2026-11-22）

`platform/windows/ime_state.cpp`。頭盔螢幕鍵盤的「中/英」仍送左 Shift，但鍵盤事件 flags 帶 `VIPLE_KBE_FLAG_IME_TOGGLE`（0x80）；
Windows host 看到就讀取並反轉前景視窗輸入法的中英模式，成功時吞掉按鍵，失敗時照舊注入左 Shift。舊 host 不認得位元，照舊注入。

```
[VIPLE-IME] toggle by state: fg=<視窗類別> open <a>-><b> conv 0x<前>->0x<後> result=ok|unchanged|no-ime-window|timeout
```

只記視窗類別、不記標題。`result` 不是 `ok` 的那一次會退回左 Shift。

### `[VIPLE-STREAM-MENU]` —— 2D 串流期間把 Windows 的電源選單換成串流控制選單（server，§STREAM-MENU，2026-11-19）

`platform/windows/stream_menu.cpp`。只在有串流 session、而且不是 VR session 時動作；`stream_menu = disabled` 時完全沒有這些行。

```
[VIPLE-STREAM-MENU] uia: ready (CUIAutomation8)                          ← 第一個 session 開始時建立 UI Automation（退回舊版時是 CUIAutomation）
[VIPLE-STREAM-MENU] intercepted: power-button (start menu)               ← 遠端左鍵按在開始選單的電源圖示：那一下沒有注入、送 ESC 關掉開始選單
[VIPLE-STREAM-MENU] intercepted: power-button (start menu, click not from our input path)   ← §STREAM-MENU-HOOK（2.0.267）：不是我們注入的左鍵（host 的 Steam 把手把轉成的滑鼠、本機實體滑鼠）點在電源圖示
[VIPLE-STREAM-MENU] hook: installed | hook: removed                      ← 串流期間的 WH_MOUSE_LL（session 開始裝、結束卸）；`hook: SetWindowsHookEx failed (<err>)` 時只剩注入路徑
[VIPLE-STREAM-MENU] intercepted: alt-f4 (desktop)                        ← 遠端在桌面（Progman／WorkerW）按 Alt+F4：F4 沒有注入
[VIPLE-STREAM-MENU] intercepted: shutdown-dialog (cancelled)             ← 保險：出現「關閉 Windows」對話框，已送取消
[VIPLE-STREAM-MENU] intercepted: <入口> - menu is already open           ← 選單已經開著，不重開
[VIPLE-STREAM-MENU] selected: disconnect|quit-app|lock|sleep|shutdown|restart|cancel   ← 使用者選的項目（Esc、串流結束自動關閉都算 cancel）
[VIPLE-STREAM-MENU] action <項目>: ok (<說明>)                            ← 動作送出成功；sleep 的這一行在系統喚醒之後才出現
[VIPLE-STREAM-MENU] action <項目>: failed (<原因>)                        ← warning；鎖定／關機／重新啟動失敗多半是沒有登入的使用者
[VIPLE-STREAM-MENU] action sleep: suspending (privilege enabled)         ← 呼叫 SetSuspendState 之前
```

認不出來就照原樣注入，這時只有下面這些 warning（同一種每分鐘最多一行，`suppressed=` 是這段時間略過的次數）：

```
[VIPLE-STREAM-MENU] uia: unavailable (hr=0x…) - the power button will not be intercepted   ← UI Automation 建不起來；Alt+F4 與對話框兩個入口不受影響
[VIPLE-STREAM-MENU] uia: query timed out after 100 ms - click passed through (suppressed=N) ← 查詢逾時，那一下照常點在電源圖示上
[VIPLE-STREAM-MENU] uia: previous query is still running - click passed through (suppressed=N)   ← 上一次查詢還卡著
[VIPLE-STREAM-MENU] uia: query failed (hr=0x…) - click passed through (suppressed=N)
[VIPLE-STREAM-MENU] shutdown-dialog: still open 2 s after IDCANCEL - sending WM_CLOSE       ← 對話框沒被取消掉，改送 WM_CLOSE（只試一次）
[VIPLE-STREAM-MENU] menu: CreateWindowEx failed (<錯誤碼>)                                  ← 選單沒顯示（當成取消）
```

- 點了電源圖示卻跳出 Windows 原本的選單、log 又沒有任何 `[VIPLE-STREAM-MENU]`：游標底下的頂層視窗不屬於 `StartMenuExperienceHost.exe`
  （便宜的第一關就沒過，不會查 UIA），或 AutomationId 不再是 `PowerButton`——把 log 等級調到 debug 看
  `uia: ElementFromPoint(x,y) -> PowerButton|other|failed in N ms`。

## 6. 分析工具

```powershell
# 最新一份 log
pwsh scripts\benchmark\analyze_client_log.ps1

# 指定檔案或整個目錄，並輸出 JSON 供回歸比對
pwsh scripts\benchmark\analyze_client_log.ps1 -Path C:\Users\me\Downloads -Json out.json
```

輸出的兩個節奏指標要一起看：

| 指標 | 定義 | 判讀 |
|---|---|---|
| `judder(對設定)` | p99 幀間隔 > 2 × (1000 / (設定fps × FRUC ratio)) | 高 ＝ 沒達到設定的速率 |
| `stutter(絕對)` | p99 幀間隔 > 33.3ms（60Hz 掉兩幀） | 高 ＝ **使用者看得出來在頓**，跨設定可比 |

- `judder` 高但 `stutter` 低 ＝ 穩定，只是達不到設定 fps（server 餵不飽／路徑上限）。
- 兩者都高 ＝ 節拍真的不穩。

**不要**用「相對本場實測中位數」當卡頓門檻：場次愈爛中位數愈低、門檻反而愈鬆，
會把最嚴重的場次算成最順（實測踩過這個坑）。

### `[VIPLE-WIFI-SCANBLOCK]` —— 串流期間擋住 Frame 的 Wi-Fi 背景掃描（client，§WIFI-SCANBLOCK，2026-11-09）
`streaming/wifiscanblock.h`

```
[VIPLE-WIFI-SCANBLOCK] background Wi-Fi scans blocked while streaming (wlan0,wlanap)   ← 連線建立後；對每張有 IP 的無線網卡送了 streamon（Steam 內建串流同一個做法）
[VIPLE-WIFI-SCANBLOCK] released                                                       ← LiStopConnection 前關 socket，softapmanager 自動解除
[VIPLE-WIFI-SCANBLOCK] connect failed (errno <n>) / send failed (errno <n>)              ← 沒擋成：串流照常，只是背景掃描時家用 Wi-Fi 那條會卡 50～190 ms
```
不是 Frame（沒有 `/run/softapmanager.streaming.socket`）時完全不印。頭盔上確認：`cat /sys/module/cfg80211/parameters/cfg80211_block_scans`（串流中 1 或 6、結束 0）。

`[VIPLE-VR-BUFFER] 10s ... shed=<n>`：§VR-BUFFER-SHED（2026-11-09）——自動緩衝在深度 2、連續 3 秒都落後最新 2 張以上（斷線後一口氣補進來）時跳一張、回到落後 1 張的次數（2.0.115 起；2.0.113／114 是落後 ≥1 就跳到最新，太常觸發）。
2.1.205 起改成看比例：3 秒內至少八成落後 2 張以上，而且從來沒有用到最新那張、沒有重複、沒有跳張（以前要每一格都落後 2 張，偶爾一張稍晚到就重新數，整場都跳不掉）。行尾新增 `lag2=<張>`：落後最新 2 張以上的張數（`lag1` 是 1 張以上，含這些）；`lag2` 接近 1440 又一直不降＝整場多排一張。

### `[VIPLE-VR-FOVEA]` 直接讀 YUV 的還原（§VR-UNWARP-YUV，2.0.117）
- `YUV unwarp: luma WxH chroma WxH crop … chroma shift sx,sy sys=… levels=… -> 輸出WxH`：第一張用這條路時印一次幾何與色彩表示。
- `unwarp reads the decoded YUV planes directly (no RGB intermediate)`：這個 session 走直接讀 YUV。
- `direct YUV unwarp not used (<原因>) - converting to RGB first as before`：不適用（平面排法、色彩系統、取樣能力）或失敗，整場改回舊的兩趟。
- 走這條路時 `[VIPLE-VR-PASS]` 只剩 `unwarp:`，不會有 `convert0`／`convert1`。

### `[VIPLE-VR-YUV]` 沒有注視點時直接從 YUV 畫（§VR-YUV-DIRECT，2026-12-20）
- `direct: <1|2> picture(s) of WxH drawn 1:1 from the YUV planes, one pass per picture (luma … chroma … sys=… levels=…, synth=<0|1>, mode=<on|ab|quad>)`：
  真幀一趟畫完（一卡一眼是兩張、每隻眼一趟）；補幀那一批＝縮圖、上半真幀、下半合成各一趟，都不經過 RGB 中介貼圖。
- `not used (<原因>) - libplacebo conversion`：這種輸入不處理，照原本的兩趟轉色（10-bit、HDR、不是 4:2:0、色度不是靠左、色域有標示而且不是 BT.709、帶亮度範圍、要縮放、
  swapchain 不是 8-bit sRGB、`--vr-yuv-direct off`…）。原因有變才再印；換解析度時 swapchain 還是舊的那一張會印一次 `not drawn 1:1`，
  下一張又印 `direct`。有注視點（分塊或曲線）時不印，那是 `[VIPLE-VR-FOVEA]`。
- `<real|downscale|combine> pass failed (<原因>) - libplacebo conversion for this session`：畫失敗，同一張立刻用原本的路重畫，這一場不再試。
- 開發用對照 `--vr-yuv-direct on|off|ab|quad`（不存檔）。`ab`＝同一場每 20 秒輪流：
  - `ab: <direct|libplacebo> 20 s real gpu n=… p50/p95=…/… us, synth gpu n=… p50/p95=…/… us`：剛結束那一段的真幀與補幀批次（同 `slots 5s` 的量法）。
  - `check: WxH direct vs libplacebo max=<n>/255 over1=<n> of <n> samples`：每次換到直接畫時，同一張影像兩條路各畫一次、讀回比對；
    `max` 要 ≤3。讀回會停一百毫秒左右，那一下不算進比較。
  `quad`＝直接畫、但色度在 2x2 像素間共用，只用來對照：離線測試較快，頭盔上反而比原路慢（補幀 7.9～11 ms 對 6.6 ms）。預設是每像素 9 次，硬邊最多差 3/255。
- 開發機的比對測試：`moonlight-qt/tests/xr_yuv_direct/build.sh`（要有 Vulkan 的顯示卡；`--bench` 印兩條路的 GPU 時間）。

### `[VIPLE-VR-FOVEA]` 每眼兩塊影像（§VR-FOVEA-TILES，2.0.121）
- server `tiles: tier <1-3> -> <tw>x<th> per tile (packed <W>x<H>), render <rw>x<rh>: periphery density <N>%, gaze tile covers <N>% of the view`：
  協商成立（/launch）。`tiles not used: render … is not large enough for tier …`＝條件都成立但算圖不夠大，照舊用注視點曲線。
- server `[VIPLE-VR-ORCH] foveation tiles: <tw>x<th> per tile, packed <W>x<H>, gaze tile = native crop of the <rw>x<rh> render`：寫給 driver 的設定。
- driver `tiles: <tw>x<th> per tile (ring <W>x<H>), gaze tile = native crop of the <rw>x<rh> render, gaze=<0|1> deadband=<mdeg>`：
  driver 載入這個 generation 的分塊設定（Activate 與每次 TEXTURES；設定有變才印）。`tiles off (fovea a=… u0=…)`＝這一場不分塊。
- driver `[VIPLE-VR-GAZE] host: tiles originL=(x,y) originR=(x,y) of <rw>x<rh> valid=… stale=… moves=… clamped=…`：每 10 秒。
  origin＝注視點那塊的左上角（算圖像素）；moves＝這 10 秒移了幾次（視線偏離超過死區才移）；clamped＝視線靠近視野邊緣、
  那一塊被夾在影像內的幀數；stale＝沒有有效視線的幀數（沒戴、眨眼）。
- client `tiles: <tw>x<th> per tile, stream <W>x<H> (was <w>x<h>), gaze tile = native crop of the <rw>x<rh> render`：協商回應帶了分塊，
  解碼尺寸改成 packed。
- client `tiles: <tw>x<th> per tile, frame <W>x<H> -> swapchain <W>x<H> 1:1 (…); luma … chroma … crop … chroma shift … sys=… levels=…`：
  render thread 第一次用分塊那一趟（直接讀 YUV、整張 1:1）。
- client `tiles: direct pass not used (<原因>) - plain conversion for this session, the gaze tile keeps a hard edge`：那一趟不適用或失敗，
  整場改用一般的轉換（畫面仍然正確，只是注視點那塊沒有邊緣漸層）。一卡一眼的場次（§VR-DUAL-TILES-YUV，2026-12-20）也適用：一隻眼
  失敗就兩隻眼都改；多一種原因 `an eye picture is smaller than its tiles`。
- client `[VIPLE-VR-DUAL] foveation tiles: each eye <w>x<h> (…), drawn side by side into <W>x<H>; render <rw>x<rh> (direct YUV pass, one per eye|plain conversion)`：
  一卡一眼＋分塊第一次畫時印一行。`direct YUV pass, one per eye`＝和單顯卡同一支 shader、每隻眼一趟，注視點那塊有漸層與銳化；
  `plain conversion`＝直接讀 YUV 用不了（前面會有 `tiles: direct pass not used`），沒有漸層與銳化。2026-12-20 以前一卡一眼一律是後者、沒有行尾這一段。
- client `tiles: sampling positions come from vertex attributes (interpolated from the four corners)`：分塊那一趟的取樣座標
  由 CPU 算四個角、交給頂點屬性內插（2026-11-14）。每場第一次成功時印一次。
- client `tiles: vertex-attribute sampling positions not used (<原因>) - computing them per pixel as before`（warn）：頂點屬性
  那一版用不了（原因＝no vertex format／custom shader rejected／mask shader rejected／dispatch failed），改用每像素算座標的
  寫法畫（失敗的那一張也是同一張重畫），整場不再試。畫面與注視點漸層都不受影響，只是少了那一點省下的運算。
- client `centre quads: L <w>x<h> covers x a-b y c-d of the eye image, size <寬>x<高> m @50 m; R … (first frame)`：frame thread 第一次交
  兩個 quad（分段曲線的中央區也印這一行）。位置每幀都在變，這裡只印第一幀的。
- client `[VIPLE-VR-GAZE] dev: --vr-synthetic-gaze - …`：送給 host 的視線是合成的（dev）。
- `[VIPLE-VR-PASS]` 裡分塊那一趟記在 `unwarp:`（名稱含 fovea）。

### VR 畫質門檻、補包擋回升與頭盔端銳化（§VR-QP-ROOM、§RATE-UNIFIED、§VR-SHARPEN，2.0.253～2.0.260）

**§VR-QP-ROOM：畫質門檻（host，`Sunshine/src/vr/vr_abr_fast.h`）**

- **為什麼**：「畫質飽和就停止回升（QP 20）、多到用不完就回收（QP 15）」是 11 月初在外地省流量時定的，穩態只送 16～47 Mbps；
  在家配戴拿 Steam 內建串流並排比（影像結構相同、約 200 Mbps）糊很多。
- **現行規則**（2.0.258 起；2.0.253 的「RTT 基線 10 ms 以內才放寬」與「回收門檻隨線路切換」都已拿掉，**不看遠近、不看 RTT**）：
  - 回收（`quality-trim`）門檻**固定 QP 6**（`k_fast_qp_trim_roomy_x100`）。不隨線路狀況切換——切換時 trim 與 restore 會在界線上互相追打。
  - 停止回升的門檻：線路「有餘裕」時 QP 10，否則 QP 20。
  - 「有餘裕」＝30 秒內沒有因為網路降過碼（延遲、persistent、單向延遲、丟包率那幾種刀；開場 10 秒內的 rate-shortfall 不算），
    **而且**沒有貼著塞車點：已套用碼率 < min(0.8 × 放寬後的塞車點, 0.9 × 原始塞車點)（塞車點安靜 30 秒後每秒放寬 0.1%、最多 +50%；
    已在界線上要再低到 ×0.94 才算離開）。
  - 塞車點界線 150 秒沒再塞車就失效；失效後 120 秒內又在原始塞車點的 0.85～1.15 倍附近塞車，有效期加倍（150→300→600 秒封頂）。
    碼率爬過原始塞車點 1.15 倍沒塞、在離舊點很遠的地方塞、或很久沒塞時縮回 150 秒。
  - 實測（在家、寬線路）：升到 100～150 Mbps、QP 3～9。線路窄的場次碼率本來就被壅塞控制壓在容量附近、QP 到不了門檻，行為不變。
- **§RATE-UNIFIED 補包量擋回升**：補包救回的封包佔影像封包的比例，最近 3 秒平均比這條線路「平常的量」多 3 個百分點以上就停止回升（`block=repair`）；
  單一視窗與 3 秒平均都還多 1.5 個百分點才續期（每次 2 秒）。平常的量＝時間常數 30 秒的慢速平均、上限 10%，擋著時只往下學。
  擋滿 25 秒、期間碼率沒往上、補包量也沒降到開頭的一半以下＝補包跟碼率無關，放行；擋之前 10 秒內剛加碼 ≥ 3% 時改等 90 秒，連續這樣放行就加倍（最多 600 秒）。
  quality-trim 收下的碼率往回補不受這條擋。
- **RTT 嚴重膨脹改交給控制器**：舊 AIMD 的「RTT ≥ 4 倍基線且多 200 ms 連 2 輪」原本直接 ×0.75、不經控制器。現在單向延遲可用而且最近 8 張的中位數
  比這一場最低值高不到 50 ms＝只有上行塞，不降；其餘照樣 ×0.75，但走控制器（有冷卻、記塞車點）。
- **半速**：控制器上限＝設定碼率 ÷ 分頻（見 `[VIPLE-VR-RATE]`）。
- **log**：`[VIPLE-VR-ABR-FAST] 10s: … block=<delay|decode|repair|quality|none> qpGate=<停>/<收>[(roomy)] … rttSevere=<降>/<略> repair=<pct>/<usual>[(hold)]`；
  `[VIPLE-VR-ABR-FAST] repair load high: ramp held|not bitrate-related: ramp released|eased: ramp allowed again (repaired=… mean3s=…% usual=…% …)`；
  `[VIPLE-VR-ABR-FAST] rtt-severe: rtt=… baseline=… owdExcess=…|n/a -> cut queued in the controller (x0.75, …)|-> no cut (one-way delay is normal: only the uplink is delayed) …`；
  回收／補回仍是 `cut reason=quality-trim`／`ramp reason=quality-restore`。
- **設定**：沒有新增設定項；跟著 `vr_abr_fast`（預設開）走，上限仍是 `vr_abr_ceiling_kbps`。
- **已知限制**：計量線路（手機熱點分享）沒有處理——線路自己量不出「要不要省」，在那種線路上也會往 QP 10 推。
  `vr_abr_fast.h` 開頭與幾處註解仍寫著舊的 QP 22／17／15，以常數為準。

**§VR-SHARPEN：頭盔端銳化（client，`moonlight-qt/app/streaming/xr/xrvideo.cpp`）**

- **為什麼**：Steam 的客戶端有銳化，我們原本沒有；同樣的影像結構並排看明顯偏糊。
- **規則**：分塊路徑（§VR-FOVEA-TILES）對亮度做對比自適應銳化（AMD FidelityFX CAS 的寫法，只取上下左右四個鄰點），色度不動。
  強度：注視點那一塊 0.6（`kTilesSharpGaze`）、全視野那一塊 0.3（`kTilesSharpWhole`，即「周邊減弱」）。
  依影像的黑白位準計算（limited range 時黑＝16、白＝235 換算到實際位元深度；full range 是 0／1），結果夾在標稱範圍與五點原有範圍之內。
  補幀（§VR-SYNTH）的分塊路徑在位移後的位置做同樣的銳化。
  §VR-SYNTH-DEBLUR（2.1.232）：補的那張先把小數座標取樣（雙線性）吃掉的細節加回去再銳化，不多取樣；頭盔上量，補的那張相對真的那張的
  清晰度 95% → 101%（縮小一半的錄影），GPU 時間不變。
  先轉成 RGB 再補的那條（`kCombineBody`／`kCombineFastBody`）與不分塊直接畫的那條（`xryuvdirect.h`，§VR-YUV-DIRECT）也做，只在會動的像素多取四個鄰點；真的那張在這條路上沒有銳化，所以補的也不銳化。
- **設定**：使用者沒有開關，分塊路徑一律開。開發用 `--vr-sharpen on|offset|off|blurry-synth`（`blurry-synth`＝不做 §VR-SYNTH-DEBLUR，A/B 用）。
- **log**：`[VIPLE-VR-FOVEA] tiles: … luma sharpened: whole view 0.30, gaze 0.60, black … white …, synthesized frames too); …`（每場一次）。
- **已知限制**：只在分塊路徑；分段曲線（沒有分塊）的場次沒有銳化。

### `[VIPLE-VR-FOVEA]` 中央區兩圖層（§VR-FOVEA-LAYERS，2.0.118）
- `centre layers: <w>x<h> per eye at y=<top> (u0=… a=…) under a <W>x<H> periphery`：render thread 第一次畫中央區。
- `centre quads: L <w>x<h> covers x a-b y c-d of the eye image, size <寬>x<高> m @50 m; R …`：frame thread 第一次交兩個 quad
  （2.0.121 起改印它蓋住的範圍；之前印的是注視中心）。
- `centre layer pass failed - back to one full-size image for this session`：中央區那一趟失敗，整場改回單一大圖。
- `[VIPLE-VR-PASS]` 裡中央區那一趟記在 `other:`。

### 2026-11-11 新增（2.0.130～133）
- host `[VIPLE-CAP-PHASE] 30s: pulls=<次> pulled=<ms> skips=<張> regroups=<次> lastAge=<ms>`：§CAP-PHASE 桌面擷取節拍貼著畫面出現的時間。pulls＝這 30 秒（2.1.139 以前是 10 秒）把節拍往前拉的次數與總量；regroups＝節拍到了畫面還沒來、改成等畫面並重新定錨的次數；skips（2.1.196 起）＝client 要的是小數幀率（例如 89.89）時，往前拉的時間累積滿一格就略過的張數，長期平均才會是它要的；lastAge＝最後一張「出現 → 被擷取」的時間。這段時間兩者都是 0 就不印。設定 `capture_phase_lock`（預設開）。
- host `[steam-watchdog <appid>] game exited (VR scene process <pid> ended; …)`：§VR-EXIT-FAST，PCVR 時遊戲行程（SteamVR 的場景程式）一結束就收串流，不等 Steam 的旗標。
- host `[VIPLE-VR-ABR-FAST] cut reason=quality-trim …`／`ramp reason=quality-restore`：§VR-ABR-TRIM-PROP，品質過剩時的調降幅度隨 QP 離門檻的距離加大（5%～25%）；QP 回到飽和門檻以上時幾步內補回調降前的碼率。
- host `RTSP ANNOUNCE rejected: packetSize=… minRequiredFecPackets=… audio packetDuration=…`：§REVIEW-1111 參數超出範圍，回 400。
- client `[VIPLE-PACER10] n=<張> pace p05/p50/p95=… ms rend p05/p50/p95=… ms | at vsync: empty=<次> one=<次> more=<次> late=<次> | display=<Hz> stream=<fps>`：節拍器把「佇列」拆成等垂直同步交接（pace）與交接後等繪製（rend）；at vsync＝每次垂直同步時 pacing 佇列的張數分布（more＝多排了一格以上），late＝垂直同步到了才來的張數。
- client `[VIPLE-PACER-SEQ] drops=<這一秒 Pacer 丟的張數> <逐幀 pace，0.1 ms 為單位，最後 240 張>`：診斷用（§LAT-2D 3a 查完後移除）。§LOGHYG-PACER-SEQ（2.1.187 起）：只在那 10 秒有幀等超過一個來源幀間隔、或正好有丟幀時才印；沒印＝每一張都準時交出去。
- client `[VIPLE-DEC] an abandoned decoder thread came back from the hardware decoder - parking it for good`：§DEC-ABANDON，被放生的解碼執行緒從硬體解碼器醒來，原地停住不再碰已釋放的物件。
- client `[VIPLE-VR-FOVEA] layers: mode <0|1|2> (…)`：§VR-FOVEA-REPROJ（2026-11-15，`streaming/xr/xrdevknobs.h`）。有注視點 quad 時 projection 層的做法，
  每場一行（dev 的 `--vr-fovea-layers cycle` 每 20 秒換一次時各一行）：0＝projection 用算圖當時的眼睛位置（原本）；1＝改用顯示時的
  眼睛位置（預設：合成器只補轉動，和 50 m 外的注視點 quad 一致）；2＝同 1，全視野那塊也疊一份 quad。
  `layers (no gaze quads): mode …` 是沒開注視點時的 dev 切換（預設關）。
- client `[VIPLE-VR-FOVEA] head left the play area (<w> x <h> m, head at x=… z=…): centre quads off`／`head is back inside … on`：§VR-FOVEA-BOUNDS（2.0.146），頭走出／回到 STAGE 的邊界矩形時各印一次；在外面時不疊注視點那一塊。
  12-07 起只用使用者畫的邊界：剛好 1.00 x 1.00 m 是 SteamVR 在沒有邊界的 universe（cv driver「default floor height without bounds」）回的預設值，不拿來判斷（xrfoveabounds.h）。
- client `[VIPLE-VR-FOVEA] play-area rect <w> x <h> m (usable|placeholder|none): …`：§VR-FOVEA-BOUNDS，每 2 秒重查一次，種類變了才印。`placeholder`＝1.00 x 1.00 預設值、`none`＝沒有矩形，兩者都不切注視點。
- client `[VIPLE-VR-FOVEA] session VISIBLE: centre quads off`／`session is focused again: centre quads on`：§VR-FOVEA-FOCUS（12-07），系統畫面蓋在上面（session 不是 FOCUSED）時不疊注視點那一塊。走出邊界時 SteamVR 顯示的透視**不會**讓 session 離開 FOCUSED，這一行涵蓋不了透視。
- client `[VIPLE-VR-FOVEA] head track 1s: x <min>..<max> z <min>..<max> r<=<m> m (STAGE)`：§VR-FOVEA-BOUNDS 診斷，注視點開著時每秒一行，頭在 STAGE 的水平範圍。配戴驗測時對頭盔 `~/.local/share/Steam/logs/vrcompositor.txt` 的透視時刻（`[CTrackedCamera] : Depth mesh block queues connection successfull.` 開始、`disconnected successfully.` 結束；`[ChaperoneBubble] Was outside column but now inside` 是回到範圍內 0.1 m）找 SteamVR 實際的觸發位置。
- host `RTSP ANNOUNCE rejected: <w>x<h>@<fps> (x100=…) bitrate=… kbps`：§REVIEW-1111（2.0.143），串流參數超出範圍。
- host `[VIPLE-MULTI] §M01-D superseded <N> stale session(s) of uuid=<uuid> before <client disabled|client unpaired> (active before=<n>)`：在網頁停用或取消配對一台裝置，它正在進行的串流跟著結束；別台不受影響。
- host `[VIPLE-SESSION-STOP] the device is not paired or is disabled now; not starting its session`：開場途中裝置被停用或取消配對，這一場不啟動。同標籤的 `sessions were terminated while this ANNOUNCE was being handled; not starting it` 是開場途中被 /cancel 或接管。
- host `[VIPLE-STATE] merged <N> repeated record(s) of already listed devices`：載入配對清單時，同一台裝置的重複紀錄（2.1.192 以前重新配對留下的）合成一筆。狀態檔下次存檔才會改寫，在那之前每次啟動都會印。
- host `[VIPLE-MULTI] dropped a pending launch that was never picked up (id=…)`：/cancel、搶佔時丟掉還沒被控制通道取走的 launch（2.0.135）。
- host `[VIPLE-MULTI] idle watchdog: keeping Steam app "<名稱>" (app_id=…, N game process(es) still running) - releasing the owner only`：§IDLE-KEEP-STEAM（2.0.449），client 斷線約 1 分鐘後閒置看門狗遇到還在跑的 Steam 遊戲時只放掉擁有者、保留 app 狀態（serverinfo 仍回 currentgame），之後的 /cancel 走 `/cancel terminate`＋`[VIPLE-STEAM-QUIT]` 關掉遊戲。遊戲已經不在時照舊印 `idle watchdog → terminate()`。
- host `[VIPLE-MULTI] /resume takeover by uuid=<uuid> prior_owner=<名稱>`：§RESUME-TAKEOVER（2.1.149），使用者在 client 上確認接手、而且要開的正好是同一個程式（client 這時送 /resume）：斷開原本的連線、換擁有者，程式不關。沒確認的照舊印 `/resume denied` 回 403。
- host `[VIPLE-MULTI] another /launch or /resume is still being handled - refusing this one`：兩個啟動請求同時到（HTTPS 與 HTTP 各有執行緒），後到的等了 3 秒還輪不到，回 503。
- host `[VIPLE-MULTI] /resume: orphan app_id=<id> now owned by uuid=<uuid> name=<名稱>`：§RESUME-CLAIM（2.0.451），`/resume reclaiming orphan app` 接回無主場次、回應成功時把呼叫者設成擁有者（同 /launch；之後印 `idle watchdog start`），serverinfo 對它回 `SessionOwnedByCaller=1`，其他非管理者裝置的 /resume、/cancel 照常 403。沒有配對身分的呼叫（relay 代打）不設、維持無主。
- host `[VIPLE-DEPS] libcurl/<版號> OpenSSL/<版號> …`（2.1.232 起）：啟動時在 version 行後面印一次，實際連結的 libcurl 與 OpenSSL 版本。Windows 是建置腳本自己編的固定版本；Linux 是系統套件。
- host `[VIPLE-UPDATE] the host came into use during the download; install postponed`（2.1.128 前是 `a stream started during the download`）：下載期間開始有人用、這次不裝。自動安裝把串流、看影片、操作主機選單、背景複製搬移都算使用中；手動安裝只看串流。
- host `[VIPLE-UPDATE] auto install v<版號> was already tried within 24 h and did not complete; waiting`（2.1.128 起）：上次自動安裝停過服務但沒裝成（紀錄在 config 的 `self_update.tried`），24 小時內不再自動試；從圖示選單仍可安裝。`auto install v<版號> skipped: it cannot be installed on this PC (the previous version was kept; the tray menu can still install it)` 與 `v<版號> cannot be installed on this PC; it will not be installed automatically`（2.1.205 起）：Linux helper 在安裝前確認相依不滿足等（結束碼 7），把版號與 `install` 原因寫進 `self_update.bad`，自動更新不再下載／重試同一版；手動從圖示仍可重試，下一版照常，成功後清掉。
- Android `[VIPLE-REFRESH] the display is back at <Hz> Hz: the next stream uses the full rate again`（2.1.128 起）：螢幕恢復原更新率，清掉上一場記下的上限。
- host `[VIPLE-VR-LINK] hot-add link <id> socket rebuild timed out (io thread busy); keeping the old sockets`：重綁作廢、沿用舊 socket（2.0.148）；`… refused: not a unicast address`：HELLO 的位址不是單播。
- host `[VIPLE-VR-ENC] dropping a stale desktop probe snapshot (its VR launch never started a session)`：上一次 VR 啟動沒有建立 session 留下的探測快照（2.0.148）。
- host `NvEnc: frame <n> not encoded after 100 ms, still waiting`：編碼超過 100 ms、再等最多 2 秒（2.0.148）；接著出現 `encode wait timeout` 才是真的放棄。
- host `Input queue is full (2048 pending); dropping input`：輸入執行緒卡住時丟掉新的輸入（2.0.148，每 1000 則印一次）。
- host `[VIPLE-VR-CLIP] software frame does not fit its buffer …; frame dropped`：網路測試片段的軟解影格和緩衝區對不上（2.0.148）。
- client `[VIPLE-VR-POSE] could not raise the tracking thread priority: …`：追蹤送出執行緒調不到 HIGH（2.0.148，只是提示）。
- host `[VIPLE-VR-IPC] scene pid <pid> ignored: not in our session (<a> vs <b>)`：driver 回報的場景程式不在服務所在的登入工作階段（2.0.153）；出現就代表前景搶回、手把模式判斷、快速結束都拿不到場景程式。
- host `Session was superseded while it was starting; stopping it`：同一個 client 在上一條 session 還在啟動時又送了 /launch（2.0.152）。
- Android `[§M.1.f] unexpected disconnect: not sending /cancel (the host keeps the app for a resume)`：意外斷線、不關 host 的遊戲（2.0.151）。
- host `[VIPLE-STEAM-ACL] /steamswitch denied caller=<uuid> admin=<0|1>: <原因>`：切換 Steam 帳號的要求被擋（設定不允許、別的裝置的 app 或 VR session 進行中、已有切換在跑；2.0.160）。
- client `[VIPLE-XR-INPUT] dev mouse button <0|1> down|up`：只有 dev `--xr-test-keyboard` 才印（2.0.163）。測試文字結尾加 `{close}`＝打完字後點鍵盤的關閉鍵、扳機按住不放、射線移到螢幕中央；鍵盤關掉之後不應該出現 `button 0 down`。
- client `[VIPLE-XR] bring-up stages (ms since start): instance=… vulkan=… video=… session=… swapchain+actions=… ready=…`：XR 啟動各段做完的時間點（2.0.164）。
- host `[VIPLE-MPQUIC] §Q-SOCK-SNDBUF: send buffer <n> bytes (asked for <n>)`：QUIC socket 的送出緩衝（2.0.167）；`§Q-SOCK-NONBLOCK … dropped <n> packet(s) so far (waited for the buffer <n> times)` 是緩衝滿了、等過還是送不出去而丟掉的封包數。
- client `[VIPLE-XR-IDLE] shouldRender=false for 1 s … one frame per 200 ms`／`display visible again …`：頭盔畫面沒在顯示時影像路徑降到每 200 ms 畫一張、恢復時立刻回到每張（§PERF-1113，2.0.176）。配戴中出現就是誤判，要查。
- client `[VIPLE-VR-INPUT] 10s` 行尾 `sync2snap avg/max`：`xrSyncActions` 到按鍵快照發布的時間；`[VIPLE-VR-XRLOOP] 10s` 行尾 `latch2end p50/p95/max`：挑影像到 `xrEndFrame`（2.0.176）。
- client `[VIPLE-DEC-PRIO] decoder thread: high priority ok|failed, timer slack …, pollUs=…`：解碼執行緒優先權與 timer slack 的要求結果，每個行程一次（2.0.176）。
- client `[VIPLE-VR-DECPOLL]` 行尾 `recvWait p05 … preSleep … backoffs … nextPreSleep`：送進一張後先睡多久才開始輪詢、睡過頭而縮短的次數（2.0.176）；v4l2m2m 的平面串流現在也印這一行。
- client `[VIPLE-VR-POSE] cost 10s: …`：姿態上行每拍的成本量測（2.0.176）。
- client `[VIPLE-AUDIO-Q] trim threshold: floor > N ms …`（開場）、`sdl queue min/max … trimmed=N frames`（每 30 秒，2.1.273 起行尾加 `buffer target=N ms, ran dry=N`＝§AUDIO-PLAYOUT 目前留的緩衝與這一場斷音次數，停 30～500 ms 才算）：SDL 音訊佇列深度；3 秒內的谷底仍高於門檻才丟一個 Opus 幀（2.0.176）。區網下 `trimmed` 應接近 0。
- client `[VIPLE-SHELL] XR back: UI changed while hidden, redraw ok|FAILED`：VR 介面在自己的 XR session 關著時不重畫，回來時補畫一張（2.0.176）。
- Android `[VIPLE-THREAD-PRIO]`：影像送幀與音訊播放執行緒的優先權設定結果，每場各一行（2.0.176）。
- host `[VIPLE-TIMER-RES]`：行程是否成功要求不受計時器解析度節流，每個行程一次（2.0.176）。
- host `[VIPLE-MPQUIC] §PERF-1113 io wake socket: ready|unavailable`：QUIC IO 迴圈的喚醒 socket（2.0.176）；`ioLoop exit … iterations=` 每秒遠超過 1000 就是喚醒位元組沒讀乾淨。
- host `[VIPLE-VR-LAT10]` 行尾 `txq a/b/c wire=N`：多連線時封包真正離開的時間；2.0.176 起 `send`／`host` 以此為準（比舊版大、`oneway` 變小，是定義修正）。`[VIPLE-VR-CAP] 10s` 行尾 `rateDrop=N`：半速時在複製之前就丟掉的張數。

### 2026-11-13～14 新增（第二輪效率審查；寫這一段時還沒建置，版號以實際 bump 為準）

有既有條目的已經直接併進前面各節：第 2 節 `[VIPLE-DEC-DEPTH]`（印的時機）、第 4 節「非 tag 的 FEC 證據行」（逐筆行限流與
`[VIPLE-VIDEO] loss 10s`）、第 5 節表格的 `[VIPLE-XFER]`、`[VIPLE-QLOG]`、`[VIPLE-UI-NAV]`、§Q-MTU-PIN 與 `[SC-HID]` 兩張表、
5b 的 `[VIPLE-VR-POSE]`（relay thinning）、`[VIPLE-VR-LOSS] 10s`、`[VIPLE-VR-ABR-FAST]`、client `[VIPLE-VR-LINK] 10s` 的 `dup10s`、
`[VIPLE-VR-ORCH]`（precheck／prewarm）、`[VIPLE-VR-ENC] probe cache`、`[VIPLE-VR-FECSTAT]`、`[VIPLE-ABR] Bitrate`／`NvEnc`、
`[VIPLE-FEC]`（VR episode、2D 回降）、`[VIPLE-VR-CAP] adapter auto-pick`、`[VIPLE-VR-FOVEA]` 分塊。下面是沒有既有條目可併的。

### `[VIPLE-STARTUP]` —— client 開場各階段的時間點（2026-11-14）
`streaming/session.cpp`、`streaming/xr/xrcontext.cpp`

```
[VIPLE-STARTUP] t=<ms> initialize begin
[VIPLE-STARTUP] t=<ms> xr bring-up begin
[VIPLE-STARTUP] t=<ms> chooseDecoder testOnly=<0|1> fmt=0x<videoFormat> <W>x<H>@<fps> ok=<0|1> took=<ms> ms
[VIPLE-STARTUP] t=<ms> initialize done ok=<0|1> took=<ms> ms
[VIPLE-STARTUP] t=<ms> start
[VIPLE-STARTUP] t=<ms> launch|resume request
[VIPLE-STARTUP] t=<ms> launch|resume reply took=<ms> ms
[VIPLE-STARTUP] t=<ms> stage <階段名稱>
[VIPLE-STARTUP] t=<ms> LiStartConnection returned <err>
[VIPLE-STARTUP] t=<ms> connectionStarted
[VIPLE-STARTUP] t=<ms> exec begin
[VIPLE-STARTUP] t=<ms> decoder (re)create begin
[VIPLE-STARTUP] t=<ms> IDR requested (decoder ready)
[VIPLE-STARTUP] decoder props src=<probe|built> fmt=0x<格式> <W>x<H>@<fps> vds=<n> caps=0x<能力> colorspace=<n> range=<n> alwaysFullScreen=<0|1>
```

- client log 行首的時間只到秒，這組行在訊息裡自帶 `t`：steady clock 的絕對毫秒（Windows 是開機後經過的時間、Linux 是 CLOCK_MONOTONIC）。
  同一台機器上跨執行緒、跨行程（VR 介面與它生出的串流子行程）是同一個時鐘，兩行的 `t` 相減就是間隔；不是牆鐘時間，不能拿來和 host 的 log 對時。
- `chooseDecoder` 每次呼叫一行（`testOnly=1`＝探測；`t` 是結束的時刻、`took` 是這一次花的）。`initialize done` 在失敗路徑也印（`ok=0`）。
- `stage` 是 common-c 的 11 個連線階段，各印開始的時刻；下一個階段開始＝這一個結束，最後一個結束看 `LiStartConnection returned`。
- `launch|resume request／reply` 只有直連那一條（relay 沒有）。
- `decoder (re)create begin`／`IDR requested` 在串流中每次重建 renderer 也會印；開場的第一組就是視窗出現後建第一個解碼器。
  `IDR requested` 是呼叫 `LiRequestIdrFrame()` 的時刻，真正送出是 common-c 的 `IDR frame request sent`。
- `xr bring-up begin` 印在 bring-up 取起點之前，不算進 `[VIPLE-XR] bring-up stages`。
- 一場約 25～30 行；GUI 啟動時的解碼器探測另外約 7 行，串流中每次重建 renderer 3 行。沒有涵蓋「第一張影像解出／顯示」的時間點，
  那一段先看 `[VIPLE-DEC-DEPTH]` 的 `frameLatencyUs`。
- `decoder props`（沒有 `t=`）：每次 `initialize()` 一行。`src=probe`＝沿用同一次 `initialize()` 探測時建的解碼器的屬性（少建一次）；
  `src=built`＝照舊為了讀屬性建了一次（這個格式這一場沒有探測過，或驗證時改過解析度）。兩種的數值應該相同。`src=probe` 的場次
  `chooseDecoder testOnly=1` 會比以前少一行。

### `[VIPLE-PKTSIZE]` —— 經 VPN 串流時的影像封包大小（client，2026-11-14）
`streaming/session.cpp`（Qt）、`nvstream/NvConnection.java`（Android）

```
[VIPLE-PKTSIZE] video packet size <N> over VPN (<原因>; peer <對端位址>, interface MTU <mtu>)     ← Qt
[VIPLE-PKTSIZE] video packet size <N> over VPN (<原因>; host <主機位址>, interface MTU <mtu>)     ← Android
[VIPLE-PKTSIZE] could not check the VPN interface, keeping 1024: <例外訊息>                       ← Android
[VIPLE-PKTSIZE] custom video packet size <N> is too large for the relay tunnel, using 1392       ← Qt（warning，§RELAY-UDP-V2）
```

- 每場串流、路由判定成 VPN 時印一次（Android：目前的網路是 VPN 時）。`N` 是送給 host 之前的影像封包大小（1024 或 1184；開影像加密時
  common-c 會再扣 32）。`interface MTU 0`＝系統沒回報。區網、使用者自訂封包大小時沒有這一行。
- `too large for the relay tunnel`：使用者自訂的封包大小超過 1392、影像又經中繼的 UDP 隧道時印一次。隧道第二版封包最多 2048 bytes，
  自訂值超過 2000 時不壓的話 host 會丟掉全部影像（host log 的 `[VIPLE-RELAY-UDP2] ... cannot send`）。直連與隧道建不起來時不壓。
- 1184 要四個條件都成立：對端是 Tailscale 位址（100.64.0.0/10 或 fd7a:115c:a1e0::/48）、出口介面 MTU ≥ 1280、不走 relay、影像不走 QUIC
  （Android 另外要求封包大小設定 ≥ 1184）。其餘一律 1024，MP-QUIC 場次也是 1024。
- 原因（Qt）：`VPN with unknown MTU`｜`Tailscale peer, interface MTU unknown`｜`Tailscale peer, interface MTU below 1280`｜
  `Tailscale peer, video through the relay tunnel`｜`Tailscale peer, video over QUIC`｜`Tailscale peer, interface MTU at least 1280`（只有最後一個是 1184）。
- 原因（Android）：`VPN with unknown MTU`｜`Tailscale host, interface MTU unknown`｜`Tailscale host, interface MTU below 1280`｜
  `Tailscale host, relay in use`｜`Tailscale host, MP-QUIC enabled`｜`Tailscale host, packet size setting below 1184`｜`Tailscale host, interface MTU at least 1280`。
- 檢查的是 client 的介面 MTU；影像是 host→client，host 端的 Tailscale MTU 被特意調小時仍可能分片或掉包。

### `[VIPLE-VR-FECGAP]` —— 單連線 VR 的缺片位置與缺口長度（client，量測，2026-11-14）
`RtpVideoQueue.c`（common-c）

```
[VIPLE-VR-FECGAP] 10s: failed=N (head=N mid=N tail=N multi=N all=N | intoParity=N parity0=N) recovered=N (head=N mid=N tail=N multi=N all=N | shards=N max=N) wholeFrames=N wholeBlocks=N | holeMs le1=N le2=N le4=N le8=N le16=N gt16=N | blackoutMs le4=N le8=N le16=N le32=N le64=N gt64=N[ (final)]
```

- 只在 VR session、只有一條連線在送影像時記；有事件的 10 秒才印，每場結束印一行 `(final)`。兩條連線都在送或 2D 場次不印。
  用途是決定 parity 要不要延後送（§VR-FEC-SPREAD）。
- `failed`：收到一部分、最後放棄的 FEC block。括號裡是缺的 data shard 的位置（互斥）：`head`／`mid`／`tail`＝只有一段，在開頭／中間／結尾；
  `multi`＝不只一段；`all`＝data 全缺。`intoParity`＝最後一個 data 與第一個 parity 都沒到；`parity0`＝parity 一個都沒到。
- `recovered`：靠 FEC 還原的 block（data 全到的不算）。位置分類同上；`shards`＝還原的 data shard 合計，`max`＝最多的一次。
- `wholeFrames`：一個封包都沒到的幀；`wholeBlocks`：同一幀其他 block 有到、這個 block 整個沒到。
- `holeMs`：block 內缺口前後兩個收到的封包隔多久（每個 failed／recovered 的 block 取最大的一次；≤1／≤2／≤4／≤8／≤16／>16 ms）。
- `blackoutMs`：一段丟失（failed block 的尾端沒到、整幀或整個 block 沒到）之後第一個收下的封包，距離丟失之前最後一個多久
  （≤4／≤8／≤16／≤32／≤64／>64 ms）。含正常的幀間空檔，要和幀週期比。
- 判讀：`failed` 以 `tail`／`all` 為主而且 `intoParity`、`parity0` 佔多數，或 `wholeFrames`＋`wholeBlocks` 多於 `failed`，parity 延後送才可能有用；
  以 `mid`／`head` 為主、`parity0` 很少，延後沒有幫助。
- 限制：超過 256 個 shard 的 block 不分類；`lost FEC blocks` 那條路只記一次 `wholeBlocks`，同時跨過的整幀沒有加進 `wholeFrames`。
  §FRZ-WATCHDOG 重設佇列時正在收的那個 block 不計，那一幀之後可能被記成 `wholeFrames` 或 `wholeBlocks` 的一筆（每次觸發最多各一筆，
  判讀時對照同一秒的 `[VIPLE-VIDEO] §FRZ-WATCHDOG:` 行）；那一窗 `[VIPLE-VIDEO] loss 10s` 的 `unrecoverable` 會比這裡的 `failed` 多一筆。

### `[VIPLE-TS-PATH]` —— Tailscale 路徑監看與升級階梯（host＋client；這裡只列 2026-11-14 有變動的部分）
host `Sunshine/src/tailscale_path.cpp`；client `backend/tailscalepath.cpp`

```
[VIPLE-TS-PATH] peer <ip> on relay region=<區域>                                  ← host：這個 session 一開始就在中繼
[VIPLE-TS-PATH] peer <ip> direct -> relay region=<區域>                            ← host：串流中途掉到中繼
[VIPLE-TS-PATH] restun -> <結果> exit=<碼>                                        ← host
[VIPLE-TS-PATH] ping <ip> -> <via DERP|via endpoint|no direct|…> exit=<碼>         ← host
[VIPLE-TS-PATH] peer <ip> relay -> direct after <N>s cur=<位址>                    ← host：打通了
[VIPLE-TS-PATH] punch for <ip> (a paired client is active, no session): on relay region=<區域>, restun + ping   ← host（§TS-ALWAYS，2.1.25）：沒有串流時，已配對的 client 開著主機清單或在看影片就會做；直連時每 20 秒看一次、不印
[VIPLE-TS-PATH] relay: peer <ip> [host=<名稱> ]CurAddr empty relay=<區域>[ peer-relay=<位址>]   ← client：每一段連續中繼的第一輪
[VIPLE-TS-PATH] restun (relay <N> s) -> <結果>                                    ← client
[VIPLE-TS-PATH] disco ping <ip> (relay <N> s) -> <結果>                           ← client
[VIPLE-TS-PATH] status unreadable for 2 polls; no longer reporting DERP relay until it reads again   ← client（新）
[VIPLE-TS-PATH] tailscale.exe not found at <路徑>; path recovery off this stream   ← client（Windows；找不到 CLI 時只有這一行）
```

- host：開場就是中繼時，`on relay` 之後同一輪緊接 `restun` 與 `ping`（原本是 +25 s 與 +10 s）；之後 +25 s restun＋ping、+45 s rebind＋ping、
  每 120 s rebind，每個 session 最多 5 次。串流中途的 `direct -> relay` 節奏不變：+10 s ping、+25 s restun＋ping、+45 s rebind＋ping。
- client：每一段連續中繼的第一輪就 restun＋disco ping（原本是 15 s 與 5 s；5 s 那次單獨的 ping 併掉了，所以 `(relay 0 s)`）；
  中繼持續 ≥30 s rebind＋ping，之後距上一次 rebind ≥90 s 再 rebind，整場最多 5 次。rebind 的兩個時間都是下限，實際落在之後的第一個輪詢格點（30～35 s）。
  沒有 operator 權限時只有 disco ping，提示 `run once on the headset: sudo tailscale set --operator=$USER` 會在第一輪就印。
- client 的輪詢週期（5 s）從每一輪開始讀狀態的時間算，和 host 相同；當輪的動作比 5 s 久時，做完再等 1 s。
- client `relay:` 行尾的 ` peer-relay=<位址>` 只在 tailscaled 回報走 UDP peer relay 時出現。這種情況不算 DERP：姿態上行不降頻（見
  `[VIPLE-VR-POSE] relay thinning`），升級階梯照走。host 端判斷直連只看 `CurAddr`，走 UDP peer relay 時也會當成中繼去跑階梯（既有行為）。
- `status unreadable for 2 polls`：走 DERP 中繼時連續兩輪讀不到 tailscaled 的狀態（`tailscale status --json` 逾時或輸出不是 JSON；Linux 是 local API
  回非 200、逾時或解析失敗）。從這時起姿態上行不再降頻，直到下一次讀得到狀態；只在原本回報「DERP 中繼」時印，前一輪會先有
  `status read failed (…)` 或 `status JSON parse failed`。升級階梯的進度不受影響。
- Windows 找 `tailscale.exe`：先看 `%ProgramFiles%\Tailscale\tailscale.exe`，不在才讀 `HKLM\SYSTEM\CurrentControlSet\Services\Tailscale` 的 `ImagePath`
  （`REG_SZ` 或含環境變數的 `REG_EXPAND_SZ`，展開後取同一個資料夾的 `tailscale.exe`；規則在 host 的 `tailscale_cli.h` 與 client 的 `tailscalecli.h`，兩份內容相同）。
  不搜尋 PATH、目前目錄或一般使用者可寫的登錄位置。兩邊都找不到時 client 只印上面 `tailscale.exe not found at <路徑>; path recovery off this stream` 一行。
- 驗「誰打通的」要兩端對時：Tailscale 自己每 5 s 打洞、20～26 s re-STUN，`relay -> direct after Ns` 的 N 落在這兩個節奏上不能算是我們的動作打通的。
- 更正舊說法：rebind 不是「只重建 UDP socket、DERP 不受影響」。tailscaled 會清掉所有 peer 已打通的直連位址，並 ping DERP、3 秒沒回就關掉重連；
  rebind 的時間點與間隔不可為了早點打通而提早或縮短。
- 瀏覽器串流（`[VIPLE-BROWSER]`）：閘道知道瀏覽器的 Tailscale 位址（清單頁 HTTP 連線或串流／遙控頁 WebSocket 連線，`direct_address()` 在 `100.64.0.0/10`）時，每 3 秒左右呼叫主機的 `/viple/browser/keepdirect?ip=…`，同一個位址去重、最多 8 個、上一次還沒回來就跳過、連線關掉就停。主機端沿用這裡既有的 `keep_direct` 節奏與 `[VIPLE-TS-PATH]` 行，不另外寫位址；只嘗試打洞，不影響閒置睡眠、場次看門狗或擁有者判定。閘道第一次開始叫時印一行固定文字（見 `[VIPLE-BROWSER]`）。

### `[VIPLE-TS-PATH]`（Android 開場前打洞，§TS-PUNCH，2026-12-24）
`moonlight-android/app/src/main/java/com/limelight/nvstream/http/HostPunchRunner.java`、`NvConnection.java`

```
[VIPLE-TS-PATH] host punch -> Result=<started|watching|not_tailscale|rate_limited|busy|unavailable> Path=<direct|relay|unknown>
[VIPLE-TS-PATH] host punch: this host has no /viple/tspunch (older server) - not retrying
[VIPLE-TS-PATH] host punch failed: <例外類別|HTTP 狀態碼>
[VIPLE-TS-PATH] host punch thread could not start: <例外類別>
```

- 只有主機位址是 Tailscale（IPv4 100.64.0.0/10、IPv6 fd7a:115c:a1e0::/48）時，在開場（`/serverinfo`、`/launch`）的同時
  於背景叫一次 `GET /viple/tspunch`（釘選憑證的 HTTPS，2 秒連線／3 秒讀取；不等待結果、不影響開場成敗）。
- `Path=relay` 或第一次還沒紀錄（`Path=unknown`）就每 3 秒再叫一次，直到 `Path=direct`、`Result=not_tailscale|watching|unavailable`、
  HTTP 404、請求失敗、場次建立完成（主機自己接手）、使用者取消或開始後 30 秒。整段最多 30 秒。
- 404 只叫這一次（舊主機沒有端點）。連線／憑證／逾時失敗也只記一行，不再重試。
- 主機端目前只處理 IPv4：IPv6 `fd7a:` 來源會回 `Result=not_tailscale Path=unknown`，叫一次就停。
- 這些行都不含主機位址；每場最多 30 秒。

### host log 檔與 `[VIPLE-LOG]`（2026-11-14）
`Sunshine/src/logging.cpp`、`main.cpp`

```
[VIPLE-LOG] rotated after <bytes> bytes; the previous log is now sunshine.log.1
[VIPLE-LOG] rotated after <bytes> bytes; the previous log is now sunshine.log.tmp (sunshine.log.1 is in use)
[VIPLE-LOG] rotated after <bytes> bytes; the previous log could not be renamed and was truncated
```

- log 檔寫滿 32 MB 輪替後新檔的第二行（第一行是 `… version: … commit: …`）。第二種＝`.1` 正被別的程式開著，上一輪暫時留在 `.tmp`，下一次輪替或
  下一次 server 啟動時會補搬；第三種＝目前的檔一直改不了名，寫到 64 MB 原地截斷。這幾行由 log 檔自己寫，不經過 sink，不會出現在 stdout。
- server 模式的 log 檔（都在 config 目錄）：
  - `sunshine.log`：目前這一輪。「一輪」＝一次 server 啟動，或執行中寫滿 32 MB。
  - `sunshine.log.1`、`sunshine.log.2`：上一輪、再上一輪。**啟動時不再清掉上一輪**（原本每次重啟就沒了）。
  - `sunshine.log.0`：很短的各輪（不到 64 KB：啟動就失敗、啟動後沒人串流就重啟）接在一起，最多 1 MB，滿了從最新一輪重新開始。它不佔 `.1／.2`，
    所以連續啟動失敗不會把當機前那一輪擠掉。**`.0` 不一定比 `.1` 新，看檔內的時間戳**；每一輪開頭都有 `version:` 行。還沒有 `.1` 時短的一輪照一般輪替。
  - `sunshine.log.tmp`：`.1` 被別的程式開著時上一輪暫放的地方，之後自動搬回去。
  - `sunshine.log.lock`（只有 Linux／macOS）：0 位元組的鎖檔，確保同一時間只有一個行程輪替；可以刪，下次啟動會再建。
  - 合計上限約 97 MB。抓證據時 `.1` 與 `.0` 一起抓。
- 已經有一個 server 在寫同一個 log 檔時又啟動第二個：第二個不輪替（Linux／macOS 靠鎖檔、Windows 靠改不了名），和以前一樣截斷同一個檔。
- Web UI 的 log 頁與 `/api/logs` 只顯示 `sunshine.log`。`/api/logs?tail=<bytes>`（64 KB～16 MB）只回檔尾，回應帶 `X-Log-Size`／`X-Log-Start`；
  `/api/logs?level=fatal`（2.1.196 起，首頁用）只回 Fatal 的紀錄，最多 64 KB；
  疑難排解頁每 5 秒抓最後 4 MB，有省略時顯示「… 顯示量 / 總量 MB」，Copy Logs 仍複製完整內容。
- Windows 服務模式下 `viplestream-svc.log` 不再有 server 的每一行 log，只剩 logging 初始化之前的輸出、直接寫 stdout／stderr 的內容與 CRT 錯誤。
  找 server 的 log 一律看 `sunshine.log*`。CLI 指令仍寫 `sunshine-cli.log`（每次截斷）並照常印到 stdout。

### `[VIPLE-CURSOR-COPY]` —— DDA 游標底圖走小塊還是整張（host，§PERF-R3-B23）
`Sunshine/src/platform/windows/display_vram.cpp`（`display_ddup_vram_t::snapshot`）

```
[VIPLE-CURSOR-COPY] frames=<N> small=<S> full=<F>
```

- 只有 Windows DDA 硬體編碼擷取（桌面 2D）。WGC、軟體擷取、VR 不會印。
- 成功拿出一張畫面才算。每次擷取重建後第一段滿 600 張、之後每滿 1800 張印一行，`small`／`full` 都是 0 的段落不印（2.1.139 以前是第一張就印、之後每 600 張）。數字是**這一段**的，印完歸零；把各行的 `small`／`full` 加總就是整場的次數。
- `small`：這一段有幾張改走「游標底下那一小塊」的保存或還原（`CopySubresourceRegion`），沒有再為了游標多複製一整張中介面。有游標、而且畫面在變時，正常應該幾乎全落在這裡。
- `full`：這一段有幾張仍走整張中介面。小塊貼圖配置失敗，或上一張乾淨畫面還留在中介面上、正在把它換成影像時才會出現。平常應該是 0。一直不是 0 代表退回路徑一直在用。
- 沒有要畫的游標（全螢幕遊戲把游標藏起來、串流關掉游標繪製）不會加在 `small`／`full`，只算進 `frames`。
- 游標合成仍在擷取端，沒有搬進 `convert()`。

### 2026-11-13～14 新增（其他）
- host `[VIPLE-MPADV] Enumerated N network interface(s) for advertisement (logged only when the list changes)`＋每張網卡一行 `  <名稱> (<type>): <IPv4>`：只在清單和上次印的不同時印（第一次一定印）；原本每次列舉都印（VR 多連線中每秒一次、每次 /serverinfo 兩次）。log 輪替後清單沒變不會補印。
- host `Unable to find MAC address for <位址> (logged once per address)`（warning）：每個位址只印一次。Tailscale 之類沒有實體位址的介面連進來時會看到一次，屬正常。
- host `[VIPLE-DIAG] ServerCodecModeSupport=0x… (hevc_mode=… av1_mode=… MaxLumaHEVC=…)`：值變了才印，另外每 10 分鐘補印一次（原本每次 /serverinfo 一行）。
- host `[VIPLE-RES] /serverinfo advertising switchable max of …`／`… primary display current mode: …`：內容變了才印（比較時不看 `cached`），另外每 10 分鐘補印一次；`[VIPLE-RES] dd target '…' not active/enumerable; …` 與 `[VIPLE-RES] EnumDisplaySettingsW(…) returned no usable modes; …`（warning）同樣規則。只掃 log 尾端的工具（`scripts/diag/viple_display_probe.ps1` 預設 8,000 行）可能掃不到，要加大行數或直接打 localhost 的 /serverinfo。
- host `[VIPLE-VERIFY] enter ssl=…`：平常 debug；第一次與之後每 10 分鐘一行 info（不分 client）。`[VIPLE-VERIFY] OK ssl=… uuid=…`：平常 debug；每台 client（uuid）第一次與之後每 10 分鐘一行 info。`[VIPLE-VERIFY] DENY …` 不變。`[VIPLE-VERIFY] DENY no_longer_allowed uuid=…`（info）：連線握手時還可以用的裝置，之後被停用或取消配對；這個請求回 401 並關掉連線，client 接著會顯示成未配對。
- host `[VIPLE-XFER] poll ENTER ssl=…`／`poll EXIT gate_blocked`／`poll EXIT 204_no_cmd`：平常 debug；每個來源位址第一次與之後每 10 分鐘留一組 info。`poll EXIT 401_unidentified`、`poll EXIT 200_cmd=…`、`poll EXCEPTION…` 不變。要逐次看（例如查 §N.5.bug）：host `min_log_level` 設 debug。
- host `WSASendMsg() failed: <WSA 錯誤碼>`（Windows）／`sendmsg() failed: <errno>`（Linux）：每條送出執行緒、每個錯誤碼第一次照這個格式印；之後同一個碼每秒最多一行 `… failed: <碼> (repeated N times since the last line)`；最後一次失敗過了 1 秒之後第一次送成功時印 `WSASendMsg() is working again on this thread (N more failures since the last line)`（info；Linux 是 `sendmsg() is working again …`）。總失敗數＝第一行算 1，加上各行的 N；靠行數算失敗次數的舊工具要改。開場的 `WSASendMsg() failed: 10022` 仍會出現。macOS 沒改，仍是每包一行。
- host `[VIPLE-ENC-DUP] win=<ms>ms frames=<N> dups=<D> lateBehindDup=<L> wait=<ms>ms`：量測，只有 2D 來源。`frames`＝這一段編了幾張；`dups`＝等滿 `wait`（`max_frametime`）沒有新畫面而重編上一張的次數（要了 IDR 不等影像的不算）；`lateBehindDup`＝重複幀編完時已經有真畫面在等的次數。有重複幀時每 5 秒一行，完全沒有時每 60 秒一行；每秒次數用 `dups ÷ (win/1000)` 算。桌面靜止時 `dups≈frames` 是正常的（`minimum_fps_target = 0` 時靜止畫面仍以完整幀率重編；瀏覽器場次例外，見下一條）；`wait=1000ms` 是事件驅動的擷取。`lateBehindDup` 每秒超過 1 次才值得改「第一張重複幀的期限」。
- host `[VIPLE-ENC-STILL] on f=<幀號>: no new image for 1000 ms, duplicates every <ms> ms instead of <ms> ms (+<N> suppressed)`／`[VIPLE-ENC-STILL] off f=<幀號> (new image|key frame): slow for <ms> ms, <N> duplicates`（2.1.196 起）：只有瀏覽器場次。連續 1 秒沒有新影像後重複幀改成每秒 5 張；新影像或關鍵幀一到就恢復。進出一次印一對，30 秒內只印第一對，沒印的次數在下一個 on 的 `suppressed`。`duplicates ÷ (slow for ÷ 1000)` 應該接近 5。主機設了 `minimum_fps_target`、或擷取是事件驅動（本來就 1 秒一張）時不會出現。
- host `[VIPLE-NVENC] 30s: calls=… bitstream_size=<最小>/<最大>/<平均>B qp=<最小>/<最大>/<平均>`：`qp` 2.1.196 起（NVENC 的 `frameAvgQP`；AV1 是 0～255 的 qindex，不能跟 H.264／HEVC 的 0～51 比）。畫面不動時 qp 已經停在最低、每張卻還是很大，才值得替那個編碼格式設 QP 下限。
- host `[VIPLE-ENC-CARRY] rebuilt encoder starts from the last captured image`：同一個顯示器上重建編碼器（不能就地改碼率的編碼器 `av1_qsv`、`*_amf`、`*_vaapi`、`*_mf`、`*_vulkan`、`*_videotoolbox`、`libx265`、`libsvtav1` 改碼率 `[VIPLE-ABR] <codec>: <kbps> kbps needs an encoder rebuild (in-place change is not supported)`／`[VIPLE-ABR] <codec>: rebuilding the encoder at <kbps> kbps`、桌面改幀率）時，沿用上一個編碼器最後編的擷取影像，不從全黑的佔位圖開始（§ENC-REBUILD-CARRY，2.1.17）。每次重建一行；`could not reuse the last captured image for the rebuilt encoder`（warning）＝轉換失敗，丟掉那張再重建一次。桌面擷取（含事件驅動的 portal／KWin 虛擬螢幕）會帶，VR 來源不帶。改碼率的重建拿目標與主機 `max_bitrate` 夾過的值比（跟建立編碼器時同一把尺），目標高過上限時不重建。`*_vaapi`／`*_vulkan` 重建時 FFmpeg 會照新碼率重選 level，參數集可能改變：逐位元組比對參數集的 client（頭盔的 v4l2m2m）會多重建一次解碼器，還沒處理。`h264_qsv`／`hevc_qsv` 2.1.196 起多半直接改（見下一條），只有跨過 65,535 kbps、超過開啟時碼率的 15 倍（60 fps；30 fps 是 7.5 倍）或失敗過兩次才重建。
- host `[VIPLE-ABR] host max_bitrate: <a> -> <b> kbps`（2.1.196 起）：client 要的碼率超過主機設定的最大位元率，整場照主機的上限。之前 Windows 原生 NVENC 不看這個設定。
- host `[VIPLE-ABR] AVCodec bitrate updated to <kbps> kbps (cut|ramp, h264_qsv|hevc_qsv in place[, encoder setting <kbps> kbps])`（§QSV-INPLACE，2.1.196 起）：Quick Sync 沒有重建就換好碼率，那一張多編 3～5 ms。`encoder setting`＝實際給編碼器的值跟目標不同（主機 `max_bitrate`、VR 半速）。桌面改幀率是 `[VIPLE-FPS-CHANGE] A -> B fps …: Quick Sync reconfigured in place`。`[VIPLE-ABR] <codec>: the encoder failed after an in-place change to <kbps> kbps @<fps> fps (<N> of 2); rebuilding it at that rate`（warning）＝這張顯示卡或驅動不接受這次的值，馬上用同樣的值重建；兩次之後是 `; from now on every change rebuilds it`，這一場不再直接改。`[VIPLE-QLOG] IDR-HOST f=<幀號> (the driver added an IDR after an in-place rate change, counted as a recent IDR…)`＝HEVC 跨過 level，或改了幀率，驅動自己插了一張關鍵幀。
- host `[VIPLE-PROC-EXIT] waited=<ms>ms timeout=<s>s exited=<0|1>`：結束上一個自訂 app（apps.json 裡有常駐行程的 app）時，送出結束請求後實際等了多久。`exited=1`＝在期限內自己結束；`exited=0`＝等滿 `exit-timeout` 仍在，接著強制結束（同時有原本的 warning `App did not fully exit within the timeout…`）。輪詢間隔 50 ms（之前是 1 秒，所以以前都是整秒）。Steam／Desktop／PCVR 不走這段。
- host `[VIPLE-MPQUIC] §K.8 path[0] send_mtu not boosted (Tailscale IPv6 peer): stays <mtu>`：client 用 Tailscale 的 IPv6 位址（fd7a:115c:a1e0::/48）連進來，握手完成時不把 path 0 蓋成 1500。`[VIPLE-MPQUIC] §K.9-TS6 no boost: path=<i> id=<pathId> peer is Tailscale IPv6 (MTU 1280) — send_mtu reset to <mtu>, PMTUD converges real MTU`：每條 Tailscale IPv6 路徑第一次被看到時一行，之後這條路徑不再有 `§K.9-PAROLE revoke`／`§K.9 PMTUD takeover`。IPv4 的 Tailscale 位址（100.64/10）不適用，仍是 `§K.8 … boosted`。
- host `[VIPLE-UPNP] browser streaming is on - also mapping UDP <埠>`／`browser streaming is not running - UDP <埠> unmapped`（2.1.155 起）：瀏覽器串流開關後，下一輪 UPnP 更新（120 秒內）時多開或收回那條 UDP。TCP 的網頁不會轉發。
- host `[VIPLE-UPNP] <動作> failed (code N): … [attempt k/3, retry in <秒> s]`：秒數是實際的下一次延遲（120，退避時 240）；第 3 輪的 warning 在會退避時尾端多 `; no IGD on this network so far, retrying less often (backing off to every 30 min)`。`[VIPLE-UPNP] <動作> still failing (code N): … [xN consecutive cycles, ~M min, next retry in K s]`：M 是實際經過的分鐘數。退避規則：只有「2 秒內沒有 SSDP 回應」與「回應者不是 IGD」、而且這次執行沒找到過 IGD 時，同一種失敗連續 3 輪後重試間隔變 4／8／16／30 分鐘（封頂）；其他失敗與成功後的更新仍是 120 秒。
- host `RTSP session assigned to incoming connection`：對 VipleStream 的 client 每場從 7 行變 5 行（client 不再送 OPTIONS 與 PLAY，見下一條）；量開場時間不要再以 PLAY 當終點。
- host 編排器的等待點（等 driver、等 HMD、disarm）除了每 50 ms 輪詢，還會被 bridge 的事件提早叫醒：`ready`、`teardown` 每次都叫醒；`driver-state hmd-presenting|hmd-standby|degraded` 三種合計 20 ms 內最多一次。`[VIPLE-VR-IPC] driver-state … kind=hmd-presenting` 到 `[VIPLE-VR-ORCH] step=launch-app` 通常 < 3 ms。這只讓編排步驟早幾十毫秒，不影響第一張畫面的時間。
- client `[VIPLE-RTSP] Sunshine host: skipping OPTIONS and PLAY`：每場一行。host 是 Sunshine 系（appversion 第四段為負）時 RTSP 握手不送 OPTIONS 與 PLAY（host 對這兩個只回 200），省兩條 TCP；GFE 不印這一行、照舊送 7 個。握手失敗時的字樣從 `RTSP OPTIONS request failed` 變成 `RTSP DESCRIBE request failed`。
- client `[VIPLE-RTSP] handshake took <ms> ms (first connection <ms> ms, <n> request(s) on connections opened in advance)`（2.1.196 起）：握手完成時一行。
  直連 Sunshine 系 host 時五條連線在開頭一次開好，正常 `<n>` 是 5、總時間約為六個往返（以前十個）；`first connection` 約等於一個往返。
  經中繼隧道與 GFE 照舊一條一條開，`<n>` 是 0、`first connection` 是 -1。`<n>` 小於 5＝有連線掉了封包或被 host 先關掉，那幾個請求是當場重連的；
  這時 host 的 log 可能多一行 `Couldn't read from tcp socket`（沒用到的那一條），不影響場次。
- client `[VIPLE-XR] instance attempts: api <major>.<minor> -> OK|API_VERSION_UNSUPPORTED|XrResult(<碼>) in <ms> ms[, api … -> … in <ms> ms]`：每次 XR bring-up 一行，`xrCreateInstance` 依序試過的 API 版本、各自的結果與耗時。SteamVR 只收 1.0，每次都先被拒一次 1.1；用來看那一次佔 `[VIPLE-XR] bring-up stages` 的 `instance=` 多少。只計時，不改嘗試的順序。
- client `[VIPLE-VR-VIEWS] runtime now reports different per-eye views…` 與 client 的 `[VIPLE-VR-RATE] request div=…`：改由 XrContext 的 log 執行緒（§VR-LOGASYNC）印，和同一時刻其他執行緒的行的先後可能差一點；佇列滿了會算進 `[VIPLE-VR-LOGASYNC] dropped`。`[VIPLE-VR-BUFFER] 10s`：這一張影像發布之後才印。三種行的內容與出現條件都不變。
- client（Linux）`CJK font found on the system (<路徑>); using it through fontconfig, not registering it again`：系統路徑有 `NotoSansCJK-Regular.ttc` 時取代原本的 `Loaded CJK font: <路徑>`；系統沒有、用 AppImage 內附那一份時仍是 `Loaded CJK font`。
- client `Loaded N new gamepad mappings` 的行數：GUI 啟動 1 行（原 2 行）、平面 CLI 串流 3 行（原 4 行）、頭盔 VR 子行程 2 行（原 4 行）、VR 介面 1 行（原 2 行）。命令列的 `stream`／`quit` 不檢查更新、不另外輪詢已知主機（每台主機只會有一次 `is now online`）。
- Android `[VIPLE-PCLIST] shortcut confirmed for <主機名稱>`：主機清單輪詢確認這台主機的啟動器捷徑存在、名稱正確，並記進行程內的表；之後同名同主機的輪詢不再呼叫 ShortcutManager。每台主機每個行程正常只出現一次（改名、刪除後重加、重新配對、捷徑被擠掉後補回時會再出現）；每輪都出現＝有東西一直在清表。`[VIPLE-PCLIST] saved <主機名稱> (persisted fields changed)`：輪詢結果讓要存進資料庫的欄位（名稱、各位址與埠、MAC、釘選的憑證）有變才寫一次資料庫；靜置時不該出現，一直出現＝某個欄位每輪在變。
- Android `[VIPLE-HOST-OUTDATED] server=<主機版號> client=<app 版號>`（2.1.196 起）：主機清單看到一台比這個 app 舊、正在線上的 VipleStream 主機，卡片會標「更新主機以使用新功能」。每台主機每次執行一行，不寫主機名稱；`server=?` 是還不會回報版號的很舊的主機。

### `[VIPLE-REFRESH]` —— Android：串流時螢幕實際會用的更新率（client，§FRUC-RATE，2026-12-04）

```
[VIPLE-REFRESH] selected=<挑的模式> panel=<面板現在> app=<本 app 被允許的> powerSave=<bool> userPeak=<Hz|0> sdk=<n> -> <採用的 Hz> (selected|current|game-default|locked|battery-saver|user-peak)
[VIPLE-REFRESH] display limited to <Hz> Hz (below 50): interpolation off for this session, requesting <fps> FPS directly
[VIPLE-REFRESH] setFrameRate <Hz> for interpolation output <fps> FPS
[VIPLE-REFRESH] interpolation output <fps> fps (host <fps>): present period <ns>ns; display now <Hz> Hz, panel max <Hz> Hz
[VIPLE-REFRESH] streaming: display <Hz> Hz, interpolation output <fps> fps, measured <fps> fps          ← 每 300 張一次
[VIPLE-REFRESH] display runs at <Hz> Hz, below the <fps> fps interpolation output: …                    ← 只印一次的警告
[VIPLE-REFRESH] watching display rate: host <fps> fps, output <fps> fps                                ← §DISP-RATE-WATCH，開場一次
[VIPLE-REFRESH] display runs at <Hz> Hz for 20 s: host <舊> -> <新> fps, output <fps> fps               ← 串流中螢幕比輸出慢（或回升），請主機改幀率
[VIPLE-REFRESH] interpolation output now <fps> fps (host <fps>): present period <ns>ns                  ← 補幀節拍跟著改
[VIPLE-REFRESH] an earlier stream saw this display held at <Hz> Hz (panel <Hz> Hz): using <Hz> Hz instead of <Hz>   ← 開場套用上次記下的上限
```
§DISP-RATE-WATCH（2.1.29 起）：每 10 秒讀一次螢幕實際更新率，連續兩次低於輸出 90% 就請主機改成螢幕跟得上的幀率（補幀時是 1/實際倍率：兩倍 1/2、主機協力三倍 1/3），
並記在本機（依面板實體更新率分開），下一場開場就照這個值算；之後看到回升（≥ 原輸出 95%、連續兩次）就恢復並清掉。一場最多改 6 次。
外接螢幕、VR 模擬、刻意選了比螢幕快的幀率（不補幀）不套。
- 起因：Android 15 起系統對遊戲類 app 預設限 60 fps，串流畫面出現之前 `Display.getRefreshRate()` 在 90 Hz 面板讀到 45
  （120 Hz 讀到 60）。舊版拿這個值當上限，開補幀再砍半，只向主機要 22 fps；不開補幀時這個值也會送給主機當擷取節拍。
- `game-default`＝讀值只是遊戲預設，串流畫面投票後會回到挑的模式；`locked`＝比遊戲預設還低，真的被系統鎖住；
  `battery-saver`／`user-peak`＝省電模式或使用者關掉高更新率，而且面板現在確實沒有跑得更快。
- `[VIPLE-REFRESH] compositor needs frames N ms before display`（2.1.134 起，§FRUC-ANDROID-LEAD）：系統要在顯示前多久拿到影像；補幀的顯示時間往後排「這個值＋補一張的時間＋1.5 ms」。`measured N fps` 是補幀輸出的張數，不是真的亮出來的（畫面沒有變、補幀沒有送的那幾格也算，見 `client 10s` 的 `still_skip`；那段期間也不判斷螢幕太慢）；要量後者用 `dumpsys SurfaceFlinger --timestats`（看 `droppedFrames`）。
- `[VIPLE-FPS-CHANGE] 40 -> 60 fps …: NVENC reconfigured in place, capture pacing follows`（server）：串流中途改幀率。2.1.139 起 Linux 的 portal／KWin 虛擬螢幕也走這裡（以前只印 `[VIPLE-FPS] Non-avcodec encoder …`，擷取停在開場的幀率）；2.1.196 起 Linux 走 FFmpeg 的 `*_nvenc` 改成 `rebuilding the encoder`（它只在開啟時讀幀率）；協力補幀且主機幀率 50 以下時，虛擬螢幕建成三倍更新率（`want 1920x1080@120`）。 無人驗「新幀率建不起來就退回」：host 設 `dev_fps_change_fail = <幀率>`（dev，預設 0＝關），改到那個幀率時假裝編碼器建不起來，應印 `could not create the encoder at N fps …; falling back to M fps`，串流不中斷。
- `[VIPLE-FRUC-PRESENT] separate present thread active (N textures, high|normal GPU priority)`、`[VIPLE-FRUC-PRESENT] 10s: presented=… behind=… swap_ms avg=… max=… queued=… extra_lead_ms=…`（2.1.139 起，§FRUC-ANDROID-PRESENTER，Android `FrucPresenter.java`）：補幀畫面由另一條執行緒送上螢幕。`behind` 是畫好時已趕不上排定時間的張數，超過 2% 就把提前量加 1 ms（`extra_lead_ms`，最多 8）；`swap_ms` 是等 eglSwapBuffers 的時間。畫面沒有變時只送真實畫面，`presented` 會降到平常的一半（兩倍）或三分之一（三倍），那幾張不算 `behind`（§REVIEW-1224 P8-1）。建不起來時印 `presenting on the interpolation thread`，照舊同一條執行緒送。
- §FRUC-SRV-3X（Android，2026-12-22）：上面各行的 `interpolation output`／`output` 改印實際倍率算出的幀率（主機協力三倍時是主機 fps × 3），`present period` 是主機幀間隔 ÷ 實際倍率；兩倍時數字與以前相同。
  另外 Game 啟動行 `[FRUC] Display=<Hz>Hz, target=<fps>FPS, requesting <主機 fps>FPS from server (FRUC 2x|3x)` 與 `[FRUC] bitrate strategy (a): … (<2x|3x> vanilla …)` 的倍率照實際選擇印。

### 2.0.423 新增（§REVIEW-1204）
- `[VIPLE-HTTP] (config UI) request handler threw: …`（host，Error）：沒配對、沒登入的請求讓處理常式丟出例外。**記下來就沒事，伺服器繼續服務**（以前整個行程結束）。
  出現時附上那一段 log 就能找到是哪個請求。
- `[VIPLE-RTSP] request handler threw: …`／`starting the session threw: …`（host，Error）：同上，RTSP 埠；後者代表開場中途斷線，那一場當成啟動失敗。
- client `[VIPLE-RTP-GUARD] ignored N video|audio packet(s) that did not come from the host[ (link L)]`（Qt 與 Android，2.1.197 起）：影像、聲音的 UDP 埠收到別的位址送來的封包，丟掉。第 1、2、4、8… 個才印，不印位址。只在主機是區網或本機位址、而且收過主機的封包之後才丟；主機自己換位址時，原本的位址安靜滿 1 秒就改收新的（那 1 秒的畫面會停）。
- client `[VIPLE-RTP-GUARD] ignored N video packet(s) whose frame number is too far ahead (last good frame=F)`（同上）：影像沒有加密、單一路徑時，幀號跳得比時間還快的封包。偶爾一筆是正常的防護；同一場一直增加、而且畫面跟著停，就是誤擋，連續 0.3 秒只有這種封包時會自動採納新的幀號。
- `[VIPLE-RTSP-ORIGIN] accepted|refused a connection from a different address than the /launch (rule=<unknown|keyed|refuse> launch=<loopback|lan|wan>/<v4|v6> rtsp=<同左> encrypted=<true|false>)`（host，2.1.197 起）：
  等待中的場次收到的 RTSP 連線，來源位址和送 /launch、/resume 的那一端不同時才印（正常場次沒有這一行）；同一筆開場 10 秒最多一行，不印位址本身。
  `refused`（Warning）＝這條連線關掉，開場的那一端不受影響；`accepted … rule=keyed`（Info）＝同一台換了位址（電信業者的 NAT、IPv4 與 IPv6 各走一種、開場經本機代理、VPN 換成區網、換網卡），RTSP 有加密才接受。
  從本機進來的（中繼隧道、瀏覽器閘道）一律接受、不印。有人回報「連線失敗」而 log 有 `refused` 時，看兩邊的類別就知道 client 的 /launch 與 RTSP 為什麼走不同的路。
- `Couldn't accept an incoming RTSP connection, retrying: …`（host，Error）：接受連線失敗（例如檔案描述元用完），500 ms 後重試；已經在串流的場次不受影響。
- `[VIPLE-ABR] rebuilt encoder continues at N kbps (session start was M)`（host，Info）：編碼器中途重建時沿用最後一次套用的碼率，不跳回場次起始值。
- `[VIPLE-WEBCFG] apps.json: …`（host）：遊戲清單改成先寫暫存檔再換上（旁邊多一份 `apps.json.bak`）；寫失敗時網頁會回錯誤。
- `[VIPLE-VR-LINUX] bitrate reconfigured A -> B kbps`／`pinned HEVC level_idc=…`（Linux host，Info）：Linux VR 的碼率改變真的送進編碼器了。
- `[VIPLE-VR-COLOR] device=N range=full|limited requested=full|limited matrix=bt709 vui=1 ptx=v2|legacy`（Linux host，Info，§VR-COLOR-RANGE）：
  Linux VR 每開一個編碼器（雙卡各一行）印一次。`range` 是 PTX 實際輸出、也是 HEVC VUI 的 `video_full_range_flag`；`requested` 照 client 的
  encoderCscMode（頭盔要 full，同一場的 `Color range: JPEG`）。正常是 `range=full requested=full ptx=v2`。
  `PTX has no bgra_to_nv12_v2 (old PTX); full range requested but encoding limited`（Warning）：執行檔旁的 `vr_bgra_to_nv12.ptx` 是舊版，
  退回 limited 並照實標示（畫面正確，只是少了 full 的階調）；重新建置並一起部署 PTX 即可。
- `[VIPLE-VR-RATE] request … headset cannot keep up (frames arrive but are shown late)`（client）：數的是「影像到了、但趕不上自己那一格顯示」，
  解碼之後才卡住也算；行尾的 `next try after N s` 是這個原因真正的等待時間（頭盔端跟不上是 300 秒）。

### 2026-12-05～06 新增：§VR-LIST-FRESH（app 清單跟著 Steam 更新、純 VR 遊戲不走平面串流）
只在 `vr_pcvr = enabled` 的 Windows host 有；判斷的純函式在 `Sunshine/src/vr/vr_list_fresh.h`，讀檔與重建在 `process.cpp`。
- host `[VIPLE-VR-LIST] app=<appid> "<名稱>" is VR Only in the store but not in steamapps.vrmanifest yet: listed as a VR game`（Info）：
  剛裝好、SteamVR 還沒啟動過的 VR 遊戲（Steam 只在 SteamVR 啟動時重寫 vrmanifest）。先列成 VR 遊戲，VR 啟動走 `steam://rungameid/<id>`；
  vrmanifest 補上之後這一行不再出現。每次重建清單各印一次。
- host `[VIPLE-VR-LIST] Steam library changed (vrManifest +a/-b installed +c/-d storeVrOnly +e/-f first=<appid>): rebuilding the app list`（Info）：
  編排器的維護迴圈發現 Steam 的狀態跟清單建立時不同，重建清單。三組數字＝vrmanifest、已安裝的遊戲、「只靠商店認出是 VR Only」的遊戲
  各多了／少了幾筆；`first=` 是第一筆不同的 app id。vrmanifest 或已安裝清單整份變空當成這一次讀不到，不重建、也不印。
- host `[VIPLE-VR-LIST] the app list was not rebuilt from the Steam state seen a moment ago (parse failed or the state changed again)`（Warning）：
  重建時 apps.json 解析失敗，或解析期間 Steam 的狀態又變了。同一個狀態不會重試；狀態再變時會再比一次。
- host `[VIPLE-VR-LIST] Steam library check failed[: <原因>]`（Warning）：比對時丟出例外，這一輪跳過，清單不變。
- host `[VIPLE-VR-LIST] refused flat launch of a VR-only game "<名稱>" (Steam app <appid>): the client's app list is probably out of date`（Warning）：
  沒帶 VR 參數的 `/launch` 指到純 VR 遊戲，拒絕。client 收到 HTTP 狀態 400、`status_message` 以 `VR_NEEDS_VR_CLIENT` 開頭
  （`VIPLE_VR_ERR_NEEDS_VR_CLIENT`；後面接 `"<名稱>" is a VR-only game. Refresh the app list and start it in VR from a headset`）。
  「SteamVR Home」之類只在 VR 清單出現的項目用同一個錯誤碼、不印這一行（訊息是 `… needs a VR client (launch with vr=1)`，M1b 就有）。
- host `[VIPLE-VR-LIST] refused flat resume of a VR-only <game|entry> "<名稱>" (Steam app <appid>)`（Warning，2.0.436 起）：
  沒帶 VR 參數的 `/resume` 要接手一個還在跑的純 VR 遊戲（`game`）或只在 VR 清單出現的項目（`entry`：SteamVR Home、VR Network Test），拒絕；
  同樣是 400 `VR_NEEDS_VR_CLIENT`（`… is running as a VR-only game. Resume it in VR from a headset, or quit it first`）。
  會走到的情況：VR 場次斷線後遊戲還在跑，同一台裝置、管理者、或擁有權已被閒置看門狗放掉之後的任何裝置用平面 client 按「繼續」。
  VR 場次還在進行時別台裝置在更前面就被 `VR_BUSY` 擋掉，不會印這一行。
- 拒絕的條件和平面清單藏不藏是同一個（`vr::list_fresh::flat_request_blocked` → `flat_blocked`）：vrmanifest 裡而且商店分類是 VR Only 的、
  只靠商店認出來的。商店分類還沒查到的 vrmanifest 遊戲、使用者自己設的 `vr_shortcuts`（UEVR 之類）不擋。
- host `[VIPLE-VR-UNIFY] apps total=<n> vrOnly=<n> vrOptional=<n> unknownCats=<n> vrList=<0|1> hiddenVrOnly=<n>`（Info）：
  `/applist` 回了什麼，數字有變才印（client 每 30 秒抓一次）。`total`＝回給這個 client 的筆數；`vrOnly`／`vrOptional`＝標成 `<VrKind>only`／
  `optional` 的筆數；`unknownCats`＝商店分類還沒查到的 vrmanifest 遊戲（先當 optional）；`vrList`＝這一次是不是 VR 清單（`/applist?vr=1`
  而且 PCVR 可用）；`hiddenVrOnly`＝平面清單（`vrList=0`）因為是純 VR 而沒列出來的筆數，VR 清單恆為 0。
  同一台 host 平面與 VR client 輪流抓清單時這一行會交替出現，是正常的。

### 2026-12-06 新增：§VR-ABR-WAN-HITCH（外地全速場：依每秒幾張幀要等補包或救不回來擋碼率回升）
只在外地規則（`remote`）的 PCVR 場次有；區網、平面串流、沒有回報的 client 這些欄位不出現或恆為 0，決定和以前相同。
數的是 host 自己看得到的兩種事件：補包一輪（`[VIPLE-VR-REPAIR]` 的一次 nack）＋一筆不是斷訊的 `[VIPLE-VR-LOSS]` 回報，各算一張幀。
client 早問、重問的補包也會被算進去（`pacing auto: on` 的視窗會偏高）。
- `[VIPLE-VR-ABR-FAST] 10s: … feel=… hitch=<r>+<own>/s lossFloor=…`：`r`＝最近 8 秒平均每秒幾張幀要等補包或救不回；`own`＝已經判定成
  「這條線路本來就有、跟碼率無關」的每秒次數（以 300 秒的時間常數衰減；之後有一刀靠次數判成有效就歸零）。停止回升的門檻是 `own + 2.5`、
  回到 `own + 2.0` 以下解除。放慢回升的門檻 2.0.437 起改了（不扣 `own`、依幀率換算、有遲滯），見下面 §VR-ABR-WAN-CEIL 的 `hitchSlow=`；
  2.0.436 是「到 `own + 1.25` 起每秒 0.5%，`own` 不是 0、次數仍超過 1.25 時每秒 2%」。
  12-05 一晚的數字：半速 72 Hz 0.8～1.9、全速 12.5 Mbps 2.0～3.4、19 Mbps 以上 4～7。
- 同一行的 `block=hitch`：現在是這個量擋著回升（`block=` 原有的值是 `delay|idle|rtt|loss|decode|repair|quality|none`；2.0.437 起沒有被擋但被放慢時是 `slow-*`，見下一段）。在保底（`lossFloor=`）以下、
  沒有排隊證據時不擋。擋了 20 秒仍然沒緩和（擋之前碼率剛加過的話是 90 秒），會照 loss-feel 的做法試降一刀。
- `[VIPLE-VR-ABR-FAST] feel trial kept|reverted (not bitrate-related): before=… after=…, now N kbps, cuts/reverts=a/b, line's own loss=x.xx%, hitches/s before=<p> after=<q> own=<o>`：
  loss-feel 那一刀的判定多看次數。`before`／`after`（行尾那一組）＝降前／降後每秒的次數，`-1.0`＝沒有量到（視窗還沒滿、或這一刀不是因為缺包）。
  降前 ≥ 2.0、降後 ≤ 降前的九成也算有效（`kept`），即使缺包比例沒變；靠這一條留下的那一刀，之後只有次數回到降前的 97% 以上才會被推翻。
  比例與次數都沒少才 `reverted`；連續兩次試驗的次數都 ≥ 降前的 97% 才把它記進 `own=`（第一次只撤銷、繼續擋著）。
- 判讀：`hitch=` 長時間高於 2.5 而 `block=hitch`、`target=` 停在 `lossFloor` 附近＝這條線路的頓挫次數跟碼率成正比，控制器正在用畫質換次數；
  `own=` 升高之後碼率回升＝兩次試驗都量不出差別，判定跟碼率無關而放行。跟頭盔端對照看 `[VIPLE-VR-LINK] hold 10s: waits=`（真正停下來等的次數，
  不含早問）與 `[VIPLE-VR-MTP10] repeat=／ge3=／ge5=`。

### 2026-12-06 新增（2.0.437）：§VR-ABR-WAN-CEIL（外地場：回升不可以在十秒左右把碼率加到兩三倍再斷訊）
只在外地規則（`remote`）的 PCVR 場次有；區網場次這些欄位不出現、決定和以前相同。沒有新 tag，`[VIPLE-VR-ABR-FAST] 10s:` 多兩個欄位、`block=` 多四個值：
```
[VIPLE-VR-ABR-FAST] 10s: … block=<原因> … hitch=<r>+<own>/s hitchSlow=<門檻>[*]@<N>fps ceil=<上界>/<開始放慢>/<p>%/<次數>/<安靜期>s lossFloor=…
```
- `hitchSlow=<門檻>[*]@<N>fps`：放慢回升的門檻（每秒幾張幀要等補包或救不回）＝1.25 × 每秒實際送出的幀數 ÷ 144（更新率 ÷ 分頻；120 → 1.04、
  72 → 0.62、45 → 0.39，最低算 0.3 倍，`@0fps`＝不知道、照 144 算）。`*`＝放慢中：`hitch=` 的 `r` 到門檻就開始、回到門檻的七成以下才解除。
  放慢一律是每秒 0.5%，不扣 `own`（`own` 只從擋回升的 2.5／2.0 裡扣）。擋回升與試驗判定的門檻（2.5、2.0、2.0）不依幀率換算。
  碼率在 15 Mbps 以下時，`r` 要到沒換算的 1.25 才放慢（`*` 照樣印、`block=` 不印 `slow-hitch`）：低幀率的線路每秒 0.6～1.9 次是常態，
  換算後的門檻在低碼率會讓一刀之後的回升拖上好幾分鐘。
- `ceil=<上界>/<開始放慢>/<p>%/<次數>/<安靜期>s`：`上界`＝這一場出過事的碼率（kbps，0＝還沒出過事，後面四個數字這時沒有意義）。
  「出事」＝外地規則下任何一刀網路類的降碼（frame-drop、fec-failed、loss-ge-2、owd-queue、rate-shortfall、rtt-severe；decode-overload、latch、
  quality-trim、loss-feel／rtt-feel 不算），或 client 回報一次掉三張以上（同一刻的 `[VIPLE-FEC] VR outage`）。有排隊證據的刀直接記成當時的碼率，
  沒有排隊證據的只往上記。`開始放慢`＝上界的七成（最低 15000）：碼率到這裡之後每秒只能加 `p`%——出事後 `安靜期`（60 秒）內 0.5%，
  之後每過一個安靜期加倍、最多 2%。同一點附近（0.8～1.25 倍）再出事，安靜期加倍（最多 240 秒）。`次數`＝這一場出過幾次事（5 秒內的連刀算一次；
  連刀的後續刀用這一次出事開始時的碼率來記——它自己看到的是第一刀降過的碼率）。
  斷訊後的拉回（`outage-restore`）也不超過 `開始放慢`。為體感試的那一刀撤銷（`ramp reason=loss-feel-revert`／`rtt-feel-revert`）時，
  中間又被別的刀降過（要回去的值超過現在的 1.3 倍）的話，一步同樣不超過 `開始放慢`。換路（Tailscale 中繼 → 直連）時歸零。
  回升的一步（`ramp reason=ramp-clean`）也不跨過 `開始放慢` 與 `slow-guard` 的起點（`proven`，最低 15000）：被擋或放慢一陣子之後的第一步是
  一整秒的量（+20～25%），這一步最多到那個碼率（log 上是 `to=` 剛好等於 `開始放慢` 或 `proven` 的一行），下一步起才是限速後的速度。
- `block=slow-feel|slow-hitch|slow-ceil|slow-guard|slow-low`：沒有被擋（原本會印 `none`），但回升被放慢。`slow-feel`＝為體感降過、接近那個碼率（每秒 0.5%，
  2.0.436 就有這條規則、當時印 `none`）；`slow-hitch`＝`hitchSlow` 放慢中（0.5%）；`slow-ceil`＝在上界的七成以上（`ceil=` 的 `p`%）；
  `slow-guard`＝探頂結束之後（出過事、或為體感降過一刀）超過 `lossFloor=` 的 `proven`（沒有就用 `wan=` 的塞車點），每秒最多 2%。
  `slow-low`＝外地 15 Mbps 以下同一個低碼率塞車點在新事件塞過兩次以上、碼率回到點的 0.90～1.05 倍時，塞車後 30 秒內每秒最多加 0.1%、之後每秒最多加 0.4%（回升的一步也不跨過點的 0.90 倍；超過 1.05 倍照原本規則）。
  後兩個在 15 Mbps 以下不作用（`slow-low` 剛好只在 15 Mbps 以下作用）。解析 `block=(\S+)` 的工具不受影響；把 `none` 當成「正在全速回升」的要改成也看 `slow-`。
- 判讀：`ramp reason=ramp-clean` 連續幾行每行 +6～12%、而 `ceil=` 不是 0＝碼率還在 `開始放慢` 以下（降碼後回到七成的那一段），到了就會變成每行
  +0.5%。同一個上界附近 `次數` 一直加、`安靜期` 到 240＝這條線路在那個碼率就是會出事，碼率會停在它的七成到九成。乾淨的外地線路（`ceil=0`、
  `hitch=0.0`）開場 20 → 75 Mbps 仍是 6～7 秒；只出過一次事的乾淨線路約 70 秒回到出事的碼率（單元測試固定在 45～90 秒）。
  線路模型對 2.0.436 的比較在本機 `temp/agents/1205/pkg/INT437/sim/compare.txt`。

### 2026-12-05 新增：§VR-GAME-CRASH（遊戲在 host 上自己當掉時讓使用者知道）
- host `[steam-watchdog <appid>] game exited (VR scene process <pid> ended, exit code 0x<碼> = <說明>: the game crashed; …); ending stream`：
  §VR-EXIT-FAST 那一行多了結束碼（讀得到時）。結束碼是沒被接住的例外（0xC000xxxx、C++／.NET 例外、中斷點）才加
  `the game crashed`；0、小數字、被 TerminateProcess 結束（1、0xFFFFFFFF）、0xC000013A 都不算。判斷在 `Sunshine/src/vr/vr_game_exit.h`。
- host `[VIPLE-VR-GAME-CRASH] the game crashed (exit code 0x<碼>) - telling the client why the stream is ending`（Warning）：
  編排器記下這一場是遊戲當掉，之後送給 client 的 `[VIPLE-VR-SESSION] STATE state=0 … code=23`（`VIPLE_VR_STATE_CODE_GAME_CRASHED`）帶著它；
  串流照舊正常結束（0x80030023）。只有 PCVR、而且追得到場景行程時才有。
- client `[VIPLE-VR-GAME-CRASH] the game crashed on the host - the stream is ending`（Warning）：收到上面的 STATE，顯示
  「The game crashed on <host>, so the stream ended. …」；CLI／頭盔的子行程把它印成 `Stream error: …` 並以 1 結束，啟動器顯示這一句。
  舊 client 不認得 code 23，只會多一行 `server state=0 progress=0 code=23`。
- 查遊戲為什麼當掉：Steam 的 `logs/gameprocess_log.txt`（`no longer tracking PID <pid>, exit code <十進位>`）、遊戲自己的 log 與傾印
  （Unity：`%USERPROFILE%/AppData/LocalLow/<公司>/<遊戲>/Player.log`，有 Sentry 的在同一層 `SentryNative/reports/*.dmp`）。

### 2026-12-06 新增（2.0.438）：§FEC-STATUS-FAST、§FLAT-SPEC-LOSS、外地 FEC 退回規則、外地聲音碼率、刪掉 `vr_abr_experimental`
- client `[VIPLE-FEC-FAST] on (remote VR session): FEC status of a frame that cannot be rebuilt is sent at once, at least N ms apart, up to K per M ms`
  （`ControlStream.c`，common-c 兩份相同）：§FEC-STATUS-FAST，開場一行。只有外地（`STREAM_CFG_REMOTE`）的 VR 場次才有：收不齊的幀，
  FEC 狀態一排進佇列就由 VrSend 執行緒送出，不等 lossStats 每 100 ms 的那一批。限速＝兩次至少隔 N ms、每 M ms 最多 K 份（規則在
  `StreamGuards.h` 的 `sgFecFast*`），額度用完就留給原本那一批。區網與平面場次不可出現這個 tag。
- client `[VIPLE-FEC-FAST] first early send: N status(es) from frame F`：這一場第一次提早送（只印一次）。
- client `[VIPLE-FEC-FAST] (final) early sends=N statuses=M`：場次結束的統計；N＝提早送的次數、M＝提早送出的狀態份數。有丟幀的外地場次兩個都不是 0。
- client `[VIPLE-FLAT-REPAIR] early loss report on|off (repair on|off, one link carrying video|two links carrying video)`（`VideoStream.c`）：
  §FLAT-SPEC-LOSS。2D 多連線場次在「補包這一刻關著、實際在送影像的連線不到兩條」時恢復推測式丟幀回報（和沒有多連線的場次相同）；
  條件不成立時 off。換邊才印、每秒最多一行，最後一行一定是當下的狀態。VR 場次不可出現 `on`。之後若出現
  `Leaving speculative RFI mode due to incorrect loss prediction`＝判錯一次、停用 60 秒，屬於既有的保護。
- host `[VIPLE-FEC] VR WAN: the extra parity is not what saves frames here, FEC: A% -> B% (hold N s, takeBackMisses=M)`（`stream.cpp`，
  規則在 `vr_abr_fast.h` 的 `wan_fec_t`）：§VR-FEC-WAN 外地規則的回降。2.0.438 起行尾多 `takeBackMisses=`：塞車那次升高的 FEC 要等
  最後一張救不回的幀過 1.5 秒才退回；退回後 10 秒內又升＝退錯，M 加 1（一次退回只算一次），之後 2 分鐘內不再照這條退。
  判讀：`VR unrecoverable frame, FEC: 30% -> 40%` 之後 1.5 秒內不該出現這一行；M 一直加＝這條線路的 FEC 升高是有用的。
- host `[VIPLE-AUD-RATE] remote link: Opus 512 -> 256 kbps`（`audio.cpp`，規則在 `audio_remote_rate.h`）：對方位址是公網或 VPN
  （100.64.0.0/10）、而且這一場是高品質立體聲時，聲音編碼改用 256 kbps；場次開始時決定、整場不變，接著的
  `Opus initialized: … 256 kbps` 要對得上。區網場次、一般品質、環繞聲不印。只看位址：在家裡走 VPN 位址或全球 IPv6 位址連線也算外地。
  RTSP ANNOUNCE 從影像碼率扣聲音頻寬時用同一個判斷（`stream::peer_address_is_far`），外地高品質立體聲扣 256 而不是 512 kbps。
- host `[VIPLE-VR-ABR-FAST] 10s:` 拿掉 `persist=`、`outageSkips=`、`outageHold=` 三欄（`[VIPLE-VR-MTP10]` 的 `outageSkips=` 是 client 另一個欄位，不變）；
  `persistent cuts judged ineffective`、`experimental rules are ON`、`path upgraded … fast ramp for 30 s` 三種行不再出現。
  換路改印 `[VIPLE-VR-ABR-FAST] path upgraded (relay -> direct): WAN congestion point cleared, probing up again from N kbps`（外地規則）
  或 `path upgraded (relay -> direct) at N kbps (LAN bitrate rules: nothing to clear)`（區網規則）。
- host 啟動時 `config: 'vr_abr_experimental' was removed and is ignored; the VR bitrate rules it enabled no longer exist`（Warning）：
  設定檔還留著這個鍵、而且設成開才印一次；設成關或沒有這個鍵都不印，也不會落到「不認得的選項」。
- `vr_av1_recovery` 可用的值：`idr_wait`、`idr_feed`、`idr_hold`、`rfi_hold`（§VR-AV1-RFI，2.1.188 起）、`wave`。預設是 `rfi_hold`（2.1.232 起；之前是 `idr_hold`），值寫錯時也退回它：`[VIPLE-VR-SESSION] av1 policy=` 在沒有設定這個鍵時印 `rfi_hold`。

### 2026-12-06 補幀兩條 swapchain（§VR-SYNTH-RING，client）
半速＋補幀時影像改畫進兩條輪流的 swapchain（每張串流影像一條，真的與補出的兩半在同一條；沿用 §VR-BUFFER 的輪流，但不走緩衝的挑選，
顯示的照舊是最新的一張）。規則與時序模型在 `xrsynthguard.h`（`SubmitLog` 上方）與 `tests/xr_synth_auto/swap_reuse_test.cpp`。
2026-12-24 起補幀會話和全速共用四條普通高度 swapchain（§VR-SYNTH-SHARED，規則在 `xrswapring.h`）：每張串流影像真的寫一條、
補出的寫下一條，四條輪流，全速↔半速不重建；下面 `slot` 變成 0～3，`ring=4`。
- `[VIPLE-XR] video swapchain gen=N WxH … images=N slot=S`：行尾多 `slot=`（-1＝沒有輪流；共用四條時是 0～3，開場各印一次；每個都是普通高度，沒有兩倍高）。
- `[VIPLE-VR-SYNTH] layout: frame synthesis on/off (N video swapchain(s) retired; next frame builds …; …)`：共用四條可原地切換時 retired=0、next frame builds the shared four-swapchain ring in place；只有尺寸不同（例如注視點圖層）才走原本全部退休重建的字樣。
- `[VIPLE-XR] 10s video … reuseGap=a,b,c,d ring=N reuseReal=a,b,c`（行尾再新增，前面的欄位不動；共用四條的會話全速與補幀兩個視窗都印 `swapSwitch=A switchMissed=B`）：
  `ring`＝補幀輪流用幾條 swapchain（共用四條時 4；非共用 1＝2.0.438 以前的單一條）；`reuseReal`＝改寫的那一塊**真的被 xrEndFrame 送出過**、離最後一次送出
  不到 0.5／0.75／1 個顯示週期的次數（frame thread 的送出紀錄，不是 `reuseGap`／`reuseEarly` 那種「可能被送出」的上界；送出紀錄在
  xrEndFrame 返回之後才寫，中間幾微秒的改寫會漏記，只會少算）；`swapSwitch`＝這 10 秒內全速↔半速補幀的切換次數、`switchMissed`＝切換視窗內（切換後到下一張真的成功發布前）丟掉的影格數（原地共用時應該是 0）。
- `[VIPLE-XR] 10s video … | timeline even=A/B stuck=N back=N jump=N shown=a,b,c,d,e,f ahead=N adj=上/下 extra=N mvWait=等到/等過 max=<µs>us mvReuse=N`
  （§VR-SYNTH-TIMELINE，2026-12-26，只有補幀的視窗）：每一格照「這一格該是哪個時刻的內容」挑影像之後，實際顯示得均不均勻。
  `even`＝內容剛好往前一格的次數／顯示格數；`stuck`＝同一個時刻又顯示一次、`jump`＝一次跳超過一格、`back`＝往回；`shown`＝顯示的是真的、
  推 1／2／3／4／5 格的各幾次（依序 a 真的、b～f 推 1～5 格）；`ahead`＝目前讓內容晚顯示幾格（可以是負的）、`adj`＝這一場往上／往下調了幾次（同側連續 2 張就調，這個次數會比以前多，不是異常）；`extra`＝下一張還沒到、用同一張再多推
  一格的次數；`mvWait`＝主機的向量比影像晚到、等了幾次（等到幾次）；`mvReuse`＝等不到、沿用前一張向量的次數。
  判讀：線路順的時候 `even` 應在 97% 以上；到達不均的外地線路 90% 上下。`stuck` 多而 `mvWait` 等不到＝向量沒來或晚太多；
  `shown` 幾乎都是同一欄＝時間軸沒跟上（不正常）。
- `[VIPLE-VR-MTP10] … synthGuard=N guardStale=T/U`（手動補幀）、`… synthAuto=… raceFix=N guardStale=T/U`（自動）：§VR-SYNTH-RACE 錯配時
  T＝等 150 µs 快照沒跟上這次 release 的次數、U＝跟上了卻是別的世代或沒有姿態的那張、用不了的次數。兩種都是「那一格 runtime 顯示新內容、
  姿態與注視點位置卻是舊的」；T 含少數其實是同一張第二次 release 的無害情況（上界）。
- `[VIPLE-VR-REUSE-EV] t=<steady µs> kind=real|early frame=N slot=S img=I half=top|both sinceSubmit=<µs> us early=<µs> us period=<µs> us (+K not printed)`
  （影像 render thread）：事件行，每秒最多一筆，給之後配戴逐次對時。`real`＝這次改寫算進了 `reuseReal`；`early`＝只算進 `reuseEarly`
  （`sinceSubmit=-1`＝這一張上一次 release 之後沒有被送出過）。`frame`＝要寫進去的那一張串流影像的發布序號；K＝這一秒內沒印出來的次數。
- `[VIPLE-VR-GUARD-EV] t=<steady µs> kind=timeout|unusable shownSeq=N newSeq=M lower=0|1 slot=S (+K not printed)`（XR frame thread）：
  同上，`guardStale` 的逐次事件。`t` 和 `[VIPLE-VR-REUSE-EV]`、`--dump-bitstream` 的顯示紀錄是同一個 steady 時鐘。
- 判讀（半速＋補幀場次，穩定段）：`ring=4`（共用四條；舊版兩條時是 `ring=2`）；兩張擠在一起的情況落在不同條，`reuseEarly`、`reuseGap` 前三級、`reuseReal` 應該接近 0；
  `reuseSkip` 只剩三張擠在一起的那幾次（12-06 配戴是每 10 秒 51～84）；`synthGuard` 應該接近 0（競態本身不再發生；只剩三張擠在一起時），`mismatch` 只剩同一張第二次 release 的無害情況
（12-06 那一場 `mismatch`−`synthGuard`＝每 10 秒 0～5），
  `guardStale` 應該是 0。`synth drawn` 應該比 12-06 那一場（602～654）多。`swapSwitch` 有切換時應出現、`switchMissed` 應該是 0（不是 0 就看重建失敗或 ensureSwapchain 失敗的那幾行）。

### 2026-12-06 午新增：§VR-ABR-WAN-CEIL2、§VR-ABR-RESTORE-DEFER（外地場：上界擋得住、斷訊後拉得回來）
依據：同日早上外地 56 分鐘 Arizona（2.0.437）。上界記成 17.2 Mbps 後不到 3 分鐘爬到 26.4 Mbps 又出事；20 Mbps 以上 16.7 分鐘出事 5 次、
15 Mbps 以下 9.8 分鐘 0 次；frame-drop 深砍到原本的兩三成之後，`VR link clean again` 在冷卻裡判定、把事件的拉回用掉，37～81 秒才回到 15 Mbps。
§VR-ABR-WAN-CEIL2 只在外地規則（`remote`）的 PCVR 場次有作用。§VR-ABR-RESTORE-DEFER 區網也會作用：區網的飽和降碼一樣設 6 秒冷卻，
冷卻裡的 `clean again` 一樣印下面那行 `not restoring … yet`、冷卻過了再問（12-06 晚更正：原本寫「區網場次的決定與 log 不變」不對，P15 C1 區網就印了這行）。
```
[VIPLE-VR-ABR-FAST] 10s: … block=slow-over … ceil=<上界>/<開始放慢>/<p>%/<次數>/<安靜期>s ceilOver=<q>%/held<kbps>/feel<n> lossFloor=…
[VIPLE-ABR] VR link clean again: not restoring <want> kbps yet (saturated cut <ms> ms of cooldown left, now <target>; asking again after it)
```
- `block=slow-over`（新值）：碼率已在上界（`ceil=` 的第一個數）本身以上，每秒最多 `ceilOver=` 的 `q`%：出事後 max(300 秒, 安靜期兩倍) 內固定 0.1%、
  不隨時間加倍；撐過之後從 0.5% 起、每個安靜期加倍、最多 2%。上界在 15 Mbps 以下時不作用。回升的一步也不跨過上界本身（`to=` 剛好等於上界的一行）。
  上界以上的一步可以小於 50 kbps（`ramp … from=20000 to=20020` 這種一行）。`ceil=` 的 `p`% 意思不變（上界以下、七成以上那一段的試探速度）。
- `ceilOver=<q>%/held<kbps>/feel<n>`（新欄位，接在 `ceil=` 後面；`ceil=` 本身的格式不變）：`q`＝上面那個速度（不管現在在不在上界以上都照算）；
  `held`＝最近 5 分鐘內撐住 60 秒以上（沒有降碼、沒有出事）的碼率，取那 60 秒套用過的最低值、5 分鐘內留最高的（0＝沒有）。上界往下修時不低於它
  （只是少往下修，不會因此往上抬）；`feel`＝為體感降的刀記進上界的次數：一刀 `loss-feel`／`rtt-feel` 判成有效（`feel trial kept` 而且降後真的少了），
  上一刀有效的體感刀在同一個碼率帶（降前的 0.8～1.25 倍）、5 分鐘以內，而且中間碼率爬回去過（這一刀降前至少是上一刀降後的 1.05 倍）＝記一次，
  上界只往下記（沒有上界時記成這一刀降前的碼率）。開場探頂衝過頭連刀往下找（12-05 乾淨線路：38.7 → 31.0 → 24.8）不算；被判錯撤銷的那一刀不拿來湊。
- `not restoring … yet (saturated cut … cooldown left …)`（新的一行）：斷訊後的兩個乾淨視窗落在飽和降碼後 6 秒的冷卻裡（frame-drop 那種深砍會設冷卻）。
  2.0.438 以前印成 `not restoring <want> kbps (stable before outage=…)`，而且這次事件就不再拉；現在只是延後，冷卻過了下一組乾淨視窗再問一次
  （每個事件只印一次這行），拉到時照舊印 `restoring …`／`stepping … (congestion episode)`。拉回值照舊夾在穩定值、上界的七成（`開始放慢`）、
  事件裡有飽和降碼時一次最多翻倍。舊的 `not restoring … (stable before outage=…)` 仍會出現在其他原因（剛為體感降過、已經在上界七成以上、沒有穩定值）。
- 判讀：深砍（`cut reason=frame-drop+delay from=X to=` 兩三成）之後約 6～7 秒應該看到 `restoring`／`stepping`，不是一路 `ramp-clean` 爬一兩分鐘。
  穩定段 `block=slow-over` 時每 10 秒的 `target` 只多約 1%；碼率在上界附近、`次數` 持續增加的線路，上界會停在出事的碼率、碼率停在它的七成到一點零幾倍。
  線路模型（本機，不在 repo）：12-06 S4 形狀的線路斷訊後回到 15 Mbps 平均 18.6 → 14.5 秒，乾淨外地線路仍是 75 Mbps。

### 2026-12-06 晚：§VR-ABR-RESTORE-RAMP、§VR-ABR-RESTORE-STABLE 凍結、§VR-ABR-OUTAGE-ONECUT（斷訊拉回不再錯過、不再越拉越低）
依據：P15 區網無人場次（2.0.441）。C1（40 Mbps 限速 12 秒）延後拉回之後 75 秒沒有再問；B1（每 43 秒斷 3 秒）每次斷訊被砍兩刀，
`clean again` 約 21 秒後才出現、`stable before outage=` 是回升中途的值，斷訊前的碼率一次比一次低（75→64→59→50 Mbps）。
```
[VIPLE-ABR] VR outage-level window right after a cut (lossPct=<p>%, src=<src>): same outage, not cutting again (applied <kbps> kbps)
```
- §VR-ABR-RESTORE-RAMP（行為）：控制器往上加碼（`ramp reason=ramp-clean`）的那一輪也算拉回用的乾淨視窗。以前那一輪一律跳過，區網回升每 0.5 秒加一次，
  延後之後兩個乾淨視窗湊不到。判讀：`not restoring … yet` 之後約 6～7 秒（冷卻結束）應該看到 `restoring`／`stepping`，不是一路 `ramp-clean`；
  斷訊一結束就回升時，`clean again` 應該在斷訊後 1～2 秒出現（B1 是 21 秒）。拉回蓋過控制器那一步回升時，那一行照舊是 `by=aimd reason=outage-restore…`。
- §VR-ABR-RESTORE-STABLE 凍結（行為）：拉回上限用「斷訊事件開始時」的穩定值。`not restoring … (stable before outage=N …)` 的 N 也改成這次判斷實際用的值
  （以前印的是當下滾動的穩定值）。事件開始時還沒有穩定值、或拉回失敗作廢過時照舊用目前的值。
- §VR-ABR-OUTAGE-ONECUT（新的一行）：區網規則下，剛降過碼 1 秒內的斷訊級視窗（≥ 30%）不再由舊 AIMD 砍半——多半是同一次斷訊的缺包晚一步結算
  （B1：斷訊結束時控制器 −25%，0.6 秒後 `src=ping-tick-residual lossPct=500～586%(est)` 又砍半）。持續斷訊時隔 1 秒以上照舊降；控制器自己的降碼不受影響。
  塞車時同一段掉幀的 LOSS 回報（幀數越來越多）仍各觸發控制器一刀，這次沒改。
- 線路模型（本機，不在 repo）：C1 形狀 2.0.442 塞車解除前後都沒有拉回（延後 4 次、拉回 0 次），修正後冷卻一過 ×2 分步拉回；最低碼率 4.7／7.1 → 9.4／19.8 Mbps。
  外地 S4 形狀斷訊後回到 15 Mbps 平均 14.5 → 9.1 秒（較差線路 19.2 → 12.5 秒），出事次數持平到略多（7.8 → 8.9／56 分鐘）。

### 2026-12-06 夜：§VR-ABR-RESTORE-RETRY（分步拉回被砍之後，安靜 15 秒再試一次）
依據：2.0.443 實機 C1（區網 40 Mbps 限速 12 秒）。限速比飽和降碼的 6 秒冷卻長，延後的拉回落在塞車裡：`stepping 11428 -> 22856` 1 秒後被
`owd-trend` 砍到 19427，接著 `not restoring 75000 kbps (a restore step … was followed by a cut)`，這次事件就不再拉；解除後 2 分 20 秒只靠
`ramp-clean` 爬到 27 Mbps（上一版同時點 42 Mbps）。只在區網規則下作用，外地規則（`remote`）的決定與 log 不變。
```
[VIPLE-ABR] VR link clean again: not restoring <want> kbps (a restore step in this congestion episode was followed by a cut); will retry once after 15 s without a cut
[VIPLE-ABR] VR link clean again: retrying the restore toward <want> kbps (no cut for 15 s since the step was cut, now <target>; last try this episode)
```
- 第一行：原本那行加上後綴（只有區網、這個事件還沒再試過時才有；外地或再試之後又被砍＝沒有後綴，和以前一樣這個事件不再拉）。
- 第二行（新）：分步之後最後一次降碼（控制器、外部、上限往下夾都算）之後 15 秒沒有任何降碼，下一組乾淨視窗再試一次，緊接著是照舊的
  `stepping … (congestion episode)`／`restoring …`。再試的目標是第一次分步時的目標（事件開始時的穩定值；分步被砍會讓穩定值作廢，所以另外記住），
  一次仍最多翻倍、仍夾在 cap；每個事件只試一次，再試那一階又被砍就封死到事件結束（封鎖那一行會再印一次、沒有後綴）。
  等待再試期間斷訊事件不會在 30 秒逾時結束，最多留到預計再試的時刻之後 5 秒。
- 判讀（C1 形狀）：`followed by a cut; will retry …` 之後約 15 秒（以最後一刀起算）看到 `retrying the restore`，再 1～3 秒內 `stepping`／`restoring` 回到 75000；
  不該再出現解除後一兩分鐘都在 `ramp-clean` 的情形。限速比再試的時刻還長時，再試那一階會再被砍一次（多一次降碼）。
- 線路模型（本機，不在 repo）：C1 形狀（瓶頸 40／20 Mbps、塞 12 秒×2）2.0.443 解除後 60 秒仍在 22～47 Mbps、沒回到 75；修正後解除後 12 秒回到 75。
  塞 20 秒：解除後 4 秒回到 75。塞 40 秒（再試落在塞車裡）：多一次深砍（最低 9.3 → 4.4 Mbps）、解除後 60 秒 15.6 → 12.0 Mbps。外地 S4 模型輸出與 2.0.443 完全相同。

### 2026-12-06：§VR-GAME-STUCK（host 端，遊戲離開 VR 後行程卡住）

- `[steam-watchdog <appid>] [VIPLE-VR-GAME-STUCK] the game left VR <秒> s ago but its process <pid> is still running (CPU in the last 5 s: <毫秒> ms|unknown); ending stream and closing the game`（warning）：
  遊戲已不是 SteamVR 的場景程式、行程卻還活著。最近 5 秒 CPU 不到 250 ms 時 10 秒收、否則滿 60 秒收；接著照 `/cancel` 的方式關遊戲（`[VIPLE-STEAM-QUIT]` 先請它關、10 秒後強制）。正常結束仍走 `game exited (VR scene process … ended …)` 那一行。

### 2026-12-06：§BCAST-GUARD（host 端，影像送出不被本機出口反壓卡住）

背景：P18 平面多連線場次限速 0.1 Mbps 約 6 秒，PONG 卡住 → 多連線判不可用 → 影像退回阻塞的單一 socket，塞滿 1 MB 送出緩衝後
影像執行緒卡了約 146 秒，碼率控制看不到。規則在 `Sunshine/src/bcast_guard.h`（單元測試 `tests/unit/test_bcast_guard.cpp`）。
```
[VIPLE-BCAST-HOLD] multi-link not usable (no confirmed PING; client PINGs still arriving|not arriving): dropping video frames instead of falling back to the blocking single path (up to 10000|1000 ms)
[VIPLE-BCAST-HOLD] multi-link usable again after <ms> ms, dropped <n> frame(s)[, keyframe requested]
[VIPLE-BCAST-HOLD] multi-link still not usable (client PINGs still arriving|not arriving): falling back to the single path        (warning)
[VIPLE-BCAST-STALL] video send on the single path blocked <max> ms (<n> stall(s) >= 100 ms since the last line; flat|flat multi-link fallback|vr): local egress cannot drain[, reported to bitrate control, frames queued > 300 ms dropped for 1 s]   (warning)
[VIPLE-BCAST-STALL] send unblocked: <n> stall(s) >= 100 ms since the last line, longest <max> ms (flat|flat multi-link fallback|vr)[; <n> frame(s) cut at the send deadline]
[VIPLE-BCAST-STALL] dropping frames queued during the stall (frame <idx> is <ms> ms old, limit 300 ms); keyframe requested
[VIPLE-BCAST-STALL] encoder->broadcast queue overflowed and was flushed <n> time(s) since the last line; keyframe requested for the next frame sent
[VIPLE-BCAST-STALL] recovered: keyframe requested (frame <idx>, <n> request(s) since the last line)
[VIPLE-ABR] local cut: video send blocked <ms> ms (client feedback <age>|never) x0.70 base=<kbps> target=<kbps> kbps level=L<n>
```
client 被強制結束（沒送斷線）時，主機約 2 秒後會印一次 `[VIPLE-BCAST-HOLD] … client PINGs not arriving … falling back to the single path`，接著以 `Ping Timeout` 收場、不印 `CLIENT DISCONNECTED`；這是正常的收場，不代表線路有問題。
- `BCAST-HOLD`：只有平面多連線場次、而且多連線這一場可用過才會出現。不可用的期間每幀直接丟、不走單一路徑：client 的 PING 還在進來（PONG 送不出去或遲到＝本機出口反壓的樣子）最長 10 秒，PING 也沒進來（client→server 全斷、client 換網卡或離開；反壓不會擋收 PING，單一路徑不會因此卡住）只留 1 秒；
  回來的那一幀起照常送，下一個送出的非 IDR 幀要一次關鍵幀。超過寬限才退回單一路徑（`still not usable` 那行，每段只印一次）；
  退回後單一路徑也卡住（下面的 STALL）就重新起算寬限、再丟幀。多連線從沒可用過（LINK_HELLO 之前）照舊走單一路徑，不印。VR 場次不走這條。
- `BCAST-STALL … blocked`：單一路徑一次送出（一批最多 64 包）花了 100 ms 以上。每 5 秒最多一行，中間的次數與最長值併進下一行。
  卡住結束後（沒卡住的幀送完）還有沒印的累計、限頻窗也到了，就印 `send unblocked` 那行收尾（2.0.450 之前要等下一次卡住才印，最後一段卡住的次數與截斷幀數沒有任何一行記到）；
  兩種行共用同一個 5 秒限頻。場次在印出之前就結束（例如 ENet 逾時收場）時，最後的累計仍然不會印。
  2D 場次同時：交給碼率控制（`[VIPLE-ABR] local cut: video send blocked …`，和多連線的 `links cannot send` 共用 2 秒冷卻與「3 秒內暫停回升」；
  正在卡的那一次控制迴圈也看得到，不用等送完）、接下來 1 秒內取出時超過 300 ms 的幀直接丟（`dropping frames queued during the stall`，
  每段只印第一幀；「一段」從卡住起算到最後一次卡住後 1 秒，視窗內再卡住（限速中每幀都卡到期限）算同一段，不重新印——2.0.450 之前每次卡住都重新起算，約每 100 ms 一行；丟了才要關鍵幀——阻塞的送出最後全部送完，卡住本身不要，否則慢速 Wi-Fi 上「送 IDR 卡住→再要 IDR」會循環）。沒有自動碼率的場次不降。VR 只印這一行，不降、不要關鍵幀。
- `queue overflowed`：編碼→廣播佇列（上限 32 幀）滿了整批清掉（上游原本就會清，只是以前不要關鍵幀）。每 5 秒最多一行。
- `recovered: keyframe requested`：上面任何一種丟幀之後、第一個順利送出的非 IDR 幀（本身是 IDR 就不要）。兩次之間至少 1 秒，每 5 秒最多一行。
- 判讀：限速解除後應該在 2 秒內看到 `usable again`／`recovered`，不該再有長達數十秒、沒有任何 `[VIPLE-BCAST-RATE]` 的空檔；
  一般場次（沒有限速）不該出現這些 tag，出現 `queue overflowed` 代表廣播執行緒跟不上編碼器。

### 2026-12-06：§VIDEO-SEND-DEADLINE（host 端，沒有多連線的 2D 場次影像送出有期限）＋§K.5 diag 每場印

背景：§BCAST-GUARD 只讓平面多連線場次不退回阻塞路徑；沒有多連線的 2D 場次（`--quic` 關掉、舊 client、多連線沒協商）影像仍走
阻塞、沒有期限的單一 socket，本機出口被掐住時影像執行緒可以卡上百秒。規則在 `Sunshine/src/send_deadline.h`（單元測試
`tests/unit/test_send_deadline.cpp`）；平台函式 `platf::send_batch_until`／`send_until`。
```
[VIPLE-BCAST-STALL] video send on the single path blocked <max> ms (<n> stall(s) >= 100 ms since the last line; flat|flat multi-link fallback): local egress cannot drain, reported to bitrate control, frames queued > 300 ms dropped for 1 s; <n> frame(s) cut at the send deadline (<ms> ms/frame)   (warning)
[VIPLE-MPQUIC] §K.5 diag: video peer=<ip> port=<port> id=<stream id|-> is_v4=<0|1> is_v6=<0|1> session=FOUND|NULL listener=OK|NULL
[VIPLE-MPQUIC] §K.5 diag: audio peer=<ip> port=<port> id=<stream id|-> is_v4=<0|1> is_v6=<0|1> session=FOUND|NULL listener=OK|NULL
```
- 影像 socket 改非阻塞（Windows 必要；Linux／macOS 用 MSG_DONTWAIT），送出緩衝仍是 1 MB。2D 場次一幀「等送出緩衝」的總時間上限
  max(100 ms, 約 2 個幀週期)（60／120 fps＝100 ms、10 fps＝200 ms）。正常負載下緩衝不會滿、等待是 0；用完就不送這一幀剩下的批次
  （序號照樣往前，client 看到的是丟包），記成卡住（STALL 那行、交給碼率控制、接下來 1 秒丟過舊的幀），並要關鍵幀（`recovered: keyframe requested`）。
  `frame(s) cut` 是上一行之後被截斷的幀數；只有卡頓、沒有截斷時是 0。VR 不限期（照舊等到送得出去），這一段不出現。
- §K.5 diag：原本整個程式共用一份「上次狀態」，第二場以後同狀態就不印。改成每場一份：每場第一次各印一行，之後 FOUND／NULL 轉變才印。
- 判讀：沒有多連線的 2D 場次限速 0.1 Mbps 時，應該每 5 秒一行 STALL（`cut` 大於 0）、`[VIPLE-BCAST-RATE]` 不再有數十秒的空檔；
  限速解除後 2 秒內看到 `recovered`。一般場次不該出現 `cut`。

### 2026-12-06：控制連線在出口被掐住時的收尾（§CTRL-PING-GRACE host、§CTRL-STALE-ENET／§CTRL-LINKS-STALE／§RTT-LINK-MIN client）

背景：2.0.441 平面 AV1 多連線、host 出口限速 0.1 Mbps 約 10 秒。host 的 ENet 5.5 秒逾時就結束場次（多連線在丟幀寬限中不算活著）；
client 的 ENet 被 host 出口佇列裡遲到的舊 ACK 撐著（每個 ACK 都讓 10 秒逾時重新起算），55～80 秒才發現；
限速解除後 ENet 的平滑 RTT 被舊 ACK 拖在好幾秒，凍結 watchdog 門檻被拉到 8 秒。規則在 `Sunshine/src/bcast_guard.h`（`ctrl_loss_grace_t`）
與 common-c 的 `StreamGuards.h`（Q／A 兩份相同），單元測試 `tests/unit/test_bcast_guard.cpp`、`tests/stream_guards/test_guards.c`。
```
host:
[VIPLE-CTRL-GRACE] ENet disconnected; links not usable but client PINGs still arriving (local egress choked?) - keeping the session up to 20000 ms for the control connection to come back
[VIPLE-CTRL-GRACE] control ping timeout; links not usable but client PINGs still arriving - keeping the session up to 20000 ms
[VIPLE-CTRL-GRACE] ending the session after <ms> ms: control connection did not come back within the limit|client PINGs stopped
client:
[VIPLE-CTRL-STALE] control connection looks stale: no link has answered for <ms> ms and the ENet RTT is <ms> ms (late ACKs only) - reconnecting the control connection now
[VIPLE-MPQUIC] §Q-ENET-GRACE: ENet disconnected|timeout|control stream connection failed (<err>) while QUIC transport alive|multi-link alive (PONG or video in the last second) — suppressing connectionTerminated…
[VIPLE-MPQUIC] §M01-C: no other transport alive (QUIC up|down, links quiet <ms> ms) while ENet down — terminating (ENet down <ms> ms, attempts=<n> rejects=<n>)
```
- `CTRL-GRACE`（host）：控制連線斷線或 ping 逾時時，多連線不可用、但 client 的 PING 1 秒內還有進來，就保留場次、每次延 1 秒，
  從第一次算起最長 20 秒；PING 停了或到上限就照原本收尾（`ending the session …` 那行）。多連線還活著仍是原本的 `[VIPLE-VR-LINK] … keeping the session`（不設上限）。
  控制連線收到任何封包或 client 重連成功時歸零。
- `CTRL-STALE`（client）：多連線場次、沒有 QUIC，每一條連線 12 秒以上沒有 PONG、ENet 的平滑 RTT 又在 5 秒以上，就主動重連控制連線
  （兩次之間至少 15 秒）。host 還在就接回來；不在的話重連迴圈收尾。
- §CTRL-LINKS-STALE（client，沒有新 log）：多連線「還活著」原本加計最近 1 秒的影像封包；每一條連線都 15 秒以上沒有 PONG 時影像不再算數
  （多半是 host 出口佇列裡的舊封包），重連迴圈因此會在 PONG 停了約 17 秒時結束場次、顯示控制連線中斷。
- §Q-ENET-GRACE 那幾行原本一律寫 `QUIC transport alive`；平面多連線（沒有 QUIC）改寫成 `multi-link alive …`。重連迴圈的收尾行原本是
  `QUIC transport dead while ENet down — terminating`，改成上面的 `no other transport alive …`。
- §RTT-LINK-MIN（client，沒有新 log）：IDR 重試與 `§FRZ-WD-RTT` 用的 RTT 改取「ENet 與多連線已確認的 PONG RTT」較小者，來源標籤是 `link`；
  限速解除後 `§FRZ-WD-RTT` 應在 PONG 恢復後馬上回到 2000 ms，不再停在 8000 ms 幾十秒。

### 2026-12-06：§CTRL-LAG-ENET（client，控制連線被 host 丟掉卻沒發現）

- `[VIPLE-CTRL-STALE] control connection lagging: links answer (quiet <ms> ms) but the ENet RTT is <ms> ms (last ACK <ms> ms ago) for <ms> ms - the host has likely dropped it; reconnecting the control connection now`
  （2.0.445 之後；之前是 `… but the ENet RTT has been <ms> ms for <ms> ms …`，沒有 `last ACK`。`last ACK` 是 -1＝這條 ENet 連線還沒收過 ACK）：
  多連線場次、沒有 QUIC，連線的 PONG 都在 2 秒內、ENet 的 RTT 卻在 5 秒以上連續 8 秒＝host 已經丟掉這條控制連線（host 端會印 `control ping timeout suppressed - a link is still alive`），client 的 ENet 只被遲到的舊 ACK 撐著。主動重連，host 的 §CTRL-TAKEOVER 讓新連線接手；和 §CTRL-STALE-ENET 共用「兩次之間至少 15 秒」。2.0.442 實機 B6s：沒有這條時控制連線 37 秒不通。
- §CTRL-LAG-ACK（2.0.445 之後，同一行）：「ENet 3 秒以上沒收到 ACK」也算膨脹（`SG_CTRL_LAG_ACK_QUIET_MS`）。ENet 的 RTT 只在收到 ACK 時更新：2.0.445 實機 drop1／drop2
  限速解除後 PONG 馬上回來，ENet 卻約 10 秒一個 ACK 都沒有，RTT 凍在 3672／2149 ms（`[VIPLE-2D-PERF] … rtt 3672.00/3672.00`），遲到的舊 ACK 才把它推過 5 秒，
  8 秒計時從那時起算，解除後 21～24 秒才重連。判讀：限速解除後約 9 秒應看到這一行、`last ACK` 數千 ms、RTT 可能還不到 5000。
  **2.0.446 實機這條從沒觸發**：`lastReceiveTime` 也被 host 出口佇列裡遲到的舊封包一直刷新（F.err 印 `last ACK 31 ms ago`、`0 ms ago`），控制連線仍 19～23 秒才重連。
  主要改由下面的 §CTRL-HOST-GONE 處理；這兩條保留給舊 host（不帶旗標）。

### 2026-12-06：§CTRL-HOST-GONE（host＋client，host 在 PONG 明講控制連線已經不在）

- wire：多連線的 PONG（`VIPLE_VR_LINK_T_PONG`）可在 12 B 標頭後附 4 B 本體 `VIPLE_VR_LINK_PONG {u8 flags; u8 reserved[3]}`（共 16 B），
  `flags` bit0＝`VIPLE_VR_LINK_PONG_F_CTRL_GONE`。host 只在旗標成立時附本體，平常照舊 12 B（位元組零差異）。舊 client 的 PONG 處理只讀前 12 B，
  且 < 64 B 的資料報一律當連線控制，多的 4 B 無害；舊 host 從不附，新 client 看不到旗標就照舊（只剩 §CTRL-STALE-ENET／§CTRL-LAG-ENET）。不需要協商位元。
- host：`[VIPLE-CTRL-GONE] control connection is gone on this side - PONGs now ask the client to reconnect it`——這個場次的 ENet peer 已被清掉
  （`CLIENT DISCONNECTED` 後 §VR-LINK-GRACE／§CTRL-PING-GRACE／§Q-SERVER-GRACE 保留場次），或 ping 逾時被連線／PING 撐著（`control ping timeout suppressed …`）。
  `[VIPLE-CTRL-GONE] control connection is back - PONGs no longer carry the flag`：`CLIENT CONNECTED` 或控制連線又收到東西。
- client：`[VIPLE-CTRL-GONE] link <id>: host says the control connection is gone on its side (PONG rtt <ms> ms)`（每條連線、每次重連後第一次看到旗標印一次）；
  `[VIPLE-CTRL-GONE] host says the control connection is gone on its side (for <ms> ms; ENet RTT <ms> ms) - reconnecting the control connection now`：
  任一條連線從第一個「往返 < 1 秒、帶旗標」的 PONG 起連續 1 秒都帶旗標（最近 750 ms 內還收到）就重連（每 250 ms 看一次，兩次之間至少 5 秒；
  觸發時也把 §CTRL-STALE-ENET／§CTRL-LAG-ENET 的 15 秒計時重設）。往返 ≥ 1 秒的 PONG（還在出口佇列裡的舊 PONG）不開始也不打斷——阻塞還沒解除時不動，
  免得重連在阻塞中失敗、退避把恢復拖更久。控制連線重連成功時，重連之前送出的 PING 換回來的 PONG 不再算數（PONG 帶回 client 的送出時刻）。
- 判讀（0.1 Mbps×3 驗法）：限速解除後 host 的佇列清完（約 1～2 秒）再過約 1 秒應看到 client 的 `reconnecting the control connection now`，
  接著 `§Q-ENET-RECONNECT: ENet reconnected!` 與 host 的 `CLIENT CONNECTED`、`control connection is back`；離線模型（tests/stream_guards）是解除後 2.8 秒。

### 2026-12-06：§VR-ABR-STARTUP-HELD、§VR-ABR-CUT-REASON（host）

- §VR-ABR-STARTUP-HELD：區網規則、還沒有穩定值（開場不到 10 秒）的斷訊，若這一場沒有延遲型塞車、事件裡沒有飽和降碼、斷訊前那個碼率在事件開始前連續撐住 3 秒
  而且那之後沒有拉回失敗過，就一步拉回它（以前只拉回一半，一刀 ×0.75 時一半比現在還低＝不拉，2.0.444 B1 靠回升爬了 73 秒）。log：`restoring A -> N kbps (pre-outage bitrate) - no stable value yet, held before the outage`、
  `[VIPLE-VR-ABR-FAST] ramp reason=outage-restore-held … by=aimd`。拉回後 5 秒內又降碼＝與拉回一半同一個封鎖，這一場不再用沒有穩定值的拉回。外地規則沒有穩定值仍不拉。
- §VR-ABR-CUT-REASON：`[VIPLE-VR-ABR-FAST] cut … by=aimd` 的 `reason=` 改成這一步真正的原因（見上面那一行的說明）。2.0.444 C1b 的 `cut reason=ramp-clean from=75000 to=37500 … by=aimd … lossPct=78.12`
  之後會印 `cut reason=aimd-outage-loss …`。

### 2026-12-06：§AUDIO-HOLD／§AUDIO-NOWAIT／§AUDIO-TX-GUARD（host 端，出口限速解除後音訊長時間沒聲音）

背景：平面多連線、本機出口限速 0.1 Mbps 約 10 秒。(1) 限速期間多連線判不可用時，音訊退回**阻塞**的單一 socket，音訊執行緒卡在一次送出裡
40 秒以上（v443：同窗 `audio=0/0`、影像照送）；(2) 多連線的音訊 socket 在限速解除後連續失敗約 30 秒（p18b：`audio=0/3020`、同連線影像 `err=0`），
限速時排進去的舊封包 35 秒後才放出，原本不記錯誤碼、不自救。規則在 `Sunshine/src/audio_tx_guard.h`（單元測試 `tests/unit/test_audio_tx_guard.cpp`）；
寬限期沿用 `bcast_guard.h` 的 `links_hold_t`（音訊自己一份狀態）。
```
[VIPLE-AUDIO-HOLD] multi-link not usable (client PINGs still arriving|not arriving): audio goes only to links with a recent PING instead of the single path (up to 10000|1000 ms)
[VIPLE-AUDIO-HOLD] multi-link usable again after <ms> ms, <n> audio packet(s) were sent only to links with a recent PING
[VIPLE-AUDIO-HOLD] multi-link still not usable (client PINGs still arriving|not arriving): audio falls back to the single path        (warning)
[VIPLE-AUDIO-TX] link <id> audio send failing: ec=<code> (<message>)        (warning)
[VIPLE-AUDIO-TX] link <id> audio send still failing for <ms> ms: <n> packet(s) (wouldBlock=<n>) last ec=<code> (<message>), socket rebuilds=<n>        (warning)
[VIPLE-AUDIO-TX] link <id> audio send failing for <ms> ms while video on this link is still going out: rebuilding the audio socket (same port, attempt <n>)
[VIPLE-AUDIO-TX] link <id> audio socket rebuilt on <addr>:<port> rebuildMs=<ms>
[VIPLE-AUDIO-TX] link <id> audio socket rebuild failed on <addr>:<port>: <message> (audio on this link stays down until the next attempt)        (warning)
[VIPLE-AUDIO-TX] link <id> audio sending again after <ms> ms: <n> packet(s) dropped (wouldBlock=<n>), socket rebuilds=<n>
```
- `AUDIO-HOLD`：只有平面多連線場次、而且多連線這一場可用過才會出現（判斷同 `BCAST-HOLD`，兩者各自計時，通常前後幾毫秒一起出現）。寬限期內音訊不走單一路徑，
  改送「最近 1 秒收過 client PING」的連線（非阻塞，一條都沒有就不送）；`<n>` 是這段期間這樣處理的音訊資料封包數（不含 FEC）。VR 場次不變。
- §AUDIO-NOWAIT（沒有新 log）：單一路徑的音訊 socket 改非阻塞、送出緩衝 64 KB；送不出去就丟，失敗照原本的 `WSASendMsg() failed: 10035`／`sendmsg() failed: 11`
  （每個錯誤碼每秒最多一行）。一般（非多連線）場次在本機出口反壓時由「音訊延遲越積越多」變成「丟音訊封包」。
- `AUDIO-TX`：多連線每條連線各自追蹤。第一次失敗印錯誤碼（10035／11＝送出緩衝滿），持續失敗每 5 秒一行，恢復時一行。
  連續失敗 ≥1 秒、而且這段期間同一條連線的影像有送出去，就在接收執行緒上只重建這條連線的音訊 socket（同位址同埠，client 不必重新 HELLO；
  影像 socket 與接收鏈不動）；沒用就 5、10、20、30 秒退避，送成功一次就歸零。多連線音訊 socket 的送出緩衝同時由 256 KB 降為 64 KB。
  `AUDIO-TX` 與 64 KB **VR 場次也適用**（hub 共用）：正常負載下不會塞滿 64 KB（立體聲約 0.5 秒），只在出口反壓時由「排隊數秒」改成「丟」；
  重建只在連續失敗 ≥1 秒且同連線影像有送出時發生。macOS 的 `sendmsg() failed` 同時改成同樣的每秒限頻（以前送不出去時每包一行）。
- 10 秒統計行的 `audio=x/y` 不變（送出成功／失敗）。驗法：限速解除後下一個完整行的失敗數 < 5%，不應再出現 `audio=0/0` 而影像 `tx>0` 的窗。

### 2026-12-06：§DEC-HEVC-GATE／§DEC-CAPS／§DEC-VERBOSE-RETEST（Windows client，驅動沒有 HEVC 解碼 profile）

背景：外部 log（AMD 780M）的驅動完全不列 HEVC 解碼 profile，`CheckVideoDecoderFormat` 回 `0x80070057`（E_INVALIDARG），原本只警告就放行，
每次啟動與開場都白跑 D3D11VA→DXVA2→Vulkan 整串（每次 340～570 ms），最後才落到 H.264。純函式在 `moonlight-qt/app/streaming/video/ffmpeg-renderers/dxdecoderprofiles.h`
（單元測試 `moonlight-qt/tests/dec_profiles/`）。
```
[VIPLE-DEC-CAPS] D3D11 adapter <描述> VendorId=0x<4> DeviceId=0x<4> SubSysId=0x<8> Revision=0x<2> driver=<a.b.c.d|unknown> decoderProfiles=[(list failed) ]<n> hevc=<0|1>
[VIPLE-DEC-CAPS] D3D11 profiles: <名稱或 {GUID}>, …        （每行最多 10 個）
[VIPLE-DEC-CAPS] HEVC Main|HEVC Main10|HEVC RExt 444 8-bit|HEVC RExt 444 10-bit: driver lists <n> decoder profiles and none is HEVC (CheckVideoDecoderFormat hr=0x80070057) - HEVC hardware decoding is not available on this GPU, skipping it        (warning)
[VIPLE-DEC-CAPS] DXVA2 decoderProfiles=<n> hevc=<0|1>
[VIPLE-DEC-CAPS] DXVA2 profiles: <名稱或 {GUID}>, …
[VIPLE-DEC-CAPS] DXVA2: cannot list decoder profiles: hr=0x<hr>        (warning)
[VIPLE-DEC-CAPS] DXVA2: driver lists <n> decoder profiles and none is HEVC - skipping DXVA2 for format 0x<fmt>        (warning)
[VIPLE-DEC-CAPS] host serverCodecModeSupport=0x<mask> (h264=<0|1> hevc=<0|1> hevcMain10=<0|1> av1=<0|1> av1Main10=<0|1> yuv444=<0|1>) gpu="<host GPU>"
[VIPLE-DEC-CAPS] hwaccel test decode failed (decoder=<name> deviceType=<n> format=0x<fmt>): re-running it once with FFmpeg verbose logging
[VIPLE-DEC-CAPS] verbose re-run of the hwaccel test decode succeeded (still treated as a failure for this attempt)|failed again
```
- `D3D11 adapter`／`D3D11 profiles`：每張顯示卡（依 LUID）每個行程只印一次，在第一次檢查解碼支援時（啟動的解碼能力探測）。名稱是 SDK 的 profile 名稱去掉前綴
  （`HEVC_VLD_Main`、`AV1_VLD_Profile0`、`H264_VLD_NoFGT`…），表裡沒有的印 GUID（廠商自訂 profile 常見，不代表異常）。`driver` 是 UMD 版本；`SubSysId` 看得出 OEM。
- §DEC-HEVC-GATE：HEVC 的 `CheckVideoDecoderFormat` 回 E_INVALIDARG、而且驅動列得出 profile 清單、清單裡**沒有任何一種** HEVC profile 時才擋（FFmpeg 的 dxva hwaccel
  找 decoder GUID 用的是同一份清單，必定失敗）。擋下之後 D3D11VA 回報 NoHardwareSupport，整串 hwaccel（DXVA2、Vulkan）一起跳過，HEVC 探測結果是 SOFTWARE。
  `supported=FALSE`、其他錯誤碼、清單列不出來、或清單裡還有別的 HEVC profile，都照舊印原本的 `proceeding anyway` 警告交給測試幀。DXVA2 同理（只看清單）。
- `host serverCodecModeSupport`：開場一行，host 宣告的編碼能力（`SCM_*` 位元）。自動選碼沒試 AV1（`av1=0`）＝host 沒宣告 AV1 編碼。
- §DEC-VERBOSE-RETEST：Windows 上硬體解碼的測試幀失敗（ENOMEM 除外）時，**整個行程只有第一次**以 `AV_LOG_VERBOSE` 再跑一次同樣的測試，兩行之間會夾 FFmpeg 的 verbose 訊息
  （例如 `Decoder GUIDs reported as supported:`、`No decoder device for codec found`、`Failed to create D3D11VA video decoder`）。結果只用來記錄：成功也照舊當這次失敗，
  失敗原因沿用第一次的；跑完恢復原本的 log level。多花一次初始化（約 0.1～0.5 秒）。

### 2026-12-07：§VR-IPC（Linux host＋OpenXR runtime，Steam 容器裡的遊戲連得到 server）
規格見 `docs/specs/linux_vr_backend_v2.md` §3.6。
- `[VIPLE-VR-IPC] armed @viplestream-vr-<uid> gen=N eye=WxH hz=… layer=off|present|dual layer_capture=0|1 capture=@… regions=111`（host，Info）：
  VR 場次進 ACTIVE，控制 socket 開始聽；`regions` 三位依序是 tracking／stamp／haptic 的 memfd 有沒有建成。`disarmed sessions_sent=… rejected_uid=… version_mismatch=… bad_hello=…` 是場次結束。
  `layer=dual` 只在協商成兩眼各一段位元流（`vr_dual_eye`＋client 支援）時出現。
- `[VIPLE-VR-IPC] runtime|layer|tool pid=… appid=… build=… -> gen=… eye=… layer=… regions=0x7`（host，Info）：遊戲行程握手成功。看到這行＝容器裡的 runtime 連上了。
- `[VIPLE-VR-IPC] control socket not available: bind @… : Address already in use`（host，Warning）：同一個帳號的另一個 server 正在 VR 場次中佔著名稱；這個 server 開的容器遊戲拿不到參數與擷取。
- `[VIPLE-VR-IPC] version mismatch pid=… peer=A server=B`（host，Error）：遊戲行程載入的 runtime／layer 和 server 不是同一個版本，連線被拒（runtime 那邊 `xrCreateInstance` 失敗）。
- `[VIPLE-VR-IPC] rejected a connection from uid=…`、`[VIPLE-VR-LINUX] rejected capture connection from uid=…`（host，Warning）：別的帳號連 abstract socket，被 `SO_PEERCRED` 擋掉。
- `[VIPLE-VR-LINUX] listening path=… abstract=@viplestream-vr-<uid>-cap`（host，Info）：擷取同時聽路徑與 abstract 名稱；`client connected … via=@…` 是從 abstract 名稱（容器裡）連進來的。
  `abstract capture socket @… not available`（Warning）：名稱被同帳號的另一個 server 佔著，只剩路徑式。
- `[VIPLE-XR-IPC] xrCreateInstance: connected @… gen=… eye=… hz=… layer_mode=… layer_capture=… capture=@…`（遊戲行程的 stderr／Proton log）：runtime 拿到 server 給的參數；
  `control @… not available (…); using $XDG_RUNTIME_DIR/viple-vr` 是退回路徑式（server 不在場次或是舊版）。`ERROR: … refusing to run` 是版本不符。
  `[VIPLE-XR-RT] hitch #<n> … gap=<ms> … rel=<ms>`：`rel` 占了整段＝遊戲拿到影像後自己沒畫完。Linux 主機、離遊戲啟動約 34、64、94 秒（30 秒的倍數再加 4～5 秒）、
  停 0.2～1.3 秒，是遊戲放在傳統硬碟上：Proton 每 30 秒存登錄檔，5 秒後 ext4 提交日誌，`wineserver` 等它寫完，整個遊戲跟著等。
  `[VIPLE-XR-RT] layer_capture=0|1 (server layer_mode=… wanted=… dual layer loaded=… layer state=…)`：`xrCreateSession` 決定這一場由誰擷取。
- `[VIPLE-XR-IPC] capture relay: <路徑> -> @…`、`connected a local capture …`（遊戲行程）：一卡一眼場次中，只認得路徑式 `capture.sock` 的雙卡 layer 經 runtime 轉接到 server。

### 2026-12-08：Linux host 的 VR 丟張恢復、頭盔熱點、Steam 啟動流程、一卡一眼逐款驗證與過場畫面（2.0.482～2.0.491）

**§VR-RFI（host，Linux、Windows runtime 路徑與 Windows SteamVR 路徑的 PCVR HEVC 場次）**：丟張後不跑 intra refresh 波，下一張改參考丟張之前那張（NVENC reference frame invalidation）。
```
[VIPLE-VR-RFI] loss recovery: reference invalidation (IDR when the lost range is too long), client irFrames=1
[VIPLE-VR-RFI] loss recovery (Windows runtime path): reference invalidation (IDR when the lost range is too long), client irFrames=1
[VIPLE-VR-RFI] loss recovery (SteamVR path): reference invalidation (IDR when the lost range is too long), client irFrames=1
[VIPLE-VR-LINUX] encoder ready device=<n> <W>x<H> intra=1 refs=7 rfi=1
[VIPLE-VR-DUAL] eye <0|1> encoder ready device=<n> <W>x<H> kbps=<n> intra=1 refs=7 rfi=1
NvEnc: created encoder HEVC <preset> ... refs=<5..7> rfi ...
[VIPLE-VR-RFI] encoder refs=<n> rfi=<0|1> (client numRefFrames=<n>)
[VIPLE-VR-RFI] NvEncInitializeEncoder() rejected refs=<n> (<原因>), retrying with 5   (warning)
[VIPLE-VR-RFI] NvEncInvalidateRefFrames(<i>) failed: <原因>   (warning)
[VIPLE-VR-RFI] cannot invalidate from <first>: rfi=<0|1> refs=<n> last=<last_index> idr=<idr_index> inflight=<0|1>
[VIPLE-VR-RFI] f=<這一張> first lost=<最早丟的> span=<張數> -> references invalidated|not possible, IDR instead (+<n> suppressed)
[VIPLE-VR-RFI] f=<n> [eye <i> ]invalidation failed (<原因>), sending an IDR[ on both eyes]        (warning)
```
- 第一組三行在 `/launch` 協商時印：這一場給 client 的波長是 1（client 的 `[VIPLE-VR-SESSION] negotiated … irFrames=1`、`[VIPLE-VR-LOSSHOLD] on … waveFrames=1`）。
- Windows SteamVR 路徑（D3D11 NVENC）只在 `vr_pcvr=enabled`（不含 stub 桌面擷取測試）、`recovery_intra`、HEVC、NVENC 且探測支援 RFI 時開啟；AMD／Intel 編碼器照舊。
- **AV1（§VR-AV1-RFI，2.1.188 起）**：2.1.232 起是預設。host 的 `vr_av1_recovery` 是 `rfi_hold`、而且 client 宣告 `VIPLE_VR_CLIENT_CAP_HOLD_RFI`（0x1000）時，AV1 的停送場次走同一條路，協商回應多 `holdRfi=1`、`irFrames=1`。
  政策是 `rfi_hold` 的 AV1 場次協商時多印一行 `[VIPLE-VR-RFI] av1 rfi_hold: holdRfi=1 (…)`｜`not used, the client does not announce it or cannot hold frames - IDR recovery`｜`not used, this path or encoder cannot invalidate references - IDR recovery`。
  client 的解碼器自己回報錯誤（LOSS 的 `reason=DECODE_ERROR`）時不做作廢參考，直接 `idr reason=refresh-fallback`。
  **AV1 印 `references invalidated` 不代表省下了 IDR**：NVENC 的 AV1 只留最近約 4 張參考，`span` ≥ 4 時它自己交出 IDR，client 印 `hold end: IDR`；`span` ≤ 3（區網）才是 `hold end: RFI`。
- 參考緩衝：Linux／Windows runtime 路徑固定 7 張；Windows SteamVR 路徑未指定 `numRefFrames` 時，依影像大小在 HEVC level 5.x／6.x 的 DPB 上限減一再夾於 5～7 張（例如 3456×1728、4320×2160、2112×2112 為 7 張，4096×2048 為 5 張），初始化失敗時印 `rejected refs=<n>` 並退回 5 張重試。
- `encoder refs=<n> rfi=<0|1> (client numRefFrames=<n>)`：VR 場次建好獨立 NVENC 編碼器後印出實際 DPB 參考張數、RFI 支援狀態，以及傳入的 `numRefFrames`（協商啟用 RFI 的場次會在 RTSP 覆寫為 0，由編碼器依畫面大小決定，避免頭盔 SDP 的 `maxNumReferenceFrames=1` 把參考緩衝壓成 1 張）。/launch 的 VR 探測（numRefFrames=0）也會印同一行（HEVC 4320×2160 是 refs=7、AV1 是 refs=8），與場次無關；要看場次實際的張數以 `RTSP ANNOUNCE` 之後那一行為準。括號裡是覆寫後的值，client 原本送的看 `[VIPLE-VR-SESSION] rtsp override field=numRefFrames client=…`。AV1 預設不用作廢參考，頭盔上印 refs=1 是正常的（`rfi_hold` 協商成立的場次才是 refs=8）。
- `cannot invalidate from <first>: ...`：獨立 NVENC 編碼器的 `vr_invalidate_from` 前置條件不符時印出當下狀態（`rfi`、`refs`、`last`、`idr`、`inflight`），每個編碼器最多每 10 秒一行。
- `span`＝從最早丟的那張到目前要編的這張隔幾張。參考緩衝 N 張，`span` ≤ N−1 才作廢得了（7 張時 ≤ 6、5 張時 ≤ 4）；更長（回報晚到、連續丟很多）就退回 IDR，後面會接一行
  `[VIPLE-VR-ENC] idr reason=refresh-fallback … (reference invalidation not possible)`。常態應該大多是 `references invalidated`；`not possible` 佔多數＝丟張回報到得太晚
  （看 client 的 `[VIPLE-VR-LOSS] 10s` 的 `lossToRefresh`）。每秒最多一行，其餘計在 `suppressed`。
- 恢復點那一張照舊印 `[VIPLE-VR-ENC] refresh wave f=<n> cnt=1 reason=loss`。client 的 `[VIPLE-VR-LOSS] 10s … recover avg=` 從等 8 張的波（70～170 ms）降到一兩張（12～25 ms）。
- 驗法（不靠頭盔）：模擬頭盔帶 `--vr-inject-loss <秒>` 與 `--dump-bitstream`，把被回報丟掉的那一張從傾印拿掉再解一次，恢復點那一張起要和完整串流逐點相同。

**§FRAME-HOTSPOT-LAN-IDLE（頭盔 client）**：區網場次、串流轉接器熱點本來就開著、host 回報它不會連（`status state=1|2|4`）或判定連不到（`8` 不在範圍內、`FAILED`；2026-12-22 起）時，這一場暫停熱點，結束還原。
```
[VIPLE-VR-HOTSPOT] streaming adapter hotspot paused for this session: the host <reports it will not join it|reports it cannot reach it|could not join it a short while ago> (state <n>) and it shares the headset's only radio with the Wi-Fi link in use[ (another device was connected to it)]; it is switched back on when the session ends; interface down after <ms> ms
[VIPLE-VR-HOTSPOT] the host reports it will not join the hotspot (state <n>) but it is reachable over it - leaving the hotspot on
```
- 第一行在收到回報後約 8 秒出現（等多連線先找走熱點的那一條）；判定連不到要等 host 試完一輪，第一次約在開場後 60 秒，之後退避期內的場次在約 20 秒時照紀錄暫停（`could not join it a short while ago`）；之後 `[VIPLE-WIFI-SCANBLOCK]` 已經列進去的 `wlanap` 不影響。場次結束印既有的還原行。
- 第二行＝這台 host 的位址在熱點上、或這一場有連線走熱點（host 上別的程式把網卡連上來了），不暫停。
- `the host did not join it on 5 GHz either`＝已經照 §HOTSPOT-5G-FALLBACK 改開 5 GHz、還是沒連上才暫停。
- 照紀錄暫停的那 20 秒寬限：host 回報正在連、而且重啟過網卡或看得到熱點（`state=6|10` 帶 `flags` 0x1／0x4）時延到 75 秒。
- 沒有這兩行、熱點又整場開著：看 `[VIPLE-VR-HOTSPOT] status state=` 是不是 1／2／4 或判定連不到（其他是在連或連上了），以及 server 會不會回報（舊 server 不回報＝照舊不碰）。

**§HOTSPOT-5G-FALLBACK（頭盔 client，2026-12-22；自動切換預設關著，見 `kSwitchToHomeChannel`）**：host 回報 `state=8` 且 `flags` 帶 `0x8`（這張網卡用不了 6 GHz 的熱點，例如 Linux 上的 Intel AX210），
而且頭盔的家用 Wi-Fi 在 5 GHz 時，把熱點換到家用 Wi-Fi 的同一個 5 GHz 頻道，再送一次熱點資訊讓 host 重連。每一場最多一次。
```
[VIPLE-VR-HOTSPOT] the host's network card cannot use the 6 GHz hotspot[ (it reported so earlier)] - switching the hotspot to the home Wi-Fi's 5 GHz channel <ch> in the background[; it goes back to 6 GHz when the session ends]
[VIPLE-VR-HOTSPOT] the hotspot is now on 5 GHz channel <ch> (<ms> ms) - telling the host to join it there; it is <paused|switched off> if the host does not join within about 45 s
[VIPLE-VR-HOTSPOT] sent hotspot info ssid=abc*** keylen=<n> band=<2|5|6>GHz channel=<ch，0＝不知道>
[VIPLE-VR-HOTSPOT] the host's network card needs the hotspot on 5 GHz, but the home Wi-Fi is not on 5 GHz (<MHz> MHz, 0 = unknown) - not switching
[VIPLE-VR-HOTSPOT] the host's network card needs the hotspot on 5 GHz and it already is (channel <ch>, 0 = unknown) - not switching, waiting for the host to join it there
[VIPLE-VR-HOTSPOT] the hotspot could not be switched to 5 GHz - it was left as it is
[VIPLE-VR-HOTSPOT] the hotspot did not come up on 5 GHz (<ms> ms) - it stays off for this session[ and is restored when the session ends]
[VIPLE-VR-HOTSPOT] auto: this host's network card can only use the hotspot on 5 GHz (it reported so earlier) - switched on in 5 GHz (the home Wi-Fi's channel), channel <ch>
[VIPLE-VR-HOTSPOT] auto: the hotspot was on for another band - switching it to <5 GHz (the home Wi-Fi's channel)|6 GHz>
```
- 正常順序：`status state=8 flags=0x8` → `switching the hotspot` → `is now on 5 GHz` → `sent hotspot info … band=5GHz` → `status state=6` → `status state=7`，多連線場次之後有
  `[VIPLE-VR-LINK] hot-add link <n> created on 'wlanap'`。
- `; it goes back to 6 GHz when the session ends`＝使用者自己開的熱點，結束印既有的還原行；我們開的留在 5 GHz 給同一台的下一場，換到別台 host 時印 `was on for another band`。
- `it reported so earlier`＝`hotspot-need5` 有這台的紀錄（14 天沒再回報就重試 6 GHz），不必等 host 再試一輪。它不是失敗紀錄；5 GHz 上也連不到才記進 `hotspot-nojoin`。
- `it already is`＝家用 Wi-Fi 在 6 GHz，6 GHz 模式的熱點本來就被放在 5 GHz；`sent hotspot info` 的 `band`／`channel` 是熱點的實際頻率，和 `hotspot.json` 的 `band=6GHz` 不同是正常的。
- 換了之後的 `band=5GHz` 是 client 自己覆寫的；頭盔上 `update-hotspot.sh` 晚幾秒也會把 `hotspot.json` 改成 `band=5GHz`，下一則 6 GHz 的 create 才改回來。

**`[VIPLE-SHELL-SCROLL]`（頭盔 client，§VR-SHELL-SMOOTH，2.1.130）**：介面每捲動一段印一行。
```
[VIPLE-SHELL-SCROLL] <秒> s: frames=<n> late=<n> maxGap=<ms> ms, render max <ms> ms, move max <ms> ms, busy ticks=<n>, redraw every <n> display frame(s)
[VIPLE-SHELL-SCROLL] display frames=<n> (<週期>) repeat=<%> step mean/sd/jerk <px>, longest hold <ms>, hold 1/2/3/4+ = <n>/<n>/<n>/<n>
```
- 捲動期間照顯示的節拍重畫。`late`＝跟上一張隔超過 1.5 個節拍；`move max`＝改捲動位置最久一次（露出新的一列要建格子）；`busy ticks`＝上一張還沒畫完、略過的節拍。
- 第二行（2.1.142）是每個顯示格實際看到的捲動位置，停下約 0.5 秒後印：`repeat` 是跟上一格停在同一位置的比例，正常接近 0%，50% 代表每兩格才更新一次；
  `jerk` 是相鄰兩格位移差的均方根，搖桿力道會變時看它比看 `sd` 準。`redraw every 2` 代表這台裝置一格內畫不完、已退回每兩格一張。

**§VR-HOST-ACTION 的三個補充（host）**
```
[VIPLE-VR-HOLD] Steam is busy with <Task> before it starts the game - not a dialog, waiting (up to 20 min)
[VIPLE-VR-HOLD] ready (early): the user answered Steam and nothing else is asking - the headset can come back and wait in VR while the game starts (up to 120 s)
[VIPLE-VR-HOLD] attach: the headset came back while the game is still starting - waiting for the game's runtime
[VIPLE-VR-HOLD] the same headset asked for another game - cancelling the hold it was waiting on
```
- `Steam is busy with`（§VR-HOLD-AUTOTASK）：Steam 自己會跑完的啟動步驟（`ProcessingShaderCache`、`SynchronizingCloud`…，判斷在 `vr_host_action.h` 的 `is_auto_task`）超過 2 秒。
  不進 HOLD、不請頭盔切桌面，只是把等 runtime 的上限往後延。Task 名稱是 `Show…` 開頭的才是對話框（照舊 `enter: … asking the headset to switch to the host desktop`）。
- `ready (early)`（§VR-HOLD-EARLY，只有 Linux 的流程）：使用者回答完（`continues: the user answered …`）之後 2 秒內沒有下一個對話框就先標成 ready，頭盔結束桌面串流回 VR 等；
  接著是 `attach: … while the game is still starting`，之後照一般啟動等 `step=wait-runtime`。遊戲先接上的話仍是原本的 `ready: the game connected`。
- `cancelling the hold`（§VR-HOLD-SWITCH）：HOLD 中同一個頭盔改開另一款遊戲。這一次的 `/launch` 仍回 `VR_BUSY`，幾秒後再開就進得去。

**§VR-STEAM-BUSY（host＋頭盔 client，2026-12-20）**
```
[VIPLE-VR-HOLD] NOTICE steam-busy kind=<k> task=<t> (session=<guid>)
[VIPLE-VR-HOLD] host: Steam is busy before it starts the game (kind=<k>)
```
- `kind=1`：Steam 正在更新遊戲（`Downloading`／`Preallocating`／`Verifying`／`Updating`，但 `UpdatingAppTicket` 除外）。`kind=2`：其他啟動前準備工作（`Processing` 著色器、`RunningInstallScript`、`Synchronizing` 等）。
- 超過寬限（2 秒）即送一次 `VIPLE_VR_NOTICE_STEAM_BUSY`（10），忙的期間每 30 秒再送一次，忙完就停；等待上限沿用 20 分鐘（`k_steam_busy_max`）。

**§VR-HOLD-OLD-PROMPT（Windows、Linux host，2026-12-27）**
```
[VIPLE-VR-HOLD] Steam ignored this launch: an earlier launch of this game is still waiting for the user (task=<Task> appid=<id>)
[VIPLE-VR-HOLD] an earlier launch of this game was never answered (task=<Task> swallowed=<0|1> fresh=<0|1> sameSteam=<0|1> stillInLog=<0|1> otherGame=<0|1> autoLogin=<0|1>) - <the Steam client has to be restarted before SteamVR|not restarting Steam>
[VIPLE-VR-HOLD] the same headset started the game again and there is nothing to answer on the host - replacing the waiting launch
```
- 一款遊戲的啟動停在「等使用者回答」時，Steam 對**同一款**之後的啟動只寫 `ExecuteSteamURL`、不寫任何 GameAction（別款照常處理）。開場往回讀 1 MB 的 `console_log.txt` 找這款遊戲還沒回答的那一次；Steam 收到網址後 6 秒內沒有任何 GameAction 才印第一行，並推 STATE code 24。按「取消」Steam 不寫 log，所以有反應就不算擋住。
- `KickingOtherSession`＝同一個 Steam 帳號正在別台裝置上玩。SteamVR 開著時 Steam **不開桌面視窗**，主機上沒有東西可以按：`/viplevrhold` 多回 `<nodialog>1</nodialog>`，頭盔就不自動切去桌面，改請使用者結束另一台的遊戲，再按面板上的「重新啟動遊戲」；這時同一個頭盔再開同一款會取代等待中的那一次（第三行），不回 busy。SteamVR 沒開的路徑（一卡一眼、Linux）桌面上有視窗，照舊切去桌面。
- SteamVR 路徑在啟動 SteamVR 之前（第二行）：記著這款遊戲沒回答的那一次、Steam 沒重開過、log 到現在仍停在那裡、沒有別的遊戲在跑、Steam 記住了帳號，而且「上次真的被擋住」或「上次是 SteamVR 開著時的 `KickingOtherSession`」時，先重開一次 Steam（關掉了就一定再開回來，中途取消也一樣）。有沒有遊戲在跑是逐一看 `Apps\<id>\Running`，讀不到就當成有。SteamVR 還開著時也不沿用（`reuse=steam-blocked`）。
- Windows 一卡一眼路徑若已經記著上一場放棄的對話框，照舊由下面的 §VR-HOLD-STALE 處理。

**§VR-HOLD-STALE（Windows host，2026-12-21）**
```
[VIPLE-VR-HOLD] the Steam client was restarted since the unanswered dialog (<task>) - nothing to recover
[VIPLE-VR-HOLD] Steam is not reacting but another game (appid=<id>) is running on the host - not restarting Steam
[VIPLE-VR-HOLD] Steam is not reacting to the launch and an earlier dialog (<task>) was never answered - restarting the Steam client
[VIPLE-VR-HOLD] force-closed <n> Steam process(es) before restarting
[VIPLE-VR-HOLD] restarted Steam client (started=<0|1>)
[VIPLE-VR-HOLD] restarted Steam client did not report ready within 45 s - resending launch URL anyway
[VIPLE-VR-HOLD] resent <url> after restarting Steam (ok=<0|1>)
```
- 設記憶的時機：Windows runtime 路徑在「等對話框時被取消（停止）」或「等待 runtime 逾時（`host_action_required`）」、以及 SteamVR 路徑在離開 ACTIVE 時對話框還沒回答、遊戲也沒接上（逾時、取消、主機上關掉 SteamVR 都算，2.1.232 起）時，都會記下對話框種類與當時主控台 `steam.exe` 的 PID 與行程建立時刻（查不到 Steam 行程就不留記憶）；記憶年齡上限為 12 小時，超過就當作沒有。
- 觸發條件（Windows runtime 路徑）：同時成立「記著未過期的未回應對話框（`<task>`）」、「送出啟動網址後 20 秒內 `console_log.txt` 沒有出現這個 appid 的任何 `GameAction` 行，也沒有看到遊戲或 runtime 行程」。
- 重啟前核對：若 Steam 沒在跑、或 PID／建立時刻與記憶不同（期間曾重啟過），清記憶、不重啟並印 `nothing to recover`；若讀到主控台使用者的 `RunningAppID` 且 `Apps\<id>\Running` 非 0（主機上有別的遊戲在跑），不重啟並照舊走 90 秒逾時。
- 單次嘗試最多重啟 Steam 一次，優雅關閉等待 15 秒；送出關閉後若中途收到 stop，先等舊行程退出（最多 5 秒，還在就強制結束）再呼叫 `start_steam_silent()` 才跳出，避免 Steam 留在關閉狀態。觸發重啟即清除記憶並重送一次啟動網址、計時重新起算；沒有這筆記憶時絕不因 Steam 慢而重啟。重啟後若再次跳出對話框，照既有流程以 code=24 結束、不再重啟。

**§VR-LINUX-LAUNCH-VR（host）**：Linux 開 Steam 遊戲先用 `steam://launch/<appid>/VR`。
```
[VIPLE-VR-ORCH] step=launch-app result=ok reason=steam://launch/<appid>/VR via systemd-run: …
[VIPLE-VR-ORCH] Steam did not react to steam://launch/<appid>/VR within 6 s - sent steam://rungameid/<appid> (ok)        (warning)
```
- 有多個啟動選項（SteamVR 模式／Oculus 模式）的遊戲不再跳 `ShowLaunchOption`。第二行＝Steam 的 console_log 6 秒內沒有這款遊戲的任何 `GameAction`、遊戲行程也沒出現，
  補送舊的網址。兩種都沒反應時最常見的原因是主機桌面上還開著同一款遊戲上一次沒回答的對話框（Steam 不接受新的啟動）。

**§VR-WAIT-BUDGET／停幀寬限／兩份清單（host，2026-12-16，2.1.16 真頭盔實測後）**
```
[VIPLE-VR-ORCH] game main process appeared after <ms> ms: <comm>(<pid>) - waiting up to 90 s from here for its VR runtime (180 s in total)
[VIPLE-VR-ORCH] wait-runtime limit reached: <after-game|total> sinceLaunchMs=<n> sinceGameMs=<n|-1> (limits 90000/180000)        (warning)
[VIPLE-VR-COMPAT] hello_timeout appid=<id> not recorded: the game was still running when the wait ended (…) - the next launch tries the same step again   (warning)
[VIPLE-VR-COMPAT] frames paused appid=<id> step=<dual|runtime> for <n> s (game submitting=<yes|no|unknown>) - waiting up to <30|120> s
[VIPLE-VR-COMPAT] frames resumed appid=<id> step=<dual|runtime>
[VIPLE-VR-COMPAT] no stream session appid=<id> - frame checks paused until a client is back
[VIPLE-VR-COMPAT] stream session is back appid=<id> - frame checks resumed
[VIPLE-VR-COMPAT] <OpenComposite|xrizer> refused a non-game process (unsupported apptype, e.g. a Steam background process) - not counted as the game failing   (§VR-OC-APPTYPE，2.1.29)
[VIPLE-VR-WINRT] appinfo appid=<id> found=<0|1> launches=<n> v30_shards_read=<0..256>   (§APPINFO-V30，2.1.29：0＝舊的單一 appinfo.vdf 就找到；新版 Steam 逐片找)
[VIPLE-VR-COMPAT] captured frames stalled (<n> s without a new frame) (step runtime is the last one here and the game is still running - not ending the session)   (warning)
[VIPLE-VR-COMPAT] not launching appid=<id>: <name> cannot start in VR on this host: … (on the cannot-start-in-VR list for this platform)   (warning)
[VIPLE-VR-DUAL] decision single appid=<id> reason=this game is not suited to one GPU per eye (<name>: …)
```
- `refused a non-game process`：2.1.232 起 Windows 版 OpenComposite 不再中止這類程式（patch 0010），改成回錯誤碼，這一行只剩舊紀錄與 Linux 的 xrizer 會出現。
  `[VIPLE-VR-IPC] <role> pid=… (Steam client, not the game)`（§VR-STEAM-NOT-GAME）：Steam 用戶端自己載入了我們的 runtime，不算遊戲——遊戲結束後場次照常收場。
- `game main process appeared`：等 runtime 的 90 秒改從遊戲本體出現起算（Linux＝第一個不是 Steam 啟動外殼、也不是 Proton／wine 輔助行程的；
  Windows 照安裝目錄找到的就是本體，不印這一行）。更早那行 `game processes appeared` 掃到的通常只是 `reaper`、`pressure-vessel` 這些外殼。
- `wait-runtime limit reached`：`after-game`＝本體出現後滿 90 秒（本體一直沒出現時＝送出啟動後 90 秒）；`total`＝送出啟動後滿 180 秒。
  `sinceLaunchMs` 從「最近一次延後」起算（Steam 自己在忙、HOLD 接回都會延後）。接著照舊是 `step=wait-runtime result=fail`。
- `hello_timeout … not recorded`（只有 Linux）：逾時當下遊戲行程還在，不寫相容紀錄（一次慢啟動不讓下一場跳過一卡一眼）；outcome 的 `checks` 仍有 `hello_timeout`。
- `frames paused`／`frames resumed`：擷取幀停了 10 秒以上但還沒到門檻（遊戲在載入）。門檻：一卡一眼兩眼一起停 30 秒才退單卡、最底一階 120 秒；
  `game submitting=yes`（runtime 的戳記還在前進＝遊戲有交幀、擷取沒有幀）或一卡一眼只有一眼停，維持 10 秒並直接判 `frames_stalled`，
  原因字串結尾是 `while the game kept submitting)`。
- `… is the last one here and the game is still running - not ending the session`：最底一階停滿 120 秒，記一筆 `frames_stalled` 但不結束整場；幀回來會印 `frames resumed` 並把紀錄記回可用。
- `not launching appid`：遊戲在「這個平台無法以 VR 啟動」清單（`vr_dualgpu_profiles.h` 的 `kVrUnlaunchable`），PRECHECK 就以 STATE ERROR code 27 結束，
  同時有 `step=precheck result=fail`；outcome 的 `checks` 是 `vr_unlaunchable`。
- `not suited to one GPU per eye`：遊戲在「不適合雙卡」清單（`kDualUnsuitable`），client 選「啟用」也走單卡；頭盔收到 NOTICE 7 reason=3（這款遊戲不支援）。
- outcome 行的 `split=` 從這一版起是 `max(split, one-GPU)`（兩眼並排的遊戲分眼算在 one-GPU 那一欄）。

**一卡一眼的雙卡 layer（遊戲行程的 stderr；Steam 開的遊戲在 `journalctl --user`，前綴 `[VIPLE-MIRROR] <pid>`）**
```
多 pass：影像 <id> <W>x<H> fmt=<n> 是兩眼並排的貼圖（兩眼都從它複製，寬高比是眼睛的兩倍或 imageRect 各取一半）；眼睛 RT 尺寸定為 <W>x<H>，畫進這個尺寸的繪圖層照 viewport 分眼
MP-STAT <秒>s frames=<n> fps=<f> draws/frame 左眼=<n> 右眼=<n> 其他=<n> 猜=<n> 採用=<n> 猜錯=<n> | 送卡 A=<n> B=<n> both=<n> cap sent=<n> drops=<n> busy=<n> full=<n> connects=<n> disconnects=<n> b_lag_max=<n> … taint_drop=<n>[(off)]
```
- 第一行（並排）：Unreal 這類把兩眼並排畫在同一張貼圖的遊戲。沒有這一行、而 `多 pass：影像 … 左眼 → 右眼`／`右眼 → 左眼` 一直交替出現＝並排沒認出來，兩眼會缺畫面。
- `MP-STAT` 每 5 秒一行，是逐款驗證看的主要數字：`fps` 要等於頭盔的更新率、`猜錯`／`drops`／`busy`／`full` 要是 0。`送卡 A／B`＝只送一張卡的 draw（分眼有效的部分），
  `both`＝兩張卡都畫的。
- `taint_drop`＝因為「第二張卡這一幀用到沒同步的內容」而整對不送的幀數（累計）。穩定增加時送出的幀率會比遊戲低；`(off)`＝連續兩段各 120 張裡都
  超過 12 張，這一場改成照送、只記 log，同時會有一行
  `[VIPLE-DUAL-TAINT] 連續兩段各 120 張擷取幀裡不送都超過 12 張：這款遊戲穩定地踩到，之後整場改成照送、只記 log`。
- 場次結束的 layer log（`viple_layer.log`）有一行 `brec cmds=… MB=… full_waits=… drains=… drain_ms=… submit_waits=… submit_wait_ms=… errors=… set_fresh=… desc_dead=… dpool_direct=… drain_by: <位址:次數>… avg_frame_wait_ms=… over_100us_pct=…`（2.1.204 起行尾新增最後兩個欄位，既有欄位順序不變）：`drain_ms`／`submit_wait_ms` 是等第二張卡錄製佇列做完的總毫秒（`drains`／`submit_waits` 是次數）；`avg_frame_wait_ms` 是平均每幀等待毫秒，`over_100us_pct` 是等待超過 0.1 ms 的幀比例（0～100，剛好 0.1 ms 不算超過）。每幀以 present（含多 pass／不 present 模式的等價幀界）結算，把該幀第二張卡錄製佇列的 `drains` 與 `submit_waits` 等待時間加總；只做加法，不加鎖、不配置記憶體、不改等待行為。`full_waits` 是佇列滿時 `usleep(20)` 迴圈的次數，沒有計時，也不在 `drain_ms`／`submit_wait_ms`／`avg_frame_wait_ms` 裡。舊版沒有這兩個欄位，只能拿 `(drain_ms + submit_wait_ms)` 除以同場幀數粗算。
- 原生 Vulkan 的遊戲不分眼（§DUAL-ABANDON，2026-12-16）：layer 宣告過能分眼、之後發現沒有任何裝置會用第二張卡，就把擷取交回 runtime：
  `[VIPLE-VR-DUAL] 放棄分眼：XR swapchain 已建立、行程裡沒有任何裝置建第二張卡（<原因>），交回 runtime 擷取`、
  `[VIPLE-VR-DUAL] reported dual-declined to the server (<原因>)[ - send failed]`；host 端對應
  `[VIPLE-VR-DUAL] layer pid=<n> cannot split the eyes for this game: unsupported feature (…) - the first GPU now renders both eyes`（warning），場次以單卡繼續。
- 原生 Vulkan 引擎的分眼（§DUAL-NVK）：見下面「原生 Vulkan 引擎的分眼」一節。DXVK 的遊戲不會有任何 `[VIPLE-DUAL-NVK]`，有就是隔離壞了。
- `代理影像這一次嘗試沒成（裝置 #<n> 第 <1|2> 張卡）：<步驟> VkResult=<n> …`：代理影像建不起來的那一步；呼叫端會換用途再試，整個行程最多 24 行。
- host 端的 `layer pid=<n> stopped splitting the eyes mid-session: <原因> …`＝場次途中才停止分眼（另一種情況）。
- 試一款新遊戲的設定不必重建 server：場次的執行目錄（`$XDG_RUNTIME_DIR/viple-vr/`）放 `dual-test.conf`，寫 `layer_extra = KEY=VALUE;KEY=VALUE`，host 印
  `[VIPLE-VR-DUAL] development override from dual-test.conf appended to the layer profile (<n> bytes)`（warning）。用完刪掉。

**§DUAL-NVK：原生 Vulkan 引擎的分眼（2026-12-16；雙卡 layer，遊戲行程的 layer log，前綴 `[VIPLE-MIRROR] <pid>`）**
```
[VIPLE-DUAL-NVK] exts engine='<引擎>' nvk=<0|1> enabled=<n> external_memory=<0|1> B缺擴充=[…] B缺功能=[<sType>#<第幾個> …]
[VIPLE-DUAL-NVK] rp <id> subpass=<n> viewMask=<…> a<i>=f<格式> load=<n> store=<n> layout <initial>→<final> | s<k> color=… resolve=… depth=<n>[ depth-resolve=<n>]
[VIPLE-DUAL-NVK] begin tick=<n> cb=<id>[(次級)] rp=<id> fb=<id> contents=<n> <W>x<H> L<層數>[ IMAGELESS] side=<0|1|2> split=<0|1> a<i>=<影像>(<W>x<H> f<格式> s<取樣數> L<層數>@<起始層>+<view 層數>[ XR][ 眼陣列])
[VIPLE-DUAL-NVK] sec-begin tick=<n> cb=<id> rp=<id> fb=<id> flags=0x<n> query=<0|1> B錄=<0|1> side=<0|1|2> split=<0|1>[ 不分：<原因>]
[VIPLE-DUAL-NVK] 次級 command buffer 連續 300 次都是錄一次執行一次：開始分眼
[VIPLE-DUAL-NVK] 次級 command buffer 會重複執行（cb=<id>，之前 <n> 次都只執行一次）：沒標 ONE_TIME_SUBMIT 的次級從此不分眼
[VIPLE-DUAL-NVK] 次級 command buffer 在 query 期間執行：宣告會在 query 裡執行的次級從此不分眼
[VIPLE-DUAL-NVK] 次級不符 tick=<n> cb=<id> one=<0～7> side=<n>／主 side=<n> split=<0|1> 執行第 <n> 次：<原因>；這一幀不送
[VIPLE-DUAL-NVK] 次級 command buffer <n> 幀裡有 <n> 幀錄製時與執行時的決定不符：次級從此不分眼（兩張卡都畫兩眼）
[VIPLE-DUAL-NVK] second GPU synchronization2 feature: added|already on|driver does not report it
[VIPLE-DUAL-NVK] submit tick=<n> cb=<n> XR 層遮罩=<0～3>
[VIPLE-DUAL-NVK] memreq image|buffer <id> <W>x<H> L<n> fmt=<n> A=<大小>/<對齊>/<型別遮罩> B=<大小>/<對齊>/<型別遮罩> → 回報 <大小>/<對齊>/<型別遮罩>
[VIPLE-DUAL-NVK] alloc size=<n> type=<n> dedicated=<0|1>[ HOST-IMPORT（第二張卡不同步）][ IMPORT] pNext=<sType,…>
[VIPLE-DUAL-NVK] pipe-pnext sType=<…>
[VIPLE-DUAL-NVK] stat <秒>s 幀=<n> nvk=<0|1> 每幀：傳統RP= 畫XR的RP= 提交= 碰XR的提交= 同幀擷取後又畫XR= 次級CB= 次級FB為NULL= RP內query= B沒begin= 多subpass= viewMask非0= host匯入= 次級單眼= 次級不符= 次級等B= | 擷取 觸發=<累計> 送出=<累計>
[VIPLE-DUAL-NVK] bind-fail image|buffer <id> B 需求 size= align= types=；offset=，B 那塊 有|沒有 size= type=
[VIPLE-DUAL-NVK] give-up：<原因>（已擷取 <n> 幀）→ 第一張卡送兩眼 | 交回 runtime 單卡擷取
[VIPLE-DUAL-NVK] 一幀都沒擷取成功（觸發 <n> 次、連上 <n> 次、連不上 <n> 次、環建立失敗 <n> 次）：<原因>；交回 runtime 擷取
[VIPLE-DUAL-NVK] reported dual-declined to the server (<原因類別>: <原因>)[ - send failed]
```
- 什麼時候有：遊戲自己用 Vulkan（instance 的 engine 名稱不是空的、也不是 `DXVK`，例 `Unity`），而且這一場有分眼設定。`nvk=0`＝只印診斷、單卡直通；
  layer 設定帶 `VIPLE_MIRROR_MP_ENGINE=<引擎>` 而且和 engine 相同時 `nvk=1`，真的建第二張卡分眼。設定放 host 的 `dual-test.conf`（`layer_extra`）就可以試。
- 上限：`rp` 40、`begin`＋`sec-begin`＋`submit` 合計 600、`次級不符` 20、`memreq` 影像 40、buffer 10（第二張卡需求較大、或寬 1024 以上的才印）、`alloc` 60（host 匯入另外多 20）、`pipe-pnext` 20 種。
  `stat` 每 5 秒一行，分母是 `eye_state` 的 `frame_tick`（單卡直通時也會走）；`幀=0`＝這段時間沒有 XR 幀，後面的數字是總數。
- `begin`／`sec-begin`／`submit` 逐筆：沒設 `VIPLE_MIRROR_MPLOG` 時記 tick 300 與 3000 起各 3 幀；設了 `<起>:<幀數>` 就照它（這裡的單位是 tick）。單卡直通時 runtime
  自己的擷取也在同一個裝置上畫，會混在裡面（4320 寬的並排目標）。
- `碰XR的提交` 大於 1、或 `同幀擷取後又畫XR` 大於 0＝一幀分好幾筆送出，第一筆湊齊就擷取會抓到畫到一半的畫面，要先做「等 xrReleaseSwapchainImage 才擷取」。
  `次級CB`＝每幀執行的次級 command buffer；`次級單眼`＝其中真的有 draw 只畫一眼的條數（分眼成功時大於 0；陰影等非立體的那幾條本來就是 0）；
  `次級FB為NULL` 大於 0 的那些查不到畫到哪裡，兩張卡都畫兩眼（`nvk=0` 的場次後兩項照樣有，`次級單眼` 一定是 0）。
- 次級 command buffer 的分眼：錄製開始時就要決定，執行時再核對。`次級不符`＝錄的時候分了、執行時第二張卡沒執行它或目標已經不可分眼，那一幀兩眼都不送
  （同時有 `[VIPLE-DUAL-TAINT]`）。剛認定眼睛陣列或換場景時偶爾一兩筆正常，穩定要是 0；600 幀裡 8 幀不符（不含第二張卡沒執行的情形）次級就整場不再分眼。
  和 dynamic rendering 混用的次級（自己 vkCmdBeginRendering，或繼承的是 dynamic rendering）一律不分眼。
  `次級等B`＝同一次錄製再執行時，第二張卡還在跑上一次、只好停下來等的次數；每次都重錄的引擎一定是 0，不是 0 就是每幀都在等第二張卡。
  `sec-begin` 的 `flags`：1＝ONE_TIME_SUBMIT、2＝RENDER_PASS_CONTINUE、4＝SIMULTANEOUS_USE；沒有 1 的要等「連續 300 次…開始分眼」那一行之後才分。
  `host匯入`／`HOST-IMPORT`＝程式用 host 指標匯入記憶體，第二張卡那一份內容不會更新，出現就是缺口。
- `second GPU synchronization2 feature`：建第二張卡時一行。`added`＝程式沒開、layer 替第二張卡補上；`driver does not report it`＝沒有補，照樣試著送。
- `rp` 的 `depth-resolve=<n>`：render pass 把 MSAA 深度 resolve 到那個附件。它被非分眼的用途讀過時，會有一行 `MVS：影像 … 不可分眼（深度 resolve 到不可分眼的影像）`，
  畫進那張 MSAA 深度的繪圖之後兩張卡都畫兩眼（畫面正確、沒有加速）。
- `memreq` 的 B 全 0＝這個裝置沒有第二張卡，或已經放棄分眼（不再合併，交回 runtime 的擷取環才會拿到第一張卡自己的大小）。型別遮罩變少＝那個型別換算到第二張卡之後這張影像不能用。
- `give-up`：還沒擷取成功過就交回 runtime（狀態變 `layer state declined`，runtime 印 `layer_capture=0：layer 在 session 開始後回報不分眼`）；擷取成功過就走原本的
  「停用分眼」，第一張卡送兩眼。投影層出現後 1500 幀沒有任何觸發、或第一次觸發後 180 幀擷取環建不起來、900 幀都沒送出一張，也會交回 runtime；
  在那之前已經被一般的「停用分眼」停掉（`layer state degraded`）的也照同樣的條件判斷，所以 `degraded` 之後再出現 `declined` 是正常的退路。
- 原因類別是 `unsupported feature` 時 server 記成這款遊戲分不了眼（`failed.dual`）；`capture connection failed`＝layer 連不上擷取端，server 只印
  `[VIPLE-VR-IPC] … layer report state=…`，不記失敗。記下的原因含 `engine not supported` 的，換了 server 版本會再試一次。
- 驗收分眼看 `MVS-SPLIT` 的「立體RP 裡的 draw 分眼」，不要看「立體RP 分眼」（沒有單眼版 pipeline 時那個數字也會大於 0）。
- `MVS：第 <n> 幀的 XR swapchain 兩張卡各兩層存了 <n>／4 張到 <目錄>`（`VIPLE_MIRROR_MVS_EYEDUMP=<目錄>:<起始幀>:<幀數>`，目錄可以帶磁碟代號）；
  寫不進去時每張另有一行 `MVS：傾印檔開不了 <路徑>（errno=…）`。

**§VR-STAMP-FRAME（OpenXR runtime 的 5 秒統計行，2026-12-16）**
- `frames=… early_stamps=<累計> stamp_mismatch=<累計>`：`early_stamps`＝layer 擷取時在 `xrReleaseSwapchainImage` 提早蓋章的幀數，應該和幀數一起增加
  （不增加＝查不到這一幀的 `xrLocateViews`，改在 `xrEndFrame` 蓋）。`stamp_mismatch`＝提早蓋章用的顯示時間和 `xrEndFrame` 交出來的不同，要是 0；前 5 次另有一行
  `提早蓋章的顯示時間和 xrEndFrame 不同（第 <n> 次，tick=<n>，差 <f> ms）`。不是 0 時頭盔上轉頭會抖。

**§VR-GAME-TIMER（Windows 的 OpenXR runtime，遊戲行程；`%LOCALAPPDATA%\VipleStream\viple-vr` 的 log）**
```
[VIPLE-XR-TIMER] process timer resolution: 1 ms, always honored | 1 ms | timeBeginPeriod failed, throttling off | unchanged
[VIPLE-XR-RT] xrGetD3D12GraphicsRequirementsKHR: 這個 runtime 不支援 D3D12 的場次 -> XR_ERROR_SYSTEM_INVALID
```
- 第一行在第一次 `xrCreateSession` 印一次。Windows 11 對看不到視窗的行程會忽略計時器解析度的要求，`1 ms, always honored` 表示已要求照辦；
  只有 `1 ms` 是 Windows 10。
- `[VIPLE-XR-NVAPI] nvwgf2umx.dll is loaded on demand by NVAPI; keeping it loaded`：遊戲在 DXVK 上呼叫 NVAPI（Unreal 每幀都會），已把 NVIDIA 的
  D3D11 驅動留在記憶體，之後不再每次重新載入（沒有這一行而且幀距是 16 ms 的倍數、兩張卡都閒著時先查這裡）。
- `[VIPLE-XR-CAP] 遊戲送來的畫面要翻轉（imageRect <w>x<h>），擷取時轉正`：負的寬或高＝上下（左右）顛倒的貼圖（The Forest、Tilt Brush）；
  一卡一眼由 layer 擷取時是 `多 pass：擷取 … （blit翻轉）`。
- 第二行：runtime 列出 `XR_KHR_D3D12_enable` 只是為了讓 Meta 的 OVRPlugin 能初始化；真的要用 D3D12 開場次的遊戲會拿到這個錯誤。

**§VR-PLAYAREA-LINUX（Linux 的 OpenXR runtime，遊戲行程的 stderr）**
```
[VIPLE-XR-RT] xrGetReferenceSpaceBoundsRect STAGE: <寬> x <深> m[（client 沒給，回報沒有範圍）]
```
- 遊戲第一次問活動範圍時印（值變了再印）。數字來自頭盔 `/launch` 帶的 `vrPlayArea`（client 的 `[VIPLE-XR] STAGE play area bounds: … m`）。照活動範圍擺場地的遊戲
  （The Thrill of the Fight）場地不對時先看這一行有沒有、數字對不對。

**§DUAL-XFB（一卡一眼的 layer：transform feedback，D3D11 的 stream output；layer.log）**
```
[VIPLE-DUAL-XFB] begin skip_rp=<n> mp_side=<0|1|2> mp_tag=<n> rp_eye=<0|1> w=<W> h=<H> mode=direct|proxy counters=<n> append=<n> pre_rt=<n> unused_attachments=<0|1>   ← 前 12 次
[VIPLE-DUAL-XFB] per frame: begins=<f> proxy=<f> append=<f> | total begins=<n> lost=<n>                                             ← 跟著 MP-STAT，每 5 秒
[VIPLE-DUAL-XFB] begin inside a single-pass stereo render pass: both GPUs draw both eyes while it is active                         ← 前 4 次
[VIPLE-DUAL-XFB] lost: <原因> (skip_rp=<n> b_rp=<0|1> proxy=<0|1> mp_side=<n> <W>x<H>)
```
- 兩張卡各自算一份完整的輸出，不再因此停分眼。沒用到的遊戲不會有這些行。
- `mode=proxy`＝那一層繪圖第二張卡原本不畫（左眼、旁觀鏡頭、第一幀），臨時開一層沒有附件的繪圖層只算輸出；`unused_attachments=0` 時只有沒有附件格式的 pipeline 能這樣做。
- `append`＝counter 上次結束後沒有用 `vkCmdUpdateBuffer` 重設（接續寫入，含同一幀暫停後再繼續；用別的方式重設的也會算進來）。
- `pre_rt`＝頂點側（fragment 以外的圖形 stage）看得到幾張 render target。0＝輸出不受任何畫面影響。
- `lost` 要是 0：第二張卡做不到就一定停分眼，後面緊接 `停用分眼 … vkCmdBeginTransformFeedbackEXT`，真正的原因看 `lost:` 這一行；那一幀的
  `[VIPLE-DUAL-TAINT]` 原因是「transform feedback 沒在 B 做」。
- `lost:` 的原因開頭是「頂點側取樣…」＝算輸出用的影像在第二張卡上不對：`是空 descriptor`／`還沒配置`＝B 從沒畫過；`是空的或舊的`＝最近一次寫入只在第一張卡做；
  `左眼專用的影像`＝同上，而且那張只屬於左眼（輸出如果也只給左眼用其實無害，確定後可以放寬）；
  `兩眼分在兩張卡上`＝並排的眼睛 RT、同尺寸的深度或眼睛陣列，每張卡只有自己那一眼是對的。

**§EYE-INTER（一卡一眼的 layer：先畫進中間貼圖的遊戲往回推眼別；layer.log，2.1.187 起；2.1.196 起預設開）**
```
[VIPLE-DUAL-INTER] intermediate textures by eye: split|probe only|split, first draws that cover everything cut the old content (VIPLE_MIRROR_INTER)
[VIPLE-DUAL-INTER] split|probe|stopped: passes/frame=<f> left=<f> right=<f> draws=<f> | known=<n> left=<n> right=<n> both=<n> unread=<n> learning=<n> bad=<n> | both because eyes=<n> desktop=<n> compute=<n> cpu=<n> opaque=<n> unknown=<n> storage=<n> many=<n> | kept-from-other-eye=<f>/frame wrong=<n>
[VIPLE-DUAL-INTER] what-if (draws/frame left/right/both): now=<l>/<r>/<b> full-cover-draws-cut=<l>/<r>/<b> every-carry-over-cut=<l>/<r>/<b> (the last one is only an upper bound)
[VIPLE-DUAL-INTER] why both (now|full-cover-draws-cut) <i>/<n>: <n> draws/frame in <n> passes, largest on <W>x<H> fmt=<n> | GPU 1 for <原因> (<n> reads later, last one sampled|drawn-over-old-content|drawn-over-same-eye|none; pass on <W>x<H> fmt=<n> in phase left|right|after, seen <n> times, last <n> frames ago) | GPU 2 for <同左>
[VIPLE-DUAL-INTER] textures needed by both eyes: <n> (report <i> of 6, listing up to 24)
[VIPLE-DUAL-INTER] tex <i>: <W>x<H> fmt=<n> samples=<n> usage=0x<h> passes/frame=<左>/<右>/<右之後> | second eye starts with pass|copy|copy-part|clear-image|sampled|none load=load|clear|dontcare|none layout=<n> cleared=no|part|whole(<w>x<h>) first-draw=<n> verts x<n> opaque|blend-or-mask|unknown covers=<f>%|not-measured cut=ok|<原因>|- | blocked by <原因,…>
[VIPLE-DUAL-INTER] cut on|stopped: passes trusted=<n> measuring=<n> never=<n> | cut/frame=<f> checked=<n> not-covered=<n> withdrawn=<n> in-flight=<n> pairs-held=<n>
[VIPLE-DUAL-INTER] cut was wrong: pass <鍵> covered <n> of <n> samples on GPU 1|2 in frame <n>; this pass is not cut from now on and pairs are held until both GPUs have redrawn|nothing is cut from now on and pairs are held until both GPUs have redrawn|already stopped
[VIPLE-DUAL-INTER] cut withdrawn #<n>: pass <鍵> on <W>x<H> no longer qualifies (<原因>, <n> verts x<n>); its kept content counts as read[, this pair is not sent]
[VIPLE-DUAL-INTER] cut stopped: <原因>; kept content counts as read from now on, pairs up to frame <n> are not sent
[VIPLE-DUAL-INTER] cut not available: no precise occlusion query on GPU 1|2
[VIPLE-DUAL-INTER] wrong guess #<n>: image <W>x<H> fmt=<n> is valid on GPU mask <m> but mask <m> was needed; pass <鍵> goes back to both GPUs and this pair is not sent
[VIPLE-DUAL-INTER] stopped: <原因>; every pass is drawn on both GPUs from now on
[VIPLE-DUAL-INTER] not used: this device does not record in execution order
```
- 預設就是 `2`（分，再加上「第一筆蓋滿整張就不算用到舊內容」）。要對照時在 `dual-test.conf` 寫 `layer_extra = VIPLE_MIRROR_INTER=0`（關，沒有這些行）、`=probe`（只統計、不改變畫法）或 `=1`（只用證明得出來的）。
- 第二行每 5 秒一次，跟著 `MP-STAT`。第一段是每幀平均：看到幾個繪圖層與複製（passes）、其中幾個只給左眼（left）／右眼（right）、
  這些層共幾筆 draw（probe 時是「開了會省的」）。第二段是目前學到的：`both`＝兩眼都要、`unread`＝沒看到誰讀它（照畫兩張）、
  `learning`＝30 幀內才看到新的讀者（2.1.194 前是「出現滿 30 次」，每隔幾秒才出現一次的層永遠停在這裡）、`bad`＝猜錯過，永遠兩張都畫。
- `both because`＝兩眼都要的原因（只算直接碰到的，往上傳的不算）：`eyes` 兩眼的眼睛貼圖都讀、`desktop` 桌面視窗讀、`compute` compute 用到、
  `cpu` 拷到 buffer、`opaque` 被追蹤不到的繪圖層讀（陣列、mipmap、舊式 render pass）、`unknown` 看不懂的命令、`storage` 這一層自己寫
  buffer／transform feedback、`many` 讀者超過 16 個。
- `kept-from-other-eye`：另一眼的繪圖層沒清就接著畫在同一張上的次數（左眼接著畫在上一幀右眼的內容上也算）。大於 0 時左右眼會串在一起分不開。
  2.1.193 起不算進來的（能證明用不到舊內容）：第一筆 draw 之前用 `vkCmdClearAttachments` 整張清掉、整層沒有 draw、綁了深度但每一筆都沒開深度／模板測試。
- `storage` 2.1.193 起看 shader 有沒有真的寫；以前唯讀的 buffer（D3D 的 StructuredBuffer）也算在內，數字會變小。
- `what-if`／`why both`／`textures needed`／`tex`（2.1.193 起）**只有 `probe` 才有**：30 秒一輪、整場最多 6 輪、每輪最多 24 張（自己有原因的排前面，再照面積×層數）。
  - `what-if` 是每幀 draw 數的三種估計：`now` 現在分得到的；`full-cover-draws-cut` 把「第一筆 draw 每次都量到蓋滿整張」的層也切斷；
    `every-carry-over-cut` 不管三七二十一把跨眼的「接著畫」全切斷，只是上限、不保證畫面對。中間那組的 `both` 比 `now` 少很多，才值得做量測式的切斷。
    2.1.194 起是這一輪的平均；以前把輪流用兩組貼圖的遊戲算成兩倍，舊 log 的數字不能直接比。
  - `why both`（2.1.194 起）：還是兩張卡都要的 draw 被誰要去的，draw 多的在前、每組最多 5 行。從那一層往後數，經過幾次讀取碰到真正的理由：
    `left-eye-image`／`right-eye-image` 那一眼的眼睛貼圖、`desktop`、`compute`、`cpu`、`untracked-pass`、`unknown-command`、`shader-writes-storage`、
    `too-many-readers`、`reader-not-known-yet`（30 幀內才出現新讀者）、`wrong-guess-before`。`GPU 1` 是右眼的層卻被左眼要去時，看 `GPU 1 for` 那一半，反過來看另一半。
    `seen` 很小、`last … frames ago` 很大＝很少出現的層擋住的，`both because` 看不到這種。
  - `second eye starts with`：右眼這一幀第一次碰這張（左眼也畫過的）是怎麼開始的；`load=load` 而且 `cleared=no`＝接著畫在左眼的內容上。
    `first-draw` 是那一層的第一筆：`3 verts x1 opaque`＝全畫面三角形而且不混合；`0 verts x0`＝間接繪製。`-`＝用不到舊內容，不必看。
  - `covers`：那一筆通過的樣本數佔整張的比例（第一張卡的 occlusion query，取量到的最小值）。`100.0%`＝蓋滿；`not-measured`＝沒量到（有混合、
    那時遊戲自己的 query 開著、應用程式沒開 precise query…）。
  - `cut`（2.1.194 起）：`=2` 會不會切這一層。`ok`＝會；其他是不能的原因：`attachments` 附件尺寸不一樣或沒有滿版、`draw` 間接繪製、多個 instance 或不是 3／4／6 個頂點、
    `blend` 有混合或只寫部分通道、`depth` 開著深度模板測試、`shader` 看不到內容、`discard`、`outputs` 沒寫到每一張附件、`viewport` 或 scissor 蓋不住整張、`query` 遊戲自己的 query 開著。
    `what-if` 的 `full-cover-draws-cut` 只算 `ok` 而且量到都是 100% 的，跟 `=2` 會分到的一樣。
  - `blocked by`：`color-kept-from-other-eye`／`color-kept-from-last-frame`（顏色接著畫）、`depth-kept-…`（同上，深度）、`sampled-by-other-eye`（另一眼取樣）、
    `both-eye-images-read-it`、`desktop`、`compute`、`cpu`、`untracked-pass`、`unknown-command`、`shader-writes-storage`、`too-many-readers`；
    `only-because-of-later-passes`＝自己沒事，後面用到它的層要兩眼，先解決那些。
- `cut …`（`=2` 才有，跟著第二行每 5 秒）：`trusted` 會切的層、`measuring` 還在量（要連續 16 次蓋滿）、`never` 不會切的（量到過不滿、或後來不符合）；`cut/frame` 每幀切幾次、
  `checked` 核對通過的總數、`not-covered` 沒蓋滿的次數（每一次都不送那幾對，並且只有那一層不再切；接連錯 8 次才整場停止切斷，狀態變 `stopped`）、`withdrawn` 後來不符合的層數、`pairs-held` 因此沒送的對數。
  `in-flight` 是等 GPU 結果的格數，正常約每幀的切斷數乘 2～4；一直變大表示結果收不回來。
- `cut was wrong`：畫面露出過那張卡上不對的舊內容，但那一對沒有送出去。`cut withdrawn` 只影響那一層；同時很多行多半是換了解析度。
- `kept-from-other-eye` 在 `=2` 時不算已經切掉的。
- `wrong` 要是 0（`cut withdrawn … this pair is not sent` 也會加在這裡）。每一筆猜錯那一對與下一對不送（`MP-STAT` 的 `taint_drop` 會跟著加，原因是「中間貼圖的眼別猜錯」），滿 16 次整場停用。
- `mask`：1＝第一張卡、2＝第二張卡、3＝兩張。

**§XR-QUAD（OpenXR runtime：平面層；runtime 的 log，單卡與一卡一眼都有，2026-12-20）**
```
[VIPLE-XR-QUAD] first|changed|60s|end: frames=<n> with-quads=<n> quads=<n> max/frame=<n> drawn-by=runtime|layer | last: over=<n> under=<n> hidden=<n> unsupported=<n> no-projection=<n> unusable=<n> eyes(both/left/right)=<n>/<n>/<n> space(view/local/stage/other)=<n>/<n>/<n>/<n> blend(opaque/premult/alpha)=<n>/<n>/<n> largest=<寬>x<高> m <W>x<H> px | other layers: projection=<n> cylinder=<n> cube=<n> equirect=<n> other=<n>
[VIPLE-XR-QUAD] dual-GPU layer: <結果> (tick=<n> quads=<n>)
[VIPLE-XR-QUAD] cannot sample a quad layer image (view or descriptor failed); that layer is not drawn                ← 單卡，一場一次
```
- 從來沒有平面層（也沒有其他層型）的場次一行都不會有。組合變了才印 `changed`（至少隔 5 秒、一場最多 20 行），另外 60 秒一行；`frames`～`max/frame` 是上一行之後的量，
  `last:` 是最近一個有平面層的幀。
- `over`＝在投影層之後，疊在上面；`under`＝在投影層之前而且投影層有 alpha，從透明的地方露出來；`hidden`＝在不透明的投影層之前，整個被蓋住，本來就看不到；
  `unsupported`＝投影層是未預乘的 alpha，墊在下面的算不出來、不畫；`no-projection`＝那一幀沒有投影層，整幀不擷取；`unusable`＝沒有 swapchain、還沒交過影像、深度、或掛在沒有追蹤的手把上。
- `other layers` 裡的都還不畫：`projection` 是第二個以後的投影層。不是 0 時頭盔上會少東西，用這一行決定要不要做。
- `dual-GPU layer` 只有一卡一眼才有，結果變了才印：`drawn`、`partly drawn`、`not drawn`（原因看 layer 的 `[VIPLE-DUAL-QUAD]`）、`missed`（剛出現平面層的第一幀正常會有一次）、
  `off`、`inactive`、`backing off`、`interface version mismatch`、`this layer version cannot draw quad layers, they stay invisible`（layer 比 runtime 舊）。

**§DUAL-QUAD（一卡一眼的 layer：把平面層畫進兩張卡各自的擷取影像；layer.log，2026-12-20）**
```
[VIPLE-DUAL-QUAD] quad layers drawn into both eyes: tick=<n> quads=<n> right eye on the second|first GPU                  ← 這個裝置第一次
[VIPLE-DUAL-QUAD] quad layer <來源編號> (<W>x<H> fmt=<n>) is copied from the first GPU: <原因>                             ← 每個來源一次
[VIPLE-DUAL-QUAD] quad layers not drawn|some quad layers left out in both eyes: <原因> (tick=<n> quads=<n>)                ← 原因變了才印，同一個原因最多 10 秒一次，最多 60 行
[VIPLE-DUAL-QUAD] 60s: drawn=<n> partly=<n> not-drawn=<n> missed=<n> copies=<n> cpu=<f>ms/frame last-problem=<原因|none>
[VIPLE-DUAL-QUAD] <n> frames in a row without a capture to draw into: quad layers pause for 10 s          ← 一個裝置最多 20 行
[VIPLE-DUAL-QUAD] quad layers not drawn: turned off by VIPLE_MIRROR_QUADS
```
- 沒有平面層的遊戲一行都不會有，擷取的時間點也跟以前完全一樣。
- 正常：`drawn` 接近幀數，`not-drawn`、`missed` 只有剛開始那幾個。任何一張卡畫不了，那一個平面層兩眼都不畫。
- `is copied from the first GPU` 的原因：`second GPU has old content`／`not allocated on the second GPU`（第二張卡沒有這張的內容）、`array image`、`drawn per eye`、`imported from another device`。
  兩眼改用同一份複本，比遊戲晚幾幀；`copies`＝這 60 秒搬了幾次（靜止的介面只搬一次），`cpu` 包含搬移（每幀最多 4 MB）。
- `copy for the second GPU not ready yet`＝複本還沒到，剛出現的前幾幀正常；一直有代表第一張卡的讀回一直沒做完。
- `the eyes were copied on another queue`＝Vulkan 遊戲把眼睛的複製送在綁定以外的 queue，不能安全地補畫。
- `VIPLE_MIRROR_QUADS=0`（server 下發的遊戲設定）只關這一項，分眼照常。

**§DUAL-SHARED（一卡一眼的 layer：從同一個行程另一個 VkDevice 匯入的影像，例如遊戲裡的影片；layer.log，2026-12-17）**
```
[VIPLE-DUAL-SHARED] imported memory dev#<n> size=<位元組> sType=<1000074000＝fd|1000073000＝win32>: the second GPU gets plain memory of its own   ← 前 8 次
[VIPLE-DUAL-SHARED] imported image <handle> dev#<n> <W>x<H> fmt=<n> usage=0x<n> mips=<n> layers=<n> sync=<0|1>                                   ← 前 16 張
[VIPLE-DUAL-SHARED] enabled: dev#<n> reads images imported from another device; the second GPU gets their content through host memory (<f> MB in <n> part(s) in the first submit)   ← 每個裝置第一次（MB 是第一段的大小）
[VIPLE-DUAL-SHARED] dev#<n> images=<n> reads/s=<f> copies/s=<f> MB/s=<f> hold_ms avg=<f> max=<f> timeouts=<n> cleared=<n> staging_MB=<n> budget_MB=<n> waits=<n> skip=<原因:次數,…|->     ← 每 5 秒，這段時間有讀到才印
[VIPLE-DUAL-SHARED] not copied: image <handle> <W>x<H> fmt=<n> samples=<n> reason=<原因>[ (the second GPU keeps its last content)| (transparent black on the second GPU)]   ← 每個裝置前 12 次
[VIPLE-DUAL-SHARED] no timeline semaphore on the second GPU: imported images stay transparent black there
[VIPLE-DUAL-SHARED] vkQueueSubmit2 for the readback failed on the first GPU: <VkResult>
[VIPLE-DUAL-SHARED] vkQueueSubmit2 for the upload failed on the second GPU: <VkResult>                                                            ← 第二張卡當成失敗
[VIPLE-DUAL-SHARED] dev#<n> readback not finished after <ms> ms (result=<VkResult>[, waiting for a timeline semaphore]): <n> image(s) go black on the second GPU until the next read, first <handle> <W>x<H>   ← 前 16 次
[VIPLE-DUAL-SHARED] part <i> of <n> not copied: reason=<原因>                                                                                      ← 一定要補的搬不了
[VIPLE-DUAL-SHARED] waiting for a staging buffer failed on the second GPU: <VkResult>
```
- 匯入的 handle 指的是第一張卡的記憶體，第二張卡匯入不了。第二張卡要讀之前，同一筆提交先由第一張卡拷到主機、再上傳，所以右眼和左眼看到的是同一張，不會晚一幀。
- 沒有 `imported memory`＝這個程式沒有匯入，整套不啟動。Windows 的遊戲目前沒有看過這一行（推測是 DXVK 開不了另一個裝置的共用貼圖，看 `*_d3d11.log` 的 `OpenSharedResource: Failed`）。
- 有 `imported image … sync=1` 但沒有 `enabled`＝匯入了但第二張卡從來沒有讀到，或讀的方式沒有攔到（一次綁超過 8 個 set、帶 pNext 的綁定、resolve）。
- `images`＝目前活著的匯入影像；`reads/s`＝第二張卡讀到的次數（每筆提交每張算一次）；`copies/s`、`MB/s`＝真的搬的（1080p RGBA 一張 8.3 MB，兩張卡各走一次 PCIe）。
- `hold_ms`＝第二張卡那一筆提交最多因此晚開始多久（第一張卡做完前面的工作＋拷貝＋CPU 抄寫）。每幀都搬、而且 `avg` 有好幾毫秒時，會吃到第二張卡的幀時間。
- `timeouts`（累計）要是 0：第一張卡太久沒做完，填透明黑、照樣放行，下一次讀再補。一般的上限是 10 秒（不超過 `VIPLE_MIRROR_WAIT_MS` 的三分之一）；在等一顆還沒觸發的 timeline（例如 `ID3D11Fence`）時是 250 ms，
  連續 3 次之後這種提交先不搬（`wait-order`），隔 10 秒再試，不行就加倍、最多 320 秒。`cleared`（累計）＝第一次讀到時搬不了、先清成透明黑的次數；清過的不算有內容，之後每次讀都再試。
- `budget_MB`＝連續每幀都在讀的影像，一幀的額度。平常 144；第二張卡落後到擋住遊戲時自動縮小（最低 24），沒事再慢慢放大。第一次補、copy／blit 的來源、不是每幀在讀的不受它限制。
- `waits`＝這 5 秒裡為了等暫存（每張卡 288 MB、16 段）停下送出的次數。進場景時有幾次是正常的，一直有代表搬太多。
- `skip` 的原因：`same-frame`＝同一幀 5 ms 內重複讀，不再搬（正常）；`own-write`＝這個裝置自己剛整張重畫過，兩張卡都有；`eye-split`＝自己畫的、兩眼分在兩張卡；
  `format`＝深度、多平面、多重取樣、3D 或 usage 沒有 transfer；`budget`＝超過額度，沿用上一次的內容，最久沒補的先補；`busy`＝暫存都還在用；
  `wait-order`＝等還沒觸發的 timeline 連續逾時過、帶 keyed mutex，或一次送多批而且等待搬不到最前面；`error`＝建物件或送出失敗。
- `VIPLE_MIRROR_SHARED_SYNC=0` 關掉（`sync=0`，第二張卡那一份沒有內容）。

**§VR-DUAL-INTRO（頭盔 client，2.0.491）**：一卡一眼場次的過場畫面「異色瞳驅動 ODD-EYE DRIVE」（`streaming/xr/xrintro.h`）。
```
[VIPLE-VR-INTRO] one GPU per eye: intro started (<W>x<H> per eye, <hz> Hz, text=zh|en)
[VIPLE-VR-INTRO] not shown (pcvr=<0|1> panel=<0|1> gui=<0|1> running=<0|1>)
[VIPLE-VR-INTRO] panel placed 2.2 m ahead (yaw <deg> deg, eye height <m> m)
[VIPLE-VR-INTRO] first picture uploaded (1280x720)
[VIPLE-VR-INTRO] the game is up on the host - finishing the intro
[VIPLE-VR-INTRO] one GPU per eye was turned off - the intro shows a single GPU
[VIPLE-VR-INTRO] ended after <秒> s: <n> frames drawn, draw avg=<ms> ms max=<ms> ms[ (stopped with the session)]
```
- `intro started` 在協商成一卡一眼（`[VIPLE-VR-DUAL] negotiated: two pictures per frame`）之後；沒有這行而有 `not shown`＝四個條件裡有一個是 0
  （不是 PCVR、面板的 swapchain 沒建成、沒有 QGuiApplication、已經在播）。單卡場次兩行都不會有。
- `the game is up` 對應 host 的 `STATE state=2`（編排器進 ACTIVE）；之後約 2.9 秒（開眼 0.9＋靠攏 0.9＋停 0.35＋淡出 0.7）印 `ended`。
  前段至少跑 2.6 秒，所以接回已經在跑的遊戲時整段約 5.5 秒。
- `draw avg`／`max` 是畫一張（QPainter，1280x720）花的時間，每 33 ms 畫一張、在自己的執行緒；平均超過 25 ms 表示頭盔的 CPU 來不及，動畫會變慢但不影響影像。
- 不戴頭盔看畫面：開發機跑 `moonlight-qt/tests/xr_intro/intro_test.cmd`，各階段的圖與整段的序列存在 `temp/xr_intro/`。

### 2026-12-09：§VR-DUAL-OFFER（AV1 的 VR 場次另外提 HEVC 的一卡一眼）

client（頭盔、開發機的模擬頭盔）：
```
[VIPLE-VR-DUAL] offer=<0|1> beside AV1 (vrDualCodecs=0x<遮罩>; HEVC fmt=0x<格式> <W>x<H>@<hz> hardware decode yes|no|n/a (…))
[VIPLE-VR-DUAL] host chose hevc (dual=<0|1>) instead of the locked format 0x<AV1 格式> - switching to HEVC format 0x<格式>[ (no probed HEVC decoder properties, keeping the AV1 ones)]
[VIPLE-VR-DUAL] negotiated: two pictures per frame (asked=1 via vrDualCodecs)
[VIPLE-VR-SESSION] host chose codec <c>, which this client did not offer (vrCodecs=0x<n> vrDualCodecs=0x<n>) - the picture may not decode        (warning)
```
host（Windows）：
```
[VIPLE-VR-DUAL] one GPU per eye would apply with HEVC, but the client did not offer HEVC with two pictures per frame; staying on AV1 with one GPU
```
- `codec HEVC instead of AV1` 與 `/resume of a one-GPU-per-eye session` 的現行格式已整合至下方 `§VR-DUAL-AV1` 區塊。
- 第一行只在這一場鎖定 AV1 時印（HEVC 的場次照舊印 `offer=<0|1> (HEVC …)`）。`offer=0`＝這台 host 沒有 HEVC、使用者強制 AV1、或 HEVC 在這個尺寸不是硬解。
- `switching to HEVC` 之後 RTSP 與解碼器都照 HEVC 建；`dual=0` 是 host 改了 HEVC 之後又退回單卡（兩次判斷之間 runtime 路徑變得不能用），照 HEVC 單路播。
- 舊 host 不認得 `vrDualCodecs`，回 `codec=av1`，client 不會有 `switching` 那一行；host 端也沒有上面三行。
- host 端的 `[VIPLE-VR-DUAL] decision single … reason=needs HEVC` 在 AV1 單卡的場次也會出現（client 提了 HEVC 的一卡一眼、但這一場沒改格式）。

### 2026-12-09：§RELAY-AUTH、§HTTP-LIMIT、§SC-HID-INSTALL、Linux 權限收斂

host：
```
[VIPLE-RELAY-AUTH] /<端點> signed by paired client uuid=<前 8 碼>..
[VIPLE-RELAY-AUTH] /<端點> signature rejected: <malformed|bad_mac|expired|replayed|full|not_paired|client_disabled|bad_signature|no_uuid> (from=<relay 上的 client id>)   (warning)
[VIPLE-RELAY-AUTH] Rejected HTTP /<applist|launch|resume|cancel> via relay without a paired client signature   (warning)
[VIPLE-HTTP-LIMIT] <nvhttp http|nvhttp https|confighttp>: closed new connection from <位址> (too many connections from this address|too many connections in total), <n> closed since the last report   (warning，每個伺服器最多每 10 秒一行)
[SC-HID] client has a Steam Controller, but the passthrough driver is not installed on this PC - <installing it|install it with the server installer, or set sc_hid_auto_install = enabled>: <診斷>   (warning，每場一次)
[VIPLE-CAP] main thread dropped CAP_SYS_ADMIN at startup; kept CAP_SYS_NICE. threads before drop=<n>   (Linux)
```
（原本還有一行 `drm_worker at startup …`；2.1.197 起沒有那條執行緒了，見下面的〈DRM 小行程〉。）

client：
```
[VIPLE-RELAY-AUTH] host did not offer a relay nonce (older host); sending the request unsigned   (warning)
[VIPLE-RELAY-AUTH] host rejected the relay request signature   (warning)
[VIPLE-PLAYER] browser blocked <typed|navigation|newwindow|fullscreen> host=<host>   (頭盔影片模式)
```
- 經 relay 的請求：client 先拿一份沒簽章的 `/serverinfo`（精簡版，帶一次性的 `VipleRelayNonce`），再用配對金鑰簽下一個請求。
  `not_paired`／`client_disabled`＝那張憑證沒配對或被停用；`replayed`＝同一個 nonce 用了第二次；`expired`＝拿到 nonce 之後超過 120 秒才送。
- `[VIPLE-HTTP-LIMIT]`：同一個來源位址最多 16 條（web UI 32 條）、全部最多 64 條同時連線；loopback 不算每位址的上限。正常使用不會出現。

#### DRM 小行程（host Linux，2.1.197 起；§DRM-BROKER）

```
[VIPLE-CAP] drm broker started pid=<n> CapPrm=<hex> CapEff=<hex>
[VIPLE-CAP] drm broker stopped (<no KMS capture source|portal capture|server restart>)[, still exiting]
[VIPLE-CAP] drm broker getfb n=<次數> rtt_us p50=<微秒> p99=<微秒> max=<微秒>
[VIPLE-CAP] drm broker failed to start (<socketpair|fcntl|fork>: <原因>) - KMS capture is unavailable until the server restarts   (error；capture = kms 時是 fatal)
[VIPLE-CAP] drm broker lost: <closed|timeout|bad reply> - KMS capture is unavailable until the server restarts   (error；capture = kms 時是 fatal)
[VIPLE-CAP] drm broker is busy; not stopped (<原因>)   (warning)
[VIPLE-CAP] KMS capture is unavailable; screencasting with <X11|XDG portal> instead   (warning)
[VIPLE-CAP] KMS capture is unavailable and there is no other capture source; ending the stream   (error)
```
- 讀別人的 framebuffer 要 `CAP_SYS_ADMIN`。這個權限只在一個小行程（行程名稱 `viple-drm`）裡，server 本身在 `main()` 開頭就丟掉。
- 沒有 `CAP_SYS_ADMIN` 的啟動（一般使用者直接執行、沒有 setcap）不開小行程，這幾行都沒有；要用 KMS 時照舊印 `Probably not permitted`。
- `started`：`CapPrm` 應該是 `0000000000200000`、`CapEff` 是 0（處理請求的那一刻才拉起來）。`CapPrm` 印 `?` 是小行程在那之前就結束了。
- `stopped (no KMS capture source)`：偵測完擷取來源、確定不會用 KMS 時就結束，通常緊接在 `started` 後面。KMS 擷取的主機在執行期間不會有這行。
- `stopped (server restart)` 與同一刻的 `is busy; not stopped`：log 檔那時已經關掉，只會出現在標準輸出（systemd 下看 `journalctl`），`sunshine.log` 沒有。
- `getfb`：每張畫面問一次小行程的往返時間（含讀 framebuffer 與匯出）。KMS 擷取中每 60 秒一次；第一次與 p99 到 1000 微秒時是 info，其餘是 debug。
- `lost`：`closed`＝小行程結束了，`timeout`＝顯示驅動 5 秒（開裝置 10 秒）沒有回應。小行程不會自動重開，因為 server 已經沒有權限可以給它。正在進行的場次多半不受影響；下一次 `/launch` 時 server 會回 503（訊息說擷取正在重啟）、印一行 `[VIPLE-CAP] screen capture helper is gone and nothing is streaming; restarting the server`，約 1 秒後自己重啟。`/resume`（還有遊戲在跑）不會自己重啟。
  正在進行的場次接著會有 `screencasting with … instead` 或 `ending the stream` 其中一行。portal 只在以前同意過、授權有存下來時才會試，免得等人在主機前面回答。

## 2.1.28 第一批（2026-12-17）

各組合併時的 log 說明，依功能分段；格式與欄位照原作者的描述。

### §VR-ABR-WAN-CLIMB（外地 VR 碼率爬回來）

- 新增一節（接在 §VR-ABR-WAN-CEIL2 那一節後面）：### 2026-12-17 新增：§VR-ABR-WAN-CLIMB（外地場：補包次數擋住回升時往上試）。說明：只在外地規則（remote）的 PCVR 場次有；區網場次這些欄位與行不出現、決定和以前相同。沒有新 tag。
```
[VIPLE-VR-ABR-FAST] 10s: … ceilOver=… climb=<原因>/ok<kbps>/own<n>/fail<kbps>@<s>s/<通過>-<失敗> lossFloor=…
[VIPLE-VR-ABR-FAST] ramp reason=hitch-try from=A to=B …   ／   cut reason=hitch-try-back from=B to=A …
[VIPLE-VR-ABR-FAST] hitch try <passed|more|lost|queue|cut|no-data>: A -> B kbps, hitches/s before=<p> after=<q> score=<s>[ (the line's own)][, next try near it in N s]
```
- `block=hitch-try`（新值）：正在往上試的一步，碼率固定、不做一般回升。`block=hitch` 照舊表示次數擋著；擋了 20 秒、這段時間沒有救不回的幀，就會往上試（看起來跟碼率有關時改成往下試一刀）。
- `climb=` 的第一段：次數擋著卻沒有在往上試的原因。`-`＝次數沒有擋著；`try`＝正在試；`trial`＝為體感往下試的途中；`lost`＝20 秒內有救不回的幀；`queue`＝在排隊；`cap`＝已經在上限；`down`＝次數像是碼率造成的，會往下試；`backoff`＝等加長的間隔（或上界以上照 slow-over 慢慢走）；`wait`＝還沒擋滿 20 秒或參考值還不夠；其餘同 `block=`（例如 `decode`、`quality`、`loss`）。
- `climb=` 其餘幾段：`ok<kbps>`＝試過、次數沒有變多的碼率，在它以下次數不擋一般回升（一般回升照舊每秒 0.5%，只到它為止）；`own<n>`＝記成線路本來就有的每秒次數（5 分鐘沒再確認就作廢，0＝沒有）；`fail<kbps>@<s>s`＝上次失敗的碼率、再試到它附近要隔幾秒（40→80→160，掉了幀的最多 600）；`<通過>-<失敗>`＝這一場的步數。
- `hitch try …`（新的一行，每一步有結果時印）：`passed`＝次數沒有變多，接著下一步時另有一行 `ramp reason=hitch-try`；`more`＝次數變多（before 與 after 差不多時是補包量多了 3 個百分點）；`lost`＝救不回的幀；`queue`＝排隊或塞車降碼；`cut`＝其他降碼。除了 passed，其餘都會退回上一階，還沒記成線路本來就有的 more 則退回這一輪的起點。`score` 小於 0＝次數看起來跟碼率無關（每差 1 是 2.7 倍的把握，−2 約 7.4 比 1 就記成線路本來就有的）。
- 更正 §VR-ABR-WAN-HITCH 那一節的「`block=hitch`：…擋了 20 秒仍然沒緩和（擋之前碼率剛加過的話是 90 秒），會照 loss-feel 的做法試降一刀」，改成：「擋了 20 秒仍然沒緩和：2026-12-17 起先看最近 60 秒的證據，次數像是碼率造成的就照 loss-feel 試降一刀（不再等 90 秒，而且只因為次數才試的那一刀只看次數判定），看起來無關或看不出來就往上試（§VR-ABR-WAN-CLIMB）。缺包比例那一條仍是擋之前碼率剛加過時等 90 秒。」

### §VR-PLAYER-BUF（影片模式緩衝）

### `[VIPLE-PLAYER-BUF]` —— 影片模式的緩衝與音軌缺口（§VR-PLAYER-BUF，2026-12-17）
[VIPLE-PLAYER-BUF] hold #<第幾次> at <影片秒> s: ahead=<s> s target=<s> s need=<Mbps> rx=<Mbps>[ (source too slow)]   ← 停下來存：還剩幾秒、要存到幾秒、影片需要的與收到的速率
[VIPLE-PLAYER-BUF] resume at <影片秒> s after <停了幾秒> s: ahead=<s> s of <目標> s need=<Mbps> rx=<Mbps>[ (queue full or end of file)]   ← 續播
[VIPLE-PLAYER-BUF] on screen: connection too slow, need=<Mbps> rx=<Mbps>[ (waiting for the first picture)]   ← 畫面上出現「連線太慢」的說明（一次停頓只印一次；括號＝跳轉後還在等第一張影像）
[VIPLE-PLAYER-BUF] no audio from <秒> to <秒> s: playing silence   ← 音訊時間戳有 0.5 秒以上的缺口，補同樣長的靜音
[VIPLE-PLAYER-BUF] the video jumps there too: skipping ahead to <秒> s   ← 影像與聲音一起跳了 10 秒以上（接起來的錄影），時間直接接過去
[VIPLE-PLAYER-BUF] the audio track has nothing after <秒> s yet (video read to <秒> s[, queue full]): playing silence   ← 影像已經讀到很後面、這一段沒有聲音（例如音軌比影像早結束）
[VIPLE-PLAYER] 10s … | hz=<Hz>[ (approx)] | need=<Mbps> holds=<n> (<s> s)   ← 10 秒行尾新增：影片需要的速率、這個視窗續播過幾次與一共停多久（還停著的不算）
[VIPLE-PLAYER] the connection to the PC was lost / the connection to the video was lost (<原因>)   ← 從最後讀到資料起重試 60 秒以上仍不通，播放器以 rc=3 結束，續播位置保留
[VIPLE-PLAYER-DETECT] picture analysis starts after <秒> s   ← 判斷 VR 格式的第二條連線開始抓畫面（先讓播放存 4 秒、或連線快一倍以上、或等滿 20 秒）

### §VR-SINGLE-TILES（Linux 單卡、Windows runtime 路徑單卡的注視點分塊）

下面寫「Linux 單卡」的各行，Windows 走 runtime 路徑的單顯卡場次也會印（HEVC 與 AV1 同一份）；走 SteamVR 的場次仍由 driver 分塊，看 `[VIPLE-VR-FOVEA] tiles: …`。

- 加在「`[VIPLE-VR-FOVEA]` 每眼兩塊影像（§VR-FOVEA-TILES）」那一節：- server `[VIPLE-VR-FOVEA] single encoder tiles: <tw>x<th> per tile, encodes <W>x<H> (full views on top, gaze tiles below; render <rw>x<rh> per eye, gaze=<0|1>)`（§VR-SINGLE-TILES，Linux 單卡）：擷取端建立時印，出現＝這一場由單一編碼器分塊。換顯示卡重建時會再印一次。
- 交給遊戲的建議算圖尺寸看 `[VIPLE-VR-RSCALE] render <w>x<h> per eye …`（§VR-RSCALE-RT；2.1.55 以前是 `[VIPLE-VR-FOVEA] single encoder tiles: render …`／`[VIPLE-VR-DUAL] render …`）。
- server `[VIPLE-VR-FOVEA] single encoder tiles: capture <W>x<H>, left eye x=<n> w=<n>, right eye x=<n> w=<n>[ (one eye only: both eyes show it)]`：匯入擷取環時印，兩眼各在原圖的哪一段。
- server `[VIPLE-VR-FOVEA] single encoder tiles: the game renders <w>x<h> per eye, not the negotiated <rw>x<rh>; gaze tile scaled from a <w>x<h> crop`（warning，每場一次）：遊戲沒照建議的尺寸算圖，注視點那塊不是原生 1:1。
- server `[VIPLE-VR-FOVEA] single encoder tiles unavailable on device <n>: <原因>`（error）：設不了分塊（例如舊的 PTX），編碼器當作開不起來。
- server `[VIPLE-VR-FOVEA] foveation off: this session's encoder only does tiles and they do not apply (…; render scale <N>%) - sending whole pictures`（Linux 單卡）：client 要注視點，但分塊關著或算圖不到串流的 1.25 倍，這一場編整張。
- server `[VIPLE-VR-FOVEA] foveation off: the client cannot show foveation tiles (client asked <N>%)`（Linux 單卡）：client 沒宣告懂分塊（0x80），編整張。
- server `[VIPLE-VR-GAZE] single encoder tiles: originL=(x,y) originR=(x,y) of <rw>x<rh> tile <tw>x<th> gaze=<0|1> valid=… stale=… moves=… clamped=…`：Linux 單卡每 10 秒一行，欄位同一卡一眼的 `dual tiles:`。

### §RELAY-WS-RATE（中繼 WebSocket 碼率）

- 建議放在「### `[VIPLE-RES]` / `[VIPLE-NAT]` / `[VIPLE-FRUC]`（啟動階段）」附近，新增一節：### `[VIPLE-RELAY-RATE]`（host，§RELAY-WS-RATE，2026-12-17）
- `[VIPLE-RELAY-RATE] start: host->relay WebSocket|UDP, relay->client WebSocket|UDP (or an older client), N kbps, limit M kbps (adaptive|fixed bitrate: climbs faster, still drops on congestion|this encoder has to be rebuilt to change the bitrate: staying at the start value)`：經中繼、至少一段走 WebSocket 的平面場次開始照實測調碼率。N＝起跑值，M＝使用者的碼率（編碼器的份額）。隧道晚建好，或 host 的 UDP 送失敗退回 WebSocket 時會再印一次。最後一種括號是改碼率必須重建的編碼器（AMF、MediaFoundation、VAAPI、Vulkan、VideoToolbox、QuickSync 的 AV1），整場停在 N；QuickSync 的 H.264／HEVC 2.1.196 起也照實測調。
- `[VIPLE-RELAY-RATE] <事件> A -> B kbps (rtt 基準+多出來 ms[, client lost N], congested at P, limit M)`：碼率變動。事件：`climb` 一輪乾淨加 25%；`probe` 在塞車點附近往上試 6%；`resume` 排空後回到量到的容量的 85%；`cut-delay` 往返時間變長；`cut-stuck` 小降之後還在排；`cut-queue`／`cut-drop` host 自己的送出佇列卡住／已經丟；`cut-loss` client 回報缺包；`rebase` 線路變遠、重新取基準。`congested at 0`＝還沒塞過。
- `[VIPLE-RELAY-RATE] 10s: N kbps (limit M, congested at P), tunnel sent T kbps, queue max Q ms (now K KB) dropped D, client lost L, rtt 基準+max X ms, cuts C (F to the floor), fec as usual|1 parity|off`：每 10 秒一行。`tunnel sent` 含 FEC、聲音與控制；`dropped` 只算 host 自己的佇列；`client lost` 已扣掉那些。健康的場次 dropped 與 client lost 都是 0。
- 改寫第 50 行的 `[VIPLE-RES] final` 格式：結尾 `[, capped]` 改成 `[, relay start, limit N]`（經中繼的 WebSocket：K 是起跑值，N 是使用者要的碼率；`[VIPLE-RES] bitrate A -> B` 那一行同樣）。
- client `[VIPLE-NAT] WebSocket carrier to the relay - starting at N kbps, the host adjusts it up to M kbps (an older host stays at the start value)`：取代 `[VIPLE-NAT] capping bitrate A -> B kbps for WS tunnel`。
- 已移除：host 的 `[VIPLE-NAT] host sends over the relay WebSocket: bitrate A -> B kbps (capped while the tunnel carrier is WS)`（改由 `[VIPLE-RELAY-RATE]` 取代）。

### §VR-PLAYER-PIN、§CM-TASK-GATE

| `[VIPLE-PLAYER-PIN]` | `streaming/player/playersession.cpp`、`streaming/player/mediapipeline.cpp` | 影片模式讀主機分享的檔案時固定驗證主機憑證（§VR-PLAYER-PIN，2.1.28）。`the PC proved it holds its saved certificate (<第幾張> of <幾張>)` ＝ 驗過；播放與畫面分析各開一次，會有兩行。`the PC did not prove it holds its saved certificate, or the connection broke (tried N)` ＝ 對方不是配對的那一台，或握手途中斷線，影片不開。`no saved certificate for this PC; not connecting to it` ＝ 電腦已從清單刪除、端點也沒有記錄。`this device's clock is outside the validity period of the PC's certificate` ＝ 裝置或主機的時鐘不對，接著一定驗不過。`the PC is NOT verified for this video: <原因>` ＝ 主機換過自己的憑證而 FFmpeg 驗不了，照舊不驗 |
| `[VIPLE-CM-TASK]` | `backend/computermanager.cpp` | 背景的加入電腦／配對工作做完時，電腦清單（`ComputerManager`）已經收掉（§CM-TASK-GATE，2.1.28；以前這裡會當掉）。`the computer list was closed, dropping the result for <位址>` ＝ 命令列 `list`／`pair` 結束或關程式時正常會有。`pairing finished after the computer list was closed - the certificate is not saved` ＝ 配對在關程式的途中才完成，憑證沒存到，要重新配對 |

### 補幀的場次狀態（§FRUC-SESSION、§FRUC-ONE，2.1.197 起；規則在 `streaming/frucsession.h`、Android `FrucSession.java`）

補幀只剩主機協力一種。補不了的場次一律改收完整幀率，不會停在一半又沒有補。

- `[VIPLE-FRUC-SRV] state A -> B (reason=<原因>, host fps N[ -> M, change #K])`（桌面 `flatmvstore.cpp`、Android `FrucRenderer.java`）：狀態改變時一行。
  狀態：`waiting` 等主機的向量、`running` 補幀中、`observing` 停一下看改收完整幀率後正不正常、`stopped_full` 這一場不補、收完整幀率、`stopped_half` 完整幀率也跟不上，退回一半直接顯示、`user_paused` 使用者按快速鍵關掉、`resuming` 再打開、等主機改回一半。
  原因：`host_unsupported`、`host_too_old`（2.1.27 以前）、`host_refused`、`yuv444`、`pyrowave`、`headset_desktop`、`client_platform`、`renderer_cannot`、`init_failed`、`no_vectors`、`vectors_missing`、`host_busy`、`warp_too_slow`、`render_slow`、`cannot_keep_up`。
  `headset_desktop`（§FLAT-SYNTH）代表頭盔面板更新率不適合或量不到（低於 90 Hz、奇數、主機上限或手動幀率太低、XR video 不可用）；手動幀率太低時只改收完整幀率、不提示。
- `[VIPLE-FRUC] not interpolating this session (reason=<原因>): asking the host for the full N fps`：開場前或解碼器建好後就知道補不了。
- `[VIPLE-FRUC-SRV] the host did not accept flatFrucSrv (host reason: disabled|codec|capture|platform|vr|…)`：主機在 `/launch` 拒絕；接著改收完整幀率。
- `[VIPLE-FRUC] renderer '<名稱>' cannot interpolate this stream (format 0x…, reason=<原因>)`：選到的渲染器沒有補幀那一段。
- `[VIPLE-FRUC-SRV] 10s window over the limit (reason=… state=…): shown=S/T arrived=A gap_p95= expected_ms= arrival_p95= warp_p95= vectors=`：這 10 秒超標；連續兩窗才會停。
- `[VIPLE-FRUC-SRV] host stopped computing motion vectors (<說明>, reason=fps|cost, load=N%)`：主機自己停算。
- `[VIPLE-FRUC-SRV] host resumed server-assisted interpolation after N ms - motion vectors are flowing again`：主機的停用旗標消失；這一場 client 不會自動恢復，只是主機又開始送向量。
- `[VIPLE-FRUC-SRV] still receiving well below N fps after asking for it: asking again (k/3)`：請主機改送完整幀率之後，連續 3 秒實收不到七成，再請一次。
- `[VIPLE-FRUC] interpolation on|off: SwapChain max frame latency set to 3|1`（D3D11）、`[VIPLE-FRUC-QUEUE] showing the host's frames directly: skipped N to drain a full present queue (M swapchain images)`（Vulkan）：
  停補後每張只排一次，把多出來的排隊拿掉。
- `[VIPLE-FRUC] D3D11 gate (first frame): enable= vrFlags= planned= negotiated= ready= initFailed= paused=`：每個 D3D11 渲染器第一張畫面一行，看補幀差哪個條件。
- `[VIPLE-FRUC] showing the frame interpolation notice (reason=<原因>)`：畫面上跳出「為什麼沒有補幀」；主機類的原因同一台主機每次開 client 只講一次。
- `[VIPLE-FRUC-MIGRATE] v4: backend A -> B, triple a -> b, bitrate X -> Y (was the old default)|(kept)`、`unknown backend N -> M`：舊設定換成只有主機協力的那一套；沒有東西要換時不印。
- host `[VIPLE-FRUC-SRV] client takes the full frame rate (N fps, opened at M): motion estimation paused`、`client back to N fps: motion estimation resumed`：client 改收完整幀率時停算向量。
- host `[VIPLE-FRUC-SRV] frame interpolation not offered: the current encoder or capture gives no picture to the motion estimator (reason=capture)`：軟體編碼、NVFBC 給不出向量，能力裡就不報。
- host `server motion field …, from a half-size picture`：內顯，或獨顯大於 2560×1440 時，縮一半再估。
- `[VIPLE-RATIO10] mode=OFF` 也包含停補與暫停；`server_fps` 是主機現在應該送的幀率。

### 頭盔平面補幀（§FLAT-SYNTH，2026-12-27）

頭盔虛擬螢幕的平面場次（`DT_XR_DESKTOP`、非 Android、非 NetBench、非 `--vr-host-action`）走這條：主機只送面板更新率的一半
（144→72），頭盔用 FlatMv 的動態向量由最新一張往前推補出中間那一格。一律兩倍，不用三倍與「較低延遲」，也不改寫使用者存的設定。
開場的決定看上面的 `[VIPLE-FLAT-SYNTH] plan:`；不能補時是 `[VIPLE-FRUC] not interpolating this session (reason=headset_desktop)`。
提示不是畫面疊層，而是 `[VIPLE-FRUC] showing the frame interpolation notice (reason=…)` 之後的頭盔 `showToast`（約 6 秒）。

- §FLAT-OCCLUDE（2026-12-27）：主機向量有六成以上的格子在動（鏡頭在轉）時，補幀把不動的部分當前景：角色與介面的邊緣不被背景蓋掉，
  也不把它們的碎片拖進背景。沒有新的 log；離線核對用 `--vr-dump-slots` 的 `.mv`。
- 照主機節拍補（真的影像也往前推）只在最近約 2 秒有 6.5% 以上的影像是重複的（`static`／`recv`，例如 60 送 72）時才用；遊戲偶爾重複一張不算。
- `[VIPLE-FLAT-SYNTH] active: <w>x<h> grid=<gw>x<gh> path=yuv|rgb period=<ms>`：這一場第一次補成功。`path=yuv` 直接讀解碼器的
  影像畫（8-bit 4:2:0 SDR），`rgb` 先畫成整張 RGB 再補（HDR、10-bit）。之後停補與恢復各印一行 `stopped`／`resumed (state=…, reason=…)`；
  `<步驟> failed - flat synthesis off for this session` 是補幀資源建不起來，主機會改送完整幀率。
- `[VIPLE-XR] 10s video` 行尾 `| flat synth vec=N static=N low=N none=N k=X hold=N slow=N`（只有這種場次有）：這 10 秒的真實影像各有幾張
  帶可用的向量（會補）、主機說畫面靜止（不必補，重複真的那張）、向量不可信、沒有可用的向量；`k` 是一個顯示格推幾個向量
  （內容跟主機一樣快時 0.5，60 fps 的內容用 72 送時約 0.42。內容比主機慢時，每張影像另外先推「主機送出時內容已經過了多久」，
  最多推到 1.25 個向量；這時時間軸照主機的節拍排，每張固定兩格）；`hold` 是重複的影像接著上一張往前推的張數（退回原位會抖）；
  `slow` 是內容太慢（約 43 fps 以下，例如影片）而不補的張數。

### 補幀 renderer（§SWAPCHAIN-WATCH、§FRUC-VIDEO-RECT）

| `[VIPLE-VKFRUC-SWAPCHAIN] <位置> returned N: swapchain (WxH) no longer matches the window; …`、`… window is minimized (surface 0x0), waiting until it is visible`、`… unusable for N ms (K attempts), recreating the renderer (recent recreations: R)`、`swapchain works again, no recreation needed` | client `vkfruc.cpp`、`swapchain_watch.h` | §SWAPCHAIN-WATCH：acquire 或 present 回報 swapchain／surface 已失效。持續 500 ms 才請 session 重建 renderer（短時間內重複時拉長為 1／3／10 秒），最小化時等看得到再算。縮放視窗時出現第一種後面接 `works again` 或 session 自己的重建是正常的；一直重複 `recreating` 才是問題 |
| `[VIPLE-FRUC-SRV] low-confidence vectors: repeating the current\|previous frame (Vulkan\|D3D11, extrapolate\|interpolate)` | client `vkfruc.cpp`、`d3d11va.cpp` | 主機協力補幀第一次遇到信心不足的向量（快速轉視角、轉場），這一張改成重複真幀；每次執行只寫一次。低延遲模式（extrapolate）要是 `current`，內插要是 `previous` |
| `[VIPLE-FRUC-SRV] using server-assisted interpolation (interpolate\|extrapolate, no added latency, ratio=2x\|3x) WxH on Vulkan device '...' (vendor 0x....)` | client `vkfruc.cpp` | §FRUC-SRV-3X：Vulkan 主機協力啟動時的模式與倍率（`ratio=2x` 或 `3x`；畫面目標低於 90 fps 時退回 `2x`） |
| `[VIPLE-FRUC-SRV] client 10s: vectors=… kbps=… interp_used=… interp_lowconf=… interp_blend_fallback=… ratio=2x\|3x interp_per_frame=… gpu_ms=… gap_p95=… expected_ms=… decode_err=… static=…` | client `flatmvstore.cpp`、Android `FlatMvStore.java` | §FRUC-SRV-3X：每 10 秒一行統計。`ratio` 是目前有效倍率，`interp_per_frame` 是該 10 秒內平均每張真實畫面補了幾張（2x 約 `1.00`、3x 約 `2.00`）。Android 這行沒有 `interp_per_frame`／`gap_p95`／`expected_ms`，但有 `ratio=2x\|3x`（實際呈現倍率）；每輸出幀預算跟著倍率走（三倍 1/3、兩倍或降級後 1/2）。§REVIEW-1224 P8-3：Android 另有 `vec_ms=中位數/p95`（每張解向量花的毫秒；畫面先交給解碼器才解，這段時間不再算進畫面的延遲）、`vec_wait`（影像到了向量還沒解完、等了一下的張數）、`vec_late`（等 2 ms 還沒好、當作沒有向量改用平均的張數；正常兩個都是 0）。§REVIEW-1224 P8-1：Android 的 `still_skip` 是畫面沒有變（或信心不足）連續四張以上、補幀沒有算也沒有送的真實畫面張數，這些也算在 `interp_used`／`interp_lowconf` 裡；停在桌面或選單時應該接近 `vectors`，遊戲跑滿串流幀率時是 0 |
| `[VIPLE-FRUC-SRV] frames arrive slower than the target (p95 … ms, mean … ms, target … ms, decoder took … fps, state=…)`／`frames arrive on time again (…)` | client `flatmvstore.cpp` | §FRUC-SRV-AUTO-SPLIT（2.1.164）：收到的幀本來就比目標慢，只在轉變時各記一行、不停用協力補幀。以前會印 `reason=host_frames_slow` 停用，還有 `retry deferred`，兩個都不再出現 |
| `[VIPLE-FRUC-SRV] TRIPLE -> DUAL (ratio=2x, srv_warp mean=…ms > …ms threshold, 30 frames)`／`DUAL -> TRIPLE (ratio=3x, srv_warp mean=…ms < …ms threshold, N frames)` | client `vkfruc.cpp`、Android `FrucRenderer.java` | §FRUC-SRV-3X：主機協力三倍下兩次 `srv_warp` 的時間連續 30 幀超過預算（主機每張間隔的 75%、Android 100%；2.1.133 前是輸出幀間隔的 50%）時降成兩倍（補一張於 t=1/2，主機改送 1/2 幀率；2.1.133 前主機仍送 1/3）；負載回落並過冷卻時間後升回三倍。Android 用同一個 `[VIPLE-FRUC-SRV]` 前綴（logcat tag `FRUC`），量測是 60 幀 ring 的 timer query（沒有 timer query 時用 glFinish 取樣：先每幀、平均視窗滿了之後每 8 幀；只量第一張再乘張數），升回要 300 幀（glFinish 取樣時 40 筆）且不在 30 秒冷卻內 |
| `[VIPLE-FRUC-SRV] triple session configured (ratio=3x, output N fps)` | Android `FrucRenderer.java` | §FRUC-SRV-3X：Android 這一場以三倍起算（主機送 1/3 幀率、畫面目標輸出 N fps）；只會在勾了三倍且設定幀率 ≥ 90 的場次出現一次 |
| `[VIPLE-FRUC-SRV] request host fps N (1/R of the output, <原因>, change #K)` | Android `FrucRenderer.java` | 狀態機要求主機改送幀率時一行（停補改完整幀率、三倍降級改回 1/2、恢復改回 1/3 都走這裡）。`ratio` 與 `R` 是請主機送輸出幀率的分之一；`change #K` 是這一場第幾次改。`request host fps N failed: …` 是改幀率訊息送不出去 |
| 同一行的 `change #K` | client `d3d11va.cpp`、`vkfruc.cpp`、`flatmvstore.cpp`、Android `FrucRenderer.java` | §FRUC-3X-HOSTFPS（2.1.133 起）與 §FRUC-SESSION：三倍場次降成兩倍時請主機改送 1/2、升回時改回 1/3；停補時改送完整幀率，恢復時改回原本的倍率。三倍降回最多 3 次；輸出維持目標幀率。`TRIPLE -> DUAL` 的門檻 2.1.135 起是主機每張間隔的 75%（40 fps＝18.75 ms）、Android 90%（22.5 ms；2.1.133～134 是 50%），Android 開場 8 秒內不判斷（結束時印 `warm-up over: srv_warp mean=…`），之前是輸出一張間隔的 50% |
| `[VIPLE-FRUC-SRV] video area in the WxH interpolation texture: x,y - x,y (window WxH, stream WxH)` | client `d3d11va.cpp` | §FRUC-VIDEO-RECT：影片在補幀貼圖上的範圍（視窗比例跟串流不同時四周是黑邊），向量以這個範圍換算；範圍改變時才寫 |
| `[VIPLE-FRUC-SRV] interpolation texture resized AxB -> CxD (window WxH) in N ms`／`interpolation texture resize AxB -> CxD failed (N ms) - keeping the old one` | client `d3d11va.cpp` | §REVIEW-1224 P6-8：串流中把視窗放大，補幀貼圖跟著放大一次（尺寸 250 ms 沒有再變才做；縮小不做）。`N ms` 是繪製執行緒停在這裡的時間。失敗時這一場不再試同樣大或更大的尺寸 |
| `[VIPLE-FRUC-SRV] could not create the second interpolation texture at start\|when returning to three times - staying at two times` | client `d3d11va.cpp` | §REVIEW-1224 P6-9：三倍補幀的第二張輸出配不到顯示記憶體，這一場改補兩倍（主機改送 1/2 幀率） |
| `[VIPLE-VKFRUC] <位置>: vkAcquireNextImageKHR failed (N) (#M)` | client `vkfruc.cpp` | 拿不到 swapchain image，而且不是 swapchain 失效（例如裝置遺失）。前 3 次與之後每 600 次寫一行；取代原本各路徑的 `acquire interp imgA failed`、`K.3 AcquireNextImage(A) failed` |

### 主機端（重放保護、重連放開按鍵、送出期限、收檔身分）

| `[VIPLE-CTRL-REPLAY]` | **host** `stream.cpp`（規則 `control_replay_window.h`） | 加密控制訊息重放或過舊而被丟掉（warning）：`dropped <n> control packet(s) since the last line: replayed\|stale seq=<序號> newest=<最大序號> via=enet\|quic total=<這一場累計> id=<stream id>`。第一次馬上印，之後每 10 秒最多一行。只丟那一則，場次不會因此結束；只有 V2 加密的 client 有這道檢查。**一般場次不該出現**：`replayed`＝同一則來了兩次；`stale`＝比最新的舊 65,536 則以上，出現代表視窗不夠大或 client 的序號亂掉 |
| `[VIPLE-INPUT]`（重連放開） | **host** `input.cpp`（規則 `held_inputs.h`） | `control reconnect: released keys=<n> buttons=<n> pads=<n> contacts=true\|false rawPad=true\|false`：控制連線重連或被同一個 client 接手，放開這一場斷線前經舊連線按著的輸入。每次重連印一行，全是 0 表示當時沒按著東西；斷線期間經 QUIC 按下的不算在內。場次第一次連線不印 |
| `[VIPLE-NAT]` §P4-TUNNEL | client `session.cpp` | 私網目標被路由判定要走 VPN／通道。2.1.29 起帶 `介面 MTU <n>，packetSize <n>`（§P4-TUNNEL-MTU）：MTU 1280 多半是 WARP 真的把私網收進通道（使用者的 split tunnel 設定）；≥1400 才是 2.1.14 修掉的 PPPoE 誤判那一類 |
| `[VIPLE-INPUT]`（Samsung 鍵） | Android `Game.java` | `SemWindowManager not present (non-Samsung); meta key capture skipped`：非 Samsung 裝置每個行程只印一次（§LOG-SEM-QUIET；原本每次暫停印整串堆疊） |
| `[VIPLE-LOGDROP]`（整場錄製） | Android `LogcatRecorder.java`／`RecorderFiles.java`／`LogcatMerge.java` | `recorder started`：串流畫面開啟、開始把自己的 log 錄進私有檔案（§LOGDROP-REC）。上傳內容裡的 `recorder dropped N bytes …` 表示整場超過約 1.3 MB、中段丟了 N 位元組；`logcat gap: system buffer rotated between the session-start recording and session end` 表示錄製檔與結束當下的 logcat 沒有重疊；`above: recorded by the crashed process` 之上是當掉那個行程錄的內容 |
| `[VIPLE-BCAST-GATE]` | **host** `stream.cpp` | `a broadcast thread was still sending a packet of this session after 3 s; continuing, the session object is kept until that packet is done`（warning）：收場時廣播執行緒還卡在這一場的送出裡。單一路徑的送出都有期限，正常不會出現；出現時先看隧道（relay）或 log 磁碟有沒有卡住 |
| `[VIPLE-BCAST-STALL]`（VR） | **host** `stream.cpp` | 新增一行：`vr: the client has not asked for a recovery within 1000 ms after frames were cut; keyframe requested (frame <idx>)`——VR 的幀被截斷、出口恢復 1 秒後 client 還沒要求恢復，主機補要一張 IDR。client 正常回報 LOSS 時不會出現 |
| `[VIPLE-XFER]`（host 收檔） | **host** `file_transfer.cpp` | `pick_upload bound … as=signed-in user\|self`：用誰的身分寫檔。Windows 服務有人登入時應該是 `signed-in user`。失敗時 `open_for_receive failed (ext=<副檔名> name_len=<n>) as=… err=<Windows 錯誤碼或 errno>\|(could not act as that user)`；`err=5` 是那個使用者沒有寫入權限，`err=80` 是同名檔剛好冒出來。另有 `bind_pick_target: cannot use the Downloads folder …`、`could not delete the partial file …` |
- 改寫 §BCAST-GUARD 那一節：`blocked` 與 `send unblocked` 兩行 2.1.28 起 VR 也會帶 `; <n> frame(s) cut at the send deadline`；段末「VR 只印這一行，不降、不要關鍵幀」改成「VR 不在主機端降碼；被截斷的幀由 client 回報後恢復，1 秒內沒有回報時主機補要一張 IDR」
- 改寫 §VIDEO-SEND-DEADLINE 那一節：「VR 不限期（照舊等到送得出去），這一段不出現。」改成「2.1.28 起 VR 的單一路徑也有同樣的期限（原本不限期，出口塞住時會卡住所有場次共用的影像執行緒）。」

- 這一批也有改既有段落的說明（§VR-ABR-WAN-HITCH 的 `block=hitch` 改成先看證據再決定往上或往下試；§BCAST-GUARD、§VIDEO-SEND-DEADLINE 2.1.28 起 VR 的單一路徑也有送出期限；`[VIPLE-RES] final` 經中繼 WebSocket 時結尾改成 `[, relay start, limit N]`；client 的 `[VIPLE-NAT] capping bitrate … for WS tunnel` 改成 `WebSocket carrier to the relay - starting at N kbps…`），以本節為準。

## 2.1.28 三項功能（2026-12-17）

### §DUAL-RULES（雙顯卡判斷）

- 改（約 3579 行）：`[VIPLE-VR-COMPAT] frames paused appid=<id> step=<dual|runtime> for <n> s (game submitting=<yes|no|unknown>) - waiting up to <10|120> s`（一卡一眼兩眼同停原本 30 秒，現在 120 秒）
- 刪（約 3584、3585 行）：`not launching appid=<id>: … (on the cannot-start-in-VR list for this platform)` 與 `reason=this game is not suited to one GPU per eye (…)`；outcome 的 `checks=vr_unlaunchable` 與行尾的 `single=<fps>` 也不再出現
- 改：`[VIPLE-VR-DUAL] client mode=<auto|on|off>`（拿掉 perf_fallback=）
- 改：`[VIPLE-VR-DUAL] decision <dual|single> appid=<id> code=<0–11> reason=<…>`，code 是 VipleVr.h 的 VIPLE_VR_DUAL_UNAVAIL_*（兩張卡時是 0）；/resume 時 reason 以 `/resume keeps the running session's …` 開頭
- 改（約 3777 行）：AV1 單卡的場次，`decision single` 的 reason 現在是「改成 HEVC 也用不成兩張卡」的真正原因，不再是 needs HEVC（client 沒提 HEVC 一幀兩張時是 code=10）
- 改：`[VIPLE-VR-DUAL] GPUs: <n> NVIDIA, one GPU per eye <possible|only when the headset chooses On|not possible> (<原因>)`
- 改：`[VIPLE-VR-DUAL] layer profile for appid=<id>: no known settings - trying …`（原本是 not on the list - …）
- 新：`[VIPLE-VR-COMPAT] second GPU hot appid=<id>: <溫度或降頻> - keeping two GPUs (measurement only)`（warning，每場最多一次）與 `[VIPLE-VR-COMPAT] second GPU cooled down appid=<id>`（每場最多一次）；取代 dual_overheat 的退回
  **2.1.90 起預設不讀（§VR-THERMAL-POLL）**：要 `vr_dual_thermal_log = enabled` 才有這兩行，打開後每 10 秒讀一次；開場的 `[VIPLE-VR-DUAL] GPU temperature watch on (every 10 s)／off (vr_dual_thermal_log is disabled)` 看得出有沒有在讀。原因：NVML 每讀一次，第二張卡正在畫的那一張會多花約 10 ms。
- 改：`[VIPLE-VR-COMPAT] dual not splitting appid=<id>: <n>% of draws for one eye, <n>% on one GPU (…) - both GPUs draw most of the picture; keeping two GPUs`（warning，每場一次，只記錄）
- 刪：`[VIPLE-VR-COMPAT] dual vs single: …`、`single-GPU baseline …`、`skipping single-GPU baseline …`、`dual_slower …`
- 新：`[VIPLE-VR-COMPAT] failure not recorded appid=<id> check=<…>: development fault injection is configured (<設定值>) reason=<…>`（warning）
- 新：`[VIPLE-VR-COMPAT] old one-GPU-per-eye failure records (vr_dualgpu_state.json) are no longer used; kept as vr_dualgpu_state.json.migrated`（只有第一次啟動而且有舊檔時）；取代 `migrated <n> … record(s)`
- 新：`[VIPLE-VR-DUAL] could not open the two encoders after <n> attempts; trying both on the first GPU`（error），接著 `one GPU per eye failed on the second GPU: the encoder on the second GPU could not be opened after <n> attempts` 或 `step=wait-runtime result=fail reason=the encoder on the second GPU …`，再改一張卡重開
- 改：等 runtime 逾時而遊戲還在跑：`the game opened but did not enter VR; it may need to be operated on the host desktop first`（兩個平台同一句）

### §DUAL-BFAIL（第二張卡故障接手）

- **§DUAL-BFAIL（一卡一眼的 layer：第二張卡中途壞掉、第一張卡當場接手；layer.log，2026-12-17）**
- [VIPLE-DUAL-BFAIL] [injected, ]second GPU out of memory|not responding|device error: <在哪裡> (VkResult <n>) → 第一張卡接手兩眼[（不等第二張卡）]   ← 發現第二張卡出錯；injected＝開發用注入
  §DUAL-BFAIL-RING（12-18）：擷取環／縮放暫存圖記憶體不足時先看「多 pass：建擷取環失敗（…第 N 次，1 秒後重試）」，持續 10 秒（還沒送出過畫面時放寬到 30 秒）、失敗 5 次才出現上面這行（where＝capture images／scaling image）
- [VIPLE-DUAL-BFAIL] 第二張卡切斷：<n> 筆還沒做完的提交不等、不讀回；延後的 <n> 筆銷毀不做，它的物件留到行程結束   ← 只有卡住或回錯誤時
- 停用分眼：<原因>，這個裝置退成單卡直通（程式照跑）   ← 所有停分眼都有（原本的字改短）
- [VIPLE-DUAL-BFAIL] 第一張卡接手：停分眼之後 <ms> ms、擋掉 <n> 幀，送出第一對兩眼都由第一張卡畫的畫面 tick=<n>[（等到上限：有 command buffer 一直沒有重錄，右眼可能不完整）]   ← 通常幾十毫秒、1～3 幀；出現「等到上限」要查
- [VIPLE-DUAL-BFAIL] 底下還有第二張卡壞掉後留著的裝置：instance 也留到行程結束   ← 遊戲關 instance 時
- [VIPLE-DUAL-BFAIL] 收場：第二張卡的錄製執行緒 2 秒沒有做完，留給行程結束
- 多 pass：停分眼，右眼的擷取搬到第一張卡，重新連線（epoch=<n>）   ← 取代停分眼時的「擷取連線中斷」，不再等 0.5 秒
- [VIPLE-WD] … 等 b_fence <秒> s   ← 看門狗：那條執行緒在等第二張卡做完，滿 3 秒會自己放出來
- [VIPLE-VR-DUAL] server command stop-split|verify-now seq=<n> reason=<原因> [<說明>]   ← layer 收到 server 的命令
- [VIPLE-VR-DUAL] 不認得的命令 cmd=<n> seq=<n>，略過 / server 的訊息解不開（<原因>，<n> bytes），略過 / server 關了控制連線，之後不再收命令   ← 合計前 8 次
- [VIPLE-VR-DUAL] 開發用故障注入：停分眼|停送擷取幀|第二張卡裝置遺失|第二張卡卡住|第二張卡配置失敗，分眼開始後 <秒> 秒；到時間另有一行「開發用故障注入開始」
- [VIPLE-VR-IPC] layer command seq=<n> cmd=<1 核對|2 停分眼> reason=<原因> (<說明>) -> <n> layer(s)[: no layer of this game is connected, dropped]   ← sunshine.log
- [VIPLE-VR-IPC] layer command seq=<n> to pid=<n> failed: <錯誤>[; no further commands to this connection]   ← sunshine.log，對方沒在讀或剛斷線
- [VIPLE-DUAL-VERIFY] layer pid=<n> result=same|converged|second GPU wrong|first GPU stale|unsure|not possible worst_block=<0～255> bad_blocks=<n>% frames=<n> (<說明>)   ← sunshine.log，一次核對的結果
- `[VIPLE-VR-DUAL] layer pid=… stopped splitting the eyes mid-session: <原因>` 新增原因：the second GPU is out of memory（7）、the second GPU reported an error（8）、the second GPU stopped responding（9）
- [VIPLE-VR-IPC] disarmed … 行尾多 layer_verify=<n> layer_commands=<n>

### §DUAL-REBAR（第二張卡沒有 ReBAR 的小 BAR 保護）

- `[VIPLE-DUAL-BAR] CPU-visible video memory: first GPU <n> MB of <總量> MB (resizable BAR <on|off>), second GPU <n> MB of <總量> MB (resizable BAR <on|off>)`（雙卡 layer，建立第二張卡裝置時印一次）
- `[VIPLE-DUAL-BAR] second GPU: <size> MB block placed in system memory (reason=<too-big|nearly-full|out-of-memory>, used <n> of <n> MB)`（雙卡 layer，前 8 次印、之後每 64 次印一次；`too-big`＝單塊 > 小 heap 的 1/4，`nearly-full`＝累計超過 3/4，`out-of-memory`＝小 BAR 配置失敗後改放系統記憶體）
- `[VIPLE-VRAM] 繪圖層 <寬>x<高>（N 個 attachment，只寫深度|小張，第 N 幀）兩張卡都畫：可能只畫一次，不延後`（§DUAL-ONCE，2.1.76 起，最多 8 行）：沒有 color attachment 或每張都不大於 1024 的繪圖層不套「只在第一張卡畫」的規則（快取的陰影圖、查表貼圖只畫一次，第二張卡之後讀到會是空的）。每 30 秒統計行多了 `｜只畫一次的照畫=<次數>`。
- `[VIPLE-VRAM]`（每 30 秒）結尾新增 `｜B 放系統記憶體 <n> 塊 <m> MB、小 heap 用 <k> MB`
- 開發測試開關：`VIPLE_TEST_B_BAR_MB=<n>`（把第二張卡的小 BAR heap 當成只有 `<n>` MB，方便在沒有 ReBAR 的測試機驗證換型別路徑）

### §DUAL-VRAM-RESERVE（第二張卡顯示記憶體預留、佔位與系統記憶體溢出）

- `[VIPLE-DUAL-HOLD] second GPU: holding <n> MB for the capture images`（雙卡 layer，第二張卡建好裝置時預先佔位，以及配完擷取環／縮放暫存圖後佔回 64 MB；失敗改印 `could not hold <n> MB (VkResult <r>), continuing without it`，不當成錯誤）
- `[VIPLE-DUAL-HOLD] released <n> MB (<why>)`（雙卡 layer，配擷取環／縮放暫存圖之前、停分眼與關裝置前釋放佔位；前 8 次印，之後不印）
- `[VIPLE-DUAL-RING] <w>x<h> capture images made ahead: first GPU <n> of 2 formats (<MB>), second GPU <n> of 2 formats (<MB>)`（§DUAL-RING-EARLY，雙卡 layer，第二張卡的裝置建好時印一次：照 server 下發的每眼尺寸（設定裡的 `VIPLE_MIRROR_EYE_PX`）在兩張卡把兩種環格式的擷取影像先建好。不是 2 就接著印 `<first|second> GPU: could not make all of them ahead (<step> VkResult <r>), the rest will be made at the first frame`。尺寸太大放不進 layer 自己留的量時印 `capture images not made ahead: …`。開發開關 `VIPLE_MIRROR_RING_EARLY=0` 可關）
- `[VIPLE-DUAL-RING] released the capture images made ahead that were not needed: first GPU <MB>, second GPU <MB> (the capture ring is in place)`（擷取環就位後放掉沒用到的那種格式與別的裝置建的；關裝置、停分眼、第二張卡故障時是 `<first|second> GPU: released <MB> of capture images made ahead (<why>)`）
- `[VIPLE-DUAL-RING] <first|second> GPU: could not make <w>x<h> capture images (<step> VkResult <r>, VRAM in use / budget MB: …), using the <w>x<h> ones made ahead and scaling`（遊戲要的尺寸跟先建好的不同、現在又配不到：改用先建好的、每幀縮放。之後照換尺寸的規則再試）
- `[VIPLE-DUAL-RING] <first|second> GPU: could not make <w>x<h> capture images for the new size (…), keeping the <w>x<h> ones and scaling; next try in <n> s`（換尺寸時新的配不到：沿用舊環縮放，30 秒起加倍、最長 10 分鐘再試）
- `[VIPLE-DUAL-RING] capture images could not be made: VRAM in use / budget MB: first GPU <use>/<budget>, second GPU <use>/<budget>`（建擷取環失敗時附上兩張卡的用量與預算；前 3 次與之後每 10 次印）
- `[VIPLE-DUAL-SPILL] second GPU is full: <size> MB block placed in system memory (total <n> MB in <k> blocks)`（雙卡 layer，第二張卡純 `DEVICE_LOCAL` 顯存滿且重試後仍失敗時，改放非 device-local 的系統記憶體；前 8 次印，之後每 64 次印一次）
- `[VIPLE-VRAM]` 回報給應用程式的 heap／budget 括號內新增「預留 N MB 給 layer 自己用」；每 30 秒統計行尾新增 `｜B 顯存滿改放系統記憶體 <n> 塊 <m> MB`
- 開發用覆寫：`VIPLE_MIRROR_VRAM_RESERVE_MB=<n>`（0＝不預留）、`VIPLE_MIRROR_VRAM_HOLD_MB=<n>`（0＝不佔位）

### §DUAL-VERIFY（執行中核對）

- | `[VIPLE-DUAL-VERIFY]` | 雙卡 layer（viple_layer_verify.inc；server 收到結果也用這個標籤） | 執行中核對第二張卡畫的右眼。每次核對一行：`#<第幾次> why=start／scene／periodic／server／retry（有 server 要求時帶 seq=）: <結論>`。結論：`same`、`converged`（第一張卡追上後相同）、`second GPU wrong`（第二張卡畫錯）、`first GPU stale`（第一張卡缺內容，不是分眼的錯）、`unsure`、`not possible`。`at`＝從第幾個擷取幀開始，`frames`＝打開幾幀，`compared`＝比了幾幀，`worst`＝最差一塊的平均差（0～255），`bad`＝不同的塊數／256，`luma`＝兩張卡的平均亮度，`like-left A=／B=／gain=`＝裁判認為哪張卡比較像左眼的次數，以及被判為僅整體亮度差的次數（後面括號的 `votes` 是兩邊票數、`clean` 是勝方不受右側孤兒或反對票遮蔽的乾淨票數總和、`orphans` 是落在勝方投票右側遮擋範圍內的孤兒票數總和），`extra`＝多花的毫秒，`ratio`＝核對期間的平均幀間隔 ÷ 平常，`next`＝下一步（含複核續排的 `retry in Ns`） |
- | `[VIPLE-DUAL-VERIFY] second-GPU check on／off` | 雙卡 layer | 這一場會不會核對；off 後面是原因（native Vulkan engine、reduced shading density on the second GPU、this picture format cannot be scaled、no memory…、VIPLE_MIRROR_VERIFY_SCHED 關掉）；on 的行尾寫什麼情況會停分眼（§AUTO-ALL 起：`stops splitting only for a blank or frozen right eye, other differences are logged`） |
- | `[VIPLE-DUAL-VERIFY] session summary` | 雙卡 layer | 關裝置時印各結論的次數與總共多花的毫秒。遊戲被直接結束時不會有這一行，要看逐次的行 |
- | `[VIPLE-VR-DUAL] 開發用故障注入：badeye／stale 開始` | 雙卡 layer | `vr_dual_gpu_dev_fault = badeye:<秒>`（第二張卡的右眼每 3 筆 draw 少 1 筆）或 `stale:<秒>`（核對時第一張卡的右眼每 3 筆少 1 筆）生效。之後的核對行尾帶 `fault injected` |

### §VR-DXVK-SHARE（自建 DXVK，遊戲旁的 d3d11.log）

- 這次沒有新增 server／client 的 `[VIPLE-…]` 標籤。以下三行寫在遊戲 exe 旁的 DXVK log，可放進 §VR-DXVK-SHARE 的說明
- `D3D11: Opened shared texture in-process: <寬>x<高> <DXGI 格式編號> kmt|nt [mutex]`｜`<exe>_d3d11.log`｜自建 DXVK 在同一個行程內開成功一張共用貼圖，每張只印第一次
- `D3D11Device::OpenSharedResourceGeneric: Failed to import texture in-process: …`｜`<exe>_d3d11.log`｜對照表裡有、但匯入失敗
- `D3D11: Shared textures: GPU did not finish in time, no longer waiting on Flush`｜`<exe>_d3d11.log`｜Flush 等 GPU 連續三次超過 50 ms，這個裝置之後不再等

### §VR-HUD（頭盔串流狀態面板）

- #### `[VIPLE-VR-HUD]` —— 頭盔的「串流狀態」面板（§VR-HUD，2026-12-17，client）
- 每 10 秒一行，內容和面板相同：`[VIPLE-VR-HUD] video=<編碼> fps=<實際>/<設定> half=0|1 synth=0|1[(paused: headset load)] | eye=WxH[(x2 tiles)] render=WxH(measured|suggested) | fovea=off|on|not-active [reason=<VIPLE_VR_FOVEA_*>] | gpu=one|two|changed-to-one setting=auto|on|off [reason=<代碼>] [split=<%>] [EYES-DIFFER] | recv=<Mbps> target=<Mbps> Mbps latency=<ms> ms link=hotspot[-6GHz]|wifi|wired|tailscale-direct|tailscale-relay|vpn|? dropped10s=<張> decoderStalls=<次>[ stale=1] | panel=shown|hidden|none mode=auto|on|off`。`?`＝不知道（舊主機沒有送、或還沒量到）。`stale=1`＝資料暫時沒更新、面板顯示最後一筆舊資料（面板右上角同步顯示琥珀色圓點）。fps 的實際值是頭盔每秒真正換上的新影像。reason：gpu=one 時是 VIPLE_VR_DUAL_UNAVAIL_*，gpu=changed-to-one 時是 NOTICE 6 的 reason。panel=none＝沒有 XR（--vr-emulate）。面板固定頭鎖於視野水平正中、中心偏下約 13.5°、深度 1.8 m。
- 有狀態改變時立刻多一行：`[VIPLE-VR-HUD] changed (video, graphics cards): …`（後面同上；列名為 video／resolution／foveation／graphics cards／connection）。連線種類要連續 3 秒不同、渲染解析度要差超過一成並連續 5 秒才算。
- `[VIPLE-VR-HUD] cause=<cause> fps=<實際>/<設定> rx=<收到的張數> host15s=<格> net15s=<格> headset15s=<格> | hostMs=<ms> dropped10s=<張> repaired10s=<次> rtt=<ms> decodeMs=<ms> renderMs=<ms> busy=<0|1> static=<0|1>`：不順原因改變時立刻一行（§VR-HUD T56，T57 改門檻）。cause：`normal`／`host-no-frames`（主機沒有出幀）／`host-slow`（主機跟不上）／`link-bad`（線路丟包或變慢）／`headset-slow`（頭盔處理不及）。先確認使用者真的感覺得到不順：頭盔換上的新影像低於目標 fps（除過分頻）的 93%、或最近 15 秒三類重複格合計超過顯示更新率 15 秒總格數的 2%、或最近 10 秒掉幀達到門檻（目標 fps 10 秒的 0.5%，至少 3 張）、或補幀因負載暫停；沒成立一律 `normal`。成立後，三類重複格有一類唯一最大且佔一半以上就直接用那一類；否則才看輔助訊號：掉幀→`link-bad`、補幀暫停或解碼／合成超時（超過兩個目標格且至少 20 ms）→`headset-slow`、主機供幀低於目標 80% 或主機時間超標（同上）→`host-slow`／`host-no-frames`；兩類輔助訊號互相矛盾就不報。2.1.167 起，輔助訊號都沒有、但影像幾乎都收到而換上的少了一成五以上，也判 `headset-slow`（頭盔過載時 runtime 把更新率砍半，沒有重複格）。補包次數（`repaired10s`）與穩定的往返時間（`rtt`）只放進 log，不當證據。原因要連續成立約 3 秒才顯示、恢復約 5 秒才清掉。`host15s`／`net15s`／`headset15s` 是自動分頻最近 15 秒統計的主機／網路／頭盔端重複顯示格（半速時目標 fps 減半，但統計單位仍是顯示格，門檻照顯示更新率換算）；`hostMs` 是主機回報的擷取＋編碼時間；`repaired10s` 是最近 10 秒補包用上的次數（`LiGetVrRepairStats`）。遊戲載入中、暫停、相容性重啟（主機提示期間）不報主機沒有出幀（`busy=1`；靜態／重複幀是 `static=1`）。面板在原因不是 `normal` 時多一列白話「問題」列（正常時不佔位置），「自動」模式會在原因出現時顯示、消失後照既有 6 秒規則收起。
- `[VIPLE-VR-HUD] panel shown|hidden (reason=<原因>, mode=<auto|on|off>, manual=<none|pinned|hidden>, perfOverlay=<0|1>)`：面板顯示／隱藏狀態或原因改變時立刻印出（原因：`visible`／`mode-off`／`waiting-game`／`auto-expired`／`manual-hidden`／`no-swapchain`／`not-rendering`／`session-not-visible`／`intro-running`／`keyboard-open`）。
- `[VIPLE-VR-HUD] panel texture upload failed; retrying`、`panel texture upload recovered after <n> failed attempt(s)`：面板貼圖上傳失敗與恢復。
- `[VIPLE-VR-HUD] hotkey (menu+stick click, L|R hand)`、`[VIPLE-VR-HUD] panel pinned|hidden by controller|keyboard|gamepad (this session only)`：按鍵開關面板。
- `[VIPLE-VR-HUD] shot: <路徑> (WxH, panel shown|not shown in the headset right now) ok|FAILED`、`shot: no panel picture yet`：dev 的 .shot 另存的左眼＋面板合成圖。

### §VR-AV1-DEFAULT

- 改（docs/log_tags.md 832～835 行）：
[VIPLE-VR-SESSION] av1 mode=auto policy=idr_hold recovery=intra lossHold=1
                                                                                    ← §VR-AV1-DEFAULT：只有協商成 AV1 的場次才印（2.1.28 起一張卡的 VR 預設就是）；mode＝vr_av1 的值（auto／enabled），policy＝vr_av1_recovery 的值；idr_wait、idr_feed、idr_hold、wave 的說明照舊
- 加（同一段）：
[VIPLE-VR-SESSION] codec HEVC instead of AV1: AV1 is not available for this session (mode=<auto|enabled|disabled> av1_mode=<0-3> nvenc=<0|1>; HEVC offered by vrDualCodecs)
                                                                                    ← §VR-AV1-DEFAULT（server）：client 選了 AV1、這次卻不能用，改用它另外提的 HEVC（以前回 400 CODEC_LIMIT、整場開不起來）
- 加（client）：
[VIPLE-VR-SESSION] 10-bit VR needs HEVC Main10 (AV1 VR streams are 8-bit) - using HEVC instead of AV1
- 加（client，warning）：
[VIPLE-VR-SESSION] 10-bit VR was requested, but HEVC Main10 is not available (in list=<0|1> host=<0|1> hardware decode=<0|1>) - AV1 streams 8-bit
- 加（client，放在 offer=… beside AV1 前面）：
[VIPLE-VR-DUAL] AV1 is forced, but dual GPU is set to enabled and needs HEVC - offering HEVC as well
- 加（Quest client，warning）：
[VIPLE-QUEST-XR] no JavaVM registered with FFmpeg: cannot tell whether <decoder> is a hardware decoder - not using AV1
- 改（798 行 decoder stall: no output for … (#<n>) 的說明）：#<n> 改成整場累計（解碼器中途重建不歸零），和 VrDecStallStats::read() 的 count 相同
- 改（3257 行）：「`[VIPLE-VR-SESSION] av1 policy=`」改成「`[VIPLE-VR-SESSION] av1 mode=… policy=`」
- 改（3776 行附近）：補一句「2.1.28 起 host 在 AV1 這次不能用時也會回 codec=hevc（可能沒有 dual=1），client 一樣印 switching 那一行」

- 主線另加：`[VIPLE-VR-DUAL] <Xid> on the second GPU - waiting up to 6 s for the layer to move both eyes to the first GPU`、`after <Xid> the layer moved both eyes to the first GPU - keeping the session`（§DUAL-BFAIL：第二張卡 Xid 先等 layer 接手，6 秒沒接手才收場，失敗原因結尾帶 `(the layer did not take over within 6 s)`）。

## 2.1.29 第二階段（2026-12-18）

- `[VIPLE-VR-HUD] server …`（server，§VR-HUD）：每 10 秒一行，送給頭盔的 STATS 內容：`render=WxH(measured|suggested) | fovea=… | gpu=… reason=N split=x.y% [EYES-DIFFER] | target=… kbps qp=…`。另有 `foveation <狀態> (client asked N%[, kept from the running session])`，以及右眼提示（EYES-DIFFER）設定與清除各一行。measured＝實際量到的渲染解析度（runtime 路徑看擷取、SteamVR 路徑由 driver 量場景層），suggested＝沒量到、填建議值。
- `[VIPLE-VR-DUAL] two-eye check went bad (<原因>; <n> warning(s), <bad>/<樣本> bad samples this session) - asked the layer to check the second GPU (seq=<n>)`：請 layer 做一次 §DUAL-VERIFY 核對。原因 `several bad samples in a row`＝連續不一致的 warning 增加；`many bad samples mixed with good ones`＝最近 10 個樣本有 3 個以上 bad（好壞交錯時 warning 不會出現，§DUAL-VERIFY-MIXED），兩次至少隔 60 秒；`the eyes look less alike than earlier in this session`＝樣本都判 ok 但比這一場先前明顯變差（§DUAL-CONSIST-DRIFT，2.1.73 起，見 `[VIPLE-DUAL-CONSIST] drift`），離上一次請求不到 60 秒時略過。
- `[VIPLE-VR-DUAL] development fault injection: asked the layer to stop splitting (seq=<n>)`：`vr_dual_gpu_dev_fault = stopcmd:<秒>`。
- `[VIPLE-VR-DXVK] shared textures: export failed=<n> open failed=<n> opened in-process=<n>`（server，§VR-DXVK）：遊戲旁 `<exe>_d3d11.log` 的共用貼圖次數，次數變了才印，收場另印一行 `at the end`；只寫次數、不抄 log 內容。兩種失敗都至少一次才判成「影片會不見」，之後一行寫處理結果：`ending this attempt`（自動、還沒記成可用：回代碼 26，下一次走 SteamVR）、`recorded`（自動、已記成可用：這場照走）、`keeping two GPUs`（啟用：照用兩張、送 NOTICE 8）。`NOTICE game-video-blank`：送出 NOTICE 8。
- `[VIPLE-VR-COMPAT-RETRY]`（client）：收到代碼 26 時通知 VR 介面、對同一台主機同一款遊戲自動重開一次、或因為這次點遊戲已重開過而不再重開。
- `[VIPLE-CFG-RETIRED] config: option [<鍵>] is no longer used since <版本> (<原因>); ignoring it. Saving the settings in the web UI removes it from the config file`（server，info，§CFG-RETIRED）：舊設定檔留著已拿掉的設定鍵，每次啟動每個鍵一行，取代原本的 `Unrecognized configurable option` 警告。目前：`vr_dual_gpu_try_unlisted`、`vr_compat_record_baseline`、`vr_compat_perf_fallback`（2.1.28 拿掉）。
- `[VIPLE-MEDIA-QUALITY]`（client，影片播放器，§MEDIA-QUALITY）：開片一行（模式、是不是主機分享的檔、主機能轉的格式）；每次決定換來源一行（緩衝秒數、最近與平均下載速度、需要的碼率、原檔碼率、目標碼率與高度、交接點、原因 start-too-slow／low-and-falling／stalled-too-slow／fast-again）；換好、換不成（錯誤碼、退避或停用轉檔）、取消、轉檔串流斷了退回原檔（§MEDIA-CHUNK-EOF 起主機送完是正常結束，不再印 broke；§MEDIA-PAUSE-REOPEN 起，暫停超過 60 秒之後才斷的改用同一個畫質接回，那一行的結尾是 `closed during a long pause, opening the same quality again`）、跳轉重開；原始畫質的提示與「選了等」；轉檔串流的時間戳位移。
  - `up: … -> <kbps> kbps … (step-up)`（§MEDIA-STEP-UP，2.1.232 起）：線路不夠播原檔、但撐得住目前 1.5 倍以上的轉檔碼率，升到實測速度的七成；速度只取緩衝還沒存滿時量到的平均，或上次被擋下時量到的。主機一個裝置一次只轉一條，所以往上試的時候舊的那條會被停掉；沒換成就先播存好的，再用同一個畫質接回（`…, given up while trying another quality`）。
  - `down:`／`up:` 那一行的 `(last 3 s: <n>)`（§MEDIA-DOWN-RECENT，2.1.232 起）：只看最近 3 秒的下載速度。降畫質時取它與平均之中較低的（不低於平均的兩成）；`avg` 後面的秒數不到 3 秒時再打五折，因為剛開檔時讀到的多半是系統已經收好的資料，會高估。
  - §MEDIA-SWITCH-FREE-LINK（2.1.232 起）沒有新的 tag：換來源時舊的讀到交接點就關掉連線，不再只是停讀（停讀時主機仍會把資料塞滿接收緩衝，慢線路上新的那條開不起來）。原檔沒換成時從原位置重開一段；轉檔換轉檔時舊的不能從中間重開，沒換成就走上一條的接回。
  - `up rejected at <s> s: <來源> loaded at <a> Mbps over <t> s, needs <b>; keeping <來源> with <n> s stored, next try after <w> s`（§MEDIA-UP-PROOF，2.1.232 起）：要升回原檔，但到交接點時新的一條實際載入得比影片需要的慢，所以不換、手上存的照播，下次等待加倍。同時會有一行 `switch to original cancelled (the connection is still too slow)`。緩衝滿的時候 `rx=` 是讀系統早就收好的資料，會高得離譜，不能當線路速度看。
  - `the transcoded stream broke at <s> s (…): playing the <n> s already here first`（§MEDIA-BREAK-SEAMLESS，2.1.232 起）：轉檔串流斷了，多半是暫停太久、主機約 2 分鐘沒送出東西就收掉。先播存好的，剩 15 秒時在背景開新的，播到存好的尾端接過去，之後會有一行 `switched to …`。存好的不到 4 秒、或解碼器停了才會照舊關掉重開（`reopened …`）。無人驗法：`build-appimage-native.sh --openxr` 建的 client 跑 `play <主機分享網址> --no-xr --saved-pc --test-script "4:xcode=28000,20:pause,185:play"`。
- `[VIPLE-MEDIA-XCODE]`（server，§MEDIA-XCODE）：`probe:`（用隨附或系統的轉檔器、能用的編碼器、`<Transcode>`、耗時）；`start`（路徑雜湊、start、kbps、height、codec、第一個編碼器、`source=<來源格式>/<像素格式>`，後面有 `(known)`＝同一個檔的資訊已經記住、這次沒有重新探測、uuid）；`attempt failed`（編碼器、`decode=`、結束碼、錯誤摘要，路徑換成 `<file>`）；`end`（原因 done／replaced／client closed or idle／idle timeout／server stopping／transcoder exited、送出 bytes、`encoder=<實際編碼器>+<解碼方式>`、`first_ms`＝受理到轉檔器吐出第一段資料、秒數）；解碼方式是**要求的**那一種（2.1.196 起，以前固定印 `+hwdec`）：`nvdec-gpu`（NVDEC、畫面留在顯示卡）、`nvdec`（NVDEC、每張搬回主記憶體；顯示卡不會解的格式 FFmpeg 會自己改軟體解碼）、`auto`（FFmpeg 自己選，選不到就是軟體解碼；非 NVIDIA 的編碼器、以及顯示卡不能編 AV1 時的 AV1 來源）、`software`；另有 `busy`、`denied`、`bad request`。2.1.123 起輸入改由已驗證的 handle 供應：Linux 子行程命令列只有 `/proc/self/fd/3`，Windows 用 handle 查出的真實路徑（期間 handle 與上層目錄不允許刪除／改名）；協定只開 `file`、格式只開 `mov,matroska,avi,mpegts,mpeg,flv,asf,ogg`（排除 concat／HLS／DASH 等會開別的檔或網址的格式），log 裡的輸入路徑一律換成 `<file>`。
- `[VIPLE-DUAL-VERIFY] … | hard empty=N moved=N frozen=N | … next: stop splitting: blank|frozen`／`next: second round in Ns (right eye blank|frozen)`（layer，§DUAL-VERIFY-HARD）；server 端是 `stopped splitting the eyes mid-session: … (second GPU right eye is blank|frozen …)`。
- `[VIPLE-MEDIA-QUALITY] dev: test script asked for <來源>`（client 播放器，`--test-script xcode=<kbps>`）。
- `[VIPLE-UPDATE] release API failed (HTTP <碼>) … - trying VipleStream-X.Y.Z-SHA256SUMS.txt`／`using VipleStream-X.Y.Z-SHA256SUMS.txt instead of the release API`（桌面 client，§UPDATE-SUMS）；server 是 `[VIPLE-UPDATE] API … (rate limited?) - trying …` 與 `using … instead of the release API`；Android 是 `Release API returned HTTP <碼>; using …`。校驗檔也失敗時各自印一行原因，對話框仍顯示 API 的錯誤。
- §RELAY-SIGPIPE（server）沒有新的 tag：relay 斷線時原本 Linux 上整個 server 會被 SIGPIPE 結束、log 停在最後一行；現在寫入改成失敗，走既有的 relay TLS 讀寫錯誤那一行與重連。
- `[VIPLE-MPQUIC] §Q-SESSION-TOKEN:`（server／client，R020；SV-R020 起加 v2 憑證綁定與不再以 IP 當唯一 key）MP-QUIC 場次證明。server：`client negotiated a session proof for its QUIC connection (v1|certificate-bound v2)` / `did not negotiate`（ANNOUNCE）、`session negotiated a QUIC session proof (peer=…[, certificate-bound])`、`waiting for the session proof`、`verified (peer=…[, certificate-bound])`、`verified (… address differs …)`、`unverified`（舊 client 或未協商的位址）、`session proof mismatch` / `no session proof … closing`（關連線，app error 0x5150）、`too many connections waiting`、`removed the proof-bound QUIC connection of the ended session (peer=…)`（場次結束撤掉以場次識別登記的連線）、`legacy QUIC connection address changed - IP lookup key updated (peer=…)`（舊 client 路徑遷移換位址）、`Session stored: proof-bound peer="…" (raw="…")`（Verified 連線以場次識別登記）、`verified connection has no matching session (peer=…)`（驗證過但期望值已消失，不綁場次）。舊 client 同一 IP 有多條候選時（§T55）：`peer=… now has N legacy (unverified) QUIC connections - newest is used unless 2+ unproven sessions share the address`（第二條以上登記時一次）；同一 IP 有兩個以上沒有協商證明的串流場次才不猜、退回 UDP：`peer=… has N legacy (unverified) QUIC connections and M unproven session(s) - not guessing; sessions fall back to UDP`（查詢時每 5 秒最多一次）；只有零或一個未協商證明的場次時選最後登記的連線並移掉較舊候選：`peer=… selected the newest legacy (unverified) QUIC connection and retired M older candidate(s)`。不明的狀況解除（場次結束或連線斷開）後，會對同 IP 剩下的候選再通知一次 stream.cpp 重裝 recv handler（重複通知是 no-op）。client：`host offers QUIC session proof`（v2 加 ` (certificate-bound v2)`）、`will present…`（v2 是 `will present the certificate-bound session proof…`）、`session proof sent on stream #0 (server certificate pinned|not pinned)`（v2 行尾加 ` [certificate-bound]`）、`cannot present the certificate-bound session proof: no server certificate digest after the handshake…`、`host did not offer…`（舊 host）。log 不印證明內容；peer 的 IP 照既有 server log 做法記錄，logdrop 上傳時會遮罩 IP。
- host `[VIPLE-FLAT-NVENC] path=native|ffmpeg|failed reason=<缺少的項目|ok>`（server，Info）：Linux 平面串流這次用原生 CUDA NVENC 還是 FFmpeg。`path=native reason=ok sync=gpu|cpu` 在第一張真的編出來時印一次（`sync`，2.1.196 起：`gpu`＝NVENC 在 GPU 端排在輸入複製之後；`cpu`＝驅動不收 `nvEncSetIOCudaStreams`，每張由 CPU 等複製做完，同時有一行 Warning `nvEncSetIOCudaStreams not available (…)`。`gpu` 時這段等待移到 `[VIPLE-CAP]` 的 encodeMs，跟舊版比要看 convertMs＋encodeMs 的和）；4:2:0 退回 FFmpeg 時印 `path=ffmpeg reason=<第一個缺的項目>`（`capture-not-dmabuf`、`codec`、`10bit`、`nvenc-open-failed`、`opening-encode-failed` 等），開場轉換／編碼失敗會在退回 FFmpeg 之後再印這一行。HDR（10-bit HEVC／AV1）走原生：螢幕的 mastering display／content light 寫進關鍵幀的 HEVC SEI 137／144 或 AV1 metadata OBU；螢幕沒回報就不寫。找不到插入點時同一場印一次 Warning `[VIPLE-FLAT-NVENC] HDR metadata not written: could not find the IDR insertion point`。§FLAT-NVENC-444：4:4:4 只宣告在原生路徑（擷取能走 dmabuf→GL/CUDA、GPU 回報 `NV_ENC_CAPS_SUPPORT_YUV444_ENCODE`、探測真的編過一張 4:4:4；H.264／HEVC，AV1 不宣告，NVFBC 與記憶體擷取不宣告）。4:4:4 不退回 FFmpeg（client 已照 4:4:4 建解碼器），打不開時印 `[VIPLE-FLAT-NVENC] path=failed reason=<原因>`，跟 4:2:0 一樣重建編碼器再試（連續 30 次馬上失敗才結束這一場：`Encoder failed 30 times in a row …`）。KDE 上串流改用 KWin 虛擬螢幕，合成器不在 NVIDIA 卡上時那條只給記憶體影像，所以不宣告 4:4:4：第一次問到時印一次 Info `[VIPLE-FLAT-NVENC] virtual display capture for 4:4:4: GPU buffers, can be offered｜memory buffers only (the compositor is not on the NVIDIA GPU), not offered`。VR 路徑不印。
- host `[VIPLE-VR-LINUX] nvenc open failed: nvEncOpenEncodeSessionEx failed (status <n>)`（server，Error，兩個平台）：開不起 NVENC。`status 15`＝函式表版本不符：2D 原生編碼用 SDK 12 建過表之後，VR 沒有重新宣告 13.0（§NVENC-REASSERT，2.1.191 起 Linux 也會重新宣告，不該再出現）；`status 10`＝記憶體不足。client 看到的是 503 `Host has no usable video encoder`。
- host `[VIPLE-PORTAL-CAP] <N>s: pwProcess= pwBuffers= pwDrained= pwUnconsumed= captured= redundant= timeouts= waitMsAvg= pwFps= capFps= target= ageMs avg/p95= align=`（server，Info，Linux 的 PipeWire 擷取：portal 與 KWin 虛擬螢幕，每 10 秒一行）：`pwBuffers`＝合成器送來的張數、`captured`＝交給編碼器的新畫面。兩者接近而低於 `target`＝新畫面就這麼多；`pwBuffers` 高、`captured` 低＝多出來的本來就不需要（三倍更新率）或擷取端漏接。`ageMs`（2.1.196 起）＝畫面到達後多久才被拿走；同一版起影像的時間戳改用到達時刻，client 看到的主機延遲包含這一段，讀數比舊版大是把原本漏算的補進來，不是變慢。`align`（§PORTAL-PACE，2.1.196 起）＝目前的取張節拍：`3x8.342ms`＝每 3 個螢幕更新週期取一張，對準畫面到達的時刻，`ageMs` 平均約 1 ms；`1x…`＝每張到了就拿，約 0；`off`＝串流幀率不是螢幕更新率的整數分之一、螢幕比串流快一點點（跟著取會比要求的幀率快）或到達時刻不規律，照計時器取，`ageMs` 平均約半個更新週期。遊戲幀率比螢幕低時 `ageMs` 會高於上面的值。
- host `[VIPLE-KMS-CAP] <N>s: samples= repeated= refreshHz= ageMs avg/p50/p95=`（server，Info，Linux 的 KMS 擷取，2.1.197 起，每 30 秒一行；取樣時機沒有改，只統計）：`ageMs`＝每次取樣離螢幕最近一次更新多久。取樣跟螢幕沒有對齊時平均約半個更新週期（60 Hz 約 8 ms、120 Hz 約 4 ms），這就是把取樣對齊更新最多能省下的時間；平均已經在 2 ms 以下就不值得做。`refreshHz`＝這段時間螢幕實際的更新率；`repeated`＝跟上一次取樣是同一個 framebuffer 的張數（畫面沒有換）。驅動給不出更新時刻時只印一次 `this driver does not report display refresh times: <原因>`，那台主機沒有這項數據。
- host `[VIPLE-PORTAL] system memory capture with <N> buffers: each picture is copied once|too few to keep one, each picture is copied on arrival and again when taken`（server，Info，2.1.197 起，每次協商好格式後的第一張印一次）：Linux 的 PipeWire 擷取走系統記憶體（合成器不在編碼用的顯示卡上，或用軟體編碼）時，影像要複製幾次。合成器給 3 個以上的緩衝（KWin、GNOME）是前一種；走 DMA-BUF 的主機沒有這一行。
- host `[VIPLE-PORTAL] compositor EGL vendor [<廠商>], non-NVIDIA GPU present|not present[, PRIME render offload forced]: CUDA uses GPU buffers (DMA-BUF)|memory buffers`（server，Info，2.1.196 起取代 `Hybrid GPU system detected …` 與 `Pure NVIDIA system …`）：NVIDIA 編碼的 PipeWire 擷取開始時，影像能不能直接交給 CUDA。看的是合成器跑在哪張卡（EGL 廠商是 NVIDIA 才行），不是主機裝了哪些卡；有 Intel 內顯又全域設了 `__NV_PRIME_RENDER_OFFLOAD=1` 時 EGL 廠商不可信，維持記憶體緩衝。寫 `memory buffers` 的主機每張多兩次整張複製（2.1.197 以前是三次；合成器只給兩個緩衝時仍是三次），也沒有原生 NVENC、10-bit 與 4:4:4。
- host `[VIPLE-CAP] <N>s: copied= dup= popTimeout= convertMs p50/p95= encodeMs p50/p95= fps= target= eventDriven= verdict= stalls convert=<次>/<最長>ms encode=<次>/<最長>ms srvMv=<張數>`（2D 擷取統計）：判定仍每 10 秒做一次；`ok`／`ok_dup`／`content_slow` 沒變時三個視窗併成一行（§LOG-TRIM），判定一變先印前一種的累計再印新的，`encode_slow`／`host_stall` 維持每 10 秒一行。行首秒數是這一行涵蓋的時間。
  - `stalls`（§REVIEW-1224 P4v-1，2.1.197 起）＝p95 看不出來的偶發停頓。`convert`＝色彩轉換超過 4 ms 的張數與最長的一張；`encode`＝編碼比這一行自己的中位數多超過 4 ms 的張數與最長的一張（關鍵幀不算）。沒有停頓是 `0/0.0ms`。**Windows 的 D3D11 轉色只是送出指令，`convertMs` 幾乎恆為 0.0x ms；轉色在顯示卡上被卡住時算在 `encode`**，兩個都要看。Linux 的 `convert` 包含重新匯入緩衝區，畫面靜止後的第一張常有一次 12～15 ms，不是停頓。
  - 怎麼看是不是 NVIDIA 的 REALTIME 排程等級造成的（VR 那邊的樣子見 `docs/specs/vr_gpu_priority_auto.md`）：次數穩定地每 30 秒有好幾次、`encodeMs` 的 p95 沒有跟著高、最長 5～20 ms，而且前面有 `Using realtime GPU priority`。p95 一起高＝編碼器或遊戲本來就忙，不是這種。
  - `srvMv`（§REVIEW-1224 P2-7，2.1.197 起）＝這一行的張數裡附了主機補幀向量的有幾張。0＝這段沒有在算（沒開協力補幀、client 收完整幀率、自動停用）；跟 `fps` × 秒數差不多＝每張都算。拿它把同一場的行分成「有算／沒算」兩堆，再比 `convertMs` p50＋`encodeMs` p50，就看得出向量運算有沒有擋住編碼（方法在 `docs/specs/flat_fruc_server_assist.md` §6.8.2）。
- §LOG-TRIM（2026-12-23）：下面兩種統計行與 host `[VIPLE-FRUC-SRV] server <N>s` 正常時 30 秒一行，行首秒數是實際累計的時間；開場第一行、有張數等到編碼後才取（TX）、已停用或平均成本超過預算一半（server）時維持 10 秒一行。
- host `[VIPLE-FRUC-SRV-TX] <N>s: frames= overlapped= overlap_ms= after_encode= after_encode_ms=`（§FLAT-MV-OVERLAP）：平面向量在 NVENC 硬體編碼期間先取好的張數與平均耗時；after_encode＝仍在編碼完成後才取（AVCodec、或該張對不上）的張數，after_encode_ms＝它們平均加在送出前的時間。Windows 的 `server 10s` 行多 `wait_ms=`，Linux 多 `rb_wait= rb_wait_ms= rb_late=`（§FRUC-SRV-READBACK）；Linux 等不到讀回時印 `GPU vectors not ready within X ms after encode; this frame carries a reset marker (counted as over budget)`。
- host `[VIPLE-FRUC-SRV] capture source slower than target for N s: …`（§FRUC-SRV-AUTO-SPLIT）：連續兩張新畫面的間隔超過預算 1.25 倍，只記錄、不算進自動停用；`server vector work over budget` 只代表向量成本超過預算 40%。平均成本超過整幀預算（load > 100%）連續 3 秒就停用（§FRUC-SRV-SEVERE，2.1.29 起），其餘超標仍要連續 15 秒。`server auto-disabled: … reason=cost, streak=N); … retry in 60|180|300 s`（§FRUC-SRV-STREAK，舊版是 60／120／240），穩定 60 秒才歸零；2.1.195 以前的 Linux VR 是 `[VIPLE-VR-FRUC-SRV] stable for 15 s since the last retry or slow frame; cooldown back to 60 s`。`server frame rate changed A -> B fps: vector budget X -> Y ms, measuring again`（§FRUC-SRV-FPS）。
- client `[VIPLE-VR-LATCH-HZ] latch delay <ms> ms at <Hz> Hz (setting <ms> ms is the 120 Hz value; was <ms> ms)`（§VR-LATCH-HZ）：顯示更新率穩定或中途換了時各一行；設定值是 120 Hz 時的值，更新率高於 120 Hz 超過 3% 時照週期等比縮短（144 Hz：3.0→2.5 ms），「延後＋等待 ≤ 6 ms」照同一規則換算；120 Hz 以下照原值。
- client `[VIPLE-VR-SYNTH] eye centre (fovea off): L=(cx,cy) R=(cx,cy) from each eye's fov (…)`（§VR-SYNTH-EYE-CENTRE）：注視點關時補幀換算頭部轉動用的每眼正前方（原本固定 0.5），值變了才印；尾巴的 `dual=0|1`＝是不是一卡一眼的場次（兩種補幀都讀這一組）。
- client `[VIPLE-VR-SYNTH] dual: one pass per eye, shared motion field (tiles=0|1, WxH per eye)`（§VR-SYNTH-DUAL，2026-12-20）：一卡一眼的場次第一次補幀時一行。每隻眼一張影像、各畫一半，位移場兩眼共用一次算完。`tiles=1`＝分塊注視點的排法（§VR-SYNTH-DUAL-TILES）：縮圖與合成每隻眼一趟，直接讀自己的 YUV。
- client `[VIPLE-VR-SYNTH] unavailable in this session: <原因> (dual=0|1)`、`available again`（§VR-SYNTH-DUAL）：這一場現在不能補幀，原因變了才印。`no dispatch`／`a synthesis pass failed earlier`／`the direct YUV pass for the foveation tiles failed earlier`＝建立或畫失敗過；`host vectors only was selected, …`＝`--vr-synth-mode server` 而一卡一眼的場次主機不送向量（不會自己改用頭盔估的）。
- client `[VIPLE-VR-SYNTH] manual: frame synthesis off: <原因>|on (dual=1)`（§VR-SYNTH-DUAL）：開場就選「半速並補幀」的一卡一眼場次補不了時，影像的配置換回一倍高（不留兩倍高空跑）；原因消失、離上次關掉滿 5 秒再開。單顯卡不印。
- client `[VIPLE-VR-SYNTH] auto: frame synthesis on|off - … (stream div=, dual=; on N / off M this session)`：自動半速的場次開關補幀時一行。關掉的說法有兩種：`the stream is back at full rate`＝升回全速；`the stream stays at half rate`＝還在半速、但一卡一眼的場次這時補不了（原因看 `unavailable` 或 `load guard` 那一行）。
- client `[VIPLE-VR-SYNTH] slots 5s: due= filled= missed pending= skipped= vectors= other= reuse= | synth gpu n= p50= p95= period= | dual= rightMissing=`（§VR-SYNTH-SLOTS，2026-12-20）：補幀的配置開著時每 5 秒一行（更新率階梯的場次看 `[VIPLE-VR-MODE]` 的 bareBy，不印這行）。due＝應該補的格數（同一張影像第二次被顯示的那一格，每張最多一格；斷流多停的不算）、filled＝真的顯示了補出來的影像、missed 五個＝沒補成的原因（pending 還沒做完、skipped 下一張已經在等、vectors 主機向量沒到、reuse 要用的 swapchain 影像剛送出去、other 其餘：兩張不連號、轉頭太多、剛切換的第一張），加起來＝due−filled。synth gpu＝真的那一張做完到補出來的那一張做完，0.1 ms 一級、超過 25.5 ms 算在最後一級。rightMissing＝帶著右眼的影像、右眼的 mapping 中途不在而沒補的張數（正常是 0）。行尾 `load=ok|late|slow`＝這個視窗的負載判斷（見下一條）。
- client `[VIPLE-VR-SYNTH] load guard: off|would turn off (late|slow: late=N/M slots, synth gpu typ= p95=, period=, retry in N s, dual=)`、`load guard: on - trying again after N s (trips=N)`（§VR-SYNTH-LOADGUARD，2026-12-20）：補幀的運算頭盔負擔不起時暫時關掉補幀，半速照舊。late＝該補的格有一成以上（至少 10 格）沒趕上，而且那一批的中位數在半個顯示週期以上，最近 3 個視窗有 2 個就關；slow＝那一批的 p95 超過一個顯示週期、而且有 3% 以上（至少 5 格）沒趕上，一個視窗就關。沒趕上＝pending；skipped 只有在 p95 超過一個顯示週期時才算，否則是網路把影像擠在一起。格子都補成時，時間略超過週期不會關。60 秒後再試，又撐不過 60 秒就加倍，上限 600 秒。只有一卡一眼的場次真的關（`off`）；其他沒有更新率階梯的場次只印 `would turn off`，行為不變。
- client `[VIPLE-SHELL-VIS] UI panel <visible - UI redraw resumes|not visible - UI redraw paused> (why=…, state=…, focused=…, offAxis=…, panelHalf=…, viewHalf=…; hidden <n> times)`（§VR-SHELL-VIS）：頭盔 VR 介面看不看得到；runtime 不要畫、session 不在顯示、或面板整個在視野外（多出 30° 停、20° 內恢復）持續 1 秒就停止重畫，看得到的第一格立刻恢復並補最新一張。
- `[VIPLE-XFER] chunk …`（§XFER-CHUNK，2.1.29 起）：client→host 分段上傳。server：`chunk start`（第一段、建暫存檔）、`chunk progress`（每 64 段）、`chunk takeover token=<前8碼>... idle=<ms> ms kept=<B> next=<N>`（§XFER-TAKEOVER，半開連線超過 3 秒沒有收到新資料時由新連線接手，舊連線回 `409_superseded`）、`chunk done`（核對長度、改名成功；段數、秒數、MB/s）、`abort_all token=… reason=stream_stopped|server_stopping`（§XFER-STOP，串流結束與服務結束時收掉進行中上傳；`chunk cleanup reason=` 同步反映這兩種原因）、`chunk cleanup reason=`（取消／失敗／閒置／串流結束／服務結束時刪暫存檔）、`chunk idle_timeout`（兩段之間超過 120 秒）、`chunk_finish EXIT`、`chunk EXIT <狀態>`。client：`chunked upload started/retry/resync/finished`。
- client `[VIPLE-XFER] download refused: no_space size=<B> free=<B>`、`download aborted: size_mismatch|no_space got=<B> expected=<B>`（桌面；Android 的中止寫在 `download failed` 的例外裡）：收檔會讓磁碟剩不到 1 GB（可用空間不到 2 GB 時改成最多用掉一半），或收到的比主機宣告的多，由 client 中止並刪掉已收的部分，同一個原因回報給 host。桌面 `poll response larger than 1048576 bytes - aborted`、Android `[VIPLE-HTTP] response larger than 1048576 bytes - aborted`：輪詢或分段上傳的回應超過 1 MiB。正常不該出現（2.1.197 起）。
- `[VIPLE-AUTH]`（§WEB-PW-SCRYPT，2.1.29 起）：Web UI 密碼雜湊。舊格式就地升級成 scrypt（成功、跳過或失敗的原因）、每個行程第一次 scrypt 驗證的耗時、存的密碼格式認不得、產生新雜湊失敗。不印密碼、雜湊或鹽。登入失敗次數與封鎖仍在 `[VIPLE-WEBAUTH]`。
- host（Linux）`[VIPLE-FRUC-SRV] server motion field … readback=cached|uncached`、`server 10s` 行尾 `pack_ms= lead_ms= readback=`（§FLAT-MV-READBACK-CACHED，2.1.29 起）：向量讀回放在可快取的系統記憶體（uncached＝沒挑到，退回舊做法）；pack_ms＝`take()` 扣掉等 GPU 的時間，lead_ms＝submit 到 `take()` 的間隔（GPU 能和轉換、編碼並行的時間）。shader 的 §FLAT-MV-DEDUP／§FLAT-MV-BOX／§FLAT-MV-GATHER 只減少重複取樣，輸出逐位元不變，沒有新 log。
- host `[VIPLE-VR-MV-TX] packet size N is below the 1200 B motion vector packets, but the client declares room for them (vrCaps 0x200): sending them this session`（§MV-PKT-1024，2.1.29 起）：封包小於 1200 B 的 VR 場次，client 宣告收得下就照送向量；沒宣告維持 `… not sending them this session`。平面場次每 30 秒 `[VIPLE-FRUC-SRV] 30s tx: packetSize= frames= withVectors= avgVectorBytes= avgDataPackets= avgExtraPackets=`（帶向量的那幾張平均切幾片、向量多切幾片，不含 FEC）。
- host `[VIPLE-VR-MV-TX] 10s: frames=N chunks=N bytes=N notReady=N (timeout=N failed=N) waitMaxUs=N tooBig=N sockErr=N`（§VR-GAME-MV，2026-12-26 Linux 等待上限改 4 ms 起）：VR 場次每 10 秒的向量送出統計。`frames`／`chunks`／`bytes`＝成功送出的張數、切塊數與位元組；`notReady`＝這 10 秒沒送出的總數（保留原欄位與 `notReady=(\d+)` 的解析）＝`timeout`＋`failed`：`timeout`＝等待壓縮工作超過上限仍未完成（Linux 4 ms、Windows 2 ms），`failed`＝壓縮失敗或完成但結果為空。`waitMaxUs`＝這 10 秒所有等待中實際等最久的一次（µs，含成功的那幾張），每次印完歸零；`tooBig`＝向量太大丟棄的張數，`sockErr`＝送向量 socket 錯誤次數。
- host `[VIPLE-ABR] linux: pinned HEVC level_idc=… tier=main|high for mid-stream reconfigure (WxH@fps, N kbps, level allows M kbps)`（§SF-PARAMSETS-AVC，2.1.29 起）：Linux 的 FFmpeg `*_nvenc` 每次改碼率都 reset＋IDR，開編碼器前照整場最高碼率明確給 level（HEVC／AV1 加 tier，AV1 印 `seq_level_idx=`），整場參數集不再隨降碼改變。`level not pinned for …`＝超出規格表交回自動；`… failed to open with an explicit level/tier …; retrying with automatic level`＝驅動不接受，改自動再開。啟動探測時每個格式也各印一行，判讀看場次開始那一行。
- host `[VIPLE-RES] vr session: active display paths A -> B phase=start|precheck|pre-active|active rc=… idleS=… sessionS=…`（LD-011，2.1.36 起，Windows 的 SteamVR 路徑）：VR 場次在開場前、進串流前、之後每 10 秒讀一次啟用中的顯示路徑數，有變才印（第一次印基準值，前值 -1）；沒有路徑或查詢失敗用 warning。`idleS` 是主機上一次鍵鼠輸入距今秒數，用來分辨螢幕逾時關閉與使用者自己關掉。
- host `[VIPLE-RES] dd mode apply failed …`（Warning）（LD-012，2.1.36 起）：套用顯示模式失敗時說明要求的解析度與更新率在不在該裝置的模式表裡；不在時列出最接近的 4 個解析度與各自的更新率。
- host `[VIPLE-XFER] leftover sweep removed=N bytes=B kept=K failed=F`（§XFER-LEFTOVER，2.1.37 起）：分段上傳開始時清掉收檔資料夾裡自己留下、超過 24 小時的暫存檔；有刪除或刪不掉才印，不印檔名。
- host `[VIPLE-XFER] make_token: no secure random bytes available, transfer not queued`（Error，2.1.37 起）：取不到密碼學亂數，這次傳輸不排入。
- Linux host `[VIPLE-FRUC-SRV] Linux Vulkan compute ready: <GPU> … pick=first-of-type|capture-drm-node|encoder-drm-node same_type=N drm=<primary>/<render> capture_hint= encoder_hint= hint_on_lower_type= hint_unmatched=`（2.1.37 起）：平面串流的運算裝置選了哪張、依據是什麼（`same_type`＝類型並列最高的裝置數；提示是 DRM 節點的 major:minor）。
- Linux host `[VIPLE-FRUC-SRV] Vulkan compute device moves to the <依據> GPU (candidate A -> B)`（2.1.37 起）：這一場的擷取或編碼器在另一張卡，運算裝置跟著換過去。2.1.47 起（§FLAT-MV-SESSION）改成每個場次建立前都判斷，文字是 `… moves to the <依據> GPU for this session (candidate A -> B) capture_hint= encoder_hint=`；2.1.46 以前行程內只對齊一次，那時的 `Vulkan compute device kept at first session: …` 與 `… flat server assist is off until restart` 兩行已經拿掉。同一場中途（沒有換擷取來源）出現這一行，在 2.1.53 以前表示提示被另一個 client 的編碼器探測改寫；之後（§FLAT-MV-HINT-SESSION）`capture_hint`／`encoder_hint` 取自這一場的編碼裝置自己，不會再發生，看到就是擷取或編碼裝置真的換了卡。
- Linux host `[VIPLE-ABR] linux nvenc: <codec>_nvenc forces an IDR on every bitrate change …`（§NVENC-FF-RAMP，2.1.39 起）：開場一行，表示這一場的回升會被合併。
- Linux host `[VIPLE-ABR] linux nvenc: ramp held at …`（§NVENC-FF-RAMP，2.1.39 起，最多 5 秒一行）：回升這一輪先不送（距上次不到 2 秒、或還不到 1.5 倍又不滿 5 秒）。
- 單元測試 `[VIPLE-VR-MIC-UT] <case> lost=… energy_max=… repeat_corr_max=… …`（2.1.39 起，只在 test_vr_mic_decode 印）：離線掉包測試的指標。
- client `[VIPLE-VR-MIC] Opened capture device <n> in <ms> ms: obtained freq=…`（花費時間 2.1.196 起）：頭盔麥克風的錄音裝置開好了。2.1.196 起在自己的執行緒上開，這段時間不再擋住開場（`[VIPLE-STARTUP]` 的 `LiStartConnection returned` 到 `exec begin`）。開不起來是 `Failed to open capture device: …`，那一場不送麥克風，其他照常。
- host `[VIPLE-FRUC-SRV] earlier session on this host was over budget at <寬>x<高>@<fps> (load=…%, streak=N, severe=0|1): starting with vector work off, retry in N s｜measuring again with the short probe, overdue by N s`（§FRUC-SRV-HOPELESS，2.1.44 起；Linux 2.1.75 起）：同一個 server 行程裡，這個尺寸與幀率的向量工作之前被自動停用過，這一場接著那次的等待、不重新量一輪。`server auto-disabled` 那一行同時多了 `severe=`；嚴重超標（成本超過整幀預算）的重試間隔是 300／900／1800 秒。
- host `[VIPLE-FRUC-SRV] vector layout: capture <W>x<H> -> encoded <W>x<H>, pad <px>,<py> cells of <cell> px, rotation <0|1|2|3>`（§FLAT-MV-LAYOUT）：主機輸出有等比置中黑邊或螢幕旋轉時，向量在主機端先轉正並在兩側補零向量格（標頭 `grid_w/grid_h/src_w/src_h` 同步更新）；只在非 identity（有旋轉或有補格）且尺寸／格寬／旋轉改變時印一次。`vulkan` 編碼器直接吃 dmabuf（`vk_vram_t`、`rgb2yuv.comp`）時是拉伸，不補格；退回軟體 `sws` 上傳時照等比置中補格。補格後總格數超過已發佈 Vulkan client 上限（`((w+7)/8+2)×((h+7)/8+2)`）時不補格（旋轉照做）。有黑邊或旋轉時，向量頻寬隨補格數增加（每格每張約 2 bit）。
- host／client `[VIPLE-MEDIA] op=move source delete failed (intact, removing copy): files_removed=N dirs_removed=M other_removed=K err=E`（Info）、`[VIPLE-MEDIA] op=move source delete failed (partial, keeping copy): files_removed=N dirs_removed=M other_removed=K err=E`（Warning）（§MEDIA-XVOL，2.1.43 起、T47 擴充）：跨磁碟區移動複製完成後刪來源失敗。來源仍在且一個一般檔（含 0 位元組檔）、目錄（含空目錄）或其他項目都還沒刪掉時，清掉目的複本並回報來源未變；只要已刪掉任何項目或來源已不在，保留目的複本並回報部分完成。`err` 是第一個系統錯誤碼（Win32／POSIX errno；非系統錯誤為 0）；只印數量與錯誤碼，不含使用者檔名或路徑。
- host／client `[VIPLE-VR-DEV-NOLEARN] …`（§VR-DEV-NOLEARN，2.1.41 起）：這一場是開發用的無人場次（client 在 /launch 帶 `vrDev=<遮罩>`），host 照常用學到的姿態預測時間，但不寫回；client 端只在真的送出 PCVR /launch 時印。
- host `[VIPLE-SHUTDOWN] stop requested during startup, leaving before <probe_dual_gpu|network-services>`（T13，2.1.75 起）：啟動途中（探測編碼器或雙顯卡時）就收到停止要求，不再往下起各項服務、直接收尾。探測編碼器的迴圈也會在每一輪之間看停止要求。
- host `[VIPLE-SHUTDOWN] step=<name>`、`handler: self-update|tray|display|done`、Fatal `forced: main thread stuck at step=<name> busy=<…>`（LD-018，2.1.35 起）：server 收尾每一步之前印一行（main-loop-returned → vr-services（Windows）→ xfer-abort → join-nvhttp → join-confighttp → join-rtsp → signal-dispatch → task-pool → nvprefs（Windows）→ relay → stun → upnp → mdns → input → apps → platform → locals-teardown）。
  期限（2026-12-23 起由獨立執行緒看）：到各伺服器執行緒 join 完 10 秒、之後的解構 45 秒，超過就印 `<N> seconds passed, yet …` 與 `forced:` 兩行並強制結束；那一輪的標記會寫回，下次啟動照「沒正常結束」處理。
- host `[VIPLE-SHUTDOWN] still waiting after 5 s: step=<name> busy=<…>`（warning）：上面兩段期限各自過了 5 秒還沒走完時先印一次（服務停止時包裝程式 20 秒就結束行程，可能等不到 `forced:`）。
  `busy=`（§SHUTDOWN-BUSY）是各伺服器執行緒正在處理的請求：`<nvhttp-https|nvhttp-http|confighttp|rtsp> <端點樣式或 RTSP 指令> <毫秒>ms`，都閒置是 `none`。
- host `[VIPLE-HTTP] slow request handler: server= route= ms=`：一個請求處理超過 5 秒；同一個伺服器只有一條處理執行緒，這段時間其他請求都在排隊。
- host `[VIPLE-NVPREFS] undo file is open in another process (error 32), not restoring from it now`（Info）、`[VIPLE-NVPREFS] couldn't open undo file, CreateFileW error: N`（Error）（LD-019，2.1.35 起）：NVIDIA 全域設定的還原檔被另一個行程開著時不再當成「上次異常結束的殘檔打不開」；其他錯誤印出錯誤碼。
- host `[VIPLE-RES] Windows reports no display paths …`（Warning，每 60 秒最多一行）（LD-011，2.1.35 起）：系統當下沒有任何顯示路徑（螢幕全部消失）；以前這種情況印成 `failed to query display paths and modes` 的 Error。真的查詢失敗時那行 Error 多帶 `paths=N modes=M`。
- host `[VIPLE-DD] revert: saved initial|modified topology <json> refers to device(s) that are not present now: <ids> - not switching; …`（Warning）（LD-012，2.1.35 起）：存檔的顯示拓撲裡有裝置已經不在系統上，不呼叫注定失敗的拓撲切換；存檔照留，裝置清單變動時再試。要丟掉存檔用系統匣的重設顯示裝置設定。
- client `[VIPLE-RESUME] host has no running app (status N) but the cached state said app M was running - retrying as /launch`（Warning）（§RESUME-STALE，LD-020，2.1.35 起）：送了 `/resume` 但主機已經沒有 app 在跑（快取過期），自動改送 `/launch` 一次。
- client `[VIPLE-RESUME] host has no running app (status N, via relay) but the cached state said app M was running - retrying as /launch`（Warning）（§RESUME-STALE，LD-020）：同上，經 relay 送的 `/resume`；改送的 `/launch` 不先送 `/cancel`，下一行是 `[VIPLE-NAT] Pre-launch /cancel skipped (host just reported no running app)`。
- Android `[VIPLE-RESUME] host has no running app (status N[, via relay]) but its serverinfo just reported app M running - retrying as /launch`（Warning）（§RESUME-STALE，LD-020）：Android 是當場問 serverinfo 才選動詞，問完到送出 `/resume` 之間 host 的 app 結束了（例如上一場的 `/cancel` 這時才到），自動改送 `/launch` 一次。
- Android `[VIPLE-APPTAP] …`（§APP-TAP，2026-12-20；`AppView.java`、`ServerHelper.java`、`Game.java`）：查「串流剛結束時 app 清單點擊沒有反應」。`app list resumed running=N`＝清單回到前景；之後 3 秒內印 `window focus=0|1 +Nms` 與每次觸控的 `down|up|cancel +Nms focus= handled= running=`；`running app A -> B`＝輪詢問到的執行中 app 變了（清單會重畫，Android 的清單在重畫完成前會丟掉還沒送出的點擊）；`item click appId= running= sinceResume= action=menu|start`＝清單認成點擊，`menu` 只開選單、不開場次。`touch went to the closing stream window, not to the app list`＝觸控落在正在關閉的串流視窗。判讀：清單視窗沒有 `down`＝觸控沒送到；有 `down`／`up` 沒有 `item click`＝清單丟掉；`action=menu`＝主機還回報有 app 在跑；`action=start` 之後依序應有 `[VIPLE-VR-LAUNCH] … decision=`、`opening the stream activity appId=`、`stream activity created`，停在哪一行就是斷在哪裡；`not starting: host is offline …`／`stream activity closed: no app id …`＝提早返回的原因。
- Android `[VIPLE-APPLIST] games shown +Nms count=K`（2.1.197 起；`AppView.java`）：打開遊戲頁到把遊戲清單放上畫面的時間，`count=0`＝沒有快取、還在等主機。
  `Steam accounts ready +Nms count=K space=kept|new`：主機的 Steam 帳號清單到了；它不擋遊戲清單，所以會比上一行晚。`space=kept`＝那一列的位置本來就空著（上次這台主機有清單），`new`＝這時才加，下面的遊戲會往下移一次。主機沒有清單時沒有第二行。
- Android `[VIPLE-NAT] Direct poll failed, trying relay for <主機名稱>`（`ComputerManagerService.java`；規則在 `RelayPollState.java`）：輪詢直接連不到，真的去問了一次中繼。2.1.197 起第一輪失敗就問（原本直接連得到的主機要第二輪），
  答案查到了沿用 30 秒、沒查到（或查到了但轉送失敗）15 秒；中繼網址、金鑰或這台裝置的網路變了就重問。接著的 `<主機名稱> ONLINE via relay`＝經中繼問到主機狀態，只能走中繼時約每 12 秒一行（中間的輪次沿用）。
  `relay returned an unusable serverinfo for <主機名稱>: …`（Warning）：中繼轉回來的內容解析不了，當成沒查到（以前會標成上線）。
- Android `[VIPLE-AUTO-RECONNECT] connection lost (error N) after N s; waiting for the host`、`host is back, resuming after N ms`、`giving up after N ms (host: UNREACHABLE|OTHER)`（§AUTO-RECONNECT，2.1.172；`Game.java`、`AutoReconnect.java`）〔2.1.193 起 Android 等待時同時問主機的所有已知位址（非明文，要對得上配對時的憑證與主機編號），原本就經中繼的場次也問中繼：多一行 `asking N path(s) to the host, relay=true|false`，`host is back` 結尾的括號是 `(host: SAME_APP, same address|another address|via relay)`，重開那一場用問得到的那個位址；選檔畫面開著時不自動接回〕：網路斷滿 10 秒場次結束後，串流過 30 秒以上的一般場次會等主機重新連得到（上限 30 秒），同一個 app 還在跑就自動接回；`OTHER`＝主機連得到但 app 已經不在。外接螢幕、眼鏡、VR、子母畫面不走這條。桌面 client 2.1.176 起有後兩行（前面是 `Connection terminated: N`；`session.cpp`、`sessionreconnector.cpp`，規則在 `autoreconnect.h`），另有 `cancelled after N ms`＝等待時按返回；VR 場次、頭盔的串流子行程、只能經中繼連到的主機不走這條。頭盔的平面串流 2.1.177 起也走：子行程在 stderr 印 `VIPLE-NET-LOST <appId> <埠> <位址>`，VR 介面記 `[VIPLE-VR-LAUNCHER] child: the stream ended because the network was lost`、`launching=1 (network lost - waiting for the host)`，接著同樣是 `host is back`／`giving up`，再重開子行程。2.1.193 起桌面與頭盔先單獨試原本的位址 4 秒，之後同時試主機的其他已知位址（換了網路），`host:` 後面多一段是從哪裡連到的：`same address`、`another address: LAN`、`another address: VPN`、`another address`；直接關掉程式也會印 `cancelled after N ms`。
- Android `[VIPLE-PIP] auto-enter not set: <例外名稱>`（`Game.java`，2.1.194 起）：系統不讓這個畫面設定自動進子母畫面（畫面正在關，或裝置不支援）。串流不受影響，只是離開 app 時不會縮成小視窗。
- client `[VIPLE-QUIT] /cancel via relay: status=N, serverinfo ok|unavailable, current game M`（桌面 `relaylookup.cpp`；Android 2.1.197 起，`RelayClient.java`，規則在 `RelayQuit.java`）：經中繼結束主機上的遊戲。`status` 是主機在回應裡給的代碼（200＝收了，403＝別台裝置開的），`current game` 是之後再問一次 `/serverinfo` 還在跑的 app 編號（0＝已經沒有）。
  Android 看不出來時印 `?`；桌面 `serverinfo unavailable` 時印 0。Android 在這三種時候送：離開經中繼連上的場次、從遊戲選單結束只能走中繼的主機上的遊戲、經中繼開場時先結束正在跑的另一款。
  `/cancel via relay got no response`（Warning）＝連不上中繼、主機沒有接在中繼上、主機拒絕，或等了 35 秒沒有結果，遊戲可能還在跑。
  Android 前面若有 `Left while the app was still launching: sending /cancel via the relay`（或 `Left before the stream connection started: …`），是開場途中離開、等 `/launch` 回來之後補送的那一次；`Left while the previous app was being quit via the relay; not starting`＝換遊戲途中離開，新的那一款沒有開。
- Android `[VIPLE-RELEASE-GATE] …`（§RELEASE-GATE，2026-12-20；`NvConnection.java`、`SessionReleaseGate.java`）：同一個行程裡，上一場對同一台主機的 `/cancel` 送完才開始新場次（連線執行緒在等，畫面是「連線中」對話框）。`waited N ms for the previous session's /cancel`＝等過、正常放行；`did not finish within N ms - starting anyway`（Warning）＝等滿 30 秒放行（上一場的 `/cancel` 經中繼送時 45 秒，2.1.197 起），還沒送出的那次 `/cancel` 作廢，之後會印 `not sending the previous session's /cancel: a newer session has already started`（Warning）；`left after waiting N ms …; not starting`＝開始之前使用者離開（還沒等就離開時 N 是 0）。沒有東西要等時不印。app 清單在自己剛結束的那一場還沒收完時點 app 會直接開始（不跳選單），`[VIPLE-APPTAP] item click …` 印 `action=start (our last session is still ending)`。
- Qt client `[VIPLE-RELEASE-GATE] waiting for the previous session to finish cleaning up …`、`waited N ms for the previous session`（§RELEASE-GATE，2026-12-20；`session.cpp` 的 `Session::start()`）：上一場的清理（含送 `/cancel`）還沒做完就開新場次。順序本來就由 semaphore 保證，這次只是不再卡住主執行緒；沒等就不印。`left before the stream started; not starting`＝開始之前（含等的途中）使用者離開串流頁，這一場不開；等超過半秒起，手把的 B 鍵也能離開（跟 Esc 一樣）。
- client `… request failed with error: <QNetworkReply 列舉> [VIPLE-HTTP] httpStatus: N encrypted: true|false detail: <Qt 說明>`（§HTTP-ERRSTR，LD-020，2.1.35 起）：HTTP 請求失敗行補上狀態碼與是否已建立加密連線；`detail` 只有本來就會印網址的請求（/launch、/resume 等）才有。2.1.187 起在 `encrypted:` 後面加 `tlsUp: true|false`（這次的 TLS 交握真的完成過；`encrypted` 只反映網址是不是 https）與 `ms: N`（送出到失敗的時間）。
- client `[VIPLE-HTTP] <主機名稱> answered with a different certificate than the paired one - treated as unreachable …`（2.1.193 起；Android 是 `[VIPLE-HTTP] host answered with a different certificate than the paired one`）：這個位址的主機憑證和配對時記下的不同，當成連不到（每台每次啟動只記一次）。2.1.194 起，那個位址自稱是同一台（明文的 `uniqueid` 相同）才記，畫面也才說「身分不同」；自稱是別台時只當成離線、不記。主機重設過就在 client 選「重新配對」；沒有的話就是別台機器在用同一個身分。
- client `[VIPLE-HTTP] <主機名稱> - stored certificate removed at the user's request, pairing starts over`（2.1.194 起；Android 沒有主機名稱）：使用者在「身分不同」的對話框選了重新配對，記下的憑證已清掉，接著走第一次配對的流程。
- client `[VIPLE-HTTP] host certificate was reissued with the same key - updating the pinned copy`（2.1.193 起）：主機用同一把金鑰換了自簽憑證，client 更新記下的那一份，不必重新配對。
- Android `[VIPLE-HTTP] poll of the active address failed: <例外>`（2.1.232 起）：剛才還連得到的主機位址這一輪查詢失敗的原因；一直連不到的位址不記。Android 9 模擬器會一直出現 `unexpected end of stream`，那是模擬器的網路漏掉回應的最後一個位元組，不是主機。
- client `[VIPLE-HTTP] <指令> response larger than N bytes - aborted`：回應超過上限就中止。明文 HTTP（沒有驗證過身分的 `/serverinfo`、`/pair`）是 128 KiB（2.1.193 起，以前 16 MiB），配對過的 HTTPS 是 16 MiB。
- client `[VIPLE-HTTP] <指令> unexpected redirect, httpStatus: N`（§REVIEW-1224，2.1.196 起，只有桌面與頭盔 client）：主機回了轉址。主機與中繼的端點都不用轉址，client 不跟隨、當成請求失敗；正常情況不會出現。Android 不記這一行，照一般的 HTTP 錯誤狀態處理。
- client `[VIPLE-HTTP] "launch"|"resume" failed before the connection was up (error N after N ms) - retry N of 2 in N ms`（§LAUNCH-CONNECT-RETRY，LD-020，2.1.187 起；`nvhttp.cpp`、`launchconnectretry.h`）：TLS 交握完成之前、3 秒內就失敗的 `/launch`、`/resume` 自動再送，最多兩次（隔 400、1200 毫秒）。請求還沒送出去，不會重複開 app；交握完成後才失敗的不重送。都失敗才走 relay 或顯示錯誤。
- Android 報告的 logcat（§LOGHYG-ANDROID-STATS，2.1.187 起；`LogDrop.java`）：小米系統每 5 秒一行的 `MediaCodec … [video-debug-dec] state N Stats …`，沒有丟幀也有輸出時每分鐘只留一行；`Drop` 不是 0、`Render:0` 或 `DQout:0` 的全部保留。
- Android `[VIPLE-OVERLAY] modifier resync: dropping stale modifierFlags=0x… (key=… down=… meta=0x…)`、`metaState lacks the modifier being pressed …`（§MOD-RESYNC，2.1.35 起）：自己記的修飾鍵狀態與系統回報的不一致（放開事件被系統攔走）時清掉殘留；裝置回報的 metaState 不可信時停用這個校正。
- host `[VIPLE-ABR] linux: IDR f=N keeps the session's first parameter sets (K NAL differed only in HRD bitrate)`（§SF-PARAMSETS-HRD，2.1.34 起）：Linux 的 FFmpeg `*_nvenc` 改碼率後，IDR 的 VPS／SPS 只差 HRD 的碼率與緩衝大小，送出前換回場次第一份，讓 client 看到的參數集整場相同。每次改碼率後的第一張 IDR 印一次；profile／tier／level 變了就不換也不印。
- host `[VIPLE-VR-FRUC-SRV] dual-GPU session: server-assisted vectors on (each GPU estimates its own eye)｜off (…原因)`（§VR-DUAL-MV）：雙顯卡場次協商時印一次；client 沒宣告 `vrCaps 0x400`、沒有多連線、不是 CUDA 那條路時是 off。
- host `[VIPLE-VR-FRUC-SRV] dual: eye N motion estimator ready on device D`／`… unavailable on device D (原因); no vectors are sent, the headset estimates motion itself`（§VR-DUAL-MV）：每眼的估計器開好沒有；編碼器換卡重開時再印一次。
- host `[VIPLE-VR-FRUC-SRV] server 10s: dual=1 frames= grid= auto_off= low_conf= rot_skip= eye_fail= timeout= late= avg/max ms: gpu L= R= wait= cpu= mv_kbps= level= … [half_idle=]`（§VR-DUAL-MV）：雙顯卡版的 10 秒行。`gpu L／R`＝兩張卡各自的估計時間（含被別的工作插隊）；`wait`＝影像送出後還要等 GPU 多久；`cpu`＝合併＋壓縮；`late`＝比影像晚 3 ms 以上才好的張數；`eye_fail`＝任一眼沒算出來、兩眼都不送的張數，其中 `timeout`＝GPU 沒在 4 ms 內做完而放棄的（影像不等它，另有一行 `dual: estimate gave up after N ms …`）；`half_idle`＝全速、沒估的張數。
- host `[VIPLE-VR-FRUC-SRV] dual: auto_off triggered (over budget｜estimates keep failing, cost avg= interval= …, cooldown=Ns)`、`dual: retrying after cooldown (stopped N time(s))`、`dual: estimate failed f=N (left= right=)`（§VR-DUAL-MV）：自動停用、再試、單張失敗（第 1 次與連續第 30 次才印）。
- host `[VIPLE-VR-FRUC-SRV] single-GPU runtime session: server-assisted vectors on (both eyes estimated on the encoder's GPU)｜off (needs the multilink data path; …)`（§VR-SINGLE-MV）：Windows 走 runtime 路徑的單顯卡場次協商時印一次（client 要了向量、`vr_fruc_srv` 沒關才印）。
- host `[VIPLE-VR-FRUC-SRV] single: eye N motion estimator ready｜unavailable on device D …`、`single: estimate gave up after …`、`single: estimate failed …`、`single: auto_off triggered (…); the headset estimates motion itself meanwhile (one-GPU clients before 2.1.64 only reproject head rotation)`、`single: retrying after cooldown …`（§VR-SINGLE-MV）：意思和上面的 `dual:` 各行相同，兩眼在同一張卡上。
- host `[VIPLE-VR-FRUC-SRV] server 10s: dual=0 cuda=1 frames= …`（§VR-SINGLE-MV）：欄位同 `dual=1` 那一行；`gpu L／R` 是同一張卡先後做的兩段，這張卡的成本是兩者相加。Linux 單顯卡 2.1.196 起也是這一行（以前是 Vulkan 估計器，沒有 `dual=`）。沒有 `dual=` 欄位的 10 秒行是 SteamVR 路徑（D3D11）的估計器；§VR-MV-AFTER-SEND 起影像不等向量，封包送出之後才收尾，並加上 `wait_avg`（等 GPU 的時間：第一個 `Map`）與 `pack_avg`（讀回＋壓縮與其餘時間），`cpu_avg`／`cpu_max` 照留（`wait_avg + pack_avg`）。
- host `[VIPLE-VR-FRUC-SRV] auto_off triggered (cpu=<ms>, dt=<ms>, budget=<ms>, late=<0|1>, streak=<n>, cooldown=<s>s)`（SteamVR 路徑的 D3D11 估計器，2.1.195 以前還有 Linux 單卡的 Vulkan 估計器；`late=` 是 §VR-MV-AFTER-SEND 加的）：連續 15 秒超標而停用。`late=1`＝停用那一刻是「向量趕不上影像」造成的：收尾排在影像送出之後，送出端只等 2 ms，一秒內超過四分之一的向量比影像晚 3 ms 以上就算超標（每張都算完卻沒人送、頭盔那一格不補）；`late=0`＝成本超過一張間隔的四成，或兩張的間隔超過 1.25 倍。停用後由下一張影像帶停用通知（送出前就填好），頭盔改成自己估；冷卻 60／180／300 秒後印 `retrying after cooldown (streak=<n>)` 再試。
- client `[VIPLE-VR-FRUC-SRV] dual: host paused its motion vectors - the headset estimates motion itself`、`dual: host motion vectors are back`、`dual: no host vectors for N ms - …`（§VR-DUAL-MV）：雙顯卡場次主機停用、恢復、或連續 30 張沒有向量時，補幀改由頭盔自己估。2.1.64 起單顯卡場次同樣會改回自己估（§VR-SRVMV-PAUSE），前綴是 `single:`；`--vr-synth-mode server` 的場次寫 `only head rotation is reprojected meanwhile`。
- host `[VIPLE-VR-FRUC-SRV] grid configured: WxH (1/8|1/16 fallback), readback=cached|uncached`（2.1.34 起多 `readback=`）：Linux VR 協力補幀的向量讀回緩衝是不是放在可快取的系統記憶體；`uncached` 時 CPU 逐格讀會慢。2.1.196 起 Linux 不再印（改用 CUDA 估計器）。
- host `[VIPLE-RES] dd refresh snap: … setting display to <Hz>Hz`（§FRUC-HZ-MULT，2.1.29 起）：要求的更新率不在模式表時先挑整數倍（72 → 144、36 → 144 以外的最小倍數），沒有整數倍才取 ≥ 要求值的最小者。以前 72 會挑到 90，擷取節拍不均、補幀跳格。
- Android `[VIPLE-OVERLAY] Detected stats toggle combo (Ctrl+Alt+Shift+S)`／`perf overlay visible=0|1 reason=start|pip-enter|pip-leave|toggle …`／`S pressed without full Ctrl+Alt+Shift`／`focus=… clearing modifierFlags=…`（§STATS-TOGGLE，2.1.29 起）：Android 原本沒有這組快捷鍵，2.1.29 起跟桌面版一樣按下就切換效能浮層。
- Android `[VIPLE-ASPECT] layout|surfaceChanged stretch= stream= view= window= panel= multiWindow= fruc=`、`[VIPLE-ASPECT] surface WxH`、`[VIPLE-ASPECT] FRUC output surface …`（§ASPECT-1610，2.1.29 起）：串流畫面的版面尺寸，用來判斷勾了延展仍有黑邊的原因。

### 2026-12-19：§AV1-HW-GATE（Linux client，沒有 AV1 硬解的 NVIDIA 不再逐一試解）

每個行程第一次探測 AV1 時印一次。只有全部 GPU 都是 NVIDIA、驅動 560 以上、有列 H.265 解碼擴充但沒有 AV1，而且張數對得上 render node，才會判定沒有；
其他情況照舊實測。判斷在 `moonlight-qt/app/streaming/video/av1hwgate.h`（單元測試 `moonlight-qt/tests/av1_hw_gate/`）。
```
[VIPLE-AV1-GATE] gpus=<n> renderNodes=<n> -> no AV1 hardware decoder on this machine, skipping the hardware attempts|AV1 hardware decoding possible or unknown, probing normally
```
效果看 `[VIPLE-STARTUP-SUM]` 的 `init=`。

### 2026-12-19～20：Linux 主機的探測快取、匯入診斷、每場重判運算裝置，與 `[VIPLE-CODEC]`（2.1.47）

`[VIPLE-VDISP]` 的新行寫在上面 `[VIPLE-VDISP]` 那一節；`[VIPLE-VR-RATE] host applied` 的新文字寫在 `[VIPLE-VR-RATE]` 那一節；`[SC-HID] feature queue full` 的格數寫在 `[SC-HID]` 那一節。

#### `[VIPLE-WARMUP]` —— 啟動後先在背景問好 `/serverinfo` 要的顯示卡能力（host，`Sunshine/src/nvhttp.cpp`，2.1.273 起）

```
[VIPLE-WARMUP] capability checks for /serverinfo done ms=<毫秒>
```
- §SERVERINFO-WARM：兩張卡能不能編 AV1（Windows、一卡一眼沒停用時）與 PyroWave 能不能用，兩件事都只需要問一次。以前是啟動後第一台
  連上來的 client 在等（約 0.5 秒）。啟動時找不到編碼器就不先問，這一行也不會出現。

#### `[VIPLE-CAP-OPEN]` —— 開擷取與探測編碼器時建了幾個顯示卡裝置（host，`Sunshine/src/video.cpp`，2.1.196 起）

```
[VIPLE-CAP-OPEN] capture opened ms=<毫秒> source=<0|1|2> devices created=<N> reused=<M> warm=<0|1|2>
[VIPLE-CAP-OPEN] encoder probe source=<0|1> devices created=<N> reused=<M>
[VIPLE-CAP-OPEN] capture reopened ms=<毫秒> waitMs=<毫秒> tries=<次數> keptOld=<0|1> source=<0|1|2> devices created=<N> reused=<M>
```
- 第一行每場一次：擷取執行緒從列舉顯示器到擷取開好花了多久。`source` 0 是桌面、1 與 2 是 VR。擷取執行緒還在（第二個 client 加入）時不會再印。
- `warm=1`（§LAUNCH-WARM，2.1.273 起）：`/launch` 探測編碼器用過的裝置還留著，開擷取時 NVIDIA 不必重新載入驅動。留到擷取開好為止，
  client 沒有接著連上來時最多 10 秒就放掉。完全沿用既有探測結果（沒有第二行）時沒有東西可以留，2.1.273 起改在背景先建一個：
  `2`＝開擷取時還沒建好（少等一部分）。0＝兩種都沒有（還沒擷取過、卡不在了）。
- 第二行每次探測編碼器一次，沿用既有結果、完全沒建裝置時不印。
- 第三行每次串流中重開擷取一次（改解析度、切 HDR、跳 UAC、切換顯示器、擷取失敗重試）。`waitMs` 是等編碼器放開舊畫面的時間，
  `ms` 是之後列舉加開擷取的時間，`tries` 大於 1 表示前幾次開不起來（每次失敗隔 0.2 秒以上）。
  `keptOld=1` 表示舊的裝置有留到新的開好，NVIDIA 不必重新載入驅動；VR、裝置已經遺失、或等超過 10 秒放棄時是 0。
- `created` 是這段時間新建的 D3D11 裝置數，`reused` 是沿用了幾次。Windows 桌面正常是 `created=1`（有輸出的卡每張一個）、`reused` 2 以上；
  NVIDIA 卡在行程裡沒有別的裝置時每多建一個大約多 0.2 秒。`created` 變大表示中間開擷取失敗過，或沿用的裝置擷取不了、換了新的，往上看錯誤行。
- Linux 與 macOS 的 `created`、`reused` 固定是 0，只看 `ms`。

#### `[VIPLE-PROCLIST]` —— VR 的常駐檢查用哪個方法列行程（Windows host，`Sunshine/src/platform/windows/vr_platform_win.cpp`，2.1.196 起）

```
[VIPLE-PROCLIST] listing processes with <system information class 252|system information class 5|Toolhelp snapshots>
```
- 服務啟動後第一次列行程時一行，換成後面的方法時再一行，之後不再印。Windows 11 24H2 以後應該是 252，較舊的 Windows 是 5。
- 每 2 秒列一次。四百多個行程時一次的 CPU 時間：252 約 0.3 毫秒、5 約 29 毫秒、Toolhelp 約 46 毫秒。

#### `[VIPLE-PROBE-SLEEP]` —— 編碼器探測撞上系統睡眠（Windows host，§PROBE-SLEEP，2.1.53 起）

```
[VIPLE-PROBE-SLEEP] revalidation interrupted by system sleep (<原因>) ms= sleptMs=; waiting for the display and trying once more
[VIPLE-PROBE-SLEEP] the capture display is ready waitedMs= sleptMs= sinceWakeMs=
[VIPLE-PROBE-SLEEP] the capture display did not come back after the system woke up; probing anyway waitedMs= …
[VIPLE-PROBE-SLEEP] the system slept for N ms during the encoder probe (rc=); probing again
```
- 只有「探測期間系統睡過」或「醒來 15 秒內」才會出現；平常連線看到就是誤判。等待最多 8 秒，只算醒著的時間。
- `sleptMs` 大於 1000＝這段期間主機真的睡了，/launch 花的時間大半是睡眠，不是探測慢（`[VIPLE-PROBE-CACHE-2D] … ms=` 把睡眠也算進去）。
- 同一情況的旁證：`[VIPLE-DD] Windows is refusing display configuration changes right now (validate rc=…)`（Warning，每次套用只印第一次）＝系統正在睡眠或醒來、或桌面不能存取，顯示設定會自動重試。

#### `[VIPLE-PROBE-CACHE-2D]` —— 平面串流沿用編碼器探測結果（host，§PROBE-CACHE-2D；Windows 2026-12-14 起，Linux 的 KMS 擷取 2.1.47 起，Linux 的其他擷取後端 2.1.53 之後）

每次 /launch 需要重新列舉編碼器時印一行（`Sunshine/src/video.cpp`），說明這次是沿用快取還是完整探測。
```
[VIPLE-PROBE-CACHE-2D] hit encoder=<名稱> revalidate=<codec> hevc= hevc10bit= av1= av110bit= activeHevcMode= activeAv1Mode= hdr= ms= fullProbeMs= …
[VIPLE-PROBE-CACHE-2D] miss (<原因>)
[VIPLE-PROBE-CACHE-2D] miss (<原因>) revalidate=<codec> ms=
[VIPLE-PROBE-CACHE-2D] full probe ms= stored=1 startup=0|1 adapter=<身分字串> hdr= rank= caps=0x…
[VIPLE-PROBE-CACHE-2D] full probe ms= stored=0 (display did not report its adapter|encoder always reprobes|startup probe too soon after boot uptime=…s)
[VIPLE-PROBE-CACHE-2D] full probe ms= stored=0 (fewer capabilities than the best probe on this adapter: …)      ← warning
[VIPLE-PROBE-CACHE-2D] cleared (<原因>)
[VIPLE-PROBE-CACHE-2D] linux adapter identity unavailable (<原因>); this probe result will not be cached
[VIPLE-PROBE-CACHE-2D] linux adapter identity: <身分字串>      ← debug 等級
```

§FLAT-NVENC-444：能力規則版本不同的舊快取（例如沒有 4:4:4 探測的那一版）會以 `probe capability version changed` 未命中並作廢，不會被當成 4:4:4 支援；Linux nvenc 的快取命中若宣稱 4:4:4，複驗時會再真的編一張 H.264／HEVC 4:4:4，失敗印 `miss (revalidation 4:4:4 encode failed)` 並丟掉快取、重跑完整探測。
- `hit`：沿用上次的探測結果，只對要用的那個格式複驗編一張；`ms` 是這次花的時間，`fullProbeMs` 是當初完整探測的時間，行尾另有省下的毫秒數（`savedMs=`）。
  命中的那一場不會有其他格式的探測錯誤行（例如不能編 AV1 的卡不再每場留 av1_nvenc 的 Error）。
- `miss (not cached)`：還沒有存過。其他原因的 `miss` 會同時清掉快取（`cleared`）；帶 `revalidate=` 的那一種是複驗編碼失敗，接著完整探測。
- Linux 每個擷取來源（身分＋HDR）各留一筆，最多 4 筆；Windows 只留一筆。`miss (not cached for this capture source) revalidate=…`（只有 Linux）：
  有別的來源的結果、沒有這一種的，完整探測後補存一筆，原本的留著、不會出現 `cleared`。所以 KMS 與虛擬螢幕輪流用時，各自第一次完整探測，之後都是 `hit`。
- `full probe … stored=1`：完整探測完、存進快取。`adapter=` 是當鍵用的卡身分，卡或驅動一變字串就不同、舊結果失效。
- `stored=0 (display did not report its adapter)`：這個擷取後端說不出卡的身分，不快取。Linux 2.1.46 以前所有後端都是這樣；2.1.47～2.1.53 只有 KMS 擷取回報，
  之後各後端都回報，只有 sysfs 讀不出欄位時才會出現（前面會有 `linux adapter identity unavailable`）；Linux 上這時不會清掉其他來源存的結果。
- Linux 的身分字串（`Sunshine/src/platform/linux/probe_identity.h`，只讀 sysfs）：`kms|mem=<編碼裝置型別>|cap=<擷取卡 PCI 位址>|<位址>,<廠商:型號/子系統>,<修訂版>,<驅動>,<版本>;…`，
  每張顯示卡一段。版本取核心驅動模組的版本；沒有版本檔的驅動改記 `k:<核心版本>`。NVIDIA 的卡這一欄應該是驅動版本而不是 `k:…`。
  整組顯示卡都在鍵裡；只用 PCI 位址，card 節點重新編號不會失效。
- 說不出畫面在哪張卡的後端（2.1.53 之後）：`pipewire|wlr|x11|nvfbc` 開頭、`cap=-|via=dmabuf|mem|cuda`，後面同樣是每張顯示卡一段。
  `pipewire` 是 portal 與 KWin 虛擬螢幕（斷線後幾秒內還在，快速重連的探測會接上它）；`via` 是編碼裝置怎麼拿到畫面，走哪條路會換另一種編碼裝置。
- `linux adapter identity unavailable (<原因>)`（info）：sysfs 讀不出需要的欄位，這次結果不快取（行為同 2.1.46）。原因：`capture backend or encode device type missing`、
  `capture card unknown`、`frame path to the encoder missing`、`no DRM cards listed in sysfs`、`card <節點> has no stable address in its uevent`、
  `no driver version for card <節點> and the kernel release is unreadable`、`capture card <節點> is not among the DRM cards in sysfs`。照括號裡的原因查。

#### `[VIPLE-CAP-IMPORT]` —— Linux 擷取的畫面匯入不了編碼器那一邊（host，§CAP-IMPORT-DIAG，2.1.47 起）

```
[VIPLE-CAP-IMPORT] dmabuf import into the CUDA|VAAPI encoder's EGL|the Vulkan encoder failed (failure #N, imported ok so far M): WxH fourcc=<四個字元>(0x…) modifier=0x… capture-drm=<major:minor|none> encoder-drm=<major:minor|none> same-device=yes|no|unknown[ (capture-drm=none: the capture is not KMS, e.g. PipeWire)]
```
- warning；`Sunshine/src/platform/linux/cuda.cpp`、`vaapi.cpp`、`vulkan_encode.cpp`（2.1.53 之後）的轉換。同時仍會有原本的 `Couldn't import RGB Image: …`（Vulkan 是 `Failed to import DMA-BUF`）與 `Could not convert image`。
- 只在行程累計第 1、2、4、8、16… 次失敗時印（`failure #N`），所以同一個行程第二次出事時行數很少；`imported ok so far` 是累計成功張數，一直是 0 表示這種擷取從沒成功過。
- `same-device=no`：擷取的畫面來自一張卡、編碼器的 EGL 開在另一張卡（螢幕與編碼器不同卡的雙卡主機）。`yes`：同一張卡，往格式（`fourcc`，例如 10-bit 的 AB30）或 `modifier` 查。
  `unknown`：其中一邊沒記錄節點——VAAPI 編碼端記的是 render node、KMS 記的是 card 節點，VAAPI 路徑一律是 `unknown`，要自己對照兩個數字；
  兩個節點取自這個編碼裝置自己（2.1.53 以前讀行程共用的值，別的 client 探測時可能印成 `none` 或別張卡）。
- 成功與失敗的張數同時給 `[VIPLE-VDISP] fallback ended early` 用（退回期間一張都匯入不了就提早結束退回）。2.1.53 以前只涵蓋 CUDA／VAAPI；之後 Vulkan 編碼也算，
  自救改成讀回記憶體時讀到的每一張算成功。其他讀回記憶體的擷取（X11、wlroots 的記憶體路徑）沒有計數。

同一場自救（§CAP-HEAL，2.1.53 之後；只有 KMS 擷取，`Sunshine/src/platform/linux/capture_heal_policy.h`、`kmsgrab.cpp`）：

```
[VIPLE-CAP-IMPORT] N frames in a row could not be imported by the encoder; rebuilding the capture (step=reselect|cpu-copy, rebuild i of 2)
[VIPLE-CAP-IMPORT] recovered: the encoder imports frames again after the capture was rebuilt
[VIPLE-CAP-IMPORT] the capture now reads frames back through system memory (step=cpu-copy)
[VIPLE-CAP-IMPORT] the capture side could not import the frame either; going back to the regular capture, no more rebuilds in this session
[VIPLE-CAP-IMPORT] could not set up the system memory capture; going back to the regular capture, no more rebuilds in this session
[VIPLE-CAP-IMPORT] still no importable frame after 2 capture rebuilds; not rebuilding the capture again
```
- 連續 4 張匯入失敗、中間一張也沒成功才重建。`step=reselect`：照開場的流程重選擷取來源與螢幕（虛擬螢幕的退回剛好到期時會改回虛擬螢幕）；
  `step=cpu-copy`：擷取端把畫面讀回記憶體再交給編碼器，這一場之後都走這條，CPU 用量較高、只有 8-bit。
- `the capture now reads frames back …` 只代表擷取端讀得到畫面；編碼器有沒有正常出畫面看後面有沒有 `Encoder failed …`。
- 順序是 `reselect` → 至少 2 秒後 `cpu-copy`。編碼器收不下記憶體畫面時（Vulkan；CUDA 的 10-bit 或 4:4:4；VAAPI 的 4:4:4）第 2 次仍是 `reselect`，隔 21 秒。
- 最多 2 次。距離上一次重建滿 120 秒、之後又成功匯入 60 張以上，次數才歸零；只成功一兩張不算。
- `still no importable frame …`（Error）之後只剩原本的收尾：`Encoder failed 30 times in a row …; ending the stream`。接著看前面 `dmabuf import into …` 的 `same-device`、`fourcc`、`modifier`。

#### `[VIPLE-CUDA-GPU]` —— Linux 的 CUDA 編碼器開在哪一張卡（host，§CUDA-CAPTURE-GPU，2.1.49 起）

```
[VIPLE-CUDA-GPU] encoder CUDA device N of M - following the GPU the capture is on (capture-drm=<major:minor>)
[VIPLE-CUDA-GPU] encoder CUDA device 0 of M - the capture GPU is not a different CUDA device (capture-drm=<major:minor>)
[VIPLE-CUDA-GPU] primary context of CUDA device N could not be used (<原因>); retrying with a private context
```
- 前兩行 info，`cuda.cpp`，只在選到的編號改變時印，而且只有 KMS 擷取、兩個以上 CUDA 裝置的主機才會印；其他擷取一律用第 0 個、不印。
- 第三行 warning，`video.cpp`：前面會有一行 FFmpeg 的 `Primary context already active with incompatible flags`。同一個行程先後用過兩張卡時每場都會出現，接著有影像就是正常；
  後面若接 `Failed to create a CUDA device` 才是真的失敗。

#### `[VIPLE-FRUC-SRV]` —— Linux 平面主機向量每場重判運算裝置（host，§FLAT-MV-SESSION，2.1.47 起）

`Sunshine/src/platform/linux/flat_fruc_mv_vk.cpp`，規則在 `Sunshine/src/flat_mv_session_policy.h`。
```
[VIPLE-FRUC-SRV] session device check: act=keep|busy|move|repair-device|repair-instance cand=A want=B pick=<依據> same_type=N capture_hint= encoder_hint= hint_on_lower_type= hint_unmatched= engines_in_use=N repair=none|device|instance|wait device_fail_streak=N
[VIPLE-FRUC-SRV] session device check: act=open want=B pick=<依據> capture_hint= encoder_hint= instance=0|1 candidates=N (no compute device was open)
[VIPLE-FRUC-SRV] Vulkan compute device moves to the <依據> GPU for this session (candidate A -> B) capture_hint= encoder_hint=
[VIPLE-FRUC-SRV] rebuilding the Vulkan compute device before this session: level=device|instance reason=device-failing|device-lost device_fail_streak=N …
[VIPLE-FRUC-SRV] vulkan step failed: kind=device|import|soft step=<階段>/<哪一步> vk=<VkResult>[ (device lost)] cand=N submits_so_far=N … (first time this session; totals in the session end line)
[VIPLE-FRUC-SRV] frame has no usable source: reason=<原因> … submits_so_far=N (first time this session; totals in the session end line)
[VIPLE-FRUC-SRV] session end: verdict=ok|idle|import-only|no-source|no-result|device-failing|device-lost observed=N submits=N no_source=N fence_miss=N import_ok=N import_fail=N import_skipped=N device_fail=N device_fail_tail=N lost=0|1 path=… cand=N
[VIPLE-FRUC-SRV] no Vulkan compute device for this session; it sends no vectors (the next session tries again)
[VIPLE-FRUC-SRV] Linux motion estimator init failed; this session sends no vectors (step and VkResult are in the 'vulkan step failed' line; device_fail_streak=N)
[VIPLE-FRUC-SRV] old Vulkan compute device left undestroyed: N session(s) could not finish their GPU work on it (handle dropped, reclaimed at process exit)
[VIPLE-FRUC-SRV] old Vulkan instance left undestroyed: an undestroyed compute device still belongs to it
[VIPLE-FRUC-SRV] Vulkan instance could not be reopened; trying again in N s at the earliest|later sessions try again
```
- `session device check`（info）：每個場次的向量引擎建立前，照當下的擷取／編碼器提示決定運算裝置。`act=keep`／`busy` 只在提示或判斷和上一次印的不同、而且有多張同級卡（`same_type` > 1）、被別的引擎擋住或有待修的狀況時才印，單卡主機不印（兩張同型獨顯的主機實測每場都有一行）。`cand` 是目前開著的候選、`want` 是這一場該用的。
  `act=keep` 留著；`move` 換到另一張卡（下一行是 `moves to … for this session`，約 1 秒、在編碼執行緒）；`open` 之前沒有裝置、現在開；
  `busy` 該動但還有別的引擎在用所以不動（Linux 預期不會出現，出現要回頭查）；`repair-device`／`repair-instance` 見下。`pick=` 與 2.1.37 的 `Linux Vulkan compute ready` 同一組值。
- `session end`：每場結束一行結算，`verdict=ok` 是 info、其餘是 warning。`observed` 進來的幀、`submits` 送出 GPU 工作成功的張數、`import_ok／import_fail` DMA-BUF 匯入的成功與失敗、
  `import_skipped` 匯入失敗後照間隔（0、1、3、7…最多 255 張）跳過沒試的張數、`device_fail` 裝置自身的失敗（配置、建立影像、submit）、`lost=1` 裝置遺失。
  `import-only`＝只有匯入失敗（多半是畫面來自另一張卡），`no-source`＝沒有可用的畫面來源，`no-result`＝有幀進來但一張都沒算成、也沒有任何失敗紀錄，
  `idle`＝沒有幀進來，`device-failing`／`device-lost`＝裝置自己的資源建不起來。`device_fail_streak` 是裝置自身失敗跨場次連續累計的次數（每場加上結尾連續失敗的 `device_fail_tail`），任何一張成功就重算；只有匯入失敗或沒有畫面來源不會累計。
- `vulkan step failed`（warning，每場每一種只印第一次）：哪一步失敗與 VkResult。`kind=device` 的階段有 `init`、`upload-image`、`upload-buffer`、`pyramid-image`、`vector-image`、
  `result-image`、`readback-buffer`、`submit`；`kind=import` 是 `import/<哪一步>`，行尾帶 fourcc 與 modifier；`kind=soft` 是 `observe/wait-fence`（等不到上一張的 GPU 工作）。
  整場沒有向量時先看這一行。
- `frame has no usable source`（info，每場每種原因只印第一次）：`reason=dmabuf-bad-size|region-too-small|dmabuf-not-imported-and-no-cpu-pixels|no-cpu-pixels`。
- `rebuilding the Vulkan compute device before this session`（warning）：`device_fail_streak` 累計到 3（中間沒有任何一張成功）或裝置遺失，下一場開始前先重建 device（`level=device`）；
  再不行重建 instance（`level=instance`）；再不行 `session device check` 會印 `repair=wait`，等 60 秒再一輪。任何一場正常就歸零。修好與否看那一場的 `session end` 是不是 `verdict=ok`。
  到 2.1.47 為止這個階梯還沒有在實機被觸發過。
- `old Vulkan compute device left undestroyed`：有場次等不到自己的 GPU 工作、資源沒拆乾淨，換或重建裝置時只丟掉 handle、不銷毀（避免把 server 弄當），留到行程結束。
- `GPU fence wait timed out at shutdown; …` 2.1.47 起行尾多 `(vk=<VkResult>)`。
- `server 10s` 行的 `pipe=`（2.1.47 起改了意思）：這 10 秒的向量是什麼時候取的——`overlap`＝都在硬體編碼期間先取好、`after-encode`＝都在編碼完成後才取（Linux 的 FFmpeg 編碼一律是這個）、
  `mixed`＝兩種都有、`none`＝沒有取；和同一場 `[VIPLE-FRUC-SRV-TX]` 的 `overlapped／after_encode` 一致。新增的 `gpu_pending=` 是「取的時候 GPU 工作已經送出」的張數，
  也就是 2.1.46 以前 `pipe=overlap` 實際代表的意思（而且那時只看最後一張）；舊值 `sync` 不再出現。舊 log 裡的 `pipe=` 是舊語意；`docs/specs/flat_fruc_server_assist.md` §6.8 的舊量測已標註，並有新舊對照表。

#### `[VIPLE-CODEC]` —— 指定的影像編碼被換掉（client，§CODEC-LOG，2.1.47 起）

使用者指定了編碼（設定或 `--video-codec`），實際串流用的是別種時印；只記錄、不改選擇。選「自動」時不會出現。
```
Qt（`moonlight-qt/app/streaming/session.cpp`，文字規則在 `streaming/codecrequest.h`）
[VIPLE-CODEC] AV1 requested but the host does not offer it (host codec modes 0x…, AV1 bits 0x…); falling back to HEVC/H.264
[VIPLE-CODEC] the host does not offer HEVC (requested <編碼>, host codec modes 0x…); falling back to H.264
[VIPLE-CODEC] PyroWave requested but the host does not offer it (host codec modes 0x…); falling back to HEVC/H.264
[VIPLE-CODEC] PyroWave is in the format list but this device has no PyroWave decoder (needs Vulkan 1.3); falling back to HEVC/H.264
[VIPLE-CODEC] no video format left after the host and decoder checks (requested <編碼>); using H.264 as the last resort
[VIPLE-CODEC] <編碼> requested but not usable for this session; using <編碼> (format 0x…)
[VIPLE-CODEC] <編碼> was requested, but the stream is <編碼> (format 0x…)

Android（`Game.java`、`MediaCodecDecoderRenderer.java`，文字在 `utils/CodecRequestNote.java`）
[VIPLE-CODEC] <編碼> requested but <原因>; offering <編碼清單> (formats 0x…)
[VIPLE-CODEC] <編碼> was requested, but the stream is <編碼> (format 0x…)
```
- Qt 依序最多三行：原因（主機沒有／這台沒有解碼器）→ `not usable for this session; using …`（格式鎖定時最後用哪個）→ `was requested, but the stream is …`（解碼器建立時的總檢查）。
  最後一行不管是哪一條路換掉的都會印，包含 VR 雙顯卡在連線前才換成 HEVC 的情況（那條的原因在 `[VIPLE-VR-SESSION]`／`[VIPLE-VR-DUAL]`）。
- Android 的原因有三種：`this device has no usable decoder for it`、`the host does not offer it (host codec modes 0x…)`、`it is not available for this kind of session`。
  平面與 Quest VR 都經過總檢查那一行。
- 典型情況：指定 AV1 連到不能編 AV1 的主機（例如 GTX 16 系列），會看到「the host does not offer it」加 HEVC 的後兩行。

### `[VIPLE-VR-RT-PACE]`／`[VIPLE-VR-HZ]` —— 雙顯卡與 runtime 路徑的更新率與相位（§VR-RT-PACE，2026-12-20）

走我們自己 OpenXR runtime 的場次（雙顯卡 VR 加速、單顯卡的 Windows runtime 路徑、Linux 全部）：server 把 LATCH 控制器的頻率修正與
更新率寫進追蹤共享區的尾端，runtime 的 `xrWaitFrame` 照著走，並把「套用了什麼」寫回戳記共享區。規則在
`Sunshine/tools/linux_vr/runtime/viple_xr_pace.h`。

```
[VIPLE-VR-RT-PACE] following the server: refresh rate and phase (configured 144.0 Hz)     ← runtime：開始照 server 的指令走（每場、每次重新接上各一行）
[VIPLE-VR-RT-PACE] no usable server commands: running at the configured rate (configured 144.0 Hz)   ← runtime：場次結束、或 server 是舊的
[VIPLE-VR-RT-PACE] refresh rate now 120.000 Hz (asked by the server, change 1 this session)          ← runtime：換了更新率
[VIPLE-VR-HZ] applied 144.0 -> 120.0 Hz (negotiated 144.0 Hz) by the game's OpenXR runtime: vsync period 8.333 ms, latch controller restarted, leadUs=… …   ← server：runtime 確認了
[VIPLE-VR-HZ] the game has not started a frame for 1000 ms (loading?); its OpenXR runtime switches at the next one   ← server：遊戲卡在讀取、還沒回報；當作已套用（後面照樣接 applied）
[VIPLE-VR-HZ] the game's OpenXR runtime did not confirm …                                  ← server：沒有接上認得指令的 runtime（例如遊戲剛好正在重開）→ 1.5 秒後拒絕，頭盔把面板換回去、這一場不再試
[VIPLE-VR-HZ] the game was started again in this session; asking its OpenXR runtime for 120.0 Hz again     ← server：同一場裡遊戲重新開啟，補送一次
[VIPLE-VR-HZ] the game is now connected to the host's OpenXR runtime: the host can change the refresh rate mid-session (dual=1)   ← client：開場查詢時遊戲還沒接上，現在可以了
[VIPLE-VR-HZ] the game is not connected to the host's OpenXR runtime yet (or it loaded an older runtime); …   ← client：還不能換（接上之後會自己開始）
```

- runtime 每 5 秒的 `frames=…` 那一行，行尾加 `pace=<server|own> ppm=<修正> period=<ms>`：`own`＝沒有可用的指令，節拍和以前一樣。
- server 的 `[VIPLE-VR-LATCH]` 各行意思不變；這些場次以前寫 `applied` 其實沒有人收，§VR-RT-PACE 起 runtime 真的照做。
- `[VIPLE-VR-MODE] modes for this session …` 行尾加 `dual=0|1`。雙顯卡的場次 `[VIPLE-VR-SYNTH] slots 5s` 在模式表接手之後照印（負擔保護要用）。
- `[VIPLE-VR-CAP] overload … why=refresh-rate`：runtime 的更新率換了，晚到的門檻重新起算。

### `[VIPLE-VR-RT-HEAD]` —— runtime 頭部位置外插與接軌平滑（§VR-HEAD-SMOOTH，2026-12-26）

`Sunshine/tools/linux_vr/runtime/viple_openxr.cpp`（規則在 `viple_xr_head.h`；開關關閉時也印，才能和舊行為對照）。每一場每 10 秒一行：

```
[VIPLE-VR-RT-HEAD] 10s: on=<0|1> frames=<n> extrapMs p50/p95/max=<a>/<b>/<c> over100=<n> sameSampleMax=<n> offMm p95/max=<a>/<b> tauMs=<a> reask=<n>
```

- `on=1`＝這一窗最後一幀有 `head_acc.writes == writes` 且 `flags & kHeadSmooth`（走新公式與平滑）；`0`＝照舊的等速外插（仍記外插與樣本統計）。轉動另外要有 `head_ang_acc.writes == writes`、`flags & kHeadSmooth` 且三個分量有限，否則那一幀轉動照舊等角速度外插。`frames`＝這一窗推進過的新幀數；`reask`＝同一幀時刻被重複詢問（位置沿用同一個結果、轉動用當下的樣本，例如 `xrLocateViews`、`xrLocateSpace(VIEW)`、蓋章各問一次）的次數。
- `extrapMs p50/p95/max`＝每幀外插長度 `t − pose_time_ns`（夾值前，毫秒）的直方圖分位數與最大值；`over100`＝其中 >100 ms 的幀數（舊公式會被上限凍住的那些）。直方圖固定大小，不配置記憶體。
- `sameSampleMax`＝這一窗連續同一筆樣本（`writes` 相同）的最長幀數；server 停頓時會變大。
- `offMm p95/max`＝接軌落差 `off` 長度的分位數與最大值（毫米；關閉時為 0）；`tauMs`＝目前平滑時間常數（0～20 ms；區網短外插時為 0、不做接軌）。
- server 那邊的 `[VIPLE-VR-RT-LEAD] 10s: … headAccMax=<a> headAngAccMax=<b>` 印同一窗頭部線加速度（m/s²）與角加速度（rad/s²）估計的最大長度。

### `[VIPLE-VR-ENCCFG]` —— 使用者的 NVENC 設定在 CUDA 編碼器（§VR-CUDA-TUNE，2026-12-20）

host 端，雙顯卡 VR 加速、Windows 單顯卡的 runtime 路徑、Linux 的 VR。`sunshine.conf` 有寫 `nvenc_preset`／`nvenc_twopass`／
`nvenc_spatial_aq`／`nvenc_vbv_increase`／`nvenc_split_encode` 時才會跟以前不同；規則在 `Sunshine/src/nvenc/nvenc_cuda_tune.h`。

```
[VIPLE-VR-ENCCFG] device=<n> codec=hevc|av1 cfg=P<1-7>/twopass:<…>/aq:<…>/vbv:+<n>%/split:<…> level=<現在>/<最後> (built-in|sunshine.conf[, stepped down earlier|, configured settings refused]) driver: multipass=<0|1|2> aq=<0|1> vbv=<n> bits
[VIPLE-VR-ENCCFG] device=<n> did not accept the configured NVENC settings (<設定>); using the built-in ones        ← warning：驅動不收，退回內建值
[VIPLE-VR-ENCCFG] device=<n> has no custom VBV size; nvenc_vbv_increase is ignored                                  ← warning
[VIPLE-VR-ENCCFG] f=<幀> L: device=… level=… <設定> busy avg/max=…/… ms over=<幀>/<幀> budget=… ms | R: …           ← 雙顯卡，每 300 幀（設定檔有寫、或退過才印）
[VIPLE-VR-ENCCFG] f=<幀> single: device=… level=… <設定> busy …                                                     ← 單一編碼器，同上
[VIPLE-VR-ENCCFG] f=<幀> eye <0|1>: encoding does not fit in one frame (L: … | R: …); stepped down to level <n> <設定>, next frame is an IDR on both eyes   ← warning
[VIPLE-VR-ENCCFG] f=<幀> eye <0|1>: staying within one level of the other eye (…); stepped down to level <n> …     ← warning：兩眼最多差一級，跟著退
[VIPLE-VR-ENCCFG] f=<幀> … but the driver refused faster settings mid-session; keeping these, the next session starts faster   ← warning：中途換不了，這一場照原設定
```
- 設定裡的 `preset`＝設定檔沒寫，用 NVENC preset 帶的值；`split:default`＝沒設這個欄位（驅動自己決定要不要分；`nvenc_split_encode = disabled` 也是這個），明確關掉是 `native_off`；`driver:` 後面是實際交給驅動的值（multipass 0＝關、1＝四分之一解析度、2＝全解析度）。
- `level` 0＝使用者要的，越大越快。開的時候驅動不收使用者設定、改用內建值的那張卡算在最後一級，另一隻眼會跟著退到差一級以內。`busy` 是最近約一秒這張卡一幀花的時間（不含 IDR 與等待畫面；轉換與編碼沒有重疊時包含轉換），`budget` 是目前更新率一個週期的九成。
- 退過就不會升回去；編碼器一分鐘內重開也從退過的那一級開始，`stepped down earlier`。
- 開場那行每開一次編碼器一行（啟動時的探測也算）；retry 那行（`[VIPLE-VR-LINUX] retrying encoder init`）行尾加 `cfg=`。

### `[VIPLE-VR-COMPAT] anti-cheat scan` —— 「自動」用兩張卡之前看反作弊（§AUTO-ALL，2026-12-20，Linux server）

```
[VIPLE-VR-COMPAT] anti-cheat scan appid=<id> build=<buildid|?> result=<none|found|too_large|unknown> ms=<耗時>
```
- 「自動」、沒有已知設定的遊戲、其他條件都成立時才看；同一個 build 只看一次（`unknown` 下次再看）。
- `result` 不是 `none` 時接著是 `[VIPLE-VR-DUAL] decision single … code=` 帶原因。`unknown`＝遊戲資料夾讀不到、是空的、或裡面有讀不了的目錄，`too_large`＝檔案太多、沒看完。

### §VR-DUAL-AV1（雙顯卡 VR 支援 AV1）

Windows 主機在允許 VR AV1、擷取支援 AV1、未停用雙顯卡且兩張實際編碼卡皆由 `av1_support` 查到支援（`1`）時，於 `/serverinfo` 宣告 `VIPLE_VR_SERVER_CAP_DUAL_AV1`（`0x8000`）。只有「client 選 AV1 ＋ client 宣告 `VIPLE_VR_CLIENT_CAP_DUAL_AV1`（`0x800`）＋ 兩張實際負責編碼的卡都支援 AV1 且未記入雙卡 AV1 失敗紀錄」全成立時，一卡一眼才使用 AV1；任何一項不成立皆維持既有的 HEVC 路徑。

host：
```
[VIPLE-VR-DUAL] AV1 support check: devices=<d0>/<d1> av1=<a0>/<a1>
[VIPLE-VR-DUAL] codec AV1 for one GPU per eye: <reason> (devices=<d0>/<d1> av1=1/1 appid=<id>)
[VIPLE-VR-DUAL] codec HEVC instead of AV1: <reason> (devices=<d0>/<d1> av1=<a0>/<a1> appid=<id>[, offered by vrDualCodecs])
[VIPLE-VR-DUAL] /resume of a one-GPU-per-eye session: keeping AV1 (<reason>)
[VIPLE-VR-DUAL] /resume of a one-GPU-per-eye session: codec HEVC instead of AV1 (<reason>)
[VIPLE-VR-DUAL] AV1 dual-GPU overrides recovery policy <wave|rfi_hold> -> idr_hold (both eyes recover on IDR together)
[VIPLE-VR-DUAL] decision dual appid=<id> code=0 reason=<…> codec=<av1|hevc> av1=<on|off (<reason>)>
[VIPLE-VR-DUAL] eye <0|1> encoder ready device=<n> codec=<av1|hevc> <W>x<H> …
[VIPLE-VR-DUAL] AV1 dual encoder open failed on second GPU (device <n>, failure <k>/3); <dual-GPU sessions use HEVC for 10 minutes, then AV1 is tried again|dual-GPU AV1 stays off until the server restarts>. Trying both eyes on the first GPU   (warning)
[VIPLE-VR-DUAL] capture conn=<n> is on CUDA device <d> whose NVENC has no AV1, but this session negotiated dual AV1; marked dual-AV1 failure and not importing[ (switching to single GPU)]   (error)
```
client：
```
[VIPLE-VR-DUAL] AV1 dual decode probe: <two hardware AV1 decoders ok|unavailable (using HEVC fallback)> (<W>x<H>@<hz> per eye, vrCaps DUAL_AV1=<0|1>)
[VIPLE-VR-DUAL] AV1 dual decode probe: skipped (<reason>, vrCaps DUAL_AV1=0)
[VIPLE-VR-DUAL] negotiated: two pictures per frame (codec=<av1|hevc> asked=<0|1>[ via vrDualCodecs])
[VIPLE-VR-DUAL] frame <n> (<bytes> bytes, <av1|hevc>) does not hold two pictures   (warning)
[VIPLE-VR-LOSS] decoder stall (eye <L|R>): no output for <ms> ms (threshold <ms> ms) until frame <n>, <k> frames queued behind it — <reporting LOSS|LOSS already reported>, dropping them and waiting for a keyframe (#<count>)   (warning)
```
- `av1=1/1` 才會走雙卡 AV1；`0` 表示該卡不支援、`−1` 表示查不到（例如 CUDA/NVENC 載入失敗或找不到第二張卡），都會退回 HEVC 雙卡；`/serverinfo` 查不到（`−1`）時不快取、下次再查。
- 開啟第二張卡 AV1 編碼器失敗或擷取環落在無 AV1 的第二張卡時，只寫入獨立的雙卡 AV1 失敗紀錄（不影響單卡 `av1_support()` 快取），這一場照 HEVC 既有流程退回第一張卡或單卡重開，避免整場沒畫面或右眼停空。開不起來的隔 10 分鐘之後那一場再試，連續 3 次都不行才停用到 server 重啟（開成功一次就從頭算）；查到沒有 AV1 的卡直接停用。
- client 只在主機宣告 `VIPLE_VR_SERVER_CAP_DUAL_AV1`（`0x8000`）、雙顯卡未關閉且非強制軟體解碼時才開兩個 AV1 硬體解碼器探測；否則直接略過並印 `skipped` 行。

### §VR-LAUNCH-LEFTOVER／§VR-GUARD-IDLE-STEAMVR（2026-12-20）

場次在 Steam 還沒完成準備（例如 `ProcessingShaderCache`）時結束，專用監看執行緒繼續追蹤同一個 ActionID，避免遊戲之後自己開在主機桌面上（並帶起 SteamVR）；Linux 上沒接頭盔的閒置 SteamVR 會自動關閉，不再擋住後續每一場。

```
[VIPLE-VR-ORCH] leftover launch: Steam is still preparing appid=<id> (ActionID <n>, <task>) after the session ended - watching for up to 20 min so the game does not start on the host by itself
[VIPLE-VR-ORCH] leftover launch: Steam is still preparing appid=<id>, but <Steam was restarted during the session|it saw <n> launch(es) of this title and this session sent <m>> - not watching (the pending launch may be someone else's)
[VIPLE-VR-ORCH] leftover launch: Steam is still preparing appid=<id>, but the same title was launched again after this session's launch - not watching (it belongs to the newer launch)
[VIPLE-VR-ORCH] leftover launch: appid=<id> started after the session ended - stopped it (<行程>)        (warning)
[VIPLE-VR-ORCH] leftover launch: appid=<id> done (<started again|steam restarted|dialog|stopped|finished|timeout|cancelled|replaced>) after <ms> ms
[VIPLE-VR-ORCH] leftover launch: quit the SteamVR it started: <exited|killed|failed|not_running>        （只有 Windows）
[VIPLE-VR-ORCH] steamvr left over from an earlier launch: stopping it before choosing the runtime (reason=<force|leftover>)
[VIPLE-VR-ORCH] steamvr left over from an earlier launch: <stopped|still running> (reason=<force|leftover>) ms=<ms>        （still running 為 warning）
[VIPLE-VR-GUARD] SteamVR started recently (<ms> ms ago) without vrcompositor yet - waiting up to 20 s to see if a headset connects
[VIPLE-VR-GUARD] SteamVR was open on this computer without a headset - closed it to start this session (ms=<n>)
[VIPLE-VR-GUARD] another headset is using SteamVR (<who>); not switching the OpenXR/OpenVR settings and aborting this launch        (warning)
```
- `not watching`: 場次結束時 Steam 還在準備，但不確定那一次啟動是不是這一場送的（場次中同一款出現的 `ActionID` 比送出的啟動多、Steam 重開過、或送出之後同一款又有新的啟動）→ 不登記監看，遊戲之後可能自己開在主機桌面。
- `leftover launch`: 同時最多監看 4 款，同一款再送出新的 `/launch` 或 `/resume`（VR 或平面）立即取消（`cancelled`）。Steam 走到 `CreatingProcess` 之後才會停行程；Windows 另外會關掉這次啟動帶起來的 SteamVR（走到最後幾步之前就開著的、或有 VR 場次在用的不動）。
- `steamvr left over from an earlier launch`: Windows `/launch` 協商時發現 SteamVR 正在跑，且不收掉就會用不了雙卡／我們的 runtime；只有帶 `vrForce=1`（`reason=force`，沒有其他 VR 場次）或上一場 leftover watch 還在進行、SteamVR 是 watch 開始之後才啟動且沒有實體頭盔在用（`reason=leftover`）才收。先停掉留下來的遊戲、等 SteamVR 啟動滿 20 秒再以既有函式請它退出；成功後才繼續做雙卡／runtime 的判斷，失敗或逾時照舊走 SteamVR 單顯卡。原本就會走 SteamVR 的路徑不動。
- `SteamVR was open on this computer without a headset`: 只有 `vrmonitor`／`vrserver`（無 `vrcompositor`）且已啟動滿 20 秒時，送 SIGTERM 並最多等 8 秒；關之前會再連看 3 秒；關不掉或出現 `vrcompositor`（含 ALVR 改名的 `vrcompositor.real`，行程名稱用字首比）則改報 `another headset is using SteamVR`，立即以 `VIPLE_VR_STATE_CODE_OTHER_HMD_ACTIVE` 失敗（不寫相容紀錄、不退階、不開遊戲）。

### `[VIPLE-VR-FOCUS]` —— 遊戲視窗保持前景與未進 VR 提示（§VR-FOCUS／§VR-GAME-NOT-IN-VR）

Windows 主機走 SteamVR 時，每場每秒檢查 SteamVR 場景程式 pid 與啟動的遊戲主視窗：除了把遊戲視窗拉回前景，也會在這款遊戲還不是場景程式、同一遊戲視窗連續存在滿 90 秒時通知頭盔（`VIPLE_VR_NOTICE_GAME_NOT_IN_VR = 9`），之後每 60 秒再通知一次，整場最多 3 次；這款遊戲一旦當上場景程式（已進 VR）就歸零並整場停用。場景程式分三種看待（`vr_not_in_vr.h` 的 `scene_e`）：這一場啟動的遊戲（映像在遊戲的安裝資料夾裡、而且同一款的上一次執行不是還在關）才算進了 VR；SteamVR 自己的程式（SteamVR Home、房間設定，映像在 SteamVR 的安裝資料夾裡）跟沒有場景程式一樣，遊戲視窗開著就照常計時；認不出來的（同一款的上一次執行還在關、SteamVR 重啟後留著的舊 pid、讀不到路徑）不計時、也不停用，每 10 秒重認一次。設了 `vr_launch_hooks` 的遊戲（靠注入才變成 VR）整場不提示。

host：
```
[VIPLE-VR-FOCUS] launched game pid=<pid> has been open for <n> s without entering VR - telling the headset (<k>/3)
[VIPLE-VR-FOCUS] not-in-VR notice off: this game has a vr_launch_hooks entry
```
client：
```
[VIPLE-VR-FOCUS] host: the game is open but has not entered VR
```

### 控制連線與傳檔四個缺口修正（§INPUT-RESEND-HELD、§CTRL-BADTAG-BUDGET、§TUNNEL-SEND-DEADLINE、§XFER-SEND-AS-USER）

#### §INPUT-RESEND-HELD —— 控制連線重連後補送按著的輸入（client）
`moonlight-common-c/src/ControlStream.c`（Qt 與 Android 兩份一致）
```
[VIPLE-INPUT] control reconnect: re-sent <n> held input(s)
```
- ENet 控制連線重連成功並解開 `enetMutex` 後呼叫 `inputResendHeld()`；只有 `IS_SUNSHINE()` 且補送數大於 0 時印出。順序為修飾鍵 → 一般鍵（各自維持按下先後）→ 滑鼠鍵 → 不在原位的手把。

#### 手把軸值與絕對座標滑鼠改成不保證送達（client，2.1.196 起）
`moonlight-common-c/src/InputStream.c`（規則 `InputLatest.h`；Qt 與 Android 兩份一致）
```
[VIPLE-INPUT] axes and pointer: unreliable=<n> edges=<n> confirms=<n>
```
- 場次結束時一行，這一場動過手把軸值或絕對座標滑鼠才印。`unreliable`＝只有軸值（或指標位置）改變、掉了由下一筆補上的筆數；
  `edges`＝按鍵、扳機換格、手把增減，照舊保證送達；`confirms`＝停下 30 ms 後（或指標按下之前）補送的最後狀態。
- 只對 Sunshine 系 host 生效；GFE 與更早的協定全部照舊可靠，不會有這一行。掉包時搖桿還是一頓一頓，先看有沒有這一行。

#### §CTRL-BADTAG-BUDGET —— 控制訊息驗證失敗容忍額度（host）
`Sunshine/src/stream.cpp`（規則在 `Sunshine/src/ctrl_bad_tag.h`）
```
[VIPLE-CTRL] dropped a control message that failed verification (<n> in the last 10 s; the session ends at 10)   (warning)
```
- `IDX_INPUT_DATA` 與 `IDX_ENCRYPTED` 解密驗證失敗且 `ctrl_addr_revert_on_bad_tag` 未退回時，記錄到 10 秒滑動視窗；未滿 10 則只丟掉該則，於第 1 則及之後每 5 則印一次 warning。第 10 則照舊印 `Failed to verify tag` 並結束場次。

#### §TUNNEL-SEND-DEADLINE —— UDP 中繼隧道送出緩衝滿丟包彙總（host）
`Sunshine/src/tunnel_session.cpp`（規則在 `Sunshine/src/tunnel_send_wait.h`）
```
[TUNNEL] send buffer full: dropped <n> packets in the last <s> s (the uplink cannot keep up)   (warning)
```
- `_udp_sock` 設為非阻塞；遇到 `would_block` 先放鎖最多等 20 ms，逾時則丟包並回 `true`（不切 WS），接下來 200 ms 內再遇到 `would_block` 直接丟棄不等待。第一筆立刻印，之後每 5 秒最多一行。

#### §XFER-SEND-AS-USER —— 主機送檔改以登入使用者身分檢查與開檔（host）
`Sunshine/src/file_transfer.cpp`
```
[VIPLE-XFER] queue_send_to_client: cannot inspect the file (ext=<.ext|other> name_len=<n>) as=signed-in user (no signed-in user token|impersonation failed)   (warning)
[VIPLE-XFER] queue_send_to_client: file_size failed (ext=<.ext|other> name_len=<n>) as=<signed-in user|self>: <err>   (warning)
[VIPLE-XFER] queued send-to-client token=<prefix>... ext=<.ext|other> name_len=<n> size=<n> as=<signed-in user|self>   (info)
[VIPLE-XFER] open_for_send failed (ext=<.ext|other> name_len=<n>) as=<signed-in user|self> <err=<n>|(could not act as that user)|(no signed-in user token)>   (warning)
```
- Windows 以 LocalSystem 服務執行時，登記 `to_client` 送檔會取得登入使用者權杖並於該身分下檢查存在／大小與開檔；取不到權杖或模擬失敗時不退回服務身分。
- §REVIEW-1224（2.1.196 起）：傳檔的 log（主機收檔與送檔、Android client）info 以上不印檔名與路徑，只有 `ext=`（1～5 個英數字，其他印
  `other`）與 `name_len=`（UTF-8 位元組數）；完整路徑在主機的 debug 等級（`token=<前 8 碼>... source=|target=<路徑>`）。token 一律只印前 8 碼。

### `[VIPLE-FRUC-PACE]` —— Android 補幀呈現節拍與到達間隔（Android `FrucRenderer.java`／`FrucPresentPacer.java`，§D3，2026-12-22 起）

診斷用的逐張到達紀錄：`adb shell setprop log.tag.VIPLE_PACE DEBUG` 之後開的場次每 60 張印一行 `[VIPLE-FRUC-TRACE] slot_us=<輸出間隔> ratio=<倍率> gap_us=<離上一張的微秒數[/前面少掉的張數],…>`，平常不印。

logcat tag 為 `FRUC`，每 10 秒一行，只有在補幀執行中才會出現：

```
[VIPLE-FRUC-PACE] 10s: src=<張數> gap_p50=<ms> gap_p95=<ms> gap_max=<ms> late=<張數> slip=<張數> margin_ms=<目前緩衝> held=<張數> offset_p50=<ms> offset_p95=<ms> offset_max=<ms> skipped=<格數> stalled=<張數> tex_wait_ms=<ms>
```

| 欄位 | 意義 |
|---|---|
| `src` | 這個 10 秒視窗進入補幀流程的來源畫面張數 |
| `gap_p50` / `gap_p95` / `gap_max` | 相鄰兩張來源畫面進入補幀流程的 `System.nanoTime()` 間隔（毫秒，nearest-rank 百分位） |
| `late` | 到達比「預期呈現基準＋緩衝」晚超過半個輸出間隔的張數 |
| `slip` | 到達時已經超過預期呈現基準，呈現時間被迫往後推、節拍重設到現在的張數 |
| `offset_max` | 最多讓一張多等多久；遠大於 `offset_p95` 表示節拍被推太遠，螢幕會停住 |
| `skipped` | 已經過期而沒送的補幀格數 |
| `stalled` | 停 100 ms 以上，或連線差而且前面剛少掉畫面，因此沒有補的張數 |
| `tex_wait_ms` | 等空貼圖的總時間；送圖排太遠時會變大 |
| `margin_ms` | 列印當下（套用本 10 秒調整後）的自動緩衝，範圍 0～一格輸出間隔 |
| `held` | 2.1.197 起：晚到超過一格但節拍不動的張數（偶爾一張晚到，或停一下之後整批補到）；過期的格子不送 |
| `offset_p50` / `offset_p95` | 2.1.197 起：節拍讓畫面多等了多久（呈現基準 − 到達，毫秒）。偶爾一張晚到之後 `offset_p95` 應該還是跟平常差不多 |

- 節拍：`cadenceNs` 每張加一個來源幀間隔（`vsyncPeriodNs` × 實際倍率）；`presentBaseNs = max(now, cadenceNs + marginNs)`。晚到（slip）時 `cadenceNs = now - marginNs`，不累積延遲；第一張、解析度／幀率／倍率改變時重設節拍。2.1.197 起（§REVIEW-1224 P8-2）：前 15 張都沒有晚到、這一張晚超過一格，或前一張也是這樣留下來而且正在補到，節拍不動（`held`）；最近 60 張裡最不提早的那一張提早多少，就每張收回它的 1/20（最多 1 ms，不到 0.3 ms 不收）；連續 8 張都比現在早超過兩個來源間隔才直接回到現在（封包成批到時不會每一批跳一次）；主機的幀號跳過幾張，節拍就多走幾格；`frameLate`／`connectionPoor` 略過分支不再重設。以前是每張最多收 0.2 ms，而且中間有一張不提早就重算。
- 緩衝：10 秒內晚到超過 3 次（2.1.197 起連續好幾張算一次）加半格（上限一格輸出間隔 `vsyncPeriodNs`）；連續 30 秒（3 個視窗）`late = 0` 減半格（下限 0）。

### `[VIPLE-DEC]` —— 放生解碼執行緒後的 Pacer 拆解與快速離開（client `ffmpeg.cpp`／`main.cpp`，§DEC-ABANDON-EXIT，2026-12-22 起）

```
[VIPLE-DEC] decoder thread did not stop within <ms> ms (stuck in the hardware decoder) - leaving it and its decoder objects behind (frames in=<n> out=<n> dec=<相位> <ms> ms render=<相位> <ms> ms renderQueue=<n> lastOut=<ms> ms ago)   (warning)
[VIPLE-DEC] pacer thread(s) did not stop within <ms> ms (vsync=<stopped|stuck> render=<stopped|stuck>) - leaving the pacer behind   (warning)
[VIPLE-DEC] exiting with an abandoned decoder thread - skipping decoder teardown (count=<n>)   (warning)
```

- `decoder thread did not stop ...`：括號裡的相位與時間 2.1.187 起才有（各平台），說明它卡在哪一步、卡了多久；相位的意思同 `[VIPLE-FREEZE]`。`lastOut=0` 表示沒有解出過畫面。
- `pacer thread(s) did not stop ...`: 解碼執行緒逾時被放生後，`FFmpegVideoDecoder::reset()` 改呼叫限時停止（500 ms）取代會永久死鎖在 D3D11 `m_ContextLock` 上的 `delete m_Pacer`。逾時時將仍卡住的執行緒 detach 並保留 `Pacer` 物件不釋放，讓串流視窗可以關閉並回到主畫面或結束行程。
- `exiting with an abandoned decoder thread ...`: 本次行程至少有一次放生過卡在硬體解碼器的執行緒。印出此行之前已完成 `LogDrop::markCleanExit()`；之後完成 log flush 與單一實例 mutex 釋放，Windows 以 `TerminateProcess`（跳過 `atexit(SDL_Quit)`、靜態解構與驅動 `DllMain`）、其他平台以 `std::_Exit` 結束，避免行程離開時撞上殘留執行緒而卡死或被誤判為異常結束。

### Windows 自我更新 `vr\` 檔案佔用處理（host `self_update.cpp` 內嵌腳本 `config\self_update.log`，§4.10／T45，2026-12-22 起）

`self_update.log` 與失敗時的 `config\self_update.result`：

```
vr files not in use - replaced normally
vr files held by the Steam client (<佔用者>) - will replace vr\ in place
vr files held by the Steam client - replaced in place (<N> moved aside)
vr files held by unknown process (no SteamVR running) - replaced in place (<N> moved aside)
vr cleanup: removed <N> leftover *.old-* file(s), <M> still in use
ERROR: VR update aborted: vr files in use by <佔用者>
ERROR: VR update aborted: vr files in use (holder list unavailable, Restart Manager query failed)
ERROR: VR update aborted: vr files in use (Restart Manager reported no holding process)
```

- `vr files not in use - replaced normally`: `vr\` 下沒有檔案被鎖住，照舊整目錄改名 `.old` 後放入新版。
- `vr files held by the Steam client (<佔用者>) - will replace vr\ in place`／`vr files held by the Steam client - replaced in place (<N> moved aside)`: 用 Windows Restart Manager（`rstrtmgr.dll`）查被鎖檔案的佔用者，全部都是 Steam 用戶端（行程名稱是 `steam.exe`／`steamwebhelper.exe`，而且 `Path` 在登錄讀到的 Steam 安裝目錄底下）時改為逐檔替換；被鎖的舊檔改名為 `<檔名>.old-<時間戳>` 留在原資料夾，`<N>` 為改名時處於鎖定狀態的檔案數。`<佔用者>` 只列行程名稱與 pid，不記路徑。
- `vr files held by unknown process (no SteamVR running) - replaced in place (<N> moved aside)`: 後備路徑，保留給更新開頭清理 `*.old-*` 備份檔時發現刪不掉（仍被佔用）而改走就地替換的情況；正常佔用判定已不再因「行程模組清單讀不到」放行。
- `vr cleanup: removed <N> leftover *.old-* file(s), <M> still in use`: 每次更新開頭清理先前留下的 `*.old-*` 備份檔；刪不掉代表仍被載入，保留至下次再清。
- `ERROR: VR update aborted: vr files in use by <佔用者>`: Restart Manager 找到的佔用者是 SteamVR 核心行程（`vrserver`／`vrcompositor`／`vrmonitor`）、非 Steam 用戶端的其他行程、名稱是 Steam 但路徑不在 Steam 安裝目錄，或是行程已消失／讀不到名稱；`<佔用者>` 是行程名稱與 pid（不含路徑）。不動任何檔案並中止；對應寫入 `self_update.result` 的內容為 `FAILED vr files in use by <佔用者>`。
- `ERROR: VR update aborted: vr files in use (holder list unavailable, Restart Manager query failed)`：`Add-Type`／Restart Manager API 失敗，查不到佔用者（`Get-FileLockHolders` 回 `$null`），中止。
- `ERROR: VR update aborted: vr files in use (Restart Manager reported no holding process)`：有檔案被鎖住，但 Restart Manager 回報空清單（不確定），中止。另外 Steam 名稱行程的 `Path` 讀不到、或登錄讀不到 Steam 安裝目錄時記為 `vr files in use by unknown process(es): <佔用者> (Steam install path unavailable)`；以上 `self_update.result` 都是 `FAILED <同一段原因>`。

### 自我更新：確認新版在服務、中斷還原與互斥（§REVIEW-1223 R9，2.1.193 起）

Windows（`config\self_update.log`，內嵌腳本）：

```
new server probed: version=<版號> servedBefore=<True|False> stableBefore=<True|False>
server answers /serverinfo with version <版號> after <N> s
server process is stable; /serverinfo was not reachable before the update either, so it is not required
WARN: cannot verify the new version: <原因>; keeping the backups
the previous version is serving again
ERROR: the previous version is not serving after the rollback: <原因>
previous update was interrupted while replacing files; restoring <N> entries
interrupted update handled (<N> item(s) restored)
ERROR: interrupted update not fully restored (<N> step(s) failed); keeping the record for the next try
an earlier update was interrupted, but the files were replaced since; dropping its record
<N> file(s) are in use; trying again for up to <S> s                    （換回舊版時檔案被占用，每 2 秒再試）
the files were released and restored
the rollback is incomplete and the server is not serving; restoring again   （最多三次）
the previous version was not running steadily before the update either; not marking this version as bad
WARN: <N> new file(s) could not be flushed to disk
<檔案或資料夾> was in use; moved aside after <N> s                        （往前換檔時被占用，等到放開了）
the server was reinstalled while the new version was being checked; leaving the installed files as they are
trying the new server once more                                          （試跑 --version 失敗，隔 3 秒再一次）
version <版號> was interrupted right after starting; it may be installed once more
version <版號> was interrupted right after starting for the second time; marking it as bad
Windows is shutting down; not marking version <版號> as bad
```

- 更新成功＝新版真的在服務：動檔案前先試跑一次新版（開不起來就以結束碼 10 結束、不動檔案）；重啟後要從本機 `/serverinfo` 讀到新版號而且同一個行程穩定 10 秒，期限 90 秒（行程一直活著就延長到 180 秒）。沒達到就換回舊版、寫 `self_update.result`（`FAILED version …`）與 `self_update.bad`（版號＋時間）。`servedBefore=False`＝更新前舊版就讀不到，這時只要求行程活得穩。`stableBefore=False`＝更新前連一個活滿 60 秒的 server 都沒有（例如埠被別的程式占用）：新版起不來時照樣換回舊版，但不寫 `self_update.bad`。新版的服務啟動不了，也照同樣的條件寫。
- 新版啟動之後、還沒確認就中斷（斷電、當機、重開機），開機還原後把版號記在 `self_update.interrupted`；同一版第二次才寫 `self_update.bad`。之後有任何一版確認成功，兩個檔都刪掉。
- `self_update.swap` 是換檔記錄，確認新版在服務才刪；開機時服務看到還在的記錄會先還原再開 server（確認期間或換回途中斷電也算）。手動解壓縮蓋上新版之後要把它刪掉。更新腳本在確認途中被結束（例如使用者登出）時它會留著：server 啟動滿 5 分鐘後看一次，記錄裡啟動的就是正在跑的這一版、而且沒有人拿著 `self_update.lock`，就補上「不必還原」再刪掉；有人拿著就 5 分鐘後再看。`self_update.lock`＝正在更新，第二個更新以結束碼 9 結束、不動任何東西；server 的安裝與解除安裝程式也先看它，有人拿著就請使用者稍後再試（靜默模式直接以 2 結束，安裝紀錄有 `An automatic update is still in progress`）。舊的安裝程式與手動解壓縮不看這個鎖：確認期間 `viplestream-server.exe` 被換過，就不換回舊版、也不寫結果檔。phase 多一個 `verifying`。
- 往前換檔時，要搬走的檔案或資料夾裡有檔案被別的程式開著，會每 0.5 秒再試，最多 15 秒（`vr\` 是 5 秒，之後改成逐檔就地替換）。一直沒放開就換回舊版，`self_update.result` 是 `FAILED cannot move <名稱> aside; a file in it may be in use`，系統給的原因在 log 的前一行。結果檔是 UTF-8、不帶 BOM。
- 改到內嵌的更新腳本或安裝程式檢查更新鎖的那一段時，在 Windows 跑 `python Sunshine/tests/windows/test_update_script.py`（約一分鐘；只動暫存資料夾裡的假安裝目錄，不需要系統管理員）。
- `viple_files.txt`（安裝目錄，server 與 client 都有）：安裝程式與自動更新放過的檔案，解除安裝只刪清單上的。

host `[VIPLE-UPDATE]`（`sunshine.log`）：

```
[VIPLE-UPDATE] auto install v<版號> skipped: it did not start on this PC and was rolled back (the tray menu can still install it)
[VIPLE-UPDATE] v<版號> did not start on this PC before; it will not be installed automatically
[VIPLE-UPDATE] installing needs administrator rights; package kept, waiting for tray Install update
[VIPLE-UPDATE] removed an older downloaded package <檔名>
[VIPLE-UPDATE] nobody finished checking this version, but it has been running for a while; keeping it   （Windows）
[VIPLE-UPDATE] cannot close the record of the last update; the previous version may come back after a restart
[VIPLE-UPDATE] cannot start the update record thread: <原因>
[VIPLE-UPDATE] supervised portable update rc=<N>            （Linux 可攜版、使用者模式：更新腳本跑在 server 的單元外）
[VIPLE-UPDATE] cannot start a systemd scope; updating without it
[VIPLE-UPDATE] the update script restarts the server and checks the new version
```

- Linux 可攜版（使用者模式）的確認與換回由腳本做，結果同樣寫在 `self_update.result`／`self_update.bad`，過程在 `~/.config/sunshine/self_update.log`（`server answers /serverinfo with version …`、`the server keeps restarting (N starts in T s)`、`the previous version is running again`）。`.deb` 裝好後試跑失敗回 5：不重啟，舊版繼續服務。可攜版回 6＝換回舊版了，但舊版更新前就活不穩，不記成壞的。結果檔寫在每次重啟之前，讀到它的那次啟動才會跳通知。
- Linux `.deb` 更新（2.1.205 起）：有 `apt-get` 時先 `apt-get -s install` 模擬；模擬失敗就不執行真正的安裝、不停服務、不動舊檔，也不再退回 `dpkg -i`（`dpkg -i` 會先拆封新版才發現相依不足，留下半套）。沒有 `apt-get` 才直接用 `dpkg`，且先比對 `.deb` 的 `Depends`（含 `|` 替代與版本條件，用 `dpkg --compare-versions`）再跑 `dpkg --dry-run -i`（舊 dpkg 退回 `--no-act`；兩者都不支援才只靠 Depends）。`dpkg` 狀態是半套（`iU`、`iF`、`iH`、`iW`、`it`、`reinst-required`、待移除／清除）時強制 `--reinstall`／重裝，下一次更新或同版手動重試要能修復。helper 結束碼：2＝安裝失敗（鎖住、磁碟滿等暫時性，沿用 `self_update.tried` 的 24 小時），7＝安裝前確認這台裝不了（相依不滿足、套件被拒），舊檔完整保留，寫 `self_update.bad`（`<版號> <epoch> start|install`，第三欄 install／start；舊兩欄視為 start），自動更新不再下載／重試同一版、手動仍可重試、下一版照常。log 行：`cannot install viplestream-server <版號> on this PC: apt-get -s install rejected it (dependencies are not satisfied); previous version untouched`、`cannot install viplestream-server <版號> on this PC: missing dependency: <子句>; previous version untouched`、`cannot install viplestream-server <版號> on this PC: dpkg --dry-run rejected it; nothing was changed`、`install postponed: apt-get simulation failed because apt is locked by another process; nothing was changed`、`install postponed: dpkg is locked or the system is temporarily not ready; nothing was changed`（其餘暫時性原因同樣是 `install postponed: ...`，例如 not enough disk space／filesystem I/O error／network error）、`viplestream-server is in a partial dpkg state (<版號>); will reinstall/configure it`、`install failed: not enough disk space; previous version may be incomplete (see messages above)`（鎖住、磁碟、I/O、網路各有對應一行，其餘是 `install failed: apt-get install returned an error…`／`install failed: dpkg -i returned an error…`）。失敗時最後一行（原因）連同 `(installer exit N)` 寫進主機 log 的 `[VIPLE-UPDATE]` 警告，也寫進 `<config>/self_update.result` 第一行 `FAILED <原因>`；圖示下次啟動與網頁的 log 檢視看得到（用既有機制，沒有新選項）。
- `cannot execute the updated server (<errno>); starting the current file again`：更新後自己重啟時開不了新版的入口，退回正在執行的檔案。那時 log 檔已經關了，只會出現在標準輸出（systemd 服務看 `journalctl`）。

頭盔 `auto-update.log`：`release API failed; using the checksum file`（改讀 `SHA256SUMS`）、`reusing the downloaded <檔名>`、`v<版號> failed to install <次數> times; trying again a day after the last attempt`（滿 3 次之後一天試一次；真的再試的那次印 `trying once more today`）。

client `viple_update.log`：`keeping the files of an interrupted update until this one is done: <資料夾>`、`the list of installed files was not updated; …`。

### §T59：中繼 `/cancel` 逾時與經中繼的 QUIC 憑證指紋（2026-12-22）

host（`Sunshine/src/relay.cpp`）：
```
[RELAY-PROXY] Request: /<serverinfo|applist|launch|resume|cancel> (from=<relay client id>)   (info)
[RELAY-PROXY] Response: <status> (<bytes> bytes)   (info)
[RELAY-PROXY] /<launch|resume|cancel> rejected: too many background requests   (warning)
```
- §T59：`/launch`、`/resume`、`/cancel` 轉給本機 nvhttp 的請求改在背景執行緒做（最多同時 16 個），relay 執行緒不再被卡住，其他 client 的 `/serverinfo` 等請求照常回應；這三個端點等 30 秒（原本只有 `/launch`、`/resume` 30 秒，`/cancel` 5 秒會讓超過 5 秒的合法結束回 500）。權限不足、session 不屬於這個 client 等失敗仍照主機實際回應（401／403 等）回報。服務停止時背景執行緒最多 200 ms 內收尾並在收尾時 join。

client（Qt 與 Android 的 §QUIC-PIN，2026-12-22）：
```
[VIPLE-QUIC-PIN] using the fingerprint from the relay response (verified relay channel)   (Qt：Info；Android：LimeLog.info)
[VIPLE-QUIC-PIN] ignoring the fingerprint from an unverified relay response - the QUIC connection stays unverified   (warning)
```
- §T59：經中繼的 `/launch`、`/resume` 回應也會帶 `<VipleStreamQuicCertSha256>`（主機只給已簽章的配對裝置）。relay 通道有驗證（wss 走 RelayTls 的系統信任或釘選；relay PSK 只驗身分、不算）時，client 照直連的規則讀取並交給 common-c 在 QUIC 握手時比對；通道沒有驗證（明文 ws）時忽略這個指紋，維持舊主機沒給指紋時的不驗證行為。回應沒有這個元素（舊主機）時不印這兩行、維持原本行為。既有欄位與 wire 協定沒有改變。

### §T61：主機開場中途失敗時的收尾（host `Sunshine/src/stream.cpp`，2026-12-22 起）

```
[VIPLE-SESSION-START] rolled back after an exception: <哪一段>             （Error）
[VIPLE-SESSION-START] stopping the session after an exception: <哪一段>    （Error）
```
- 第一行：場次還沒標成執行中就丟例外（或拿不到廣播參照），已依相反順序收掉建立過的東西，client 收到開場失敗。
- 第二行：已經標成執行中才丟例外，改照正常結束的流程收。
- `<哪一段>` 是程式裡的固定代號（例如 `video thread`、`running sessions`），不含位址或名稱。正常開場兩行都不會有。

### 中繼隧道只收開場宣告過的 peer UUID（host `Sunshine/src/relay.cpp`、`nvhttp.cpp`、`stream.cpp`；client `relaytunnelpeers.h`／`RelayTunnelPeers.java`，2026-12-22 起）

client 在 `/launch`、`/resume`（經中繼簽章的與 HTTPS 直連的）多帶 query 參數 `viplerelay_tunnels=<tcp peer uuid>[,<udp peer uuid>]`，宣告這一場實際會用來開中繼隧道的 peer UUID；Qt 帶 TCP 與 UDP 兩個，Android 只有 TCP 隧道所以只帶 TCP。新的開場嘗試（換路備援、resume 改 launch 重試、下一場）重新產生並在新請求重新宣告；同一場的隧道沿用同一個值，重連訊息也用同一個。

host（`sunshine.log`）：
```
[VIPLE-RELAY-BIND] opening bound to <N> tunnel peer(s): <短碼>[,<短碼>...] (client=<短碼>, session=<id>)   (info)
[VIPLE-RELAY-BIND] legacy opening without tunnel peer declaration (client=<短碼>, session=<id>)   (info)
[VIPLE-RELAY-BIND] malformed tunnel peer declaration on opening; its tunnel peers will be rejected (client=<短碼>, session=<id>)   (warning)
[VIPLE-RELAY-BIND] tcp_tunnel_open accepted for declared peer <短碼>   (info)
[VIPLE-RELAY-BIND] legacy tcp_tunnel_open without peer declaration accepted (peer=<短碼>)   (info)
[VIPLE-RELAY-BIND] rejected tcp_tunnel_open from undeclared peer <短碼> (no recent opening declares this peer)   (warning)
[VIPLE-RELAY-BIND] rejected tcp_tunnel_open (peer=<短碼>): relay_psk is not set on this host   (warning)
[VIPLE-RELAY-BIND] flow matched the session's declared peer (flow_id=<id>, peer=<短碼>)   (info)
[VIPLE-RELAY-BIND] legacy session accepted flow without peer declaration (flow_id=<id>, peer=<短碼>)   (info)
[VIPLE-RELAY-BIND] flow_id=<id> peer=<短碼> did not match any session declaration; keeping it pending   (warning)
[VIPLE-RELAY-BIND] flow notification from undeclared peer dropped (peer=<短碼>)   (warning)
[VIPLE-RELAY-BIND] legacy flow notification without peer declaration accepted (peer=<短碼>)   (info)
[VIPLE-RELAY-BIND] session expects <N> declared tunnel peer(s): <短碼>[,...]   (info)
[VIPLE-RELAY-BIND] session has no tunnel peer declaration (legacy client); flows fall back to first-unclaimed   (info)
[VIPLE-RELAY-BIND] session's tunnel peer declaration is malformed; incoming flows will be rejected   (warning)
```
- 清單最多 4 個項目、每項最長 64 字元、只接受英數與 `._-`、總長最多 256 字元；超過或含其他字元都算「有宣告但不合法」，隧道與 flow 一律拒絕，不退回舊 client 規則。舊 client 沒帶參數時維持原本行為並印 legacy 那一行。
- `tcp_tunnel_open` 的 `from_uuid`／`udp_tunnel_allocated` 的 `remote_uuid` 必須落在近期（60 秒內）某一次成功開場的宣告清單內；不合的 TCP 開隧道直接回 `tcp_tunnel_closed` 並留在 relay 主迴圈等，不合的 flow 不會建隧道也不佔用名額。每筆開場各自保留，後來的另一台裝置開場不會蓋掉正在用的清單；多場次時依宣告清單把 flow 分派到對應 session。
- 還沒裝上 listener 前的 `udp_tunnel_allocated` 仍進暫存（最多 8 筆、60 秒過期），但有宣告清單後只收清單內的 flow，清單外的垃圾直接丟棄、不會把正牌擠出暫存。

client（Qt `SDL_Log`／Android logcat）：
```
[VIPLE-RELAY-BIND] declaring relay tunnel peers tcp=<短碼> udp=<短碼> for /<launch|resume>
[VIPLE-RELAY-BIND] declaring relay tunnel peers tcp=<短碼> udp=<短碼> for direct /<launch|resume>
[VIPLE-RELAY-BIND] tcp tunnel peer=<短碼> (declared|not declared)
[VIPLE-RELAY-BIND] udp tunnel peer=<短碼> (declared|not declared)
[VIPLE-RELAY-BIND] declaring relay tunnel peer=<短碼> for /<launch|resume>   (Android，只有 TCP)
```
- 所有 `[VIPLE-RELAY-BIND]` 只印短碼（前綴＋最後 4 碼，例如 `tunnel~3fa9`），不印完整 peer UUID、token 或任何密鑰。

### `[VIPLE-CTRL-FB]`：主機往 client 的回饋多快送出（host `Sunshine/src/stream.cpp`、`ctrl_wake.h`，2.1.196 起）

```
[VIPLE-CTRL-FB] 60s: feedback batches=<N> queued to sent ms p50=<..> p95=<..> max=<..> wakes=<N>   (info)
[VIPLE-CTRL-FB] could not open the local wake-up socket; rumble and lights wait for the control loop   (warning)
```
- 遊戲的震動、燈號、扳機回饋（含 VR 控制器的震動）從排進佇列到交給 ENet 的時間，各場次合計。每 60 秒一行，這段時間沒有回饋就不印；最後一場結束時補印剩下的。
- 正常 p95 在 1 ms 以下，`wakes` 約等於 `batches`。p95 有十幾毫秒以上而且 `wakes=0`＝喚醒封包沒送到（本機迴路被防護軟體擋住），回饋退回等控制迴圈自己醒來：功能正常，只是晚一點。
- 開發用的 `vr_dev_haptic_every_ms` 不算在內：那是控制執行緒自己排的，本來就不用等。

### `[RELAY-TUNNEL]`：中繼的 RTSP 隧道（host `Sunshine/src/relay.cpp`、`relay_tcp_tunnel.h`，2.1.196 起的變動）

```
[RELAY-TUNNEL] previous tunnel ended after <N> connections (a new one took over)   (info)
[RELAY-TUNNEL] second tcp_tunnel_open while a tunnel is active (from=<peer>), refusing   (warning)
[RELAY-TUNNEL] #<N> RTSP server reset the connection   (info)
```
- 每個 RTSP 請求一條本機連線（`#N`）。同一個請求的 `WS→TCP` 到 `TCP→WS` 應該只差幾毫秒；2.1.195 以前每個請求都會多約半秒。
- client 交握完不會通知隧道結束，這一條會再留 30 秒（`Idle timeout (30s)`）。這段時間又有新的開場就換成新的一條（第一行）；原本一律回絕，退出後馬上再開會連不上。
- 第二行只剩真的還在交握時才有：正在等回應、上一個請求結束不到 2 秒，或連上之後還沒送請求而且不到 5 秒。
- 第三行：本機的 RTSP 伺服器直接重設連線。現在會馬上告訴 client；以前 client 要等自己逾時。

### `[VIPLE-RELAY-UDP2]`：中繼隧道第二版封包（host `Sunshine/src/tunnel_session.cpp`、`relay.cpp`，§RELAY-UDP-V2，2026-12-22 起）

```
[TUNNEL] flow <id> carrier=UDP_RELAY relay_port=<埠> proto=<1|2>   (info)
[TUNNEL] flow <id> carrier=WS_RELAY proto=<1|2>   (info)
[RELAY-TUNNEL] Flow <id> allocated|notified (peer=<短碼>, udp=<host#xxxxxxxx>:<埠>, role=<a|b>, proto=<1|2>)   (info)
[VIPLE-RELAY-UDP2] udp_tunnel_allocated ignored: <原因>   (warning)
[VIPLE-RELAY-UDP2] flow <id> dropped <N> replayed or stale and <M> rejected packet(s) from the relay since the last report   (warning)
[VIPLE-RELAY-UDP2] flow <id> cannot send a <N>-byte payload (limit 2016); dropping such packets   (warning)
[VIPLE-RELAY-UDP2] flow <id> closed: sent <N>, received <N>, replayed or stale <N>, rejected <N>   (info)
```
- `proto=2`：主機、client、中繼三邊都是新版，每個方向各一把金鑰、封包帶序號。有任一邊是舊版就是 `proto=1`，行為與以前相同，也不會有第 5～7 行。
- `replayed or stale`：HMAC 是對的，但序號收過、或比目前最大序號舊 2048 以上。網路自己偶爾也會複製或大幅延後封包，零星幾個正常；持續增加才要查。
- `rejected`：寫著這條 flow 的編號，但版本不符、欄位不合法或 HMAC 不符。正常應該是 0。
- 丟棄那一行第一次馬上印，之後最多每 10 秒一行，數字是上一行之後累積的；整場總數看 `closed` 那一行。`sent` 是用掉的序號數（UDP 與 WebSocket 合計，含送出緩衝滿而丟掉的）。
- `ignored` 的原因是固定字串：`not a JSON object`｜`bad flow_id`｜`bad token`｜`bad send_token`｜`bad recv_token`｜`send_token equals recv_token`｜`bad role`｜`unsupported proto`，不含收到的內容。
- `carrier=UDP_RELAY` 原本後面是 `via <中繼位址>:<埠>`，改成只印埠；`[RELAY-TUNNEL] Flow` 的中繼位址改印雜湊（同 `[RELAY] Target`），peer 改印短碼。

### `[VIPLE-BROWSER]`：瀏覽器串流（host `Sunshine/src/browser_stream.cpp`、`stream.cpp`、`confighttp.cpp`，§BROWSER，2026-12-23 起）

協定見 `docs/specs/browser_streaming.md`。`browser_stream = disabled`（預設）時完全沒有這些行。

```
[VIPLE-BROWSER] gateway started pid=<pid> port=<埠> as=<LocalService|server-account[ landlock=<版本|unavailable>]>   (info)
[VIPLE-BROWSER] gateway: <訊息>   (等級照閘道給的；它的 fatal 在這裡是 error)
[VIPLE-BROWSER] gateway: [session] nothing from the viewer for 5 s (video via <ws|rtc>, <N> ms waiting to be sent)   （頁面沒有任何回應；配合下面幾行分辨是網路還是頁面）
[VIPLE-BROWSER] gateway: [session] the viewer is back after <N> ms
[VIPLE-BROWSER] gateway: [page] <訊息>   （頁面自己回報的；連不上時先留著，連回來才補送，結尾附 (<秒> s ago)）
[VIPLE-BROWSER] gateway: [page] chrome=<版本> [safari=<版本>] view=<寬>x<高> screen=<寬>x<高> bar=<0|1> cores=… memory=… visits=<N> codecs=… rtc=<0|1|worker>   （每場開始；rtc＝拿不拿得到 WebRTC 的畫面：1＝頁面自己拿（Chrome）、worker＝把影像軌交給 worker 拿（Safari 18 起，2.1.190 起才有這個值）、0＝都不行，只走 WebSocket；chrome=0 時另外有 safari=；bar=1＝車機的網址列還在；visits＝這份儲存空間第幾次串流，每次都是 1 表示瀏覽器不替這個視窗留資料）
[VIPLE-BROWSER] gateway: [page] refit <寬>x<高> to <寬>x<高>   （2.1.187 起：進全螢幕後發現螢幕大小跟開場時不同，換解析度重新連線）
[VIPLE-BROWSER] gateway: [page] earlier <秒> s ago: <那一行>   （2.1.189 起：上次斷線後沒連回來就關掉頁面，當時沒送出的紀錄）
[VIPLE-BROWSER] gateway: [page] link lost <silent|connect-timeout|closed-<代碼>|refused> attempt=<N>   （頁面還活著、是連線斷掉；silent＝送出 ping 後 8 秒沒收到東西）
[VIPLE-BROWSER] gateway: [page] <page|worker> stalled <N> ms   （頁面主執行緒／串流 worker 卡住）
[VIPLE-BROWSER] gateway: [page] shown=<N>fps decoded=<N> missed=<N> [blended=<N> still=<N> unsure=<N> lost=<N> gap=<N>] empty=<N> dropped=<N> target=<ms> late=<ms> hz=<N> via=<ws|rtc|mse> loss=<‰> jb=<ms> rtt=<ms> decode=<ms> turns=<N> work=<ms>+<ms> size=<寬>x<高> audio=<ms> atarget=<ms> underruns=<累計> alost=<累計>   （每 30 秒，最長 400 字元；只走 WebSocket 時用 MediaSource 直接播的那一種，開頭是 `display=direct direct=mse`，`via=mse`，decoded／shown 都看 <video> 的統計，turns 與 work 固定 0；turns＝畫面執行緒每秒轉幾圈、work＝它每張平均／最久花多少毫秒，2.1.273 起，missed 不是 0 時看這兩個：轉得比螢幕慢＝這台裝置畫不完；decoded＝每秒解出幾張、missed＝WebRTC 解出來但頁面沒讀到的張數（正常是 0）、target＝為了抖動每張多等多久（0～100，平穩的線路 10 以內）、late＝最近 10 秒 95% 的畫面晚到不超過多少、loss＝這 30 秒 WebRTC 掉的封包千分比、jb＝瀏覽器自己的緩衝、size＝畫面大小，以上 2.1.196 起，取代 depth（多留的張數）；shown 比 decoded 少很多時看 late：超過 100 是線路停得比緩衝久，不到 100 就是緩衝沒起作用；empty＝下一張晚到的次數（2.1.196 起看畫面自己的時間，主機畫面不動、本來就隔很久才送的不算），blended＝補出來的張數，沒補的原因：still＝畫面沒動、unsure＝向量不可信、lost＝沒收到向量、gap＝前後不是相鄰的兩張，hz＝量到的螢幕更新率，2.1.196 起；audio＝還有多少聲音沒放、atarget＝照線路晚到的程度聲音該多等多少（55～200，2.1.196 起），underruns＝聲音放完了下一包還沒到的累計，2.1.196 起主機沒出聲的不算，alost＝沒有真的聲音可放、用前面的聲音延續的包數（一包 10 ms），2.1.196 起；mv＝補幀向量走哪條路：rtp 跟影像一起、dc 直連的資料通道、ws 是 WebSocket，2.1.199 起）
[VIPLE-BROWSER] gateway: [page] compat shown=<寬>x<高> frames=<N> dropped=<N> lag=<ms> keep=<ms> via=<rtc|mse> fps=<N> recv=<N> keys=<N> q=<N> rtt=<ms> touch=<N> mouse=<N> key=<N> busy=<ms> [jb=<ms>] [framesDropped=<N>] [vvia=dc vlost=<N> vresent=<N> vlate=<N>] avia=<rtc|ws> alost=<累計> audio=<ms> atarget=<ms> underruns=<累計> agap=<累計 ms> arate=<ppm> aover=<累計 ms>
   （相容版頁面每 30 秒一行；閘道 clean_note 最長 400 字元，超過會被截掉。avia＝目前聲音走哪條路：rtc＝WebRTC 的 DataChannel（沒有 H.264 的瀏覽器用 audioOnly 留著的連線，影像仍走 WebSocket＋MSE）、ws＝WebSocket；預設 ws，真的收到 DataChannel 聲音才切到 rtc，斷掉或 500 ms 沒收到就退回 ws 並退避。alost＝補不回來的聲音缺包累計（一包 10 ms；DataChannel 封包帶著前幾包冗餘，補得回來的不算，補不回來時 worklet 平滑跳過）。audio＝目前聲音緩衝還有多少毫秒、atarget＝目前目標緩衝（起始 100，見底一次加 20 到 250，長時間穩定才每次減 5 到 60），underruns＝見底次數、agap＝累計無聲毫秒、arate＝目前重取樣比例偏差 ppm（平常在 ±5000 內，誤差超過 40 ms 才放寬到 1～2%）、aover＝緩衝太多而平滑接合丟掉的累計毫秒；沒有 AudioWorklet（舊 Firefox、非安全內容或載入失敗）時退回排程，arate 是 playbackRate 的偏差、aover 為 0）；影像已證實改走 DataChannel（vvia=dc）時另加 vlost＝這 30 秒過期補不齊而丟的幀、vresent＝這 30 秒頁面要重送的片數、vlate＝這 30 秒要過重送才組齊的幀，整行最長 400 字元（閘道 clean_note 截斷）
[VIPLE-BROWSER] gateway: [page] compat audio via=<rtc|ws> why=<原因>
   （聲音換路時一行：rtc＝改用 DataChannel 的 ADPCM（why=dc-audio：通道開了而且真的收到聲音，已叫閘道停掉 WebSocket 的聲音）；ws＝留在或退回 WebSocket（why=dc-timeout：500 ms 沒收到、WebSocket 卻有聲音、dc-closed／dc-error：通道關掉或出錯、pc-failed：連線失敗、rtcoff：閘道收掉、audio-only-rejected：閘道收掉只有 DataChannel 的連線、no-datachannel：瀏覽器不能留 DataChannel）。切換期間兩邊都送，頁面照序號去重）
[VIPLE-BROWSER] gateway: [page] compat video via=<dc|ws> why=<原因>
   （影像換路時一行：dc＝video 通道開了、從關鍵幀起連續收齊 1 秒，已送 `{"t":"video","f":"dc"}` 叫閘道停 WebSocket 影像（why=dc-confirmed）；ws＝退回 WebSocket（why=dc-timeout：連續 1 秒補不齊且主機有新幀、no-channel：通道一直沒開 5 秒（舊閘道沒有這條通道）、dc-closed／dc-error：通道關掉或出錯、pc-failed：連線失敗、rtcoff：閘道收掉）；退回只停影像、這一場不再試，聲音照走。主機靜止、兩邊都沒有新幀時不會有這一行（不判死））
[VIPLE-BROWSER] gateway: [page] compat audio underrun underruns=<累計> audio=<ms> atarget=<ms> agap=<累計 ms> arate=<ppm> aover=<累計 ms>
   （相容版第一次見底、之後最多每 30 秒一行；欄位同上）
[VIPLE-BROWSER] gateway: [page] compat probe4k ok=<0|1> fps=<n> drop=<%> ms=<總毫秒>
   （2.1.273 起：相容版在程式清單頁選 2160p60 時，用 probe4k.mp4 短片實測 H.264 4K60 解碼。fps＝略過開頭 300 ms 後取樣約 1.5 秒的每秒解出張數，drop＝取樣期間掉張百分比，ms＝從開始下載到量完的總毫秒。ok=1 需 fps>=55 且 drop<=5，才允許 2160p60；否則 4K 一律 30 張。量測前先在 localStorage 寫記號、結果記 30 天，播不出來或逾時記 ok=0）
[VIPLE-BROWSER] gateway: [page] compat probe4k skip=<原因>
   （沒有量測：not4k（沒選 2160）／not60（沒選 60 張）／codec（MSE 不收 avc1.640034）／hidden（頁面看不見）／stream（正在串流）／recent（30 天內已有結果）／residual（上次量到一半死掉，當作不可以且 30 天不再試）／storage（localStorage 不能用，當作不可以）／busy／cancel（量測中按下程式或改設定））
[VIPLE-BROWSER] gateway: [page] display direct switch why=<loop|decode|quality> shown=<N> decoded=<N> turns=<N> hz=<N> target=<N> undecoded=<N> restored=<0|1>   （網頁畫不動，改用 <video> 直接播並重連；why＝連續幾秒轉不動、或正要換格式／降級時發現是畫不動。之後 [page] display=direct shown= 是瀏覽器自己回報的顯示張數，turns 與 work 固定 0。WebRTC 能用時照舊走 WebRTC 直接播；只有 WebSocket 時才走 MediaSource 那一種）
[VIPLE-BROWSER] gateway: [page] display direct first <寬>x<高> | display direct fail <原因> | display direct fail <原因> -> mse | display direct restore fps=<N> area=<N>   （直接播的第一張；WebRTC 直接播失敗且 MediaSource 還沒試過時先改走 MediaSource 一次（`-> mse`），兩種都失敗或 MediaSource 失敗才退回畫布、這一場不再試；切換時把先前自動降的還原）
[VIPLE-BROWSER] gateway: [page] mse <waiting keep=<N>|chase seek lag=<ms>|stall key #<N>|quota trim|fail <原因>>   （MediaSource 直接播：waiting＝緩衝見底、留量加到 N 張；chase seek＝落後跳到直播邊的關鍵幀；stall key＝畫面不動先要關鍵幀；quota trim＝緩衝配額滿先剪舊的再重試；fail 的原因含 unsupported／type／buffer／append／queue／stall／video error，之後接 display direct fail）
[VIPLE-BROWSER] gateway: [page] blend on | blend off no-webgl2 | blend ok <ms> upload <ms> <寬>x<高> | blend off too-slow <ms> upload <ms> <寬>x<高>   （補幀：每張在這台裝置上要多久，upload＝其中把畫面交給顯示卡的時間）
[VIPLE-BROWSER] gateway: [page] no data for <N> ms   （線路停住，恢復後才印）
[VIPLE-BROWSER] gateway: [page] rtc not connected mine=<種類:數量,…> host=<種類:數量,…>   （WebRTC 接不通時兩邊的候選；兩邊都有 srflx 還接不通＝NAT 擋住）
[VIPLE-BROWSER] gateway: [page] rtc track-failed <DataCloneError|TypeError|…>   （2.1.190 起，只有 rtc=worker 時：影像軌交不過去或 worker 開不起來。留在 WebSocket，這一場不再試；閘道接著印 [rtc] closed: answer rejected 或 disconnected）
[VIPLE-BROWSER] gateway: [page] video-source <rtc|ws>   （畫面換了一條路。頁面真的拿到 WebRTC 的第一張才會有 rtc）
[VIPLE-BROWSER] gateway: [page] video-decoder-error <名稱> accel=<0|1|2> <count=<10 秒內第幾次>|hidden>   （解碼器出錯，等下一張關鍵幀重來；hidden＝2.1.190 起，頁面在背景時系統收走解碼器，回到前景才重開，不算格式解不動）
[VIPLE-BROWSER] gateway: [page] canvas lost   （2.1.190 起，只有補幀開著時：WebGL 被系統收走，換新的畫布重新連線；同一場第二次就改成不補幀）
[VIPLE-BROWSER] gateway: [page] previous page <disappeared|was closed> while streaming: <秒> s ago, ran <秒> s, heap=<MB> hidden=… link=… via=… rtc=… fps=… worker=<ms>   （上一頁沒有正常離開：disappeared＝當掉或裝置斷電，was closed＝使用者關掉或重新整理；後面是最後一秒的狀態）
[VIPLE-BROWSER] gateway stopped code=<結束碼|unknown> after=<秒>s   (info；關掉功能或 server 結束時)
[VIPLE-BROWSER] gateway did not exit in time; terminating it   (warning)
[VIPLE-BROWSER] gateway exited code=<結束碼|unknown> after=<秒>s; restarting in <秒> s   (warning)
[VIPLE-BROWSER] could not start the gateway: <原因>; restarting in <秒> s   (warning)
[VIPLE-BROWSER] gateway reported a configuration error (see its log lines above); not restarting. …   (error)
[VIPLE-BROWSER] not started: <bind_address is set, …|viplestream-browser is not installed next to the server>   (error)
[VIPLE-BROWSER] not started: the <certificate|private key> file could not be read; …   (error；憑證與私鑰由 server 讀好再交給閘道)
[VIPLE-BROWSER] created a certificate for the browser page   （沒設 browser_cert 時，第一次啟動閘道產生自己的自簽憑證）
[VIPLE-BROWSER] certificate files changed; handing them to the gateway   （憑證續期；閘道那邊接著印 TLS certificate reloaded）
[VIPLE-BROWSER] the certificate files changed but <原因>; still using the previous ones   （warning；每次換檔只印一次，之後每分鐘再試）
[VIPLE-BROWSER] <N> gateway log lines dropped (too many)   (warning)
[VIPLE-BROWSER] Windows firewall: added inbound rules for the gateway with the same profiles and addresses as the server's own rules (<TCP|UDP|TCP+UDP>, <N> rules)   (info)
[VIPLE-BROWSER] Windows firewall: no inbound rule of the server could be used for the gateway, so none was added; …   (info)
[VIPLE-BROWSER] could not <步驟> (0x<HRESULT>); add an inbound rule for viplestream-browser.exe yourself   (info)
[VIPLE-BROWSER] browser_stream=<enabled|disabled> (changed from the web UI)   (info)
[VIPLE-BROWSER] new pairing code created, valid for 600 s   (info)
[VIPLE-BROWSER] authenticator pairing enabled   /   enabled again   /   disabled   /   disabled: a new key is being set up   （info；2.1.192 起，都是在 Web UI 按的。enabled again＝錯太多次停用後重新啟用）
[VIPLE-BROWSER] authenticator code accepted, pairing a browser   （info；2.1.192 起。閘道接著印 [pair] new browser paired）
[VIPLE-BROWSER] authenticator pairing disabled after 30 wrong codes in a row; turn it on again in the web UI   （warning；2.1.192 起。一次性配對碼仍可用）
[VIPLE-BROWSER] could not <save|delete> the authenticator state in the config folder   （error；2.1.192 起。存不了檔時碼就算對也不給配對）
[VIPLE-BROWSER] could not set up authenticator pairing: <原因>   （error；2.1.192 起）
[VIPLE-BROWSER] revoked a paired browser id=<前 4 碼>...   (info)
[VIPLE-BROWSER] bitrate <舊> -> <新> kbps (max <上限>)   (debug)
[VIPLE-BROWSER] cursor <shown|hidden|unknown> (change <第幾次>)   （2.1.188 起：告訴閘道游標有沒有被程式藏起來。第一次一定印，之後最多每 10 秒一行，次數是實際送出的）
[VIPLE-BROWSER] could not watch the cursor; …   (warning；開不了執行緒，這一場頁面照沒有訊號的規則做)
[VIPLE-BROWSER] gateway: [page] mouse locked, the host cursor is hidden   /   mouse released, the host cursor is back   /   mouse lock refused   （2.1.188 起，只有桌面視窗模式；refused＝瀏覽器不給鎖，多半是剛按過 Esc，1.3 秒後再試一次）
```
- `gateway:` 後面是閘道行程自己印的內容（stdout 與 stderr），控制字元換成空白、每行最多 512 位元組；每秒平均超過 20 行（可一次爆量 200 行）的部分丟掉，丟了幾行最多每 10 秒印一次。
- `as=`：Windows 的服務應該是 `LocalService`（拿掉所有特權；拿不到這個身分時不會改用 SYSTEM 開）；開發機的可攜執行是 `server-account`。Linux 用同一個使用者，`landlock=` 是核心支援的版本，`unavailable` 表示沒有限制檔案存取。
- 重啟間隔 2、4、8…60 秒；一次跑滿 120 秒之後才結束的，間隔從 2 秒重新算。結束碼 3（憑證或設定有錯）不重啟，要關掉再打開。
- Linux 上 `code=` 大於 128 是被訊號結束（128＋訊號編號）。`unknown` 是結束碼被別處的 waitpid 先收走。
- 防火牆那幾行只在 Windows、每次 server 啟動最多一行；閘道已有規則（就算停用或封鎖）時不印也不動。
- 打開功能卻一直沒有 `gateway started`、也沒有 `not started`：閘道在等 HTTP 埠開始接受連線。Windows 上這個埠被別的程式占住時，server 約 5 秒後印 `Couldn't start http server on ports` 並結束。
- 配對碼、驗證器的數字與密鑰、token、cookie、裝置名稱與網址參數都不會出現在這裡。
- 閘道自己的訊息（接在 `gateway: ` 後面；查問題時主要看這些）：

```
[http] listening on port <埠>, version <版本>
[http] TLS certificate reloaded   /   the new TLS certificate is not usable yet; keeping the old one
[http] connection limits reached; <N> refused so far
[pair] new browser paired, id=<前 4 碼>...   /   wrong code   /   too many wrong codes from one address; …
[session] start <寬>x<高>@<fps> limit=<經過入口時的上限> kbps direct=<直連時的上限> kbps start=<起始> kbps auto=<bool> transport=<auto|ws|rtc>
[session] asking the host to keep the Tailscale path direct   （info；2.1.203 起，第一次有 Tailscale 位址（100.64.0.0/10）的瀏覽器連著而開始請主機打洞時印一次；固定文字、不含位址。之後主機自己的 [VIPLE-TS-PATH] 行照舊，見該節）
[session] video <h264|hevc|av1> <寬>x<高>@<fps>
[session] viewer disconnected; keeping the session for 20 s   /   viewer reattached   /   viewer did not come back; stopping
[session] viewer left, quit_app=<bool>   /   ended, code=<quit|host|busy|error|replaced|revoked>
[stream] connected   /   stage failed: <階段> (error <碼>)   /   connection failed (<碼>)   /   terminated with error <碼>
[session] key frame <ms> ms after asking   （2.1.196 起；最多 10 秒一行）
[rtc] connected   →   video now goes over WebRTC (<目前> kbps, limit <上限>, remembered <直連上次撐得住的碼率，0＝不知道>)   →   closed: <原因>
[rtc] last <秒> s: sent=<影像封包> loss=<千分比> nack=<次數> resent=<補送的封包> rtt=<ms> jitter=<ms> rate=<目前碼率 kbps> path=<主機的候選種類>><瀏覽器的>   （2.1.196 起；直連時每 30 秒一行，離開直連時補印最後一段；rtt、jitter 是平均；loss、rtt、jitter 是 -1＝這段時間沒有收到報告）
[rtc] candidates: host <種類:數量,…>, browser <種類:數量,…>   （沒打通時才有，接在 closed: no way through to the browser 後面；不含位址。種類＝host／srflx 加上 4 或 6，hostname＝瀏覽器藏起來的區網位址）
[rtc] motion travels with the video   （2.1.199 起；開補幀而且頁面支援時才有。頁面讀不到就印 [page] retry blend over DataChannel，改走資料通道重新連線）
[rtc] sound goes over RTP   （2.1.196 起；接上直連後很快就該出現。沒有＝頁面是舊的，或瀏覽器拿不到 RTP 封包，聲音走 DataChannel，掉封包時會越排越晚）
[rtc] audio only: video stays on WebSocket   （2.1.273 起；相容頁沒有 H.264 時 answer 帶 audioOnly: true，留著只有 DataChannel 的 PeerConnection 送聲音，影像仍在 WebSocket＋MSE，自動碼率照 WebSocket 算。舊頁面不帶 audioOnly，舊閘道也不認得，都照舊）
[rtc] connected (audio only)   （2.1.273 起；audioOnly 的連線接通，不等關鍵幀也不送 WebRTC 影像）
[rtc] sound goes over DataChannel   （2.1.273 起；頁面回報通道開了而且真的收到 DataChannel 聲音，閘道停止送 WebSocket 的聲音；之前切換期兩邊都送，頁面照序號去重）
[rtc] sound back on WebSocket   （2.1.273 起；通道斷掉或 500 ms 沒收到聲音，頁面要求退回；閘道停止 DataChannel 並照退避再試）
[rtc] audio only: video dc probing   （2.1.273 起；相容頁 answer 帶 audioOnly＋videoDc（設定打開）時，影像切換期 WebSocket 與 DataChannel 兩邊都送，頁面連續收齊 1 秒才證實；沒帶 videoDc 仍是上面的 video stays on WebSocket）
[rtc] video dc confirmed; websocket video stopped   （2.1.273 起；頁面送 `{"t":"video","f":"dc"}`，之後影像只走 DataChannel）
[rtc] video dc back on WebSocket   （2.1.273 起；頁面送 `{"t":"video","f":"ws"}` 退回，這一場不再試；只停影像，聲音與連線都不動）
[rtc] video dc <秒> s: frames=<送出的幀> pkts=<送出的片> resent=<其中重送的片> dropped=<停送的幀> missing=<重送要不到的片> buffered=<目前積著的位元組> via=<dc|both|ws>   （2.1.273 起；audioOnly＋videoDc 時每 30 秒一行，離開連線時補印最後一段；dropped 多＝通道積太多停送新幀，resent 多＝掉片多）
[rtc] video dc frame stopped (buffered <N> bytes)   （2.1.273 起；bufferedAmount 超過 256 KB 停送新幀時最多 10 秒一行，後續看上面 30 秒行的 dropped 與 [rate] 降碼）
[rate] <舊> -> <新> kbps (queue <排隊> ms, loss <千分比> per mille, delivered <送達> kbps)
[rate] <舊> -> <新> fps (<目前> kbps)   （2.1.196 起；碼率撐不起張數，主機改成每兩張送一張，或頻寬回來了恢復）
```
- 看車上卡不卡：`[rate]` 往下降而且 `queue` 大＝線路窄；`loss` 大＝線路掉包。只有 `[rtc] closed` 而 `[rate]` 沒動＝UDP 那條斷了，畫面改走 WSS。
- `[rate] 60 -> 30 fps`：server 應該同時有 `[VIPLE-FPS-CHANGE] 60 -> 30 fps …: NVENC reconfigured in place`（其他編碼器是 `rebuilding the encoder`）。之後 `[page] shown=` 是 30 左右才對。
  server 沒有那一行＝那一場沒有照做；一分鐘來回換好幾次＝線路剛好在門檻附近。
- `[rtc] last … s`：`resent`÷`sent`＝線路真正的掉包率；`loss` 是補送之後還缺的，瀏覽器要跳過或等關鍵幀的是這些。`resent` 多而 `loss` 是 0＝掉了都補得回來，代價是多等一個 `rtt`。
  `jitter` 是封包間隔跳動的平均，分批到的行動網路會大；`path` 的種類同 `candidates`，prflx＝打洞時才發現的位址，跟 srflx 一樣是經過 NAT 的直連。
- `[rtc] closed: no way through to the browser`：5 秒打不通，1 秒後再試，連兩次不行才等 15 秒起。看下一行兩邊的候選：瀏覽器有兩個 `srflx`＝它那邊的 NAT 對不同的
  目的地用不同的對外埠，打洞要碰運氣；主機沒有 `srflx`＝那一家 STUN 連不上（下一次會換一家）；兩邊都有 `srflx6` 還不通＝防火牆擋住。
- 聲音斷斷續續看 `[page]` 那行：`alost` 一直加＝線路掉的補不回來；`alost` 不加、`underruns` 一直加＝晚到得比 `atarget` 還久；`atarget` 到 200 就是上限了。
- `key frame <ms> ms after asking`：從開始等關鍵幀到收到。正常是幾十毫秒（換碼率、開場會久一點）；畫面不動時接近 200 或 1000 就是主機等到下一張重複幀才處理。
  主機距上一張關鍵幀不到 250 ms、或 10 秒內已經送過 3 張（間隔 1.5 秒）時會刻意延後，`sunshine.log` 同一時間有 `[VIPLE-QLOG] IDR-DEFER` 的那幾次不算。
- 游標狀態一直是 `unknown`：Linux 用 KWin、portal 或 wlroots 擷取（看不出來），或 Windows 主機沒接滑鼠、開機後還沒出現過游標。完全沒有 `cursor` 行＝server 比 2.1.188 舊。
- 閘道那一場的碼率由閘道依瀏覽器的回報決定，所以那一場不會有 `[VIPLE-ABR]` 的升降行；編碼器實際套用的行（`NvEnc`／`AVCodec bitrate updated`）照舊。

#### 頭盔載入畫面上的操作說明（client，2.1.188 起；§TIPS）

```
[VIPLE-TIP] headset loading screen: tip=<索引> (<vr|flat>, <same as the VR interface|picked here>)
```
- 桌面 client `[VIPLE-TIP] transition was short - keeping the tip on the stream`（2.1.192 起）：轉場頁那一條出現不到 4 秒就接通，串流畫面角落再留 4 秒。Android 用系統小提示、瀏覽器用頁面下方的提示做同一件事，沒有 log。
- 每場在頭盔上建立 XR 場次時一行（重建與網路測試不印）。索引是 `streaming/transitiontips.h` 的 `kTips` 第幾條（0 起算）。
- `same as the VR interface`＝和 VR 介面「啟動中」遮罩上的是同一條；從 VR 介面啟動卻是 `picked here`，表示索引沒有帶到串流行程。
- 雙顯卡的場次有過場動畫時，改畫在過場面板的右下角，不是下方的提示框。

#### 平面場次的尾段遺失與自動分散送出（host，2.1.197 起；§PACE-2D）

```
[VIPLE-PACE-2D] on: the end of a frame was lost 3 times within 10 s (before: <每分鐘掉幾張> frames/min, seen for <看了幾秒> s) - spreading frames of more than 48 packets over up to <ms> ms, for at least <秒> s
[VIPLE-PACE-2D] 30s: frames=<張數> spread=<分散送完的> yielded=<讓開的> send ms avg=<ms> max=<ms> | lost tail=<n> gap=<n> scattered=<n> whole=<n> | per min before=<n> on=<n> | bitrate=<kbps> ceiling=<kbps> kbps fec=<百分比>%
[VIPLE-PACE-2D] tail lost at <kbps> kbps (<缺包> packets in <ms> ms): bitrate ceiling <kbps> kbps, raised 5% every 8 s
[VIPLE-PACE-2D] off: <at most one such loss in the last <秒> s|the video no longer goes over a single local UDP path> | on for <秒> s, frames lost per min before=<n> on=<n>
```
- 只有平面場次、單一 UDP、對方在區網時才會開（規則在 `Sunshine/src/flat_pace.h`）。整場沒有這個 tag＝沒有尾段遺失，照原本的速度送。
  QUIC、中繼、多連線、外地線路與 VR 不會有；VR 的分散送出看 `[VIPLE-VR-LINK] pacing auto`。
- 例外（2.1.199 起）：`[VIPLE-PACE-2D] opening: first frame <包數> packets spread over up to <ms> ms (<QUIC|UDP>, remote path, no video ACK yet)`——外地或 VPN 的場次，開場第一張在還沒有任何影像送達確認時分散到最多 60 ms 送完（規則在 `Sunshine/src/opening_pace.h`）。一場最多一行，區網沒有。
- 尾段遺失＝一張畫面前面都收到、尾巴整段沒到：接收端短暫離開頻道，路由器暫存不下。保護封包排在最後，一起掉，所以加 FEC 沒有用。
- `tail`＝尾段；`gap`＝中間連續缺一段、後面又收到（FEC 可能補得回來）；`scattered`＝零散遺失，或小到不會分散的畫面；`whole`＝整張沒到。單位是張，不是封包。
- 有沒有用看 `per min before=` 與 `on=`（尾段＋連續的洞，每分鐘幾張）。`before` 最多看開之前 60 秒；`seen for` 只有幾秒時不準，改跟以前的場次比。
- `spread` 應該接近 `frames`；差很多而且 `yielded` 大＝別的畫面一直在等（同時好幾場，或張數太高），都不是＝畫面多半不到 48 個封包。
  `avg` 是一張從第一包到最後一包，照設計是「封包數 × 80 µs、最多 8 ms、最多一張間隔的 1/3」；明顯更大＝計時器或送出被卡住。
- `ceiling`＝碼率天花板，0＝沒有。`bitrate` 貼著它慢慢往上是正常的；每次 `tail lost at` 會把它往下拉。
  開著時 `[VIPLE-ABR] Bitrate:` 應該變少；仍然每幾秒一降一升＝掉的不是尾段，或沒有 RTT 樣本（那時照舊的規則降碼）。
- `off` 之後五分鐘內又 `on`，那一次至少撐兩倍久（最多 960 秒）。
#### 頭盔離開到停止全速送畫面（client，2.1.202 起；§XR-OFF-TIME）

```
[VIPLE-XR-OFF] headset off to slowdown in <N> ms (from <state|presence|shouldRender>, state=<XR 狀態>)
[VIPLE-XR-OFF] headset off to stopped in <N> ms (from <state|presence|shouldRender>, state=<XR 狀態>)
```

- 只在頭盔（OpenXR；Quest 與 Steam Frame／PCVR）量，每場最多一行：第一次從有在畫（session 在
  VISIBLE／FOCUSED 或 `shouldRender=true`）走到頭盔離開，再到 `[VIPLE-XR-IDLE]` 的降速
  （`slowdown`，影像路徑改成每 200 ms 一張）或 session 直接停止送畫面（`stopped`，
  `m_SessionBegun=false` 的 10 ms 迴圈）。`N` 是事件到降速／停止的毫秒數，就是「拿下頭盔後還全速多久」。
- `from presence` 來自 `[VIPLE-QUEST-P3] headset taken off`（XR_EXT_user_presence）；
  `from state` 是 session 狀態從 VISIBLE／FOCUSED 轉到 IDLE／SYNCHRONIZED；兩者都沒有時用第一個
  `shouldRender=false`（`from shouldRender`）。`shouldRender` 短暫閃一下 true 不會蓋掉較早的 presence／state 起點，
  戴上頭盔或狀態回來才取消。既有 `[VIPLE-QUEST-P3] headset …` 只記事件、`[VIPLE-XR-IDLE]` 只記降速切換，
  兩行相距只有秒級且沒有毫秒差，這一行才是實際延遲。
- 正常結束串流（STOPPING／使用者在 PC 上按離開）不當成頭盔離開；整場沒有拿下頭盔就沒有這一行。
#### 音訊輸出開啟耗時（client，2.1.202 起；§AUDIO-OPEN-TIME）

```
[VIPLE-AUDIO-OPEN] audio output open ok=<0|1> context=<desktop|headset> tookMs=<N> (startMs=<A> endMs=<B> probeMs=<P>)
```

- 每場初始開啟音訊輸出（`arInit` 建 renderer／開裝置）印一次；`context=desktop` 是桌面視窗，
  `headset` 是頭盔（PCVR／XR 桌面，看 `displayTarget`）。`ok=0` 是初始開不起來，之後照舊由
  `[VIPLE-AUDIO-RETRY]` 與既有的 `Audio reinitialization took N ms` 記重試，不重複這一行。
- `tookMs` 是 `createAudioRenderer` 內實際開裝置的時間，`startMs`／`endMs` 是 `SDL_GetTicks64()` 的前後時刻，
  `probeMs` 是開場 `testAudio` 探測（可能試了兩次，相加）所花的毫秒。只記數字，不印音訊裝置或驅動名稱。
#### 串流中傳檔的影響（client，2.1.202 起；§XFER-IMPACT）

```
[VIPLE-XFER-IMPACT] before[n=<筆> rttMs=<均值> mbps=<均值>] during[n=<筆> rttMs=<均值> mbps=<均值> ms=<傳檔毫秒>] after[n=<筆> rttMs=<均值> mbps=<均值>]
```

- 這一場第一次實際檔案傳輸（`FileTransferClient` 送出或接收 blob，開始／結束由 worker 直接通知）
  前後各留 30 秒的每秒樣本：`before` 是開始前 30 秒、`during` 是傳輸中、`after` 是結束後 30 秒；
  `after` 滿 30 秒時（或串流在滿之前就收掉時，收尾補印）一行。每場最多一行，第二次以後的傳輸不另印。
- 每秒樣本取自影像統計 tick：RTT 是 `LiGetEstimatedRttInfo()`（桌面與頭盔場次都收，沒有有效值的那秒不進
  RTT 平均），碼率是 `BandwidthTracker::GetAverageMbps()`（實收影像 Mbps）。`n` 是該時間窗的樣本筆數，
  `rttMs`／`mbps` 沒有有效樣本時印 `n/a`。`during` 的 `ms` 是開始到結束的毫秒數。
- 既有 `[VIPLE-2D-PERF] 10s` 只有平面場次且是 10 秒窗、只有 RTT 分位數；這一行是為了量
  「傳 500 MB 前、中、後各 30 秒」的平均延遲與碼率。只記數字，不含檔名、方向、位址或主機名稱。
  `n` 明顯小於 30（短傳輸、開場不滿 30 秒或提前結束）時平均值參考就好。


### `[VIPLE-VR-SCAN]`：VR 遊戲 `/launch` 的介面掃描與接上 runtime 時間線（host `Sunshine/src/vr/vr_orchestrator.cpp`、`vr_scan_timing.h`，§VR-SCAN-TIMING，2.1.202 起）

```
[VIPLE-VR-SCAN] appid=<id> when=before|background|none cache=hit|miss|none scans=<N> hits=<N> misses=<N> startMs=<N|n/a> endMs=<N|n/a> scanMs=<N> attachMs=<N|n/a> scanToAttachMs=<N|n/a>
```

- 每個編排器處理的 VR 場次一行（含沒走到介面掃描的場次，`when=none cache=none`）。全部時間都是相對於這一場開始編排（`/launch` 把場次交給編排器）的毫秒差；`scanToAttachMs`＝`attachMs − endMs`，可以是負的（背景掃描在接上 runtime 之後才結束）。
- `when=before`＝開場前在編排執行緒同步掃完才繼續（目前唯一會出現的值）；`background` 是預留給未來背景掃描。`cache=hit`＝沿用同 build、同 server 版號的介面掃描結果（`scans` 有值但沒有讀遊戲檔案，`scanMs` 接近 0）；`cache=miss`＝至少一次真的讀了遊戲檔案；`none`＝這場沒有呼叫介面掃描（例：原生 OpenXR、SteamVR 路徑）。
- 正常在接上 runtime（第一次 `ACTIVE`）時印出；接上之前就失敗的場次在收場時補印（`attachMs=n/a`、`scanToAttachMs=n/a`）。同一場的多次嘗試（退階重開）會累計在同一個 `scans`／`hits`／`misses`，`startMs` 是第一次掃描開始、`endMs` 是最近一次掃描結束。
- 既有的逐次明細 `[VIPLE-VR-COMPAT] interface scan appid=… verdict=… files=[…] ms=…` 只在實際掃描（cache miss）時印，不帶場次開始與接上 runtime 的時間；這一行用來比「先掃」與「背景掃」到接上 runtime 的總時間。

### `[VIPLE-MEDIA-RANGE]`：主機分享影片的 Range 讀檔、送出與段間隔（host `Sunshine/src/nvhttp.cpp`、`media_range_stats.h`，§MEDIA-RANGE-TIMING，2.1.202 起）

```
[VIPLE-MEDIA-RANGE] play=#<流水號> end=eof|idle|60s|restart|server-stop segs=<N> bytes=<N> spanMs=<N> openMs avg=<ms> max=<ms> readMs avg=<ms> max=<ms> sendMs avg=<ms> max=<ms> gapMs avg=<ms> max=<ms> gaps=<N> overlap=<N> errors=<N>
```

- 頭盔影片模式播放主機分享的檔案（`/viple/media/file` 的每個 Range 要求，一次最多 8 MB）時，依播放場次累計；每個檔案播放結束或每 60 秒一行（該區間內已送完的段），不記檔名、路徑或位址，`play` 只是這個行程內的流水號。
- `openMs`＝`media_share::open_file` 耗時、`readMs`＝`read_file` 耗時（硬碟慢看這兩個）、`sendMs`＝把整段回應交給 async 送出到送完的耗時（線路／TLS 慢看這裡）、`gapMs`＝上一段送完到這一段要求到達的間隔（client 等待與重新開連線的時間；`gaps` 是實際量到的相鄰段數）。
- `overlap`＝下一段要求比上一段送完還早到的次數（新版 client 會先開好下一段連線；算進 `gaps`，但不進 `gapMs` 平均）；`bytes` 是各段資料位元組合計；`spanMs` 是這段區間第一個要求到最後一段送完。
- `end=eof`＝檔案最後一段送完；`idle`＝沒有在途段且 60 秒沒有新要求（中途停止或關掉播放器；不開計時執行緒，所以要等下一次有人播放或 server 關站才會補印）；`60s`＝播放超過 60 秒的定期摘要（後續段另起一行，`prev` 保留上一段送完時間以算跨區間間隔）；`restart`＝同一個檔又從 offset 0 開始要求；`server-stop`＝伺服器關閉時還沒印的場次。`errors`＝送出回呼帶錯誤的段數。
- 送出失敗或開檔／讀檔失敗（404、416、500）不計入成功摘要；舊 client 沒有預先開連線時 `overlap=0`，`gapMs` 會包含新連線的 TLS 交握與 client 等待。既有 `[VIPLE-MEDIA] serving root=… size=…` 只在第一次從頭讀時印，沒有時間量測。

### `[VIPLE-AUDIO-GAP]`：聲音連續掉包的長度（client，量測，§AUDIO-GAP，2.1.202 起）

`RtpAudioQueue.c`（序號檢查點）、`AudioStream.c`（每 60 秒與場次收尾），common-c 的 Qt／Android 兩份同步。純計算在 `AudioGapLog.h`，單元測試 `moonlight-qt/tests/audio_gap_log/`。

```
[VIPLE-AUDIO-GAP] 60s: gaps=<N> (le4=<N> le8=<N> le20=<N> gt20=<N>) packets=<N> recovered=<N> ml=<0|1>[ (final)]
```

- 用途是決定聲音的同位包要不要延後送：在 client 做 FEC 還原之前的序號檢查點（音訊資料包通過基本長度檢查後、進入 FEC block 之前），記下每個音訊資料包（payload type 97；不含同位包、不含長度損毀而被丟掉的包）的序號，量每次連續缺幾包，乘上這一場的 `AudioPacketDuration`（5 或 10 ms）換成毫秒分桶。`gaps` 是連續缺口次數；`le4` 是 4 ms 以內、`le8` 是超過 4 到 8 ms、`le20` 是超過 8 到 20 ms、`gt20` 是超過 20 ms。缺 2 包在 5 ms 封包是 10 ms（`le20`），缺 4 包是 20 ms（`le20`），5 包以上才進 `gt20`。
- `packets` 是這一窗收下的唯一音訊資料包數（不算 FEC 同位包、不算多連線重複送到的同序號包）；`recovered` 是這一窗內 FEC 成功還原的資料包數（`packetCountFecRecovered` 同一個來源），可能大於 `gaps`（一次連續缺好幾包最後補回）。`ml=1` 標示這場走多連線收包路徑（`vrmlLinkCount() > 0`，重複包由佇列去重），單一路徑是 `ml=0`；判讀單一連線場次時先排除 `ml=1`。
- 每 60 秒（由收包執行緒在第一個通過佇列的封包起算）印這一窗，場次收尾時把還沒印的這一窗印一行並加 ` (final)`。沒有缺口（`gaps=0`）的窗不印，所以整場沒有掉包時完全沒有這一行。每印一次就清空該窗的 `gaps`／桶／`packets`／`recovered`；前後窗分開算，不是整場累計。串流停在沒有封包到達時不會自己印，等下次有封包或收尾的 `(final)` 才補。
- 亂序晚到不算掉包：序號先放在 256 包的重排窗裡，晚到的封包若在窗內把缺口補回就不記缺口（即使 FEC 已經先還原過，也比照；`packets` 仍算唯一收到的包）；重複的同序號包不重複計入。真的要等超過 256 包（5 ms 封包約 1.28 秒）才到的舊包已經超出重排窗，和缺包一樣記進缺口；超過重排窗的大跳號（例如斷流後恢復）記成一次連續缺口。
- 只記帳、不改播放、不改 FEC 或佇列回傳值；收包執行緒每個資料包只做固定的視窗索引與計數，格式化只在每 60 秒與場次收尾各一次。只在 host 協商 FEC、音訊走正常佇列時記；舊 host 停用 FEC（`incompatibleServer`）或音訊走直接通過路徑時沒有這一行的數字。開場為了追上積壓而被丟掉的前 500 ms 不計入（還沒進佇列）。

### `[VIPLE-AUDIO-FEC]`：聲音同位包延後送（host，§AUDIO-FEC-DELAY，2.1.232 起）

```
[VIPLE-AUDIO-FEC] parity delayed by 5/10 ms
```

- 每場聲音開始時印一行，兩個數字是第 1、第 2 個同位包各晚幾毫秒（10 ms 封包的場次是 `0/10`，0＝不延後）；client 沒宣告支援就不印。規則在 `Sunshine/src/audio_fec_delay.h`，單元測試 `moonlight-qt/tests/audio_fec_delay/`。
- **為什麼**：聲音 4 個資料包＋2 個同位包一組，原本兩個同位包緊跟在第 4 包後面。外地頭盔的斷音約六成是連掉 2 包以上，掃到組尾時同位包一起掉，那一組就補不回來。現在第 1 個跟在下一組第 1 包後面、第 2 個跟在下一組第 2 包後面。不兩個都晚 10 ms，是因為只掉 1 包時要靠第 1 個同位包補，越晚到、播放端要留的緩衝越深；10 ms 封包的場次兩個都晚的話，補回來的聲音會碰到播放端的積壓上限又被丟。
- **協商**：client 在 ANNOUNCE 的 SDP 帶 `x-viple-audio-fec-delay:1`，主機照做時在回應標頭帶 `X-Viple-Audio-Fec-Delay: 1`，client 收到才改等待規則。任何一邊是舊版都維持原樣：舊 client 看到下一組的封包就放棄缺包的那一組，主機不可以自行延後。
- **client 等多久**：等到該來的同位包都過了（下一組第 3 包已到，或再下一組出現）就放棄；上限是整組時間＋10 ms＋`RTPQ_OOS_WAIT_TIME_MS`（5 ms 封包共 40 ms）。看過亂序的場次（多連線）只看時間上限，同位包可能被後面的封包超前。
- 效果看 client 的 `[VIPLE-AUDIO-GAP]`：`gaps` 是補回之前量的，不會變；同樣的掉包下 `recovered` 會增加，`Unable to recover audio data block` 的行數會減少。實測（每分鐘約 100 次 5～20 ms 的短斷，兩組各 60 秒）：放棄的組 47、53 降到 19、17。低碼率（10 ms 封包）25、26 降到 11、4。

### `[VIPLE-QSV]`：Intel 舊驅動的硬體編碼（Windows host，§QSV-OLD-DRIVER，2.1.273 起）

```
[VIPLE-QSV] opened Quick Sync without FFmpeg's device check (<same adapter|any Intel adapter|any Intel adapter, any interface>): <執行元件> api=<主.次> accel=<n> device=<id>/<序號> idMatch=<0|1> luidMatch=<0|1|unknown>
[VIPLE-QSV] no Quick Sync session on this Intel adapter - <每一步的結果>. Runtimes found: [<執行元件>] … Updating the Intel graphics driver usually fixes this.
```

- 第一行＝FFmpeg 開不成（前面有 `Error creating a MFX session: -9`），主機自己開成了，照常用硬體編碼。同樣的內容只印一次。FFmpeg 的錯誤也只會有一次：之後直接自己開。
- 第二行＝都開不成，退回處理器編碼。`Runtimes found: none`＝驅動沒有附執行元件。
- `luidMatch=0`：舊的 Media SDK 執行元件（`mfxhw64`）只認得系統裡另一張同名的顯示卡（有虛擬螢幕驅動時 DXGI 會列出兩張），FFmpeg 要求 LUID 完全一致所以開不成；同一張實體顯示卡，照樣能編。
- 退回處理器編碼時，主機網頁的首頁會有一則提醒（`/api/current-session` 的 `cpu_encoding`）；使用者自己把編碼器選成 `software` 時不提醒。

### `[VIPLE-TOUCH]`：觸控方式（Android client，§TOUCH-MODE，2.1.273 起）

```
[VIPLE-TOUCH] mode=<trackpad|mouse|touch> external=<0|1> touchscreen=<0|1> battery=<0|1> tv=<0|1> sw=<n>dp diag=<n>in fixed=<0|1> ask=<0|1>
[VIPLE-TOUCH] <first|kept|switch>: <舊> -> <新>
[VIPLE-TOUCH] the host takes no touch input; a finger acts as the mouse from here on
[VIPLE-TOUCH] gestures=<n> native=<n>
```

- 第一行每場開始印一次。`fixed=1`＝固定擺著的觸控螢幕（沒有電池、電視、或 17 吋以上），沒選過觸控方式時先標 `touch`。`ask=1`＝還沒選過，畫面出來時會問一次。
- `first`＝開場問的時候選的，`kept`＝開場問的時候按返回鍵（維持標著的那個），`switch`＝串流中四指點一下叫出來換的。
- 最後一行每場結束印一次：`gestures`＝手指放下幾次，`native`＝其中直接當觸控送給主機的。`gestures=0`＝裝置根本沒收到觸控。

### `[VIPLE-2D-PERF] 10s … gapMax=<n>ms`（桌面 client，2.1.273 起）

- 這 10 秒內相鄰兩張收齊的畫面最長隔多久。桌面靜止時主機本來就會少送，數字會變大；要用它看斷線停頓，畫面要一直在動。

### `[VIPLE-INPUT] turned off …`：主機設定關掉的輸入（§INPUT-OFF，2.1.273 起）

- host：`[VIPLE-INPUT] turned off in the settings, so ignored in this session: mouse, touch and pen; keyboard; gamepad;`，每場一行，只列關掉的；都開著不印。輸入統計裡「收到」照樣會增加，「送進系統」是 0。
- Android 與桌面 client：`[VIPLE-INPUT] turned off in the host's settings (VipleStreamInput=<n>)`。`VipleStreamInput` 是位元：1＝收累計位移滑鼠、2＝鍵盤關、4＝滑鼠關（觸控與筆也算）、8＝手把關。2.1.232 以前的主機只會是 1。
- `[VIPLE-VR-UNIFY]` 行尾的 `hiddenNoSteam=<n>`：這台沒有裝 Steam，沒列給用戶端的 `steam://` 項目數（§NO-STEAM）。

### `[VIPLE-LIN-STEAM]`：Linux 主機的一般 Steam 遊戲（host，2.1.273 起）

```
[VIPLE-LIN-STEAM] listed <n> Steam games; skipped <n> (tool=<n> manual=<n> vrListed=<n> vrOnly=<n> noName=<n>)
[VIPLE-LIN-STEAM] app=<id> launched how=<systemd-run|direct> detail=…
[VIPLE-LIN-STEAM] app=<id> game processes appeared: <行程(pid)> …
[VIPLE-LIN-STEAM] app=<id> game exited (3 checks without the game process); ending stream
[VIPLE-LIN-STEAM] quit app=<id> "<名稱>": found=<n> termed=<n> killed=<n> remaining=<n> elapsed=<n>ms
```

- 清單在啟動時與收藏庫有變時重建（VR 關著時由 `/applist` 在背景最多每 60 秒檢查一次）。`steam executable not found in PATH`＝有收藏庫但找不到 `steam`，一款都不列。
- 遊戲由背景執行緒啟動，每秒看一次行程；遊戲結束後約 3 秒結束串流。5 分鐘都沒出現就不再監看，串流照常。
- 結束時 `launched moments ago and no process yet; checking again`：剛送出啟動就按結束，會再等最多 10 秒把它關掉。`the game started before this session is still running; leaving it alone`：串流前使用者自己就開著的遊戲不關。

### `[VIPLE-VIEW-PHASE]`：主機擷取節拍原點跟著觀看端垂直同步微調（§VIEW-PHASE，2.1.273 起）

- host `[VIPLE-VIEW-PHASE] host=<主機螢幕更新率>Hz wait p05/p50=<ms>/<ms>ms step=<µs>us pending=<µs>us state=<track|idle> inactive reason=<原因>`：觀看端有回報 pacer 等待（控制訊息 0x5515）之後，擷取端約每 30 秒一行；沒協商到的場次不印。`host`＝目前擷取的那個顯示器的更新率（拿不到印 `0.00`），用來判斷有沒有過 1.8 倍的閘。`wait p05/p50`＝觀看端最近一則回報的等待分位數。`step`＝這一張把節拍原點（Windows 的錨點、Linux 的 `next_frame`）移多少，正＝往後移、絕對值最多 100 µs；`pending`＝已決定但還沒移完的量。累計移量留在原點上，不設上限、沒有半格繞回；觀看端停用或停報超過 5 秒就停住（`step` 恆 0），原點停在目前相位，不收回 0。
- `inactive reason` 在 `state=track` 時是 `none`；`idle` 時依序看：`disabled`＝觀看端送停用（補幀開啟、螢幕與串流幀率差太多、最小化等條件不成立）、`stale`＝超過 5 秒沒回報、`multi_viewer`＝多人同時回報、`host_refresh_unknown`＝後端拿不到主機更新率（NVFBC 等沒有現成更新率的後端）、`host_refresh_low`＝主機更新率不到串流張數的 1.8 倍（同率時晚擷取只會讓內容多等，所以不調，`capture_phase_lock` 照常）、`param_changed`＝剛換幀率或觀看端螢幕週期（下一則重新接）、`insufficient_samples`＝樣本還不足（靜態桌面；接上後樣本不足只是這一則不積分，不算不作用）、`never_reported`＝還沒收到回報。
- 追蹤時 Windows 的 `capture_phase_lock` 拉錨點會停用（兩邊搶同一個相位）；`idle` 時照常。Windows 追蹤中節拍群組被清掉重新定錨時，錨點會對齊舊格子（不早於現在的下一個格點），靜態桌面反覆重新定錨相位也不會亂。
