/**
 * @file tests/unit/test_tunnel_send_wait.cpp
 * @brief §TUNNEL-SEND-DEADLINE：UDP 中繼送出緩衝滿時的等待退避與丟包 log 節流（src/tunnel_send_wait.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_tunnel_send_wait（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/tunnel_send_wait.h>

namespace tsw = tunnel_send_wait;
using namespace std::chrono_literals;

namespace {
  const tsw::steady::time_point t0 = tsw::steady::time_point {} + 100s;
}  // namespace

// 初始狀態應該等；逾時後 200 ms 內直接丟、滿 200 ms 再等
TEST(TunnelSendWait, SkipWindowAfterTimeout) {
  tsw::wait_policy_t p;
  EXPECT_TRUE(p.should_wait(t0));

  p.note_timeout(t0);
  EXPECT_FALSE(p.should_wait(t0));
  EXPECT_FALSE(p.should_wait(t0 + 199ms));
  EXPECT_TRUE(p.should_wait(t0 + 200ms));

  // 再次逾時重新起算 200 ms
  p.note_timeout(t0 + 250ms);
  EXPECT_FALSE(p.should_wait(t0 + 449ms));
  EXPECT_TRUE(p.should_wait(t0 + 450ms));
}

// 時間倒退不會被永久卡在跳過狀態
TEST(TunnelSendWait, ClockRewindAllowsWait) {
  tsw::wait_policy_t p;
  p.note_timeout(t0 + 10s);
  EXPECT_TRUE(p.should_wait(t0 + 5s));
}

// 丟包 log：第一筆馬上印，之後每 5 秒最多一行，並帶累計筆數與經過秒數
TEST(TunnelSendWait, DropLogThrottledPerFiveSeconds) {
  tsw::wait_policy_t p;

  auto r = p.note_drop(t0);
  EXPECT_TRUE(r.should_log);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.secs, 1);

  for (int i = 0; i < 4; ++i) {
    r = p.note_drop(t0 + std::chrono::seconds(i + 1));
    EXPECT_FALSE(r.should_log);
  }
  r = p.note_drop(t0 + 4999ms);
  EXPECT_FALSE(r.should_log);

  r = p.note_drop(t0 + 5s);
  EXPECT_TRUE(r.should_log);
  EXPECT_EQ(r.count, 6u);
  EXPECT_EQ(r.secs, 5);

  // 靜止 12 秒後再掉一包：印出實際經過的秒數，計數已歸零重算
  r = p.note_drop(t0 + 17s);
  EXPECT_TRUE(r.should_log);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.secs, 12);
}
