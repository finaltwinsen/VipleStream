/**
 * @file tests/unit/test_loopback_host.cpp
 * @brief §REVIEW-1223 R3-L2：Host 標頭是不是本機（src/loopback_host.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_loopback_host（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/loopback_host.h>

using loopback_host::matches;

TEST(LoopbackHost, LocalToolsMatch) {
  EXPECT_TRUE(matches("127.0.0.1:47989"));
  EXPECT_TRUE(matches("127.0.0.1"));
  EXPECT_TRUE(matches("localhost"));
  EXPECT_TRUE(matches("LocalHost:47989"));
  EXPECT_TRUE(matches("[::1]:47989"));
  EXPECT_TRUE(matches("[::1]"));
  EXPECT_TRUE(matches(" 127.0.0.1:47989\t"));
}

TEST(LoopbackHost, OtherNamesDoNot) {
  EXPECT_FALSE(matches(""));
  EXPECT_FALSE(matches("  "));
  EXPECT_FALSE(matches("example.com:47989"));
  EXPECT_FALSE(matches("localhost.example.com"));
  EXPECT_FALSE(matches("127.0.0.1.example.com:47989"));
  EXPECT_FALSE(matches("localhost."));
  EXPECT_FALSE(matches("[::1"));
  EXPECT_FALSE(matches("[::1]x"));
  EXPECT_FALSE(matches("127.0.0.1:47989@example.com"));
  EXPECT_FALSE(matches("192.0.2.5:47989"));
}
