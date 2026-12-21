# VipleStream — 待辦清單

只列**還沒做完**的事。已完成的項目與歷史背景看 git log 與 `docs/`。
12-20 整份重新整理過：驗過的過程全部拿掉，只留還沒驗、還沒做的部分。行尾的 `〔L…〕` 是整理前那一版的行號，
要看當時的細節：`git show 3575b2d5:docs/TODO.md`。

每一條的寫法：**要做什麼** — 為什麼；驗：怎麼確認做好了。完成就整條刪掉，不留「已完成」。

清單：[A 進行中](#a-進行中) · [B 要寫程式](#b-要寫程式) · [C 只差驗證](#c-只差驗證程式已在) · [D 等使用者](#d-等使用者) ·
[E 缺硬體或環境](#e-缺硬體或環境) · [F 值得做、還沒排](#f-值得做還沒排)

## A. 進行中

- **2.1.76～2.1.77（上機驗證中）** — 已驗（頭盔＋host，2.1.77）：Assetto Corsa Competizione 右眼偏暗修好（§DUAL-ONCE：只畫一次的陰影圖與小張貼圖兩張卡都畫；
  兩眼亮度比 0.50～0.60 → 0.90～0.97、`consist=ok`、雙卡 66 fps），桌球 135.4、GRIP 42.0、Tiny Flock 137.9 fps 都沒退步。
  還沒驗的（都要實機）：場次開始時補送還按著的鍵與滑鼠鍵；檔案分段上傳換連線接手；Linux 主機補幀向量自動停用的記憶（「串流時不讓系統睡著」已在 CachyOS 驗過：頭盔 2D 串流 60 秒，開始時抑制、最後一次續期後 5 分鐘放掉，走 `org.freedesktop.PowerManagement`）；
  主機切顯示模式被拒時改試別的模式與音訊裝置時序（`ensure_only_display`＋虛擬螢幕＋HDMI 預設音訊）；向量格對齊（擷取與編碼尺寸不同、旋轉；Linux 軟體上傳路徑）；
  混合顯示卡筆電接外接螢幕之後 D3D11 不放棄、改解析度時的 `displayChange=1`。
- **雙卡全速第二張卡貼近一個週期時出幀節奏變亂（§VR-ARRIVAL-JITTER）** — 頭盔＋host、桌球、雙卡全速（144 Hz，週期 6.94 ms），2.1.77～2.1.84 共 40 多場。
  原因（2.1.84 的 `[VIPLE-DUAL-TIMING]` 分段時間）：時間全部花在第二張卡自己畫圖。算圖比例 100% 時「送出 → 完成」4.9～5.0 ms（第一張卡 1.5 ms），90% 是 4.0 ms；
  驅動層自己只佔 0.04 ms，沒有等待或排隊的問題。90% 省到的比像素比例多，因為遊戲在 2160 以下把陰影貼圖從 4096x2048 換成 2048x1024。
  同樣的內容每一場會落在 4.9～5.4 ms 之間；5.1 ms（週期的 73%）以下頭盔端正常（晚到 1～2%、每 10 秒補不到 25～40 張），5.2 ms 以上就變差
  （晚到 5～7%、補不到 90～150 張、`lockR` 0.5～0.7、每 10 秒重複 5～8 格）。頭盔那一端的機制：顯示格點後約 3.0～5.75 ms 是合成器佔用 GPU 的時段
  （`[VIPLE-VR-LDIAG] 60s gpu-by-phase`），主機節奏亂的時候落進去的影像從 5% 升到 13～25%，處理要 3.3 ms（平常 2.1 ms）、錯過原本趕得上的那一格。
  已排除：相位估計的做法、碼率、編碼設定、驅動層的記憶體配置與送出時機、遊戲視窗是不是前景、溫度（閒置到 36 °C 再開一樣）。
  做了（2.1.85，§VR-RSCALE-TIGHT）：自動算圖比例多一條規則，還沒掉幀、但較慢那張卡每張平均用到週期的 72% 以上連續 30 秒就降一階（下一次啟動生效），
  推算升回去會超過 72% 就不升。host 實測（2.1.85）：一場量到 5.2 ms → `down-tight 100% -> 90%`；下一場以 90% 開、每張 4.1 ms、晚到 0.8%、每 10 秒補不到 14 張、
  138.7 fps，60 秒後 `hold-no-room`（不升回去）；沒到 72% 的那一場（4.6 ms）不動。2.1.86 起半速與全速各記各的（原本半速也被帶成 90%）。
  CachyOS 主機（2.1.86）每張 2.2 ms、不會觸發，鍵與 log 正常。還沒驗：單顯卡走自己的 runtime 的場次；配戴時 90% 與 100% 看不看得出差別。
  原本每 10 秒有幾張要 14～17 ms 的現象已找到原因並處理（§VR-THERMAL-POLL，2.1.90）：主機每秒用 NVML 讀第二張卡的溫度與降頻旗標，每讀一次那張卡正在畫的那一張就多花約 10 ms。這個讀取只用來寫 log，現在預設不讀（`vr_dual_thermal_log`，打開後 10 秒讀一次）。host 實測 100 秒：超過 10 ms 的張數 18 → 1，頭盔晚到 0.7% → 0.2%。Linux 主機（CachyOS）每秒讀的時候本來就看不到這種突波（等顯示卡的最長時間 3.6～4.6 ms，關掉後 3.6～4.1 ms），所以這是 Windows 上的問題；Linux 同樣預設關。拿掉輪詢後重量三場固定比例（2.1.90）：100% 第二張卡 5.07～5.12 ms 那場晚到 3.3%、4.93～4.99 ms 那場 0.8%，90%（4.19 ms）1.3%——5.0 ms（72%）的吃緊門檻仍然成立，不調。
  沒有解釋的：同樣 100% 有幾場只要 4.3～4.5 ms（2.1.82 以前約一半，之後沒再出現），那幾場沒有留驅動層紀錄。
  還沒做：client 把落在忙碌期前緣的影像延後處理（主機端降一階之後如果還看得到再做）。
  另有偶發的主機整段停住 40～60 ms（`lateMax`，每場 0～2 次，連續重複 6～12 格），以及每 10 秒 11～17 次間隔超過 1.5 個週期（最長約 18 ms），原因未查。
  單卡全速同樣條件每 10 秒重複 0.2 格。
- **丟張恢復還可以更快（§VR-RFI）** — 參考緩衝 7 張偏緊，真實丟包下回報晚到時 `span` 常落在 5～6，再多就退回關鍵幀。評估加深（每眼 2160 在 HEVC level 5.2 的上限是 8 張，更深要升 level、先驗頭盔解碼器），
  或讓 client 更早回報（不等補包逾時）。
- **Quest 版改成移植 Frame 版** — moonlight-qt 用 Qt for Android 建給 Quest，跟 Frame 一樣、列入正式發佈；影片模式只留播放器（本機影片庫、硬解、更新檔清理都在實機驗過）。
  剩：配戴看注視點位置與接縫、影片庫雷射操作；區網影片庫實測；影像零複製。
- **Windows 更新被 Defender 誤判** — 三次都是「執行自我更新的那一版」約一小時後被判成 Bearfoos.A!ml。更新流程已改掉可疑的寫法，程式碼簽章先觀察、不買。
  剩：下一次正式更新之後用 av_probe 看會不會再被判；發佈閘門的 win-client 每跑一次都可能讓上一版再被判。

## B. 要寫程式

標「規格已寫好」的正依序實作。

### 雙顯卡 VR

- **第二張卡畫錯時要不要自動改一張卡（§DUAL-VERIFY）** — 現在只記錄並提示，這是使用者 12-18 的決定，改之前要先問。技術上還缺：原生 Vulkan 遊戲不能核對、只驗得到右眼；
  吃滿顯示卡的遊戲核對期間幀間隔約 1.7 倍（兩次後自動停）。開關是 `kDualVerifyActs`，要連 `test_vr_dualgpu_exclude.cpp` 的 ShippedSwitchStillRecordsOnly 一起改。〔L489-491〕
- **兩張卡分工很少的遊戲** — 三類：先畫進中間貼圖、最後才貼到眼睛貼圖的（Premium Bowling、Tilt Brush）；兩眼並排畫在同一張的 Unreal 遊戲（Moss 兩款，第二張卡只分擔右眼擷取與編碼）；
  傳統 render pass 帶 multiview 的原生 Vulkan 遊戲。先量：`dual-test.conf` 的 `layer_extra = VIPLE_MIRROR_MVS=2` 看 `MVS-STAT`。〔L592-595〕
- ~~**第二張卡畫錯的複核常常分不出是哪張卡（2.1.111）**~~ — 根因是「近物視差」那一關把畫面上不相干的差異都算成反證，差異面積一大就否決掉票數一面倒的幀。改成只算幾何上真的可能遮住那張票的反證，另外加一條「沒被任何東西遮到的乾淨票夠多就成立」。12-22 真頭盔注入：第二張卡少畫 15/15 幀判對、複核也 15/15；第一張卡資料過期 15/15 判對；沒注入是 same。三款正常遊戲（ACC、Dance Dash、GRIP）改前改後結論相同，沒有新增誤判。log 多了 `clean=`、`orphans=`、`next: retry in Ns`。
  2.1.74 已把「複核分不出來」改成最多再複核兩次（以前一次就停）。剩下的是裁判本身：複核那幾輪整體亮度倍率 0.86～1.05 落在「當成曝光還沒對齊」的範圍內就不判。
  要改成第一輪已經判定之後的複核不走亮度對齊那條路，或把少畫造成的亮度差跟曝光差分開；改之前先用正常場次確認不會多出誤判。
- **原生 Android client 沒有「中途改一張卡」的提示（notice 6）** — Quest 版已有顯示；原生 Android 目前仍沒有任何 notice 的顯示管道（狀態碼 23／24／25 已補）。

### 主機（Sunshine）

- **Steam Controller 的震動沒有轉送** — 震動走 output report（0x80～0x89），主機的虛擬裝置沒有宣告這些編號，也沒有往 client 的路徑（讀程式碼得到，要先用實機確認 Steam 的震動測試確實沒感覺）。
  要改驅動描述符（驅動升版、重簽）、server 轉送、能力位元與 client 寫入。同一次一起做：驅動收到 feature 回應時不比對是不是目前這個請求的，逾時也會把上一個請求的回應交給 Steam。
- **Linux 平面串流沒有在編碼期間提前取向量** — 走 FFmpeg 編碼，送出與取回之間沒有空檔可以藏；根治是平面串流也改走原生 NVENC。〔L410-411〕
- ~~**Windows 主機協力補幀的向量運算加速（2.1.109）**~~ — 把 Linux 那三項加速（跳過重複候選、區塊加總、一次取四點）移植到 Windows 的運算著色器。離線工具用三段測試畫面比對改前改後：補出來的畫面與傳輸位元組逐位元相同；主機運算時間 NVIDIA 2.7→0.47 ms、Intel 內顯 79→9 ms。實測：Windows 主機實際遊戲畫面正常；內顯主機以前因為超過預算會自動停用協力補幀，現在 60 秒全程都有向量。
- **FFmpeg 升到修掉三個弱點的版本（Windows client 與 Linux 主機）** — 每週弱點掃描 12-21 列出 FFmpeg 的 ASF 解多工器、HLS 封裝器、D3D12VA 解 AV1 三個弱點。前兩個沒有編進任何一件產品；D3D12VA 那段在 Windows client 的 n8.1 裡，只因為不選它當解碼路徑才碰不到。Windows client 升到 8.1.4 以上、Linux 主機（固定在 n8.1.2）同樣升一版，重建預編譯檔後要驗三種編碼的解碼。四筆已先登記在基準檔。 12-22 盤點：Windows client 的三個 DLL（avcodec-62／avutil-60／swscale-9）要在 MSYS2 用 n8.1.4 重建並更新標頭；Linux 主機要換 build-deps 的預編譯包（上游新包已是 n9，需處理 NVENC 13.1 與 API 變動）或自己建 8.1.4；頭盔改 flatpak 清單的 commit。三邊都要逐一驗 H.264／HEVC／AV1 解碼與編碼，並更新 `docs/third_party/inventory.json`。
- **外部 Linux 主機一直判定主機供幀不足（SERVER_LIMITED）** — 推測是事件驅動擷取不補重複幀。交付／實取張數的統計已經有了（`[VIPLE-PORTAL-CAP]`，2.1.14 起），等那台主機更新到含它的版本後看匿名 log。〔L781-782〕
- **資料夾跨磁碟區移動、來源第一個檔就被鎖住時留下兩份（§MEDIA-XVOL，2.1.108）** — 刪來源現在會回報實際刪掉的檔案、目錄、其他項目數：一個都沒刪到＝來源原封不動，就把目的那份刪掉並回報「來源未變」；刪到任何一項就保留目的。主機與 client 兩邊同一套規則。差：在 client 介面實際搬一個第一個檔被別的程式開著的資料夾。 2.1.112 依審查補三處：刪來源途中有項目被別的程式動過（消失、被換掉）就算「不確定」、一律保留目的；移動時複製階段遇到被略過的連結就整個失敗、不刪來源；主機清掉唯讀屬性後刪不掉會還原。

### 連線（moonlight-common-c、MP-QUIC、中繼）

- **picoquic fork 分開計數純 ACK 逾時** — 現在由 client 在 prepare 前後數待確認清單（`QuicAckOnlyWatch.h`）。下次要動 fork 並重建 Android 程式庫時，改由 picoquic 直接提供；
  server 端 §Q-STICKY-ESCAPE 用同一組含純 ACK 的計數，屆時一起改。
- **MP-QUIC 場次證明的兩個缺口（SV-R020）** — 同一個 NAT 後的兩台裝置都通過驗證時，仍以 IP 區分而互相覆蓋；主機沒給憑證指紋時，證明沒有綁定 TLS。〔L284〕
- **中繼（relay）剩餘項目（§REVIEW-1213 批次 A）** — M17 在 `stream.cpp` 的真正回滾；每個 peer 的憑證 challenge 與 UDP side token（要改協定）；代理 /cancel 5 秒逾時回 500；
  經中繼啟動時不讀憑證指紋（§QUIC-PIN）；檔案分享的同磁碟 rename、計數、resolve、讀檔與 mkdir 仍用路徑操作。〔L748, L755-761〕
- **`/launch` 立刻回 UnknownNetworkError（LD-020 的另一種模式）** — 原因未定，錯誤行已加 `[VIPLE-HTTP] httpStatus／encrypted／detail`；等 log 帶回這些欄位後才能修。〔L233〕

### Qt client（Windows／Linux／頭盔）

- **半速補幀時頭盔顯示晶片被調到低時脈** — 頭盔的顯示晶片負載不到九成就降頻，補幀時在 500～903 MHz 之間跳：合成一格的時間同一場從 5 ms 變成 8～9 ms，超過 144 Hz 的一格（6.94 ms），
  慢的時候只補得到七到九成。影像接收、解碼與主機端都正常。SteamVR 的 OpenXR 不支援效能等級擴充；先評估 SteamOS 的效能等級設定（全機設定，場次結束與當掉都要能還原，flatpak 還要開權限），或把合成工作再減輕。
- **單顯卡補幀：細線斷續** — 傾印看到球網上緣與桌面中線有斷續。傾印時頭盔不走「直接使用主機向量」的路徑，要先確認正式路徑是否也有。
- **音訊佇列卡住時自救（LD-038／LD-007）** — 沒做，等新狀態的外部資料。〔L647〕
- **VR 啟動時間剩下能省的** — 點遊戲到能玩約 10 秒，主要是主機起遊戲 6.4～7 秒（Steam 步驟與遊戲自己載入，改不了）。介面與串流改成同一行程還能省約 1 秒，
  但要拿掉子行程隔離，風險高、排後面；解碼器探測跨場快取要做就只存硬解成功的結果。

### Quest（正式發佈前處理）

- **雙顯卡的一幀兩張** — 已在 2.1.65 實作，每眼一組目標，右眼不再蓋掉左眼。差：Quest 實機驗過後拿掉 Android「不提一卡一眼」的限制（§REVIEW-1213 H14）。
- **升到 OpenSSL 4 時影片模式的憑證驗證要重新設計** — `certscope.h` 的 `verifyNameOf`。〔L569〕

### Android

- ~~**下一版 release notes 寫明：舊的 Debug 版 Android app 不會原地升級，要重裝重配對**~~ — 已寫在 v2.1.27 的 release notes（中英文）；套件名稱不同。

### Linux 安裝

- **舊版留下 root 擁有的 ~/.config（2.1.108）** — 可攜安裝腳本現在會把 `~/.config` 本身與 `~/.config/sunshine` 底下 root 擁有的檔案與目錄還給使用者（只在使用者自己 sudo 替自己裝時；不跟符號連結、不出家目錄；修不了會印出手動指令）。2.1.112 依審查改成先進到目錄、核對實際路徑與擁有者，再用相對名稱由下而上修（避免檢查後被換成符號連結）。邏輯測試 96 項在 dash 通過；容器裡用真的 root 跑過：全部還給使用者、符號連結與外面的檔沒被動到。差：在實機用 sudo 跑完整安裝一次；.deb 的 postinst 沒有這段。〔L739〕

### 測試工具

- **網路回歸框架的頭盔案例改用主機端注入** — 2D 案例已改（`run_devclient.sh`、`lib/hostblock.sh`）；頭盔案例還是舊流程。Windows 主機做不出「只擋出口」，要撐大 RTT 的案例改用 Linux 主機的 tc。

## C. 只差驗證（程式已在）

無人場次就能做；驗完整條刪掉，發現問題改開成 B 的條目。VR 一律用桌球（Eleven Table Tennis），2D 用 REMNANT。

### 頭盔＋Windows 主機
- **Steam 卡在沒人回應的對話框之後自己恢復（§VR-HOLD-STALE，2.1.81）** — 主機的 Steam 帳號被別台機器佔用時，Steam 跳「要不要結束另一台的遊戲」，server 停下來回報（不代按）。
- ~~**雙顯卡場次中途畫面停住退回單顯卡（§EYE-STATE-OWNER，2.1.102）**~~ — 12-22 驗過：頭盔連 host 桌球 10 分鐘全程雙顯卡（142.9 fps、沒有 `frames_stalled`、沒有降半速）；另一場在進行中用另一個行程對 runtime 建立再銷毀 instance 兩次，runtime 兩次印 `eye_state is in use by pid=`，場次維持雙顯卡、結果 ok。剩配戴確認。
- ~~**Steam 載入著 VR runtime 檔時自我更新會中止（2.1.107）**~~ — VR 場次之後 steam.exe 會把 `vr\viple_openxr.dll` 載入到 Steam 結束為止，自我更新開頭的佔用檢查就中止。改成佔用者只有 Steam 用戶端時逐檔處理（被佔用的檔改名成 `.old-<時間>` 留在原地、放入新檔），VR 遊戲或 SteamVR 在跑時仍中止。12-22 在測試主機實測：Steam 佔用下更新成功（`vr files held by the Steam client - replaced in place (1 moved aside)`），之後雙顯卡場次正常。沒驗：回滾路徑、NSIS 安裝程式遇到同樣情況。 2.1.112 依審查再收緊：佔用者改用 Restart Manager 直接查（不再掃全部行程），Steam 用戶端要連安裝路徑都對才算；查不到或有任何其他行程就中止；回滾先把新檔讓開再移回舊檔，不完整時明講。實機：別的行程佔用 → 正確認出並中止、回滾完整、服務正常；替換函式在暫存目錄對被佔用的 DLL 實跑通過。這一輪 Steam 沒有載入我們的檔，所以「真的是 Steam 佔用」的分類只有單元測試與模擬。
- **重啟遊戲的空檔不再觸發半速（§VR-RATE-AUTO，2.1.102）** — 同一次回報：退回單顯卡重啟的空檔被頭盔當成主機跟不上而降成半速，之後兩分鐘沒升回。主機在等待畫面、擷取中斷、相容性重啟期間不接受自動降速（`ignored auto-down: <原因>`），重啟完成後自動回全速（`reset to full rate after relaunch`）。12-22 部分驗到：對局中把遊戲暫停 14 秒，頭盔印 `host is not producing frames … rate stays at div=1`，恢復後維持 144（主機沒有判定退回，所以主機端 `ignored auto-down`／`reset to full rate after relaunch` 兩行還沒走到）。 12-22 用注入（擷取停住）在真頭盔重現整個過程：雙顯卡 → 主機判定 `frames_stalled` → 同一場退回單顯卡；頭盔印「host is not producing frames … rate stays at div=1」，退回後全程 144/144、`half=0`、`downs=0`。頭盔沒有提出降速，所以主機端那兩道保險（`ignored auto-down`、`reset to full rate after relaunch`）沒有走到，只有單元測試。剩配戴確認。
- **頭盔效能資訊常駐、固定在視野中下方（§VR-HUD，2.1.102）** — 設定開著就一直顯示（資料舊了保留最後一筆並標示、系統提示短暫出現不消失、貼圖上傳失敗會持續重試），位置改成頭部鎖定、水平正中、往下約 13.5 度、距離 1.8 m。差配戴確認：位置與字的大小是否合適、是否擋到球桌。
- **自動喚醒在主機清單沒有送喚醒封包（§AUTO-WAKE，2.1.102）** — 原本只在開關由關切到開時送一次。改成每輪輪詢第一次確認離線就送一次。12-22：頭盔 log 看到離線主機第一輪輪詢就送出喚醒封包（`host offline on first poll - wake packet sent`）。差：host 真的睡著時打開頭盔的主機清單，不用點就醒（開發機 client 只在視窗有焦點時輪詢，無人測不到）。
  對話框留著的話，對方結束之後 Steam 仍然不處理新的啟動（2026-12-21 實際遇到，要重開 Steam 才恢復）。現在會記住「上一次是這樣放棄的」與當時的 Steam 行程；
  下一次啟動送出 20 秒內 Steam 完全沒反應、Steam 還是同一個行程、主機上沒有別的遊戲在跑，就把 Steam 用戶端重開一次再送啟動。只做 Windows。
  已驗（2.1.81）：正常啟動不受影響（桌球半速／全速、ACC）。還沒驗：真的卡住時的恢復（要另一台用同一個帳號開著遊戲）；重開途中從頭盔取消。
- **相位鎖定的估相位方法（§VR-LATCH-CENTER，2.1.79 起）** — v2 的相位估計改成最近 7 筆的環狀中位數（舊做法兩成影像剛錯過取用時機時停在假的平衡點），
  目標範圍 25～65%、預設 55%（同場切換 50 對 55：四場裡三場 55 晚到較少，延遲多 0～1.1 ms）。已驗（頭盔＋host，桌球）：
  雙卡半速晚到 27.2% → 10.3～13.9%、每 10 秒補不到 114 → 36～50 張；單卡全速 3.8% → 0.2～1.7%、81 → 2～23 張；
  雙卡全速新舊各四場：補不到的張數平均一樣（76 對 78），晚到新的略多（5.4% 對 2.6%），好壞場次各約一半、新舊都一樣，原因是主機出幀抖動（見 A 節 §VR-ARRIVAL-JITTER）。
  中位數之後再平滑試過、沒有比較好，沒有採用。CachyOS 主機（2.1.83，桌球雙卡）：半速晚到 11.7%、每 10 秒補不到 31 張、補幀補上 98.3%；全速晚到 3.8%。還沒驗：配戴感受。

- **Windows 雙顯卡時遊戲裡的影片不見（§VR-DXVK-SHARE）** — 自建 DXVK 2.1.69 起隨主機出貨；Pixel Dungeon VR 的影片兩眼都看得到了。差：PowerBeatsVR 進到有影片的畫面；CarX 的影片（要使用者自己開）。
  兩款都正常後，把它們的自動分眼從「只有 Linux」改成兩個平台。〔L514, L573-575〕
- **雙顯卡場次中途離開再接回（§DUAL-RULES）** — Linux 主機 `/resume` 要沿用原本的決定（`decision dual … code=0`）。開不起第二張卡時改一張重開、舊的過熱與速度紀錄不算數，都已驗。〔L475-482〕
- **執行中核對第二張卡有沒有畫錯（§DUAL-VERIFY）** — 第一張卡短暫也畫右眼來比對，目前只記 log。差：各款遊戲多收資料，確認沒有誤判（核對結果要是 `same`／`converged`），再調 `viple_layer_verify.h` 的門檻；白名單跑過的都沒有誤判（2.1.79～2.1.81 再看 Dance Dash、Sword Trip、Toy Trains、All-In-One Sports VR，都是 `same`）。〔L489-503〕
- **雙顯卡半速補幀：頭盔過載時自動暫停與恢復（§VR-SYNTH-DUAL）** — 補不出來時應自動暫停補幀、負載降下來再恢復，並顯示在頭盔狀態面板。差：讓真頭盔真的過載一次，看有沒有暫停與恢復。〔L372-376〕
- **單顯卡 VR 預設用 AV1（§VR-AV1-DEFAULT）** — 差兩種退回：2.0.417 的舊頭盔 client 應照舊用 HEVC；AV1 臨時不能用時應退 HEVC 而不是回 400。看 log 的 `av1 mode=auto` 與 `codec=`。（10-bit 走 HEVC Main10 那條在頭盔上驗不到：它的解碼器只輸出 8-bit，會改用 8-bit 並在 log 說明。）〔L504-508〕
- **一卡一眼開擷取失敗時重試** — 重試成功、重試用完放棄都已驗（12-22 真頭盔＋2.1.107 再跑一次重試成功）；畫面尺寸一直變的場次也沒有卡住（最長一幀 14 ms）。差：重試中途收場要能打斷、socket 重試。〔L806-809〕
- **runtime 單卡路徑的擷取環重建上限（§VR-XR-RING）** — 驗：開一款動態解析度的 VR 遊戲，log 裡重建次數有上限（前 2 次立即，之後每 10 秒最多一次）、沒有連續黑畫面。〔L825-826〕
- **遊戲離開 VR 後卡住的通知（§VR-GAME-STUCK-NOTIFY）** — 主機強制關掉卡住的遊戲時，client 要顯示「遊戲沒有正常關閉，已幫你關掉」。差：Steam Frame 頭盔上實際顯示；桌球從選單正常離開時不可觸發（只驗過強制結束）。〔L730-732〕
- **兩條連線同時短暫不通不結束整場（§CTRL-SENDFAIL-GRACE）** — 從主機端丟包碰不到，要讓 client 真的送不出去。驗：頭盔換頻道或熱點搶無線電時，看 client log 的 `transient outage grace`。〔L810-814〕
- **控制連線斷掉時震動改走影像連線** — 要真頭盔，或加一個注入震動的開關。〔L854〕
- **頭盔熱點頻道固定（§VR-HOTSPOT-CH-STABLE-1214）** — 頭盔腳本改寫穩定的熱點頻道；頭盔版本建好後，看熱點頻道在 Windows 與 Linux 主機上的行為。〔L682-683〕
- **主機過載時的擷取健康判斷（§VR-RUNTIME-HEALTH）** — Windows 主機的 SteamVR 路徑會記錄擷取過載；一般場次 5 分鐘沒有誤觸。差：真的過載時有沒有觸發。〔L377〕
- **影片自動調整畫質（§MEDIA-QUALITY／§MEDIA-XCODE）** — 連線不夠快時改播主機轉檔的串流。頭盔接 Windows 與 Linux 主機都實際換過（1080p 與 4K60）：換來源、跳轉、暫停、換回原檔都正常，兩個硬體解碼器能同時開。
  差：轉檔播到片尾（修正見 B 節 §MEDIA-CHUNK-EOF）；暫停很久、緩衝存滿之後 120 秒斷線再由 client 重開。
- **client 審查修正：頭盔（§REVIEW-1215）** — 正常場次沒有出現 `[VIPLE-XR-WATCHDOG]`（106 場）。差：更新率還原標記讀到一半出錯不誤刪、影片模式換畫質途中結束時的續播位置。〔L617〕
- **VR 介面看不到時停止重畫（§VR-SHELL-VIS）** — 介面在視野外或系統不要畫持續 1 秒就停，看得到立刻恢復並補最新一張。驗：真頭盔開 VR 介面（PCVR 場次不經過這個介面，模擬也看不到），看 `[VIPLE-SHELL-VIS]`。〔L414-419〕
- **VR 虛擬鍵盤的 Caps 與數字頁** — 頭盔上實際按一次。「連線太慢」對話框（取消、變快後自動開始）與只上傳變動的部分都已驗。〔L846〕
- **頭盔桌面串流與影片模式** — 驗：桌面串流「自動」解析度；用主機名稱連線時會用 VPN 位址；影片模式播主機分享的檔，指到別台主機時不送憑證。〔L848〕
- **頭盔 log 上傳** — 驗：指向本機的假收件端上傳一次，測完關回去。〔L849〕
- **頭盔安裝程式只動自己建的 Steam 捷徑（§SHORTCUT-OWN）** — 驗：頭盔上另放一個指向同一啟動器的捷徑，更新一次，那個捷徑不可改變。〔L830-831〕
- **雙顯卡的其他幾項** — §VR-DUAL-MV：主機向量與頭盔自己估的畫質比對（含分塊、左右眼交界），和 `vr_fruc_srv = disabled` 同場對照編碼時間；§VR-RT-PACE：GRIP 在 host 重驗過（2.1.90，43 fps、`consist=ok`）：遊戲每 23.0 ms 交一張（3.3 個週期，CPU 的上限，第二張卡只要 4.9 ms），88% 的張數不在格線上，節奏本身穩定（p95 25 ms）。要不要把跟不上的遊戲壓到整數分頻（48 或 36 fps）讓每張都落在格線上，是取捨（少幾張換延遲固定），沒做、也還沒有配戴比較；§VR-RSCALE-TIGHT 的單顯卡 Linux 場次已驗（CachyOS，算圖佔週期 65%，沒有誤降）；§DUAL-QUAD：一款 Vulkan 遊戲。看 `[VIPLE-XR-QUAD]` 的 `other layers` 統計，再決定要不要畫圓柱／天空盒這幾種平面層。
- **client 正常結束時告訴主機（§CTRL-BYE，2.1.91）** — client 主動停止串流時 ENet 斷線帶一個識別值，主機看到就立刻收場，不再走保留場次的幾條路。頭盔與 Linux client 連 Windows 與 Linux 主機都驗過（12-21，結束的同一毫秒主機印出 `[VIPLE-CTRL-BYE] client ended the session`）。還沒驗：舊 client 連新主機、新 client 連舊主機照舊；QUIC 控制通道那條路這一版沒做。 2.1.98 加第二條路：ENet 已斷或被 QUIC 繞過時，改從 QUIC 控制備援或多連線送同一個通知（主機 log 結尾 `(via quic|multilink)`）；只有單元測試，實機要在 ENet 斷掉的瞬間結束才走得到，還沒觸發過。
- **擷取影像開場先建好（§DUAL-RING-EARLY）與留給驅動層的顯示記憶體（§DUAL-VRAM-RESERVE）** — 2.1.74：server 把每眼尺寸附在驅動層設定，驅動層在兩張卡還空著時把擷取影像先建好，
  第一幀直接拿來用；換尺寸時新的建成才放舊的。已驗（頭盔＋host）：桌球、Tiny Flock（同一個行程多個裝置，沒用到的會放掉）、Assetto Corsa Competizione（以前開場約 30 秒改回一張卡，現在整場兩張卡）、
  Dance Dash（135.1 fps）、Sword Trip（129.2 fps）、Toy Trains（132.8 fps）
  都有 `capture images made ahead` 與「先建好的：左眼用上、右眼用上」。還沒驗：遊戲用的尺寸跟 server 給的不同時退回縮放（`using the … ones made ahead and scaling`）、
  換尺寸時新的配不到沿用舊的（All-In-One Sports VR 2.1.81 跑 150 秒雙卡正常、135.8 fps，但那一場沒有換尺寸，要進到比賽場景再看）、Linux 主機。Pascal 世代的卡當第二張卡、第二張卡有開 ReBAR 的溢出見 E 節。
- **VR 遊戲卡在主機桌面時提示（§VR-GAME-NOT-IN-VR）** — 已驗（2.1.73，PixARK 走 SteamVR 路徑、200 秒內沒進 VR）：server 在 90 與 151 秒各送一次、頭盔兩次都顯示提示。
  還沒驗：第三次（約 210 秒）之後不再提示；照提示結束串流後遊戲約 10 秒內關掉；主機開著 SteamVR Home 時照樣提示；VR 中結束後 5 秒內重開同一款，之後停在桌面仍會提示。
  PixARK 這一場為什麼沒進 VR 還沒看（以前是先顯示標題畫面再進）；Rise of the Tomb Raider 同樣設定下 55 秒就進了 VR、沒有提示，符合預期。
- **Steam 更新遊戲時繼續等（§VR-STEAM-BUSY）** — 驗：挑一款有待更新的遊戲從頭盔開，超過 180 秒不放棄、頭盔顯示「Steam 正在更新這款遊戲」（上限 20 分鐘）。
- **場次結束後才開起來的遊戲：Windows（§VR-LAUNCH-LEFTOVER）** — 驗：SteamVR 沒開時開一款要更新或要處理著色器的遊戲，準備途中結束；遊戲起來後被關掉，log 依序有
  `leftover launch: … watching for up to 20 min`、`started after the session ended - stopped it`、`quit the SteamVR it started`；等待期間開新場次時 SteamVR 不被關（`quit-settle … aborted`）。
- **主機自己加黑邊時協力補幀的向量對不齊（§FLAT-MV-LAYOUT，2.1.77）** — 主機端已補零格並轉正，client 不用改。差：主機螢幕與串流的長寬比不同（或螢幕有旋轉）時，log 有 `vector layout: …`，補幀畫面的上下（或左右）邊緣不會扯開。

### 頭盔＋CachyOS 主機

- **審查修正批次 B 的 Linux 部分（§REVIEW-1213 M9／M23／M24／H13／H15／H16）** — 只有容器建置與單元測試。雙顯卡與開場即結束已驗（12-21：開場 4 秒結束，主機在啟動階段收乾淨、下一場正常）。剩：虛擬手把。〔L762-766〕
- **有反作弊的遊戲在 Linux 上「自動」要用一張卡（§AUTO-ALL）** — 沒有反作弊的清單外遊戲已驗會選兩張。
- **雙顯卡的平面層（§DUAL-QUAD）** — Linux 主機跑一款有遊戲內選單面板的遊戲，兩眼都要看得到。
- **場次結束後才開起來的遊戲、閒置的 SteamVR：Linux（§VR-LAUNCH-LEFTOVER／§VR-GUARD-IDLE-STEAMVR）** — 驗：①在 Steam 處理著色器快取時結束場次，遊戲起來後被關掉（`stopped it`）、下一場正常；
  ②先關掉 Steam 再從頭盔開（Steam 被這次啟動帶起來）也要登記監看，不可印 `Steam was restarted during the session`；③跳授權的遊戲在主機按接受、頭盔接回、遊戲接上前結束，也要登記；
  ④收場途中另一台裝置開同一款，舊場次印 `the same title was launched again … not watching`，新的遊戲不被關；⑤桌面開著 SteamVR、沒接頭盔時開場，約 3 秒後 `closed it` 並正常開始；
  別的頭盔真的在用（行程名 `vrcompositor.re`）時立刻回報、SteamVR 不被關。
- **影片模式三項** — ①換成主機轉檔的畫質後播到片尾（§MEDIA-CHUNK-EOF）：先跳到離片尾不到 2 分鐘再換畫質，主機 log `reason=done` 之後頭盔一路播到片尾，沒有 `the transcoded stream … back to the original`；
  ②離開播放器後主機不會一度顯示離線（輪詢剛恢復時給寬限）；③最後一包損壞的影片照樣判定播完。

### 外網或 VPN

- **外網 VR 碼率爬回來（§VR-ABR-WAN-CLIMB）** — 頭盔經 VPN 跑桌球、雙卡 144 Hz 5 分鐘以上，主機 log 要有 `ramp reason=hitch-try`、`hitch try passed`，碼率回到線路容量附近。〔L554〕
- **影片播放器緩衝與說明（§VR-PLAYER-BUF）** — 連線比影片慢時存夠再播，音軌缺口補靜音。頭盔經外網播 12 Mbps 以上的片（含 180°／360°），看畫面下緣的說明、跳轉照舊快、音軌有缺口的檔影音一致。〔L555〕
- **外網走 Tailscale 中繼時自動打洞回直連（§TS-ALWAYS）** — 沒有串流、只開著主機清單或看影片時掉到中繼，看會不會自己回到直連。打不通的線路本來就只能走中繼。〔L579〕

### Windows client（開發機）

- **主機協力補幀三倍（§FRUC-SRV-3X，2.1.102）** — 設定頁「補幀倍率」選三倍：主機送 1/3 幀率、每張真實畫面補兩張（1/3、2/3；低延遲模式往後 1/3、2/3），設定幀率低於 90 自動兩倍；補幀運算跟不上時降兩倍再升回。Vulkan 與 D3D11 兩條路徑都有；D3D11 退回一般補幀時會請主機改送 1/2。開發機連 CachyOS 驗過協商、每張補兩張與耗時。12-22 補驗：D3D11 退回一般補幀時主機幀率改回 1/2（`FPS change request sent: 60 fps`，之後實收 59.9）；Linux client 協力被主機停用時由一般補幀三倍接手。差：有遊戲畫面的主機上看順暢度與邊緣瑕疵、降級與升回實際觸發、舊主機（不支援改幀率）的行為。 12-22 用 2.1.107 連 Windows 主機跑實際遊戲畫面（Remnant II 選單）：D3D11 與 Vulkan 三倍都是主機 40 fps、每張補兩張、向量 400/400，兩倍對照 60 fps；主機判定供幀正常。
- **硬體解碼器卡住時乾淨結束（§DEC-ABANDON-EXIT，2.1.106）** — 外部使用者（AMD 內顯、D3D11VA、AV1 4K）結束串流時解碼執行緒 3 秒沒停，程式放棄它之後沒有下文，下次啟動被當成異常結束（同一台 5 次裡至少 2 次）。原因推定是放棄後仍 `delete` 節拍器，等繪製執行緒時死鎖。改成放棄時節拍器限時停止、停不了就留著不刪；行程結束時若有被放棄的執行緒，先標記正常結束再直接結束行程。正常結束的流程回歸過（D3D11／Vulkan／不補幀四場）。**卡住的情況無法重現，沒驗**；等那台更新後看匿名 log 還有沒有 `previous exit was unclean` 接在 `decoder thread did not stop` 後面，以及新的 `exiting with an abandoned decoder thread`。
- **主機協力補幀三倍：Android（§FRUC-SRV-3X，2.1.104）** — 設定頁「三倍補幀」開關、要求 1/3 幀率、每張補兩張排三次呈現、跟不上降兩倍、退回一般補幀時請主機改回 1/2。Pixel 5 連 Windows 主機實跑（2.1.105，90 Hz）：`(FRUC 3x)`、主機 30 fps、`ratio=3x interp_used=300/300`、運算約 5 ms；兩倍對照正常。差：降級與升回實際觸發、退回一般補幀時主機幀率改回 1/2、120／144 Hz 的平板。
- **Android 補幀呈現節拍（§FRUC-PACE，2.1.105）** — 使用者在平板開主機協力補幀覺得有一點頓、效能視窗仍是 120。呈現時間原本直接用解碼輸出到達的時刻，到達抖動超過一格就晚一格上螢幕。改成跟著平滑的節拍時鐘走，常晚到才自動加最多一格緩衝；每 10 秒印 `[VIPLE-FRUC-PACE]`（到達間隔、晚到、被迫延後的張數）。效能視窗的補幀那一行改成「主機協力／一般」＋繪圖方式；補幀品質的說明註明主機協力時只在退回一般補幀才用到。Pixel 5 實跑：`late=0`、`slip` 每 10 秒 5～14 張、`margin_ms=0`。差：在使用者的平板（120 Hz、解碼 p95 約 15 ms）上看 `late`／`margin_ms` 與體感。
- **結束串流後馬上再點同一個 app 會失敗，Qt client 直連（LD-020，§RESUME-STALE）** — 主機回「沒有執行中的 app」時，client 會自動改送一次 `/launch`；這條分支還沒在實機觸發過。驗：開發機 client 從介面（不是命令列）結束串流，3 秒內再點同一個 app，log 應有 `[VIPLE-RESUME] … retrying as /launch` 且正常開場。〔L231-239〕
- **主機協力補幀：串流中改幀率（§FRUC-SRV-FPS）** — 主機算動態向量的估計器要跟著新幀率走。驗：平面串流開主機協力補幀、中途改幀率，sunshine.log 要有 `server frame rate changed`。〔L404-413〕
- **主機協力補幀因「收幀偏慢」停用後會重試（§REVIEW-1215）** — 以前停用就永遠不再試，現在隔 60／180／300 秒重試。讓 client 收幀變慢，看停用後有沒有恢復。〔L620〕
- **主機影像自己停住時會不會誤退回 UDP（§Q-STALL-FALLBACK）** — 用 MP-QUIC 串流時，主機影像停 6 秒以上（換解析度、編碼器重建）會被當成線路停住。驗：MP-QUIC 場次中讓主機換解析度，看實際會不會退回 UDP。〔L465-467〕
- **編碼器重建時沿用上一張畫面（§ENC-REBUILD-CARRY）** — Intel 內顯主機丟包後反覆全黑的修正，外網實測 17 分鐘正常。差桌面改幀率（0x5504）觸發重建的那條路。AMD 主機見 E 節。〔L598-601〕
- **補幀渲染器修正（R059／R064／R067）** — 差實機：低延遲模式畫面不倒退、有黑邊時向量對齊影片區域、NVIDIA 光流失敗不卡死、swapchain 失效自動重建（`[VIPLE-VKFRUC-SWAPCHAIN]`）。〔L560〕
- **2D 補幀幀與真實幀放大一致** — 驗：開發機對 Windows 主機開補幀並放大，比兩種幀的畫面。〔L859〕
- **MP-QUIC 由失敗紀錄重建替代路徑（§Q-RECOVER-DEADIF）** — 同一張網卡往兩個替代位址的路徑輪流斷線時，不應再漏掉其中一條。差：一場讓替代路徑反覆斷線的多網卡場次。〔L463〕
- **client 審查修正：QUIC 輸入** — 跑一場用 QUIC 送輸入的場次，主機 `[VIPLE-INPUT-*]` 不可遺失或亂序。〔L621〕
- **12-14 獨立審查修正（§REVIEW-1214）** — 改幀率時編碼器建不起來要退回上一個幀率、TCP／TLS 半開時中繼不可卡死。差：改幀率退回路徑（FPS-FALLBACK）、非 pcvr 的 VR 場次、relay 執行緒自己卡在 send、TLS 半開，都沒跑過；Linux 建置。〔L712-714〕
- **經中繼串流（§RELAY-PLAN）** — 只在開發機的本機迴路驗過。差：對 Windows 主機跑一場；經外網 WebSocket（Cloudflare）加動態畫面、高碼率看丟幀。〔L733-736〕
- **2D 游標與鍵盤** — 驗：游標的 I 形、在螢幕邊緣、HDR 下的樣子；頭盔鍵盤中英切換。〔L860〕
- ~~**等待中 client 就退出**~~ — Linux 主機 12-21、Windows 主機 12-22 都驗過（開場 3 秒強制結束 client，主機 6 秒內判定斷線、之後 quit 正常、可再開）。
- **介面翻譯補齊** — Android 的日、韓、德設定頁已在實機看過；兩輪稽核的譯文 2.1.72 已併入。差：Qt 其他語系的 VR 卡住提示與 `vr_launch_*` 對話框。〔L715-716〕
- **拿掉 DirectML 補幀（§NO-DML）** — 設定頁已看過。差：用選 Vulkan 的舊設定啟動，看 `[VIPLE-FRUC-MIGRATE]` 轉成 Generic；主機協力那場 24 秒因 `client_render_slow` 退回 Generic，要跟舊版對照是否既有。〔L717-720〕
- **檔案管理跨磁碟區搬移（§MEDIA-XVOL、審查 R047）** — 程式路徑與 Linux 主機端已驗。差：在 client 介面實際操作——大檔移動途中取消、含唯讀檔的資料夾、正被播放器開著的影片；`.lnk` 捷徑當一般檔複製；資料夾裡有符號連結或 junction 時事先拒絕並說出是哪一個；Linux client 的 `renameat2` 分支；Windows 主機在兩個磁碟機的分享資料夾之間移動與取消。〔L296, L464, L872-885〕
- **client 審查修正：封面與 log 上傳** — 封面抓取（改成先寫暫存檔再改名）、縮圖快取、log 上傳的收尾，要在沒有快取的主機上看一次。〔L622〕
- **輸入停頓看門狗減少誤報（LD-040）** — 開發機 client 兩場共 6500 個樣本 `[VIPLE-INPUT-WAKE] late=0`（12-21）。剩：從下一批匿名 log 判斷 SDL 有沒有真的漏叫。〔L646〕
- **音訊狀態回報與自動重建（LD-038／LD-007）** — 頭盔已驗，差 Windows 或 Linux client：QUIC 上 `[VIPLE-AUDIO-HB] class=` 的 `lost` 分類、靜音時 `[VIPLE-AUDIO-RX]` 不再警告、已發佈的 2.1.1 client 連新主機、Linux 主機重啟音訊服務後能恢復。〔L647〕
- **匿名 log 兩批修正（12-12～13）** — 一般串流正常，逐項的觸發條件沒製造過。驗：串流中拔掉或停用音訊裝置，看重開有退避；用內顯主機開補幀，看選到的 GPU。〔L801-803〕
- **MP-QUIC 真的丟包時仍會換路（§Q-LOSS-ACKONLY）** — 純 ACK 不再算遺失之後，兩條路徑都在時，對載影像的那條注入約 80% 丟包仍會換路，並記下秒數（模擬約 4～5 秒）。
- **螢幕接到另一張顯示卡時改用較慢的畫法（§DXGI-ADAPTER-FALLBACK，2.1.77）** — 已改成自己查螢幕接在哪張卡，查不到就逐張卡試，不再整個放棄 Direct3D 11；接拔螢幕造成的輸入停頓也會標 `displayChange=1`。差：混合顯示卡筆電接上外接螢幕後仍用 D3D11，log 有 `[VIPLE-D3D11] display adapter`；改解析度時輸入停頓的 log 有 `displayChange=1`。

### Linux client 或主機

- **Linux 平面補幀記住「這張卡撐不住」（§FRUC-SRV-HOPELESS，2.1.76）** — 驗：撐不住的顯示卡當 Linux 主機，第二場 log 有 `earlier session on this host`、直接從停用開始。手上的 Linux 主機都撐得住，要外部回報或弱的內顯。
- ~~**Linux 主機協力補幀：畫面大範圍有動時的耗時（§FLAT-MV-DEDUP／BOX／GATHER）**~~ — 12-22 在 Linux 桌機開大視窗的動態畫面量過：`zero_cells` 82%、`after_encode_ms` 0.18、`pack_ms` 0.18、`gpu_ms` 0.6，client 每 10 秒 601 張都用到向量。
- **client 審查修正：Linux（§REVIEW-1215）** — Linux 實機跑 `vkfruc.cpp` 渲染器（初始化檢查、overlay 重新配置失敗、submit 失敗補記 device lost）、DRM 直接輸出與 VAAPI。〔L616〕
- **審查修正批次 E 的 Linux 繪圖路徑（§REVIEW-1213）** — 差：Linux client plvk 場次（看第一幀會不會自鎖）、DRM 直出、VAAPI／軟體解碼時第二張 acquire 失敗要能重建（H20）。另：主機協力補幀的預設碼率沒實機比對數字。〔L768-772〕
- **伺服器審查修正：Linux 主機（§REVIEW-1215）** — 還沒驗：portal 擷取缺 `size`、Vulkan 編碼選卡與 descriptor 環、PulseAudio 改 threaded mainloop、托盤選檔、螢幕喚醒逾時。〔L630〕
- **Web UI 首次設定帳密只收主機本機（H1）** — Windows 已驗，差 Linux：走區網位址應回 403、走 loopback 可設定。〔L635〕
- **Linux 套件安裝腳本降權（§REVIEW-1213 L-ROOT／L-BUILD）** — 容器內已驗。差：真機上用 sudo／pkexec 走一次主機自我更新、RPM 安裝。〔L737-739〕
- **Linux 主機誤關連線的修正（§PW-FD-INIT）** — KWin 虛擬螢幕擷取時重啟後第二場起連不上的問題，已在 CachyOS 修好。差：Linux client 帶 `--quic`、真正的 resume（中斷後接回同一場）。〔L741-743〕
- **Linux 可攜安裝** — 驗：sudo 安裝後的檔案擁有者、換版失敗後可重試；在指定發行版以外的容器各跑安裝、啟動、移除。〔L905〕
- **Linux 桌機當 client／主機** — 驗：按住左鍵時斷線、KMS 擷取的游標位置、螢幕清單是否空白。〔L906〕
- **AppImage 與 Linux 畫面** — 驗：隔離的 HOME 裡按一次更新；中文 overlay 不是方框；放大器的 libplacebo 路徑。〔L907〕
- **Linux 其他** — 驗：主機被別台佔用時桌面模式的接管對話框；client 與主機 log 上傳各一份；2D 補包協商。〔L908〕
- **Linux 擷取連續匯入失敗時自己重建（§CAP-HEAL）** — 單元測試與正常場次都沒問題，真的失敗還沒遇過。驗：內顯接螢幕＋NVENC 的主機，8-bit 場次在 `step=cpu-copy` 之後有畫面，10-bit 場次重建 2 次後停止。
- **平面向量選卡提示跟著場次走（§FLAT-MV-HINT-SESSION）** — 同一場中途有別的 client `/launch`，再改幀率或碼率，不出現 `Vulkan compute device moves to`。
- **RIFE／NCNN 補幀移除之後（§NO-RIFE，2.1.94～95）** — 一般補幀的 shader 改成預先編好的 SPIR-V。NVIDIA 的 Windows 與 Linux client 都驗過（12-21：管線全部建立、兩倍與三倍、主機協力、舊的 `--fruc-backend ncnn` 照樣開得了）。
  還沒驗：AMD、Intel 顯示卡的 client（沒有光流，走區塊比對）畫面與移除前相同；這類顯示卡現在固定用最輕的一階運動估計（移除前常態是 RIFE），有機器時比較畫面再決定要不要提高；
  舊設定檔選過 RIFE 的（設定值 3）升級後落到主機協力（只有單元測試）。
- **Windows 的 Vulkan 渲染器做主機協力補幀（§FRUC-SRV-VK-WIN，2.1.95）** — 原本選 Vulkan＋主機協力時那一場會被改走 D3D11。開發機 RTX 3060 驗過（向量 300/300 都用上、補幀 0.24 ms）。
  還沒驗：AMD、Intel 的 Windows client；主機算不動而退回一般補幀再恢復的那條路在 Windows 的 Vulkan 上沒跑到（Linux 有）。
- **軟體編碼 HEVC／AV1 的主機改碼率（§ABR-REBUILD）** — 手邊沒有 AMD 主機（見 E 節），可先用軟體編碼驗同一條路：CachyOS 主機設 `encoder = software`、HEVC，串流中讓碼率上下調，
  log 要有 `needs an encoder rebuild`、`rebuilding the encoder at …`，畫面不變黑；設了 `max_bitrate` 時重建的碼率不超過上限、目標高過上限時不重建。驗完把主機設定改回來。

### Android

- ~~**編碼選「自動」時不該有說明（§CODEC-LOG）**~~ — 12-22 在 Pixel 5 用命令列（沒指定編碼）跑一場，選到 HEVC，`[VIPLE-CODEC]` 一行都沒有。
- **審查修正批次 C 的 Android 部分（§REVIEW-1213）** — Pixel 5 用 MP-QUIC 串流 17 分鐘正常，但整場沒有丟包。差：有丟包、要靠 FEC 補的一場。〔L773-776〕
- **頭盔子行程的錯誤訊息** — 頭盔上讓子行程失敗，看錯誤訊息有沒有顯示。〔L778-782〕
- **Android 補幀起不來改要全幀（§FRUC-FULLFPS-ANDROID／§FPS-CHANGE）的其餘路徑** — 差：VR 半速、Linux 建置、PyroWave 的補救（眼鏡與 Quest 見 E 節）；Qt 被動補幀改幀率時會重建編碼器，要看 Linux 的 v4l2m2m 換參數集會不會出事。〔L721-723〕
- **外接觸控板頁殘留的長寬比（§ASPECT-1610）** — Android client 用過外接觸控板頁後會留下長寬比設定，已改成勾「延展」時清掉，實機沒驗。驗：Android 裝置先開過外接觸控板頁，再勾延展串流，畫面應填滿螢幕，並看 log 的 `[VIPLE-ASPECT]`。〔L195-199〕
- **MP-QUIC 場次證明：舊 client 連新主機（§Q-SESSION-TOKEN）** — 主機會驗證 QUIC 連線屬於哪一場串流，新版兩端已驗過；舊 client 應照舊能連，只在 log 標記。差：拿不支援場次證明的舊 client 開 MP-QUIC 連新主機，主機 log 要出現 `unverified`，串流正常。〔L280-287〕
- **Android 檔案傳輸** — 驗：模擬器收送小檔與 200 MB，主機開 debug log，看以前的 SSL 錯誤會不會重現。〔L898〕
- **Android 有聲音時斷線恢復** — 驗：模擬器連做 10 次，debug 版不可中止。〔L899〕
- **Android 配對與權限** — 驗：全新裝置 PIN 配對；未配對、一般、管理員三種憑證呼叫 `/steamswitch` 的回應碼。〔L900〕
- **Android 問題回報與其他** — 驗：回報的冷卻、被擋時保留輸入（不要真的上傳）；滑鼠累計封包有計數；冷啟動與捷徑寫入次數。〔L901〕
- **結束後馬上再開場（§RELEASE-GATE）** — Pixel 5 已驗。差：別台裝置在跑時仍開選單、等待時按返回、主機延後處理 `/cancel` 超過 30 秒、Quest、Qt 結束後馬上再開。
- **狀態面板與訊息的譯文** — 「補幀暫停」的譯文寬度用 `xr-status-preview` 看 30 語系放不放得下；2.1.65 改成字串資源的 56 句在實機看一次（Android 12 以下 app 內選的語系跟系統不同時，部分訊息可能是系統語系）。
- **設定頁兩處翻譯** — 2.1.72 起外觀的「Bold editorial design」改成字串資源、越南文混英文的那一句已改；兩輪譯文稽核（335 句重翻、128 句修正）也在這一版。驗：實機切越南文與另一個語系看設定頁。

### 主機其他

- **主機端修正（R022／R086／SV-R078）** — 一般場次沒有誤報，但修正的三條路都還沒實際走到：控制訊息被重放時要擋下（要注入重放，看 `[VIPLE-CTRL-REPLAY]`）；VR 單一路徑送出卡住會有期限（`[VIPLE-BCAST-STALL] … vr … frame(s) cut`）；按著鍵時斷線再重連，主機要放開那個鍵（`[VIPLE-INPUT] control reconnect: released`）。〔L561-563〕
- **第二意見審查的修正（§REVIEW-1215 SV）** — 還沒驗：Linux 實機的 KMS／portal 擷取與 EGL 設定檢查；媒體庫刪除／搬移遇到 Windows junction 時不會把目標內容刪掉（沒實際操作過）；絕對座標滑鼠快速連點左鍵後右鍵長按仍有效；檔案上傳收尾寫入失敗要回報錯誤。〔L602-607〕
- **伺服器審查修正：其他** — 還沒驗：只走 QUIC 的場次控制串流合併；檔案傳輸雙向與超過 30 秒才收完的上傳；PrintScreen 鍵；熱點同名設定檔對不上時沿用；nvprefs 的 0 byte／解析失敗改名 `.bad`，以及未提權執行後再以服務執行；雙卡 layer 的 route A／B 與 `vkGetFenceStatus` 鎖；頭盔場次的 HOLD 重連與定位呼叫的時間基準。〔L630〕
- **啟動途中被要求停止要快點結束（LD-005，§STARTUP-STOP，2.1.98）** — 啟動每個耗時步驟前後檢查停止要求，探測編碼器途中也會提早跳出、不寫快取。Windows 主機實測探測途中停服務約 1 秒結束（原本 5.6 秒），下次啟動沒有當成異常。差：Linux 主機的 systemd stop、換主控台工作階段與自我更新這兩種情況（應判 `kind=stop-requested … upload=no`）、UPnP 探索進行中才被要求停止（最多再等 2 秒）。
- **停播之後主機要能恢復睡眠（§MEDIA-AWAKE）** — 播放中不睡已驗（Windows 主機）。差：停播 10 分鐘後防睡要求有放掉。〔L578〕
- **中繼伺服器識別碼競態修正（U092#4）** — 還沒在設了 `relay_url` 的主機上看過。驗：部署後看主機 log 的 `[RELAY] Server UUID`。〔L729〕
- **主機自我更新的提權強化** — 驗：`update_e2e.sh pre` 通過；單獨執行時不按 UAC 會在換檔前取消；服務裝在含空白的路徑，更新後仍是 Running。〔L827-829〕
- **主機網頁介面** — 驗：新開關能存、詢問卡、手動上傳連按兩次不卡、疑難排解頁、問題回報的彈出視窗被擋時有提示、常駐圖示的回報選單。〔L867〕
- **要求的解析度套不上主機顯示器（LD-012）** — 四個缺口都已補上：模式表對齊、失敗後重試、裝置未啟用先開拓撲、改試別的模式最多等 10 秒。差：失敗時看 `[VIPLE-RES] dd mode apply failed …`，不再原樣送出或直接失敗。
- **檔案上傳的收尾（§XFER-CHUNK）** — 服務正常結束時會主動收掉進行中的上傳，client 網路斷掉後舊連線也不再佔住約 300 秒，並可由新連線接手分段上傳。差：服務結束時上傳被收掉、client 斷線後換連線接手一次分段上傳。
- **控制連線與傳輸的已知缺口（2.1.76）** — 三個都已做：relay 的 UDP 隧道送出有期限、主機送檔給 client 改用使用者身分讀檔、加密控制訊息解不開一則不再收掉整場。差：分別確認這三種情況都照新行為走、不再卡住或收掉整場。

### 順手看到再驗（影響小或觸發條件很少見）

- 主機 log 的系統錯誤訊息改成 `<類別>:<數值> <UTF-8 訊息>`（§LOG-ERRMSG-UTF8，2.1.87）：單元測試在繁中 Windows 上實際轉過；host 的 log 整份是合法 UTF-8，但還沒遇到一行真的系統錯誤（例如影片播到一半關掉的 `[VIPLE-MEDIA-XCODE] end … reason=`）來看。
- 結束後馬上再點同一個 app，Android 直連（LD-020）— 手動連點重現不了，要在主機端注入延後處理 `/cancel` 才驗得到；以單元測試為準。〔L235-239〕
- VR 場次中螢幕數真的改變時的那行紀錄（LD-011）— 用虛擬螢幕的主機測不到，只影響診斷。〔L245〕
- 主機剛睡醒或探測途中睡著時的等待與重探（§PROBE-SLEEP）：實際睡眠喚醒後開場都一次成功，`[VIPLE-PROBE-SLEEP]` 那條路沒走到。〔L363-366〕
- Linux 平面主機向量：裝置連續失敗後重建（§FLAT-MV-SESSION，`rebuilding the Vulkan compute device`）沒被觸發；當初裝置為什麼壞掉也沒找到，再發生時看新加的 VkResult log。〔L326-331, L344〕
- Linux 虛擬螢幕建立途中停止 server：螢幕會還原已驗，只差沒看到 `not created: aborted (server stopping)` 這一行。〔L342〕
- Linux 探測快取：`linux adapter identity unavailable` 的各種原因沒在實機看到。〔L345〕
- VR 延後挑影像（§VR-LATCH-HZ）：144 Hz 已驗，120 Hz 以下應維持不變沒在頭盔看。〔L415, L418-419〕
- Android 設定頁切「解鎖所有可用影格速率」後留在原處（§SETTINGS-SCROLL）：觸控已驗，方向鍵的焦點沒驗。〔L381〕
- Android 設定頁：沒有 USB host、沒有觸控、沒設定 log 收件端的裝置上整類消失的情況沒實機看。〔L391〕
- 雙顯卡接手：`bhang` 12-22 在真頭盔驗過（3 秒後第一張卡接手兩眼、頭盔收到提示、場次不中斷，137 fps）。剩 `balloc`，要換場景才觸發得到。〔L485-488〕
- 第二張卡的顯示卡錯誤（Xid）先等 6 秒讓第一張卡接手：模擬的 Xid 直接重開、不經這段等待，真的 Xid 出現時才看得到。〔L483-485〕
- ~~雙顯卡核對：`stale` 注入~~ — 12-22 在真頭盔驗過：判成 `first GPU stale`、不誤判第二張卡畫錯、維持雙顯卡。（注入要早於第一次核對，例如 `stale:2`；之後 180 秒才核對一次。）
- 頭盔狀態面板：有一場 `changed (graphics cards)` 在同一秒印了兩行。〔L513〕
- 影片模式驗證主機憑證（§VR-PLAYER-PIN）：測試全過，頭盔用的 GnuTLS 版 FFmpeg 沒單獨跑。〔L558-559〕
- Premium Bowling 的 OpenComposite 中止修正沒驗，這款已列為不適合雙卡、走不到。〔L589〕
- transform feedback 分眼（§DUAL-XFB）：第二張卡的命令沒疊 validation layer 檢查過。〔L593〕
- 編碼器重建當下剛好顯示器重新初始化的情況沒驗。〔L601〕
- 審查修正的罕見分支沒跑到：pyramid 的 shader（預設不啟用）、雙卡 layer 的 `MapMem` 長度與 shader 銷毀、Linux 可攜版更新切換失敗、QUIC 憑證產生失敗的清理。〔L607〕
- SteamVR driver 重連後 `server_stale` 歸零：修法看起來正確，等頭盔場次驗過再收。〔L610〕
- 輸入統計加鎖（H2）、場次閘門先解鎖再釋放（H3）：只靠靜態核對，競態沒有重現過。〔L636〕
- 補幀渲染器不畫過大的解碼幀（H5，`[VIPLE-VKFRUC-SIZE]`）：正常串流沒有誤丟，主機中途送較大畫面的情況沒辦法重現。〔L638〕
- VR 卡住提示的非繁中譯文沒有人審過。〔L732〕
- xr_capture 重新連上的 COPYING slot、NVENC 裝置遺失偵測（U047#4）沒在實機觸發過。〔L729〕
- 開 portal、關 Wayland 的 Linux 建置組合：容器建過，沒有用真的 portal 跑過。〔L729〕
- 批次 B：旋轉螢幕、第二張顯示卡逾時、driver 卸載沒實測；廣播閘門用位址識別，理論上有 ABA 問題。〔L766-767〕
- 批次 C：Android 與 MP-QUIC 的失敗路徑無法注入，沒在實機看到。〔L776〕
- `--openxr` 的 Windows 建置可以編過，但沒跑過串流。〔L862〕
- Linux 補送 rungameid 時多容許一個啟動編號（T22 審查第 3 條，`§REVIEW-1220`）：要收緊，先抓一份「Steam 沒在跑 → 從頭盔開遊戲」的 Steam `console_log`，看兩個網址是開出一個還是兩個 ActionID。
- 雙顯卡佔位：佔位的裝置先收場後由同行程的另一個裝置補佔（`own_hold_retake_if_vacated`），53 份既有 log 沒有這種順序，沒在實機看到。
- 主機網頁網路頁的範例改成 wss://：只確認過建置出來的頁面內容，沒有開網頁看。

## D. 等使用者

### 要你決定

1. **發佈新版** — 目前最新的發佈是 2.1.27；之後累積的修正都還沒發佈。要你明確下令。
2. **安裝主機程式時 Steam 手把驅動改成預設不裝？** — 它會讓電腦信任我們自簽的憑證；現在預設勾選。
3. **VR 場次要不要讓主機螢幕保持開啟（LD-011）** — 平面串流會要求螢幕不關，VR 沒有；要做的話整場 VR 螢幕都會亮著。〔L246〕
4. **螢幕永久不見時，何時放棄存檔的顯示設定（LD-012）** — 現在會一直留著、每次還原都跳過；放棄會影響「螢幕接回來後要不要還原」。〔L247-248〕
5. **串流中途降幀率時，主機顯示器模式要不要跟著換** — 現在只有下一場才換，當場（例如 144 Hz 配 60 fps）畫面間隔仍不均勻。〔L181〕
6. **翻譯有缺就擋發佈，要不要改成只擋繁體中文** 〔L740〕
7. **CachyOS 桌機要不要開核心當機紀錄（pstore 或 kdump）** — 雙卡場次收場、無線網卡切回原連線後整台停住過一次、沒有堆疊；要管理權限，開了下次才抓得到原因。〔L580-581〕
8. **確認以下維持現狀、不再追蹤** — 手機熱點省流量、家用 Wi-Fi 碼率上限 75、安裝檔再縮小、熱點閒置自動關、第一次設密碼限本機。

### 要你登入或動手一次

9. **CachyOS 桌機的 Steam 帳號** — Real VR Fishing 的授權合約要本人按；現在登入的帳號沒按過，另一個帳號按過。不急。All-In-One Sports VR 也一樣，可以順便測「Steam 跳對話框時自動切到主機桌面」
   （§VR-HOST-ACTION）：頭盔點它 → 提示倒數 → 主機桌面 → 你按接受 → 自動回 VR。
10. **HITMAN 的隱私權政策** — 遊戲停在主機桌面等人按 Enter、接受政策；接受過一次，之後的「按 Enter」與「偵測到 VR 裝置」才接得下去。〔L576-577〕
11. **登入主機網頁一次** — 一次看完：登入後 sunshine.log 有 `[VIPLE-AUTH] stored Web UI password upgraded to scrypt`、換頁不卡（§WEB-PW-SCRYPT）；Windows 與 CachyOS 主機的 VR 分頁顯示正確；
    CachyOS 存一次設定，舊的 `vr_dual_gpu_try_unlisted` 等鍵消失（§CFG-RETIRED）；按一次「清除失敗紀錄」。〔L454-456, L517-519〕
12. **從主機托盤傳檔案給 client** — 要在 client 選檔：小檔、3 GB 檔（server 記憶體不漲）、中途斷網 10～20 秒（要出現 `resync` 並傳完）、Pixel 9 一個檔；新舊 client 各一次，log 的 token 只能出現前 8 碼。〔L203-204, L447-452〕
13. **串流開始與結束的瞬間點主機托盤圖示** — 不可卡死；Windows 與 Linux 各一次，遠端點不到。〔L726-728〕
14. **向 Microsoft 送 Windows client 的誤判檔案** — 要本人登入；材料已備好。
15. **log 收件端換新版** — `tools/logdrop/Code.gs` 改過（含擋垃圾上傳），要重新部署 Apps Script 才生效，會動到線上服務。〔L623〕
16. **GitHub 專案建 `bug` 與 `from-app` 兩個標籤** — App 內的問題回報才會自動分類。
17. **家裡最外層的數據機改橋接，或把 UDP 41641 轉給路由器** — 雙層 NAT 讓外地連線走中繼，變慢。
18. **頭盔終端機執行一次 `sudo tailscale set --operator=$USER`** — 要密碼；之後在外面連線變慢時 client 能自己修路徑。
19. **喚醒 App 1.1 裝到日常用的手機了嗎** — 沒裝的話要傳安裝檔。
20. **同意主機以你的身分寫上傳檔（R002）** — 要開 Windows 主機的 log 上傳才走得到，目前關閉；開了看 log 有沒有 `as=signed-in user`。〔L561-563〕

### 戴頭盔看

21. **雙顯卡桌球 15 分鐘** — 一次看完：半速補幀的感受（§VR-SYNTH-DUAL）、手把與球拍跟不跟手並試拋球（§DUAL-CTRL-LAG-1214）、開場物件會不會閃（§VR-POSE-FB）、Steam 主畫面上面板的位置與可讀性（§VR-HUD）；
    中途拿下頭盔 20 秒再戴回。遇到卡死看 `[VIPLE-WD]`，兩眼錯位看 `one_eye_jumps` 與 `[VIPLE-DUAL-TAINT]`。〔L372-376, L509-513, L650-662, L708-711〕
22. **單顯卡桌球** — AV1 丟包時的定格（`hold end … after N ms` 最長應小於 80 ms）、算圖不大於串流時不做注視點（`foveation off`）、關鍵幀加大後定格有沒有變多；變差就把 VBV 改回 1.5 幀。〔L696-698, L705-707〕
23. **注視點分塊的接縫與跟隨** — 一卡一眼、單顯卡（CachyOS 算圖比例 150）各看一次。〔L556〕
24. **雙顯卡其他遊戲** — 兩平台白名單各 16 款已跑滿 5 分鐘，多數停在開場或選單；差配戴感受與進到關卡後的幀率。真頭盔每款戴一次。〔L582-587〕
25. **第二張卡故障時的提示文字** — NOTICE 6 原因 7～9、「主機改用兩張卡」的協商提示（notice 7）。〔L483-488〕
26. **在家裡有轉接器、兩條都送** — 有上行負載時 `[VIPLE-VR-LINK] 10s` 兩條都有流量、cap 高於 75000、沒有頻繁 `shared radio fallback`；看 `[VIPLE-VR-RADIO-BUDGET]` 的 cut／revert／keep 與 `blip tolerated`；
    有線單連線有負載時逐級放寬、很差的 Wi-Fi 會停送、恢復時乾淨（§VR-LINKCAP）。已知：有線加很差的 Wi-Fi 開場會先衝高約 10 秒。〔L684-704, L795-800〕
27. **把頭盔拿到 CachyOS 桌機同一個房間開一場 VR** — 主機要能加入頭盔的 6 GHz 熱點（§VR-HOTSPOT-6G-HIDDEN-1214）；之前一直收不到訊號，最可能是隔牆。〔L693-695, L787-794〕
28. **在外面玩** — 一次看：補幀的兩條 swapchain（§VR-SYNTH-RING，順便看 `synthGpu` p50 為何升到約 4 ms、半速長場延遲會不會往上爬）；30 分鐘以上看 20 Mbps 以上的出事次數與 QP；
    桌球 20 分鐘看補包、FEC、半速升降有沒有來回震盪；開著熱點直接串流時熱點要暫停、結束要恢復（先確認頭盔不是靠熱點上網）。〔L839-847〕
29. **拖一次虛擬鍵盤（§VR-KBD-REMEMBER）** — PCVR 串流中開鍵盤、拖到別處、關掉再開，正常結束場次後再開一場。log 依序有 `placed at the remembered spot`、`keyboard position saved`。

### 平板、手機、手把

30. **小米平板裝最新版串兩場** — 勾「延展」看上下還有沒有留白（§ASPECT-1610；遊戲下方破圖是遊戲自己用 1920x1080 畫，要在遊戲內改解析度）；補幀跳格：第一場 log 應有 `host 72 -> 60`，第二場開場就是 60 fps
    （§DISP-RATE-WATCH）。連開發機那台主機時 log 要有 `severe=1`、`retry in 300 s`，第二場有 `earlier session on this host`，滑鼠不再跳格（§FRUC-SRV-HOPELESS；測的時候開發機不要同時建置）。〔L178-183, L195-199, L395-403〕
31. **平板接實體鍵盤** — 按住三個修飾鍵連按 S，每次都要切換效能視窗；用一陣子後看 log 有沒有 `[VIPLE-OVERLAY] modifier resync`（§STATS-TOGGLE）。〔L184-194〕
32. **同意在 Pixel 5 開「自動傳送匿名 log」串一場，或用平板串一場長的** — 驗整場錄製：log 有 `[VIPLE-LOGDROP] recorder started`，內容從開場到結束（§LOGDROP-REC）。會真的上傳一份。〔L266-269〕
33. **看過 Android 設定頁的新排序與收納後給回饋** — Pixel 5 上是 61 項、收起 42 項。〔L384-391〕
34. **解鎖 Pixel 5 接上開發機、頭盔放在平常玩的位置 10 分鐘** — E 節手機與熱點的項目會自動跑完。
35. **實體 Steam Controller** — 短按任一鍵再放開、握著確認震動有感覺、控制器睡著時開一場並中途按 Steam 鍵叫醒、不經接收器直連一場、接在 Android 上一場。〔L348-353〕
36. **Android 捷徑按「確定」同意後要能直接開（§SCUT-TOKEN）** — 不帶碼與帶錯碼會先詢問已驗。〔L815-818〕
37. **用手機掃問題回報的 QR 碼** — 顯示框 156 px，長網址（450 字元）在一般縮放下可能掃不到；決定要不要放大到約 228 px。〔L886-891〕
38. **2D 串流中途改幀率** — 無人場次觸發不了，要本人操作一場。〔L860〕

## E. 缺硬體或環境

有那個硬體或環境時才做得了；每條是「硬體 — 要驗什麼」。

- **能解鎖的 Android 實體手機** — §FRUC-RATE 串流中的實際更新率（`dumpsys display` 的 `renderFrameRate`、補幀的 `present period`）；行動網路接手；「平衡」節拍在真實面板；PyroWave。
  已知的洞：系統自己把上限壓在 60 的面板會被判成 `game-default`。
- **AMD 顯示卡** — RADV 暫停補幀不黑畫面、硬解加補幀、VAAPI；AMF 編碼器的 level、重建時沿用畫面（§ENC-REBUILD-CARRY）、影片轉檔；平面補幀新 shader 的輸出逐位元不變。〔L442, L522, L560, L601〕 自動碼率改用重建編碼器（§ABR-REBUILD：`needs an encoder rebuild`、`rebuilding the encoder at …`，Linux 的 vaapi 主機同一條路）。
- **Intel 主機** — 影片轉檔的 QuickSync。〔L522〕
- **Linux 的其他顯示卡組合** — AMD／Intel 內顯接螢幕＋NVIDIA 編碼、三張以上的卡、單卡機器的運算選卡回歸；wlroots、X11、portal、NvFBC 擷取的環境。〔L209-210, L345, L362, L379-380, L442〕
- **沒有 AV1 硬解的顯示卡＋Windows（§AV1-HW-GATE）** — 量按下開始到解碼器就緒的時間；Linux 已從約 15 秒降到約 2 秒。〔L271-274〕
- **兩張都能編 AV1 的主機** — 雙顯卡用 AV1 的場次（§VR-DUAL-AV1）與關鍵影格大小；目前只驗過「條件不成立時跟以前一樣」。〔L682-683〕
- **主卡有開 ReBAR、第二張卡沒有的主機** — §DUAL-REBAR 的真實環境；手邊只能用模擬的上限驗。 另：第二張卡有開 ReBAR 的主機，顯存滿時可映射的塊要溢出到系統記憶體（`[VIPLE-DUAL-SPILL]`），不是 `GPU B 配置記憶體失敗`。
- **GTX 10 系列（Pascal）以前的 NVIDIA 卡當第二張卡** — §DUAL-VRAM-RESERVE：這一代系統記憶體型別依資源種類分開，顯存滿時 DXVK 的共用區塊不該溢出（照舊回報記憶體不足），專屬影像仍可溢出。
- **兩顆以上 NVENC／NVDEC 的顯示卡** — 分割編碼；client 多條解碼佇列平行解兩路（§VK-MULTIQ）。
- **Meta Quest（§QUEST）** — OpenXR 那一端的手把、姿態、自動半速；遊戲卡住／當掉的提示；憑證指紋釘選 `[VIPLE-QUIC-PIN] verified`；指定 HEVC 的匯入修正（M20）；音訊層六項修正；常駐鎖（連開關 20 場不中止，才能拿掉
  `moonlight-common-c.pro` 的 `android: DEFINES -= LC_DEBUG`）；啟動失敗原因的提示；背景被收掉不算當機（LD-042）。`xrphase.h` 的 vblank 常數不可套用到 Quest。〔L618, L625, L642-645, L732, L744-749, L773-776, L835-836〕
- **VITURE 眼鏡（§VITURE）** — 姿態預測、時間扭曲（`GlassesWarpRenderer`）、3D 倒數的配戴確認；看 `warp 10s`、`predict aheadMs`，注意轉頭停下時有沒有「多轉再彈回」。走開源 V2 HID 協定，不用官方 SDK；
  `SET_DISPLAY_MODE 0x32` 會黑屏，不可送。
- **GLES 低於 3.1 的 Android 手機** — 補幀起不來時改要全幀（§FRUC-FULLFPS-ANDROID）的失敗路徑。〔L721-725〕
- **macOS** — 主機端審查修正後沒編過；HDR／麥克風修正沒編過。〔L630, L770〕
- **會塞的線路（外網或 Tailscale 中繼）＋Linux 主機** — 降碼後參數集不變（§SF-PARAMSETS-AVC／HRD）、碼率回升合併成較少次（§NVENC-FF-RAMP）：看 `keeps the session's first parameter sets`、`linux nvenc: ramp held` 與回升期間的 IDR 張數。〔L216-225, L370, L429-439〕
- **一般 VPN 或公網（不是 Tailscale）** — 封包 1024 時送 VR 向量（§MV-PKT-1024；向量封包約 1228 B，看 `[VIPLE-VR-GAMEMV]` 的 rx／hit）；同一條控制連線中途換位址（§ENET-SRC-CHECK，`[VIPLE-CTRL-ADDR]`）；
  非 Tailscale 的私有網段 VPN 不要求多連線。〔L423-428, L460-462〕
- **只能經 relay 連到的主機** — relay 中途斷線主機留著且重連得上（§RELAY-SIGPIPE）、WebSocket 碼率依實測調整（§RELAY-WS-RATE）、三個 client 的握手、遊戲留在主機上時經 relay 接回、結束後馬上再點同一個 app（§RESUME-STALE）、打洞。〔L234-239, L531-534, L557, L607, L619, L637〕
- **能撐大控制連線 RTT、或擋住 client 收包的環境** — 單一路徑 2D 的遲到 RTT 防護（§ABR-RTT-GUARD）；QUIC 停住退回 UDP 的反方向（§Q-STALL-FALLBACK）。可用 Linux 主機的 tc netem。〔L465-467, L819-821〕
- **頭盔在家、靠近 host** — 熱點邊界案例（熱點開著但沒有裝置連上、server 自己連上的那條）、第二條連線熱插拔、斷訊後多排的一格會讓掉。熱點設定的注意事項在 `docs/steam_frame_client.md` §14。
- **有螢幕的 GNOME 桌面** — Linux server 螢幕休眠時先叫醒再擷取（§VIPLE-WAKE）。
- **實體 Steam Controller 接在開發機** — Windows client 那條路整條沒跑；另外佇列加大到 24 格後再跑一場看 `qdrop=0`，type=0xc1 那個請求為什麼沒回應也沒查。要人操作的部分在 D 節。
- **等它自然發生** — 顯示卡 Xid 錯誤的歸屬（§XID-ATTRIB，`[VIPLE-VR-DUAL]`）；Steam 雲端存檔衝突時請使用者處理（§VR-HOLD-CLOUD-1214，`SynchronizingCloud_pendingcloudsessions`）；
  Linux 虛擬螢幕建立逾時後的重試（§LINUX-VDISP-FALLBACK，`create timed out on attempt 1/2; retrying once`）。〔L321-325, L340-343, L664-667, L822-824〕
- **等外部使用者的 log** — LD-011 螢幕為何消失、LD-012 顯示拓撲存檔指到不在的螢幕、LD-018 關閉卡在哪一步、LD-019 undo 檔打不開的錯誤碼、LD-020；外部 KDE 主機第二場起還會不會連不上（§PW-FD-INIT）。〔L229-255, L741-743〕
- **等發佈之後** — GitHub API 被擋（403）時改用校驗檔更新（§UPDATE-SUMS）：在共用 IP 的 VPN 下讓 Windows、Linux、Android 各實際更新一次。〔L527-530〕

## F. 值得做、還沒排

- **場次中自動降算圖比例時，注視點曲線跟著變** — 只有 Windows 的 SteamVR 路徑、而且算圖是串流 1～1.25 倍（不分塊）時才用曲線；算圖中途降到跟串流一樣大，中央就沒有多的細節、周邊卻仍變模糊。要多一條通道讓兩端同時換參數，影響小。〔L699〕
- **可攜目錄做成薄殼 .deb、AppImage 支援舊發行版** — 設計在 `docs/linux_portable_server.md`。
- **Linux 主機的多連線** — server 端已做（§ML-LINUX）：CachyOS 常駐 server 宣告 2 個位址、單網卡 client 回歸通過。剩：兩條連線的場次（平面與 VR 各一場，`vr_multilink_fault` 斷一條不中斷），
  要有兩張網卡的 client（頭盔，或接上 Wi-Fi 的筆電）；client（Qt、頭盔、Android）的「多連線」開關。注意：同網段的雙網卡 client 兩條都配到 server 的同一個位址，server 的第二張卡不會被用到。
- **頭盔顯示「主機忙不過來／連線中斷」的原因** — 自動半速遇到主機掉格時目前只是不降，使用者看不出是主機還是線路的問題。
- **Linux client 的 `-O3 -flto` 從未生效** — qmake 的 `force_debug_info` 讓 release 實際是 `-O2 -g`；改了會動到已出貨 AppImage 的程式碼產生，要先量效益。背景在 `docs/steam_frame_client.md` §4。
- **VR 介面與桌面串流的鍵盤也能拖動** — 現在跟著螢幕面板擺；要加白條與射線命中，範圍較大。
- **VR 的 AV1** — 參考幀失效交給 NVENC（不必送關鍵幀的恢復幀）、解碼器長時間沒進展時重建解碼器。
- **弱卡只編一隻眼（§VR-ENC-OFFLOAD）** — 量過不划算：host 的 1660 Ti 單眼 HEVC p95 約 9 ms，強卡自己編兩眼只要 3.1 ms。弱卡解除降頻或換卡後再重測（`Sunshine/tools/enc_offload_probe/`）。
- **雙顯卡研究借鑒剩下的** — 依 swapchain 的 LUID 選卡、1660 Ti 的 NVOF 光流、Quest 照 WiVRn 的行為（無 layer 送黑、姿態全零不送、cylinder 退 quad）、無頭 Monado 進到 FOCUSED；
  PCIe 門檻（現在 3.0 GB/s）依一卡一眼實測的跨卡流量再調。
- **OpenComposite 的平面層清單沒有鎖** — 遊戲在主執行緒增刪平面層時，理論上會跟送畫面的執行緒打架；目前沒有當機證據，再看到同類當機才修。
- **觀察：CachyOS 桌機開虛擬螢幕時有時會停 6～7 秒** — KWin 關掉實體螢幕的那一刻，主執行緒卡在顯示驅動裡約 6 秒，我們改不了。`kscreen-doctor` 的上限已由 5 秒放寬到 12 秒；
  待驗：連開 10 場都沒有 `setup gave up`。
- **觀察：雙顯卡場次掉到半速的時間點不在注入的斷線窗內（12-19 真頭盔，只有一場）** — 原因沒查；再看到同樣情況才追。
- **觀察：CachyOS 在 2.0.562 出現過一次 Xid 31** — 之後沒再出現，原因沒查。
  結束後馬上再開會快一點；舊 client 照舊。
- **觀察：host 的虛擬螢幕沒有 1280x720 模式** — 手機要 1280x720 時主機改設 1366x768，桌面等於被非等比縮放（差很小）。可評估在模式表加 1280x720。
- **觀察：Android 補幀在 Adreno 上 timer query 不可用** — GPU 成本只有 glFinish 取樣、沒有 p95，判讀補幀成本時要知道。
- **觀察：上一場收掉約 40 秒後再開，主機送了 steam://launch 但 46 秒遊戲都沒起來**（`result=aborted`、`streamed=0`）— 只看到一次。

## 程式註解裡提到的舊章節

程式與其他文件裡還有「見 `docs/TODO.md` §X」的註解指到已刪的章節（§A.6、§H、§I、§J、§K.dd.select、§M.1.f、§N.5、§B-DUMP、
§INPUT-STALL-WAKE、§VKFIX 等）。這些都已結案或不做，背景看該檔的 `git log`／`git blame`；HEVC 1440p120 的解碼上限說明在
`docs/troubleshooting.md`。日後改到那些檔時順手把註解改掉。
