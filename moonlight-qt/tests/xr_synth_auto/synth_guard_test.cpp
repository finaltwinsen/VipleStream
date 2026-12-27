// VipleStream 2.0 §VR-SYNTH-RACE／GAP／BUSY／TEMPORAL（2026-12-05）：VR 半速補幀的幾條純邏輯規則
// （streaming/xr/xrsynthguard.h）的單元測試。不連 Qt、不連 OpenXR。
// 建置：g++ -std=c++17 -I../../app synth_guard_test.cpp -o synth_guard_test（見 build.sh）
#include "streaming/xr/xrsynthguard.h"

#include <cmath>
#include <cstdio>
#include <string>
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


    // ---- §VR-SYNTH-SRVREF：主機協力向量一定要和「主機前一張的那一份」核對過才拿來補
    {
        using xrsynth::SrvRef;
        using xrsynth::srvCachedUsable;
        using xrsynth::srvPlan;
        CHECK(srvCachedUsable(true, 101u, true, 100u, true), "previous upload is the host's previous frame");
        CHECK(!srvCachedUsable(true, 102u, true, 100u, true), "one frame was skipped: the kept copy is two frames old");
        CHECK(!srvCachedUsable(true, 101u, false, 100u, true), "nothing kept yet");
        CHECK(!srvCachedUsable(true, 101u, true, 100u, false), "grid changed");
        CHECK(!srvCachedUsable(false, 101u, true, 100u, true), "no frame index");

        xrsynth::SrvPlan a = srvPlan(1.0f, true, false);
        CHECK(a.ref == SrvRef::Cached && a.extrapolate && a.turnScale == 1.0f, "adjacent + kept copy: as before");
        xrsynth::SrvPlan b = srvPlan(2.0f, false, true);
        CHECK(b.ref == SrvRef::Ring && b.extrapolate, "one frame skipped on the client: reference comes from the receive ring");
        CHECK(std::fabs(b.turnScale - 0.5f) < 1e-6f, "the client's head turn spans two periods, the vectors one");
        xrsynth::SrvPlan c = srvPlan(1.0f, false, true);
        CHECK(c.ref == SrvRef::Ring && c.extrapolate && c.turnScale == 1.0f, "previous vectors arrived late: still checked");
        xrsynth::SrvPlan d = srvPlan(2.0f, false, false);
        CHECK(d.ref == SrvRef::None && !d.extrapolate, "no reference: this frame is NOT extrapolated (was: pushed unchecked)");
        xrsynth::SrvPlan e = srvPlan(1.0f, false, false);
        CHECK(!e.extrapolate, "adjacent but the previous vectors were lost: not extrapolated either");
        xrsynth::SrvPlan f0 = srvPlan(0.0f, true, true);
        CHECK(!f0.extrapolate && f0.ref == SrvRef::None, "no usable pair");

        // 一段序列：每張（主機序號、client 有沒有畫補幀那一半、向量有沒有到）。舊規則＝只有「上一張也上傳過而且相鄰」才核對，
        // 其餘照推；新規則＝沒核對過的不推。數「沒核對就推出去」的張數
        struct Ev { uint32_t idx; bool drawn; bool mvArrived; };
        const Ev seq[] = {{100, true, true}, {101, true, true}, {102, false, true} /* busy-skip */, {103, true, true},
                          {104, true, false} /* vectors lost */, {105, true, true}, {106, false, true} /* overwritten */,
                          {107, true, true}, {108, true, true}};
        int oldUnchecked = 0, newUnchecked = 0, newPushed = 0, newHeld = 0;
        bool cachedValid = false;
        uint32_t cachedIdx = 0;
        uint32_t lastDrawn = 0;
        bool haveLast = false;
        for (const Ev& ev : seq) {
            if (!ev.drawn) {
                continue;  // 沒進補幀那一段：手上留著的那一份不會更新
            }
            const float span = haveLast ? static_cast<float>(ev.idx - lastDrawn) : 0.0f;
            lastDrawn = ev.idx;
            haveLast = true;
            if (!ev.mvArrived) {
                continue;  // 沒有向量：這一張走頭盔自己估的那一條
            }
            const bool cu = srvCachedUsable(true, ev.idx, cachedValid, cachedIdx, true);
            bool ring = false;
            if (!cu) {
                for (const Ev& q : seq) {
                    ring = ring || (q.idx + 1u == ev.idx && q.mvArrived);
                }
            }
            const xrsynth::SrvPlan pl = srvPlan(span, cu, ring);
            // 舊規則：span > 0 就推；核對只在 span == 1 而且手上那一份相鄰
            if (span > 0.0f && !(span == 1.0f && cu)) {
                oldUnchecked++;
            }
            if (pl.extrapolate) {
                newPushed++;
                newUnchecked += pl.ref == SrvRef::None ? 1 : 0;
            }
            else if (span > 0.0f) {
                newHeld++;
            }
            cachedValid = true;
            cachedIdx = ev.idx;
        }
        CHECK(oldUnchecked == 3, "old rule: 103 (after a skip), 105 (after lost vectors) and 107 were pushed unchecked");
        CHECK(newUnchecked == 0, "new rule: nothing is pushed unchecked");
        CHECK(newHeld == 1, "only the frame after the LOST vectors (105) is held; skipped/overwritten ones are checked via the ring");
        CHECK(newPushed == 4, "101, 103, 107 and 108 are still synthesized (100 has no previous frame)");

        // §VR-SYNTH-SRVREF：沒有自己的向量可上傳（向量沒到，或到了卻沒有前一張可以核對）時，貼圖裡上一份還能不能沿用
        {
            using xrsynth::srvReuseUsable;
            // 中間缺一份：第 101 張向量沒到，第 102 張自己的到了卻沒得核對，貼圖裡還是第 100 張核對過的 → 沿用
            CHECK(srvReuseUsable(true, true, true, 102u, 100u, false, false, true), "one missing frame: reuse the texture's earlier field");
            // 連缺兩份：貼圖是第 100 張、現在第 103 張 → 差 3，太舊不沿用
            CHECK(!srvReuseUsable(true, true, true, 103u, 100u, false, false, true), "two missing frames: too old to reuse");
            // 索引回繞：0xFFFFFFFF → 1 差 2 可以沿用；0xFFFFFFFE → 1 差 3 不可以（無符號相減）
            CHECK(srvReuseUsable(true, true, true, 1u, 0xFFFFFFFFu, false, false, true), "index wrap: two frames apart is still reuse");
            CHECK(!srvReuseUsable(true, true, true, 1u, 0xFFFFFFFEu, false, false, true), "index wrap: three frames apart is too old");
            CHECK(srvReuseUsable(true, true, true, 0u, 0xFFFFFFFEu, false, false, true), "index wrap through zero: two frames apart");
            // 貼圖無效（重建失敗或從沒上傳過）→ 不沿用
            CHECK(!srvReuseUsable(true, false, true, 102u, 100u, false, false, true), "invalid texture: no reuse");
            // 時間軸關著 → 不沿用（走原本的路）
            CHECK(!srvReuseUsable(false, true, true, 102u, 100u, false, false, true), "timeline off: no reuse");
            // 沒有幀號、重送幀、主機停用、配對不成立都不沿用（和「向量沒到」那條共用同一個函式）
            CHECK(!srvReuseUsable(true, true, false, 102u, 100u, false, false, true), "no frame index: no reuse");
            CHECK(!srvReuseUsable(true, true, true, 102u, 100u, true, false, true), "repeat frame: no reuse");
            CHECK(!srvReuseUsable(true, true, true, 102u, 100u, false, true, true), "host turned vectors off: no reuse");
            CHECK(!srvReuseUsable(true, true, true, 102u, 100u, false, false, false), "pair not consecutive / turned too far: no reuse");
        }

        // 靜止的選單整塊被配錯（上一份那裡是 0）：核對後整塊歸零；沒核對就是整塊被推走
        const int W = 64, H = 16;
        const float unit = 1.0f / 4096.0f;  // 64 單位＝1 格
        std::vector<int16_t> pvx(W * H, 0), pvy(W * H, 0), cvx(W * H, 0), cvy(W * H, 0);
        std::vector<uint8_t> drop;
        for (int y = 4; y < 12; y++) {
            for (int x = 6; x < 18; x++) {
                cvx[y * W + x] = static_cast<int16_t>(6 * 64);  // 12x8 格、每格 6 格的假位移
            }
        }
        xrsynth::MvGrid cur{cvx.data(), cvy.data(), W, H, unit};
        xrsynth::MvGrid prev{pvx.data(), pvy.data(), W, H, unit};
        xrsynth::HeadTurn still;
        still.tanW = 2.0f;
        still.tanH = 2.0f;
        CHECK(temporalDropMask(cur, prev, still, 1.0f, 1.0f, drop) == 96, "a whole mismatched block is dropped once there is a reference");

        // 中間少一張、頭在轉：真的在動的東西（兩份向量一致）要用縮回一個週期的轉動才找得到
        std::vector<int16_t> rvx(W * H, 0), qvx(W * H, 0);
        const int16_t v4 = static_cast<int16_t>(-4 * 64);
        for (int y = 6; y < 10; y++) {
            for (int x = 14; x < 18; x++) { rvx[y * W + x] = v4; }  // 這一份：眼睛中央附近，每個週期 4 格
            for (int x = 7; x < 11; x++) { qvx[y * W + x] = v4; }   // 主機前一張：偏左 3 格（一個週期的頭部轉動）＋自己的 4 格
        }
        xrsynth::MvGrid c2{rvx.data(), pvy.data(), W, H, unit};
        xrsynth::MvGrid p2{qvx.data(), pvy.data(), W, H, unit};
        const float wPerPeriod = 2.0f * 2.0f * (3.0f / 64.0f);  // 一個週期的轉動：中心處 3 格
        xrsynth::HeadTurn client2;  // client 手上兩張差兩個週期：轉動量是兩倍
        client2.tanW = 2.0f;
        client2.tanH = 2.0f;
        client2.w[1] = 2.0f * wPerPeriod;
        xrsynth::HeadTurn scaled = client2;
        scaled.w[1] = client2.w[1] * srvPlan(2.0f, false, true).turnScale;
        CHECK(temporalDropMask(c2, p2, scaled, 1.0f, 1.0f, drop) == 0, "gap: with the turn scaled to one period the moving object is kept");
        CHECK(temporalDropMask(c2, p2, client2, 1.0f, 1.0f, drop) > 0, "gap: with the unscaled two-period turn it would be dropped");
    }

    // ---- §VR-SYNTH-DUAL-TILES：只看這一張的條件 ----
    CHECK(xrsynth::synthThisPicture(xrsynth::SynthBlock::None, true, true, true), "tiles with the gaze position");
    CHECK(xrsynth::synthThisPicture(xrsynth::SynthBlock::None, false, false, false), "no tiles: the gaze position does not matter");
    CHECK(!xrsynth::synthThisPicture(xrsynth::SynthBlock::None, true, true, false), "tiles without the gaze position");
    CHECK(!xrsynth::synthThisPicture(xrsynth::SynthBlock::None, true, false, true) &&
              !xrsynth::synthThisPicture(xrsynth::SynthBlock::None, true, false, false),
          "a tiled picture drawn as a plain one (old swapchain size)");
    CHECK(!xrsynth::synthThisPicture(xrsynth::SynthBlock::RightMissing, false, false, false) &&
              !xrsynth::synthThisPicture(xrsynth::SynthBlock::Load, true, true, true),
          "any block reason wins");

    // ---- §VR-SYNTH-DUAL：synthBlock 全組合（8 個輸入）
    {
        using xrsynth::SynthBlock;
        for (int m = 0; m < 256; m++) {
            xrsynth::SynthBlockIn i;
            i.dual = m & 1;
            i.tiles = m & 2;
            i.rightPresent = m & 4;
            i.unavailable = m & 8;
            i.synthFailed = m & 16;
            i.directFailed = m & 32;
            i.hostVectorsMissing = m & 64;
            i.loadOff = m & 128;
            SynthBlock want = SynthBlock::None;  // 由後往前蓋：最後留下的就是順序最前面的
            if (i.loadOff) { want = SynthBlock::Load; }
            if (i.dual && i.hostVectorsMissing) { want = SynthBlock::NoVectors; }
            if (i.dual && !i.rightPresent) { want = SynthBlock::RightMissing; }
            if (i.tiles && i.directFailed) { want = SynthBlock::DirectPassFailed; }
            if (i.synthFailed) { want = SynthBlock::SynthFailed; }
            if (i.unavailable) { want = SynthBlock::Unavailable; }
            CHECK(xrsynth::synthBlock(i) == want, "synthBlock for every combination");
            CHECK(std::string(xrsynth::synthBlockText(want)) != "?", "every reason has a text");
            if (i.dual && i.rightPresent && !i.hostVectorsMissing) {
                // §VR-SYNTH-DUAL-TILES：右眼在、也沒有指定主機向量時，一卡一眼和單顯卡能不能補完全一樣（分塊也是）
                xrsynth::SynthBlockIn one = i;
                one.dual = false;
                CHECK(xrsynth::synthBlock(i) == xrsynth::synthBlock(one), "dual GPU: same answer as single GPU");
            }
            if (!i.dual && !i.unavailable && !i.loadOff) {
                // 單顯卡：和 2026-12-20 以前 doSynth 的條件一樣（建不起來的那一種，補幀的配置本來就開不了）
                for (int pendInset = 0; pendInset < 2; pendInset++) {
                    const bool before = !i.synthFailed && !(i.tiles && (i.directFailed || !pendInset));
                    const bool after = xrsynth::synthThisPicture(xrsynth::synthBlock(i), i.tiles, i.tiles, pendInset != 0);
                    CHECK(before == after, "single GPU: same condition as before");
                }
            }
        }
    }
    // ---- §VR-SYNTH-DUAL：哪些場次會真的受影響
    {
        using xrsynth::SynthBlock;
        for (int b = 0; b <= static_cast<int>(SynthBlock::Load); b++) {
            CHECK(xrsynth::synthAllowed(false, static_cast<SynthBlock>(b)), "single GPU: the gate never looks at the reason");
            CHECK(xrsynth::synthAllowed(true, static_cast<SynthBlock>(b)) == (b == 0), "dual GPU: any reason keeps it off");
        }
        // §VR-RT-PACE：更新率階梯排模式時只有整場的原因才不排補幀的模式
        for (int b = 0; b <= static_cast<int>(SynthBlock::Load); b++) {
            const SynthBlock sb = static_cast<SynthBlock>(b);
            const bool passing = sb == SynthBlock::None || sb == SynthBlock::Load || sb == SynthBlock::RightMissing;
            CHECK(xrsynth::synthInLadder(false, sb), "single GPU: the ladder never looks at the reason");
            CHECK(xrsynth::synthInLadder(true, sb) == passing, "dual GPU: only session-long reasons remove the synthesis modes");
        }
        CHECK(xrsynth::loadGuardActs(true) && !xrsynth::loadGuardActs(false), "the load guard only acts in dual-GPU sessions");
        for (int m = 0; m < 16; m++) {
            const bool half = m & 1, on = m & 2, dual = m & 4, off = m & 8;
            CHECK(xrsynth::pausedByLoad(half ? 2 : 1, on, dual, off) == (half && !on && dual && off), "status panel: paused by load");
        }
        xrsynth::DualSwitch s1;
        CHECK(!s1.onFrame(false) && !s1.onFrame(false), "single GPU: never a switch");
        xrsynth::DualSwitch s2;
        CHECK(s2.onFrame(true) && !s2.onFrame(true) && s2.onFrame(false) && !s2.onFrame(false) && s2.onFrame(true), "one switch per change");
    }
    // ---- §VR-SYNTH-DUAL：手動場次的開關
    {
        xrsynth::ManualGate g;
        const uint64_t t0 = 100000000ull;
        CHECK(!g.update(false, t0) && !g.off(), "nothing blocked: no change");
        CHECK(g.update(true, t0 + 1) && g.off(), "blocked: off at once");
        CHECK(!g.update(true, t0 + 2), "still blocked: reported once");
        CHECK(!g.update(false, t0 + 1 + xrsynth::ManualGate::kReOnMinUs - 1) && g.off(), "not back on before the minimum gap");
        CHECK(g.update(false, t0 + 1 + xrsynth::ManualGate::kReOnMinUs) && !g.off(), "back on after the gap");
        CHECK(g.update(true, t0 + 60000000ull), "off again");
        CHECK(!g.update(false, t0), "clock went backwards: wait again");
        CHECK(g.update(false, t0 + xrsynth::ManualGate::kReOnMinUs), "and then back on");
    }
    // ---- §VR-SRVMV-AUTO：最近新影像幀的命中率決定只用主機的／自己估（HostMvAutoSwitch）
    {
        using Auto = xrsynth::HostMvAutoSwitch;
        using Sample = Auto::Sample;
        const auto hits = [](Auto& a, int n) {
            int sw = 0;
            for (int i = 0; i < n; i++) {
                sw += a.note(Sample::Hit) ? 1 : 0;
            }
            return sw;
        };
        const auto misses = [](Auto& a, int n) {
            int sw = 0;
            for (int i = 0; i < n; i++) {
                sw += a.note(Sample::Miss) ? 1 : 0;
            }
            return sw;
        };
        {   // 切回去沒多久又切下來（自己估時看起來都有到、要用時來不及）：下一次等的時間加倍
            Auto a;
            hits(a, 72);
            CHECK(a.hostOnly(), "steady vectors are used");
            int wait = 0;
            int last = 0;
            for (int round = 0; round < 4; round++) {
                while (a.hostOnly()) {
                    a.note(Sample::Miss);
                }
                wait = 0;
                while (!a.hostOnly() && wait < 10000) {
                    a.note(Sample::Hit);
                    wait++;
                }
                CHECK(wait > last && wait <= static_cast<int>(Auto::kMaxHold), "each quick relapse waits longer");
                last = wait;
            }
            hits(a, static_cast<int>(Auto::kFlapFrames) + 1);  // 穩定用了半分鐘以上：等待回到原本的長度
            while (a.hostOnly()) {
                a.note(Sample::Miss);
            }
            wait = 0;
            while (!a.hostOnly() && wait < 10000) {
                a.note(Sample::Hit);
                wait++;
            }
            CHECK(wait <= 2 * Auto::kBackWindow, "a long stable stretch clears the penalty");
        }
        const auto pattern = [](Auto& a, const bool* p, int len, int cycles) {
            int sw = 0;
            for (int c = 0; c < cycles; c++) {
                for (int i = 0; i < len; i++) {
                    sw += a.note(p[i] ? Sample::Hit : Sample::Miss) ? 1 : 0;
                }
            }
            return sw;
        };
        const bool p20[] = {true, false, false, false, false};                    // 兩成
        const bool p50[] = {true, false};                                         // 五成
        const bool p90[] = {true, true, true, true, true, true, true, true, true, false};  // 九成

        // 全到：開場不到 18 張不切，第 18 張命中採用主機向量，之後保持
        {
            Auto a;
            CHECK(a.mode() == Auto::Mode::Local && a.counted() == 0 && a.ratePct(36) == 0, "starts estimating itself");
            CHECK(hits(a, 17) == 0 && !a.hostOnly(), "opening: 17 hits are not judged yet");
            CHECK(a.note(Sample::Hit) && a.hostOnly(), "opening: the 18th hit adopts host vectors");
            CHECK(hits(a, 200) == 0 && a.hostOnly() && a.ratePct(36) == 100, "all hit: stays on host vectors");
        }
        // 全不到：永遠自己估
        {
            Auto a;
            CHECK(misses(a, 500) == 0 && !a.hostOnly(), "all miss: never adopts host vectors");
        }
        // 兩成：自己估時不上切；用主機向量時在一個判斷窗內掉下來，之後不再切上來
        {
            Auto a;
            CHECK(pattern(a, p20, 5, 100) == 0 && !a.hostOnly(), "20%: estimating itself never switches up");
        }
        {
            Auto a;
            hits(a, 18);
            CHECK(a.hostOnly(), "20%: precondition is host vectors");
            int downAt = -1;
            for (int i = 0; i < 36 && downAt < 0; i++) {
                if (a.note(p20[i % 5] ? Sample::Hit : Sample::Miss)) {
                    downAt = i;
                }
            }
            CHECK(downAt >= 0 && !a.hostOnly(), "20%: drops to estimating itself within one window");
            CHECK(pattern(a, p20, 5, 40) == 0 && !a.hostOnly(), "20%: stays estimating itself");
        }
        // 五成：兩邊一樣——上不去（<95%）、下來（<70%）
        {
            Auto a;
            CHECK(pattern(a, p50, 2, 250) == 0 && !a.hostOnly(), "50%: estimating itself never switches up");
        }
        {
            Auto a;
            hits(a, 18);
            int sw = 0;
            for (int i = 0; i < 500 && a.hostOnly(); i++) {
                sw += a.note(p50[i % 2] ? Sample::Hit : Sample::Miss) ? 1 : 0;
            }
            CHECK(sw == 1 && !a.hostOnly(), "50%: host vectors drop to estimating itself once");
        }
        // 九成在滯後區間（70～95）：兩邊都不切換
        {
            Auto a;
            CHECK(pattern(a, p90, 10, 50) == 0 && !a.hostOnly(), "90%: estimating itself stays (below the 95% return bar)");
        }
        {
            Auto a;
            hits(a, 18);
            CHECK(pattern(a, p90, 10, 50) == 0 && a.hostOnly(), "90%: host vectors stay (above the 70% drop bar)");
        }
        // 剛開場：不到 18 張不判斷命中率；採用後下切也要等窗夠大（18 命中後連續 7 張不到、8 張到才第 8 張下來）
        {
            Auto a;
            int sw = 0;
            for (int i = 0; i < 17; i++) {
                sw += a.note(i % 2 == 0 ? Sample::Hit : Sample::Miss) ? 1 : 0;
            }
            CHECK(sw == 0 && !a.hostOnly() && a.counted() == 17, "opening: 17 alternating frames are not judged yet");
        }
        {
            Auto a;
            hits(a, 18);
            CHECK(a.hostOnly(), "opening drop: precondition is host vectors");
            CHECK(misses(a, 7) == 0 && a.hostOnly() && a.ratePct(36) == 72, "opening drop: 18/25 still above the bar");
            CHECK(misses(a, 1) == 1 && !a.hostOnly() && a.ratePct(36) == 69, "opening drop: 18/26 falls below the bar");
        }
        // 來回切換的滯後：穩態用主機（滿 72 張）→ 11 張不到才掉下來 → 36 張全命中還不切回（上切要 1 秒窗 ≥95%）
        {
            Auto a;
            hits(a, 72);
            CHECK(a.hostOnly() && a.counted() == 72, "hysteresis: steady host vectors");
            CHECK(misses(a, 10) == 0 && a.hostOnly(), "hysteresis: 26/36 in the last window still stays");
            CHECK(misses(a, 1) == 1 && !a.hostOnly(), "hysteresis: 25/36 drops to estimating itself");
            CHECK(hits(a, 36) == 0 && !a.hostOnly(), "hysteresis: 36 straight hits are not enough to return");
            CHECK(hits(a, 36) == 0 && !a.hostOnly(), "hysteresis: a quick relapse doubles the 1-second wait");
            int sw = hits(a, 72);
            CHECK(sw == 1 && a.hostOnly(), "hysteresis: returns once the doubled wait is over");
            CHECK(pattern(a, p90, 10, 20) == 0 && a.hostOnly(), "hysteresis: 90% after returning does not drop again");
        }
        // 上切門檻精確值：窗內 68/72（94%）還不回、69/72（≥95%）回（最後一張必須命中才切，避免第一張主機幀沒得核對）
        {
            Auto a;
            misses(a, 200);
            CHECK(hits(a, 68) == 0 && !a.hostOnly() && a.ratePct(72) == 94, "return bar: 68/72 is still estimating itself");
            CHECK(hits(a, 1) == 1 && a.hostOnly() && a.ratePct(72) == 95, "return bar: 69/72 returns to host vectors");
        }
        // 不計的不要稀釋窗：重送幀／停用標記／RESET（呼叫端分類成 Skip）不改變模式、計數與命中率
        {
            Auto a;
            int sw = 0;
            for (int i = 0; i < 100; i++) {
                sw += a.note(Sample::Skip) ? 1 : 0;
            }
            CHECK(sw == 0 && a.counted() == 0 && !a.hostOnly(), "skip: repeats/pauses/resets alone count nothing");
            hits(a, 17);
            for (int i = 0; i < 50; i++) {
                a.note(Sample::Skip);
            }
            CHECK(!a.hostOnly() && a.counted() == 17, "skip: does not dilute the opening window");
            CHECK(a.note(Sample::Hit) && a.hostOnly(), "skip: the 18th counted hit still adopts");
            for (int i = 0; i < 1000; i++) {
                a.note(Sample::Skip);
            }
            CHECK(a.hostOnly() && a.counted() == 18 && a.ratePct(36) == 100, "skip: steady host mode is untouched");
            a.reset();
            CHECK(!a.hostOnly() && a.counted() == 0, "skip: reset starts over");
        }
        {
            Auto a;
            hits(a, 18);
            for (int i = 0; i < 100; i++) {
                a.note(Sample::Skip);
            }
            CHECK(misses(a, 7) == 0 && a.hostOnly(), "skip: misses after skipped frames count normally");
            CHECK(misses(a, 1) == 1 && !a.hostOnly(), "skip: the 8th counted miss still drops");
        }
    }
    // ---- §VR-SYNTH-SLOTS：時間分布
    {
        static xrsynth::TimeHist h;
        CHECK(h.take().n == 0 && h.take().p95Us == 0, "empty");
        for (int i = 1; i <= 100; i++) { h.add(static_cast<uint64_t>(i) * 100 + 10); }  // 0.11～10.01 ms
        xrsynth::TimeHist::Summary s = h.take();
        CHECK(s.n == 100 && s.p50Us == 5050 && s.p95Us == 9550, "percentiles");
        CHECK(h.take().n == 0, "taking clears it");
        h.add(1000000);
        s = h.take();
        CHECK(s.n == 1 && s.p50Us == 25550 && s.p95Us == 25550, "overflow goes to the last bin");
    }
    // ---- §VR-SYNTH-SLOTS：應補與補成的格數
    {
        using xrsynth::NoSynth;
        using Ev = xrsynth::SlotWindow::Ev;
        xrsynth::SlotWindow w;
        const uint32_t period = 6944;
        uint64_t t = 1000000000ull;
        CHECK(w.onSlot(false, true, false, NoSynth::None, period, t) == Ev::None, "synthesis off: nothing is counted");
        int restarts = 0, fulls = 0;
        // 每張影像三格：新的、應補的、多停的（斷流）——多停的不算。第 10 張起輪流沒補
        uint32_t due = 0;
        for (int i = 0; fulls == 0 && i < 5000; i++, t += period) {
            const int k = i % 3;
            const bool miss = (i / 3) % 10 == 9;
            const Ev e = w.onSlot(true, k == 0, k != 0 && !miss, miss ? NoSynth::Pending : NoSynth::None, period, t);
            restarts += e == Ev::Restart;
            fulls += e == Ev::Full;
            due += fulls == 0 && k == 1;
        }
        CHECK(restarts == 1 && fulls == 1, "one start, one full window");
        CHECK(w.last().due == due && due > 230 && due < 245, "one due slot per picture");
        CHECK(w.last().filled + w.last().why.total() == w.last().due, "filled and missed add up");
        CHECK(w.last().why.pending == w.last().why.total() && w.last().why.pending >= 22 && w.last().why.pending <= 25, "missed by reason");
        CHECK(w.last().periodUs == period, "the period goes with the window");
        CHECK(w.onSlot(true, true, false, NoSynth::None, 8333, t) == Ev::Restart, "refresh rate changed: start over");
        CHECK(w.onSlot(true, true, false, NoSynth::None, 8340, t + 8333) == Ev::None, "small jitter in the period does not");
        CHECK(w.onSlot(false, true, false, NoSynth::None, 8333, t + 2 * 8333) == Ev::None, "off");
        CHECK(w.onSlot(true, false, false, NoSynth::Other, 8333, t + 3 * 8333) == Ev::Restart, "on again: start over");
        // 從重複的格開始：還沒看到新影像，那幾格不是「應補」
        xrsynth::SlotWindow w2;
        const uint64_t u = 2000000000ull;
        CHECK(w2.onSlot(true, false, false, NoSynth::Other, period, u) == Ev::Restart, "starts on a repeated slot");
        CHECK(w2.onSlot(true, false, false, NoSynth::Other, period, u + period) == Ev::None, "still the old picture");
        CHECK(w2.onSlot(true, true, false, NoSynth::None, period, u + xrsynth::SlotWindow::kWindowUs) == Ev::Full && w2.last().due == 0,
              "repeats before the first new picture are not due");
    }

    if (g_Fail == 0) {
        std::printf("synth_guard_test: all checks passed\n");
        return 0;
    }
    std::printf("synth_guard_test: %d check(s) FAILED\n", g_Fail);
    return 1;
}
