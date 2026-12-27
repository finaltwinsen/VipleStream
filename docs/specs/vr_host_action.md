# §VR-HOST-ACTION：Steam 在主機上跳對話框時，頭盔自動切到主機桌面處理、處理完自動回 VR

2026-12-07 定案（使用者：「在主機桌面跳出授權合約應該要進桌面串流讓使用者自行點選」「自動切，照你的建議做」）。
Windows host 與 Linux 主機都要做。

## 1. 為什麼

VR 場次由 server 透過 Steam 開遊戲。第一次開某款遊戲時 Steam 會在**主機桌面**跳授權合約（EULA）；其他會卡住啟動的還有
雲端存檔衝突、選擇啟動方式、「這個遊戲在別台電腦上執行中」等。戴著頭盔的人看不到，以前只能等到逾時（Linux 90 秒）報錯。

## 2. 偵測（server，Windows 與 Linux 共用）

Steam 的 `logs/console_log.txt`（Linux `~/.local/share/Steam/logs/`、Windows `<Steam 安裝目錄>\logs\`）逐步記錄開遊戲的流程：

```
[2026-12-07 00:14:29] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to ShowEula with ""
[2026-12-07 00:14:29] GameAction [AppID 488310, ActionID 2] : LaunchApp waiting for user response to ShowEula ""
[2026-12-07 00:14:32] GameAction [AppID 488310, ActionID 2] : LaunchApp continues with user response "ShowEula"
...
[2026-12-07 00:14:34] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to Completed with ""
```

- 正常啟動也會出現 `waiting for user response to ShowInterstitials`／`CreatingProcess`，但同一秒內就 `continues`（實測 12-07 八次）。
- 判斷：server 送出開遊戲之後，從 log 目前的結尾往後讀（不讀舊的），同一個 AppID 出現 `waiting for user response to <Task>`、
  **2 秒內沒有**對應的 `continues with user response "<Task>"` → 需要使用者在主機上處理，原因＝`<Task>`。
- 之後出現 `continues with user response "<Task>"` → 使用者處理了（不代表遊戲一定會開，可能按了取消：Steam 取消時不寫 continues，
  而是這個 ActionID 不再有後續；以遊戲有沒有起來為準）。
- 偵測只在「server 送出開遊戲之後、遊戲接上之前」進行。純函式（輸入 log 新增的行、時間；輸出狀態）要有單元測試，用上面的真實片段。

## 3. server 的狀態機

在原本的 LAUNCH → WAIT 之間多一個 **HOLD**：

1. 偵測到需要處理 → 推 STATE（`state=VIPLE_VR_STATE_ERROR`、`code=VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED`＝24）給這場的頭盔，
   進 HOLD。舊 client 看到 ERROR 會顯示通用錯誤並結束（可接受）；新 client 依第 5 節切到桌面。
2. HOLD 期間保留：Steam 的啟動請求（什麼都不做，Steam 自己在等）、已切換的設定檔（Linux guard）、IPC 控制 socket 的 arm（遊戲
   起來後 runtime 要連得上）、Windows 端 SteamVR／driver 的狀態。**頭盔結束 VR 串流（/cancel、斷線）不收掉 HOLD**；
   同一個頭盔（同一個配對憑證／uuid）在 HOLD 期間 /launch 桌面（Desktop app）要放行，而且**不可因此結束 HOLD 中的 VR 啟動**。
3. HOLD 結束條件：
   - 遊戲的 runtime 連上（Linux：IPC 的 runtime Hello；Windows：照現有「遊戲接上 SteamVR／driver」的判斷）→ 狀態變 **ready**，
     等頭盔回來接（最多 2 分鐘；逾時照一般收場結束遊戲、還原）。
   - 頭盔明確取消（第 4 節的 cancel）、或 HOLD 超過 10 分鐘 → 照一般收場：結束遊戲行程（若已起來）、還原設定檔。
   - 遊戲起來又自己結束 → 收場。
4. 頭盔回來接：同一個頭盔對**同一個 app** 發 VR /launch（或 /resume）時，server 認出 ready 中的 HOLD，直接接上（不重開遊戲、不重切設定檔），
   進 ACTIVE。協商參數以新的 /launch 為準；遊戲已開著改不了的（每眼尺寸等）照現有「接回執行中遊戲」的規則。
   例外（2026-12-27）：SteamVR 開著、等的是 `KickingOtherSession`（同一個 Steam 帳號正在別台裝置上玩）時，主機桌面上沒有對話框可以回答（`<nodialog>1`）。頭盔不自動切桌面，
   只說明原因；同一個頭盔在 waiting 中再開同一款會取代那一次重新啟動，不回 busy。細節見 `docs/log_tags.md` 的 §VR-HOLD-OLD-PROMPT。
5. 每一步 `[VIPLE-VR-HOLD]` log：進入（task、appid）、頭盔離開、桌面串流開始、continues、runtime 連上（ready）、接回、取消、逾時。

## 4. 查詢與取消（HTTPS、需要配對，nvhttp）

`GET /viplevrhold?uniqueid=<頭盔>`：回 XML（和 /serverinfo 同一套外殼）

```xml
<root status_code="200">
  <state>none|waiting|ready</state>   <!-- none：沒有 HOLD（或不是這個頭盔的） -->
  <appid>12345</appid>                 <!-- server 端的 app id（/launch 用的那個） -->
  <steamappid>488310</steamappid>
  <appname>Eleven Table Tennis</appname>
  <task>ShowEula</task>                <!-- 偵測到的 Steam 步驟名稱，原樣 -->
  <seconds>37</seconds>                <!-- HOLD 已經多久 -->
  <nodialog>0</nodialog>              <!-- 1：主機桌面上沒有對話框可以回答（2.1.218 起） -->
