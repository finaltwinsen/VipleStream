/**
 * @file tests/unit/test_vr_gpu_state.cpp
 * @brief §VR-GPU-STATE：VR 擷取因反覆停頓降級時的主機狀態查詢（src/platform/windows/gpu_state.h）。
 *
 * 這個檔只 include 純邏輯標頭與 googletest（和 test_vr_capture_health.cpp 一樣不拉 tests_common.h），
 * 可以脫離整個 server 單獨編譯執行。
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <src/platform/windows/gpu_state.h>

using platf::gpu_state::host_state_t;

namespace {
  host_state_t with_events(uint32_t events, double last_age_min) {
    host_state_t s;
    s.query_ok = true;
    s.uptime_hours = 6.0;
    s.events = events;
    s.has_last = events > 0;
    s.last_age_min = last_age_min;
    return s;
  }
}  // namespace

TEST(VrGpuState, NoErrorsDoesNotSuggestReboot) {
  const host_state_t state = with_events(0, 0.0);
  EXPECT_TRUE(state.query_ok);
  EXPECT_FALSE(state.has_last);
  EXPECT_FALSE(platf::gpu_state::suggest_reboot(state));
}

TEST(VrGpuState, RecentErrorSuggestsReboot) {
  // 剛發生（0 分鐘）與幾分鐘前都要建議重開機
  EXPECT_TRUE(platf::gpu_state::suggest_reboot(with_events(1, 0.0)));
  EXPECT_TRUE(platf::gpu_state::suggest_reboot(with_events(7, 5.0)));
  // 剛好一天內仍算最近，超過一天就不算
  EXPECT_TRUE(platf::gpu_state::suggest_reboot(with_events(3, 24.0 * 60.0)));
}

TEST(VrGpuState, OldErrorDoesNotSuggestReboot) {
  EXPECT_FALSE(platf::gpu_state::suggest_reboot(with_events(5, 24.0 * 60.0 + 1.0)));
  EXPECT_FALSE(platf::gpu_state::suggest_reboot(with_events(40, 2.0 * 24.0 * 60.0)));
}

TEST(VrGpuState, QueryFailureDoesNotSuggestReboot) {
  host_state_t failed = with_events(9, 1.0);
  failed.query_ok = false;
  EXPECT_FALSE(platf::gpu_state::suggest_reboot(failed));

  // 筆數不是 0 但沒有最後一筆時間（資料不完整）也不建議
  host_state_t incomplete = with_events(1, 0.0);
  incomplete.has_last = false;
  EXPECT_FALSE(platf::gpu_state::suggest_reboot(incomplete));
}

TEST(VrGpuState, FormatsStateLine) {
  host_state_t state = with_events(7, 3.0);
  state.uptime_hours = 12.0;
  state.ids = {153, 14, 4101};
  state.id_count = 3;
  EXPECT_EQ(platf::gpu_state::format_line(state), "[VIPLE-VR-GPU-STATE] uptime=12.0 nvlddmkm=7 last=3.0 ids=153,14,4101");

  host_state_t failed;
  failed.uptime_hours = 2.5;
  EXPECT_EQ(platf::gpu_state::format_line(failed), "[VIPLE-VR-GPU-STATE] uptime=2.5 nvlddmkm=0 last=none ids=none query-failed");
}
