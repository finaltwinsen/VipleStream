/**
 * @file input.cpp
 */
#include "input.h"

#include <algorithm>

namespace gw {
  namespace {
    constexpr uint32_t known_buttons = 0x3FF7FF;  // Limelight.h 的 A_FLAG～MISC_FLAG

    class reader_t {
    public:
      explicit reader_t(std::span<const uint8_t> d):
          data {d} {
      }

      uint8_t u8() {
        return data[pos++];
      }

      uint16_t u16() {
        const uint16_t v = static_cast<uint16_t>(data[pos] | data[pos + 1] << 8);
        pos += 2;
        return v;
      }

      int16_t i16() {
        return static_cast<int16_t>(u16());
      }

      uint32_t u32() {
        const uint32_t lo = u16();
        return lo | static_cast<uint32_t>(u16()) << 16;
      }

    private:
      std::span<const uint8_t> data;
      size_t pos {};
    };

    /// 每種訊息（含 type）的固定長度；0＝不認得
    size_t expected_size(uint8_t type) {
      switch (type) {
        case 0x10:
        case 0x11:
        case 0x13:
          return 5;
        case 0x12:
          return 3;
        case 0x14:
        case 0x17:
          return 5;
        case 0x15:
          return 8;
        case 0x16:
          return 17;
        case 0x18:
          return 1;
        default:
          return 0;
      }
    }

    bool is_modifier(uint16_t vk) {
      return (vk >= 0x10 && vk <= 0x12) || (vk >= 0xA0 && vk <= 0xA5) || vk == 0x5B || vk == 0x5C;
    }
  }  // namespace

  input_hub_t::input_hub_t(input_sink_t &sink):
      out {sink} {
  }

  input_hub_t::conn_t &input_hub_t::state_of(int conn) {
    const auto [it, added] = conns.try_emplace(conn);
    if (added) {
      it->second.index = next_index++;
    }
    return it->second;
  }

  bool input_hub_t::key_held_elsewhere(int conn, uint16_t vk) const {
    return std::any_of(conns.begin(), conns.end(), [&](const auto &c) {
      return c.first != conn && c.second.keys.contains(vk);
    });
  }

  bool input_hub_t::button_held_elsewhere(int conn, uint8_t button) const {
    return std::any_of(conns.begin(), conns.end(), [&](const auto &c) {
      return c.first != conn && c.second.buttons.contains(button);
    });
  }

  input_hub_t::pad_t *input_hub_t::open_pad(int conn, conn_t &c, uint8_t pad) {
    if (const auto it = c.pads.find(pad); it != c.pads.end()) {
      return &it->second;
    }
    const auto free_slot = std::find_if(slots.begin(), slots.end(), [](const auto &s) {
      return !s;
    });
    if (free_slot == slots.end()) {
      return nullptr;
    }
    *free_slot = pad_owner_t {conn, pad};
    const auto slot = static_cast<uint8_t>(free_slot - slots.begin());
    mask |= static_cast<uint16_t>(1u << slot);
    const auto info = c.known_pads[pad];  // 沒報過接上就直接送狀態的，當成不明型號
    out.pad_arrival(slot, mask, info.type, info.rumble);
    return &c.pads.emplace(pad, pad_t {slot, {}}).first->second;
  }

  void input_hub_t::close_pad(conn_t &c, uint8_t pad) {
    const auto it = c.pads.find(pad);
    if (it == c.pads.end()) {
      return;
    }
    const uint8_t slot = it->second.slot;
    mask &= static_cast<uint16_t>(~(1u << slot));
    slots[slot].reset();
    c.pads.erase(it);
    out.pad_state(slot, mask, {});  // 遮罩少了這一位＝拔掉
  }

