/**
 * @file tests/linux_vr/test_bfail.cpp
 * @brief §DUAL-BFAIL：第二張卡中途壞掉時 layer 的決策（tools/linux_vr/dualgpu/viple_layer_bfail.h）與重連排程。純邏輯，不碰 GPU。
 */
#include "tools/linux_vr/dualgpu/viple_layer_bfail.h"
#include "tools/linux_vr/dualgpu/viple_layer_ring_policy.h"

#include <cstring>
#include <gtest/gtest.h>
#include <vector>

namespace ipc = viple_vr_ipc;

namespace {
  constexpr uint64_t kMs = 1000000ull;
  constexpr uint64_t kLimit = 30000 * kMs;

  // 一段一段等，直到不是 Keep。回傳等了多久（毫秒）
  uint64_t run(BWaitClock &c, bool a_done, BWaitAct &act, uint64_t slice = kBWaitSliceNs) {
    uint64_t t = 0;
    do {
      act = c.step(slice, a_done, kLimit);
      t += slice;
    } while (act == BWaitAct::Keep && t < 10 * kLimit);
    return t / kMs;
  }
}  // namespace

TEST(LayerBFail, OnlyStuckOrLostMeansDoNotWait) {
  EXPECT_FALSE(b_fault_dead(BFault::None));
  EXPECT_FALSE(b_fault_dead(BFault::NoMemory));  // 還活著：照常等它做完
  EXPECT_TRUE(b_fault_dead(BFault::Hung));
  EXPECT_TRUE(b_fault_dead(BFault::Lost));
}

TEST(LayerBFail, ReasonCodes) {
  EXPECT_EQ(b_fault_reason(BFault::NoMemory, false), ipc::DegradeReason::SecondGpuNoMemory);
  EXPECT_EQ(b_fault_reason(BFault::Hung, false), ipc::DegradeReason::SecondGpuStalled);
  EXPECT_EQ(b_fault_reason(BFault::Lost, false), ipc::DegradeReason::SecondGpuFailed);
  // 注入過的一律 DevInjected：server 靠它不留失敗紀錄
  for (BFault f : {BFault::NoMemory, BFault::Hung, BFault::Lost}) EXPECT_EQ(b_fault_reason(f, true), ipc::DegradeReason::DevInjected);
  for (uint32_t r : {7u, 8u, 9u}) {
    EXPECT_TRUE(ipc::degrade_reason_second_gpu(r));
    EXPECT_STRNE(ipc::degrade_reason_name(r), "unknown");
    EXPECT_LT(r, 0x80u);  // NOTICE 6 的 0x80 起是 host 自己的判斷
  }
  for (uint32_t r : {0u, 1u, 4u, 5u, 6u, 10u, 0x80u}) EXPECT_FALSE(ipc::degrade_reason_second_gpu(r));
}

TEST(LayerBFail, HungAfterThreeSecondsOnceTheFirstGpuIsDone) {
  BWaitClock c;
  BWaitAct act;
  EXPECT_EQ(run(c, true, act), 3000u);
  EXPECT_EQ(act, BWaitAct::Hung);
}

TEST(LayerBFail, NotHungWhileTheFirstGpuIsStillBusy) {
  // 第一張卡也沒做完：等到上限為止，不怪第二張卡
  BWaitClock c;
  BWaitAct act;
  EXPECT_EQ(run(c, false, act), 30000u);
  EXPECT_EQ(act, BWaitAct::Limit);
  // 第一張卡 9 秒才做完（§DUAL-SHARED 的上限是 10 秒）：從那時起才算
  BWaitClock d;
  for (int i = 0; i < 180; i++) ASSERT_EQ(d.step(kBWaitSliceNs, false, kLimit), BWaitAct::Keep);
  EXPECT_EQ(run(d, true, act), 3000u);
  EXPECT_EQ(act, BWaitAct::Hung);
}

TEST(LayerBFail, SuspendedMachineIsNotAHang) {
  // 電腦睡了兩小時：一段等回來隔了 7200 秒，只能算兩段
  BWaitClock c;
  EXPECT_EQ(c.step(7200000 * kMs, true, kLimit), BWaitAct::Keep);
  EXPECT_EQ(c.stuck_ns, 2 * kBWaitSliceNs);
}

