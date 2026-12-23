/**
 * @file src/platform/linux/capture_delay.h
 * @brief §FPS-CHANGE-LINUX：擷取的幀間隔，串流中途可以改。
 *
 * client 中途改幀率（0x5504：補幀倍率改變、停補改收完整幀率）時，Linux 的擷取原本停在開場的間隔：編碼端照新幀率跑，
 * 多出來的都是重複上一張（事件驅動的 portal 連重複都沒有）。編碼執行緒寫、擷取執行緒讀，所以用 atomic。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace platf {
  class capture_delay_t {
  public:
    capture_delay_t &operator=(std::chrono::nanoseconds v) {
      ns_.store(v.count(), std::memory_order_relaxed);
      return *this;
    }

    std::chrono::nanoseconds get() const {
      return std::chrono::nanoseconds {ns_.load(std::memory_order_relaxed)};
    }

    /// 整數幀率；0 或負數不動
    void set_fps(int fps) {
      if (fps > 0) {
        *this = std::chrono::nanoseconds {std::chrono::seconds {1}} / fps;
      }
    }

  private:
    std::atomic<std::int64_t> ns_ {0};
  };
}  // namespace platf
