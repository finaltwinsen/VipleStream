/**
 * @file tests/unit/test_vr_encode_offload.cpp
 * @brief §VR-ENC-OFFLOAD 單元測試：開關解析與前置判斷、中繼版面、輪替狀態機、退回判斷、百分位。
 *
 * 只 include 受測標頭與標準函式庫／googletest（不 include ../tests_common.h），
 * 可以脫離整個 server 單獨編譯執行。
 */
#include <gtest/gtest.h>

#ifdef _WIN32
  #include <windows.h>
#endif

#include <cstdint>
#include <string>
#include <src/vr/vr_encode_offload.h>

using namespace vr::encode_offload;

namespace {
  // 測試以小步驟直接操作狀態機，不用額外的模擬器。
}  // namespace

TEST(EncodeOffload, ConfigDefaultsAndKeys) {
  config_t c;
  EXPECT_FALSE(c.force.value_or(false));
  EXPECT_TRUE(c.mv_weak);  // encode_offload_mv 預設 1
  EXPECT_EQ(c.fail_after, 0);
  EXPECT_TRUE(c.parse("encode_offload", "1"));
  EXPECT_TRUE(c.force.value_or(false));
  EXPECT_TRUE(c.parse("encode_offload_mv", "0"));
  EXPECT_FALSE(c.mv_weak);
  EXPECT_TRUE(c.parse("encode_offload_mv", "1"));
  EXPECT_TRUE(c.mv_weak);
  EXPECT_TRUE(c.parse("encode_offload_fail_after", "12"));
  EXPECT_EQ(c.fail_after, 12);
  EXPECT_TRUE(c.parse("encode_offload_fail_after", "-3"));
  EXPECT_EQ(c.fail_after, 0);
  EXPECT_FALSE(c.parse("force", "1"));
  // 鍵不存在或值不是 1 時維持關閉
  config_t off;
  EXPECT_TRUE(off.parse("encode_offload", "0"));
  EXPECT_FALSE(off.force.value_or(false));
}

TEST(EncodeOffload, FailAfterCountsFromOne) {
  config_t c;
  c.fail_after = 3;
  EXPECT_FALSE(c.inject_failure(0));
  EXPECT_FALSE(c.inject_failure(1));
  EXPECT_FALSE(c.inject_failure(2));
  EXPECT_TRUE(c.inject_failure(3));
  EXPECT_FALSE(c.inject_failure(4));
  c.fail_after = 0;
  EXPECT_FALSE(c.inject_failure(1));
}

TEST(EncodeOffload, GateRequiresClientOnAndTwoCards) {
  EXPECT_TRUE(gate(true, true, true, 2, false).ok);
  EXPECT_FALSE(gate(false, true, true, 2, false).ok);
  EXPECT_FALSE(gate(true, false, true, 2, false).ok);  // auto/off 不走 offload
  EXPECT_FALSE(gate(true, true, false, 2, false).ok);
  EXPECT_FALSE(gate(true, true, true, 1, false).ok);
  const gate_t p010 = gate(true, true, true, 2, true);
  EXPECT_FALSE(p010.ok);
  EXPECT_NE(std::string(p010.reason).find("P010"), std::string::npos);
}

TEST(EncodeOffload, LayoutSizesAndResolutionChange) {
  const layout_t a = make_layout(2160, 2160, 2176, 2176);
  ASSERT_TRUE(a.ok);
  EXPECT_EQ(a.rows, 3240u);
  EXPECT_EQ(a.pitch, 2176u);
  EXPECT_EQ(a.y_bytes, static_cast<uint64_t>(2176) * 2160);
  EXPECT_EQ(a.uv_bytes, static_cast<uint64_t>(2176) * 1080);
  EXPECT_EQ(a.slot_bytes, static_cast<uint64_t>(2176) * 3240);

  // 兩邊 pitch 不同：中繼取大的再對齊 16
  const layout_t b = make_layout(1920, 1080, 2048, 1920);
  ASSERT_TRUE(b.ok);
  EXPECT_EQ(b.pitch, 2048u);
  EXPECT_EQ(b.rows, 1620u);
  EXPECT_EQ(b.slot_bytes, static_cast<uint64_t>(2048) * 1620);

  // 換解析度：重新 configure 會換世代、舊版面作廢，之前拿的格子也不沿用
  staging_ring_t ring;
  ASSERT_TRUE(ring.configure(a));
  const int old_slot = ring.acquire(1);
  ASSERT_GE(old_slot, 0);
  const uint64_t old_gen = ring.generation;
  ASSERT_TRUE(ring.configure(b));
  EXPECT_GT(ring.generation, old_gen);
  EXPECT_EQ(ring.layout.slot_bytes, b.slot_bytes);
  EXPECT_EQ(ring.in_flight(), 0);
  // 新矩陣第一格從 0 開始、frame 是新的一幀
  EXPECT_EQ(ring.acquire(2), 0);
  EXPECT_EQ(ring.slots[0].frame, 2u);

  // 壞版面
  EXPECT_FALSE(make_layout(0, 1080, 0, 0).ok);
  EXPECT_FALSE(make_layout(1921, 1080, 0, 0).ok);  // 奇數寬
  EXPECT_FALSE(make_layout(1920, 1079, 0, 0).ok);  // 奇數高
  EXPECT_FALSE(make_layout(1920, 1080, 1000, 2048).ok);  // pitch < width
}

