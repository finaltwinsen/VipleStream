/**
 * @file tests/unit/test_display_mode_pick.cpp
 * @brief Test src/display_mode_pick.h（§H.4-SNAP：要求的模式不在顯示器的模式表時挑哪一個）
 *        與 src/platform/windows/dup_retry.h（桌面複製的重試間隔）。兩個都是純標頭。
 */
#include "../tests_common.h"

#include <src/display_mode_pick.h>
#include <src/platform/windows/dup_retry.h>
#include <vector>

namespace {
  using display_mode_pick::describe;
  using display_mode_pick::entry_t;
  using display_mode_pick::fallback_e;
  using display_mode_pick::next_fallback;
  using display_mode_pick::pick;

  // 虛擬顯示器常見的模式表：沒有 1280x720，更新率沒有 30 與 72。
  std::vector<entry_t> vdd_modes() {
    std::vector<entry_t> v;
    for (const auto hz : {60u, 90u, 120u, 144u, 165u, 244u}) {
      v.push_back({1920, 1080, hz});
      v.push_back({2560, 1440, hz});
      v.push_back({3840, 2160, hz});
    }
    v.push_back({1600, 900, 60});
    v.push_back({1366, 768, 60});
    v.push_back({1280, 800, 60});
    v.push_back({1280, 800, 120});
    return v;
  }
}  // namespace

TEST(DisplayModePick, ExactModeIsLeftAlone) {
  const auto p = pick(vdd_modes(), 2560, 1440, 120.0);
  EXPECT_TRUE(p.found);
  EXPECT_FALSE(p.resolution_changed);
  EXPECT_FALSE(p.refresh_changed);
  EXPECT_EQ(p.width, 2560u);
  EXPECT_EQ(p.height, 1440u);
}

TEST(DisplayModePick, FractionalRefreshCountsAsPresent) {
  // 59.94 對 60：差不到 1 Hz，不改（原值照舊交給系統）
  const auto p = pick(vdd_modes(), 1920, 1080, 59.94);
  EXPECT_TRUE(p.found);
  EXPECT_FALSE(p.refresh_changed);
  EXPECT_EQ(p.hz, 60u);
}

TEST(DisplayModePick, RefreshSnapsUpToNextAvailable) {
  // §FRUC-HZ-MULT：先取整數倍。72 → 144（不是 90：90 Hz 抓 72 fps 每 4 張重複一張）、30 → 60、20 → 60
  auto p = pick(vdd_modes(), 2560, 1440, 72.0);
  EXPECT_FALSE(p.resolution_changed);
  EXPECT_TRUE(p.refresh_changed);
  EXPECT_EQ(p.hz, 144u);

  p = pick(vdd_modes(), 2560, 1440, 30.0);
  EXPECT_TRUE(p.refresh_changed);
  EXPECT_EQ(p.hz, 60u);

  p = pick(vdd_modes(), 2560, 1440, 20.0);
  EXPECT_EQ(p.hz, 60u);
}

TEST(DisplayModePick, RefreshPrefersSmallestIntegerMultiple) {
  // 45 → 90（不是 60）；小數要求 71.93 → 144（差 1 Hz 內算整數倍）
  EXPECT_EQ(pick(vdd_modes(), 1920, 1080, 45.0).hz, 90u);
  EXPECT_EQ(pick(vdd_modes(), 1920, 1080, 71.93).hz, 144u);
  // 沒有整數倍時照舊取 ≥ 要求值的最小者：50 → 60
  EXPECT_EQ(pick(vdd_modes(), 1920, 1080, 50.0).hz, 60u);
  // 1280x800 只有 60 與 120：要求 40 → 120（3 倍）比 60（1.5 倍）好
  EXPECT_EQ(pick(vdd_modes(), 1280, 800, 40.0).hz, 120u);
}

TEST(DisplayModePick, RefreshAboveTableTakesHighest) {
  const auto p = pick(vdd_modes(), 1920, 1080, 360.0);
  EXPECT_TRUE(p.refresh_changed);
  EXPECT_EQ(p.hz, 244u);
}

