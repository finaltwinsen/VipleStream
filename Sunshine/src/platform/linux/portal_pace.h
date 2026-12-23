/**
 * @file src/platform/linux/portal_pace.h
 * @brief §PORTAL-PACE：PipeWire 擷取（portal、KWin 虛擬螢幕）取張時刻的純邏輯，只用標準函式庫。
 *
 * 原本取張照串流幀率的計時器走，跟合成器送畫面的時刻無關：畫面早就到了也要等到點，主機協力補幀的三倍虛擬螢幕
 * （30 fps／89.807 Hz）平均多等 5.6 ms、最長 11 ms，而且兩邊的頻率差一點點，等多久會慢慢來回漂移。
 *
 * 做法：畫面只會在合成器更新週期的格線上到。串流間隔是週期的整數倍（n）時，下一次取張對準「n 格之後那一張應該
 * 到達的時刻」；對不上整數倍、或到達時刻根本不在格線上（可變更新率）時照舊用計時器。
 *
 * 不可比要求的幀率快（client 照要求的幀率消化，快了會積幀）：
 *  1. n 格比串流間隔短超過 0.05% 就照舊，不用正負 2% 對稱的容許；
 *  2. 另有長期上限（tat_），更新週期估錯時也擋得住。
 */
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace portal_pace {
  using clock = std::chrono::steady_clock;
  using std::chrono::nanoseconds;

  /// n≥2 時對準「應該到達的時刻」之後多久才取：到達本身有零點幾 ms 的抖動，貼著取會拿到前一張（多等一整格）。
  /// 更新率很高時不超過四分之一格，否則算格數時會進位錯。
  constexpr nanoseconds margin(nanoseconds period) {
    return std::min<nanoseconds>(std::chrono::milliseconds {1}, period / 4);
  }

  /// 比要求的幀率快這麼多以內當成相等（時鐘誤差、更新週期的量測誤差），60 fps 是 60.03
  constexpr double k_faster_tolerance = 0.0005;

  /// n 格比串流間隔長這麼多以內可以接受（更新率 119.88 對 120、89.807 對 90 都在 0.3% 內）
  constexpr double k_slower_tolerance = 0.02;

  struct plan_t {
    int n = 0;  ///< 幾個更新週期取一張；0＝對不上，照計時器
    nanoseconds step {0};  ///< n 個更新週期
  };

  /// 串流間隔對更新週期。間隔中途會變（set_client_frame_rate），所以每次取張都重算。
  inline plan_t plan(nanoseconds interval, nanoseconds period) {
    if (interval.count() <= 0 || period.count() <= 0) {
      return {};
    }
    const auto n = std::llround(static_cast<double>(interval.count()) / static_cast<double>(period.count()));
    if (n < 1) {
      return {};  // 串流比螢幕快一倍以上
    }
    const nanoseconds step = period * n;
    const double ratio = static_cast<double>(step.count()) / static_cast<double>(interval.count());
    if (ratio < 1.0 - k_faster_tolerance || ratio > 1.0 + k_slower_tolerance) {
      return {};
    }
    return {static_cast<int>(n), step};
  }

  /**
   * @brief 畫面到達的時刻：PipeWire 執行緒每一張記一筆，算出更新週期。呼叫端用同一把鎖保護 note() 與 period()。
   *
   * 虛擬螢幕的更新率是已知的（hint），只核對到達時刻真的落在那個格線上；portal 不知道更新率，用到達間隔估。
   */
  class arrivals_t {
  public:
    static constexpr std::size_t k_keep = 128;  ///< 用幾張估：60～180 Hz 約 0.7～2 秒，誤差約 0.02%
    static constexpr std::size_t k_min = 16;  ///< 少於這麼多張還不能判斷

    /// 開始擷取時呼叫。hz＝已知的更新率，不知道就給 0
    void reset(double hz) {
      hint_ = hz > 0.0 ? nanoseconds {std::llround(1e9 / hz)} : nanoseconds {0};
      period_ = hint_;
      count_ = 0;
      since_ = 0;
    }

    void note(clock::time_point at) {
      at_[count_ % k_keep] = at;
      ++count_;
      if (++since_ >= k_min) {
        since_ = 0;
        evaluate();
      }
    }

    /// 更新週期；0＝不知道，或到達時刻不在任何格線上
    nanoseconds period() const {
      return period_;
    }

  private:
    using intervals_t = std::array<double, k_keep>;

    void evaluate() {
      const std::size_t have = std::min(count_, k_keep);
      if (have < k_min) {
        return;
      }
      // 停下來的那段（桌面沒變）不算
      intervals_t x;
      std::size_t n = 0;
      for (std::size_t i = count_ - have + 1; i < count_; ++i) {
        const auto d = (at_[i % k_keep] - at_[(i - 1) % k_keep]).count();
        if (d > 1'000'000 && d < 200'000'000) {
          x[n++] = static_cast<double>(d);
        }
      }
      if (n < k_min / 2) {
        return;  // 幾乎沒有畫面：沿用上一次的結論
      }
      if (hint_.count() > 0 && on_grid(x, n, static_cast<double>(hint_.count()))) {
        period_ = hint_;
        return;
      }
      const double r = estimate(x, n);
      period_ = r > 0.0 && on_grid(x, n, r) ? nanoseconds {std::llround(r)} : nanoseconds {0};
    }

    /// 七成以上的間隔落在 r 的整數倍附近（±0.2 格）。間隔跟格線無關時大約只有四成。
    static bool on_grid(const intervals_t &x, std::size_t n, double r) {
      std::size_t hit = 0;
      for (std::size_t i = 0; i < n; ++i) {
        const double k = std::round(x[i] / r);
        hit += k >= 1.0 && std::abs(x[i] - k * r) <= 0.2 * r;
      }
      return hit * 10 >= n * 7;
    }

    /// 先拿偏短的間隔當一格（內容比螢幕慢時會跳格，中位數可能是兩格），再用總長除以總格數
    static double estimate(const intervals_t &x, std::size_t n) {
      intervals_t s = x;
      const auto nth = s.begin() + static_cast<std::ptrdiff_t>(n / 5);
      std::nth_element(s.begin(), nth, s.begin() + static_cast<std::ptrdiff_t>(n));
      double r = *nth;
      for (int pass = 0; pass < 2; ++pass) {
        double sum = 0.0;
        double periods = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
          const double k = std::round(x[i] / r);
          if (k >= 1.0 && k <= 4.0 && std::abs(x[i] - k * r) <= 0.25 * r) {
            sum += x[i];
            periods += k;
          }
        }
        if (periods < 1.0) {
          return 0.0;
        }
        r = sum / periods;
      }
      return r;
    }

    std::array<clock::time_point, k_keep> at_ {};
    std::size_t count_ = 0;  ///< 累計張數；at_ 是環狀，最近的在 (count_ - 1) % k_keep
    std::size_t since_ = 0;
    nanoseconds hint_ {0};
    nanoseconds period_ {0};
  };

  /// 決定下一次什麼時候取張。只有擷取執行緒用。
  class pacer_t {
  public:
    void reset(clock::time_point now) {
      *this = {};
      slot_ = now;
    }

    /**
     * @brief 下一次取張的時刻；已經過了就是現在取（呼叫端本來就會等到有新畫面為止）。
     * @param now 現在
     * @param interval 串流間隔（目前的，中途會變）
     * @param period 更新週期（arrivals_t::period()），0＝照計時器
     */
    clock::time_point next(clock::time_point now, nanoseconds interval, nanoseconds period) {
      if (interval.count() <= 0) {
        plan_ = {};
        return now;
      }
      if (interval != interval_) {
        interval_ = interval;
        tat_ = taken_;  // 上限從換幀率的這一刻重新算
      }
      plan_ = have_ ? plan(interval, period) : plan_t {};
      if (plan_.n == 0) {
        while (slot_ < now || slot_ <= taken_) {
          slot_ += interval;
        }
        return slot_;
      }
      if (plan_.n == 1) {
        // 每一張都要：睡過大半格，醒來等下一張到就拿
        slot_ = arrival_ + period * 3 / 4;
      } else {
        // 對準離「上次取張＋n 格」最近的那一格。以到達的格線為準，不跟著取張的時刻累加：某一張遲到（取到前一張）
        // 之後下一次就回到對的位置，內容比螢幕慢時也不會慢慢漂開。
        const auto late = margin(period);
        const double ahead = static_cast<double>((taken_ + plan_.step - late - arrival_).count());
        auto cells = std::max<std::int64_t>(1, std::llround(ahead / static_cast<double>(period.count())));
        // 內容鎖在串流幀率時每 n 格才到一張：拿到的畫面若已經等了一格以上，照 n 格走會一直晚下去。連續 4 次就往前挪一格
        stale_ = cells > plan_.n ? stale_ + 1 : 0;
        if (stale_ >= 4 && arrival_ + period * (cells - 1) + late >= tat_ - capped(interval)) {
          --cells;
          stale_ = 0;
        }
        slot_ = arrival_ + period * cells + late;
      }
      // 長期上限：平均不快過要求的幀率，最多提早一個串流間隔
      slot_ = std::max(slot_, tat_ - capped(interval));
      return slot_;
    }

    /// 拿到一張新畫面：arrival＝它到達的時刻，now＝拿到的時刻
    void taken(clock::time_point arrival, clock::time_point now) {
      have_ = true;
      arrival_ = arrival;
      taken_ = now;
      tat_ = std::max(tat_, now) + capped(interval_);
    }

    /// 最近一次 next() 的對齊結果（log 用），0＝照計時器
    int aligned_n() const {
      return plan_.n;
    }

    /// 對齊時用的更新週期（log 用）
    nanoseconds aligned_period() const {
      return plan_.n > 0 ? plan_.step / plan_.n : nanoseconds {0};
    }

  private:
    static nanoseconds capped(nanoseconds interval) {
      return nanoseconds {std::llround(static_cast<double>(interval.count()) * (1.0 - k_faster_tolerance))};
    }

    bool have_ = false;
    int stale_ = 0;  ///< 連續幾次拿到等了一格以上的畫面
    plan_t plan_;
    nanoseconds interval_ {0};
    clock::time_point slot_ {};
    clock::time_point arrival_ {};
    clock::time_point taken_ {};
    clock::time_point tat_ {};  ///< 照要求的幀率算，下一張「應該」取的時刻
  };
}  // namespace portal_pace
