/**
 * @file src/platform/windows/capture_phase.h
 * @brief §CAP-PHASE 往前拉節拍時的記帳。只有純邏輯，單元測試在 tests/unit/test_capture_phase.cpp。
 */
#pragma once

#include <chrono>
#include <cstdint>

namespace capture_phase {
  /**
   * @brief 把節拍往前拉的時間記下來，累積滿一格就要呼叫端略過一張。
   *
   * §REVIEW-1224 P6-1：client 要 89.89 張、主機螢幕剛好 90 或 180 Hz 時，節拍每張比螢幕慢一點點，畫面年齡一長出來就被
   * 拉回去，長期平均又變成 90 張，等於沒理會 client 要的數字；client 每秒多收的那一點會慢慢墊高它的顯示佇列。
   * 只有 client 要的是非整數幀率時才記帳：要整數的場次本來就希望跟著主機的螢幕走。
   */
  class debt_t {
  public:
    /// 拉了 shift。回傳要多略過幾張（節拍的張數加上這個值）
    std::uint32_t on_pull(std::chrono::nanoseconds shift, std::uint32_t strict_num, std::uint32_t strict_den) {
      if (strict_num == 0 || strict_den <= 1 || shift <= std::chrono::nanoseconds::zero()) {
        return 0;
      }
      debt_ += shift;
      const std::chrono::nanoseconds interval {static_cast<std::int64_t>(1'000'000'000LL * strict_den / strict_num)};
      if (interval <= std::chrono::nanoseconds::zero() || debt_ < interval) {
        return 0;
      }
      const auto skip = debt_ / interval;
      debt_ -= interval * skip;
      return static_cast<std::uint32_t>(skip);
    }

    /// 中途換幀率：之前欠的不算了
    void reset() {
      debt_ = std::chrono::nanoseconds::zero();
    }

  private:
    std::chrono::nanoseconds debt_ {0};
  };
}  // namespace capture_phase