TEST(EncodeOffload, RingRotationAndNoOverwrite) {
  staging_ring_t ring;
  ASSERT_TRUE(ring.configure(make_layout(2160, 2160, 2176, 2176)));
  const int s0 = ring.acquire(1);
  ASSERT_EQ(s0, 0);
  EXPECT_EQ(ring.slots[0].state, ring_slot_t::state_e::filling);
  // 還在填第 0 格時拿下一格：輪到第 1 格，不是蓋掉第 0 格
  const int s1 = ring.acquire(2);
  ASSERT_EQ(s1, 1);
  EXPECT_TRUE(ring.mark_filled(s0));
  EXPECT_TRUE(ring.begin_move(s0));
  // 第 0 格在搬、第 1 格也在填：兩格都忙，第三幀要等（回 -1，不可重用）
  EXPECT_EQ(ring.acquire(3), -1);
  EXPECT_EQ(ring.backpressure, 1u);
  EXPECT_EQ(ring.slots[0].frame, 1u);
  EXPECT_EQ(ring.slots[1].frame, 2u);
  // 搬完才釋放，之後第 0 格才可用
  EXPECT_TRUE(ring.finish_move(s0));
  EXPECT_EQ(ring.slots[0].state, ring_slot_t::state_e::free);
  EXPECT_EQ(ring.acquire(3), 0);
  EXPECT_EQ(ring.slots[0].frame, 3u);
}

TEST(EncodeOffload, TransferSlowerThanEncode) {
  // 搬運比編碼慢：兩格都還在搬（強卡→中繼→第二張卡）時第三幀就要等，不可蓋掉還在搬的格子；
  // 等第一格搬完才輪回第 0 格，第 1 格仍是第 2 幀的內容。
  staging_ring_t ring;
  ASSERT_TRUE(ring.configure(make_layout(2160, 2160, 2176, 2176)));
  const int s0 = ring.acquire(1);
  ASSERT_EQ(s0, 0);
  ASSERT_TRUE(ring.mark_filled(s0));
  ASSERT_TRUE(ring.begin_move(s0));
  const int s1 = ring.acquire(2);
  ASSERT_EQ(s1, 1);
  ASSERT_TRUE(ring.mark_filled(s1));
  ASSERT_TRUE(ring.begin_move(s1));
  // 第二張卡的編碼就算已經做完（比搬運快），中繼格仍佔著
  EXPECT_EQ(ring.acquire(3), -1);
  EXPECT_EQ(ring.backpressure, 1u);
  EXPECT_EQ(ring.slots[0].frame, 1u);
  EXPECT_EQ(ring.slots[1].frame, 2u);
  ASSERT_TRUE(ring.finish_move(s0));
  const int s2 = ring.acquire(3);
  EXPECT_EQ(s2, 0);
  EXPECT_EQ(ring.slots[0].frame, 3u);
  EXPECT_EQ(ring.slots[1].frame, 2u);  // 第 1 格沒被動到
  ASSERT_TRUE(ring.finish_move(s1));
  EXPECT_EQ(ring.released, 2u);
}

TEST(EncodeOffload, EncodeSlowerThanTransfer) {
  // 編碼比搬運慢：中繼很快釋放、每幀輪流用兩格，第二張卡還在編第 1 幀時後面的搬運照樣前進，
  // 但每次搬完才交出格子，編碼讀到的永遠是完整內容。
  staging_ring_t ring;
  ASSERT_TRUE(ring.configure(make_layout(2160, 2160, 2176, 2176)));
  bool encode_still_pending = true;  // 模擬第二張卡編碼遠比搬運慢
  for (uint64_t frame = 1; frame <= 30; ++frame) {
    const int slot = ring.acquire(frame);
    ASSERT_GE(slot, 0);
    EXPECT_EQ(slot, static_cast<int>(frame % 2 == 1 ? 0 : 1));  // 交替
    ASSERT_TRUE(ring.mark_filled(slot));
    ASSERT_TRUE(ring.begin_move(slot));
    ASSERT_TRUE(ring.finish_move(slot));
    if (frame == 30) {
      EXPECT_TRUE(encode_still_pending);
    }
  }
  encode_still_pending = false;
  EXPECT_EQ(ring.acquired, 30u);
  EXPECT_EQ(ring.released, 30u);
  EXPECT_EQ(ring.failed, 0u);
  EXPECT_EQ(ring.backpressure, 0u);
  EXPECT_EQ(ring.in_flight(), 0);
  EXPECT_EQ(ring.slots[0].state, ring_slot_t::state_e::free);
  EXPECT_EQ(ring.slots[1].state, ring_slot_t::state_e::free);
}

