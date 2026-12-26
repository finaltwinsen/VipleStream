/**
 * @file src/vr/vr_runtime_lead.h
 * @brief §DUAL-CTRL-LAG-1214：走我們自己 OpenXR runtime 的 VR 場次（Windows 的異色瞳／一卡一眼、Linux 全部）姿態預測不夠遠。
 *
 * 2026-12-14 早上配戴（Eleven Table Tennis，144 Hz）：雙卡「解析度好很多，但操作浮浮的、手的位置不精準、球拍跟體感錯位」，
 * Windows host 與 CachyOS 的雙卡都一樣，host 單卡（SteamVR）沒有。同一台 host 連續兩場的頭盔 log：
 *   - 單卡（SteamVR driver）：client [VIPLE-VR-POSEERR] lag p50 −0.9～+9.5 ms、pos p50 1.2～2.0 mm；
 *   - 雙卡（runtime）：lag p50 47.4～50.4 ms、pos p50 6～10 mm；CachyOS 雙卡 50.7～52.6 ms。MTP 兩邊都是 55～60 ms。
 * 原因：runtime 的 xrWaitFrame 回報 predictedDisplayTime＝這一格的起點＋一個週期（只往前約 7 ms），遊戲照這個時刻取頭與手的
 * 姿態；畫面其實還要經過擷取、編碼、傳輸、解碼才顯示（約 50 ms）。SteamVR 路徑由 §VR-PREDICT 依 client 量到的落後調
 * SecondsFromVsyncToPhotons；runtime 路徑那一套送不出去（Windows 每秒一行「driver not connected」，Linux 的 stub 直接回 false）。
 * 頭的轉動有 client 的重投影蓋住，手沒有——手就比畫面晚約 48 ms（揮拍 3～5 m/s ≈ 15～25 cm）。
 *
 * 做法（server 端，不必換 runtime）：發布給 runtime 的追蹤共享區時，把姿態的時間標籤往前挪 lead：runtime 照
 * 「呼叫端要的時刻 − 姿態時刻」直線外插，所以頭與兩手都一起多預測 lead（同一個目標時刻）。
 *   - lead 由 tracker_t 依 client 回報的姿態落後閉迴路調整（同 §VR-PREDICT 的追蹤階段：移動平均、補一半、每視窗最多 3 ms）。
 *     我們的 runtime 一定採用中途改值，所以不必探測；學到的值依顯示週期存在行程內，和 SteamVR 路徑的值分開
 *     （兩條路徑的起點不同：SteamVR 從虛擬 vsync 算、runtime 從 xrWaitFrame 醒來算，混用會互相污染）。
 *   - 手不只直線外插：照 SteamVR 路徑的 §VR-CTRL-PREDICT，用 pose_policy.h 的 ctrl_predictor_t 把加速度修正與
 *     「扳機按著的手不預測」（拋球）帶過來，E＝runtime 會外插的長度（ctrl_extrap_s 的估計）。
 * runtime 的外插夾在 [−50, +100] ms；lead 上限 100 ms、場次內偏離起始值最多 ±40 ms。
 *
 * §RT-LEAD-HALF-1214（同日下午 CachyOS 單卡兩場 d0／d1）：client 切半速＋補幀後 leadUs 停在 71944、頭盔落後 p50 停在約 17 ms。
 * 不是時間戳語意不同（同一天雙卡的半速場 c0／c1 照常更新）——是**樣本數門檻**：門檻照名目串流率算（全速 60、半速 36），
 * 但 client 只在「頭在動、算繪位置離軌跡 5 mm 內」的新影像取一個落後樣本，單卡 host 又只出約 67 fps（半速剩約 48 fps），
 * 每秒只有 50（全速）／22～32（半速）個樣本，幾乎每一秒都被丟掉（10 秒摘要 windows＝0 時整行不印，所以 log 上看起來是凍住）。
 * 落後越大、算繪位置越常離軌跡 5 mm 以上，樣本越少——越需要修正的時候越學不到。修法：
 *   - 樣本不夠的秒（至少 k_pool_floor 個）依樣本數加權累積，累積滿門檻才當成一個視窗（最多 k_pool_max_windows 秒，湊不滿從這一秒重來）；
 *     樣本夠的秒照舊單獨算、丟掉還沒湊滿的累積。
 *   - 分頻（全速／半速）換了：半速每張顯示兩格，需要的提前量不同（d0 從全速約 9.5 ms 跳到約 20 ms）。學到的值依（顯示週期, 分頻）
 *     分開存；換過去時有學過就直接跳到那個值，沒學過就從目前的值繼續；移動平均與累積清掉，換完前 k_div_settle_windows 個視窗不用。
 *   - 10 秒摘要沒有採用的視窗也印（加上被丟的秒數與累積的視窗數），凍住時看得出原因。
 *
 * 純標頭（只依賴 pose_policy.h 與 viple_xr_track.h），單元測試：tests/unit/test_vr_runtime_lead.cpp。
 */
