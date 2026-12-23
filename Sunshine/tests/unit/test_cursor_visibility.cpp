/**
 * @file tests/unit/test_cursor_visibility.cpp
 * @brief §BROWSER-CURSOR：游標有沒有被程式藏起來的判斷與遲滯（src/cursor_visibility.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_cursor_visibility（只依賴這個標頭）。
 */
#include "../tests_common.h"

#include <src/cursor_visibility.h>

#include <vector>

using namespace cursor_visibility;

TEST(CursorVisibility, WireValues) {
  EXPECT_EQ(static_cast<int>(state_e::unknown), 0);
  EXPECT_EQ(static_cast<int>(state_e::shown), 1);
  EXPECT_EQ(static_cast<int>(state_e::hidden), 2);
}

TEST(CursorVisibility, Windows) {
  EXPECT_EQ(from_windows(true, 1, true, false), sample_e::shown);
  EXPECT_EQ(from_windows(true, 0, true, true), sample_e::hidden);
  EXPECT_EQ(from_windows(true, 1, false, true), sample_e::hidden);  // SetCursor(NULL)
  EXPECT_EQ(from_windows(true, 0, false, false), sample_e::unknown);  // 沒接滑鼠，從來沒有游標
  EXPECT_EQ(from_windows(true, 2, true, true), sample_e::keep);  // 觸控
  EXPECT_EQ(from_windows(false, 1, true, true), sample_e::unknown);
}

TEST(CursorVisibility, BlankImage) {
  std::vector<std::uint32_t> px(12, 0x00FFFFFF);  // 4x3，最後一欄不屬於游標
  EXPECT_TRUE(blank_argb(px.data(), 3, 3, 4));
  px[3] = 0xFF000000;
  EXPECT_TRUE(blank_argb(px.data(), 3, 3, 4));
  px[10] = 0x01000000;
  EXPECT_FALSE(blank_argb(px.data(), 3, 3, 4));
  EXPECT_TRUE(blank_argb(px.data(), 0, 0, 0));
  const unsigned long x11[2] {0x00123456UL, 0x80000000UL};  // XFixes 的像素是 long
  EXPECT_TRUE(blank_argb(x11, 1, 1, 1));
  EXPECT_FALSE(blank_argb(x11, 2, 1, 2));
}

TEST(CursorVisibility, PublishedGoesStale) {
  published_t p;
  EXPECT_EQ(p.load(5000), sample_e::unknown);
  p.store(true, 5000);
  EXPECT_EQ(p.load(4999), sample_e::shown);  // 另一條執行緒剛好寫在讀時鐘之後
  EXPECT_EQ(p.load(5000 + published_t::stale_ms), sample_e::shown);
  EXPECT_EQ(p.load(5001 + published_t::stale_ms), sample_e::unknown);
  p.store(false, 9000);
  EXPECT_EQ(p.load(9010), sample_e::hidden);
}

namespace {
  /// 每 50 ms 餵一個，回傳送出去的狀態
  std::vector<state_e> run(tracker_t &t, std::uint64_t &now, sample_e s, int times) {
    std::vector<state_e> out;
    for (int i = 0; i < times; ++i, now += 50) {
      if (const auto c = t.step(s, now)) {
        out.push_back(*c);
      }
    }
    return out;
  }

  using states = std::vector<state_e>;
}  // namespace

TEST(CursorVisibility, HiddenNeedsTimeShownDoesNot) {
  tracker_t t;
  std::uint64_t now = 1000;
  EXPECT_EQ(run(t, now, sample_e::shown, 3), states {state_e::shown});
  EXPECT_EQ(run(t, now, sample_e::hidden, 6), states {});  // 0～250 ms
  EXPECT_EQ(run(t, now, sample_e::hidden, 1), states {state_e::hidden});
  EXPECT_EQ(run(t, now, sample_e::hidden, 20), states {});
  EXPECT_EQ(run(t, now, sample_e::shown, 1), states {state_e::shown});
}

TEST(CursorVisibility, FlickerIsIgnored) {
  tracker_t t;
  std::uint64_t now = 1000;
  run(t, now, sample_e::shown, 1);
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(run(t, now, sample_e::hidden, 4), states {});
    EXPECT_EQ(run(t, now, sample_e::shown, 1), states {});
  }
}

TEST(CursorVisibility, UnknownIsReportedOnceAndSlowly) {
  tracker_t t;
  std::uint64_t now = 1000;
  EXPECT_EQ(run(t, now, sample_e::unknown, 20), states {});
  EXPECT_EQ(run(t, now, sample_e::unknown, 40), states {state_e::unknown});  // 第一個結論也要送
  EXPECT_EQ(run(t, now, sample_e::shown, 1), states {state_e::shown});
  EXPECT_EQ(run(t, now, sample_e::unknown, 10), states {});  // 換桌面的那一下
  EXPECT_EQ(run(t, now, sample_e::shown, 1), states {});
  EXPECT_EQ(run(t, now, sample_e::unknown, 30), states {state_e::unknown});
}

TEST(CursorVisibility, KeepChangesNothing) {
  tracker_t t;
  std::uint64_t now = 1000;
  EXPECT_EQ(run(t, now, sample_e::keep, 100), states {});
  EXPECT_EQ(run(t, now, sample_e::hidden, 7), states {state_e::hidden});
  EXPECT_EQ(run(t, now, sample_e::keep, 100), states {});
}
