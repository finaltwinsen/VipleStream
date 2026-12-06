/**
 * @file tests/unit/test_bcast_guard.cpp
 * @brief §BCAST-GUARD：影像廣播執行緒不被本機出口反壓卡住的規則（src/bcast_guard.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_bcast_guard（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/bcast_guard.h>

namespace bg = bcast_guard;
using namespace std::chrono_literals;

namespace {
  const bg::steady::time_point t0 = bg::steady::time_point {} + 10ms;
}  // namespace

// 多連線從來沒可用過（LINK_HELLO 之前、PING 還沒確認）：照舊走單一路徑，沒有任何事件
TEST(BcastGuardHold, NeverSeenUsesLegacy) {
  bg::links_hold_t h;
  for (int i = 0; i < 5; ++i) {
    const auto s = h.step(false, true, t0 + i * 20s);
    EXPECT_EQ(s.route, bg::route_e::legacy);
    EXPECT_FALSE(s.hold_start);
    EXPECT_FALSE(s.fallback_start);
    EXPECT_FALSE(s.hold_end);
  }
  EXPECT_FALSE(h.seen());
}

// 一直可用：一直走多連線，沒有事件
TEST(BcastGuardHold, ActiveUsesLinks) {
  bg::links_hold_t h;
  for (int i = 0; i < 3; ++i) {
    const auto s = h.step(true, false, t0 + i * 16ms);
    EXPECT_EQ(s.route, bg::route_e::links);
    EXPECT_FALSE(s.hold_end);
    EXPECT_FALSE(s.want_keyframe);
  }
  EXPECT_TRUE(h.seen());
}

// P18 的情境：可用過、短暫不可用 → 丟幀（不退回阻塞的單一路徑），回來時要關鍵幀並回報丟了幾幀
TEST(BcastGuardHold, ShortOutageDropsThenKeyframe) {
  bg::links_hold_t h;
  ASSERT_EQ(h.step(true, false, t0).route, bg::route_e::links);

  auto s = h.step(false, true, t0 + 1s);
  EXPECT_EQ(s.route, bg::route_e::drop);
  EXPECT_TRUE(s.hold_start);
  EXPECT_TRUE(h.holding());

  s = h.step(false, true, t0 + 5s);
  EXPECT_EQ(s.route, bg::route_e::drop);
  EXPECT_FALSE(s.hold_start);

  s = h.step(false, true, t0 + 1s + bg::k_links_grace - 1ms);  // 寬限期最後一毫秒仍丟
  EXPECT_EQ(s.route, bg::route_e::drop);
  EXPECT_FALSE(s.fallback_start);

  s = h.step(true, false, t0 + 7s);
  EXPECT_EQ(s.route, bg::route_e::links);
  EXPECT_TRUE(s.hold_end);
  EXPECT_EQ(s.inactive_ms, 6000);
  EXPECT_EQ(s.dropped, 3u);
  EXPECT_TRUE(s.want_keyframe);
  EXPECT_FALSE(h.holding());

  // 下一幀照常，不再有事件
  s = h.step(true, false, t0 + 7s + 16ms);
  EXPECT_FALSE(s.hold_end);
  EXPECT_FALSE(s.want_keyframe);
}

// 超過寬限期：退回單一路徑，只在第一次報 fallback_start；之後回來仍要關鍵幀
TEST(BcastGuardHold, LongOutageFallsBackOnce) {
  bg::links_hold_t h;
  h.step(true, false, t0);
  h.step(false, true, t0 + 1s);
  auto s = h.step(false, true, t0 + 1s + bg::k_links_grace);
  EXPECT_EQ(s.route, bg::route_e::legacy);
  EXPECT_TRUE(s.fallback_start);
  s = h.step(false, true, t0 + 1s + bg::k_links_grace + 16ms);
  EXPECT_EQ(s.route, bg::route_e::legacy);
  EXPECT_FALSE(s.fallback_start);

  s = h.step(true, false, t0 + 30s);
  EXPECT_TRUE(s.hold_end);
  EXPECT_EQ(s.dropped, 1u);
  EXPECT_TRUE(s.want_keyframe);
}

// 只有一幀不可用：那一幀就丟，回來時 dropped＝1、要關鍵幀
TEST(BcastGuardHold, SingleFrameBlip) {
  bg::links_hold_t h;
  h.step(true, false, t0);
  EXPECT_EQ(h.step(false, true, t0 + 16ms).route, bg::route_e::drop);
  const auto s = h.step(true, false, t0 + 32ms);
  EXPECT_TRUE(s.hold_end);
  EXPECT_EQ(s.dropped, 1u);
  EXPECT_EQ(s.inactive_ms, 16);
  EXPECT_TRUE(s.want_keyframe);
}

// 退回單一路徑後那條也卡住：重新給一段寬限期（再丟幀），再超過才又退回，並重新報 fallback_start
TEST(BcastGuardHold, RestartGraceAfterLegacyStall) {
  bg::links_hold_t h;
  h.step(true, false, t0);
  h.step(false, true, t0 + 1s);
  ASSERT_EQ(h.step(false, true, t0 + 12s).route, bg::route_e::legacy);
  h.restart_grace(t0 + 20s);
  EXPECT_EQ(h.step(false, true, t0 + 21s).route, bg::route_e::drop);
  auto s = h.step(false, true, t0 + 30s);
  EXPECT_EQ(s.route, bg::route_e::legacy);
  EXPECT_TRUE(s.fallback_start);
}

// 沒在 hold 時 restart_grace 不做事
TEST(BcastGuardHold, RestartGraceWhileActiveIsNoop) {
  bg::links_hold_t h;
  h.step(true, false, t0);
  h.restart_grace(t0 + 1s);
  EXPECT_FALSE(h.holding());
  EXPECT_EQ(h.step(true, false, t0 + 2s).route, bg::route_e::links);
}

// 時間倒退：留在丟幀，不會因此提早退回；inactive_ms 不為負
TEST(BcastGuardHold, ClockRewind) {
  bg::links_hold_t h;
  h.step(true, false, t0 + 100s);
  h.step(false, true, t0 + 100s);
  EXPECT_EQ(h.step(false, true, t0 + 50s).route, bg::route_e::drop);
  const auto s = h.step(true, false, t0 + 60s);
  EXPECT_TRUE(s.hold_end);
  EXPECT_EQ(s.inactive_ms, 0);
}

// client 的 PING 也沒進來（client→server 全斷、不是本機出口反壓）：只留短寬限就退回單一路徑
TEST(BcastGuardHold, SilentLinksFallBackQuickly) {
  bg::links_hold_t h;
  h.step(true, false, t0);
  auto s = h.step(false, false, t0 + 1s);
  EXPECT_EQ(s.route, bg::route_e::drop);
  EXPECT_TRUE(s.hold_start);
  s = h.step(false, false, t0 + 1s + bg::k_links_grace_silent - 1ms);
  EXPECT_EQ(s.route, bg::route_e::drop);
  s = h.step(false, false, t0 + 1s + bg::k_links_grace_silent);
  EXPECT_EQ(s.route, bg::route_e::legacy);
  EXPECT_TRUE(s.fallback_start);
  s = h.step(true, false, t0 + 5s);
  EXPECT_TRUE(s.hold_end);
  EXPECT_TRUE(s.want_keyframe);
}

// 丟幀途中 PING 停了：寬限改成短的那個，已經超過就在這一幀退回；PING 又進來（還沒退回前）則回到長寬限
TEST(BcastGuardHold, PingsStopMidHold) {
  bg::links_hold_t h;
  h.step(true, false, t0);
  h.step(false, true, t0 + 1s);
  EXPECT_EQ(h.step(false, true, t0 + 3s).route, bg::route_e::drop);
  EXPECT_EQ(h.step(false, true, t0 + 1s + bg::k_links_grace - 1ms).route, bg::route_e::drop);
  const auto s = h.step(false, false, t0 + 1s + bg::k_links_grace - 1ms);
  EXPECT_EQ(s.route, bg::route_e::legacy);
  EXPECT_TRUE(s.fallback_start);

  bg::links_hold_t h2;
  h2.step(true, false, t0);
  h2.step(false, false, t0 + 1s);
  EXPECT_EQ(h2.step(false, true, t0 + 1s + bg::k_links_grace_silent + 100ms).route, bg::route_e::drop);
}

TEST(BcastGuardStall, Threshold) {
  EXPECT_FALSE(bg::is_stall(99ms));
  EXPECT_TRUE(bg::is_stall(100ms));
  EXPECT_TRUE(bg::is_stall(146s));
}

// 第一次就印；之後 5 秒內的併進下一行（次數與最長值）
TEST(BcastGuardStall, LogIsRateLimited) {
  bg::stall_log_t l;
  auto r = l.note(150, t0);
  EXPECT_TRUE(r.log);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.max_ms, 150);

  EXPECT_FALSE(l.note(900, t0 + 1s).log);
  EXPECT_FALSE(l.note(200, t0 + 4999ms).log);
  r = l.note(120, t0 + 5s);
  EXPECT_TRUE(r.log);
  EXPECT_EQ(r.count, 3u);
  EXPECT_EQ(r.max_ms, 900);

  // 時間倒退：直接印，不要被卡住
  r = l.note(130, t0);
  EXPECT_TRUE(r.log);
  EXPECT_EQ(r.count, 1u);
}

// 年齡檢查只在卡住結束後的視窗內做；沒卡過（預設值）永遠不丟
TEST(BcastGuardStale, OnlyInsideWindow) {
  const auto now = t0 + 10s;
  EXPECT_FALSE(bg::drop_stale_frame(now - 5s, now, bg::steady::time_point {}));
  const auto until = now + 500ms;
  EXPECT_TRUE(bg::drop_stale_frame(now - 301ms, now, until));
  EXPECT_FALSE(bg::drop_stale_frame(now - 300ms, now, until));
  EXPECT_FALSE(bg::drop_stale_frame(now - 20ms, now, until));
  EXPECT_FALSE(bg::drop_stale_frame(now - 5s, until, until));  // 視窗到期
  EXPECT_FALSE(bg::drop_stale_frame(now + 1s, now, until));  // 時戳在未來（換算偏差）：不丟
}

// 沒有 mark 不要求；IDR 幀本身清掉要求；一般幀要一次，1 秒內不再要
TEST(BcastGuardKeyframe, Gate) {
  bg::keyframe_gate_t g;
  EXPECT_FALSE(g.on_frame_sent(false, t0));

  g.mark();
  EXPECT_FALSE(g.on_frame_sent(true, t0));
  EXPECT_FALSE(g.pending());

  g.mark();
  EXPECT_TRUE(g.on_frame_sent(false, t0 + 1s));
  EXPECT_FALSE(g.pending());

  g.mark();
  EXPECT_FALSE(g.on_frame_sent(false, t0 + 1s + 999ms));  // 距上次不到 1 秒：留著
  EXPECT_TRUE(g.pending());
  EXPECT_TRUE(g.on_frame_sent(false, t0 + 2s));
  EXPECT_FALSE(g.pending());

  // 等待期間來了 IDR：清掉，不再多要
  g.mark();
  EXPECT_FALSE(g.on_frame_sent(false, t0 + 2s + 10ms));
  EXPECT_FALSE(g.on_frame_sent(true, t0 + 2s + 20ms));
  EXPECT_FALSE(g.pending());
  EXPECT_FALSE(g.on_frame_sent(false, t0 + 5s));
}
