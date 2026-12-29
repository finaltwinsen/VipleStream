/**
 * @file src/input_dup_classify.h
 * @brief §Q-DUP-INPUT：解密後的控制訊息屬於哪一種（規則見 input_dup_filter.h）。
 *
 * 明文是 4 bytes 控制標頭（type、payloadLength）接 NV_INPUT_HEADER（size、magic），magic 在第 8 byte。
 */
#pragma once

#include "input_dup_filter.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" {
#include <moonlight-common-c/src/Input.h>
#include <moonlight-common-c/src/Limelight.h>
}

namespace input_dup {
  struct class_t {
    kind_e kind = kind_e::other;
    late_e late = late_e::drop;
    std::uint32_t source = 0;
  };

  [[nodiscard]] inline class_t classify(bool is_input, const std::uint8_t *plain, std::size_t size) {
    constexpr std::size_t CONTROL_HEADER = 4;
    constexpr std::size_t BODY = CONTROL_HEADER + 8;  // NV_INPUT_HEADER 之後
    if (!is_input) {
      return {};
    }
    if (size < BODY) {
      return {kind_e::ordered};
    }
    const std::uint32_t magic = plain[8] | plain[9] << 8 | plain[10] << 16 | (std::uint32_t) plain[11] << 24;
    // 觸控、筆、手把觸控板有按下與放開：照順序，放開類晚到也要執行。只有移動可以被較新的蓋掉，
    // 但它跟按下、放開混在同一條，掉一則就等一下，不另外分
    const auto touch = [&](std::size_t event_at) -> class_t {
      const std::uint8_t ev = size > event_at ? plain[event_at] : 0;
      const bool ends = ev == LI_TOUCH_EVENT_UP || ev == LI_TOUCH_EVENT_CANCEL ||
                        ev == LI_TOUCH_EVENT_CANCEL_ALL || ev == LI_TOUCH_EVENT_HOVER_LEAVE;
      return {kind_e::ordered, ends ? late_e::execute : late_e::drop};
    };
    switch (magic) {
      case MOUSE_MOVE_ABS_MAGIC:
      case SS_MOUSE_MOVE_REL_CUM_MAGIC:
      case SS_CONTROLLER_MOTION_MAGIC:
      case SS_CONTROLLER_BATTERY_MAGIC:
      case SS_SC_HID_INPUT_MAGIC:
        return {kind_e::state};
      case KEY_UP_EVENT_MAGIC:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        return {kind_e::ordered, late_e::execute};
      case SS_TOUCH_MAGIC:
      case SS_PEN_MAGIC:
        return touch(BODY);
      case SS_CONTROLLER_TOUCH_MAGIC:
        return touch(BODY + 1);
      case MULTI_CONTROLLER_MAGIC_GEN5: {
        const std::uint32_t pad = size > BODY + 3 ? (plain[BODY + 2] | plain[BODY + 3] << 8) : 0;
        return {kind_e::ordered, late_e::newest_of_source, pad < 32 ? pad + 1 : 0};
      }
      default:
        return {kind_e::ordered};
    }
  }
}  // namespace input_dup
