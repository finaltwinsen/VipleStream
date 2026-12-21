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

// §CTRL-PING-GRACE：多連線活著＝原本的規則（不設上限）；PING 還在進來＝最多 k_ctrl_ping_grace；都沒有＝stop
TEST(CtrlLossGrace, LinksAliveIsUnbounded) {
  bg::ctrl_loss_grace_t g;
  EXPECT_EQ(g.step(true, false, t0), bg::ctrl_keep_e::links);
  EXPECT_EQ(g.step(true, true, t0 + 600s), bg::ctrl_keep_e::links);
  EXPECT_FALSE(g.started());
}

TEST(CtrlLossGrace, NothingArrivingStops) {
  bg::ctrl_loss_grace_t g;
  EXPECT_EQ(g.step(false, false, t0), bg::ctrl_keep_e::stop);
  EXPECT_FALSE(g.started());
}

// 2.0.441 B6s：限速 10 秒、host 的 ENet 5.5 秒逾時。PING 一直進來 → 保留到上限為止
TEST(CtrlLossGrace, PingsArrivingBounded) {
  bg::ctrl_loss_grace_t g;
  EXPECT_EQ(g.step(false, true, t0), bg::ctrl_keep_e::pings);
  EXPECT_TRUE(g.started());
  EXPECT_EQ(g.step(false, true, t0 + 5s), bg::ctrl_keep_e::pings);
  EXPECT_EQ(g.elapsed_ms(t0 + 5s), 5000);
  EXPECT_EQ(g.step(false, true, t0 + bg::k_ctrl_ping_grace - 1ms), bg::ctrl_keep_e::pings);
  EXPECT_EQ(g.step(false, true, t0 + bg::k_ctrl_ping_grace), bg::ctrl_keep_e::stop);
  EXPECT_EQ(g.step(false, true, t0 + bg::k_ctrl_ping_grace + 10s), bg::ctrl_keep_e::stop);  // 不會重新起算
}

// PING 中途停了：馬上 stop（client 真的離開時不多佔用）
TEST(CtrlLossGrace, PingsStopEndsImmediately) {
  bg::ctrl_loss_grace_t g;
  EXPECT_EQ(g.step(false, true, t0), bg::ctrl_keep_e::pings);
  EXPECT_EQ(g.step(false, false, t0 + 2s), bg::ctrl_keep_e::stop);
}

// 多連線恢復過（限速解除、等 client 重連控制連線）之後又不可用：PING 寬限從頭算；reset() 也從頭算
TEST(CtrlLossGrace, LinksBackRestartsWindow) {
  bg::ctrl_loss_grace_t g;
  g.step(false, true, t0);
  EXPECT_EQ(g.step(true, true, t0 + 15s), bg::ctrl_keep_e::links);
  EXPECT_FALSE(g.started());
  EXPECT_EQ(g.step(false, true, t0 + 30s), bg::ctrl_keep_e::pings);
  EXPECT_EQ(g.step(false, true, t0 + 30s + bg::k_ctrl_ping_grace - 1ms), bg::ctrl_keep_e::pings);

  bg::ctrl_loss_grace_t h;
  h.step(false, true, t0);
  h.reset();
  EXPECT_EQ(h.step(false, true, t0 + bg::k_ctrl_ping_grace + 1s), bg::ctrl_keep_e::pings);
}

// 時間倒退：當成剛開始，不會提早結束；elapsed 不為負
TEST(CtrlLossGrace, ClockRewind) {
  bg::ctrl_loss_grace_t g;
  g.step(false, true, t0 + 100s);
  EXPECT_EQ(g.step(false, true, t0 + 50s), bg::ctrl_keep_e::pings);
  EXPECT_EQ(g.elapsed_ms(t0 + 50s), 0);
}

