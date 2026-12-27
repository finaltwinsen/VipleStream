/**
 * @file src/vr/vr_game_mv_late.h
 * @brief §VR-GAME-MV-LATE：遊戲 MV 壓縮工作逾時後在背景補送的期限與佇列規則。
 *
 * 廣播執行緒只短等（stream.cpp），逾時就把工作的 shared_ptr、幀號、k_step、gain_q10、
 * hub 的 keep 與期限交給 sender_t，立刻回去送下一張影像。補送執行緒等工作完成就送，
 * 失敗或超過期限就放棄；佇列滿了丟最舊的一筆，同一 hub 的同一幀不重複送。
 * 期限和佇列是純邏輯（不依賴網路／平台），單元測試直接 include（tests/unit/test_vr_game_mv_late.cpp）。
 * Windows 與 Linux 共用同一條路：等待用條件變數（沒東西時完全睡著）加短睡輪詢工作狀態，
 * 睡眠長短由呼叫端注入（Windows 不用 MinGW 的 sleep_for，見 stream.cpp 的接線）。
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "vr_game_mv_job.h"
#include "vr_mv_late.h"

namespace vr::game_mv_late {

  using steady = std::chrono::steady_clock;

  /// 補送佇列上限。逾時的張數通常是個位數；滿了丟最舊的（worker 正在處理的那張不算，見 sender_t）。
  inline constexpr std::size_t k_queue_cap = 8;
  /// 補送期限下限／上限（µs）。一般是一個串流幀週期：72 fps 約 13.9 ms。
  inline constexpr int64_t k_min_budget_us = 4000;
  inline constexpr int64_t k_max_budget_us = 25000;
  /// 補送執行緒等一個工作時每次短睡的上限（µs）。工作狀態沒有通知機制（完成端只寫 atomic），只能輪詢；
  /// 1 ms 是 palvr 補送（display_palvr.cpp）同一個量級，期限內誤差不到一格。
  inline constexpr int64_t k_poll_us = 1000;

  /**
   * @brief 一張影像的補送期限預算（µs）：一個串流幀週期，夾在 [k_min_budget_us, k_max_budget_us]。
   * @param fps 串流幀率（場次的 monitor framerate）；≤0 時用 72（和 palvr 補送登記時的 fallback 一致）
   * @param div VR 半速分頻（rate_div）；≤1 算 1。72 fps 半速＝144 fps 場次 div 2，結果同樣是 13.9 ms
   */
  inline constexpr int64_t budget_us(int fps, int div) noexcept {
    if (fps < 1) {
      fps = 72;
    }
    if (div < 1) {
      div = 1;
    }
    int64_t us = (1000000LL * div) / fps;
    if (us < k_min_budget_us) {
      us = k_min_budget_us;
    } else if (us > k_max_budget_us) {
      us = k_max_budget_us;
    }
    return us;
  }

  /// 廣播端短等之後的處置：準時拿到就當場送（不進佇列），逾時交補送，失敗（含 ready 但結果為空）直接計失敗。
  enum class wait_disposition_e : uint8_t {
    send_now = 0,
    send_late = 1,
    failed = 2,
  };

  inline constexpr wait_disposition_e disposition_of(video::vr_game_mv_job_t::wait_state_t state, bool compressed_empty) noexcept {
    if (state == video::vr_game_mv_job_t::wait_state_t::timeout) {
      return wait_disposition_e::send_late;
    }
    if (state == video::vr_game_mv_job_t::wait_state_t::ready && !compressed_empty) {
      return wait_disposition_e::send_now;
    }
    return wait_disposition_e::failed;
  }

  /// 登記一張補送單。
  struct ticket_t {
    uint32_t frame = 0;       ///< 影像幀號（頭盔用它查向量，不要求先後順序）
    uint8_t k_step = 1;       ///< 和及時送出同一份 meta
    uint16_t gain_q10 = 1024; ///< 和及時送出同一份 meta
    std::shared_ptr<video::vr_game_mv_job_t> job;  ///< 壓縮工作；state 變 ready 後 compressed 唯讀
    std::shared_ptr<void> keep;                    ///< 送出期間抓住的 hub（解構子仍毀掉原本型別）
    steady::time_point deadline {};                ///< 超過這個時刻還沒好就放棄
  };

  /// enqueue／push 的結果。duplicate 是同一 hub 的同一幀已經在佇列（或送出中）：那張會送，這次不重複登記也不計放棄。
  enum class admit_e : uint8_t {
    queued = 0,
    duplicate = 1,
    stopped = 2,
    invalid = 3,
  };

  /**
   * @brief 純佇列規則：上限、丟最舊、同一 keep 的同一幀不重複。沒有鎖、沒有執行緒，由 sender_t 握著 mutex 使用；
   *        單元測試直接用它驗規則，不用等執行緒。
   */
  class queue_t {
  public:
    struct push_result_t {
      admit_e admit = admit_e::invalid;
      std::optional<ticket_t> dropped;  ///< 佇列滿時被丟掉的最舊一筆（呼叫端在放鎖後回報放棄，票還活著）
    };

    push_result_t push(ticket_t ticket) {
      push_result_t out;
      if (!ticket.job || !ticket.keep) {
        return out;
      }
      if (contains(ticket.frame, ticket.keep.get())) {
        out.admit = admit_e::duplicate;
        return out;
      }
      if (q_.size() >= k_queue_cap) {
        out.dropped = take_front();
      }
      q_.push_back(std::move(ticket));
      out.admit = admit_e::queued;
      return out;
    }

    bool contains(uint32_t frame, const void *keep) const {
      for (const auto &t : q_) {
        if (t.frame == frame && t.keep.get() == keep) {
          return true;
        }
      }
      return false;
    }

    std::optional<ticket_t> take_front() {
      if (q_.empty()) {
        return std::nullopt;
      }
      std::optional<ticket_t> t {std::move(q_.front())};
      q_.pop_front();
      return t;
    }

    void clear() {
      q_.clear();
    }
    bool empty() const {
      return q_.empty();
    }
    std::size_t size() const {
      return q_.size();
    }

  private:
    std::deque<ticket_t> q_;
  };

  /**
   * @brief 背景補送執行緒：一條、循序處理佇列最前面的那張。
   *
   * 沒東西時在條件變數上完全睡著；有單時短睡輪詢該工作的 state（完成端沒有可叫醒的通知），
   * 睡眠間隔由 sleep_fn 注入（預設 std::this_thread::sleep_for；Windows 生產路徑改用原生短睡，見 stream.cpp）。
   * stop()（或解構）一定收得掉：設定停止旗標後 join——執行緒最慢在一個短睡間隔後脫離輪詢或自條件變數醒來，
   * 不會等一個永遠不完成的工作；佇列裡的單直接清掉、不回報（場次已結束，統計也不會再印）。
   * 送出在放掉 mutex 後進行，ticket（job 與 hub 的 keep）活到送完為止，所以不會在 hub 解構後送。
   */
  class sender_t {
  public:
    using send_fn = ::vr::mv_late::send_fn;   ///< 回傳送出的資料報數，>0 算補送成功
    using sent_fn = void (*)(void *ctx);      ///< ctx 是 ticket.keep.get()（生產路徑是 hub）
    using drop_fn = void (*)(void *ctx, bool failed);  ///< failed＝工作失敗或送不出去；false＝逾時／佇列滿
    using sleep_fn = void (*)(std::chrono::microseconds);

    explicit sender_t(send_fn send = nullptr, sent_fn on_sent = nullptr, drop_fn on_drop = nullptr, sleep_fn sleep = nullptr):
        send_ {send},
        on_sent_ {on_sent},
        on_drop_ {on_drop},
        sleep_ {sleep ? sleep : &default_sleep} {
    }

    sender_t(const sender_t &) = delete;
    sender_t &operator=(const sender_t &) = delete;
    sender_t(sender_t &&) = delete;
    sender_t &operator=(sender_t &&) = delete;

    ~sender_t() {
      stop();
    }

    /// 啟動執行緒（只能成功一次）。失敗回 false：之後的 enqueue 一律 stopped，由呼叫端按逾時計入失敗。
    bool start() noexcept {
      std::lock_guard lk {mtx_};
      if (started_ || stop_.load(std::memory_order_acquire)) {
        return started_;
      }
      try {
        worker_ = std::thread {[this] {
          thread_main();
        }};
        started_ = true;
        return true;
      } catch (...) {
        return false;
      }
    }

    /// 要求執行緒結束並 join（可重複呼叫）。從執行緒自己（回呼裡）呼叫時不 join 本身，改 detach 避免死鎖。
    void stop() noexcept {
      {
        // 要在鎖內設：執行緒剛判完「還沒停、佇列是空的」、還沒真的睡著時，鎖外的設定＋通知會落空，它就永遠睡著、join 卡死
        std::lock_guard lk {mtx_};
        stop_.store(true, std::memory_order_release);
      }
      cv_.notify_all();
      if (worker_.joinable()) {
        if (worker_.get_id() == std::this_thread::get_id()) {
          worker_.detach();
        } else {
          worker_.join();
        }
      }
      std::lock_guard lk {mtx_};
      queue_.clear();
      inflight_ = false;
    }

    admit_e enqueue(ticket_t ticket) {
      if (!ticket.job || !ticket.keep || send_ == nullptr) {
        return admit_e::invalid;
      }
      std::optional<ticket_t> dropped;
      admit_e admit = admit_e::invalid;
      try {
        std::lock_guard lk {mtx_};
        if (stop_.load(std::memory_order_acquire) || !started_) {
          return admit_e::stopped;
        }
        if (inflight_ && inflight_frame_ == ticket.frame && inflight_keep_ == ticket.keep.get()) {
          return admit_e::duplicate;
        }
        auto res = queue_.push(std::move(ticket));
        admit = res.admit;
        dropped = std::move(res.dropped);
      } catch (...) {
        // 分配失敗之類：這張沒進佇列，被丟掉的那張若已取出先回報，呼叫端再把這張按 invalid 計放棄
        if (dropped) {
          fire_drop(dropped->keep.get(), false);
        }
        return admit_e::invalid;
      }
      if (dropped) {
        fire_drop(dropped->keep.get(), false);
        dropped.reset();  // 回報完才放掉這張的 keep：回呼裡用的就是這個 hub
      }
      if (admit == admit_e::queued) {
        cv_.notify_one();
      }
      return admit;
    }

  private:
    static void default_sleep(std::chrono::microseconds us) {
      if (us > std::chrono::microseconds {0}) {
        std::this_thread::sleep_for(us);
      }
    }

    void fire_sent(void *ctx) noexcept {
      if (on_sent_ != nullptr) {
        try {
          on_sent_(ctx);
        } catch (...) {
        }
      }
    }

    void fire_drop(void *ctx, bool failed) noexcept {
      if (on_drop_ != nullptr) {
        try {
          on_drop_(ctx, failed);
        } catch (...) {
        }
      }
    }

    void thread_main() {
      for (;;) {
        ticket_t cur;
        try {
          std::unique_lock lk {mtx_};
          cv_.wait(lk, [this] {
            return stop_.load(std::memory_order_acquire) || !queue_.empty();
          });
          if (stop_.load(std::memory_order_acquire)) {
            queue_.clear();
            return;
          }
          auto taken = queue_.take_front();
          if (!taken) {
            continue;
          }
          cur = std::move(*taken);
          inflight_ = true;
          inflight_frame_ = cur.frame;
          inflight_keep_ = cur.keep.get();
        } catch (...) {
          return;  // 鎖／條件變數出錯是資源耗盡等級，執行緒直接結束（enqueue 的票由上限丟最舊回報）
        }

        enum class outcome_e : uint8_t {
          sent = 0,
          failed = 1,   ///< 工作失敗／結果為空／送不出去
          timeout = 2,  ///< 期限內沒好
          aborted = 3,  ///< stop()：不回報，直接結束
        };
        outcome_e outcome = outcome_e::timeout;
        try {
          for (;;) {
            if (stop_.load(std::memory_order_acquire)) {
              outcome = outcome_e::aborted;
              break;
            }
            // 期限先判：佇列積壓時輪到這一張可能已過期限，即使工作已完成也不送過期的向量
            // （頭盔那格早已畫完，送了也用不上，只會多花頻寬並灌高 late=）。
            const auto now = steady::now();
            if (now >= cur.deadline) {
              outcome = outcome_e::timeout;
              break;
            }
            const auto s = cur.job->state.load(std::memory_order_acquire);
            if (s != video::vr_game_mv_job_t::pending) {
              if (s == video::vr_game_mv_job_t::ready && !cur.job->compressed.empty()) {
                const auto &data = cur.job->compressed;
                int n = 0;
                try {
                  n = send_(cur.keep.get(), cur.frame, cur.k_step, cur.gain_q10, data.data(), data.size());
                } catch (...) {
                  n = 0;
                }
                outcome = n > 0 ? outcome_e::sent : outcome_e::failed;
              } else {
                outcome = outcome_e::failed;
              }
              break;
            }
            auto slice_us = std::chrono::duration_cast<std::chrono::microseconds>(cur.deadline - now).count();
            slice_us = std::min<int64_t>(slice_us, k_poll_us);
            if (slice_us < 1) {
              slice_us = 1;
            }
            sleep_(std::chrono::microseconds {slice_us});
          }
        } catch (...) {
          outcome = outcome_e::failed;
        }

        {
          std::lock_guard lk {mtx_};
          inflight_ = false;
          inflight_keep_ = nullptr;
        }
        // 回呼在清掉 inflight 之後、ticket 還活著時進行：同幀的新登記可能先進佇列，但這張不會再送第二次（已離列）。
        if (outcome == outcome_e::sent) {
          fire_sent(cur.keep.get());
        } else if (outcome == outcome_e::failed) {
          fire_drop(cur.keep.get(), true);
        } else if (outcome == outcome_e::timeout) {
          fire_drop(cur.keep.get(), false);
        }
        if (outcome == outcome_e::aborted) {
          std::lock_guard lk {mtx_};
          queue_.clear();
          return;
        }
      }
    }

    send_fn send_ = nullptr;
    sent_fn on_sent_ = nullptr;
    drop_fn on_drop_ = nullptr;
    sleep_fn sleep_ = &default_sleep;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    queue_t queue_;
    bool started_ = false;  ///< mtx_ 保護
    bool inflight_ = false; ///< mtx_ 保護：worker 正在處理（已離列）的那張，登記去重也要看它
    uint32_t inflight_frame_ = 0;
    const void *inflight_keep_ = nullptr;
    std::atomic<bool> stop_ {false};
    std::thread worker_;
  };

}  // namespace vr::game_mv_late
