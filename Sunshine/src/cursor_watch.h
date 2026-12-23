/**
 * @file src/cursor_watch.h
 * @brief §BROWSER-CURSOR：瀏覽器閘道那一場期間，每 50 ms 看一次游標有沒有被藏起來。規則在 cursor_visibility.h。
 *
 * 用自己的執行緒：Windows 要把執行緒掛到目前收輸入的桌面才問得到，控制執行緒不適合一直換桌面，而且它最長 150 ms 才跑一圈。
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

// local includes
#include "cursor_visibility.h"
#include "platform/common.h"

namespace cursor_visibility {
  class watch_t {
  public:
    watch_t():
        thread_ {[this] {
          run();
        }} {
    }

    ~watch_t() {
      {
        std::lock_guard lk {mutex_};
        stop_ = true;
      }
      wake_.notify_all();
      thread_.join();
    }

    watch_t(const watch_t &) = delete;
    watch_t &operator=(const watch_t &) = delete;

    /// 還沒有結論（剛開始的一小段）時是空的。任何執行緒都可以呼叫
    std::optional<state_e> state() const {
      const int v = state_.load(std::memory_order_relaxed);
      return v < 0 ? std::nullopt : std::optional {static_cast<state_e>(v)};
    }

  private:
    void run() {
      platf::set_thread_name("cursor_watch");
      tracker_t tracker;
      std::unique_lock lk {mutex_};
      while (!stop_) {
        lk.unlock();
        if (const auto changed = tracker.step(platf::cursor_visibility_sample(), clock_ms())) {
          state_.store(static_cast<int>(*changed), std::memory_order_relaxed);
        }
        lk.lock();
        wake_.wait_for(lk, std::chrono::milliseconds {50}, [this] {
          return stop_;
        });
      }
    }

    std::atomic<int> state_ {-1};
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ {};
    std::thread thread_;  ///< 放最後：它一開始就會用到上面這些
  };
}  // namespace cursor_visibility
