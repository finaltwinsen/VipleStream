/**
 * @file src/vr/vr_abr_fast.h
 * @brief VipleStream 2.0 §ABR-ADAPT：VR 自適應快速碼率控制（第 1、2、3 期：純邏輯＋單元測試）。
 *
 * 專為 VR 高速動態環境設計（流暢度第一、寧可糊不要卡）。依環境自適應：
 *   - 延遲趨勢（delay_trend_t）：自適應門檻 γ 追蹤排隊延遲膨脹，進入 overuse 即快速降碼。
 *   - 單向延遲（on_owd）：2 秒內有樣本時優先以 owd_trend_ 判定壅塞、降碼與暫停回升。
 *     §ABR-OWD-STALL（11-08 在家）：判過載時最近 8 張的單向延遲中位數已回到基準（高出不到 max(4 ms, 0.5γ)）＝Wi-Fi 停頓，
 *     不降碼、不記塞車點（實測每次停頓都把塞車點往下記 75→59→50 Mbps，之後被防振盪上限鎖 30 秒，整場卡在 42～51 Mbps）。
 *   - §VR-NETSEL-HOLD（11-08 傍晚）：頭盔通知要切網路（暫停／接回家用 Wi-Fi）時，那幾秒內網路類訊號（丟包、延遲、送達率）
 *     不降碼（解碼過載也算：湧進來的畫面會拉高解碼 p95）、隨機丟包不計數；畫質修剪照常。實測接回家用 Wi-Fi 時熱點跟著掉包，
 *     一路降到 2 Mbps、90 秒才回到 60。
 *   - 實際送達速率（on_rates）：鏈路飽和（send >= recv * 1.05）時，壅塞降碼一步落至 clamp(0.95 * recv / send, 0.5, 0.85)。
 *     §ABR-SHORTFALL（11-05）：送出比收到多 15% 以上連續 2 次回報（約 1 秒）＝已經在排隊，直接降（原因 rate-shortfall+delay），
 *     不等延遲趨勢累積（模擬頭盔實測：送 84.8／收 58.6 Mbps 時單向延遲 p95 83 ms，趨勢要約 10 秒才判 overuse）。
 *   - 畫質飽和（on_quality）：QP 低於飽和門檻時暫停回升（§VR-QP-ROOM：平常 QP 10，剛塞過車 30 秒內或接近塞車點時 QP 20）；連續 10 秒 QP <= 6 時每 3 秒回收 5%～25%（quality-trim，QP 離門檻越遠收越多）。AV1 的 qindex 在 note_frame_qp 已換成這把 HEVC 尺，這裡三種 codec 用同一組門檻。
 *   - 解碼負載（on_decode）：p95 > 0.85 * period 時暫停回升（有效 3 秒）；連 2 筆 > 1.0 * period 觸發 decode-overload 中度降碼。
 *   - 丟包分類：
 *     * 延遲過載時丟包（或剛脫離過載 1.5 秒內）-> 視為網路壅塞降碼（原因加註 +delay）。
 *     * 延遲平穩時零星丟包 -> 視為無線隨機丟包，不降碼，累計至 random_losses()。
 *     * 延遲平穩但 3 秒內嚴重累積丟包 >= 12 -> 例外判定為持續送不動，降碼並加註 +persistent。
 *   - 下限：k_floor_tech_kbps = 2000 kbps（技術最低值），不超過設定值。
 *   - 冷卻與回升隨 base RTT 動態調整：
 *     * HOLD 冷卻長度 = clamp(8 * base_rtt, 600 ms, 2000 ms)。
 *     * RAMP 回升：applied < 0.8 * last_congested 時採乘法快速探頂（每秒約 +8%）；接近時改加法慢爬（每秒 +0.5%），
 *       超過上次塞車點後更慢（每秒 +0.25%）。上次塞車點只記同一次塞車的第一刀（5 秒內的後續刀不覆寫），
 *       且 30 秒沒再塞車後，慢爬的上界每秒放寬 0.1%（最多 +50%，§ABR-RATCHET），避免一路往下記。
 *   - 丟包率預算（§ABR-LOSSRATE，11-04 桌球實測）：延遲沒升的「隨機」丟包若 20 秒內 >= 4 次且橫跨至少 10 秒（約每 10 秒 2 張救不回），
 *     代表丟包跟碼率有關（20 Mbps 幾乎不丟、75 Mbps 每 10 秒 2 張）→ 降 10% 並把上限暫壓在降後的值 60 秒；
 *     低於 10 Mbps 不再因此降（那種丟包多半是無線環境本身，降碼救不了）。
 *     * §ABR-LOSSRATE-VERIFY（11-07 遠端桌球）：每次因此降碼都是一次試驗。降後 30 秒內隨機丟包的頻率若沒有降到降碼前的
 *       六成以下，代表丟包跟碼率無關 → 撤銷這一刀（回到降碼前的碼率、拿掉暫壓的上限、塞車點還原），這條規則停用 10 分鐘。
 *       實測 75 Mbps 與 10 Mbps 都是每 10 秒約 2.5 次，舊規則把碼率一路壓到 38 Mbps、之後 10 Mbps 變成實際上限（QP 25→36）。
 *     * 延遲趨勢過載或 trend > 0.5γ、解碼吃緊、畫質飽和時暫停回升。
 *   - 斷訊後拉回（on_outage_restored，§VR-ABR-OUTAGE）：斷訊期間連降多刀會順便觸發防振盪上限（applied × 0.85），
 *     拉回斷訊前碼率時一起清掉，否則下一輪就被上限壓回斷訊時的低點（11-07：拉回 29.6 Mbps 後 0.6 秒被壓回 5.9 Mbps）。
 *     但只拉回到斷訊前穩定撐住 10 秒的碼率（§ABR-RESTORE-STABLE，11-08：拉回沒撐住過的 75 Mbps，3 分鐘內塞了 6 次）。
 *     §VR-ABR-RESTORE-STEP（2026-11-22）：事件開始之後有過飽和降碼時，拉回改成每次最多翻倍。
 *     翻倍後 5 秒內又降碼，同一個事件不再拉，交給一般回升慢慢爬。呼叫端沒帶事件開始時刻時與以前相同。
 *   - 防振盪懲罰：RAMP 中 5 秒內再次降碼 -> 上限暫壓至 applied * 0.85 維持 30 秒。
 *   - 2026-11-13 外出當天加過四組規則（§ABR-PERSIST-VERIFY、§ABR-STALL-LOSS、§ABR-OUTAGE-HOLD、§ABR-PATH-UPGRADE，host 設定
 *     vr_abr_experimental，預設關）。當晚的逐封包量測推翻了它們的前提：那條線路的丟包隨碼率上升（3 Mbps 1.0% → 24 Mbps 5.8%）、
 *     超過 0.1 秒的斷訊每分鐘約 1 次，並不是「與碼率無關的頻繁長斷訊」；配戴結果也是碼率撐高之後定格變多。2026-12-06 連同
 *     開關一起刪掉：外地線路現在由下面的 §VR-ABR-WAN 系列處理，區網的決定和開關關著時相同。要對照去看 2.0.437 以前的版本。
 *
 *   - §VR-ABR-WAN（2026-12-04）：外出經 VPN 玩桌球，線路收得到二三十 Mbps，整場卻只用 3～6 Mbps。三個原因疊在一起：
 *     (1) 開場 75 Mbps 塞爆之後，0.84 秒內拿「同一筆」收送速率連砍四刀（75 → 9 Mbps）；(2) 低碼率時誤判的刀一直把碼率往下帶
 *     ——decode-overload 把「封包成批到達、解碼前排隊」算成解碼跟不上，rate-shortfall 把「上行丟了一則收包報告」算成收得少；
 *     (3) 每一刀都把塞車點記成當下的低碼率，之後每秒只加 50 kbps。
 *     往返時間的基線 ≥ 12 ms（update_remote）時改用另一組規則；區網與家用 Wi-Fi 的決定不變（解碼中位數那一條除外，兩邊都用）：
 *     * 起始 20 Mbps（容量未知），每秒 +25% 探上去；畫面沒有內容（送出不到目標的六成）時不往上加。
 *     * 塞車看「常駐佇列」：最近 0.45 秒單向延遲的最低值比基準高出多少。停頓後封包一次湧到會回到 0，真的排隊不會。
 *     * 一刀直接降到實際送達量的九成（佇列深再多降一點），之後等 0.9 秒＋往返時間＋排空時間才採信下一個訊號。
 *     * 回升：塞車點的 85% 以下每秒 +20%；到了附近停 6 秒（同一點再塞就加倍，最多 24 秒，低於 15 Mbps 最多 10 秒），再越探越快。
 *     * 降了一刀、線上流量真的少了、延遲卻沒少＝換了較遠的路，把現在的延遲當成新基準，不再降。
 *     閉迴路模擬與舊新比較在 temp/agents/1204/wan_abr/（本機）。
 *   - §VR-ABR-WAN-DROP（2026-12-05）：線路容量突然掉一大半時，佇列一滿每一幀的尾巴都被丟掉，整整一秒救不回任何一張。那段期間
 *     收得齊的幀是 0，單向延遲沒有新樣本、收送速率也量不到，第一刀（×0.75）降不夠，要再等 0.9 秒才有第二刀。
 *     但 client 對每一張救不回的幀都會回報「收到幾個封包」（FEC status），排隊滿了的時候那就是線路容量。連續四幀只收到一部分
 *     （on_short_frame）就一刀降到「當時的碼率 × 收到的比例」的 65%，讓佇列排空，之後照外地規則幾秒內爬回塞車點附近。
 *     * 只收到一部分的幀要連號、橫跨 35 ms 以上；收到六成以上而且缺的不集中在尾巴時（可能是一陣無線干擾）要看 170 ms。
 *     * 估的是絕對容量（用那一幀送出時的碼率換算），降碼前送出、降碼後才回報的幀算出來是同一個值，不會重複降。
 *     * 降了之後收到的比例沒有變好＝丟包跟碼率無關，10 秒內不再照這一條降。
 *   - §VR-ABR-WAN-FEEL（2026-12-05）：外地規則只看排隊與容量，找到的是「線路撐得住的最高碼率」。同一條 Tailscale 直連線路，
 *     12-04 晚 3～6 Mbps、12-05 早 28～48 Mbps：畫質好很多，但每幀變大之後被一陣掉包打到的幀變多（FEC status 回報的缺包佔
 *     送出封包的比例 0.36% → 0.68%（20～28 Mbps）→ 0.95%（31）→ 1.07%（34～39）→ 1.43%（40）），等補包的幀、救不回的幀
 *     跟著變多，往返時間中位數從
 *     基線 16 ms 漂到 25～31 ms；配戴的感覺是卡、手不跟手。那段時間常駐佇列一直顯示 0：單向延遲的基準每秒往上放 1 ms，
 *     慢慢長出來的排隊十幾秒就被當成新基準。這一組規則找「體感最好的碼率」，只在外地規則下生效：
 *     * 缺包比例（on_wan_loss，最近 8 秒）到 0.85% 就停止回升；到 1.15% 而且前後兩半都偏高就降兩成。
 *     * 往返時間的中位數（最近 3 秒）比這一場的最低值高 10 ms 以上、持續 3 秒＝在排隊，停止回升；持續 6 秒降兩成。
 *       最低值跟的是 3 秒中位數的最低值（不是單筆：抖動大的線路單筆最低值比中位數低十幾毫秒是常態），每秒只往上放 0.02 ms
 *       （主機自己的時鐘，沒有兩端時鐘漂移的問題）。
 *     * 每一刀都是試驗（做法同 §ABR-LOSSRATE-VERIFY）：降後 2～14 秒的缺包（往返時間：2～10 秒）沒有降到降前的 85% 以下＝跟碼率
 *       無關，撤銷這一刀；丟包那一條把降後的量記成「這條線路本來就有的」，兩個門檻都往上加這麼多（每 5 分鐘衰減到約三分之一，
 *       之後會再試），往返時間那一條把現在的值當成新的最低值（換了較遠的路），下次要持續加倍的時間才再試。
 *       有效就把上限留在降後的值 60 秒，之後從那裡每秒只加 0.5%（外地規則平常每秒加兩成，8 秒的缺包統計跟不上）。
 *       線上流量沒有真的少一成（FEC 同時升高之類）就不判定，留在降後的值。
 *     * 判成有效之後 180 秒內，在降後的碼率又量到不比那一刀降前少的缺包＝判錯了（成串的缺包「偏高才觸發」挑到的降前值
 *       本來就偏高）：不再往下降，撤銷那一刀、把這個量記成線路本來就有的。週期性短斷訊的線路才不會一刀接一刀降到 8 Mbps。
 *     * 擋著回升 20 秒（擋之前碼率剛加過是 90 秒）還沒緩和，也做一次同樣的試驗：跟碼率無關的線路不會一直被擋。
 *     * 往返時間那一條只管「慢慢長出來、原本的規則看不到」的排隊：30 秒內因為塞車降過碼（容量不夠的線路，原本的規則在管）就不動作。
 *       別的規則一降碼，「之後慢慢加」也取消，照原本的速度回升。
 *     * 低於 8 Mbps 不照這一組降。區網規則下這些入口什麼都不做。
 *   - §VR-ABR-WAN-LOSS（2026-12-05 午）：同一天中午另一場（外地直連、往返 25 ms、拳擊）三分鐘內從 20 Mbps 降到下限 2 Mbps，
 *     整場停在 2.0～2.3 Mbps。那條線路每 10 秒有 2～3% 的缺包、每隔幾秒一次 20～700 ms 的短斷訊，從 12.7 Mbps（線上）到
 *     8 Mbps 缺包都一樣多，單向延遲的常駐佇列整場是 0、往返時間沒有升高＝丟包跟碼率無關。當時的規則每看到一陣丟包就再砍一刀
 *     （+persistent 只要求那 500 ms「送出比收到多 5%」，隨機丟包的線路永遠成立；每一刀又把塞車點記成當時收到的量，之後
 *     每秒只加 0.5%），降到 8 Mbps 以下之後缺包偏高一直擋著回升、又不能再試一刀，只降不升。而且 2880×2880@144 的編碼器在
 *     QP 51 也要 4.3～5.7 Mbps，目標低於這裡線上流量完全不變（還是 8 Mbps：影像 5、FEC 40%、每片補滿），只剩畫質最差。
 *     另外解碼過載也誤判了六次：丟包、等補包之後幾張一起到，client 量的「進佇列到解出」跟著變長，解碼器本身只花 3 ms。
 *     外地規則下改成（區網規則完全不變）：
 *     * 排隊的證據（wan_queue_evidence）：常駐佇列 ≥ 8 ms（含剛消掉的 1.5 秒內）、往返時間中位數比最低值高 10 ms 持續 3 秒（只在沒有單向延遲可看時算）、
 *       或連續 1.5 秒每一筆回報都收得比送的少一成以上、連續 1 秒少三成以上（限速器直接丟、不排隊；收不到四分之一是斷訊不算）。沒有單向延遲的 client 看往返時間的趨勢。
 *     * 沒有排隊證據的降碼（+persistent、沒有在排隊的 frame-drop、rate-shortfall、loss-feel、decode-overload）不可以降到
 *       保底以下：保底＝max(10 Mbps, 最近 5 分鐘確認過送得動的碼率的一半)，不超過目前的上限。已經在保底以下就不降
 *       （記在 loss_floor_skips）。這種刀也不改塞車點（不是容量），之後照每秒兩成回去。
 *     * 有排隊證據時照舊降（可以降到保底以下）；容量真的不到 10 Mbps 的線路，佇列與收送落差會說話。
 *     * 在保底以下而且沒有排隊證據：缺包偏高、補包量大、解碼吃緊都不擋回升（它們講的不是碼率），照外地規則的速度爬回保底。
 *     * 在保底附近缺包偏高擋了 20 秒沒緩和：沒辦法再降一刀試，直接把這個量記成線路本來就有的（往上探；真的跟碼率有關，
 *       爬上去之後缺包會再多出來，那時照 §VR-ABR-WAN-FEEL 降一刀試）。
 *     * 「確認過送得動」＝10 秒沒有降碼、沒有排隊證據、收到 ≥ 送出的九成時，這 10 秒套用過的最低碼率；有排隊證據的刀
 *       把它壓回當時的容量，換路時作廢。
 *     * 解碼負載的回報：前 1.5 秒內有丟包、補包的那一筆不採用（不算過載、也不算吃緊）。
 *   - §VR-ABR-WAN-HITCH（2026-12-05 晚）：外地直連、全速 144 Hz 的桌球「頓一下頓一下」。那條線路的缺包比例從 10 Mbps 到
 *     40 Mbps 都在 1～2.5%，沒有排隊；但每一張被打到的幀都要等補包（約一個往返時間，四五格重複）或救不回（刷新波），
 *     這種幀的數量跟送出的封包數成正比：線上 14 Mbps 每 10 秒 20～34 次補包，28 Mbps 56～63 次，40 Mbps 66～70 次
 *     （每 Mbps 約 1.9 次，十個 10 秒視窗都在 1.4～2.4）。§VR-ABR-WAN-FEEL 的試驗比的是「比例」，降兩成比例不變
 *     （1.7% → 1.6%）就判成跟碼率無關、撤銷，門檻再往上加 1.55 個百分點，7 秒內從 19 Mbps 加到 42 Mbps。
 *     配戴的人感覺到的是「每秒頓幾次」，不是比例。外地規則下多看一個量：每秒要等補包或救不回的幀數（on_wan_hitch）。
 *     * 最近 8 秒到每秒 2.5 次就停止回升（回到 2.0 以下才解除；在 10 Mbps 保底以下、沒有排隊證據時不擋）。
 *     * loss-feel 那一刀的判定多一條：降前每秒 2 次以上、降後降到降前的九成以下也算有效（比例沒變、次數少了＝少的就是體感）。
 *       靠這一條判成有效的那一刀，「降後又量到一樣的比例」不算判錯（比例本來就不會變），只要次數仍然比降前少。
 *     * 比例與次數都沒有少＝真的跟碼率無關（固定時間間隔的短斷訊）：照舊撤銷，並把降後的次數記成線路本來就有的，
 *       門檻往上加這麼多（跟缺包比例那一個一起衰減），不會一直擋著。
 *     * 擋了 20 秒還沒緩和，也照 loss-feel 試一刀（2026-12-17 起先看證據決定往下還是往上試，見 §VR-ABR-WAN-CLIMB）。
 *     * 審查補的三條（次數每 8～12 秒只有二三十次，起伏約兩成，一次判定約有三成機率判錯；模擬見單元測試的 Noisy 兩個）：
 *       - 次數到門檻的一半（每秒 1.25 次，扣掉線路本來就有的）回升就放慢到每秒 0.5%：原本每秒兩成，8 秒的統計跟不上，
 *         一解除就衝過頭。
 *       - 降後的次數要有降前的 97% 以上才算「無關」，而且要連續兩次試驗都這樣才記成線路本來就有的；
 *         第一次只撤銷、繼續擋著（下一次再試）。記了之後次數仍多時回升用每秒 2%，不用每秒兩成。
 *       - 之後有一刀靠次數判成有效＝次數跟碼率有關，之前記的「線路本來就有的次數」作廢（不然判錯一次，門檻就一路墊高）。
 *     沒有人餵這個量（舊的呼叫端、區網規則）時每秒 0 次，所有決定跟原本相同。
 *   - §VR-ABR-WAN-CEIL（2026-12-06）：2.0.436 的真頭盔場次，回升仍會在十秒左右把碼率加到兩三倍、接著斷訊：
 *     120 Hz 那一場 7 秒 18.2 → 41.1 Mbps 後連掉 28＋34 張；90/45＋補幀那一場 20 秒 16.9 → 75 Mbps（場次上限），接著
 *     fec-failed 與三刀 owd-queue；144 Hz 那一場把次數記成線路本來就有的之後 60 秒 14.9 → 33.8 Mbps（當時每秒 7.9 次）。
 *     三個缺口：(1) 幀率低的模式每一幀比較大、FEC 蓋得住的比較多，每秒等補包的次數只有 0.2～1.6，到不了放慢的 1.25、
 *     在門檻上下晃時 +0.5% 與 +6～12% 的步伐交替；(2) 記成「線路本來就有的」之後回升用每秒 2%，60 秒 3 倍；
 *     (3) 外地規則的塞車點只記容量（收到的量），「停 6 秒再越探越快」每秒最多 12%，而缺包與次數的統計要 8 秒才跟得上，
 *     這一場在哪個碼率出過事也沒有人記。外地規則下改成（區網規則完全不變）：
 *     * 放慢的門檻依幀率換算（set_stream_fps：每秒實際送出的幀數）：每秒 1.25 次 × 幀率 ÷ 144（120 Hz 1.04、72 Hz 0.62、
 *       45 Hz 0.39，最低算 0.3 倍），看的是「被打到的畫面比例」約 0.87%。加遲滯：到門檻開始放慢，回到門檻的七成以下才解除。
 *       擋回升（2.5／2.0）與試驗判定（2.0）的門檻不換算：那幾個講的是配戴的人每秒感覺到幾次，而且低幀率時 12 秒只有十來次，
 *       拿來判定太吵。
 *     * 放慢一律是每秒 0.5%。「線路本來就有的次數」只從擋回升的門檻裡扣，不再讓放慢變成每秒 2%。
 *     * 上界（wan_trouble_kbps）：這一場「出事」時的碼率——外地規則下任何一刀網路類的降碼（frame-drop、fec-failed、
 *       loss-ge-2、owd-queue、rate-shortfall、往返時間嚴重膨脹；解碼過載、latch、畫質回收、為體感試的那一刀不算），
 *       或 client 回報一次掉三張以上（on_wan_outage）。有排隊證據的刀（講的是容量）直接把上界記成當時的碼率；
 *       沒有排隊證據的（一陣丟包、斷訊）只往上記、不往下記：不然與碼率無關的短斷訊會把上界一路往下帶。
 *       同一次出事（5 秒內）的後續刀用這一次出事開始時的碼率來記：它自己看到的是第一刀降過的碼率。
 *       為體感試的那一刀撤銷時（feel_restore），中間又被別的刀降過的話，一步也不超過上界的七成。
 *       碼率到上界的七成之後只能慢慢試探：出事後 60 秒內每秒 0.5%，之後每 60 秒加倍、最多每秒 2%
 *       （只出過一次事的乾淨線路約 75 秒回到上界、約兩分半到兩倍）。同一點附近（0.8～1.25 倍）再出事，這 60 秒加倍
 *       （最多 240 秒）。每次出事都重新計時。斷訊後拉回（on_outage_restored）也不超過上界的七成。
 *     * 探頂結束之後（出過事、或為體感降過一刀）：超過「確認過送得動的碼率」（沒有就用塞車點）的部分每秒最多加 2%
 *       （10 秒最多 1.22 倍）。開場第一次探頂（還沒出過事）照舊每秒 25%，乾淨的線路 20 → 75 Mbps 仍是 6 秒左右。
 *     * 回升的一步不跨過上面兩條開始限速的碼率（wan_slow_from_kbps）：被擋或放慢一陣子之後的第一步是一整秒的量
 *       （每秒 25% 就是一步 +25%），而限速只在已經到了那個碼率之後才生效。這一步最多到那個碼率。
 *     * 15 Mbps 以下，放慢的門檻用沒換算的每秒 1.25 次（2.0.436 的規則）：換算是擋回升衝過頭用的，低碼率不需要。
 *     * 上界與探頂後限速這兩條在 15 Mbps（k_wan_low_kbps）以下都不管：那裡畫質差，容量回來要早點發現（12-04：2.6 → 5.9 Mbps 爬了三分半）。
 *     * ramp_limit_reason()：沒有被擋、但回升被哪一條放慢（slow-feel／slow-hitch／slow-ceil／slow-guard），給 10 秒行印。
 *     換路（on_path_upgraded）、回到區網規則時上界與「探頂結束」都作廢。
 *   - §VR-ABR-WAN-CEIL2（2026-12-06 午）：同日早上外地 56 分鐘 Arizona（2.0.437）：上界只放慢、擋不住——上界記成 17.2 Mbps
 *     後不到 3 分鐘爬到 26.4 Mbps 又出事（上界以上那段本來就是 slow-hitch 的每秒 0.5%，試探速度又隨時間加倍到 2%）；
 *     為體感降的刀（loss-feel／rtt-feel）不記進上界；20 Mbps 以上 16.7 分鐘出事 5 次、15 Mbps 以下 9.8 分鐘 0 次。外地規則下：
 *     * 碼率到了上界本身之後每秒最多 0.1%（k_wan_trouble_over_rate），不隨時間加倍；出事後撐過 max(300 秒, 安靜期兩倍)
 *       才照試探的規則從每秒 0.5% 起、每個安靜期加倍。上界在 15 Mbps 以下時不管。上界本身也是回升一步的停點。
 *       上界以上的一步可以小於 50 kbps（不然 20 Mbps 時 50 kbps 的最小一步就是每秒 0.25%）。
 *     * 體感刀判成有效、而且上一刀有效的體感刀在同一個碼率帶（0.8～1.25 倍）、5 分鐘以內、中間碼率爬回去過（這一刀降前
 *       至少是上一刀降後的 1.05 倍）＝記進上界：只往下記，沒有上界時記成那一刀降前的碼率。判錯被撤銷的那一刀不拿來湊；連刀往下找
 *       （開場衝過頭 38.7 → 31.0 → 24.8，12-05 乾淨線路 m1）不算，不然上界會被壓到 24.8。
 *     * 上界往下修時不低於最近（5 分鐘內）撐住 60 秒以上沒有降碼、沒有出事的碼率（那 60 秒套用過的最低值）。
 *   - §VR-ABR-RESTORE-DEFER（2026-12-06 午）：同一場九次斷訊後「clean again」有七次 not restoring，其中至少三次（出事後 3～4 秒判定、
 *     前面是 frame-drop 的深砍）還在飽和降碼後的 6 秒冷卻（§VR-ABR-SATURATED-NO-RESTORE）裡，on_outage_restored 回 0，呼叫端把它當成這次事件已經
 *     拉回過，之後就不再拉；深砍到兩三成之後 37～81 秒才回到 15 Mbps。現在冷卻造成的 0 另外標記（restore_deferred_this_call），
 *     呼叫端把這次事件的拉回留著，冷卻過了下一個乾淨視窗再問一次；拉回值照舊夾在穩定值、上界七成、事件裡的 ×2 分步。
 *   - §VR-ABR-RESTORE-STABLE 凍結（2026-12-06 晚，P15 B1）：on_outage_restored 帶事件開始時，穩定值用那個時刻生效的值
 *     （set_stable 記變化、stable_at 查）。以前事件裡回升超過 10 秒沒降碼，穩定值就滾成回升中途的值，每斷一次少一截（75→64→59→50）。
 *   - §VR-ABR-RESTORE-RETRY（2026-12-06 夜，2.0.443 實機 C1）：區網 40 Mbps 限速 12 秒比 6 秒冷卻長，延後的拉回落在塞車裡，
 *     ×2 那一階（11428 → 22856）1 秒後被 owd-trend 砍，同一個事件就不再拉，解除後 2 分 20 秒只靠 ramp-clean 爬到 27 Mbps。
 *     區網規則下，分步後被砍只封到「之後 15 秒（k_fast_restore_step_retry_quiet）沒有任何降碼」，再試一次：仍是 ×2 分步、
 *     往第一次分步的目標（事件開始時的穩定值）拉；再試那一階又被砍就封死到事件結束。外地規則不再試（上界、slow-over 不放鬆）。
 *   - §VR-ABR-STARTUP-HELD（2026-12-06，2.0.444 實機 B1）：開場 5 秒就斷訊，一刀 75000 → 56250，還沒有穩定值，拉回一半（37500）
 *     比現在低＝不拉，回升爬了 73 秒。區網規則下、沒有穩定值、這一場沒有延遲型塞車、事件裡沒有飽和降碼，而且斷訊前那個碼率在事件
 *     開始前連續撐住 3 秒（k_fast_startup_held_min，applied_held_before）、那之後沒有拉回失敗過 -> 一步拉回它（last_reason outage-restore-held）。
 *     拉回後 5 秒內又降碼＝與拉回一半同一個封鎖（half_restore_blocked_），這一場不再用沒有穩定值的拉回。外地沒有穩定值仍不拉。
 *   - §VR-ABR-LAN-LOSS（2026-12-07，12-06 晚一卡一眼桌球）：頭盔在家用 Wi-Fi 直連 CachyOS（沒有熱點、只有一條連線），開場 75 Mbps、
 *     4.5 分鐘後停在 14～17 Mbps。家用 Wi-Fi 那一段的丟包跟碼率無關：75 Mbps 3.4%，降到 15～20 Mbps 仍有 0.5～1.1%，
 *     client 每 10 秒救不回的幀 75 Mbps 時 3 張、15～20 Mbps 時 2～13 張；同一頭盔同一晚連 Windows host 時，同一個家用 Wi-Fi
 *     的那條連線（L1）67 Mbps 丟 3.2%、138 Mbps 丟 0.2%——host 沒事是因為頭盔另有一條熱點連線（L2）各送一份，不是碼率撐得住。
 *     區網規則把這種丟包一刀一刀當成塞車：+persistent（3 秒內累積 12 張就成立）與 loss-rate 每一刀降一成到兩成五，
 *     每一刀又把塞車點記成當時的碼率，之後回升每秒 0.5%（超過塞車點 0.25%）。外地規則 12-05 已有同一種保護（§VR-ABR-WAN-LOSS），
 *     區網沒有。區網規則下改成：
 *     * 「確認過送得動」（lan_proven）：10 秒沒有降碼、延遲趨勢沒有過載、收到 ≥ 送出的九成時，這 10 秒套用過的最低碼率；
 *       5 分鐘沒再確認就作廢，換網路（begin_net_switch）、進出外地規則都清掉。
 *     * 沒有延遲證據的丟包刀（原因帶 +persistent、或 loss-rate）最低只到它的一半；已經在那裡以下就不降（記在 lanFloor 的 skip）。
 *       延遲類的刀（delay-trend／owd-*／fec-failed+delay 等）不受影響，照舊可以降到保底以下；rate-shortfall（送收落差，沒看延遲）
 *       在延遲平穩時只受固定的 10 Mbps 管（它也是 AP 直接丟、不排隊時唯一的容量訊號）；
 *       在保底以下（含）又因為排隊降碼＝保底本身送不動，確認過的碼率改成那一刀降前的碼率（保底跟著減半）。
 *     * 還沒有確認過的碼率（開場就一直丟）時保底是 10 Mbps（同外地）。12-07 開發機注入「每 0.7 秒斷 60 ms」實測：舊規則開場 40 秒內
 *       由 75 Mbps 一刀一刀降到 2 Mbps，在 2 Mbps 照樣每 30 秒一刀（丟包跟碼率無關）。
 *     * 丟包刀的防振盪上限（applied × 0.85）也不壓到保底以下。回升速度不改：丟包刀停在保底，塞車點也就不會被記到保底以下，
 *       延遲刀之後照原本「塞車點八成以下乘法、以上加法」的規則（12-06 那場延遲刀之後的塞車點都在 35～75 Mbps）。
 *   - §VR-ABR-WAN-CLIMB（2026-12-17）：12-16 頭盔經 VPN 直連（往返 25～45 ms）的雙卡桌球，影像一張沒少，碼率最後 90 秒卻固定在
 *     保底 10 Mbps（block=hitch）：每秒約 12 張要等補包，全部補得回來。「次數跟碼率無關」原本只在往下試一刀時判定，而次數與缺包
 *     比例十秒上下就有一兩成的起伏：每秒固定 12 次的模型裡，將近四成的試驗被判成有效、留在降後的碼率，一刀一刀走到保底；到了
 *     保底降不滿一成，試都不試，就再也出不來。次數真的跟碼率成正比的線路（12-05 晚）要留在低碼率，所以不能直接放行。外地規則下改成：
 *     * 證據：最近 60 秒各個碼率的次數一起看（hitch_history），「跟碼率無關」與「跟碼率成正比」哪個說得通（hitch_evidence_t）。
 *     * 次數擋著 20 秒就試。看起來有關、或看不出來但擋之前碼率才剛加過：照原本的規則往下試一刀（不再等 90 秒，停在同一個碼率
 *       多等看不出更多；只因為次數而試的那一刀也只看次數）。看起來無關或看不出來：這 20 秒沒有救不回的幀，就往上試一步。
 *       貼著保底降不下去時一律往上試。
 *     * 一步 ×1.2、至少 10 秒（前 2 秒不算、看 8 秒，分不出來最多看 16 秒），途中碼率固定（block=hitch-try）。次數沒有變多就接著
 *       下一步；證據夠強（約 7.4 比 1）就記成線路本來就有的，之後只看次數有沒有比試之前多三成五。變多就退回：還沒記之前退回
 *       這一輪的起點，記了之後退回上一階。補包量（§RATE-UNIFIED 的 repair）不擋往上試，只看這一步有沒有比試之前多 3 個百分點。
 *     * 撞到容量（塞車降碼、佇列一直不消）或救不回的幀：退回上一階。失敗一次，再試到那附近的間隔加倍（40 → 80 → 160 秒；
 *       掉了幀的最多到 10 分鐘）、步幅也減半（最小 5%）。容量掉很多再恢復時，離失敗點還遠的部分不等、照 ×1.2 走。
 *     * 試過的碼率以下次數不擋一般回升（塞車降下來之後要回得去）。次數多的線路撞到容量之後停在那裡等下一次試：原本的規則放行之後
 *       每秒 0.5%，約每半分鐘再撞一次。
 *     * 上界（§VR-ABR-WAN-CEIL、CEIL2）、體感的上限與其他擋著回升的原因都照舊：一步不跨過上界的七成與上界本身，到了之後步幅是
 *       slow-ceil／slow-over 同樣時間會加的量。
 *     流體模型（24 個種子、次數有卜瓦松起伏）：
 *     - 每秒 12 次、影像容量 42 Mbps、從 10 Mbps 起 5 分鐘：平均 24.9 → 36.8 Mbps，到容量的八成五中位 60 秒（原本多數種子到不了）。
 *     - 次數跟碼率成正比的線路：長時間停的碼率幾乎不變（11.6 → 12.0 Mbps）。
 *     - 超過 34 Mbps 就一次掉一串、沒有先排隊的線路，20 分鐘：平均 19.3 → 27.4 Mbps，斷訊 2.1 → 6.0 次（同一條線路完全沒有補包時
 *       是 30 次）——要知道送得動多少就得碰到它，所以掉了幀的失敗間隔拉得最長。
 *     區網規則下這些都不做。
 *   - §VR-ABR-WAN-SEED（2026-12-26）：外地場次沿用上一場量到的容量。沒有參考值時從 20000 kbps 起跑、每秒加 25%，
 *     實測第一次塞車常在 24～43 Mbps、線路其實只有 13～23 Mbps，開場都先塞一次。場次結束時把這一場最後一次容量類降碼
 *     之後的碼率記在記憶體（沒有容量類降碼就不存，同一個 client 的舊值清掉）；下一場同一 client、同一路徑種類、
 *     往返最低值相差 30% 以內、30 分鐘以內才拿來當起始參考（值×0.9，且不超過原本的 20000 與現在的碼率），
 *     不算降碼次數、不進塞車點記憶、不動穩定值，換路或回區網即作廢。規則在 vr_abr_seed.h。
 *   - §VR-ABR-WAN-LOW（2026-12-26）：外地線路的低碼率塞車點要記得住。15 Mbps 以下畫質最容易掉、容量卻常常回得來；
 *     一次塞車記下的點如果下一次就在附近又塞，代表那不是偶發，要一直記著，不要每次都當成新的點、又馬上衝回去再撞。
 *     * 塞車點只在容量類（有排隊證據）而且不是同一次事件（5 秒內）時記：碼率 ≥ 15 Mbps 把點與次數歸零；
 *       落在上一點的 0.80～1.25 倍（同 §VR-ABR-WAN-CEIL 的同一點範圍）次數加 1，否則次數記 1。斷訊、隨機丟包不算容量類，不記。
 *       換路（trouble_reset）一起清掉。
 *     * 同一個低碼率點累積兩次以上、而且碼率在點的 0.90～1.05 倍時放慢回升：塞車後 30 秒內每秒最多 0.1%，
 *       之後每秒最多 0.4%（原因 slow-low）；超過 1.05 倍就照原本規則，離開那個點就不再壓抑。
 *     * 回升的一步不可以跨過點的 0.90 倍：被擋或慢下來之後的第一步是一整秒的量，跨過去等於沒有慢到、直接又撞同一個點。
 *     * 閒置的判斷（wan_idle）抽出來共用：update_stable 在閒置期間不更新穩定值（wan_idle_at_），閒置前真的送到的穩定值保留，
 *       載入畫面只送約 2 Mbps，這時的目標（實測 47 Mbps）從沒真的送過；記成「撐得住」的話，
 *       塞車降碼之後會一次拉回太高、不到一秒又塞住。
 *
 * 純邏輯、無 I/O、無 log、無全域狀態，可單元測試。呼叫端（stream.cpp）持 abrMutex 加鎖呼叫並負責記錄 log。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "abr_delay_trend.h"

namespace vr::abr {

  using steady = std::chrono::steady_clock;

  // 狀態定義
  enum class fast_state_e {
    healthy,  ///< 健康狀態
    cut,      ///< 降碼狀態（當輪有降碼事件生效）
    hold,     ///< 冷卻冷凍期（禁止回升）
    ramp,     ///< 平滑回升期
  };

  inline const char *fast_state_name(fast_state_e s) {
    switch (s) {
      case fast_state_e::healthy: return "healthy";
      case fast_state_e::cut:     return "cut";
      case fast_state_e::hold:    return "hold";
      case fast_state_e::ramp:    return "ramp";
    }
    return "unknown";
  }

  // 常數定義
  constexpr int k_floor_tech_kbps = 2000;                                    ///< 技術最低碼率 2000 Kbps (2 Mbps)
  constexpr auto k_fast_cut_window = std::chrono::milliseconds(1000);        ///< 嚴重降碼同秒判定視窗 1 秒
  constexpr auto k_fast_anti_osc_window = std::chrono::milliseconds(5000);   ///< 防振盪 RAMP 觸發視窗 5 秒
  constexpr auto k_fast_anti_osc_duration = std::chrono::seconds(30);        ///< 防振盪懲罰維持 30 秒
  constexpr float k_fast_anti_osc_cap_factor = 0.85f;                        ///< 防振盪懲罰上限係數 applied × 0.85
  constexpr auto k_fast_persistent_window = std::chrono::milliseconds(3000); ///< 持續丟包判定視窗 3 秒
  constexpr int k_fast_persistent_threshold = 12;                            ///< 持續丟包權重門檻 12
  constexpr auto k_fast_delay_overuse_recent_window = std::chrono::milliseconds(1500); ///< 丟包分類之 delay 關聯視窗 1.5 秒

  // §ABR-ADAPT 第 2、3 期常數
  constexpr auto k_fast_owd_active_window = std::chrono::milliseconds(2000);   ///< OWD 樣本有效視窗 2 秒
  constexpr std::size_t k_fast_owd_recent_n = 8;        ///< §ABR-OWD-STALL：看最近 8 張（144 Hz 約 55 ms）的單向延遲中位數
  constexpr double k_fast_owd_stall_drained_ms = 4.0;   ///< §ABR-OWD-STALL：高出基準不到 max(4 ms, 0.5γ)＝已經消了
  constexpr int k_fast_net_switch_max_ms = 20000;       ///< §VR-NETSEL-HOLD：頭盔要求的暫停降碼最長 20 秒
  constexpr auto k_fast_rates_fresh_window = std::chrono::milliseconds(1000);  ///< 送達速率有效視窗 1 秒
  constexpr double k_fast_rates_saturated_ratio = 1.05;  ///< 鏈路飽和判定倍數 1.05
  constexpr auto k_fast_saturated_no_restore = std::chrono::milliseconds(6000);  ///< 飽和降碼後這段時間內不做斷訊拉回
  // §VR-ABR-RESTORE-STEP（2026-11-22）：6 秒過了只代表「先不要拉」，不代表容量回到斷訊前。
  // 塞車把連線弄斷時，一次最多翻倍；翻倍後這段時間內又降碼，這個事件就不再拉。
  constexpr int k_fast_restore_step_factor = 2;
  constexpr auto k_fast_restore_step_guard = std::chrono::seconds(5);
  // 分步之後若立刻回到 healthy，下一個 tick 會排回升。乾淨視窗約 500 ms 一個，
  // 回升一開始就把 fastBitrateChanged 設上，呼叫端會跳過 on_clean，下一階永遠湊不滿。
  // 停 1.5 秒：兩個乾淨視窗（約 1 秒）落在這段裡面，回升還沒開始。最後一階（已到目標）不走這段。
  constexpr auto k_fast_restore_step_hold = std::chrono::milliseconds(1500);
  // §VR-ABR-RESTORE-RETRY（2026-12-06 夜）：分步後被砍＝那時候容量還沒回來，不代表之後也不會回來。區網規則下，
  // 被砍之後這麼久沒有任何降碼，同一個事件再試一次（仍是 ×2 分步、夾在事件開始時的穩定值）。每個事件只試一次
  constexpr auto k_fast_restore_step_retry_quiet = std::chrono::seconds(15);
  // §VR-ABR-STARTUP-HELD（2026-12-06）：還沒有穩定值時，斷訊前的碼率在事件開始前連續撐住這麼久（沒有降過）才一步拉回它
  constexpr auto k_fast_startup_held_min = std::chrono::seconds(3);
  constexpr auto k_fast_saturated_startup_grace = std::chrono::seconds(10);     ///< 開場這段時間的飽和降碼不算
  constexpr double k_fast_shortfall_ratio = 1.15;    ///< §ABR-SHORTFALL：送出 ≥ 收到 × 1.15 才算排隊（避開無線零星掉包的小落差）
  constexpr int k_fast_shortfall_reports = 2;        ///< 連續幾次回報（每 500 ms 一次）
  constexpr int k_fast_shortfall_min_kbps = 5000;    ///< 送出太少時不判（量測誤差大）
  constexpr int k_fast_shortfall_outage_div = 4;     ///< 收到 < 送出 ÷ 4＝斷訊，不算限速器在丟（§VR-ABR-WAN-LOSS）
  constexpr auto k_fast_quality_recent_window = std::chrono::milliseconds(1500); ///< QP 飽和判定視窗 1.5 秒
  constexpr auto k_fast_quality_trim_duration = std::chrono::seconds(10);      ///< quality-trim 連續門檻 10 秒
  constexpr auto k_fast_quality_trim_interval = std::chrono::seconds(3);       ///< quality-trim 間隔 3 秒
  constexpr int k_fast_qp_saturated_x100 = 2000;  ///< 畫質飽和門檻 QP 20（×100）；11-04 實測 22 對 VR 偏鬆（鏡片放大壓縮瑕疵）
  constexpr int k_fast_qp_trim_threshold_x100 = 1500;  ///< 畫質多到用不完的門檻 QP 15（×100）
  // §VR-QP-ROOM（2026-11-20）：畫質門檻。上面兩個（QP 20 停止回升、QP 15 開始回收）是 11 月初定的，穩態 QP 落在 10～18；
  // 在家配戴拿 Steam 內建串流對照（同樣四塊 1152×1152，約 200 Mbps）「糊很多」，那一場我們只送 16～47 Mbps。
  // 現在的規則不看遠近（不看 RTT、不看是不是區網），只看這條線路自己量到的紀錄：
  //   回收門檻固定 QP 6（k_fast_qp_trim_roomy_x100），不隨線路狀況切換。同日審查指出，回收門檻跟著「有沒有餘裕」
  //     切換時，quality-trim 與 quality-restore 會在界線上互相追打（每十幾秒 ±20%）；塞一次車之後在家的寬線路也會被
  //     收回原本的低碼率。所以界線上只留「停止回升」一個動作，沒有反向的力。
  //   停止回升的門檻平常是 QP 10；兩種情況用原本的 QP 20：
  //     (1) 最近 k_fast_roomy_quiet 內因為網路降過碼（剛塞過車，先不要為了畫質往上推）；
  //     (2) 碼率已經接近塞車點：≥ min(k_fast_roomy_ceiling_ratio × eff_congested_kbps(), k_fast_roomy_ceiling_raw_ratio ×
  //         原始塞車點)。塞車點會隨時間放寬（每秒 0.1%、最多 +50%），所以另外夾在原始塞車點的九成，界線永遠到不了
  //         塞車點；離開界線要再低 k_fast_roomy_ceiling_hyst（遲滯）。這條界線在 k_fast_roomy_ceiling_expire 沒再塞車後
  //         失效——單次暫時性的塞車不會變成整場的上限，真正容量有限的線路往上探會再塞、界線就繼續有效。
  //   線路窄的場次碼率本來就被塞車控制壓在容量附近、QP 降不到 20 以下，這些門檻都碰不到，行為和以前相同。
  // 回升仍受碼率上限、解碼吃緊、延遲趨勢三個既有條件管。計量線路（手機熱點）沒有處理：線路自己量不出「要不要省」，
  // 要另外的訊號（見 temp/specs/2026-11-20/rate_unified.md 第 1 期）。
  constexpr int k_fast_qp_saturated_roomy_x100 = 1000;  ///< 平常 QP 10 才算飽和（停止回升）
  constexpr int k_fast_qp_trim_roomy_x100 = 600;        ///< QP 6 以下才回收
  constexpr double k_fast_roomy_ceiling_ratio = 0.8;
  constexpr double k_fast_roomy_ceiling_raw_ratio = 0.9;
  constexpr double k_fast_roomy_ceiling_hyst = 0.94;
  constexpr auto k_fast_roomy_quiet = std::chrono::seconds(30);
  constexpr auto k_fast_roomy_ceiling_expire = std::chrono::seconds(150);
  // §VR-QP-ROOM 退避（2026-11-20 第二輪審查 C12）：界線固定 150 秒失效時，真正容量有限的中等線路（塞車點附近 QP 10～20）
  // 每約 170 秒就會往上探、在同一點再塞一次。改成：界線失效後的探測期（k_fast_roomy_ceiling_probe_window）內又在同一個
  // 塞車點附近（原始塞車點的 0.85～1.15 倍）塞車＝這就是線路的容量，有效期加倍（150→300→600 秒封頂）。
  // 縮回 150 秒的條件（都只看量到的狀況）：碼率爬過原始塞車點的 1.15 倍都沒塞（線路變好了）、在離舊點很遠的地方塞
  // （線路變了）、或很久（有效期＋探測期）沒塞過；換路（on_path_upgraded）也清掉。
  // 在家寬線路不受影響：單次偶發塞車之後沒有在同一點再塞，第一次失效就照舊 150 秒；QP 10 讓碼率爬過舊點的 1.15 倍時
  // 也立刻縮回；而且這條界線只是把停止回升的 QP 門檻從 10 放寬到 20，不是碼率上限。
  constexpr auto k_fast_roomy_ceiling_expire_max = std::chrono::seconds(600);
  constexpr auto k_fast_roomy_ceiling_probe_window = std::chrono::seconds(120);
  constexpr double k_fast_roomy_ceiling_same_lo = 0.85;
  constexpr double k_fast_roomy_ceiling_same_hi = 1.15;
  constexpr double k_fast_decode_p50_ratio = 0.65;  ///< §VR-ABR-WAN：中位數不到週期的這個比例＝解碼器有餘裕，p95 只是排隊
  constexpr auto k_fast_decode_tight_duration = std::chrono::seconds(3);       ///< 解碼吃緊有效時間 3 秒

  // §RATE-UNIFIED 第 0 期（2026-11-20，設計在 temp/specs/2026-11-20/rate_unified.md）：一個 VR session 只有一個碼率決策者。
  // (1) 補包量（on_repair_load）：補包救回來的封包佔影像封包的比例。比「這條線路平常的量」多出 3 個百分點以上＝線路
  //     正在靠補包撐，停止回升（ramp_block_reason 回 "repair"）；降到多不到 1.5 個百分點、再過 2 秒才解除（遲滯）。
  //     「平常的量」是補包比例的慢速平均（時間常數 30 秒、上限 10%）：有些無線環境的成串掉包跟碼率無關（S0：每 500 ms
  //     斷 12 ms、全數補回），固定用 3% 會讓那種線路整場不能回升；量持平約 30 秒後就當成這條線路的底，只擋「再往上多出來」
  //     的部分。quality-trim 收下來的碼率（trim_origin）往回補不受這一條擋——那是回到剛才送得動的碼率，不是加碼。
  // (2) RTT 嚴重膨脹（on_rtt_severe）：舊 AIMD 的「RTT ≥ 4 倍基線且多 200 ms 連 2 輪」原本直接把 VR 降 ×0.75，不經控制器
  //     （沒有冷卻、不記塞車點，控制器接著每秒 +8% 爬回去、5 秒後再被砍）。現在由呼叫端把這個訊號交進來：
  //     單向延遲可用、而且最近幾張的單向延遲沒有比這一場的最低值高出 50 ms＝塞的是上行（頭盔 → host），影像方向沒事，不降；
  //     其餘（沒有單向延遲的 client，或影像方向的延遲也一直很高）照樣降 ×0.75，但走 trigger_cut：有冷卻、記塞車點。
  //     延遲趨勢只抓「正在漲」，佇列塞滿後延遲停在高點、10 秒後趨勢的基準跟上去就看不到了；所以另外留一個這一場的
  //     單向延遲最低值（每秒往上放 0.2 ms 吸收兩端時鐘的漂移）當參考。
  constexpr double k_fast_repair_tight_pct = 3.0;        ///< 補包比例比平常多這麼多（百分點）就停止回升
  constexpr double k_fast_repair_tight_exit_pct = 1.5;   ///< 多不到這麼多才算緩和（遲滯）
  constexpr auto k_fast_repair_tight_hold = std::chrono::milliseconds(2000);  ///< 最後一次超過門檻之後維持多久
  constexpr double k_fast_repair_floor_tau_s = 30.0;     ///< 「平常的量」的時間常數
  constexpr double k_fast_repair_floor_max_pct = 10.0;   ///< 「平常的量」的上限：再高就不當成正常
  // §RATE-UNIFIED 補包量（2026-11-20 第二輪審查 C01／C13）：
  //   比較的量改成最近 k_fast_repair_window（3 秒）各視窗的平均，不是單一 500 ms 視窗：成串、週期性的補包（例如每 1.5 秒
  //   一個視窗 5%、其餘 0）攤平後跟恆定的量一樣，不會觸發。擋著的時候要「單一視窗與 3 秒平均都還多 1.5 個百分點」才續期。
  //   擋回升期間「平常的量」只准往下學：以前照樣往上學，越加碼補越多的線路每一階只擋約 25 秒，最後停在補包 11～13%。
  //   出口：擋了 k_fast_repair_judge 以上、這段期間碼率沒有往上（applied 不高於開始擋時）、3 秒平均也沒有降到開始那 3 秒的
  //   一半以下＝補包量跟碼率無關，放行，並把平常量設成目前的 3 秒平均。補包量有在降時從現在重新計時（會自己解除，或之後持平
  //   再判）。開始擋之前 10 秒內碼率剛往上加過（≥ 3%）＝可能是加碼造成的，等待時間改成 k_fast_repair_judge_related，
  //   而且連續這樣放行一次就加倍（封頂 k_fast_repair_judge_related_max）；自然緩和解除、或判定跟碼率無關時恢復。
  //   所以：成串補包最多擋 25 秒（加碼途中剛好碰上最多 90 秒），之後不再擋；真的越加碼補越多時每一階擋 90、180、360…秒。
  constexpr auto k_fast_repair_window = std::chrono::milliseconds(3000);
  constexpr auto k_fast_repair_judge = std::chrono::seconds(25);
  constexpr auto k_fast_repair_judge_related = std::chrono::seconds(90);
  constexpr auto k_fast_repair_judge_related_max = std::chrono::seconds(600);
  constexpr auto k_fast_repair_related_lookback = std::chrono::seconds(10);  ///< 與 k_fast_stable_window 相同（用同一份 applied 紀錄）
  constexpr double k_fast_repair_related_rise = 1.03;
  constexpr double k_fast_repair_decrease_ratio = 0.5;
  constexpr auto k_repair_window_stale = std::chrono::seconds(10);  ///< 補包視窗這麼久還估不出封包數＝資料過時

  /**
   * @brief 第三輪審查 C07／C08／C09：補包比例的視窗（stream.cpp run_abr_aimd 用，呼叫端握 abrMutex）。
   *
   * 補包累計（vrRepairAccum）涵蓋的是「上一次取走到現在」，分母要用這段實際經過的時間，不能用呼叫端的名目視窗
   * （ping-tick 固定傳 500 ms；FEC status 停下後的第一個 ping-tick 常涵蓋 1.0～1.2 秒，比例被高估最多約 2.4 倍）。
   * 而且只在估得出封包數（≥ min_expected）時才取走：以前估不出來（碼率低於約 4.5 Mbps 的 500 ms 視窗）也取走，
   * 比例回 −1 被丟掉，低碼率時控制器整段看不到補包量。估不出來就留著，和下一輪合起來算。
   */
  struct repair_window_t {
    steady::time_point start {};  ///< 上一次取走的時刻（{}＝還沒取過）

    /// expected_packets(ms)：照目前碼率這段時間大約送出幾個影像封包。caller_ms：呼叫端的視窗（只用在第一次，當成起點）。
    /// 回傳 > 0：這次結算，值＝分母的實際經過時間（ms），呼叫端取走累計值；
    /// 0：封包數估不出來（不到 min_expected），這次不取，累計值與起點都留給下一輪；
    /// −1：起點已超過 k_repair_window_stale 仍估不出來（碼率估不出來之類）＝資料過時，呼叫端取走丟掉、從現在重新起算
    template<class F>
    long long settle(steady::time_point now, long long caller_ms, int min_expected, F &&expected_packets) {
      if (caller_ms <= 0) {
        return 0;  // fast-loss 之類沒有視窗的呼叫：不結算
      }
      if (start == steady::time_point {} || now < start) {
        start = now - std::chrono::milliseconds(caller_ms);  // 第一次：照舊用呼叫端的視窗
      }
      const long long win = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
      if (win <= 0) {
        return 0;
      }
      if (expected_packets(win) >= min_expected) {
        start = now;
        return win;
      }
      if (now - start >= k_repair_window_stale) {
        start = now;
        return -1;
      }
      return 0;
    }
  };

  constexpr double k_fast_rtt_severe_owd_excess_ms = 50.0;  ///< 單向延遲比這一場最低值高出這麼多＝影像方向也在排隊
  constexpr double k_fast_owd_floor_leak_ms_per_s = 0.2;    ///< 單向延遲最低值每秒往上放寬（時鐘漂移）

  // §ABR-LOSSRATE／慢爬常數（11-04）
  constexpr auto k_fast_congest_episode = std::chrono::seconds(5);         ///< 同一次塞車的視窗：5 秒內後續刀不覆寫塞車點
  constexpr auto k_fast_loss_rate_window = std::chrono::seconds(20);       ///< 丟包率視窗 20 秒
  constexpr int k_fast_loss_rate_threshold = 4;                            ///< 視窗內隨機丟包次數門檻
  constexpr auto k_fast_loss_rate_cap_duration = std::chrono::seconds(60); ///< 降後上限維持 60 秒
  constexpr int k_fast_loss_rate_min_kbps = 10000;                         ///< 低於此值不再因丟包率降碼
  // §ABR-LOSSRATE-VERIFY（11-07）
  constexpr auto k_fast_loss_rate_trial = std::chrono::seconds(30);        ///< 降碼後觀察多久
  constexpr auto k_fast_loss_rate_settle = std::chrono::seconds(2);        ///< 降碼生效前的丟包不算
  constexpr double k_fast_loss_rate_effective_ratio = 0.6;                 ///< 降後頻率要低於降前的這個比例才算有效
  constexpr auto k_fast_loss_rate_off = std::chrono::minutes(10);          ///< 無效時停用這條規則多久
  // §VR-ABR-WAN（2026-12-04）：往返時間長的路徑（外出、經 VPN）用另一組規則，區網與家用 Wi-Fi 完全不變。說明見檔頭
  constexpr int k_wan_enter_rtt_ms = 12;             ///< 往返時間下限到這裡才算外地
  constexpr int k_wan_leave_rtt_ms = 8;              ///< 降到這以下就恢復區網規則（遲滯）
  constexpr int k_wan_enter_rtt_far_ms = 7;          ///< 對方是公網或 Tailscale 位址時的門檻：同城光纖只有 8～11 ms，一樣會塞
  constexpr int k_wan_leave_rtt_far_ms = 6;          ///< 在家用 Tailscale 位址連、實際走區網通常在 5 ms 以下（2.1.197 以前 Windows 的時鐘會讀成 1～2 ms，門檻是 4）
  constexpr auto k_wan_confirm = std::chrono::seconds(3);  ///< 對方不是外地位址時要觀察這麼久（區網第一筆 RTT 可能剛好碰上一次抖動；2.1.197 以前 Windows 還會因時鐘粒度讀成 16 ms）
  constexpr auto k_wan_undo = std::chrono::seconds(5);     ///< 開場這段時間內發現其實是區網，起始碼率直接還原；之後才換回區網就照常回升
  constexpr int k_wan_start_kbps = 20000;            ///< 外地路徑的起始碼率：容量未知，從這裡探上去
  constexpr double k_wan_queue_cut_ms = 18.0;        ///< 常駐佇列（視窗內最低的多餘延遲）到這裡就降碼
  constexpr double k_wan_queue_busy_ms = 8.0;       ///< 常駐佇列到這裡：丟包算塞車、暫停回升
  constexpr auto k_wan_queue_window = std::chrono::milliseconds(450);
  constexpr double k_wan_floor_leak_ms_per_s = 1.0;  ///< 單向延遲基準往上放寬的速度（換路、時鐘漂移）
  constexpr auto k_wan_settle = std::chrono::milliseconds(900);  ///< 降碼後至少隔這麼久（再加往返時間）才採信下一個訊號
  constexpr auto k_wan_plateau = std::chrono::seconds(6);        ///< 降碼後在塞車點附近停留多久才再往上探
  constexpr auto k_wan_plateau_max = std::chrono::seconds(24);
  constexpr auto k_wan_plateau_max_low = std::chrono::seconds(10);  ///< 塞車點低於 k_wan_low_kbps 時的上限：畫質差，容量回來要早點發現
  constexpr int k_wan_low_kbps = 15000;
  // §VR-ABR-WAN-DROP（2026-12-05）：見檔頭
  constexpr int k_wan_short_frames = 4;                                       ///< 至少幾幀只收到一部分
  constexpr int k_wan_short_run = 3;                                          ///< 其中至少幾幀是連號
  constexpr auto k_wan_short_episode = std::chrono::milliseconds(700);        ///< 這麼久沒有收不齊的幀＝這一次結束
  constexpr auto k_wan_short_span = std::chrono::milliseconds(35);            ///< 這些幀至少橫跨多久（單次成串丟包只有一兩幀）
  constexpr double k_wan_short_deep = 0.60;                                   ///< 收到不到這個比例才可以這麼快判定
  constexpr auto k_wan_short_span_mild = std::chrono::milliseconds(170);      ///< 只少一點：也可能是一陣無線干擾，看久一點
  constexpr double k_wan_short_queue_ms = 12.0;                               ///< 收得齊的最後幾幀多花這麼久＝在排隊（容量掉了佇列會先長起來，無線干擾不會）
  constexpr auto k_wan_short_span_noqueue = std::chrono::milliseconds(300);   ///< 沒有在排隊：無線干擾常有 100～250 ms，連續收不齊這麼久才算容量掉了
  constexpr auto k_wan_short_gap = std::chrono::milliseconds(100);            ///< 兩張收不齊的幀隔這麼久＝中間有收得齊的
  constexpr auto k_wan_short_window = std::chrono::milliseconds(250);         ///< 只看最近送出的這一段
  constexpr auto k_wan_short_encode_lag = std::chrono::milliseconds(20);      ///< 改碼率到編碼器真的照新碼率出
  constexpr double k_wan_short_target = 0.65;                                 ///< 降到估計容量的幾成（留一點讓佇列排空）
  constexpr auto k_wan_drop_no_rebase = std::chrono::seconds(5);              ///< 這段時間內不把高延遲當成換了較遠的路
  constexpr auto k_wan_short_judge = std::chrono::seconds(10);                ///< 降過之後這段時間內檢查有沒有用
  // §VR-ABR-WAN-FEEL（2026-12-05）：見檔頭。門檻來自 12-04 晚與 12-05 早同一條線路的兩場（缺包佔影像封包的比例，10 秒平均）
  constexpr auto k_wan_feel_window = std::chrono::seconds(8);                 ///< 缺包比例看最近多久
  constexpr double k_wan_feel_hold_pct = 0.85;                                ///< 到這裡停止回升（20～28 Mbps 時 0.68、31 Mbps 時 0.95）
  constexpr double k_wan_feel_cut_pct = 1.15;                                 ///< 到這裡往回降（34～39 Mbps 時 1.07、40 Mbps 時 1.43）
  constexpr double k_wan_feel_sample_max_pct = 25.0;                          ///< 單一視窗最多算這麼多：斷訊不是線路平常的丟包
  constexpr double k_wan_feel_step = 0.80;                                    ///< 一次降到幾成：兩場的梯度是降兩成、缺包少約三成
  constexpr int k_wan_feel_min_kbps = 8000;                                   ///< 低於這裡不照這一組降（12-04 晚 3～6 Mbps 仍有 0.5%）
  constexpr auto k_wan_feel_settle = std::chrono::seconds(2);                 ///< 降後這段時間的量不算（還是舊碼率的）
  constexpr auto k_wan_feel_trial = std::chrono::seconds(14);                 ///< 丟包那一條降後多久判定（成串丟包的 8 秒平均起伏很大，看 12 秒）
  constexpr auto k_wan_feel_trial_rtt = std::chrono::seconds(10);             ///< 往返時間那一條
  constexpr double k_wan_feel_effective = 0.85;                               ///< 降後的缺包低於降前的這個比例＝有效（兩場的梯度：降兩成約少三成）
  constexpr double k_wan_feel_effective_rtt = 0.85;
  constexpr double k_wan_feel_slow_tau_s = 20.0;                              ///< 「降前」用的慢速平均：只拿觸發當下那 8 秒會挑到偏高的一段
  constexpr double k_wan_feel_steady = 0.97;                                  ///< 最近 8 秒碼率沒有加過這麼多才試（降前的量要是現在這個碼率的）
  constexpr double k_wan_feel_hold_exit_pct = 0.70;                           ///< 回到這裡以下才算緩和（遲滯）
  constexpr auto k_wan_feel_cap = std::chrono::seconds(60);                   ///< 有效時上限留在降後的值多久
  constexpr auto k_wan_feel_gap = std::chrono::seconds(5);                    ///< 判定之後隔多久才可以再降
  constexpr auto k_wan_feel_stuck = std::chrono::seconds(20);                 ///< 擋著回升這麼久沒緩和就試一刀
  constexpr auto k_wan_feel_stuck_related = std::chrono::seconds(90);         ///< 擋之前碼率剛加過（多半就是加碼造成的）
  constexpr double k_wan_feel_base_tau_s = 300.0;                             ///< 「線路本來就有的丟包」衰減的時間常數
  constexpr double k_wan_feel_rtt_ms = 10.0;                                  ///< 往返時間中位數比最低值高這麼多＝在排隊
  constexpr double k_wan_feel_rtt_exit_ms = 7.0;
  constexpr auto k_wan_feel_rtt_window = std::chrono::seconds(3);
  constexpr auto k_wan_feel_rtt_hold = std::chrono::seconds(3);               ///< 持續這麼久才停止回升
  constexpr auto k_wan_feel_rtt_cut = std::chrono::seconds(6);                ///< 持續這麼久就降（判定無關一次加倍）
  constexpr auto k_wan_feel_rtt_cut_max = std::chrono::seconds(60);
  constexpr double k_wan_feel_rtt_leak_ms_per_s = 0.02;                       ///< 往返時間最低值每秒往上放寬
  constexpr auto k_wan_feel_rtt_quiet = std::chrono::seconds(30);             ///< 這麼久沒有因為塞車降碼，往返時間那一條才動作
  constexpr auto k_wan_feel_ref_keep = std::chrono::seconds(180);             ///< 「降後慢慢加」維持多久
  constexpr double k_wan_feel_overturn = 1.0;                                ///< 降後的碼率又量到降前的這個比例以上＝上一刀的「有效」判錯了
  constexpr double k_wan_feel_overturn_near = 1.05;                           ///< 離降後的碼率這麼近才算「在降後的碼率」

  // §VR-ABR-WAN-LOSS（2026-12-05 午）：見檔頭
  constexpr int k_wan_loss_floor_kbps = 10000;                                ///< 沒有排隊證據的降碼最低到這裡（那一場 12.7 Mbps 與 8 Mbps 缺包一樣多）
  constexpr double k_wan_loss_proven_ratio = 0.5;                             ///< 或確認過送得動的碼率的這個比例，取大的
  constexpr auto k_wan_loss_proven_keep = std::chrono::minutes(5);            ///< 確認過的碼率多久沒再確認就作廢
  constexpr double k_wan_loss_proven_recv = 0.9;                              ///< 收到 ≥ 送出的這個比例才算送得動
  constexpr int k_wan_loss_deep_reports = 3;                                  ///< 連續幾筆回報（每 500 ms）都少一成以上＝限速器在丟
  constexpr double k_wan_loss_deep_min = 0.10;
  constexpr double k_wan_loss_deeper_ratio = 0.70;                            ///< 收到不到送出的七成（但不是斷訊）
  constexpr int k_wan_loss_deeper_reports = 2;                                ///< 這種只要連續兩筆
  constexpr auto k_wan_loss_queue_recent = std::chrono::milliseconds(1500);   ///< 常駐佇列剛消掉這麼久以內仍算有排隊證據
  constexpr auto k_wan_loss_decode_quiet = std::chrono::milliseconds(1500);   ///< 解碼負載的回報：這麼久以內有丟包、補包就不採用
  // §VR-ABR-LAN-LOSS（2026-12-07）：見檔頭。區網規則下沒有延遲證據的丟包刀最低到「確認過送得動的碼率」的這個比例
  constexpr double k_lan_loss_proven_ratio = 0.5;
  constexpr int k_lan_loss_floor_kbps = 10000;                                ///< 還沒有確認過的碼率時的保底（同外地；12-07 實測丟包從開場就有時 18 秒內降到 2 Mbps）
  constexpr auto k_lan_loss_proven_keep = std::chrono::minutes(5);            ///< 確認過的碼率多久沒再確認就作廢
  constexpr double k_lan_loss_proven_recv = 0.9;                              ///< 收到 ≥ 送出的這個比例才算送得動（12-06 那場 75 Mbps 時 96.6%）
  // §VR-ABR-UNDERUSE-1214（見 lan_proven_ramp_step）：確認過的碼率以下每秒回升的比例（＝塞車點八成以下的乘法回升）、
  // 快爬之後多久內的延遲刀算「快爬失敗」
  constexpr double k_lan_proven_ramp_rate = 0.08;
  constexpr auto k_lan_proven_ramp_fail_window = std::chrono::seconds(5);
  constexpr double k_lan_proven_ramp_margin = 1.25;  ///< 確認值至少是塞車點的這個倍數才快爬
  constexpr double k_lan_proven_ramp_load = 0.7;     ///< 10 秒內每一筆送出至少是套用碼率的這個比例，才算快爬用的確認值
  // §VR-ABR-WAN-HITCH（規則見檔頭）
  constexpr double k_wan_hitch_hold_per_s = 2.5;                              ///< 每秒這麼多張要等補包或救不回就停止回升（半速 72 Hz 那一場 0.8～1.9、全速 12.5 Mbps 2.0～3.4、19 Mbps 以上 4～7）
  constexpr double k_wan_hitch_exit_per_s = 2.0;                              ///< 回到這裡以下才解除（遲滯）
  constexpr double k_wan_hitch_effective = 0.90;                              ///< 降後的次數低於降前的這個比例＝有效（降兩成、次數應該少兩成）
  constexpr double k_wan_hitch_min_per_s = 2.0;                               ///< 降前不到這麼多次就不拿次數判定（已經夠少，不必為了它再降）
  constexpr double k_wan_hitch_unrelated = 0.97;                              ///< 降後的次數仍有降前的這個比例以上才記成線路本來就有的（8～12 秒只有二三十次，起伏約兩成；0.90～0.97 之間不下結論）
  constexpr double k_wan_hitch_slow_per_s = 1.25;                             ///< 次數到這裡（門檻的一半）回升就放慢，8 秒的統計才跟得上
  constexpr int k_wan_hitch_unrelated_trials = 2;                             ///< 連續這麼多次試驗都判成無關才記（一次判錯約一成半，兩次約 2%）
  // §VR-ABR-WAN-CEIL（2026-12-06，規則見檔頭）
  constexpr double k_wan_hitch_slow_exit = 0.70;                              ///< 放慢的遲滯：回到門檻的這個比例以下才解除
  constexpr double k_wan_hitch_ref_fps = 144.0;                               ///< 放慢的門檻是照這個幀率定的
  constexpr double k_wan_hitch_fps_scale_min = 0.30;                          ///< 幀率再低也不低於這個倍數（8 秒只剩兩三次，太吵）
  constexpr double k_wan_slow_rate = 0.005;                                   ///< 放慢時每秒回升的比例
  constexpr double k_wan_guard_rate = 0.02;                                   ///< 探頂結束後，超過確認過的碼率每秒最多加這麼多（10 秒 1.22 倍）
  constexpr double k_wan_trouble_near = 0.70;                                 ///< 到上界的這個比例就開始慢慢試探
  constexpr double k_wan_trouble_probe = 0.005;                               ///< 試探的速度：出事後安靜期內每秒這麼多
  constexpr double k_wan_trouble_probe_max = 0.02;                            ///< 安靜期過後每過一個安靜期加倍，最多到這裡
  constexpr auto k_wan_trouble_quiet = std::chrono::seconds(60);              ///< 安靜期
  constexpr auto k_wan_trouble_quiet_max = std::chrono::seconds(240);         ///< 同一點附近再出事就加倍，最多到這裡
  constexpr double k_wan_feel_revert_jump = 1.30;                             ///< 體感撤銷正常是還回兩成（1.25 倍）；超過這個倍數＝中間有別的刀
  constexpr double k_wan_trouble_same_lo = 0.80;
  constexpr double k_wan_trouble_same_hi = 1.25;
  constexpr double k_wan_loss_feel_step_min = 0.90;                           ///< loss-feel 降不到這個比例以下（已經貼著保底）就不試
  // §VR-ABR-WAN-CEIL2（2026-12-06 午，規則見檔頭）
  constexpr double k_wan_trouble_over_rate = 0.001;                           ///< 到了上界本身之後每秒最多加這麼多（一分鐘約 1.06 倍）
  // §VR-ABR-WAN-LOW（2026-12-26，規則見檔頭）：外地低碼率的塞車點要記得住
  constexpr double k_wan_low_near = 0.90;                                     ///< 到了點的九成才開始壓抑，以下照常快爬；回升一步也不跨過這裡
  constexpr double k_wan_low_far = 1.05;                                      ///< 超過點的 1.05 倍就照原本規則（已經離開那個低碼率塞車點）
  constexpr auto k_wan_low_hold = std::chrono::seconds(30);                   ///< 塞車後這麼久內最慢（先別急著衝回去再塞一次）
  constexpr double k_wan_low_hold_rate = 0.001;                               ///< 塞車後 k_wan_low_hold 內每秒最多加 0.1%
  constexpr double k_wan_low_probe = 0.004;                                   ///< 過了 k_wan_low_hold 之後每秒最多加 0.4%（附近慢慢試探）
  constexpr auto k_wan_trouble_over_quiet = std::chrono::seconds(300);        ///< 上界以上維持最慢，直到這麼久（且不短於安靜期兩倍）沒出事
  constexpr auto k_wan_feel_band_keep = std::chrono::minutes(5);              ///< 兩次體感刀隔多久以內才算「同一個碼率帶累積兩次」
  constexpr double k_wan_feel_band_climb = 1.05;                              ///< 第二刀降前至少是第一刀降後的這個倍數（中間真的爬回去過；降後慢爬幾 % 不算）
  constexpr auto k_wan_held_window = std::chrono::seconds(60);                ///< 撐住多久才算「撐住過」（上界下修不低於它）
  constexpr auto k_wan_held_keep = std::chrono::minutes(5);                   ///< 撐住過的碼率多久沒再撐住就不算「最近」
  // §VR-ABR-WAN-CLIMB（2026-12-17，規則見檔頭）
  constexpr auto k_wan_climb_wait = std::chrono::seconds(20);                 ///< 次數擋著回升這麼久、這段時間沒有救不回的幀，就往上試一步
  constexpr auto k_wan_climb_wait_max = std::chrono::seconds(160);            ///< 同一點再失敗間隔就加倍，最多到這裡
  constexpr auto k_wan_climb_wait_max_lost = std::chrono::seconds(600);       ///< 失敗時掉了幀（看得到的停頓，不只是排隊一下）：最多到這裡
  constexpr double k_wan_climb_step = 1.20;                                   ///< 一步的倍數（一步至少 10 秒：同 slow-guard 的「10 秒最多 1.22 倍」）
  constexpr double k_wan_climb_step_min = 1.05;                               ///< 撞到容量之後步幅減半，最小到這裡
  constexpr double k_wan_climb_step_small = 1.15;                             ///< 比這小的一步，次數該多出來的量比起伏還小：明顯偏向有關才算失敗
  constexpr auto k_wan_climb_settle = std::chrono::seconds(2);                ///< 每一步前這段時間的次數不算（還有舊碼率的）
  constexpr auto k_wan_climb_obs = std::chrono::seconds(8);                   ///< 每一步至少看這麼久
  constexpr auto k_wan_climb_obs_max = std::chrono::seconds(16);              ///< 分不出來就繼續看，最多這麼久
  constexpr auto k_wan_climb_ref = std::chrono::seconds(60);                  ///< 往哪邊試、試之前的參考值都看最近這麼久（每秒 2.7 次時約 150 次，起伏不到一成）
  constexpr double k_wan_climb_lean = 0.5;                                    ///< score 偏這麼多（約 1.65 比 1）就決定往哪邊試；不到就是看不出來
  constexpr double k_wan_climb_related = 1.0;                                 ///< hitch_evidence_t::score 到這裡不必再看＝次數跟著碼率變多（約 2.7 比 1）
  constexpr double k_wan_climb_sure = 2.0;                                    ///< score 到這麼負（約 7.4 比 1）才記成線路本來就有的；記了之後要反過來這麼正才推翻
  constexpr double k_wan_climb_jump = 1.35;                                   ///< 這一階的次數比參考值多這麼多、而且超過起伏＝從這一階起變差
  constexpr double k_wan_climb_jump_sigma = 2.5;
  constexpr int k_wan_climb_lost_max = 2;                                     ///< 一步裡救不回的事件到這麼多次就退回（一次掉三張以上直接算到）
  constexpr auto k_wan_climb_lost_gap = std::chrono::milliseconds(500);       ///< 同一張幀的 FEC status 與 LOSS 回報差不多同時到，這麼近算同一次
  constexpr double k_wan_climb_near_fail = 0.90;                              ///< 下一步到上次失敗點的這個比例以上才要等加長的間隔
  constexpr auto k_wan_climb_own_keep = std::chrono::minutes(5);              ///< 記的次數多久沒再確認就作廢

  // §ABR-RESTORE-STABLE（11-08）
  constexpr auto k_fast_stable_window = std::chrono::seconds(10);          ///< 撐住多久才算穩定
  constexpr auto k_fast_stable_hist_keep = std::chrono::seconds(120);      ///< 穩定值的變化留多久（斷訊事件拉回時查開始時的值）
  constexpr auto k_fast_restore_fail_window = std::chrono::seconds(5);     ///< 拉回後多久內又降碼算拉回失敗

  // §VR-FEC-WAN（2026-12-05）：見 wan_fec_t
  constexpr auto k_wan_fec_hold = std::chrono::seconds(10);       ///< 最後一張救不回的幀之後至少維持多久
  constexpr auto k_wan_fec_hold_max = std::chrono::seconds(240);
  constexpr auto k_wan_fec_every = std::chrono::seconds(5);       ///< 每隔多久降一階
  constexpr int k_wan_fec_step = 5;
  constexpr int k_wan_fec_quick = 10;                             ///< 很快降到「基準＋這麼多」；再往下要安靜更久
  constexpr auto k_wan_fec_quiet = std::chrono::seconds(30);
  constexpr auto k_wan_fec_need_window = std::chrono::seconds(10);
  constexpr int k_wan_fec_needs_nack = 1;                         ///< 有補包：視窗內再低一階就要靠補包的 block 可以有幾個
  constexpr auto k_wan_fec_congest = std::chrono::milliseconds(1500);
  constexpr auto k_wan_fec_retry = std::chrono::seconds(120);     ///< 降了之後這麼快又救不回＝降太低（間歇的小成串丟包常隔半分鐘以上）
  constexpr auto k_wan_fec_settle = std::chrono::milliseconds(1500);  ///< 塞車那次升高：最後一張救不回的幀過了這麼久才退回
  constexpr auto k_wan_fec_back_wrong = std::chrono::seconds(10);   ///< 退回之後這麼快又因為救不回而升＝退錯了

  /**
   * @brief §VR-FEC-WAN：外地線路的 FEC 回降規則。升高照舊（救不回的幀，每次 +10%，上限 40%），只有回降不同。
   *
   * 原本只要有補包、或缺包 ≥ 1%，30 秒的回降就重新計時。外地線路每秒都有零星掉包，FEC 一升到 40% 就整場不降
   * （12-04 桌球 4 分鐘、12-05 模擬線路 95 秒），兩成頻寬拿去送備用資料；而 12-05 那場靠 FEC 還原的 541 個 block
   * 每一個用基準 10% 也救得回。改成看「再低一階還夠不夠」：
   *   - 10 秒內沒有救不回的幀，也沒有（有補包時最多一個）block 用掉「再低一階就沒有」的那些 parity → 每 5 秒降 5%。
   *     真的成串丟包的線路（12-04 22:02 每 10 秒有 40 幾個 block 要靠升高的部分）自然停在高檔。
   *   - 停在基準＋10%（20%）；再往下要 30 秒沒有救不回的幀。補包要多等一個往返，限速器也常只丟一兩成，20% 剛好蓋得住。
   *   - 降了之後 30 秒內又有救不回的幀＝降太低，下次多等一倍（10 → 20 → 40 → 60 秒）。
   *   - 升高的前後 1.5 秒內控制器因為塞車降過碼：佇列滿了、幀的尾巴連 parity 一起被丟掉，加 FEC 沒有用還更塞，
   *     退回升高前的值（不低於基準＋10%），也不算「降太低」。
   *   - 退回要等丟幀停了（最後一張救不回的幀過了 1.5 秒）。2026-12-05 的場次升到 40% 之後 0.2～0.8 秒就退回 30%，
   *     接著又丟幀再升，2 分鐘 3 次：降碼還沒生效、幀還在丟的時候就退，下一張救不回的幀又把它升回去。
   *   - 退回之後 10 秒內又因為救不回的幀而升＝這條線路的丟幀不是佇列造成的（限速器直接丟、成串丟包剛好碰上降碼），
   *     多的 parity 有在用：2 分鐘內不再照這一條退，交給上面「再低一階還夠不夠」的規則慢慢降。
   */
  struct wan_fec_t {
    /// 靠 FEC 還原的 block 缺的片數，再低一階的 parity 就不夠
    void on_need(steady::time_point now) {
      needs_.push_back(now);
      drop_old_needs(now);  // 區網不會有人呼叫 next()，這裡也要清
    }

    /// 有救不回的幀；FEC 因此從 from_pct 改成 to_pct（沒有升就傳一樣的值）
    void on_lost(int from_pct, int to_pct, steady::time_point now) {
      if (to_pct > from_pct) {
        if (taken_back_at_ != steady::time_point {} && now - taken_back_at_ <= k_wan_fec_back_wrong) {
          no_take_back_until_ = now + k_wan_fec_retry;
          ++take_back_misses_;
          taken_back_at_ = {};  // 一次退回只算一次：救不回的幀常常一口氣升兩階
        }
        if (raised_at_ == steady::time_point {} || now - raised_at_ > k_wan_fec_congest) {
          raise_since_ = now;  // 新的一串（連續幾張救不回會一口氣升好幾階）
          before_pct_ = from_pct;
          hold_before_ = hold_;
          if (lowered_at_ != steady::time_point {} && now - lowered_at_ <= k_wan_fec_retry) {
            hold_ = std::min<std::chrono::seconds>(hold_ * 2, k_wan_fec_hold_max);
          } else {
            hold_ = k_wan_fec_hold;
          }
        }
        raised_at_ = now;
      }
      lost_at_ = now;
    }

    /// 每約 500 ms 一次：這一刻該用多少（不變就回 cur）。nack＝有協商補包；congest_cut＝控制器最近一次因為塞車降碼
    int next(int cur, int base, bool nack, steady::time_point congest_cut, steady::time_point now) {
      drop_old_needs(now);
      if (cur <= base) {
        return cur;
      }
      const int quick = base + k_wan_fec_quick;
      const auto quiet = now - lost_at_;
      if (before_pct_ > 0 && now < no_take_back_until_) {
        before_pct_ = 0;  // 最近才退錯過一次：這次升高照一般的規則回降
      }
      if (before_pct_ > 0 && quiet >= k_wan_fec_settle && congest_cut != steady::time_point {} &&
          congest_cut >= raise_since_ - k_wan_fec_congest && congest_cut <= raised_at_ + k_wan_fec_congest) {
        const int back = std::max(quick, before_pct_);
        before_pct_ = 0;
        hold_ = hold_before_;
        if (back < cur) {
          taken_back_at_ = now;
        }
        return std::min(cur, back);
      }
      if (quiet < hold_ || (cur <= quick && quiet < k_wan_fec_quiet) || now - lowered_at_ < k_wan_fec_every ||
          static_cast<int>(needs_.size()) > (nack ? k_wan_fec_needs_nack : 0)) {
        return cur;
      }
      lowered_at_ = now;
      return std::max(cur > quick ? quick : base, cur - k_wan_fec_step);
    }

    int hold_s() const {
      return static_cast<int>(hold_.count());
    }

    /// 「塞車升高退回」之後馬上又要升的次數（每次停用那條規則 k_wan_fec_retry）
    int take_back_misses() const {
      return take_back_misses_;
    }

  private:
    void drop_old_needs(steady::time_point now) {
      while (!needs_.empty() && now - needs_.front() > k_wan_fec_need_window) {
        needs_.pop_front();
      }
    }

    std::deque<steady::time_point> needs_;
    steady::time_point lost_at_ {};      ///< 最近一張救不回的幀
    steady::time_point raise_since_ {};  ///< 這一串連續升高的第一次
    steady::time_point raised_at_ {};
    steady::time_point lowered_at_ {};
    std::chrono::seconds hold_ = k_wan_fec_hold;
    std::chrono::seconds hold_before_ = k_wan_fec_hold;
    int before_pct_ = 0;  ///< 這一串升高之前的值（0＝沒有要退回的）
    steady::time_point taken_back_at_ {};       ///< 最近一次照「塞車升高」退回
    steady::time_point no_take_back_until_ {};  ///< 這之前不照「塞車升高」退回
    int take_back_misses_ = 0;
  };

  /**
   * @brief §VR-ABR-WAN-CLIMB：每秒要等補包或救不回的幀數，跟碼率有沒有關係。
   *
   * 一筆＝一段時間的次數，和那段時間的碼率是起點的幾倍。比的是兩個預測：次數跟碼率無關（每秒一樣多），或跟碼率成正比
   * （12-05 晚那條線路）。把總次數當成已知，兩個預測只差「這些次數怎麼分配到各段時間」，所以不必先知道線路每秒有幾次。
   * 單獨比「加之前」與「加之後」各 10 秒分不出來：加兩成應該多兩成，而每秒 12 次的 10 秒本身就有一成的起伏。
   * 每多爬一階，兩個預測就差得更遠，證據累積得越快。
   */
  struct hitch_evidence_t {
    void add(int frames, double secs, double ratio) {
      frames_ += frames;
      secs_ += secs;
      frames_log_ += frames * std::log(ratio);
      ratio_secs_ += ratio * secs;
    }
    /// 兩個預測的對數似然差：> 0＝比較像跟碼率成正比，< 0＝比較像跟碼率無關（每差 1 是 2.7 倍的把握）
    double score() const {
      return secs_ > 0.0 && ratio_secs_ > 0.0 ? frames_log_ - frames_ * std::log(ratio_secs_ / secs_) : 0.0;
    }
    double per_s() const { return secs_ > 0.0 ? frames_ / secs_ : 0.0; }
    double secs() const { return secs_; }

  private:
    double frames_ = 0.0;
    double secs_ = 0.0;
    double frames_log_ = 0.0;  ///< 次數 × ln(倍數) 的和
    double ratio_secs_ = 0.0;  ///< 秒數 × 倍數的和
  };

  class fast_controller_t {
  public:
    enum class severity_e {
      moderate,
      fast,
    };

    explicit fast_controller_t(int configured_kbps)
      : configured_kbps_(std::max(1, configured_kbps)),
        cap_kbps_(std::max(1, configured_kbps)),
        cap_req_kbps_(std::max(1, configured_kbps)),
        applied_kbps_(std::max(1, configured_kbps)),
        current_target_kbps_(std::max(1, configured_kbps)) {}

    void set_configured_kbps(int configured_kbps) {
      // §REVIEW-1215 R025：只往下夾是既有介面契約；呼叫端每輪都會再呼叫 set_cap_kbps，用新的 configured 重算上限。
      if (configured_kbps > 0) {
        configured_kbps_ = configured_kbps;
        if (cap_kbps_ > configured_kbps_) {
          cap_kbps_ = configured_kbps_;
        }
        cap_kbps_ = std::min(cap_kbps_, rate_div_cap_kbps());
      }
    }

    void set_cap_kbps(int cap_kbps) {
      if (cap_kbps > 0) {
        cap_req_kbps_ = cap_kbps;
        cap_kbps_ = std::min({configured_kbps_, cap_kbps, rate_div_cap_kbps()});
      }
    }

    /// §VR-RATE-ENC（2026-11-20 第二輪審查 C11）：串流目前「每 div 張送一張」（編碼端已套用的分頻）。
    /// 半速時編碼器的設定值是 min(applied × div, max(建立時的碼率, applied))（video.cpp apply_encoder_bitrate），
    /// 每秒實際送出 = 設定值 ÷ div，applied 超過「建立時的碼率 ÷ div」的部分根本送不出去：控制器在那一段的降碼沒有作用、
    /// 塞車點記成虛構的值，升回全速時編碼器設定直接等於 applied、線上流量一下翻倍。所以半速期間上限夾在
    /// configured ÷ div，applied 永遠等於實際送出量；升回全速時 applied 就是半速時實際送出的量，之後照 RAMP 往上爬。
    /// 回傳 true＝分頻有變（呼叫端印 log）
    bool set_rate_div(int div) {
      div = std::max(1, div);
      if (div == rate_div_) return false;
      rate_div_ = div;
      cap_kbps_ = std::min({configured_kbps_, cap_req_kbps_, rate_div_cap_kbps()});
      return true;
    }
    int rate_div() const { return rate_div_; }

    /// now：這一拍的時刻。外部把碼率降下來時，分步拉回要用它判斷是不是在 5 秒內。
    /// 不傳（{}）時先記住有降過，下一個帶時刻的入口再判斷。既有呼叫不傳，沒有分步時沒有作用。
    /// 不在這裡改 fast_cut_base_applied_：這支函式也用來確認控制器自己的第一刀。基準跟著降的話，
    /// 同一秒第二刀會從「第一刀之前的碼率 × 係數」變成「第一刀結果 × 係數」，既有的第二刀深度就變了。
    /// 外部砍到比第二刀還低時，由 trigger_cut 用現在的 applied 再乘同一個係數。
    void set_applied_kbps(int applied_kbps, steady::time_point now = {}) {
      if (applied_kbps > 0) {
        note_wan_rate(applied_kbps, now);
        if (applied_kbps < applied_kbps_) {
          if (now != steady::time_point {}) {
            note_restore_step_cut(now);
          } else if (restore_step_at_ != steady::time_point {}) {
            restore_step_external_drop_ = true;
          }
        }
        applied_kbps_ = applied_kbps;
      }
    }

    int configured_kbps() const { return configured_kbps_; }
    int cap_kbps() const { return cap_kbps_; }
    int applied_kbps() const { return applied_kbps_; }
    int current_target_kbps() const { return current_target_kbps_; }
    fast_state_e state() const { return state_; }
    const char *state_str() const { return fast_state_name(state_); }
    const char *last_reason() const { return last_reason_.c_str(); }
    int cuts() const { return cuts_count_; }
    int ramps() const { return ramps_count_; }
    int trims() const { return trims_count_; }
    int random_losses() const { return random_loss_events_; }
    int loss_rate_cuts() const { return loss_rate_cuts_; }
    int loss_rate_reverts() const { return loss_rate_reverts_; }
    /// §ABR-LOSSRATE-VERIFY：撤銷時記下降前／降後的丟包頻率（每 10 秒幾次），給呼叫端印 log
    double loss_rate_pre_per10s() const { return lr_pre_rate_ * 10.0; }
    double loss_rate_post_per10s() const { return lr_post_rate_ * 10.0; }
    bool loss_rate_disabled(steady::time_point now) const { return now < lr_disabled_until_; }

    /// §VR-ABR-OUTAGE：斷訊結束、呼叫端想把碼率拉回斷訊前的值（kbps）。回傳實際允許拉回的值，0＝不拉回。
    /// 只拉回到「斷訊前 10 秒沒有任何降碼、穩定撐住」的碼率（§ABR-RESTORE-STABLE，11-08）：那晚的路只撐得住約 30 Mbps，
    /// 斷訊前的值是開場的 75 Mbps（開場 6 秒就塞），每次拉回 75 都馬上再塞，3 分鐘重複 6 次。拉回後 5 秒內又降碼＝拉回失敗，
    /// 穩定值作廢，要重新撐滿 10 秒才算數。允許拉回時，清掉斷訊期間連刀觸發的防振盪上限、丟包率上限與進行中的試驗
    ///
    /// §VR-ABR-STARTUP-RESTORE（11-09）：還沒有穩定值、而且這一場從沒因為延遲上升降過碼（不是塞車，例如開場一陣無線丟包）
    /// -> 拉回斷訊前的一半。11-09 拳擊開場：75 Mbps 時 0.7 秒內丟包連降三刀到 9.4 Mbps、延遲沒漲，因為沒有穩定值不拉回，
    /// 之後每 0.5 秒 +2% 爬了將近一分鐘、整段畫面偏糊。拉回一半後 5 秒內又降碼＝這一場不再這樣拉
    ///
    /// §VR-ABR-SATURATED-NO-RESTORE（11-09 午）：最近 k_fast_saturated_no_restore 內有過「鏈路飽和」的降碼（送出 ≥ 收到 × 1.05）
    /// -> 這次的「斷訊」是塞車造成的，不拉回。11-09 拳擊：碼率爬到 140 Mbps 塞爆轉接器那條（host「link 2 cannot keep up」），
    /// 降到 75 後被當成斷訊拉回 126、2 秒後又斷，自動半速啟動，最後 1 分半停在 72 Hz
    ///
    /// §VR-ABR-RESTORE-STEP（2026-11-22）：episode_start 是這次斷訊事件的開始（{}＝呼叫端不知道，回傳值與以前完全相同）。
    /// 6 秒內不拉的規則不動。過了 6 秒，若事件開始之後有過飽和降碼，乾淨是因為碼率降下來了，容量還沒回來：
    /// 允許的值再夾 applied × k_fast_restore_step_factor，一次最多翻倍，last_reason 用 outage-restore-step。
    /// 翻倍之後 k_fast_restore_step_guard 內又降碼，同一個 episode_start 後續一律回 0，交給一般回升慢慢爬。
    /// episode_start 換成另一個值才解除。事件裡沒有飽和降碼：仍是一步拉回。
    /// 分步那一階先停在 hold（k_fast_restore_step_hold），不進 healthy，下一階的乾淨視窗才數得到。已到目標的那一階仍是 healthy。
    /// 「換事件、延後的外部降碼、已封鎖」放在 6 秒冷卻之前：冷卻若搶先返回，封鎖那一行 log 印不出來。6 秒規則的條件不變。
    int on_outage_restored(int kbps, steady::time_point now, steady::time_point episode_start = {}) {
      restore_step_block_hit_ = false;
      restore_stepped_hit_ = false;
      restore_deferred_hit_ = false;
      restore_step_retry_hit_ = false;
      if (kbps <= 0) return 0;
      // 為什麼排在 6 秒冷卻前面：分步後又飽和降碼時，冷卻會搶先回 0，restore_step_block_hit_ 設不了，
      // 呼叫端只印得出舊的 not restoring（stable=0）。on_clean 已經把 restored_at 鎖上，同事件不會再進來，
      // 「分步後又降碼」那一行就永遠不會出現。這三段的條件與以前相同，只是提早做；6 秒規則的條件不改。
      const bool know_episode = episode_start != steady::time_point {};
      if (know_episode && episode_start != restore_step_episode_) {
        // 換成另一個事件：上一事件「分步後又降碼」的封鎖到此為止
        restore_step_episode_ = episode_start;
        restore_step_blocked_ = false;
        restore_step_block_logged_ = false;
        restore_step_at_ = {};
        restore_step_external_drop_ = false;
        restore_step_ref_kbps_ = 0;
        restore_step_retried_ = false;
        restore_step_retry_ref_ = 0;
        restore_step_last_drop_ = {};
      }
      if (restore_step_external_drop_) {
        // set_applied 降了碼但沒帶時刻：用這次呼叫的時刻看是不是還在 5 秒內
        restore_step_external_drop_ = false;
        note_restore_step_cut(now);
      }
      if (know_episode && restore_step_blocked_) {
        // §VR-ABR-RESTORE-RETRY（2026-12-06 夜，2.0.443 C1）：限速 12 秒比 6 秒冷卻長，延後的拉回一定落在塞車裡，×2 那一階馬上被砍，
        // 以前整個事件就不再拉（解除後 2 分 20 秒只靠 ramp-clean 爬到 27 Mbps）。被砍之後 15 秒沒有任何降碼＝線路撐得住現在的碼率，
        // 再試一次。只在區網規則下：外地的上界、slow-over 有自己的節奏，這裡不放鬆
        const auto retry_at = restore_step_retry_at();
        if (restore_step_retry_possible() && retry_at != steady::time_point {} && now >= retry_at) {
          restore_step_blocked_ = false;
          restore_step_block_logged_ = false;  // 再試也被砍時，封鎖那一行再印一次
          restore_step_retried_ = true;
          restore_step_retry_ref_ = restore_step_ref_kbps_;
          restore_step_retry_hit_ = true;
        } else {
          restore_step_block_hit_ = true;
          return 0;
        }
      }
      // 6 秒規則與改這條之前同一行：塞車剛發生，分步也不拉
      // §VR-ABR-RESTORE-DEFER（2026-12-06）：這裡回 0 只是「還不行」，不是「不必拉」。呼叫端看 restore_deferred_this_call()
      // 把這次事件的拉回留著，冷卻過了下一個乾淨視窗再問一次（以前這一次就算用掉了）
      if (last_saturated_cut_ != steady::time_point {} && now >= last_saturated_cut_ && now - last_saturated_cut_ <= k_fast_saturated_no_restore) {
        restore_deferred_hit_ = true;
        return 0;
      }
      // §VR-ABR-RESTORE-STABLE（2026-12-06 晚）：知道事件開始時用那時候的穩定值。stable_kbps_ 在事件裡回升超過 10 秒沒降碼
      // 就會滾成回升中途的值（P15 B1：41791，斷訊前其實是 75000）。那時還沒有穩定值、或之後作廢過：照舊用目前的值
      int ref = stable_kbps_;
      if (know_episode) {
        if (restore_step_retry_ref_ > 0) {
          // §VR-ABR-RESTORE-RETRY：分步被砍時「拉回失敗」把穩定值作廢了（stable_at 回 −1），再試要用第一次分步的目標；
          // 一次仍最多翻倍、上限與外地的夾法照下面
          ref = restore_step_retry_ref_;
        } else if (const int frozen = stable_at(episode_start); frozen > 0) {
          ref = frozen;
        }
      }
      restore_ref_kbps_ = ref;
      half_restore_ = false;
      held_restore_ = false;
      if (ref <= 0) {
        // §VR-ABR-WAN：外地線路沒有穩定值就不拉回。起始碼率刻意壓低時，呼叫端會把壓低前的值當成「降碼前」，
        // 開場一次短斷訊就會一步拉回一半（約 74 Mbps），又塞爆線路；外地規則自己每秒加兩成，不需要這一步
        if (remote_ || delay_congestion_seen_ || half_restore_blocked_) return 0;
        // §VR-ABR-STARTUP-HELD（2026-12-06，2.0.444 B1）：開場 5 秒就斷訊，一刀 75000 -> 56250，一半（37500）比現在還低＝不拉，
        // 靠回升爬了 73 秒。事件裡沒有飽和降碼、斷訊前那個碼率已經連續撐住 k_fast_startup_held_min 沒有降過 -> 一步拉回它。
        // 拉回失敗（5 秒內又降）照拉回一半的規則封鎖，這一場不再用沒有穩定值的拉回。外地不走這裡（上面已經回 0）
        // 撐住的那段之後有過拉回失敗（穩定值作廢）＝那個碼率剛被證明撐不住，不算
        const bool episode_saturated = last_saturated_cut_ != steady::time_point {} && last_saturated_cut_ >= episode_start;
        const bool failed_since = stable_void_at_ != steady::time_point {} && stable_void_at_ >= episode_start - k_fast_startup_held_min;
        if (know_episode && !episode_saturated && !failed_since &&
            applied_held_before(kbps, episode_start, k_fast_startup_held_min)) {
          ref = kbps;
          held_restore_ = true;
        } else {
          ref = kbps / 2;
        }
        half_restore_ = true;
      }
      int allowed = std::min({kbps, ref, std::max(floor_kbps(), cap_kbps_)});
      if (remote_ && now < feel_cap_until_) {
        allowed = std::min(allowed, std::max(floor_kbps(), feel_cap_kbps_));  // §VR-ABR-WAN-FEEL：剛為了體感降下來，不可以當成斷訊拉回去
      }
      if (remote_ && wan_trouble_kbps_ > 0) {
        allowed = std::min(allowed, wan_trouble_near_kbps());  // §VR-ABR-WAN-CEIL：不可以一步拉回剛出過事的碼率
      }
      if (allowed <= applied_kbps_) return 0;
      int granted = allowed;
      bool stepped = false;
      // 飽和降碼的時刻 >= 事件開始，才算這次事件裡的塞車。不知道事件開始、或那一刀在事件之前：一步拉回
      if (know_episode && last_saturated_cut_ != steady::time_point {} && last_saturated_cut_ >= episode_start) {
        // applied 與係數都是 int。直接乘在 applied > INT_MAX/2 時是有號溢位，繞成負數後會被當成已超過目標而拒絕拉回。
        const long long step_cap = static_cast<long long>(applied_kbps_) * k_fast_restore_step_factor;
        if (step_cap < static_cast<long long>(granted)) {
          granted = static_cast<int>(step_cap);
          stepped = true;
        }
      }
      if (granted <= applied_kbps_) return 0;
      kbps = granted;
      restore_time_ = now;
      penalty_until_ = {};
      loss_cap_until_ = {};
      lr_trial_active_ = false;
      pending_target_.reset();
      applied_kbps_ = std::min(kbps, std::max(floor_kbps(), cap_kbps_));
      current_target_kbps_ = applied_kbps_;
      if (last_congested_kbps_ > 0 && last_congested_kbps_ < applied_kbps_) {
        last_congested_kbps_ = applied_kbps_;
      }
      if (stepped) {
        last_reason_ = "outage-restore-step";
        restore_step_at_ = now;
        restore_step_episode_ = episode_start;
        restore_step_ref_kbps_ = ref;  // §VR-ABR-RESTORE-RETRY：被砍之後再試時往這個值拉
        restore_stepped_hit_ = true;  // 呼叫端靠這個回報「只拉了一階」，不要用回傳值比 want（穩定值也會比 want 小）
        // 為什麼是 hold 不是 healthy：healthy 的下一個 tick 會排 RAMP。約 500 ms 後每輪都回升，
        // run_abr_aimd 看到 fastBitrateChanged 就跳過 on_clean，第 2 階要的兩個乾淨視窗停在 1。
        // hold 期間 tick 回 nullopt；hold 只清掉舊 AIMD 的零丟包累計，不擋下面的 on_clean。
        state_ = fast_state_e::hold;
        hold_until_ = now + k_fast_restore_step_hold;
      } else if (know_episode) {
        last_reason_ = held_restore_ ? "outage-restore-held" : half_restore_ ? "outage-restore-half" : "outage-restore";
        // 這次已經拉到想拉的值，不是半路的一階。之後的降碼不要沿用上一階的 5 秒窗
        restore_step_at_ = {};
        restore_step_external_drop_ = false;
        restore_step_retry_ref_ = 0;
        state_ = fast_state_e::healthy;
        hold_until_ = now;
      } else {
        // 不知道事件開始：不碰分步狀態，回傳值與理由都和以前一樣
        last_reason_ = held_restore_ ? "outage-restore-held" : half_restore_ ? "outage-restore-half" : "outage-restore";
        state_ = fast_state_e::healthy;
        hold_until_ = now;
      }
      return applied_kbps_;
    }
    /// 這一輪 on_outage_restored 是因為「分步後又降碼」而回 0。呼叫端用它選 log，不要蓋掉舊的 not restoring 那一行
    bool restore_step_blocked_this_call() const { return restore_step_block_hit_; }
    /// 這一輪真的只拉了一階（applied×2 夾住，還沒到控制器願意給的值）。穩定值或上限把一步拉回夾低時是 false
    bool restore_stepped_this_call() const { return restore_stepped_hit_; }
    /// §VR-ABR-RESTORE-DEFER：這一輪回 0 是因為飽和降碼後的冷卻（k_fast_saturated_no_restore）還沒過——之後還可以拉
    bool restore_deferred_this_call() const { return restore_deferred_hit_; }
    /// §VR-ABR-RESTORE-RETRY：這次事件分步後被砍封住了，但之後還可以再試一次（區網規則、還沒試過）。
    /// 呼叫端看到就把斷訊事件的拉回留著（reopen_restore），安靜夠久之後下一組乾淨視窗再問
    bool restore_step_retry_possible() const {
      return restore_step_blocked_ && !remote_ && !restore_step_retried_ && restore_step_ref_kbps_ > 0;
    }
    /// 預計可以再試的時刻（分步之後最近一次降碼＋15 秒）；之後若又降碼會往後移。呼叫端用它把斷訊事件留到那時候
    steady::time_point restore_step_retry_at() const {
      const auto quiet_since = std::max(last_cut_time_, restore_step_last_drop_);
      return quiet_since == steady::time_point {} ? quiet_since : quiet_since + k_fast_restore_step_retry_quiet;
    }
    /// 這一輪是「被砍後安靜 15 秒、再試一次」放行的（呼叫端印 log）
    bool restore_step_retried_this_call() const { return restore_step_retry_hit_; }
    /// 飽和降碼後的冷卻還剩多久（ms；0＝已經過了或沒有），給呼叫端印 log
    long long saturated_cooldown_left_ms(steady::time_point now) const {
      if (last_saturated_cut_ == steady::time_point {} || now < last_saturated_cut_ || now - last_saturated_cut_ > k_fast_saturated_no_restore) {
        return 0;
      }
      return std::chrono::duration_cast<std::chrono::milliseconds>(k_fast_saturated_no_restore - (now - last_saturated_cut_)).count();
    }
    /// 同一個事件的封鎖 log 只印一次。回 true＝這次要印
    bool take_restore_step_block_log() {
      if (!restore_step_block_hit_ || restore_step_block_logged_) {
        restore_step_block_hit_ = false;
        return false;
      }
      restore_step_block_hit_ = false;
      restore_step_block_logged_ = true;
      return true;
    }
    /// §VR-ABR-WAN：對方位址是外地（公網或 Tailscale）。單看第一筆往返時間會把區網誤認（一次抖動就夠）
    void set_far_peer(bool far_peer) { far_peer_ = far_peer; }
    bool remote() const { return remote_; }
    int remote_rebases() const { return wan_rebases_; }
    int remote_ref_kbps() const { return wan_ref_kbps_; }
    steady::time_point remote_cut_at() const { return wan_cut_at_; }
    /// §VR-ABR-WAN-SEED：這一場最後一次容量類降碼（有排隊證據、非解碼／時序刀）之後的碼率；0＝這一場還沒有。
    int last_capacity_cut_kbps() const { return wan_capacity_cut_kbps_; }
    /// §VR-ABR-WAN-SEED：場次結束時留給下一場的容量；0＝這一場沒塞過。
    /// 平常就是降後的值。但那一刀可能只是暫時的低谷，之後又爬回去撐住了：那一刀之後有更高的穩定值就用穩定值，
    /// 否則下一場會從低谷起跑、白白糊上幾十秒。穩定值要是那一刀之後才更新的（之前留下的可能就是塞車的碼率）
    int next_session_capacity_kbps() const {
      if (wan_capacity_cut_kbps_ <= 0) {
        return 0;
      }
      const bool stable_after_cut = !stable_hist_.empty() && stable_hist_.back().first > last_cut_time_;
      return stable_after_cut ? std::max(wan_capacity_cut_kbps_, stable_kbps_) : wan_capacity_cut_kbps_;
    }
    /// §VR-ABR-WAN-SEED：套用上一場的容量種子。只在外地規則、這一場還沒有任何降碼時有效。
    /// 起始碼率＝min(現在, k_wan_start_kbps, 值×0.9)，走既有 pending_target_ 待套用流程（下一個 tick 套用），
    /// 理由 wan-seed；不算降碼次數、不進塞車點記憶（wan_low_*／wan_trouble_*）、不動穩定值。
    /// 為什麼先設塞車點與停留時間：讓回升照「已知容量」的節奏走，不再從 20 Mbps 直接探頂塞一次。
    bool seed_wan_capacity(int kbps, steady::time_point now) {
      if (!remote_ || cuts_count_ != 0 || kbps <= 0) {
        return false;
      }
      const int start = std::min({applied_kbps_, k_wan_start_kbps,
                                  static_cast<int>(std::lround(static_cast<double>(kbps) * 0.9))});
      if (start <= 0) {
        return false;
      }
      wan_ref_kbps_ = kbps;
      wan_cut_at_ = now;
      wan_plateau_ = k_wan_plateau;
      wan_seeded_ = true;
      seed_pending_ = true;
      pending_target_ = start;
      current_target_kbps_ = start;
      last_reason_ = "wan-seed";
      return true;
    }
    /// §VR-ABR-WAN：外地規則排了一刀還沒套用。呼叫端看到就馬上跑一輪，不要等下一個 500 ms 的 tick（佇列這段時間還在長）
    bool remote_cut_pending() const { return remote_ && pending_target_.has_value(); }
    /// §VR-ABR-WAN：每輪 tick 之前交進這一場往返時間的基線，決定用哪一組規則
    void update_remote(int rtt_min_ms, steady::time_point now) {
      if (remote_seen_ == steady::time_point {}) {
        remote_seen_ = now;
      }
      if (!remote_) {
        if (rtt_min_ms < (far_peer_ ? k_wan_enter_rtt_far_ms : k_wan_enter_rtt_ms) || !(far_peer_ || now - remote_seen_ >= k_wan_confirm)) {
          return;
        }
        // §REVIEW-1215 R025：不修——進出外地規則時不清塞車點與停留時間；清掉會改變重新探頂的速度（調校過），要外地實測才能動。
        remote_ = true;
        lan_proven_kbps_ = 0;  // §VR-ABR-LAN-LOSS
        lan_ramp_proven_kbps_ = 0;  // §VR-ABR-UNDERUSE-1214
        // 還沒送過影像（第一個 tick 之前）才壓低起始碼率；半路才判定的不動
        if (first_tick_ == steady::time_point {} && applied_kbps_ > k_wan_start_kbps) {
          wan_start_from_kbps_ = applied_kbps_;
          wan_start_ = k_wan_start_kbps;
        }
      } else if (rtt_min_ms < (far_peer_ ? k_wan_leave_rtt_far_ms : k_wan_leave_rtt_ms)) {
        remote_ = false;
        feel_reset();  // §VR-ABR-WAN-FEEL：為了體感壓的上限不帶進區網規則
        wan_proven_kbps_ = 0;  // §VR-ABR-WAN-LOSS
        lan_proven_kbps_ = 0;  // §VR-ABR-LAN-LOSS：區網規則重新確認
        lan_ramp_proven_kbps_ = 0;  // §VR-ABR-UNDERUSE-1214
        trouble_reset();       // §VR-ABR-WAN-CEIL
        if (wan_start_from_kbps_ > 0 && cuts_count_ == 0 && now - remote_seen_ <= k_wan_undo) {
          wan_start_ = wan_start_from_kbps_;  // 其實是區網（第一筆往返時間不準）：還原起始碼率
        }
        wan_start_from_kbps_ = 0;
      }
    }
    /// §VR-ABR-WAN：常駐佇列（ms）＝最近 k_wan_queue_window 內最低的多餘單向延遲。無線停頓後封包一次湧到時它會回到 0，
    /// 真的排隊時才一直大於 0；沒有滿一個視窗的資料回 0
    double remote_queue_ms(steady::time_point now) const {
      if (wan_owd_.size() < 2 || !owd_active(now) || now - wan_owd_.front().first < k_wan_queue_window * 3 / 4) {
        return 0.0;
      }
      double lowest = wan_owd_.front().second;
      for (const auto &o : wan_owd_) {
        lowest = std::min(lowest, o.second);
      }
      return std::max(0.0, lowest - wan_owd_floor_ms_);
    }

    /// §VR-ABR-WAN-FEEL：這個視窗（window_ms）缺的封包佔送出封包（影像＋FEC）的比例（%）；0 也是有效的量測，< 0＝估不出來。
    /// 要在 tick() 之前呼叫；區網規則下什麼都不做
    void on_wan_loss(double pct, long long window_ms, steady::time_point now) {
      if (!remote_ || !(pct >= 0.0) || window_ms <= 0 || net_switch_active(now)) {
        return;
      }
      if (pct > 0.0) {
        wan_disturb_at_ = now;  // §VR-ABR-WAN-LOSS
      }
      feel_loss_.push_back({now, static_cast<int>(std::min<long long>(window_ms, 5000)), std::min(pct, k_wan_feel_sample_max_pct)});
      while (!feel_loss_.empty() && now - feel_loss_.front().at > k_wan_feel_trial) {
        feel_loss_.pop_front();
      }
      {
        const double a = 1.0 - std::exp(-std::min<double>(window_ms, 5000) / 1000.0 / k_wan_feel_slow_tau_s);
        feel_slow_pct_ = feel_slow_seeded_ ? feel_slow_pct_ + a * (feel_loss_.back().pct - feel_slow_pct_) : feel_loss_.back().pct;
        feel_slow_seeded_ = true;
      }
      feel_loss_pct_ = feel_loss_mean(now, std::chrono::seconds(0), k_wan_feel_window);
      if (feel_base_at_ != steady::time_point {} && now > feel_base_at_) {
        feel_base_pct_ *= std::exp(-std::min(60.0, std::chrono::duration<double>(now - feel_base_at_).count()) / k_wan_feel_base_tau_s);
      }
      feel_base_at_ = now;
      if (feel_block_since_ == steady::time_point {}) {
        if (feel_loss_some(now) && feel_loss_pct_ >= feel_base_pct_ + k_wan_feel_hold_pct) {
          feel_block_since_ = now;
          // 擋之前 10 秒內碼率剛往上加過＝多半是加碼造成的，不急著試
          int lowest = applied_kbps_;
          for (const auto &h : applied_hist_) {
            lowest = std::min(lowest, h.second);
          }
          feel_block_related_ = static_cast<double>(applied_kbps_) >= static_cast<double>(lowest) * k_fast_repair_related_rise;
        }
      } else if (feel_loss_pct_ < feel_base_pct_ + k_wan_feel_hold_exit_pct) {
        feel_block_since_ = {};
      }
    }
    /// §VR-ABR-WAN-HITCH：這個視窗（window_ms）裡要等補包或救不回的幀數（補包一輪算一次、一筆 LOSS 回報算一次）。
    /// 0 也是有效的量測。要在 tick() 之前呼叫；區網規則下什麼都不做
    void on_wan_hitch(int frames, long long window_ms, steady::time_point now) {
      if (!remote_ || frames < 0 || window_ms <= 0 || net_switch_active(now)) {
        return;
      }
      const int ms = static_cast<int>(std::min<long long>(window_ms, 5000));
      const auto begin = now - std::chrono::milliseconds(ms);
      if (hitch_level_kbps_ <= 0 || std::abs(applied_kbps_ - hitch_level_kbps_) > 0.05 * hitch_level_kbps_) {
        hitch_level_kbps_ = applied_kbps_;  // §VR-ABR-WAN-CLIMB：換了碼率（慢慢加的幾 % 不算），之後 2 秒的次數還有舊碼率的
        hitch_level_at_ = begin;
      }
      const bool settled = begin >= hitch_level_at_ + k_wan_climb_settle;
      hitch_.push_back({now, ms, frames, applied_kbps_, settled});
      while (!hitch_.empty() && now - hitch_.front().at > k_wan_climb_ref) {  // 下面各個視窗都有指定長度；留久一點只給 hitch_history 用
        hitch_.pop_front();
      }
      if (climb_to_kbps_ > 0 && settled && applied_kbps_ == climb_to_kbps_) {
        climb_frames_ += frames;
        climb_secs_ += ms / 1000.0;
        climb_ev_.add(frames, ms / 1000.0, static_cast<double>(applied_kbps_) / climb_from_kbps_);
      }
      hitch_rate_ = hitch_mean(now, std::chrono::seconds(0), k_wan_feel_window);
      if (hitch_base_at_ != steady::time_point {} && now > hitch_base_at_) {
        hitch_base_ *= std::exp(-std::min(60.0, std::chrono::duration<double>(now - hitch_base_at_).count()) / k_wan_feel_base_tau_s);
      }
      hitch_base_at_ = now;
      if (hitch_block_since_ == steady::time_point {}) {
        if (hitch_full(now) && hitch_rate_ >= hitch_base_ + k_wan_hitch_hold_per_s) {
          hitch_block_since_ = now;
          int lowest = applied_kbps_;
          for (const auto &h : applied_hist_) {
            lowest = std::min(lowest, h.second);
          }
          hitch_block_related_ = static_cast<double>(applied_kbps_) >= static_cast<double>(lowest) * k_fast_repair_related_rise;
        }
      } else if (hitch_rate_ < hitch_base_ + k_wan_hitch_exit_per_s) {
        hitch_block_since_ = {};
      }
      // §VR-ABR-WAN-CEIL：放慢回升的門檻依幀率換算、有遲滯，也不扣「線路本來就有的」（那個量只管擋不擋）
      if (!hitch_slow_) {
        hitch_slow_ = hitch_full(now) && hitch_rate_ >= hitch_slow_per_s();
      } else if (hitch_rate_ < k_wan_hitch_slow_exit * hitch_slow_per_s()) {
        hitch_slow_ = false;
      }
    }
    /// §VR-ABR-WAN-CEIL：串流每秒實際送出幾幀（更新率 ÷ 分頻）。0＝不知道（照 144 算）
    void set_stream_fps(int fps) {
      fps = std::max(0, fps);
      if (fps != stream_fps_) {
        climb_forget_counts();  // §VR-ABR-WAN-CLIMB：全速／半速切換後每秒的次數不能和之前的比
      }
      stream_fps_ = fps;
    }
    int stream_fps() const { return stream_fps_; }
    /// 每秒幾張要等補包或救不回就放慢回升（依幀率換算）、現在是不是放慢中
    double hitch_slow_per_s() const {
      const double scale = stream_fps_ > 0 ? std::clamp(stream_fps_ / k_wan_hitch_ref_fps, k_wan_hitch_fps_scale_min, 1.0) : 1.0;
      return k_wan_hitch_slow_per_s * scale;
    }
    bool hitch_slow() const { return remote_ && hitch_slow_; }
    /// §VR-ABR-WAN-CEIL：client 回報一次掉了好幾張（斷訊）。applied_kbps＝當時套用的碼率。區網規則下什麼都不做。
    /// 降碼由 on_loss 那一路決定；這裡只記「這個碼率出過事」（那一刀被保底或等待期擋掉時也要記）
    void on_wan_outage(int applied_kbps, steady::time_point now) {
      if (!remote_ || applied_kbps <= 0 || net_switch_active(now)) {
        return;
      }
      note_wan_trouble(applied_kbps, false, now);
      note_unrecovered(true, now);
    }
    /// 上界（kbps，0＝這一場還沒出過事）、從哪個碼率開始慢慢試探、現在試探的速度（每秒 %）、出過幾次事、探頂是不是結束了
    int wan_trouble_kbps() const { return remote_ ? wan_trouble_kbps_ : 0; }
    // §REVIEW-1215 R025：max(k_wan_low_kbps, ...) 是刻意設計：15 Mbps 以下不限速，到 15 Mbps 起才照 slow-ceil 慢慢試探。
    int wan_trouble_near_kbps() const { return std::max(k_wan_low_kbps, static_cast<int>(k_wan_trouble_near * wan_trouble_kbps_)); }
    double wan_trouble_probe_pct(steady::time_point now) const { return 100.0 * trouble_probe_rate(now); }
    int wan_troubles() const { return wan_troubles_; }
    /// §VR-ABR-WAN-LOW／WAN-CEIL：低碼率塞車點的次數與碼率（給測試確認容量種子不會寫進塞車點記憶）
    int wan_low_hits() const { return wan_low_hits_; }
    int wan_low_kbps() const { return wan_low_kbps_; }
    int wan_trouble_quiet_s() const { return static_cast<int>(wan_trouble_quiet_.count()); }
    /// §VR-ABR-WAN-CEIL2：最近撐住 60 秒以上的碼率（上界往下修不低於它；0＝沒有）、體感刀記進上界的次數、
    /// 上界以上現在每秒可以加的 %（不管現在在不在上界以上）
    int wan_held(steady::time_point now) const { return remote_ ? wan_held_kbps(now) : 0; }
    int wan_feel_troubles() const { return wan_feel_troubles_; }
    double wan_trouble_over_pct(steady::time_point now) const { return 100.0 * trouble_over_rate(now); }
    bool wan_probe_done() const { return wan_probe_done_; }
    /// 現在的碼率以上、最近的一道「從這裡開始限速」的碼率（確認過送得動的碼率、上界的七成、上界本身；都不低於 15 Mbps）。
    /// 0＝沒有（探頂還沒結束、區網規則、或已經在兩道之上）。回升的一步不跨過它
    int wan_slow_from_kbps(steady::time_point now) const {
      if (!remote_ || !wan_probe_done_) {
        return 0;
      }
      int from = 0;
      if (const int guard = std::max(k_wan_low_kbps, wan_guard_proven_kbps(now)); applied_kbps_ < guard) {
        from = guard;
      }
      if (wan_trouble_kbps_ > 0) {
        if (const int soft = wan_trouble_near_kbps(); applied_kbps_ < soft && (from == 0 || soft < from)) {
          from = soft;
        }
        // §VR-ABR-WAN-CEIL2：上界本身也是一道（到了那裡改成最慢）
        if (wan_trouble_kbps_ >= k_wan_low_kbps && applied_kbps_ < wan_trouble_kbps_ && (from == 0 || wan_trouble_kbps_ < from)) {
          from = wan_trouble_kbps_;
        }
      }
      return from;
    }
    /// 沒有被擋（ramp_block_reason 是 none）時，回升被哪一條放慢：none／slow-feel／slow-hitch／slow-ceil／slow-guard／slow-over
    const char *ramp_limit_reason(steady::time_point now) const {
      const char *why = "none";
      if (remote_) {
        remote_ramp(now, &why);
      }
      return why;
    }
    /// §VR-ABR-WAN-HITCH：最近 8 秒每秒幾張（沒有樣本＝0）、判定成線路本來就有的量、現在是不是擋著回升
    double hitch_rate() const { return std::max(0.0, hitch_rate_); }
    double hitch_base() const { return hitch_base_; }
    // §REVIEW-1215 R025：不修——回報中斷後沿用舊的 block 狀態；加新鮮度期限會改變擋回升與試刀的時機，要外地實測才能動。
    bool hitch_blocks(steady::time_point) const { return remote_ && hitch_block_since_ != steady::time_point {}; }
    /// 最近一次 loss-feel 試驗降前／降後的每秒次數（給呼叫端印 log；沒有量到＝−1）
    double hitch_trial_pre() const { return hitch_pre_; }
    double hitch_trial_post() const { return hitch_post_; }

    /// §VR-ABR-WAN-CLIMB：往上試的一步有了結果（給呼叫端印一行 log）
    struct climb_event_t {
      const char *result = "";  ///< passed／more（次數變多；before 與 after 差不多時是補包量變多）／lost（救不回的幀）／queue（排隊或塞車降碼）／cut（其他降碼）／no-data
      int from_kbps = 0;        ///< 這一步從哪裡
      int to_kbps = 0;          ///< 試到哪裡
      double before = 0.0;      ///< 試之前每秒幾張要等補包或救不回
      double after = 0.0;       ///< 這一步裡每秒幾張（−1＝還沒量到就結束了）
      double score = 0.0;       ///< hitch_evidence_t::score
      bool own = false;         ///< 已經記成線路本來就有的次數
      int retry_s = 0;          ///< 失敗：至少隔多久才再試到這附近
    };
    std::optional<climb_event_t> take_climb_event() { return std::exchange(climb_event_, std::nullopt); }
    int climb_to_kbps() const { return climb_to_kbps_; }        ///< 正在試的碼率（0＝沒有在試）
    int climb_ok_kbps() const { return climb_ok_kbps_; }        ///< 試過、次數沒有變多的碼率：在它以下次數不擋一般回升（0＝沒有）
    int climb_fail_kbps() const { return climb_fail_kbps_; }    ///< 上次試失敗的碼率（0＝沒有）
    int climb_wait_s() const { return static_cast<int>(climb_wait_.count()); }  ///< 再試到失敗點附近要隔多久
    /// 次數擋著、卻沒有在往上試的原因（給 10 秒行：block= 的 hitch 會蓋掉排在它後面的）。-＝次數沒有擋著；try＝正在試；trial＝為體感往下試的
    /// 途中；lost＝最近有救不回的幀；queue＝在排隊；cap＝已經在上限；down＝次數像是碼率造成的、會往下試；backoff＝等加長的間隔（或上界以上
    /// 慢慢走）；wait＝還沒擋滿 20 秒或參考值還不夠；其餘同 block=
    const char *climb_idle_reason(steady::time_point now) const {
      if (climb_to_kbps_ > 0) {
        return "try";
      }
      if (std::strcmp(ramp_block_reason(now), "hitch") != 0) {
        return "-";
      }
      if (feel_trial_ != feel_e::none) {
        return "trial";
      }
      if (wan_lost_recently(now)) {
        return "lost";
      }
      if (wan_queue_evidence(now)) {
        return "queue";
      }
      if (const char *other = block_reason(now, false); std::strcmp(other, "none") != 0) {
        return other;
      }
      const int to = climb_next_kbps(now);
      if (to <= applied_kbps_) {
        return "cap";
      }
      if (climb_goes_down(now)) {
        return "down";
      }
      return climb_must_wait(to, now) || !climb_spaced(to, now) ? "backoff" : "wait";
    }
    int climb_passes() const { return climb_passes_; }
    int climb_fails() const { return climb_fails_; }
    /// 記成線路本來就有的每秒次數（0＝還沒有，或太久沒再確認）
    double climb_own(steady::time_point now) const { return climb_known(now) ? climb_own_ : 0.0; }

    /// §VR-ABR-WAN-FEEL：最近 8 秒的缺包比例（%）、判定成線路本來就有的量（%）、往返時間中位數比最低值高多少（ms）、降過／撤銷過幾次
    double feel_loss_pct() const { return feel_loss_pct_; }
    double feel_rtt_excess_ms() const { return feel_rtt_excess_ms_; }
    int feel_cuts() const { return feel_cuts_; }
    int feel_reverts() const { return feel_reverts_; }
    double feel_base_pct() const { return feel_base_pct_; }
    bool feel_loss_blocks(steady::time_point) const { return remote_ && feel_block_since_ != steady::time_point {}; }
    bool feel_rtt_queue(steady::time_point now) const {
      return remote_ && feel_rtt_since_ != steady::time_point {} && now - feel_rtt_since_ >= k_wan_feel_rtt_hold &&
             (wan_cut_at_ == steady::time_point {} || now - wan_cut_at_ >= k_wan_feel_rtt_quiet);
    }
    /// 最近一次試驗的結果（給呼叫端印 log）：降前與降後的量；有新的判定還沒印過時回 +1（有效）或 −1（撤銷），其餘 0
    double feel_trial_pre() const { return feel_pre_; }
    double feel_trial_post() const { return feel_post_; }
    int take_feel_event() { return std::exchange(feel_event_, 0); }

    /// §VR-ABR-WAN-LOSS：現在有沒有「在排隊」的證據（見檔頭）。區網規則下恆為 false
    bool wan_queue_evidence(steady::time_point now) const {
      if (!remote_) {
        return false;
      }
      if (last_owd_time_ == steady::time_point {}) {
        // 這個 client 從來沒有回報單向延遲：只能看往返時間的趨勢
        if (trend_.state() == trend_state_e::overuse || trend_.overuse_recently(now, k_fast_delay_overuse_recent_window)) {
          return true;
        }
      } else if (remote_queue_ms(now) >= k_wan_queue_busy_ms) {
        return true;
      }
      if (wan_queue_seen_ != steady::time_point {} && now >= wan_queue_seen_ && now - wan_queue_seen_ <= k_wan_loss_queue_recent) {
        return true;
      }
      // 往返時間偏高只在沒有單向延遲可看時才算：往返時間還包含上行與 client 那一端。12-05 午那一場送出量固定 8 Mbps、
      // 單向延遲的常駐佇列是 0，34 個 10 秒行卻有 9 個往返時間中位數超出 10 ms 以上（最多 43 ms，block=rtt 四次）；
      // 那幾段若算成排隊證據，成串丟包又可以一刀一刀降到保底以下
      if (!owd_active(now) && feel_rtt_since_ != steady::time_point {} && now - feel_rtt_since_ >= k_wan_feel_rtt_hold) {
        return true;
      }
      return wan_deep_run_ >= k_wan_loss_deep_reports || wan_deeper_run_ >= k_wan_loss_deeper_reports;
    }
    /// §VR-ABR-WAN-LOSS：沒有排隊證據的降碼最低到哪裡（kbps）。fixed_only＝不看確認過的碼率（loss-feel 用：它要找的是
    /// 體感最好的碼率，可以比確認過的一半低）
    int wan_loss_floor_kbps(steady::time_point now, bool fixed_only = false) const {
      int f = k_wan_loss_floor_kbps;
      if (!fixed_only && wan_proven_kbps_ > 0 && now - wan_proven_at_ <= k_wan_loss_proven_keep) {
        f = std::max(f, static_cast<int>(k_wan_loss_proven_ratio * wan_proven_kbps_));
      }
      return std::max(floor_kbps(), std::min(f, effective_cap_kbps(now)));
    }
    /// 在保底以下而且沒有排隊證據：丟包類的訊號不擋回升。最近一筆回報收得比送的少一成以上時先不算（可能剛越過限速器的容量，
    /// 等下一筆：連續兩筆少三成、或連續三筆就是排隊證據；只是一陣丟包的話下一筆就恢復）
    bool wan_below_loss_floor(steady::time_point now) const {
      return remote_ && applied_kbps_ < wan_loss_floor_kbps(now) && wan_deep_run_ == 0 && !wan_queue_evidence(now);
    }
    int wan_proven_kbps() const { return wan_proven_kbps_; }
    /// 因為「已經在保底以下、沒有排隊證據」而沒有降的次數；解碼負載回報因為同時有丟包而不採用的次數；在保底把缺包記成線路本來就有的次數
    int wan_loss_floor_skips() const { return wan_loss_skips_; }
    int wan_decode_skips() const { return wan_decode_skips_; }
    int wan_floor_learns() const { return wan_floor_learns_; }

    /// §VR-ABR-LAN-LOSS：區網規則下確認過送得動的碼率（過期或沒有＝0）
    int lan_proven_kbps(steady::time_point now) const {
      return !remote_ && lan_proven_kbps_ > 0 && now - lan_proven_at_ <= k_lan_loss_proven_keep ? lan_proven_kbps_ : 0;
    }
    /// §VR-ABR-LAN-LOSS：區網規則下沒有延遲證據的丟包刀最低到哪裡（kbps；外地規則下 0）：max(10 Mbps, 確認過的碼率的一半)，
    /// 不超過目前的上限
    int lan_loss_floor_kbps(steady::time_point now) const {
      if (remote_) {
        return 0;
      }
      int f = k_lan_loss_floor_kbps;
      if (const int proven = lan_proven_kbps(now); proven > 0) {
        f = std::max(f, static_cast<int>(k_lan_loss_proven_ratio * proven));
      }
      return std::max(floor_kbps(), std::min(f, effective_cap_kbps(now)));
    }
    int lan_loss_floor_skips() const { return lan_loss_skips_; }
    int lan_floor_drops() const { return lan_floor_drops_; }
    /// §VR-ABR-UNDERUSE-1214：快爬步數／快爬失敗次數（給 10 秒行）
    int lan_proven_ramps() const { return lan_proven_ramps_; }
    /// 快爬用的確認值（過期或沒有＝0）
    int lan_ramp_proven_kbps(steady::time_point now) const {
      return !remote_ && lan_ramp_proven_kbps_ > 0 && now - lan_ramp_proven_at_ <= k_lan_loss_proven_keep ? lan_ramp_proven_kbps_ : 0;
    }
    int lan_proven_ramp_fails() const { return lan_proven_ramp_fails_; }

    /// 傳輸路徑換成更好的（例如 Tailscale 中繼 → 直連）：外地規則在舊路徑上學到的塞車點、上限、排隊紀錄作廢，
    /// 照外地規則的速度重新探頂。區網規則不看這些值，呼叫了也沒有作用
    void on_path_upgraded(steady::time_point) {
      wan_ref_kbps_ = 0;  // §VR-ABR-WAN：外地規則的塞車點是中繼的，直連要重新快速探頂
      feel_reset();       // §VR-ABR-WAN-FEEL：缺包比例、往返時間的最低值、判定與上限都是舊路徑的
      wan_proven_kbps_ = 0;  // §VR-ABR-WAN-LOSS：確認過的碼率、排隊的紀錄也是舊路徑的
      trouble_reset();       // §VR-ABR-WAN-CEIL：上界是舊路徑的，新路徑重新探頂
      wan_queue_seen_ = {};
      wan_deep_run_ = 0;
      wan_deeper_run_ = 0;
    }

    /// §ABR-RESTORE-STABLE：最近一次「10 秒內沒有降碼」時撐住的碼率（0＝還沒有）
    int stable_kbps() const { return stable_kbps_; }
    /// 最近一次 on_outage_restored 拿來當上限的穩定值（事件開始時的值或目前的值；冷卻、封鎖等提早返回時是上一次的值）
    int restore_ref_kbps() const { return restore_ref_kbps_; }
    int last_congested_kbps() const { return last_congested_kbps_; }
    /// 塞車點隨「多久沒再塞車」往上放寬後的值（§ABR-RATCHET）；log 與回升分區用
    int effective_congested_kbps() const { return eff_congested_kbps(); }
    const delay_trend_t &trend() const { return trend_; }
    const delay_trend_t &owd_trend() const { return owd_trend_; }
    bool owd_active(steady::time_point now) const {
      if (last_owd_time_ == steady::time_point{}) return false;
      if (now < last_owd_time_) return true;
      return (now - last_owd_time_) <= k_fast_owd_active_window;
    }
    int recv_kbps() const { return recv_kbps_; }

    /// §ABR-ADAPT（審查）：延遲沒上升的成串丟包要降碼，只限「真的送不動」：有新鮮的收／送速率時必須是鏈路飽和
    /// （送出 ≥ 收到 × 1.05）；成串缺包但收得到（無線空檔）交給 FEC／補包。沒有速率資料（舊 client）時照舊用累計門檻
    bool persistent_allowed(steady::time_point now) const {
      const bool fresh = last_rates_time_ != steady::time_point {} && now >= last_rates_time_ && now - last_rates_time_ <= k_fast_rates_fresh_window &&
                         send_kbps_ > 0;
      if (!fresh) {
        // §VR-ABR-WAN：外地線路有過收送速率、現在卻沒有回報＝斷訊（回報也過不來），不是送不動
        return !(remote_ && last_rates_time_ != steady::time_point {});
      }
      return static_cast<double>(send_kbps_) >= static_cast<double>(recv_kbps_) * k_fast_rates_saturated_ratio;
    }
    int send_kbps() const { return send_kbps_; }
    /// §VR-LINKCAP：最近 1 秒內量到的送出速率（不新鮮時 0）
    int send_kbps_fresh(steady::time_point now) const {
      return last_rates_time_ != steady::time_point {} && now >= last_rates_time_ && now - last_rates_time_ <= k_fast_rates_fresh_window ? send_kbps_ : 0;
    }

    /// 回傳目前是否處於網路壅塞（或剛脫離過載 1.5 秒內），與內部 is_congested(now) 相同
    bool congested(steady::time_point now) const {
      return is_congested(now);
    }

    /// §VR-QP-ROOM：最近因為網路降過碼（k_fast_roomy_quiet 內）
    bool recently_congested(steady::time_point now) const {
      return last_congested_time_ != steady::time_point {} && (now < last_congested_time_ || now - last_congested_time_ < k_fast_roomy_quiet);
    }
    /// §VR-QP-ROOM：碼率已經接近塞車點（有遲滯；ceiling_expire_ 沒再塞車就失效，見 k_fast_roomy_ceiling_expire_max 的說明）
    bool near_ceiling(steady::time_point now) const {
      const int raw = last_congested_kbps_;
      if (raw <= 0 || last_congested_time_ == steady::time_point {} ||
          (now >= last_congested_time_ && now - last_congested_time_ >= ceiling_expire_)) {
        near_ceiling_latch_ = false;
        return false;
      }
      const double limit = std::min(k_fast_roomy_ceiling_ratio * eff_congested_kbps(), k_fast_roomy_ceiling_raw_ratio * raw);
      near_ceiling_latch_ = applied_kbps_ >= limit * (near_ceiling_latch_ ? k_fast_roomy_ceiling_hyst : 1.0);
      return near_ceiling_latch_;
    }
    /// §VR-QP-ROOM 退避：near_ceiling 目前的有效期（秒）與加倍過幾次（log／測試用）
    int ceiling_expire_s() const { return static_cast<int>(ceiling_expire_.count()); }
    int ceiling_backoffs() const { return ceiling_backoffs_; }
    /// §VR-QP-ROOM：線路有餘裕（沒有剛塞過車、也沒有貼著塞車點）。不看 RTT、不分遠近
    bool link_roomy(steady::time_point now) const {
      return !recently_congested(now) && !near_ceiling(now);
    }
    int qp_saturated_x100(steady::time_point now) const {
      return link_roomy(now) ? k_fast_qp_saturated_roomy_x100 : k_fast_qp_saturated_x100;
    }
    /// 回收門檻不隨線路狀況切換（見常數那一段的說明）
    int qp_trim_x100(steady::time_point) const {
      return k_fast_qp_trim_roomy_x100;
    }

    bool quality_saturated(steady::time_point now) const {
      if (last_quality_time_ == steady::time_point{}) return false;
      if (now < last_quality_time_ || (now - last_quality_time_ > k_fast_quality_recent_window)) {
        return false;
      }
      // AV1 的 qindex 在 abr_signals::note_frame_qp 已換成這把尺，這裡不再排除 codec 2。
      return last_qp_x100_ <= qp_saturated_x100(now);
    }

    const char *ramp_block_reason(steady::time_point now) const { return block_reason(now, true); }

    /// §VR-ABR-WAN-LOW：畫面還沒有內容（載入中等）＝送出量遠低於目標、而且有新鮮的收送速率。
    /// block_reason（idle）與 update_stable（不把沒真的送過的目標記成穩定值）共用同一個判斷，兩邊才不會各看各的
    bool wan_idle(steady::time_point now) const {
      return remote_ && last_rates_time_ != steady::time_point {} && now - last_rates_time_ <= k_fast_rates_fresh_window &&
             send_kbps_ < 0.6 * applied_kbps_;
    }
    /// with_repairs＝false：補包造成的兩個（次數、補包量）以外還有沒有別的原因擋著（§VR-ABR-WAN-CLIMB 往上試之前要看。
    /// 補包跟碼率有沒有關係正是要試的，補包量那一條自己判要 25～90 秒、之後加倍，不可以再擋一次）
    const char *block_reason(steady::time_point now, bool with_repairs) const {
      const auto &t = owd_active(now) ? owd_trend_ : trend_;
      // §VR-ABR-WAN：趨勢門檻在抖動大的外地線路上常擋住回升，改看常駐佇列
      const bool wan = remote_ && owd_active(now);
      // §ABR-ADAPT（審查）：underuse＝佇列正在排空，也要等它回到 normal 再加碼（設計第 5 節「排空中維持」）
      if (wan ? remote_queue_ms(now) >= k_wan_queue_busy_ms :
                (t.state() == trend_state_e::overuse || t.state() == trend_state_e::underuse || t.trend_ms() > 0.5 * t.gamma_ms())) {
        return "delay";
      }
      // §VR-ABR-WAN：畫面還沒有內容（載入中）時送出量遠低於目標，這時往上加等於沒探過，一進遊戲就把線路塞爆
      if (wan_idle(now)) {
        return "idle";
      }
      // §VR-ABR-WAN-FEEL：往返時間一直比最低值高＝慢慢長出來的排隊；缺包比例偏高＝再加碼被打到的幀更多
      if (feel_rtt_queue(now)) {
        return "rtt";
      }
      // §VR-ABR-WAN-LOSS：在保底以下、沒有排隊證據時，下面三個（缺包、解碼、補包量）講的都不是碼率，不擋
      const bool below = wan_below_loss_floor(now);
      if (!below && feel_loss_blocks(now)) {
        return "loss";
      }
      // §VR-ABR-WAN-HITCH：每秒要等補包或救不回的幀已經夠多，再加碼只會更多。這一條的保底只看固定的 10 Mbps
      // （同 loss-feel）：「確認過送得動的一半」是容量的說法，為了次數一刀一刀降下來的碼率不可以被它拉回去
      // §VR-ABR-WAN-CLIMB：試的途中碼率要固定，次數才比得出來；試過沒有變多的碼率以下不擋（塞車降下來之後要回得去）
      if (with_repairs && climb_to_kbps_ > 0) {
        return "hitch-try";
      }
      if (with_repairs && climb_holds(now) && applied_kbps_ >= climb_ok_kbps_ && !(below && applied_kbps_ < wan_loss_floor_kbps(now, true))) {
        return "hitch";
      }
      if (!below && decode_tight_until_ != steady::time_point{} && now <= decode_tight_until_) {
        return "decode";
      }
      // §RATE-UNIFIED：補包量大。quality-trim 收下來的碼率往回補不擋（回到剛才送得動的碼率）
      if (with_repairs && !below && repair_tight(now) && trim_origin_kbps_ <= applied_kbps_) {
        return "repair";
      }
      if (quality_saturated(now)) {
        return "quality";
      }
      return "none";
    }

    /// §RATE-UNIFIED：這段時間補包救回來的封包佔影像封包的比例（%）。pct < 0＝這一輪估不出來，忽略。
    /// 要在 tick() 之前呼叫（這一輪的回升才看得到）
    void on_repair_load(double pct, steady::time_point now) {
      if (!(pct >= 0.0)) return;
      if (remote_ && pct > 0.0) {
        wan_disturb_at_ = now;  // §VR-ABR-WAN-LOSS
      }
      last_repair_pct_ = pct;
      // 最近 3 秒的平均（含這一筆）
      repair_recent_.push_back({now, pct});
      while (!repair_recent_.empty() && (now < repair_recent_.front().at || now - repair_recent_.front().at >= k_fast_repair_window)) {
        repair_recent_.pop_front();
      }
      double sum = 0.0;
      for (const auto &r : repair_recent_) {
        sum += r.pct;
      }
      repair_mean_pct_ = sum / static_cast<double>(repair_recent_.size());
      // 先用「到上一筆為止」的平常量判斷，再把這一筆算進去
      const bool tight = now < repair_tight_until_;
      // 審查 11-21：floor 上限是 10。平常補包 14% 放行後若還用 floor+3（13）當門檻，下一筆 14% 立刻又擋，放行等於沒有。
      // 基準改成 floor 與「判定跟碼率無關時接受的量」的較大者；接受量不夾 10。
      const double repair_usual_pct = std::max(repair_floor_pct_, repair_accept_pct_);
      if (!tight) {
        if (repair_mean_pct_ >= repair_usual_pct + k_fast_repair_tight_pct) {
          repair_tight_until_ = now + k_fast_repair_tight_hold;
          repair_episode_start(now);
          repair_first_sum_ = pct;
          repair_first_n_ = 1;
        }
      } else {
        if (std::min(pct, repair_mean_pct_) >= repair_usual_pct + k_fast_repair_tight_exit_pct) {
          repair_tight_until_ = now + k_fast_repair_tight_hold;
        }
        // 這一段擋回升的頭 3 秒的平均（之後拿來比「補包量有沒有變少」）
        if (now - repair_since_ < k_fast_repair_window) {
          repair_first_sum_ += pct;
          ++repair_first_n_;
        }
        repair_judge_unrelated(now);
      }
      if (last_repair_time_ != steady::time_point {} && now > last_repair_time_) {
        const double dt_s = std::min(5.0, std::chrono::duration<double>(now - last_repair_time_).count());
        // 擋回升期間只准往下學（C13）：不然加碼造成的增量會被當成「平常的量」學進去
        if (!tight || pct < repair_floor_pct_) {
          repair_floor_pct_ += (1.0 - std::exp(-dt_s / k_fast_repair_floor_tau_s)) * (pct - repair_floor_pct_);
          repair_floor_pct_ = std::clamp(repair_floor_pct_, 0.0, k_fast_repair_floor_max_pct);
        }
        // 審查 11-21：接受量只往下跟。線路變好（這一筆比接受量低）時用和 floor 相同的時間常數靠近，門檻才會收回。
        if (pct < repair_accept_pct_) {
          repair_accept_pct_ += (1.0 - std::exp(-dt_s / k_fast_repair_floor_tau_s)) * (pct - repair_accept_pct_);
        }
      }
      last_repair_time_ = now;
    }
    bool repair_tight(steady::time_point now) const { return now < repair_tight_until_; }
    double repair_pct() const { return last_repair_pct_; }
    double repair_mean_pct() const { return repair_mean_pct_; }
    double repair_floor_pct() const { return repair_floor_pct_; }
    /// 判定「補包量跟碼率無關」而放行的次數；最近一次解除是不是這樣放行的（不是自然緩和）；
    /// 這一段擋回升是不是緊接在加碼之後；這一段要等多久才判定
    int repair_unrelated_releases() const { return repair_unrelated_releases_; }
    bool repair_last_release_judged() const { return repair_released_by_judge_; }
    bool repair_related() const { return repair_related_; }
    int repair_judge_s() const { return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(repair_judge_).count()); }
    /// 補包量的狀態有變、還沒印過 log 時回 +1（開始擋回升）或 −1（解除），其餘回 0
    int take_repair_event(steady::time_point now) {
      const bool tight = repair_tight(now);
      if (tight == repair_tight_reported_) return 0;
      repair_tight_reported_ = tight;
      return tight ? 1 : -1;
    }

    enum class rtt_severe_e {
      cut,          ///< 排了一刀（下一個 tick 套用）
      uplink_only,  ///< 單向延遲沒有跟著高：塞的是上行，不降
      held,         ///< 剛降過還在冷卻、或正在切網路／斷訊保護：這次不處理，呼叫端下一輪再問
    };
    /// §RATE-UNIFIED：呼叫端（舊 AIMD 的 RTT 絕對門檻）判定往返時間嚴重膨脹且持續。見常數那一段的說明
    rtt_severe_e on_rtt_severe(steady::time_point now) {
      last_rtt_severe_owd_excess_ms_ = -1.0;
      if (owd_active(now) && owd_floor_valid_ && owd_recent_pos_ >= k_fast_owd_recent_n) {
        double v[k_fast_owd_recent_n];
        std::copy(std::begin(owd_recent_), std::end(owd_recent_), v);
        std::nth_element(v, v + k_fast_owd_recent_n / 2, v + k_fast_owd_recent_n);
        last_rtt_severe_owd_excess_ms_ = std::max(0.0, v[k_fast_owd_recent_n / 2] - owd_floor_ms_);
        if (last_rtt_severe_owd_excess_ms_ < k_fast_rtt_severe_owd_excess_ms) {
          ++rtt_severe_skips_;
          return rtt_severe_e::uplink_only;
        }
      }
      // 控制器剛降過（冷卻中，或 1 秒內有別的刀）就不疊上去：等那一刀生效再看
      if (now < hold_until_ || pending_target_.has_value() ||
          (last_cut_time_ != steady::time_point {} && now >= last_cut_time_ && now - last_cut_time_ <= k_fast_cut_window)) {
        return rtt_severe_e::held;
      }
      const int before = cuts_count_;
      trigger_cut(severity_e::fast, "rtt-severe+delay", now);  // 嚴重級、非趨勢類＝×0.75，和舊規則的降幅相同
      if (cuts_count_ == before) {
        return rtt_severe_e::held;
      }
      ++rtt_severe_cuts_;
      return rtt_severe_e::cut;
    }
    int rtt_severe_cuts() const { return rtt_severe_cuts_; }
    int rtt_severe_skips() const { return rtt_severe_skips_; }
    /// 最近一次 on_rtt_severe 看到的「單向延遲比這一場最低值高出多少」（ms）；−1＝沒有單向延遲可看
    double rtt_severe_owd_excess_ms() const { return last_rtt_severe_owd_excess_ms_; }

    int floor_kbps() const {
      const int f = k_floor_tech_kbps;
      // §REVIEW-1103（B039-2）：設定碼率比技術最低值更低時，下限不可超過設定值
      return configured_kbps_ > 0 ? std::min(f, configured_kbps_) : f;
    }

    int effective_cap_kbps(steady::time_point now) const {
      int cap = cap_kbps_;
      if (penalty_until_ != steady::time_point {} && now < penalty_until_) {
        cap = std::min(cap, penalty_cap_);
      }
      if (loss_cap_until_ != steady::time_point {} && now < loss_cap_until_) {
        cap = std::min(cap, loss_cap_);
      }
      if (feel_cap_until_ != steady::time_point {} && now < feel_cap_until_) {
        cap = std::min(cap, feel_cap_kbps_);  // §VR-ABR-WAN-FEEL（只有外地規則會設）
      }
      return std::max(floor_kbps(), cap);
    }

    /// 接收 RTT 回報，餵給 delay_trend_t 估計器；進入 overuse 時觸發降碼（OWD 可用時不觸發）
    void on_rtt(int rtt_ms, steady::time_point now) {
      if (rtt_ms < 0) return;
      // §ABR-ADAPT（審查）：次毫秒 LAN 上 ENet 的 RTT 是 0，這是合法樣本（delay_trend 只收正值，用 0.5 ms 代表）
      const auto prev_state = trend_.state();
      trend_.on_rtt(rtt_ms == 0 ? 0.5 : static_cast<double>(rtt_ms), now);
      const auto cur_state = trend_.state();
      note_feel_rtt(static_cast<double>(rtt_ms), now);  // §VR-ABR-WAN-FEEL（區網規則下不記）

      if (!owd_active(now)) {
        if (cur_state == trend_state_e::overuse) {
          if (prev_state != trend_state_e::overuse) {
            trigger_cut(severity_e::fast, "delay-trend", now);
            last_delay_trend_cut_time_ = now;
          } else if (last_delay_trend_cut_time_ == steady::time_point{} ||
                     now - last_delay_trend_cut_time_ >= std::chrono::milliseconds(1000)) {
            trigger_cut(severity_e::fast, "delay-trend", now);
            last_delay_trend_cut_time_ = now;
          }
        }
      }
    }

    /// 接收單向延遲（OWD）回報，餵給 owd_trend_ 估計器；進入 overuse 時觸發降碼
    void on_owd(double owd_ms, steady::time_point now) {
      if (!std::isfinite(owd_ms)) return;
      if (!owd_have_offset_) {
        owd_have_offset_ = true;
        owd_offset_ms_ = owd_ms;
      }
      // 扣除首筆固定時鐘偏移並平移 +1000 ms，確保餵給 delay_trend_t 的相對值恆為正數
      // §ABR-ADAPT（審查）：餘裕 10 s——第一筆若是慢的（大 IDR、開場擁塞），之後較快的幀不會被夾成同一個值
      const double rel_owd_ms = std::max(1.0, (owd_ms - owd_offset_ms_) + 10000.0);
      // §RATE-UNIFIED：這一場的單向延遲最低值（on_rtt_severe 用）。只會被更低的樣本往下帶，另外每秒往上放一點
      if (!owd_floor_valid_) {
        owd_floor_valid_ = true;
        owd_floor_ms_ = rel_owd_ms;
      } else {
        const double dt_s = (last_owd_time_ != steady::time_point {} && now > last_owd_time_) ?
                              std::chrono::duration<double>(now - last_owd_time_).count() :
                              0.0;
        owd_floor_ms_ = std::min(rel_owd_ms, owd_floor_ms_ + k_fast_owd_floor_leak_ms_per_s * dt_s);
      }
      last_owd_time_ = now;
      owd_peak_ms_ = std::max(owd_peak_ms_, rel_owd_ms - owd_floor_ms_);
      ++owd_peak_n_;
      owd_recent_[owd_recent_pos_++ % k_fast_owd_recent_n] = rel_owd_ms;
      const auto prev_state = owd_trend_.state();
      owd_trend_.on_rtt(rel_owd_ms, now);
      const auto cur_state = owd_trend_.state();

      note_remote_owd(rel_owd_ms, now);
      if (remote_) {
        if (remote_queue_ms(now) >= k_wan_queue_busy_ms) {
          wan_queue_seen_ = now;  // §VR-ABR-WAN-LOSS
        }
        // §VR-ABR-WAN：外地線路看常駐佇列，不看趨勢（停頓與抖動會讓趨勢誤判）
        if (const double queue_ms = remote_queue_ms(now); queue_ms >= k_wan_queue_cut_ms && now >= wan_settle_until_) {
          // 已經降過一刀、也等它生效了，延遲卻一點都沒少，而且送出的都收得到：不是我們排的隊（換了較遠的路，或別人的流量），
          // 再降沒有用，把現在的延遲當成新的基準
          const bool delivered = last_rates_time_ != steady::time_point {} && now - last_rates_time_ <= k_fast_rates_fresh_window &&
                                 recv_kbps_ >= send_kbps_ * 0.97 &&
                                 send_kbps_ < wan_cut_recv_kbps_ * 0.93;  // FEC 可能同時升高：線上流量真的降了才算試過
          // 剛確認過佇列滿到在丟幀：延遲沒少是還沒排空（低碼率時每幀至少 2 個 parity，線上流量降得比影像少），不是換了路
          const bool known_full = wan_drop_cut_at_ != steady::time_point {} && now - wan_drop_cut_at_ <= k_wan_drop_no_rebase;
          if (!known_full && wan_cut_queue_ms_ > 0.0 && now - wan_cut_at_ <= k_fast_congest_episode && queue_ms >= 0.8 * wan_cut_queue_ms_ && delivered) {
            wan_owd_floor_ms_ += queue_ms;
            ++wan_rebases_;
            return;
          }
          trigger_cut(severity_e::fast, "owd-queue", now);
        }
        return;
      }

      if (cur_state == trend_state_e::overuse) {
        const bool first = prev_state != trend_state_e::overuse;
        if (first || last_owd_trend_cut_time_ == steady::time_point{} ||
            now - last_owd_trend_cut_time_ >= std::chrono::milliseconds(1000)) {
          last_owd_trend_cut_time_ = now;
          if (owd_spike_drained()) {
            ++owd_stall_skips_;
          } else {
            trigger_cut(severity_e::fast, "owd-trend", now);
          }
        }
      }
    }

    /// §VR-UPLINK-DELAY：上一次呼叫以來，影像方向的單向延遲最多比最低值高出多少（ms；沒有樣本＝−1），frames＝樣本數。取走即歸零
    double take_owd_peak_excess_ms(int &frames) {
      const double ms = owd_peak_n_ > 0 ? std::max(0.0, owd_peak_ms_) : -1.0;
      frames = owd_peak_n_;
      owd_peak_ms_ = 0.0;
      owd_peak_n_ = 0;
      return ms;
    }

    /// §ABR-OWD-STALL：延遲趨勢判過載的這一刻，最近幾張的單向延遲已經回到基準＝無線停頓（一段時間收不到、之後一次全到），
    /// 不是排隊。排隊時佇列要等碼率降下來才會消，判過載時最新的幀一定還是慢的。
    bool owd_spike_drained() const {
      if (owd_recent_pos_ < k_fast_owd_recent_n) return false;
      double v[k_fast_owd_recent_n];
      std::copy(std::begin(owd_recent_), std::end(owd_recent_), v);
      std::nth_element(v, v + k_fast_owd_recent_n / 2, v + k_fast_owd_recent_n);
      const double excess = v[k_fast_owd_recent_n / 2] - owd_trend_.base_ms();
      return excess <= std::max(k_fast_owd_stall_drained_ms, 0.5 * owd_trend_.gamma_ms());
    }

    int owd_stall_skips() const { return owd_stall_skips_; }

    /// §VR-NETSEL-HOLD：頭盔要切網路了。hold_ms 內網路類訊號不降碼（重複通知取最晚的結束時間）
    void begin_net_switch(int hold_ms, steady::time_point now) {
      const auto until = now + std::chrono::milliseconds(std::clamp(hold_ms, 0, k_fast_net_switch_max_ms));
      if (until > net_switch_until_) {
        net_switch_until_ = until;
      }
      climb_forget_counts();  // §VR-ABR-WAN-CLIMB：次數也是舊網路的
      lan_proven_kbps_ = 0;  // §VR-ABR-LAN-LOSS：確認過的碼率是舊網路的
      lan_ramp_proven_kbps_ = 0;  // §VR-ABR-UNDERUSE-1214
    }
    bool net_switch_active(steady::time_point now) const { return now < net_switch_until_; }
    int net_switch_skips() const { return net_switch_skips_; }

    /// 接收實際送達速率回報（每 500 ms 一次，單位 kbps）
    /// frames_expected／frames_reported：這段時間的收包報告應涵蓋幾幀、實際有幾幀（0＝呼叫端不知道）
    void on_rates(int recv_kbps, int send_kbps, steady::time_point now, int frames_expected = 0, int frames_reported = 0) {
      // §VR-ABR-WAN：一則收包報告涵蓋 100 ms，在上行丟掉一則就少算 20% 的收到量，連兩次就被當成送不動。補回沒有報告的那些幀
      if (remote_ && frames_reported > 0 && frames_expected > frames_reported) {
        recv_kbps = std::min<int64_t>(send_kbps, static_cast<int64_t>(recv_kbps) * frames_expected / frames_reported);
      }
      if (first_rates_time_ == steady::time_point {}) {
        first_rates_time_ = now;  // §VR-ABR-SATURATED-NO-RESTORE：開場起點
      }
      recv_kbps_ = std::max(0, recv_kbps);
      send_kbps_ = std::max(0, send_kbps);
      last_rates_time_ = now;
      if (remote_ && send_kbps_ > 0 && now - wan_cut_at_ >= std::chrono::seconds(1)) {
        // §VR-ABR-WAN：線上流量（含 FEC）是影像碼率的幾倍；剛降碼時視窗裡新舊碼率混在一起，不更新
        wan_overhead_ = std::clamp(static_cast<double>(send_kbps_) / static_cast<double>(std::max(1, applied_kbps_)), 0.7, 1.8);
      }
      // §VR-ABR-WAN：第一刀常發生在收送速率還沒反映容量驟降的時候，降得不夠。還在排隊時「收到多少」就是線路容量，和送出多少
      // 無關，所以等待期內也可以照它補正一次（每一刀最多一次，不會同一件事算好幾次）
      if (remote_ && !wan_refined_ && now < wan_settle_until_ && !pending_target_.has_value() && recv_kbps_ > 0 &&
          remote_queue_ms(now) >= k_wan_queue_busy_ms && recv_kbps_ / wan_overhead_ < 0.80 * applied_kbps_) {
        wan_settle_until_ = {};
        trigger_cut(severity_e::fast, "owd-queue", now);
        wan_refined_ = true;
      }
      // §VR-ABR-WAN-LOSS：連續好幾筆都收得比送的少一成以上＝限速器在丟（越過容量多少就丟多少；隨機丟包、短斷訊不會
      // 連續這麼久）。幾乎全丟的也算：超過限速器很多時每一幀都收不齊，「收到的量」會趨近 0（模擬 v7：不算的話停在保底一分鐘）
      if (remote_ && send_kbps_ > 0 && static_cast<double>(recv_kbps_) <= static_cast<double>(send_kbps_) * (1.0 - k_wan_loss_deep_min)) {
        ++wan_deep_run_;
      } else {
        wan_deep_run_ = 0;
      }
      // 少三成以上只要連續兩筆；收到不到四分之一多半是短斷訊，這一條不算（真的是限速器的話上面那一條 1.5 秒就成立）
      if (remote_ && send_kbps_ > 0 && static_cast<double>(recv_kbps_) < static_cast<double>(send_kbps_) * k_wan_loss_deeper_ratio &&
          static_cast<int64_t>(recv_kbps_) * k_fast_shortfall_outage_div >= send_kbps_) {
        ++wan_deeper_run_;
      } else {
        wan_deeper_run_ = 0;
      }
      // §ABR-SHORTFALL：收到的明顯少於送出＝鏈路已經塞住在排隊，直接降（降幅由 trigger_cut 依收／送比算）
      if (send_kbps_ >= k_fast_shortfall_min_kbps &&
          static_cast<double>(send_kbps_) >= static_cast<double>(recv_kbps_) * k_fast_shortfall_ratio) {
        if (++shortfall_reports_ >= k_fast_shortfall_reports) {
          shortfall_reports_ = 0;
          if (persistent_allowed(now)) {
            trigger_cut(severity_e::moderate, "rate-shortfall+delay", now);
          }
        }
      } else {
        shortfall_reports_ = 0;
      }
    }

    /// 接收畫質回報（每 500 ms 一次，codec：0=H.264、1=HEVC、2=AV1）
    void on_quality(int avg_qp_x100, int codec, steady::time_point now) {
      if (avg_qp_x100 < 0) return;  // 沒有資料、忽略

      const bool gap_too_long = (last_quality_time_ != steady::time_point{} &&
                                 now > last_quality_time_ &&
                                 (now - last_quality_time_ > k_fast_quality_recent_window));
      last_quality_time_ = now;
      last_qp_x100_ = avg_qp_x100;
      last_codec_ = codec;

      // quality-trim：QP <= qp_trim_x100()（目前固定 QP 6）。AV1 進來前已換成同一把尺。
      if (avg_qp_x100 <= qp_trim_x100(now)) {
        if (qp_low_start_ == steady::time_point{} || gap_too_long) {
          qp_low_start_ = now;
          last_trim_time_ = {};
        }
      } else {
        qp_low_start_ = {};
        last_trim_time_ = {};
      }
    }

    /// 接收 client 解碼負載回報（每 1 s 一次）。decode_p50_us <= 0＝client 沒給中位數
    void on_decode(int decode_p95_us, int frame_period_us, steady::time_point now, int decode_p50_us = 0) {
      if (frame_period_us <= 0) return;
      // §VR-ABR-WAN-LOSS：丟包、等補包之後幾張一起到，「進佇列到解出」整秒都偏長（12-05 午：中位數 5～6 ms、p95 超過一個週期，
      // 解碼器本身只花 3 ms；碼率只有 2～3 Mbps 時被判了六次過載）。這一筆涵蓋的時間內有丟包或補包就不採用
      if (remote_ && wan_disturb_at_ != steady::time_point {} && now >= wan_disturb_at_ && now - wan_disturb_at_ <= k_wan_loss_decode_quiet) {
        ++wan_decode_skips_;
        decode_tight_until_ = {};
        consecutive_decode_overload_ = 0;
        return;
      }
      // §VR-ABR-WAN：client 量的是「進佇列到解出」，封包成批到達時後面幾張要排隊，p95 會衝過一個週期但解碼器其實很閒
      // （12-04：p50 3.0 ms、p95 14.2 ms，佇列等待就佔 11.9 ms）。真的跟不上時佇列一直積著，中位數也會高
      if (decode_p50_us > 0 && static_cast<double>(decode_p50_us) < k_fast_decode_p50_ratio * static_cast<double>(frame_period_us)) {
        decode_p95_us = std::min(decode_p95_us, decode_p50_us);
      }

      // p95 > 0.85 × period 視為解碼吃緊，有效 3 秒
      if (static_cast<double>(decode_p95_us) > 0.85 * static_cast<double>(frame_period_us)) {
        decode_tight_until_ = now + k_fast_decode_tight_duration;
      } else {
        decode_tight_until_ = {};
      }

      // 連續 2 筆 p95 > 1.0 × period 觸發 moderate 降碼，原因 decode-overload
      if (static_cast<double>(decode_p95_us) > 1.0 * static_cast<double>(frame_period_us)) {
        ++consecutive_decode_overload_;
        if (consecutive_decode_overload_ >= 2) {
          trigger_cut(severity_e::moderate, "decode-overload", now);
          consecutive_decode_overload_ = 0;
        }
      } else {
        consecutive_decode_overload_ = 0;
      }
    }

    /// §VR-ABR-WAN-DROP：一幀只收到一部分、救不回（FEC status 的 failed）。total／received＝這一幀送出與收到的封包數，
    /// holes＝最後收到的那個封包之前缺了幾個（缺的都在後面＝佇列滿了，尾巴被丟掉），tx＝這一幀送出的時刻。
    /// 要在同一份回報的 on_fec_failed 之前呼叫；區網規則下什麼都不做
    void on_short_frame(uint32_t frame, int total, int received, int holes, steady::time_point tx, steady::time_point now) {
      if (!remote_ || received <= 0 || received >= total || tx > now || now - tx > std::chrono::seconds(2)) {
        return;
      }
      wan_disturb_at_ = now;  // §VR-ABR-WAN-LOSS
      int sent_kbps = applied_kbps_;
      for (auto it = wan_rate_hist_.rbegin(); it != wan_rate_hist_.rend(); ++it) {
        sent_kbps = it->second;
        if (it->first + k_wan_short_encode_lag <= tx) {
          break;
        }
      }
      const double share = static_cast<double>(received) / static_cast<double>(total);
      if (now - wan_short_last_ > k_wan_short_episode) {
        wan_short_cut_at_ = {};  // 中間乾淨過：上一刀有用，這是新的一次
      }
      wan_short_last_ = now;
      if (wan_short_since_ == steady::time_point {} || tx - wan_short_tx_ > k_wan_short_gap) {
        wan_short_since_ = tx;
      }
      wan_short_tx_ = std::max(wan_short_tx_, tx);
      wan_short_.push_back({frame, tx, share, share * sent_kbps, 2 * holes < total - received});
      auto newest = tx;
      for (const auto &f : wan_short_) {
        newest = std::max(newest, f.tx);
      }
      std::erase_if(wan_short_, [&](const short_frame_t &f) { return newest - f.tx > k_wan_short_window; });
      if (static_cast<int>(wan_short_.size()) < k_wan_short_frames) {
        return;
      }
      auto oldest = newest;
      std::vector<double> caps, shares;
      for (const auto &f : wan_short_) {
        oldest = std::min(oldest, f.tx);
        caps.push_back(f.cap_kbps);
        shares.push_back(f.share);
      }
      // 容量不夠時每一幀都收不齊；隨機或成串丟包時中間會夾著收得齊的幀
      int run = 0, tails = 0;
      for (const auto &f : wan_short_) {
        tails += f.tail ? 1 : 0;
        int len = 1;
        while (len < k_wan_short_run && std::any_of(wan_short_.begin(), wan_short_.end(), [&](const short_frame_t &g) { return g.frame == f.frame + len; })) {
          ++len;
        }
        run = std::max(run, len);
      }
      const auto median = [](std::vector<double> &v) {
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
      };
      const double got = median(shares);
      double queued = 0.0;
      for (const auto &o : wan_owd_) {
        queued = std::max(queued, o.second - wan_owd_floor_ms_);
      }
      // 短暫的無線干擾也會讓連續幾幀只收到一半。照那個比例砍，塞車點會跟著設低，下一次干擾再砍一刀，碼率卡在下限爬不回來。
      // 容量真的掉了，佇列會先長起來；沒有在排隊就要連續收不齊更久才算
      const bool queueing = queued >= k_wan_short_queue_ms;
      const bool sure = got < k_wan_short_deep || 4 * tails >= 3 * static_cast<int>(wan_short_.size());
      if (run < k_wan_short_run || newest - oldest < (sure ? k_wan_short_span : k_wan_short_span_mild) ||
          (!queueing && wan_short_tx_ - wan_short_since_ < k_wan_short_span_noqueue)) {
        return;
      }
      const double cap = median(caps);
      const double cur = pending_target_.value_or(applied_kbps_);
      if (k_wan_short_target * cap > 0.92 * cur) {
        return;  // 已經降到這個容量以下：這些是降碼前送出的幀，不是新的證據
      }
      if (wan_short_cut_at_ != steady::time_point {} && now - wan_short_cut_at_ <= k_wan_short_judge && got < wan_short_share_ + 0.10) {
        return;  // 照收到的量降過了，收到的比例卻沒有變好＝丟包跟碼率無關，交給原本的規則
      }
      wan_short_cap_kbps_ = std::max(1, static_cast<int>(cap));
      const auto settle = std::exchange(wan_settle_until_, steady::time_point {});  // 估的是絕對容量，同一批證據不會重複降，不必等上一刀生效
      const int before = cuts_count_;
      const int ref_before = wan_ref_kbps_;
      const auto plateau_before = wan_plateau_;
      wan_short_queueing_ = queueing;  // §VR-ABR-WAN-LOSS：有在排隊才算排隊的證據
      trigger_cut(severity_e::fast, "frame-drop+delay", now);
      wan_short_cap_kbps_ = 0;
      wan_short_queueing_ = false;
      if (!queueing && pending_target_.has_value()) {
        // 沒有排隊的證據：塞車點留在原本的地方，之後照每秒兩成爬回去
        wan_ref_kbps_ = std::max(ref_before, static_cast<int>(0.9 * applied_kbps_));
        wan_plateau_ = plateau_before;
      }
      if (cuts_count_ == before) {
        wan_settle_until_ = settle;  // 正在切網路，沒有降
        return;
      }
      wan_short_cut_at_ = wan_drop_cut_at_ = now;
      wan_short_share_ = got;
      wan_short_.clear();
    }

    /// FEC 救不回回報（丟包分類處理）
    void on_fec_failed(int n, steady::time_point now) {
      if (n <= 0) return;
      wan_disturb_at_ = now;  // §VR-ABR-WAN-LOSS（只有外地規則會讀）
      note_unrecovered(false, now);
      clean_old_fec_fails(now);
      fec_fails_.push_back({n, now});
      int total = 0;
      for (const auto &item : fec_fails_) {
        total += item.count;
      }

      if (is_congested(now)) {
        if (total >= 2) {
          trigger_cut(severity_e::fast, "fec-failed-ge-2+delay", now);
        } else if (total == 1) {
          trigger_cut(severity_e::moderate, "fec-failed-1+delay", now);
        }
      } else {
        // 延遲平穩時視為隨機丟包，累計至 persistent 評估
        clean_old_persistent_losses(now);
        persistent_losses_.push_back({n, now});
        int p_sum = get_persistent_loss_sum();
        if (p_sum >= k_fast_persistent_threshold && persistent_allowed(now)) {
          persistent_losses_.clear();
          if (total >= 2) {
            trigger_cut(severity_e::fast, "fec-failed-ge-2+persistent", now);
          } else {
            trigger_cut(severity_e::moderate, "fec-failed-1+persistent", now);
          }
        } else {
          note_random_frame_loss(n, now);
        }
      }
    }

    /// LOSS 封包丟失回報（丟包分類處理）
    // §REVIEW-1215 R025：不修——單張 LOSS 不進丟包分類；計入會改變 persistent 門檻與 loss-rate 的觸發頻率（調校過），要實測才能動。
    void on_loss(uint32_t lost_frames, steady::time_point now) {
      if (lost_frames >= 1) {
        wan_disturb_at_ = now;  // §VR-ABR-WAN-LOSS（只有外地規則會讀）
        note_unrecovered(lost_frames >= 3, now);
      }
      if (lost_frames >= 2) {
        if (is_congested(now)) {
          trigger_cut(severity_e::fast, "loss-ge-2+delay", now);
        } else {
          clean_old_persistent_losses(now);
          persistent_losses_.push_back({static_cast<int>(lost_frames), now});
          int p_sum = get_persistent_loss_sum();
          if (p_sum >= k_fast_persistent_threshold && persistent_allowed(now)) {
            persistent_losses_.clear();
            trigger_cut(severity_e::fast, "loss-ge-2+persistent", now);
          } else {
            note_random_frame_loss(static_cast<int>(lost_frames), now);
          }
        }
      }
    }

    /// 送影像連線 dropBlock 回報（算 3 權重）
    // §REVIEW-1215 R025：不修——dropBlock／delivery-low 的隨機丟包只加計數、不進 loss-rate；併入會改變降碼頻率，要實測才能動。
    void on_drop_block(steady::time_point now) {
      if (is_congested(now)) {
        trigger_cut(severity_e::fast, "drop-block+delay", now);
      } else {
        clean_old_persistent_losses(now);
        persistent_losses_.push_back({3, now});
        int p_sum = get_persistent_loss_sum();
        if (p_sum >= k_fast_persistent_threshold && persistent_allowed(now)) {
          persistent_losses_.clear();
          trigger_cut(severity_e::fast, "drop-block+persistent", now);
        } else {
          ++random_loss_events_;
        }
      }
    }

    /// LATCH 連續 2 筆 slack < −1 ms -> 中度 (MODERATE)，不改 latch-slack-late 行為
    void on_latch_slack(int64_t slack_us, steady::time_point now) {
      if (slack_us < -1000) {
        ++consecutive_late_slack_;
        if (consecutive_late_slack_ >= 2) {
          trigger_cut(severity_e::moderate, "latch-slack-late", now);
          consecutive_late_slack_ = 0;
        }
      } else {
        consecutive_late_slack_ = 0;
      }
    }

    /// 主連線送達率 < 90% 回報（丟包分類處理）
    void on_delivery(double pct, steady::time_point now) {
      if (pct >= 0.0 && pct < 90.0) {
        if (is_congested(now)) {
          trigger_cut(severity_e::moderate, "delivery-low+delay", now);
        } else {
          clean_old_persistent_losses(now);
          persistent_losses_.push_back({1, now});
          int p_sum = get_persistent_loss_sum();
          if (p_sum >= k_fast_persistent_threshold && persistent_allowed(now)) {
            persistent_losses_.clear();
            trigger_cut(severity_e::moderate, "delivery-low+persistent", now);
          } else {
            ++random_loss_events_;
          }
        }
      }
    }

    /// 推進狀態機，返回新目標碼率（若無調整則為 std::nullopt）
    std::optional<int> tick(steady::time_point now) {
      last_tick_ = now;
      if (restore_step_external_drop_) {
        // 上一拍 set_applied 降了碼但沒帶時刻：用這一拍的時刻看是不是還在分步後的 5 秒內
        restore_step_external_drop_ = false;
        note_restore_step_cut(now);
      }
      update_stable(now);
      update_wan_proven(now);  // §VR-ABR-WAN-LOSS
      update_lan_proven(now);  // §VR-ABR-LAN-LOSS
      update_wan_held(now);    // §VR-ABR-WAN-CEIL2
      // §VR-QP-ROOM 退避：碼率爬過原始塞車點的 1.15 倍都沒塞＝線路變好了，有效期縮回 150 秒
      if (ceiling_expire_ > k_fast_roomy_ceiling_expire && last_congested_kbps_ > 0 &&
          applied_kbps_ > k_fast_roomy_ceiling_same_hi * last_congested_kbps_) {
        ceiling_expire_ = k_fast_roomy_ceiling_expire;
      }
      // 1. 若有 pending 的降碼要求，立刻回傳並轉入 HOLD 冷卻
      if (pending_target_.has_value()) {
        const int target = *pending_target_;
        pending_target_.reset();
        if (seed_pending_) {
          seed_pending_ = false;
          last_reason_ = "wan-seed";
        }
        // 為什麼丟掉：pending 是上一拍排好的降碼。中間若被外部砍得更低，套用會把碼率拉回去
        // （V-4：applied 17187、pending 25781，下一輪印成 ramp ... by=fast）。
        // applied 已經低於下限時仍套用，否則會停在技術下限以下。hold_until_ 沿用排這一刀時設的冷卻。
        if (target > applied_kbps_ && applied_kbps_ >= floor_kbps()) {
          current_target_kbps_ = applied_kbps_;
          state_ = fast_state_e::hold;
          return std::nullopt;
        }
        if (target < applied_kbps_) {
          note_restore_step_cut(now);  // §VR-ABR-RESTORE-STEP：這一刀真的把碼率降下來了
        }
        if (wan_settle_.count() > 0) {  // §VR-ABR-WAN：新碼率從這一刻起才送出去
          wan_settle_until_ = now + wan_settle_;
          wan_settle_ = {};
        }
        applied_kbps_ = target;
        state_ = fast_state_e::hold;
        return target;
      }

      // 1''. §VR-ABR-WAN：外地路徑的起始碼率（或發現其實是區網，還原）
      if (wan_start_ > 0) {
        const int target = std::min(wan_start_, effective_cap_kbps(now));
        wan_start_ = 0;
        // 起始碼率只往下壓、還原只往上拉：第一個 tick 之前若已經排過一刀，不可以再把它抬回來
        if (remote_ ? target < applied_kbps_ : target > applied_kbps_) {
          applied_kbps_ = target;
          current_target_kbps_ = target;
          last_reason_ = remote_ ? "wan-start" : "wan-start-undo";
          return target;
        }
      }

      // 1'''. §VR-ABR-WAN-FEEL：試驗到期的判定、或新的一刀（區網規則下恆為空）
      if (auto feel = feel_tick(now)) {
        return feel;
      }

      // §VR-ABR-WAN-CLIMB：次數擋著回升時往上試一步、或判定進行中的那一步（區網規則下恆為空）
      if (auto climb = climb_tick(now)) {
        return climb;
      }

      // 1a. §ABR-LOSSRATE-VERIFY：丟包率降碼的試驗到期 -> 判定有沒有效，沒效就撤銷
      if (auto revert = evaluate_loss_rate_trial(now)) {
        return revert;
      }

      // 1b. 上限往下調時立刻壓到上限
      if (const int eff_cap = effective_cap_kbps(now); applied_kbps_ > eff_cap) {
        note_restore_step_cut(now);  // 上限往下夾也是降碼：分步後 5 秒內一樣要停掉後續拉回
        applied_kbps_ = eff_cap;
        current_target_kbps_ = eff_cap;
        last_reason_ = "cap";
        return eff_cap;
      }

      // 1c. 上限放寬而目前在 HEALTHY、低於上限且未畫質飽和 -> 進 RAMP 慢慢爬回去
      if (state_ == fast_state_e::healthy && applied_kbps_ < effective_cap_kbps(now) && !quality_saturated(now)) {
        state_ = fast_state_e::ramp;
        ramp_start_ = {};
        next_ramp_ = now + get_ramp_interval();
        current_target_kbps_ = applied_kbps_;
      }

      // 2. 若處於 CUT，進入 HOLD
      if (state_ == fast_state_e::cut) {
        state_ = fast_state_e::hold;
      }

      // 3. 冷卻觀測期（HOLD）：未滿 hold_duration 禁止回升
      if (state_ == fast_state_e::hold) {
        if (now >= hold_until_) {
          state_ = fast_state_e::ramp;
          ramp_start_ = now;
          next_ramp_ = now + get_ramp_interval();
        } else {
          return std::nullopt;
        }
      }

      // 3b. 畫質多到用不完時小幅回收（quality-trim，省流量）
      // 連續 >= 10 s 的 QP 樣本都 <= 17 且狀態為 HEALTHY 或 RAMP -> 每 3 s 降 5%
      if ((state_ == fast_state_e::healthy || state_ == fast_state_e::ramp) && check_quality_trim_eligible(now)) {
        if (last_trim_time_ == steady::time_point{} || now - last_trim_time_ >= k_fast_quality_trim_interval) {
          const int eff_floor = floor_kbps();
          // §VR-ABR-TRIM-PROP（2026-11-11）：步幅隨「QP 比門檻低多少」加大。QP 每低 6 碼率約多一倍，所以離門檻
          // gap 個 QP 時碼率約多了 2^(gap/6) 倍；每步只收回其中一半（留餘裕，不要一步收過頭又得回升），再乘原本的 5%，
          // 單步最多收 25%。QP 剛好在門檻時仍是原本的 −5%。實測（桌球、分塊小）開場 QP 約 10：原本 30 秒只從 49 降到
          // 36 Mbps，約一分鐘後才到穩態的 32 Mbps，這段時間頭盔白白多解碼、多耗電。
          const double gap_qp = std::max(0, qp_trim_x100(now) - last_qp_x100_) / 100.0;
          const double factor = std::max(0.75, 0.95 * std::pow(2.0, -gap_qp / 12.0));
          int new_target = static_cast<int>(std::round(applied_kbps_ * factor));
          new_target = std::max(eff_floor, new_target);
          if (new_target < applied_kbps_) {
            trim_origin_kbps_ = std::max(trim_origin_kbps_, applied_kbps_);
            last_trim_time_ = now;
            // 為什麼不算降碼：這是畫面靜態、QP 很低時的省頻寬，不是網路塞車。
            // 分步後 5 秒內若記成降碼，後續拉回整起被封鎖，log 還會寫成 followed by a cut。
            // 上限下壓（上面的 cap）仍算降碼。
            applied_kbps_ = new_target;
            current_target_kbps_ = new_target;
            last_reason_ = "quality-trim";
            ++trims_count_;
            return new_target;
          }
        }
      }

      // 4. 平滑回升期（RAMP）
      if (state_ == fast_state_e::ramp) {
        if (now >= next_ramp_) {
          const int eff_cap = effective_cap_kbps(now);
          if (applied_kbps_ >= eff_cap) {
            current_target_kbps_ = eff_cap;
            applied_kbps_ = eff_cap;
            state_ = fast_state_e::healthy;
            return std::nullopt;
          }

          // 依優先序檢查是否被擋住（delay / decode / quality）
          const char *block = ramp_block_reason(now);
          if (std::strcmp(block, "none") != 0) {
            next_ramp_ = now + get_ramp_interval();
            return std::nullopt;
          }

          const auto interval = get_ramp_interval();
          int step = calculate_ramp_step(interval);
          wan_ramp_at_ = now;
          const char *reason = "ramp-clean";
          // §VR-ABR-UNDERUSE-1214：確認過送得動的碼率以下，回升用乘法的速度（見 lan_proven_ramp_step）
          if (const int fast_step = lan_proven_ramp_step(interval, now); fast_step > step) {
            step = fast_step;
            reason = "ramp-proven";
            lan_proven_ramp_at_ = now;
            ++lan_proven_ramps_;
          }
          int new_target = applied_kbps_ + step;
          // §VR-ABR-TRIM-PROP（回程）：這個碼率是 quality-trim 收下來的（不是網路塞車降的），畫面一變複雜、QP 回到飽和門檻
          // 以上，就照 QP 離「門檻中間值」的距離一步補回去，上限是收之前的碼率——那個碼率幾十秒前網路才剛送得動。
          // 實測（桌球）：載入畫面 QP 約 4，碼率被收到 3 Mbps；進場景後 QP 27，原本的回升 40 秒才到 12 Mbps。
          if (trim_origin_kbps_ > applied_kbps_ && last_qp_x100_ > qp_saturated_x100(now)) {
            const double mid_x100 = (qp_saturated_x100(now) + qp_trim_x100(now)) / 2.0;
            const double up = std::pow(2.0, (last_qp_x100_ - mid_x100) / 600.0);
            const int restored = static_cast<int>(std::min<double>(trim_origin_kbps_, std::round(applied_kbps_ * up)));
            if (restored > new_target) {
              new_target = restored;
              reason = "quality-restore";
            }
          }
          if (new_target >= trim_origin_kbps_) {
            trim_origin_kbps_ = 0;
          }
          if (new_target >= eff_cap) {
            new_target = eff_cap;
            state_ = fast_state_e::healthy;
          }
          current_target_kbps_ = new_target;
          applied_kbps_ = new_target;
          last_reason_ = reason;
          next_ramp_ = now + get_ramp_interval();
          ++ramps_count_;
          return new_target;
        }
      }

      return std::nullopt;
    }

  private:
    struct fec_record_t {
      int count;
      steady::time_point at;
    };

    struct loss_record_t {
      int weight;
      steady::time_point at;
    };

    bool is_congested(steady::time_point now) const {
      const bool owd = owd_active(now);
      if (remote_ && owd) {
        return remote_queue_ms(now) >= k_wan_queue_busy_ms;  // §VR-ABR-WAN
      }
      const auto &t = owd ? owd_trend_ : trend_;
      if (!(t.state() == trend_state_e::overuse || t.overuse_recently(now, k_fast_delay_overuse_recent_window))) {
        return false;
      }
      return true;
    }

    bool check_quality_trim_eligible(steady::time_point now) const {
      if (qp_low_start_ == steady::time_point{}) return false;
      if (last_quality_time_ == steady::time_point{}) return false;
      if (now < last_quality_time_ || (now - last_quality_time_ > k_fast_quality_recent_window)) {
        return false;
      }
      return (now >= qp_low_start_) && (now - qp_low_start_ >= k_fast_quality_trim_duration);
    }

    void clean_old_fec_fails(steady::time_point now) {
      while (!fec_fails_.empty() && now - fec_fails_.front().at > k_fast_cut_window) {
        fec_fails_.pop_front();
      }
    }

    void clean_old_persistent_losses(steady::time_point now) {
      while (!persistent_losses_.empty() && now - persistent_losses_.front().at > k_fast_persistent_window) {
        persistent_losses_.pop_front();
      }
    }

    int get_persistent_loss_sum() const {
      int sum = 0;
      for (const auto &item : persistent_losses_) {
        sum += item.weight;
      }
      return sum;
    }

    std::chrono::milliseconds get_hold_duration() const {
      double base = trend_.base_ms();
      if (base <= 0.0) {
        return std::chrono::milliseconds(2000);
      }
      int hold_ms = std::clamp(static_cast<int>(std::round(8.0 * base)), 600, 2000);
      return std::chrono::milliseconds(hold_ms);
    }

    bool is_multiplicative_ramp() const {
      return last_congested_kbps_ == 0 || applied_kbps_ < static_cast<int>(0.8 * last_congested_kbps_);
    }

    /// §VR-ABR-WAN-DROP：什麼時候送的幀用的是哪個碼率
    void note_wan_rate(int kbps, steady::time_point now) {
      if (!remote_ || now == steady::time_point {} || (!wan_rate_hist_.empty() && wan_rate_hist_.back().second == kbps)) {
        return;
      }
      wan_rate_hist_.emplace_back(now, kbps);
      while (wan_rate_hist_.size() >= 2 && now - wan_rate_hist_[1].first > std::chrono::seconds(3)) {
        wan_rate_hist_.pop_front();
      }
    }

    // ---- §VR-ABR-WAN-FEEL ----
    enum class feel_e {
      none,
      loss,
      rtt,
    };

    /// §VR-ABR-WAN-HITCH：[now − older, now − newer] 內每秒幾張要等補包或救不回；沒有樣本回 −1
    double hitch_mean(steady::time_point now, std::chrono::milliseconds newer, std::chrono::milliseconds older) const {
      double n = 0.0, ms = 0.0;
      for (const auto &h : hitch_) {
        const auto age = now - h.at;
        if (age < newer || age > older) {
          continue;
        }
        n += h.frames;
        ms += h.ms;
      }
      return ms > 0.0 ? n * 1000.0 / ms : -1.0;
    }
    /// 視窗裡的樣本夠不夠（至少涵蓋 8 秒的六成）
    bool hitch_full(steady::time_point now) const {
      double ms = 0.0;
      for (const auto &h : hitch_) {
        if (now - h.at <= k_wan_feel_window) {
          ms += h.ms;
        }
      }
      return ms >= 0.6 * std::chrono::duration<double, std::milli>(k_wan_feel_window).count();
    }

    /// [now − older, now − newer] 內各視窗依長度加權的缺包比例；沒有樣本回 −1
    double feel_loss_mean(steady::time_point now, std::chrono::milliseconds newer, std::chrono::milliseconds older) const {
      double sum = 0.0, ms = 0.0;
      for (const auto &l : feel_loss_) {
        if (l.at <= now && now - l.at >= newer && now - l.at < older) {
          sum += l.pct * l.ms;
          ms += l.ms;
        }
      }
      return ms > 0.0 ? sum / ms : -1.0;
    }
    /// 樣本涵蓋了大半個視窗才可以降（開場、剛降過碼之後不判）；停止回升只要三秒（開場每秒加 25%，等滿就晚了）
    bool feel_loss_full(steady::time_point now) const {
      return !feel_loss_.empty() && now - feel_loss_.front().at >= k_wan_feel_window * 3 / 4;
    }
    bool feel_loss_some(steady::time_point now) const {
      return !feel_loss_.empty() && now - feel_loss_.front().at >= k_wan_feel_window * 3 / 8;
    }

    void note_feel_rtt(double rtt_ms, steady::time_point now) {
      if (!remote_) {
        return;
      }
      if (feel_rtt_floor_ms_ > 0.0 && !feel_rtt_.empty() && now > feel_rtt_.back().first) {
        feel_rtt_floor_ms_ += k_wan_feel_rtt_leak_ms_per_s * std::min(5.0, std::chrono::duration<double>(now - feel_rtt_.back().first).count());
      }
      feel_rtt_.emplace_back(now, rtt_ms);
      while (now - feel_rtt_.front().first > k_wan_feel_rtt_window) {
        feel_rtt_.pop_front();
      }
      if (now - feel_rtt_.front().first < k_wan_feel_rtt_window * 3 / 4 || feel_rtt_.size() < 8) {
        feel_rtt_excess_ms_ = 0.0;  // 不滿一個視窗（開場、回報斷過）
        feel_rtt_since_ = {};
        return;
      }
      std::vector<double> v;
      v.reserve(feel_rtt_.size());
      for (const auto &r : feel_rtt_) {
        v.push_back(r.second);
      }
      std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
      // 最低值跟的是「中位數」的最低值，不是單筆的最低值：抖動大的線路（行動網路、Wi-Fi）單筆最低值比中位數低十幾毫秒是常態，
      // 拿單筆當基準會一直判成在排隊，而且撤銷時改的基準下一筆低的樣本就又拉回去（每分鐘白降一次、其餘時間擋著回升）
      const double median = v[v.size() / 2];
      feel_rtt_floor_ms_ = feel_rtt_floor_ms_ > 0.0 ? std::min(feel_rtt_floor_ms_, median) : median;
      feel_rtt_excess_ms_ = std::max(0.0, median - feel_rtt_floor_ms_);
      if (feel_rtt_excess_ms_ >= k_wan_feel_rtt_ms) {
        if (feel_rtt_since_ == steady::time_point {}) {
          feel_rtt_since_ = now;
        }
      } else if (feel_rtt_excess_ms_ < k_wan_feel_rtt_exit_ms) {
        feel_rtt_since_ = {};
      }
    }

    void feel_reset() {
      feel_loss_.clear();
      feel_rtt_.clear();
      feel_loss_pct_ = feel_rtt_excess_ms_ = feel_rtt_floor_ms_ = 0.0;
      feel_block_since_ = feel_rtt_since_ = feel_cap_until_ = feel_next_ = feel_base_at_ = {};
      feel_trial_ = feel_e::none;
      feel_rtt_wait_ = k_wan_feel_rtt_cut;
      feel_base_pct_ = feel_slow_pct_ = 0.0;
      feel_slow_seeded_ = false;
      feel_ref_kbps_ = 0;
      feel_kept_kbps_ = 0;
      hitch_.clear();
      hitch_rate_ = hitch_base_ = 0.0;
      hitch_pre_ = hitch_post_ = feel_kept_hitch_pre_ = -1.0;
      hitch_block_since_ = hitch_base_at_ = {};
      hitch_unrelated_run_ = 0;
      hitch_slow_ = false;
      climb_reset();
    }

    /// §VR-ABR-WAN-CEIL：上界與「探頂結束」作廢（換路、回到區網規則）
    void trouble_reset() {
      wan_trouble_kbps_ = 0;
      wan_trouble_at_ = {};
      wan_trouble_episode_kbps_ = 0;
      wan_trouble_quiet_ = k_wan_trouble_quiet;
      wan_probe_done_ = false;
      wan_low_kbps_ = wan_low_hits_ = 0;  // §VR-ABR-WAN-LOW：換路／回區網，舊的低碼率塞車點不算
      wan_low_at_ = {};
      feel_band_kbps_ = 0;  // §VR-ABR-WAN-CEIL2
      feel_band_post_kbps_ = 0;
      feel_band_at_ = {};
      held_hist_.clear();
      wan_held_kbps_ = 0;
      wan_held_at_ = {};
      // §VR-ABR-WAN-SEED：換路（on_path_upgraded）或回到區網時上一場的容量種子一併作廢；
      // 還沒套用的種子 pending 也要取消，否則下一個 tick 會把舊路徑的起始碼率套到新路徑上。
      if (seed_pending_ && pending_target_.has_value()) {
        pending_target_.reset();
        if (last_reason_ == "wan-seed") {
          last_reason_ = "none";
        }
      }
      if (wan_seeded_) {
        wan_ref_kbps_ = 0;
        wan_cut_at_ = {};
        wan_plateau_ = k_wan_plateau;
      }
      wan_seeded_ = false;
      seed_pending_ = false;
      // 換路後舊路徑量到的容量也不能當成新路徑的上一場紀錄帶走
      wan_capacity_cut_kbps_ = 0;
    }

    /// 出事的種類：outage＝沒有排隊證據的刀或斷訊（只往上記）；capacity＝有排隊證據（直接記成當時的碼率）；
    /// feel＝同一個碼率帶累積兩次體感刀（§VR-ABR-WAN-CEIL2：只往下記、沒有上界時記成當時的碼率）
    enum class trouble_e { outage, capacity, feel };

    /// §VR-ABR-WAN-CEIL：這個碼率出事了（規則見檔頭）。capacity＝有排隊的證據（講的是容量）
    void note_wan_trouble(int at_kbps, bool capacity, steady::time_point now) {
      note_wan_trouble(at_kbps, capacity ? trouble_e::capacity : trouble_e::outage, now);
    }
    void note_wan_trouble(int at_kbps, trouble_e kind, steady::time_point now) {
      wan_probe_done_ = true;
      const bool same_episode = wan_trouble_at_ != steady::time_point {} && now - wan_trouble_at_ <= k_fast_congest_episode;
      if (!same_episode) {
        ++wan_troubles_;
        wan_trouble_episode_kbps_ = at_kbps;
      }
      const int old = wan_trouble_kbps_;
      wan_trouble_at_ = now;
      // §VR-ABR-WAN-LOW：只在容量類（有排隊證據）而且是新的一次事件時記低碼率塞車點。斷訊、隨機丟包不是容量，
      // 記進去會把點一路帶低；同一次事件的後續刀講的是同一件事，不算再塞一次
      if (kind == trouble_e::capacity && !same_episode) {
        const bool near_last = wan_low_kbps_ > 0 && at_kbps >= k_wan_trouble_same_lo * wan_low_kbps_ && at_kbps <= k_wan_trouble_same_hi * wan_low_kbps_;
        wan_low_hits_ = at_kbps >= k_wan_low_kbps ? 0 : near_last ? wan_low_hits_ + 1 : 1;
        wan_low_kbps_ = at_kbps >= k_wan_low_kbps ? 0 : at_kbps;
        wan_low_at_ = now;
      }
      // 同一次出事的後續刀：第一刀已經把碼率降下來了，後續刀看到的是降過的碼率，不是出事的碼率——用這一次出事開始時的碼率
      // （12-06 實測：owd-queue 30.7 → 16.3 Mbps，150 ms 後 frame-drop+delay 把上界改寫成 16.3；另一場第一刀沒有排隊證據、
      // 40 ms 後有排隊證據的那一刀把上界記成降過的 12.6 而不是出事的 14.5）
      const int at = same_episode ? std::max(at_kbps, wan_trouble_episode_kbps_) : at_kbps;
      int next = old;
      if (kind == trouble_e::capacity) {
        next = at;
      } else if (kind == trouble_e::outage) {
        next = std::max(old, at);
      } else {
        next = old > 0 ? std::min(old, at) : at;
      }
      // §VR-ABR-WAN-CEIL2：往下修不低於最近撐住 60 秒以上的碼率（只是不往下修那麼多，不會因此往上抬）
      if (old > 0 && next < old) {
        if (const int held = wan_held_kbps(now); held > next) {
          next = std::min(old, held);
        }
      }
      wan_trouble_kbps_ = next;
      if (same_episode || old <= 0) {
        return;  // 同一次出事的後續刀：安靜期不重複加倍
      }
      if (at_kbps >= k_wan_trouble_same_lo * old && at_kbps <= k_wan_trouble_same_hi * old) {
        wan_trouble_quiet_ = std::min<std::chrono::seconds>(wan_trouble_quiet_ * 2, k_wan_trouble_quiet_max);
      } else if (kind != trouble_e::outage || at_kbps > old) {
        wan_trouble_quiet_ = k_wan_trouble_quiet;  // 換了一個點
      }
    }

    /// §VR-ABR-WAN-CEIL2：體感刀判成有效（降後缺包或次數真的少了）。上一刀有效的體感刀在同一個碼率帶（0.8～1.25 倍）、
    /// 在 k_wan_feel_band_keep 以內，而且中間碼率真的爬回去過（這一刀降前的碼率至少是上一刀降後的 1.05 倍）＝這個碼率帶累積兩次，
    /// 記進上界（只往下記）。連刀（降後的值直接再降一刀，例如開場探頂衝過頭 38.7 → 31.0 → 24.8）不算：
    /// 那是同一次衝過頭往下找，不是「回到同一個碼率帶又不舒服」。12-05 乾淨線路 m1 開場就是這樣三刀，算進去上界會被壓到 24.8
    void note_feel_band(int pre_kbps, int post_kbps, steady::time_point now) {
      if (pre_kbps <= 0) {
        return;
      }
      if (feel_band_kbps_ > 0 && now - feel_band_at_ <= k_wan_feel_band_keep && pre_kbps >= k_wan_trouble_same_lo * feel_band_kbps_ &&
          pre_kbps <= k_wan_trouble_same_hi * feel_band_kbps_ && pre_kbps >= k_wan_feel_band_climb * feel_band_post_kbps_) {
        note_wan_trouble(pre_kbps, trouble_e::feel, now);
        ++wan_feel_troubles_;
      }
      feel_band_kbps_ = pre_kbps;
      feel_band_post_kbps_ = post_kbps;
      feel_band_at_ = now;
    }

    /// §VR-ABR-WAN-CEIL2：最近撐住 k_wan_held_window 以上的碼率（過了 k_wan_held_keep 沒再撐住就是 0）
    int wan_held_kbps(steady::time_point now) const {
      return wan_held_kbps_ > 0 && now - wan_held_at_ <= k_wan_held_keep ? wan_held_kbps_ : 0;
    }

    /// §VR-ABR-WAN-CEIL2：k_wan_held_window 內沒有降碼、沒有出事時，這段時間套用過的最低碼率就是「撐住過」的碼率。
    /// 5 分鐘內留最高的那個
    void update_wan_held(steady::time_point now) {
      if (!remote_) {
        held_hist_.clear();
        return;
      }
      held_hist_.emplace_back(now, applied_kbps_);
      while (!held_hist_.empty() && now - held_hist_.front().first > k_wan_held_window) {
        held_hist_.pop_front();
      }
      const auto quiet_since = std::max({first_tick_, last_cut_time_, wan_trouble_at_});
      if (now - quiet_since < k_wan_held_window) {
        return;
      }
      int lowest = applied_kbps_;
      for (const auto &h : held_hist_) {
        lowest = std::min(lowest, h.second);
      }
      if (lowest >= wan_held_kbps_ || now - wan_held_at_ > k_wan_held_keep) {
        wan_held_kbps_ = lowest;
        wan_held_at_ = now;
      }
    }

    /// §VR-ABR-WAN-CEIL2：上界以上每秒可以加多少。出事後 max(k_wan_trouble_over_quiet, 安靜期兩倍) 內固定最慢、不加倍；
    /// 撐過這段之後才照試探的規則從每秒 0.5% 開始、每個安靜期加倍
    double trouble_over_rate(steady::time_point now) const {
      const double quiet = std::chrono::duration<double>(wan_trouble_quiet_).count();
      const double over_quiet = std::max(std::chrono::duration<double>(k_wan_trouble_over_quiet).count(), 2.0 * quiet);
      const double since = wan_trouble_at_ == steady::time_point {} || now <= wan_trouble_at_ ? 0.0 : std::chrono::duration<double>(now - wan_trouble_at_).count();
      if (since < over_quiet) {
        return k_wan_trouble_over_rate;
      }
      return std::min(k_wan_trouble_probe_max, k_wan_trouble_probe * std::pow(2.0, (since - over_quiet) / quiet));
    }

    /// 上界附近每秒可以試探多少
    double trouble_probe_rate(steady::time_point now) const {
      if (wan_trouble_at_ == steady::time_point {} || now <= wan_trouble_at_) {
        return k_wan_trouble_probe;
      }
      const double quiet = std::chrono::duration<double>(wan_trouble_quiet_).count();
      const double over = (std::chrono::duration<double>(now - wan_trouble_at_).count() - quiet) / quiet;
      return over <= 0.0 ? k_wan_trouble_probe : std::min(k_wan_trouble_probe_max, k_wan_trouble_probe * std::pow(2.0, over));
    }

    /// 撤銷一刀：回到 to_kbps（正在塞車、剛降過就不往上拉，之後由 RAMP 回升）
    std::optional<int> feel_restore(int to_kbps, const char *reason, steady::time_point now) {
      int target = std::min(to_kbps, effective_cap_kbps(now));
      // §VR-ABR-WAN-CEIL：撤銷是把為體感試的那一刀（兩成）還回去。那一刀之後碼率又被別的刀降過（要回去的值超過現在的
      // k_wan_feel_revert_jump 倍）而且這一場出過事：一步最多到上界的七成，其餘由 RAMP 慢慢試探。
      // 12-06 兩場實測：沒有排隊證據的 rate-shortfall 之後撤銷，一步 15.5 → 33.4 Mbps、10.0 → 25.3 Mbps（高過上界本身）
      if (remote_ && wan_trouble_kbps_ > 0 && target > k_wan_feel_revert_jump * applied_kbps_) {
        target = std::min(target, std::max(applied_kbps_, wan_trouble_near_kbps()));
      }
      if (!is_congested(now) && state_ != fast_state_e::cut && now >= hold_until_ && now >= wan_settle_until_ && !pending_target_.has_value() &&
          target > applied_kbps_) {
        applied_kbps_ = target;
        current_target_kbps_ = target;
        last_reason_ = reason;
        return target;
      }
      return std::nullopt;
    }

    /// 為體感試的那一刀降到哪裡。loss＝缺包或次數觸發的：沒有排隊證據時最低只到保底（§VR-ABR-WAN-LOSS）
    int feel_target(bool loss, steady::time_point now) const {
      const int target = std::max({floor_kbps(), k_wan_feel_min_kbps, static_cast<int>(std::lround(applied_kbps_ * k_wan_feel_step))});
      return loss && !wan_queue_evidence(now) ? std::max(target, wan_loss_floor_kbps(now, true)) : target;
    }

    /// 試驗到期的判定與新的一刀。回傳要套用的碼率
    std::optional<int> feel_tick(steady::time_point now) {
      if (!remote_) {
        return std::nullopt;
      }
      if (feel_trial_ != feel_e::none && now >= feel_trial_at_ + (feel_trial_ == feel_e::loss ? k_wan_feel_trial : k_wan_feel_trial_rtt)) {
        const feel_e kind = std::exchange(feel_trial_, feel_e::none);
        feel_next_ = now + k_wan_feel_gap;
        const double post = kind == feel_e::loss ? feel_loss_mean(now, std::chrono::seconds(0), k_wan_feel_trial - k_wan_feel_settle) : feel_rtt_excess_ms_;
        // 缺包是成串的，8～12 秒的平均本來就會上下跳；只認「比降前明顯少」，不認「剛好落到門檻以下」
        // §VR-ABR-WAN-HITCH：比例沒變、但每秒要等補包或救不回的幀少了一成以上，也算有效（少的就是體感）
        hitch_post_ = kind == feel_e::loss ? hitch_mean(now, std::chrono::seconds(0), k_wan_feel_trial - k_wan_feel_settle) : -1.0;
        const bool fewer = kind == feel_e::loss && hitch_pre_ >= k_wan_hitch_min_per_s && hitch_post_ >= 0.0 &&
                           hitch_post_ <= k_wan_hitch_effective * hitch_pre_;
        // §VR-ABR-WAN-CLIMB：只因為次數才試的那一刀只看次數。缺包比例本來就低（0.3% 上下）時，它自己的起伏就常超過一成五
        const bool less = kind == feel_e::loss && !feel_by_hitch_ && post <= k_wan_feel_effective * feel_pre_;
        const bool better = kind == feel_e::loss ? (less || fewer) :
                                                   (post <= k_wan_feel_effective_rtt * feel_pre_ || post < k_wan_feel_rtt_exit_ms);
        feel_post_ = post;
        if (kind == feel_e::loss) {
          feel_slow_pct_ = std::max(0.0, post);  // 慢速平均從降後的量重新起算
        }
        // 線上流量沒有真的少（FEC 剛好升高、畫面變複雜）＝沒試到；沒有樣本（回報斷了）也一樣。不判無效，留在降後的值
        const bool tried = feel_pre_send_kbps_ <= 0 || last_rates_time_ == steady::time_point {} || now - last_rates_time_ > k_fast_rates_fresh_window ||
                           send_kbps_ <= 0.9 * feel_pre_send_kbps_;
        if (!tried || post < 0.0 || better) {
          feel_event_ = tried && post >= 0.0 ? 1 : 0;
          feel_ref_kbps_ = feel_pre_kbps_;  // 這個碼率的體感不好：之後接近它就慢慢加
          feel_ref_until_ = now + k_wan_feel_ref_keep;
          if (kind == feel_e::rtt) {
            feel_rtt_wait_ = k_wan_feel_rtt_cut;
          } else if (feel_event_ > 0) {
            // 記下這次「有效」的判定：之後在降後的碼率又量到跟降前一樣多，代表判錯了（見下面 overturned）
            feel_kept_kbps_ = feel_cap_kbps_;
            feel_kept_from_kbps_ = feel_pre_kbps_;
            feel_kept_pre_ = feel_pre_;
            feel_kept_until_ = now + k_wan_feel_ref_keep;
            // 靠次數判成有效的：之後看「次數有沒有回到降前」，不看比例（比例本來就不會變）
            feel_kept_hitch_pre_ = fewer && !less ? hitch_pre_ : -1.0;
            if (fewer) {
              hitch_base_ = 0.0;  // 次數跟著碼率少了＝跟碼率有關：之前記成線路本來就有的作廢
              hitch_unrelated_run_ = 0;
            }
          }
          if (feel_event_ > 0) {
            note_feel_band(feel_pre_kbps_, feel_cap_kbps_, now);  // §VR-ABR-WAN-CEIL2：同一個碼率帶第二次有效的體感刀記進上界
            // §VR-ABR-WAN-CLIMB：降了有用＝往上試出來的結論不算數，也不要再把碼率帶回去
            climb_own_ = 0.0;
            climb_ok_kbps_ = 0;
          }
        } else {
          ++feel_reverts_;
          feel_event_ = -1;
          feel_cap_until_ = {};
          feel_ref_kbps_ = 0;
          if (kind == feel_e::loss) {
            feel_base_pct_ = std::max(feel_base_pct_, post);  // 降了兩成還是這麼多＝這條線路本來就有的
            feel_block_since_ = {};
            // §VR-ABR-WAN-HITCH：次數也沒有少。連續兩次試驗都這樣才記成線路本來就有的（一次的量只有二三十次，會判錯）
            if (hitch_pre_ >= 0.0 && hitch_post_ >= k_wan_hitch_unrelated * hitch_pre_ && ++hitch_unrelated_run_ >= k_wan_hitch_unrelated_trials) {
              hitch_base_ = std::max(hitch_base_, hitch_post_);
              hitch_block_since_ = {};
            }
          } else {
            feel_rtt_floor_ms_ += post;  // 降了沒有少＝換了較遠的路：現在的值就是新的最低值
            feel_rtt_excess_ms_ = 0.0;
            feel_rtt_since_ = {};
            feel_rtt_wait_ = std::min<std::chrono::seconds>(feel_rtt_wait_ * 2, k_wan_feel_rtt_cut_max);
          }
          feel_kept_kbps_ = 0;
          return feel_restore(feel_pre_kbps_, kind == feel_e::loss ? "loss-feel-revert" : "rtt-feel-revert", now);
        }
        return std::nullopt;
      }
      if (feel_trial_ != feel_e::none || now < feel_next_ || pending_target_.has_value() || state_ == fast_state_e::cut || now < hold_until_ ||
          now < wan_settle_until_ || net_switch_active(now)) {
        return std::nullopt;
      }
      if (applied_kbps_ <= k_wan_feel_min_kbps) {
        feel_learn_at_floor(now);  // §VR-ABR-WAN-LOSS
        return std::nullopt;
      }
      feel_e why = feel_e::none;
      bool by_hitch = false;
      double pre = 0.0;
      int lowest = applied_kbps_;  // 最近 8 秒套用過的最低碼率（含視窗起點當下生效的那一筆）
      for (auto it = applied_hist_.rbegin(); it != applied_hist_.rend(); ++it) {
        lowest = std::min(lowest, it->second);
        if (now - it->first >= k_wan_feel_window) {
          break;
        }
      }
      if (feel_loss_full(now) && lowest >= k_wan_feel_steady * applied_kbps_) {
        const auto half = std::chrono::duration_cast<std::chrono::milliseconds>(k_wan_feel_window) / 2;
        const double hold = feel_base_pct_ + k_wan_feel_hold_pct;
        const double newer = feel_loss_mean(now, std::chrono::seconds(0), half);
        const bool sustained = feel_loss_pct_ >= feel_base_pct_ + k_wan_feel_cut_pct && newer >= hold &&
                               feel_loss_mean(now, half, k_wan_feel_window + std::chrono::seconds(1)) >= hold;
        const bool stuck = feel_block_since_ != steady::time_point {} && feel_loss_pct_ >= hold &&
                           now - feel_block_since_ >= (feel_block_related_ ? k_wan_feel_stuck_related : k_wan_feel_stuck);
        // §VR-ABR-WAN-HITCH：次數偏高擋著回升這麼久也沒緩和，同樣試一刀（判定看比例與次數）
        // §VR-ABR-WAN-CLIMB：次數看起來跟碼率無關、或接下來會往上試的時候不往下試。擋之前碼率剛加過也只等 20 秒（原本 90 秒）：
        // 要往哪邊由 hitch_lean 決定，停在同一個碼率多等看不出更多，只是多頓
        const bool stuck_hitch = hitch_block_since_ != steady::time_point {} && hitch_rate_ >= hitch_base_ + k_wan_hitch_hold_per_s &&
                                 now - hitch_block_since_ >= k_wan_feel_stuck && !climb_instead(now);
        if (sustained || stuck || stuck_hitch) {
          why = feel_e::loss;
          by_hitch = !sustained && !stuck;
          pre = std::max(feel_slow_pct_, feel_loss_pct_);
        }
      }
      if (why == feel_e::none && feel_rtt_queue(now) && now - feel_rtt_since_ >= feel_rtt_wait_) {
        why = feel_e::rtt;
        pre = feel_rtt_excess_ms_;
      }
      // 上一刀判成有效，現在卻在降後的碼率又量到跟降前一樣多的缺包＝那次判定是錯的（缺包成串時，「偏高才觸發」挑到的降前值
      // 本來就偏高，降後回到平均就會看起來變少）。不再往下降：把這個量記成線路本來就有的、撤銷上一刀。
      // 沒有這一條，週期性短斷訊的線路會一刀接一刀降到 8 Mbps（模擬 x4：四刀都判成有效）。
      // 丟包真的跟碼率有關的線路降後的量會比降前少（門檻同判定有效的 85%），不會走到這裡
      const bool kept_by_hitch = feel_kept_hitch_pre_ >= 0.0 && hitch_rate_ < k_wan_hitch_unrelated * feel_kept_hitch_pre_;
      if (why == feel_e::loss && feel_kept_kbps_ > 0 && now < feel_kept_until_ && applied_kbps_ <= k_wan_feel_overturn_near * feel_kept_kbps_ &&
          pre >= k_wan_feel_overturn * feel_kept_pre_ && !kept_by_hitch) {
        ++feel_reverts_;
        feel_event_ = -1;
        feel_post_ = pre;
        feel_pre_ = feel_kept_pre_;
        feel_base_pct_ = std::max(feel_base_pct_, std::min(pre, feel_kept_pre_));
        feel_block_since_ = {};
        if (feel_kept_hitch_pre_ >= 0.0 && ++hitch_unrelated_run_ >= k_wan_hitch_unrelated_trials) {
          hitch_base_ = std::max(hitch_base_, hitch_rate_);  // 次數也回到降前了（同樣要連續兩次）
          hitch_block_since_ = {};
        }
        feel_cap_until_ = {};
        feel_ref_kbps_ = 0;
        feel_kept_kbps_ = 0;
        feel_band_kbps_ = 0;  // §VR-ABR-WAN-CEIL2：那一刀的「有效」判錯了，不拿來湊第二次
        feel_next_ = now + k_wan_feel_gap;
        return feel_restore(feel_kept_from_kbps_, "loss-feel-revert", now);
      }
      const int target = feel_target(why == feel_e::loss, now);
      // §VR-ABR-WAN-LOSS：缺包偏高但沒有在排隊，最低只到保底。已經貼著保底（降不到一成）就不試這一刀：
      // 降那一點點量不出差別，還會把上限壓在保底 60 秒
      if (why == feel_e::loss && !wan_queue_evidence(now) && target > k_wan_loss_feel_step_min * applied_kbps_) {
        feel_learn_at_floor(now);
        return std::nullopt;
      }
      if (why == feel_e::none || target >= applied_kbps_) {
        return std::nullopt;
      }
      feel_trial_ = why;
      feel_trial_at_ = now;
      feel_by_hitch_ = by_hitch;
      feel_pre_ = pre;
      feel_pre_kbps_ = applied_kbps_;
      feel_pre_send_kbps_ = last_rates_time_ != steady::time_point {} && now - last_rates_time_ <= k_fast_rates_fresh_window ? send_kbps_ : 0;
      feel_cap_kbps_ = target;
      feel_cap_until_ = now + k_wan_feel_cap;
      feel_block_since_ = {};  // 降後重新看：還偏高會再擋
      hitch_pre_ = why == feel_e::loss && hitch_full(now) ? hitch_rate_ : -1.0;  // §VR-ABR-WAN-HITCH
      hitch_post_ = -1.0;
      hitch_block_since_ = {};
      ++feel_cuts_;
      climb_on_cut(false, target, now);  // §VR-ABR-WAN-CLIMB：試的途中缺包或往返時間變差＝這一步失敗
      wan_probe_done_ = true;  // §VR-ABR-WAN-CEIL：為了體感降過＝開場的探頂結束，之後超過確認過的碼率只能慢慢加
      last_cut_time_ = now;    // §ABR-RESTORE-STABLE：降碼前的值不算穩定值
      trim_origin_kbps_ = 0;
      applied_kbps_ = target;
      current_target_kbps_ = target;
      last_reason_ = why == feel_e::loss ? "loss-feel" : "rtt-feel";
      return target;
    }

    // ---- §VR-ABR-WAN-CLIMB ----
    static constexpr double climb_s(std::chrono::seconds d) { return static_cast<double>(d.count()); }

    /// 記的次數還算不算數。現在量到的明顯比它多（三成五以上、而且超過起伏）也不算：線路變了，要重新試
    bool climb_known(steady::time_point now) const {
      if (climb_own_ <= 0.0 || now - climb_own_at_ > k_wan_climb_own_keep) {
        return false;
      }
      const double expect = climb_own_ * climb_s(k_wan_feel_window);
      return climb_to_kbps_ > 0 || hitch_rate_ * climb_s(k_wan_feel_window) <= expect + std::max((k_wan_climb_jump - 1.0) * expect, 3.0 * std::sqrt(expect));
    }

    /// 最近 k_wan_climb_ref 的次數與當時的碼率（換碼率後 2 秒的不算）。往下試、往上試、塞車降碼前後的都一起看
    hitch_evidence_t hitch_history() const {
      hitch_evidence_t ev;
      for (const auto &h : hitch_) {
        if (h.settled) {
          ev.add(h.frames, h.ms / 1000.0, static_cast<double>(h.kbps) / std::max(1, hitch_.back().kbps));
        }
      }
      return ev;
    }

    /// 次數看起來跟碼率有關（+1：往下試）、無關（−1：往上試），或看不出來（0：例如一直停在同一個碼率）
    int hitch_lean(steady::time_point now) const {
      if (climb_known(now)) {
        return -1;
      }
      const double s = hitch_history().score();
      return s > k_wan_climb_lean ? 1 : s < -k_wan_climb_lean ? -1 : 0;
    }

    /// 次數擋著一般回升：原本的規則在擋，或是次數多的線路撞到容量之後（照一般回升每半分鐘會再撞一次，改由往上試、間隔加倍）
    bool climb_holds(steady::time_point now) const {
      return hitch_blocks(now) || (remote_ && climb_full_kbps_ > 0 && hitch_rate_ >= k_wan_hitch_hold_per_s);
    }

    /// 其他規則在這個碼率允許的回升速度（每秒的比例）：到了上界（§VR-ABR-WAN-CEIL）的七成照 slow-ceil、上界以上照 slow-over；
    /// 為了缺包比例或往返時間降過的碼率附近照 slow-feel（靠次數判的那一種不管，要重新判的就是它）。都不在裡面回 1
    double climb_speed(steady::time_point now) const {
      double speed = 1.0;
      if (wan_trouble_kbps_ > 0 && applied_kbps_ >= wan_trouble_near_kbps()) {
        speed = trouble_probe_rate(now);
        if (wan_trouble_kbps_ >= k_wan_low_kbps && applied_kbps_ >= wan_trouble_kbps_) {
          speed = std::min(speed, trouble_over_rate(now));
        }
      }
      if (feel_ref_kbps_ > 0 && now < feel_ref_until_ && feel_kept_hitch_pre_ < 0.0 && applied_kbps_ >= 0.95 * k_wan_feel_step * feel_ref_kbps_) {
        speed = std::min(speed, k_wan_slow_rate);
      }
      return speed;
    }

    /// 下一步加到多少（kbps；不比現在高＝沒有地方可以加）。一步不跨過上界的七成與上界本身（同 ramp-clean），到了之後步幅是
    /// 那裡的速度走一步（10 秒）的量。減半的步幅只在快到上次送不動的碼率時用
    int climb_next_kbps(steady::time_point now) const {
      const bool near_full = climb_full_kbps_ > 0 && k_wan_climb_step * applied_kbps_ >= k_wan_climb_near_fail * climb_full_kbps_;
      const double ratio = std::clamp(1.0 + climb_speed(now) * climb_s(k_wan_climb_settle + k_wan_climb_obs), k_wan_climb_step_min,
                                      near_full ? climb_ratio_ : k_wan_climb_step);
      int to = std::min(effective_cap_kbps(now), static_cast<int>(std::lround(applied_kbps_ * ratio)));
      if (wan_trouble_kbps_ > 0) {
        const int soft = wan_trouble_near_kbps();
        to = applied_kbps_ < soft ? std::min(to, soft) : to;
        to = wan_trouble_kbps_ >= k_wan_low_kbps && applied_kbps_ < wan_trouble_kbps_ ? std::min(to, wan_trouble_kbps_) : to;
      }
      return to;
    }

    /// 允許的速度慢到一步要走更久時（上界以上每秒 0.1%，最小的一步 5% 要 50 秒），離上一步夠久了沒有
    bool climb_spaced(int to_kbps, steady::time_point now) const {
      return climb_at_ == steady::time_point {} ||
             std::chrono::duration<double>(now - climb_at_).count() * climb_speed(now) * applied_kbps_ >= to_kbps - applied_kbps_;
    }

    /// 除了「等多久」以外，往上試的條件都成立：次數是唯一擋著回升的原因、最近沒有救不回的幀、沒有在排隊、還有地方可以加
    bool climb_possible(steady::time_point now) const {
      return climb_holds(now) && !wan_lost_recently(now) && !wan_queue_evidence(now) && std::strcmp(block_reason(now, false), "none") == 0 &&
             climb_next_kbps(now) > applied_kbps_;
    }
    bool wan_lost_recently(steady::time_point now) const { return wan_lost_at_ != steady::time_point {} && now - wan_lost_at_ < k_wan_climb_wait; }

    /// 不做「次數擋太久就降一刀試」：正在往上試、次數看起來跟碼率無關，或看不出來但接下來會往上試（擋之前碼率剛加過的話
    /// 多半就是加碼造成的，還是先往下試）
    bool climb_instead(steady::time_point now) const {
      if (climb_to_kbps_ > 0) {
        return true;
      }
      const int lean = hitch_lean(now);
      return lean < 0 || (lean == 0 && !hitch_block_related_ && climb_possible(now));
    }

    /// 次數像是碼率造成的、而且降得下去：照原本的規則往下試，不往上試。貼著保底降不下去時（以前就一直停在這裡）、或原本的規則
    /// 已經放行而不會再往下試時，不管像不像都往上試
    bool climb_goes_down(steady::time_point now) const {
      return hitch_blocks(now) && applied_kbps_ > k_wan_feel_min_kbps && feel_target(true, now) <= k_wan_loss_feel_step_min * applied_kbps_ &&
             !climb_instead(now);
    }

    std::optional<int> climb_tick(steady::time_point now) {
      if (!remote_) {
        return std::nullopt;
      }
      return climb_to_kbps_ > 0 ? climb_judge(now) : climb_start(now);
    }

    std::optional<int> climb_start(steady::time_point now) {
      if (std::strcmp(ramp_block_reason(now), "hitch") != 0 || feel_trial_ != feel_e::none || pending_target_.has_value() ||
          state_ == fast_state_e::cut || now < hold_until_ || now < wan_settle_until_ || net_switch_active(now) ||
          now - std::max(hitch_block_since_, climb_rest_since_) < k_wan_climb_wait || !climb_possible(now)) {
        return std::nullopt;
      }
      const int to = climb_next_kbps(now);
      if (climb_goes_down(now) || climb_must_wait(to, now) || !climb_spaced(to, now)) {
        return std::nullopt;
      }
      // 這 10 秒內碼率才加過（撤銷一刀還回兩成、斷訊後拉回）：接著再試就是十秒內加將近一半
      if (std::any_of(applied_hist_.begin(), applied_hist_.end(), [&](const auto &h) { return h.second < k_wan_feel_steady * applied_kbps_; })) {
        return std::nullopt;
      }
      const auto history = hitch_history();
      if (history.secs() < climb_s(k_wan_climb_obs) || now - hitch_.back().at > std::chrono::seconds(2)) {
        return std::nullopt;
      }
      climb_ev_ = history;
      climb_ref_ = history.per_s();
      climb_ref_repair_pct_ = repair_mean_pct_;
      climb_from_kbps_ = applied_kbps_;
      return climb_step(to, now);
    }

    std::optional<int> climb_step(int to_kbps, steady::time_point now) {
      climb_prev_kbps_ = applied_kbps_;
      climb_to_kbps_ = to_kbps;
      climb_at_ = now;
      climb_frames_ = climb_lost_ = 0;
      climb_secs_ = 0.0;
      applied_kbps_ = to_kbps;
      current_target_kbps_ = to_kbps;
      last_reason_ = "hitch-try";
      return to_kbps;
    }

    /// 到上次失敗的碼率附近要等加長的間隔；離它還遠（容量掉很多之後恢復、或換了一個點）不必等
    bool climb_must_wait(int to_kbps, steady::time_point now) const {
      return climb_fail_kbps_ > 0 && to_kbps >= k_wan_climb_near_fail * climb_fail_kbps_ && now - climb_fail_at_ < climb_wait_;
    }

    /// 進行中的那一步：還看不出來就繼續看，通過就接著下一步，失敗就退回
    std::optional<int> climb_judge(steady::time_point now) {
      if (applied_kbps_ != climb_to_kbps_) {  // 上限或別的規則改了碼率：這一步沒有量完，不算通過也不算失敗
        climb_to_kbps_ = 0;
        climb_rest_since_ = now;
        return std::nullopt;
      }
      if (climb_lost_ >= k_wan_climb_lost_max) {
        return climb_back("lost", now);
      }
      if (climb_secs_ < climb_s(k_wan_climb_obs)) {
        // 一直沒有次數的回報：不可以停在沒驗過的碼率
        return now - climb_at_ > k_wan_climb_settle + k_wan_climb_obs_max ? climb_back("no-data", now) : std::nullopt;
      }
      if (wan_queue_evidence(now)) {
        // 單向延遲偏高但還不到塞車那一刀（18 ms）：外地線路自己也會晃，過一下會消的不算
        return climb_secs_ >= climb_s(k_wan_climb_obs_max) ? climb_back("queue", now) : std::nullopt;
      }
      const double expect = climb_ref_ * climb_secs_;
      // 次數突然多很多，或補包量比試之前多出「再往上多出來」的那個量（同 on_repair_load 停止回升的門檻）
      const bool jump = (climb_frames_ >= k_wan_climb_jump * expect && climb_frames_ > expect + k_wan_climb_jump_sigma * std::sqrt(expect)) ||
                        repair_mean_pct_ >= climb_ref_repair_pct_ + k_fast_repair_tight_pct;
      const bool known = climb_known(now);
      const bool fine_step = climb_to_kbps_ < k_wan_climb_step_small * climb_prev_kbps_;
      const double score = climb_ev_.score();
      if (!jump && !known && !fine_step && score > 0.0 && score < k_wan_climb_related && climb_secs_ < climb_s(k_wan_climb_obs_max)) {
        return std::nullopt;  // 還分不出來，繼續看
      }
      if (jump || score > (known ? k_wan_climb_sure : fine_step ? k_wan_climb_related : 0.0)) {
        return climb_back("more", now);
      }
      ++climb_passes_;
      climb_ok_kbps_ = climb_to_kbps_;
      hitch_block_related_ = false;  // 加了也沒有變多：「擋之前碼率剛加過，多半是加碼造成的」這個猜測不再算數
      if (known || score <= -k_wan_climb_sure) {
        climb_own_ = climb_ev_.per_s();
        climb_own_at_ = now;
      }
      if (climb_ok_kbps_ >= std::max(climb_fail_kbps_, climb_full_kbps_)) {
        climb_forget_failure();  // 過了上次失敗的點：線路變好了（次數判失敗的點過了、送不動的點還沒到，步幅先不恢復）
      }
      climb_note_event("passed", true, now);
      climb_to_kbps_ = 0;
      climb_rest_since_ = now;
      const int next = climb_next_kbps(now);
      if (next > applied_kbps_ && !climb_must_wait(next, now) && climb_spaced(next, now) && !net_switch_active(now) &&
          std::strcmp(block_reason(now, false), "none") == 0) {
        return climb_step(next, now);
      }
      return std::nullopt;
    }

    /// 這一步失敗：退回上一階。次數從起點就比較像跟碼率成正比（還沒確認過無關）時退回起點
    std::optional<int> climb_back(const char *why, steady::time_point now) {
      int back = climb_prev_kbps_;
      const bool more = std::strcmp(why, "more") == 0;
      const bool full = std::strcmp(why, "queue") == 0 || std::strcmp(why, "lost") == 0;
      if (more && !climb_known(now)) {
        back = climb_from_kbps_;
        hitch_base_ = 0.0;  // 跟碼率有關：之前往下試判成無關的也不算數（同 fewer 那一段）
        hitch_unrelated_run_ = 0;
      }
      climb_note_failure(climb_to_kbps_, full, std::strcmp(why, "lost") == 0, now);
      climb_note_event(why, false, now);
      if (more) {
        climb_own_ = 0.0;
      } else if (climb_own_ > 0.0) {
        climb_own_at_ = now;  // 失敗的原因不是次數：記的次數照算
      }
      climb_ok_kbps_ = back;
      climb_to_kbps_ = 0;
      climb_rest_since_ = now;
      feel_next_ = std::max<steady::time_point>(feel_next_, now + k_wan_climb_settle + k_wan_feel_window);  // 接著要往下試的話，降前的量要是這個碼率的
      applied_kbps_ = std::min(back, effective_cap_kbps(now));
      current_target_kbps_ = applied_kbps_;
      last_reason_ = "hitch-try-back";
      return applied_kbps_;
    }

    /// 記下失敗的碼率，下次隔更久。full＝送不動（排隊或救不回）：步幅也減半，下次超過容量的量就少一半。lost＝掉了幀
    void climb_note_failure(int at_kbps, bool full, bool lost, steady::time_point now) {
      if (climb_fail_kbps_ > 0 && (at_kbps < k_wan_trouble_same_lo * climb_fail_kbps_ || at_kbps > k_wan_trouble_same_hi * climb_fail_kbps_)) {
        climb_forget_failure();  // 換了一個點：重新起算
      }
      climb_fail_kbps_ = at_kbps;
      climb_fail_at_ = now;
      climb_wait_ = std::max(climb_wait_, std::min<std::chrono::seconds>(climb_wait_ * 2, lost ? k_wan_climb_wait_max_lost : k_wan_climb_wait_max));
      if (full) {
        climb_full_kbps_ = at_kbps;
        climb_ratio_ = std::max(k_wan_climb_step_min, 1.0 + (climb_ratio_ - 1.0) / 2.0);
      }
      ++climb_fails_;
    }
    void climb_forget_failure() {
      climb_fail_kbps_ = 0;
      climb_fail_at_ = {};
      climb_wait_ = k_wan_climb_wait;
      climb_full_kbps_ = 0;
      climb_ratio_ = k_wan_climb_step;
    }

    /// passed 由呼叫端直接帶：不用 strcmp 比字面字串（inline 之後 g++ -O2 會報 -Wstring-compare）
    void climb_note_event(const char *result, bool passed, steady::time_point now) {
      climb_event_ = climb_event_t {result, climb_prev_kbps_, climb_to_kbps_, climb_ref_, climb_secs_ > 0.0 ? climb_frames_ / climb_secs_ : -1.0,
                                    climb_ev_.score(), climb_known(now), passed ? 0 : climb_wait_s()};
    }

    /// 外地規則下降了一刀。capacity＝有排隊的證據（講的是容量）
    void climb_on_cut(bool capacity, int target_kbps, steady::time_point now) {
      const bool trying = climb_to_kbps_ > 0;
      if (trying) {
        const bool lost = !capacity && climb_lost_ > 0;  // 超過容量就一次掉一串、沒有先排隊的線路（12-06 的幾場）
        climb_note_failure(climb_to_kbps_, capacity || lost, lost, now);
        climb_note_event(capacity ? "queue" : lost ? "lost" : "cut", false, now);
        climb_ok_kbps_ = climb_prev_kbps_;
        climb_to_kbps_ = 0;
        climb_rest_since_ = now;
        if (climb_own_ > 0.0) {
          climb_own_at_ = now;
        }
        return;
      }
      if (!capacity) {
        return;
      }
      // 沒有在試的時候撞到容量（容量掉了，或原本的規則放行之後加上去的）：同樣算失敗，之後由往上試接手。同一次塞車的後續刀不重複算；
      // 固定保底以下不管（那裡次數本來就不擋回升，照原本的規則找容量）
      if (hitch_rate_ >= k_wan_hitch_hold_per_s && applied_kbps_ > k_wan_loss_floor_kbps &&
          (climb_fail_at_ == steady::time_point {} || now - climb_fail_at_ > k_fast_congest_episode)) {
        climb_note_failure(applied_kbps_, true, false, now);
      }
      climb_ok_kbps_ = climb_ok_kbps_ > 0 ? std::min(climb_ok_kbps_, target_kbps) : 0;  // 試過的碼率現在送不動
      climb_rest_since_ = now;
    }

    /// 有幀救不回來（outage＝一次三張以上）
    void note_unrecovered(bool outage, steady::time_point now) {
      if (!remote_) {
        return;
      }
      if (climb_to_kbps_ > 0 && (outage || now - wan_lost_at_ >= k_wan_climb_lost_gap)) {
        climb_lost_ += outage ? k_wan_climb_lost_max : 1;
      }
      wan_lost_at_ = now;
    }

    /// 次數不能和之前的比了（幀率或網路變了）：進行中的那一步不算，參考值重新量
    void climb_forget_counts() {
      for (auto &h : hitch_) {
        h.settled = false;  // 次數本身照舊算進原本的規則，只是不拿來比
      }
      hitch_level_kbps_ = 0;
      climb_to_kbps_ = 0;
      climb_own_ = 0.0;
    }

    void climb_reset() {
      climb_forget_counts();
      climb_forget_failure();
      climb_ok_kbps_ = 0;
      climb_rest_since_ = climb_at_ = wan_lost_at_ = {};
      climb_event_.reset();
    }

    /// §VR-ABR-WAN-LOSS：已經在保底（不能再降一刀試），缺包偏高擋著回升這麼久也沒緩和＝這條線路在這個碼率就有這麼多。
    /// 記成線路本來就有的、放行回升：真的跟碼率有關，爬上去之後會再多出來，那時再照原本的規則降一刀試
    void feel_learn_at_floor(steady::time_point now) {
      if (feel_block_since_ == steady::time_point {} || now - feel_block_since_ < k_wan_feel_stuck || !feel_loss_full(now) || wan_queue_evidence(now)) {
        return;
      }
      feel_base_pct_ = std::max({feel_base_pct_, feel_slow_pct_, feel_loss_pct_});
      feel_block_since_ = {};
      ++wan_floor_learns_;
    }

    /// §VR-ABR-WAN-LOSS：確認過送得動的碼率。10 秒沒有降碼（stable_kbps_ 剛更新）、沒有排隊證據、收到的不比送出少一成
    void update_wan_proven(steady::time_point now) {
      if (!remote_ || stable_kbps_ <= 0 || now - std::max(first_tick_, last_cut_time_) < k_fast_stable_window ||
          last_rates_time_ == steady::time_point {} || now - last_rates_time_ > k_fast_rates_fresh_window || send_kbps_ <= 0 ||
          recv_kbps_ < k_wan_loss_proven_recv * send_kbps_ || wan_queue_evidence(now)) {
        return;
      }
      if (stable_kbps_ >= wan_proven_kbps_ || now - wan_proven_at_ > k_wan_loss_proven_keep) {
        wan_proven_kbps_ = stable_kbps_;
        wan_proven_at_ = now;
      } else if (stable_kbps_ >= 0.9 * wan_proven_kbps_) {
        wan_proven_at_ = now;
      }
    }

    /// §VR-ABR-LAN-LOSS：區網規則下確認過送得動的碼率。10 秒沒有降碼（stable_kbps_ 剛更新）、延遲趨勢沒有過載、
    /// 收到的不比送出少一成。做法同 update_wan_proven，只是「排隊的證據」換成區網規則用的延遲趨勢
    void update_lan_proven(steady::time_point now) {
      // §VR-ABR-UNDERUSE-1214：送出量不到套用碼率七成（或沒有新鮮的收送速率）的最後時刻。快爬用的確認值要整個 10 秒都送得夠多，
      // 只看當下一筆的話，載入畫面一結束、第一筆滿載的速率就會把整段 10 秒算成確認過
      if (last_rates_time_ == steady::time_point {} || now - last_rates_time_ > k_fast_rates_fresh_window ||
          send_kbps_ < k_lan_proven_ramp_load * applied_kbps_) {
        lan_load_low_at_ = now;
      }
      if (remote_ || stable_kbps_ <= 0 || now - std::max(first_tick_, last_cut_time_) < k_fast_stable_window ||
          last_rates_time_ == steady::time_point {} || now - last_rates_time_ > k_fast_rates_fresh_window || send_kbps_ <= 0 ||
          recv_kbps_ < k_lan_loss_proven_recv * send_kbps_ || is_congested(now)) {
        return;
      }
      if (stable_kbps_ >= lan_proven_kbps_ || now - lan_proven_at_ > k_lan_loss_proven_keep) {
        lan_proven_kbps_ = stable_kbps_;
        lan_proven_at_ = now;
      } else if (stable_kbps_ >= 0.9 * lan_proven_kbps_) {
        lan_proven_at_ = now;
      }
      // §VR-ABR-UNDERUSE-1214：快爬用的確認值另外要求「真的送到那麼多」（10 秒內每一筆送出 ≥ 套用碼率的七成；送出含 FEC，實際負載約是
      // 目標的 1.2～1.4 倍）。載入畫面、靜態畫面只送 1～2 Mbps 也會滿足上面的條件（b3 開場 send=1616 就確認成 70.6 Mbps），
      // 那拿來當丟包刀的半值保底代價小，拿來當每秒 8% 的回升目標就不行
      if (now - std::max(first_tick_, lan_load_low_at_) < k_fast_stable_window) {
        return;
      }
      if (stable_kbps_ >= lan_ramp_proven_kbps_ || now - lan_ramp_proven_at_ > k_lan_loss_proven_keep) {
        lan_ramp_proven_kbps_ = stable_kbps_;
        lan_ramp_proven_at_ = now;
      } else if (stable_kbps_ >= 0.9 * lan_ramp_proven_kbps_) {
        lan_ramp_proven_at_ = now;
      }
    }

    /// §VR-ABR-WAN：單向延遲的基準（往上只慢慢放寬）與最近一小段的樣本
    void note_remote_owd(double owd_ms, steady::time_point now) {
      if (wan_owd_.empty() && wan_owd_floor_ms_ <= 0.0) {
        wan_owd_floor_ms_ = owd_ms;
      } else if (!wan_owd_.empty() && now > wan_owd_.back().first) {
        wan_owd_floor_ms_ += k_wan_floor_leak_ms_per_s * std::min(5.0, std::chrono::duration<double>(now - wan_owd_.back().first).count());
      }
      wan_owd_floor_ms_ = std::min(wan_owd_floor_ms_, owd_ms);
      wan_owd_.emplace_back(now, owd_ms);
      while (now - wan_owd_.front().first > k_wan_queue_window) {
        wan_owd_.pop_front();
      }
    }

    /// §VR-ABR-WAN：外地線路每秒回升的比例。還沒塞過：快速探頂；塞車點以下：很快回去；塞車點附近：停一段時間再越探越快
    double remote_ramp_rate(steady::time_point now) const {
      return remote_ramp(now, nullptr);
    }
    /// why（可為空）：回升被哪一條放慢（給 log；沒有就不動它）
    double remote_ramp(steady::time_point now, const char **why) const {
      const auto limited = [&](double r, const char *reason) {
        if (why) {
          *why = reason;
        }
        return r;
      };
      // §VR-ABR-WAN-CEIL2：到了上界本身、還沒撐過較長的安靜期：比下面每一條（最慢每秒 0.5%）都慢，先看這一條。
      // 撐過之後（每秒 0.5% 起）照下面的規則，到上界那一段再夾一次
      if (wan_probe_done_ && wan_trouble_kbps_ >= k_wan_low_kbps && applied_kbps_ >= wan_trouble_kbps_) {
        if (const double over = trouble_over_rate(now); over < k_wan_slow_rate) {
          return limited(over, "slow-over");
        }
      }
      // §VR-ABR-WAN-FEEL：為了體感降過。降後的值以上慢慢加，缺包與往返時間的統計才跟得上
      if (feel_ref_kbps_ > 0 && now < feel_ref_until_ && applied_kbps_ >= 0.95 * k_wan_feel_step * feel_ref_kbps_ &&
          !wan_below_loss_floor(now)) {  // §VR-ABR-WAN-LOSS
        return limited(k_wan_slow_rate, "slow-feel");
      }
      // §VR-ABR-WAN-HITCH：要等補包或救不回的幀已經到門檻的一半。每秒兩成的回升 8 秒的統計跟不上（解除之後幾秒就加過頭）
      // §VR-ABR-WAN-CEIL：門檻依幀率換算、有遲滯；記成線路本來就有的也一樣放慢（那個量只從擋回升的門檻裡扣）
      // 15 Mbps 以下只有到沒換算的門檻（每秒 1.25 次，2.0.436 的規則）才放慢：換算後的門檻是擋「回升衝過頭」用的，
      // 那裡畫質差、容量回來要早點發現，而低幀率的線路每秒 0.6～1.9 次是常態、與碼率無關（12-06 真頭盔 72 張：
      // 開場一刀降到 8.3 Mbps 之後以每秒 0.5% 爬，五分鐘沒回到 20 Mbps、QP 26～28；十分鐘前同一條線路是 22 Mbps）
      if (hitch_slow_ && (applied_kbps_ >= k_wan_low_kbps || hitch_rate_ >= k_wan_hitch_slow_per_s) &&
          !(wan_below_loss_floor(now) && applied_kbps_ < wan_loss_floor_kbps(now, true))) {
        return limited(k_wan_slow_rate, "slow-hitch");
      }
      double rate = 0.25;
      if (wan_ref_kbps_ > 0) {
        if (applied_kbps_ < 0.85 * wan_ref_kbps_) {
          rate = 0.20;
        } else {
          const double over = std::chrono::duration<double>(now - wan_cut_at_ - wan_plateau_).count();
          rate = over <= 0.0 ? 0.005 : std::min(0.12, 0.03 * std::pow(1.2, over));
        }
      }
      // §VR-ABR-WAN-LOW：低碼率的同一個點塞過兩次以上，碼率回到點的九成～1.05 倍就慢慢試：
      // 塞車後 30 秒內每秒最多 0.1%，之後最多 0.4%。原本每秒兩成或越探越快都會在幾秒內又衝回去撞同一個點
      if (const int from = low_ceil_from_kbps(); from > 0 && applied_kbps_ >= from && applied_kbps_ < k_wan_low_far * wan_low_kbps_) {
        const double slow = now - wan_low_at_ < k_wan_low_hold ? k_wan_low_hold_rate : k_wan_low_probe;
        if (rate > slow) {
          rate = limited(slow, "slow-low");
        }
      }
      // §VR-ABR-WAN-CEIL：探頂結束之後，超過確認過的碼率只能每秒 2%；到這一場出過事的碼率附近只能慢慢試探
      if (wan_probe_done_ && applied_kbps_ >= k_wan_low_kbps) {
        const int proven = wan_guard_proven_kbps(now);
        if (applied_kbps_ >= proven && rate > k_wan_guard_rate) {
          rate = limited(k_wan_guard_rate, "slow-guard");
        }
        if (wan_trouble_kbps_ > 0 && applied_kbps_ >= wan_trouble_near_kbps()) {
          if (const double probe = trouble_probe_rate(now); rate > probe) {
            rate = limited(probe, "slow-ceil");
          }
        }
        // §VR-ABR-WAN-CEIL2：到了上界本身：維持最慢、不隨時間加倍，直到撐過較長的安靜期。
        // 上界在 15 Mbps 以下時不管（同上：那裡畫質差，容量回來要早點發現；15 Mbps 起照 slow-ceil 試探）
        if (wan_trouble_kbps_ >= k_wan_low_kbps && applied_kbps_ >= wan_trouble_kbps_) {
          if (const double over = trouble_over_rate(now); rate > over) {
            rate = limited(over, "slow-over");
          }
        }
      }
      return rate;
    }
    /// §VR-ABR-WAN-LOW：同一個低碼率點（15 Mbps 以下）已經在新事件塞過兩次以上時，回傳點的九成；否則 0（不壓抑）
    int low_ceil_from_kbps() const {
      return remote_ && wan_low_hits_ >= 2 ? static_cast<int>(k_wan_low_near * wan_low_kbps_) : 0;
    }
    /// §VR-ABR-WAN-CEIL：探頂結束後限速用的「確認過送得動的碼率」（過期或沒有就用塞車點；都沒有是 0）
    int wan_guard_proven_kbps(steady::time_point now) const {
      return wan_proven_kbps_ > 0 && now - wan_proven_at_ <= k_wan_loss_proven_keep ? wan_proven_kbps_ : wan_ref_kbps_;
    }

    /// §VR-ABR-WAN：外地線路的一刀。同一點附近又塞＝這就是容量，下次探測隔更久
    void note_remote_cut(int capacity_kbps, steady::time_point now) {
      const bool same = wan_ref_kbps_ > 0 && capacity_kbps >= 0.8 * wan_ref_kbps_ && capacity_kbps <= 1.25 * wan_ref_kbps_;
      if (!same) {
        wan_plateau_ = k_wan_plateau;
      } else if (now - wan_cut_at_ > k_fast_congest_episode) {  // 同一次塞車的後續刀不算「又塞一次」
        wan_plateau_ = std::min<std::chrono::seconds>(wan_plateau_ * 2, k_wan_plateau_max);
      }
      if (capacity_kbps < k_wan_low_kbps) {
        wan_plateau_ = std::min<std::chrono::seconds>(wan_plateau_, k_wan_plateau_max_low);
      }
      wan_ref_kbps_ = capacity_kbps;
      wan_cut_at_ = now;
      wan_seeded_ = false;  // 現在是這一場自己量到的塞車點，不再是上一場的種子
      seed_pending_ = false;
    }

    std::chrono::milliseconds get_ramp_interval() const {
      if (remote_) {
        return std::chrono::milliseconds(remote_ramp_rate(last_tick_) >= 0.02 ? 250 : 1000);  // §VR-ABR-WAN
      }
      double base = trend_.base_ms();
      int base_int = (base > 0.0) ? static_cast<int>(std::round(4.0 * base)) : 250;
      int interval_ms = std::clamp(base_int, 250, 1000);
      if (!is_multiplicative_ramp()) {
        interval_ms = 1000;  // 接近／超過上次塞車點：每秒最多一步
      }
      return std::chrono::milliseconds(interval_ms);
    }

    /// §VR-ABR-UNDERUSE-1214（2026-12-14 真頭盔無人場次）：區網規則下，塞車點八成以上的回升是每秒 0.5%（超過塞車點 0.25%）。
    /// 家用 Wi-Fi 每 20～60 秒就有一次跟碼率無關的停頓（RTT 幾十到幾百 ms、救不回的幀），每一次都觸發延遲類的刀，
    /// 塞車點又被記成當時（已經被壓低）的碼率：同一副頭盔 rb4_d 確認過 70.6 Mbps（lanFloor 的 proven），塞車點卻被記成 38.8，
    /// 之後 2 分鐘只從 33 爬到 40 Mbps。19 場的判別：每 10 秒救不回的幀 20～80 Mbps 都是 1～2 張、延遲刀 60～80 Mbps 反而比
    /// 20～40 Mbps 少——降碼沒有換到東西，問題在回升太慢（中位碼率 23～46 Mbps；早上使用者戴的場次開場就衝到 138 才第一次塞，
    /// 塞車點記在高處，斷訊拉回也拉回高處）。
    /// 改成：還在「確認過送得動的碼率」（lan_ramp_proven：同 lan_proven 的 10 秒沒有降碼、延遲沒有過載、收到 ≥ 送出九成，
    /// 另外要求那 10 秒每一筆送出 ≥ 套用碼率七成，載入畫面不算）以下、且它至少是塞車點的 1.25 倍時，用乘法速度
    /// （每秒 8%，同塞車點八成以下）爬回它，最多到它；以上照舊。快爬後 5 秒內就有延遲刀＝確認過的碼率現在送不動，往下修成
    /// 那一刀降前的碼率（trigger_cut），所以容量真的掉了只多探一次。回傳 0＝不適用（外地、沒有確認過的碼率、已經在它以上、
    /// 本來就在乘法區）
    int lan_proven_ramp_step(std::chrono::milliseconds interval, steady::time_point now) const {
      if (remote_ || is_multiplicative_ramp()) {
        return 0;
      }
      const int proven = lan_ramp_proven_kbps(now);
      if (proven <= applied_kbps_) {
        return 0;
      }
      // 確認值要明顯高過塞車點才用：真的卡在某個容量時，確認值會跟著回升一路長到塞車點附近（兩者差不到一成），
      // 這時快爬回確認值只會讓鋸齒變密（模擬：容量 40 Mbps 時 3 分鐘的延遲刀 8 → 15）。Wi-Fi 停頓的情形是確認值遠高於
      // 被壓低的塞車點（rb4_d 70.6 對 38.8、b3 35.0 對 18.9）
      if (last_congested_kbps_ > 0 && proven < k_lan_proven_ramp_margin * last_congested_kbps_) {
        return 0;
      }
      const double sec = interval.count() / 1000.0;
      const int step = static_cast<int>(std::round(applied_kbps_ * k_lan_proven_ramp_rate * sec));
      return std::min(std::max(50, step), proven - applied_kbps_);
    }

    int calculate_ramp_step(std::chrono::milliseconds interval) const {
      if (remote_) {
        // §VR-ABR-WAN：照實際經過的時間算（tick 約 500 ms 一次，用名目間隔會慢一半）
        const double sec = wan_ramp_at_ == steady::time_point {} ? 0.25 : std::clamp(std::chrono::duration<double>(last_tick_ - wan_ramp_at_).count(), 0.1, 1.0);
        // §VR-ABR-WAN-CEIL2：上界以上的每秒 0.1% 在 20 Mbps 只有 20 kbps，50 kbps 的最小一步會讓它變成每秒 0.25%
        const double rate = remote_ramp_rate(last_tick_);
        int step = std::max(rate < k_wan_slow_rate ? 1 : 50, static_cast<int>(std::round(applied_kbps_ * rate * sec)));
        // §VR-ABR-WAN-CEIL：這一步的量是照「現在的碼率」的速度算的。回升被擋或放慢了一陣子之後的第一步是一整秒的量
        //（每秒 25% 就是一步 +25%），會一步跨過開始限速的碼率——限速只在已經到了那個碼率之後才生效。
        // 12-06 實測：23.7 → 29.6 Mbps 一步跨過確認過的 25.3，8 秒後掉 13 張；23.1 → 27.7 一步跨過上界的七成 23.2。
        // 這一步最多到那個碼率，下一步起就是限速後的速度
        if (const int slow_from = wan_slow_from_kbps(last_tick_); slow_from > 0 && applied_kbps_ + step > slow_from) {
          step = slow_from - applied_kbps_;
        }
        // §VR-ABR-WAN-LOW：被擋或慢下來之後的第一步是一整秒的量，不可以一步跨過低碼率塞車點的九成；
        // 跨過去等於沒有慢到，下一步就直接在點附近再撞一次
        if (const int from = low_ceil_from_kbps(); applied_kbps_ < from && applied_kbps_ + step > from) {
          step = from - applied_kbps_;
        }
        // §VR-ABR-WAN-CLIMB：次數擋著時，一般回升只到試過的碼率為止，再往上要一步一步試
        if (climb_ok_kbps_ > applied_kbps_ && applied_kbps_ + step > climb_ok_kbps_ && climb_holds(last_tick_)) {
          step = climb_ok_kbps_ - applied_kbps_;
        }
        return step;
      }
      if (is_multiplicative_ramp()) {
        double sec = interval.count() / 1000.0;
        const double rate = 0.08;
        int step = static_cast<int>(std::round(applied_kbps_ * rate * sec));
        return std::max(50, step);  // §ABR-ADAPT（審查）：窄路徑上 200 kbps 下限會讓每秒回升遠超過 8%
      } else {
        // 11-04 桌球實測：舊的每 0.5 s +2%（約 4%/s）9 秒就從 54 衝回 75 Mbps 再塞一次，形成鋸齒、每輪丟幾張
        const int lc = eff_congested_kbps();
        const double frac = (lc > 0 && applied_kbps_ >= lc) ? 0.0025 : 0.005;
        int step = static_cast<int>(std::round(applied_kbps_ * frac));
        return std::max(50, step);
      }
    }

    // §ABR-RATCHET（11-04 第 3 場桌球）：每次塞車都把塞車點記成當下（較低）的碼率，網路一時變差就一路往下記
    // （67→59→55→52→50 Mbps），之後只能在越來越低的點附近慢爬。改成：30 秒沒再塞車後，「超過塞車點就再減半」的
    // 那條界線每秒往上放寬 0.1%（最多 +50%）。乘法快爬的分界仍用原本的塞車點（不然塞車後幾秒就又全速衝回去）。
    // 真的塞車時照樣重新記。
    int eff_congested_kbps() const {
      if (last_congested_kbps_ <= 0 || last_congested_time_ == steady::time_point {} || last_tick_ <= last_congested_time_) {
        return last_congested_kbps_;
      }
      const double quiet_s = std::chrono::duration<double>(last_tick_ - last_congested_time_).count() - 30.0;
      if (quiet_s <= 0.0) {
        return last_congested_kbps_;
      }
      return static_cast<int>(last_congested_kbps_ * std::min(1.5, 1.0 + 0.001 * quiet_s));
    }

    void note_congested(int kbps, steady::time_point now) {
      if (last_congested_time_ != steady::time_point {} && now - last_congested_time_ <= k_fast_congest_episode) {
        last_congested_kbps_ = std::max(last_congested_kbps_, kbps);
      } else {
        update_ceiling_expire(kbps, now);
        last_congested_kbps_ = kbps;
      }
      last_congested_time_ = now;
    }

    /// §VR-QP-ROOM 退避（C12）：新的一次塞車（不是同一次的後續刀）時決定 near_ceiling 的有效期。見常數那一段的說明
    void update_ceiling_expire(int kbps, steady::time_point now) {
      const int prev = last_congested_kbps_;
      if (prev <= 0 || last_congested_time_ == steady::time_point {} || now < last_congested_time_) {
        ceiling_expire_ = k_fast_roomy_ceiling_expire;
        return;
      }
      const bool same_point = kbps >= k_fast_roomy_ceiling_same_lo * prev && kbps <= k_fast_roomy_ceiling_same_hi * prev;
      const auto gap = now - last_congested_time_;
      if (!same_point || gap > ceiling_expire_ + k_fast_roomy_ceiling_probe_window) {
        ceiling_expire_ = k_fast_roomy_ceiling_expire;  // 線路變了，或很久沒塞
      } else if (gap >= ceiling_expire_) {
        // 界線剛失效、往上探就在同一點又塞了：這就是線路的容量
        ceiling_expire_ = std::min<std::chrono::seconds>(ceiling_expire_ * 2, k_fast_roomy_ceiling_expire_max);
        ++ceiling_backoffs_;
      }
      // 界線還有效時就又塞（QP 高於 20、碼率由塞車控制管的窄線路）：維持
    }

    /// §RATE-UNIFIED（C01／C13）：開始一段擋回升
    void repair_episode_start(steady::time_point now) {
      if (!repair_released_by_judge_) {
        repair_judge_related_ = k_fast_repair_judge_related;  // 上一段是自然緩和：等待時間恢復
      }
      repair_released_by_judge_ = false;
      int lowest = applied_kbps_;
      for (const auto &h : applied_hist_) {
        if (h.first <= now && now - h.first <= k_fast_repair_related_lookback) {
          lowest = std::min(lowest, h.second);
        }
      }
      // applied_hist_ 的第一筆可能在 10 秒前（那時起生效的值），一樣算在 10 秒內生效過
      if (!applied_hist_.empty()) {
        lowest = std::min(lowest, applied_hist_.front().second);
      }
      repair_restart(now, static_cast<double>(applied_kbps_) >= static_cast<double>(lowest) * k_fast_repair_related_rise);
    }

    void repair_restart(steady::time_point now, bool related) {
      repair_since_ = now;
      repair_first_sum_ = 0.0;
      repair_first_n_ = 0;
      repair_entry_kbps_ = applied_kbps_;
      repair_related_ = related;
      repair_judge_ = related ? repair_judge_related_ : k_fast_repair_judge;
    }

    /// §RATE-UNIFIED（C01／C13）：擋了夠久、碼率沒有往上、補包量也沒變少＝跟碼率無關，放行
    void repair_judge_unrelated(steady::time_point now) {
      if (now - repair_since_ < repair_judge_) return;
      if (applied_kbps_ > repair_entry_kbps_) {
        repair_restart(now, true);  // 擋著期間碼率還是往上了（quality-restore 往回補）：從現在重新算
        return;
      }
      const double first = repair_first_n_ > 0 ? repair_first_sum_ / repair_first_n_ : repair_mean_pct_;
      if (repair_mean_pct_ < first * k_fast_repair_decrease_ratio) {
        repair_restart(now, repair_related_);  // 補包量有在降：重新計時（會自己解除，或之後持平再判）
        return;
      }
      ++repair_unrelated_releases_;
      repair_released_by_judge_ = true;
      repair_floor_pct_ = std::clamp(repair_mean_pct_, 0.0, k_fast_repair_floor_max_pct);
      // 審查 11-21：floor 會被夾到 10。平常 14% 若只留 floor，放行後門檻是 13，下一筆 14% 立刻又擋。
      // 另外記住放行當下的量，不夾 10。
      repair_accept_pct_ = repair_mean_pct_;
      repair_tight_until_ = now;
      repair_judge_related_ = repair_related_ ?
                                std::min<std::chrono::seconds>(repair_judge_related_ * 2, k_fast_repair_judge_related_max) :
                                k_fast_repair_judge_related;
    }

    /// 延遲平穩時救不回的幀：照舊算隨機丟包，但 20 秒內太多次就視為跟碼率有關（§ABR-LOSSRATE）
    void note_random_frame_loss(int n, steady::time_point now) {
      if (net_switch_active(now)) {
        return;  // §VR-NETSEL-HOLD：切網路時的掉包不算進丟包率
      }
      ++random_loss_events_;
      while (!loss_rate_events_.empty() && now - loss_rate_events_.front() > k_fast_loss_rate_window) {
        loss_rate_events_.pop_front();
      }
      (void) n;  // 一筆回報算一次：要的是「多常出事」，同一筆裡幾張由 persistent 規則處理
      loss_rate_events_.push_back(now);
      // §ABR-LOSSRATE-VERIFY：試驗中只計數、不再降；規則停用中也不降
      if (lr_trial_active_) {
        if (now >= lr_trial_start_ + k_fast_loss_rate_settle) {
          ++lr_trial_events_;
        }
        return;
      }
      if (now < lr_disabled_until_) return;
      if (remote_) return;  // §VR-ABR-WAN：外地線路本來就有零星丟包，跟碼率有關時收送速率會看到
      if (static_cast<int>(loss_rate_events_.size()) < k_fast_loss_rate_threshold) return;
      // 要「持續」：最早一筆至少 10 秒前，短時間的密集丟包交給 persistent／延遲規則
      if (now - loss_rate_events_.front() < k_fast_loss_rate_window / 2) return;
      if (applied_kbps_ <= k_fast_loss_rate_min_kbps) return;
      if (now < hold_until_ || pending_target_.has_value()) return;  // 剛降過，等它生效再看
      // 降碼前的頻率：視窗內 n 筆、首尾相隔 span → (n-1)/span（用 n/span 會高估，撤銷門檻就變鬆）
      const double span_s = std::chrono::duration<double>(now - loss_rate_events_.front()).count();
      const double pre_rate = span_s > 0.0 ? static_cast<double>(loss_rate_events_.size() - 1) / span_s : 0.0;
      loss_rate_events_.clear();
      const int before = applied_kbps_;
      const int prev_congested = last_congested_kbps_;
      const auto prev_congested_time = last_congested_time_;
      const auto prev_ceiling_expire = ceiling_expire_;
      trigger_cut(severity_e::moderate, "loss-rate", now);
      if (pending_target_.has_value()) {
        lr_trial_active_ = true;
        lr_trial_start_ = now;
        lr_trial_events_ = 0;
        lr_pre_rate_ = pre_rate;
        lr_before_kbps_ = before;
        lr_prev_congested_kbps_ = prev_congested;
        lr_prev_congested_time_ = prev_congested_time;
        lr_prev_ceiling_expire_ = prev_ceiling_expire;
        // trigger_cut 的中度降碼＝×0.90；不要因為這條規則掉到 10 Mbps 以下
        pending_target_ = std::max(*pending_target_, std::min(before, k_fast_loss_rate_min_kbps));
        current_target_kbps_ = *pending_target_;
        loss_cap_ = *pending_target_;
        loss_cap_until_ = now + k_fast_loss_rate_cap_duration;
        note_congested(before, now);
        ++loss_rate_cuts_;
      }
    }

    /// §ABR-LOSSRATE-VERIFY：試驗到期時判定。降後頻率 ≥ 降前 × 0.6 → 撤銷並停用規則，回傳要套用的碼率
    std::optional<int> evaluate_loss_rate_trial(steady::time_point now) {
      if (!lr_trial_active_ || now < lr_trial_start_ + k_fast_loss_rate_trial) {
        return std::nullopt;
      }
      lr_trial_active_ = false;
      const double window_s = std::chrono::duration<double>(k_fast_loss_rate_trial - k_fast_loss_rate_settle).count();
      lr_post_rate_ = static_cast<double>(lr_trial_events_) / window_s;
      if (lr_post_rate_ < lr_pre_rate_ * k_fast_loss_rate_effective_ratio) {
        return std::nullopt;  // 有效：保留上限，規則照常
      }
      ++loss_rate_reverts_;
      lr_disabled_until_ = now + k_fast_loss_rate_off;
      loss_cap_until_ = {};
      loss_rate_events_.clear();
      // 這一刀記下的塞車點不是真的塞車，還原
      last_congested_kbps_ = lr_prev_congested_kbps_;
      last_congested_time_ = lr_prev_congested_time_;
      ceiling_expire_ = lr_prev_ceiling_expire_;
      last_reason_ = "loss-rate-revert";
      // 正在塞車就不往上拉（之後由 RAMP 依塞車點回升）
      if (is_congested(now) || state_ == fast_state_e::cut || now < hold_until_) {
        return std::nullopt;
      }
      const int target = std::min(lr_before_kbps_, effective_cap_kbps(now));
      if (target <= applied_kbps_) {
        return std::nullopt;
      }
      applied_kbps_ = target;
      current_target_kbps_ = target;
      state_ = fast_state_e::healthy;
      return target;
    }

    /// §ABR-RESTORE-STABLE：10 秒內沒有降碼時，穩定值＝這 10 秒內套用過的最低碼率（回升中途的值也算，取最低最保守）
    void update_stable(steady::time_point now) {
      if (first_tick_ == steady::time_point {}) {
        first_tick_ = now;
      }
      if (applied_hist_.empty() || applied_hist_.back().second != applied_kbps_) {
        applied_hist_.emplace_back(now, applied_kbps_);
      }
      // 只留視窗內的紀錄，外加視窗起點當下生效的那一筆
      while (applied_hist_.size() >= 2 && now - applied_hist_[1].first >= k_fast_stable_window) {
        applied_hist_.pop_front();
      }
      // §VR-ABR-WAN-LOW：閒置（載入畫面之類，幾乎沒有送出）期間不更新穩定值，並把安靜期起點推到最後一次閒置：
      // 目標從沒真的送過，不能當成線路撐得住（否則塞車後會一次拉回太高、馬上又塞）；閒置前真的送到的穩定值留著
      if (wan_idle(now)) {
        wan_idle_at_ = now;
      }
      const auto quiet_since = std::max({first_tick_, last_cut_time_, wan_idle_at_});
      if (now - quiet_since < k_fast_stable_window) {
        return;
      }
      int lowest = applied_kbps_;
      for (const auto &h : applied_hist_) {
        lowest = std::min(lowest, h.second);
      }
      set_stable(lowest, now);
    }

    /// §VR-ABR-RESTORE-STABLE（2026-12-06 晚）：穩定值每次改變都記下時刻，斷訊拉回才查得到「事件開始時」的值。
    /// 只留 k_fast_stable_hist_keep 以內的紀錄，外加那之前最後生效的一筆
    void set_stable(int kbps, steady::time_point now) {
      if (stable_hist_.empty() || stable_hist_.back().second != kbps) {
        stable_hist_.emplace_back(now, kbps);
      }
      while (stable_hist_.size() >= 2 && now - stable_hist_[1].first >= k_fast_stable_hist_keep) {
        stable_hist_.pop_front();
      }
      stable_kbps_ = kbps;
    }

    /// §VR-ABR-STARTUP-HELD：[t − d, t) 這段時間套用的碼率一直 ≥ kbps（中間沒有降到它以下）。
    /// applied_hist_ 只留 10 秒視窗外加視窗起點生效的那一筆：紀錄不夠早（控制器 t − d 之後才開始記、或已經被修剪掉）＝false
    bool applied_held_before(int kbps, steady::time_point t, steady::duration d) const {
      if (kbps <= 0 || first_tick_ == steady::time_point {} || t - first_tick_ < d) {
        return false;
      }
      const auto from = t - d;
      bool covered = false;
      for (const auto &h : applied_hist_) {
        if (h.first >= t) {
          break;
        }
        if (h.first <= from) {
          covered = true;  // from 時生效的值（後面較早的那幾筆會被下一筆取代，只看最後一筆 <= from 的）
          if (h.second < kbps) {
            covered = false;
          }
          continue;
        }
        if (h.second < kbps) {
          return false;
        }
      }
      return covered;
    }

    /// 事件開始時生效的穩定值。事件開始之後穩定值作廢過（拉回失敗）、或紀錄已經不夠早：回 −1（呼叫端用目前的值）
    int stable_at(steady::time_point t) const {
      if (stable_void_at_ != steady::time_point {} && stable_void_at_ >= t) {
        return -1;
      }
      if (stable_hist_.empty() || stable_hist_.front().first > t) {
        return stable_hist_.empty() ? 0 : -1;  // 從沒有過穩定值＝0；紀錄不夠早＝不知道
      }
      int v = 0;
      for (const auto &h : stable_hist_) {
        if (h.first > t) {
          break;
        }
        v = h.second;
      }
      return v;
    }

    /// §VR-ABR-RESTORE-STEP：分步拉回之後的這段時間裡碼率又下降，同一個事件不再拉回。
    /// 沒有分步（restore_step_at_ 是空的）時直接返回，既有的降碼路徑不受影響。
    void note_restore_step_cut(steady::time_point now) {
      if (restore_step_at_ == steady::time_point {}) {
        return;
      }
      // §VR-ABR-RESTORE-RETRY：分步之後的每一次降碼（含外部、上限往下夾）都重新起算 15 秒的安靜期
      restore_step_last_drop_ = std::max(restore_step_last_drop_, now);
      if (restore_step_blocked_) {
        return;
      }
      if (now >= restore_step_at_ && now - restore_step_at_ <= k_fast_restore_step_guard) {
        restore_step_blocked_ = true;
      }
    }

    void trigger_cut(severity_e sev, const char *reason, steady::time_point now) {
      // 降碼後的冷卻期（hold_until_ 之前）只接受嚴重訊號：送達率每 250 ms、LATCH 每 100 ms 就回報一次，
      // 中度訊號不擋的話一兩秒內會連降好幾次直接壓到下限（HOLD 期間只有嚴重訊號能二度打折）
      if (sev == severity_e::moderate && now < hold_until_) {
        return;
      }
      // §VR-ABR-WAN：上一刀之後，佇列要排空、丟包與收送速率的回報也要時間才會反映新碼率。這段時間的訊號講的是舊碼率，
      // 再砍就是同一件事算好幾次（12-04：0.84 秒內用同一筆收送速率連砍四刀，75 → 9 Mbps）
      const bool local_reason = std::strcmp(reason, "decode-overload") == 0 || std::strcmp(reason, "latch-slack-late") == 0;
      if (remote_ && !local_reason && now < wan_settle_until_) {
        return;
      }
      // §VR-NETSEL-HOLD：頭盔正在切網路——丟包、延遲、送達率都是切換本身造成的，不是塞車。解碼過載也擋：
      // 11-08 晚實測接回家用 Wi-Fi 時畫面一次湧進來，解碼 p95 跟著拉高，decode-overload 連降五刀 70→11 Mbps
      if (net_switch_active(now)) {
        ++net_switch_skips_;
        return;
      }
      // §VR-ABR-WAN-LOSS：這一刀有沒有排隊的證據。沒有的話最低只到保底；已經在保底以下就不降（降了丟包也不會少，只賠畫質）。
      // 原因本身就是排隊（owd-queue、往返時間嚴重膨脹、延遲趨勢）或主機自己的時序（latch）的不管；解碼過載在外地一律受保底管
      int loss_floor = 0;
      if (remote_) {
        const bool own_evidence = std::strcmp(reason, "owd-queue") == 0 || std::strcmp(reason, "rtt-severe+delay") == 0 ||
                                  std::strcmp(reason, "delay-trend") == 0 || std::strcmp(reason, "owd-trend") == 0 ||
                                  std::strcmp(reason, "latch-slack-late") == 0 || (wan_short_cap_kbps_ > 0 && wan_short_queueing_);
        if (std::strcmp(reason, "decode-overload") == 0 || (!own_evidence && !wan_queue_evidence(now))) {
          loss_floor = wan_loss_floor_kbps(now);
          if (applied_kbps_ <= loss_floor) {
            ++wan_loss_skips_;
            return;
          }
        }
      }
      // §VR-ABR-LAN-LOSS：區網規則下沒有延遲證據的丟包刀（+persistent、loss-rate）最低到確認過的碼率的一半，已經在那裡以下就不降。
      // 延遲類的刀不受影響；在保底以下（含）又排隊＝保底本身送不動，確認過的碼率改成這一刀降前的碼率。
      // rate-shortfall（送出比收到多 15%，名字帶 +delay 但沒有看延遲）在延遲平穩時只受固定的 10 Mbps 管：短斷訊會讓一個 500 ms
      // 視窗收不齊，但它也是「AP 直接丟、不排隊」時唯一的容量訊號，不可以被確認過的碼率擋住（12-07 注入每 0.7 秒斷 60 ms：
      // 丟包刀停在 10 Mbps 之後，rate-shortfall 每 30 秒一刀把它帶到 2～3 Mbps）
      if (!remote_ && !local_reason) {
        if (const int lan_floor = lan_loss_floor_kbps(now); lan_floor > 0) {
          const bool calm = !is_congested(now);
          const bool loss_only = (std::strstr(reason, "+persistent") != nullptr || std::strcmp(reason, "loss-rate") == 0) && calm;
          const bool shortfall_only = std::strcmp(reason, "rate-shortfall+delay") == 0 && calm;
          const int fixed_floor = std::max(floor_kbps(), std::min(k_lan_loss_floor_kbps, effective_cap_kbps(now)));
          const int this_floor = loss_only ? lan_floor : shortfall_only ? std::min(lan_floor, fixed_floor) : 0;
          if (this_floor > 0 && applied_kbps_ <= this_floor) {
            ++lan_loss_skips_;
            return;
          }
          loss_floor = this_floor;
          if (!loss_only && applied_kbps_ <= lan_floor && lan_proven_kbps(now) > 0) {
            lan_proven_kbps_ = std::min(lan_proven_kbps_, applied_kbps_);
            lan_ramp_proven_kbps_ = std::min(lan_ramp_proven_kbps_, applied_kbps_);  // §VR-ABR-UNDERUSE-1214
            ++lan_floor_drops_;
          }
        }
      }
      if (remote_ && !local_reason) {
        note_wan_trouble(applied_kbps_, loss_floor == 0, now);  // §VR-ABR-WAN-CEIL：這個碼率出過事
      }
      // §VR-ABR-WAN-FEEL：別的規則降碼了。進行中的試驗作廢（比較基準被干擾，上限照留）；這之前的缺包講的是舊碼率
      // §VR-ABR-WAN-LOSS：沒有排隊證據的刀不算（它很快就回去，碼率也沒有高過試驗的值）：成串丟包的線路每幾秒就有一刀，
      // 試驗每次都被作廢的話永遠判不出「跟碼率無關」，上限卻一次一次留下來
      if (remote_ && loss_floor == 0) {
        feel_trial_ = feel_e::none;
        if (!local_reason) {
          feel_loss_.clear();
          feel_block_since_ = {};
          feel_ref_kbps_ = 0;
          feel_kept_kbps_ = 0;
        }
      }
      // §ABR-RESTORE-STABLE：拉回後 5 秒內又降碼＝拉回的值撐不住，穩定值作廢
      if (restore_time_ != steady::time_point {} && now - restore_time_ <= k_fast_restore_fail_window) {
        set_stable(0, now);
        stable_void_at_ = now;  // 事件開始時凍結的值也一起作廢
        if (half_restore_) {
          half_restore_blocked_ = true;  // §VR-ABR-STARTUP-RESTORE：拉回一半也撐不住
        }
      }
      // §VR-ABR-STARTUP-RESTORE：延遲上升造成的降碼＝真的塞車，這一場沒有穩定值時不再拉回
      // §REVIEW-1111：開場 10 秒內的 rate-shortfall+delay 不算。那個原因只看「送出比收到多」，沒有看延遲趨勢
      // （+delay 只是分類用的後綴），而開場的 IDR 與起步突發本來就會讓送出暫時大於收到——下面的飽和判斷已經把這段
      // 排除，這裡卻先一步把旗標設上，整場之後的斷訊恢復都不再拉回。
      const bool startup_shortfall = std::strcmp(reason, "rate-shortfall+delay") == 0 &&
                                     first_rates_time_ != steady::time_point {} &&
                                     now - first_rates_time_ < k_fast_saturated_startup_grace;
      if (!startup_shortfall && (std::strstr(reason, "delay") != nullptr || std::strstr(reason, "owd") != nullptr)) {
        delay_congestion_seen_ = true;
      }
      restore_time_ = {};
      last_cut_time_ = now;
      // §ABR-LOSSRATE-VERIFY：試驗期間有真的塞車降碼 -> 這次試驗作廢（比較基準被干擾），上限照留
      if (lr_trial_active_ && std::strcmp(reason, "loss-rate") != 0) {
        lr_trial_active_ = false;
      }

      // 防振盪：RAMP 中 5 秒內又降碼 -> 上限暫時壓到 applied × 0.85 維持 30 秒
      if (!remote_ && state_ == fast_state_e::ramp && ramp_start_ != steady::time_point {} &&  // §VR-ABR-WAN：外地改由停留時間管
          now - ramp_start_ <= k_fast_anti_osc_window) {
        // §VR-ABR-LAN-LOSS：丟包刀的防振盪上限也不壓到區網保底以下（loss_floor 在區網只有丟包刀才 > 0）
        penalty_cap_ = std::max({floor_kbps(), loss_floor, static_cast<int>(applied_kbps_ * k_fast_anti_osc_cap_factor)});
        penalty_until_ = now + k_fast_anti_osc_duration;
      }

      // 記住最後一次因 delay / persistent / owd 降碼前的 applied
      // 11-04：同一次塞車常連降兩刀（例：owd-trend 75→63.5，1.6 s 後 fec-failed+delay 63.5→54），
      // 舊寫法第二刀把塞車點覆寫成 63.5，回升時就不知道真正塞住的是 75。5 秒內的後續刀只取較大值。
      if (!startup_shortfall && (std::strstr(reason, "delay") != nullptr ||
                                 std::strstr(reason, "persistent") != nullptr ||
                                 std::strstr(reason, "owd") != nullptr)) {
        note_congested(applied_kbps_, now);
      }
      // §VR-ABR-UNDERUSE-1214：快爬（ramp-proven）最後一步之後 k_lan_proven_ramp_fail_window 內就有延遲類的刀＝確認過的碼率
      // 現在送不動（容量真的掉了）。確認過的碼率改成這一刀降前的碼率：之後快爬只到這裡（＝原本「塞車點八成以下乘法」的範圍），
      // 以上照舊每秒 0.5%。容量真的掉到 40 Mbps 時只多一次往上探，不會每次都衝回舊的確認值形成鋸齒（11-04 那種）
      if (!remote_ && !startup_shortfall && lan_proven_ramp_at_ != steady::time_point {} && now >= lan_proven_ramp_at_ &&
          now - lan_proven_ramp_at_ <= k_lan_proven_ramp_fail_window &&
          (std::strstr(reason, "delay") != nullptr || std::strstr(reason, "owd") != nullptr) && lan_ramp_proven_kbps_ > 0) {
        lan_ramp_proven_kbps_ = std::min(lan_ramp_proven_kbps_, applied_kbps_);
        lan_proven_ramp_at_ = {};
        ++lan_proven_ramp_fails_;
      }

      int new_target = applied_kbps_;
      bool is_delay_trend = (std::strcmp(reason, "delay-trend") == 0 || std::strcmp(reason, "owd-trend") == 0);
      bool is_congestion_cut = (is_delay_trend || std::strcmp(reason, "owd-queue") == 0 ||
                                std::strstr(reason, "+delay") != nullptr ||
                                std::strstr(reason, "+persistent") != nullptr);

      // 檢查鏈路是否飽和（1 秒內有新鮮 rates 且 send_kbps >= recv_kbps * 1.05）
      bool has_saturated_rates = false;
      double saturated_factor = 0.85;
      if (is_congestion_cut &&
          last_rates_time_ != steady::time_point{} &&
          now >= last_rates_time_ &&
          (now - last_rates_time_ <= k_fast_rates_fresh_window) &&
          send_kbps_ > 0 &&
          recv_kbps_ >= 0 &&
          static_cast<double>(send_kbps_) >= static_cast<double>(recv_kbps_) * k_fast_rates_saturated_ratio) {
        has_saturated_rates = true;
        // §VR-ABR-SATURATED-NO-RESTORE：開場 10 秒內不算（IDR 與起步的突發讓送出暫時大於收到，11-09 拳擊開場那一刀就是）；
        // 之後的飽和降碼＝真的塞車：6 秒內不拉回，這一場也不再「沒有穩定值時拉回一半」
        if (first_rates_time_ != steady::time_point {} && now - first_rates_time_ >= k_fast_saturated_startup_grace) {
          last_saturated_cut_ = now;
          delay_congestion_seen_ = true;
        }
        double raw_f = 0.95 * static_cast<double>(recv_kbps_) / static_cast<double>(send_kbps_);
        saturated_factor = std::clamp(raw_f, 0.50, 0.85);
      }

      if (sev == severity_e::fast) {
        if (last_fast_cut_time_ != steady::time_point {} && now - last_fast_cut_time_ <= k_fast_cut_window) {
          // 同一秒內第二次嚴重降碼。基準是這一秒第一刀之前的 applied。
          // §VR-ABR-CUT-NO-RAISE（2026-11-22）：舊 AIMD 可能在兩刀之間把 applied 砍到比「基準 × 係數」還低。
          // 用舊基準算出來會比現在的 applied 高，一行降碼反而把碼率拉回去（V-4：17187→48125、9402→18805）。
          // 算出來不比目前 applied 低（含剛好相等）時，改以現在的 applied 乘同一個係數。
          // 相等時用 <= 會得到 from_base 自己，這一拍又收到嚴重丟包卻完全沒再降。
          // 沒有外部降碼時 from_base 仍低於 applied（基準 100000、第一刀後 75000、第二刀仍是 100000×0.60＝60000，不是 75000×0.60）。
          // 中度降碼與視窗內第一刀乘的都是目前的 applied，係數小於 1，沒有「用舊基準算過了頭」這件事。
          if (has_saturated_rates) {
            const double factor = std::min(saturated_factor, 0.70);
            const int from_base = static_cast<int>(std::round(fast_cut_base_applied_ * factor));
            const int from_applied = static_cast<int>(std::round(applied_kbps_ * factor));
            new_target = from_base < applied_kbps_ ? from_base : from_applied;
          } else {
            const float factor = is_delay_trend ? 0.70f : 0.60f;
            const int from_base = static_cast<int>(fast_cut_base_applied_ * factor);
            const int from_applied = static_cast<int>(applied_kbps_ * factor);
            new_target = from_base < applied_kbps_ ? from_base : from_applied;
          }
        } else {
          // 視窗內第一次嚴重降碼
          fast_cut_base_applied_ = applied_kbps_;
          if (has_saturated_rates) {
            new_target = static_cast<int>(std::round(applied_kbps_ * saturated_factor));
          } else {
            float factor = is_delay_trend ? 0.85f : 0.75f;
            new_target = static_cast<int>(applied_kbps_ * factor);
          }
          last_fast_cut_time_ = now;
        }
      } else {
        // 中度降碼：係數乘的是目前的 applied，不會高過它
        if (has_saturated_rates) {
          new_target = static_cast<int>(std::round(applied_kbps_ * saturated_factor));
        } else {
          new_target = static_cast<int>(applied_kbps_ * 0.90f);
        }
      }

      // §VR-ABR-WAN：外地線路一刀降到「實際送達量的九成」，佇列越深再多降一點讓它排空；拿不到送達量才用固定比例
      if (remote_ && !local_reason) {
        const double queue_ms = remote_queue_ms(now);
        int capacity = applied_kbps_;
        double factor = 0.80;
        if (last_rates_time_ != steady::time_point {} && now - last_rates_time_ <= k_fast_rates_fresh_window && recv_kbps_ > 0) {
          capacity = std::min(applied_kbps_, static_cast<int>(recv_kbps_ / wan_overhead_));
          factor = 0.90 * (1.0 - std::min(0.20, queue_ms / 600.0)) * capacity / applied_kbps_;
        }
        double lowest = 0.40;
        if (wan_short_cap_kbps_ > 0) {  // §VR-ABR-WAN-DROP：每一幀實際收到幾成，比 500 ms 一次的收送速率早也準
          capacity = std::min(applied_kbps_, wan_short_cap_kbps_);
          factor = k_wan_short_target * wan_short_cap_kbps_ / applied_kbps_;
          lowest = 0.10;
          last_saturated_cut_ = now;  // 真的塞爆：之後 6 秒不可以當成斷訊拉回
          delay_congestion_seen_ = true;
        }
        new_target = static_cast<int>(std::round(applied_kbps_ * std::clamp(factor, lowest, 0.92)));
        const int ref_before = wan_ref_kbps_;
        const auto plateau_before = wan_plateau_;
        note_remote_cut(std::max(capacity, new_target), now);
        if (loss_floor > 0) {
          // §VR-ABR-WAN-LOSS：沒有排隊的證據，「收到的量」只是扣掉丟包，不是容量。塞車點留在原本的地方，之後照每秒兩成回去
          wan_ref_kbps_ = std::max(ref_before, static_cast<int>(0.9 * applied_kbps_));
          wan_plateau_ = plateau_before;
        } else if (wan_proven_kbps_ > 0) {
          wan_proven_kbps_ = std::min(wan_proven_kbps_, std::max(capacity, new_target));  // 真的塞車：確認過的碼率不超過現在的容量
        }
        wan_refined_ = wan_short_cap_kbps_ > 0;  // 之後 500 ms 的收到量還包含剛才收不齊的幀，不可以拿來再補一刀
        wan_cut_queue_ms_ = queue_ms;
        wan_cut_recv_kbps_ = recv_kbps_;
        wan_settle_ = k_wan_settle + std::chrono::milliseconds(std::clamp(static_cast<int>(trend_.base_ms() + 4.0 * queue_ms), 0, 1000));
        wan_settle_until_ = now + std::chrono::seconds(2);  // 真正套用時（tick）才起算；這裡先擋住，免得還沒套用又排一刀
      }
      if (remote_) {
        climb_on_cut(!local_reason && loss_floor == 0, new_target, now);  // §VR-ABR-WAN-CLIMB
      }

      const int eff_cap = effective_cap_kbps(now);
      const int eff_floor = std::max(floor_kbps(), std::min(loss_floor, eff_cap));  // §VR-ABR-WAN-LOSS（區網 loss_floor 恆為 0）
      new_target = std::clamp(new_target, eff_floor, eff_cap);
      // §VR-ABR-CUT-NO-RAISE：降碼路徑的結果不得高於目前的 applied。
      // 下限夾取只在 applied 已經低於下限時才會把它抬上去；那種情況仍守下限，否則會低於技術下限。
      if (new_target > applied_kbps_ && applied_kbps_ >= eff_floor) {
        new_target = applied_kbps_;
      }

      // §VR-ABR-WAN-SEED：容量類降碼＝外地規則、有排隊證據（loss_floor==0）且不是解碼／時序刀；
      // 這個降後的值才是下一場可以沿用的容量。隨機丟包、斷訊保底與本機刀都不記。
      if (remote_ && !local_reason && loss_floor == 0) {
        wan_capacity_cut_kbps_ = new_target;
      }
      state_ = fast_state_e::cut;
      last_reason_ = reason;
      pending_target_ = new_target;
      seed_pending_ = false;
      current_target_kbps_ = new_target;
      hold_until_ = now + get_hold_duration();
      ++cuts_count_;
      trim_origin_kbps_ = 0;  // 網路降的碼率不可以用 quality-restore 一步補回去
    }

    /// §VR-RATE-ENC（C11）：半速時編碼器實際送得出的上限（建立時的碼率 ÷ 分頻）；全速時不限
    int rate_div_cap_kbps() const {
      return rate_div_ > 1 ? std::max(1, configured_kbps_ / rate_div_) : configured_kbps_;
    }

    int configured_kbps_ = 0;
    int cap_kbps_ = 0;
    int cap_req_kbps_ = 0;  ///< 呼叫端最近一次 set_cap_kbps 的值（分頻改變時重新套用）
    int rate_div_ = 1;      ///< §VR-RATE-ENC：編碼端已套用的分頻
    int applied_kbps_ = 0;
    int current_target_kbps_ = 0;
    fast_state_e state_ = fast_state_e::healthy;
    std::string last_reason_ = "none";
    std::optional<int> pending_target_;

    // 嚴重降碼同秒判定
    steady::time_point last_fast_cut_time_ {};
    int fast_cut_base_applied_ = 0;

    // 冷卻與回升定時
    steady::time_point hold_until_ {};
    steady::time_point ramp_start_ {};
    steady::time_point next_ramp_ {};

    // 防振盪懲罰
    int penalty_cap_ = 0;
    steady::time_point penalty_until_ {};

    // 統計與壅塞記錄
    int cuts_count_ = 0;
    int ramps_count_ = 0;
    int trims_count_ = 0;
    int random_loss_events_ = 0;
    int last_congested_kbps_ = 0;
    mutable bool near_ceiling_latch_ = false;  ///< §VR-QP-ROOM：near_ceiling() 的遲滯（只在控制器自己的執行緒上讀寫）
    std::chrono::seconds ceiling_expire_ = k_fast_roomy_ceiling_expire;  ///< §VR-QP-ROOM 退避：near_ceiling 的有效期
    int ceiling_backoffs_ = 0;
    steady::time_point last_congested_time_ {};
    steady::time_point last_tick_ {};

    // §ABR-LOSSRATE
    std::deque<steady::time_point> loss_rate_events_;
    int loss_cap_ = 0;
    steady::time_point loss_cap_until_ {};
    int loss_rate_cuts_ = 0;

    // §ABR-LOSSRATE-VERIFY
    bool lr_trial_active_ = false;
    steady::time_point lr_trial_start_ {};
    int lr_trial_events_ = 0;
    double lr_pre_rate_ = 0.0;   ///< 降碼前每秒幾次
    double lr_post_rate_ = 0.0;  ///< 試驗期間每秒幾次
    int lr_before_kbps_ = 0;
    int lr_prev_congested_kbps_ = 0;
    steady::time_point lr_prev_congested_time_ {};
    std::chrono::seconds lr_prev_ceiling_expire_ = k_fast_roomy_ceiling_expire;
    steady::time_point lr_disabled_until_ {};
    int loss_rate_reverts_ = 0;


    // §ABR-RESTORE-STABLE
    steady::time_point first_tick_ {};
    steady::time_point last_cut_time_ {};
    steady::time_point restore_time_ {};
    std::deque<std::pair<steady::time_point, int>> applied_hist_;
    int stable_kbps_ = 0;
    std::deque<std::pair<steady::time_point, int>> stable_hist_;  ///< 穩定值的變化（set_stable 維護）
    steady::time_point stable_void_at_ {};  ///< 最近一次因拉回失敗作廢穩定值的時刻
    int restore_ref_kbps_ = 0;              ///< 最近一次拉回判斷用的穩定值（給 log）
    bool delay_congestion_seen_ = false;  ///< §VR-ABR-STARTUP-RESTORE：這一場曾因延遲上升降碼
    steady::time_point last_saturated_cut_ {};  ///< §VR-ABR-SATURATED-NO-RESTORE：最近一次鏈路飽和時的降碼
    // §VR-ABR-RESTORE-STEP：最近一次「只拉了一階」的時刻。空的＝沒有待觀察的分步
    steady::time_point restore_step_at_ {};
    steady::time_point restore_step_episode_ {};  ///< 這組封鎖屬於哪個事件；換成別的值就解除
    bool restore_step_blocked_ = false;
    bool restore_step_block_logged_ = false;  ///< 這個事件的封鎖 log 已經交出去印過
    bool restore_step_block_hit_ = false;     ///< 這一輪 on_outage_restored 是因為封鎖而回 0
    bool restore_stepped_hit_ = false;        ///< 這一輪真的只拉了一階（×2 夾住）
    bool restore_deferred_hit_ = false;       ///< §VR-ABR-RESTORE-DEFER：這一輪回 0 是因為飽和降碼後的冷卻還沒過
    bool restore_step_external_drop_ = false; ///< set_applied 降了碼但沒帶時刻
    // §VR-ABR-RESTORE-RETRY（2026-12-06 夜）
    int restore_step_ref_kbps_ = 0;                  ///< 這個事件分步拉回的目標（事件開始時的穩定值）；0＝這個事件沒分步過
    bool restore_step_retried_ = false;              ///< 這個事件已經用掉「被砍後再試一次」
    int restore_step_retry_ref_ = 0;                 ///< 再試期間的拉回目標；0＝不在再試中
    steady::time_point restore_step_last_drop_ {};   ///< 分步之後最近一次降碼（含外部、上限）
    bool restore_step_retry_hit_ = false;            ///< 這一輪是再試放行的
    steady::time_point first_rates_time_ {};  ///< 第一次收到送達速率（≈ 串流開始）
    bool half_restore_ = false;           ///< 最近一次拉回是「沒有穩定值」的拉回（一半，或 §VR-ABR-STARTUP-HELD 的撐住值）
    bool held_restore_ = false;           ///< §VR-ABR-STARTUP-HELD：最近一次拉回是沒有穩定值、拉回斷訊前撐住的碼率
    bool half_restore_blocked_ = false;   ///< 拉回一半後很快又降碼：這一場不再拉回一半

    // 丟包與延遲追蹤
    std::deque<fec_record_t> fec_fails_;
    std::deque<loss_record_t> persistent_losses_;

    int consecutive_late_slack_ = 0;
    steady::time_point last_delay_trend_cut_time_{};
    delay_trend_t trend_;

    // §ABR-ADAPT 第 2、3 期新增追蹤狀態
    bool owd_have_offset_ = false;
    double owd_offset_ms_ = 0.0;
    steady::time_point last_owd_time_{};
    double owd_recent_[k_fast_owd_recent_n] = {};
    double owd_peak_ms_ = 0.0;  ///< §VR-UPLINK-DELAY
    int owd_peak_n_ = 0;
    std::size_t owd_recent_pos_ = 0;
    int owd_stall_skips_ = 0;
    steady::time_point net_switch_until_ {};
    int net_switch_skips_ = 0;
    steady::time_point last_owd_trend_cut_time_{};
    delay_trend_t owd_trend_;

    steady::time_point last_rates_time_{};
    int recv_kbps_ = 0;
    int send_kbps_ = 0;
    int shortfall_reports_ = 0;  ///< §ABR-SHORTFALL：連續幾次收／送落差超過門檻

    steady::time_point last_quality_time_{};
    int last_qp_x100_ = -1;
    int last_codec_ = -1;
    steady::time_point qp_low_start_{};
    steady::time_point last_trim_time_{};
    int trim_origin_kbps_ = 0;  ///< §VR-ABR-TRIM-PROP：這一串 quality-trim 開始前的碼率（0＝沒有）；壅塞降碼時歸零

    steady::time_point decode_tight_until_{};
    int consecutive_decode_overload_ = 0;

    // §VR-ABR-WAN
    bool far_peer_ = false;
    bool remote_ = false;                       ///< 目前用外地規則
    steady::time_point remote_seen_ {};
    int wan_start_ = 0;                         ///< 下一個 tick 要套用的起始碼率（0＝沒有）
    int wan_start_from_kbps_ = 0;               ///< 壓低之前的起始碼率
    std::deque<std::pair<steady::time_point, double>> wan_owd_;  ///< 最近 k_wan_queue_window 的單向延遲
    double wan_owd_floor_ms_ = 0.0;
    int wan_ref_kbps_ = 0;                      ///< 上次塞車時的碼率（0＝還沒塞過）
    bool wan_refined_ = false;                  ///< 上一刀已經照新的收到量補正過
    double wan_cut_queue_ms_ = 0.0;             ///< 上一刀當時的常駐佇列
    int wan_cut_recv_kbps_ = 0;                 ///< 上一刀當時收到的線上流量
    int wan_rebases_ = 0;                       ///< 把較高的延遲當成新基準的次數
    double wan_overhead_ = 1.2;                 ///< 線上流量 ÷ 影像碼率（FEC 與補包）
    steady::time_point wan_cut_at_ {};
    steady::time_point wan_settle_until_ {};
    std::chrono::milliseconds wan_settle_ {};   ///< 排好還沒套用的那一刀，套用後要等多久（0＝沒有）
    steady::time_point wan_ramp_at_ {};
    std::chrono::seconds wan_plateau_ = k_wan_plateau;
    // §VR-ABR-WAN-SEED
    int wan_capacity_cut_kbps_ = 0;  ///< 最後一次容量類降碼之後的碼率（0＝這一場還沒有）
    bool wan_seeded_ = false;        ///< 塞車點與停留時間目前來自上一場的種子（換路／回區網要作廢）
    bool seed_pending_ = false;      ///< pending_target_ 是 wan-seed 起始碼率，不是真的降碼
    // §VR-ABR-WAN-DROP
    struct short_frame_t {
      uint32_t frame;
      steady::time_point tx;  ///< 送出的時刻
      double share;           ///< 收到幾成
      double cap_kbps;        ///< 換算成影像碼率的線路容量
      bool tail;              ///< 缺的大多在尾巴
    };
    std::vector<short_frame_t> wan_short_;
    std::deque<std::pair<steady::time_point, int>> wan_rate_hist_;
    steady::time_point wan_short_since_ {};     ///< 這一段連續收不齊從哪一幀開始（送出時刻）
    steady::time_point wan_short_tx_ {};        ///< 最新一張收不齊的幀的送出時刻
    int wan_short_cap_kbps_ = 0;                ///< 只在 on_short_frame 呼叫 trigger_cut 的期間 > 0
    steady::time_point wan_short_last_ {};
    steady::time_point wan_short_cut_at_ {};
    steady::time_point wan_drop_cut_at_ {};     ///< 最近一次照收到的比例降碼（不會因為中間乾淨過而清掉）
    double wan_short_share_ = 0.0;              ///< 那一刀當時收到幾成
    // §VR-ABR-WAN-LOSS
    bool wan_short_queueing_ = false;           ///< 正在排的 frame-drop 那一刀有沒有排隊的證據（只在 on_short_frame 呼叫 trigger_cut 時有效）
    steady::time_point wan_queue_seen_ {};      ///< 最近一次量到常駐佇列 ≥ k_wan_queue_busy_ms
    int wan_deep_run_ = 0;                      ///< 連續幾筆回報收得比送的少一成以上（不含斷訊）
    int wan_deeper_run_ = 0;                    ///< 連續幾筆回報收到不到送出的七成（不含斷訊）
    int wan_proven_kbps_ = 0;                   ///< 確認過送得動的碼率（0＝還沒有）
    steady::time_point wan_proven_at_ {};
    steady::time_point wan_disturb_at_ {};      ///< 最近一次丟包、補包的時刻（解碼負載的回報用）
    int wan_loss_skips_ = 0;
    int wan_decode_skips_ = 0;
    int wan_floor_learns_ = 0;
    // §VR-ABR-LAN-LOSS
    int lan_proven_kbps_ = 0;                   ///< 區網規則下確認過送得動的碼率（0＝還沒有）
    steady::time_point lan_proven_at_ {};
    int lan_loss_skips_ = 0;                    ///< 已經在保底以下而沒降的丟包刀
    int lan_floor_drops_ = 0;                   ///< 在保底以下又因為排隊降碼、保底跟著往下修的次數
    // §VR-ABR-UNDERUSE-1214
    int lan_ramp_proven_kbps_ = 0;              ///< 快爬用的確認值（確認時送出量也夠，見 update_lan_proven）
    steady::time_point lan_ramp_proven_at_ {};
    steady::time_point lan_load_low_at_ {};     ///< 送出量不夠（或沒有速率）的最後時刻（見 update_lan_proven）
    steady::time_point lan_proven_ramp_at_ {};  ///< 最後一次快爬（ramp-proven）的時刻
    int lan_proven_ramps_ = 0;                  ///< 快爬的步數
    int lan_proven_ramp_fails_ = 0;             ///< 快爬後馬上有延遲刀、確認過的碼率往下修的次數
    // §VR-ABR-WAN-FEEL
    struct feel_loss_t {
      steady::time_point at;
      int ms;      ///< 這個視窗多長
      double pct;  ///< 缺的封包佔影像封包的比例
    };
    std::deque<feel_loss_t> feel_loss_;         ///< 最近 k_wan_feel_trial 的各個視窗
    double feel_loss_pct_ = 0.0;                ///< 最近 k_wan_feel_window 的加權平均
    double feel_slow_pct_ = 0.0;                ///< 慢速平均（時間常數 20 秒）
    bool feel_slow_seeded_ = false;
    steady::time_point feel_block_since_ {};    ///< 缺包比例從什麼時候起偏高（空＝沒有）
    bool feel_block_related_ = false;           ///< 偏高之前碼率剛往上加過
    std::deque<std::pair<steady::time_point, double>> feel_rtt_;  ///< 最近 k_wan_feel_rtt_window 的往返時間
    double feel_rtt_floor_ms_ = 0.0;            ///< 這一場往返時間 3 秒中位數的最低值（每秒往上放 0.02 ms；0＝還沒有）
    double feel_rtt_excess_ms_ = 0.0;           ///< 中位數比最低值高多少
    steady::time_point feel_rtt_since_ {};      ///< 從什麼時候起一直高（空＝沒有）
    std::chrono::seconds feel_rtt_wait_ = k_wan_feel_rtt_cut;
    feel_e feel_trial_ = feel_e::none;          ///< 進行中的試驗是哪一條觸發的
    steady::time_point feel_trial_at_ {};
    bool feel_by_hitch_ = false;                ///< 這一刀只因為次數偏高而試（缺包比例沒有到門檻）
    double feel_pre_ = 0.0;                     ///< 降前的量（% 或 ms）
    double feel_post_ = 0.0;
    int feel_pre_kbps_ = 0;
    int feel_pre_send_kbps_ = 0;                ///< 降前的線上流量（0＝不知道）
    int feel_ref_kbps_ = 0;                     ///< 上一次有效的那一刀降前的碼率（0＝沒有）
    steady::time_point feel_ref_until_ {};
    int feel_cap_kbps_ = 0;
    steady::time_point feel_cap_until_ {};
    steady::time_point feel_next_ {};           ///< 這之前不再降
    double feel_base_pct_ = 0.0;                ///< 判定跟碼率無關的缺包比例（門檻往上加這麼多；慢慢衰減）
    steady::time_point feel_base_at_ {};
    int feel_kept_kbps_ = 0;                    ///< 上一次判成有效的那一刀降到多少（0＝沒有）
    int feel_kept_from_kbps_ = 0;               ///< 那一刀降前的碼率
    double feel_kept_pre_ = 0.0;                ///< 那一刀降前的缺包比例
    steady::time_point feel_kept_until_ {};
    int feel_cuts_ = 0;
    int feel_reverts_ = 0;
    int feel_event_ = 0;
    // §VR-ABR-WAN-HITCH
    struct hitch_t {
      steady::time_point at;
      int ms;      ///< 這個視窗多長
      int frames;  ///< 要等補包或救不回的幀數
      int kbps;      ///< 當時的碼率
      bool settled;  ///< 換碼率已經過了 k_wan_climb_settle（次數全是這個碼率的）
    };
    std::deque<hitch_t> hitch_;                 ///< 最近 k_wan_climb_ref 的各個視窗
    double hitch_rate_ = 0.0;                   ///< 最近 k_wan_feel_window 每秒幾張（沒有樣本＝−1）
    double hitch_base_ = 0.0;                   ///< 判定跟碼率無關的次數（門檻往上加這麼多；慢慢衰減）
    steady::time_point hitch_base_at_ {};
    steady::time_point hitch_block_since_ {};   ///< 從什麼時候起偏高（空＝沒有）
    bool hitch_block_related_ = false;          ///< 擋之前 10 秒內碼率剛往上加過（還沒有證據時先往下試）
    double hitch_pre_ = -1.0;                   ///< 進行中／最近一次 loss-feel 試驗降前的次數（−1＝沒有量到）
    double hitch_post_ = -1.0;
    double feel_kept_hitch_pre_ = -1.0;         ///< 上一刀是靠次數判成有效的：降前的次數（−1＝不是）
    int hitch_unrelated_run_ = 0;               ///< 連續幾次試驗判成「次數跟碼率無關」
    // §VR-ABR-WAN-CLIMB
    int climb_to_kbps_ = 0;                     ///< 正在試的碼率（0＝沒有在試）
    int climb_prev_kbps_ = 0;                   ///< 這一步之前的碼率
    int climb_from_kbps_ = 0;                   ///< 這一輪從哪裡開始（參考值在這裡量的）
    steady::time_point climb_at_ {};            ///< 這一步開始的時刻
    int climb_frames_ = 0;                      ///< 這一步安定之後的次數與秒數
    double climb_secs_ = 0.0;
    int climb_lost_ = 0;                        ///< 這一步裡救不回的事件數
    hitch_evidence_t climb_ev_;                 ///< 這一輪（參考值＋每一步）的證據
    double climb_ref_ = 0.0;                    ///< 參考值（每秒幾次）
    double climb_ref_repair_pct_ = 0.0;         ///< 試之前的補包量（佔影像封包的 %）
    double climb_own_ = 0.0;                    ///< 記成線路本來就有的每秒次數（0＝沒有）
    steady::time_point climb_own_at_ {};
    int climb_ok_kbps_ = 0;                     ///< 試過、次數沒有變多的碼率（0＝沒有）
    int climb_fail_kbps_ = 0;                   ///< 上次失敗的碼率（0＝沒有）
    steady::time_point climb_fail_at_ {};
    std::chrono::seconds climb_wait_ = k_wan_climb_wait;
    int climb_full_kbps_ = 0;                   ///< 上次送不動的碼率（0＝沒有）；過了它步幅才恢復
    double climb_ratio_ = k_wan_climb_step;
    steady::time_point climb_rest_since_ {};    ///< 上一輪結束、或上次因為塞車降碼的時刻（之後要再等 k_wan_climb_wait）
    int hitch_level_kbps_ = 0;                  ///< 最近一次換到的碼率與時刻（之後 2 秒的次數不拿來比）
    steady::time_point hitch_level_at_ {};
    steady::time_point wan_lost_at_ {};         ///< 最近一次有幀救不回來
    int climb_passes_ = 0;
    int climb_fails_ = 0;
    std::optional<climb_event_t> climb_event_;
    // §VR-ABR-WAN-CEIL
    bool hitch_slow_ = false;                   ///< 次數到了放慢的門檻（有遲滯）
    int stream_fps_ = 0;                        ///< 每秒實際送出的幀數（0＝不知道）
    int wan_low_kbps_ = 0;                      ///< §VR-ABR-WAN-LOW：最近一個 15 Mbps 以下的容量類塞車點（0＝沒有或已歸零）
    int wan_low_hits_ = 0;                      ///< 同一個低碼率塞車點（0.80～1.25 倍內）連續新事件次數
    steady::time_point wan_low_at_ {};          ///< 最近一次記低碼率塞車點的時刻（slow-low 的 30 秒從這裡算）
    steady::time_point wan_idle_at_ {};         ///< 最近一次看到閒置的時刻（update_stable 的安靜期不能跨過閒置）
    int wan_trouble_kbps_ = 0;                  ///< 上界：最近一次出事時的碼率（0＝沒有）
    steady::time_point wan_trouble_at_ {};
    std::chrono::seconds wan_trouble_quiet_ = k_wan_trouble_quiet;  ///< 出事後多久才開始加快試探
    int wan_trouble_episode_kbps_ = 0;          ///< 這一次出事（5 秒內的連刀算一次）開始時的碼率
    int wan_troubles_ = 0;
    bool wan_probe_done_ = false;               ///< 開場的探頂結束了（出過事、或為體感降過）
    // §VR-ABR-WAN-CEIL2
    int feel_band_kbps_ = 0;                    ///< 上一刀判成有效的體感刀，降前的碼率（0＝沒有）
    int feel_band_post_kbps_ = 0;               ///< 那一刀降到哪裡
    steady::time_point feel_band_at_ {};
    int wan_feel_troubles_ = 0;                 ///< 同一個碼率帶累積兩次體感刀、記進上界的次數
    std::deque<std::pair<steady::time_point, int>> held_hist_;  ///< 最近 k_wan_held_window 套用過的碼率（每秒最多一筆）
    int wan_held_kbps_ = 0;                     ///< 最近撐住 k_wan_held_window 以上的碼率（0＝沒有）
    steady::time_point wan_held_at_ {};

    // §RATE-UNIFIED 第 0 期
    steady::time_point repair_tight_until_ {};  ///< 這之前補包量算大（停止回升）
    steady::time_point last_repair_time_ {};
    double repair_floor_pct_ = 0.0;             ///< 補包比例的慢速平均（這條線路平常的量）
    double repair_accept_pct_ = 0.0;            ///< 審查 11-21：判定跟碼率無關時接受的量（不夾 10）；只往下跟
    double last_repair_pct_ = 0.0;
    bool repair_tight_reported_ = false;
    struct repair_sample_t {
      steady::time_point at;
      double pct;
    };
    std::deque<repair_sample_t> repair_recent_;  ///< 最近 k_fast_repair_window 的各筆補包比例
    double repair_mean_pct_ = 0.0;
    steady::time_point repair_since_ {};         ///< 這一段擋回升（或重新計時）的起點
    double repair_first_sum_ = 0.0;             ///< 起點後頭 3 秒各筆的和／筆數
    int repair_first_n_ = 0;
    int repair_entry_kbps_ = 0;                  ///< 起點時的 applied
    bool repair_related_ = false;                ///< 起點前 10 秒內碼率剛往上加過
    std::chrono::seconds repair_judge_ = k_fast_repair_judge;
    std::chrono::seconds repair_judge_related_ = k_fast_repair_judge_related;
    bool repair_released_by_judge_ = false;
    int repair_unrelated_releases_ = 0;
    bool owd_floor_valid_ = false;
    double owd_floor_ms_ = 0.0;                 ///< 這一場單向延遲的最低值（和 owd_recent_ 同一個平移後的刻度）
    double last_rtt_severe_owd_excess_ms_ = -1.0;
    int rtt_severe_cuts_ = 0;
    int rtt_severe_skips_ = 0;
  };

}  // namespace vr::abr
