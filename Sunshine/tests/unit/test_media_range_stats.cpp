/**
 * @file tests/unit/test_media_range_stats.cpp
 * @brief §MEDIA-RANGE-TIMING：主機分享影片的 Range 讀檔、送出與段間隔彙整（src/media_range_stats.h）。
 */
#include <gtest/gtest.h>

#include <src/media_range_stats.h>

using namespace media_range_stats;

TEST(MediaRangeStatsTest, EmptyWindowHasNoLineStats) {
  const summary_t s = summarize({}, std::nullopt);
  EXPECT_EQ(s.segments, 0u);
  EXPECT_EQ(s.bytes, 0u);
  EXPECT_EQ(s.gaps, 0u);
  EXPECT_EQ(s.span_ms, 0);
}

TEST(MediaRangeStatsTest, SortsByRequestOrderAndAggregates) {
  // 第 2 段先完成也照 req_ms 排；第 1 段送完 1000，第 2 段 900 就來要（重疊 0 間隔）
  std::vector<segment_t> w {
      {.req_ms = 900, .open_ms = 1, .read_ms = 40, .send_ms = 300, .send_done_ms = 1200, .bytes = 1000, .ok = true},
      {.req_ms = 100, .open_ms = 3, .read_ms = 80, .send_ms = 900, .send_done_ms = 1000, .bytes = 2000, .ok = true},
      {.req_ms = 1500, .open_ms = 1, .read_ms = 20, .send_ms = 100, .send_done_ms = 1600, .bytes = 500, .ok = false},
  };
  const summary_t s = summarize(w, std::nullopt);
  EXPECT_EQ(s.segments, 3u);
  EXPECT_EQ(s.bytes, 3500u);
  EXPECT_EQ(s.errors, 1u);
  EXPECT_EQ(s.span_ms, 1500);  // 100 .. 1600
  EXPECT_DOUBLE_EQ(s.open_avg_ms, 5.0 / 3.0);
  EXPECT_EQ(s.open_max_ms, 3);
  EXPECT_DOUBLE_EQ(s.read_avg_ms, 140.0 / 3.0);
  EXPECT_EQ(s.read_max_ms, 80);
  EXPECT_DOUBLE_EQ(s.send_avg_ms, 1300.0 / 3.0);
  EXPECT_EQ(s.send_max_ms, 900);
  // 間隔：seg1(100)->seg2(900, prev done 1000)=overlap；seg2->seg3(1500 - 1200)=300
  EXPECT_EQ(s.gaps, 2u);
  EXPECT_EQ(s.overlap, 1u);
  EXPECT_DOUBLE_EQ(s.gap_avg_ms, 300.0);
  EXPECT_EQ(s.gap_max_ms, 300);
}

TEST(MediaRangeStatsTest, GapAcrossWindowUsesPreviousSegment) {
  segment_t prev {.req_ms = 100, .send_done_ms = 1000, .bytes = 100, .ok = true};
  std::vector<segment_t> w {
      {.req_ms = 1250, .open_ms = 2, .read_ms = 10, .send_ms = 50, .send_done_ms = 1300, .bytes = 100, .ok = true},
  };
  const summary_t s = summarize(w, prev);
  EXPECT_EQ(s.gaps, 1u);
  EXPECT_DOUBLE_EQ(s.gap_avg_ms, 250.0);
  EXPECT_EQ(s.gap_max_ms, 250);
  EXPECT_EQ(s.overlap, 0u);

  // 跨視窗的重疊也算 overlap、間隔 0
  prev.send_done_ms = 1400;
  const summary_t o = summarize(w, prev);
  EXPECT_EQ(o.gaps, 1u);
  EXPECT_EQ(o.overlap, 1u);
  EXPECT_EQ(o.gap_max_ms, 0);
  EXPECT_DOUBLE_EQ(o.gap_avg_ms, 0.0);
}

TEST(MediaRangeStatsTest, FormatLineHasNoPathAndAllFields) {
  segment_t a {.req_ms = 0, .open_ms = 1, .read_ms = 42, .send_ms = 200, .send_done_ms = 500, .bytes = 8000000, .ok = true};
  segment_t b {.req_ms = 600, .open_ms = 0, .read_ms = 10, .send_ms = 100, .send_done_ms = 700, .bytes = 4000000, .ok = true};
  const summary_t s = summarize({a, b}, std::nullopt);
  const std::string line = format_line(7, "eof", s);
  EXPECT_NE(line.find("[VIPLE-MEDIA-RANGE] play=#7 end=eof segs=2 bytes=12000000 spanMs=700"), std::string::npos);
  EXPECT_NE(line.find("openMs avg=0.5 max=1 readMs avg=26.0 max=42 sendMs avg=150.0 max=200 gapMs avg=100.0 max=100 gaps=1 overlap=0 errors=0"), std::string::npos);
  EXPECT_EQ(line.find('/'), std::string::npos);
  EXPECT_EQ(line.find('\\'), std::string::npos);
}
