/**
 * @file timer_resolution.h
 * @brief 場次期間才要求系統計時器精度；多場重疊時用計數，只在第一個要求、最後一個還回去時真的呼叫系統。
 */
#pragma once

#include <functional>
#include <utility>

namespace gw {
  /**
   * @brief 系統計時器精度的要求次數。apply(true) 是跟系統要精度，apply(false) 是還回去。
   *
   * 沒有場次時不該一直占著計時器精度。每一場開始要一次、結束還一次；多場同時在跑時只在第一次要、最後一次還。
   */
  class timer_resolution_t {
  public:
    using apply_fn = std::function<void(bool)>;

    explicit timer_resolution_t(apply_fn apply = {}):
        apply {std::move(apply)} {
    }

    timer_resolution_t(const timer_resolution_t &) = delete;
    timer_resolution_t &operator=(const timer_resolution_t &) = delete;

    /// 回傳 true＝這次真的跟系統要了（0→1）
    bool acquire() {
      if (count > 0) {
        ++count;
        return false;
      }
      count = 1;
      if (apply) {
        apply(true);
      }
      return true;
    }

    /// 回傳 true＝這次真的還回去了（1→0）；多還的不算
    bool release() {
      if (count == 0) {
        return false;
      }
      if (--count > 0) {
        return false;
      }
      if (apply) {
        apply(false);
      }
      return true;
    }

    int active() const {
      return count;
    }

  private:
    apply_fn apply;
    int count {};
  };
}  // namespace gw
