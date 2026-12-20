# §VR-RSCALE-AUTO：依實測自動調整遊戲算圖解析度（2026-12-02）

狀態：Windows PCVR 已實作；驗測結果見文末（會隨場次更新）。Linux VR server 尚未實作（見 §7）。

## 1. 要解決的問題

使用者的主機算力不足以在「每眼 2160×2160、補幀後 144 Hz」下推動每一款 VR 遊戲。畫質可以讓（平常不戴眼鏡、
看不出清晰度差異），**流暢度與延遲不能讓**（`feedback_vr_smoothness_first`）。所以當 server 量到遊戲本身撐不住
目標幀率時，要比照 §VR-RATE-AUTO 的做法自動處理，而不是留一個要使用者自己判斷的開關
（`feedback_auto_adapt_features`：新功能預設 auto，用量到的訊號自動生效）。

**只看量到的幀時間與掉幀，不看 GPU 型號、不看驅動、不看幀率設定以外的硬體資訊。**

## 2. 控制點：為什麼是 driver 的建議算圖尺寸

| 控制點 | 能不能每款遊戲都吃得到 | 生效時機 | 會不會動到延遲／流量 | 判定 |
|---|---|---|---|---|
| **SteamVR driver 的 `GetRecommendedRenderTargetSize`**（既有 `vr_render_scale_pct`） | 會：所有 OpenVR 遊戲都用它決定 render target | 遊戲啟動時讀一次；同一場遊戲自己重開也會再讀 | 不會：串流每眼尺寸、編碼、位元率、解碼完全不變 | **採用** |
| SteamVR 全域／每 app 的 supersample（`steamvr.vrsettings` 的 `steam.app.<id>.resolutionScale`） | 會 | 遊戲啟動時 | 不影響串流 | 不採用：要改使用者的 SteamVR 設定、和它自己的 supersample 相乘、只能往上不能往下（`resolutionScale` 100 以下被 SteamVR 當成無效／效果有限），而且我們已經有 driver 這一條 |
| 遊戲內建的動態解析度 | 只有部分遊戲 | 遊戲自己決定 | 不影響串流 | 不採用：不是通用控制點 |
| 降串流每眼尺寸 | 會 | 下一場 session | 會：編碼／傳輸／解碼都變小，畫面整體變糊 | 不採用：那是 client 的解析度設定，且會改變流量與編碼負擔 |
| 降幀率（§VR-RATE-AUTO 半速） | 會 | 場次中即時 | 顯示幀率減半（靠補幀補償） | **第二順位**，見 §3 |

`GetRecommendedRenderTargetSize` 回的是「每眼建議算圖寬高」，遊戲用它配置 render target；driver 在合成時把
（可能更大或更小的）遊戲貼圖取樣到串流每眼尺寸。這條路徑在 2026-10-08 的 §VR-RENDER-SCALE 就已經存在
（`vr_render_scale_pct` 100–250，只能放大）；本節把下限開到 50、加上每 app 的記憶與自動判斷。

**生效時機**：絕大多數遊戲只在啟動時讀一次建議尺寸，所以調整是「記住，下一次啟動生效」。server 另外把新值即時
送給 driver（`VRIPC_ST_SET_RENDER_SCALE`），同一場 SteamVR 裡遊戲自己重開時就吃得到，不必等 SteamVR 重啟；
第一次啟動（新 SteamVR／新 generation）則由 session config 直接帶進去。

## 3. 和 §VR-RATE-AUTO 的順序：先降算圖，再降幀率

「綜合感受第一」的取捨：

1. **先降算圖比例**：幀率、節奏、延遲、控制器到畫面的時間完全不變，只有遊戲畫面變柔。使用者對清晰度的敏感度
   低（不戴眼鏡），這個代價最小。降到 50% 之前不碰幀率。
2. **算圖到下限（50%）還撐不住**：server 不再往下（再低會糊到影響判斷球的位置），只印 `at-min`，由 client 的
   §VR-RATE-AUTO 把串流降到半速（顯示幀率減半、靠補幀與重投影補）——那是 client 的選擇，server 不直接改。
3. **有餘裕時反向**：先慢慢把算圖升回（每次 10% 級、60 秒冷靜期、失敗退避加倍），最後才讓 client 自己試升回全速。
   兩邊的退避時間都拉長（server 60→600 秒、client 60→600 秒），所以最壞情況只是幾分鐘一次的緩慢探測，不會來回抖動。

