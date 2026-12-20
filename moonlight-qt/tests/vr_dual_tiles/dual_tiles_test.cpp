// §VR-DUAL-TILES（2026-12-07）：一卡一眼＋注視點分塊，client 端的純邏輯（streaming/vr/vrdualeye.h）。
// 不連 Qt／OpenXR／FFmpeg。建置與執行：tests/vr_dual_tiles/build.sh
#include "streaming/vr/vrdualeye.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace VrDualEye;

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            if (g_Fail++ < 20) { /* 逐像素比對，錯一個通常就錯一片 */ \
                std::printf("FAIL line %d: %s\n", __LINE__, msg);     \
            }                                                         \
        }                                                             \
    } while (0)

// ── §VR-DUAL-TILES-YUV：座標等價（合併門檻）──────────────────────────────────────────────────────
// 下面 sh* 是 xrvideo.cpp 裡 shader 的算式照抄（float32），改 shader 要一起改。
// 「等價」指中心取樣的位置：對 packed 裡的每一個像素，兩張來源讀到的眼別＝它在哪一半、讀到的位置＝packed 的位置減去 眼別·tw。
// 鄰點（銳化的上下左右、色度雙線性的另一半）在兩眼交界那一欄不同：一張 packed 時會讀到另一隻眼，兩張來源讀到的是自己影像的邊緣
// （CLAMP，或貼圖比影像寬時的補邊）。單顯卡那樣才是跨眼污染，這裡不要求相同。
struct Eye {
    float crop[4], ysz[2], csz[2], rr[2], csh[2];
};
static Eye makeEye(int w, int h, float cx, float cy, int padW, int padH, float shx, float shy)
{
    Eye t = {};
    t.crop[0] = cx;
    t.crop[1] = cy;
    t.crop[2] = static_cast<float>(w);
    t.crop[3] = static_cast<float>(h);
    t.ysz[0] = static_cast<float>(w + padW);
    t.ysz[1] = static_cast<float>(h + padH);
    t.csz[0] = static_cast<float>((w + padW) / 2);
    t.csz[1] = static_cast<float>((h + padH) / 2);
    t.rr[0] = std::round(t.ysz[0] / t.csz[0]);
    t.rr[1] = std::round(t.ysz[1] / t.csz[1]);
    t.csh[0] = shx;
    t.csh[1] = shy;
    return t;
}

// n＝1：和分眼之前 renderTiles 裡的算式（照抄）逐位元相同
static void testSingleUnchanged(int tw, int th, const Eye& t)
{
    const float tile[2] = {static_cast<float>(tw), static_cast<float>(th)};
    const float rcW = 2.0f * tile[0], rcH = 2.0f * tile[1];
    const float yOrg[2] = {std::floor(t.crop[0] + 0.5f), std::floor(t.crop[1] + 0.5f)};
    float vaY[4][2], vaC[4][2];
    for (int i = 0; i < 4; i++) {
        const float fx = (i & 1) != 0 ? rcW : 0.0f;
        const float fy = (i & 2) != 0 ? rcH : 0.0f;
        vaY[i][0] = (yOrg[0] + fx) / t.ysz[0];
        vaY[i][1] = (yOrg[1] + fy) / t.ysz[1];
        vaC[i][0] = ((t.crop[0] + fx - t.csh[0]) / t.rr[0]) / t.csz[0];
        vaC[i][1] = ((t.crop[1] + fy - t.csh[1]) / t.rr[1]) / t.csz[1];
    }
    const TileEyePass p = tileEyePass(0, 1, tw, th, t.crop, t.ysz, t.csz, t.rr, t.csh);
    CHECK(std::memcmp(p.vaY, vaY, sizeof(vaY)) == 0, "single: luma vertex attributes bit-identical");
    CHECK(std::memcmp(p.vaC, vaC, sizeof(vaC)) == 0, "single: chroma vertex attributes bit-identical");
    CHECK(std::memcmp(p.crop, t.crop, sizeof(p.crop)) == 0, "single: vs_crop bit-identical");
    CHECK(p.real.x0 == 0 && p.real.y0 == 0 && p.real.x1 == 2 * tw && p.real.y1 == 2 * th, "single: same target rect");
    // 補幀：縮圖的範圍、合成的範圍（照抄 renderTilesSynth 原本的算式）
    const float topCrop[4] = {t.crop[0], t.crop[1], 2.0f * tile[0], tile[1]};
    CHECK(std::memcmp(p.topCrop, topCrop, sizeof(topCrop)) == 0, "single: thumbnail vs_crop bit-identical");
    CHECK(p.synth.x0 == 0 && p.synth.y0 == 2 * th && p.synth.x1 == 2 * tw && p.synth.y1 == 4 * th, "single: same synthesis rect");
    const int sw = (std::max)(16, 2 * tw / 8);
    CHECK(tilesSmallW(1, tw) == sw, "single: same thumbnail width");
    const TileRect d = tilesSmallRect(0, 1, sw, (std::max)(16, th / 8));
    CHECK(d.x0 == 0 && d.y0 == 0 && d.x1 == 0 && d.y1 == 0, "single: thumbnail rect left at {0} (whole texture)");
}

static bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

// n＝2：packed 的每一個像素剛好被自己那隻眼畫到一次，讀的是自己貼圖裡對應的那一點
static void testRealPerEye(int tw, int th, const Eye& t)
{
    const TileEyePass p[2] = {tileEyePass(0, 2, tw, th, t.crop, t.ysz, t.csz, t.rr, t.csh),
                              tileEyePass(1, 2, tw, th, t.crop, t.ysz, t.csz, t.rr, t.csh)};
    CHECK(p[0].real.x0 == 0 && p[0].real.x1 == p[1].real.x0 && p[1].real.x1 == 2 * tw, "the two columns cover the packed width once");
    for (int e = 0; e < 2; e++) {
        CHECK(p[e].real.y0 == 0 && p[e].real.y1 == 2 * th, "both eyes cover both rows");
        CHECK(p[e].crop[2] == t.crop[2] && p[e].crop[3] == t.crop[3], "the size of the crop is the eye's own");
    }
    for (int x = 0; x < 2 * tw; x++) {
        const int eye = x >= p[1].real.x0 ? 1 : 0;
        CHECK(eye == (x >= tw ? 1 : 0), "the eye is the half of the packed picture");
        for (int y = 0; y < 2 * th; y += (y == 0 || y == 2 * th - 2 || y == th - 1) ? 1 : 7) {
            if (y >= 2 * th) {
                break;
            }
            const float fcx = static_cast<float>(x) + 0.5f, fcy = static_cast<float>(y) + 0.5f;
            // 舊的 packed 一趟：lp = vs_crop.xy + gl_FragCoord.xy
            const float oldX = t.crop[0] + fcx, oldY = t.crop[1] + fcy;
            // 每像素算座標的那一版（kTilesHead、kTilesTail）
            const float lpX = p[eye].crop[0] + fcx, lpY = p[eye].crop[1] + fcy;
            CHECK(lpX == oldX - static_cast<float>(eye * tw) && lpY == oldY, "per-pixel: own picture, same place");
            const int texX = static_cast<int>(std::floor(lpX)), texY = static_cast<int>(std::floor(lpY));
            CHECK(texX == static_cast<int>(std::floor(oldX)) - eye * tw && texY == static_cast<int>(std::floor(oldY)), "same luma texel");
            CHECK(lpX > t.crop[0] && lpX < t.crop[0] + static_cast<float>(tw), "never outside the eye's own picture");
            const double cX = ((oldX - static_cast<float>(eye * tw) - t.csh[0]) / t.rr[0]);
            const double cY = ((oldY - t.csh[1]) / t.rr[1]);
            // 頂點屬性那一版：四個角在 p.real 上線性內插
            const double u = (static_cast<double>(fcx) - p[eye].real.x0) / (p[eye].real.x1 - p[eye].real.x0);
            const double v = (static_cast<double>(fcy) - p[eye].real.y0) / (p[eye].real.y1 - p[eye].real.y0);
            const auto at = [&](const float c[4][2], int k) {
                return (c[0][k] * (1.0 - u) + c[1][k] * u) * (1.0 - v) + (c[2][k] * (1.0 - u) + c[3][k] * u) * v;
            };
            const double tol = 1.0 / 256.0;  // 像素；遠小於 gather 的 1/4 像素餘量
            CHECK(near(at(p[eye].vaY, 0) * t.ysz[0], texX + 0.5, tol) && near(at(p[eye].vaY, 1) * t.ysz[1], texY + 0.5, tol),
                  "vertex attributes: the centre of the same luma texel");
            CHECK(near(at(p[eye].vaC, 0) * t.csz[0], cX, tol) && near(at(p[eye].vaC, 1) * t.csz[1], cY, tol),
                  "vertex attributes: the same chroma position");
        }
    }
}