  bool input_hub_t::handle(int conn, std::span<const uint8_t> m) {
    if (m.empty() || m.size() != expected_size(m[0])) {
      return false;
    }
    reader_t r {m};
    const uint8_t type = r.u8();
    auto &c = state_of(conn);
    if (!active && type != 0x17) {
      return true;  // 沒有場次：其他輸入沒有地方送
    }

    switch (type) {
      case 0x10:
        {
          const auto dx = r.i16();
          const auto dy = r.i16();
          if (dx != 0 || dy != 0) {
            out.mouse_move(dx, dy);
          }
          return true;
        }
      case 0x11:
        {
          const auto x = r.u16();
          const auto y = r.u16();
          out.mouse_position(x, y);
          return true;
        }
      case 0x12:
        {
          const auto button = r.u8();
          const auto down = r.u8();
          if (button < 1 || button > 5 || down > 1) {
            return false;
          }
          if (down) {
            const bool held = button_held_elsewhere(conn, button);
            if (c.buttons.insert(button).second && !held) {
              out.mouse_button(button, true);
            }
          } else if (c.buttons.erase(button) && !button_held_elsewhere(conn, button)) {
            out.mouse_button(button, false);
          }
          return true;
        }
      case 0x13:
        {
          const auto dy = r.i16();
          const auto dx = r.i16();
          out.scroll(dy, dx);
          return true;
        }
      case 0x14:
        {
          const auto vk = r.u16();
          const auto down = r.u8();
          const auto mods = r.u8();
          if (vk < 1 || vk > 0xFE || down > 1 || mods > 0x0F) {
            return false;
          }
          if (down) {
            // 按住時瀏覽器會一直送 keydown（自動重複）；host 自己會重複，但有些程式只認重複的按下事件，照送
            c.keys.insert(vk);
            out.key(vk, true, mods);
          } else if (c.keys.erase(vk) && !key_held_elsewhere(conn, vk)) {
            out.key(vk, false, mods);
          }
          return true;
        }
      case 0x15:
        {
          const auto ev = r.u8();
          const auto id = r.u8();
          const auto x = r.u16();
          const auto y = r.u16();
          const auto pressure = r.u8();
          if (ev > 5) {
            return false;
          }
          const auto event = static_cast<touch_e>(ev);
          const uint32_t finger = static_cast<uint32_t>(c.index) << 8 | id;
          if (event == touch_e::cancel_all) {
            for (const auto t : c.touches) {  // 只取消自己的手指，不動另一個連線的
              out.touch(touch_e::cancel, static_cast<uint32_t>(c.index) << 8 | t, 0, 0, 0);
            }
            c.touches.clear();
            return true;
          }
          if (event == touch_e::down) {
            if (c.touches.size() >= 10 && !c.touches.contains(id)) {
              return true;  // 比十指還多：多的忽略
            }
            c.touches.insert(id);
          } else if (event == touch_e::up || event == touch_e::cancel) {
            if (!c.touches.erase(id)) {
              return true;  // 沒按下過的放開不用送
            }
          } else if (event == touch_e::move && !c.touches.contains(id)) {
            return true;
          }
          out.touch(event, finger, x / 65535.0f, y / 65535.0f, pressure / 255.0f);
          return true;
        }
      case 0x16:
        {
          const auto pad = r.u8();
          const auto pad_mask = r.u8();
          pad_state_t s;
          s.buttons = r.u32();
          s.lt = r.u8();
          s.rt = r.u8();
          s.lx = r.i16();
          s.ly = r.i16();
          s.rx = r.i16();
          s.ry = r.i16();
          if (pad > 7 || (s.buttons & ~known_buttons)) {
            return false;
          }
          if (!(pad_mask & 1u << pad)) {
            c.known_pads.erase(pad);
            close_pad(c, pad);
            return true;
          }
          if (auto *p = open_pad(conn, c, pad); p && p->state != s) {
            p->state = s;
            out.pad_state(p->slot, mask, s);
          }
          return true;
        }
      case 0x17:
        {
          const auto pad = r.u8();
          const auto pad_mask = r.u8();
          const auto kind = r.u8();
          const auto rumble = r.u8();
          if (pad > 7 || kind > 3 || rumble > 1) {
            return false;
          }
          if (!(pad_mask & 1u << pad)) {
            c.known_pads.erase(pad);
            close_pad(c, pad);
            return true;
          }
          c.known_pads[pad] = {kind, rumble != 0};
          if (active) {
            open_pad(conn, c, pad);
          }
          return true;
        }
      default:
        release(conn);
        return true;
    }
  }

  void input_hub_t::text(std::string_view utf8) {
    if (active) {
      out.text(utf8);
    }
  }

  void input_hub_t::release(int conn) {
    const auto it = conns.find(conn);
    if (it == conns.end()) {
      return;
    }
    auto &c = it->second;
    // 一般鍵先放、修飾鍵最後放：先放 Alt 再放 Tab 會被當成單獨按了一下 Tab
    for (const bool modifiers : {false, true}) {
      for (const auto vk : c.keys) {
        if (is_modifier(vk) == modifiers && !key_held_elsewhere(conn, vk)) {
          out.key(vk, false, 0);
        }
      }
    }
    c.keys.clear();
    for (const auto button : c.buttons) {
      if (!button_held_elsewhere(conn, button)) {
        out.mouse_button(button, false);
      }
    }
    c.buttons.clear();
    for (const auto id : c.touches) {
      out.touch(touch_e::cancel, static_cast<uint32_t>(c.index) << 8 | id, 0, 0, 0);
    }
    c.touches.clear();
    for (auto &[pad, p] : c.pads) {
      if (p.state != pad_state_t {}) {
        p.state = {};
        out.pad_state(p.slot, mask, p.state);
      }
    }
  }

  void input_hub_t::remove(int conn) {
    release(conn);
    const auto it = conns.find(conn);
    if (it == conns.end()) {
      return;
    }
    while (!it->second.pads.empty()) {
      close_pad(it->second, it->second.pads.begin()->first);
    }
    conns.erase(it);
  }

  void input_hub_t::set_active(bool on) {
    active = on;
    for (auto &[id, c] : conns) {
      c.keys.clear();
      c.buttons.clear();
      c.touches.clear();
      c.pads.clear();
    }
    slots.fill(std::nullopt);
    mask = 0;
    if (!on) {
      return;
    }
    for (auto &[id, c] : conns) {
      const auto known = c.known_pads;  // open_pad 會讀寫 known_pads，先複製一份再走訪
      for (const auto &[pad, info] : known) {
        open_pad(id, c, pad);
      }
    }
  }

  std::optional<input_hub_t::pad_owner_t> input_hub_t::pad_owner(uint8_t slot) const {
    return slot < slots.size() ? slots[slot] : std::nullopt;
  }
}  // namespace gw
