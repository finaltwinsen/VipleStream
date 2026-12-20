/**
 * @file src/tunnel_send_wait.h
 * @brief §TUNNEL-SEND-DEADLINE：UDP 中繼隧道送出緩衝滿時的等待退避與丟包 log 節流。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log、沒有鎖，時間由呼叫端傳入。
 * 單元測試直接 include（tests/unit/test_tunnel_send_wait.cpp）。
 *
 * 為什麼要有：先等過一次 20 ms 逾時代表上行塞住了；接下來 200 ms 內再遇到 would_block 就不等、
 * 直接丟，避免一幀幾百包每包都等滿 20 ms 而卡住所有場次共用的影像執行緒。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace tunnel_send_wait {

  using steady = std::chrono::steady_clock;

  constexpr int k_wait_ms = 20;
  constexpr std::chrono::milliseconds k_skip_window {200};
  constexpr std::chrono::seconds k_log_interval {5};

  struct drop_log_t {
    bool should_log = false;
    std::uint64_t count = 0;
    std::int64_t secs = 0;
  };

  /// 每條 TunnelSession 一份；由 _udp_send_mtx 保護。
  class wait_policy_t {
  public:
    /// 遇到 would_block 時要不要等可寫（上次逾時後 200 ms 內直接丟）
    [[nodiscard]] bool should_wait(steady::time_point now) const {
      if (!has_timeout_) {
        return true;
      }
      // 時間倒退時允許等一次，避免被卡死在跳過狀態
      if (now < last_timeout_) {
        return true;
      }
      return (now - last_timeout_) >= k_skip_window;
    }

    /// 記錄一次等待可寫逾時（或重送仍 would_block）
    void note_timeout(steady::time_point now) {
      has_timeout_ = true;
      last_timeout_ = now;
    }

    /// 記錄一包被丟掉；每 5 秒最多回一次 should_log = true
    [[nodiscard]] drop_log_t note_drop(steady::time_point now) {
      ++dropped_;
      drop_log_t out;
      if (logged_ && now >= last_log_ && (now - last_log_) < k_log_interval) {
        return out;
      }
      out.should_log = true;
      out.count = dropped_;
      if (!logged_ || now < last_log_) {
        out.secs = 1;
      } else {
        out.secs = std::max<std::int64_t>(
          1,
          std::chrono::duration_cast<std::chrono::seconds>(now - last_log_).count()
        );
      }
      logged_ = true;
      last_log_ = now;
      dropped_ = 0;
      return out;
    }

  private:
    bool has_timeout_ = false;
    steady::time_point last_timeout_ {};
    bool logged_ = false;
    steady::time_point last_log_ {};
    std::uint64_t dropped_ = 0;
  };

}  // namespace tunnel_send_wait
