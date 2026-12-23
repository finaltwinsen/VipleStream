/**
 * @file src/retry_load.h
 * @brief §REVIEW-1223 R5-3：執行期載入的函式庫（CUDA、NVENC）：載到一次就固定，失敗過一段時間再試。
 *
 * 原本用 std::call_once 包住，失敗也算做完：服務執行中才裝好或更新驅動時，要重啟服務才會再試。
 *
 * T 要有預設建構子、`bool load()`、`bool ready`、`std::string error`。load() 失敗時自己把開了一半的函式庫關掉。
 * 每次嘗試都用新的物件，做完才發布、發布後不再改：別的執行緒拿著舊物件讀 ready／error 不必上鎖。
 * 成功之後的取用只有一個 atomic 讀取。只依賴標準庫；測試 tests/unit/test_retry_load.cpp。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace retry_load {
  /// 兩次嘗試至少隔這麼久（能力探測、/serverinfo 每次都會來問）
  inline constexpr std::chrono::seconds k_retry_interval {5};

  template<class T>
  class holder_t {
  public:
    using clock = std::chrono::steady_clock;

    /// 目前的結果（ready 可能是 false）。參考永遠有效
    T &get(clock::time_point now = clock::now()) {
      T *cur = current_.load(std::memory_order_acquire);
      if (cur != nullptr && cur->ready) {
        return *cur;
      }
      std::lock_guard lock {mu_};
      cur = current_.load(std::memory_order_relaxed);
      if (cur != nullptr && (cur->ready || now < next_try_)) {
        return *cur;
      }
      auto fresh = std::make_unique<T>();
      const bool ok = fresh->load();
      next_try_ = now + k_retry_interval;
      if (!ok && cur != nullptr && cur->error == fresh->error) {
        return *cur;  // 同一個原因：不必留新的一份
      }
      // 換下來的失敗物件不釋放：可能還有人拿著參考。只有失敗原因改變時才多一份，數量有限
      kept_.push_back(std::move(fresh));
      cur = kept_.back().get();
      current_.store(cur, std::memory_order_release);
      return *cur;
    }

  private:
    std::atomic<T *> current_ {nullptr};
    std::mutex mu_;
    clock::time_point next_try_ {};  // 以下受 mu_ 保護
    std::vector<std::unique_ptr<T>> kept_;
  };
}  // namespace retry_load
