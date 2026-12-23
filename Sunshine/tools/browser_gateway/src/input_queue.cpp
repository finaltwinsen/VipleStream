/**
 * @file input_queue.cpp
 */
#include "input_queue.h"

#include <algorithm>
#include <utility>

namespace gw {
  namespace {
    using kind_e = input_event_t::kind_e;

    constexpr uint32_t vk_enter = 0x0D;

    bool is_release(const input_event_t &e) {
      switch (e.kind) {
        case kind_e::key:
        case kind_e::button:
          return !e.down;
        case kind_e::touch:
          return e.action == touch_e::up || e.action == touch_e::cancel || e.action == touch_e::cancel_all;
        case kind_e::pad:
          return true;  // 手把送的是整個狀態，最後那一份一定要到
        default:
          return false;
      }
    }

    int16_t add(int16_t a, int16_t b) {
      return static_cast<int16_t>(std::clamp(a + b, -32768, 32767));
    }
  }  // namespace

  input_queue_t::input_queue_t(deliver_t d):
      deliver {std::move(d)} {
  }

  void input_queue_t::push(input_event_t e, uint64_t now) {
    if (waiting.empty() && deliver(e)) {
      return;
    }
    if (!merge(e) && (waiting.size() < max_events || is_release(e))) {
      waiting.push_back({std::move(e)});
    }
    pump(now);
  }

  bool input_queue_t::text(int conn, std::string_view utf8, uint64_t now) {
    // 長的內容分成幾段送來時，一組換行可能剛好被切開：不可以變成兩次 Enter
    if (split_return == conn && utf8.starts_with('\n')) {
      utf8.remove_prefix(1);
      split_return.reset();
    }
    if (utf8.empty()) {
      return true;
    }
    if (text_bytes + utf8.size() > max_text) {
      return false;
    }
    split_return = utf8.ends_with('\r') ? std::optional {conn} : std::nullopt;
    item_t item;
    item.event.kind = kind_e::text;
    item.event.id = static_cast<uint32_t>(conn);
    item.event.text = utf8;
    text_bytes += utf8.size();
    waiting.push_back(std::move(item));
    pump(now);
    return true;
  }

  void input_queue_t::cancel_text(int conn) {
    for (auto it = waiting.begin(); it != waiting.end();) {
      if (it->event.kind != kind_e::text || it->event.id != static_cast<uint32_t>(conn)) {
        ++it;
        continue;
      }
      text_bytes -= it->event.text.size();
      if (it->step == step_e::enter_up) {
        input_event_t up;
        up.kind = kind_e::key;
        up.id = vk_enter;
        *it = {std::move(up)};
        ++it;
      } else {
        it = waiting.erase(it);
      }
    }
  }

  void input_queue_t::clear() {
    waiting.clear();
    text_bytes = 0;
    text_ready = 0;
    split_return.reset();
  }

  /// 主機收不下的時候，中間的過程不重要的就併進前一筆
  bool input_queue_t::merge(const input_event_t &e) {
    for (auto it = waiting.rbegin(); it != waiting.rend(); ++it) {
      auto &old = it->event;
      switch (e.kind) {
        case kind_e::position:
          if (old.kind == kind_e::position) {
            old = e;
            return true;
          }
          if (old.kind == kind_e::button || old.kind == kind_e::move || old.kind == kind_e::touch) {
            return false;  // 按下的位置不可以被後來的蓋掉
          }
          break;
        case kind_e::wheel:
        case kind_e::hwheel:
          if (old.kind != e.kind) {
            return false;
          }
          old.dx = add(old.dx, e.dx);
          old.dy = add(old.dy, e.dy);
          return true;
        case kind_e::touch:
          if (old.kind == kind_e::touch && old.id == e.id) {
            if (old.action != e.action) {
              return false;
            }
            old = e;
            return true;
          }
          break;
        case kind_e::pad:
          if (old.kind == kind_e::arrival && old.id == e.id) {
            return false;
          }
          if (old.kind == kind_e::pad && old.id == e.id) {
            // 按鈕有變的每一步都留著；真的積太多時只保證最後的狀態是對的
            if ((old.pad.buttons != e.pad.buttons || old.mask != e.mask) && waiting.size() < max_events) {
              return false;
            }
            old = e;
            return true;
          }
          break;
        case kind_e::key:
          if (old.kind == kind_e::key && old.id == e.id) {
            return old.down == e.down;  // 按住時的自動重複
          }
          break;
        case kind_e::button:
          if (old.kind == kind_e::button && old.id == e.id) {
            return old.down == e.down;
          }
          break;
        default:
          return false;
      }
    }
    return false;
  }

  /// 前面還有文字在等。之後按的鍵要排在它後面，但是之前就按著的要能放開
  bool input_queue_t::may_pass(size_t index) const {
    const auto &e = waiting[index].event;
    if (e.kind != kind_e::key) {
      return true;
    }
    if (e.down) {
      return false;
    }
    const bool modifier = is_modifier(static_cast<uint16_t>(e.id));
    return std::none_of(waiting.begin(), waiting.begin() + static_cast<std::ptrdiff_t>(index), [&](const item_t &i) {
      // 修飾鍵先放的話，還在等的組合鍵會變成單獨一個鍵
      return i.event.kind == kind_e::key && i.event.down && (modifier || i.event.id == e.id);
    });
  }

  input_queue_t::result_e input_queue_t::send_text(item_t &item, uint64_t now) {
    const std::string_view all {item.event.text};
    if (item.step == step_e::start) {
      if (now < text_ready) {
        return result_e::later;
      }
      const auto end = std::min(all.find_first_of("\r\n", item.at), all.size());
      if (end > item.at) {
        input_event_t line;
        line.kind = kind_e::text;
        line.id = item.event.id;
        line.text = all.substr(item.at, end - item.at);
        if (!deliver(line)) {
          return result_e::full;
        }
        text_ready = now + text_every_ms + line.text.size() / text_bytes_per_ms;
        item.at = end;
      } else {
        text_ready = now + enter_every_ms;
      }
      if (end == all.size()) {
        return result_e::done;
      }
      item.step = step_e::enter_down;
    }
    // 換行用 Enter 送：以文字送的換行很多程式不當成送出。按下送出去了，放開就一定要送到，不然主機會一直重複
    input_event_t enter;
    enter.kind = kind_e::key;
    enter.id = vk_enter;
    if (item.step == step_e::enter_down) {
      enter.down = true;
      if (!deliver(enter)) {
        return result_e::full;
      }
      item.step = step_e::enter_up;
    }
    enter.down = false;
    if (!deliver(enter)) {
      return result_e::full;
    }
    item.step = step_e::start;
    item.at += all.substr(item.at).starts_with("\r\n") ? 2 : 1;
    return item.at == all.size() ? result_e::done : result_e::later;
  }

  void input_queue_t::pump(uint64_t now) {
    bool behind_text = false;
    for (size_t i = 0; i < waiting.size();) {
      auto &item = waiting[i];
      if (item.event.kind == kind_e::text) {
        if (behind_text) {
          ++i;
          continue;
        }
        const auto result = send_text(item, now);
        if (result == result_e::full) {
          return;
        }
        if (result == result_e::later) {
          behind_text = true;
          ++i;
          continue;
        }
        text_bytes -= item.event.text.size();
      } else if (behind_text && !may_pass(i)) {
        ++i;
        continue;
      } else if (!deliver(item.event)) {
        return;
      }
      waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(i));
    }
  }
}  // namespace gw
