/**
 * @file src/client_cursor_watch.h
 * @brief §CLIENT-CURSOR：協商成功的場次期間，每 8 ms 看一次游標的位置、剪裁範圍與形狀，判斷狀態。
 *
 * 用自己的執行緒：Windows 要把執行緒掛到目前收輸入的桌面才問得到（platf::client_cursor_sample 裡的
 * follow_input_desktop)，控制執行緒不適合一直換桌面，而且它最長 150 ms 才跑一圈。規則在 client_cursor.h。
 * 執行緒只把最新快照（狀態、位置、螢幕尺寸、目前形狀）發布出來，control 執行緒讀快照送形狀與狀態。
 * 觀看端送來絕對座標時，由輸入執行緒經 absolute_sink_t 登記，取樣執行緒下一次取樣時餵給判斷器
 * （sink 是 share_ptr：輸入執行緒的觀察者可以比這一場晚一點結束，寫進已無人讀的 sink 沒關係）。
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

// local includes
#include "client_cursor.h"
#include "platform/common.h"

namespace client_cursor {
  class watch_t {
  public:
    /// 觀看端絕對座標的登記處：輸入執行緒寫、取樣執行緒讀。
    struct absolute_sink_t {
      void store(int x, int y, std::uint64_t at_ms) {
        std::lock_guard lk {mtx};
        valid = true;
        this->x = x;
        this->y = y;
        at = at_ms;
        ++seq;
      }

      bool read(std::uint64_t &seq_out, int &x_out, int &y_out, std::uint64_t &at_out) const {
        std::lock_guard lk {mtx};
        if (!valid) {
          return false;
        }
        seq_out = seq;
        x_out = x;
        y_out = y;
        at_out = at;
        return true;
      }

      mutable std::mutex mtx;
      bool valid = false;
      int x = 0;
      int y = 0;
      std::uint64_t at = 0;
      std::uint64_t seq = 0;
    };

    struct snapshot_t {
      state_e state = state_e::unknown;
      bool has_shape = false;
      shape_t shape;
      bool shape_unknown = false;  ///< 換了游標還沒取到點陣：shape 已清掉、這段期間不要再用上一支的形狀
      bool pos_valid = false;
      int x = 0;  ///< 主機游標熱點位置（螢幕像素），pos_valid 才有意義
      int y = 0;
      int screen_width = 0;
      int screen_height = 0;
    };

    /// on_change：狀態或形狀變了時在取樣執行緒呼叫（叫醒控制迴圈馬上送，不必等它自己的 150 ms）。
    explicit watch_t(std::function<void()> on_change = {}):
        on_change_ {std::move(on_change)},
        sink_ {std::make_shared<absolute_sink_t>()},
        thread_ {[this] {
          run();
        }} {}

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

    /// 最新快照（任何執行緒都可以呼叫）。
    snapshot_t snapshot() const {
      std::lock_guard lk {snapshot_mtx_};
      return snapshot_;
    }

    /// 給輸入執行緒的觀察者用（見 stream.cpp 場次開始時接上）。
    std::shared_ptr<absolute_sink_t> absolute_sink() const {
      return sink_;
    }

  private:
    void run() {
      platf::set_thread_name("client_cursor");
      tracker_t tracker;
      std::uint64_t applied_abs_seq = 0;
      std::unique_lock lk {mutex_};
      while (!stop_) {
        lk.unlock();
        const auto sample = platf::client_cursor_sample();
        std::uint64_t seq = 0;
        int ax = 0, ay = 0;
        std::uint64_t at = 0;
        if (sink_->read(seq, ax, ay, at) && seq != applied_abs_seq) {
          applied_abs_seq = seq;
          tracker.note_absolute(ax, ay, at);
        }
        sample_t pure;
        pure.visibility = sample.visibility;
        pure.pos_valid = sample.ok;
        pure.x = sample.x;
        pure.y = sample.y;
        pure.clip_valid = sample.clip_valid;
        pure.clip_left = sample.clip_left;
        pure.clip_top = sample.clip_top;
        pure.clip_right = sample.clip_right;
        pure.clip_bottom = sample.clip_bottom;
        pure.screen_width = sample.screen_width;
        pure.screen_height = sample.screen_height;
        pure.pos_lag_ms = sample.pos_lag_ms;
        const auto effective = tracker.step(pure, cursor_visibility::clock_ms());

        bool changed = false;
        {
          std::lock_guard slk {snapshot_mtx_};
          const bool had_shape = snapshot_.has_shape;
          changed = snapshot_.state != effective || (sample.has_shape && sample.shape_fresh);
          snapshot_.state = effective;
          snapshot_.pos_valid = sample.ok;
          if (sample.ok) {
            snapshot_.x = sample.x;
            snapshot_.y = sample.y;
          }
          snapshot_.screen_width = sample.screen_width;
          snapshot_.screen_height = sample.screen_height;
          snapshot_.shape_unknown = sample.shape_unknown;
          if (sample.shape_unknown) {
            // 換游標卻取不到點陣：上一支的形狀清掉（取到之後才會在下面採用回來）。
            snapshot_.shape = {};
            snapshot_.has_shape = false;
          } else if (sample.has_shape && (sample.shape_fresh || !snapshot_.has_shape)) {
            snapshot_.shape = sample.shape;
            snapshot_.has_shape = true;
          }
          changed = changed || snapshot_.has_shape != had_shape;
        }
        if (changed && on_change_) {
          on_change_();
        }
        lk.lock();
        wake_.wait_for(lk, std::chrono::milliseconds {8}, [this] {
          return stop_;
        });
      }
    }

    std::function<void()> on_change_;
    std::shared_ptr<absolute_sink_t> sink_;
    mutable std::mutex snapshot_mtx_;
    snapshot_t snapshot_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ {};
    std::thread thread_;  ///< 放最後：它一開始就會用到上面這些
  };
}  // namespace client_cursor