TEST(LayerBFail, StopGateHoldsFramesRecordedBeforeTheStop) {
  SplitStopGate g;
  EXPECT_FALSE(g.hold(true, 1 * kMs));  // 沒停過分眼：從來不擋
  g.arm(100 * kMs);
  EXPECT_TRUE(g.hold(true, 100 * kMs));  // 停的那一幀
  EXPECT_TRUE(g.hold(true, 107 * kMs));  // 已經先錄好的下一幀
  EXPECT_FALSE(g.hold(false, 114 * kMs));  // 全部重新錄過：送
  EXPECT_EQ(g.held, 2u);
  EXPECT_FALSE(g.timed_out);
  EXPECT_FALSE(g.hold(true, 121 * kMs));  // 放行之後不再擋
}

TEST(LayerBFail, StopGateGivesUpOnBuffersThatAreNeverRecordedAgain) {
  SplitStopGate g;
  g.arm(1000 * kMs);
  uint64_t t = 1000 * kMs;
  uint32_t held = 0;
  while (g.hold(true, t) && held < 1000) held++, t += 10 * kMs;
  EXPECT_TRUE(g.timed_out);
  EXPECT_EQ(t, 1000 * kMs + kStopGateMaxNs);
  EXPECT_EQ(g.held, held);
  EXPECT_FALSE(g.hold(true, t + kMs));
}

TEST(LayerBFail, StopGateIsNotOpenedByAHitch) {
  // 停分眼之後第一幀晚 600 ms 才來（載入、編譯 pipeline）：它一樣是舊的，不可以放行
  SplitStopGate g;
  g.arm(0);
  EXPECT_TRUE(g.hold(true, 600 * kMs));
  EXPECT_FALSE(g.timed_out);
  EXPECT_TRUE(g.hold(true, 1250 * kMs));  // 每幀停 650 ms，先錄好的下一幀也是舊的
  EXPECT_FALSE(g.hold(false, 1900 * kMs));
  EXPECT_EQ(g.held, 2u);
  EXPECT_FALSE(g.timed_out);
  // 停在載入畫面：停分眼 2 秒後才有第一個擷取幀，時間從那一幀起算
  g.arm(1);
  for (uint32_t i = 0; i < kStopGateMinHeld + 5; i++) EXPECT_TRUE(g.hold(true, 2000 * kMs + i * 11 * kMs)) << i;
  // 一直很慢而且 command buffer 從不重錄：擋滿幀數就放行，不會永遠沒有畫面
  g.arm(1);
  uint32_t held = 0;
  while (g.hold(true, (held + 1) * 650 * kMs) && held < 1000) held++;
  EXPECT_EQ(held, kStopGateMinHeld);
  EXPECT_TRUE(g.timed_out);
}

TEST(LayerBFail, StopGateReportsOncePerStop) {
  SplitStopGate g;
  EXPECT_FALSE(g.report);
  g.arm(0);  // 時間是 0 也算停過
  EXPECT_TRUE(g.report);
  g.report = false;
  g.hold(false, kMs);
  EXPECT_FALSE(g.report);
}

TEST(LayerBFail, ReconnectRightAwayAfterAPlannedStop) {
  const MpCapResetPolicy p = mp_cap_reset_policy(MpCapResetKind::SplitStop);
  EXPECT_EQ(p.reconnect_delay_ns, 0u);
  EXPECT_FALSE(p.count_disconnect);
  EXPECT_EQ(mp_reconnect_retry_delay_ns(MpCapResetKind::SplitStop, 1), 0u);
  EXPECT_EQ(mp_reconnect_retry_delay_ns(MpCapResetKind::SplitStop, kMpPlannedRebuildImmediateRetries + 1), kMpCapReconnectDelayNs);
  // 既有的兩種不變
  EXPECT_EQ(mp_cap_reset_policy(MpCapResetKind::Disconnect).reconnect_delay_ns, kMpCapReconnectDelayNs);
  EXPECT_TRUE(mp_cap_reset_policy(MpCapResetKind::Disconnect).count_disconnect);
  EXPECT_EQ(mp_cap_reset_policy(MpCapResetKind::PlannedRebuild).reconnect_delay_ns, 0u);
  EXPECT_EQ(mp_reconnect_retry_delay_ns(MpCapResetKind::Disconnect, 0), kMpCapReconnectDelayNs);
  EXPECT_STRNE(mp_cap_connect_reason_name(MpCapResetKind::SplitStop, 1), mp_cap_connect_reason_name(MpCapResetKind::PlannedRebuild, 1));
  EXPECT_STREQ(mp_cap_connect_reason_name(MpCapResetKind::SplitStop, 0), mp_cap_connect_reason_name(MpCapResetKind::Disconnect, 0));
}