TEST(DisplayModePick, MissingResolutionTakesNearestAndSnapsRefresh) {
  // 1280x720@30 不在表裡 → 1600x900（剛好 16:9、比要求大的裡面最接近的；1366x768 不是剛好的 16:9），更新率 30 → 60
  const auto p = pick(vdd_modes(), 1280, 720, 30.0);
  EXPECT_TRUE(p.found);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_EQ(p.width, 1600u);
  EXPECT_EQ(p.height, 900u);
  EXPECT_TRUE(p.refresh_changed);
  EXPECT_EQ(p.hz, 60u);
}

TEST(DisplayModePick, ExactAspectLargerModeBeatsNearlySameAspect) {
  // 虛擬螢幕實例：要求 1280x720，表裡有 1366x768 與 1920x1080 → 1920x1080；順序不影響結果
  const std::vector<entry_t> modes {{1366, 768, 60}, {1920, 1080, 60}, {2560, 1440, 60}};
  EXPECT_EQ(pick(modes, 1280, 720, 60.0).width, 1920u);
  const std::vector<entry_t> reversed {{2560, 1440, 60}, {1920, 1080, 60}, {1366, 768, 60}};
  EXPECT_EQ(pick(reversed, 1280, 720, 60.0).width, 1920u);
  // 剛好 2 倍可以用，超過 2 倍就不為了比例放大
  EXPECT_EQ(pick({{1366, 768, 60}, {2560, 1440, 60}}, 1280, 720, 60.0).width, 2560u);
  EXPECT_EQ(pick({{1366, 768, 60}, {3840, 2160, 60}}, 1280, 720, 60.0).width, 1366u);
  // 比要求小的不算第 1 級：1920x1080 的要求只有 1280x720 與 1366x768 時照差距挑
  EXPECT_EQ(pick({{1280, 720, 60}, {1366, 768, 60}}, 1920, 1080, 60.0).width, 1366u);
  // 直式也一樣
  EXPECT_EQ(pick({{768, 1366, 60}, {1080, 1920, 60}}, 720, 1280, 60.0).width, 1080u);
  // 套用失敗後換模式不優先往大的試
  EXPECT_EQ(pick(modes, 1280, 720, 60.0, false).width, 1366u);
}

TEST(DisplayModePick, SameAspectRatioBeatsACloserSize) {
  // 1280x800 的寬高差距比較小（0.11 對 0.13），但它是 16:10：16:9 的要求會補黑邊。沒有剛好 16:9 的較大模式時取 1366x768。
  const std::vector<entry_t> modes {{1280, 800, 60}, {1366, 768, 60}, {3840, 2160, 60}};
  auto p = pick(modes, 1280, 720, 60.0);
  EXPECT_EQ(p.width, 1366u);
  EXPECT_EQ(p.height, 768u);
  // 順序不影響結果
  const std::vector<entry_t> other_order {{3840, 2160, 60}, {1366, 768, 60}, {1280, 800, 60}};
  p = pick(other_order, 1280, 720, 60.0);
  EXPECT_EQ(p.width, 1366u);
  const std::vector<entry_t> third_order {{1366, 768, 60}, {1280, 800, 60}, {3840, 2160, 60}};
  EXPECT_EQ(pick(third_order, 1280, 720, 60.0).width, 1366u);
  // 16:9 只有很大的也還是取它
  const std::vector<entry_t> far {{1280, 800, 60}, {3840, 2160, 60}};
  EXPECT_EQ(pick(far, 1280, 720, 60.0).width, 3840u);
}

TEST(DisplayModePick, NoSameAspectRatioFallsBackToNearestSize) {
  // 21:9 的要求、表裡沒有 21:9 → 看全部，取寬高差距最小的 2560x1440
  auto p = pick(vdd_modes(), 3440, 1440, 60.0);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_EQ(p.width, 2560u);
  EXPECT_EQ(p.height, 1440u);
  // 直式的要求也一樣（不會拿橫式當成同比例）：寬差 0.19、高差 0.58 的 1280x800 總和最小
  p = pick(vdd_modes(), 1080, 1920, 60.0);
  EXPECT_TRUE(p.found);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_EQ(p.width, 1280u);
  EXPECT_EQ(p.height, 800u);
}