#pragma once

#include "src/platform/windows/steamvr_driver/pose_policy.h"
#include "tools/linux_vr/runtime/viple_xr_track.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <vector>

namespace vr::runtime_lead {

  constexpr uint32_t k_max_us = 100000;
  /// 沒學過時的起點：顯示週期＋41 ms（144 Hz 約 47.9 ms；2026-12-14 Windows 雙卡 lead 0 時量到落後 47.4～50.4 ms）
  constexpr uint32_t k_default_extra_us = 41000;
  constexpr int k_warmup_windows = 5;  ///< 每場開頭丟掉的可靠視窗（遊戲載入、host 掉拍時落後亂跳）
  constexpr int32_t k_input_clamp_us = 20000;  ///< 每個視窗先夾到 ±20 ms（同 vr_predict）
  constexpr double k_ema_alpha = 0.25;
  constexpr double k_gain = 0.5;
  constexpr int32_t k_deadband_us = 1000;
  constexpr int32_t k_max_step_us = 3000;
  constexpr int32_t k_session_drift_us = 40000;
  constexpr int16_t k_lag_none = 0x7FFF;  ///< 同 VIPLE_VR_POSE_LAG_NONE
  constexpr double k_same_period_tol = 0.03;
  // §RT-LEAD-HALF-1214：樣本不夠的秒累積起來用
  constexpr uint16_t k_pool_floor = 8;  ///< 一秒少於這麼多樣本＝頭幾乎沒動，不累積（中位數太不可靠）
  constexpr int k_pool_max_windows = 4;  ///< 最多累積幾秒；湊不滿從目前這一秒重來（太舊的落後不代表現在）
  constexpr int k_div_settle_windows = 2;  ///< 換分頻後丟掉的可靠視窗（host 換分頻的那幾張還在路上）

  /// lead 的閉迴路（同 §VR-PREDICT 的追蹤階段）。執行緒安全。
  class tracker_t {
  public:
    struct start_t {
      uint32_t us = 0;
      bool learned = false;
      bool persist = true;  ///< §VR-DEV-NOLEARN：false＝這一場調整的值不寫回（begin 的 persist）
    };

    struct update_t {
      uint32_t from_us = 0;
      uint32_t to_us = 0;
      int32_t ema_us = 0;
    };

    struct summary_t {
      uint32_t now_us = 0;
      uint32_t min_us = 0;
      uint32_t max_us = 0;
      int32_t ema_us = 0;
      uint32_t updates = 0;
      uint32_t windows = 0;
      int32_t last_lag_us = 0;  ///< 最近一個採用視窗的落後（夾值前）
      uint32_t pooled = 0;  ///< §RT-LEAD-HALF-1214：windows 裡由好幾秒累積成的個數
      uint32_t sparse = 0;  ///< §RT-LEAD-HALF-1214：樣本少於 k_pool_floor、整秒丟掉的秒數（不含 count＝0 的秒）
      // §REVIEW-1215 R087：累積滿 k_pool_max_windows 仍湊不到門檻而整段丟掉的秒數，原本完全計不到。
      uint32_t pool_dropped = 0;
      int div = 1;  ///< §RT-LEAD-HALF-1214：目前的分頻
    };

