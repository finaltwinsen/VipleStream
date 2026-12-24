/**
 * @file tests/unit/test_host_stall.cpp
 * @brief §HOST-STALL：主機逐幀分段落點與停頓判定（src/host_stall.h，header-only）。
 */
#include "../tests_common.h"

#include <src/host_stall.h>

namespace hs = host_stall;

namespace {
  constexpr std::int64_t k_144p_period = hs::frame_period_ns(144, 0, 1);  // 6.94 ms
  constexpr std::int64_t k_ms = 1'000'000;

  /// 一張正常的 144 Hz 影格（各段都在 1 ms 上下）
  hs::frame_record_t make_frame(std::int64_t idx, std::int64_t present_ns, std::int64_t period_ns = k_144p_period) {
    hs::frame_record_t r;
    r.frame_index = idx;
    r.new_image = true;
    r.period_ns = period_ns;
    r.present_ns = present_ns;
    r.ready_ns = present_ns + 1 * k_ms;
    r.convert_end_ns = r.ready_ns + 500 * 1000;
    r.encode_start_ns = r.convert_end_ns + 100 * 1000;
    r.encode_end_ns = r.encode_start_ns + 4 * k_ms;
    r.pop_ns = r.encode_end_ns + 200 * 1000;
    r.first_send_ns = r.pop_ns + 800 * 1000;
    r.send_end_ns = r.first_send_ns + 1500 * 1000;
    return r;
  }

  /// 從某一段的結束時間點起，把 cur 後面的時間點都往後推 delay_ns
  void delay_from(hs::frame_record_t &r, hs::stage_e stage, std::int64_t delay_ns) {
    switch (stage) {
      case hs::stage_e::capture:
        r.ready_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::convert:
        r.convert_end_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::pre_encode:
        r.encode_start_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::encode:
        r.encode_end_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::queue:
        r.pop_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::packetize:
        r.first_send_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::send:
        r.send_end_ns += delay_ns;
        break;
      default:
        break;
    }
  }
}  // namespace