TEST(LayerBFail, ParseCommand) {
  ipc::LayerCommand out {};
  const ipc::LayerCommand stop = ipc::make_layer_command(ipc::LayerCmd::StopSplit, ipc::DegradeReason::DevInjected, 3, "dev");
  EXPECT_EQ(layer_cmd_parse(&stop, sizeof stop, out), LayerCmdAct::StopSplit);
  EXPECT_EQ(out.seq, 3u);
  EXPECT_EQ(out.reason, (uint32_t) ipc::DegradeReason::DevInjected);
  const ipc::LayerCommand verify = ipc::make_layer_command(ipc::LayerCmd::VerifyNow, ipc::DegradeReason::Unknown, 4, nullptr);
  EXPECT_EQ(layer_cmd_parse(&verify, sizeof verify, out), LayerCmdAct::VerifyNow);
  // 比較新的 server 的命令：認得格式、不認得內容
  ipc::LayerCommand m = stop;
  m.cmd = 77;
  EXPECT_EQ(layer_cmd_parse(&m, sizeof m, out), LayerCmdAct::Unknown);
  m.cmd = (uint32_t) ipc::LayerCmd::None;
  EXPECT_EQ(layer_cmd_parse(&m, sizeof m, out), LayerCmdAct::Unknown);
  // 半則、太長、別的訊息、別的版本、垃圾
  EXPECT_EQ(layer_cmd_parse(&stop, sizeof stop - 1, out), LayerCmdAct::Bad);
  EXPECT_EQ(layer_cmd_parse(&stop, 4, out), LayerCmdAct::Bad);
  EXPECT_EQ(layer_cmd_parse(nullptr, 0, out), LayerCmdAct::Bad);
  std::vector<unsigned char> longer(512);
  std::memcpy(longer.data(), &stop, sizeof stop);
  EXPECT_EQ(layer_cmd_parse(longer.data(), longer.size(), out), LayerCmdAct::Bad);
  m = stop;
  m.h.version = ipc::kVersion + 1;
  ipc::Decode why = ipc::Decode::Ok;
  EXPECT_EQ(layer_cmd_parse(&m, sizeof m, out, &why), LayerCmdAct::Bad);
  EXPECT_EQ(why, ipc::Decode::VersionMismatch);
  const ipc::LayerReport rep = ipc::make_layer_report(ipc::LayerState::DualDegraded, ipc::DegradeReason::Unsupported, 1, "");
  EXPECT_EQ(layer_cmd_parse(&rep, sizeof rep, out), LayerCmdAct::Bad);
}

TEST(LayerBFail, ParseDevFault) {
  EXPECT_EQ(dev_fault_parse(nullptr).kind, DevFault::None);
  EXPECT_EQ(dev_fault_parse("").kind, DevFault::None);
  EXPECT_EQ(dev_fault_parse("blos:5").kind, DevFault::None);
  EXPECT_EQ(dev_fault_parse("blostx:5").kind, DevFault::None);
  EXPECT_EQ(dev_fault_parse("stopcmd:5").kind, DevFault::None);  // server 那一邊的
  struct {
    const char *s;
    DevFault k;
    uint32_t secs;
  } const t[] = {{"degrade:15", DevFault::Degrade, 15}, {"stall", DevFault::Stall, 10}, {"blost:0", DevFault::BLost, 0}, {"bhang:3", DevFault::BHang, 3}, {"balloc:-4", DevFault::BAlloc, 0}};
  for (auto &x : t) {
    EXPECT_EQ(dev_fault_parse(x.s).kind, x.k) << x.s;
    EXPECT_EQ(dev_fault_parse(x.s).secs, x.secs) << x.s;
  }
}