    /// 每場開始呼叫。display_period_us＝頭盔的顯示週期（半速串流時仍是顯示週期）。回傳這一場的起點。
    /// persist＝false（§VR-DEV-NOLEARN，開發用無人場次）：起點與換分頻時照常讀既有的學到值、場次內照常調整，但不寫回
    start_t begin(uint32_t display_period_us, int div = 1, bool persist = true) {
      std::lock_guard lk(m_);
      persist_ = persist;
      display_us_ = display_period_us;
      div_ = div >= 2 ? 2 : 1;
      warm_ = 0;
      ema_ = 0.0;
      have_window_ = false;
      // §REVIEW-1215 R087：上一場分頻切換後的安定期與最近落後不可帶進新場次，否則前幾個視窗被丟、摘要印舊值。
      settle_ = 0;
      last_lag_ = 0;
      pool_reset();
      sum_reset();
      start_t s;
      if (const auto l = find_learned(display_period_us, div_)) {
        s = {*l, true};
      }
      if (!s.learned) {
        s.us = clamp_us(static_cast<int64_t>(display_period_us) + k_default_extra_us);
      }
      s.persist = persist;
      start_us_ = cur_us_ = s.us;
      sum_min_ = sum_max_ = cur_us_;
      return s;
    }

    /// client 每秒一次的姿態落後中位數（0.1 ms；正＝落後）與樣本數。count < min_samples 不用。
    /// §RT-LEAD-HALF-1214：div＝host 目前套用的分頻（1 全速、2 半速）。換了的那一秒可能回傳一筆 update（跳到這個分頻學過的值）。
    std::optional<update_t> on_pose_lag(int16_t lag_100us, uint16_t count, uint16_t min_samples, int div = 1) {
      std::lock_guard lk(m_);
      if (start_us_ == 0) {
        return std::nullopt;
      }
      std::optional<update_t> jumped = switch_div(div >= 2 ? 2 : 1);
      if (lag_100us == k_lag_none || count == 0) {
        return jumped;
      }
      int32_t lag_us = static_cast<int32_t>(lag_100us) * 100;
      bool pooled = false;
      if (count < min_samples) {
        // §RT-LEAD-HALF-1214：樣本不夠的秒累積起來，湊滿門檻才當一個視窗（中位數依樣本數加權平均）
        if (count < k_pool_floor) {
          ++sum_sparse_;
          return jumped;
        }
        if (pool_windows_ >= k_pool_max_windows) {
          // §REVIEW-1215 R087：累積滿仍湊不到門檻而丟棄的秒數要計入摘要，避免永遠看不出 pool 一直被重置。
          sum_pool_dropped_ += static_cast<uint32_t>(pool_windows_);
          pool_reset();
        }
        pool_lag_sum_ += static_cast<double>(lag_us) * count;
        pool_count_ += count;
        ++pool_windows_;
        if (pool_count_ < min_samples) {
          return jumped;
        }
        lag_us = static_cast<int32_t>(std::lround(pool_lag_sum_ / static_cast<double>(pool_count_)));
        pool_reset();
        pooled = true;
      } else {
        pool_reset();  // 樣本夠的秒自己就是一個視窗；還沒湊滿的累積比它舊，丟掉
      }
      if (warm_ < k_warmup_windows) {
        ++warm_;
        return jumped;
      }
      if (settle_ > 0) {
        --settle_;
        return jumped;
      }
      // §REVIEW-1215 R087：pooled 要在 warmup／settle 丟棄判斷之後才計數，避免摘要出現 pooled > windows。
      if (pooled) {
        ++sum_pooled_;
      }
      last_lag_ = lag_us;
      const int32_t x = std::clamp(last_lag_, -k_input_clamp_us, k_input_clamp_us);
      ++sum_windows_;
      ema_ = have_window_ ? ema_ + k_ema_alpha * (x - ema_) : static_cast<double>(x);  // 第一個視窗直接當起點（不從 0 慢慢爬）
      have_window_ = true;
      if (std::abs(ema_) < k_deadband_us) {
        return jumped;
      }
      const int32_t step = std::clamp(static_cast<int32_t>(std::lround(ema_ * k_gain)), -k_max_step_us, k_max_step_us);
      const int64_t lo = std::max<int64_t>(0, static_cast<int64_t>(start_us_) - k_session_drift_us);
      const int64_t hi = std::min<int64_t>(k_max_us, static_cast<int64_t>(start_us_) + k_session_drift_us);
      const uint32_t next = static_cast<uint32_t>(std::clamp<int64_t>(static_cast<int64_t>(cur_us_) + step, lo, hi));
      if (next == cur_us_) {
        return jumped;
      }
      update_t u {jumped ? jumped->from_us : cur_us_, next, static_cast<int32_t>(std::lround(ema_))};
      ema_ -= static_cast<double>(static_cast<int32_t>(next) - static_cast<int32_t>(cur_us_));  // lead 加 1 ms → 落後少 1 ms
      cur_us_ = next;
      set_learned(next);
      sum_min_ = std::min(sum_min_, next);
      sum_max_ = std::max(sum_max_, next);
      ++sum_updates_;
      return u;
    }

