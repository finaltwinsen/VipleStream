// SPDX-License-Identifier: GPL-3.0-only
// §UPLOAD-PAR：CPU→第二張卡映射的寫入佇列與範圍切割（純標準 C++，不碰 Vulkan）。
// 送出執行緒先把改過的段定格到 last 並寫第一張卡，寫第二張卡的工作則交給這裡的輔助執行緒；
// 第二張卡要讀這些記憶體、對它 flush／Unmap／Free，或讀回／下一次 put 要動同一段 last 之前，
// 呼叫端用 wait_range／wait_key／wait_all 等它做完。量很小（< kInlineThreshold）時由呼叫端在
// 原執行緒做，不喚醒輔助執行緒。等呼叫用 condition_variable，不長時間自旋。
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace viple_dual_upload {

  /// 小於這個量時直接在呼叫端執行緒寫，不叫醒輔助執行緒。
  inline constexpr uint64_t kInlineThreshold = 64ull << 10;
  /// 一次排給輔助執行緒的範圍最多這麼大，讓第一張卡還在寫後面時第二張卡已能開工。
  inline constexpr uint64_t kChunkBytes = 128ull << 10;

  struct Span {
    uint64_t off = 0, len = 0;
  };

  /// 把 [off, off+len) 切成不超過 max_chunk 的連續範圍（保持順序、不重疊、覆蓋完整）。
  inline void split_range(uint64_t off, uint64_t len, uint64_t max_chunk, std::vector<Span> &out) {
    out.clear();
    if (len == 0) return;
    if (max_chunk == 0) max_chunk = 1;
    uint64_t p = off;
    const uint64_t end = off + len;
    while (p < end) {
      const uint64_t rem = end - p;
      const uint64_t n = rem < max_chunk ? rem : max_chunk;
      out.push_back({p, n});
      p += n;
    }
  }

  inline std::vector<Span> split_range(uint64_t off, uint64_t len, uint64_t max_chunk) {
    std::vector<Span> out;
    split_range(off, len, max_chunk, out);
    return out;
  }

  /// 這次送出要不要用輔助執行緒（沒有東西寫或量很小就留在原執行緒）。
  inline bool should_parallelize(bool enabled, uint64_t total_bytes) {
    return enabled && total_bytes >= kInlineThreshold;
  }

  /// 一條輔助執行緒的 FIFO 拷貝佇列。拷貝期間 job 留在佇列裡，等待範圍重疊的人看得到它還沒做完。
  class UploadWorker {
   public:
    struct Stats {
      uint64_t jobs = 0;          ///< 已完成的非同步拷貝筆數
      uint64_t bytes = 0;         ///< 已完成的非同步拷貝位元組
      uint64_t copy_ns = 0;       ///< 輔助執行緒實際做 memcpy 的奈秒數（整批計時）
      uint64_t inline_jobs = 0;   ///< 停用時直接在呼叫端做的筆數
      uint64_t inline_bytes = 0;
    };

    explicit UploadWorker(bool enabled = true) : enabled_(enabled) {}
    ~UploadWorker() { shutdown(); }
    UploadWorker(const UploadWorker &) = delete;
    UploadWorker &operator=(const UploadWorker &) = delete;

    bool enabled() const { return enabled_.load(std::memory_order_acquire); }

    /// 停用前先把已排進去的做完（之後 copy_async 改在呼叫端直接做）。
    void set_enabled(bool on) {
      if (on) {
        enabled_.store(true, std::memory_order_release);
        return;
      }
      std::unique_lock<std::mutex> lk(mu_);
      enabled_.store(false, std::memory_order_release);
      done_cv_.wait(lk, [&] { return q_.empty(); });
    }

    /// 排一筆拷貝；停用或空範圍時直接在呼叫端做。key 通常是來源（last）基底，用來比對重疊範圍。
    void copy_async(void *dst, const void *src, uint64_t off, uint64_t len, const void *key) {
      if (len == 0) return;
      std::vector<Span> one {{off, len}};
      copy_async(dst, src, one, key, 0);
    }

    /// 排一批範圍（同一塊記憶體、彼此不重疊）：整批只上一次鎖、叫醒一次。tag 是排的人的編號，給 wait_key_except 用。
    /// 回來之後 spans 已清空。
    void copy_async(void *dst, const void *src, std::vector<Span> &spans, const void *key, uint64_t tag) {
      if (spans.empty()) return;
      {
        std::unique_lock<std::mutex> lk(mu_);
        if (enabled_.load(std::memory_order_relaxed)) {
          start_locked();
          Job j;
          j.dst = dst;
          j.src = src;
          j.key = key;
          j.tag = tag;
          j.spans = std::move(spans);
          spans.clear();
          q_.push_back(std::move(j));
          cv_.notify_one();
          return;
        }
      }
      for (const Span &s : spans) copy_inline(dst, src, s.off, s.len);
      spans.clear();
    }

    /// 直接在呼叫端做（量很小時用；不計入輔助執行緒時間）。
    void copy_inline(void *dst, const void *src, uint64_t off, uint64_t len) {
      if (len == 0) return;
      std::memcpy(static_cast<uint8_t *>(dst) + off, static_cast<const uint8_t *>(src) + off, static_cast<size_t>(len));
      inline_jobs_.fetch_add(1, std::memory_order_relaxed);
      inline_bytes_.fetch_add(len, std::memory_order_relaxed);
    }

    /// 等 key 為 base、和 [lo, hi) 重疊的拷貝全部做完。
    void wait_range(const void *key, uint64_t lo, uint64_t hi) {
      if (lo >= hi) return;
      std::unique_lock<std::mutex> lk(mu_);
      done_cv_.wait(lk, [&] {
        for (const Job &j : q_) {
          if (j.key != key) continue;
          for (const Span &s : j.spans)
            if (s.off < hi && lo < s.off + s.len) return false;
        }
        return true;
      });
    }

    /// 等 key 的全部拷貝做完（釋放來源／目的之前用）。
    void wait_key(const void *key) {
      std::unique_lock<std::mutex> lk(mu_);
      done_cv_.wait(lk, [&] {
        for (const Job &j : q_)
          if (j.key == key) return false;
        return true;
      });
    }

    /// 等 key 上不是 tag 自己排的拷貝做完：同一次抄寫的各段不重疊，不必等自己。
    void wait_key_except(const void *key, uint64_t tag) {
      std::unique_lock<std::mutex> lk(mu_);
      done_cv_.wait(lk, [&] {
        for (const Job &j : q_)
          if (j.key == key && j.tag != tag) return false;
        return true;
      });
    }

    void wait_all() {
      std::unique_lock<std::mutex> lk(mu_);
      done_cv_.wait(lk, [&] { return q_.empty(); });
    }

    /// 等完已排的工作、停掉執行緒；之後 copy_async 都在呼叫端做。可重複呼叫。
    void shutdown() {
      std::thread th;
      {
        std::unique_lock<std::mutex> lk(mu_);
        enabled_.store(false, std::memory_order_release);
        if (!started_) return;
        quit_ = true;
        cv_.notify_all();
        done_cv_.wait(lk, [&] { return q_.empty() && finished_; });
        th = std::move(th_);
        started_ = false;
      }
      if (th.joinable()) th.join();
    }

    Stats stats() const {
      Stats s;
      s.jobs = jobs_.load(std::memory_order_relaxed);
      s.bytes = bytes_.load(std::memory_order_relaxed);
      s.copy_ns = copy_ns_.load(std::memory_order_relaxed);
      s.inline_jobs = inline_jobs_.load(std::memory_order_relaxed);
      s.inline_bytes = inline_bytes_.load(std::memory_order_relaxed);
      return s;
    }

   private:
    struct Job {
      void *dst = nullptr;
      const void *src = nullptr;
      const void *key = nullptr;
      uint64_t tag = 0;
      std::vector<Span> spans;
    };

    void start_locked() {
      if (started_) return;
      started_ = true;
      quit_ = false;
      finished_ = false;
      th_ = std::thread([this] { loop(); });
    }

    static uint64_t clock_ns() {
      return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    void loop() {
      std::unique_lock<std::mutex> lk(mu_);
      for (;;) {
        cv_.wait(lk, [&] { return !q_.empty() || quit_; });
        if (q_.empty()) {
          if (quit_) {
            finished_ = true;
            done_cv_.notify_all();
            return;
          }
          continue;
        }
        uint64_t burst_bytes = 0, burst_jobs = 0;
        const uint64_t t0 = clock_ns();
        while (!q_.empty()) {
          // 還留在佇列裡，等範圍重疊的人看得到它還沒做完。deque 尾端再排新的不會讓開頭的參考失效，只有這條執行緒會 pop
          const Job &j = q_.front();
          lk.unlock();
          uint64_t n = 0;
          for (const Span &s : j.spans) {
            std::memcpy(static_cast<uint8_t *>(j.dst) + s.off, static_cast<const uint8_t *>(j.src) + s.off, static_cast<size_t>(s.len));
            n += s.len;
          }
          lk.lock();
          q_.pop_front();
          burst_bytes += n;
          burst_jobs++;
          done_cv_.notify_all();
          if (quit_ && q_.empty()) break;
        }
        const uint64_t t1 = clock_ns();
        jobs_.fetch_add(burst_jobs, std::memory_order_relaxed);
        bytes_.fetch_add(burst_bytes, std::memory_order_relaxed);
        copy_ns_.fetch_add(t1 >= t0 ? t1 - t0 : 0, std::memory_order_relaxed);
      }
    }

    std::mutex mu_;
    std::condition_variable cv_, done_cv_;
    std::deque<Job> q_;
    std::thread th_;
    std::atomic<bool> enabled_ {true};
    bool started_ = false, quit_ = false, finished_ = false;
    std::atomic<uint64_t> jobs_ {0}, bytes_ {0}, copy_ns_ {0}, inline_jobs_ {0}, inline_bytes_ {0};
  };

}  // namespace viple_dual_upload
