/**
 * @file src/platform/linux/wlr_damage_pace.h
 * @brief §WLR-DAMAGE：wlroots（sway 等）擷取「畫面有變化才抓」的純時間邏輯。
 *
 * 合成器端由 wlr-screencopy 的 copy_with_damage 把關：發出請求後先不回，
 * 等輸出有 damage 才複製並送 damage＋ready，所以「等變化」本身就是事件
 * 等待，不需要另外輪詢。真正在合成器之一等待、發請求與交付都在
 * wlgrab.cpp，這一隻只做決策（這張該用哪種複製、上限何時到、保險何時到、
 * 游標開關後要不要改回普通 copy）與統計。
 *
 * 張數格線與統計視窗直接重用 x11_damage_pace::pace_t（note_delivered 的
 * slot 算式與 take_stats_if_due），只借它的時刻不借它的決策：X11 的保險是
 * 固定 100 ms 還要比對畫素，這裡是合成器不回就要用普通 copy 抓一張交付
 * （500 ms，沒有游標時），所以等待狀態機留在 wlgrab.cpp。
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

#include "x11_damage_pace.h"

namespace wlr_damage_pace {
  using clock = std::chrono::steady_clock;

  /// 沒有游標時，合成器最久這麼久沒回就取消等待、改用普通 copy 抓一張保險。
  /// 開 overlay_cursor 時游標移動不一定算 damage（看合成器），間隔縮短為 100 ms。
  constexpr std::chrono::milliseconds k_insurance_no_cursor {500};
  constexpr std::chrono::milliseconds k_insurance_cursor {100};

  /// 等待中的請求不重發，單次等待最多這久就回報一輪「沒有新畫面」，
  /// 讓上層能結束擷取（portal 的 timeout 心跳慣例）。
  constexpr std::chrono::milliseconds k_wait_slice {100};

  /// 下一個請求用哪一種複製送出。
  enum class request_e {
    plain_copy,  ///< 普通 copy：第一張、重新開始、游標開關改變後、保險取樣、低版本合成器
    copy_with_damage,  ///< copy_with_damage：等到輸出有 damage 才由合成器複製並回 ready
  };

  struct stats_t {
    std::uint64_t grabbed = 0;  ///< 交付給編碼器的新畫面張數（含保險那張）
    std::uint64_t idle = 0;  ///< 沒有新畫面的等待輪次（每一輪回報 push(..., false) 前記一次）
    std::uint64_t insurance = 0;  ///< 用普通 copy 交付的保險張數
  };

  /**
   * @brief 一場擷取的決策狀態。只有擷取執行緒呼叫，不需要鎖。
   *
   * 掛法（wlgrab.cpp 的共用迴圈）：
   *  - 還沒有等待中的請求時，先問 cap_due() 到沒到、再問 next_request_kind()；
   *  - 等待中每 100 ms 回來問一次：ready 就交付，insurance_due() 就取消這張、
   *    mark_plain_copy_next() 後以普通 copy 重發並用 note_insurance_delivered() 結帳；
   *  - 每輪開始 note_cursor(*cursor)：回 true 表示開關剛換過，呼叫端要取消
   *    等待中的請求（它是用舊的游標設定發的）。
   * 真的交付呼叫 note_delivered()／note_insurance_delivered()，傳入的是
   * 「開始抓這一張的時刻」不是抓完的時刻（理由同 x11_damage_pace）。
   */
  class pace_t {
  public:
    void reset(bool damage_capable, clock::time_point now) {
      damage_capable_ = damage_capable;
      pace_.reset(damage_capable ? x11_damage_pace::mode_e::active : x11_damage_pace::mode_e::unavailable, now);
      first_plain_copy_pending_ = true;
      cursor_known_ = false;
      cursor_ = false;
      idle_ = 0;
      last_delivered_at_.reset();
    }

    /// 有在用 copy_with_damage 把關（合成器版本 >= 2）
    bool active() const {
      return damage_capable_;
    }

    /// 照舊的每格都抓（合成器版本太舊，沒有 copy_with_damage）
    bool grabbing_every_frame() const {
      return !damage_capable_;
    }

    /// 下一個請求該用哪一種複製。第一張（與重新開始、游標開關、保險）
    /// 用普通 copy 建立基準，之後才用 copy_with_damage 等變化。
    request_e next_request_kind() const {
      return damage_capable_ && !first_plain_copy_pending_ ? request_e::copy_with_damage : request_e::plain_copy;
    }

    /// 下一個請求是不是被迫先用普通 copy（第一張／游標開關／保險取消後）
    bool plain_copy_pending() const {
      return next_request_kind() == request_e::plain_copy;
    }

    /**
     * @brief 記下這一輪的游標開關，回傳是否剛換過。
     * 換過就把下一張改回普通 copy，並由呼叫端取消等待中的請求
     * （那張是用舊的 overlay_cursor 設定發的，留著會畫錯或漏畫游標）。
     * 第一次呼叫只是建立基準，不算換過（第一張本來就是普通 copy）。
     */
    bool note_cursor(bool cursor) {
      const bool changed = cursor_known_ && cursor != cursor_;
      cursor_known_ = true;
      cursor_ = cursor;
      if (changed) {
        first_plain_copy_pending_ = true;
      }
      return changed;
    }

    /// 游標開關以外的理由（保險到期取消等待後）也一樣：下一張先用普通 copy
    void mark_plain_copy_next() {
      first_plain_copy_pending_ = true;
    }

    /**
     * @brief 下一個請求最早可發的時刻：上一張的格線＋現在的 interval。
     * 格線沿用 x11 pace 的 slot（note_delivered 從開始抓的時刻起算、
     * 晚醒不到一格照原格線），所以抓圖慢或晚醒都不會累積誤差。
     * interval 每次呼叫重讀，串流中途改幀率立刻生效；還沒交付過就立刻可發。
     */
    clock::time_point cap_due(clock::time_point now, std::chrono::nanoseconds interval) const {
      const auto slot = pace_.slot();
      if (!slot) {
        return now;
      }
      return *slot + duration_of(interval);
    }

    /// 現在的保險間隔：要畫游標時 100 ms，否則 500 ms
    std::chrono::milliseconds insurance_interval(bool cursor) const {
      return cursor ? k_insurance_cursor : k_insurance_no_cursor;
    }

    /**
     * @brief 等待中的 copy_with_damage 是不是該取消改抓保險了。
     * 從上一張畫面到達（ready）的時刻起算「多久沒有任何畫面」：
     * 等 damage 的請求可能等了好幾百 ms 才回，若從發出時刻起算，
     * 剛到的一張會馬上又觸發一張重複的保險。格線仍從開始抓算（cap_due），
     * 兩件事分開。低版本合成器（沒有 damage 把關）永遠不觸發。
     */
    bool insurance_due(clock::time_point now, bool cursor) const {
      if (!damage_capable_) {
        return false;
      }
      const auto last = last_delivered_at_ ? last_delivered_at_ : pace_.last_any_grab();
      return last && now >= *last + insurance_interval(cursor);
    }

    /**
     * @brief 真的交付一張新畫面（普通 copy 或等到 damage 的那張）。
     * @param at 開始抓這一張的時刻（格線用），不是完成時刻
     * @param delivered_at 畫面到達的時刻（保險起算用）；省略時用 at
     */
    void note_delivered(clock::time_point at, std::chrono::nanoseconds interval = {}, std::optional<clock::time_point> delivered_at = std::nullopt) {
      pace_.note_delivered(at, interval);
      last_delivered_at_ = delivered_at.value_or(at);
      first_plain_copy_pending_ = false;
    }

    /// 保險那張已經用普通 copy 交付：保險張數＋交付張數一起記，下一張可再等 damage
    void note_insurance_delivered(clock::time_point at, std::chrono::nanoseconds interval = {}, std::optional<clock::time_point> delivered_at = std::nullopt) {
      pace_.note_insurance_grab(at);
      pace_.note_delivered(at, interval);
      last_delivered_at_ = delivered_at.value_or(at);
      first_plain_copy_pending_ = false;
    }

    /// 這一輪沒有新畫面（呼叫端接著回報 push(..., false)）
    void note_idle() {
      ++idle_;
    }

    stats_t stats() const {
      const auto &s = pace_.stats();
      return {s.grabbed, idle_, s.insurance};
    }

    /// 距上一個統計視窗滿 10 秒就取走這一窗的統計並歸零；不滿回 false（視窗長度同 X11）
    bool take_stats_if_due(clock::time_point now, stats_t &out) {
      x11_damage_pace::stats_t x11_stats;
      if (!pace_.take_stats_if_due(now, x11_stats)) {
        return false;
      }
      out = {x11_stats.grabbed, idle_, x11_stats.insurance};
      idle_ = 0;
      return true;
    }

  private:
    static clock::duration duration_of(std::chrono::nanoseconds interval) {
      return interval.count() > 0 ? clock::duration {interval} : clock::duration::zero();
    }

    x11_damage_pace::pace_t pace_;  ///< 只借格線 slot 與統計視窗，不借它的等待決策
    bool damage_capable_ = false;
    bool first_plain_copy_pending_ = true;
    bool cursor_known_ = false;
    bool cursor_ = false;
    std::uint64_t idle_ = 0;
    std::optional<clock::time_point> last_delivered_at_;  ///< 上一張畫面到達時刻（保險起算，與格線的開始時刻分開記）
  };
}  // namespace wlr_damage_pace
