/**
 * @file tests/unit/test_log_filter.cpp
 * @brief §REVIEW-1224 P12-3：/api/logs?level=fatal 只回 Fatal 的紀錄。
 */
#include <src/log_filter.h>

#include <gtest/gtest.h>

#include <sstream>
#include <string>

namespace {
  std::string fatal(const std::string &text, std::size_t max = 64 * 1024) {
    std::istringstream in(text);
    return log_filter::fatal_records(in, max);
  }
}  // namespace

TEST(LogFilter, KeepsOnlyFatalRecords) {
  EXPECT_EQ(fatal("[2026-12-24 01:02:03.456]: Info: start\r\n"
                  "[2026-12-24 01:02:03.457]: Fatal: no encoder\r\n"
                  "[2026-12-24 01:02:03.458]: Error: not Fatal: this one\r\n"
                  "[2026-12-24 01:02:03.459]: Fatal: no display\n"),
            "[2026-12-24 01:02:03.457]: Fatal: no encoder\n"
            "[2026-12-24 01:02:03.459]: Fatal: no display\n");
  EXPECT_EQ(fatal(""), "");
  EXPECT_EQ(fatal("[2026-12-24 01:02:03.456]: Info: ok\n"), "");
}

TEST(LogFilter, KeepsFollowingLinesOfTheSameRecord) {
  EXPECT_EQ(fatal("[2026-12-24 01:02:03.457]: Fatal: first\n"
                  "second line\n"
                  "[tag] third\n"
                  "[2026-12-24 01:02:03.458]: Info: other\n"
                  "not part of it\n"),
            "[2026-12-24 01:02:03.457]: Fatal: first\nsecond line\n[tag] third\n");
}

TEST(LogFilter, LimitsTheReply) {
  std::string text;
  for (int i = 0; i < 1000; i++) {
    text += "[2026-12-24 01:02:03.457]: Fatal: again and again\n";
  }
  const auto r = fatal(text, 4096);
  EXPECT_EQ(r.size(), 4096u);
  EXPECT_EQ(r.rfind("[2026-12-24 01:02:03.457]: Fatal: again", 0), 0u);  // 留最前面的
}

TEST(LogFilter, ShortAndOddLines) {
  EXPECT_FALSE(log_filter::starts_record(""));
  EXPECT_FALSE(log_filter::starts_record("[2026-12-24]"));
  EXPECT_FALSE(log_filter::starts_record("xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"));
  EXPECT_TRUE(log_filter::starts_record("[2026-12-24 01:02:03.456]: "));
}
