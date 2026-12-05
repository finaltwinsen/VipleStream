/**
 * @file streaming/xr/xrsynthguard.h
 * @brief VR 半速補幀（§VR-SYNTH）的幾條規則，抽成純邏輯：不依賴 OpenXR／Qt／libplacebo，可以單獨編譯測試
 *        （tests/xr_synth_auto/synth_guard_test.cpp）。
 *
 * 1. §VR-SYNTH-RACE：「挑好要顯示哪一張」到 xrEndFrame 之間影像 render thread 又 release 了一張，這一格怎麼補救。
 * 2. §VR-SYNTH-GAP：中間少一張影像（網路掉了、或兩張幾乎同時到只畫了後面那張）時還能不能補、往前推多少。
 * 3. §VR-SYNTH-BUSY：下一張影像已經在等的時候，這一張補出來的那一半不必畫。
 * 4. §VR-SYNTH-TEMPORAL：位移要和「同一塊內容在上一張的位移」差不多才採用（主機協力向量在 client 端核對的那一份；
 *    頭盔自己估的那一條在 shader 裡做同一條規則，見 xrvideo.cpp kFlowFilterBody）。
 *
 * ---- §VR-SYNTH-RACE 的背景 ----
 * 補幀時每張串流影像 release 兩次——先是「上半＝真的那一張、下半還沒畫」，再是「上半真的、下半補出來的」。
 * runtime 在 xrEndFrame 用的是最後 release 的那一張 swapchain 影像，所以這段空窗裡多出來的那一次 release 有三種：
 *   A. 這一格要顯示補出來的那一半（下半），結果下一張影像的第一次 release 進來了：那一張的下半是更早以前的內容。
 *      → 改顯示上半（任何一張的上半都是真的）。注視點分塊的場次，注視點那兩塊也要跟著指回上半——2.0.430 以前只改了
 *        全視野那一層，注視點的 quad 還指著下半，那一格畫面中央是兩個串流幀以前補出來的影像（裁切位置也是舊的）。
 *   B. 這一格要顯示真的那一半（上半，這一張第一次被顯示），結果下一張影像的第一次 release 進來了：實際顯示的是
 *      下一張，姿態與注視點那兩塊的位置卻還是這一張的 → 頭在動的時候整個畫面跳一格。改用下一張自己的姿態與位置。
 *   C. 這一格要顯示真的那一半，進來的是同一張的第二次 release：上半內容相同，不必處理。
 */
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace xrsynth {

    // ---------------------------------------------------------------- §VR-SYNTH-RACE

    struct RaceFix {
        bool rebuild = false;       ///< projection 與各個 quad 要重建
        bool poseFromNew = false;   ///< 姿態用新發布的那一張（否則沿用原本那一張的）
        bool insetFromNew = false;  ///< 注視點那兩塊的裁切與位置用新發布的那一張（否則用原本那一張「上半」的）
        bool relatch = false;       ///< 這一格改記成顯示了新的那一張（情況 B；統計與輪替都換過去）
        bool countGuard = false;    ///< 記一次 synthGuard（情況 A）
        bool markShown = false;     ///< 新的那一張算已經顯示過一次：下一格輪到它補出來的那一半
    };

    /// @param synthShown   這一格原本挑的是補出來的那一半
    /// @param haveNew      發布的快照已經是另一張影像（序號不同、有姿態、同一代 swapchain）
    /// @param newHasInset  新的那一張帶注視點那兩塊（haveNew 為假時不看）
    /// @param insetsOn     這一格的圖層裡有注視點的 quad
    inline RaceFix raceFix(bool synthShown, bool haveNew, bool newHasInset, bool insetsOn)
    {
        RaceFix f;
        if (synthShown) {
            // 情況 A：一定要離開下半。新的快照還沒換上來時姿態只能沿用原本的（下一格就會對上）
            f.rebuild = true;
            f.countGuard = true;
            f.poseFromNew = haveNew;
            f.insetFromNew = haveNew && newHasInset;
            f.markShown = haveNew;
            return f;
        }
        if (!haveNew) {
            return f;  // 情況 C，或新的快照還沒換上來（這一格照舊，計入 mismatch）
        }
        if (insetsOn && !newHasInset) {
            // 圖層裡已經有注視點的 quad，新的那一張卻沒有那兩塊：quad 會貼到不存在的區域，不換（同 §VR-LATCH-RELATCH 的規則）
            return f;
        }
        // 情況 B
        f.rebuild = true;
        f.poseFromNew = true;
        f.insetFromNew = insetsOn;
        f.relatch = true;
        f.markShown = true;
        return f;
    }

    /// 注視點那一塊在 swapchain 上的列位置換回「上半」：synthTop＝補出來的那一半從第幾列開始（顯示上半時傳 0）
    inline int topHalfY(int y, int synthTop)
    {
        return (synthTop > 0 && y >= synthTop) ? y - synthTop : y;
    }

    // ---------------------------------------------------------------- §VR-SYNTH-GAP
    //
    // 原本的規則：這一張和上一張（上一次畫過的那一張）的時間差超過 1.6 個串流週期＝中間掉過幀 → 這一張不補，
    // 那一格重複顯示真的。12-05 外地場次（半速 72 fps）每 10 秒有 28～89 張這樣的影像（收到約 705、畫了約 655、
    // 補了約 610）：一半以上不是網路掉的，而是兩三張影像擠在一起到，render thread 還在畫上一張補出來的那一半
    //（GPU 3～7 ms），中間那張在信箱裡被後面的蓋掉。每一次都是「停一格再跳兩格」，而且剛好發生在畫面最需要補的時候。
    //
    // 新規則：只少一張（時間差 1.6～2.6 個週期）照樣補。頭盔自己估的位移場跨了 span 個週期，要推的仍是半個週期
    // → 推 0.5/span 倍；主機協力向量本來就是主機上相鄰兩張之間的量，不受 client 少畫一張影響，照推 0.5。
    // 少兩張以上（搜尋範圍不夠、內容差太多）維持不補。
    // 頭盔自己估的那一條另外要求「有上一張的位移場可以核對」（§VR-SYNTH-TEMPORAL）才補：跨兩個週期的位移場配錯比較多，
    // 離線模型裡沒核對的話快速轉頭時錯的像素比重複顯示還多（1.07% 對 0.78%），核對後各情境都比重複顯示好。

    /// 這一張與上一張的時間差是幾個串流週期。0＝不能補（不是往後、沒有基準、差太多）；1＝相鄰；1.6～2.6＝中間少一張。
    /// @param ptsDelta  這一張的 pts − 上一張的 pts（90 kHz；≤ 0 表示沒有上一張或時間倒退）
    /// @param nominal   一個串流週期的移動平均（同單位；≤ 0 表示還沒有基準）
    inline float pairSpan(long long ptsDelta, long long nominal)
    {
        if (ptsDelta <= 0 || nominal <= 0 || nominal > 1000000000LL || ptsDelta > 1000000000LL) {
            return 0.0f;
        }
        if (ptsDelta * 10 <= nominal * 16) {
            return 1.0f;
        }
        if (ptsDelta * 10 <= nominal * 26) {
            return static_cast<float>(static_cast<double>(ptsDelta) / static_cast<double>(nominal));
        }
        return 0.0f;
    }

    /// 補出來的那一格要把位移場乘上多少。span＝pairSpan() 的結果；perHostFrame＝位移場是主機相鄰兩張之間的量（協力向量）
    inline float extrapolateK(float span, bool perHostFrame)
    {
        if (!(span > 0.0f)) {
            return 0.0f;
        }
        return perHostFrame ? 0.5f : 0.5f / span;
    }

    /// 少一張的那一組（span > 1）能不能用外部給的向量補。needsClientRotation＝向量沒有扣頭部轉動、要由 client 用
    /// 「手上這兩張之間的轉動」來扣（遊戲直接給的向量）：少一張時那個轉動跨兩個週期、向量只有一個週期，扣不對 → 不補。
    /// 已經在主機扣掉轉動的向量（協力向量）不受影響。
    inline bool gapUsableForVectors(float span, bool needsClientRotation)
    {
        return span > 0.0f && !(span > 1.0f && needsClientRotation);
    }

    // ---------------------------------------------------------------- §VR-SYNTH-BUSY

    /// 真的那一半已經發布、正要畫補出來的那一半：下一張影像已經在信箱裡等（newerPending）的話，這一張補出來的那一半
    /// 不會被顯示（下一格輪到的是那一張真的），卻要讓 render thread 再忙 3～7 ms、期間再到的影像會把等著的那張蓋掉。
    /// 所以不畫。holdSynth＝這一張本身是「重送的舊遊戲幀」的續推（§VR-GAMEMV-HOLD），那條路的上半也是推出來的，不能略過。
    inline bool skipSynthHalf(bool newerPending, bool holdSynth)
    {
        return newerPending && !holdSynth;
    }

    // ---------------------------------------------------------------- §VR-SYNTH-TEMPORAL
    //
    // 區塊比對配錯的地方（物體移開後露出來的背景、重複的圖樣、畫面邊緣）每一張配到的位移都不一樣；真的在動的東西
    // 連續兩張的位移相近。所以：這一格的位移 r（已扣掉頭部轉動）要和「同一塊內容在上一張的位移」rp 差不多才採用——
    // |rp·scale − r| ≤ 0.5·|r| ＋ tol（單位：位移場的格）。內容在上一張的位置＝這一格 ＋ 頭部轉動 g ＋ r。
    // 代價：一個東西開始動的第一張不推（晚 14 ms 才開始補）；反向的那一張也不推（本來就會推過頭）。
    // 離線模型（scripts/steamframe/synth-check/synth_model.py）：轉頭＋揮手的情境整張 PSNR ＋2.4～3.0 dB，
    // 靜止區被拉歪的像素少 3～5 倍。

    /// 上一組的位移場能不能拿來核對這一組，以及要乘多少（兩組跨的時間不同時換算）。0＝不核對（這一組照舊全部採用）。
    /// @param prevValid     上一組的位移場還在（尺寸沒變、上一張真的估過）
    /// @param prevFramePts  上一組位移場是「哪一張影像」估出來的（它的 pts）
    /// @param pairPrevPts   這一組的上一張影像的 pts（兩者相同才是接著的兩組）
    /// @param prevSpanPts   上一組跨的時間（pts 差）
    /// @param curSpanPts    這一組跨的時間
    inline float temporalScale(bool prevValid, long long prevFramePts, long long pairPrevPts, long long prevSpanPts,
                               long long curSpanPts)
    {
        if (!prevValid || prevFramePts != pairPrevPts || prevSpanPts <= 0 || curSpanPts <= 0) {
            return 0.0f;
        }
        const double s = static_cast<double>(curSpanPts) / static_cast<double>(prevSpanPts);
        return (s >= 0.4 && s <= 2.6) ? static_cast<float>(s) : 0.0f;
    }

    /// 單一格的判斷（格為單位）：true＝採用
    inline bool temporalKeep(float rx, float ry, float prx, float pry, float tolCells)
    {
        const float len = std::sqrt(rx * rx + ry * ry);
        const float dx = prx - rx, dy = pry - ry;
        return std::sqrt(dx * dx + dy * dy) <= 0.5f * len + tolCells;
    }

    /// 主機協力向量的網格（兩眼並排、均勻空間；值×unit＝整張並排影像的 UV 位移，上一張的位置 − 這一張的位置 − 頭部轉動）
    struct MvGrid {
        const int16_t* vx = nullptr;
        const int16_t* vy = nullptr;
        int w = 0;
        int h = 0;
        float unit = 0.0f;
    };

    /// 兩張影像之間的頭部轉動與每眼的投影（算「同一塊內容在上一張的位置」用；公式同 xrvideo.cpp kFlowBody 沒有注視點變形的情況）
    struct HeadTurn {
        float w[3] = {0.0f, 0.0f, 0.0f};  ///< 2·(q_prev⁻¹·q_cur).xyz（弧度，機體座標）
        float tanW = 1.0f, tanH = 1.0f;   ///< 一眼的水平／垂直視角（左右、上下兩個半角的 tan 相加）
        float cx[2] = {0.5f, 0.5f};       ///< 每眼正前方在該眼影像裡的水平位置（0..1）
        float cy[2] = {0.5f, 0.5f};       ///< 垂直位置
    };

    /// 這一格（並排影像 UV）因為頭部轉動在上一張裡偏了多少（UV）
    inline void headShiftUv(const HeadTurn& t, float u, float v, float* gu, float* gv)
    {
        const int eye = u >= 0.5f ? 1 : 0;
        const float ex = (eye ? u - 0.5f : u) * 2.0f;
        const float tx = (ex - t.cx[eye]) * t.tanW;
        const float ty = -(v - t.cy[eye]) * t.tanH;
        const float dtx = t.w[1] * (1.0f + tx * tx) + t.w[2] * ty - t.w[0] * tx * ty;
        const float dty = -t.w[0] * (1.0f + ty * ty) - t.w[2] * tx + t.w[1] * tx * ty;
        *gu = -0.5f * dtx / t.tanW;
        *gv = dty / t.tanH;
    }

    /// 核對 cur 的每一格，drop[i]＝1 表示這一格不採用（當成 0）。回傳不採用的格數。
    /// prev 與 cur 的網格尺寸要相同（不同就全部採用、回傳 0）。scale＝temporalScale() 的結果（> 0 才呼叫）。
    /// 上一張的位置落在那一眼的影像外面（東西從視野外進來）＝沒得核對，採用。
    inline int temporalDropMask(const MvGrid& cur, const MvGrid& prev, const HeadTurn& turn, float scale, float tolCells,
                                std::vector<uint8_t>& drop)
    {
        const size_t cells = static_cast<size_t>(cur.w > 0 ? cur.w : 0) * static_cast<size_t>(cur.h > 0 ? cur.h : 0);
        drop.assign(cells, 0);
        if (cells == 0 || cur.w != prev.w || cur.h != prev.h || cur.w < 4 || cur.h < 2 || !(scale > 0.0f) ||
            cur.vx == nullptr || cur.vy == nullptr || prev.vx == nullptr || prev.vy == nullptr) {
            return 0;
        }
        const int w = cur.w, h = cur.h, hw = w / 2;
        const float fw = static_cast<float>(w), fh = static_cast<float>(h);
        int dropped = 0;
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const size_t i = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
                if (cur.vx[i] == 0 && cur.vy[i] == 0) {
                    continue;
                }
                const float ru = cur.vx[i] * cur.unit, rv = cur.vy[i] * cur.unit;
                const float u = (static_cast<float>(x) + 0.5f) / fw, v = (static_cast<float>(y) + 0.5f) / fh;
                float gu = 0.0f, gv = 0.0f;
                headShiftUv(turn, u, v, &gu, &gv);
                // 上一張裡的位置（格座標，texel 中心在整數＋0.5）
                const float px = (u + gu + ru) * fw - 0.5f;
                const float py = (v + gv + rv) * fh - 0.5f;
                const int x0e = x < hw ? 0 : hw, x1e = x0e + hw - 1;
                if (px < static_cast<float>(x0e) - 0.5f || px > static_cast<float>(x1e) + 0.5f || py < -0.5f ||
                    py > static_cast<float>(h) - 0.5f) {
                    continue;
                }
                const float cxp = px < static_cast<float>(x0e) ? static_cast<float>(x0e)
                                                                 : (px > static_cast<float>(x1e) ? static_cast<float>(x1e) : px);
                const float cyp = py < 0.0f ? 0.0f : (py > static_cast<float>(h - 1) ? static_cast<float>(h - 1) : py);
                const int ix = static_cast<int>(cxp), iy = static_cast<int>(cyp);
                const int ix1 = ix + 1 > x1e ? x1e : ix + 1, iy1 = iy + 1 > h - 1 ? h - 1 : iy + 1;
                const float fx = cxp - static_cast<float>(ix), fy = cyp - static_cast<float>(iy);
                const auto at = [w](const int16_t* p, int xx, int yy) {
                    return static_cast<float>(p[static_cast<size_t>(yy) * static_cast<size_t>(w) + static_cast<size_t>(xx)]);
                };
                const float pvx = (at(prev.vx, ix, iy) * (1.0f - fx) + at(prev.vx, ix1, iy) * fx) * (1.0f - fy) +
                                  (at(prev.vx, ix, iy1) * (1.0f - fx) + at(prev.vx, ix1, iy1) * fx) * fy;
                const float pvy = (at(prev.vy, ix, iy) * (1.0f - fx) + at(prev.vy, ix1, iy) * fx) * (1.0f - fy) +
                                  (at(prev.vy, ix, iy1) * (1.0f - fx) + at(prev.vy, ix1, iy1) * fx) * fy;
                if (!temporalKeep(ru * fw, rv * fh, pvx * prev.unit * scale * fw, pvy * prev.unit * scale * fh, tolCells)) {
                    drop[i] = 1;
                    dropped++;
                }
            }
        }
        return dropped;
    }

}  // namespace xrsynth