    /// §VR-RT-PACE（2026-12-20）：場次中途換更新率。這個更新率（與目前的分頻）學過就用學到的值，沒有就照顯示週期的差平移
    /// （提前量裡跟著顯示週期走的那一段約是一個週期，見 k_default_extra_us），之後在新的週期名下繼續學。
    /// 回傳新的 lead；沒有場次在跑、或週期相同時是 nullopt
    std::optional<uint32_t> retune(uint32_t display_period_us) {
      std::lock_guard lk(m_);
      if (start_us_ == 0 || display_period_us == 0 || same_period(display_us_, display_period_us)) {
        return std::nullopt;
      }
      const int64_t delta = static_cast<int64_t>(display_period_us) - static_cast<int64_t>(display_us_);
      // 場次內的偏移上限跟著平移，換回來就是原本的範圍
      start_us_ = static_cast<uint32_t>(std::clamp<int64_t>(static_cast<int64_t>(start_us_) + delta, 1, k_max_us));
      display_us_ = display_period_us;
      cur_us_ = find_learned(display_us_, div_).value_or(clamp_us(static_cast<int64_t>(cur_us_) + delta));
      ema_ = 0.0;
      have_window_ = false;
      pool_reset();
      settle_ = k_div_settle_windows;
      sum_min_ = std::min(sum_min_, cur_us_);
      sum_max_ = std::max(sum_max_, cur_us_);
      return cur_us_;
    }

    uint32_t current_us() const {
      std::lock_guard lk(m_);
      return cur_us_;
    }

    /// 10 s 摘要（沒有採用的視窗時不回）。呼叫端自己控制間隔。
    std::optional<summary_t> take_summary() {
      std::lock_guard lk(m_);
      // §RT-LEAD-HALF-1214：一個視窗都沒採用、但有樣本進來（被丟或正在累積）時也回，log 上才看得出為什麼停住
      if (sum_windows_ == 0 && sum_sparse_ == 0 && sum_pool_dropped_ == 0 && pool_windows_ == 0 && sum_seen_ == 0) {
        return std::nullopt;
      }
      summary_t s {cur_us_, sum_min_, sum_max_, static_cast<int32_t>(std::lround(ema_)), sum_updates_, sum_windows_, last_lag_,
                   sum_pooled_, sum_sparse_, sum_pool_dropped_, div_};
      sum_reset();
      return s;
    }

    void reset_for_test() {
      std::lock_guard lk(m_);
      learned_.clear();
      persist_ = true;
      start_us_ = cur_us_ = 0;
      display_us_ = 0;
      div_ = 1;
      settle_ = 0;
      last_lag_ = 0;  // §REVIEW-1215 R087：與 begin() 一致，重設時不可殘留上一場的最近落後。
      warm_ = 0;
      ema_ = 0.0;
      have_window_ = false;
      pool_reset();
      sum_reset();
    }

    int div() const {
      std::lock_guard lk(m_);
      return div_;
    }

  private:
    struct learned_t {
      uint32_t display_us;
      int div;  ///< §RT-LEAD-HALF-1214：全速、半速分開存
      uint32_t lead_us;
    };

    std::optional<uint32_t> find_learned(uint32_t display_us, int div) const {
      for (const auto &l : learned_) {
        if (l.div == div && same_period(l.display_us, display_us)) {
          return l.lead_us;
        }
      }
      return std::nullopt;
    }

