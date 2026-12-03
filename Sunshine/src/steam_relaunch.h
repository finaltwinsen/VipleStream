/**
 * @file src/steam_relaunch.h
 * @brief §STEAM-RELAUNCH（2026-12-04）：剛結束一款 Steam 遊戲、馬上又啟動同一款時，分辨「上一次的還沒關完」。
 *
 * 紀錄本身是純邏輯：只用標準函式庫、時間由呼叫端傳入，可以脫離整個 server 單獨編譯測試
 * （tests/unit/test_steam_relaunch.cpp）。
 *
 * 背景：結束 App（/cancel）先請遊戲正常關閉，最多等 10 秒才強制結束，而且是在背景做——client 這時就能再送 /launch。
 * host 的 log 裡「15 秒內重開同一款」有 32 次：
 *   - 舊的還活著就啟動的 4 次有 3 次壞掉。Steam 只肯等舊的一下子（1.4 秒後關掉的那次等到了，3.5、4.3、5.4 秒的都沒有），
 *     等不到就放棄，舊的結束之後也不會補開；看門狗又把舊的那一個當成這一場的遊戲，它一結束就把新場次收掉
 *     （client 收到 0x80030023）。
 *   - 舊的行程一消失就啟動的 13 次都正常，最短只隔 0.3 秒。所以啟動要等的是行程，不是 Steam 的旗標。
 *   - Steam 的「執行中」旗標在行程消失之後還會停 2～3 秒才清。這段時間看到的「執行中」可能還是上一次。
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace proc {
  /// 「正在關閉」的 Steam 遊戲。登記與查詢在不同執行緒，自己帶鎖
  class steam_closing_t {
  public:
    using clock = std::chrono::steady_clock;

    /// 一次關閉最多算這麼久（正常是 10 秒多一點）。關閉流程自己卡住時，不能讓之後的啟動一直等下去
    static constexpr std::chrono::seconds k_close_max {20};
    /// 行程消失之後，Steam 的旗標還可能停在「執行中」多久（實測 2～3 秒，留一點餘裕）
    static constexpr std::chrono::seconds k_flag_lag {5};

    /// 開始關 app_id。回傳的號碼在關完之後交給 finish()
    uint64_t begin(uint32_t app_id, clock::time_point now) {
      std::lock_guard<std::mutex> lk(_mutex);
      _items.erase(std::remove_if(_items.begin(), _items.end(), [now](const item_t &i) {
                     return now >= i.flag_until;
                   }),
                   _items.end());
      _items.push_back({++_last_ticket, app_id, now + k_close_max, now + k_close_max + k_flag_lag});
      return _last_ticket;
    }

    /// 遊戲的行程都不在了
    void finish(uint64_t ticket, clock::time_point now) {
      std::lock_guard<std::mutex> lk(_mutex);
      for (auto &i : _items) {
        if (i.ticket == ticket && now < i.closing_until) {
          i.closing_until = now;
          i.flag_until = now + k_flag_lag;
        }
      }
    }

    /// 舊的還沒關完：這時請 Steam 啟動同一款會被略過
    bool closing(uint32_t app_id, clock::time_point now) const {
      return any(app_id, [now](const item_t &i) {
        return now < i.closing_until;
      });
    }

    /// 還沒關完、或剛關完：Steam 說的「執行中」可能是上一次
    bool flag_may_be_old(uint32_t app_id, clock::time_point now) const {
      return any(app_id, [now](const item_t &i) {
        return now < i.flag_until;
      });
    }

  private:
    struct item_t {
      uint64_t ticket;
      uint32_t app_id;
      clock::time_point closing_until;
      clock::time_point flag_until;
    };

    template<class F>
    bool any(uint32_t app_id, F &&match) const {
      std::lock_guard<std::mutex> lk(_mutex);
      // 0＝沒有（或認不出）app id：兩款認不出的遊戲不可以互相等
      return app_id != 0 && std::any_of(_items.begin(), _items.end(), [&](const item_t &i) {
               return i.app_id == app_id && match(i);
             });
    }

    mutable std::mutex _mutex;
    std::vector<item_t> _items;
    uint64_t _last_ticket = 0;
  };

  /**
   * @brief 這款 Steam 遊戲上一次的執行還沒收尾：行程還在關，或剛關完、Steam 還以為它在跑。
   *        VR 編排器在判斷「有沒有遊戲留著給斷線後接回」之前要先等它過去。
   * @param steam_app_id 空字串或不是數字時回 false；Windows 以外永遠回 false（那裡不會替使用者關 Steam 遊戲）。
   */
  bool steam_game_closing(const std::string &steam_app_id);
}  // namespace proc