server 不會因為「client 降到半速」就立刻把算圖升回：半速時每幀預算變大，但重投影的畫面也變多，先讓 60 秒的
乾淨視窗證明真的穩定再說。

## 4. 量什麼、門檻與遲滯

樣本來自 driver 既有的 timing ring（`[VIPLE-VR-DRV] timing 30s` 的同一批紀錄），時間用紀錄自己的 QPC：

- `presents`：`VRIPC_TE_VSYNC_VIRTUAL` 次數（SteamVR 合成器每送出一格算一次）。目標幀率＝這一場的串流幀率
  （半速串流是顯示更新率的一半，例如 72 Hz；driver 的虛擬 vsync 就是這個週期）。
- `missed`：每次虛擬 vsync 的 `arg1`＝這張畫面用掉幾格；1＝準時，>1＝遊戲這一幀來不及、合成器跳過幾格。
- `late`：`arg1 > 1` 的次數。單一次長載入（一張卡好幾百格）只會讓 missed 衝高、late 只有一張，用 late 比例擋掉。
- `submits`：`VRIPC_TE_SUBMIT_LAYER` 次數。正常 A 時序一個 present 至少一個 submit；遊戲跟不上時合成器拿不到
  新畫面（重投影），submit/present 會掉下來。

| 項目 | 值 | 理由 |
|---|---|---|
| 視窗 | 10 秒 | 和 §VR-RATE-AUTO 的 5 秒視窗同一個量級；夠長到不會被單一 hitch 騙 |
| 開場寬限 | 從第一張 present 起 20 秒 | SteamVR、driver、遊戲都還在載入 |
| 有效視窗 | presents ≥ 預期張數的 1/4（且 ≥ 10） | 選單、暫停、載入不算；兩個方向都不推進 |
| 降（連續 2 個視窗＝20 秒） | `late ≥ 5%` 且 `missed ≥ 3%`，或 `submit/present < 97%` | 兩個獨立訊號都成立才降，避免單一訊號誤判；20 秒排除短暫載入 |
| 升（連續 6 個視窗＝60 秒） | `late ≤ 1%` 且 `missed ≤ 0.5%` 且 `submit ≥ 99.5%` | 保守；乾淨 60 秒才試升 |
| 試升觀察期 | 40 秒 | 升完 40 秒內又撐不住＝失敗，退回並把下一次等待加倍 |
| 失敗退避 | 60→120→240→480→600 秒 | 和 §VR-RATE-AUTO 的上限一致；撐過觀察期就回到 60 秒 |
| 下限／上限 | 50%／使用者設定的 `vr_render_scale_pct`（再經 `vr_render_target_max`） | 低於 50% 太糊；上限不超過使用者要的清晰度 |
| 階梯 | 50, 60, 70, 80, 90, 100, 110, 125, 140, 160, 180, 200, 225, 250 | 100 以下每階 10 點；100 以上越往上越大格 |

判斷在純標頭 `Sunshine/src/vr/vr_render_scale_auto.h`（沒有平台相依、時間由呼叫端傳入），單元測試
`Sunshine/tests/unit/test_vr_render_scale_auto.cpp` 覆蓋：正常不降、20 秒才降、單一長載入不降、submit 掉才降、
暫停不算、開場寬限、下限只印一次、6 個好視窗才升、試升失敗退回並加倍、固定模式不動。

**2026-12-03 更新（發佈前審查，2.0.414）：一場只做一次決策。** 新的比例要等遊戲下一次啟動才生效（第 2 節），
同一場裡之後量到的負載不會因為剛做的決策而改變。原本每 20 秒再降一階，只差一點點就撐得住的遊戲一場內會一路
降到下限，下一次啟動撐得住又一路升回上限。現在 `controller_t::tick()` 回傳降、升或退回之後就凍結到這一場結束。
試升的確認移到下一場：以升上去的比例開場，開場寬限之後的 40 秒內撐不住就退回並把等待加倍，撐過就確認、
等待回到 60 秒。`vr_render_scale.json` 多了 `probe_prev`、`up_wait_s` 兩個欄位（舊檔照讀）。上表的門檻與階梯不變。
第 9 節 a2_heavy2、a2_heavy3 記錄的「一場內連降到下限」「一場內 50→90」是這次修正之前的行為。

## 5. 記憶（每款遊戲各自記）

