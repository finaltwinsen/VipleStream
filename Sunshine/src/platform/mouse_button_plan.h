/**
 * @file src/platform/mouse_button_plan.h
 * @brief 虛擬滑鼠兩顆裝置（相對／絕對）的放開順序。
 *
 * inputtino 的 Mouse 會建兩顆 uinput。press／release 只寫入「目前這顆」，
 * move() 把目前切到相對、move_abs() 切到絕對，但不會把已按下的鍵搬過去。
 * 按在相對、之後改走絕對，放開就只打到絕對那顆，相對那顆的 BTN_* 會一直是 1。
 * 這裡只排順序，不碰裝置；測試可以不連 uinput 就鎖定這個順序。
 */
#pragma once

#include <array>
#include <vector>

namespace platf::mouse_plan {

  inline constexpr int k_button_slots = 6;  ///< 0 不用，1..5 對應左／中／右／X1／X2

  enum class action_e {
    release_here,  ///< 在目前這顆裝置上送放開
    switch_to_rel,  ///< move(0, 0)：切到相對，位移 0 不會動游標
    switch_to_abs,  ///< move_abs(上次的絕對座標)：可能讓游標跳到那個位置
  };

  struct step_t {
    action_e action;
    int button = 0;  ///< release_here 才有意義
    bool on_abs = false;  ///< release_here 當下是不是絕對那顆
  };

  struct state_t {
    bool abs_mode = false;
    bool have_abs = false;  ///< 有過一次合法的絕對座標，才敢 move_abs
    std::array<bool, k_button_slots> down_rel {};
    std::array<bool, k_button_slots> down_abs {};
  };

  inline bool valid_button(int button) {
    return button > 0 && button < k_button_slots;
  }

  /**
   * 串流中單鍵放開。結束時回到呼叫前的模式，避免後面的移動打錯裝置。
   * 只有「鍵其實按在另一顆」才會切過去；切到絕對才可能讓游標跳。
   */
  inline std::vector<step_t> plan_release_button(state_t &st, int button, bool restore_mode) {
    std::vector<step_t> steps;
    if (!valid_button(button)) {
      return steps;
    }

    const bool started_abs = st.abs_mode;
    const bool on_rel = st.down_rel[button];
    const bool on_abs = st.down_abs[button];

    auto release_current = [&]() {
      steps.push_back({action_e::release_here, button, st.abs_mode});
    };
    auto to_rel = [&]() {
      if (!st.abs_mode) {
        return;
      }
      steps.push_back({action_e::switch_to_rel, 0, false});
      st.abs_mode = false;
    };
    auto to_abs = [&]() {
      if (st.abs_mode) {
        return;
      }
      steps.push_back({action_e::switch_to_abs, 0, true});
      st.abs_mode = true;
    };

    if (!on_rel && !on_abs) {
      // 追蹤沒記到，仍對目前這顆送一次放開（核心會丟掉重複的 0）。不為了這個去跳游標。
      release_current();
      return steps;
    }
    if (on_rel) {
      to_rel();
      release_current();
      st.down_rel[button] = false;
    }
    if (on_abs) {
      to_abs();
      release_current();
      st.down_abs[button] = false;
    }
    if (restore_mode && st.abs_mode != started_abs) {
      if (started_abs) {
        to_abs();
      } else {
        to_rel();
      }
    }
    return steps;
  }

  /**
   * 串流結束、斷線、關閉或拆裝置之前。
   * 相對那顆一律放開（切過去只靠 move(0,0)，游標不動）。
   * 絕對那顆只有「人在上面」或「追蹤說還按著」才碰；沒有座標就不跳。
   * 收尾停在相對模式，避免為了回到絕對再跳一次游標。
   */
  inline std::vector<step_t> plan_release_all(state_t &st) {
    std::vector<step_t> steps;

    auto release_all_current = [&](std::array<bool, k_button_slots> &bits) {
      for (int button = 1; button < k_button_slots; ++button) {
        steps.push_back({action_e::release_here, button, st.abs_mode});
        bits[button] = false;
      }
    };
    auto to_rel = [&]() {
      if (!st.abs_mode) {
        return;
      }
      steps.push_back({action_e::switch_to_rel, 0, false});
      st.abs_mode = false;
    };
    auto to_abs = [&]() {
      if (st.abs_mode) {
        return;
      }
      steps.push_back({action_e::switch_to_abs, 0, true});
      st.abs_mode = true;
    };

    if (st.abs_mode) {
      release_all_current(st.down_abs);
      to_rel();
    }
    release_all_current(st.down_rel);

    bool abs_down = false;
    for (int button = 1; button < k_button_slots; ++button) {
      abs_down = abs_down || st.down_abs[button];
    }
    if (abs_down && st.have_abs) {
      to_abs();
      release_all_current(st.down_abs);
      to_rel();
    } else {
      st.down_abs.fill(false);
    }
    return steps;
  }

}  // namespace platf::mouse_plan
