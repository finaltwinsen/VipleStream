/**
 * @file control_queue.h
 * @brief 一條 WebSocket 還沒送出的控制訊息。對方完全不收時不能無限堆，但重要的那幾則不可以因此不見。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <string>
#include <utility>

namespace gw {
  enum class control_e {
    normal,  ///< 積太多時丟掉
    must  ///< 少了它頁面會停在錯的狀態（結束、換路）；一場只有少少幾則
  };

  class control_queue_t {
  public:
    static constexpr size_t max_items = 256;

    /// latest 不是 0 時，還沒送出的同一種只留最新的
    void push(std::string message, control_e kind = control_e::normal, int latest = 0) {
      if (latest != 0) {
        const auto it = std::find_if(items.begin(), items.end(), [&](const item_t &i) {
          return i.latest == latest;
        });
        if (it != items.end()) {
          it->message = std::move(message);
          return;
        }
      }
      if (kind == control_e::normal && items.size() >= max_items) {
        return;
      }
      items.push_back({std::move(message), latest});
    }

    /// 不是空的才可以呼叫
    std::string pop() {
      auto message = std::move(items.front().message);
      items.pop_front();
      return message;
    }

    bool empty() const {
      return items.empty();
    }

    size_t size() const {
      return items.size();
    }

  private:
    struct item_t {
      std::string message;
      int latest {};
    };

    std::deque<item_t> items;
  };
}  // namespace gw
