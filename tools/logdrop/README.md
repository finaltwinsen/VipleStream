# VipleStream logdrop

測試者在 app 或 server 網頁按「上傳給開發者」時，報告會送到這支 Google Apps Script，存進部署者自己的
Google 雲端硬碟（資料夾「VipleStream logs」）。上傳成功後畫面會顯示一組 10 碼代碼，測試者把代碼傳給開發者即可。
舊版收件端發出的 6 碼仍可讀（`op=get` 接受 4–12 碼）。

- **同意制**：Android 第一次開 app、server 第一次進網頁時詢問一次「是否自動傳送匿名 log」，之後在設定頁可改。
  同意後在特定時機自動上傳，不用每次按按鈕：
  - Android（目前只有眼鏡）：XR 眼鏡診斷完成、眼鏡串流結束。每個時機至少隔 10 分鐘、每天最多 5 份。
  - server：串流結束、上次異常結束後重新啟動。一般報告有間隔與每日上限；`trigger=crash` 不受這兩個限制，也不佔用一般報告的每日額度。
- **異常報告**：三個上傳端都一樣。同一個安裝 10 分鐘內第 4 次起的異常報告先放進本機補送佇列（不丟），避免一啟動就當掉的迴圈連續猛送。佇列之後仍會送出。
- **補送**：上傳失敗（連不上、逾時、HTTP 非 200、`ok:false` 且不是永久性錯誤、回應不是 JSON、code 是空的）會留在本機，啟動約 60 秒、每次串流結束、以及之後每 30 分鐘再試。收件端回 `ok:true` 且帶 code 才算成功。
- **匿名安裝 ID**：每個安裝隨機產生 8 碼，跟裝置與帳號無關，顯示在設定頁。測試者回報問題時報這個 ID，
  開發者用 `op=list&id=<ID>` 就能找到他的所有報告。手動上傳另外會顯示單份報告的 10 碼代碼。
- 送出前兩端都會先遮掉 IP、MAC、電子郵件、電腦名稱、使用者名稱。
- 報告本文最前面可能由 client 帶 `# summary:`（場次、解析度、編碼、平均 fps、loss、音訊）與
  `# exit:`（crash 的實際原因：`unclean-exit`／`exception`）兩行。內容像 API 錯誤 JSON 或空白的上傳，
  檔頭會多一行 `# invalid:`、檔名帶 `_invalid`，`op=list` 也會標 `invalid: true`。
- 協定寫在 `Code.gs` 檔頭。

## 部署（只做一次）

1. 到 <https://script.google.com> → 「新專案」，把 `Code.gs` 全部貼進去取代預設內容，專案名稱取 `VipleStream logdrop`。
2. 函式選單選 `setup` → 「執行」。第一次會要求授權（存取你的雲端硬碟），按允許。
   執行紀錄會印出 `FOLDER_ID` 與 `READ_KEY`。
3. 「部署」→「新增部署作業」→ 類型選「網頁應用程式」：
   - 執行身分：**我**
   - 誰可以存取：**任何人**
4. 部署後複製「網頁應用程式」網址（`https://script.google.com/macros/s/…/exec`）。
5. 把網址填進：
   - Android：`moonlight-android/app/src/main/java/com/limelight/utils/LogDrop.java` 的 `ENDPOINT`（已填）
   - server：`Sunshine/src/logdrop.h` 的 `ENDPOINT`（已填）
6. `READ_KEY` 只給要讀報告的人，不要進 repo。

改了 `Code.gs` 之後要「管理部署作業」→ 編輯 → 版本選「新版本」，網址才會沿用。
網址被濫用時，封存舊部署、建一個新部署，再換掉兩端的 `ENDPOINT`。

## 讀取

```bash
URL='https://script.google.com/macros/s/…/exec'
curl -sL "$URL?op=ping"
curl -sL "$URL?op=list&key=$READ_KEY"
curl -sL "$URL?op=get&key=$READ_KEY&code=K7Q2MX" -o report.txt
```

