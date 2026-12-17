/**
 * @file src/held_inputs.h
 * @brief §INPUT-RECONNECT-RELEASE（SV-R078）：一個場次目前按著哪些東西，控制連線重連時哪些要放開。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log、沒有鎖。單元測試直接 include
 * （tests/unit/test_held_inputs.cpp）。input.cpp 每場一份，只在輸入執行緒（task_pool）存取。
 *
 * 重現順序：
 *   1. client 按住 W，host 收到、注入按下；
 *   2. 控制連線斷掉（拔線、換網路、路徑被黑洞）。client 的 ENet 要好幾秒才發現，這段時間送的可靠封包排在舊連線裡；
 *   3. 使用者放開 W：「放開」排進舊連線，client 重建連線時連同舊連線一起丟掉（ControlStream.c 的 enet_reconnect_wait）；
 *   4. 重連成功，場次接著跑。host 從頭到尾沒收到放開 → W 一直按著（還會自動重複），要再按一次 W 才會放開。
 * 滑鼠鍵、手把狀態、觸控也一樣。只有 host 知道自己注入過什麼，所以在接手重連時由 host 放開。
 *
 * 只放開「最後一次從控制連線來的」：控制連線斷掉、但 QUIC 還活著時，client 的輸入改走 QUIC 一路沒有停。那段時間按下、
 * 現在還按著的鍵是真的按著，放開它等於在本來無縫的切換中打斷使用者。
 * 留下來的從這次重連起改記成控制連線的：之後的「放開」走接回來的這條連線，它再斷就一樣會丟。不改記的話，
 * 網路反覆斷續時（QUIC 期間按下 → 重連 → 又斷、放開丟了 → 再重連）那個鍵永遠放不開。
 *
 * 只管這一場自己按的：鍵盤與滑鼠的按下狀態是所有場次共用的，別台 client 正按著的不能動。
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace held_inputs {

  /// 一則輸入從哪條路進來
  enum class path_e : std::uint8_t {
    control,  ///< ENet 控制連線
    fallback  ///< 控制連線不通時的備援（QUIC 的輸入 flow）
  };

  /// 虛擬手把的槽位上限（client 的 activeGamepadMask 是 16 位元）
  constexpr std::size_t k_max_pads = 16;

  /// take_lost() 的結果：呼叫端要放開的東西
  struct lost_t {
    std::vector<std::uint32_t> keys;  ///< 後按的在前（Ctrl＋C 先放 C 再放 Ctrl）
    std::vector<int> buttons;  ///< 滑鼠鍵，順序同上
    std::vector<int> pads;  ///< 狀態要歸零的手把槽位
    std::vector<int> pad_touches;  ///< 觸控板上的手指要抬起來的手把槽位
    bool contacts = false;  ///< 觸控與筆
    bool raw_pad = false;  ///< 直通的實體手把（§SC-HID）：host 會重放的最後一筆報告要作廢

    [[nodiscard]] bool empty() const {
      return keys.empty() && buttons.empty() && pads.empty() && pad_touches.empty() && !contacts && !raw_pad;
    }
  };

  class tracker_t {
  public:
    /// 按鍵真的按下（注入了）或放開
    void key(std::uint32_t id, bool down, path_e via) {
      set_(keys_, id, down, via);
    }

    /// 已經按著的鍵又收到一次按下（client 的自動重複，或上一次的放開掉了、使用者又按一次）：
    /// 只更新來源，不是這一場按的就不認領
    void key_again(std::uint32_t id, path_e via) {
      refresh_(keys_, id, via);
    }

    void button(int id, bool down, path_e via) {
      set_(buttons_, (std::uint32_t) id, down, via);
    }

    void button_again(int id, path_e via) {
      refresh_(buttons_, (std::uint32_t) id, via);
    }

    /// 手把送來一份完整狀態。active＝有任何按鍵、扳機或搖桿不在原位
    void pad(int slot, bool active, path_e via) {
      if (auto *p = pad_(slot)) {
        p->active = active;
        p->state_via = via;
      }
    }

    /// 手把觸控板收到任何一個事件（不逐指記：抬起全部手指可以重複做）
    void pad_touch(int slot, path_e via) {
      if (auto *p = pad_(slot)) {
        p->touched = true;
        p->touch_via = via;
      }
    }

    /// 手把拔掉或重新配置：之前的狀態作廢
    void pad_gone(int slot) {
      if (auto *p = pad_(slot)) {
        *p = {};
      }
    }

    /// 觸控或筆收到任何一個事件（同上，不逐點記）
    void contact(path_e via) {
      contacts_ = true;
      contacts_via_ = via;
    }

    /// 直通的實體手把送來一筆報告
    void raw_pad(path_e via) {
      raw_pad_ = true;
      raw_pad_via_ = via;
    }

    /// 這一場現在按著的鍵（重算 Ctrl／Alt／Shift 用）
    template<class F>
    void for_each_key(F &&f) const {
      for (const auto &h : keys_) {
        f(h.id);
      }
    }

    /**
     * @brief 控制連線重連：取走最後一次是從（舊的）控制連線來的那些，其餘留著、改記成控制連線的。
     * 取走之後就不算按著，同一個東西不會被放開兩次。
     */
    [[nodiscard]] lost_t take_lost() {
      lost_t out;
      take_(keys_, out.keys);
      take_(buttons_, out.buttons);
      for (std::size_t i = 0; i < pads_.size(); ++i) {
        auto &p = pads_[i];
        if (p.active && p.state_via == path_e::control) {
          out.pads.push_back((int) i);
          p.active = false;
        }
        if (p.touched && p.touch_via == path_e::control) {
          out.pad_touches.push_back((int) i);
          p.touched = false;
        }
      }
      if (contacts_ && contacts_via_ == path_e::control) {
        out.contacts = true;
        contacts_ = false;
      }
      if (raw_pad_ && raw_pad_via_ == path_e::control) {
        out.raw_pad = true;
        raw_pad_ = false;
      }
      adopt_by_control_();
      return out;
    }

  private:
    struct held_t {
      std::uint32_t id;
      path_e via;
    };

    struct pad_t {
      bool active = false;
      bool touched = false;
      path_e state_via = path_e::control;
      path_e touch_via = path_e::control;
    };

    using list_t = std::vector<held_t>;  ///< 按下的順序；同時按著的頂多十來個，線性找就好

    static list_t::iterator find_(list_t &l, std::uint32_t id) {
      return std::find_if(l.begin(), l.end(), [id](const held_t &h) {
        return h.id == id;
      });
    }

    static void set_(list_t &l, std::uint32_t id, bool down, path_e via) {
      const auto it = find_(l, id);
      if (!down) {
        if (it != l.end()) {
          l.erase(it);
        }
      } else if (it != l.end()) {
        it->via = via;
      } else {
        l.push_back({id, via});
      }
    }

    static void refresh_(list_t &l, std::uint32_t id, path_e via) {
      const auto it = find_(l, id);
      if (it != l.end()) {
        it->via = via;
      }
    }

    template<class Id>
    static void take_(list_t &l, std::vector<Id> &out) {
      for (auto it = l.rbegin(); it != l.rend(); ++it) {
        if (it->via == path_e::control) {
          out.push_back((Id) it->id);
        }
      }
      l.erase(std::remove_if(l.begin(), l.end(), [](const held_t &h) {
                return h.via == path_e::control;
              }),
              l.end());
    }

    /// 留下來的全部改記成控制連線的（沒按著的改了也沒差：下次按下會重寫來源）
    void adopt_by_control_() {
      for (auto &h : keys_) {
        h.via = path_e::control;
      }
      for (auto &h : buttons_) {
        h.via = path_e::control;
      }
      for (auto &p : pads_) {
        p.state_via = path_e::control;
        p.touch_via = path_e::control;
      }
      contacts_via_ = path_e::control;
      raw_pad_via_ = path_e::control;
    }

    pad_t *pad_(int slot) {
      return slot >= 0 && (std::size_t) slot < pads_.size() ? &pads_[(std::size_t) slot] : nullptr;
    }

    list_t keys_;
    list_t buttons_;
    std::array<pad_t, k_max_pads> pads_ {};
    bool contacts_ = false;
    path_e contacts_via_ = path_e::control;
    bool raw_pad_ = false;
    path_e raw_pad_via_ = path_e::control;
  };

}  // namespace held_inputs