    /// §RT-LEAD-HALF-1214：分頻換了。持有 m_。這個分頻學過就跳過去（回傳那一筆 update），沒學過從目前的值繼續
    std::optional<update_t> switch_div(int div) {
      ++sum_seen_;
      if (div == div_) {
        return std::nullopt;
      }
      div_ = div;
      ema_ = 0.0;
      have_window_ = false;
      pool_reset();
      settle_ = k_div_settle_windows;
      const auto l = find_learned(display_us_, div_);
      if (!l) {
        return std::nullopt;
      }
      const int64_t lo = std::max<int64_t>(0, static_cast<int64_t>(start_us_) - k_session_drift_us);
      const int64_t hi = std::min<int64_t>(k_max_us, static_cast<int64_t>(start_us_) + k_session_drift_us);
      const uint32_t next = static_cast<uint32_t>(std::clamp<int64_t>(*l, lo, hi));
      if (next == cur_us_) {
        return std::nullopt;
      }
      update_t u {cur_us_, next, 0};
      cur_us_ = next;
      sum_min_ = std::min(sum_min_, next);
      sum_max_ = std::max(sum_max_, next);
      ++sum_updates_;
      return u;
    }

    void pool_reset() {
      pool_lag_sum_ = 0.0;
      pool_count_ = 0;
      pool_windows_ = 0;
    }

    static uint32_t clamp_us(int64_t us) {
      return static_cast<uint32_t>(std::clamp<int64_t>(us, 0, k_max_us));
    }

    static bool same_period(uint32_t a, uint32_t b) {
      return a != 0 && b != 0 && std::abs(static_cast<double>(a) - static_cast<double>(b)) <= k_same_period_tol * static_cast<double>(std::max(a, b));
    }

    void set_learned(uint32_t us) {
      if (!persist_) {
        return;  // §VR-DEV-NOLEARN：開發用無人場次只在場次內調整，不寫回
      }
      for (auto &l : learned_) {
        if (l.div == div_ && same_period(l.display_us, display_us_)) {
          l.lead_us = us;
          return;
        }
      }
      if (display_us_ != 0) {
        learned_.push_back({display_us_, div_, us});
      }
    }

    void sum_reset() {
      sum_min_ = sum_max_ = cur_us_;
      sum_updates_ = 0;
      sum_windows_ = 0;
      sum_pooled_ = 0;
      sum_sparse_ = 0;
      sum_pool_dropped_ = 0;
      sum_seen_ = 0;
    }

    mutable std::mutex m_;
    std::vector<learned_t> learned_;
    bool persist_ = true;  ///< §VR-DEV-NOLEARN：目前這一場可不可以寫回 learned_
    uint32_t display_us_ = 0;
    uint32_t start_us_ = 0;
    uint32_t cur_us_ = 0;
    int warm_ = 0;
    double ema_ = 0.0;
    bool have_window_ = false;
    int32_t last_lag_ = 0;
    uint32_t sum_min_ = 0;
    uint32_t sum_max_ = 0;
    uint32_t sum_updates_ = 0;
    uint32_t sum_windows_ = 0;
    // §RT-LEAD-HALF-1214
    int div_ = 1;
    int settle_ = 0;
    double pool_lag_sum_ = 0.0;
    uint32_t pool_count_ = 0;
    int pool_windows_ = 0;
    uint32_t sum_pooled_ = 0;
    uint32_t sum_sparse_ = 0;
    uint32_t sum_pool_dropped_ = 0;  ///< §REVIEW-1215 R087：累積滿仍湊不到門檻而丟掉的秒數
    uint32_t sum_seen_ = 0;  ///< 這 10 秒呼叫過幾次（有 CLIENT_TIMING 進來）
  };

  /// runtime 會把這一筆外插多久（秒）的估計：遊戲在 xrWaitFrame 醒來時讀最新一筆（到達後平均約半個取樣間隔），
  /// 要的時刻是醒來＋一個週期，姿態時刻已經挪前 lead。dt ＝ 週期＋到達到醒來 −（姿態時刻 − 到達）＋ lead。
  /// 只給 ctrl_predictor_t 當 E 用（它自己再平滑約 2 秒），誤差幾毫秒只影響加速度項的比例。
  inline double ctrl_extrap_s(uint32_t lead_us, int64_t period_ns, int64_t pose_time_ns, int64_t arrival_ns) {
    constexpr double k_arrival_to_wake_s = 0.0009;  // 576 Hz 取樣的一半
    const double ahead_s = pose_time_ns != 0 && arrival_ns != 0 ? static_cast<double>(pose_time_ns - arrival_ns) * 1e-9 : 0.0;
    const double e = static_cast<double>(std::max<int64_t>(period_ns, 0)) * 1e-9 + k_arrival_to_wake_s - ahead_s + static_cast<double>(lead_us) * 1e-6;
    return std::clamp(e, 0.0, 0.1);
  }

