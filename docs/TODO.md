# VipleStream — 待辦清單

只列**還沒做完**的事。每一條寫：**要做什麼** — 為什麼；驗／差：怎麼確認做好了。
**做完整條刪掉**：不留劃線、不寫驗證過程（那些寫在 commit）；同一件事只放一處，驗到一半只改「差」後面剩下的部分。
12-22 整理過。以前的細節用 § 名稱在 git 裡找：`git log -S '§名稱' -- docs/TODO.md`。

清單：[A 進行中](#a-進行中) · [B 要寫程式](#b-要寫程式) · [C 只差驗證](#c-只差驗證程式已在) · [D 等使用者](#d-等使用者) ·
[E 缺硬體或環境](#e-缺硬體或環境) · [F 值得做、還沒排](#f-值得做還沒排)

## A. 進行中

- **全程式碼審查第二輪（§REVIEW-1224）** — 效能優先、安全其次，16 區都看過並另有一人查證。成立的五批都修好了（C 節 2.1.196 那一批）；其餘列在 B 節。
- **雙顯卡全速：第二張卡畫一張的時間接近一格就不穩（§VR-ARRIVAL-JITTER）** — 桌球、144 Hz（一格 6.94 ms）。第二張卡超過 5.0 ms（72%）時頭盔端晚到與重複明顯變多，時間全花在它自己畫圖。
  已做：超過 72% 連續 30 秒就把算圖比例降一階（§VR-RSCALE-TIGHT），量測溫度造成的突波也已拿掉。
  差：單顯卡走自己 runtime 的場次；配戴時 90% 與 100% 看不看得出差別。
  偶發主機整段停住 40～60 ms（每場 0～2 次）：2.1.205 起遇到就印 `[VIPLE-HOST-STALL]`，寫明停在擷取、轉色、編碼、排隊還是送出，看到再查。原因未查：每 10 秒 11～17 次間隔超過 1.5 個週期。降一階之後如果還看得到，再做 client 把落在合成器忙碌期前緣的影像延後處理。
- **頭盔的 AV1 解碼器偶爾卡約 205 ms（§VR-AV1）** — 發生率不固定：有一場 20 分鐘 4 次，後來兩場共 40 分鐘 0 次（HEVC 一直是 0 次）。每次都固定 205 ms、跟網路無關，核心沒有留下錯誤。
  做法已確認可行：場次帶 `--dump-bitstream` 整場錄下來，再用 `decode-bench --fps 144` 重播。錄製時寫磁碟本身會造成 30～60 ms 的短卡，不要跟 205 ms 混在一起。
  差：錄到一次真的 205 ms。同一段重播會卡就縮小到哪一種畫面結構、改主機編碼參數；不會卡就回報 Valve。
- **Quest 版改成移植 Frame 版** — moonlight-qt 用 Qt for Android 建給 Quest，跟 Frame 一樣、列入正式發佈；影片模式只留播放器（本機影片庫、硬解、更新檔清理都在實機驗過）。
  剩：配戴看注視點位置與接縫、影片庫雷射操作；區網影片庫實測；影像零複製。
- **Windows 更新被 Defender 誤判** — 三次都是「執行自我更新的那一版」約一小時後被判成 Bearfoos.A!ml。更新流程已改掉可疑的寫法，程式碼簽章先觀察、不買。
  剩：下一次正式更新之後用 av_probe 看會不會再被判；發佈閘門的 win-client 每跑一次都可能讓上一版再被判。

## B. 要寫程式

### 雙顯卡 VR

- **第二張卡畫錯時要不要自動改一張卡（§DUAL-VERIFY）** — 現在只記錄並提示，這是使用者 12-18 的決定，改之前要先問。技術上還缺：原生 Vulkan 遊戲不能核對、只驗得到右眼；
  吃滿顯示卡的遊戲核對期間幀間隔約 1.7 倍（兩次後自動停）。開關是 `kDualVerifyActs`，要連 `test_vr_dualgpu_exclude.cpp` 的 ShippedSwitchStillRecordsOnly 一起改。
- **兩張卡分工很少的遊戲** — 先畫進中間貼圖的（Premium Bowling、Tilt Brush）見 C 的 §EYE-INTER。Moss 兩款已經分眼，只剩頂點兩張卡都跑，先量瓶頸再決定。
  傳統 render pass 帶 multiview 的原生 Vulkan 遊戲還沒遇到實際的，設計在 `docs/specs/linux_vr_backend_v2.md` §4.5.1；先量：`dual-test.conf` 的 `layer_extra = VIPLE_MIRROR_MVS=2` 看 `MVS-STAT`。

- **第二張卡偶爾停 5～17 ms（§VR-GPU-PRIO）** — 2.1.197 起平常用 REALTIME，量到反覆停頓才降成 HIGH，變慢就換回。
  12-24 離線重測發現主機狀態影響更大：重開機前（當晚驅動剛記過錯誤），遊戲吃滿時每張要多等 8～37 ms、REALTIME 偶爾停 0.1～0.7 秒；重開機後同樣參數不停頓、只等 0.3～0.6 ms，跑過十多場串流後再量也一樣。
  轉色改走 Vulkan 非同步佇列在 HIGH 下仍只等 0.4～0.7 ms，CUDA 在 HIGH 下 5060 要等 12.7 ms；但 REALTIME 的 CUDA 正常時已經夠快，先不改寫。
  2.1.199 起停頓降級時會自動記下開機多久與開機以來的顯示驅動錯誤（`[VIPLE-VR-GPU-STATE]`），一天內有錯誤就在 log 建議重開機。差：遇到一次後重開機、同一款再跑一場；確定有效再把提示放到主機的常駐圖示通知（`system_tray.cpp` 已有 `show_tray_balloon_owned`）。
- **顯示卡吃滿時少排一幀（§VR-CAP-WAIT）** — 見 C 節場次清單場次 2；上頭盔開、關各一場再決定要不要預設開。
  雙顯卡：layer 已經匯出兩張卡的 fence 完成狀態（2.1.200）。差：runtime 讀它來等，單顯卡那邊確定有效再接。
- **layer 等格子的迴圈在 Windows 會空轉** — 12-24 查清楚：Windows 的 `usleep(20)` 其實是 `Sleep(0)`，所以等多久就忙多久；反過來高解析度計時器最短也要約 0.5 ms，換過去會更慢，不能換。
  每場結束時 layer log 的 `brec … drain_ms= submit_wait_ms=` 就是總等待時間，除以幀數超過 0.1 ms 才值得改成事件喚醒。計算差異區域不用再試外接矩形（離線量過省不到）。

### 主機（Sunshine）

- **主機升到 FFmpeg 9** — 程式 2.1.187 起 8 與 9 都相容，NVENC 維持用 13.0 跟驅動溝通。剩：合併切換預編套件的 commit（分支 `worktree-agent-a790730d9bd144c50` 的 `2e949f1b`）、清掉兩個平台的建置目錄重建；
  驗 AMF、QSV、VAAPI、Vulkan、軟體編碼、中途調碼率、VR 的 CUDA 編碼與 570～609 的舊驅動；切換後 `CLAUDE.md` 的固定版本要改。

- **整批送出影像封包（`vr_multilink_uso`）** — 每張省約 0.4 ms CPU。12-24 頭盔兩條連線 VR：開 3 場、關 2 場都零遺失、`usoFallback=0`，畫面年齡（`echoAge p50`）都是約 15 ms，看不出差別。預設先維持關。差：2D 多連線開、關各一場；都一樣就改成預設開。
- **有些頭盔場次從頭到尾動作到畫面多一格（待頭盔實測）** — 見 C 節場次清單場次 1。
- **CUDA 編碼等待時忙等（VR）** — 改成讓出 CPU 每次多約 0.07 ms；要頭盔場次比過再決定。
- **瀏覽器閘道的短等待 1500 → 700 微秒** — 離線量過：實際間隔 1.99 → 1.14 ms，連續等待時 CPU 0.6% → 1.1%。要實機在來回 5 ms 內、沒有掉包時看得出畫面更順才改。
- **瀏覽器相容版：Firefox 57 沒走直連時掉張** — 走 WebRTC 很順（開發機 720p：2.5 秒換過去、每秒 59 張、0 掉張）。直連打不通、退回 MSE 時仍有一半以上的張數來不及顯示，程式會自動降到 30、20 張。
  試過沒用：播放位置多留到 0.6 與 1.0 秒、開真的視窗、幾張併成一個片段＋每張固定長度＋不用 1.1 倍追趕（掉張比例沒有變少，分支 `ds-ff57-1224`）。還沒試：關硬體解碼。Chrome 60 前後與 Safari 11 已對照語法與 API 修過（2.1.205），還沒有實機。

### 連線（moonlight-common-c、MP-QUIC、中繼）

- **picoquic fork 分開計數純 ACK 逾時** — 現在由 client 在 prepare 前後數待確認清單（`QuicAckOnlyWatch.h`）。下次要動 fork 並重建 Android 程式庫時，改由 picoquic 直接提供；
  server 端 §Q-STICKY-ESCAPE 用同一組含純 ACK 的計數，屆時一起改。
- **中繼（relay）剩餘項目（§REVIEW-1213 批次 A）** — 舊版 client 沒宣告隧道識別碼，仍走寬鬆規則；任一端是舊版時 UDP 隧道仍用兩端共用的 token。等舊版淘汰後再關。

- **2D 自動碼率：線路自己的隨機掉包不再一直降（2.1.205）** — 掉包又沒有延遲時先降、觀察 3 秒；掉包沒有變少就還原，之後同樣程度的掉包不降也不擋回升。離線模擬：固定 1% 從平均 16 Mbps 變 40 Mbps，真的塞車時反應一樣快。
  驗：會掉包的 Wi-Fi 與手機網路各一場 2D，log 看 `random loss trial`；不可以每隔幾秒就重試一次。
- **RTSP 開場再省一個往返** — 2.1.205 起主機在 DESCRIBE 宣告收得下沒帶 Session 的 SETUP，聲音、影像、控制三條同時送（5 個往返變 4 個）；舊主機與中繼照舊。驗：新 client 連新主機、連 2.1.204 以前的主機各一場，client log 的 `handshake took` 變短、沒有 `rejected without Session`。
- **聲音的同位包延後送** — 2.1.203 起 client 會記每次連續掉包多長（`[VIPLE-AUDIO-GAP]`，沒掉包不印）。看外地、單一連線（`ml=0`）的場次：一包就是 5 ms，多數落在 `le8`（只掉一包）才值得做，多半在 `le20` 以上改做跨組冗餘。
- **桌面 Vulkan 補幀：真幀與補幀各停多久** — 量測已在（2.1.205，開發開關 `VIPLE_VKFRUC_PRESENT_HOLD=1`，平常關著不影響）。差：120 Hz 螢幕上開補幀跑一場，看 `[VIPLE-PRESENT-HOLD]` 的 `ratio` 是不是接近 1；不是才調送出時機。

### Qt client（Windows／Linux／頭盔）

- **頭盔 SteamVR 合成器偶爾被看門狗中止** — 12-20～12-21 共 7 次，12-22、12-23、12-24 各一次有完整訊息，三次都在我們的程式結束後約 5～6 秒（12-24 是當晚連跑 8 場無人場次的最後一場）。時間線：我們的場次結束、從 Scene 轉成 Instance 的同一刻，合成器進 `InitCVPOpticalFlow` 等光流硬體，5.07 秒沒回應就中止；面板一直是 144 Hz，我們沒有改更新率。
  這次更嚴重：SteamVR 重啟後 gamescope 每秒當掉一次（`rendervulkan.cpp:2238` 建貼圖的斷言），手動重啟服務沒有用；約 8 分鐘後合成器又被中止（SIGXCPU）、SteamVR 再重啟一次才恢復，不必重開機。每場結束都走同一步而多半正常，所以是頭盔系統的偶發問題。2.1.205 起結束前先送 3 張空畫面、確認顯示卡做完才要求結束（最多 150 ms），並先收 OpenXR 再收 Vulkan；每場一行 `[VIPLE-XR-EXIT]`。平常使用就會累積場次，再發生時拿那一行跟正常的比；已回報 Valve：https://github.com/ValveSoftware/SteamVR-for-Linux/issues/1141，等回覆。
- **單顯卡補幀：細線斷續** — 見 C 節場次清單場次 1。
- **VR 啟動時間剩下能省的** — 點遊戲到能玩約 10 秒，主要是主機起遊戲 6.4～7 秒（Steam 步驟與遊戲自己載入，改不了）。介面與串流改成同一行程還能省約 1 秒，
  但要拿掉子行程隔離，風險高、排後面。

- **桌面呈現剩下的** — Vulkan 補幀與真幀各亮一樣久（要先量 `present_wait`）；顯示卡排程等級（要調行程的等級，NVIDIA 不可用 REALTIME）。
- **頭盔的小項（先看數字再決定）** — 2.1.202 起平常使用就會記：拿下頭盔後多久才降速（`[VIPLE-XR-OFF]`）、開音訊裝置多久（`[VIPLE-AUDIO-OPEN]`）。不動的像素走便宜取法上限約 0.33 ms，還沒量。
- **主機分享的影片在外網跑不滿線路** — 2.1.205 起主機邊讀邊送、每段上限 8 → 64 MB（主機宣告，client 播到第二段後才放大；舊版照舊 8 MB）。離線模型：來回 120 ms、200 Mbps 從 78% 到 100%。差：外網播一部高碼率影片，`[VIPLE-MEDIA-RANGE]` 的段間隔變少、跳轉 10 次主機都有回應、暫停 5 分鐘後接得回來。
  驗：跳轉、換基地台、主機睡醒。
- **串流中傳檔要不要限速（先看數字）** — 2.1.202 起每場第一次傳檔會記前、中、後各 30 秒的延遲與碼率（`[VIPLE-XFER-IMPACT]`）。要大檔（約 500 MB）兩個方向、區網與外網各一次；延遲增加不到 5 ms 且碼率沒掉就不做。

### 瀏覽器串流（§BROWSER，規格 `docs/specs/browser_streaming.md`）

- **直連更容易** — 兩邊都打不通時要不要架 TURN。主機開 UPnP 時會自動轉發 UDP 48019，還沒在支援 UPnP 的路由器上看過（家裡的沒有開）。

## C. 只差驗證（程式已在）

無人場次就能做；驗完整條刪掉，發現問題改開成 B 的條目。VR 一律用桌球（Eleven Table Tennis），2D 用 REMNANT。

### 2.1.204 這一批

- **掃描 VR 遊戲不擋開場** — 換版後先開遊戲、背景再掃，下一場沿用，已在 CachyOS 驗過。差：從沒掃過的遊戲第一次仍會先掃，看 `bytes=` 與 `scanMs`；Windows 主機要換一款需要轉換層的遊戲。
- **遊戲剛好在更新就等它** — 見 C 節場次清單場次 4。
- **瀏覽器走直連時弱的裝置會自動降** — 驗：弱的裝置看主機 log 的 `quality down`；強的裝置與掉包時不可以出現。
- **Android 請主機打回直連會照規則重試** — 驗：Android 走 Tailscale 中繼開場，logcat 的 `host punch` 每 3 秒一次、直連後停。

### 2.1.187 這一批
- **`/launch` 太早失敗自動重試（LD-020，§LAUNCH-CONNECT-RETRY）** — 看匿名 log 出現 `[VIPLE-HTTP] … retry 1 of 2` 之後有沒有開成。
- **音訊開頭與 UDP 的遺失判定** — 安靜 10 秒後第一聲聽得到（`Initial audio resync period: 0`）；`--no-quic` 時有 `[VIPLE-AUDIO-HB] clientRecv`。
- **Windows 解碼卡死時記下卡在哪（LD-006，`[VIPLE-FREEZE]`）** — 正常場次不可以出現；等匿名 log 帶回真的卡住的一次。
- **內容更新慢不再當成主機供幀不足** — 判斷規則有離線測試（`low_recv_two_min`）。差實機：靜止桌面連 Linux 主機 2 分鐘是 `cause=CONTENT_SLOW`、不跳提示；主機編碼真的跟不上時仍是 `SERVER_LIMITED`。
- **主機關閉每一步都有期限（LD-018）** — 常駐圖示結束、服務停止、串流中停止：`[VIPLE-SHUTDOWN] step=` 走到 `locals-teardown`，結束後不會自己再起來。
- **要求的解析度沒有時改用同比例的較大模式** — 選擇規則有離線測試（`display_mode_pick_extra`）。差實機：要 1280x720 時主機真的改成 1600x900 或 1920x1080（`[VIPLE-RES]`）。
- **VR 介面與桌面串流的鍵盤可以拖（§XR-KBD-DRAG）** — 見 C 節場次清單場次 1。
- **頭盔沿用上次的解碼器探測（§DEC-PROBE-STORE）** — 見 C 節場次清單場次 1。
- **先畫進中間貼圖的遊戲分給一張卡（§EYE-INTER，2.1.196 起預設開）** — 見 C 節場次清單場次 2、3。

### 2.1.200 這一批

- **瀏覽器再訪與點遊戲** — 再訪量過：憑證受信任時只重抓 3 個檔；自簽憑證時 Chrome 不快取，跟以前一樣約 0.16 秒。差：點遊戲到第一張的時間；車機與手機停在清單頁、按了遊戲又取消時，音樂不可以被停掉。
- **瀏覽器沒走直連時的聲音** — 區網驗過（聲音排隊 0、不斷）。差：外地線路的碼率沒有因此變低。
- **桌面視窗被蓋住或最小化不送畫面（D3D11）** — 蓋住 30 秒再打開：馬上有畫面、顏色對、HDR 切換與拖動大小照常；顯示卡使用率下降。
- **桌面 Vulkan 補幀** — 少複製一次、佇列墊高時少送一張補幀、統計文字移到別的執行緒：開補幀 5 分鐘、改視窗大小 10 次、開關統計都正常，延遲不會慢慢變長。
- **主機補幀向量加半格候選** — 捲動與慢速平移的補幀比以前清楚；`[VIPLE-FRUC-SRV]` 的耗時沒有明顯增加；桌面、Android、瀏覽器、頭盔各看一次。
- **主機閒置省電與清單快取** — 沒有場次時主機 CPU 接近 0；分享資料夾新增、刪除、改名後重新整理馬上看得到，正在寫的檔大小會更新；.vob 與 .mpg 播得出來。
- **主機影片縮圖留在記憶體** — 同一部片第二次要縮圖不到 5 ms；換掉檔案後縮圖會更新。
- **Android 省電與少配置記憶體** — 開補幀 5 分鐘沒有錯亂的畫面；接藍牙與 USB 手把閒置 1 分鐘後第一下就有反應。
- **頭盔四條 swapchain 與主迴圈等待** — 見 C 節場次清單場次 1。
- **影片模式的主機憑證（OpenSSL 4 也能用）** — 配對過的主機播得出來；換過憑證的主機要被拒絕。

### 2.1.199 這一批

- **主機分享的影片** — 外網順序播放跑得到線路的幾成、換段不停頓；跳轉、換基地台、主機硬碟睡醒時主機不會被當成離線；開播 log 有 `reused the answer from browsing`。
- **RTSP 影像與控制同時送** — 桌面與 Android 連新主機與 2.1.139 都開得起來，`[VIPLE-RTSP] handshake took` 比 2.1.198 少約一個往返；一般與加密各一場。
- **最小化時不補幀** — 桌面開補幀，最小化 30 秒：顯示卡使用率下降、聲音不停；還原後馬上有畫面、補幀繼續，沒有誤報停補。Linux 的 Vulkan 也要看。
- **中途改幀率保留精確更新率** — 換算規則有離線測試（`session_rules_fps`）。差實機：59.94／119.88 Hz 螢幕開補幀後停補，`[VIPLE-FPS-CHANGE]` 的 x100 是 11988、Pacer 丟張接近 0。
- **走 VPN 開場第一張不掉** — 外地或 Tailscale 連線開 5 場：主機有 `[VIPLE-PACE-2D] opening: first frame`，client 沒有 `Unrecoverable frame 1`、`§IDR-RETRY`；區網開場沒有這一行、時間不變。
- **QUIC 送不進去的封包重排** — 切換網路或斷一條線路時，`§K.10` 的 `REQ=` 增加、`DROP=` 不跟著增加，畫面沒有多停。
- **桌面 Vulkan 補幀改用整數緩衝** — 顏色與以前一樣、沒有新的色帶；補幀著色器時間下降（RTX 3060 原本 1.10 ms）；品質與平衡兩種放大都正常。
- **主機停頓時記錄顯示驅動狀態** — 反覆停頓那一場有 `[VIPLE-VR-GPU-STATE]`，筆數跟系統事件記錄一致；驅動錯誤在一天內才出現重開機的提示。
- **mDNS** — 服務名稱含底線的主機會自動出現；掉包的 Wi-Fi 上開程式後 15 秒內找到主機。
- **瀏覽器的輸入與補幀** — 手機遙控頁沒接手把時不每格輪詢，接上手把馬上能用；觸控板移動跟手；開補幀的 GPU 時間比 2.1.198 低、畫面一樣。

### 2.1.197 這一批

- **Linux 擷取的權限搬到獨立小行程（§DRM-BROKER）** — `drm broker started … CapPrm=0000000000200000 CapEff=0`、server 每條執行緒的 CapPrm 都不含 0x200000；KMS 120 fps 三分鐘 `drm broker getfb` p50 < 150、p99 < 1000 微秒，畫面與游標正確。
  串流中 `kill -9` 小行程：client 5 秒內斷線或換成別的來源，不停在最後一張；停止、強制結束、從網頁重新啟動後都沒有殘留的 `viple-drm`。不用 KMS 的主機、VR、虛擬螢幕、4:4:4、軟體編碼各一場。
- **Linux portal 緩衝被收回** — 串流中改解析度與縮放 10 次以上、停止重連 10 次，主機不當掉、每次都恢復畫面。

- **Linux portal 少複製一次** — 混合顯示卡或軟體編碼的主機 1440p 串流：`[VIPLE-PORTAL]` 那幾行顯示走單次複製，畫面正確、CPU 比 2.1.196 低。
- **Linux KMS 取樣離換頁多久（`[VIPLE-KMS-CAP]`）** — 60 Hz 與 120 Hz 各一場看統計；60 Hz 平均超過 4 ms，而且真的有主機這樣用，才做「取樣對齊螢幕更新」。
- **內顯主機的補幀向量改用縮一半的畫面估計** — Intel 內顯 1080p 60 fps：`[VIPLE-FRUC-SRV]` 的 `gpu_ms` < 2。
- **影像尾段常掉時把整張分散送（`[VIPLE-PACE-2D]`）** — 外網或弱 Wi-Fi 一場：只有尾段遺失時才啟用，掉幀比 2.1.196 少、延遲沒有明顯增加。
- **Linux 串流執行緒的優先權** — 主機 CPU 吃滿時串流：開場 log 沒有設定失敗，幀間隔 p95 不變差。
- **Android 8（API 26／27）真的串流一次** — 模擬器上啟動、設定、加主機、配對畫面、更新簽章檢查都過；差：實機配對後開一場（影像、聲音、觸控、手把），看有沒有當掉。
- **相容版網頁在真的電視上（§BROWSER-COMPAT）** — 電視的 Firefox 98 試過 2.1.198：有畫面、觸控有送到主機，但每秒只顯示 2～3 張（主機送 9～32 張），所以覺得延遲很大、點了沒反應。
  2.1.200 改用 WebRTC（Firefox 98、128 在開發機驗過：1.2 秒換過去、每秒 57～58 張）、解碼慢時補關鍵幀並降張數與畫面大小、加觸控板模式與點擊回饋。2.1.202 再針對弱裝置（那台是四核 1.5 GHz、4K 面板；作法不認型號）：播放時影片上面不疊任何圖層、量到跟不上就一次降到吃得下的張數並記住、直連時也會降。差：同一台電視再試，主機 log 的 `[page] compat` 要有 `via=rtc`、`fps=` 25 以上；聽聲音、試遙控器與手把。跟不上時有 `compat fps 20 slow recv=… shown=…`，下一場 `start=` 直接從那個等級開始。
- **相容版網頁：沒有 MediaSource 的舊 iPhone** — 改成直接走 WebRTC（Firefox 拿掉 MediaSource 模擬過：每秒 59 張、斷線 1.5 秒接回）。差：真的 iPhone（iOS 13～16）開一場，聲音與觸控都要試。
- **主頁面跟不上時自動降張數與大小** — 只有單元測試。差：弱的裝置（車機、舊平板）看主機 log 的 `quality down fps=`；強的裝置與收訊差的時候不可以出現。
- **Android 只能走中繼的主機** — 手機用行動網路：第一輪失敗就找到主機，能開遊戲、從清單結束遊戲；遊戲頁不等帳號清單就出現。
- **主機協力補幀沒驗到的（§FRUC-ONE）** — 中途收不到向量（要 Linux 主機）；串流中切換全螢幕與換螢幕；桌面與 Android 走中繼開場；Android 的 HDR；
  Linux client 全部（CachyOS、AMD 筆電）。頭盔的 2D 桌面與 VR 半速補幀見 C 節場次清單場次 1、3。補不了時一律看 `[VIPLE-FRUC-SRV]` 的 `reason=`，並且收到完整幀率。

### 2.1.196 這一批（第二輪全程式審查的修正）

- **瀏覽器：行動網路下不跳格、聲音不斷續** — 真的 Chrome 模擬批次到達驗過（100 ms 一批 40 → 58 張）、聲音在模擬線路上每分鐘斷 324 → 18 次。差車機實車（Chromium 155 沒測過）：
  `[rtc] sound goes over RTP`、`[page] shown=` 57 以上、`missed=` 接近 0、`alost=` 與 `underruns=` 不一直增加；卡過一下之後 `target=` 要跟著 `late=` 降回來；停車、訊號好時操作延遲不可以比以前長；連續 10 分鐘解碼不停住。
- **瀏覽器：線路太窄時張數減半、直連自動重試** — 弱訊號時 `[rate] 60 -> 30 fps` 且主機 `reconfigured in place`，恢復後升回來；線路好的 90／120 張不可以出現減半。換基地台後約 1 秒重試直連。
- **瀏覽器：顯示節拍與直連記憶** — 90、120、165 Hz 螢幕與 50 Hz＋補幀的 `shown=`、`hz=`；補幀停在桌面 5 分鐘 `empty<5`；直連重接後幾秒內回到原本的碼率；`key frame … ms after asking` 沒有刻意延後時 <100 ms。
- **主機比 client 舊的提醒與 Android 版號** — 桌面與 Android 已驗；頭盔主機清單的標記與說明見 C 節場次清單場次 5。
- **取消配對會結束那台裝置的串流** — 裝置約 1 秒內結束、它開的 Steam 遊戲會關（別人在用的不關）；開場途中停用後，別台馬上能連。
- **輕微掉包不再大幅降碼、ENet 不再節流** — `Control message took over 10 ms` 變 0、`[VIPLE-INPUT10] over20ms=0`；`[VIPLE-FEC]` 在輕微掉包時停在幾 %（節流關掉後保護比例會升得更高更久，流量約多 16%）。
- **經中繼開場與馬上再開** — 交握 1 秒內、10 秒後退出再開連得上（wss、ws、舊版 client）。
- **手把震動一產生就送** — `[VIPLE-CTRL-FB]` p95 在 1 ms 以下、`wakes` 約等於 `batches`；2D 與桌球擊球各一次。
- **Linux portal 擷取對齊新畫面** — 鎖 30／40／60 fps 的內容 `[VIPLE-PORTAL-CAP] ageMs` 平均 1.5 ms 以內；連續兩場、常駐圖示都正常。
- **Linux 單顯卡 VR 協力補幀改用 CUDA** — `cuda=1`、15 秒後不自動停用；編碼器探測第二場起 `source=memory／disk`；Proton 遊戲約 2～3 秒結束。
- **桌面 client 的影片與檔案** — 影片控制列 `panel=` 暫停時 1～2；封面、縮圖、重新命名與 Steam 帳號選單的文字；傳檔的 log 沒有檔名；`media_dirs` 填連結時不分享。
- **Windows 更新與安裝** — 服務模式自動更新、確認期間執行安裝程式、登出、斷電一次與兩次、2.1.139 連續升級兩次、安裝後升級再移除（不可在開發機做）。
- **Intel 主機換碼率不重建** — HEVC 1080p60 跑 10 分鐘，`rebuilding the encoder at` 要是 0 次、`the encoder failed after an in-place change` 不出現；中途改幀率畫面不停。UHD 770、Arc、10-bit 沒有硬體可驗。
- **補幀與螢幕的節拍** — 179.8、143.9、119.9 Hz 這類螢幕開補幀 5 分鐘：`capture rate hint` 有值、主機實際送 89.89 而不是 90、Pacer 丟張接近 0、延遲不會慢慢變長；
  240 Hz 螢幕補幀與真幀各亮兩格；外推模式暫停再恢復不閃舊畫面；10-bit／HDR 補幀的漸層沒有色階。
- **搖桿與絕對座標滑鼠不等重送** — 加往返 40 ms、掉包 1%：`[VIPLE-INPUT] axes and pointer:` 的 unreliable 遠大於 edges，按鍵次數不少、停手回中、點擊位置對；控制連線斷 1 秒再恢復狀態接得回來。
- **開場更快** — 區網驗過（交握 5 ms、`5 request(s)`）。差：外地連線 `[VIPLE-RTSP] handshake took` 150 ms 以下；經中繼要是 `0 request(s)` 而且開得起來；連 2.1.139 的主機也要開得起來。VR 開麥克風時 `LiStartConnection returned` 到 `exec begin` 小於 30 ms。
- **主機設的最大位元率** — Windows NVIDIA 主機設 20000、client 要 80 Mbps，實收不超過 20 Mbps（以前不生效）。
- **其他** — `controller = disabled`；`address_family = both` 配 IPv4 的 `bind_address`；主機憑證重建後四種 client 都能「重新配對」；Android 12 以上 PlayStation 手把的燈號。

### 2.1.194 這一批（瀏覽器串流的審查修正）
- **碼率與輸入佇列** — 換基地台或換網路後幾秒內回到原本的碼率；換網路後重新開場；貼 100 行以上同時動滑鼠，字不漏、滑鼠不停；1% 掉包時聲音與補幀的向量還夠用；
  WebRTC 接通的那一刻按住方向鍵再放開，主機上不可以卡住。
- **斷網時按住的鍵會放開** — 鍵盤在 CachyOS 主機驗過（斷線 0.3 秒內放開、恢復後不補按）。差：滑鼠、手把、遙控頁。
- **補幀停用會說原因並改收完整張數** — 車機與 host 各開一場補幀：靜止桌面、遊戲都不可以誤判成沒有向量（log `blend off no-vectors`）；真的停用時狀態面板有原因。
- **沒有 Opus 解碼器的瀏覽器改收 ADPCM** — Safari 26 以前的 iPhone：經入口與直連都有聲音；靜音開關、切到背景再回來。
- **手機版面** — 有瀏海的手機直式與橫式：按鍵列都按得到，捲動時不會誤按。

### 2.1.194 這一批（其他）
- **Linux 虛擬鍵盤不再重送按著的鍵（§INPUTTINO-REPRESS）** — 按住 2.5 秒主機只收到一次按下、一次放開（驗過）。差：真的打字時按住會連續出字；玩遊戲連打 1 分鐘沒有卡住的鍵。

### 2.1.193 這一批（全程式審查的修正，看程式碼找到的，多半還沒上機）
- **驗證器 App 配對瀏覽器（規格第 3 節）** — 設定、用 6 位數配對、檔案權限（只有 SYSTEM 與管理員）、重啟服務後檔案還在都驗過（Windows 主機）。
  差：重啟後再用 6 位數配對一次；同一組數字用第二次要被拒；手機與車機跳數字鍵盤；相容版頁面用 6 位數配對。
- **自動接回改試主機的所有已知位址（頭盔平面串流、Android）** — 桌面 client 驗過（區網被擋 5.5 秒後改走 Tailscale 位址接回）。Android：串流 30 秒以上後從家用 Wi-Fi 換到手機熱點（Tailscale 開著）；
  經中繼的場次、螢幕逾時設 15 秒、選檔畫面開著時斷線。頭盔的平面串流見 C 節場次清單場次 3。
- **Android 音訊重建失敗後會再試** — 串流中重啟 audioserver，聲音要恢復。
- **KMS 游標、portal 換格式** — 接兩台螢幕時游標移到另一台，client 不會誤鎖滑鼠。

### 2.1.192
- **接通太快時操作說明再留 4 秒（§TIPS）** — Pixel 5 錄影看過，原本只閃 0.4 秒。看 Android 的系統小提示、桌面 client 左下角的浮層（log `keeping the tip on the stream`）、瀏覽器頁面下方。

### 2.1.189 這一批
- **KWin 換模式不重建虛擬螢幕（§KWIN-MODE-INPLACE）** — 換更新率開場走 `path=inplace`、換模式 0.1～0.2 秒，驗過；有一場建立虛擬螢幕本身等了 6 秒（KWin 關實體螢幕）。
  差：120 fps 達得到、游標與輸入座標正常；結束後 3 秒內換解析度重連，實體螢幕不閃，結束後恢復原狀。
- **FFmpeg `spatial-aq`（§NVENC-FFMPEG-AQ）** — 只有設定檔寫了 `nvenc_spatial_aq` 才送。差：走 FFmpeg 那條路量 VMAF 與編碼時間。
- **主機換版後網頁自己重新載入、斷線期間的紀錄補送** — 瀏覽器模擬驗過。下一次換版時，開著的分頁點遊戲要先重新載入再接著開。
- **Safari 走直連、切到背景再回來（2.1.190）** — 用假的瀏覽器驗過。差真的 iPhone（iOS 18 以上、補幀關）：log 有 `rtc=worker`、`[page] video-source rtc`，來回時間下降；
  切到別的 App 10 秒與 2 分鐘再回來要自動接回、不黑畫面。

### 2.1.188 這一批
- **轉場時隨機顯示操作說明（§TIPS）** — 頭盔的啟動畫面說明見 C 節場次清單場次 1。差：手機接鍵盤、接手把時列的內容對；Quest 沉浸式畫面看不看得到 Toast。
- **補幀細線（§VR-SYNTH-LINE）** — 桌球左右移動頭看桌面中線與球網；揮拍時看手旁的背景有沒有被帶著走。
- **AV1 掉包後不送關鍵幀就恢復（§VR-AV1-RFI，預設關）** — 見 C 節場次清單場次 1。

### 瀏覽器串流（§BROWSER）
- **桌面項目裡的遊戲自動鎖滑鼠（2.1.188，§BROWSER-CURSOR）** — Windows 主機開 Desktop、瀏覽器用視窗模式，自己開一款視窗遊戲：點畫面會鎖，
  開選單約 0.5 秒後放開，再點又鎖；讀取畫面不會反覆放開。看 `[VIPLE-BROWSER] cursor`。CachyOS 的 KWin 擷取應該是 `unknown`、行為不變。
- **快捷鍵與左下角提示（2.1.188）** — 模擬環境驗過；真主機上 Alt+F4 會跳串流控制選單也驗過。差：看提示在遊戲裡會不會礙眼、
  點開始選單的電源圖示、`Ctrl+Alt+Shift+V` 貼中文。
- **切全螢幕佔滿、不重連（2.1.187）** — 瀏覽器模擬驗過。差：真的電腦選「依螢幕比例」，視窗開場再切全螢幕，狀態面板要顯示螢幕的解析度、沒有黑邊；看高解析度下的張數與碼率夠不夠。
- **直連的碼率上限、90／120 張、關鍵幀分散送出、向量送兩份（2.1.186）** — 模擬掉包與 64 KB 緩衝都驗過。差：真的 GPU 桌機瀏覽器連主機玩遊戲，看 `[page] shown=` 的 `lost`、`gap` 與 `[rate]` 的 `loss`；殘影有沒有變少要用眼睛看
  （換幾種混合方式離線比過，沒有比現在好的，所以沒改混合本身）。
- **車上還沒看的** — 自動碼率、補幀（`[page] blend ok|off`）、斷網後退出、手把直接接車。

### 戴上頭盔的場次清單

同一場能一起做完的放一起；每項寫做什麼、看哪行 log、什麼數字算過。有準備條件的先準備。

#### 場次 1：頭盔＋Windows 主機，雙顯卡桌球（正常一場，再做退回單顯卡一場；先準備 `vr_fruc_srv` 開／關各一場，並把桌球與 SteamVR 開好）
- 先打一場正常桌球：`[VIPLE-VR-BUFFER]` 10s 的 `lag2`、`shed` 與 `[VIPLE-VR-MTP10]` 行尾 `seg p50 … g2l` 要對得上，`shed` 不會一直增加、`g2l` 偏高的那幾段不是每張都多一格，動作不再一直多一格（2.1.205）。
- 退回單顯卡後看球網上緣與桌面中線：`[VIPLE-FRUC-SRV]` server 10s 的 `gpu_ms` 增加小於 0.15 ms，淡色細線不中斷（2.1.205；CachyOS 的單顯卡場次也同看一次）。
- 戴著打 15 分鐘桌球：半速補幀順不順、手把與球拍跟不跟手、拋球、開場物件不閃；中途拿下頭盔 20 秒再戴回；卡死看 `[VIPLE-WD]`，兩眼錯位看 `one_eye_jumps` 與 `[VIPLE-DUAL-TAINT]`。
- 遊戲中刻意讓畫面卡一下：頭盔狀態面板的原因列與 `[VIPLE-VR-HUD]` 的 `cause=` 要判對 `normal`、`host-slow`、`link-bad`、`headset-slow`，且不擋視線。
- 低頭看下方狀態面板與 Steam 主畫面：位置在水平正中、俯角約 13.5°、距離 1.8 m，`[VIPLE-VR-HUD]` 欄位正常，字看得清楚、不擋球桌。
- 同一場讓遊戲退回單顯卡重啟：重啟期間 `[VIPLE-VR-RATE]` 不出現自動降半速（沒有 `request div=2`），完成後維持 144 Hz，配戴不覺得頓。
- 打完整場看 `[VIPLE-VR-LATCH]` 的 `controller mode=v2 targetPct=55 est=median` 與 `[VIPLE-VR-MTP10]`：晚到比例比 2.1.79 低（2.1.81 量到單卡全速 0.2～1.7%、雙卡半速 10～14%），配戴平順。
- 捲遊戲頁與設定頁：每段捲動結束的 `[VIPLE-SHELL-SCROLL]` 要 `repeat` 接近 0%、`jerk` 小，沒有跳格感。
- 看介面時把頭轉開或離開前景 1 秒：`[VIPLE-SHELL-VIS]` 印出 `UI panel not visible - UI redraw paused`，看回來立刻有畫面並補最新一張。
- 用控制器開虛擬鍵盤，按 Caps 和 123 頁，各按一個字母與數字：主機收到的大小寫與 `VK_NUMPAD0`～`VK_NUMPAD9` 正確，關掉重開回到小寫 QWERTY（畫面與主機輸入為準，無專用 log）。
- 串流中開虛擬鍵盤拖到別處、關掉再開，正常結束後再開一場：log 依序有 `[VIPLE-VR-KBD]` 的 `keyboard placed at the remembered spot` 與 `keyboard position saved`。
- 正常結束再開第二場：第二場起 `[VIPLE-DEC-PROBE]` 要印 `HARDWARE from a previous session, not probed`，開場比第一場短。
- 補幀來回切換 10 次：畫面不漏格、不閃，介面與控制器（含 SDL 手把）反應正常，接 SDL 手把待機 CPU 下降（無專用 log）。
- 和 `vr_fruc_srv = disabled` 各打一場同款桌球：畫面分塊與左右眼交界不比舊版差，`[VIPLE-FRUC-SRV]` server 10s 的 `gpu_ms`／`cpu_ms` 沒有增加。
- 第一次開同一款桌球約 80 秒量完注視點分塊，下一次再開同一款才會啟用：`[VIPLE-VR-RSCALE]` launch 行有 `foveation needs a larger render; it is raised at the next launch`，下一場 `[VIPLE-VR-FOVEA] tiles:` 出現；一卡一眼與單顯卡各看一次，接縫與跟隨正常。
- 單顯卡桌球用 AV1 丟包：`[VIPLE-VR-LOSS] hold end: IDR … after N ms` 最長小於 80 ms，算圖不大於串流時 `[VIPLE-VR-FOVEA] foveation off` 有出現，關鍵幀加大後定格沒有變多（變差就把 VBV 改回 1.5 幀）。
- 把 `vr_av1_recovery` 設成 `rfi_hold` 再跑真頭盔並注入丟包：跟預設比，`[VIPLE-VR-LOSS] hold end` 的凍結時間與畫質不變差。
- 半速補幀開著玩 VR 場次：`[VIPLE-FRUC-SRV]` 有送向量、收到完整幀率，補不了時看 `reason=` 且不卡住。
- 啟動時的 `[VIPLE-TIP] headset loading screen: tip=…` 說明讀得完、遊戲出現後收掉；雙顯卡過場右下角的字不擋畫面。
- 正常場次不可出現 `[VIPLE-XR-WATCHDOG]`；更新率還原標記讀到一半出錯不可誤刪（正常配戴無法重現，只在頭盔儲存讀取出錯時看）。

#### 場次 2：頭盔＋CachyOS 主機，VR 與平面各一場（先準備 `wait_capture_fence=1` 與 `=0` 各一場、桌球、一卡一眼與反作弊遊戲、一款有選單面板的 Vulkan 遊戲）
- 主機 runtime 開 `wait_capture_fence=1` 與關各開一場單顯卡桌球：開著時 client `[VIPLE-VR-FRAME]` 10s 的 `echoAge p50` 由 34～37 降到約 27 ms、幀率不降、算圖比例沒有因此升階，連續逾時 3 次會自動停用（runtime 統計行 `wait_off=` 看得出來）。
- 平面串流用 NVIDIA 卡跑 H.264、HEVC、10-bit、HDR：`[VIPLE-FLAT-NVENC] path=native reason=ok`，向量有送；AV1 不支援時照規則退回、差網路中途調碼率不送關鍵幀、開不起來時退回 `path=ffmpeg`。
- 一卡一眼場次讓擷取 socket／NVENC 第一次失敗或中途收場：`[VIPLE-VR-LINUX] capture socket failed … retrying in … ms` 與 `[VIPLE-VR-DUAL] opening the two encoders failed … retrying in … ms` 的退避次數有限（socket 最多再試 5 次、NVENC 最多再試 3 次），中途停止 50 ms 內結束且不再重試。
- 有反作弊的遊戲用「自動」開場：`[VIPLE-VR-COMPAT] anti-cheat scan … result=found` 與 `[VIPLE-VR-DUAL] decision single … reason=the game ships anti-cheat; automatic does not load the dual-GPU layer into it`，只選一張卡、沒有雙卡。
- 雙顯卡跑一款有遊戲內選單面板的 Vulkan 遊戲：兩眼都看得到面板，`[VIPLE-XR-QUAD]` 的 `other layers` 有列到那層，layer 的 `[VIPLE-DUAL-QUAD] quad layers drawn into both eyes` 有出現。
- 在 Steam 處理著色器快取時結束場次：遊戲起來後被關掉，log 有 `[VIPLE-VR-ORCH] leftover launch: … started after the session ended - stopped it`，下一場正常。
- 先關掉 Steam 再從頭盔開（Steam 被這次啟動帶起來）：要登記監看，不可印 `Steam was restarted during the session`。
- 跳授權的遊戲在主機按接受、頭盔接回、遊戲接上前結束：也要登記監看。
- 收場途中另一台裝置開同一款：舊場次印 `the same title was launched again … not watching`，新的遊戲不被關。
- 桌面開著 SteamVR、沒接頭盔時開場：約 3 秒後印 `[VIPLE-VR-GUARD] SteamVR was open on this computer without a headset - closed it to start this session` 並正常開始；真有別的頭盔（行程名 `vrcompositor.re`）在用時要印 `another headset is using SteamVR` 且不關 SteamVR。
- 同一台 CachyOS 主機也跑尺寸沿用與預建環：`[VIPLE-DUAL-RING] … ones made ahead and scaling` 或 `keeping the … ones and scaling` 出現，沒有配置失敗。
- Linux 主機 19 款先畫進中間貼圖的遊戲已零猜錯、保齡球分工 85～95%；戴著玩幾款並進出 VR 選單：`[VIPLE-DUAL-INTER]` 的 `wrong=0`、`cut` 行的 `not-covered=0`、fps 不降；Moss 進關卡再量分工（標題畫面只有 0.6%），Tilt Brush 裝好也同看。
- CachyOS 白名單 16 款各戴一次：看進到關卡後的幀率與配戴感受（之前 5 分鐘多半停在開場或選單）。

#### 場次 3：頭盔＋Windows 主機，其他遊戲、桌面串流與影片（先準備雙顯卡、PowerBeatsVR／CarX／一款動態解析度遊戲／一款 Vulkan 遊戲／All-In-One Sports VR／PixARK、網路磁碟分享資料夾、家裡轉接器兩條連線）
- PowerBeatsVR 進有影片的畫面、CarX 開影片各一次：兩眼都看得到影片，`[VIPLE-VR-DXVK] shared textures` 的 `open failed=0`、遊戲的 `d3d11.log` 沒有 `OpenSharedResource` 失敗。
- 多跑幾款遊戲收 `[VIPLE-DUAL-VERIFY]`：`result=` 以 `same`、`converged` 為主；注入 `badeye` 仍要得到 `result=second GPU wrong`，再依數字調第二張卡核對的門檻。
- 用 2.0.417 舊頭盔 client 開一場：`[VIPLE-VR-SESSION]` 得到 `codec=hevc`；把 AV1 關掉或換不能用 AV1 的卡再開一場，也要得到 HEVC 而不是 400，log 有 `av1 mode=auto` 與 `codec=`。
- 開一款動態解析度的 VR 遊戲：`[VIPLE-XR-CAP] 擷取環重建（第 N 次…）` 有上限（前 2 次立即、之後每 10 秒最多一次），沒有連續黑畫面。
- 用吃滿顯示卡的遊戲讓擷取變慢：`[VIPLE-VR-CAP] overload on`（SteamVR 路徑）或 `[VIPLE-VR-CAP] runtime 10s: … overload=1`（runtime 路徑）要設起來，結束負載後幾秒內變回 `overload off`／`overload=0`；一般場次 5 分鐘不可誤觸。
- 跑一款 Vulkan 遊戲：兩眼看得到遊戲內選單面板，`[VIPLE-XR-QUAD]` 的 `other layers` 列出實際層；再決定要不要畫圓柱與天空盒。
- 跑尺寸與主機給不同的遊戲與 All-In-One Sports VR 進比賽場景：log 有 `[VIPLE-DUAL-RING] … ones made ahead and scaling` 或 `keeping the … ones and scaling`，換尺寸沿用舊環且沒有配置失敗。
- 用 PixARK 這類會停在桌面的遊戲跑滿 210 秒：`[VIPLE-VR-FOCUS] launched game pid=… has been open for … s without entering VR - telling the headset (k/3)` 只在約 90、151、211 秒各一次、最多 3 次，之後不再提示；照提示結束串流後遊戲約 10 秒內關掉；主機開著 SteamVR Home 也要提示；VR 中結束後 5 秒內重開同款、停在桌面仍要提示；client 顯示 `[VIPLE-VR-FOCUS] host: the game is open but has not entered VR`。
- 用非 16:9 輸出或旋轉螢幕開補幀：`[VIPLE-FRUC-SRV] vector layout: capture … -> encoded … pad … rotation …` 尺寸與補格正確，肉眼看補幀上下／左右邊緣沒有被扯開。
- 白名單 16 款（Windows）各戴一次：看進到關卡後的幀率與配戴感受（之前 5 分鐘多半停在開場或選單）。
- Windows 主機雙顯卡跑幾款先畫進中間貼圖的遊戲並進出 VR 選單：`[VIPLE-DUAL-INTER]` 的 `wrong=0`、`cut` 行 `not-covered=0`、fps 不降。
- 頭盔的 2D 桌面開主機協力補幀：補不了時看 `[VIPLE-FRUC-SRV]` 的 `reason=`，正常要收到完整幀率。
- 遇到第二張卡記憶體不足、錯誤或無回應（或注入故障）：頭盔的提示文字要對上 `[VIPLE-VR-DUAL] NOTICE dual-degraded reason=…` 與 NOTICE 6 原因 7～9；設定「啟用」卻被主機協商成單卡時，看 `[VIPLE-VR-DUAL] NOTICE dual-unavailable reason=…` 與 `[VIPLE-VR-DUAL] host chose single GPU despite Dual-GPU VR=On (reason=…)`，文字要說「用一張卡」而不是相反。
- 家裡有轉接器、兩條都送且上行有負載：`[VIPLE-VR-LINK] 10s` 兩條都有流量，`[VIPLE-VR-ABR-FAST] 10s` 的 `cap` 高於 75000、沒有頻繁 `shared radio fallback`；`[VIPLE-VR-RADIO-BUDGET]` 的降／退回／保留事件合理，`[VIPLE-VR-LINKCAP]` 有 `blip tolerated`（不是馬上停送）；有線單連線有負載時逐級放寬、很差的 Wi-Fi 會停送、恢復時乾淨（已知有線加很差的 Wi-Fi 開場會先衝高約 10 秒）。
- 把分享資料夾放在網路磁碟，開影片模式看縮圖、轉檔與跳轉：縮圖出現、轉檔有第一段、跳轉可用、指到外面的連結被擋；主機 log 有 `[VIPLE-MEDIA-XCODE] start`／`end … reason=done`，外面的連結出現 `[VIPLE-MEDIA] file denied` 或 `[VIPLE-MEDIA-XCODE] denied`，沒有一直 `thumb unavailable`。
- 用「自動」解析度開桌面串流、用主機名稱連線：在家看 `[VIPLE-LAN-PREF] … reachable on the LAN - using it instead of the VPN address` 走區網，切到外網再看走 VPN 位址；影片模式能播分享檔，串流中自動接回要看到 `[VIPLE-VR-LAUNCHER] child: the stream ended because the network was lost` 與 `host is back`（含 `another address: LAN`／`VPN`），換網路後接得回來。
- 影片模式切換畫質途中按結束，再開同一部片：要從關閉前的位置續播（log 有 `[VIPLE-PLAYER] quality -> … at N s`，續播位置不是 0）。

#### 場次 4：頭盔＋Windows 主機，Steam 更新、自我更新與殘留啟動（先準備：有待更新內容的遊戲、另一台電腦佔用同款遊戲 Steam 授權、更新檔）
- 讓 Steam 正在更新遊戲時開場再提前結束，下一場開桌球：log 有 `[VIPLE-VR-ORCH] steamvr left over from an earlier launch: stopped`，且 `[VIPLE-VR-DUAL]` 仍維持雙顯卡。
- 用另一台電腦佔用同款遊戲的 Steam 授權留下「被佔用」對話框，下一次從頭盔開：20 秒沒反應後 log 有 `[VIPLE-VR-HOLD] Steam is not reacting to the launch and an earlier dialog … was never answered - restarting the Steam client`、`restarted Steam client (started=…)`、`resent … after restarting Steam (ok=…)`，只重開一次；重開途中從頭盔取消要馬上結束。
- Steam 用戶端開著並佔用主機 `vr` 資料夾內的 runtime 檔時更新一次：更新 log 有 `vr files held by the Steam client` 與 `- will replace vr\ in place`，更新後檔案完整；再用 NSIS 安裝程式重測同一情境。
- 挑一款 Steam 有待更新內容的遊戲從頭盔開：超過 180 秒仍不放棄（上限 20 分鐘），頭盔顯示「Steam 正在更新這款遊戲」；log 有 `[VIPLE-VR-HOLD] Steam is busy with … before it starts the game - … waiting (up to 20 min)` 或 `Steam failed to launch the game while it is updating`，更新完自動重送一次並印 `Steam finished updating the game`（`resent` 或 `sent … again`）；等待時按停止馬上結束。
- SteamVR 沒開時開一款要更新或處理著色器的遊戲，準備途中結束：log 依序有 `[VIPLE-VR-ORCH] leftover launch: … watching for up to 20 min`、`started after the session ended - stopped it`、`quit the SteamVR it started`；等待期間開新場次時 SteamVR 不被關（`step=quit-settle … aborted (stop or new session)`）。

#### 場次 5：Steam Frame 頭盔與 Android 眼鏡（提示、安裝、熱點；先準備 Android 眼鏡、Steam Frame、Windows 與 CachyOS 主機各一台）
- Android 眼鏡 VR 場次請主機送一則提示：畫面跳出文字，結束場次不當掉；Android log 不可出現 `[VIPLE-VR-NOTICE] unknown code=`。
- Steam Frame 上用主機強制關掉離開 VR 後卡住的遊戲：頭盔顯示「遊戲沒有正常關閉，已幫你關掉」，host log 有 `[VIPLE-VR-GAME-STUCK] the game did not close after leaving VR`；桌球從選單正常離開不可出現。
- 頭盔版本建好後在 Windows 與 Linux（CachyOS）主機各開一場：`[VIPLE-VR-HOTSPOT] sent hotspot info … channel=` 進場後定住不再反覆變（最多開場由 0 變一次），client 不重開加入流程；主機 log 的 `[VIPLE-VR-HOTSPOT]` 不可在場次中一直 `hotspot moved`。
- 頭盔上另放一個指向同一啟動器的非安裝程式捷徑，更新一次：安裝輸出要有 `Steam shortcut already present (ours; other VipleStream shortcuts are left alone)`，另放的捷徑 exe 與名稱都不變。
- 用比主機新的頭盔 client 看主機清單：較舊的主機要有標記與說明（沒有專用 log，看畫面）。
- Linux 主機用 Intel 網卡加入頭盔 6 GHz 熱點：目前會回 `[VIPLE-VR-HOTSPOT] … cannot use the 6 GHz headset hotspot … asking the headset to switch its hotspot to 5 GHz` 並暫停；要換成核心允許的網卡再試，或先做到影像只走一條再重量 5 GHz（`kSwitchToHomeChannel`，預設關）。

#### 場次 6：外網、Tailscale 中繼與在外面長場（先準備外網線、Tailscale 中繼一次、12 Mbps 以上影片、開著熱點直接串流）
- 外網 VR 場次用丟包少但補包頻繁的線路：主機 `[VIPLE-VR-ABR-FAST]` 先有 `ramp reason=hitch-try`，接著 `hitch try passed:`，`[VIPLE-VR-ABR-FAST] 10s` 的 `target` 離開下限往上，不是一直卡在 `block=hitch-try`。
- 頭盔經外網播 12 Mbps 以上的影片（含 180°／360°）：畫面下緣會出現緩衝說明，`[VIPLE-PLAYER-BUF]` 的 `hold`／`resume` 次數有限、每次 `hold` 最長 30 秒，音軌缺口有 `playing silence`，跳轉一樣快、影音差在容忍內。
- 外網讓 Tailscale 掉到中繼一次，瀏覽器、Android、Windows client 各看一次：主機 log 有 `[VIPLE-TS-PATH] peer … relay -> direct after …s`；Android log 每 3 秒一次 `[VIPLE-TS-PATH] host punch -> Result=… Path=relay`，直連後停（最多 30 秒）；Windows 有 `host punch requested -> …`；瀏覽器有 `asking the host to keep the Tailscale path direct`；Windows 版也要找得到裝在別處的 Tailscale（`[VIPLE-TS-PATH] watching …`／`status ok`）。
- 沒有串流、只開主機清單或影片模式時讓 Tailscale 掉到中繼：主機 `[VIPLE-TS-PATH] punch for … (a paired client is active, no session): on relay region=…, restun + ping` 約每 20 秒按節奏出現，接著 `relay -> direct`；打不通的線路本來就只走中繼。
- 在外面玩 30 分鐘以上：`[VIPLE-VR-SYNTH] slots 5s` 的 `synth gpu` p50 不要一直升（約 4 ms）、半速長場 `[VIPLE-VR-MTP10]` p50 不越拖越長；20 Mbps 以上看 `[VIPLE-VR-ABR-FAST] 10s` 的 `cuts=`、`qp=` 與 `qpGate=` 不持續惡化。
- 外網打桌球 20 分鐘：`[VIPLE-VR-LINK] hold 10s` 的補包、`[VIPLE-VR-REPAIR]` 與 `[VIPLE-VR-RATE]` 半速升降不來回震盪；`[VIPLE-VR-FECSTAT]` 不一直升高。
- 開著頭盔熱點直接串流時：`[VIPLE-VR-HOTSPOT] streaming adapter hotspot paused for this session` 出現，結束後 `streaming adapter hotspot restored`（先確認頭盔不是靠熱點上網）。

### Windows client（開發機）

- **主機協力補幀三倍（§FRUC-SRV-3X）** — Windows（D3D11、Vulkan）、Linux、Pixel 5（90 Hz）都實跑過，向量每張都用上，退回一般補幀時主機改回 1/2。
  差：順暢度與邊緣瑕疵用眼睛看；不支援改幀率的舊主機；Android 退回一般補幀、144 Hz 的平板。
- **硬體解碼器卡住時乾淨結束（§DEC-ABANDON-EXIT，2.1.106）** — 正常結束回歸過；卡住的情況重現不了。等那台外部電腦更新後看匿名 log：不再有 `previous exit was unclean` 接在 `decoder thread did not stop` 後面。
- **結束串流後馬上再點同一個 app 會失敗，Qt client 直連（LD-020，§RESUME-STALE）** — 主機回「沒有執行中的 app」時，client 會自動改送一次 `/launch`；這條分支還沒在實機觸發過。驗：開發機 client 從介面（不是命令列）結束串流，3 秒內再點同一個 app，log 應有 `[VIPLE-RESUME] … retrying as /launch` 且正常開場。
- **補幀渲染器修正（R059／R064／R067）** — 差實機：低延遲模式畫面不倒退、有黑邊時向量對齊影片區域、NVIDIA 光流失敗不卡死、swapchain 失效自動重建（`[VIPLE-VKFRUC-SWAPCHAIN]`）。
- **2D 補幀幀與真實幀放大一致** — 驗：開發機對 Windows 主機開補幀並放大，比兩種幀的畫面。
- **MP-QUIC 由失敗紀錄重建替代路徑（§Q-RECOVER-DEADIF）** — 同一張網卡往兩個替代位址的路徑輪流斷線時，不應再漏掉其中一條。差：一場讓替代路徑反覆斷線的多網卡場次。
- **12-14 獨立審查修正（§REVIEW-1214）** — TCP／TLS 半開時中繼不可卡死（改幀率失敗退回上一個幀率已驗）。差：非 pcvr 的 VR 場次、relay 執行緒自己卡在 send、TLS 半開，都沒跑過；Linux 建置。
- **經中繼串流（§RELAY-PLAN）** — 對 Windows 主機跑過（UDP，零掉幀）。差：經外網 WebSocket（Cloudflare）加動態畫面、高碼率看丟幀。
- **檔案分享改用持有的代號開檔（2.1.119）** — 頭盔播放、跳轉與擋下指到外面的連結都在主機上驗過。差：帶「重複資料刪除」的磁碟區上的影片照樣能播（手邊沒有這種磁碟）；網路磁碟當分享資料夾時照樣能列、能播。
- **經中繼結束遊戲與核對 QUIC 憑證（2.1.118）** — `/launch`、`/resume`、`/cancel` 改在背景等 30 秒；中繼有 TLS 時照樣核對指紋。只有單元測試。驗：經中繼結束一款收很慢的 VR 遊戲不可報失敗，期間另一台查主機狀態要有回應；`wss` 中繼開場 log 有 `using the fingerprint from the relay response`。
- **2D 游標與鍵盤** — 驗：游標的 I 形、在螢幕邊緣、HDR 下的樣子；頭盔鍵盤中英切換。
- **檔案管理跨磁碟區搬移（§MEDIA-XVOL、審查 R047）** — 程式路徑與 Linux 主機端已驗。差：在 client 介面實際操作——第一個檔被別的程式開著的資料夾（要回報「來源未變」、不留兩份）；大檔移動途中取消、含唯讀檔的資料夾、正被播放器開著的影片；`.lnk` 捷徑當一般檔複製；資料夾裡有符號連結或 junction 時事先拒絕並說出是哪一個；Linux client 的 `renameat2` 分支；Windows 主機在兩個磁碟機的分享資料夾之間移動與取消。
- **client 審查修正：封面與 log 上傳** — 封面抓取（改成先寫暫存檔再改名）、縮圖快取、log 上傳的收尾，要在沒有快取的主機上看一次。
- **輸入停頓看門狗減少誤報（LD-040）** — 開發機 client 兩場共 6500 個樣本 `[VIPLE-INPUT-WAKE] late=0`（12-21）。剩：從下一批匿名 log 判斷 SDL 有沒有真的漏叫。
- **音訊狀態回報與自動重建（LD-038／LD-007）** — 頭盔與 Windows client（靜音、有聲、QUIC）已驗。差：QUIC 上音訊真的掉包時分類成 `lost`、已發佈的 2.1.1 client 連新主機。
- **匿名 log 兩批修正（12-12～13）** — 重開的退避（1、5、30 秒）與選 GPU 的規則有離線測試（`audio_retry_policy`）。差實機：串流中拔掉或停用音訊裝置，看真的會重開；用內顯主機開補幀，看選到的 GPU。
- **螢幕接到另一張顯示卡時改用較慢的畫法（§DXGI-ADAPTER-FALLBACK，2.1.77）** — 已改成自己查螢幕接在哪張卡，查不到就逐張卡試，不再整個放棄 Direct3D 11；接拔螢幕造成的輸入停頓也會標 `displayChange=1`。差：混合顯示卡筆電接上外接螢幕後仍用 D3D11，log 有 `[VIPLE-D3D11] display adapter`；改解析度時輸入停頓的 log 有 `displayChange=1`。

### Linux client 或主機

- **client 審查修正：Linux（§REVIEW-1215）** — `vkfruc.cpp` 在 NVIDIA 上硬解、軟解、主機協力三種都正常（2.1.167）。差：DRM 直接輸出、VAAPI（要 AMD／Intel），overlay 重新配置與 submit 失敗的分支。
- **審查修正批次 E 的 Linux 繪圖路徑（§REVIEW-1213）** — plvk 場次正常、第一幀沒有自鎖（2.1.168）。差：DRM 直出、VAAPI／軟體解碼時第二張 acquire 失敗要能重建（H20）。另：主機協力補幀的預設碼率沒實機比對數字。
- **伺服器審查修正：Linux 主機（§REVIEW-1215）** — 還沒驗：portal 擷取缺 `size`、Vulkan 編碼選卡與 descriptor 環、PulseAudio 改 threaded mainloop、托盤選檔、螢幕喚醒逾時。
- **Linux 套件安裝腳本降權（§REVIEW-1213 L-ROOT／L-BUILD）** — 容器內已驗。差：真機上用 sudo／pkexec 走一次主機自我更新、RPM 安裝。
- **Linux 可攜安裝** — 驗：實機用 sudo 完整安裝一次，舊版留下的 root 擁有的 `~/.config` 要還給使用者（容器裡已驗；.deb 的 postinst 沒有這段）；sudo 安裝後的檔案擁有者、換版失敗後可重試；在指定發行版以外的容器各跑安裝、啟動、移除。
- **Linux 桌機當 client／主機** — 驗：按住左鍵時斷線、螢幕清單是否空白。
- **Linux 其他** — 驗：主機被別台佔用時桌面模式的接管對話框；client 與主機 log 上傳各一份。
- **Linux 擷取連續匯入失敗時自己重建（§CAP-HEAL）** — 單元測試與正常場次都沒問題，真的失敗還沒遇過。驗：內顯接螢幕＋NVENC 的主機，8-bit 場次在 `step=cpu-copy` 之後有畫面，10-bit 場次重建 2 次後停止。
- **RIFE／NCNN 補幀移除之後（§NO-RIFE，2.1.94～95）** — 一般補幀的 shader 改成預先編好的 SPIR-V。NVIDIA 的 Windows 與 Linux client 都驗過（12-21：管線全部建立、兩倍與三倍、主機協力、舊的 `--fruc-backend ncnn` 照樣開得了）。
  還沒驗：AMD、Intel 顯示卡的 client（沒有光流，走區塊比對）畫面與移除前相同；這類顯示卡現在固定用最輕的一階運動估計（移除前常態是 RIFE），有機器時比較畫面再決定要不要提高。
- **Windows 的 Vulkan 渲染器做主機協力補幀（§FRUC-SRV-VK-WIN，2.1.95）** — 原本選 Vulkan＋主機協力時那一場會被改走 D3D11。開發機 RTX 3060 驗過（向量 300/300 都用上、補幀 0.24 ms）。
  還沒驗：AMD、Intel 的 Windows client。

### Android

- **Android 補幀還沒看的** — 2.1.27 與現在的總延遲沒有直接比過；Vulkan 補幀後端 2.1.154 起兩張平均排開（Pixel 5 驗過），延遲跟 GLES 比沒量過。
- **Linux 主機用 AMD／Intel 編碼時，中途改幀率與碼率（§FPS-CHANGE-LINUX／§ABR-REBUILD）** — 這些編碼器只在開啟時讀幀率或碼率，改成重建編碼器。軟體編碼（同一條路）已在 CachyOS 驗過：升降碼率、上限、40 改 60 都正常。差：在 AMD 的 Linux 主機上各改一次，看 log 的 `rebuilding the encoder` 與實際碼率。
- **Android 補幀起不來改要全幀（§FRUC-FULLFPS-ANDROID／§FPS-CHANGE）的其餘路徑** — 差：VR 半速、Linux 建置、PyroWave 的補救（眼鏡與 Quest 見 E 節）；Qt 被動補幀改幀率時會重建編碼器，要看 Linux 的 v4l2m2m 換參數集會不會出事。
- **MP-QUIC 場次改用證明認人（§Q-SESSION-TOKEN，2.1.115）** — 新舊 client 連新主機、證明綁憑證都驗過（Android、Windows）。差：同一個對外 IP 的兩台同時用 MP-QUIC 串流；完全沒有場次證明的舊版（2.1.27）連線並重連，仍要走 QUIC。
- **Android 檔案傳輸** — 驗：模擬器收送小檔與 200 MB，主機開 debug log，看以前的 SSL 錯誤會不會重現。
- **Android 配對與權限** — 驗：全新裝置 PIN 配對；一般與管理員兩種已配對裝置呼叫 `/steamswitch` 的回應碼（沒有憑證的已確認擋在 TLS 握手）。
- **Android 問題回報與其他** — 驗：回報的冷卻、被擋時保留輸入（不要真的上傳）；滑鼠累計封包有計數；冷啟動與捷徑寫入次數。
- **結束後馬上再開場（§RELEASE-GATE）** — Pixel 5 已驗。差：等待時按返回（2.1.187 起手把的 B 也可以，log 有 `left before the stream started`）、主機延後處理 `/cancel` 超過 30 秒、Quest、Qt 結束後馬上再開。

### 主機其他

- **2.1.76～2.1.77 沒走到的路徑** — 場次開始時補送還按著的鍵與滑鼠鍵；主機切顯示模式被拒時改試別的模式，同時有虛擬螢幕與 HDMI 預設音訊；向量格對齊（擷取與編碼尺寸不同、旋轉、Linux 軟體上傳）。
- **主機端修正（R022／R086）** — 一般場次沒有誤報，但還有一條修正沒實際走到：VR 單一路徑送出卡住會有期限（`[VIPLE-BCAST-STALL] … vr … frame(s) cut`）。
- **第二意見審查的修正（§REVIEW-1215 SV）** — 還沒驗：Linux 實機的 KMS／portal 擷取與 EGL 設定檢查；絕對座標滑鼠快速連點左鍵後右鍵長按仍有效；檔案上傳收尾寫入失敗要回報錯誤。
- **伺服器審查修正：其他** — 還沒驗：只走 QUIC 的場次控制串流合併；檔案傳輸雙向與超過 30 秒才收完的上傳；PrintScreen 鍵；熱點同名設定檔對不上時沿用；nvprefs 的 0 byte／解析失敗改名 `.bad`，以及未提權執行後再以服務執行；雙卡 layer 的 route A／B 與 `vkGetFenceStatus` 鎖；頭盔場次的 HOLD 重連與定位呼叫的時間基準。
- **啟動途中被要求停止要快點結束（LD-005，§STARTUP-STOP）** — Windows 停服務與 Linux 的 systemd stop 都不到 1 秒結束。差：換主控台工作階段與自我更新這兩種情況（應判 `kind=stop-requested … upload=no`）、UPnP 探索進行中才被要求停止（最多再等 2 秒）。
- **主機自我更新的提權強化** — 驗：`update_e2e.sh pre` 通過；單獨執行時不按 UAC 會在換檔前取消；服務裝在含空白的路徑，更新後仍是 Running。
- **主機網頁介面** — 驗：新開關能存、詢問卡、手動上傳連按兩次不卡、疑難排解頁、問題回報的彈出視窗被擋時有提示、常駐圖示的回報選單。
- **要求的解析度套不上主機顯示器（LD-012）** — 四個缺口都已補上：模式表對齊、失敗後重試、裝置未啟用先開拓撲、改試別的模式最多等 10 秒。差：失敗時看 `[VIPLE-RES] dd mode apply failed …`，不再原樣送出或直接失敗。
- **檔案上傳的收尾（§XFER-CHUNK）** — 服務正常結束時會主動收掉進行中的上傳，client 網路斷掉後舊連線也不再佔住約 300 秒，並可由新連線接手分段上傳。差：服務結束時上傳被收掉、client 斷線後換連線接手一次分段上傳。
- **控制連線與傳輸的已知缺口（2.1.76）** — 三個都已做：relay 的 UDP 隧道送出有期限、主機送檔給 client 改用使用者身分讀檔、加密控制訊息解不開一則不再收掉整場。差：分別確認這三種情況都照新行為走、不再卡住或收掉整場。

### 順手看到再驗（影響小或觸發條件很少見）

- Android 外接螢幕開不起來、退回手機畫面時清掉殘留的長寬比（§ASPECT-1610）：只有這條失敗路徑會走到（外接螢幕中途拔掉是直接結束串流），沒辦法正常觸發。
- 主機 log 的系統錯誤訊息改成 `<類別>:<數值> <UTF-8 訊息>`（§LOG-ERRMSG-UTF8，2.1.87）：單元測試在繁中 Windows 上實際轉過；host 的 log 整份是合法 UTF-8，但還沒遇到一行真的系統錯誤（例如影片播到一半關掉的 `[VIPLE-MEDIA-XCODE] end … reason=`）來看。
- 結束後馬上再點同一個 app，Android 直連（LD-020）— 手動連點重現不了，要在主機端注入延後處理 `/cancel` 才驗得到；以單元測試為準。
- VR 場次中螢幕數真的改變時的那行紀錄（LD-011）— 用虛擬螢幕的主機測不到，只影響診斷。
- 主機剛睡醒或探測途中睡著時的等待與重探（§PROBE-SLEEP）：實際睡眠喚醒後開場都一次成功，`[VIPLE-PROBE-SLEEP]` 那條路沒走到。
- Linux 平面主機向量：裝置連續失敗後重建（§FLAT-MV-SESSION，`rebuilding the Vulkan compute device`）沒被觸發；當初裝置為什麼壞掉也沒找到，再發生時看新加的 VkResult log。
- Linux 虛擬螢幕建立途中停止 server：螢幕會還原已驗，只差沒看到 `not created: aborted (server stopping)` 這一行。
- Linux 探測快取：`linux adapter identity unavailable` 的各種原因沒在實機看到。
- VR 延後挑影像（§VR-LATCH-HZ）：144 Hz 已驗，120 Hz 以下應維持不變沒在頭盔看。 12-22 查明：頭盔的 runtime 只列出目前的更新率（`display refresh rates=[144.0]`），場次中要求 120 Hz 一定被拒，所以無人場次切不過去；要驗得先在頭盔的系統設定改成 120 Hz 再開場。
- Android 設定頁切「解鎖所有可用影格速率」後留在原處（§SETTINGS-SCROLL）：觸控已驗，方向鍵的焦點沒驗。
- Android 設定頁：沒有 USB host、沒有觸控、沒設定 log 收件端的裝置上整類消失的情況沒實機看。
- 雙顯卡接手：`bhang` 12-22 在真頭盔驗過（3 秒後第一張卡接手兩眼、頭盔收到提示、場次不中斷，137 fps）。剩 `balloc`，要換場景才觸發得到。
- 第二張卡的顯示卡錯誤（Xid）先等 6 秒讓第一張卡接手：模擬的 Xid 直接重開、不經這段等待，真的 Xid 出現時才看得到。
- 頭盔狀態面板：有一場 `changed (graphics cards)` 在同一秒印了兩行。
- 影片模式驗證主機憑證（§VR-PLAYER-PIN）：測試全過，頭盔用的 GnuTLS 版 FFmpeg 沒單獨跑。
- transform feedback 分眼（§DUAL-XFB）：第二張卡的命令沒疊 validation layer 檢查過。
- 編碼器重建當下剛好顯示器重新初始化的情況沒驗。
- 審查修正的罕見分支沒跑到：pyramid 的 shader（預設不啟用）、雙卡 layer 的 `MapMem` 長度與 shader 銷毀、Linux 可攜版更新切換失敗、QUIC 憑證產生失敗的清理。
- SteamVR driver 重連後 `server_stale` 歸零：修法看起來正確，等頭盔場次驗過再收。
- 輸入統計加鎖（H2）、場次閘門先解鎖再釋放（H3）：只靠靜態核對，競態沒有重現過。
- 補幀渲染器不畫過大的解碼幀（H5，`[VIPLE-VKFRUC-SIZE]`）：正常串流沒有誤丟，主機中途送較大畫面的情況沒辦法重現。
- VR 卡住提示的非繁中譯文沒有人審過。
- xr_capture 重新連上的 COPYING slot、NVENC 裝置遺失偵測（U047#4）沒在實機觸發過。
- 開 portal、關 Wayland 的 Linux 建置組合：容器建過，沒有用真的 portal 跑過。
- 批次 B：旋轉螢幕、第二張顯示卡逾時、driver 卸載沒實測；廣播閘門用位址識別，理論上有 ABA 問題。
- 批次 C：Android 與 MP-QUIC 的失敗路徑無法注入，沒在實機看到。
- `--openxr` 的 Windows 建置可以編過，但沒跑過串流。
- Linux 補送 rungameid 時多容許一個啟動編號（T22 審查第 3 條，`§REVIEW-1220`）：要收緊，先抓一份「Steam 沒在跑 → 從頭盔開遊戲」的 Steam `console_log`，看兩個網址是開出一個還是兩個 ActionID。
- 雙顯卡佔位：佔位的裝置先收場後由同行程的另一個裝置補佔（`own_hold_retake_if_vacated`），53 份既有 log 沒有這種順序，沒在實機看到。
- 控制訊息被重放時擋下（R022，`[VIPLE-CTRL-REPLAY]`）：單元測試涵蓋重放、亂序、視窗邊界與序號繞回，沒有在真的連線上注入過重放。
- 主機網頁網路頁的範例改成 wss://：只確認過建置出來的頁面內容，沒有開網頁看。
- 瀏覽器串流在 Mac 上按 Cmd＋字母不再連發（2.1.165）：用模擬的按鍵事件驗過，沒有在真的 Mac 上按過。

## D. 等使用者

### 要你決定

1. **發佈新版** — 目前最新的發佈是 2.1.139；之後累積的修正都還沒發佈。要你明確下令。
   **第三方套件要更新哪些（12-23 評估）** — 建議先做五項：picoquic 補上游修正、OpenSSL 換到有支援的系列、Windows client 的 Qt、Linux client 的 FFmpeg、頭盔版的 KDE 執行環境；
   另有約 22 項小更新可一起排。你說好才動。
2. **安裝主機程式時 Steam 手把驅動改成預設不裝？** — 它會讓電腦信任我們自簽的憑證；現在預設勾選。
3. **VR 場次要不要讓主機螢幕保持開啟（LD-011）** — 平面串流會要求螢幕不關，VR 沒有；要做的話整場 VR 螢幕都會亮著。
4. **螢幕永久不見時，何時放棄存檔的顯示設定（LD-012）** — 現在會一直留著、每次還原都跳過；放棄會影響「螢幕接回來後要不要還原」。
5. **串流中途改幀率時，主機顯示器模式要不要跟著換** — 現在只有下一場才換。降的時候（例如 144 Hz 配 60 fps）畫面間隔不均勻；補幀中途停止時相反：螢幕還是 60 Hz，
   改送 120 張但約三分之一是重複的（10 秒新畫面 788、重複 412；一開始就是全幀的場次有 1193 張新的）。換模式會讓主機螢幕黑一下。
6. **翻譯有缺就擋發佈，要不要改成只擋繁體中文**
7. **CachyOS 桌機要不要開核心當機紀錄（pstore 或 kdump）** — 雙卡場次收場、無線網卡切回原連線後整台停住過一次、沒有堆疊；要管理權限，開了下次才抓得到原因。
8. **確認以下維持現狀、不再追蹤** — 手機熱點省流量、家用 Wi-Fi 碼率上限 75、安裝檔再縮小、熱點閒置自動關、第一次設密碼限本機。

9. **桌面靜止時重複送的畫面要不要再放慢** — 主機編碼與流量會少一些，代價是畫面重新動起來的第一刻可能多等一小段；瀏覽器版已經有做，其他 client 還沒。
10. **桌面 client 有警告時固定多等 3.5 秒才開串流** — 建議改成同一則警告只在第一次、或設定改變後才等。
11. **一個從上游 Sunshine 帶來的問題要不要私下回報給他們** — 我們這邊已經處理。

### 要你登入或動手一次

- **車機瀏覽器實測（§BROWSER）** — 影片與遊戲都串流過。還要看：2.1.181 起的流暢度與延遲、斷網時能不能離開、自動碼率、聲音要不要點一下、多點觸控、行進中瀏覽器會不會被停。
- **車上走不到 WebRTC 直連（§BROWSER）** — 12-23 實車：同一天一場 2 秒接通、另一場每次都逾時，只能走 Cloudflare 的 TCP，延遲較高。家裡沒有 IPv6、路由器上面還有一層 NAT。
  要在兩層路由器都把 UDP 48019 轉給主機（你要動手），或另接 TURN。
- **車機補幀（§BROWSER）** — 車機的顯示卡很弱（Vega 1），還沒量過。開補幀後看主機 log `[page] blend ok <ms>` 或 `off too-slow`。
- **手把直接接車子（§BROWSER）** — Xbox 手把與 Steam Controller 都還沒在車上試過；車機瀏覽器收得到的話延遲比經過手機短。Steam Controller 用藍牙接手機時只送鍵盤滑鼠，要當手把用得另想辦法。
- **斷網時車機瀏覽器整個不能操作（§BROWSER）** — 桌面版 Chrome 斷網時按鈕都正常，沒有重現。再發生時看主機 log 的 `[page] previous page disappeared`，`step=` 是卡在哪一步。
12. **CachyOS 桌機的 Steam 帳號** — Real VR Fishing 的授權合約要本人按；現在登入的帳號沒按過，另一個帳號按過。不急。All-In-One Sports VR 也一樣，可以順便測「Steam 跳對話框時自動切到主機桌面」
   （§VR-HOST-ACTION）：頭盔點它 → 提示倒數 → 主機桌面 → 你按接受 → 自動回 VR。
13. **HITMAN 的隱私權政策** — 遊戲停在主機桌面等人按 Enter、接受政策；接受過一次，之後的「按 Enter」與「偵測到 VR 裝置」才接得下去。
14. **登入主機網頁一次** — 一次看完：登入後 sunshine.log 有 `[VIPLE-AUTH] stored Web UI password upgraded to scrypt`、換頁不卡（§WEB-PW-SCRYPT）；Windows 與 CachyOS 主機的 VR 分頁顯示正確；
    CachyOS 存一次設定，舊的 `vr_dual_gpu_try_unlisted` 等鍵消失（§CFG-RETIRED）；按一次「清除失敗紀錄」。
15. **從主機托盤傳檔案給 client** — 要在 client 選檔：小檔、3 GB 檔（server 記憶體不漲）、中途斷網 10～20 秒（要出現 `resync` 並傳完）、Pixel 9 一個檔；新舊 client 各一次，log 的 token 只能出現前 8 碼。
16. **串流開始與結束的瞬間點主機托盤圖示** — 不可卡死；Windows 與 Linux 各一次，遠端點不到。
17. **向 Microsoft 送 Windows client 的誤判檔案** — 要本人登入；材料已備好。
18. **log 收件端換新版** — `tools/logdrop/Code.gs` 改過（含擋垃圾上傳），要重新部署 Apps Script 才生效，會動到線上服務。
19. **GitHub 專案建 `bug` 與 `from-app` 兩個標籤** — App 內的問題回報才會自動分類。
20. **家裡最外層的數據機改橋接，或把 UDP 41641 轉給路由器** — 雙層 NAT 讓外地連線走中繼，變慢。
21. **頭盔終端機執行一次 `sudo tailscale set --operator=$USER`** — 要密碼；之後在外面連線變慢時 client 能自己修路徑。
22. **喚醒 App 1.1 裝到日常用的手機了嗎** — 沒裝的話要傳安裝檔。
23. **同意主機以你的身分寫上傳檔（R002）** — 要開 Windows 主機的 log 上傳才走得到，目前關閉；開了看 log 有沒有 `as=signed-in user`。

### 戴頭盔看

已合併到 C 節「戴上頭盔的場次清單」。

### 平板、手機、手把

33. **小米平板裝最新版串兩場** — 勾「延展」看上下還有沒有留白（§ASPECT-1610；遊戲下方破圖是遊戲自己用 1920x1080 畫，要在遊戲內改解析度）；補幀跳格：第一場 log 應有 `host 72 -> 60`，第二場開場就是 60 fps
    （§DISP-RATE-WATCH）。連開發機那台主機時 log 要有 `severe=1`、`retry in 300 s`，第二場有 `earlier session on this host`，滑鼠不再跳格（§FRUC-SRV-HOPELESS；測的時候開發機不要同時建置）。
34. **平板接實體鍵盤** — 按住三個修飾鍵連按 S，每次都要切換效能視窗；用一陣子後看 log 有沒有 `[VIPLE-OVERLAY] modifier resync`（§STATS-TOGGLE）。
35. **同意在 Pixel 5 開「自動傳送匿名 log」串一場，或用平板串一場長的** — 驗整場錄製：log 有 `[VIPLE-LOGDROP] recorder started`，內容從開場到結束（§LOGDROP-REC）。會真的上傳一份。
36. **看過 Android 設定頁的新排序與收納後給回饋** — Pixel 5 上是 61 項、收起 42 項。
37. **解鎖 Pixel 5 接上開發機、頭盔放在平常玩的位置 10 分鐘** — E 節手機與熱點的項目會自動跑完。
38. **實體 Steam Controller** — 短按任一鍵再放開、握著確認震動有感覺、控制器睡著時開一場並中途按 Steam 鍵叫醒、不經接收器直連一場、接在 Android 上一場。
39. **Android 捷徑按「確定」同意後要能直接開（§SCUT-TOKEN）** — 不帶碼與帶錯碼會先詢問已驗。
40. **用手機掃問題回報的 QR 碼** — 顯示框 156 px，長網址（450 字元）在一般縮放下可能掃不到；決定要不要放大到約 228 px。
41. **2D 串流中途改幀率** — 無人場次觸發不了，要本人操作一場。

## E. 缺硬體或環境

有那個硬體或環境時才做得了；每條是「硬體 — 要驗什麼」。

- **簽 Steam Controller 驅動 1.0.6（震動轉送）** — 程式寫好、審過、測試通過，但驅動要用系統管理員身分簽章，還沒併進主線（併進去之後主機打包會因驅動過期被擋）。
  簽好之後：併入、三端建置、實機確認 Steam 的震動測試有感覺，切走視窗／拔線／結束場次時會停；舊 client 收不到新訊息。
- **能解鎖的 Android 實體手機** — §FRUC-RATE 串流中的實際更新率（`dumpsys display` 的 `renderFrameRate`、補幀的 `present period`）；行動網路接手；「平衡」節拍在真實面板；PyroWave。
  已知的洞：系統自己把上限壓在 60 的面板會被判成 `game-default`。
- **AMD 顯示卡** — RADV 暫停補幀不黑畫面、硬解加補幀、VAAPI；AMF 編碼器的 level、重建時沿用畫面（§ENC-REBUILD-CARRY）、影片轉檔；平面補幀新 shader 的輸出逐位元不變。 自動碼率改用重建編碼器（§ABR-REBUILD：`needs an encoder rebuild`、`rebuilding the encoder at …`，Linux 的 vaapi 主機同一條路）。
- **Intel 主機** — 影片轉檔的 QuickSync。
- **Linux 的其他顯示卡組合** — AMD／Intel 內顯接螢幕＋NVIDIA 編碼、三張以上的卡、單卡機器的運算選卡回歸；wlroots、X11、portal、NvFBC 擷取的環境。
- **沒有 AV1 硬解的顯示卡＋Windows（§AV1-HW-GATE）** — 量按下開始到解碼器就緒的時間；Linux 已從約 15 秒降到約 2 秒。
- **兩張都能編 AV1 的主機** — 雙顯卡用 AV1 的場次（§VR-DUAL-AV1）與關鍵影格大小；目前只驗過「條件不成立時跟以前一樣」。
- **主卡有開 ReBAR、第二張卡沒有的主機** — §DUAL-REBAR 的真實環境；手邊只能用模擬的上限驗。 另：第二張卡有開 ReBAR 的主機，顯存滿時可映射的塊要溢出到系統記憶體（`[VIPLE-DUAL-SPILL]`），不是 `GPU B 配置記憶體失敗`。
- **GTX 10 系列（Pascal）以前的 NVIDIA 卡當第二張卡** — §DUAL-VRAM-RESERVE：這一代系統記憶體型別依資源種類分開，顯存滿時 DXVK 的共用區塊不該溢出（照舊回報記憶體不足），專屬影像仍可溢出。
- **兩顆以上 NVENC／NVDEC 的顯示卡** — 分割編碼；client 多條解碼佇列平行解兩路（§VK-MULTIQ）。
- **Meta Quest（§QUEST）** — 雙顯卡一幀兩張（驗過後拿掉 Android「不提一卡一眼」的限制，§REVIEW-1213 H14）；主機送來的 VR 提示；OpenXR 那一端的手把、姿態、自動半速；遊戲卡住／當掉的提示；憑證指紋釘選 `[VIPLE-QUIC-PIN] verified`；指定 HEVC 的匯入修正（M20）；音訊層六項修正；常駐鎖（連開關 20 場不中止，才能拿掉
  `moonlight-common-c.pro` 的 `android: DEFINES -= LC_DEBUG`）；啟動失敗原因的提示；背景被收掉不算當機（LD-042）。`xrphase.h` 的 vblank 常數不可套用到 Quest。
- **VITURE 眼鏡（§VITURE）** — 姿態預測、時間扭曲（`GlassesWarpRenderer`）、3D 倒數的配戴確認；看 `warp 10s`、`predict aheadMs`，注意轉頭停下時有沒有「多轉再彈回」。走開源 V2 HID 協定，不用官方 SDK；
  `SET_DISPLAY_MODE 0x32` 會黑屏，不可送。
- **GLES 低於 3.1 的 Android 手機** — 補幀起不來時改要全幀（§FRUC-FULLFPS-ANDROID）的失敗路徑。
- **macOS** — 主機端審查修正後沒編過；HDR／麥克風修正沒編過。
- **會塞的線路（外網或 Tailscale 中繼）＋Linux 主機** — 降碼後參數集不變（§SF-PARAMSETS-AVC／HRD）、碼率回升合併成較少次（§NVENC-FF-RAMP）：看 `keeps the session's first parameter sets`、`linux nvenc: ramp held` 與回升期間的 IDR 張數。
- **一般 VPN 或公網（不是 Tailscale）** — 封包 1024 時送 VR 向量（§MV-PKT-1024；向量封包約 1228 B，看 `[VIPLE-VR-GAMEMV]` 的 rx／hit）；同一條控制連線中途換位址（§ENET-SRC-CHECK，`[VIPLE-CTRL-ADDR]`）；
  非 Tailscale 的私有網段 VPN 不要求多連線。
- **只能經 relay 連到的主機** — relay 中途斷線主機留著且重連得上（§RELAY-SIGPIPE）、三個 client 的握手、遊戲留在主機上時經 relay 接回、結束後馬上再點同一個 app（§RESUME-STALE）、打洞。
- **能撐大控制連線 RTT、或擋住 client 收包的環境** — 單一路徑 2D 的遲到 RTT 防護（§ABR-RTT-GUARD）；QUIC 停住退回 UDP 的反方向（§Q-STALL-FALLBACK）。可用 Linux 主機的 tc netem。
- **頭盔在家、靠近 host** — 熱點邊界案例（熱點開著但沒有裝置連上、server 自己連上的那條）、第二條連線熱插拔、斷訊後多排的一格會讓掉。熱點設定的注意事項在 `docs/steam_frame_client.md` §14。
- **有螢幕的 GNOME 桌面** — Linux server 螢幕休眠時先叫醒再擷取（§VIPLE-WAKE）。
- **實體 Steam Controller 接在開發機** — Windows client 那條路整條沒跑；另外佇列加大到 24 格後再跑一場看 `qdrop=0`，type=0xc1 那個請求為什麼沒回應也沒查。要人操作的部分在 D 節。
- **等它自然發生** — 顯示卡 Xid 錯誤的歸屬（§XID-ATTRIB，`[VIPLE-VR-DUAL]`）；Steam 雲端存檔衝突時請使用者處理（§VR-HOLD-CLOUD-1214，`SynchronizingCloud_pendingcloudsessions`）；
  Linux 虛擬螢幕建立逾時後的重試（§LINUX-VDISP-FALLBACK，`create timed out on attempt 1/2; retrying once`）。
- **等外部使用者的 log** — LD-011 螢幕為何消失、LD-012 顯示拓撲存檔指到不在的螢幕、LD-018 關閉卡在哪一步、LD-019 undo 檔打不開的錯誤碼、LD-020；外部 KDE 主機第二場起還會不會連不上（§PW-FD-INIT）。
- **等發佈之後** — GitHub API 被擋（403）時改用校驗檔更新（§UPDATE-SUMS）：在共用 IP 的 VPN 下讓 Windows、Linux、Android 各實際更新一次。

## F. 值得做、還沒排

- **場次中自動降算圖比例時，注視點曲線跟著變（已量，暫不做）** — 只有 Windows 的 SteamVR 路徑、而且算圖是串流 1.1～1.25 倍（不分塊）時才用曲線；場次中自動降一階只送 `SET_RENDER_SCALE`，遊戲若在同一個 SteamVR 場次裡自己重開，會用新比例算圖、driver 與 client 仍是舊曲線（下一個 `/launch` 會重新協商）。離線模型（`moonlight-qt/tests/fovea_scale/build.sh`，串流 1440/眼、110%→100%、QP26、編碼像素同為 1440²/眼）：曲線跟著 rscale 讓四種合成圖平均 RMSE 中心 7.79→6.57、邊緣 9.68→7.12（棋盤邊緣 11.04→5.82、細線邊緣 7.13→4.50、文字中心 18.93→17.24、自然雜訊差 <4%）；但舊 client 只認啟動時的曲線，要新增能力位元或通道讓 driver 與 client 同時換參數，不改協定做不到。維持尺寸只改 QP 也不行：保留舊曲線幾何即使無損，棋盤邊緣 10.80、細線邊緣 6.79、文字中心 18.97 仍高於曲線跟隨的 QP26（5.82／4.50／17.24），自然雜訊只是多花位元。依「不改協定、舊 client 照舊能用」暫不改程式；數字與推導在 `docs/vr_architecture.md` §3.4.1，等有協定版本再排。
- **可攜目錄的薄殼 .deb** — 打包腳本已在（`build-portable-deb.sh`，2.1.205），Ubuntu 22.04／24.04／26.04、Debian 12 的容器實際安裝、升級、移除各 90 項全過。差：在真的舊系統上裝一次並串流（容器沒有 systemd 與顯示卡）；改用它當正式 `.deb` 要你決定。舊系統用的 AppImage（`build-portable-client.sh`）建得出來，七個發行版的容器都啟動得起來（`docs/linux_portable_client.md` §4），差真機串流。設計在 `docs/linux_portable_server.md`。
- **Linux 主機的多連線** — server 端已做（§ML-LINUX）：CachyOS 常駐 server 宣告 2 個位址、單網卡 client 回歸通過。剩：兩條連線的場次（平面與 VR 各一場，`vr_multilink_fault` 斷一條不中斷），
  要有兩張網卡的 client（頭盔，或接上 Wi-Fi 的筆電）；client（Qt、頭盔、Android）的「多連線」開關。2.1.205 起同網段的雙網卡 client 會把第二條配到主機的另一個位址（連不到就退回）。
- **跟不上的遊戲要不要壓到整數分頻（§VR-RT-PACE）** — GRIP 每 23 ms 交一張（CPU 的上限），88% 不在格線上。壓到 48 或 36 fps 每張都落在格線上，是少幾張換延遲固定；要配戴比較才決定。
- **弱卡只編一隻眼（§VR-ENC-OFFLOAD）** — 量過不划算：host 的 1660 Ti 單眼 HEVC p95 約 9 ms，強卡自己編兩眼只要 3.1 ms。弱卡解除降頻或換卡後再重測（`Sunshine/tools/enc_offload_probe/`）。
- **雙顯卡研究借鑒剩下的** — 1660 Ti 的 NVOF 光流、Quest 照 WiVRn 的行為（無 layer 送黑、姿態全零不送、cylinder 退 quad）、無頭 Monado 進到 FOCUSED；
  PCIe 門檻（現在 3.0 GB/s）依一卡一眼實測的跨卡流量再調。
- **OpenComposite 的平面層清單沒有鎖** — 遊戲在主執行緒增刪平面層時，理論上會跟送畫面的執行緒打架；目前沒有當機證據，再看到同類當機才修。
- **觀察：CachyOS 桌機開虛擬螢幕時有時會停 6～7 秒** — KWin 關掉實體螢幕的那一刻，主執行緒卡在顯示驅動裡約 6 秒（連開 10 場有 4 場），我們改不了；等待上限已放寬，場次照常開得起來。
- **觀察：雙顯卡場次掉到半速的時間點不在注入的斷線窗內（12-19 真頭盔，只有一場）** — 原因沒查；再看到同樣情況才追。
- **觀察：CachyOS 在 2.0.562 出現過一次 Xid 31** — 之後沒再出現，原因沒查。
- **觀察：Android 補幀在 Adreno 上 timer query 不可用** — GPU 成本只有 glFinish 取樣、沒有 p95，判讀補幀成本時要知道。
- **觀察：上一場收掉約 40 秒後再開，主機送了 steam://launch 但 46 秒遊戲都沒起來** — 只看到一次。2.1.205 起 Steam 還把上一場當成執行中就先等它（最多 10 秒，等不到照常送），沒起來時印 `[VIPLE-VR-LAUNCH-DIAG] why=…`；再發生時看那一行。

## 程式註解裡提到的舊章節

程式與其他文件裡還有「見 `docs/TODO.md` §X」的註解指到已刪的章節（§A.6、§H、§I、§J、§K.dd.select、§M.1.f、§N.5、§B-DUMP、
§INPUT-STALL-WAKE、§VKFIX 等）。這些都已結案或不做，背景看該檔的 `git log`／`git blame`；HEVC 1440p120 的解碼上限說明在
`docs/troubleshooting.md`。日後改到那些檔時順手把註解改掉。