// 上限要比 client 的控制連線重連能接回來的時間長，又不能無限：client 的 ENet 逾時 10 秒＋重連
TEST(CtrlLossGrace, Constants) {
  EXPECT_GE(bg::k_ctrl_ping_grace, 15s);
  EXPECT_LE(bg::k_ctrl_ping_grace, 30s);
  EXPECT_LE(bg::k_ctrl_ping_grace_step, 1s);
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

// 卡住結束後：沒有未印的累計就不印；有的話限頻窗到了才印（次數、最長值併進這一行），印完清空
TEST(BcastGuardStall, FlushAfterStallsEnd) {
  bg::stall_log_t l;
  EXPECT_FALSE(l.flush(t0).log);  // 從沒卡過
  EXPECT_FALSE(l.pending());

  EXPECT_TRUE(l.note(150, t0).log);  // 第一次照舊直接印
  EXPECT_FALSE(l.pending());
  EXPECT_FALSE(l.flush(t0 + 10s).log);  // 印過之後沒有新的：不印

  // 2.0.450 實測的情境：第一行之後 4 秒內又卡了 3 次（都併著不印），之後不再卡——原本這 3 次沒有任何一行記到
  EXPECT_FALSE(l.note(400, t0 + 1s).log);
  EXPECT_FALSE(l.note(900, t0 + 2s).log);
  EXPECT_FALSE(l.note(300, t0 + 3s).log);
  EXPECT_TRUE(l.pending());
  const auto r = l.flush(t0 + 6s);  // 卡住結束後第一個順利送出的幀（限頻窗已過）
  EXPECT_TRUE(r.log);
  EXPECT_EQ(r.count, 3u);
  EXPECT_EQ(r.max_ms, 900);
  EXPECT_FALSE(l.pending());
}

// 卡住之間的空檔：限頻窗沒到時留著，到了由 flush 收尾
TEST(BcastGuardStall, FlushWaitsForInterval) {
  bg::stall_log_t l;
  EXPECT_TRUE(l.note(150, t0).log);
  EXPECT_FALSE(l.note(400, t0 + 1s).log);
  EXPECT_FALSE(l.note(900, t0 + 2s).log);
  EXPECT_TRUE(l.pending());
  EXPECT_FALSE(l.flush(t0 + 2s + 100ms).log);  // 距上一行不到 5 秒：留著
  EXPECT_TRUE(l.pending());
  const auto r = l.flush(t0 + 5s);
  EXPECT_TRUE(r.log);
  EXPECT_EQ(r.count, 2u);
  EXPECT_EQ(r.max_ms, 900);
  EXPECT_FALSE(l.pending());
  EXPECT_FALSE(l.flush(t0 + 20s).log);

  // flush 也算一行：之後 5 秒內的卡住併進下一行
  EXPECT_FALSE(l.note(200, t0 + 6s).log);
  EXPECT_TRUE(l.note(200, t0 + 10s).log);
}

// 丟幀的一段：從沒卡過或上一段視窗已過才是新的一段；視窗內再卡住（限速中每幀都卡）算同一段
TEST(BcastGuardStale, EpisodeStarts) {
  EXPECT_TRUE(bg::stale_episode_starts(t0, bg::steady::time_point {}));
  const auto until = t0 + 1s;
  EXPECT_FALSE(bg::stale_episode_starts(t0 + 100ms, until));
  EXPECT_FALSE(bg::stale_episode_starts(t0 + 999ms, until));
  EXPECT_TRUE(bg::stale_episode_starts(t0 + 1s, until));
  EXPECT_TRUE(bg::stale_episode_starts(t0 + 5s, until));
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

// ── §VR-SEND-DEADLINE（R022）：VR 的幀被截斷之後的恢復規則 ────────────────

// 沒截斷過：永遠不要
TEST(BcastGuardVrCut, NoCutNoRequest) {
  bg::vr_cut_recovery_t c;
  for (int i = 0; i < 1000; ++i) {
    EXPECT_FALSE(c.on_frame_sent(false, {}, t0 + i * 11ms));
  }
}

// 正常情況：出口通了，client 收到下一張幀就回報 LOSS，主機照既有規則恢復 → 主機這邊不再多要一張 IDR
TEST(BcastGuardVrCut, ClientAsksFirst) {
  bg::vr_cut_recovery_t c;
  c.note_cut(t0);
  c.note_cut(t0 + 100ms);
  EXPECT_TRUE(c.pending());
  EXPECT_FALSE(c.on_frame_sent(false, {}, t0 + 200ms));
  const auto asked = t0 + 260ms;  // 一趟往返之後 LOSS 到了
  EXPECT_FALSE(c.on_frame_sent(false, asked, t0 + 270ms));
  EXPECT_FALSE(c.pending());
  for (int i = 0; i < 500; ++i) {
    EXPECT_FALSE(c.on_frame_sent(false, asked, t0 + 300ms + i * 11ms));
  }
}

// 截斷之前的要求不算數：那次恢復編在截斷的幀之前，涵蓋不到
TEST(BcastGuardVrCut, EarlierRequestDoesNotCount) {
  bg::vr_cut_recovery_t c;
  const auto asked = t0 + 5s;
  c.note_cut(t0 + 6s);
  EXPECT_FALSE(c.on_frame_sent(false, asked, t0 + 7s));
  EXPECT_TRUE(c.pending());
  EXPECT_TRUE(c.on_frame_sent(false, asked, t0 + 7s + bg::k_vr_recovery_wait));
}

// client 一直沒有要求（回報掉了、或沒發現）：截斷之後第一張送得出去的幀起滿 1 秒，主機要一次，而且只要一次
TEST(BcastGuardVrCut, HostAsksOnceWhenClientStaysSilent) {
  bg::vr_cut_recovery_t c;
  c.note_cut(t0);
  const auto first_ok = t0 + 3s;  // 出口塞了三秒才通
  EXPECT_FALSE(c.on_frame_sent(false, {}, first_ok)) << "從第一張送得出去的幀起算，不是從截斷起算";
  EXPECT_FALSE(c.on_frame_sent(false, {}, first_ok + bg::k_vr_recovery_wait - 1ms));
  EXPECT_TRUE(c.on_frame_sent(false, {}, first_ok + bg::k_vr_recovery_wait));
  EXPECT_FALSE(c.pending());
  EXPECT_FALSE(c.on_frame_sent(false, {}, first_ok + 60s));
}

// 卡卡停停：每次截斷都重新等，出口還不通的時候不會要 IDR（IDR 自己也會被截斷）
TEST(BcastGuardVrCut, RepeatedCutsRestartTheWait) {
  bg::vr_cut_recovery_t c;
  auto now = t0;
  for (int i = 0; i < 20; ++i) {
    c.note_cut(now);
    EXPECT_FALSE(c.on_frame_sent(false, {}, now + 10ms));
    EXPECT_FALSE(c.on_frame_sent(false, {}, now + 900ms));
    now += 950ms;
  }
  EXPECT_TRUE(c.pending());
}

// IDR 完整送出去了就是恢復：不再要
TEST(BcastGuardVrCut, IdrClears) {
  bg::vr_cut_recovery_t c;
  c.note_cut(t0);
  EXPECT_FALSE(c.on_frame_sent(true, {}, t0 + 50ms));
  EXPECT_FALSE(c.pending());
  EXPECT_FALSE(c.on_frame_sent(false, {}, t0 + 10s));
}

// 時間倒退：重新起算，不會提早要、也不會卡住
TEST(BcastGuardVrCut, ClockRewind) {
  bg::vr_cut_recovery_t c;
  c.note_cut(t0 + 100s);
  EXPECT_FALSE(c.on_frame_sent(false, {}, t0 + 101s));
  EXPECT_FALSE(c.on_frame_sent(false, {}, t0 + 50s));
  EXPECT_TRUE(c.on_frame_sent(false, {}, t0 + 50s + bg::k_vr_recovery_wait));
}

// ── §CTRL-BYE：client 主動結束串流的 ENet disconnect data 判斷 ─────────────

TEST(CtrlBye, MatchesMagic) {
  EXPECT_TRUE(bg::is_client_bye(bg::k_enet_bye_user));
  EXPECT_TRUE(bg::is_client_bye(0x56504C51u));
}

TEST(CtrlBye, RejectsZeroAndUnrelatedValues) {
  EXPECT_FALSE(bg::is_client_bye(0u));
  EXPECT_FALSE(bg::is_client_bye(1u));
  EXPECT_FALSE(bg::is_client_bye(0xFFFFFFFFu));
}

TEST(CtrlBye, RejectsSwappedAndNearValues) {
  EXPECT_FALSE(bg::is_client_bye(0x514C5056u));  // 位元組序顛倒
  EXPECT_FALSE(bg::is_client_bye(bg::k_enet_bye_user ^ 1u));
  EXPECT_FALSE(bg::is_client_bye(bg::k_enet_bye_user + 1u));
}

// ── §CTRL-BYE（第二條路）：VIPLE_CTRL_BYE_PTYPE 訊息驗證 ────────────────────

TEST(CtrlByeMsg, AcceptsEncryptedValidPayload) {
  EXPECT_EQ(bg::VIPLE_CTRL_BYE_PTYPE, 0x5513u);
  const uint8_t le_bye[4] = {0x51u, 0x4Cu, 0x50u, 0x56u};
  EXPECT_TRUE(bg::is_client_bye_msg(true, le_bye, sizeof(le_bye)));
  const uint8_t le_bye_extra[6] = {0x51u, 0x4Cu, 0x50u, 0x56u, 0x00u, 0x00u};
  EXPECT_TRUE(bg::is_client_bye_msg(true, le_bye_extra, sizeof(le_bye_extra)));
}

TEST(CtrlByeMsg, RejectsUnauthenticated) {
  const uint8_t le_bye[4] = {0x51u, 0x4Cu, 0x50u, 0x56u};
  EXPECT_FALSE(bg::is_client_bye_msg(false, le_bye, sizeof(le_bye)));
}

TEST(CtrlByeMsg, RejectsNullOrShortPayload) {
  const uint8_t le_bye[4] = {0x51u, 0x4Cu, 0x50u, 0x56u};
  EXPECT_FALSE(bg::is_client_bye_msg(true, nullptr, 4u));
  EXPECT_FALSE(bg::is_client_bye_msg(true, le_bye, 0u));
  EXPECT_FALSE(bg::is_client_bye_msg(true, le_bye, 1u));
  EXPECT_FALSE(bg::is_client_bye_msg(true, le_bye, 2u));
  EXPECT_FALSE(bg::is_client_bye_msg(true, le_bye, 3u));
}

TEST(CtrlByeMsg, RejectsWrongMagicOrEndian) {
  const uint8_t zero[4] = {0x00u, 0x00u, 0x00u, 0x00u};
  const uint8_t be_bye[4] = {0x56u, 0x50u, 0x4Cu, 0x51u};  // big-endian
  const uint8_t near_bye[4] = {0x50u, 0x4Cu, 0x50u, 0x56u};  // XOR 1
  EXPECT_FALSE(bg::is_client_bye_msg(true, zero, sizeof(zero)));
  EXPECT_FALSE(bg::is_client_bye_msg(true, be_bye, sizeof(be_bye)));
  EXPECT_FALSE(bg::is_client_bye_msg(true, near_bye, sizeof(near_bye)));
}
