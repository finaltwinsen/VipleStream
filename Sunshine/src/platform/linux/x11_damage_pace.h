/**
 * @file src/platform/linux/x11_damage_pace.h
 * @brief §X11-DAMAGE：X11 擷取「畫面有沒有變」的決策邏輯，只用標準函式庫。
 *
 * 原本 x11grab 照串流幀率每一格都抓一張，桌面靜止時也一直抓、一直編。
 * 改成根視窗沒有 XDamage 事件（也沒有游標變化）就略過這一格；事件漏了
 * （全螢幕遊戲直接翻頁、沒有合成器、驅動不報）大部分畫面不會停住，
 * 因為最久 100 ms 還是要抓一張保險取樣：內容跟上一張不同就代表這台
 * 在漏報，整場改回每格都抓，不再賭事件準不準。
 *
 * 延遲不可比固定節拍差：事件一到就醒，上一張交付已久（超過一格）就
 * 立刻抓，不多等一格；上一張才剛交付就先記著，到了下一格的時刻再抓，
 * 所以張數上限仍是串流幀率（事件再密也不會超過）。串流中途改幀率時
 * interval 每次呼叫都重讀，下一格的時刻跟著現在的間隔算。
 *
 * 這一隻只做決策（什麼時候抓、什麼時候改回每格抓、統計怎麼算）與
 * 取樣比對，真正的 XDamage 輪詢、XGetImage 與 push 都在 x11grab.cpp。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace x11_damage_pace {
  using clock = std::chrono::steady_clock;

  /// 沒收到事件時最久隔這麼久要抓一張保險取樣（漏事件時畫面最多停這麼久）
  constexpr std::chrono::milliseconds k_insurance {100};

  /// 統計行（grabbed／skipped／insurance／insurance_diff）的視窗長度
  constexpr std::chrono::seconds k_stats_window {10};

  enum class mode_e {
    unavailable,  ///< 沒有 XDamage（函式庫／擴充／連線）：完全照舊，每格都抓
    active,  ///< 用 XDamage 把關：沒事件就略過，保險取樣發現漏報就退回
    fallback_all,  ///< 這一場已確認會漏事件：每格都抓（同 unavailable 的行為）
  };

  enum class action_e {
    grab,  ///< 現在就抓一張並交付（事件／游標觸發、或第一張、或照舊模式到格了）
    insurance,  ///< 現在就抓一張保險取樣，由呼叫端比對內容後再決定交付或略過
    skip,  ///< 這一格到了但沒變化：略過，不抓（呼叫端要把格線往後推一格）
    wait,  ///< 還沒到格線／保險時刻／幀率上限：等到 wake_at 再問一次
  };

  struct decision_t {
    action_e action = action_e::wait;
    clock::time_point wake_at {};  ///< action＝wait 時的醒來時刻
    bool pending = false;  ///< 已看到變化但還沒到幀率上限（只在目前這段期間有效）
  };

  struct stats_t {
    std::uint64_t grabbed = 0;  ///< 交付給編碼器的新畫面張數
    std::uint64_t skipped = 0;  ///< 略過的格數（到了格線但沒變化、沒抓）
    std::uint64_t insurance = 0;  ///< 保險取樣的抓取張數
    std::uint64_t insurance_diff = 0;  ///< 保險取樣中內容有變的張數（這一場改回每格抓）
  };

  /**
   * @brief 一場擷取的決策狀態。只有擷取執行緒呼叫，不需要鎖。
   *
   * 呼叫端（x11grab.cpp）的每一段等待都照這樣問：
   * decide() 回 wait 就等到 wake_at（或事件先到）再問；回 grab／insurance
   * 就真的去抓；回 skip 就把格線推一格再問一次。抓完交付呼叫 note_delivered()，
   * 保險取樣抓完先 note_insurance_grab()，比對不同再 note_insurance_diff()。
   */
  class pace_t {
  public:
    void reset(mode_e mode, clock::time_point now) {
      mode_ = mode;
      pending_ = false;
      slot_.reset();
      last_any_grab_.reset();
      stats_ = {};
      stats_at_ = now;
    }

    mode_e mode() const {
      return mode_;
    }

    bool active() const {
      return mode_ == mode_e::active;
    }

    /// 照舊的每格都抓（沒有 XDamage，或已確認會漏事件）
    bool grabbing_every_frame() const {
      return mode_ != mode_e::active;
    }

    bool damage_pending() const {
      return pending_;
    }

    const stats_t &stats() const {
      return stats_;
    }

    /// 上一張交付在張數格線上的時刻；還沒交付過回 nullopt。
    /// wlr_damage_pace 共用同一份「晚醒不到一格照原格線」算式（note_delivered 的 slot），
    /// 讀這裡就好，不需要再複製一份格線邏輯。
    std::optional<clock::time_point> slot() const {
      return slot_;
    }

    /// 上一次實際抓圖（交付或保險）的開始時刻；還沒抓過回 nullopt。
    /// wlr_damage_pace 的保險到期判斷共用這個時刻，同樣不複製一份。
    std::optional<clock::time_point> last_any_grab() const {
      return last_any_grab_;
    }

    decision_t decide(clock::time_point now, std::chrono::nanoseconds interval, clock::time_point tick_at, bool damage_seen, bool cursor_changed) {
      if (damage_seen || cursor_changed) {
        pending_ = true;
      }

      if (!active()) {
        // 完全照現在的做法：等到格線就抓，不理事件（也沒有事件可理）。
        if (now >= tick_at) {
          return {action_e::grab, now, pending_};
        }
        return {action_e::wait, tick_at, pending_};
      }

      if (!last_any_grab_) {
        // 這一場第一張：照舊在第一格就抓，建立基準（取樣與游標指紋）。
        if (now >= tick_at) {
          return {action_e::grab, now, pending_};
        }
        return {action_e::wait, tick_at, pending_};
      }

      const auto cap_due = slot_ ? *slot_ + duration_of(interval) : now;
      if (pending_ && now >= cap_due) {
        return {action_e::grab, now, true};
      }

      const auto insurance_due = *last_any_grab_ + k_insurance;
      if (!pending_ && now >= insurance_due) {
        return {action_e::insurance, now, false};
      }

      if (now >= tick_at) {
        if (pending_) {
          // 格線到了但幀率上限還沒到：等到上限再抓，不多等一格、也不超過幀率。
          return {action_e::wait, cap_due, true};
        }
        ++stats_.skipped;
        return {action_e::skip, tick_at, false};
      }

      auto wake = tick_at;
      if (pending_) {
        // 已有變化在等上限：保險不會觸發（內容變化由這一張交付），不用被它叫醒。
        wake = std::min(wake, cap_due);
      } else {
        wake = std::min(wake, insurance_due);
      }
      if (wake <= now) {
        wake = now;
      }
      return {action_e::wait, wake, pending_};
    }

    /**
     * @brief 真的交付一張新畫面（事件／游標觸發、照舊模式、或保險取樣發現變化時）。
     * @param at 開始抓的時刻，不是抓完的時刻：從抓完起算的話，抓一張要 5 ms 時每格就多 5 ms，60 張只剩 46 張
     * @param interval 現在的張數間隔。晚醒不到一格時下一格照原本的格線算，誤差才不會越積越慢
     */
    void note_delivered(clock::time_point at, std::chrono::nanoseconds interval = {}) {
      ++stats_.grabbed;
      const auto step = duration_of(interval);
      const auto due = slot_ ? *slot_ + step : at;
      slot_ = at > due && at - due < step ? due : at;
      last_any_grab_ = at;
      pending_ = false;
    }

    /// 保險取樣已經抓了一張（不論內容同不同；上次抓取時刻跟著更新，下一張保險才不會連著來）
    void note_insurance_grab(clock::time_point at) {
      ++stats_.insurance;
      last_any_grab_ = at;
    }

    /**
     * @brief 保險取樣的內容跟上一張不同＝這台在漏事件。
     * @return 是否是這一場第一次改回每格都抓（呼叫端據此印一行 log、關掉事件模式）
     */
    bool note_insurance_diff(clock::time_point at, std::chrono::nanoseconds interval = {}) {
      ++stats_.insurance_diff;
      note_delivered(at, interval);
      if (mode_ == mode_e::active) {
        mode_ = mode_e::fallback_all;
        return true;
      }
      return false;
    }

    /// 抓的途中又有變化：手上這張可能只有一半，照張數上限再抓一次
    void mark_pending() {
      pending_ = true;
    }

    /// X 連線出錯等情況：這一場改回每格都抓。回 true＝第一次改回（印 log 用）。
    bool force_fallback() {
      if (mode_ == mode_e::active) {
        mode_ = mode_e::fallback_all;
        pending_ = false;
        return true;
      }
      return false;
    }

    /// 距離上一個統計視窗滿 10 秒就取走這一窗的統計並歸零；不滿回 false。
    bool take_stats_if_due(clock::time_point now, stats_t &out) {
      if (now < stats_at_ || now - stats_at_ < k_stats_window) {
        return false;
      }
      out = stats_;
      stats_ = {};
      stats_at_ = now;
      return true;
    }

  private:
    /// interval 小於等於 0（設定尚未給或改到壞值）當成 0：上限立刻到，不會卡死等待。
    static clock::duration duration_of(std::chrono::nanoseconds interval) {
      return interval.count() > 0 ? clock::duration {interval} : clock::duration::zero();
    }

    mode_e mode_ = mode_e::unavailable;
    bool pending_ = false;
    std::optional<clock::time_point> slot_;  ///< 上一張在張數格線上的時刻
    std::optional<clock::time_point> last_any_grab_;
    stats_t stats_ {};
    clock::time_point stats_at_ {};
  };

  /**
   * @brief 保險取樣的取樣格。
   *
   * 取樣法：固定格線取樣，間距約 16 像素（欄列數上限分別是 160／90，大螢幕間距
   * 會放寬到 w/160、h/90），phase 0 與 phase 1 相差半格，兩張基準交替用。
   * 每個取樣點存整顆像素的前四個位元組（pixel_pitch 不足 4 時其餘補 0）。
   *
   * 誤判（漏掉變化）的機率：變化是一塊 w×h 的矩形時，一個 phase 命中任一取樣點的
   * 機率約 (w/間距x)·(h/間距y)（w、h 都小於間距時，位置均勻假設）；w、h 都不小於
   * 間距時一定命中（連續間距長的整數區間一定含一個格線點）。兩 phase 合起來大約
   * 是兩倍間密度，但 phase 循環重複同一批點，所以固定格線的盲點不會隨時間消失：
   * 完全落在點與點之間的小變化（幾像素的插入符）可能兩 phase 都漏掉。任務列的那
   * 三種漏事件（直接翻頁、無合成器、驅動不報）改的是大面積內容，命中率近乎 1。
   */
  struct sample_t {
    int width = 0;
    int height = 0;
    int cols = 0;
    int rows = 0;
    int phase = 0;
    std::vector<std::uint32_t> px;

    bool valid() const {
      return width > 0 && height > 0 && cols > 0 && rows > 0 && !px.empty();
    }
  };

  inline sample_t make_sample(const std::uint8_t *data, int width, int height, int row_pitch, int pixel_pitch, int phase) {
    sample_t s;
    if (data == nullptr || width <= 0 || height <= 0 || row_pitch <= 0 || pixel_pitch <= 0 || pixel_pitch > 8) {
      return s;
    }
    constexpr int k_step = 16;
    const int cols = std::clamp((width + k_step - 1) / k_step, 1, 160);
    const int rows = std::clamp((height + k_step - 1) / k_step, 1, 90);
    const int step_x = std::max(1, (width + cols - 1) / cols);
    const int step_y = std::max(1, (height + rows - 1) / rows);
    const int off_x = (phase & 1) ? step_x / 2 : 0;
    const int off_y = (phase & 1) ? step_y / 2 : 0;

    s.width = width;
    s.height = height;
    s.cols = cols;
    s.rows = rows;
    s.phase = phase & 1;
    s.px.reserve(static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows));
    const int bytes = std::min(pixel_pitch, 4);
    for (int r = 0; r < rows; ++r) {
      const int y = std::min(off_y + r * step_y, height - 1);
      const auto *row = data + static_cast<std::size_t>(y) * static_cast<std::size_t>(row_pitch);
      for (int c = 0; c < cols; ++c) {
        const int x = std::min(off_x + c * step_x, width - 1);
        const auto *p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(pixel_pitch);
        std::uint32_t v = 0;
        for (int b = 0; b < bytes; ++b) {
          v |= static_cast<std::uint32_t>(p[b]) << (8 * b);
        }
        s.px.push_back(v);
      }
    }
    return s;
  }

  /// 兩張同 phase 的取樣有沒有不同。尺寸對不上（解析度換了）當成不同，交給呼叫端 reinit。
  inline bool samples_differ(const sample_t &a, const sample_t &b) {
    if (a.phase != b.phase || a.width != b.width || a.height != b.height || a.px.size() != b.px.size()) {
      return true;
    }
    return a.px != b.px;
  }
}  // namespace x11_damage_pace