TEST(DisplayModePick, MissingResolutionUsesThatResolutionsOwnRates) {
  // 1440x900（16:10）→ 1280x800，它只有 60 與 120：要求 90 → 120，不可拿別的解析度才有的 90
  auto p = pick(vdd_modes(), 1440, 900, 90.0);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_EQ(p.width, 1280u);
  EXPECT_EQ(p.height, 800u);
  EXPECT_EQ(p.hz, 120u);
  EXPECT_TRUE(p.refresh_changed);
  // 1600x900 只有 60：要求 90 → 沒有更高的，取最高的 60
  p = pick(vdd_modes(), 1280, 720, 90.0);
  EXPECT_EQ(p.width, 1600u);
  EXPECT_EQ(p.hz, 60u);
  EXPECT_TRUE(p.refresh_changed);
}

TEST(DisplayModePick, MissingResolutionWithMatchingRefreshKeepsRefresh) {
  const auto p = pick(vdd_modes(), 1280, 720, 60.0);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_FALSE(p.refresh_changed);
  EXPECT_EQ(p.hz, 60u);
}

TEST(DisplayModePick, LargerThanAnythingTakesLargest) {
  const auto p = pick(vdd_modes(), 7680, 4320, 60.0);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_EQ(p.width, 3840u);
  EXPECT_EQ(p.height, 2160u);
  EXPECT_FALSE(p.refresh_changed);
}

TEST(DisplayModePick, SmallerThanAnythingTakesSmallest) {
  // 16:9 裡最小的
  const auto p = pick(vdd_modes(), 640, 360, 60.0);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_EQ(p.width, 1366u);
  EXPECT_EQ(p.height, 768u);
}

TEST(DisplayModePick, TieGoesToLargerArea) {
  // 1000x1000 對 900x1000 與 1100x1000 的差距相同 → 取大的
  const std::vector<entry_t> modes {{900, 1000, 60}, {1100, 1000, 60}};
  const auto p = pick(modes, 1000, 1000, 60.0);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_EQ(p.width, 1100u);
  // 順序反過來結果一樣
  const std::vector<entry_t> reversed {{1100, 1000, 60}, {900, 1000, 60}};
  EXPECT_EQ(pick(reversed, 1000, 1000, 60.0).width, 1100u);
}

TEST(DisplayModePick, NoRefreshRequestedOnlyTouchesResolution) {
  auto p = pick(vdd_modes(), 1280, 720, 0.0);
  EXPECT_TRUE(p.found);
  EXPECT_TRUE(p.resolution_changed);
  EXPECT_FALSE(p.refresh_changed);
  EXPECT_EQ(p.hz, 0u);

  p = pick(vdd_modes(), 1920, 1080, 0.0);
  EXPECT_TRUE(p.found);
  EXPECT_FALSE(p.resolution_changed);
  EXPECT_FALSE(p.refresh_changed);
}

TEST(DisplayModePick, EmptyTableOrNoResolutionIsNotFound) {
  EXPECT_FALSE(pick({}, 1280, 720, 30.0).found);
  EXPECT_FALSE(pick(vdd_modes(), 0, 0, 30.0).found);
  EXPECT_FALSE(pick(vdd_modes(), 1280, 0, 30.0).found);
}

// §H.4-DIAG：套用失敗時 log 用的說明
TEST(DisplayModePick, DescribeListedResolution) {
  EXPECT_EQ(describe(vdd_modes(), 1280, 800, 60.0), "1280x800 is listed with 60/120 Hz; requested refresh rate is listed (22 modes, 6 resolutions)");
  // 59.94 對 60 算有，跟 pick_refresh 一致
  EXPECT_NE(describe(vdd_modes(), 1920, 1080, 59.94).find("requested refresh rate is listed"), std::string::npos);
  EXPECT_NE(describe(vdd_modes(), 1920, 1080, 72.0).find("requested refresh rate is NOT listed"), std::string::npos);
  // 沒有要求更新率時不提更新率有沒有
  EXPECT_EQ(describe(vdd_modes(), 1600, 900, 0.0), "1600x900 is listed with 60 Hz (22 modes, 6 resolutions)");
}

