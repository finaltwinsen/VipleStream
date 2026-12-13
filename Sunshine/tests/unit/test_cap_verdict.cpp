/**
 * @file tests/unit/test_cap_verdict.cpp
 * @brief §SRV-LIMIT：2D 擷取／編碼 10 秒統計判定的單元測試（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/cap_verdict.h>

using namespace cap_verdict;

namespace {
  input_t win(int fps, std::uint32_t copied, std::uint32_t dup, std::uint32_t encoded, double busy, bool ev) {
    input_t in;
    in.window_s = 10.0;
    in.target_fps = fps;
    in.copied = copied;
    in.dup = dup;
    in.encoded = encoded;
    in.busy_p95_ms = busy;
    in.event_driven = ev;
    return in;
  }
}  // namespace

// .226 實測（Windows DDA，1080p60 REMNANT）：copied=601 dup=0 encodeMs p95=2.41 fps=60.0
TEST(CapVerdict, WindowsFullRateIsOk) {
  EXPECT_EQ(classify(win(60, 601, 0, 601, 2.42, false)), verdict_e::ok);
}

// .226 實測（--fps 240，遊戲約 180 fps）：copied=1811 dup=581 fps=239.2 → 新畫面不夠但重複幀補滿
TEST(CapVerdict, WindowsDupFilledIsOkDup) {
  EXPECT_EQ(classify(win(240, 1811, 581, 2392, 2.67, false)), verdict_e::ok_dup);
}

// 匿名 log 的 Linux host（事件驅動）：client 收 42 fps、host 延遲 2.5 ms、dups≈0 → 新畫面不足
TEST(CapVerdict, EventDrivenLowContentIsContentSlow) {
  EXPECT_EQ(classify(win(60, 420, 3, 423, 2.5, true)), verdict_e::content_slow);
  EXPECT_EQ(classify(win(30, 232, 0, 232, 3.0, true)), verdict_e::content_slow);
}

// 單張 convert＋encode 超過幀間隔 90％：編碼跟不上（事件驅動與否都一樣）
TEST(CapVerdict, SlowEncodeIsEncodeSlow) {
  EXPECT_EQ(classify(win(60, 600, 0, 430, 16.0, false)), verdict_e::encode_slow);
  EXPECT_EQ(classify(win(60, 430, 0, 430, 15.1, true)), verdict_e::encode_slow);
  // 剛好在門檻下（60 fps 幀間隔 16.67 ms，90％＝15.0 ms）不算
  EXPECT_EQ(classify(win(60, 430, 0, 430, 14.9, true)), verdict_e::content_slow);
}

// 非事件驅動、編碼很快、又沒有重複幀，送出卻不足：編碼迴圈被卡住
TEST(CapVerdict, NonEventDrivenNoDupShortfallIsHostStall) {
  EXPECT_EQ(classify(win(60, 420, 0, 420, 2.5, false)), verdict_e::host_stall);
  // 有重複幀但仍不足（補不滿）＝新畫面不足
  EXPECT_EQ(classify(win(60, 300, 120, 420, 2.5, false)), verdict_e::content_slow);
}

// 送出夠、新畫面也夠才是 ok；剛好 90％ 算夠
TEST(CapVerdict, ThresholdAtNinetyPercent) {
  EXPECT_EQ(classify(win(60, 540, 0, 540, 2.0, true)), verdict_e::ok);
  EXPECT_EQ(classify(win(60, 539, 0, 539, 2.0, true)), verdict_e::content_slow);
}

TEST(CapVerdict, ShortWindowOrBadTargetIsUnknown) {
  input_t in = win(60, 0, 0, 0, 0, true);
  in.window_s = 1.0;
  EXPECT_EQ(classify(in), verdict_e::unknown);
  EXPECT_EQ(classify(win(0, 600, 0, 600, 2.0, false)), verdict_e::unknown);
}

TEST(CapVerdict, Names) {
  EXPECT_STREQ(name(verdict_e::content_slow), "content_slow");
  EXPECT_STREQ(name(verdict_e::encode_slow), "encode_slow");
  EXPECT_STREQ(name(verdict_e::host_stall), "host_stall");
  EXPECT_STREQ(name(verdict_e::ok_dup), "ok_dup");
  EXPECT_STREQ(name(verdict_e::ok), "ok");
  EXPECT_STREQ(name(verdict_e::unknown), "unknown");
}

TEST(CapVerdict, WireScaling) {
  EXPECT_EQ(fps_x10(423, 10.0), 423);
  EXPECT_EQ(fps_x10(601, 10.0), 601);
  EXPECT_EQ(fps_x10(10, 0.0), 0);
  EXPECT_EQ(fps_x10(4'000'000, 10.0), 65535);
  EXPECT_EQ(ms_x10(2.41), 24);
  EXPECT_EQ(ms_x10(-1.0), 0);
  EXPECT_EQ(ms_x10(1e9), 65535);
}
