/**
 * @file src/send_deadline.h
 * @brief §VIDEO-SEND-DEADLINE（2026-12-06）：單一路徑影像送出的期限規則，與 §K.5 diag 的逐場狀態記錄。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log，時間由呼叫端傳入。
 * 平台的送出函式（platform/<os>/misc.*）與 stream.cpp 共用；單元測試直接 include（tests/unit/test_send_deadline.cpp）。
 *
 * 背景：沒有多連線的 2D 場次，影像走原本的單一 socket（SO_SNDBUF 1 MB、阻塞、沒有期限）。本機出口被掐住
 * （低速 Wi-Fi、VPN 虛擬網卡塞住、QoS 限速）時，影像執行緒會卡在一次送出裡上百秒（P18：0.1 Mbps 下約 146 秒）。
 * 2.0.441 的 §BCAST-GUARD 只讓平面多連線場次不退回阻塞路徑；這裡讓單一路徑本身有期限：
 *   1. wait_for()：平台送出函式把「到期限還剩多久」換成 poll 的逾時（ms）。期限 = forever 時和以前一樣一直等。
 *   2. frame_budget_t：一幀在單一路徑上「等送出緩衝」的總時間上限。用完就不再送這一幀剩下的部分，
 *      呼叫端記 STALL、要關鍵幀（沿用 §BCAST-GUARD）。
 *   3. state_log_t：§K.5 diag 的「第一次＋狀態轉變才印」，每場一份（原本是整個程式共用的 static，第二場以後看不到）。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace send_deadline {

  using steady = std::chrono::steady_clock;

  /// 一直等到送得出去（和原本阻塞的送出相同）
  constexpr steady::time_point k_forever = steady::time_point::max();
  /// 完全不等（送出緩衝滿就算失敗）
  constexpr steady::time_point k_no_wait = steady::time_point::min();

  // ── 常數（全部寫死，沒有設定項）────────────────────────────────────────────
  /// 一幀等送出緩衝的總時間下限。正常負載下送出緩衝（1 MB）根本不會滿，等待是 0；只有出口跟不上碼率時才會等。
  /// 100 ms ＝ §BCAST-GUARD 的 k_stall（已經當成「本機送不出去」的門檻）：Wi-Fi 重傳、省電喚醒這類瞬間突發
  /// 吸收得下（緩衝 1 MB 先頂著，滿了之後還能再等 100 ms），又遠短於 client 的凍結判定
  constexpr std::chrono::milliseconds k_frame_budget_floor {100};
  /// 幀率低時改用幾個幀週期（大約兩個幀週期；60／120 fps 時都是下限 100 ms）
  constexpr int k_frame_budget_periods = 2;
  /// 期限是 forever 時每次 poll 最多等這麼久再重試一次（Windows 的可寫通知若漏掉也不會永遠睡著）
  constexpr int k_forever_poll_cap_ms = 10;

  /// wait_for 的結果
  struct wait_t {
    bool expired = false;  ///< 期限已到：不要再等
    int timeout_ms = 0;  ///< 這次 poll 等多久（ms）；−1＝不設上限
  };

  /**
   * @brief 把期限換成這一次 poll 的逾時。
   * @param cap_ms 每次最多等多久（−1＝不限）。期限 = forever 時直接用它（−1 就是一直等，和以前一樣）
   * 剩餘時間無條件進位到 ms、至少 1 ms（不會變成 0 而忙等）；k_no_wait 一定是 expired
   */
  inline wait_t wait_for(steady::time_point deadline, steady::time_point now, int cap_ms) {
    wait_t out;
    if (deadline == k_forever) {
      out.timeout_ms = cap_ms < 0 ? -1 : cap_ms;
      return out;
    }
    if (now >= deadline) {
      out.expired = true;
      return out;
    }
    const auto left = deadline - now;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
    if (std::chrono::milliseconds {ms} < left) {
      ++ms;
    }
    ms = std::max<long long>(ms, 1);
    if (cap_ms >= 0) {
      ms = std::min<long long>(ms, cap_ms);
    }
    out.timeout_ms = (int) std::min<long long>(ms, INT32_MAX);
    return out;
  }

  /// 一幀等送出緩衝的總時間上限：max(k_frame_budget_floor, k_frame_budget_periods 個幀週期)。fps ≤ 0 時用下限
  inline std::chrono::milliseconds frame_budget(int fps) {
    if (fps <= 0) {
      return k_frame_budget_floor;
    }
    const std::chrono::milliseconds periods {(1000LL * k_frame_budget_periods + fps - 1) / fps};
    return std::max(k_frame_budget_floor, periods);
  }

  /**
   * @brief 一幀在單一路徑上的送出期限。影像執行緒每幀一個；不是執行緒安全的。
   * 每次送出前用 deadline(now) 取這一次的期限，送完用 note(花了多久) 累計。
   * 不限期（VR：不動行為）時 deadline() 一律 k_forever。
   */
  class frame_budget_t {
  public:
    frame_budget_t(std::chrono::milliseconds budget, bool limited):
        budget_(budget),
        limited_(limited) {
    }

    steady::time_point deadline(steady::time_point now) const {
      if (!limited_) {
        return k_forever;
      }
      if (used_ >= budget_) {
        return now;  // 已用完：送一次、不等
      }
      return now + (budget_ - used_);
    }

    /// 一次送出（含等待）花了多久；時間倒退（負值）當 0
    void note(steady::duration took) {
      if (took > steady::duration::zero()) {
        used_ += took;
      }
    }

    /// 這一幀已經送不出去、剩下的不送了（呼叫端在送出函式回報逾時後呼叫）
    void cut() {
      if (limited_) {
        cut_ = true;
      }
    }

    bool is_cut() const {
      return cut_;
    }

    long long used_ms() const {
      return std::chrono::duration_cast<std::chrono::milliseconds>(used_).count();
    }

    bool limited() const {
      return limited_;
    }

  private:
    steady::duration budget_;
    bool limited_;
    steady::duration used_ {};
    bool cut_ = false;
  };

  /**
   * @brief §K.5 diag：「這一場第一次」或「狀態和上次不同」才要印。每場一份（放在 session 裡）。
   * 只在單一執行緒存取；不是執行緒安全的。
   */
  class state_log_t {
  public:
    /// @return true＝這次要印
    bool note(bool state) {
      if (logged_ && state == last_) {
        return false;
      }
      logged_ = true;
      last_ = state;
      return true;
    }

  private:
    bool logged_ = false;
    bool last_ = false;
  };

}  // namespace send_deadline
