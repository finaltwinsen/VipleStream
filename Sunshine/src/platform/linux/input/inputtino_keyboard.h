/**
 * @file src/platform/linux/input/inputtino_keyboard.h
 * @brief Declarations for inputtino keyboard input handling.
 */
#pragma once

// lib includes
#include <boost/locale.hpp>
#include <inputtino/input.hpp>
#include <libevdev/libevdev.h>

// local includes
#include "inputtino_common.h"

using namespace std::literals;

namespace platf::keyboard {
  void update(input_raw_t *raw, uint16_t modcode, bool release, uint8_t flags);

  void unicode(input_raw_t *raw, char *utf8, int size);

  /// 放開追蹤中的鍵，讓 inputtino 的重複執行緒先停。
  void release_all(input_raw_t *raw);
}  // namespace platf::keyboard