// 144 Hz 正常相鄰兩張（間隔 6.94 ms）不算停頓
TEST(HostStallClassify, NormalFrameGapIsNotStall) {
  const auto p = make_frame(100, 1'000 * k_ms);
  const auto c = make_frame(101, p.present_ns + k_144p_period);
  const auto v = hs::classify(p, c);
  EXPECT_FALSE(v.stall);
  EXPECT_EQ(v.stage, hs::stage_e::none);
}

// 每個階段卡 50 ms 都能歸到正確那一段（present 時間照常，只有下游變晚）
TEST(HostStallClassify, AttributesEveryStage) {
  const struct {
    hs::stage_e stage;
    const char *name;
  } cases[] = {
    {hs::stage_e::capture, "capture"},
    {hs::stage_e::convert, "convert"},
    {hs::stage_e::pre_encode, "pre_encode"},
    {hs::stage_e::encode, "encode"},
    {hs::stage_e::queue, "queue"},
    {hs::stage_e::packetize, "packetize"},
    {hs::stage_e::send, "send"},
  };
  for (const auto &c : cases) {
    const auto prev = make_frame(10, 1'000 * k_ms);
    auto cur = make_frame(11, prev.present_ns + k_144p_period);
    delay_from(cur, c.stage, 50 * k_ms);
    const auto v = hs::classify(prev, cur);
    ASSERT_TRUE(v.stall) << c.name;
    EXPECT_EQ(v.stage, c.stage) << c.name;
    EXPECT_GT(v.gap_ns, 50 * k_ms);
  }
}

// 30 ms 門檻是嚴格大於：剛好 30 ms 不算，多 1 ns 才算
TEST(HostStallClassify, ThirtyMsIsStrictThreshold) {
  const auto prev = make_frame(20, 2'000 * k_ms);
  auto cur = make_frame(21, prev.present_ns + k_144p_period);
  delay_from(cur, hs::stage_e::send, 30 * k_ms - k_144p_period);
  EXPECT_FALSE(hs::classify(prev, cur).stall);

  delay_from(cur, hs::stage_e::send, 1);
  const auto v = hs::classify(prev, cur);
  ASSERT_TRUE(v.stall);
  EXPECT_EQ(v.stage, hs::stage_e::send);
  EXPECT_EQ(v.limit_ns, 30 * k_ms);
}

// 低幀率時 3 個影格週期蓋過 30 ms：25 fps 一格 40 ms、三個週期 120 ms，100 ms 的間隔不算，121 ms 才算
TEST(HostStallClassify, ThreePeriodsDominateAtLowFps) {
  constexpr std::int64_t period = 40 * k_ms;
  const auto prev = make_frame(30, 3'000 * k_ms, period);
  auto cur = make_frame(31, prev.present_ns + period, period);
  delay_from(cur, hs::stage_e::encode, 60 * k_ms);  // send_end 間隔 = 40 + 60 = 100 ms < 120 ms
  EXPECT_FALSE(hs::classify(prev, cur).stall);

  delay_from(cur, hs::stage_e::encode, 21 * k_ms);  // 121 ms > 120 ms
  const auto v = hs::classify(prev, cur);
  ASSERT_TRUE(v.stall);
  EXPECT_EQ(v.stage, hs::stage_e::encode);
  EXPECT_EQ(v.limit_ns, 120 * k_ms);
}

// 半速（分頻後週期 13.9 ms、3 個週期 41.7 ms）：41 ms 超過 30 ms 但沒超過三個週期，不報；45 ms 才報
TEST(HostStallClassify, HalfRateUsesOutputPeriod) {
  constexpr std::int64_t period = 13'888'889;
  const auto prev = make_frame(40, 4'000 * k_ms, period);
  auto cur = make_frame(41, prev.present_ns + period, period);
  delay_from(cur, hs::stage_e::encode, 45 * k_ms - period);  // 間隔 45 ms
  const auto v = hs::classify(prev, cur);
  ASSERT_TRUE(v.stall);
  EXPECT_EQ(v.stage, hs::stage_e::encode);
  EXPECT_EQ(v.limit_ns, 3 * period);

  auto small = make_frame(41, prev.present_ns + period, period);
  delay_from(small, hs::stage_e::encode, 41 * k_ms - period);  // 41 ms < 3*period
  EXPECT_FALSE(hs::classify(prev, small).stall);
}

// 畫面本來就沒有更新：present 本身晚 50 ms（遊戲載入／內容停頓）不算主機管線停頓
TEST(HostStallClassify, ContentPauseIsNotHostStall) {
  const auto prev = make_frame(55, 5'500 * k_ms);
  const auto cur = make_frame(56, prev.present_ns + 50 * k_ms);
  EXPECT_FALSE(hs::classify(prev, cur).stall);

  // 載入中畫面前進很慢（present 晚 35 ms）加上送出一點抖動（2 ms）也不算
  auto slow_loading = make_frame(56, prev.present_ns + 35 * k_ms);
  delay_from(slow_loading, hs::stage_e::send, 2 * k_ms);
  EXPECT_FALSE(hs::classify(prev, slow_loading).stall);

  // 內容慢 29 ms（未超過 30 ms 門檻）再加 2 ms 送出抖動：仍不算主機停頓
  const auto prev2 = make_frame(57, 5'600 * k_ms);
  auto borderline = make_frame(58, prev2.present_ns + 29 * k_ms);
  delay_from(borderline, hs::stage_e::send, 2 * k_ms);
  EXPECT_FALSE(hs::classify(prev2, borderline).stall);

  // 真的主機段晚 50 ms 即使畫面同時慢了一點（10 ms）也要報
  const auto prev3 = make_frame(59, 5'700 * k_ms);
  auto mixed = make_frame(60, prev3.present_ns + 10 * k_ms);
  delay_from(mixed, hs::stage_e::encode, 50 * k_ms);
  const auto v = hs::classify(prev3, mixed);
  ASSERT_TRUE(v.stall);
  EXPECT_EQ(v.stage, hs::stage_e::encode);
}

// 重複幀（沒有新影像）不跟任何一格配對，也不能讓前後兩張新影格跨過它配對
TEST(HostStallClassify, RepeatedOrOldFrameNeverCounts) {
  const auto prev = make_frame(60, 6'000 * k_ms);
  auto repeated = make_frame(61, prev.present_ns + k_144p_period);
  repeated.new_image = false;
  repeated.send_end_ns += 100 * k_ms;
  EXPECT_FALSE(hs::classify(prev, repeated).stall);
  EXPECT_FALSE(hs::classify(repeated, prev).stall);

  // 重複幀占了 f=61，下一個新影格是 f=62（幀號不連續）
  auto after_repeat = make_frame(62, prev.present_ns + 2 * k_144p_period);
  delay_from(after_repeat, hs::stage_e::encode, 50 * k_ms);
  EXPECT_FALSE(hs::classify(prev, after_repeat).stall);
}

// 時間倒退或缺少送完時間都不報
TEST(HostStallClassify, MissingOrBackwardTimesDoNotStall) {
  auto prev = make_frame(70, 7'000 * k_ms);
  auto cur = make_frame(71, prev.present_ns + k_144p_period);
  delay_from(cur, hs::stage_e::encode, 50 * k_ms);
  auto no_send = cur;
  no_send.send_end_ns = 0;
  EXPECT_FALSE(hs::classify(prev, no_send).stall);
  EXPECT_FALSE(hs::classify(cur, prev).stall);
}

// 缺少 ready／convert 邊界（廣播端退回封包自帶時間戳）時，不能確定是不是停在那兩段：回報不確定與可能範圍
TEST(HostStallClassify, MissingEarlyBoundariesMakesStageUncertain) {
  const auto prev = make_frame(80, 8'000 * k_ms);
  auto cur = make_frame(81, prev.present_ns + k_144p_period);
  delay_from(cur, hs::stage_e::encode, 50 * k_ms);
  auto stripped_prev = prev;
  auto stripped_cur = cur;
  stripped_prev.convert_end_ns = stripped_prev.ready_ns = 0;
  stripped_cur.convert_end_ns = stripped_cur.ready_ns = 0;
  const auto v = hs::classify(stripped_prev, stripped_cur);
  ASSERT_TRUE(v.stall);
  EXPECT_TRUE(v.uncertain);
  EXPECT_EQ(v.stage, hs::stage_e::none);
  EXPECT_EQ(v.stage_first, hs::stage_e::capture);
  EXPECT_EQ(v.stage_last, hs::stage_e::encode);
}

// 只有 ready 與 convert 缺、但 encode_start 邊界先超標：可能範圍到 pre_encode
TEST(HostStallClassify, MissingCaptureAndConvertRangeEndsAtFirstDelayedBoundary) {
  const auto prev = make_frame(90, 9'000 * k_ms);
  auto cur = make_frame(91, prev.present_ns + k_144p_period);
  delay_from(cur, hs::stage_e::convert, 50 * k_ms);
  auto p2 = prev;
  auto c2 = cur;
  // 這裡保留 encode_start 等後面時間點會一起被 delay_from 推晚；只去掉 ready／convert
  p2.ready_ns = p2.convert_end_ns = 0;
  c2.ready_ns = c2.convert_end_ns = 0;
  const auto v = hs::classify(p2, c2);
  ASSERT_TRUE(v.stall);
  ASSERT_TRUE(v.uncertain);
  EXPECT_EQ(v.stage, hs::stage_e::none);
  EXPECT_EQ(v.stage_first, hs::stage_e::capture);
  EXPECT_EQ(v.stage_last, hs::stage_e::pre_encode);
}

// 廣播端退回封包時間戳（PyroWave 等只有 present／pop／送完）：缺到 queue 之前的全部邊界，範圍要涵蓋整段
TEST(HostStallClassify, FallbackPacketWithoutEncodeTimesReportsWideRange) {
  const auto prev = make_frame(100, 10'000 * k_ms);
  auto cur = make_frame(101, prev.present_ns + k_144p_period);
  delay_from(cur, hs::stage_e::encode, 50 * k_ms);
  auto p2 = prev;
  auto c2 = cur;
  p2.ready_ns = p2.convert_end_ns = p2.encode_start_ns = p2.encode_end_ns = 0;
  c2.ready_ns = c2.convert_end_ns = c2.encode_start_ns = c2.encode_end_ns = 0;
  const auto v = hs::classify(p2, c2);
  ASSERT_TRUE(v.stall);
  ASSERT_TRUE(v.uncertain);
  EXPECT_EQ(v.stage_first, hs::stage_e::capture);
  EXPECT_EQ(v.stage_last, hs::stage_e::queue);
}

// 前面時間點齊全、第一個超標的邊界已確定，之後缺資料不影響歸屬
TEST(HostStallClassify, MissingLaterBoundaryDoesNotMakeEarlierStageUncertain) {
  const auto prev = make_frame(110, 11'000 * k_ms);
  auto cur = make_frame(111, prev.present_ns + k_144p_period);
  delay_from(cur, hs::stage_e::capture, 50 * k_ms);
  auto p2 = prev;
  auto c2 = cur;
  p2.convert_end_ns = p2.encode_start_ns = 0;
  c2.convert_end_ns = c2.encode_start_ns = 0;
  const auto v = hs::classify(p2, c2);
  ASSERT_TRUE(v.stall);
  EXPECT_FALSE(v.uncertain);
  EXPECT_EQ(v.stage, hs::stage_e::capture);
  EXPECT_EQ(v.stage_first, hs::stage_e::capture);
  EXPECT_EQ(v.stage_last, hs::stage_e::capture);
}

// 每場最多印 20 行，總數仍累計；第 21 次以後不再印
TEST(HostStallGate, CapsPrintedLinesAndKeepsTotal) {
  hs::recorder_t rec;
  for (int i = 0; i <= 25; ++i) {
    auto r = make_frame(i, 10'000 * k_ms + i * k_144p_period);
    if (i > 0) {
      delay_from(r, hs::stage_e::capture, i * 50 * k_ms);
    }
    const auto obs = rec.observe(r);
    if (i == 0) {
      EXPECT_FALSE(obs.stall);
    } else {
      EXPECT_TRUE(obs.stall);
      EXPECT_EQ(obs.print, i <= 20);
      if (i <= 20) {
        EXPECT_EQ(obs.line_number, (std::uint32_t) i);
      }
    }
  }
  EXPECT_EQ(rec.frames_observed(), 26u);
  EXPECT_EQ(rec.total_stalls(), 25u);
  EXPECT_EQ(rec.printed_lines(), 20u);
}

// observe：重複幀會打斷相鄰鏈；reset_chain 後下一張重新起算
TEST(HostStallObserve, DuplicateAndResetBreakChain) {
  hs::recorder_t rec;
  const auto normal = make_frame(1, 11'000 * k_ms);
  auto stalled = make_frame(2, normal.present_ns + k_144p_period);
  delay_from(stalled, hs::stage_e::encode, 50 * k_ms);
  EXPECT_FALSE(rec.observe(normal).stall);
  EXPECT_TRUE(rec.observe(stalled).stall);

  rec.reset_chain();
  auto after_reset = make_frame(3, stalled.present_ns + k_144p_period);
  delay_from(after_reset, hs::stage_e::encode, 50 * k_ms);
  EXPECT_FALSE(rec.observe(after_reset).stall);  // 前一個被 reset 清掉了

  auto dup = make_frame(4, after_reset.present_ns + k_144p_period);
  dup.new_image = false;
  EXPECT_FALSE(rec.observe(dup).stall);
  auto first_after_dup = make_frame(5, dup.present_ns + k_144p_period);
  EXPECT_FALSE(rec.observe(first_after_dup).stall);  // 重複幀把上一張清掉了
  auto next = make_frame(6, first_after_dup.present_ns + k_144p_period);
  delay_from(next, hs::stage_e::encode, 50 * k_ms);
  EXPECT_TRUE(rec.observe(next).stall);  // 連續兩張新影格恢復判定
}

// 環狀緩衝：依幀號讀回發布的時間點；被同槽新影格覆寫後舊幀號查不到
TEST(HostStallRing, PublishLoadAndOverwrite) {
  hs::recorder_t rec;
  rec.publish(5, 1, 2, 3, 4, 5, 6, 900, hs::k_flag_new_image);
  hs::recorder_t::encode_values_t v;
  ASSERT_TRUE(rec.load_encode(5, v));
  EXPECT_EQ(v.present_ns, 1);
  EXPECT_EQ(v.ready_ns, 2);
  EXPECT_EQ(v.convert_end_ns, 3);
  EXPECT_EQ(v.encode_start_ns, 4);
  EXPECT_EQ(v.encode_end_ns, 5);
  EXPECT_EQ(v.period_ns, 6);
  EXPECT_EQ(v.applied_kbps, 900);
  EXPECT_EQ(v.flags, hs::k_flag_new_image);
  EXPECT_FALSE(rec.load_encode(6, v));

  const std::int64_t wrapped = 5 + (std::int64_t) hs::k_ring_slots;
  rec.publish(wrapped, 7, 8, 9, 10, 11, 12, 800, hs::k_flag_bitrate_changed);
  EXPECT_FALSE(rec.load_encode(5, v));
  ASSERT_TRUE(rec.load_encode(wrapped, v));
  EXPECT_EQ(v.present_ns, 7);
  EXPECT_EQ(v.applied_kbps, 800);
  EXPECT_EQ(v.flags, hs::k_flag_bitrate_changed);
}

// 算圖比例事件：第一次建立基準不算變動，序號真的變了才加 epoch
TEST(HostStallRscale, BaselineThenEpochOnChange) {
  hs::recorder_t rec;
  EXPECT_EQ(rec.rscale_epoch(), 0u);
  rec.note_rscale_seq(4);
  EXPECT_EQ(rec.rscale_epoch(), 0u);
  rec.note_rscale_seq(4);
  EXPECT_EQ(rec.rscale_epoch(), 0u);
  rec.note_rscale_seq(5);
  EXPECT_EQ(rec.rscale_epoch(), 1u);
  rec.note_rscale_seq(5);
  EXPECT_EQ(rec.rscale_epoch(), 1u);
  rec.note_rscale_seq(6);
  EXPECT_EQ(rec.rscale_epoch(), 2u);
}

// 週期換算：144 Hz、59.94 fps、半速分頻
TEST(HostStallPeriod, FramePeriodMath) {
  EXPECT_EQ(hs::frame_period_ns(144, 0, 1), 6944444);
  EXPECT_EQ(hs::frame_period_ns(60, 5994, 1), 16683350);
  EXPECT_EQ(hs::frame_period_ns(144, 0, 2), 13888888);
  EXPECT_EQ(hs::frame_period_ns(0, 0, 1), 0);
}
