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
5. **電腦上的平面 client 以 VR 模式串流**（DT_PCVR，頭盔接在電腦上；12-07 使用者補充）也自動切，在同一個視窗內做：
   3 秒倒數（可取消）→ 結束 VR 串流 → 開同一台 host 的 Desktop 串流 → 每 2 秒查 `/viplevrhold`，串流畫面上顯示提示＋取消 →
   `ready` 時結束桌面串流、對同一個 app 重開 VR 串流。查詢與流程邏輯和 VR 介面共用，只有 UI 不同。
   （一般的平面串流玩 Steam 遊戲不受影響：串流的就是主機桌面，對話框本來就看得到。）
5. 不支援這個功能的舊 server：不會送 code 24（舊 Linux server 根本不開遊戲；Windows 舊 server 沒有這個偵測），不必相容處理。

## 6. 驗證

- server 純函式：log 片段解析（EULA 等待、正常啟動的瞬間 waiting/continues、按取消、多個 ActionID 交錯、log 輪替）。
- server 狀態機：HOLD 進入、/cancel 不收掉、桌面 /launch 放行、ready 後 VR /launch 接回、取消、逾時。
- client：開發機模擬頭盔（`--vr-shell noxr`）或離屏測試驗提示面板與倒數、查詢迴圈與自動切回（可用假 server 回應）。
- 實機：要一款這個帳號還沒接受過 EULA 的遊戲；沒有的話用「別台電腦執行中」等其他對話框，或請使用者配合。
