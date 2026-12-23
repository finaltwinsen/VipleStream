/**
 * @file input_queue.h
 * @brief §REVIEW-1223 R2 M2／L4：主機那邊一時收不下的輸入先排在這裡：文字照它消化的速度慢慢送、放開一定送到，其他輸入不必等文字。
 *
 * moonlight-common-c 的佇列只有 150 筆，滿了就直接丟；2.1.196 以前文字每一段還要先等 50 毫秒才處理。一次把很多行塞進去的話，後面的字、
 * 換行的「放開」、同時按的其他鍵都會不見。只處理順序與時間，不碰 common-c 也不加鎖，單元測試才跑得到。
 */
#pragma once

#include "input.h"

#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace gw {
  struct input_event_t {
    enum class kind_e {
      move,
      position,
      button,
      wheel,
      hwheel,
      key,
      touch,
      arrival,
      pad,
      text
    };

    kind_e kind {};
    uint32_t id {};  ///< 虛擬鍵碼、滑鼠鍵、手指或手把的編號；text 是送來的那條連線
    bool down {};
    uint8_t mods {};
    int16_t dx {};  ///< 相對移動；滾輪放在 dy（垂直）或 dx（水平）
    int16_t dy {};
    uint16_t px {};
    uint16_t py {};
    touch_e action {};
    float x {};
    float y {};
    float pressure {};
    uint16_t mask {};
    uint8_t type {};
    bool rumble {};
    pad_state_t pad {};
    std::string text {};
  };

  class input_queue_t {
  public:
    static constexpr uint64_t text_every_ms = 80;  ///< 主機一個字一個字打，一次塞太多段會漏；它的佇列也才不會越積越多
    static constexpr size_t text_bytes_per_ms = 8;  ///< 字是一個一個送的，長的一段再多等一下
    static constexpr uint64_t enter_every_ms = 10;  ///< 空行
    static constexpr size_t max_events = 4096;  ///< 主機很久沒有消化：之後只留放開
    static constexpr size_t max_text = 1024 * 1024;

    /// 交給主機；它的佇列滿了就回 false，之後會再叫一次同樣的內容
    using deliver_t = std::function<bool(const input_event_t &)>;

    explicit input_queue_t(deliver_t deliver);

    /// 沒有東西在等的話當場送出
    void push(input_event_t event, uint64_t now);
    /// 換行改成 Enter。積太多時不收，回 false
    bool text(int conn, std::string_view utf8, uint64_t now);
    /// 這條連線還沒送的文字不送了；已經按下的 Enter 還是會放開
    void cancel_text(int conn);
    /// 能送的都送。還有東西在等（empty() 是 false）時每隔約 10 毫秒叫一次
    void pump(uint64_t now);
    void clear();

    bool empty() const {
      return waiting.empty();
    }

  private:
    enum class step_e {
      start,  ///< 還沒送這一行
      enter_down,
      enter_up  ///< Enter 按下了，還沒放開
    };

    enum class result_e {
      done,
      later,
      full
    };

    struct item_t {
      input_event_t event;
      size_t at {};  ///< 文字送到哪裡
      step_e step {step_e::start};
    };

    bool merge(const input_event_t &event);
    bool may_pass(size_t index) const;
    result_e send_text(item_t &item, uint64_t now);

    deliver_t deliver;
    std::deque<item_t> waiting;
    size_t text_bytes {};
    uint64_t text_ready {};
    std::optional<int> split_return;  ///< 上一段文字以 \r 結尾：下一段開頭的 \n 是同一次換行
  };
}  // namespace gw