- 檔案：設定目錄（`sunshine.conf` 同目錄）的 `vr_render_scale.json`。
- 鍵：Steam app id（沒有才用 app 名稱）；走我們自己的 runtime 的場次另加 `@one-gpu`／`@two-gpus` 與目標幀率（例如 `@two-gpus@144hz`，§7）。
- 內容：`pct`（目前比例）、`base`（學習時的上限）、`reason`（最後一次動作）、`updated`（時間）。
- **使用者改了 `vr_render_scale_pct`**：`base` 對不上時這一款重新從新的上限開始學，避免舊記憶和新設定打架。
- 檔案只在有決策時變更；bridge 執行緒只做判斷與記憶體更新，寫檔由控制執行緒每秒一次的 `persist()` 負責
  （不在 VR 的 hot path 上做檔案 I/O）。

## 6. 使用者介面與 log

- server 設定頁「VR」分頁：`vr_render_scale_auto`（enabled／disabled，預設 enabled，使用者所說的「自動／固定比例」）
  與 `vr_render_scale_pct`（50–250，自動模式的上限）。設定檔說明在 `Sunshine/docs/configuration.md`。
- server log 標籤 `[VIPLE-VR-RSCALE]`：場次開始、每次升降／退回／下限、場次結束、送給 client 的那一筆。
- client：新的 S→C `VIPLE_VR_S2C_RSCALE`（reliable，8 bytes）帶 `appliedPct / nextPct / basePct / mode / reason`。
  client 在場次開始顯示一次提示（只有比例或原因值得講時），並在 VR 說明面板（`setHelpPanel`，使用者叫出快捷鍵
  說明時顯示的「資訊頁」）的標題列顯示 `Render <a>% · Screen <b>%`。client log 也有 `[VIPLE-VR-RSCALE]`。

## 7. 走我們自己的 runtime 的場次（§VR-RSCALE-RT，2026-12-20）

Linux 的全部 PCVR 與 Windows 的 runtime 路徑（單顯卡、一卡一眼）沒有 SteamVR 的 driver 與 bridge，原本只有注視點分塊的場次
吃得到比例，也都沒有自動調整。現在兩者都接上；路徑、基準、尺寸與取樣的純函式在 `src/vr/vr_render_scale_runtime.h`。

- **生效時機**：遊戲只在開 session 時問一次建議尺寸，場次中途不改；量到的結果寫進記憶，下一次啟動才用。log 與 client 的提示都這樣寫。
- **尺寸**：分塊＝協商的 `tile_render_w/h`；不分塊＝串流尺寸 × 比例（收到 `vr_render_target_max`、取偶數），擷取端的編碼器縮放到串流尺寸。
- **記憶分三種鍵**：`<app>`（SteamVR）、`<app>@one-gpu@<幀率>hz`、`<app>@two-gpus@<幀率>hz`。同一款遊戲在三條路的負載差很多，共用會互相拉扯；
  runtime 的兩種再依目標幀率分開（2.1.86）：半速的週期是全速的兩倍，全速量到吃緊降下來的比例不該帶到半速。
- **吃緊就先降一階（§VR-RSCALE-TIGHT，2.1.85）**：還沒掉幀，但較慢那張顯示卡每張平均用到目標週期的 72% 以上、連續 3 個視窗（30 秒）→ 降一階
  （`down-tight`）；每次試升前照像素數推算，升上去會到 72% 以上就不升（`hold-no-room`）。來源：雙顯卡 144 Hz 實測，每張 5.1 ms（73%）以下頭盔端正常，
  5.2 ms 以上遊戲交出畫面的節奏變亂、頭盔晚到的影像從 1～2% 變成 5～7%，而這時每秒張數與掉幀數都還看不出來。
- **一卡一眼 90 Hz 以下的 150%（§VR-DUAL-TILES-RSCALE）只抬高基準**，不再蓋掉自動調降；設定低於 100% 時不抬（使用者明確要省顯示卡）。
- **樣本**：擷取端每收到一張（一卡一眼是配好的一對）記一次。間隔超過一個週期的部分累計成缺額，滿一格算一次落後：runtime 在遊戲
  落後時從現在重新起算，單看一張的間隔四捨五入永遠是 1 格。早到最多抵一個週期（雙顯卡用送出時刻，準時也會抖動好幾 ms）。編號跳號是擷取端沒收到，只有較慢那張顯示卡同時積了 1.5 個週期以上才算進負載。