TEST(DisplayModePick, DescribeMissingResolutionListsNearest) {
  // 1280x720@60 不在表裡
  EXPECT_EQ(describe(vdd_modes(), 1280, 720, 60.0, 3), "1280x720 is NOT listed; nearest by size: 1280x800@60/120, 1366x768@60, 1600x900@60 (22 modes, 6 resolutions)");
  // 預設最多列 4 個
  const auto text = describe(vdd_modes(), 1280, 720, 60.0);
  EXPECT_NE(text.find("1920x1080@60/90/120/144/165/244"), std::string::npos);
  EXPECT_EQ(text.find("2560x1440"), std::string::npos);
}

TEST(DisplayModePick, DescribeEmptyOrNoResolution) {
  EXPECT_EQ(describe({}, 1280, 720, 60.0), "mode list is empty");
  EXPECT_EQ(describe(vdd_modes(), 0, 0, 60.0), "no resolution requested (22 modes, 6 resolutions)");
  // 重複的項目（同模式不同色深）不重複列
  const std::vector<entry_t> dup {{1920, 1080, 60}, {1920, 1080, 60}, {1920, 1080, 120}};
  EXPECT_EQ(describe(dup, 1920, 1080, 120.0), "1920x1080 is listed with 60/120 Hz; requested refresh rate is listed (3 modes, 1 resolutions)");
}

// §RES-FALLBACK（LD-012）：套用模式失敗後的備選決策
TEST(DisplayModePick, FallbackPicksOtherRefreshAtSameResolution) {
  auto f = next_fallback(vdd_modes(), 1920, 1080, 60.0, {{1920, 1080, 60}}, false);
  EXPECT_EQ(f.action, fallback_e::try_mode);
  EXPECT_EQ(f.width, 1920u);
  EXPECT_EQ(f.height, 1080u);
  EXPECT_EQ(f.hz, 120u);

  f = next_fallback(vdd_modes(), 1920, 1080, 60.0, {{1920, 1080, 60}, {1920, 1080, 120}}, false);
  EXPECT_EQ(f.action, fallback_e::try_mode);
  EXPECT_EQ(f.width, 1920u);
  EXPECT_EQ(f.height, 1080u);
  EXPECT_EQ(f.hz, 90u);

  f = next_fallback(vdd_modes(), 1920, 1080, 120.0, {{1920, 1080, 120}}, false);
  EXPECT_EQ(f.action, fallback_e::try_mode);
  EXPECT_EQ(f.width, 1920u);
  EXPECT_EQ(f.height, 1080u);
  EXPECT_EQ(f.hz, 144u);

  f = next_fallback(vdd_modes(), 1280, 800, 120.0, {{1280, 800, 120}}, false);
  EXPECT_EQ(f.action, fallback_e::try_mode);
  EXPECT_EQ(f.width, 1280u);
  EXPECT_EQ(f.height, 800u);
  EXPECT_EQ(f.hz, 60u);
}

TEST(DisplayModePick, FallbackMovesToNearestSameAspectResolutionWhenRatesExhausted) {
  // 1366x768 只有 60：試過後改挑同比例 16:9 的 1600x900，而不是尺寸較近但 16:10 的 1280x800
  const auto f = next_fallback(vdd_modes(), 1366, 768, 60.0, {{1366, 768, 60}}, false);
  EXPECT_EQ(f.action, fallback_e::try_mode);
  EXPECT_EQ(f.width, 1600u);
  EXPECT_EQ(f.height, 900u);
  EXPECT_EQ(f.hz, 60u);

  // 表裡模式都試完（即使未滿 3 個）→ topology_only → give_up
  const std::vector<entry_t> two_modes {{1920, 1080, 60}, {1920, 1080, 120}};
  EXPECT_EQ(next_fallback(two_modes, 1920, 1080, 60.0, two_modes, false).action, fallback_e::topology_only);
  EXPECT_EQ(next_fallback(two_modes, 1920, 1080, 60.0, two_modes, true).action, fallback_e::give_up);
}

