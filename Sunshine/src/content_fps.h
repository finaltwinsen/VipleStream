/**
 * @file src/content_fps.h
 * @brief §CONTENT-FPS：內容張數比目標低很多時，編碼器每張的額度跟著內容走（純邏輯）。
 *
 * 只依賴標準函式庫，單元測試直接 include（tests/unit/test_content_fps.cpp）。
 *
 * NVENC 照建立時的幀率分配每張的位元：目標 240、內容只有 60 時，新的一張只拿到
 * 1/240 秒的額度，後面三張重複幀幾乎不用位元，總量只用到設定碼率的一小部分。
 * 這裡每張進編碼器的畫面餵一次（時刻、是不是新內容），輸出編碼器現在該用的幀率；
 * 呼叫端用它呼叫 nvenc_base::reconfigure_framerate()（VBV 一起重算、不送 IDR）。
 * 只改編碼器的速率控制參數：不改擷取節拍、送出節拍、主機顯示模式或串流幀率設定。
 *
 * 選值：用最近約 1 秒的新內容張數當內容張數，選目標張數的整數分之一
 * （1、1/2、1/3…，最低 30）裡不小於內容張數的那一級，並留 8% 餘裕
 * （候選幀率 ≥ 內容張數 × 1.08）。往下換要同一級連續成立 2 秒；往上換看最近
 * 新內容的間隔，短於目前幀率的間隔就立刻換回符合新內容的一級，所以一連串新
 * 內容不會用過大的每張額度塞爆網路。1 秒內新內容少於 5 張（靜止桌面）維持
 * 目前的值不切；兩次切換至少隔 1 秒（往上不受此限）。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>

namespace content_fps {

  constexpr std::int64_t k_window_us = 1000000;      ///< 算內容張數的視窗（約 1 秒）
  constexpr std::int64_t k_recent_us = 100000;       ///< 往上換看平均間隔的視窗（最近 100 ms）
  constexpr std::int64_t k_down_hold_us = 2000000;   ///< 往下換：條件連續成立多久
  constexpr std::int64_t k_min_switch_gap_us = 1000000;  ///< 兩次切換的最小間隔（往上不限）
  constexpr std::size_t k_static_max = 5;            ///< 視窗內新內容少於這個張數＝靜止桌面
  constexpr int k_min_fps = 30;                      ///< 候選幀率的下限

  /**
   * @brief 內容張數 content_fps_x100（fps ×100）對應的候選幀率。
   * 候選是 target／1、target／2、target／3…（整數除法），只取 ≥ 30 的級，
   * 選其中不小於內容張數 × 1.08 的最小值；內容比目標還快時回目標本身。
   * 比較用 cand × 10000 ≥ content_fps_x100 × 108，剛好在分界（相等）算合乎餘裕。
   */
  constexpr int desired_fps(int target_fps, std::int64_t content_fps_x100) {
    if (target_fps <= 0) {
      return 0;
    }
    if (target_fps <= k_min_fps) {
      return target_fps;
    }
    int answer = target_fps;
    for (int div = 1;; ++div) {
      const int cand = target_fps / div;
      if (cand < k_min_fps) {
        break;
      }
      if (static_cast<std::int64_t>(cand) * 10000 < content_fps_x100 * 108) {
        break;  // 再往下的級更小，也不會合乎餘裕
      }
      answer = cand;
    }
    return answer;
  }

  /// VBV 大小（bits），跟 nvenc_base 建立／reconfigure_framerate 同一條式子：average／fps 再加上百分比。
  constexpr std::uint32_t vbv_bits(std::int64_t average_bps, int enc_fps, int pct_increase) {
    if (average_bps <= 0 || enc_fps <= 0) {
      return 0;
    }
    std::uint64_t vbv = static_cast<std::uint64_t>(average_bps) / static_cast<std::uint64_t>(enc_fps);
    if (pct_increase > 0) {
      vbv += vbv * static_cast<std::uint64_t>(pct_increase) / 100;
    }
    return static_cast<std::uint32_t>(vbv);
  }

  /// bits 個位元以 send_bps 送出要多久（微秒）。
  constexpr std::int64_t send_us(std::uint32_t bits, std::int64_t send_bps) {
    if (bits == 0 || send_bps <= 0) {
      return 0;
    }
    return static_cast<std::int64_t>(bits) * 1000000 / send_bps;
  }

  /**
   * @brief 一個 2D NVENC 場次的控制器。只在編碼執行緒呼叫，不需要鎖。
   *
   * 時刻是餵入當下的時間（微秒，單調遞增即可；呼叫端用 steady_clock 轉過來）。
   * 時鐘倒退時整份歷史作廢、維持目前幀率重新累積，不會拿負間隔去判斷。
   */
  class controller_t {
  public:
    controller_t() = default;
    explicit controller_t(int target_fps) {
      reset(target_fps);
    }

    /// 重新開始（新場次、或 client 用 fps_events 改了目標幀率）：歷史與切換計數都清掉。
    void reset(int target_fps) {
      target_fps_ = target_fps > 0 ? target_fps : 0;
      current_fps_ = target_fps_;
      new_times_.clear();
      down_candidate_ = 0;
      down_since_us_ = 0;
      last_switch_us_ = 0;
      have_first_ = false;
      have_last_ = false;
      have_switch_ = false;
      first_us_ = 0;
      last_us_ = 0;
      switches_ = 0;
    }

    /**
     * @brief 餵進編碼器的一張。
     * @param now_us 時刻（微秒）
     * @param is_new 是不是新內容（重複幀是 false）
     * @return 編碼器現在該用的幀率（target_fps_ ≤ 0 時回 0，呼叫端不該啟用）
     */
    int feed(std::int64_t now_us, bool is_new) {
      if (target_fps_ <= 0) {
        return 0;
      }
      if (have_last_ && now_us < last_us_) {
        // 時鐘倒退：歷史作廢重新累積，這一張不判斷切換，幀率維持目前的值
        new_times_.clear();
        down_candidate_ = 0;
        first_us_ = now_us;
        have_first_ = true;
        last_us_ = now_us;
          if (is_new) {
          new_times_.push_back(now_us);
        }
        return current_fps_;
      }
      if (!have_first_) {
        first_us_ = now_us;
        have_first_ = true;
      }
      last_us_ = now_us;
      have_last_ = true;

      if (is_new) {
        new_times_.push_back(now_us);
      }
      while (!new_times_.empty() && new_times_.front() <= now_us - k_window_us) {
        new_times_.pop_front();
      }

      // 往上換：看最近 100 ms 視窗內新內容的平均間隔（最舊一張到這一張 ÷ 間隔數），
      // 短於目前幀率的間隔就代表內容已經比目前的每張額度快，馬上換到符合這個速率
      // （×1.08 餘裕）的一級，不受兩次切換間隔的限制。用平均而不是最後一個間隔，
      // 是為了擋住 60 內容 ±6 ms 的間隔抖動：單一最短間隔可能觸發，平均不會。
      // 這一張本身在呼叫端是先餵了才編碼，所以它就用換完的新額度，不會有一整串用舊額度。
      if (is_new) {
        std::size_t recent = 0;
        std::int64_t oldest_recent_us = now_us;
        for (const std::int64_t t : new_times_) {
          if (t > now_us - k_recent_us) {
            if (recent == 0) {
              oldest_recent_us = t;
            }
            ++recent;
          }
        }
        if (recent >= 4) {
          const std::int64_t span_us = now_us - oldest_recent_us;
          const std::int64_t intervals = static_cast<std::int64_t>(recent - 1);
          if (span_us > 0 && span_us * static_cast<std::int64_t>(current_fps_) < intervals * k_window_us) {
            const std::int64_t rate_x100 = intervals * 100000000 / span_us;  // fps ×100
            const int want = desired_fps(target_fps_, rate_x100);
            if (want > current_fps_) {
              switch_to(want, now_us);
              return current_fps_;
            }
          }
        }
      }

      // 往下換要先有滿 1 秒的視窗，計數才是每秒張數，否則開場的幾張會被誤算成很慢的內容
      if (now_us - first_us_ < k_window_us) {
        return current_fps_;
      }
      const std::size_t count = new_times_.size();
      if (count < k_static_max) {
        down_candidate_ = 0;  // 靜止桌面：維持目前的值，不一直切
        return current_fps_;
      }
      const int want = desired_fps(target_fps_, static_cast<std::int64_t>(count) * 100);
      if (want >= current_fps_) {
        down_candidate_ = 0;
        return current_fps_;
      }
      if (down_candidate_ != want) {
        down_candidate_ = want;
        down_since_us_ = now_us;
        return current_fps_;
      }
      if (now_us - down_since_us_ >= k_down_hold_us &&
          (!have_switch_ || now_us - last_switch_us_ >= k_min_switch_gap_us)) {
        switch_to(want, now_us);
      }
      return current_fps_;
    }

    int current_fps() const {
      return current_fps_;
    }

    int target_fps() const {
      return target_fps_;
    }

    /// 最近 1 秒視窗裡的新內容張數（上一次 feed 時的狀態）
    std::size_t content_in_last_sec() const {
      return new_times_.size();
    }

    std::uint32_t switches() const {
      return switches_;
    }

  private:
    void switch_to(int fps, std::int64_t now_us) {
      current_fps_ = fps;
      down_candidate_ = 0;
      last_switch_us_ = now_us;
      have_switch_ = true;
      ++switches_;
    }

    int target_fps_ = 0;
    int current_fps_ = 0;
    std::deque<std::int64_t> new_times_;  ///< 視窗內的新內容時刻（遞增）
    int down_candidate_ = 0;             ///< 正在等滿 2 秒的那一級（0＝沒有）
    std::int64_t down_since_us_ = 0;     ///< 這一級第一次成立的時刻
    std::int64_t last_switch_us_ = 0;
    std::int64_t first_us_ = 0;          ///< 第一次餵入的時刻（暖機判斷用）
    std::int64_t last_us_ = 0;           ///< 上一次餵入的時刻（時鐘倒退判斷用）
    bool have_first_ = false;
    bool have_last_ = false;
    bool have_switch_ = false;
    std::uint32_t switches_ = 0;
  };

}  // namespace content_fps
