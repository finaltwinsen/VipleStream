// §VR-DUAL-TILES（2026-12-07）：一卡一眼＋注視點分塊，client 端的純邏輯（streaming/vr/vrdualeye.h）。
// 不連 Qt／OpenXR／FFmpeg。建置與執行：tests/vr_dual_tiles/build.sh
#include "streaming/vr/vrdualeye.h"

#include <cstdio>

using namespace VrDualEye;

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
    // ---- 宣告 ----
    CHECK(VIPLE_VR_CLIENT_CAP_DUAL_TILES == 0x100, "new cap bit is 0x100");
    CHECK(offerDualTiles(VIPLE_VR_CLIENT_CAP_FOVEA_TILES | VIPLE_VR_CLIENT_CAP_GAZE), "offered together with foveation tiles");
    CHECK(!offerDualTiles(VIPLE_VR_CLIENT_CAP_GAZE | VIPLE_VR_CLIENT_CAP_FOVEA_INSET), "not offered when tiles are off (dev options)");

    // ---- 兩眼拼成分塊的 packed ----
    // 每眼 1440、算圖 2160、small：每塊 1056，每眼那段 1056x2112，packed 2112x2112
    CHECK(eyesFormTiles(1056, 2112, 1056, 2112, 1056, 1056), "two 1056x2112 eyes form 2112x2112 tiles");
    CHECK(!eyesFormTiles(1440, 1440, 1440, 1440, 1056, 1056), "old server: whole 1440 eyes are not tiles");
    CHECK(!eyesFormTiles(1056, 2112, 1056, 2048, 1056, 1056), "the two eyes differ");
    CHECK(!eyesFormTiles(1056, 2112, 1056, 2112, 0, 0), "no tiles negotiated");
    CHECK(!eyesFormTiles(2112, 2112, 0, 0, 1056, 1056), "packed single picture without a right eye is not this layout");

    // ---- 怎麼畫 ----
    CHECK(tileDraw(true, false) == TileDraw::Halves, "two pictures: draw each eye into its half");
    CHECK(tileDraw(true, true) == TileDraw::Halves, "two pictures even after the direct pass failed");
    CHECK(tileDraw(false, false) == TileDraw::Direct, "one picture: direct YUV pass");
    CHECK(tileDraw(false, true) == TileDraw::Plain, "one picture after the direct pass failed: plain");

    if (g_Fail == 0) {
        std::printf("vr_dual_tiles: all checks passed\n");
    }
    return g_Fail == 0 ? 0 : 1;
}
