/**
 * @file src/platform/linux/input/inputtino_mouse.cpp
 * @brief Definitions for inputtino mouse input handling.
 */
// standard includes
#include <cmath>
#include <optional>
#include <vector>

// lib includes
#include <boost/locale.hpp>
#include <inputtino/input.hpp>
#include <libevdev/libevdev.h>

// local includes
#include "inputtino_common.h"
#include "inputtino_mouse.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf::mouse {

  namespace {

    std::optional<inputtino::Mouse::MOUSE_BUTTON> to_inputtino_button(int button) {
      switch (button) {
        case BUTTON_LEFT:
          return inputtino::Mouse::LEFT;
        case BUTTON_MIDDLE:
          return inputtino::Mouse::MIDDLE;
        case BUTTON_RIGHT:
          return inputtino::Mouse::RIGHT;
        case BUTTON_X1:
          return inputtino::Mouse::SIDE;
        case BUTTON_X2:
          return inputtino::Mouse::EXTRA;
        default:
          return std::nullopt;
      }
    }

    void apply_steps(input_raw_t *raw, const std::vector<mouse_plan::step_t> &steps) {
      if (!raw || !raw->mouse) {
        return;
      }
      auto &mouse = *raw->mouse;
      bool jumped = false;
      for (const auto &step : steps) {
        switch (step.action) {
          case mouse_plan::action_e::switch_to_rel:
            // 位移 0。inputtino 仍會把作用中的裝置改成相對那顆。
            mouse.move(0, 0);
            break;
          case mouse_plan::action_e::switch_to_abs:
            if (raw->mouse_buttons.have_abs && raw->abs_w > 0 && raw->abs_h > 0) {
              mouse.move_abs(raw->abs_x, raw->abs_y, raw->abs_w, raw->abs_h);
              jumped = true;
            }
            break;
          case mouse_plan::action_e::release_here:
            if (auto btn = to_inputtino_button(step.button)) {
              mouse.release(*btn);
            }
            break;
        }
      }
      if (jumped) {
        BOOST_LOG(info) << "[VIPLE-INPUT] absolute virtual mouse still held a button; move_abs to release it"sv;
      }
    }

  }  // namespace

  void move(input_raw_t *raw, int deltaX, int deltaY) {
    if (raw && raw->mouse) {
      (*raw->mouse).move(deltaX, deltaY);
      // 按鍵留在切換前的那顆。放開時再依 down_rel／down_abs 補。
      raw->mouse_buttons.abs_mode = false;
    }
  }

  void move_abs(input_raw_t *raw, const touch_port_t &touch_port, float x, float y) {
    if (raw && raw->mouse) {
      if (std::isfinite(x) && std::isfinite(y) && touch_port.width > 0 && touch_port.height > 0) {
        (*raw->mouse).move_abs(x, y, touch_port.width, touch_port.height);
        raw->mouse_buttons.abs_mode = true;
        raw->mouse_buttons.have_abs = true;
        raw->abs_x = static_cast<int>(x);
        raw->abs_y = static_cast<int>(y);
        raw->abs_w = touch_port.width;
        raw->abs_h = touch_port.height;
      }
    }
  }

  void button(input_raw_t *raw, int button, bool release) {
    if (raw && raw->mouse) {
      auto btn_type = to_inputtino_button(button);
      if (!btn_type) {
        BOOST_LOG(warning) << "Unknown mouse button: " << button;
        return;
      }
      if (!mouse_plan::valid_button(button)) {
        return;
      }
      if (release) {
        const auto steps = mouse_plan::plan_release_button(raw->mouse_buttons, button, true);
        bool switched = false;
        for (const auto &step : steps) {
          if (step.action != mouse_plan::action_e::release_here) {
            switched = true;
          }
        }
        apply_steps(raw, steps);
        if (switched) {
          BOOST_LOG(info) << "[VIPLE-INPUT] mouse button "sv << button << " was down on the other virtual mouse"sv;
        }
      } else {
        if (raw->mouse_buttons.abs_mode) {
          raw->mouse_buttons.down_abs[button] = true;
        } else {
          raw->mouse_buttons.down_rel[button] = true;
        }
        (*raw->mouse).press(*btn_type);
      }
    }
  }

  void release_all(input_raw_t *raw) {
    if (!raw) {
      return;
    }
    int rel_down = 0;
    int abs_down = 0;
    for (int i = 1; i < mouse_plan::k_button_slots; ++i) {
      rel_down += raw->mouse_buttons.down_rel[i] ? 1 : 0;
      abs_down += raw->mouse_buttons.down_abs[i] ? 1 : 0;
    }
    const bool was_abs = raw->mouse_buttons.abs_mode;
    const auto steps = mouse_plan::plan_release_all(raw->mouse_buttons);
    apply_steps(raw, steps);
    BOOST_LOG(info) << "[VIPLE-INPUT] virtual mouse release-all rel_down="sv << rel_down
                    << " abs_down="sv << abs_down
                    << " was_abs="sv << was_abs;
  }

  void scroll(input_raw_t *raw, int high_res_distance) {
    if (raw && raw->mouse) {
      (*raw->mouse).vertical_scroll(high_res_distance);
    }
  }

  void hscroll(input_raw_t *raw, int high_res_distance) {
    if (raw && raw->mouse) {
      (*raw->mouse).horizontal_scroll(high_res_distance);
    }
  }

  util::point_t get_location(input_raw_t *raw) {
    if (raw && raw->mouse) {
      // TODO: decide what to do after https://github.com/games-on-whales/inputtino/issues/6 is resolved.
      // TODO: auto x = (*raw->mouse).get_absolute_x();
      // TODO: auto y = (*raw->mouse).get_absolute_y();
      return {0, 0};
    }
    return {0, 0};
  }
}  // namespace platf::mouse