TEST(EncodeOffload, MidwayFailureBlocksSlotUntilReset) {
  staging_ring_t ring;
  ASSERT_TRUE(ring.configure(make_layout(2160, 2160, 2176, 2176)));
  const int s0 = ring.acquire(1);
  ASSERT_EQ(s0, 0);
  EXPECT_TRUE(ring.mark_filled(s0));
  EXPECT_TRUE(ring.begin_move(s0));
  EXPECT_TRUE(ring.mark_failed(s0));
  EXPECT_EQ(ring.failed, 1u);
  EXPECT_EQ(ring.slots[0].state, ring_slot_t::state_e::failed);
  // 失敗的格子不可被下一幀拿去用
  const int s1 = ring.acquire(2);
  EXPECT_EQ(s1, 1);
  EXPECT_EQ(ring.acquire(3), -1);  // 剩下第 0 格 failed、第 1 格 filling
  // 退回強卡後重開編碼器：reset 清掉失敗與在途格子，世代前進
  const uint64_t gen = ring.generation;
  ring.reset_encoder();
  EXPECT_GT(ring.generation, gen);
  EXPECT_EQ(ring.in_flight(), 0);
  EXPECT_EQ(ring.acquire(4), 0);
}

TEST(EncodeOffload, EncoderReopenKeepsCounters) {
  staging_ring_t ring;
  ASSERT_TRUE(ring.configure(make_layout(1920, 1080, 2048, 2048)));
  const int s = ring.acquire(1);
  ASSERT_EQ(s, 0);
  ASSERT_TRUE(ring.mark_filled(s));
  ASSERT_TRUE(ring.begin_move(s));
  ASSERT_TRUE(ring.finish_move(s));
  const uint64_t acq = ring.acquired;
  const uint64_t rel = ring.released;
  // 重開編碼器：不能帶著半途的狀態，但統計要留著給 10 秒那一行
  const int s2 = ring.acquire(2);
  ASSERT_EQ(s2, 1);
  ASSERT_TRUE(ring.mark_filled(s2));
  ring.reset_encoder();
  EXPECT_EQ(ring.acquired, acq + 1);
  EXPECT_EQ(ring.released, rel);
  EXPECT_EQ(ring.in_flight(), 0);
  EXPECT_EQ(ring.acquire(3), 0);
}

TEST(EncodeOffload, StageTimeout) {
  EXPECT_FALSE(exceeded_timeout(12.0));
  EXPECT_TRUE(exceeded_timeout(251.0));
  EXPECT_TRUE(exceeded_timeout(100.0, 99.5));
  const auto d = decide_fallback(failure_e::timeout, false, true);
  EXPECT_TRUE(d.fallback);
  EXPECT_STREQ(d.reason, "second GPU timed out");
}

TEST(EncodeOffload, FallbackDecisionOncePerSession) {
  EXPECT_FALSE(decide_fallback(failure_e::none, false, true).fallback);
  const auto d = decide_fallback(failure_e::weak_encode, false, true);
  EXPECT_TRUE(d.fallback);
  EXPECT_TRUE(d.disable_offload);
  EXPECT_STREQ(d.reason, "second GPU encode failed");
  // 同一場已經退過：不再試
  const auto again = decide_fallback(failure_e::copy_to_weak, true, true);
  EXPECT_FALSE(again.fallback);
  EXPECT_FALSE(again.disable_offload);
  // 不在 offload 路徑上不會觸發
  EXPECT_FALSE(decide_fallback(failure_e::weak_open, false, false).fallback);
  EXPECT_STREQ(failure_name(failure_e::copy_to_staging), "copy to staging failed");
  EXPECT_STREQ(failure_name(failure_e::copy_to_weak), "copy to second GPU failed");
  EXPECT_STREQ(failure_name(failure_e::timeout), "second GPU timed out");
  EXPECT_STREQ(failure_name(failure_e::weak_motion), "second GPU motion estimate failed");
}

TEST(EncodeOffload, Percentiles) {
  samples_t s;
  EXPECT_EQ(s.p50(), -1.0);
  for (int i = 1; i <= 100; ++i) {
    s.add(static_cast<double>(i));
  }
  EXPECT_EQ(s.size(), 100u);
  EXPECT_DOUBLE_EQ(s.p50(), 50.0);
  EXPECT_DOUBLE_EQ(s.p95(), 95.0);
  s.add(-1.0);  // 負值不算
  EXPECT_EQ(s.size(), 100u);
  s.clear();
  s.add(4.0);
  s.add(1.0);
  s.add(3.0);
  s.add(2.0);
  EXPECT_DOUBLE_EQ(s.p50(), 2.0);
  EXPECT_DOUBLE_EQ(s.p95(), 4.0);
}
