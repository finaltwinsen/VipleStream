/**
 * @file input.h
 * @brief 瀏覽器送來的二進位輸入（docs/specs/browser_streaming.md §5.3）：解析、驗範圍、記住按住狀態、斷線時放開。
 */
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>

namespace gw {
  struct pad_state_t {
    uint32_t buttons {};
    uint8_t lt {};
    uint8_t rt {};
    int16_t lx {};
    int16_t ly {};
    int16_t rx {};
    int16_t ry {};
    bool operator==(const pad_state_t &) const = default;
  };

  enum class touch_e : uint8_t {
    hover = 0,
    down = 1,
    up = 2,
    move = 3,
    cancel = 4,
    cancel_all = 5
  };

  inline bool is_modifier(uint16_t vk) {
    return (vk >= 0x10 && vk <= 0x12) || (vk >= 0xA0 && vk <= 0xA5) || vk == 0x5B || vk == 0x5C;
  }

  /// 輸入走哪一條送來
  enum class via_e {
    ws,
    rtc
  };

  /// 輸入的去處（正式是 moonlight-common-c，測試是記錄器）
  class input_sink_t {
  public:
    virtual ~input_sink_t() = default;
    virtual void mouse_move(int16_t dx, int16_t dy) = 0;
    virtual void mouse_position(uint16_t x, uint16_t y) = 0;
    virtual void mouse_button(uint8_t button, bool down) = 0;
    virtual void scroll(int16_t dy, int16_t dx) = 0;
    virtual void key(uint16_t vk, bool down, uint8_t mods) = 0;
    virtual void touch(touch_e ev, uint32_t id, float x, float y, float pressure) = 0;
    virtual void pad_arrival(uint8_t slot, uint16_t mask, uint8_t type, bool rumble) = 0;
    virtual void pad_state(uint8_t slot, uint16_t mask, const pad_state_t &state) = 0;
    /// 慢慢送，不等它送完；conn 只用來對應 cancel_text
    virtual void text(int conn, std::string_view utf8) = 0;
    /// 這條連線還沒送的文字不送了
    virtual void cancel_text(int conn) = 0;
  };

  /**
   * @brief 多個連線（車機＋手機遙控器）的輸入合併成一份。
   *
   * 每個連線各自記住按住的東西；同一顆鍵被兩個連線同時按著時，放開其中一個不會真的放開。
   * 手把：每個連線都從 0 編號，這裡重新分配成 host 端的 0～15 號，兩支手把才不會撞在一起。
   */
  class input_hub_t {
  public:
    explicit input_hub_t(input_sink_t &sink);

    /// WebRTC 接通之後這段時間內，WebSocket 上可能還有更早送出、比較晚到的輸入
    static constexpr uint64_t change_ms = 3000;

    /// 長度或範圍不對時回 false（呼叫端計數）
    bool handle(int conn, std::span<const uint8_t> message, via_e via = via_e::ws, uint64_t now = 0);
    void text(int conn, std::string_view utf8);
    /// WebRTC 那條重開或收掉了
    void channel_reset(int conn);

    /// 放開這個連線按住的所有東西；手把歸零但還在
    void release(int conn);
    /// 連線斷了：放開並拔掉它的手把
    void remove(int conn);
    /**
     * @brief 場次開始（true）或結束（false）。
     *
     * 沒有場次時照樣驗訊息，但只記住接了哪些手把：網頁通常只在手把插上時報一次，下一場開始要補報給 host。
     */
    void set_active(bool active);

    struct pad_owner_t {
      int conn;
      uint8_t pad;
    };

    /// host 端手把編號 → 哪個連線的第幾支（震動要送回給對的人）
    std::optional<pad_owner_t> pad_owner(uint8_t slot) const;

  private:
    struct pad_t {
      uint8_t slot {};
      pad_state_t state;
    };

    struct pad_info_t {
      uint8_t type {};
      bool rumble {};
    };

    /// WebRTC 送來的第一筆之後，每個鍵在那條上最後是按下還是放開
    struct change_t {
      struct mark_t {
        bool down {};
        bool seen {};  ///< 那次按下已經給過主機了
      };

      uint64_t since {};
      bool all_up {};  ///< 收過「全部放開」
      bool position {};
      std::map<uint32_t, mark_t> marks;
      std::set<uint8_t> pads;
    };

    enum class held_e : uint32_t {
      key = 1,
      button = 2,
      touch = 3
    };

    enum class verdict_e {
      normal,
      tap,  ///< 放開已經先到了：按下之後馬上放開
      stale
    };

    struct conn_t {
      std::optional<change_t> change;
      std::map<uint8_t, pad_info_t> known_pads;
      std::set<uint16_t> keys;
      std::set<uint8_t> buttons;
      std::set<uint8_t> touches;
      std::map<uint8_t, pad_t> pads;
      uint8_t index {};  ///< 觸控編號的高位元，避免兩個連線的手指編號相同
    };

    conn_t &state_of(int conn);
    static verdict_e judge(conn_t &c, via_e via, uint64_t now, held_e kind, uint16_t id, bool down, bool held);
    pad_t *open_pad(int conn, conn_t &c, uint8_t pad);
    void close_pad(conn_t &c, uint8_t pad);
    bool key_held_elsewhere(int conn, uint16_t vk) const;
    bool button_held_elsewhere(int conn, uint8_t button) const;

    input_sink_t &out;
    bool active {};
    std::map<int, conn_t> conns;
    std::array<std::optional<pad_owner_t>, 16> slots;
    uint16_t mask {};
    uint8_t next_index {};
  };
}  // namespace gw
