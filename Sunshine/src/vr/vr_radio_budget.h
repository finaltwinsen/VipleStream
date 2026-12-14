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
 *      例外：hub 自己短暫暫停一條（飽和偵測暫停、探測中；不是 held、不是 radio_single）時照兩份夾住最多 k_pause_keep，
 *      不調整、不清視窗紀錄——那條幾秒後就回來，不設限的話控制器的 outage 拉回會在剛出事之後跳回高碼率。
 *   2. 編碼上限＝預算 ÷ n ÷（(1＋FEC%) × k_overhead）。呼叫端取 min(使用者上限, §VR-LINKCAP, 這個)，交給控制器（ABR-FAST）
 *      當上限；控制器自己的降碼／outage 拉回都被這個上限夾住（vr_abr_fast.h effective_cap_kbps、on_outage_restored），
 *      上限夾住（reason=cap）不算控制器降碼（不加 cuts_count_），§VR-LINKCAP 不會因為預算降而以為「控制器降過碼」。
 *   3. 每 1 秒結算一個視窗（用 now 的差值，不數呼叫次數；呼叫端有 ping-tick／fast-loss／enet-fec 多種來源）：
 *        輕微訊號：上行空檔 ≥ k_gap_mild_ms、任一條送達率 < k_deliv_mild_pct、救不回的幀、缺包 ≥ k_loss_pct
 *        嚴重訊號：上行空檔 ≥ k_gap_severe_ms、任一條送達率 < k_deliv_severe_pct、任一條往返比最快那條多出 ≥ k_rtt_severe_ms、
 *                  或同一秒有兩個以上輕微訊號（08:32:13：L1 89%＋救不回的幀）
 *      快速降：嚴重的一秒、或最近 k_ring 秒裡 k_ring_trip 秒不好（成串）→ 預算 × k_cut_factor（不低於 k_min_kbps），
 *              之後 k_cut_cooldown 內不再降（同一串事件不連砍），視窗紀錄清空。
 *      慢慢加：連續乾淨、而且控制器頂在這個上限（applied ≥ 上限 × k_press_ratio、實際送出 ≥ 上限 × k_loaded_ratio）累積滿
 *              need 秒 → 預算 ＋max(預算 × k_raise_frac, k_raise_min_kbps)。不好的一秒把乾淨時間歸零；沒頂到上限時暫停累積。
 *      遲滯：加了之後 k_quick_fail 內又被降＝加失敗，need 加倍（20 → 40 → 80 → 160 s）；k_backoff_reset 沒再降才回 20 s。
 *   4. 和 radio_dual_t（hub 的退回只走一條）的先後：radio_dual_t 要 10 秒裡 6 秒不好才退回；這裡嚴重的一秒或 5 秒裡 2 秒就降，
 *      所以預算先動。預算降到 k_min_kbps 還不行時，radio_dual_t 照舊退回只走一條（最後手段）。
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
  constexpr auto k_rtt_bucket = std::chrono::seconds(30);
  constexpr int k_gap_mild_ms = 50;
  constexpr int k_gap_severe_ms = 80;
  constexpr int k_deliv_mild_pct = 90;
  constexpr int k_deliv_severe_pct = 80;
  constexpr double k_rtt_severe_ms = 100.0;
  constexpr float k_loss_pct = 1.0f;
  constexpr double k_press_ratio = 0.9;
  constexpr double k_loaded_ratio = 0.7;

  struct input_t {
    int max_kbps = 0;  ///< 其他規則之前的上限（使用者設定、FEC 份額、中繼規則之後）
    int applied_kbps = 0;  ///< 控制器目前的編碼碼率
    int send_kbps = 0;  ///< 實際送出量（一份；0＝不知道或不新鮮）
    int fec_pct = 0;  ///< 目前的 FEC 比例（%）
    bool radio_single = false;  ///< hub 在「同一顆無線電只走一條」
    int uplink_gap_ms = -1;  ///< 上一次呼叫以來 hub 量到的最長上行空檔（−1＝這段沒有量測）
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
      any_radio_ = any_radio_ || any_radio;
      const bool active = any_radio && !in.radio_single && n >= 2;
      if (active) {
        last_dual_ = now;
      }
      // hub 自己短暫暫停一條（飽和偵測「cannot keep up - video paused … at least 2 s」、探測中）：不是停送（held）、
      // 也不是退回只走一條。這時 n 掉到 1，但那條幾秒後就回來、又是兩份；若這段不設限，控制器的 outage 拉回會跳到
      // 90 幾 Mbps，回來那一拍兩條各送一份高碼率（12-14 08:32:14.599 就在出事後緊接著發生）。所以這段照兩份夾住、
      // 不調整預算、不清視窗紀錄，最多 k_pause_keep
      const bool paused = active_ && !active && any_radio && !in.radio_single && held_ids.empty() && n >= 1 &&
                          now - last_dual_ < k_pause_keep;
      if (paused) {
        out.active = true;
        out.cap_kbps = enc_cap(in);
        cap_ = out.cap_kbps;
        maybe_log(now, in, out);
        return out;
      }

      if (!active) {
        std::string why = !any_radio      ? std::string("no links share the headset radio") :
                          in.radio_single ? std::string("hub fell back to one link on the shared radio") :
                          !held_ids.empty() ? std::format("muted by the quality policy:{}", held_ids) :
                                              std::format("only {} link carries video on the shared radio", n);
        if (active_) {
          out.events.push_back(std::format("off: {} - single-link rules, budget {} kbps kept for when both links carry again", why, budget_));
        }
        active_ = false;
        inactive_why_ = why;
        reset_window(now);
        clean_ = steady::duration::zero();
        out.cap_kbps = in.max_kbps;
        cap_ = out.cap_kbps;
        out.active = false;
        maybe_log(now, in, out);
        return out;
      }
      if (!active_) {
        active_ = true;
        reset_window(now);
        clean_ = steady::duration::zero();
        reason_ = std::format("on: video on {} links of one radio", n);
        out.events.push_back(std::format("on: video on {} links of one radio - budget {} kbps on air in total ({} per copy)", n, budget_, budget_ / n));
      }
      copies_ = n;

      // 這一拍的量測併進目前的視窗
      win_.gap_ms = std::max(win_.gap_ms, in.uplink_gap_ms);
      win_.frame_lost = win_.frame_lost || in.frame_lost;
      win_.loss_pct = std::max(win_.loss_pct, in.loss_pct);
      for (const auto &l : links) {
        if (!l.shared_radio || !l.alive || !l.sending || l.held) {
          continue;
        }
        if (l.deliv_pct >= 0 && (win_.deliv_min < 0 || l.deliv_pct < win_.deliv_min)) {
          win_.deliv_min = l.deliv_pct;
          win_.deliv_id = l.id;
        }
        if (l.rtt_ms10 >= 0 && rtt_floor() >= 0.0) {
          const double ex = l.rtt_ms10 / 10.0 - rtt_floor();
          if (ex > win_.rtt_excess) {
            win_.rtt_excess = ex;
            win_.rtt_id = l.id;
          }
        }
      }
      // 10 秒摘要用的極值
      sum_.gap_ms = std::max(sum_.gap_ms, in.uplink_gap_ms);
      if (win_.deliv_min >= 0 && (sum_.deliv_min < 0 || win_.deliv_min < sum_.deliv_min)) {
        sum_.deliv_min = win_.deliv_min;
      }
      sum_.rtt_excess = std::max(sum_.rtt_excess, win_.rtt_excess);

      const int cap_now = enc_cap(in);
      const bool pressing = cap_now < in.max_kbps && in.applied_kbps >= (int) (cap_now * k_press_ratio) && in.send_kbps > 0 &&
                            in.send_kbps >= (int) (cap_now * k_loaded_ratio);
      if (pressing) {
        win_.press_for += dt;
      }

      if (now - win_start_ >= k_window) {
        close_window(now, in, out);
      }
      if (need_ > k_raise_base && last_cut_ != steady::time_point {} && now - last_cut_ >= k_backoff_reset) {
        need_ = k_raise_base;
      }

      out.active = true;
      out.cap_kbps = enc_cap(in);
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
    long long clean_s() const { return std::chrono::duration_cast<std::chrono::seconds>(clean_).count(); }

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
      int deliv_min = -1;
      int deliv_id = 0;
      double rtt_excess = 0.0;
      int rtt_id = 0;
      bool frame_lost = false;
      float loss_pct = -1.0f;
      steady::duration press_for {};
    };

    int enc_cap(const input_t &in) const {
      return enc_cap_for(budget_, copies_, in.fec_pct, in.max_kbps);
    }

    void reset_window(steady::time_point now) {
      win_ = window_t {};
      win_start_ = now;
      ring_.assign(0, 0);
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
      std::vector<std::string> mild, severe;
      if (win_.gap_ms >= k_gap_severe_ms) {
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
      ring_.push_back(bad ? 1 : 0);
      if ((int) ring_.size() > k_ring) {
        ring_.erase(ring_.begin());
      }
      int nbad = 0;
      for (const int b : ring_) {
        nbad += b;
      }
      sum_bad_ += bad ? 1 : 0;
      ++sum_windows_;
      win_ = window_t {};
      win_start_ = now;

      if (bad) {
        clean_ = steady::duration::zero();
        const bool cooled = last_cut_ == steady::time_point {} || now - last_cut_ >= k_cut_cooldown;
        if ((is_severe || nbad >= k_ring_trip) && cooled && budget_ > k_min_kbps) {
          const int before = budget_;
          const int before_cap = enc_cap(in);
          budget_ = std::max(k_min_kbps, (int) (budget_ * k_cut_factor));
          const bool quick = last_raise_ != steady::time_point {} && now - last_raise_ < k_quick_fail;
          if (quick) {
            need_ = std::min<steady::duration>(need_ * 2, k_raise_max);
          }
          last_cut_ = now;
          ++cuts_;
          ring_.clear();
          reason_ = std::format("cut ({})", what);
          out.events.push_back(std::format("cut {} -> {} kbps on air ({} -> {} kbps per copy at fec {}%): {}{} - next raise needs {} s clean", before, budget_,
                                           before_cap, enc_cap(in), in.fec_pct, is_severe ? "" : std::format("{} of the last {} s bad, ", nbad, k_ring), what,
                                           need_s()));
        }
        return;
      }
      if (!pressed) {
        return;  // 沒頂到上限：乾淨也不代表撐得住更多，暫停累積（不歸零）
      }
      clean_ += len;
      if (clean_ >= need_ && budget_ < k_max_kbps) {
        const int before = budget_;
        const int before_cap = enc_cap(in);
        budget_ = std::min(k_max_kbps, budget_ + std::max(k_raise_min_kbps, (int) (budget_ * k_raise_frac)));
        last_raise_ = now;
        ++raises_;
        clean_ = steady::duration::zero();
        reason_ = std::format("raise (clean and at the cap for {} s)", need_s());
        out.events.push_back(std::format("raise {} -> {} kbps on air ({} -> {} kbps per copy at fec {}%): clean and at the cap for {} s", before, budget_,
                                         before_cap, enc_cap(in), in.fec_pct, need_s()));
      }
    }

    void maybe_log(steady::time_point now, const input_t &in, result_t &out) {
      if (now - log_at_ < k_log_every) {
        return;
      }
      log_at_ = now;
      if (!any_radio_) {
        return;
      }
      if (active_) {
        out.line10s = std::format("10s: budget={} perCopy={} (cap {} kbps at fec {}%, copies {}) applied={} reason={} | bad {}/{} s gapMax={} delivMin={} "
                                  "rttExcessMax={:.0f}ms | clean {}/{} s cuts={} raises={}",
                                  budget_, budget_ / std::max(1, copies_), cap_, in.fec_pct, copies_, in.applied_kbps, reason_, sum_bad_, sum_windows_,
                                  sum_.gap_ms < 0 ? std::string("?") : std::format("{}ms", sum_.gap_ms),
                                  sum_.deliv_min < 0 ? std::string("-") : std::format("{}%", sum_.deliv_min), sum_.rtt_excess, clean_s(), need_s(), cuts_,
                                  raises_);
      } else {
        out.line10s = std::format("10s: off ({}) budget={} kept, cap {} kbps (no extra cap) cuts={} raises={}", inactive_why_, budget_, cap_, cuts_, raises_);
      }
      sum_ = window_t {};
      sum_bad_ = sum_windows_ = 0;
    }

    int budget_ = k_start_kbps;
    int copies_ = 2;
    int cap_ = 0;
    bool active_ = false;
    bool any_radio_ = false;
    std::string reason_ = "start";
    std::string inactive_why_ = "not started";
    steady::time_point last_ {}, win_start_ {}, log_at_ {}, last_cut_ {}, last_raise_ {}, last_dual_ {};
    window_t win_ {}, sum_ {};
    int sum_bad_ = 0, sum_windows_ = 0;
    std::vector<int> ring_;
    steady::duration clean_ {};
    steady::duration need_ = k_raise_base;
    int cuts_ = 0, raises_ = 0;
    double min_cur_ = -1.0, min_prev_ = -1.0;
    steady::time_point bucket_at_ {};
  };
}  // namespace vr::radiobudget
