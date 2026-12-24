/**
 * @file src/media_work_slots.h
 * @brief §MEDIA-WORK-SLOTS：主機分享媒體的工作名額（純邏輯，測試見 tests/unit/test_media_work_slots.cpp）。
 *
 * 目錄列表、縮圖與邊讀邊送的 Range 串流分開計數、各自有上限：長時間的 Range 連線（含還沒被
 * 讀的預開下一段）只佔 range_stream 名額，不會把短工作的名額吃完。滿了由呼叫端回 503 並印
 * 佔用數。Range worker 在等一塊送出完成時可以先把名額還回去，讀下一塊之前再拿回來。
 * 併發存取由內部的 mutex／condition_variable 保護，不依賴 Qt／SDL／網路。
 */
#pragma once

#include <condition_variable>
#include <mutex>

namespace media_work_slots {

  enum class kind_e {
    short_job,    ///< /viple/media/list 等短工作
    range_stream, ///< /viple/media/file 正在讀檔的 Range 連線
    range_open,   ///< 開著的 Range 連線（含等 client 讀走、已讓出 range_stream 的），限制執行緒總數
    thumbnail,    ///< /viple/media/thumb 的縮圖產生
  };

  struct limits_t {
    int short_jobs = 8;
    int range_streams = 8;
    int thumbnails = 4;
    int ranges_open = 32;
  };

  struct counts_t {
    int short_jobs = 0;
    int range_streams = 0;
    int thumbnails = 0;
    int ranges_open = 0;
  };

  inline int &count_ref(counts_t &counts, kind_e kind) {
    switch (kind) {
      case kind_e::short_job:
        return counts.short_jobs;
      case kind_e::range_stream:
        return counts.range_streams;
      case kind_e::range_open:
        return counts.ranges_open;
      case kind_e::thumbnail:
        return counts.thumbnails;
    }
    return counts.short_jobs;
  }

  inline int count_of(const counts_t &counts, kind_e kind) {
    switch (kind) {
      case kind_e::short_job:
        return counts.short_jobs;
      case kind_e::range_stream:
        return counts.range_streams;
      case kind_e::range_open:
        return counts.ranges_open;
      case kind_e::thumbnail:
        return counts.thumbnails;
    }
    return 0;
  }

  inline int limit_of(const limits_t &limits, kind_e kind) {
    switch (kind) {
      case kind_e::short_job:
        return limits.short_jobs;
      case kind_e::range_stream:
        return limits.range_streams;
      case kind_e::range_open:
        return limits.ranges_open;
      case kind_e::thumbnail:
        return limits.thumbnails;
    }
    return 0;
  }

  class slots_t {
  public:
    explicit slots_t(limits_t limits = {}):
        limits_(limits) {}
    slots_t(const slots_t &) = delete;
    slots_t &operator=(const slots_t &) = delete;

    /// 有名額就佔一個；滿了回 false，out 有的話填當下的佔用數（含自己這一類）。
    bool try_acquire(kind_e kind, counts_t *out = nullptr) {
      std::lock_guard lk(mutex_);
      int &used = count_ref(counts_, kind);
      if (used >= limit_of(limits_, kind)) {
        if (out != nullptr) {
          *out = counts_;
        }
        return false;
      }
      used++;
      return true;
    }

    /// 等到有名額才佔一個；只給已經開始、還要把名額拿回來的工作用，不給新請求排隊。
    void acquire(kind_e kind) {
      std::unique_lock lk(mutex_);
      cv_.wait(lk, [&]() { return count_of(counts_, kind) < limit_of(limits_, kind); });
      count_ref(counts_, kind)++;
    }

    void release(kind_e kind) {
      {
        std::lock_guard lk(mutex_);
        int &used = count_ref(counts_, kind);
        if (used > 0) {
          used--;
        }
      }
      cv_.notify_all();
    }

    counts_t snapshot() const {
      std::lock_guard lk(mutex_);
      return counts_;
    }

    limits_t limits() const {
      return limits_;
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    limits_t limits_;
    counts_t counts_;
  };

  /// 跟著 worker 走的名額；held() 時解構會還回去。release／acquire 給 Range 在等網路時讓出再拿回。
  class lease_t {
  public:
    lease_t(slots_t &slots, kind_e kind):
        slots_(&slots),
        kind_(kind) {}
    lease_t(const lease_t &) = delete;
    lease_t &operator=(const lease_t &) = delete;

    ~lease_t() {
      release();
    }

    bool try_acquire(counts_t *out = nullptr) {
      if (held_) {
        return true;
      }
      if (!slots_->try_acquire(kind_, out)) {
        return false;
      }
      held_ = true;
      return true;
    }

    void acquire() {
      if (!held_) {
        slots_->acquire(kind_);
        held_ = true;
      }
    }

    void release() {
      if (held_) {
        slots_->release(kind_);
        held_ = false;
      }
    }

    bool held() const {
      return held_;
    }

    kind_e kind() const {
      return kind_;
    }

  private:
    slots_t *slots_;
    kind_e kind_;
    bool held_ = false;
  };

}  // namespace media_work_slots