  /// §VR-HEAD-SMOOTH（2026-12-26）：頭部位置外插的加速度估計（STAGE 座標軸，m/s²）。
  /// 遊戲拿到的頭部位置＝最新樣本＋速度×外插長度 E（純等速、上限 100 ms）；外地線路 E 約 89 ms 且每張在 77～100 ms
  /// 之間變，漏掉的 ½·a·E² 就跟著跳（位置抖動中位數 3.6 mm），上行停頓撞到 100 ms 上限時位置凍住、樣本補到又一次跳回。
  /// runtime 那端拿這裡的估計做二次項修正；這裡只估加速度，開關與 gain 由發布端填進 TrackShm::head_acc。
  ///
  /// 為什麼一階平滑用固定的 30 ms 時間常數、且用 1−exp(−dt/τ)：樣本率 576 Hz 與 144 Hz 差四倍，固定每樣本係數會讓
  /// 平滑程度跟著取樣率變；用 dt 算係數才讓兩種更新率估出來的加速度相近。速度差分用未扣 lead 的姿態時刻，停頓後成批
  /// 補到的樣本時刻彼此仍相隔約 1.7 ms，所以不會被當成重複樣本。
  class head_acc_t {
  public:
    static constexpr double k_acc_tau_s = 0.030;  ///< 一階平滑的時間常數 τ_a
    static constexpr double k_dt_min_s = 0.0003;  ///< 小於這個值（含同一筆重複）不更新，保留上一筆當基準
    static constexpr double k_dt_max_s = 0.030;   ///< 大於這個值（空窗），或倒退超過這個值：歸零、以這一筆重新開始
    static constexpr uint64_t k_dt_min_ns = 300000;
    static constexpr uint64_t k_dt_max_ns = 30000000;
    static constexpr double k_acc_max = 20.0;  ///< 長度上限（m/s²）；超過時等比縮放，不逐軸夾

    float lin[3] {};  ///< 平滑並限幅後的加速度；估不出來時是 0

    /// 清掉狀態與輸出（場次關閉、頭不在追蹤、space_epoch 改變或 lead＝0 時呼叫）
    void reset() {
      have_prev_ = false;
      prev_time_ns_ = 0;
      for (int i = 0; i < 3; ++i) {
        prev_v_[i] = 0.0;
        acc_[i] = 0.0;
        lin[i] = 0.0f;
      }
    }