TEST(DisplayModePick, FallbackStopsAfterThreeTries) {
  const std::vector<entry_t> tried {{1920, 1080, 60}, {1920, 1080, 120}, {1920, 1080, 90}};
  EXPECT_EQ(next_fallback(vdd_modes(), 1920, 1080, 60.0, tried, false).action, fallback_e::topology_only);
  EXPECT_EQ(next_fallback(vdd_modes(), 1920, 1080, 60.0, tried, true).action, fallback_e::give_up);
}

TEST(DisplayModePick, FallbackWithEmptyModes) {
  EXPECT_EQ(next_fallback({}, 1920, 1080, 60.0, {{1920, 1080, 60}}, false).action, fallback_e::topology_only);
  EXPECT_EQ(next_fallback({}, 1920, 1080, 60.0, {{1920, 1080, 60}}, true).action, fallback_e::give_up);
  // 沒有要求解析度時（want_w 或 want_h 為 0）pick() 回 found=false，同樣走 topology_only → give_up
  EXPECT_EQ(next_fallback(vdd_modes(), 0, 0, 60.0, {}, false).action, fallback_e::topology_only);
  EXPECT_EQ(next_fallback(vdd_modes(), 0, 0, 60.0, {}, true).action, fallback_e::give_up);
}

TEST(DisplayModePick, FallbackWithNoRefreshRequested) {
  // tried 裡 hz=0 代表沒要求更新率，同解析度所有更新率全算試過
  auto f = next_fallback(vdd_modes(), 1920, 1080, 0.0, {{1920, 1080, 0}}, false);
  EXPECT_EQ(f.action, fallback_e::try_mode);
  EXPECT_EQ(f.width, 1600u);
  EXPECT_EQ(f.height, 900u);
  EXPECT_EQ(f.hz, 0u);

  f = next_fallback(vdd_modes(), 1920, 1080, 0.0, {{1920, 1080, 0}, {1600, 900, 0}}, false);
  EXPECT_EQ(f.action, fallback_e::try_mode);
  EXPECT_EQ(f.width, 1366u);
  EXPECT_EQ(f.height, 768u);
  EXPECT_EQ(f.hz, 0u);

  const std::vector<entry_t> three {{1920, 1080, 0}, {1600, 900, 0}, {1366, 768, 0}};
  EXPECT_EQ(next_fallback(vdd_modes(), 1920, 1080, 0.0, three, false).action, fallback_e::topology_only);
  EXPECT_EQ(next_fallback(vdd_modes(), 1920, 1080, 0.0, three, true).action, fallback_e::give_up);
}

TEST(DisplayModePick, FallbackDeadlineSkipsModesButStillAppliesTopology) {
  // 超過 10 秒上限後不再試新模式，但拓撲還沒套過時仍回傳 topology_only
  EXPECT_EQ(next_fallback(vdd_modes(), 1920, 1080, 60.0, {{1920, 1080, 60}}, false, true).action, fallback_e::topology_only);
  EXPECT_EQ(next_fallback(vdd_modes(), 1920, 1080, 60.0, {{1920, 1080, 60}}, true, true).action, fallback_e::give_up);
  EXPECT_EQ(next_fallback({}, 1920, 1080, 60.0, {{1920, 1080, 60}}, false, true).action, fallback_e::topology_only);
}

TEST(DupRetry, FirstAttemptsAreShortAndTotalIsUnchanged) {
  namespace r = platf::dxgi::dup_retry;
  EXPECT_EQ(r::delay_ms(0), 50);
  EXPECT_EQ(r::delay_ms(r::k_fast_attempts - 1), 50);
  EXPECT_EQ(r::delay_ms(r::k_fast_attempts), 200);
  int sum = 0;
  for (int i = 0; i < r::k_attempts; ++i) {
    sum += r::delay_ms(i);
  }
  // 原本是 2 次 x 200 ms：最壞情況的總等待不可變
  EXPECT_EQ(sum, 400);
  EXPECT_EQ(r::total_delay_ms(), 400);
  EXPECT_GT(r::k_attempts, 2);
}
