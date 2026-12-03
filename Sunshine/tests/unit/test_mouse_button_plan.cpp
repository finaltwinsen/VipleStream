/**
 * @file tests/unit/test_mouse_button_plan.cpp
 * @brief 鎖定兩顆虛擬滑鼠的放開順序，不連 uinput、也不碰桌面。
 */
#include "src/platform/mouse_button_plan.h"

#include <cstdio>
#include <string>

namespace {

  using platf::mouse_plan::action_e;
  using platf::mouse_plan::plan_release_all;
  using platf::mouse_plan::plan_release_button;
  using platf::mouse_plan::state_t;
  using platf::mouse_plan::step_t;

  int g_fails = 0;

  void check(bool cond, const char *what) {
    if (!cond) {
      ++g_fails;
      std::fprintf(stderr, "FAIL %s\n", what);
    }
  }

  int count_action(const std::vector<step_t> &steps, action_e action) {
    int n = 0;
    for (const auto &step : steps) {
      if (step.action == action) {
        ++n;
      }
    }
    return n;
  }

  bool released_on(const std::vector<step_t> &steps, int button, bool on_abs) {
    for (const auto &step : steps) {
      if (step.action == action_e::release_here && step.button == button && step.on_abs == on_abs) {
        return true;
      }
    }
    return false;
  }

  // 按在相對、模式仍是相對：只放開相對那顆，不去絕對（那會跳游標）。
  void case_rel_only() {
    state_t st;
    st.down_rel[1] = true;
    const auto steps = plan_release_all(st);
    check(count_action(steps, action_e::switch_to_abs) == 0, "rel_only: no abs switch");
    check(count_action(steps, action_e::switch_to_rel) == 0, "rel_only: already rel");
    check(released_on(steps, 1, false), "rel_only: left up on rel");
    check(!released_on(steps, 1, true), "rel_only: left not sent to abs");
    check(!st.abs_mode && !st.down_rel[1] && !st.down_abs[1], "rel_only: state clear");
  }

  // 按在相對之後改走絕對：先在絕對送放開（人在這顆），再切回相對把真的按住的那顆放開。
  void case_pressed_rel_then_abs_mode() {
    state_t st;
    st.down_rel[1] = true;
    st.abs_mode = true;
    st.have_abs = true;
    const auto steps = plan_release_all(st);
    check(count_action(steps, action_e::switch_to_abs) == 0, "rel_then_abs: no jump to abs");
    check(count_action(steps, action_e::switch_to_rel) == 1, "rel_then_abs: one zero move");
    check(released_on(steps, 1, true), "rel_then_abs: ups on the device we are on");
    check(released_on(steps, 1, false), "rel_then_abs: ups on the device that is actually down");
    check(!st.abs_mode && !st.down_rel[1], "rel_then_abs: ends on rel");
  }

  // 按在絕對之後改走相對：必須先去絕對放開（這次會跳），再以 move(0,0) 回到相對。
  void case_pressed_abs_then_rel_mode() {
    state_t st;
    st.down_abs[1] = true;
    st.have_abs = true;
    st.abs_mode = false;
    const auto steps = plan_release_all(st);
    check(count_action(steps, action_e::switch_to_abs) == 1, "abs_then_rel: one jump");
    check(released_on(steps, 1, false), "abs_then_rel: rel ups first");
    check(released_on(steps, 1, true), "abs_then_rel: abs ups after the jump");
    check(!st.abs_mode && !st.down_abs[1], "abs_then_rel: back to rel, abs clear");
    // 跳過去之後還要回到相對，而且是在絕對放開之後。
    int abs_release_at = -1;
    int back_to_rel_at = -1;
    for (int i = 0; i < static_cast<int>(steps.size()); ++i) {
      if (steps[i].action == action_e::release_here && steps[i].button == 1 && steps[i].on_abs) {
        abs_release_at = i;
      }
      if (steps[i].action == action_e::switch_to_rel) {
        back_to_rel_at = i;
      }
    }
    check(abs_release_at >= 0 && back_to_rel_at > abs_release_at, "abs_then_rel: return to rel after abs up");
  }

  // 絕對有鍵但沒有座標：不准 move_abs（會跳到 0,0）。
  void case_abs_down_without_position() {
    state_t st;
    st.down_abs[1] = true;
    st.have_abs = false;
    const auto steps = plan_release_all(st);
    check(count_action(steps, action_e::switch_to_abs) == 0, "no position: do not jump");
    check(!st.down_abs[1], "no position: tracking cleared");
  }

  // 什麼都沒按、人在絕對：仍對兩顆送放開，但只靠 move(0,0)，不跳游標。
  void case_idle_abs_mode() {
    state_t st;
    st.abs_mode = true;
    st.have_abs = true;
    const auto steps = plan_release_all(st);
    check(count_action(steps, action_e::switch_to_abs) == 0, "idle abs: no jump");
    check(count_action(steps, action_e::switch_to_rel) == 1, "idle abs: zero move to rel");
    check(count_action(steps, action_e::release_here) == 10, "idle abs: five buttons on each device");
    check(!st.abs_mode, "idle abs: ends rel");
  }

  // 串流中：鍵在絕對、人在相對。放開時才跳過去，然後回到相對。
  void case_single_release_restores_rel() {
    state_t st;
    st.abs_mode = false;
    st.have_abs = true;
    st.down_abs[3] = true;
    const auto steps = plan_release_button(st, 3, true);
    check(count_action(steps, action_e::switch_to_abs) == 1, "single: visit abs");
    check(count_action(steps, action_e::switch_to_rel) == 1, "single: restore rel");
    check(released_on(steps, 3, true), "single: right-button up on abs");
    check(!st.abs_mode && !st.down_abs[3], "single: state restored");
  }

  // 鍵就在目前這顆：不要切裝置。
  void case_single_release_same_device() {
    state_t st;
    st.down_rel[1] = true;
    const auto steps = plan_release_button(st, 1, true);
    check(count_action(steps, action_e::switch_to_abs) == 0, "same: no abs");
    check(count_action(steps, action_e::switch_to_rel) == 0, "same: no rel switch");
    check(steps.size() == 1 && released_on(steps, 1, false), "same: one rel up");
  }

  int run_checks() {
    g_fails = 0;
    case_rel_only();
    case_pressed_rel_then_abs_mode();
    case_pressed_abs_then_rel_mode();
    case_abs_down_without_position();
    case_idle_abs_mode();
    case_single_release_restores_rel();
    case_single_release_same_device();
    return g_fails;
  }

}  // namespace

#ifdef MOUSE_PLAN_STANDALONE
int main() {
  const int fails = run_checks();
  if (fails != 0) {
    std::fprintf(stderr, "%d mouse plan checks failed\n", fails);
    return 1;
  }
  std::printf("mouse plan checks ok\n");
  return 0;
}
#else
  #include "../tests_common.h"

TEST(MouseButtonPlan, RelAndAbsReleaseOrder) {
  EXPECT_EQ(run_checks(), 0);
}
#endif
