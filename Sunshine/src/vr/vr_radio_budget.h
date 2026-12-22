/**
 * @file src/vr/vr_radio_budget.h
 * @brief §VR-RADIO-BUDGET-1214：頭盔同一顆無線電上、影像兩條都送（全複製）時，兩條合計的線上預算（純邏輯，單元測試直接 include）。
 *
 * 背景（使用者 12-14 決定）：轉接器那條在的時候影像兩條都送（§VR-ML-ADAPTER-1214、§VR-LINKCAP-DUP-1214），兩條互補；
 * 但兩份影像走同一顆無線電，空中的總量＝2 ×（編碼碼率 ×（1＋FEC）＋封包標頭）。12-14 實測：
 *   - 08:32:01～08:32:13 兩條各 117～168 Mbps（合計約 230～330）：L1 送達率 89%、救不回的幀連發、補送的 IDR 也掉，
 *     控制器一路砍到 20 Mbps；
 *   - 08:33:01～08:33:21 上限已是 75000，但 FEC 升到 30～40%，每條實送 97.5 Mbps（合計約 195）：L1 送達率 69～74%、
 *     往返 363～389 ms——只限編碼碼率在 75 的話，FEC 一升線上量照樣回到出事的水準；
 *   - 08:34:10～08:34:20 每條 84～85 Mbps（合計約 170）乾淨；08:34:30 同樣量 L1 往返 482 ms（邊緣）；
 *   - 08:34:58 每條約 133 Mbps：上行空檔 84 ms、連發 IDR；
 *   - 07:13 只走一條 75～90 Mbps 沒有這種段落（Steam 的參考量：家用約 216＋轉接器 133，只供參考）。
 * 所以預算用「線上量」（含 FEC 與標頭）算，換成編碼上限時除掉當下的 FEC 比例；兩條合計，不是每條各自。
 *
 * 規則：
 *   1. 套用條件：同一顆無線電上（link_in_t::shared_radio）活著、在送影像、沒被停送的連線 ≥ 2 條，而且 hub 不是
 *      「同一顆無線電只走一條」（radio_single）。份數 n＝這些連線的條數。不成立（停送一條＝§VR-LINKCAP-HOLD、退回只走一條＝
 *      radio_dual_t、轉接器不在）時不設限（回傳 max_kbps），回到單條的規則（§VR-LINKCAP）；預算凍結在原值，回到全複製時接著用，
 *      不重設成起始值。
 *      例外：hub 自己短暫暫停一條（飽和偵測暫停、探測中；不是 held、不是 radio_single）時前 k_pause_keep 照兩份夾住，
 *      之後不設限；狀態一律延續、照樣結算但不降（§VR-RADIO-BUDGET-STICKY-1214，見下）——那條幾秒後就回來，不設限的話控制器的
 *      outage 拉回會在剛出事之後跳回高碼率。
 *   2. 編碼上限＝預算 ÷ n ÷（(1＋FEC%) × k_overhead）。呼叫端取 min(使用者上限, §VR-LINKCAP, 這個)，交給控制器（ABR-FAST）
 *      當上限；控制器自己的降碼／outage 拉回都被這個上限夾住（vr_abr_fast.h effective_cap_kbps、on_outage_restored），
 *      上限夾住（reason=cap）不算控制器降碼（不加 cuts_count_），§VR-LINKCAP 不會因為預算降而以為「控制器降過碼」。
 *   3. 每 1 秒結算一個視窗（用 now 的差值，不數呼叫次數；呼叫端有 ping-tick／fast-loss／enet-fec 多種來源）：
 *        輕微訊號：上行空檔 ≥ k_gap_mild_ms、任一條送達率 < k_deliv_mild_pct、救不回的幀、缺包 ≥ k_loss_pct
 *        嚴重訊號：上行空檔 ≥ k_gap_severe_ms、任一條送達率 < k_deliv_severe_pct、任一條往返比最快那條多出 ≥ k_rtt_severe_ms、
 *                  或同一秒有兩個以上輕微訊號（08:32:13：L1 89%＋救不回的幀）
 *      快速降：嚴重的一秒、或最近 k_ring 秒裡 k_ring_trip 秒不好（成串）→ 預算 × k_cut_factor（不低於 k_min_kbps），
 *              之後 k_cut_cooldown 內不再降（同一串事件不連砍），視窗紀錄清空。
 *              （§VR-RADIO-BUDGET-SETTLE-1214：改成上一刀驗證出結果前都不砍、開場暫態不砍，見下）
 *      慢慢加：連續乾淨、而且控制器頂在這個上限（applied ≥ 上限 × k_press_ratio、實際送出 ≥ 上限 × k_loaded_ratio）累積滿
 *              need 秒 → 預算 ＋max(預算 × k_raise_frac, k_raise_min_kbps)。不好的一秒把乾淨時間歸零；沒頂到上限時暫停累積。
 *      遲滯：加了之後 k_quick_fail 內又被降＝加失敗，need 加倍（20 → 40 → 80 → 160 s）；k_backoff_reset 沒再降才回 20 s。
 *      （§VR-RADIO-BUDGET-SETTLE-1214：「連續乾淨」改成「最近 need 秒的壞秒比例」，見下）
 *   4. 和 radio_dual_t（hub 的退回只走一條）的先後：radio_dual_t 要 10 秒裡 6 秒不好才退回；這裡嚴重的一秒或 5 秒裡 2 秒就降，
 *      所以預算先動。預算降到 k_min_kbps 還不行時，radio_dual_t 照舊退回只走一條（最後手段）。
 *
 * §VR-RADIO-BUDGET-STICKY-1214（12-14 真頭盔 a3／b3 之後）：
 *   - 轉接器那條被 hub 暫停／恢復（每 10～20 秒一次）不再讓預算 off／on 抖動：預算、乾淨時間、冷卻、遲滯都延續；
 *     暫停期間（只扛一份）照樣每秒結算，乾淨又頂到「兩份時的每份上限」就累積乾淨時間，不好的秒只歸零乾淨時間、不降預算。
 *     含只扛一份秒數的乾淨時間最多加回 k_start_kbps；超過要兩條都送、頂到上限時乾淨滿 need 秒。
 *     預算低於 k_start_kbps 時乾淨就累積、不要求頂到上限（回升到證明過的水準；b3 控制器停在 17～22 Mbps，原規則一秒都不算）。
 *   - 被 hub 暫停又放行的那條，放行後 k_rejoin_grace 內不拿它的送達率／往返來判（那是它自己送不動，hub 會再暫停它）。
 *   - 0／1 之間的 on／off 要維持 k_state_log_hold 才印；每 10 秒行帶兩條都送的秒數與切換次數。
 *   - 跟 hub 的飽和偵測（vr_multilink_logic.h saturation_t）：判定看「1 秒 ≥ 24 批、≥ 40% 沒在期限內送完」，跟碼率高低沒有直接關係
 *     （b3 在每份 17～25 Mbps 時照樣 1～4 s 內就被判送不動），預算不會讓它更容易觸發。互相影響的是恢復：預算下限在 FEC 40% 時
 *     每份 27739、控制器自己又降到 17～25 Mbps，每批不到 32 個封包、探測量不出速率，每次都 2 s 後盲目放行又失敗，
 *     固定約 11 秒一輪。修在 vr_multilink（probe_blind_wait_ns：盲目放行記放行時刻、快速失敗累加 strikes、等待 2 → 8 → 32 s）。
 *
 * §VR-RADIO-BUDGET-EVIDENCE-1214（12-14 熱點對照 apon／apoff 之後）：
 *   熱點關掉、只走家用一條時照樣有送達率 73～89% 的秒與 100～649 ms 的往返尖峰（路由器／空中），不是兩份影像造成的；
 *   但預算每場 30～100 秒就被這種秒壓到下限、升不回來。實際 log（apon_s2／apon_d2）的五刀：
 *     - 11:24:31、11:35:23、11:35:29 只有 L2 差（79～89%、+103～279 ms），控制器自己停在 29835～33413，兩份上線量約
 *       86～97 Mbps，遠低於 160000 的預算——新上限 38834 還在 applied 之上，這一刀線上量根本沒變；
 *     - 降完 0.3～1 秒 hub 就暫停轉接器，降後多半只扛一份，「變好」是 L2 停了；
 *     - 11:25:31、11:26:41 L1 在 L2 放行之前就變差（hub 沒有好連線時提早放行 L2），兩條都送的頭一秒繼承單條的壞狀況；
 *     - d2 降到 80000 之後兩條都送的 10 秒照樣 bad 2/9（L1 送達率 68%、往返 +136 ms）。
 *   權衡兩種做法：
 *     (A) 只認指向無線電擁塞的訊號（兩條同一秒一起變差、上行空檔）才降：08:32 那種真的過載，先壞的是家用那條（路由器還有別的
 *         裝置搶），只看兩條一起會漏掉；
 *     (B) 降了之後驗證：不依賴歸因，但每一刀錯了要付 10 幾秒的低碼率，而且降後常常只扛一份、要小心不把「L2 停了」當成有效。
 *   採用 B 為主、A 當遲滯期間的例外，再加一個便宜的前置條件：
 *   1. 綁得住才降：最近 k_ring 個兩條都送的秒裡兩份實際上線量 < 預算 × k_bind_ratio 時不降（預算不是限制它們的東西，降了也
 *      不會少送一個位元組）。上面前三刀都會被擋下（log「not cut (…)」）。
 *   2. 驗證：連續幾刀當成一串，基準是這串開始前的預算與最近 k_verify_pre_windows 個兩條都送的秒。最後一刀過 k_verify_settle 後，
 *      降後的秒分「兩條都送」與「只扛一份」兩堆：兩條都送的湊滿 k_verify_dual_windows 時，壞秒比例 ≤ 20% 且不超過降前一半＝有效、
 *      保留；否則回復。只扛一份的秒（最後一次兩條都送之後 k_verify_single_settle 才算，避開過載餘波）湊滿 k_verify_single_windows 而壞秒 ≥ 30%
 *      ＝只扛一份也一樣壞、不是量太大，回復（間接證據，不進遲滯）。最後一刀之後
 *      k_verify_timeout 還湊不齊＝沒證明有效，回復但不進遲滯。回復時連同那串造成的 need_ 加倍與 last_cut_ 一起還原。
 *      驗證中不加（乾淨時間照樣累積）。
 *   3. 遲滯（只有「兩條都送、降了壞秒沒變少」才進）：回復之後 k_suppress_base（連續回復加倍、封頂 k_suppress_max）內只有強證據可以降——綁得住而且兩條同一秒一起
 *      變差、或上行空檔 ≥ k_gap_severe_ms（08:34:58）；被回復的那串本身就有強證據時，連強證據也擋。驗證有效一次就歸零。
 *
 * §VR-RADIO-BUDGET-SETTLE-1214（12-14 17:00～17:07 真頭盔 abr_s／abr_d 之後）：
 *   兩場的穩態都是「約每 10 秒有 1 秒被判成 bad」（多半是熱點那條往返 +30～65 ms 或送達率 89～93%，家用那條 99～100%），
 *   而且這個比率和送出量無關（abr_s 每份 70 Mbps、abr_d 降到 40 Mbps 都一樣）。abr_s 開場被砍兩次、驗證都判「沒用」還原，對；
 *   abr_d 錯在三處：第一刀還在驗證就砍第二刀（160 → 112 → 80）；驗證拿開場暫態的「降前 2/10」對「降後 0/8」判成有幫助；
 *   升速要連續 20 秒全乾淨，10% 的雜訊讓計數一直歸零，3 分鐘只升兩次 8%。改成：
 *   1. 一次只砍一刀（a）：上一刀的驗證還沒出結果時不砍（log「not cut (…): the last cut is still being checked」）。真壅塞一刀不夠時，
 *      由驗證接著砍（見 4.），不是靠冷卻時間連砍。
 *   2. 開場暫態不砍（b）：影像開始流動（兩條都送、一份送出量 ≥ k_flow_kbps；量不到時兩條都送 k_flow_fallback 後當成開始）後的
 *      前 k_settle 不砍，這段的秒也不進成串計數、不當降前基準、不算升速。理由：abr_d 預算 17:04:28 開啟時遊戲還沒起來
 *      （送出 1.2 Mbps），17:04:34 才開始擷取；之後 IDR、client 緩衝補滿、FEC 與送達率結算、遊戲載入在 10～15 秒內疊在一起
 *      （17:04:38～47 bad 3/9），17:04:48 以後就回到每 10 秒 1 秒。這段的壞秒和預算無關，砍下去驗證時又會被暫態剛好結束騙成「有幫助」。
 *      只在這一場第一次算；hub 暫停又放行（每 10～20 秒一次）、停送後回來都不重新起算（放行有 k_rejoin_grace）。
 *   3. 升速看比率（c）：最近 need 秒（20 → 40 → 80 → 160）裡算數的秒（頂在上限，或預算低於起始值）的壞秒 ≤ 10%（預算低於起始值，
 *      回到證明過的水準）或 ≤ 5%（起始值以上，沒證明過的量，要求嚴一點），而且窗口要湊滿 need 秒。升完、砍完、保留時清窗口
 *      （速率維持每 need 秒最多 8%）。clean_s() 是窗口裡的好秒數（壞秒超過容許時回 0）。
 *   4. 驗證不對稱（d）：還原快、保留慢。
 *      - 降後兩條都送的秒前 k_verify_early_windows 秒有 k_verify_early_bad 秒壞＝明顯沒用；
 *      - 湊滿 k_verify_dual_windows（8）秒時判一次：不像有幫助就判沒用（abr_s 的時序不變）；
 *      - 看起來有幫助的要湊滿 k_verify_keep_windows（16）秒、而且仍成立才保留。
 *      「有幫助」分兩種證據：
 *        強證據的一串（觸發那一秒兩條一起變差、或綁得住的長空檔）：降後壞秒比例 ≤ 20%，而且「兩條一起變差／長空檔」沒有再出現。
 *          不比總壞秒比例：只有單條的輕微秒是和送出量無關的雜訊，降前 2/10 對降後 1/8 會把真壅塞的那刀判成沒用；
 *        弱證據的一串（只有單條變差）：降後壞秒比例 ≤ 20%、嚴格小於降前一半，而且降前的壞秒比「照降後比例推算的雜訊」多
 *          k_verify_weak_excess 秒以上——觸發條件本身就保證降前有 2 個壞秒（選樣偏差），10% 雜訊下 2/10 對 0/8 是常態，不能當證據。
 *      「沒用」時：強證據的一串在「明顯沒用」或「兩條一起變差／長空檔又出現」而且還沒到下限時，接著再砍一刀（真壅塞一刀不夠）；
 *        其他情況還原＋遲滯。
 *      - 開場暫態的秒不進降前基準（2.）。
 *   5. 保留後再驗一次（c 後半）：弱證據的一串保留時是「暫定」。升速條件第一次成立時（降下後的穩態也只剩 ≤10% 的雜訊壞秒，
 *      跟降前的穩態一樣），直接回到這串開始前的預算再驗一次（一步回去，不是每 20 秒 8% 爬好幾分鐘）。
 *      強證據的一串保留＝兩條一起變差／長空檔在降下後消失了（真壅塞：兩條同時掉、砍下去就沒了），確定、照 8% 慢慢升。
 *      回去後 k_quick_fail 內又被砍，那一串保留就是確定的（不再快回，避免在真壅塞上來回試）；而且照舊 need 加倍。
 *
 * §VR-UPLINK-DELAY（2026-12-22 頭盔回歸 V-2）：頭盔往 host 的方向突然慢 250 ms、影像完全沒事，這裡連砍三刀到一半。
 *   三個訊號都被上行污染：送達率（回報晚到，79%）、往返時間（+252 ms）、上行空檔（251 ms）。前兩個在來源扣掉
 *   （vr_multilink_logic.h delivery_t、uplink_delay_t），傳進來的就是影像方向的。上行空檔改成對照逐幀的單向延遲：
 *   空檔前後的影像都準時到（這一秒與上一秒的峰值 < k_down_ok_ms、樣本夠）＝無線電沒塞住，只算輕微（一次不砍；
 *   5 秒裡兩次照樣成串），也不當「同一顆無線電」的強證據。單向延遲不知道時照舊當嚴重。
 *   空檔量到之後多等 k_gap_settle 才結算：蓋住空檔那段的單向延遲跟著上行一起晚到。
 *
 * §VR-RADIO-BUDGET-CLIMB（2026-12-22 頭盔回歸 V-1b）：30 秒的外來干擾（兩條各隨機丟 1/3）讓預算連砍三刀到下限，干擾停了之後
 *   第三刀被判成「有幫助」而確定保留；同一串的每一刀又各讓 need 加倍（20 → 160 s），兩份各約 28 Mbps 要停好幾分鐘。改成：
 *   1. need 加倍只看一串的第一刀（「加了之後很快又壞」講的是那次加速，不是後面的再砍）；
 *   2. 砍過兩刀以上才好的一串：前面的刀已經證明「少送也一樣壞」，最後變好多半是干擾自己停了。保留後 need 回到起始值，每滿足一次
 *      升速條件就收回一刀（÷ k_cut_factor），直到這串開始前的預算；途中再被砍就結束，回到慢慢升。一刀就好的（真壅塞）不變。
 *
 * 參數理由：
 *   - 起始 160000（每份約 80 Mbps 線上量）：07:13 只走一條 75～90 Mbps 乾淨、08:34:10～20 兩條合計約 170 乾淨；
 *     使用者建議合計約 150～180。下限 80000（每份 40）：再低畫質掉得比只走一條多，交給 radio_dual_t 退回只走一條。
 *   - k_overhead 1.03：封包標頭約 2～3%。AV1 的實際平均約是目標的 92%（NVENC 行 178987 → 164208），所以 08:34:10 的
 *     84～85 Mbps ≈ 75000 × 0.92 × 1.2 × 1.03；換算時沒扣這 8%，實際線上量會比預算低一點（偏保守）。
 *   - 空檔 50 ms＝radio_dual_t 的 kRadioDualStallMs（只走一條時 21 ms、偶發 44 ms）；80 ms 是 12-07 兩條都送 56～92 與
 *     08:34:58 的 84 ms。送達率 90／80 同 §VR-LINKCAP 的變差／很差。往返 100 ms 同 k_poor_rtt_excess_ms（12-14 單一取樣的
 *     37～54 ms 尖峰不算；壞段是 360～480 ms）。
 *   - × 0.7：一次降到 08:34:10 乾淨的水準附近（合計 230 → 160 → 112）；加 8%（至少 8 Mbps）× 每 20 s 乾淨，約 2 分鐘才
 *     回升 50%，比降慢一個數量級（遲滯）。冷卻 2 s：控制器在 cap 降時立刻夾下去，FEC 回落與送達率結算要 1～2 s。
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <format>
#include <span>
#include <string>
#include <vector>

// local includes
#include "vr_link_cap_policy.h"

namespace vr::radiobudget {
  using steady = std::chrono::steady_clock;
  using link_in_t = ::vr::linkcap::link_in_t;

  constexpr int k_start_kbps = 160000;  ///< 起始預算（兩條合計的線上量）
  constexpr int k_min_kbps = 80000;  ///< 預算下限
  constexpr int k_max_kbps = 600000;  ///< 預算上限（只是防溢位；實際由 max_kbps 換算的「不必再加」擋住）
  constexpr double k_overhead = 1.03;  ///< FEC 之外的封包標頭
  constexpr double k_cut_factor = 0.7;
  constexpr double k_raise_frac = 0.08;
  constexpr int k_raise_min_kbps = 8000;
  constexpr auto k_window = std::chrono::seconds(1);
  constexpr auto k_max_dt = std::chrono::milliseconds(1000);
  constexpr int k_ring = 5;  ///< 看最近幾個 1 秒視窗
  constexpr int k_ring_trip = 2;  ///< 其中幾個不好就降（成串）
  constexpr auto k_cut_cooldown = std::chrono::seconds(2);
  constexpr auto k_raise_base = std::chrono::seconds(20);
  constexpr auto k_raise_max = std::chrono::seconds(160);
  constexpr auto k_quick_fail = std::chrono::seconds(60);
  constexpr auto k_backoff_reset = std::chrono::seconds(300);
  constexpr auto k_log_every = std::chrono::seconds(10);
  /// hub 自己短暫暫停一條（不是停送）時照兩份夾住的時間：hub 的暫停至少 2 s，多留一倍
  constexpr auto k_pause_keep = std::chrono::seconds(5);
  /// §VR-RADIO-BUDGET-STICKY-1214：兩條都送／hub 暫停一條之間的切換，要維持這麼久才印 on／off（hub 的暫停 2～8 s＋放行等待）
  constexpr auto k_state_log_hold = std::chrono::seconds(10);
  /// §VR-RADIO-BUDGET-STICKY-1214：被 hub 暫停又放行的連線，放行後這段時間不拿它的送達率／往返來判（見 note_rejoins）
  constexpr auto k_rejoin_grace = std::chrono::seconds(3);
  constexpr auto k_rtt_bucket = std::chrono::seconds(30);
  constexpr int k_gap_mild_ms = 50;
  constexpr int k_gap_severe_ms = 80;
  constexpr int k_deliv_mild_pct = 90;
  constexpr int k_deliv_severe_pct = 80;
  constexpr double k_rtt_severe_ms = 100.0;
  // §VR-UPLINK-DELAY（見檔頭說明）
  constexpr double k_down_ok_ms = 50.0;  ///< 影像方向的單向延遲峰值低於這裡＝沒塞（同 k_fast_rtt_severe_owd_excess_ms）
  constexpr int k_down_min_frames = 40;  ///< 至少這麼多幀的樣本才算數（半速 45 fps 時一秒也有）
  constexpr auto k_gap_settle = std::chrono::milliseconds(200);
  constexpr float k_loss_pct = 1.0f;
  constexpr double k_press_ratio = 0.9;
  constexpr double k_loaded_ratio = 0.7;

  // §VR-RADIO-BUDGET-EVIDENCE-1214（見檔頭說明）
  /// 最近 k_ring 個兩條都送的秒裡，兩份實際上線量的最大值要到預算的這個比例，才算「預算綁得住」、才可以降
  constexpr double k_bind_ratio = 0.75;
  /// 降之後這段時間的結算不算「降後」（控制器夾下去、FEC 回落要 1～2 s；同冷卻）
  constexpr auto k_verify_settle = std::chrono::seconds(2);
  /// 降後要有這麼多個兩條都送的秒才比較降前／降後
  constexpr int k_verify_dual_windows = 8;
  /// 降後只扛一份的秒數到這麼多、其中壞秒比例 ≥ k_verify_single_bad：只扛一份也一樣壞＝不是量太大，直接回復
  constexpr int k_verify_single_windows = 5;
  constexpr double k_verify_single_bad = 0.3;
  /// 只扛一份的秒要在最後一次兩條都送之後這麼久才算（剛暫停那幾秒是過載的餘波：佇列、IDR、FEC 拉高、缺包回報延後；
  /// 12-14 rb4_d 12:22:38.9 暫停 L2，12:22:41.9～42.3 的救不回的幀／缺包 8.95% 還是同一串）
  constexpr auto k_verify_single_settle = std::chrono::seconds(5);
  /// 降後兩條都送的壞秒比例要 ≤ 這個、而且不超過降前的一半，才算有效
  constexpr double k_verify_ok_ratio = 0.2;
  /// 最後一刀之後這麼久還湊不齊證據：當成「沒證明有效」回復（不進遲滯）
  constexpr auto k_verify_timeout = std::chrono::seconds(45);
  /// 降前拿最近幾個兩條都送的秒當基準
  constexpr int k_verify_pre_windows = 10;
  /// 回復之後同類原因不再降的時間（連續回復加倍）
  constexpr auto k_suppress_base = std::chrono::seconds(60);
  constexpr auto k_suppress_max = std::chrono::seconds(240);
  /// 「降不了」的說明行最多這麼久印一次
  constexpr auto k_skip_log_every = std::chrono::seconds(10);

  // §VR-RADIO-BUDGET-SETTLE-1214（見檔頭說明）
  /// 影像開始流動後這麼久不砍、也不拿來當基準與升速（開場暫態；abr_d 17:04:34 起約 14 秒）
  constexpr auto k_settle = std::chrono::seconds(15);
  /// 一份送出量到這個值才算影像開始流動（abr_d 預算開啟時遊戲還沒起來，送出 1.2 Mbps）
  constexpr int k_flow_kbps = 5000;
  /// 送出量一直量不到（0＝不知道）時，兩條都送這麼久就當成影像開始流動
  constexpr auto k_flow_fallback = std::chrono::seconds(20);
  /// 降後兩條都送的秒湊滿這麼多才保留（k_verify_dual_windows 那時只先排除「不像有幫助」的）
  constexpr int k_verify_keep_windows = 16;
  /// 降後前這麼多個兩條都送的秒有 k_verify_early_bad 秒壞＝明顯沒用（10% 雜訊下 5 秒 4 壞的機率約 0.05%）
  constexpr int k_verify_early_windows = 5;
  constexpr int k_verify_early_bad = 4;
  /// 弱證據的一串：降前壞秒要比「照降後比例推算的雜訊」多這麼多秒才算有幫助（觸發條件本身就保證降前有 2 個壞秒）
  constexpr double k_verify_weak_excess = 2.5;
  /// 升速：窗口裡壞秒的容許比例（預算低於起始值／起始值以上）
  constexpr double k_raise_bad_frac_below = 0.10;
  constexpr double k_raise_bad_frac_above = 0.05;

  struct input_t {
    int max_kbps = 0;  ///< 其他規則之前的上限（使用者設定、FEC 份額、中繼規則之後）
    int applied_kbps = 0;  ///< 控制器目前的編碼碼率
    int send_kbps = 0;  ///< 實際送出量（一份；0＝不知道或不新鮮）
    int fec_pct = 0;  ///< 目前的 FEC 比例（%）
    bool radio_single = false;  ///< hub 在「同一顆無線電只走一條」
    int uplink_gap_ms = -1;  ///< 上一次呼叫以來 hub 量到的最長上行空檔（−1＝這段沒有量測）
    double down_delay_ms = -1.0;  ///< §VR-UPLINK-DELAY：上一次呼叫以來影像方向單向延遲的峰值（比最低值多出；−1＝沒有樣本）
    int down_frames = 0;  ///< 上面那個值的樣本數（幀）
    bool frame_lost = false;  ///< 上一次呼叫以來控制器記到救不回的幀
    float loss_pct = -1.0f;  ///< 這個視窗 client 回報的缺包比例（−1＝沒有量測）
  };

  struct result_t {
    int cap_kbps = 0;  ///< 這個政策給的編碼上限（沒套用時＝max_kbps）
    bool active = false;
    std::vector<std::string> events;  ///< 狀態改變（套用／不套用／降／加），呼叫端印成 [VIPLE-VR-RADIO-BUDGET]
    std::string line10s;  ///< 每 10 秒一行摘要（只在這一場有同一顆無線電的連線時）
  };

  class policy_t {
  public:
    result_t update(steady::time_point now, const input_t &in, std::span<const link_in_t> links) {
      result_t out;
      const steady::duration dt = last_ == steady::time_point {} ? steady::duration::zero() :
                                                                     std::clamp<steady::duration>(now - last_, steady::duration::zero(), k_max_dt);
      last_ = now;
      if (win_start_ == steady::time_point {}) {
        win_start_ = now;
      }
      if (log_at_ == steady::time_point {}) {
        log_at_ = now;
      }

      // 份數與往返時間的基準（同一顆無線電上的連線裡最低的近期最低值）
      int n = 0;
      bool any_radio = false;
      std::string held_ids;
      for (const auto &l : links) {
        if (!l.shared_radio) {
          continue;
        }
        any_radio = true;
        if (l.rtt_ms10 >= 0) {
          note_rtt(l.rtt_ms10 / 10.0, now);
        }
        if (l.alive && l.sending && !l.held) {
          ++n;
        } else if (l.held) {
          held_ids += std::format(" L{}", l.id);
        }
      }
      note_rejoins(now, links);
      any_radio_ = any_radio_ || any_radio;

      // §VR-RADIO-BUDGET-STICKY-1214：三種狀態
      //   dual      兩條以上在送（全複製）：設限、可以降也可以加；
      //   hub_pause 只是 hub 自己暫停／探測一條（「cannot keep up - video paused」、探測、量不出速率，不是停送、不是退回只走一條）：
      //             前 k_pause_keep 照兩份夾住，之後不設限；但預算、乾淨時間、冷卻、遲滯都延續，視窗照樣結算——乾淨又頂到
      //             兩份時的每份上限就累積乾淨時間（只扛一份還乾淨＝環境好），不好的秒只把乾淨時間歸零、不降預算；
      //   frozen    停送（§VR-LINKCAP-HOLD）、hub 退回只走一條（radio_dual_t）、沒有同一顆無線電：不設限、不結算、狀態凍結。
      // 12-14 b3：轉接器那條每 10～20 秒被 hub 暫停／恢復一次，原本每次 off／on 都把乾淨時間與視窗歸零（整場 clean 0/20、
      // on 13／off 12 次），降到下限就升不回來
      const bool dual = any_radio && !in.radio_single && n >= 2;
      const bool hub_pause = !dual && any_radio && !in.radio_single && held_ids.empty() && n >= 1;
      if (dual) {
        if (!dual_prev_ && last_dual_ != steady::time_point {} && now - last_dual_ >= k_ring * k_window) {
          ring_.clear();  // 隔了好幾秒才回到兩條：舊的不好秒數不跟新的湊成串
        }
        last_dual_ = now;
        copies_ = n;
      }
      if (dual != dual_prev_) {
        ++(dual ? sum_flips_on_ : sum_flips_off_);
        dual_prev_ = dual;
      }
      if (dual) {
        sum_dual_ += dt;
      }
      // hub 短暫暫停一條：這時 n 掉到 1，但那條幾秒後就回來、又是兩份；若這段不設限，控制器的 outage 拉回會跳到
      // 90 幾 Mbps，回來那一拍兩條各送一份高碼率（12-14 08:32:14.599 就在出事後緊接著發生）。所以前 k_pause_keep 照兩份夾住
      const bool keep = hub_pause && last_dual_ != steady::time_point {} && now - last_dual_ < k_pause_keep;
      const bool capped = dual || keep;
      if (!dual) {
        inactive_why_ = !any_radio      ? std::string("no links share the headset radio") :
                        in.radio_single ? std::string("hub fell back to one link on the shared radio") :
                        !held_ids.empty() ? std::format("muted by the quality policy:{}", held_ids) :
                                            std::format("only {} link carries video on the shared radio", n);
      }
      note_state(now, dual ? 0 : hub_pause ? 1 : 2, n, out);
      // §VR-RADIO-BUDGET-SETTLE-1214：影像開始流動的時刻（這一場只算一次），之後 k_settle 是開場暫態
      if (dual && first_dual_at_ == steady::time_point {}) {
        first_dual_at_ = now;
      }
      if (dual && flow_at_ == steady::time_point {} && (in.send_kbps >= k_flow_kbps || now - first_dual_at_ >= k_flow_fallback)) {
        flow_at_ = now;
        out.events.push_back(std::format("settle: video flowing on {} links ({} kbps per copy) - no cuts for the next {} s (start-up transient: IDR, client buffer, "
                                         "FEC and delivery settling, game loading); those seconds are not counted",
                                         n, in.send_kbps, std::chrono::duration_cast<std::chrono::seconds>(k_settle).count()));
      }

      if (dual || hub_pause) {
        // 這一拍的量測併進目前的視窗（hub_pause 也併：只扛一份時的狀況照樣結算，只是不降）
        win_.had_dual = win_.had_dual || dual;
        win_.gap_ms = std::max(win_.gap_ms, in.uplink_gap_ms);
        if (in.uplink_gap_ms >= k_gap_mild_ms) {
          gap_at_ = now;
        }
        win_.down_ms = std::max(win_.down_ms, in.down_delay_ms);
        win_.down_n += in.down_frames;
        win_.frame_lost = win_.frame_lost || in.frame_lost;
        win_.loss_pct = std::max(win_.loss_pct, in.loss_pct);
        for (const auto &l : links) {
          if (!l.shared_radio || !l.alive || !l.sending || l.held) {
            continue;
          }
          if (rejoining(l.id, now)) {
            win_.graced = true;
            continue;
          }
          bool link_bad = false;
          if (l.deliv_pct >= 0 && (win_.deliv_min < 0 || l.deliv_pct < win_.deliv_min)) {
            win_.deliv_min = l.deliv_pct;
            win_.deliv_id = l.id;
          }
          link_bad = l.deliv_pct >= 0 && l.deliv_pct < k_deliv_mild_pct;
          if (l.rtt_ms10 >= 0 && rtt_floor() >= 0.0) {
            const double ex = l.rtt_ms10 / 10.0 - rtt_floor();
            if (ex > win_.rtt_excess) {
              win_.rtt_excess = ex;
              win_.rtt_id = l.id;
            }
            link_bad = link_bad || ex >= k_rtt_severe_ms;
          }
          // §VR-RADIO-BUDGET-EVIDENCE-1214：這一秒各自變差的連線（兩條以上同時變差＝指向同一顆無線電的空中時間）
          if (dual && link_bad && std::find(win_.bad_ids.begin(), win_.bad_ids.end(), l.id) == win_.bad_ids.end()) {
            win_.bad_ids.push_back(l.id);
          }
        }
        // §VR-RADIO-BUDGET-EVIDENCE-1214：兩份實際上線量（送出量已含 FEC；不知道時用編碼碼率換算）
        if (dual) {
          const double one = in.send_kbps > 0 ? in.send_kbps * k_overhead : in.applied_kbps * (1.0 + std::clamp(in.fec_pct, 0, 200) / 100.0) * k_overhead;
          win_.load_kbps = std::max(win_.load_kbps, (int) (one * n));
        }
        // 10 秒摘要用的極值
        sum_.gap_ms = std::max(sum_.gap_ms, in.uplink_gap_ms);
        if (win_.deliv_min >= 0 && (sum_.deliv_min < 0 || win_.deliv_min < sum_.deliv_min)) {
          sum_.deliv_min = win_.deliv_min;
        }
        sum_.rtt_excess = std::max(sum_.rtt_excess, win_.rtt_excess);

        // 頂在上限：都跟「兩份時的每份上限」比（hub_pause 不設限時控制器可以超過它；沒到就不算撐得住兩份）
        const int cap_now = enc_cap(in);
        const bool pressing = cap_now < in.max_kbps && in.applied_kbps >= (int) (cap_now * k_press_ratio) && in.send_kbps > 0 &&
                              in.send_kbps >= (int) (cap_now * k_loaded_ratio);
        if (pressing) {
          win_.press_for += dt;
        }
        if (now - win_start_ >= k_window && (gap_at_ == steady::time_point {} || now - gap_at_ >= k_gap_settle)) {
          close_window(now, in, out);
        }
      } else {
        // frozen：這段的量測不算（停送／退回只走一條是別的規則的決定），預算與乾淨時間都不動
        win_ = window_t {};
        win_start_ = now;
        prev_down_ms_ = -1.0;
      }
      if (need_ > k_raise_base && last_cut_ != steady::time_point {} && now - last_cut_ >= k_backoff_reset) {
        need_ = k_raise_base;
      }
      // §VR-RADIO-BUDGET-EVIDENCE-1214：降後太久湊不齊證據（停送、退回只走一條、轉接器一直暫停）→ 沒證明有效，回復
      if (trial_ && now - last_cut_ >= k_verify_timeout) {
        verdict(now, in, out, true);
      }

      active_ = capped;
      out.active = capped;
      out.cap_kbps = capped ? enc_cap(in) : in.max_kbps;
      cap_ = out.cap_kbps;
      maybe_log(now, in, out);
      return out;
    }

    int budget_kbps() const { return budget_; }
    int cap_kbps() const { return cap_; }
    bool active() const { return active_; }
    int cuts() const { return cuts_; }
    int raises() const { return raises_; }
    long long need_s() const { return std::chrono::duration_cast<std::chrono::seconds>(need_).count(); }
    /// §VR-RADIO-BUDGET-SETTLE-1214：升速窗口裡的好秒數（壞秒超過容許時回 0）
    long long clean_s() const {
      const int b = raise_bad();
      return b > raise_allow() ? 0 : (long long) raise_win_.size() - b;
    }
    /// 其中兩條都送、頂在上限的好秒數
    long long clean_dual_s() const {
      long long c = 0;
      for (const auto &r : raise_win_) {
        c += r.proof ? 1 : 0;
      }
      return c;
    }
    int raise_bad() const {
      int b = 0;
      for (const auto &r : raise_win_) {
        b += r.bad ? 1 : 0;
      }
      return b;
    }
    /// 升速窗口容許的壞秒數（預算低於起始值 10%，起始值以上 5%）
    int raise_allow() const {
      return (int) (need_s() * (budget_ < k_start_kbps ? k_raise_bad_frac_below : k_raise_bad_frac_above) + 1e-6);
    }
    // §VR-RADIO-BUDGET-SETTLE-1214
    int skipped_checking() const { return skip_checking_; }
    bool settling(steady::time_point now) const { return flow_at_ == steady::time_point {} || now - flow_at_ < k_settle; }
    bool provisional() const { return probation_; }
    int restores() const { return restores_; }
    // §VR-RADIO-BUDGET-EVIDENCE-1214
    int reverts() const { return reverts_; }
    int kept() const { return kept_; }
    int skipped_unbound() const { return skip_unbound_; }
    int skipped_suppressed() const { return skip_suppressed_; }
    bool verifying() const { return trial_; }
    bool suppressed(steady::time_point now) const { return now < suppress_until_; }

    /// 預算換成一份的編碼上限（不超過 max_kbps）
    static int enc_cap_for(int budget_kbps, int copies, int fec_pct, int max_kbps) {
      const int n = std::max(1, copies);
      const double per_copy_wire = (double) budget_kbps / n;
      const double enc = per_copy_wire / ((1.0 + std::clamp(fec_pct, 0, 200) / 100.0) * k_overhead);
      return std::min(max_kbps, std::max(1000, (int) enc));
    }

  private:
    struct window_t {
      int gap_ms = -1;
      double down_ms = -1.0;  ///< §VR-UPLINK-DELAY
      int down_n = 0;
      int deliv_min = -1;
      int deliv_id = 0;
      double rtt_excess = 0.0;
      int rtt_id = 0;
      bool frame_lost = false;
      float loss_pct = -1.0f;
      steady::duration press_for {};
      bool had_dual = false;  ///< 這一秒裡有沒有兩條都在送的時候（只有這種秒可以降預算）
      bool graced = false;  ///< 這一秒有剛放行、還在寬限期的連線（它的送達率／往返沒算進來，不能當「兩份撐得住」的證明）
      std::vector<int> bad_ids;  ///< §VR-RADIO-BUDGET-EVIDENCE-1214：兩條都送時各自變差（送達率 < 90% 或往返多 ≥ 100 ms）的連線
      int load_kbps = 0;  ///< §VR-RADIO-BUDGET-EVIDENCE-1214：兩條都送時兩份的實際上線量（最大值）
    };

    /// §VR-RADIO-BUDGET-EVIDENCE-1214：結算過的每一秒（降前基準與「預算綁不綁得住」用）
    struct hist_t {
      bool bad = false;
      bool dual = false;
      int load_kbps = 0;
      int deliv_min = -1;
      int gap_ms = -1;
      bool radio_sig = false;  ///< §VR-RADIO-BUDGET-SETTLE-1214
    };

    /// 降前／降後的統計
    struct tally_t {
      int n = 0, bad = 0;
      int strong = 0;  ///< §VR-RADIO-BUDGET-SETTLE-1214：兩條同一秒一起變差、或上行空檔 ≥ k_gap_severe_ms 的秒
      int deliv_min = -1, gap_max = -1;

      void add(bool b, int deliv, int gap, bool st = false) {
        ++n;
        bad += b ? 1 : 0;
        strong += st ? 1 : 0;
        if (deliv >= 0 && (deliv_min < 0 || deliv < deliv_min)) {
          deliv_min = deliv;
        }
        gap_max = std::max(gap_max, gap);
      }

      double ratio() const { return n > 0 ? (double) bad / n : 0.0; }

      std::string str() const {
        return std::format("bad {}/{} s, delivery min {}, gap max {}, both links or long gap {} s", bad, n,
                           deliv_min < 0 ? std::string("-") : std::format("{}%", deliv_min), gap_max < 0 ? std::string("?") : std::format("{} ms", gap_max), strong);
      }
    };

    int enc_cap(const input_t &in) const {
      return enc_cap_for(budget_, copies_, in.fec_pct, in.max_kbps);
    }

    /// §VR-RADIO-BUDGET-STICKY-1214：記下每條連線（重新）開始送影像的時刻。被 hub 暫停又放行的那條，放行後前
    /// k_rejoin_grace 的送達率／往返是「這條自己送不動」（b3：放行時兩份合計才 35～50 Mbps，L1 送達率 35～79%、往返 +130～357 ms，
    /// 1～4 s 內 hub 就再把它暫停），不是無線電超過預算；這段不拿它的送達率／往返來判。上行空檔、救不回的幀、缺包照算。
    void note_rejoins(steady::time_point now, std::span<const link_in_t> links) {
      for (auto &r : rejoin_) {
        r.seen = false;
      }
      for (const auto &l : links) {
        if (!l.shared_radio || !l.alive || !l.sending || l.held) {
          continue;
        }
        bool found = false;
        for (auto &r : rejoin_) {
          if (r.id == l.id) {
            r.seen = found = true;
          }
        }
        if (!found) {
          // 這一場第一次出現的連線（開場兩條一起開始）不算重新加入：第一次放行沒有「剛才送不動」的前科
          const bool first = std::find(known_ids_.begin(), known_ids_.end(), l.id) == known_ids_.end();
          if (first) {
            known_ids_.push_back(l.id);
          }
          rejoin_.push_back({l.id, first ? steady::time_point {} : now, true});
        }
      }
      std::erase_if(rejoin_, [](const rejoin_t &r) {
        return !r.seen;
      });
    }

    bool rejoining(int id, steady::time_point now) const {
      for (const auto &r : rejoin_) {
        if (r.id == id) {
          return r.since != steady::time_point {} && now - r.since < k_rejoin_grace;
        }
      }
      return false;
    }

    /// §VR-RADIO-BUDGET-STICKY-1214：on／off 的 log 去抖動。kind：0＝兩條都送、1＝hub 自己暫停一條、2＝停送／退回只走一條／沒有同一顆無線電。
    /// 0 和 1 之間的切換要維持 k_state_log_hold 才印（hub 每 10～20 秒暫停／恢復一次，b3 印了 25 行）；跟 2 有關的切換是別的規則的
    /// 決定（它們自己有遲滯），立刻印。每 10 秒行帶這段期間實際切換的次數。
    void note_state(steady::time_point now, int kind, int n, result_t &out) {
      if (!have_shown_) {
        if (kind == 0) {
          have_shown_ = true;
          shown_kind_ = 0;
          reason_ = std::format("on: video on {} links of one radio", n);
          out.events.push_back(std::format("on: video on {} links of one radio - budget {} kbps on air in total ({} per copy)", n, budget_, budget_ / std::max(1, n)));
        }
        return;
      }
      const bool shown_on = shown_kind_ == 0;
      const bool now_on = kind == 0;
      if (kind == shown_kind_ || (kind != 2 && shown_kind_ != 2 && shown_on == now_on)) {
        pend_since_ = {};
        return;
      }
      const bool hard = kind == 2 || shown_kind_ == 2;
      if (!hard) {
        if (pend_since_ == steady::time_point {}) {
          pend_since_ = now;
        }
        if (now - pend_since_ < k_state_log_hold) {
          return;
        }
      }
      pend_since_ = {};
      shown_kind_ = kind;
      if (now_on) {
        reason_ = std::format("on: video on {} links of one radio", n);
        out.events.push_back(std::format("on: video on {} links of one radio - budget {} kbps on air in total ({} per copy), clean {}/{} s carried over", n, budget_,
                                         budget_ / std::max(1, n), clean_s(), need_s()));
      } else {
        out.events.push_back(std::format("off: {} - single-link rules{}, budget {} kbps kept for when both links carry again", inactive_why_,
                                         kind == 1 ? " (no extra cap after " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(k_pause_keep).count()) + " s)" : std::string(),
                                         budget_));
      }
    }

    void note_rtt(double ms, steady::time_point now) {
      if (bucket_at_ == steady::time_point {}) {
        bucket_at_ = now;
      } else if (now - bucket_at_ >= k_rtt_bucket) {
        min_prev_ = min_cur_;
        min_cur_ = -1.0;
        bucket_at_ = now;
      }
      if (min_cur_ < 0.0 || ms < min_cur_) {
        min_cur_ = ms;
      }
    }

    double rtt_floor() const {
      if (min_cur_ < 0.0) return min_prev_;
      if (min_prev_ < 0.0) return min_cur_;
      return std::min(min_cur_, min_prev_);
    }

    void close_window(steady::time_point now, const input_t &in, result_t &out) {
      const auto len = std::min<steady::duration>(now - win_start_, k_max_dt * 2);
      const bool dual_win = win_.had_dual;
      const bool dual_proof_win = dual_win && !win_.graced;
      std::vector<std::string> mild, severe;
      // §VR-UPLINK-DELAY：hub 每秒才交一次空檔，空檔可能落在上一個視窗，所以兩個視窗的峰值都要低
      const bool down_ok = win_.down_n >= k_down_min_frames && win_.down_ms >= 0.0 && win_.down_ms < k_down_ok_ms && prev_down_ms_ < k_down_ok_ms;
      prev_down_ms_ = win_.down_ms;
      const bool gap_radio = win_.gap_ms >= k_gap_severe_ms && !down_ok;  // 空檔指向無線電塞住（不是只有上行慢）
      if (win_.gap_ms >= k_gap_severe_ms && down_ok) {
        mild.push_back(std::format("uplink gap {} ms (video on time: +{:.0f} ms at most)", win_.gap_ms, win_.down_ms));
      } else if (win_.gap_ms >= k_gap_severe_ms) {
        severe.push_back(std::format("uplink gap {} ms", win_.gap_ms));
      } else if (win_.gap_ms >= k_gap_mild_ms) {
        mild.push_back(std::format("uplink gap {} ms", win_.gap_ms));
      }
      if (win_.deliv_min >= 0 && win_.deliv_min < k_deliv_severe_pct) {
        severe.push_back(std::format("L{} delivery {}%", win_.deliv_id, win_.deliv_min));
      } else if (win_.deliv_min >= 0 && win_.deliv_min < k_deliv_mild_pct) {
        mild.push_back(std::format("L{} delivery {}%", win_.deliv_id, win_.deliv_min));
      }
      if (win_.rtt_excess >= k_rtt_severe_ms) {
        severe.push_back(std::format("L{} rtt +{:.0f} ms", win_.rtt_id, win_.rtt_excess));
      }
      if (win_.frame_lost) {
        mild.push_back("a frame could not be recovered");
      }
      if (win_.loss_pct >= k_loss_pct) {
        mild.push_back(std::format("loss {:.1f}%", win_.loss_pct));
      }
      const bool is_severe = !severe.empty() || mild.size() >= 2;
      const bool bad = is_severe || !mild.empty();
      std::string what;
      for (const auto *v : {&severe, &mild}) {
        for (const auto &s : *v) {
          what += (what.empty() ? "" : ", ") + s;
        }
      }
      const bool pressed = win_.press_for * 2 >= len;  // 這一秒有一半以上頂在上限
      sum_bad_ += bad ? 1 : 0;
      ++sum_windows_;

      // §VR-RADIO-BUDGET-SETTLE-1214：開場暫態的秒不算（不砍、不進成串計數、不當降前基準、不算升速），只記下來印在結束那一行
      if (settling(now)) {
        ++settle_n_;
        settle_bad_ += bad ? 1 : 0;
        win_ = window_t {};
        win_start_ = now;
        return;
      }
      if (!settle_done_) {
        settle_done_ = true;
        out.events.push_back(std::format("settle: start-up window over - cuts allowed from now (bad {}/{} s during the start-up window, not counted)", settle_bad_,
                                         settle_n_));
      }

      int nbad = 0;
      if (dual_win) {
        // 成串只看兩條都送的秒（只扛一份時的不好秒數不拿來降）
        ring_.push_back(bad ? 1 : 0);
        if ((int) ring_.size() > k_ring) {
          ring_.erase(ring_.begin());
        }
        for (const int b : ring_) {
          nbad += b;
        }
      }

      // §VR-RADIO-BUDGET-SETTLE-1214：這一秒有沒有指向同一顆無線電的訊號（不看綁不綁得住：降後上線量本來就變少）
      const bool radio_sig = dual_win && ((int) win_.bad_ids.size() >= 2 || gap_radio);
      // §VR-RADIO-BUDGET-EVIDENCE-1214：降後的秒（過了 k_verify_settle）記進降後統計
      if (trial_ && now - last_cut_ >= k_verify_settle) {
        if (dual_win) {
          post_dual_.add(bad, win_.deliv_min, win_.gap_ms, radio_sig);
        } else if (last_dual_ == steady::time_point {} || now - last_dual_ >= k_verify_single_settle) {
          post_single_.add(bad, win_.deliv_min, win_.gap_ms);
        }
      }
      hist_.push_back({bad, dual_win, win_.load_kbps, win_.deliv_min, win_.gap_ms, radio_sig});
      if ((int) hist_.size() > 3 * k_verify_pre_windows) {
        hist_.erase(hist_.begin());
      }
      // 綁不綁得住：最近 k_ring 個兩條都送的秒裡的最大上線量
      int load_recent = 0;
      for (int i = (int) hist_.size() - 1, seen = 0; i >= 0 && seen < k_ring; --i) {
        if (hist_[i].dual) {
          load_recent = std::max(load_recent, hist_[i].load_kbps);
          ++seen;
        }
      }
      const bool bound = load_recent >= (int) (budget_ * k_bind_ratio);
      // 強證據：預算綁得住，而且兩條同一秒一起變差、或上行空檔嚴重（12-14 08:34:58 那種）
      const bool strong = dual_win && bound && ((int) win_.bad_ids.size() >= 2 || gap_radio);
      const int nbad_ids = (int) win_.bad_ids.size();
      win_ = window_t {};
      win_start_ = now;

      if (bad) {
        const bool cooled = last_cut_ == steady::time_point {} || now - last_cut_ >= k_cut_cooldown;
        const bool wants = dual_win && (is_severe || nbad >= k_ring_trip) && cooled && budget_ > k_min_kbps;
        // §VR-RADIO-BUDGET-EVIDENCE-1214：遲滯期間只有強證據可以降（回復的那串本身就是強證據時，連強證據也擋）
        const bool supp = now < suppress_until_ && (!strong || suppress_all_);
        if (wants && trial_) {
          // §VR-RADIO-BUDGET-SETTLE-1214（a）：一次只砍一刀。abr_d 17:04:48 第一刀還在 checking(5 vs 8) 就砍第二刀，
          // 驗證拿到的是兩刀疊起來的結果；真壅塞一刀不夠時由驗證接著砍（verdict 的「cutting deeper」）
          ++skip_checking_;
          note_skip(now, out, std::format("not cut ({}): the last cut is still being checked ({} of {} s with both links) - one cut at a time", what,
                                          post_dual_.n, k_verify_dual_windows));
        } else if (wants && !bound) {
          ++skip_unbound_;
          note_skip(now, out, std::format("not cut ({}): two copies put at most {} kbps on air in the last {} s of both links, {}% of the {} kbps budget - "
                                          "the budget is not what limits them",
                                          what, load_recent, k_ring, budget_ > 0 ? load_recent * 100 / budget_ : 0, budget_));
        } else if (wants && supp) {
          ++skip_suppressed_;
          note_skip(now, out, std::format("not cut ({}): a cut for {} was undone {} s ago and is paused for {} more s{}", what,
                                          suppress_all_ ? "the same signals" : "single-link signals",
                                          std::chrono::duration_cast<std::chrono::seconds>(now - undone_at_).count(),
                                          std::chrono::duration_cast<std::chrono::seconds>(suppress_until_ - now).count(),
                                          suppress_all_ ? std::string() : " (only both links degrading together or a long uplink gap still cuts)"));
        } else if (wants) {
          // 一串事件的開頭：記下降前的值與降前基準（最近 k_verify_pre_windows 個兩條都送的秒，含這一秒；開場暫態的秒不在 hist_ 裡）
          trial_ = true;
          revert_to_ = budget_;
          need_before_ = need_;
          last_cut_before_ = last_cut_;
          chain_strong_ = strong;
          chain_cuts_ = 1;
          // §VR-RADIO-BUDGET-SETTLE-1214：回到降前預算之後很快又被砍＝那次回去失敗，這一串保留就是確定的（不再快回）
          chain_after_restore_ = restored_at_ != steady::time_point {} && now - restored_at_ < k_quick_fail;
          pre_ = tally_t {};
          for (int i = (int) hist_.size() - 1, seen = 0; i >= 0 && seen < k_verify_pre_windows; --i) {
            if (hist_[i].dual) {
              pre_.add(hist_[i].bad, hist_[i].deliv_min, hist_[i].gap_ms, hist_[i].radio_sig);
              ++seen;
            }
          }
          const int before = budget_;
          const int before_cap = enc_cap(in);
          cut_now(now);
          reason_ = std::format("cut ({})", what);
          out.events.push_back(std::format("cut {} -> {} kbps on air ({} -> {} kbps per copy at fec {}%): {}{} - next raise needs {} s at the cap{}", before, budget_,
                                           before_cap, enc_cap(in), in.fec_pct, is_severe ? "" : std::format("{} of the last {} s bad, ", nbad, k_ring), what,
                                           need_s(),
                                           std::format(" | evidence: {} on air recently, {} link(s) degraded this second{}; first look {} s after the cut, kept only after {} s",
                                                       load_recent, nbad_ids, strong ? " (strong)" : "",
                                                       std::chrono::duration_cast<std::chrono::seconds>(k_verify_settle).count() + k_verify_dual_windows,
                                                       std::chrono::duration_cast<std::chrono::seconds>(k_verify_settle).count() + k_verify_keep_windows)));
        }
      }
      if (trial_) {
        verdict(now, in, out, false);
      }
      // §VR-RADIO-BUDGET-SETTLE-1214（c）：升速看比率。沒頂到上限的好秒暫停累積（不放進窗口）；例外是預算低於起始值時——
      // 回升到起始值是之前證明過的水準，不要求頂到上限（§VR-RADIO-BUDGET-STICKY-1214 b3：控制器自己停在 17～22 Mbps）。
      // 壞秒一律放進窗口（佔掉容許量），不再把累積歸零：abr_d 穩態每 10 秒 1 秒壞，原本整場只升兩次
      if (!bad && !pressed && budget_ >= k_start_kbps) {
        return;
      }
      raise_win_.push_back({bad, !bad && dual_proof_win && pressed});
      while ((long long) raise_win_.size() > need_s()) {
        raise_win_.erase(raise_win_.begin());
      }
      // §VR-RADIO-BUDGET-EVIDENCE-1214：驗證中不加
      if (bad || trial_ || budget_ >= k_max_kbps || (long long) raise_win_.size() < need_s()) {
        return;
      }
      const int nb = raise_bad();
      const int allow = raise_allow();
      if (nb > allow) {
        return;
      }
      // §VR-RADIO-BUDGET-STICKY-1214：窗口裡含只扛一份的秒數時，最多加回起始預算（只扛一份乾淨不證明兩份撐得住更多）；
      // 超過起始預算要窗口裡（扣掉容許的壞秒）都是兩條都送、頂到上限的好秒。轉接器停送很久之後回來，那一拍兩份不會一下子就是高碼率
      const bool dual_proof = clean_dual_s() >= need_s() - allow;
      const int ceiling = dual_proof ? k_max_kbps : k_start_kbps;
      const int before = budget_;
      const int before_cap = enc_cap(in);
      std::string why;
      // §VR-RADIO-BUDGET-SETTLE-1214（c 後半）：保留的那刀是暫定的。降下後的穩態也只有 ≤10% 壞秒時，弱證據的一串、或壞秒比例沒有
      // 低於降前一半的，直接回到這串開始前的預算再驗一次（abr_d：降到 80000 後照樣每 10 秒 1 秒壞，8% 一步要爬好幾分鐘）
      const double now_ratio = (double) nb / std::max<long long>(1, need_s());
      if (probation_) {
        // 弱證據的一串（只有單條變差）一律回去再驗一次：降下後的穩態已經只剩升速容許的雜訊，那刀沒有證明自己值得
        const bool back = probation_weak_ || now_ratio * 2.0 >= keep_pre_ratio_;
        const int target = std::min(keep_from_, ceiling);
        probation_ = false;
        if (back && target > budget_) {
          budget_ = target;
          restored_at_ = now;
          ++restores_;
          why = std::format("back to the budget before the cut - the kept cut is not paying for itself: bad {}/{} s at the lower budget vs {:.0f}% before the cut{}", nb,
                            need_s(), keep_pre_ratio_ * 100.0, probation_weak_ ? " (only one link was degrading)" : "");
        }
      }
      if (why.empty()) {
        if (budget_ >= ceiling) {
          return;  // 等兩條都送、頂到上限的好秒補滿
        }
        int next = budget_ + std::max(k_raise_min_kbps, (int) (budget_ * k_raise_frac));
        // §VR-RADIO-BUDGET-CLIMB：一次收回一刀，直到這串開始前的預算
        const bool climbing = climb_to_ > budget_;
        if (climbing) {
          next = std::max(std::min(climb_to_, (int) (budget_ / k_cut_factor)), std::min(next, climb_to_));
        }
        budget_ = std::min(ceiling, next);
        if (climb_to_ <= budget_) {
          climb_to_ = 0;
        }
        why = std::format("{}at the cap for {} s with {} bad (up to {} allowed){}", climbing ? "taking back one cut (several cuts in a row had not helped): " : "", need_s(), nb, allow,
                          dual_proof ? std::string() : std::format(" (partly with one link carrying - up to the start budget {})", k_start_kbps));
      }
      last_raise_ = now;
      ++raises_;
      raise_win_.clear();
      reason_ = dual_proof ? std::format("raise (clean and at the cap for {} s)", need_s()) :
                             std::format("raise (clean and at the per-copy cap for {} s, partly with one link carrying)", need_s());
      out.events.push_back(std::format("raise {} -> {} kbps on air ({} -> {} kbps per copy at fec {}%): {}", before, budget_, before_cap, enc_cap(in), in.fec_pct, why));
    }

    /// §VR-RADIO-BUDGET-SETTLE-1214：砍一刀（一串的開頭與驗證的「再砍一刀」共用）
    void cut_now(steady::time_point now, bool deeper = false) {
      post_dual_ = post_single_ = tally_t {};  // 降後從這一刀算
      budget_ = std::max(k_min_kbps, (int) (budget_ * k_cut_factor));
      const bool quick = !deeper && last_raise_ != steady::time_point {} && now - last_raise_ < k_quick_fail;
      if (quick) {
        need_ = std::min<steady::duration>(need_ * 2, k_raise_max);
      }
      last_cut_ = now;
      ++cuts_;
      ring_.clear();
      raise_win_.clear();
      probation_ = false;
      climb_to_ = 0;
    }

    /// §VR-RADIO-BUDGET-EVIDENCE-1214／§VR-RADIO-BUDGET-SETTLE-1214（d）：這一串的降後統計 t 算不算「有幫助」
    bool helps(const tally_t &t) const {
      if (t.n <= 0 || t.ratio() > k_verify_ok_ratio) {
        return false;
      }
      if (chain_strong_) {
        // 強證據的一串（兩條一起變差、綁得住的長空檔）：看這種訊號降後有沒有再出現。只有單條的輕微秒是和送出量無關的雜訊
        // （12-14 abr_s／abr_d 約每 10 秒 1 秒），比總壞秒比例會讓降前 2/10 對降後 1/8 這種雜訊把真壅塞的那刀判成沒用
        return t.strong == 0;
      }
      // 弱證據（只有單條變差）：觸發條件保證降前至少 2 個壞秒，10% 雜訊下 2/10 對 0/8 是常態。
      // 降後要嚴格小於降前一半，而且降前要比「照降後比例推算的雜訊」多 k_verify_weak_excess 秒
      return t.ratio() * 2.0 < pre_.ratio() && pre_.bad - t.ratio() * pre_.n >= k_verify_weak_excess;
    }

    /// §VR-RADIO-BUDGET-EVIDENCE-1214：「降不了」的說明行（最多每 k_skip_log_every 一行）
    void note_skip(steady::time_point now, result_t &out, std::string msg) {
      if (skip_log_at_ != steady::time_point {} && now - skip_log_at_ < k_skip_log_every) {
        return;
      }
      skip_log_at_ = now;
      out.events.push_back(std::move(msg));
    }

    /**
     * §VR-RADIO-BUDGET-EVIDENCE-1214／§VR-RADIO-BUDGET-SETTLE-1214：降了之後驗證有沒有效（還原快、保留慢）。
     *   - 降後兩條都送的前 k_verify_early_windows 秒有 k_verify_early_bad 秒壞：明顯沒用。
     *   - 兩條都送的秒湊滿 k_verify_dual_windows：不像有幫助（helps 不成立）就判沒用（abr_s 的時序不變）。
     *   - 看起來有幫助的，湊滿 k_verify_keep_windows 仍成立才保留（暫定，見檔頭 5.）。
     *   - 沒用：強證據的一串而且還沒到下限 → 接著再砍一刀、重新驗證（真壅塞一刀不夠）；否則回復＋遲滯。
     *   - 降後只扛一份的秒湊滿 k_verify_single_windows、壞秒比例 ≥ k_verify_single_bad：只扛一份也一樣壞＝不是量太大 → 回復（不進遲滯：
     *     12-14 rb4_d 降後控制器自己掉到 33 Mbps、預算沒綁住它，只扛一份的秒只是間接證據）。
     *   - timeout（最後一刀後 k_verify_timeout）還沒有結論：沒證明有效 → 回復，不進遲滯（下次真的又壞、綁得住，照樣可以降）。
     */
    void verdict(steady::time_point now, const input_t &in, result_t &out, bool timeout) {
      const bool early_fail = post_dual_.n >= k_verify_early_windows && post_dual_.bad >= k_verify_early_bad;
      const bool first_look = post_dual_.n >= k_verify_dual_windows;
      const bool full = post_dual_.n >= k_verify_keep_windows;
      const bool single_bad = post_single_.n >= k_verify_single_windows && post_single_.ratio() >= k_verify_single_bad;
      const bool looks_good = helps(post_dual_);
      const bool dual_no = early_fail || (first_look && !looks_good);
      if (!dual_no && !single_bad && !timeout && !full) {
        return;
      }
      const std::string cmp = std::format("before: {} | after, both links: {} | after, one link carrying: {}", pre_.str(), post_dual_.str(), post_single_.str());
      if (full && looks_good && !early_fail) {
        ++kept_;
        suppress_level_ = 0;
        trial_ = false;
        // §VR-RADIO-BUDGET-SETTLE-1214（c 後半）：暫定保留。升速窗口歸零，第一次滿足升速條件時再比一次降下後的穩態
        // 強證據的一串降後那種訊號消失了＝確定（慢慢升）；只有弱證據的一串是暫定的
        probation_ = !chain_strong_ && !chain_after_restore_;
        probation_weak_ = !chain_strong_;
        keep_from_ = revert_to_;
        keep_pre_ratio_ = pre_.ratio();
        raise_win_.clear();
        climb_to_ = chain_strong_ && chain_cuts_ >= 2 ? revert_to_ : 0;
        if (climb_to_ > 0) {
          need_ = k_raise_base;
        }
        out.events.push_back(std::format("verify: cut kept at {} kbps (was {} before the cut) - it helped: {}{}", budget_, revert_to_, cmp,
                                         probation_ ? std::format(" - provisional: only one link was degrading, goes back to {} once this budget is as clean as the raise rule asks", revert_to_) :
                                         climb_to_ > 0 ? std::format(" - {} cuts before it got better, so the cause may just have gone away: taking back one cut per {} clean s", chain_cuts_, need_s()) :
                                                      chain_strong_ ? std::string(" - final (both links degraded together or the uplink stalled), raising slowly") :
                                                                      std::string(" - final (going back right before failed), raising slowly")));
        return;
      }
      // 再砍一刀只給「明顯沒用」或「兩條一起變差／長空檔又出現」；只是單條雜訊讓比例超過的，回復（下面）
      if (chain_strong_ && (early_fail || (first_look && post_dual_.strong > 0)) && budget_ > k_min_kbps) {
        // 強證據（兩條一起變差、綁得住的長空檔）而且降了還是很差：量還太大，接著再砍一刀（一串裡的每一刀都先驗證過上一刀）
        const int was = budget_;
        const int was_cap = enc_cap(in);
        cut_now(now, true);
        ++chain_cuts_;
        reason_ = "cut deeper (both links still degrading together)";
        out.events.push_back(std::format("verify: cut to {} kbps not enough - {}: {} - both links were degrading together, cutting deeper {} -> {} kbps on air "
                                         "({} -> {} kbps per copy at fec {}%)",
                                         was, early_fail ? "most seconds after the cut are still bad" : "both links still degrade together or the uplink still stalls", cmp, was,
                                         budget_, was_cap, enc_cap(in), in.fec_pct));
        return;
      }
      const int was = budget_;
      // 只扛一份還壞是間接證據（那時預算多半也沒綁住控制器）：回復但不進遲滯；遲滯只給「兩條都送、降了壞秒沒變少」
      const bool hysteresis = dual_no;
      const char *why = dual_no    ? "bad seconds did not drop with less on air" :
                        single_bad ? "bad seconds go on with one link carrying, so it is not the amount on air" :
                                     "no proof it helped (too few seconds after the cut)";
      budget_ = std::max(budget_, revert_to_);
      need_ = need_before_;
      last_cut_ = last_cut_before_;
      ring_.clear();
      ++reverts_;
      trial_ = false;
      undone_at_ = now;
      std::string tail;
      if (hysteresis) {
        const auto pause = std::min<steady::duration>(k_suppress_base * (1 << std::min(suppress_level_, 4)), k_suppress_max);
        suppress_until_ = now + pause;
        suppress_all_ = chain_strong_;
        suppress_level_ = std::min(suppress_level_ + 1, 4);
        tail = std::format(" - {} cuts paused for {} s", chain_strong_ ? "all" : "single-link",
                           std::chrono::duration_cast<std::chrono::seconds>(pause).count());
      }
      reason_ = std::format("cut undone ({})", why);
      out.events.push_back(std::format("verify: cut undone {} -> {} kbps: {}: {}{}", was, budget_, why, cmp, tail));
    }

    void maybe_log(steady::time_point now, const input_t &in, result_t &out) {
      if (now - log_at_ < k_log_every) {
        return;
      }
      const auto span = now - log_at_;
      log_at_ = now;
      if (any_radio_) {
        // §VR-RADIO-BUDGET-EVIDENCE-1214：驗證狀態放在行尾（既有欄位的位置不動）
        // §VR-RADIO-BUDGET-SETTLE-1214：新欄位都放在行尾的「| settle:」段（既有欄位的位置與格式不動）
        const std::string flips = std::format(" | both links {}/{} s flips on/off={}/{} | verify={} kept={} undone={} notCut(unbound/paused)={}/{}{}{}",
                                              std::chrono::duration_cast<std::chrono::seconds>(sum_dual_).count(),
                                              std::chrono::duration_cast<std::chrono::seconds>(span).count(), sum_flips_on_, sum_flips_off_,
                                              trial_ ? std::format("checking({} vs {})", post_dual_.n, k_verify_dual_windows) : std::string("idle"), kept_, reverts_,
                                              skip_unbound_, skip_suppressed_,
                                              now < suppress_until_ ? std::format(" paused {} s", std::chrono::duration_cast<std::chrono::seconds>(suppress_until_ - now).count()) :
                                                                      std::string(),
                                              std::format(" | settle: keepAfter={} provisional={} restores={} notCutChecking={} raiseBad={}/{}{}", k_verify_keep_windows,
                                                          probation_ ? 1 : 0, restores_, skip_checking_, raise_bad(), raise_allow(), settling(now) ? " settling" : ""));
        if (active_) {
          out.line10s = std::format("10s: budget={} perCopy={} (cap {} kbps at fec {}%, copies {}) applied={} reason={} | bad {}/{} s gapMax={} delivMin={} "
                                    "rttExcessMax={:.0f}ms | clean {}/{} s (both links {} s) cuts={} raises={}{}",
                                    budget_, budget_ / std::max(1, copies_), cap_, in.fec_pct, copies_, in.applied_kbps, reason_, sum_bad_, sum_windows_,
                                    sum_.gap_ms < 0 ? std::string("?") : std::format("{}ms", sum_.gap_ms),
                                    sum_.deliv_min < 0 ? std::string("-") : std::format("{}%", sum_.deliv_min), sum_.rtt_excess, clean_s(), need_s(),
                                    clean_dual_s(), cuts_, raises_, flips);
        } else {
          out.line10s = std::format("10s: off ({}) budget={} kept, cap {} kbps (no extra cap) applied={} | bad {}/{} s | clean {}/{} s (both links {} s) cuts={} raises={}{}",
                                    inactive_why_, budget_, cap_, in.applied_kbps, sum_bad_, sum_windows_, clean_s(), need_s(), clean_dual_s(), cuts_,
                                    raises_, flips);
        }
      }
      sum_ = window_t {};
      sum_bad_ = sum_windows_ = 0;
      sum_flips_on_ = sum_flips_off_ = 0;
      sum_dual_ = steady::duration::zero();
    }

    struct rejoin_t {
      int id = 0;
      steady::time_point since {};  ///< 這次開始送影像的時刻（{}＝這一場第一次，不算重新加入）
      bool seen = false;
    };

    int budget_ = k_start_kbps;
    int copies_ = 2;
    int cap_ = 0;
    bool active_ = false;
    bool any_radio_ = false;
    bool dual_prev_ = false;
    bool have_shown_ = false;
    int shown_kind_ = 2;
    std::string reason_ = "start";
    std::string inactive_why_ = "not started";
    steady::time_point last_ {}, win_start_ {}, log_at_ {}, last_cut_ {}, last_raise_ {}, last_dual_ {}, pend_since_ {};
    steady::time_point gap_at_ {};  ///< §VR-UPLINK-DELAY：最近一次量到上行空檔
    double prev_down_ms_ = -1.0;  ///< §VR-UPLINK-DELAY：上一個視窗影像方向單向延遲的峰值
    window_t win_ {}, sum_ {};
    int sum_bad_ = 0, sum_windows_ = 0;
    int sum_flips_on_ = 0, sum_flips_off_ = 0;
    steady::duration sum_dual_ {};
    std::vector<int> ring_;
    /// §VR-RADIO-BUDGET-SETTLE-1214：升速窗口（最近 need 秒裡算數的秒；兩條都送＋hub 暫停一條）
    struct raise_sec_t {
      bool bad = false;
      bool proof = false;  ///< 兩條都送、頂在上限的好秒
    };

    std::vector<raise_sec_t> raise_win_;
    steady::duration need_ = k_raise_base;
    int cuts_ = 0, raises_ = 0;
    double min_cur_ = -1.0, min_prev_ = -1.0;
    steady::time_point bucket_at_ {};
    std::vector<rejoin_t> rejoin_;
    std::vector<int> known_ids_;
    // §VR-RADIO-BUDGET-EVIDENCE-1214
    std::vector<hist_t> hist_;
    bool trial_ = false;  ///< 降了、還在驗證
    bool chain_strong_ = false;  ///< 這一串裡有強證據的那一刀
    int chain_cuts_ = 0;  ///< §VR-RADIO-BUDGET-CLIMB：這一串砍了幾刀
    int climb_to_ = 0;  ///< §VR-RADIO-BUDGET-CLIMB：> 0＝正在一刀一刀收回，收到這個預算為止
    bool suppress_all_ = false;
    int revert_to_ = 0;
    int suppress_level_ = 0;
    steady::duration need_before_ = k_raise_base;
    steady::time_point last_cut_before_ {}, suppress_until_ {}, undone_at_ {}, skip_log_at_ {};
    tally_t pre_ {}, post_dual_ {}, post_single_ {};
    int reverts_ = 0, kept_ = 0, skip_unbound_ = 0, skip_suppressed_ = 0;
    // §VR-RADIO-BUDGET-SETTLE-1214
    steady::time_point first_dual_at_ {}, flow_at_ {}, restored_at_ {};
    bool settle_done_ = false;
    int settle_n_ = 0, settle_bad_ = 0;
    int skip_checking_ = 0;
    bool chain_after_restore_ = false;
    bool probation_ = false;  ///< 保留的那刀是暫定的（第一次滿足升速條件時再比一次）
    bool probation_weak_ = false;  ///< 那一串只有弱證據
    int keep_from_ = 0;  ///< 暫定保留的那串開始前的預算
    double keep_pre_ratio_ = 0.0;  ///< 那串的降前壞秒比例
    int restores_ = 0;
  };
}  // namespace vr::radiobudget
