/**
 * @file tests/unit/test_portal_output_watch.cpp
 * @brief §PORTAL-RESIZE：串流途中螢幕改解析度，什麼時候重建 portal 擷取。
 */
#include "../tests_common.h"

#include <src/platform/linux/portal_output_watch.h>

using namespace portal_output_watch;
using namespace std::chrono_literals;

TEST(PortalOutputWatch, SameShapeSmallerKeepsStreaming) {
  EXPECT_FALSE(needs_rebuild({1920, 1080}, {1920, 1080}));
  EXPECT_FALSE(needs_rebuild({1920, 1080}, {1280, 720}));
  EXPECT_FALSE(needs_rebuild({1920, 1080}, {1366, 768}));  // 16:9 取整
  EXPECT_FALSE(needs_rebuild({3840, 2160}, {1920, 1080}));
}

TEST(PortalOutputWatch, OtherShapeOrLargerRebuilds) {
  EXPECT_TRUE(needs_rebuild({1920, 1080}, {1280, 960}));  // 4:3 會被拉寬
  EXPECT_TRUE(needs_rebuild({1920, 1080}, {1680, 1050}));  // 16:10
  EXPECT_TRUE(needs_rebuild({1280, 960}, {1280, 720}));  // 換回來也一樣
  EXPECT_TRUE(needs_rebuild({1280, 720}, {1920, 1080}));  // 不重建就一直是糊的
  EXPECT_TRUE(needs_rebuild({1920, 1080}, {1080, 1920}));  // 轉向
}

TEST(PortalOutputWatch, UnknownSizeIsIgnored) {
  EXPECT_FALSE(needs_rebuild({0, 0}, {1920, 1080}));
  EXPECT_FALSE(needs_rebuild({1920, 1080}, {0, 0}));
}

TEST(PortalOutputWatch, WaitsUntilTheModeSettles) {
  settle_t s;
  const clock::time_point t0 {10s};
  const extent_t cap {1920, 1080};
  EXPECT_FALSE(s.feed(t0, cap, cap));
  EXPECT_FALSE(s.feed(t0 + 1s, cap, {1024, 768}));
  EXPECT_FALSE(s.feed(t0 + 1300ms, cap, {1280, 960}));  // 又換一次：重新等
  EXPECT_FALSE(s.feed(t0 + 1600ms, cap, {1280, 960}));
  EXPECT_TRUE(s.feed(t0 + 1700ms, cap, {1280, 960}));
}

TEST(PortalOutputWatch, BriefSwitchAndBackDoesNothing) {
  settle_t s;
  const clock::time_point t0 {10s};
  const extent_t cap {1920, 1080};
  EXPECT_FALSE(s.feed(t0, cap, cap));
  EXPECT_FALSE(s.feed(t0 + 100ms, cap, {1024, 768}));
  EXPECT_FALSE(s.feed(t0 + 300ms, cap, cap));
  EXPECT_FALSE(s.feed(t0 + 5s, cap, cap));
}
