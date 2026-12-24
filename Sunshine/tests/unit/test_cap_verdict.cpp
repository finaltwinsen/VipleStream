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

// §SRV-CAP-PORTAL（CachyOS 實測，KWin 虛擬螢幕＋PipeWire、事件驅動）：場次第一個視窗與「靜止→有動畫」的視窗，
// 只有十幾張新畫面，其中幾張 convert 12–15 ms，p95 就超過幀間隔 90％；編碼執行緒 10 秒只忙約 0.4 秒，不是編碼慢
TEST(CapVerdict, SparseSlowFramesAreNotEncodeSlow) {
  // copied=17 dup=8 convert p95=12.48 encode p95=3.08 fps=2.6
  EXPECT_EQ(classify(win(60, 17, 8, 25, 15.56, true)), verdict_e::content_slow);
  // copied=14 dup=9 convert p95=14.19 encode p95=2.03 fps=2.0（靜止 30 秒後恢復動畫）
  EXPECT_EQ(classify(win(60, 14, 9, 23, 16.22, true)), verdict_e::content_slow);
  // 非事件驅動也一樣：張數少、有重複幀＝新畫面不足
  EXPECT_EQ(classify(win(60, 20, 30, 50, 16.0, false)), verdict_e::content_slow);
  // 忙滿的門檻：60 fps、10 秒視窗要 張數×p95 ≥ 5000 ms
  EXPECT_EQ(classify(win(60, 313, 0, 313, 16.0, true)), verdict_e::encode_slow);
  EXPECT_EQ(classify(win(60, 312, 0, 312, 16.0, true)), verdict_e::content_slow);
}

// §SRV-CAP-PORTAL：畫面靜止時事件驅動的擷取一張新畫面都沒有，server 每秒重送一張（最低 1 fps）。
// 實測 copied=0 dup=10 fps=1.0：新畫面不足、不是主機的錯（content_slow），也不是 host_stall
TEST(CapVerdict, EventDrivenStaticScreenIsContentSlow) {
  EXPECT_EQ(classify(win(60, 0, 10, 10, 1.9, true)), verdict_e::content_slow);
  EXPECT_EQ(classify(win(30, 0, 10, 10, 1.9, true)), verdict_e::content_slow);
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

// §REVIEW-1224 P4v-1：30 秒 60 fps 裡停 6 次 9～17 ms，p95 完全看不出來
TEST(CapVerdict, StallsShowWhatP95Hides) {
  std::vector<double> ms(1800, 2.4);
  for (int i = 0; i < 6; ++i) {
    ms[100 + i * 250] = 9.0 + i * 1.6;
  }
  std::sort(ms.begin(), ms.end());
  EXPECT_DOUBLE_EQ(ms[static_cast<std::size_t>(0.95 * 1799 + 0.5)], 2.4);
  const auto s = stalls(ms, 2.4 + stall_ms);
  EXPECT_EQ(s.count, 6u);
  EXPECT_DOUBLE_EQ(s.max_ms, 17.0);
}

// 關鍵幀不算；剛好在門檻上不算；同樣的值有好幾張時只扣掉關鍵幀那幾張
TEST(CapVerdict, StallsSkipKeyFrames) {
  const std::vector<double> ms {2.0, 2.1, 6.0, 8.0, 8.0, 12.0, 30.0};
  EXPECT_EQ(stalls(ms, 6.0).count, 4u);
  const std::vector<double> keys {2.0, 8.0, 30.0};
  const auto s = stalls(ms, 6.0, keys);
  EXPECT_EQ(s.count, 2u);
  EXPECT_DOUBLE_EQ(s.max_ms, 12.0);
  EXPECT_EQ(stalls(ms, 6.0, ms).count, 0u);
  EXPECT_DOUBLE_EQ(stalls(ms, 6.0, ms).max_ms, 0.0);
  EXPECT_EQ(stalls(ms, 40.0).count, 0u);
  EXPECT_EQ(stalls({}, 4.0).count, 0u);
}

TEST(CapVerdict, LogMerging) {
  using enum verdict_e;
  EXPECT_TRUE(log_now(unknown, ok, 10.0));  // 第一個視窗
  EXPECT_FALSE(log_now(ok, ok, 10.0));
  EXPECT_FALSE(log_now(ok, ok, 20.1));
  EXPECT_TRUE(log_now(ok, ok, 30.1));
  EXPECT_TRUE(log_now(ok, content_slow, 10.0));  // 判定變了
  EXPECT_FALSE(log_now(content_slow, content_slow, 10.0));
  EXPECT_TRUE(log_now(encode_slow, encode_slow, 10.0));  // 主機的問題每個視窗都印
  EXPECT_TRUE(log_now(host_stall, host_stall, 10.0));
}
