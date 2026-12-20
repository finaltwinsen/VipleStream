/**
 * @file src/ctrl_bad_tag.h
 * @brief §CTRL-BADTAG-BUDGET：控制訊息解密驗證失敗的容忍額度（10 秒內滿 10 則才收場）。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log、沒有鎖，時間由呼叫端傳入。
 * 單元測試直接 include（tests/unit/test_ctrl_bad_tag.cpp）。
 *
 * 為什麼要有：原本一則驗不過就 session::stop()，一個損壞或偽造封包就能結束整場串流。
 * 成功解密的訊息不清計數，只靠時間滑出視窗來減少，避免攻擊者夾在正常流量裡慢慢塞壞封包。
 */
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace ctrl_bad_tag {

  using steady = std::chrono::steady_clock;

  constexpr std::size_t k_limit = 10;
  constexpr std::chrono::seconds k_window {10};
  constexpr std::uint64_t k_log_every = 5;

  struct result_t {
    bool stop = false;
    std::size_t count = 0;
    bool log = false;
  };

  /// 每場一份；呼叫端必須持有 session->control.decryptMutex。
  class budget_t {
  public:
    /// 記下一次驗證失敗。成功解密不呼叫任何清除函式，只有時間過去才會滑出視窗。
    [[nodiscard]] result_t record(steady::time_point now) {
      // 時間倒退時不清舊紀錄，避免提早歸零
      while (count_ > 0 && now >= times_[head_] && now - times_[head_] >= k_window) {
        head_ = (head_ + 1) % k_limit;
        --count_;
      }

      if (count_ == k_limit) {
        times_[head_] = now;
        head_ = (head_ + 1) % k_limit;
      } else {
        times_[(head_ + count_) % k_limit] = now;
        ++count_;
      }

      result_t out;
      out.count = count_;
      out.stop = (count_ >= k_limit);
      if (!out.stop) {
        ++dropped_;
        out.log = (dropped_ == 1 || dropped_ % k_log_every == 0);
      }
      return out;
    }

  private:
    std::array<steady::time_point, k_limit> times_ {};
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::uint64_t dropped_ = 0;
  };

}  // namespace ctrl_bad_tag