// n＝2：縮圖（kTilesDownBody）每一個像素的 16 個取樣點，讀到的是自己那隻眼、位置和舊的 packed 一樣
static void testDownPerEye(int tw, int th, const Eye& t)
{
    const int sw = tilesSmallW(2, tw), sh = (std::max)(16, th / 8);
    CHECK(sw % 2 == 0 && sw >= 16 && sw <= (std::max)(16, 2 * tw / 8), "dual: even thumbnail width");
    const TileRect r[2] = {tilesSmallRect(0, 2, sw, sh), tilesSmallRect(1, 2, sw, sh)};
    CHECK(r[0].x0 == 0 && r[0].x1 == r[1].x0 && r[1].x1 == sw && r[0].x1 == sw / 2, "the two halves cover the thumbnail once");
    CHECK(r[0].y0 == 0 && r[1].y0 == 0 && r[0].y1 == sh && r[1].y1 == sh, "both halves are full height");
    const TileEyePass p[2] = {tileEyePass(0, 2, tw, th, t.crop, t.ysz, t.csz, t.rr, t.csh),
                              tileEyePass(1, 2, tw, th, t.crop, t.ysz, t.csz, t.rr, t.csh)};
    const double w2 = 2.0 * tw;
    for (int x = 0; x < sw; x++) {
        const int eye = x >= r[1].x0 ? 1 : 0;
        for (int y = 0; y < sh; y++) {
            // c = vs_crop.xy + gl_FragCoord.xy / osz * vs_crop.zw
            const float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(sw), fy = (static_cast<float>(y) + 0.5f) / static_cast<float>(sh);
            const float cX = p[eye].topCrop[0] + fx * p[eye].topCrop[2], cY = p[eye].topCrop[1] + fy * p[eye].topCrop[3];
            const double oldX = t.crop[0] + (x + 0.5) / sw * w2, oldY = t.crop[1] + (y + 0.5) / sh * th;
            CHECK((oldX - t.crop[0] >= tw) == (eye == 1), "thumbnail: the eye is the half of the packed picture");
            CHECK(near(cX, oldX - eye * tw, 1e-3) && near(cY, oldY, 1e-3), "thumbnail: own picture, same place");
            // 取樣點在 ±3 像素、雙線性再 ±0.5：不離開自己那隻眼。太小的塊（縮圖夾在 16）格子不到 8 像素，協商不會給（寬至少 64）
            CHECK(cX - 3.5f >= t.crop[0] - 1e-3f && cX + 3.5f <= t.crop[0] + static_cast<float>(tw) + 1e-3f, "thumbnail: no tap leaves the eye");
        }
    }
}