    /// 每筆新樣本呼叫一次。pose_time_ns 是**未扣 lead** 的姿態時刻；lin_vel 是 STAGE 座標軸的線速度（m/s）。
    void on_sample(const float lin_vel[3], int64_t pose_time_ns) {
      if (lin_vel == nullptr) {
        reset();
        return;
      }
      for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(lin_vel[i])) {
          reset();  // 非有限輸入不能當基準；下一次有限樣本重新開始
          return;
        }
      }
      if (!have_prev_) {
        restart(lin_vel, pose_time_ns);
        return;
      }
      if (pose_time_ns < prev_time_ns_) {
        if (static_cast<uint64_t>(prev_time_ns_) - static_cast<uint64_t>(pose_time_ns) <= k_dt_max_ns) {
          // 小幅倒退是時鐘對映往下修正造成的（樣本本身照順序）：只換基準、留著估計。歸零的話要約 30 ms 才估得回來，
          // 外地線路上修正又多，加速度會一直斷掉
          prev_time_ns_ = pose_time_ns;
          for (int i = 0; i < 3; ++i) {
            prev_v_[i] = static_cast<double>(lin_vel[i]);
          }
          return;
        }
        restart(lin_vel, pose_time_ns);  // 倒退很多：換了時鐘，舊狀態不可信
        return;
      }
      const uint64_t dt_ns = static_cast<uint64_t>(pose_time_ns) - static_cast<uint64_t>(prev_time_ns_);
      if (dt_ns > k_dt_max_ns) {
        restart(lin_vel, pose_time_ns);  // 空窗太久：加速度歸零，以這一筆重新開始
        return;
      }
      if (dt_ns < k_dt_min_ns) {
        return;  // 重複或太近：不更新，也保留上一筆當基準
      }
      const double dt_s = static_cast<double>(dt_ns) * 1e-9;
      const double g = 1.0 - std::exp(-dt_s / k_acc_tau_s);
      double next[3];
      for (int i = 0; i < 3; ++i) {
        const double deriv = (static_cast<double>(lin_vel[i]) - prev_v_[i]) / dt_s;
        next[i] = acc_[i] + (deriv - acc_[i]) * g;
      }
      const double len = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2]);
      if (len > k_acc_max && len > 0.0) {
        const double scale = k_acc_max / len;
        for (int i = 0; i < 3; ++i) {
          next[i] *= scale;
        }
      }
      for (int i = 0; i < 3; ++i) {
        acc_[i] = next[i];
        lin[i] = static_cast<float>(next[i]);
      }
      // float 捨入可能讓長度比上限多一兩個 ulp；再等比收回一次，確保送出去的值不超過上限
      const float flen = std::sqrt(lin[0] * lin[0] + lin[1] * lin[1] + lin[2] * lin[2]);
      if (flen > static_cast<float>(k_acc_max) && flen > 0.0f) {
        const float fscale = static_cast<float>(k_acc_max) / flen;
        for (int i = 0; i < 3; ++i) {
          lin[i] *= fscale;
          acc_[i] = static_cast<double>(lin[i]);
        }
      }
      prev_time_ns_ = pose_time_ns;
      for (int i = 0; i < 3; ++i) {
        prev_v_[i] = static_cast<double>(lin_vel[i]);
      }
    }

    const float *accel() const {
      return lin;
    }

    double length() const {
      return std::sqrt(static_cast<double>(lin[0]) * lin[0] + static_cast<double>(lin[1]) * lin[1] + static_cast<double>(lin[2]) * lin[2]);
    }

  private:
    void restart(const float lin_vel[3], int64_t pose_time_ns) {
      have_prev_ = true;
      prev_time_ns_ = pose_time_ns;
      for (int i = 0; i < 3; ++i) {
        prev_v_[i] = static_cast<double>(lin_vel[i]);
        acc_[i] = 0.0;
        lin[i] = 0.0f;
      }
    }

    bool have_prev_ = false;
    int64_t prev_time_ns_ = 0;
    double prev_v_[3] {};
    double acc_[3] {};
  };

  /// 每一筆發布到 runtime 的追蹤做的事（持有呼叫端的鎖；一個發布者一份）
  class publisher_t {
  public:
    struct stats_t {
      uint64_t samples = 0;
      double e_sum_s = 0.0;
      double ctrl_lag_max_s = 0.0;  ///< 手比顯示時刻晚多久（扳機按著時＞0）
      double acc_max = 0.0;
      uint64_t held = 0;  ///< 有一手扳機按著的筆數
      double head_acc_max = 0.0;  ///< 這一視窗頭部加速度估計的最大長度（m/s²）
    };

    void reset() {
      pred_[0].reset();
      pred_[1].reset();
      head_acc_.reset();
      have_epoch_ = false;
      epoch_ = 0;
      stats_ = {};
    }

    /**
     * @brief lead_us＝0：完全不動（舊行為）。否則姿態時刻往前挪 lead、有追蹤的手過 ctrl_predictor_t。
     * @param now_ns 這一筆到達 server 的時刻（同 arrival 的時鐘；給 predictor 判斷停頓與扳機放開的時間）
     * @param space_epoch client 的空間 epoch；變了頭部加速度歸零重來（身體與頭的座標系換了）
     * @return 寫進共享區的姿態時刻
     */
    int64_t process(viple_xr::TrackPose pose[3], const viple_xr::TrackInput input[2], uint8_t flags, int64_t pose_time_ns, int64_t arrival_ns,
                    uint32_t lead_us, int64_t period_ns, uint16_t space_epoch = 0) {
      if (lead_us == 0 || pose_time_ns == 0) {
        head_acc_.reset();  // 提早回傳也不可以留上一場／上一筆的加速度
        have_epoch_ = false;
        return pose_time_ns;
      }
      const double e = ctrl_extrap_s(lead_us, period_ns, pose_time_ns, arrival_ns);
      // §VR-HEAD-SMOOTH：頭部加速度用未扣 lead 的姿態時刻；頭不在追蹤或空間 epoch 換了都歸零重來
      if (!(flags & viple_xr::kTrkHmd)) {
        head_acc_.reset();
        have_epoch_ = false;
      } else {
        if (!have_epoch_ || space_epoch != epoch_) {
          head_acc_.reset();
          epoch_ = space_epoch;
          have_epoch_ = true;
        }
        head_acc_.on_sample(pose[0].lin_vel, pose_time_ns);
      }
      stats_.head_acc_max = std::max(stats_.head_acc_max, head_acc_.length());
      ++stats_.samples;
      stats_.e_sum_s += e;
      bool any_held = false;
      for (int h = 0; h < 2; ++h) {
        if (!(flags & (h == 0 ? viple_xr::kTrkLeft : viple_xr::kTrkRight))) {
          continue;
        }
        viple_xr::TrackPose &p = pose[1 + h];
        // 扳機按著（類比值 12.5% 以上或按鍵位元）＝這隻手在拿東西：不預測（同 steamvr_driver/tracking.cpp）
        const bool held = input[h].trigger >= 0x2000 || (input[h].buttons & viple_xr::kBtnTrigger) != 0;
        any_held = any_held || held;
        pred_[h].on_fresh(p.pos, p.rot, p.lin_vel, p.ang_vel, pose_time_ns, e, held, arrival_ns, 1000000000ll);
        pred_[h].apply(p.pos, p.rot, p.lin_vel, p.ang_vel);
        stats_.ctrl_lag_max_s = std::max(stats_.ctrl_lag_max_s, pred_[h].lag_s());
        stats_.acc_max = std::max(stats_.acc_max, pred_[h].acc_len());
      }
      if (any_held) {
        ++stats_.held;
      }
      return pose_time_ns - static_cast<int64_t>(lead_us) * 1000;
    }

    const head_acc_t &head_acc() const {
      return head_acc_;
    }

    stats_t take_stats() {
      const stats_t s = stats_;
      stats_ = {};
      return s;
    }

  private:
    vrdrv::ctrl_predictor_t pred_[2];
    head_acc_t head_acc_;
    bool have_epoch_ = false;
    uint16_t epoch_ = 0;
    stats_t stats_;
  };

  // ── 行程內的全域狀態（編排器設、stream.cpp 的 CLIENT_TIMING 與追蹤發布讀）──
  inline tracker_t &tracker() {
    static tracker_t t;
    return t;
  }

  inline std::atomic<bool> g_active {false};  ///< 目前這一場走 runtime 路徑（CLIENT_TIMING 改送這裡，不送 SteamVR driver）
  inline std::atomic<uint32_t> g_lead_us {0};
  inline std::atomic<int64_t> g_period_ns {0};

  /// runtime 路徑的場次開始：起點寫進 lead，回傳起點（呼叫端記 log）。persist＝false：開發用無人場次（§VR-DEV-NOLEARN）
  inline tracker_t::start_t session_begin(uint32_t display_period_us, int64_t period_ns, bool persist = true) {
    const auto s = tracker().begin(display_period_us, 1, persist);
    g_period_ns.store(period_ns, std::memory_order_relaxed);
    g_lead_us.store(s.us, std::memory_order_relaxed);
    g_active.store(true, std::memory_order_release);
    return s;
  }

  /// SteamVR 路徑的場次開始：CLIENT_TIMING 回到 §VR-PREDICT
  inline void session_steamvr() {
    g_active.store(false, std::memory_order_release);
  }

  inline bool active() {
    return g_active.load(std::memory_order_acquire);
  }

  inline void set_lead_us(uint32_t us) {
    g_lead_us.store(std::min(us, k_max_us), std::memory_order_relaxed);
  }

  /// §VR-RT-PACE：runtime 的更新率換好了：提前量與外插長度的週期一起換。回傳新的提前量（沒變時是目前的值）
  inline uint32_t session_retune(int64_t period_ns) {
    g_period_ns.store(period_ns, std::memory_order_relaxed);
    if (const auto us = tracker().retune(static_cast<uint32_t>(std::max<int64_t>(period_ns, 0) / 1000))) {
      set_lead_us(*us);
    }
    return g_lead_us.load(std::memory_order_relaxed);
  }

  inline uint32_t lead_us() {
    return active() ? g_lead_us.load(std::memory_order_relaxed) : 0u;
  }

  inline int64_t period_ns() {
    return g_period_ns.load(std::memory_order_relaxed);
  }

}  // namespace vr::runtime_lead