</root>
```

`GET /viplevrhold?uniqueid=<頭盔>&cancel=1`：取消這個頭盔的 HOLD（照第 3 節收場），回同樣格式（state=none）。
只回呼叫者自己（同一個配對憑證）的 HOLD；別的頭盔查到的是 none。

## 5. 頭盔（moonlight-qt 的 VR 介面，`backend/vrlauncher.*` 與 QML）

1. VR 串流子行程收到 STATE ERROR code 24：不顯示錯誤對話框，以「需要主機處理」結束，讓 VR 介面（父行程）知道 host 與 app。
2. VR 介面顯示提示面板：「主機上的 Steam 在等你處理：<遊戲名稱>（<依 task 的說明，ShowEula＝授權合約>）」，
   3 秒倒數後自動開這台 host 的桌面串流（`launchDesktop(host, "Desktop", …)`），面板上有「取消」（呼叫 cancel=1、回 App 清單）。
3. 桌面串流期間，VR 介面每 2 秒查 `/viplevrhold`：
   - `waiting`：維持；虛擬螢幕旁顯示一行「處理完 Steam 的對話框後會自動回到 VR」＋「取消」。
   - `ready`：結束桌面串流子行程，對同一個 appid 發 VR 串流（和使用者從 App 清單點遊戲同一條路）。
   - `none`（被取消、逾時、遊戲結束）：結束提示，桌面串流照常（使用者可能還在用桌面），不自動關。
4. 提示文字走翻譯流程（30 語系，`scripts/i18n/`）。
5. 電腦版 client（Windows／Linux x64）沒有 OpenXR、不會以 VR 模式串流，不需要這套。平面串流玩 Steam 遊戲時串流的就是主機桌面，
   對話框本來就看得到（待確認：主機多螢幕、串流只抓其中一個時，對話框是否開在被擷取的那個螢幕）。
5. 不支援這個功能的舊 server：不會送 code 24（舊 Linux server 根本不開遊戲；Windows 舊 server 沒有這個偵測），不必相容處理。

## 6. 驗證

- server 純函式：log 片段解析（EULA 等待、正常啟動的瞬間 waiting/continues、按取消、多個 ActionID 交錯、log 輪替）。
- server 狀態機：HOLD 進入、/cancel 不收掉、桌面 /launch 放行、ready 後 VR /launch 接回、取消、逾時。
- client：開發機模擬頭盔（`--vr-shell noxr`）或離屏測試驗提示面板與倒數、查詢迴圈與自動切回（可用假 server 回應）。
- 實機：要一款這個帳號還沒接受過 EULA 的遊戲；沒有的話用「別台電腦執行中」等其他對話框，或請使用者配合。

## 7. 場次結束時 Steam 還在準備（§VR-LAUNCH-LEFTOVER，2026-12-20）

如果場次在 Steam 還沒啟動遊戲（例如 `ProcessingShaderCache` 處理著色器）時就結束，設定檔已經還原；Steam 幾秒或幾分鐘後仍會繼續同一次 `ActionID` 把遊戲開在主機桌面上，甚至帶起主機的 SteamVR，導致後續場次被擋住。

- **純邏輯（`src/vr/vr_host_action.h`）**：
  - `launch_track_t`：只餵同一款遊戲的 `game_action_t`，記住最後看到的 `ActionID`、`Task` 與狀態（`none`／`pending`／`asking`／`done`）；`ActionID` 改變就重置成新的。
  - `leftover_t`：依以下順序判斷 `wait`／`stop_game`／`give_up(reason)`：
    0. Steam 重開過（log 出現 `Client version: …`，兩個平台每次啟動都寫）→ `give_up("steam restarted")`：`ActionID` 從 1 重新編號，同號也可能是使用者自己開的。
    1. 出現別的 `ActionID` → `give_up("started again")`（就算同時有行程也不停）。
    2. 進入 `asking` 且超過寬限（一般 2 秒、`ShowInterstitials` 8 秒）→ `give_up("dialog")`。
    3. 從開始監看起算滿 20 分鐘 → `give_up("timeout")`。排在「有行程就停」之前：關不掉或一直重生的行程每一輪都還看得到，排在後面就永遠走不到這個上限。
    4. Steam 已經走到 `CreatingProcess`（或 `WaitingGameWindow`、`Completed`）而且有遊戲行程 → `stop_game`；還沒走到那一步時，遊戲資料夾裡的行程是安裝腳本（`RunningInstallScript` 會從遊戲資料夾執行 DirectX、VC++ 的安裝程式）或使用者自己開的工具，不可以停。停掉後再觀察 10 秒確認沒有分段行程再冒出來，滿 10 秒則 `give_up("stopped")`。
    5. 未停過行程且狀態為 `done` 滿 10 秒無行程 → `give_up("finished")`。
- **觸發條件**：三條路徑（Linux `linux_attempt`、Windows `windows_runtime_attempt`、Windows SteamVR `run_session`）收場時，若我們真的送出過啟動、遊戲沒有接上過、`launch_track_t` 為 `pending`（收場前先 `flush()` 避免漏讀最後 250 ms 的 log），且收場後該遊戲沒有行程在跑（也不是開場前就在跑的那一份），就把原本的 `tail_reader_t` 與 `launch_track_t` 交給專用監看執行緒。
- **只看自己送出的那一次（`leftover_should_watch()`）**：殘留監看認的是「場次結束時最後看到的 `ActionID`」，遊戲一起來就關掉，所以要確定那一次是我們的。以下三種不登記、只印一行：
  - 這款遊戲看到的啟動次數（`launch_track_t::actions_seen()`，`ActionID` 每換一次算一次）比這一場送出的多：場次中有別人（主機前的人取消後自己按開始、另一台裝置）也開了這一款，最後記到的不一定是我們那一次。Linux 補送 `rungameid`、接受授權合約後再送的那一次都算我們送的。
  - 場次中 Steam 重開過（`ActionID` 重新編號）。
  - 這一場送出啟動之後，同一款又有新的啟動：`cancel_leftover_launch()` 對每一款遊戲維護一個啟動序號，新的啟動（`/launch`、編排自己送出啟動之前）加一，`/resume` 不加；場次送出啟動時記下序號，收場登記時序號變了就不登記。用序號不用時間，是因為新啟動的取消比舊場次的收場早到（只設停止旗標就回來）。
- **刻意不處理的兩種**：`launch_track_t` 還是 `none`（Steam 被這次啟動順便冷啟動、還在登入，一行都還沒寫）與停在會自己往下走的 `ShowInterstitials`（`asking`）。這兩種場次結束後遊戲仍可能自己開在桌面；要收就得「先登記、之後看到的第一個 `ActionID` 當成我們的」，那一個也可能是主機前的人自己開的，寧可留在桌面也不關錯。
- **待上機確認**：使用者在著色器處理畫面按「略過」時 Steam 寫的是哪一種行（目前假設照常往下走到 `CreatingProcess`）；Linux 的 Steam 重開後 `console_log.txt` 開頭有沒有 `Client version:` 那一行（兩個平台各抓過一次，沒有在重開的情境對照過）。不確定的一律選「不關」。
- **專用監看執行緒**：獨立於編排執行緒與獨立的鎖（`g_leftover_mtx`），每秒輪詢一次；同時最多看 4 款，同一款再來就取代舊的，沒東西看時自行結束，server 關閉時 `join()`（不 `detach()`）。Windows 上若 SteamVR 是 Steam 走到最後幾步（`ShowInterstitials` 起）之後才出現的、而且沒有活躍的 VR 場次，停掉遊戲後一併呼叫 `quit_steamvr(false)`；在那之前就開著的（使用者自己開的）不動。SteamVR 起來未滿 20 秒時先等（可以被新場次、同一款的新啟動、關閉服務打斷），等完再確認一次條件才關。
- **取消**：同一款遊戲有新的 `/launch` 或 `/resume`（VR 或平面都算）時，呼叫 `vr::orchestrator::cancel_leftover_launch(steam_app_id)` 立即放棄殘留監看（若正在停止該遊戲的行程，會等停完再放行新啟動，最多等 12 秒）。

## 8. Steam 更新與啟動前準備（§VR-STEAM-BUSY，2026-12-20）

Steam 在啟動待更新的遊戲時會先輸出 `LaunchApp changed task to DownloadingDepots` 等狀態（沒有對應的 `waiting for user response`），大更新時會持續數分鐘。

- **偵測（`src/vr/vr_host_action.h`）**：`detector_t::feed()` 遇到 `line_kind_e::changed` 且 `is_long_auto_task(task)` 為真（字首為 `Downloading`、`Preallocating`、`Verifying`、`Updating`、`Processing`、`RunningInstallScript`，排除瞬間完成的 `UpdatingAppTicket`）時，以獨立於 `pending_` 的 `step_` 計時；重複出現同一 task 不重新計時、不重複回報，同一個 `ActionID` 出現其他行或 `ActionID` 改變就結束。超過 `grace_ms_` 仍未結束則回報一次 `steam_busy`，且 `steam_busy()` 在 `pending_` 忙碌或 `step_` 已回報時皆為真。
- **等待上限**：`windows_runtime_attempt` 與 `linux_attempt` 沿用既有 `k_steam_busy_max`（20 分鐘），`steam_busy()` 為真時將 `wait_t0` 往後推；Windows SteamVR 路徑（`run_session`）的 ACTIVE 迴圈原本就沒有等待場景程式逾時，並已於同一處補上 `steam_busy` log。
- **通知頭盔**：編排器在初次偵測到 `steam_busy` 與之後每 30 秒（忙完即停）更新 `steam_busy_notice()`，`stream.cpp` 送出 `VIPLE_VR_NOTICE_STEAM_BUSY`（code 10，payload `{u8 code, u8 kind}`：`1`＝正在更新，`2`＝其他準備工作），頭盔端 `session.cpp` 以 `toastMs = 8000` 提示使用者更新／準備完成後會自動啟動。