// 合成（kTilesSynthHead／kTilesSynthFastHead）取樣位置的算式照抄；位移 dpx 由外面給。回傳亮度平面的像素位置
static void shSynth(const float crop[4], const float stile[2], float stop, float fcx, float fcyFrag, float dx, float dy, float out[2],
                    bool* right, bool* gaze)
{
    const float fcy = fcyFrag - stop;
    *gaze = fcy >= stile[1];
    *right = fcx >= stile[0];
    const float tpx = *right ? fcx - stile[0] : fcx, tpy = *gaze ? fcy - stile[1] : fcy;
    const float spx = (std::min)((std::max)(tpx + dx, 0.5f), stile[0] - 0.5f), spy = (std::min)((std::max)(tpy + dy, 0.5f), stile[1] - 0.5f);
    out[0] = crop[0] + (*right ? stile[0] : 0.0f) + spx;
    out[1] = crop[1] + (*gaze ? stile[1] : 0.0f) + spy;
}

// n＝2：補出來的那一半，每個像素推移之後讀的是自己那隻眼、同一塊裡的同一點。算圖像素、位移場座標只看 gl_FragCoord 與兩眼共用的
// 參數（vs_org、vs_rsz、vs_k、位移場），和分幾趟畫無關，不必另外比
static void testSynthPerEye(int tw, int th, const Eye& t)
{
    const TileEyePass p[2] = {tileEyePass(0, 2, tw, th, t.crop, t.ysz, t.csz, t.rr, t.csh),
                              tileEyePass(1, 2, tw, th, t.crop, t.ysz, t.csz, t.rr, t.csh)};
    CHECK(p[0].synth.x0 == 0 && p[0].synth.x1 == tw && p[1].synth.x0 == tw && p[1].synth.x1 == 2 * tw, "synthesis: one column per eye");
    const float stile[2] = {static_cast<float>(tw), static_cast<float>(th)};
    const float stop = 2.0f * stile[1];
    const float shifts[][2] = {{0.0f, 0.0f}, {13.25f, -7.5f}, {-40.0f, 22.0f}, {5000.0f, -5000.0f}};
    for (int e = 0; e < 2; e++) {
        CHECK(p[e].synth.y0 == 2 * th && p[e].synth.y1 == 4 * th, "synthesis: the lower half only");
        for (const auto& d : shifts) {
            for (int x = p[e].synth.x0; x < p[e].synth.x1; x += (x < p[e].synth.x0 + 4 || x > p[e].synth.x1 - 6) ? 1 : 5) {
                for (int y = p[e].synth.y0; y < p[e].synth.y1; y += 5) {
                    const float fcx = static_cast<float>(x) + 0.5f, fcy = static_cast<float>(y) + 0.5f;
                    float oldP[2], newP[2];
                    bool r0, g0, r1, g1;
                    shSynth(t.crop, stile, stop, fcx, fcy, d[0], d[1], oldP, &r0, &g0);  // 舊的 packed：原點是 packed 的
                    shSynth(p[e].crop, stile, stop, fcx, fcy, d[0], d[1], newP, &r1, &g1);
                    CHECK(r0 == (e == 1) && r1 == r0 && g1 == g0, "synthesis: same eye, same tile");
                    CHECK(near(newP[0], static_cast<double>(oldP[0]) - e * tw, 1e-3) && near(newP[1], oldP[1], 1e-3),
                          "synthesis: own picture, same place");
                    CHECK(newP[0] >= t.crop[0] + 0.5f - 1e-3f && newP[0] <= t.crop[0] + stile[0] - 0.5f + 1e-3f,
                          "synthesis: never outside the eye's own picture");
                }
            }
        }
    }
}

