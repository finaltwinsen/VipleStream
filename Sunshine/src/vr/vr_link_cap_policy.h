/**
 * @file src/vr/vr_link_cap_policy.h
 * @brief §VR-LINKCAP（2026-12-13）：VR 場次的單連線碼率上限與「品質差的連線停送」，只看實測品質（純邏輯，單元測試直接 include）。
 *
 * 原本的規則（10-30 加、11-08 補轉接器例外）：活著的連線只有一條、而且不是頭盔轉接器熱點時，上限壓在 75 Mbps。
 * 它只數「活著的條數」、不看品質，造成兩個問題（12-11 Linux 主機實測）：
 *   - 有線的單連線也被壓在 75（H1、J2、12-12～13 的 ETT 場次整場 cap=75000）；
 *   - 有線＋很差的 Wi-Fi 被算成兩條而放到 179 Mbps（J1、G6）：那條 Wi-Fi 的送達率 29～93%、往返 300～1260 ms，
 *     client 端 used=0（沒有一個封包是它先送到的），卻照收一份完整的影像。
 *
 * 規則（使用者決定：只看實測品質，不綁硬體；選路一律看實測丟包、往返時間）：
 *   1. 連線「算不算數」：活著、在送影像、而且沒有被量到變差的連線，一開場就算數（跟改之前一樣，不必等）。
 *      量到變差（送達率 < k_bad_deliv_pct、往返時間比最快那條多出 k_rtt_excess_ms 以上、斷線）立刻不算，標成「變差」；
 *      變差的連線要在送影像時連續好（送達率已知且 ≥ k_good_deliv_pct、往返時間沒多出門檻）滿 k_link_qualify 才再算數。
 *      往返時間的基準取所有連線裡最低的近期最低值（一開場就慢的連線也看得出來）。送達率、往返時間還不知道都不算變差。
 *      沒在送影像（探測中、停送中、同一顆無線電只走一條）的連線不算：它沒有提供冗餘，但也不因此被標成變差。
 *      開場還沒確認的連線也只是還不算數；確認過之後不活著才算斷線。
 *      §VR-LINKCAP-DUP-1214（短暫變差的寬限）：影像在多條上全複製時，一條短暫抖動另一條就補上，這正是多連線的目的。
 *      所以一條「算數中」的連線只是輕微變差（送達率 80～89%，或往返時間多出 30～100 ms），而且此刻有另一條在送影像、
 *      沒停送、送達率 ≥ 95%（或還不知道）、往返沒多出門檻的連線在撐時，先「容忍」：照樣算數，連續超過 k_bad_grace
 *      才標成變差（之後一樣要好滿 30 s）。下列情況照舊立刻標成變差：
 *        - 沒有別條在撐（單連線、另一條沒在送／停送中、兩條同時變差）——單條的往返尖峰就是排隊，照樣壓回；
 *        - 很差（送達率 < 80%，或往返多出 ≥ 100 ms）——那已經是停送的候選，不是抖動；
 *        - 這條從沒好過（12-11 J1 的差 Wi-Fi：送達率 100% 但往返 589～815 ms 的時段也有，不能因為送達率 100% 就不看往返）。
 *      12-14 08:31～08:37 實測（同一顆無線電＋轉接器、兩條都送）：送達率 98～100%、單次往返 37～54 ms 的尖峰
 *      （比最快那條多 30 ms 以上）或單秒送達率 87～89%，就把那條踢出算數 30 s，兩條輪流被踢、counted 常是 0，上限一直被壓回 75。
 *   2. 算數的連線 ≥ 2 條 → 不另外設上限。
 *      例外（硬體提示，保留 11-08 的行為）：頭盔轉接器熱點那條只要在送影像、沒有被標成變差，就直接當成「兩條」。
 *      §VR-ML-ADAPTER-1214：例外不再要求轉接器那條此刻在送影像——活著、沒被標成變差、沒被停送就成立。12-14 07:10 的場次
 *      轉接器那條因為「同一顆無線電只走一條」整場沒送影像，例外不成立、counted=1，整場卡在 75 Mbps，家用 Wi-Fi 每幾秒
 *      丟包又放寬不了（12-13 早上數活著的條數時是 107～159 Mbps）。被量到變差（含停送前一定先被標成變差）照樣取消例外。
 *      §VR-LINKCAP-DUP-1214：同一顆無線電上的轉接器那條，在 hub 退回「只走一條」（session_in_t::radio_single，
 *      radio_dual_t 量到兩條都送拖垮上行或送達率）時例外不成立：那顆無線電已證實撐不住兩份，現在只有一份影像，
 *      回到單連線規則（從 75 開始、一級一級放寬）。轉接器在另一顆無線電上時不受影響。
 *   3. 否則走單連線規則：上限從 k_levels[0]＝75 Mbps 開始；「有負載而且乾淨」累積滿 need 秒才放寬一級
 *      （75 → 100 → 135 → 不另設上限），每一級都要在新上限下重新撐滿；一出現下面任何一項就立刻壓回 75：
 *        - client 回報的缺包比例 ≥ k_loss_pct（跟控制器「當成沒丟包」的界線相同）
 *        - 補包量大到控制器停止回升（repair hold）
 *        - 控制器自己降了碼（延遲或丟包規則）
 *        - 控制器記到救不回的幀（高碼率時掉二十幾包就救不回一幀，比例卻只有 0.3%，光看比例會漏掉）
 *        - 沒有多連線時：ENet 往返時間比基線多出 k_rtt_excess_ms
 *        - 有連線變差，而且沒有別條算數的好連線在撐
 *      放寬後被壓回，下一次要的乾淨時間加倍（30 → 60 → 120 → 240 s），k_backoff_reset 內沒再被壓回才恢復 30 s（遲滯）。
 *      「有負載」＝實際送出量 ≥ 目前上限 × k_loaded_ratio：遊戲載入時只送 1～2 Mbps，那段的乾淨不代表撐得住 75 以上。
 *      從「兩條」掉回單連線規則時一律從 75 開始。只剩一條在送（另一條停送）時照樣是單連線規則。
 *   4. 品質差的連線停送（§VR-LINKCAP-HOLD；10-07 配戴實測過「停掉差的那條反而整段卡」，所以要保守、要有保護）：
 *      §VR-ML-ADAPTER-1214：兩條走同一顆無線電（link_in_t::shared_radio）時，差的那條會搶走好的那條的空中時間
 *      （10-06 實測：家用 99.8 → 91.5%），「另一條確定是好的（≥ 95%）」在這時永遠不成立、差的那條永遠停不了。
 *      所以同一顆無線電上，另一條只要送達率已知 ≥ k_radio_other_min_pct、比這條高出 k_radio_margin_pct、往返沒多出門檻，
 *      就當成「撐得住」；停送後 k_radio_hold_grace 內，場次不乾淨或另一條暫時 < 90%（但 ≥ 80%）不算緊急
 *      （它要一兩秒才回到停送前的水準）。另一條沒在送、送達率 < 80% 或斷線照樣立刻恢復。
 *      - 只在呼叫端說可以時（vr_multilink = auto、不是同一顆無線電只走一條）才停；停送＝退回 auto 原本的探測狀態
 *        （每秒一批探測、PING／追蹤／音訊照送），由 hub 擋住它自己的放行。
 *      - 停送條件：這條在送影像，量到「很差」（送達率已知且 < k_poor_deliv_pct，或往返時間多出 k_poor_rtt_excess_ms 以上），
 *        同時另一條沒被停送、在送影像、沒被標成變差、而且此刻是好的（送達率已知 ≥ 95%、往返沒多出 30 ms）；
 *        這樣累積滿 k_hold_after 才停。場次這一拍不乾淨（缺包、救不回的幀、控制器降碼、靠補包）時暫停累積、不歸零。
 *        中間偶爾一個好的取樣不歸零（J1 的差 Wi-Fi 每隔幾十秒就有一個 100%／2.7 ms 的瞬間值），要連續不差滿
 *        k_poor_forgive 才歸零；另一條不好或場次不乾淨時歸零（要在「另一條確定撐得住」的期間重新累積）。
 *        緊急恢復（下一項）之後，下一次要很差 20 → 40 → 80 s 才再停（k_backoff_reset 內沒再緊急恢復才回 10 s）。
 *      - 停送中另一條一出事就立刻恢復雙送（hub 直接把它轉回送影像，不等探測閘門）：場次缺包 ≥ k_loss_pct、救不回的幀、
 *        控制器降碼、補包量大，或沒有任何一條「沒停送、在送、送達率不到變差、往返沒多出門檻」的連線。
 *        hub 那一側另有更快的保底：唯一在送的那條 0.7 s 沒有 PING，或送達率低於 80% 時，停送中的連線該批照送。
 *      - 恢復送（乾淨）：停送中活著、往返時間沒多出 30 ms、探測封包的送達率（政策自己用累計計數算，至少 k_probe_min_pkts
 *        個才結算一次）沒有低於 k_probe_good_pct，連續滿 unhold_need 才解除；解除後回到一般探測，由 hub 既有的閘門量到
 *        夠快才真的送影像。解除後 k_quick_rehold 內又被停送＝放行失敗，下一次要的乾淨時間加倍（20 → 40 → 80 → 160 s），
 *        k_backoff_reset 內沒再停送才恢復 20 s。停送期間沒有負載，差的 Wi-Fi 往返時間會回到幾 ms，沒有加倍會一直循環。
 *
 * 時間常數的理由：
 *   - 30 s（算數、放寬）跟控制器的防振盪懲罰（k_fast_anti_osc_duration）、§ABR-RATCHET 的「30 秒沒再塞車」、多連線恢復
 *     門檻的峰值保持（peak_rate_t）同一個量級；控制器在區網的回升是每秒約 8%，放寬一級（+33%）約 4 秒就爬到。
 *   - 停送要 10 s：送達率每 1 s 結算一次（delivery_t）、這裡每 0.5 s 更新一次，10 s＝約 10 個獨立的送達率樣本、20 拍；
 *     飽和偵測的健康歸零（saturation_t::kHealthyReset）與「剛放行就失敗」的判斷（kProbeQuickFailNs）也都是 10 s。
 *     門檻 80% 與 hub「有別條可用」的 kUsableDelivPct 相同；100 ms 是 J1／G6 好連線往返（0.2～6.6 ms）的 15 倍以上，
 *     差的 Wi-Fi 在負載下多出 300～1260 ms，絕大多數取樣都遠超過。
 *   - 恢復要 20 s：停送期間沒有負載、只看得到 PING 的往返與每秒一批的探測，乾淨的意義比有負載時弱，所以比停送時間長一倍，
 *     再交給 hub 的探測閘門（速率 ≥ 1.5 倍碼率、探測送達 ≥ 85%）把關；探測送達率的門檻 85% 同那個閘門。
 *   - 最長 240 s／5 分鐘恢復比照 saturation_t 的退避上限＋健康歸零的做法放大一級。
 *   - 寬限 3 s（§VR-LINKCAP-DUP-1214）：送達率每 1 s 結算一次、client 的 PING 每秒約 4 個，3 s＝連續 3 個送達率樣本、
 *     約 12 個往返樣本都還差才算數；12-14 的尖峰都是單一樣本（下一個 10 秒樣本就回到 2～7 ms／98～100%）。
 *     遠小於停送的 10 s（k_hold_after）：真的變差時最多晚 3 s 才不算數，而這 3 s 裡另一條（≥ 95%）一直在送同一份影像。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <vector>

namespace vr::linkcap {
  using steady = std::chrono::steady_clock;

  /// 單連線規則的各級上限（kbps）。最後一級之後＝不另外設上限（用呼叫端的 max_kbps）
  constexpr std::array<int, 3> k_levels {75000, 100000, 135000};
  constexpr auto k_clean_base = std::chrono::seconds(30);  ///< 放寬一級要累積的「有負載而且乾淨」時間
  constexpr auto k_clean_max = std::chrono::seconds(240);  ///< 被壓回後加倍的上限
  constexpr auto k_backoff_reset = std::chrono::seconds(300);  ///< 這麼久沒被壓回（停送），需要的時間恢復成起始值
  constexpr auto k_link_qualify = std::chrono::seconds(30);  ///< 變差的連線要連續好這麼久才再算數
  constexpr auto k_max_dt = std::chrono::milliseconds(1000);  ///< 兩次更新之間最多算這麼久（中間沒有資料的空檔不算乾淨）
  constexpr auto k_rtt_min_bucket = std::chrono::seconds(30);  ///< 每條連線往返時間「近期最低值」的桶長（取兩個桶的最低）
  constexpr int k_good_deliv_pct = 95;  ///< 送達率到這裡才算好（有線在 180 Mbps 量到 99～100%）
  constexpr int k_bad_deliv_pct = 90;  ///< 送達率低於這裡就算變差（12-11 的差 Wi-Fi：29～93%）
  constexpr double k_rtt_excess_ms = 30.0;  ///< 往返時間比最快那條多出這麼多＝異常（差 Wi-Fi 多出 300 ms 以上；好的時候 2～5 ms）
  constexpr float k_loss_pct = 1.0f;  ///< 缺包比例到這裡＝有丟包（同 stream.cpp 的 kVrAbrIgnorePct）
  constexpr double k_loaded_ratio = 0.7;  ///< 實際送出量 ≥ 目前上限 × 這個比例才算「有負載」

  // §VR-LINKCAP-HOLD：品質差的連線停送
  constexpr int k_poor_deliv_pct = 80;  ///< 送達率低於這裡＝很差（同 hub 的 kUsableDelivPct）
  constexpr double k_poor_rtt_excess_ms = 100.0;  ///< 往返時間比最快那條多出這麼多＝很差
  constexpr auto k_hold_after = std::chrono::seconds(10);  ///< 很差（而另一條撐得住）累積這麼久才停送
  constexpr auto k_hold_after_max = std::chrono::seconds(80);  ///< 緊急恢復後加倍的上限
  constexpr auto k_poor_forgive = std::chrono::seconds(3);  ///< 連續不差這麼久，很差的累積才歸零
  constexpr auto k_unhold_base = std::chrono::seconds(20);  ///< 停送中要連續乾淨這麼久才恢復
  constexpr auto k_unhold_max = std::chrono::seconds(160);  ///< 放行失敗後加倍的上限
  constexpr auto k_quick_rehold = std::chrono::seconds(60);  ///< 恢復後這麼久內又被停送＝放行失敗
  constexpr int k_probe_good_pct = 85;  ///< 停送中探測封包的送達率要到這裡（同 hub 探測閘門的 kDelivPct）
  constexpr uint64_t k_probe_min_pkts = 1000;  ///< 探測送達率至少累積這麼多封包才結算（一批探測約 100 包，邊界誤差 ≤ 約 10%）
  // §VR-ML-ADAPTER-1214：同一顆無線電上的停送（見檔頭第 4 點）
  constexpr int k_radio_other_min_pct = 85;  ///< 同一顆無線電上，另一條送達率至少這麼多才算撐得住（同探測閘門的 85%）
  constexpr int k_radio_margin_pct = 10;  ///< …而且要比這條高出這麼多（10-06：91.5% 對很差的那條）
  constexpr auto k_radio_hold_grace = std::chrono::seconds(5);  ///< 停送後這段時間內，場次不乾淨／另一條暫時 80～90% 不算緊急
  // §VR-LINKCAP-DUP-1214：另一條在撐時，輕微變差要連續超過這麼久才標成變差（見檔頭第 1 點與時間常數）
  constexpr auto k_bad_grace = std::chrono::seconds(3);

  /// 一條連線此刻的狀態（hub 的唯讀快照轉來）
  struct link_in_t {
    int slot = 0;  ///< hub 的 slot 順序（只增不減）
    int id = 0;  ///< 協定上的 link id（只給 log；變了就當成新的連線）
    bool alive = false;
    bool sending = false;  ///< 這一刻有在送影像
    bool dedicated = false;  ///< client 說這條走頭盔轉接器熱點
    int deliv_pct = -1;  ///< 最近約 1 秒的實際送達率（−1＝不知道）
    int rtt_ms10 = -1;  ///< client 量的往返時間，已扣掉上行比平常慢的部分（§VR-UPLINK-DELAY；0.1 ms；−1＝不知道）
    int up_ms10 = 0;  ///< §VR-UPLINK-DELAY：上行比平常慢多少（0.1 ms），只給 log
    bool held = false;  ///< hub 目前把這條停送中（§VR-LINKCAP-HOLD）
    uint64_t tx_pkts = 0;  ///< server 在這條連線累計送出的影像封包（停送中算探測送達率用）
    uint32_t rx_pkts = 0;  ///< client 在 PING 回報的累計收到數（低 32 bit）
    bool shared_radio = false;  ///< §VR-ML-ADAPTER-1214：client 說這條和別條走同一顆 Wi-Fi 無線電（兩條會互搶空中時間）
  };

  /// 這一輪場次層級的訊號
  struct session_in_t {
    int max_kbps = 0;  ///< 原本的上限（使用者設定、FEC 份額、中繼規則之後）
    float loss_pct = -1.0f;  ///< 這個視窗 client 回報的缺包比例（−1＝這一輪沒有量測）
    bool repair_hold = false;  ///< 補包量大到控制器停止回升
    bool controller_cut = false;  ///< 上一次更新之後控制器自己降過碼（不含上限夾住）
    bool frame_lost = false;  ///< 上一次更新之後控制器記到救不回的幀（random loss 計數有增加）
    double rtt_ms = -1.0;  ///< ENet 往返時間（沒有多連線時才用；−1＝沒有樣本）
    double rtt_base_ms = -1.0;  ///< ENet 往返時間基線
    int send_kbps = 0;  ///< 實際送出量（0＝不知道或不新鮮）
    bool has_links = false;  ///< 這一場有多連線（有逐連線資料）
    bool hold_allowed = false;  ///< hub 可以停送品質差的連線（vr_multilink = auto、不是同一顆無線電只走一條）
    /// §VR-LINKCAP-DUP-1214：hub 現在在「同一顆無線電只走一條」（含有轉接器時 radio_dual_t 的退回）。這時同一顆無線電上
    /// 轉接器那條的例外不成立，回到單連線規則
    bool radio_single = false;
  };

  /// 要 hub 做的停送／恢復（只在狀態改變的那一拍出現）
  struct hold_change_t {
    int slot = 0;
    int id = 0;
    bool hold = false;  ///< true＝停送；false＝恢復
    bool immediate = false;  ///< 恢復時：true＝立刻送影像（另一條出事）；false＝回到一般探測，由 hub 的閘門決定
  };

  struct result_t {
    int cap_kbps = 0;
    std::vector<std::string> events;  ///< 這一輪的事件（放寬／壓回／連線算數與否／停送與恢復），呼叫端印成 [VIPLE-VR-LINKCAP]
    std::vector<hold_change_t> holds;
  };

  class policy_t {
  public:
    result_t update(steady::time_point now, const session_in_t &in, std::span<const link_in_t> links) {
      result_t out;
      const steady::duration dt = last_ == steady::time_point {} ? steady::duration::zero() :
                                                                     std::clamp<steady::duration>(now - last_, steady::duration::zero(), k_max_dt);
      last_ = now;

      // 0. slot 對應與往返時間的基準。先記下每條的往返時間，再取「所有連線裡最低的近期最低值」當基準：只跟自己比的話，
      // 一開場就 800 ms 的連線超出量是 0（12-11 J1 的 Wi-Fi 有送達率 100%、往返 589～815 ms 的時段）
      for (const auto &l : links) {
        if (l.slot < 0 || l.slot >= 64) {
          continue;
        }
        if ((size_t) l.slot >= st_.size()) {
          st_.resize((size_t) l.slot + 1);
        }
        auto &s = st_[(size_t) l.slot];
        if (s.id != l.id) {
          s = link_state_t {};
          s.id = l.id;
        }
        s.seen = true;
        if (l.rtt_ms10 >= 0) {
          s.note_rtt(l.rtt_ms10 / 10.0, now);
        }
      }
      rtt_floor_ = -1.0;
      for (const auto &l : links) {
        if (!valid(l)) {
          continue;
        }
        const double r = st_[(size_t) l.slot].rtt_ref();
        if (r >= 0.0 && (rtt_floor_ < 0.0 || r < rtt_floor_)) {
          rtt_floor_ = r;
        }
      }

      // 場次這一拍乾不乾淨（停送與單連線規則共用）
      std::string session_dirty;
      if (in.loss_pct >= k_loss_pct) {
        session_dirty = std::format("loss {:.1f}%", in.loss_pct);
      } else if (in.repair_hold) {
        session_dirty = "relying on resends";
      } else if (in.controller_cut) {
        session_dirty = "the bitrate controller cut";
      } else if (in.frame_lost) {
        session_dirty = "a frame could not be recovered";
      }

      // 1. 每條連線的好壞與「算不算數」
      bool link_went_bad = false;  // 有連線這一輪變差（給第 3 步判斷要不要壓回）
      std::string went_bad_detail;
      for (const auto &l : links) {
        if (!valid(l)) {
          continue;
        }
        auto &s = st_[(size_t) l.slot];
        const double excess = rtt_excess(l);
        // 開場還沒確認（兩個方向都通）的連線不是「斷線」：只是還不算數（12-13 CachyOS R1：開場第一拍就被標成變差、等了 30 s）
        const bool bad = is_bad(l, excess) && (l.alive || s.ever_alive);
        s.ever_alive = s.ever_alive || l.alive;
        s.dedicated = l.dedicated;
        s.sending = l.alive && l.sending;
        if (bad && !s.degraded && l.alive && l.sending && s.ever_ok && !is_poor(l, excess) && s.grace_for + dt <= k_bad_grace) {
          // §VR-LINKCAP-DUP-1214：輕微變差、而另一條此刻在撐同一份影像 -> 容忍，照樣算數（見檔頭第 1 點）
          int cover_id = -1;
          for (const auto &o : links) {
            if (valid(o) && o.slot != l.slot && covers(o)) {
              cover_id = o.id;
              break;
            }
          }
          if (cover_id >= 0) {
            s.grace_for += dt;
            s.bad_now = false;
            if (!s.tolerated) {
              s.tolerated = true;
              out.events.push_back(std::format("link {} blip tolerated while L{} carries the same video ({}; still counts unless it lasts over {} s)", l.id,
                                               cover_id, describe(l, excess), k_bad_grace.count()));
            }
            continue;
          }
        }
        if (bad) {
          if (!s.bad_now) {
            link_went_bad = true;
            went_bad_detail += std::format(" link {} {}", l.id, describe(l, excess));
          }
          if (!s.degraded) {
            // §VR-LINKCAP-DUP-1214：容忍到一半才不算數的，寫出原因（超過寬限、或撐著的那條也出事）
            out.events.push_back(std::format("link {} no longer counts ({}{})", l.id, describe(l, excess),
                                             s.tolerated ? std::format("; blip went on for {} ms or no other link carries now",
                                                                       std::chrono::duration_cast<std::chrono::milliseconds>(s.grace_for + dt).count()) :
                                                           std::string {}));
          }
          s.tolerated = false;
          s.grace_for = steady::duration::zero();
          s.bad_now = true;
          s.degraded = true;
          s.good_for = steady::duration::zero();
        } else {
          s.bad_now = false;
          s.tolerated = false;
          s.grace_for = steady::duration::zero();
          s.ever_ok = s.ever_ok || l.alive;  // §VR-LINKCAP-DUP-1214：好過（活著、沒變差）至少一拍才有寬限
          if (s.degraded && s.sending) {
            if (is_good(l, excess)) {
              s.good_for += dt;
              if (s.good_for >= k_link_qualify) {
                s.degraded = false;
                out.events.push_back(std::format("link {} counts again: good for {} s ({})", l.id,
                                                 std::chrono::duration_cast<std::chrono::seconds>(s.good_for).count(), describe(l, excess)));
              }
            }
            // 送達率 90～95% 或還不知道：累積暫停，不歸零
          } else if (s.degraded) {
            s.good_for = steady::duration::zero();  // 變差之後沒在送影像：要在送的時候重新撐滿
          }
        }
      }
      // 這一輪快照裡沒有的 slot（不應該發生）當成變差
      for (auto &s : st_) {
        if (!s.seen && s.id >= 0) {
          s.degraded = true;
          s.good_for = steady::duration::zero();
        }
        s.seen = false;
      }

      // 2. 停送與恢復（§VR-LINKCAP-HOLD）
      update_holds(now, dt, in, links, session_dirty, out);

      int counted = 0;
      bool dedicated_ok = false;
      bool any_good_now = false;  // 有一條此刻是好的在送影像的連線（累積乾淨時間的前提）
      for (const auto &l : links) {
        if (!valid(l)) {
          continue;
        }
        const auto &s = st_[(size_t) l.slot];
        const bool counts = s.sending && !s.degraded && !s.held;
        if (counts) {
          ++counted;
        }
        // §VR-ML-ADAPTER-1214：轉接器那條活著、沒被量到變差、沒被停送就成立，不要求它此刻在送影像（見檔頭第 2 點）
        // §VR-LINKCAP-DUP-1214：同一顆無線電已退回只走一條時不成立（那顆無線電撐不住兩份，回到單連線規則）
        if (s.dedicated && l.alive && !s.degraded && !s.held && !(l.shared_radio && in.radio_single)) {
          dedicated_ok = true;
        }
        if (l.alive && l.sending && !s.held && is_good(l, rtt_excess(l))) {
          any_good_now = true;
        }
      }
      counted_ = counted;

      // 3. 算數的連線夠兩條（或轉接器熱點那條還好）：不另外設上限
      const bool multi = counted >= 2 || dedicated_ok;
      if (multi) {
        if (!multi_) {
          out.events.push_back(std::format("no extra cap: {} ({} counted link{})", dedicated_ok && counted < 2 ? "the adapter link is alive and not degraded" : "two good links",
                                           counted, counted == 1 ? "" : "s"));
        }
        multi_ = true;
        started_ = true;
        level_ = 0;
        clean_ = steady::duration::zero();
        out.cap_kbps = in.max_kbps;
        cap_ = out.cap_kbps;
        return out;
      }
      if (!started_) {
        out.events.push_back(std::format("single-link rules: cap {} kbps until loaded and clean for {} s (counted links {}, multi-link data {})",
                                         level_cap(in.max_kbps), std::chrono::duration_cast<std::chrono::seconds>(need_).count(), counted,
                                         in.has_links ? "yes" : "no"));
      }
      started_ = true;
      if (multi_) {
        multi_ = false;
        level_ = 0;
        clean_ = steady::duration::zero();
        out.events.push_back(std::format("single-link rules from {} kbps: counted links now {}{}", k_levels[0], counted,
                                         link_went_bad ? std::format(" (went bad:{})", went_bad_detail) : std::string {}));
      }

      // 4. 單連線規則
      if (need_ > k_clean_base && last_drop_ != steady::time_point {} && now - last_drop_ >= k_backoff_reset) {
        need_ = k_clean_base;
        out.events.push_back(std::format("no drop for {} s: clean time to raise back to {} s", k_backoff_reset.count(), k_clean_base.count()));
      }
      std::string dirty = session_dirty;
      if (!dirty.empty()) {
      } else if (!in.has_links && in.rtt_ms >= 0.0 && in.rtt_base_ms >= 0.0 && in.rtt_ms - in.rtt_base_ms > k_rtt_excess_ms) {
        dirty = std::format("rtt {:.0f} ms vs base {:.0f} ms", in.rtt_ms, in.rtt_base_ms);
      } else if (link_went_bad && counted == 0) {
        dirty = std::format("link went bad:{}", went_bad_detail);
      }
      const int cur_cap = level_cap(in.max_kbps);
      if (!dirty.empty()) {
        if (level_ > 0) {
          out.events.push_back(std::format("back to {} kbps from {} kbps: {} (next raise needs {} s clean)", k_levels[0], cur_cap, dirty,
                                           std::chrono::duration_cast<std::chrono::seconds>(std::min<steady::duration>(need_ * 2, k_clean_max)).count()));
          need_ = std::min<steady::duration>(need_ * 2, k_clean_max);
          last_drop_ = now;
          ++drops_;
        }
        level_ = 0;
        clean_ = steady::duration::zero();
      } else if (level_ < (int) k_levels.size()) {
        const bool loaded = in.send_kbps > 0 && (double) in.send_kbps >= (double) cur_cap * k_loaded_ratio;
        if (loaded && (!in.has_links || any_good_now)) {
          clean_ += dt;
        }
        if (clean_ >= need_) {
          ++level_;
          ++raises_;
          clean_ = steady::duration::zero();
          const int next = level_cap(in.max_kbps);
          out.events.push_back(std::format("raise {} -> {} kbps: loaded and clean for {} s (sending {} kbps, counted links {})", cur_cap, next,
                                           std::chrono::duration_cast<std::chrono::seconds>(need_).count(), in.send_kbps, counted));
        }
      }
      out.cap_kbps = level_cap(in.max_kbps);
      cap_ = out.cap_kbps;
      return out;
    }

    int level() const { return level_; }
    bool multi() const { return multi_; }
    int counted() const { return counted_; }
    int cap_kbps() const { return cap_; }
    long long clean_s() const { return std::chrono::duration_cast<std::chrono::seconds>(clean_).count(); }
    long long need_s() const { return std::chrono::duration_cast<std::chrono::seconds>(need_).count(); }
    int raises() const { return raises_; }
    int drops() const { return drops_; }
    /// §VR-LINKCAP-HOLD：這個 slot 現在是不是政策要停送的
    bool held(int slot) const { return slot >= 0 && (size_t) slot < st_.size() && st_[(size_t) slot].held; }
    int holds() const { return holds_; }
    int unholds() const { return unholds_; }
    /// 某個 slot 下一次恢復要的乾淨秒數（測試與 log 用）
    long long unhold_need_s(int slot) const {
      return slot >= 0 && (size_t) slot < st_.size() ? std::chrono::duration_cast<std::chrono::seconds>(st_[(size_t) slot].unhold_need).count() : 0;
    }
    /// 停送中的 slot 數
    int held_count() const {
      int n = 0;
      for (const auto &s : st_) {
        n += s.held ? 1 : 0;
      }
      return n;
    }

  private:
    struct link_state_t {
      int id = -1;
      bool seen = false;
      bool ever_alive = false;  ///< 確認過（活著）至少一次：之後不活著才算斷線
      // §VR-LINKCAP-DUP-1214：短暫變差的寬限
      bool ever_ok = false;  ///< 好過（活著、沒變差）至少一拍：一開場就差的連線沒有寬限
      bool tolerated = false;  ///< 此刻輕微變差、正在寬限中（照樣算數）
      steady::duration grace_for {};  ///< 這次寬限已經多久
      bool bad_now = false;  ///< 這一拍量到變差
      bool degraded = false;  ///< 被量到變差、還沒重新好滿 k_link_qualify
      bool sending = false;
      bool dedicated = false;
      steady::duration good_for {};
      // 往返時間的近期最低值：兩個 k_rtt_min_bucket 長的桶，取兩者最低（最多看 60 秒前）
      double min_cur = -1.0, min_prev = -1.0;
      steady::time_point bucket_at {};
      // §VR-LINKCAP-HOLD
      bool held = false;
      steady::duration poor_for {};  ///< 「很差、而另一條撐得住」累積了多久
      steady::duration ok_streak {};  ///< 連續不差多久（滿 k_poor_forgive 才把 poor_for 歸零）
      steady::duration clean_for {};  ///< 停送中連續乾淨多久
      steady::duration unhold_need = k_unhold_base;
      steady::time_point held_at {}, unheld_at {};  ///< 最近一次停送／乾淨恢復的時刻
      steady::duration hold_after_need = k_hold_after;  ///< 這次要「很差」累積多久才停送（緊急恢復後加倍）
      steady::time_point emergency_at {};  ///< 最近一次緊急恢復的時刻
      // 停送中的探測送達率（累計計數的差）
      bool probe_base = false;
      uint64_t probe_tx0 = 0;
      uint32_t probe_rx0 = 0;
      int probe_pct = -1;

      void note_rtt(double ms, steady::time_point now) {
        if (bucket_at == steady::time_point {}) {
          bucket_at = now;
        } else if (now - bucket_at >= k_rtt_min_bucket) {
          min_prev = min_cur;
          min_cur = -1.0;
          bucket_at = now;
        }
        if (min_cur < 0.0 || ms < min_cur) {
          min_cur = ms;
        }
      }

      double rtt_ref() const {
        if (min_cur < 0.0) return min_prev;
        if (min_prev < 0.0) return min_cur;
        return std::min(min_cur, min_prev);
      }
    };

    bool valid(const link_in_t &l) const {
      return l.slot >= 0 && (size_t) l.slot < st_.size();
    }

    /// 量到變差：斷線、送達率 < 90%、往返時間多出 30 ms（不知道的都不算）
    static bool is_bad(const link_in_t &l, double excess) {
      return !l.alive || (l.deliv_pct >= 0 && l.deliv_pct < k_bad_deliv_pct) || excess > k_rtt_excess_ms;
    }

    /// §VR-LINKCAP-DUP-1214：o 此刻撐得住同一份影像（給別條的寬限）：活著、在送、沒停送、往返沒多出門檻、
    /// 送達率 ≥ 95% 或還不知道（開場載入中只送 1～2 Mbps，送達率還量不到；寬限最多 3 s，風險有限）
    bool covers(const link_in_t &o) const {
      return o.alive && o.sending && !o.held && !st_[(size_t) o.slot].held && rtt_excess(o) <= k_rtt_excess_ms &&
             (o.deliv_pct < 0 || o.deliv_pct >= k_good_deliv_pct);
    }

    /// 此刻是好的：在送、送達率已知 ≥ 95%、往返沒多出門檻
    static bool is_good(const link_in_t &l, double excess) {
      return l.alive && l.sending && l.deliv_pct >= k_good_deliv_pct && excess <= k_rtt_excess_ms;
    }

    /// §VR-ML-ADAPTER-1214：同一顆無線電上，o 在送、送達率已知 ≥ 85% 而且比 l 高出 10 個百分點（l 不知道時 o 要 ≥ 90%）、往返沒多出門檻
    static bool radio_partner_ok(const link_in_t &l, const link_in_t &o, double o_excess) {
      if (!l.shared_radio || !o.shared_radio || !o.alive || !o.sending || o.deliv_pct < k_radio_other_min_pct || o_excess > k_rtt_excess_ms) {
        return false;
      }
      return l.deliv_pct >= 0 ? o.deliv_pct >= l.deliv_pct + k_radio_margin_pct : o.deliv_pct >= k_bad_deliv_pct;
    }

    /// 很差（停送的候選）：送達率已知 < 80%，或往返時間多出 100 ms 以上
    static bool is_poor(const link_in_t &l, double excess) {
      return (l.deliv_pct >= 0 && l.deliv_pct < k_poor_deliv_pct) || excess >= k_poor_rtt_excess_ms;
    }

    void update_holds(steady::time_point now, steady::duration dt, const session_in_t &in, std::span<const link_in_t> links,
                      const std::string &session_dirty, result_t &out) {
      // 每條沒停送的連線「撐不撐得住」：沒停送、在送、送達率不到變差、往返沒多出門檻（停送中的保護看這個）
      // 與「確定是好的」：再加上沒被標成變差、送達率已知 ≥ 95%（停送的前提看這個）
      std::string carrier_trouble;  // 第一條「沒停送、卻出事」的連線（給 log）
      for (const auto &l : links) {
        if (!valid(l)) {
          continue;
        }
        const auto &s = st_[(size_t) l.slot];
        if (s.held) {
          continue;
        }
        const double excess = rtt_excess(l);
        if (l.alive && l.sending && is_bad(l, excess) && carrier_trouble.empty()) {
          carrier_trouble = std::format("L{} {}", l.id, describe(l, excess));
        }
      }

      for (const auto &l : links) {
        if (!valid(l)) {
          continue;
        }
        auto &s = st_[(size_t) l.slot];
        const double excess = rtt_excess(l);
        // 有沒有別條撐得住（保護）／確定是好的（停送前提）
        bool other_ok = false, other_good = false;
        bool radio_grace = false;  // §VR-ML-ADAPTER-1214
        int other_id = -1;
        for (const auto &o : links) {
          if (!valid(o) || o.slot == l.slot) {
            continue;
          }
          const auto &os = st_[(size_t) o.slot];
          if (os.held || !o.alive || !o.sending) {
            continue;
          }
          const double oe = rtt_excess(o);
          if (!is_bad(o, oe)) {
            other_ok = true;
            if (!os.degraded && is_good(o, oe)) {
              other_good = true;
              other_id = o.id;
            }
          }
          // §VR-ML-ADAPTER-1214：同一顆無線電上，差的那條會把好的那條拖到 95% 以下；明顯比這條好就算撐得住
          if (!other_good && radio_partner_ok(l, o, oe)) {
            other_good = true;
            other_id = o.id;
          }
          if (s.held && l.shared_radio && o.shared_radio && now - s.held_at < k_radio_hold_grace && o.deliv_pct >= k_poor_deliv_pct &&
              oe <= k_rtt_excess_ms) {
            radio_grace = true;  // 停送後剛開始：另一條還在 80～90% 回升中
          }
        }

        if (!s.held) {
          if (!in.hold_allowed || !l.alive || !l.sending) {
            s.poor_for = s.ok_streak = steady::duration::zero();
            continue;
          }
          if (is_poor(l, excess)) {
            s.ok_streak = steady::duration::zero();
            if (!other_good) {
              s.poor_for = steady::duration::zero();  // 要在「另一條確定撐得住」的期間重新累積
            } else if (session_dirty.empty()) {
              s.poor_for += dt;
            }
            // 場次這一拍不乾淨：暫停累積、不歸零。12-13 CachyOS R3b：差的那條在送時 randomLoss 每 10 s 加一——stream.cpp 解析
            // [VIPLE-VR-LINK] 10s 那一行時，任何一條連線 deliv < 90% 都會呼叫 on_delivery() 記一次「隨機丟包」，也就是差的那條
            // 自己的送達率；「要整段乾淨」的話它永遠停不了
          } else {
            s.ok_streak += dt;
            if (s.ok_streak >= k_poor_forgive) {
              s.poor_for = steady::duration::zero();
            }
          }
          if (s.hold_after_need > k_hold_after && s.emergency_at != steady::time_point {} && now - s.emergency_at >= k_backoff_reset) {
            s.hold_after_need = k_hold_after;
          }
          if (s.poor_for >= s.hold_after_need) {
            // 停送。恢復後不久又被停送＝放行失敗：下一次要的乾淨時間加倍；很久沒停送：恢復起始值
            if (s.unheld_at != steady::time_point {} && now - s.unheld_at < k_quick_rehold) {
              s.unhold_need = std::min<steady::duration>(s.unhold_need * 2, k_unhold_max);
            } else if (s.held_at == steady::time_point {} || now - s.held_at >= k_backoff_reset) {
              s.unhold_need = k_unhold_base;
            }
            s.held = true;
            s.held_at = now;
            s.poor_for = s.ok_streak = s.clean_for = steady::duration::zero();
            s.probe_base = false;
            s.probe_pct = -1;
            ++holds_;
            out.holds.push_back(hold_change_t {l.slot, l.id, true, false});
            out.events.push_back(std::format("mute L{} reason=poor for {} s while L{} is good ({}; unmute after {} s clean)", l.id,
                                             std::chrono::duration_cast<std::chrono::seconds>(s.hold_after_need).count(), other_id, describe(l, excess),
                                             std::chrono::duration_cast<std::chrono::seconds>(s.unhold_need).count()));
          }
          continue;
        }

        // 停送中
        // 探測送達率：累計計數的差，至少 k_probe_min_pkts 個才結算
        if (!s.probe_base) {
          s.probe_base = true;
          s.probe_tx0 = l.tx_pkts;
          s.probe_rx0 = l.rx_pkts;
        } else if (l.tx_pkts >= s.probe_tx0 && l.tx_pkts - s.probe_tx0 >= k_probe_min_pkts) {
          const uint64_t dtx = l.tx_pkts - s.probe_tx0;
          const uint32_t drx = l.rx_pkts - s.probe_rx0;  // 32 bit 繞回也正確
          s.probe_pct = (int) std::min<uint64_t>(100, (uint64_t) drx * 100 / dtx);
          s.probe_tx0 = l.tx_pkts;
          s.probe_rx0 = l.rx_pkts;
          if (s.probe_pct < k_probe_good_pct) {
            s.clean_for = steady::duration::zero();
          }
        } else if (l.tx_pkts < s.probe_tx0) {
          s.probe_base = false;  // 計數倒退（不應該發生）：重新開始
        }

        // 保護：另一條出事就立刻恢復雙送
        std::string emergency;
        if (!in.hold_allowed) {
          emergency = "multi-link mode no longer allows holding";
        } else if (!session_dirty.empty() && !radio_grace) {
          emergency = std::format("the stream is not clean ({})", session_dirty);
        } else if (!other_ok && !radio_grace) {
          emergency = carrier_trouble.empty() ? std::string("no other link is carrying video") : std::format("other link in trouble ({})", carrier_trouble);
        }
        if (!emergency.empty()) {
          // 停送後另一條就出事：下一次要「很差」更久才停（10 → 20 → 40 → 80 s），k_backoff_reset 內沒再緊急恢復才回 10 s。
          // 免得另一條三不五時掉一張幀時，每十幾秒停送、恢復一次
          s.hold_after_need = std::min<steady::duration>(s.hold_after_need * 2, k_hold_after_max);
          s.emergency_at = now;
          s.held = false;
          s.poor_for = s.ok_streak = s.clean_for = steady::duration::zero();
          ++unholds_;
          out.holds.push_back(hold_change_t {l.slot, l.id, false, true});
          out.events.push_back(std::format("unmute L{} reason={} - video on it again at once ({})", l.id, emergency, describe(l, excess)));
          continue;
        }

        // 乾淨：活著、往返沒多出門檻、探測送達率（量得到時）夠
        const bool clean = l.alive && excess <= k_rtt_excess_ms && (s.probe_pct < 0 || s.probe_pct >= k_probe_good_pct);
        if (clean) {
          s.clean_for += dt;
        } else {
          s.clean_for = steady::duration::zero();
        }
        if (s.clean_for >= s.unhold_need) {
          s.held = false;
          s.unheld_at = now;
          s.poor_for = s.ok_streak = steady::duration::zero();
          ++unholds_;
          out.holds.push_back(hold_change_t {l.slot, l.id, false, false});
          out.events.push_back(std::format("unmute L{} reason=clean for {} s (rtt={} +{:.0f}ms probe deliv={}) - back to probing, video resumes when the probe gate passes",
                                           l.id, std::chrono::duration_cast<std::chrono::seconds>(s.clean_for).count(),
                                           l.rtt_ms10 < 0 ? std::string("?") : std::format("{:.1f}ms", l.rtt_ms10 / 10.0), excess,
                                           s.probe_pct < 0 ? std::string("-") : std::format("{}%", s.probe_pct)));
          s.clean_for = steady::duration::zero();
        }
      }
    }

    static std::string describe(const link_in_t &l, double excess) {
      return std::format("{}deliv={} rtt={} +{:.0f}ms{}", l.alive ? "" : "dead ", l.deliv_pct < 0 ? std::string("-") : std::format("{}%", l.deliv_pct),
                         l.rtt_ms10 < 0 ? std::string("?") : std::format("{:.1f}ms", l.rtt_ms10 / 10.0), excess, l.sending ? "" : " standby");
    }

    /// 往返時間比「所有連線裡最低的近期最低值」多出多少（ms；不知道時 0）
    double rtt_excess(const link_in_t &l) const {
      return l.rtt_ms10 >= 0 && rtt_floor_ >= 0.0 ? l.rtt_ms10 / 10.0 - rtt_floor_ : 0.0;
    }

    int level_cap(int max_kbps) const {
      return level_ >= (int) k_levels.size() ? max_kbps : std::min(max_kbps, k_levels[(size_t) level_]);
    }

    std::vector<link_state_t> st_;
    steady::time_point last_ {};
    double rtt_floor_ = -1.0;
    steady::time_point last_drop_ {};
    steady::duration clean_ {};
    steady::duration need_ = k_clean_base;
    int level_ = 0;
    bool multi_ = false;
    bool started_ = false;
    int counted_ = 0;
    int cap_ = 0;
    int raises_ = 0;
    int drops_ = 0;
    int holds_ = 0;
    int unholds_ = 0;
  };
}  // namespace vr::linkcap
