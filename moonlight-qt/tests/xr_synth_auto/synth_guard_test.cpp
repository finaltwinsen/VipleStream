// VipleStream 2.0 §VR-SYNTH-RACE／GAP／BUSY／TEMPORAL（2026-12-05）：VR 半速補幀的幾條純邏輯規則
// （streaming/xr/xrsynthguard.h）的單元測試。不連 Qt、不連 OpenXR。
// 建置：g++ -std=c++17 -I../../app synth_guard_test.cpp -o synth_guard_test（見 build.sh）
#include "streaming/xr/xrsynthguard.h"

#include <cmath>
#include <cstdio>
#include <vector>

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            g_Fail++;                                                 \
            std::printf("FAIL line %d: %s | %s\n", __LINE__, #cond, msg); \
        }                                                             \
    } while (0)

using xrsynth::RaceFix;
using xrsynth::raceFix;
using xrsynth::topHalfY;
using xrsynth::extrapolateK;
using xrsynth::pairSpan;
using xrsynth::skipSynthHalf;
using xrsynth::temporalDropMask;
using xrsynth::temporalKeep;
using xrsynth::temporalScale;

int main()
{
    // ---- 情況 A：這一格要顯示補出來的那一半，下一張影像的第一次 release 進來了 ----
    {
        // 新的快照已經換上來、分塊場次：全部改用新的那一張（姿態、注視點那兩塊），並且算它顯示過一次
        const RaceFix f = raceFix(true, true, true, true);
        CHECK(f.rebuild, "must leave the synthesized half");
        CHECK(f.countGuard, "counted as a guard");
        CHECK(f.poseFromNew, "pose of the frame that is really shown");
        CHECK(f.insetFromNew, "gaze quads follow the frame that is really shown");
        CHECK(f.markShown, "next slot shows its synthesized half");
        CHECK(!f.relatch, "bookkeeping stays with the original frame (as before)");
    }
    {
        // 新的快照還沒換上來：姿態只能沿用原本的，但一樣要離開下半（注視點那兩塊用原本那一張的上半）
        const RaceFix f = raceFix(true, false, false, true);
        CHECK(f.rebuild && f.countGuard, "still rebuilt and counted");
        CHECK(!f.poseFromNew && !f.insetFromNew, "nothing newer to take the pose or gaze tiles from");
        CHECK(!f.markShown, "no newer frame to mark");
    }
    {
        // 新的那一張沒有注視點那兩塊（剛切換版面）：projection 照樣換，quad 用原本那一張的上半
        const RaceFix f = raceFix(true, true, false, true);
        CHECK(f.rebuild && f.poseFromNew, "projection follows the new frame");
        CHECK(!f.insetFromNew, "gaze quads stay on the original frame's top half");
    }
    {
        // 不分塊的場次：沒有注視點的 quad，規則相同
        const RaceFix f = raceFix(true, true, false, false);
        CHECK(f.rebuild && f.poseFromNew && f.markShown && !f.insetFromNew, "no gaze quads involved");
    }

    // ---- 情況 B：這一格要顯示真的那一半，進來的是下一張影像 ----
    {
        const RaceFix f = raceFix(false, true, true, true);
        CHECK(f.rebuild && f.poseFromNew && f.insetFromNew, "pose and gaze tiles of the frame that is really shown");
        CHECK(f.relatch, "this slot is accounted to the new frame");
        CHECK(f.markShown, "next slot shows its synthesized half");
        CHECK(!f.countGuard, "not a guard: the top half was going to be shown anyway");
    }
    {
        const RaceFix f = raceFix(false, true, false, false);
        CHECK(f.rebuild && f.poseFromNew && f.relatch && !f.insetFromNew, "no gaze quads: projection only");
    }
    {
        // 圖層裡有注視點的 quad、新的那一張卻沒有那兩塊：不換（quad 會貼到不存在的區域）
        const RaceFix f = raceFix(false, true, false, true);
        CHECK(!f.rebuild && !f.relatch && !f.markShown && !f.poseFromNew, "left alone");
    }

    // ---- 情況 C：同一張的第二次 release，或新的快照還沒換上來 ----
    {
        const RaceFix f = raceFix(false, false, false, true);
        CHECK(!f.rebuild && !f.relatch && !f.markShown && !f.countGuard && !f.poseFromNew && !f.insetFromNew, "nothing to do");
        const RaceFix g = raceFix(false, false, true, false);  // newHasInset 在 haveNew 為假時不該有作用
        CHECK(!g.rebuild && !g.insetFromNew, "newHasInset is ignored without a new frame");
    }

    // ---- 注視點那一塊的列位置換回上半 ----
    // 分塊 1440：一張影像高 2880（全視野一排＋注視點一排），補出來的那一半從第 2880 列開始；注視點那一塊在各自那一半的第 1440 列
    CHECK(topHalfY(2880 + 1440, 2880) == 1440, "synthesized half -> top half");
    CHECK(topHalfY(1440, 0) == 1440, "already the top half (synthTop 0 = showing the top half)");
    CHECK(topHalfY(1440, 2880) == 1440, "a rect that is already in the top half is left alone");
    CHECK(topHalfY(2880, 2880) == 0, "first row of the synthesized half");
    CHECK(topHalfY(0, 2880) == 0, "row 0 stays");

    // ---- §VR-SYNTH-GAP：這一張與上一張差幾個串流週期 ----
    {
        const long long P = 1250;  // 72 fps 的 90 kHz pts
        CHECK(pairSpan(P, P) == 1.0f, "adjacent frames");
        CHECK(pairSpan(P * 16 / 10, P) == 1.0f, "up to 1.6 periods still counts as adjacent (unchanged rule)");
        const float two = pairSpan(2 * P, P);
        CHECK(two > 1.99f && two < 2.01f, "one frame missing: span 2");
        CHECK(pairSpan(P * 26 / 10, P) > 2.5f, "2.6 periods is the last accepted gap");
        CHECK(pairSpan(P * 27 / 10, P) == 0.0f, "more than one frame missing: no synthesis");
        CHECK(pairSpan(3 * P, P) == 0.0f, "two frames missing");
        CHECK(pairSpan(0, P) == 0.0f && pairSpan(-P, P) == 0.0f, "no previous frame / time went backwards");
        CHECK(pairSpan(P, 0) == 0.0f, "no baseline yet");
        CHECK(pairSpan(2000000000LL, P) == 0.0f && pairSpan(P, 2000000000LL) == 0.0f, "absurd values are rejected");
        // 頭盔自己估的位移場跨 span 個週期，要推的仍是半個週期
        CHECK(extrapolateK(1.0f, false) == 0.5f, "adjacent: half a period of a one-period field");
        CHECK(std::fabs(extrapolateK(two, false) - 0.25f) < 0.002f, "one missing: a quarter of a two-period field");
        // 主機／遊戲給的向量是主機上相鄰兩張之間的量
        CHECK(extrapolateK(two, true) == 0.5f && extrapolateK(1.0f, true) == 0.5f, "host vectors are per host frame");
        CHECK(extrapolateK(0.0f, false) == 0.0f && extrapolateK(0.0f, true) == 0.0f, "no pair, no push");
        // 遊戲直接給的向量（頭部轉動要由 client 扣）：少一張時 client 手上的轉動跨兩個週期，扣不對 → 不補
        CHECK(xrsynth::gapUsableForVectors(1.0f, true) && xrsynth::gapUsableForVectors(1.0f, false), "adjacent frames: both kinds usable");
        CHECK(!xrsynth::gapUsableForVectors(two, true), "one missing + rotation subtracted on the client: not usable");
        CHECK(xrsynth::gapUsableForVectors(two, false), "one missing + rotation already subtracted on the host: usable");
        CHECK(!xrsynth::gapUsableForVectors(0.0f, false), "no pair");
    }

    // ---- §VR-SYNTH-BUSY ----
    CHECK(skipSynthHalf(true, false), "a newer frame is waiting: the synthesized half would never be shown");
    CHECK(!skipSynthHalf(false, false), "nothing waiting: draw it");
    CHECK(!skipSynthHalf(true, true), "hold-extrapolated frames are never skipped");

    // ---- §VR-SYNTH-TEMPORAL：上一組能不能拿來核對 ----
    CHECK(temporalScale(true, 1000, 1000, 1250, 1250) == 1.0f, "consecutive pairs of equal span");
    CHECK(std::fabs(temporalScale(true, 1000, 1000, 1250, 2500) - 2.0f) < 1e-4f, "this pair spans two periods");
    CHECK(std::fabs(temporalScale(true, 1000, 1000, 2500, 1250) - 0.5f) < 1e-4f, "previous pair spanned two periods");
    CHECK(temporalScale(false, 1000, 1000, 1250, 1250) == 0.0f, "no previous field");
    CHECK(temporalScale(true, 900, 1000, 1250, 1250) == 0.0f, "previous field belongs to another frame");
    CHECK(temporalScale(true, 1000, 1000, 0, 1250) == 0.0f && temporalScale(true, 1000, 1000, 1250, 0) == 0.0f, "bad spans");
    CHECK(temporalScale(true, 1000, 1000, 1250, 5000) == 0.0f, "spans too different to compare");
    // 單一格
    CHECK(temporalKeep(4.0f, 0.0f, 4.0f, 0.0f, 1.0f), "same motion in both frames");
    CHECK(temporalKeep(4.0f, 0.0f, 2.5f, 1.0f, 1.0f), "within half the length plus one cell");
    CHECK(!temporalKeep(4.0f, 0.0f, 0.0f, 0.0f, 1.0f), "was still last frame (4 > 2 + 1)");
    CHECK(!temporalKeep(4.0f, 0.0f, -4.0f, 0.0f, 1.0f), "reversed");
    CHECK(temporalKeep(1.5f, 0.0f, 0.0f, 0.0f, 1.0f), "small motions pass (1.5 <= 0.75 + 1)");
    CHECK(!temporalKeep(1.5f, 0.0f, 0.0f, 0.0f, 0.5f), "tolerance is a parameter (1/16 grid: half a cell)");

    // ---- §VR-SYNTH-TEMPORAL：主機協力向量的網格 ----
    {
        // 64x16 的並排網格（每眼 32x16），unit＝1/4096：一格（1/64 UV）＝64 個計數
        const int W = 64, H = 16;
        const float unit = 1.0f / 4096.0f;
        std::vector<int16_t> pvx(W * H, 0), pvy(W * H, 0), cvx(W * H, 0), cvy(W * H, 0);
        std::vector<uint8_t> drop;
        xrsynth::HeadTurn still;  // 頭不動
        // 一個往右移的物體（內容每張往右 2 格 → 向量 uv_prev − uv_cur ＝ −2 格）：上一張在 x＝8..11，這一張在 x＝10..13
        const int16_t v = static_cast<int16_t>(-2 * 64);
        for (int y = 4; y < 8; y++) {
            for (int x = 8; x < 12; x++) { pvx[y * W + x] = v; }
            for (int x = 10; x < 14; x++) { cvx[y * W + x] = v; }
        }
        // 一格配錯：上一張那個位置沒有東西在動
        cvx[12 * W + 20] = static_cast<int16_t>(5 * 64);
        cvy[12 * W + 20] = static_cast<int16_t>(-3 * 64);
        // 右眼裡一格、上一張的位置落在那一眼的影像外面（從視野外進來）：沒得核對 → 採用
        cvx[2 * W + 62] = static_cast<int16_t>(3 * 64);
        xrsynth::MvGrid cur{cvx.data(), cvy.data(), W, H, unit};
        xrsynth::MvGrid prev{pvx.data(), pvy.data(), W, H, unit};
        const int n = temporalDropMask(cur, prev, still, 1.0f, 1.0f, drop);
        CHECK(drop.size() == static_cast<size_t>(W * H), "mask covers the grid");
        CHECK(n == 1, "exactly the mismatched cell is dropped");
        CHECK(drop[12 * W + 20] == 1, "the mismatch");
        bool objKept = true;
        for (int y = 4; y < 8; y++) {
            for (int x = 10; x < 14; x++) { objKept = objKept && drop[y * W + x] == 0; }
        }
        CHECK(objKept, "the moving object keeps its vectors");
        CHECK(drop[2 * W + 62] == 0, "content that came from outside the eye's image cannot be checked: kept");

        // 上一份跨的時間是這一份的一半（scale 2）：上一份的向量乘 2 再比
        std::vector<int16_t> hvx(W * H, 0);
        for (int y = 4; y < 8; y++) {
            for (int x = 8; x < 12; x++) { hvx[y * W + x] = static_cast<int16_t>(-1 * 64); }
        }
        xrsynth::MvGrid half{hvx.data(), pvy.data(), W, H, unit};
        temporalDropMask(cur, half, still, 2.0f, 1.0f, drop);
        CHECK(drop[5 * W + 11] == 0, "scaled previous field agrees");

        // 頭往左轉（w.y > 0）：靜止的景物在影像裡往右移，同一塊內容在上一張的位置偏左（g.x < 0）。
        // 物體相對世界不動、但上一份的向量照影像位置擺在偏左 3 格的地方 → 帶上 g 才查得到
        xrsynth::HeadTurn turn;
        turn.tanW = 2.0f;
        turn.tanH = 2.0f;
        float gu = 0.0f, gv = 0.0f;
        turn.w[1] = 0.1f;
        xrsynth::headShiftUv(turn, 0.25f, 0.5f, &gu, &gv);
        CHECK(gu < 0.0f && std::fabs(gv) < 1e-6f, "turning left: content was further left in the previous image");
        CHECK(std::fabs(gu - (-0.5f * 0.1f / 2.0f)) < 1e-6f, "centre of the eye: -0.5 * w.y / tanW (SBS UV)");
        turn.w[1] = 0.0f;
        turn.w[0] = 0.1f;
        xrsynth::headShiftUv(turn, 0.25f, 0.5f, &gu, &gv);
        CHECK(gv < 0.0f && std::fabs(gu) < 1e-6f, "looking up: content was higher (smaller v) in the previous image");
        turn.w[0] = 0.0f;
        turn.w[1] = 2.0f * 2.0f * (3.0f / 64.0f);  // 中心處 g.x ＝ −3 格
        std::vector<int16_t> qvx(W * H, 0), rvx(W * H, 0);
        const int16_t v4 = static_cast<int16_t>(-4 * 64);  // 每張 4 格（2 格的話差距還在容許範圍內，分不出來）
        for (int y = 6; y < 10; y++) {
            for (int x = 14; x < 18; x++) { rvx[y * W + x] = v4; }     // 這一張：眼睛中央附近
            for (int x = 7; x < 11; x++) { qvx[y * W + x] = v4; }      // 上一張：偏左 3 格（頭部轉動）再加上自己的位移 4 格
        }
        xrsynth::MvGrid c2{rvx.data(), pvy.data(), W, H, unit};
        xrsynth::MvGrid p2{qvx.data(), pvy.data(), W, H, unit};
        const int withTurn = temporalDropMask(c2, p2, turn, 1.0f, 1.0f, drop);
        const int noTurn = temporalDropMask(c2, p2, still, 1.0f, 1.0f, drop);
        CHECK(withTurn == 0, "with the head turn accounted for, the object is found in the previous field");
        CHECK(noTurn > 0, "without it the lookup lands beside the object");

        // 尺寸不同或沒有上一份：全部採用
        xrsynth::MvGrid small{pvx.data(), pvy.data(), W / 2, H, unit};
        CHECK(temporalDropMask(cur, small, still, 1.0f, 1.0f, drop) == 0, "different grid: nothing dropped");
        CHECK(temporalDropMask(cur, prev, still, 0.0f, 1.0f, drop) == 0, "scale 0: nothing dropped");
    }

    if (g_Fail == 0) {
        std::printf("synth_guard_test: all checks passed\n");
        return 0;
    }
    std::printf("synth_guard_test: %d check(s) FAILED\n", g_Fail);
    return 1;
}