static void testDualAhbLogic()
{
    CHECK(kAhbEyeCount == 2, "two AHB eye slots");
    CHECK(ahbEyeSlot(false) == 0 && ahbEyeSlot(true) == 1, "left uses slot 0, right uses slot 1");

    // 單路已初始化
    const AhbSlotPlan s0 = ahbSlotPlan(false, true, false, false);
    CHECK(s0.slot == 0 && !s0.createSlot && !s0.checkPendingFence && !s0.logDualFirstUse,
          "single initialized slot: no create, no fence check, no dual log");
    const AhbSlotPlan s0Pending = ahbSlotPlan(false, true, true, false);
    CHECK(s0Pending.slot == 0 && !s0Pending.createSlot && s0Pending.checkPendingFence && !s0Pending.logDualFirstUse,
          "single initialized slot with pending fence: check fence first");

    // 首次收到右眼（尚未初始化、尚未印過 log）
    const AhbSlotPlan rFirst = ahbSlotPlan(true, false, false, false);
    CHECK(rFirst.slot == 1 && rFirst.createSlot && !rFirst.checkPendingFence && rFirst.logDualFirstUse,
          "first right eye: create slot 1 and log once");
    // 後續收到右眼（已初始化、已印過 log）
    const AhbSlotPlan rNext = ahbSlotPlan(true, true, false, true);
    CHECK(rNext.slot == 1 && !rNext.createSlot && !rNext.checkPendingFence && !rNext.logDualFirstUse,
          "subsequent right eye: reuse slot 1 without logging again");
    // 右眼已初始化且有 pending fence
    const AhbSlotPlan rPending = ahbSlotPlan(true, true, true, true);
    CHECK(rPending.slot == 1 && !rPending.createSlot && rPending.checkPendingFence && !rPending.logDualFirstUse,
          "right eye with pending fence: check fence before touching resources");
    // 右眼尚未初始化但已經印過 log（例如切回單路釋放後再切回雙路）
    const AhbSlotPlan rRecreate = ahbSlotPlan(true, false, true, true);
    CHECK(rRecreate.slot == 1 && rRecreate.createSlot && !rRecreate.checkPendingFence && !rRecreate.logDualFirstUse,
          "recreate right eye after release: no stale fence check and no repeat log");

    // 切回單路時釋放右眼資源
    CHECK(ahbReleaseRightAction(true, false, false, false) == AhbReleaseAction::None, "dual frame: never release right");
    CHECK(ahbReleaseRightAction(true, true, false, false) == AhbReleaseAction::None, "dual frame active: keep right");
    CHECK(ahbReleaseRightAction(false, false, false, false) == AhbReleaseAction::None, "single frame, right never created");
    CHECK(ahbReleaseRightAction(false, true, false, false) == AhbReleaseAction::Destroy, "back to single, right idle: destroy");
    CHECK(ahbReleaseRightAction(false, true, true, false) == AhbReleaseAction::DeferGpuBusy,
          "back to single, right fence still pending: defer");
    CHECK(ahbReleaseRightAction(false, true, true, true) == AhbReleaseAction::Destroy,
          "back to single, right fence signaled: destroy");

    // 場次結束／銷毀時機
    const AhbDestroyPlan dOk = ahbDestroyPlan(false, false, false);
    CHECK(!dOk.abandonSlot[0] && !dOk.abandonSlot[1] && dOk.destroyRenderPass,
          "destroy both idle: destroy slots and shared renderPass");
    const AhbDestroyPlan d0Busy = ahbDestroyPlan(false, true, false);
    CHECK(d0Busy.abandonSlot[0] && !d0Busy.abandonSlot[1] && !d0Busy.destroyRenderPass,
          "slot 0 busy: abandon slot 0, destroy slot 1, keep renderPass");
    const AhbDestroyPlan d1Busy = ahbDestroyPlan(false, false, true);
    CHECK(!d1Busy.abandonSlot[0] && d1Busy.abandonSlot[1] && !d1Busy.destroyRenderPass,
          "slot 1 busy: destroy slot 0, abandon slot 1, keep renderPass");
    const AhbDestroyPlan dBothBusy = ahbDestroyPlan(false, true, true);
    CHECK(dBothBusy.abandonSlot[0] && dBothBusy.abandonSlot[1] && !dBothBusy.destroyRenderPass,
          "both slots busy: abandon both and keep renderPass");
    const AhbDestroyPlan dWedged = ahbDestroyPlan(true, false, false);
    CHECK(dWedged.abandonSlot[0] && dWedged.abandonSlot[1] && !dWedged.destroyRenderPass,
          "GPU wedged: abandon both and keep renderPass");

    // 雙路匯入整幀結果：任一眼失敗兩眼都不畫
    const DualMapOutcome mSingleOk = dualMapOutcome(false, true, false);
    CHECK(mSingleOk.draw && !mSingleOk.unmapLeft && !mSingleOk.useRight, "single map ok");
    const DualMapOutcome mSingleFail = dualMapOutcome(false, false, false);
    CHECK(!mSingleFail.draw && !mSingleFail.unmapLeft && !mSingleFail.useRight, "single map fail");
    const DualMapOutcome mDualLeftFail = dualMapOutcome(true, false, true);
    CHECK(!mDualLeftFail.draw && !mDualLeftFail.unmapLeft && !mDualLeftFail.useRight,
          "dual left fail: do not draw, nothing to unmap");
    const DualMapOutcome mDualRightFail = dualMapOutcome(true, true, false);
    CHECK(!mDualRightFail.draw && mDualRightFail.unmapLeft && !mDualRightFail.useRight,
          "dual right fail: unmap left and do not draw");
    const DualMapOutcome mDualOk = dualMapOutcome(true, true, true);
    CHECK(mDualOk.draw && !mDualOk.unmapLeft && mDualOk.useRight,
          "dual both ok: draw with right eye attached");
}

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

    CHECK(eyeCoversTiles(1056.0f, 2112.0f, 1056, 1056) && eyeCoversTiles(1060.0f, 2120.0f, 1056, 1056), "the eye picture covers its column");
    CHECK(!eyeCoversTiles(1055.0f, 2112.0f, 1056, 1056) && !eyeCoversTiles(1056.0f, 2111.0f, 1056, 1056), "too narrow or too short: not readable directly");

    // ---- 怎麼畫 ----
    CHECK(tileDraw(true, false) == TileDraw::DirectPerEye, "two pictures: direct YUV pass, one per eye");
    CHECK(tileDraw(true, true) == TileDraw::Halves, "two pictures after the direct pass failed: plain, each eye into its half");
    CHECK(tileDraw(false, false) == TileDraw::Direct, "one picture: direct YUV pass");
    CHECK(tileDraw(false, true) == TileDraw::Plain, "one picture after the direct pass failed: plain");

    // ---- 座標 ----
    CHECK((std::max)(16, 2 * 100 / 8) == 25 && tilesSmallW(2, 100) == 24, "an odd thumbnail width is made even (100 is one of the sizes below)");
    // 塊的大小（協商是 16 的倍數；也試奇怪的值）、crop 原點、貼圖比影像大的補邊、色度取樣位置
    const int sizes[][2] = {{1056, 1056}, {1152, 1152}, {720, 704}, {100, 68}, {66, 70}};
    const float org[][2] = {{0.0f, 0.0f}, {16.0f, 8.0f}, {3.0f, 5.0f}, {0.25f, 0.5f}, {2.5f, 1.75f}};
    const float shift[][2] = {{0.0f, 0.0f}, {-0.5f, 0.0f}, {-0.5f, -0.5f}};
    for (const auto& sz : sizes) {
        for (const auto& o : org) {
            for (const auto& sh : shift) {
                const int padW = o[0] > 0.0f ? 32 : 0, padH = o[1] > 0.0f ? 16 : 0;
                testSingleUnchanged(sz[0], sz[1], makeEye(2 * sz[0], 2 * sz[1], o[0], o[1], padW, padH, sh[0], sh[1]));
                const Eye eye = makeEye(sz[0], 2 * sz[1], o[0], o[1], padW, padH, sh[0], sh[1]);
                testRealPerEye(sz[0], sz[1], eye);
                testDownPerEye(sz[0], sz[1], eye);
                testSynthPerEye(sz[0], sz[1], eye);
            }
        }
    }

    testDualAhbLogic();

    if (g_Fail == 0) {
        std::printf("vr_dual_tiles: all checks passed\n");
    }
    return g_Fail == 0 ? 0 : 1;
}