`get` 失敗時（HTTP 非 200 或回 `{"ok":false,…}`）要當成錯誤處理，不要把回應存成報告。
本機的 `scripts/logdrop.sh get` 已改成這種行為（回非 0、不寫檔）。

`list` 會回 `total`（符合條件的總數）與每筆的 `code`；要往回翻頁時加 `before=<ISO 時間>`，
只會列建立時間早於該時間的檔案（`n` 上限仍是 500）。垃圾桶裡的檔案不會列出來。

## 刪除與保存期限

### `op=delete`（讀取端刪除，只丟垃圾桶）

```bash
curl -sL "$URL?op=delete&key=$READ_KEY&codes=K7Q2MX,ABC234"
# → {"ok":true,"deleted":["K7Q2MX"],"missing":["ABC234"]}
```

- `codes` 逗號分隔，一次最多 100 個；每個代碼必須符合 `^[A-Z0-9]{4,12}$`。
- 會同時找 `_<code>.txt` 與 `_<code>_invalid.txt`。
- 檔案只會 `setTrashed(true)`（進雲端硬碟垃圾桶，30 天內可救回），**不會永久刪除**。
- `deleted` 是這次真的丟進垃圾桶的代碼；`missing` 是找不到（或已經在垃圾桶）的代碼。
- 收件端還沒部署這個版本時會回 `{"ok":false,"error":"bad_op"}`；本機工具會提示
  「收件端尚未部署支援 delete 的版本」並回非 0。

### 保存期限：`purgeOld()`／`installPurgeTrigger()`

這兩個函式不是網頁入口，要在 Apps Script 編輯器手動執行：

1. 選 `purgeOld` → 「執行」：把建立超過 `RETENTION_DAYS` 天的檔案丟垃圾桶。
   `RETENTION_DAYS` 是 Script Property；沒設就是 60 天。用 Drive 的 `createdDate` 條件只列過期的檔
   （查詢失敗才退回掃整個資料夾），一次最多 2000 個、執行超過 4 分鐘就收手，剩下的下次再跑
   （或由每日觸發器分批處理）。執行紀錄的 `mode=query|scan` 與 `stopped=time|batch` 說明這次怎麼跑的。
2. 選 `installPurgeTrigger` → 「執行」：建立每天 04:00（Asia/Taipei）執行 `purgeOld`
   的時間觸發器。已經有 `purgeOld` 觸發器時不會重複建立。
3. 要調整天數：專案設定 → 指令碼屬性 → 新增 `RETENTION_DAYS`（例如 `30`）。

### 改完要重新部署

改了 `Code.gs` 之後，到「管理部署作業」→ 編輯（鉛筆）→ 版本選「新版本」→ 部署，
原本的網頁應用程式網址才會生效。POST 欄位與 `PROTOCOL` 仍是 1。異常報告的分開計數與 `retry:true` 要部署新版本才會生效。
**不要新建部署**：網址已經編譯進 client，換網址就對不上。不要改 Script Properties 的 `READ_KEY`、`FOLDER_ID`。

## 限制

Apps Script 拿不到客戶端 IP，所以不依 IP 計次，改依安裝代碼與 `source`。不把 IP 寫進檔案。

