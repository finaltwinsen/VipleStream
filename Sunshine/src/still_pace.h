/**
 * @file src/still_pace.h
 * @brief §ENC-STILL（2026-12-23）：畫面不動時重複幀的間隔，以及等影像的途中什麼時候先回去處理別的要求（header-only，純邏輯）。
 * @details 兩件事都發生在編碼執行緒等影像的那一段：
 *          1. 沒有新影像時會一直重編上一張。畫質補完之後再送就是白費：瀏覽器場次實測，桌面不動時 H.264 仍有 4.1 Mbps、
 *             AV1 6.7 Mbps，頁面每一張都要解碼、上傳、重畫。所以連續 1 秒沒有新影像就把間隔放長，新影像一到立刻恢復。
 *          2. 間隔一長，等待期間才來的關鍵幀、換碼率要求就跟著等。事件驅動的擷取（Linux 的 portal／KWin 虛擬螢幕）本來就是
 *             1 秒一張，平均多等 500 ms。所以間隔長的時候分段等，每段之間看一次有沒有別的事。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

namespace still_pace {
  using namespace std::chrono_literals;
  using clock = std::chrono::steady_clock;

  /// 這麼久沒有新影像才放慢：這段時間的重複幀會把畫質補完
  constexpr auto k_quiet = 1000ms;
  /// 間隔超過這個才分段等。VR 沒有新影像時是 100 ms 一次，不受影響
  constexpr auto k_long_wait = 100ms;
  /// 事件驅動的擷取（重複幀 1 秒一張）：最後一張新影像或關鍵幀之後的 k_quiet 內改用這個間隔，把畫質補完。
  /// 不補的話，剛停下來的畫面或靜止時重送的關鍵幀會糊好幾秒（實測 QP 42 停了 4.5 秒）。24 fps 以上的內容碰不到它
  constexpr auto k_refine = 50ms;
  /// 分段等的時候每隔這麼久看一次。比 60 fps 的迴圈還疏，不是忙等
  constexpr auto k_look_every = 20ms;
  /// log 最多隔這麼久才再印一組：打字、偶爾動一下滑鼠時幾秒就進出一次
  constexpr auto k_log_every = 30s;

  constexpr bool is_long(clock::duration period) {
    return period > k_long_wait;
  }

  /// 這一段等到什麼時候
  constexpr clock::time_point wake_at(clock::time_point now, clock::time_point deadline, clock::duration period) {
    return is_long(period) ? std::min<clock::time_point>(deadline, now + k_look_every) : deadline;
  }

  /**
   * @brief 等到新影像、到期、或（間隔長的時候）有別的事要先做。
   * @param images safe::event_t／safe::queue_t：要有 peek()、running()、pop_until()
   * @param arm 用高精度計時器在那個時刻叫醒 images（見 video.cpp 的 pop_waker_t）
   * @param urgent 有沒有別的事要先做。只能看，不可以取走
   * @param interrupted 是因為 urgent 才回來的：沒有影像，也不算等到逾時
   */
  template<class Images, class Arm, class Urgent>
  auto pop(Images &images, clock::time_point deadline, clock::duration period, Arm &&arm, Urgent &&urgent, bool &interrupted) {
    interrupted = false;
    for (;;) {
      const auto until = wake_at(clock::now(), deadline, period);
      // §REVIEW-1127 video #11：影像已經在了就不必 arm（pop_until 立刻返回，arm 只會讓計時器到時多叫醒一次）。
      // 只有呼叫的這個執行緒會取走影像，peek 看到的不會消失；看到空、之後才到的照舊 arm
      if (!images.peek()) {
        arm(until);
      }
      auto image = images.pop_until(until);
      if (image || until >= deadline || !images.running()) {
        return image;
      }
      if (urgent()) {
        interrupted = true;
        return image;
      }
    }
  }

  /// 一個編碼器的重複幀節拍
  class pace_t {
  public:
    /// still_fps＝畫面不動時每秒送幾張；0＝不放慢
    /// refine＝間隔本來就很長的擷取，靜止後先補清楚（2D 桌面才開）
    pace_t(int still_fps, clock::time_point now, bool refine = false):
        refining {refine},
        slow_period {still_fps > 0 ? clock::duration {1000ms} / still_fps : clock::duration::zero()},
        active_at {now} {
    }

    /// 這次最多等多久。normal＝原本的間隔；本來就更長的（事件驅動的擷取）不動
    clock::duration period(clock::duration normal, clock::time_point now) {
      if (!slow && slow_period > normal && now - active_at >= k_quiet) {
        slow = true;
        slow_at = now;
        dups = 0;
      }
      if (refining && is_long(normal) && now - active_at < k_quiet) {
        return k_refine;
      }
      return slow ? std::max(slow_period, normal) : normal;
    }

    /// 有新影像，或送了關鍵幀（剛出來時比較糊，要靠後面幾張補）。回傳是不是因此離開放慢的狀態
    bool on_activity(clock::time_point now) {
      active_at = now;
      return std::exchange(slow, false);
    }

    void on_duplicate() {
      dups += slow;
    }

    bool is_slow() const {
      return slow;
    }

    /// 這一次（或剛結束的那一次）從什麼時候開始放慢、送了幾張重複幀
    clock::time_point since() const {
      return slow_at;
    }

    std::uint32_t duplicates() const {
      return dups;
    }

  private:
    bool refining;
    clock::duration slow_period;
    clock::time_point active_at;
    clock::time_point slow_at {};
    bool slow = false;
    std::uint32_t dups = 0;
  };

  /// 進出一次印兩行（on、off），k_log_every 內只印第一組，其餘計數
  class log_gate_t {
  public:
    /// 進入時問要不要印；要印時 skipped＝上一組之後沒印的次數
    bool on(clock::time_point now) {
      printing = !last || now - *last >= k_log_every;
      if (printing) {
        last = now;
        skipped = std::exchange(waiting, 0);
      } else {
        ++waiting;
      }
      return printing;
    }

    /// 離開時問：只有進入時印過的那一次才印
    bool off() {
      return std::exchange(printing, false);
    }

    std::uint32_t skipped = 0;

  private:
    std::optional<clock::time_point> last;
    std::uint32_t waiting = 0;
    bool printing = false;
  };
}  // namespace still_pace
