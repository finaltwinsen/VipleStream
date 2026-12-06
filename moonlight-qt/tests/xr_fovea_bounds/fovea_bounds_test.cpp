// §VR-FOVEA-BOUNDS／§VR-FOVEA-FOCUS（2026-12-07）：注視點 quad 什麼時候不疊的純邏輯（xrfoveabounds.h）。
// 不連 Qt／OpenXR。建置與執行：tests/xr_fovea_bounds/build.sh
#include "streaming/xr/xrfoveabounds.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string_view>

using namespace xrfoveabounds;

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            std::printf("FAIL line %d: %s\n", __LINE__, msg);         \
            g_Fail++;                                                 \
        }                                                             \
    } while (0)

int main()
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    // ---- classifyRect ----
    // 12-06 頭盔每一場都回 1.00 x 1.00（universe 沒有邊界）：預設值，不拿來判斷
    CHECK(classifyRect(true, 1.0f, 1.0f) == RectKind::Placeholder, "1.00 x 1.00 is the no-bounds default");
    CHECK(classifyRect(true, 1.004f, 0.996f) == RectKind::Placeholder, "within 5 mm is still the default");
    CHECK(classifyRect(true, 1.0f, 1.2f) == RectKind::Usable, "only one side at 1 m: a real rect");
    CHECK(classifyRect(true, 1.01f, 1.01f) == RectKind::Usable, "1.01 x 1.01: a real rect");
    // 舊的 chaperone_info.vrchap 裡畫過的圓形邊界：play_area 1.414 x 1.414
    CHECK(classifyRect(true, 1.41421342f, 1.41421342f) == RectKind::Usable, "a drawn boundary is used");
    CHECK(classifyRect(true, 3.0f, 2.5f) == RectKind::Usable, "room-scale rect is used");
    CHECK(classifyRect(false, 1.5f, 1.5f) == RectKind::None, "query failed");
    CHECK(classifyRect(true, 0.0f, 0.0f) == RectKind::None, "zero rect");
    CHECK(classifyRect(true, 0.2f, 1.5f) == RectKind::None, "a side at the 0.2 m floor is not a rect");
    CHECK(classifyRect(true, nan, 1.5f) == RectKind::None, "NaN width");
    CHECK(classifyRect(true, 1.5f, inf) == RectKind::None, "infinite depth");
    CHECK(classifyRect(true, 80.0f, 2.0f) == RectKind::None, "implausibly large");
    CHECK(std::string_view(rectKindName(RectKind::Placeholder)) == "placeholder", "name");

    // ---- outsideRect ----
    CHECK(!outsideRect(0.0f, 0.0f, 2.0f, 3.0f), "centre is inside");
    CHECK(!outsideRect(0.99f, -1.49f, 2.0f, 3.0f), "just inside both edges");
    CHECK(outsideRect(1.01f, 0.0f, 2.0f, 3.0f), "past +x");
    CHECK(outsideRect(0.0f, -1.51f, 2.0f, 3.0f), "past -z (z uses the second side)");
    CHECK(!outsideRect(1.2f, 0.0f, 3.0f, 2.0f), "x compared with the width, not the depth");
    CHECK(!outsideRect(5.0f, 5.0f, 0.0f, 0.0f), "no rect: never outside");
    CHECK(!outsideRect(nan, 0.0f, 2.0f, 2.0f), "NaN head: not outside");

    // ---- insetQuadsAllowed ----
    CHECK(insetQuadsAllowed(true, true, false), "inset, focused, inside: draw");
    CHECK(!insetQuadsAllowed(false, true, false), "no inset this frame");
    CHECK(!insetQuadsAllowed(true, false, false), "session VISIBLE (system UI on top): off");
    CHECK(!insetQuadsAllowed(true, true, true), "outside a drawn boundary: off");
    CHECK(!insetQuadsAllowed(true, false, true), "both: off");

    // 12-06 23:39 那一場：1.00 x 1.00 的預設矩形、頭在 x=-0.52 z=0.21（舊判斷在這裡關掉注視點）。新判斷：預設值不用，照疊
    {
        const RectKind k = classifyRect(true, 1.0f, 1.0f);
        const float w = k == RectKind::Usable ? 1.0f : 0.0f;
        const bool outside = outsideRect(-0.52f, 0.21f, w, w);
        CHECK(!outside, "default rect is not used: x=-0.52 does not count as outside");
        CHECK(outsideRect(-0.52f, 0.21f, 1.0f, 1.0f), "the old check would have switched off here");
        CHECK(insetQuadsAllowed(true, true, outside), "quads stay on while focused");
    }

    // ---- HeadTrack ----
    {
        HeadTrack t;
        const int64_t s = 1000000000ll * 100;
        CHECK(!t.add(0.1f, 0.2f, s), "first sample opens a window");
        CHECK(!t.add(-0.3f, 0.0f, s + 400000000ll), "mid window");
        CHECK(!t.add(nan, 0.0f, s + 500000000ll), "NaN sample is ignored");
        CHECK(t.n == 2, "NaN not counted");
        CHECK(t.add(0.4f, -0.5f, s + HeadTrack::kWindowNs), "window full after 1 s");
        CHECK(t.minX == -0.3f && t.maxX == 0.4f && t.minZ == -0.5f && t.maxZ == 0.2f, "extremes");
        CHECK(std::fabs(t.maxRadius() - std::sqrt(0.4f * 0.4f + 0.5f * 0.5f)) < 1e-6f, "max radius from the extremes");
        t.reset();
        CHECK(t.n == 0, "reset");
        CHECK(!t.add(0.0f, 0.0f, s + 2 * HeadTrack::kWindowNs), "new window after reset");
        CHECK(t.minX == 0.0f && t.maxX == 0.0f, "new window starts from the new sample");
        // 很久沒有樣本（暫停、沒影像）之後：重新起算，不印跨很久的一段
        CHECK(!t.add(0.9f, 0.9f, s + 30 * HeadTrack::kWindowNs), "long gap restarts the window");
        CHECK(t.n == 1 && t.minX == 0.9f, "restarted from the sample after the gap");
        // 時間倒退：重新起算
        CHECK(!t.add(0.1f, 0.1f, s), "time going back restarts the window");
        CHECK(t.n == 1 && t.maxX == 0.1f, "restarted after going back");
    }

    if (g_Fail == 0) {
        std::printf("fovea_bounds_test: all passed\n");
        return 0;
    }
    std::printf("fovea_bounds_test: %d failed\n", g_Fail);
    return 1;
}