- 單次請求 8 MB、解壓後 8 Mi 字。依據：三個上傳端的 log 尾端上限是 4 MiB（Qt `kLogTailBytes`、Sunshine `kCurrentTailBytes`、Android `LOGCAT_LIMIT`；串流結束 512 KiB；Sunshine 手動上傳只在目前的檔小於 256 KiB 時才接上一輪最多 2 MiB），字數不會多於位元組數，再加診斷報告、檔頭與遮罩換字的餘裕取兩倍。請求 8 MB：gzip 後再 base64，壓不下去時約 5.4 MB，再留診斷報告與 JSON 外殼的空間。gzip 尾端宣告的解壓長度超過 16 MiB 時不解壓直接拒絕；騙過宣告的（多 member）解完比字數，超過就拒絕，不雜湊、不拿鎖。超過都回 `too_large`（永久性，上傳端丟掉、不重試）。
- 一般報告（全體合計）：每分鐘 20 份、每小時 60 份、每天 300 份。
- 每個安裝：每小時 12 份、每天 20 份。沒有安裝代碼的上傳共用 `anon` 這一桶。每天最多單獨追蹤 80 個安裝，多出來的共用溢位桶，溢位桶有自己較大的上限：一般每小時 40、每天 150；異常報告每小時 40、每天 400（仍受全體上限約束）。溢位桶滿了回 `overflow_limit`。
- 已知來源（`qt-windows`、`qt-linux`、`qt-macos`、`qt-steamframe`、`qt-other`、`server-windows`、`server-linux`、`android`、`android-quest`、`android-glasses`）：每個來源每小時 40 份、每天 200 份。其他 `source` 共用一桶，每小時 6 份、每天 20 份。
- 異常報告（`trigger=crash`）不佔用上面的一般配額。全體另計每分鐘 20、每小時 60、每天 1000。每個安裝每小時 15、每天 40。已知來源每小時 40、每天 400。未知來源仍是每小時 6、每天 20。
- 配額不足的 `error` 是 `rate_limit`（每分鐘）、`global_limit`（每小時全體）、`daily_limit`（每天全體）、`install_limit`、`overflow_limit`、`source_limit`，一律帶 `retry: true` 並寫進執行紀錄（`Q_ALERT` 這個 Script Property 每小時最多寫一次）。只有 `install_limit`（這個安裝自己的額度）另帶 `hold: "backoff_cap"`：新上傳端把這份延到退避上限（6 小時）後再送，不等行程重啟；其他配額錯誤照一般退避（2、4、8 分鐘……最長 6 小時）。舊上傳端只看錯誤碼是不是永久性，這些都不是，所以退避重送。
- 全體每天／每小時／每分鐘已滿時，在解壓與雜湊之前就拒絕（不拿鎖，只讀一次 Properties）。鎖裡只讀寫 cache 與 property，雜湊與代碼在鎖外算好。
- 去重：同一個安裝（沒有則 `anon`）、同一個 `source`、`trigger`、`note`，本文相同（略過開頭的 `# retry:` 行）6 小時內重送，回原本的 `code` 與 `duplicate: true`，不寫第二個檔，也不扣配額。不同安裝或不同 note 一律各存一檔。寫檔期間（最多 10 分鐘）同一份重送回 `busy`（`retry: true`，不是成功）；檔案被刪或進垃圾桶後重送會再存一份。
- 上傳代碼 10 碼。有效期是 `RETENTION_DAYS`（沒設就是 60 天）：`purgeOld` 把過期檔案丟進垃圾桶，之後 `op=get` 回 `not_found`。檔案還在時讀取端照常讀得到。
- 同一份重送也不會成功的錯誤（`empty`、`too_large`、`bad_install_id`、`bad_trigger`、`bad_version`、`bad_source`、`bad_payload`、`bad_request`）上傳端會直接丟掉，不再補送。
- 每小時全體額度滿了只拒上傳。`ping`、`list`、`get`、`delete` 不受這個額度影響。沒有金鑰或代碼不存在時用 CacheService 另外計次（不拿鎖、不寫 Properties），每小時滿 100 次記一筆告警，回應不變。讀 `READ_KEY` 失敗時回 `server_error`。
- 可重試的錯誤（`server_error`、`busy` 與上面的配額錯誤）上傳端會留在本機補送。
- POST 的回應會先 302 轉到 `script.googleusercontent.com`，client 要跟隨轉址並改用 GET 取回 JSON
  （OkHttp 與 libcurl 預設就是這樣）。

這些上限要「管理部署作業」→ 新版本之後才會在線上生效。本機用 `node tools/logdrop/test_code.mjs` 模擬 Apps Script 服務來測，不會打到真正的收件端。