- **顯示卡時間**：送出到擷取複製完成的等待時間，一卡一眼取較慢那張。掉幀但平均不到實際兩張之間的一半（不是目標週期的一半）＝不是顯示卡的問題，不降；比例已經低於上限、升一階仍放得進目標週期時，等滿試升的時間就升回去。
- **不來回**：試升失敗過之後，照像素數推算下一階放不進一個週期就不再試；遊戲變輕（推算放得進）才會再升。
- **不量的場次**：一卡一眼退成單卡重開、或中途兩眼移到一張卡之後。

## 8. 已知限制

- 遊戲多半只在啟動時讀建議尺寸：同一場已經在跑的遊戲不會因為當場調降而變快；生效點是「下一次啟動」。server
  會即時把新值送給 driver，讓同一場裡自己重開的遊戲也吃得到。
- `submit/present` 在部分遊戲可能大於 1（一幀多層），比例會夾在 100%。
- 選單／暫停若持續 20 秒以上又被誤判為「撐不住」，會多降一階；下一次有乾淨視窗時會慢慢升回，代價有限。
- 試升與 §VR-RATE-AUTO 的試升可能在同一段時間發生；兩邊都有 60 秒以上的冷靜期與加倍退避，最壞是幾分鐘一次的
  緩慢探測。
- 走我們自己的 runtime 的場次（§7）門檻只用模擬驗過，還沒在真機調過；不分塊時比例超過 200% 的縮小是雙線性，細線可能有鋸齒。

## 9. 驗測（Eleven Table Tennis；模擬頭盔＋host）

工具：`scripts/vr/s0_game.sh`（開發機 `--vr-emulate`、host 真的跑 Eleven Table Tennis），host 設定用
`scripts/vr/host_conf.sh`。每個場次收 `[VIPLE-VR-RSCALE]`、`[VIPLE-VR-DRV] timing 30s`、
`[VIPLE-VR-CAP] 10s` 與遊戲自己的 fps。server 2.0.387（含本功能）部署到 host，`sunshine_state.json` 先備份、
測完還原；SteamVR 設定與 game 的 SSLevel 由 `s0_game.sh` 自己還原。

| 場次 | 設定 | 結果（量到的） |
|---|---|---|
| a2_base3（150 秒、72 Hz） | `vr_render_scale_pct=100`、每眼 1152、SSLevel 0 | 遊戲 72.0 fps；`session app=488310 base=100% start=100% target=72Hz`；30 秒 timing 的 `missed` 只有開場的 117（單一長載入，late 比例低）→ 整場 **0 次降**；結束 `applied=100% next=100%` |
| a2_heavy2（300 秒、72 Hz） | `vr_render_scale_pct=250`、`vr_render_target_max=8192`、每眼 2160、SSLevel 5（遊戲內 2×） | 遊戲 58.5 fps（撐不住 72）；連續 `down`：250→225→200→180→160→140→125→110→100→90→80→70→60→50，每 20 秒一階；每窗 `late 21～23%`、`missed 17～19%`、`submit 100%`；到 50% 後 `at-min` 一次；`vr_render_scale.json` 記住 50% |
| a2_heavy3（300 秒、負載同 heavy2） | 同上；上一場已記住 50% | 開始 `start=50% reason=remembered`；整場 **72.0 fps**（降下來之後撐得住）；乾淨 60 秒後自動 `up` 50→60→70→80→90（每次間隔 60 秒），這一場的 `applied` 仍是 50%（下一次啟動才用新值）；結束 `next=90%` |

量測證實：
1. 正常負載不誤降（150 秒、0 次）；單一長載入只讓 `missed` 衝高、`late` 比例不足，沒有觸發。
2. 人為把建議算圖尺寸加大（250%、每眼 2160、遊戲內 2×）會讓遊戲掉到 58.5 fps，20 秒遲滯後逐階降到下限。
3. 記住的值在下一場生效：50% 的場次整場 72.0 fps（降了之後真的撐得住）。
4. 有餘裕時會慢慢升回：乾淨 60 秒升一階，300 秒內 50→90。

沒量到／限制：這一輪沒有把 `submit/present < 97%` 當成唯一觸發條件（實測重載時 submit 仍 100%，是 late／missed
成立）；`applied` 不會改變已經在跑的遊戲（設計如此，下一次啟動才生效）；`at-min` 之後沒有再驗 client 的
§VR-RATE-AUTO 是否接手降半速（那是 client 端既有的行為，不在這台模擬頭盔的驗測範圍）。host 已還原並 FREE。
