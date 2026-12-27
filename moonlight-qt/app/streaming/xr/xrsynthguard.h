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

#include <algorithm>
#include <atomic>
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

    // ---------------------------------------------------------------- §VR-SWAP-REUSE（2026-12-05 晚）
    //
    // 補幀時每張串流影像要用兩張 swapchain 影像（「真的」、「真的＋補出來的」），頭盔的 swapchain 只有 3 張、照順序輪流給，
    // xrWaitSwapchainImage 從來不等（整場 swWait max 不到 0.1 ms）——runtime 不會擋住「合成器還要讀的那一張」。
    // 平常的節奏下，一張影像從「最後一次可能被 xrEndFrame 送出去」到「同一塊區域又被拿來畫」至少隔 1.4 個顯示週期
    //（144 Hz 面板、72 fps：「真的」那一張在下一張串流影像畫補幀那一半時被重用，約 10～12 ms 後）。
    // 兩張串流影像擠在一起到（外地線路每秒都有）時這個間隔縮到 2～5 ms：前一張「真的那一半」剛被某一格送出去，
    // 同一張 swapchain 影像就被畫上後一張的內容。合成器如果在那之後才取樣，那一格顯示的是後一張的畫面（連同注視點
    // 那兩塊的內容），姿態與注視點那兩塊的位置卻是前一張的——整個畫面只錯位一格。xrEndFrame 當下的 release 序號檢查
    //（§VR-SYNTH-RACE）看不到這種事：改寫發生在送出之後。
    //（合成器實際在送出後多久取樣沒有量過，這一段是從 swapchain 的用法推出來的，頭盔上還沒有直接驗證。）
    //
    // 規則：一張 swapchain 影像要被改寫的那一塊，「最後一次可能被送出去」要已經過了一個顯示週期。
    //   - 補出來的那一半（第二次 acquire）：照輪流的順序先看下一張會拿到哪一張，不夠久就不畫這一張的補幀
    //     （那一格重複顯示真的，同 §VR-SYNTH-BUSY；不可以拿了再等——render thread 被佔住，下一張真的影像會跟著晚）。
    //   - 真的那一半（第一次 acquire，不能不畫）：不處理，只記次數（10s video 行尾的 reuseEarly）。複核時拿掉了原本的
    //     「拿到之後等到夠久」：等會佔住影像 render thread 最長一個顯示週期（時序模型：每 10 秒 10～50 次、最長 5.4 ms），
    //     真的影像晚一格、等的時候再到的影像被蓋掉——推論還沒證實，不拿確定的延遲去換。預測的索引和實際拿到的不同時，
    //     補幀那一半也只記在這一欄。waitUs() 留著當「還差多久」的計算。
    // 一個顯示週期的由來：平常的節奏最短 1.4 個週期，不受影響；合成器最晚在下一次合成（一個顯示週期內）取樣是合理的上限，
    // 但沒有量過——所以另外印出重用間隔的分佈（10s video 行尾的 reuseGap），配戴時看到的次數可以拿來對。
    // 代價（時序模型，tests/xr_synth_auto/swap_reuse_test.cpp；到達抖動照 12-05 晚那一場的量級）：每 10 秒少補 40～80 格
    //（約 700 格裡；是模型不是量測，實際看行尾的 reuseSkip）。3 張影像、runtime 不擋的前提下，一個顯示週期內最多只能安全地
    // 改寫兩次，擠在一起的四次（兩張串流影像各兩次）一定要放掉一些；不想放掉就要讓補幀那一半用自己的一條 swapchain。
    // 「最後一次可能被送出去」不必問 frame thread：一張影像只有在它是「最後 release 的那一張」的期間會被 xrEndFrame
    // 引用，上限就是「下一次 release 的時刻」——release 都在影像 render thread 上，自己記就有。帶補幀那一半的影像，
    // 上半（真的）只在那張串流影像第一次被顯示的那一格用到，之後的格都用下半：上半的上限另外夾在「release 後兩個顯示週期」。

    /// 每條 swapchain 一份（影像 render thread 專用）
    struct SwapReuse {
        struct Img {
            uint64_t relUs = 0;      ///< 這張影像上一次 release 的時刻；0＝沒有紀錄
            uint64_t useEndUs = 0;   ///< 它之後的那一次 release 的時刻；0＝它還是最後 release 的那一張
            bool lowerValid = false; ///< 上一次 release 時下半是補出來的畫面（frame thread 可能引用下半）
            uint64_t relNo = 0;      ///< §VR-SYNTH-RING：上一次 release 的序號（XrVideo 的 m_ReleaseNo；0＝沒給）
        };
        std::vector<Img> img;
        int acquired = -1;
        int lastAcquired = -1;
        int lastReleased = -1;

        void reset(size_t images)
        {
            img.assign(images, Img{});
            acquired = -1;
            lastAcquired = -1;
            lastReleased = -1;
        }
        void onAcquire(int idx)
        {
            acquired = idx;
            lastAcquired = idx;
        }
        /// 剛 release 了 acquire 到的那一張。nowUs＝release 返回的時刻；lowerValid＝下半是補出來的畫面；
        /// relNo＝這次 release 的序號（§VR-SYNTH-RING 的 reuseReal 拿它去對 frame thread 的送出紀錄；0＝不記）
        void onRelease(uint64_t nowUs, bool lowerValid, uint64_t relNo = 0)
        {
            const int n = static_cast<int>(img.size());
            if (lastReleased >= 0 && lastReleased < n && lastReleased != acquired) {
                img[static_cast<size_t>(lastReleased)].useEndUs = nowUs;  // 從現在起不會再被新的 xrEndFrame 引用
            }
            if (acquired >= 0 && acquired < n) {
                Img& m = img[static_cast<size_t>(acquired)];
                m.relUs = nowUs;
                m.useEndUs = 0;
                m.lowerValid = lowerValid;
                m.relNo = relNo;
                lastReleased = acquired;
            }
            acquired = -1;
        }
        /// idx 這一張上一次 release 的序號（0＝沒有紀錄）
        uint64_t relNoOf(int idx) const
        {
            return (idx >= 0 && idx < static_cast<int>(img.size())) ? img[static_cast<size_t>(idx)].relNo : 0;
        }
        /// 照輪流的順序，下一次 acquire 會拿到哪一張（-1＝還不知道）
        int predictNext() const
        {
            const int n = static_cast<int>(img.size());
            return (lastAcquired >= 0 && n > 0) ? (lastAcquired + 1) % n : -1;
        }
        /// idx 這一張要被改寫的那一塊，距離「最後一次可能被送出去」已經過了多久（µs）。kUnknown＝沒有紀錄、
        /// 或它還是最後 release 的那一張（runtime 不會給這一張，給了也沒有時刻可以比）。writesLower＝這一次連下半也要畫
        static constexpr uint64_t kUnknown = ~0ull;
        uint64_t goneUs(int idx, uint64_t nowUs, uint32_t periodUs, bool writesLower) const
        {
            if (idx < 0 || idx >= static_cast<int>(img.size())) {
                return kUnknown;
            }
            const Img& m = img[static_cast<size_t>(idx)];
            if (m.relUs == 0 || m.useEndUs == 0) {
                return kUnknown;
            }
            // 上半：帶補幀的那種影像只在第一次被顯示的那一格用到上半
            uint64_t end = m.lowerValid ? (std::min)(m.useEndUs, m.relUs + static_cast<uint64_t>(2) * periodUs) : m.useEndUs;
            if (writesLower && m.lowerValid) {
                end = m.useEndUs;
            }
            return nowUs > end ? nowUs - end : 0;
        }
        /// 改寫 idx 這一張之前還要隔多久（µs）。periodUs＝顯示週期，0＝不知道（不等）
        uint32_t waitUs(int idx, uint64_t nowUs, uint32_t periodUs, bool writesLower) const
        {
            if (periodUs == 0 || periodUs > 100000u) {
                return 0;
            }
            const uint64_t gone = goneUs(idx, nowUs, periodUs, writesLower);
            const uint64_t need = static_cast<uint64_t>(periodUs) * kNeedQuarters / 4u;
            return (gone == kUnknown || gone >= need) ? 0u : static_cast<uint32_t>(need - gone);
        }
        /// 統計用：gone 落在哪一級（0：不到半個顯示週期、1：不到 0.75、2：不到 1、3：不到 1.25、4：更久或不知道）
        static int gapClass(uint64_t goneUs, uint32_t periodUs)
        {
            if (goneUs == kUnknown || periodUs == 0) {
                return 4;
            }
            const uint64_t q = goneUs * 4u / periodUs;  // 幾個四分之一週期
            return q < 2 ? 0 : (q < 3 ? 1 : (q < 4 ? 2 : (q < 5 ? 3 : 4)));
        }
        static constexpr uint32_t kNeedQuarters = 4;  ///< 要隔幾個四分之一顯示週期
    };

    // ---------------------------------------------------------------- §VR-SYNTH-RING（2026-12-06）
    //
    // 12-06 配戴（半速＋補幀）閃格還在、reuseEarly 每 10 秒 9～41：上面的規則只擋補幀那一半，真的那一半與輪流順序猜錯的
    // 照畫。改成補幀時用兩條 swapchain 輪流（每張串流影像一條，真的與補出的兩半在同一條；XrVideo 沿用 §VR-BUFFER 的
    // m_RingSets）：同一條要隔兩張串流影像才再寫，兩張擠在一起到時落在不同條；顯示第 N 張補出的那一半時第 N+1 張 release
    // 在另一條，runtime 對第 N 張那一條「最後 release 的那一張」不變——§VR-SYNTH-RACE 的情況 A／B 本身不會發生。
    // SwapReuse 每條各一份（跟著 SwapchainSet 換進換出），規則與量測照舊。
    // 2026-12-24 起（§VR-SYNTH-SHARED）：改成四條普通高度 swapchain 共用，真的與補出的各寫一條（見 xrswapring.h），
    // 每條的 SwapReuse 與 SubmitLog 規則照舊。
    //
    // SubmitLog：reuseEarly 是「可能被送出」的上界。這一份是 frame thread 實際送出的紀錄——每次 xrEndFrame 記
    //（swapchain 的世代、runtime 會用的那張的 release 序號、顯示的是不是下半、時刻）。影像 render thread 改寫一張影像之前，
    // 拿它上一次 release 的序號來查「真的被送出過、最後一次是什麼時候」，行尾的 reuseReal 就是實際而不是上界。
    // 同一個（世代, 序號）連續送出的格併成一筆；只留最近 kN 筆（每格最多一筆，32 筆＝144 Hz 的 0.2 秒，夠蓋「一個顯示週期內」）。
    struct SubmitLog {
        struct Rec {
            uint64_t gen = 0;
            uint64_t relNo = 0;
            uint64_t topUs = 0;    ///< 最後一次以上半（真的那一半）送出的時刻；0＝沒有
            uint64_t lowerUs = 0;  ///< 最後一次以下半（補出的那一半）送出的時刻；0＝沒有
        };
        static constexpr size_t kN = 32;
        Rec rec[kN] = {};
        uint64_t head = 0;  ///< 累計寫入筆數（下一筆寫在 head % kN）

        /// frame thread：xrEndFrame 送出了 gen 這一代 swapchain、release 序號 relNo 的那一張（lower＝顯示的是下半）
        void note(uint64_t gen, uint64_t relNo, bool lower, uint64_t tUs)
        {
            if (relNo == 0) {
                return;
            }
            if (head > 0) {
                Rec& r = rec[(head - 1) % kN];
                if (r.gen == gen && r.relNo == relNo) {
                    (lower ? r.lowerUs : r.topUs) = tUs;
                    return;
                }
            }
            Rec& r = rec[head++ % kN];
            r.gen = gen;
            r.relNo = relNo;
            r.topUs = lower ? 0 : tUs;
            r.lowerUs = lower ? tUs : 0;
        }
        /// 影像 render thread：（gen, relNo）那一張最後一次被送出、而且會被這次改寫碰到的時刻；0＝沒送出過（或紀錄已經擠掉）。
        /// writesLower＝這次連下半也畫（補幀那一半）；只畫上半時，只有以上半送出的那幾格會被碰到
        uint64_t lastUse(uint64_t gen, uint64_t relNo, bool writesLower) const
        {
            if (relNo == 0) {
                return 0;
            }
            const uint64_t n = (std::min)(head, static_cast<uint64_t>(kN));
            for (uint64_t i = 0; i < n; i++) {
                const Rec& r = rec[(head - 1 - i) % kN];
                if (r.gen == gen && r.relNo == relNo) {
                    return writesLower ? (std::max)(r.topUs, r.lowerUs) : r.topUs;
                }
            }
            return 0;
        }
    };

    /// §VR-SYNTH-RING：每秒最多一筆的事件行（XrVideo 的 [VIPLE-VR-REUSE-EV]、XrContext 的 [VIPLE-VR-GUARD-EV]）。
    /// due()＝這一次要印；不印的次數累計在 more，印的那一次帶出去再歸零
    struct EventGate {
        uint64_t lastUs = 0;
        uint32_t more = 0;
        bool due(uint64_t nowUs, uint32_t* skipped)
        {
            if (lastUs != 0 && nowUs - lastUs < 1000000u) {
                more++;
                return false;
            }
            lastUs = nowUs;
            *skipped = more;
            more = 0;
            return true;
        }
    };

    // ---------------------------------------------------------------- §VR-SRVMV-AUTO（2026-12-27；接 §VR-SRVMV-PAUSE，2026-12-20）
    //
    // 「自動」收過主機的向量之後就只用主機的，頭盔不再自己估（比較耗電）。主機停用（停用標記，約 60 秒）時不能等：
    // XrVideo::serverMvOnly() 先看 m_SrvMvHostOff 立刻改自己估，停用標記本身不計入命中率，向量一回來就照舊用主機的。
    // 原本「向量不再來」用時間判斷：距上次命中超過一段時間才改自己估。實測主機向量只到約兩成時不成立——零星的一張
    // 不斷重置計時，整段期間都留在「只用主機的」，每一格都走 *skipLocal 不補（VR 半速 72 fps、面板 144 Hz、補幀「自動」：
    // 每 10 秒該補的 720 格只補到 50～450 格；主機完全不送時反而馬上自己估、補滿 720 格）。改用幀命中率判斷：
    // 下切看最近 kWindow 張新影像（72 fps 約 0.5 秒；開場至少 kMinSamples 張才判斷），命中率 < kDownPct 改自己估；
    // 自己估期間要最近 kBackWindow 張（約 1 秒）命中率 ≥ kUpPct 且最後一張有命中才切回主機的（第一張主機幀才有前一張
    // 向量可以核對，見 §VR-SYNTH-SRVREF）。70～95% 是滯後區間：用主機的不下切、自己估的不上切，避免來回切——每切一次，
    // 頭盔自己估就缺一格上一張的縮圖、主機向量就缺一份可以核對（見 xrvideo.cpp 的結算與縮圖流程）。
    // 開場第一次進主機模式（還沒進過時）只看最近 kWindow 張，避免向量正常時白等一秒才採用；
    // 已經切下來過的要滿 kBackWindow 張 ≥ kUpPct 才回去。明確選 server 模式不走這裡（XrVideo::serverMvOnly 先回 true）。
    class HostMvAutoSwitch {
    public:
        static constexpr int kWindow = 36;      ///< 下切判斷窗（72 fps 的 0.5 秒）：夠看出「零星到」是不是常態，又不用等太久
        static constexpr int kMinSamples = 18;  ///< 開場最少樣本（72 fps 的 0.25 秒）：看太少就切會被開場的零星到誤判
        static constexpr int kBackWindow = 72;  ///< 上切判斷窗（72 fps 的 1 秒）：樣本夠多才信「向量真的穩定回來了」
        static constexpr int kDownPct = 70;     ///< 最近 kWindow 張命中率低於此值 → 改自己估（兩成命中時主機路補不到一半的格）
        /// 切回主機的之後這麼多張以內（72 fps 的 30 秒）又切下來＝自己估時看起來都有到、真的要用時卻來不及：
        /// 下一次等的張數加倍（上限 kMaxHold，約 1 分鐘），不要每一兩秒來回切
        static constexpr uint32_t kFlapFrames = 2160;
        static constexpr uint32_t kMaxHold = 4320;
        static constexpr int kUpPct = 95;       ///< 命中率高於此值才改回用主機的（低於此值自己估的畫面連續得多）
        enum class Mode : uint8_t { Local, HostOnly };
        /// 一張新影像結算後的結果。Skip＝不計入（重送幀、主機停用標記、RESET；由呼叫端分類）
        enum class Sample : uint8_t { Hit, Miss, Skip };

        /// 餵一張已結算的新影像幀（一張只餵一次）；回傳 true＝這次切換了模式
        bool note(Sample s)
        {
            if (s == Sample::Skip) {
                return false;
            }
            m_Ring[m_Count % kBackWindow] = s == Sample::Hit;
            ++m_Count;
            m_LastHit = s == Sample::Hit;
            if (m_Mode == Mode::HostOnly) {
                const int n = recentN(kWindow);
                if (n >= kMinSamples && recentHits(n) * 100 < kDownPct * n) {
                    m_Mode = Mode::Local;
                    m_Hold = m_Count - m_SwitchAt < kFlapFrames ? std::min(m_Hold * 2u, kMaxHold)
                                                                : static_cast<uint32_t>(kBackWindow);
                    m_SwitchAt = m_Count;
                    return true;
                }
                return false;
            }
            if (!m_LastHit) {
                return false;  // 切回主機的第一張要有前一張的向量可核對：最後一張沒命中就先不切
            }
            const bool opening = !m_EverHost && m_Count < static_cast<uint32_t>(kBackWindow);
            const int n = opening ? recentN(kWindow) : kBackWindow;
            if (static_cast<uint32_t>(n) > m_Count || n < kMinSamples || (m_EverHost && m_Count - m_SwitchAt < m_Hold)) {
                return false;
            }
            if (recentHits(n) * 100 >= kUpPct * n) {
                m_Mode = Mode::HostOnly;
                m_EverHost = true;
                m_SwitchAt = m_Count;
                return true;
            }
            return false;
        }
        Mode mode() const { return m_Mode; }
        bool hostOnly() const { return m_Mode == Mode::HostOnly; }
        uint32_t counted() const { return m_Count; }
        /// 最近 window 張（至多 kBackWindow）的命中率（%）；沒有樣本回 0
        int ratePct(int window) const
        {
            const int n = recentN(window);
            return n > 0 ? recentHits(n) * 100 / n : 0;
        }
        void reset()
        {
            for (bool& b : m_Ring) {
                b = false;
            }
            m_Count = 0;
            m_Mode = Mode::Local;
            m_LastHit = false;
            m_EverHost = false;
            m_Hold = static_cast<uint32_t>(kBackWindow);
            m_SwitchAt = 0;
        }

    private:
        int recentN(int window) const
        {
            const uint32_t w = window > 0 ? static_cast<uint32_t>(window) : 0u;
            return static_cast<int>(std::min({w, m_Count, static_cast<uint32_t>(kBackWindow)}));
        }
        int recentHits(int n) const
        {
            const int cnt = recentN(n);
            int hits = 0;
            for (int i = 0; i < cnt; i++) {
                hits += m_Ring[(m_Count - 1u - static_cast<uint32_t>(i)) % kBackWindow] ? 1 : 0;
            }
            return hits;
        }
        bool m_Ring[kBackWindow] = {};  ///< 最近 kBackWindow 張有沒有命中（環形；m_Count 只增不減，位置＝序號）
        uint32_t m_Count = 0;           ///< 累計結算張數（Skip 不計）
        Mode m_Mode = Mode::Local;      ///< 一開始還沒收過向量：自己估（同原本收過向量之前）
        bool m_LastHit = false;         ///< 最後一張結算的（Skip 不動它）
        uint32_t m_Hold = static_cast<uint32_t>(kBackWindow);  ///< 切下來之後至少幾張才可以切回去
        uint32_t m_SwitchAt = 0;        ///< 上一次切換時的張數
        bool m_EverHost = false;        ///< 進過主機模式沒有：開場快速採用只用在第一次
    };

    // ---------------------------------------------------------------- §VR-SYNTH-SRVREF（2026-12-05 晚）
    //
    // 主機協力向量原本只在「上一張影像也上傳過向量、而且兩張相鄰」時核對，其餘的張照樣整份採用。12-05 晚的配戴場次
    //（半速＋補幀、外地）每 10 秒收到約 720 張、用主機向量補了約 690 張，其中核對過的只有 634～670 張——每 10 秒有
    // 25～50 張是沒核對就推出去的：
    //   - 上一張被 §VR-SYNTH-BUSY 略過或在信箱裡被蓋掉（這一張走 §VR-SYNTH-GAP，每 10 秒 7～9 張）；
    //   - 上一張的向量晚到或掉了（那一張沒補，每 10 秒 10～20 張），這一張就沒有「上一份」可以比。
    // 沒核對的那一份帶著區塊比對配錯的格（重複的圖樣、物體移開後露出來的背景；頭盔傾印到的一張是球網整條被推碎），
    // 靜止的內容被推走，只出現一格。（同一晚的 560 張無人傾印裡，沒核對的向量沒有把整塊選單推走過——使用者回報的
    // 「整個選單移位」不是這一條，見 §VR-SWAP-REUSE；這一條修的是那一格的局部破碎。）
    //
    // 新規則：參考的那一份不看「上一張有沒有上傳過」，而是「主機上前一張（序號少 1）的那一份」：
    //   1. 手上留著的就是它 → 用它（和原本相同）；
    //   2. 不是，但收包的環裡還查得到（被略過、被蓋掉、晚到的那一張，向量多半已經收到）→ 用環裡的；
    //   3. 都沒有 → 這一張不補（那一格重複顯示真的影像，重投影照舊正確）。寧可停一格，不顯示推歪的畫面。
    // 中間少一張時 client 手上的頭部轉動跨了 span 個週期，向量只跨主機的一個週期：算「同一塊內容在上一張的位置」時
    // 轉動量照比例縮回一個週期（等速近似；差的是角加速度 × 一個週期，遠小於核對的容許差一格）。

    enum class SrvRef : uint8_t {
        None = 0,  ///< 沒有可以核對的參考：這一張不補
        Cached,    ///< 手上留著的上一份就是主機的前一張
        Ring,      ///< 從收包的環裡查到主機前一張的那一份
    };

    struct SrvPlan {
        SrvRef ref = SrvRef::None;
        bool extrapolate = false;  ///< 這一張可以用主機向量補
        float turnScale = 0.0f;    ///< 核對時頭部轉動量要乘多少（把 client 兩張之間的轉動換成主機一個週期的）
    };

    /// 手上留著的上一份是不是「主機前一張」的（序號相鄰、網格相同）
    inline bool srvCachedUsable(bool haveIndex, uint32_t index, bool cachedValid, uint32_t cachedIndex, bool sameGrid)
    {
        return haveIndex && cachedValid && sameGrid && index == cachedIndex + 1u;
    }

    /// @param span         pairSpan() 的結果（0＝這一組不能補）
    /// @param cachedUsable srvCachedUsable() 的結果
    /// @param ringUsable   環裡查得到主機前一張的向量（有資料、網格相同、不是 RESET）；cachedUsable 為真時不必查，傳 false
    inline SrvPlan srvPlan(float span, bool cachedUsable, bool ringUsable)
    {
        SrvPlan p;
        if (!(span > 0.0f)) {
            return p;
        }
        p.ref = cachedUsable ? SrvRef::Cached : (ringUsable ? SrvRef::Ring : SrvRef::None);
        p.extrapolate = p.ref != SrvRef::None;
        p.turnScale = p.extrapolate ? 1.0f / (span > 1.0f ? span : 1.0f) : 0.0f;
        return p;
    }

    /// 這一張沒有自己的向量可上傳（向量沒到，或到了卻沒有前一張可以核對）時，可不可以沿用貼圖裡還留著的那一份。
    /// timelineOn＝時間軸開著（沿用要走時間軸的合成路線）；texValid＝貼圖裡還有一份有效的向量；
    /// haveIndex／frameIndex＝這一張的幀號；texIndex＝貼圖裡那一份的幀號；repeatFrame＝這一張是重送的舊遊戲幀；
    /// hostOff＝主機停用了向量；pairOk＝synthPair() 已經判定這一張與上一張連續而且沒有轉頭過大。
    /// 幀號差用 uint32_t 相減：索引回繞時（0xFFFFFFFF → 0）仍然是 1、2，不會變成很大的數。
    /// 差到 2＝中間只缺一份（第 n 份沒到、第 n+1 份到了），正好是這條規則要救的情況；再舊的速度與內容都對不上，不沿用。
    inline bool srvReuseUsable(bool timelineOn, bool texValid, bool haveIndex, uint32_t frameIndex, uint32_t texIndex,
                               bool repeatFrame, bool hostOff, bool pairOk)
    {
        return timelineOn && texValid && haveIndex && static_cast<uint32_t>(frameIndex - texIndex) <= 2u &&
               !repeatFrame && !hostOff && pairOk;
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

    // ---------------------------------------------------------------- §VR-MODES：這一格為什麼沒有補出來的影像

    // 正在補幀、同一張真的影像卻又顯示了一格（xrrate::Window::bareRep）時，這一張「沒有補出來的那一半」的原因。
    // 影像 render thread 在每一張影像上記一個、frame thread 在那一格讀；用在 [VIPLE-VR-MODE] 每 10 秒那一行的分項，
    // 以及決定這一格算不算進模式表的判斷（bareJudged()：只有 Reuse 不算，其餘使用者看到的都是「真的畫面多停一格」、
    // 照樣算停頓）。
    //   Pending：補幀那一批還沒做完（影像到得晚、或補幀運算趕不上這一格）
    //   Skipped：這一張決定不補——下一張已經在等（§VR-SYNTH-BUSY；補幀運算來不及）
    //   Vectors：要用 host 的協力向量，這一張的向量沒收到，或前一張的沒收到所以這一張沒得核對（§VR-SYNTH-SRVREF）
    //   Other  ：其餘（兩張不連續、轉頭太多、暖機、host 表示這一張不給向量、上傳或 shader 失敗、這一張根本不能補）
    //   Reuse  ：這一張決定不補——要用的 swapchain 影像剛被送出去（§VR-SWAP-REUSE，2.0.437 從 Skipped 分出來）。
    //            這是我們自己為了避開閃一格選擇不補的，不是線路撐不住的訊號
    enum class NoSynth : uint8_t { None = 0, Pending, Skipped, Vectors, Other, Reuse };

    // 這一格（沒有補幀可顯示）算不算進模式表的判斷（往下、平靜、試升失敗都用 Window::bareRep）。2.0.436 真頭盔：
    // §VR-SWAP-REUSE 略過的格和 §VR-SYNTH-BUSY 的記成同一種，佔了 bare 的大半，144/72＋補幀三次往下與唯一一次試升
    // 失敗全部是 bare 46～101（長停頓只有 4～11），那個模式只撐 30～45 秒。§VR-SWAP-REUSE 的格改記在
    // Window::bareReuse（只給 log）
    constexpr bool bareJudged(NoSynth why)
    {
        return why != NoSynth::Reuse;
    }

    // 補幀那一批做完之後、沒有補成（synthOk＝false）時的原因。wantsHostVectors＝這一場用 host 的向量；
    // haveVectors＝這一張的向量查得到（不含 host 明說「這一張沒有」的標記）；repeatMarker＝這一張是 host 重送上一張
    // （本來就沒有向量，不算沒收到）；noRef＝向量在、但沒有前一張的可以核對
    constexpr NoSynth noSynthAfterPass(bool synthOk, bool wantsHostVectors, bool haveVectors, bool repeatMarker, bool noRef)
    {
        return synthOk ? NoSynth::None
               : (wantsHostVectors && !repeatMarker && (!haveVectors || noRef)) ? NoSynth::Vectors
                                                                               : NoSynth::Other;
    }

    // frame thread 的分項計數（每 10 秒印一次後歸零）
    struct BareBy {
        uint32_t vectors = 0, pending = 0, skipped = 0, other = 0, reuse = 0;
        void add(NoSynth why)
        {
            switch (why) {
                case NoSynth::Vectors: ++vectors; break;
                case NoSynth::Pending: ++pending; break;
                case NoSynth::Skipped: ++skipped; break;
                case NoSynth::Reuse: ++reuse; break;
                default: ++other; break;
            }
        }
        // 「影像晚到」＝還沒做完＋決定不補（兩種）
        uint32_t late() const { return pending + skipped + reuse; }
        uint32_t total() const { return vectors + pending + skipped + other + reuse; }
        // 進模式表判斷的那些（bareJudged()）
        uint32_t judged() const { return total() - reuse; }
    };

    // ---------------------------------------------------------------- §VR-SYNTH-DUAL：現在能不能補幀

    // 這一張（或這一場）為什麼不能補幀。RightMissing 只是那一張的事；其餘是整場的，影像 render thread 發布給 frame thread
    //   Unavailable     ：pl_dispatch 建不起來
    //   SynthFailed     ：合成的 shader／材質失敗過
    //   DirectPassFailed：分塊畫面直接讀 YUV 的那一趟失敗過（合成的那一半也靠它；只有分塊時才算）
    //   RightMissing    ：這一張是兩張影像，但右眼的 mapping 不在了（不可以只補左眼）
    //   NoVectors       ：一卡一眼、指定「只用主機的向量」，主機沒有同意送
    //   Load            ：補幀的負擔超過頭盔負擔得起的，暫時關掉
    enum class SynthBlock : uint8_t { None = 0, Unavailable, SynthFailed, DirectPassFailed, RightMissing, NoVectors, Load };

    struct SynthBlockIn {
        bool dual = false;            ///< 一幀兩張影像
        bool tiles = false;           ///< 分塊畫面
        bool rightPresent = false;    ///< 右眼那張 map 好了（dual 才看）
        bool unavailable = false;
        bool synthFailed = false;
        bool directFailed = false;    ///< tiles 才看
        bool hostVectorsMissing = false;  ///< dual 才看
        bool loadOff = false;
    };

    // 照上面的順序回第一個成立的
    constexpr SynthBlock synthBlock(const SynthBlockIn& i)
    {
        return i.unavailable                                ? SynthBlock::Unavailable
               : i.synthFailed                              ? SynthBlock::SynthFailed
               : (i.tiles && i.directFailed)                ? SynthBlock::DirectPassFailed
               : (i.dual && !i.rightPresent)                ? SynthBlock::RightMissing
               : (i.dual && i.hostVectorsMissing)           ? SynthBlock::NoVectors
               : i.loadOff                                  ? SynthBlock::Load
                                                            : SynthBlock::None;
    }

    // log 用
    inline const char* synthBlockText(SynthBlock b)
    {
        switch (b) {
            case SynthBlock::None: return "none";
            case SynthBlock::Unavailable: return "no dispatch";
            case SynthBlock::SynthFailed: return "a synthesis pass failed earlier";
            case SynthBlock::DirectPassFailed: return "the direct YUV pass for the foveation tiles failed earlier";
            case SynthBlock::RightMissing: return "the right eye picture is missing";
            case SynthBlock::NoVectors: return "host vectors only was selected, but the host does not send them in dual-GPU sessions";
            case SynthBlock::Load: return "paused because of headset GPU load";
        }
        return "?";
    }

    // 這一張要不要補（block 之外、只看這一張的條件）：
    //   layoutTiles／drawnTiles＝協商的排法是不是分塊／這一張實際上是不是照分塊畫的。不同＝swapchain 還是舊的尺寸、
    //   分塊的影像當一般影像畫了，那一張不補；hasGaze＝分塊的影像有沒有帶注視點那塊的位置
    constexpr bool synthThisPicture(SynthBlock block, bool layoutTiles, bool drawnTiles, bool hasGaze)
    {
        return block == SynthBlock::None && layoutTiles == drawnTiles && (!drawnTiles || hasGaze);
    }

    // 這一場的補幀可不可以開。只有一卡一眼的場次看 block：單顯卡補不了時 XrVideo::applySynthMode 自己不換配置，行為照舊
    constexpr bool synthAllowed(bool dual, SynthBlock block) { return !dual || block == SynthBlock::None; }

    // §VR-RT-PACE（2026-12-20）：更新率階梯（[VIPLE-VR-MODE]）排模式時算不算「這一場能補幀」。一卡一眼的場次整場補不了時不排補幀的
    // 模式（改用只降更新率、純半速）；負擔太重（過一陣子會再試）與只缺這一張右眼的是一時的，照排——每變一次模式表就要重建。
    // 單顯卡照舊只看設定
    constexpr bool synthInLadder(bool dual, SynthBlock block)
    {
        return !dual || block == SynthBlock::None || block == SynthBlock::Load || block == SynthBlock::RightMissing;
    }

    // §VR-SYNTH-LOADGUARD：判斷成「負擔太重」時要不要真的關。第一版只有一卡一眼的場次會關，其餘只印 would turn off
    constexpr bool loadGuardActs(bool dual) { return dual; }

    // 狀態面板的「頭盔負載過高，暫停補幀」：半速中、真的關了、影像的配置也已經換回來才說
    constexpr bool pausedByLoad(int div, bool synthOn, bool dual, bool guardOff)
    {
        return div > 1 && !synthOn && loadGuardActs(dual) && guardOff;
    }

    // 影像 render thread 每張影像呼叫一次。回傳 true＝一張影像與兩張影像之間換了，上一張留下的縮圖、姿態、向量都不能用。
    // 單顯卡的場次永遠回 false
    class DualSwitch {
    public:
        bool onFrame(bool dualFrame)
        {
            const bool changed = dualFrame != m_Dual;
            m_Dual = dualFrame;
            return changed;
        }

    private:
        bool m_Dual = false;
    };

    // 開場就選「半速並補幀」的場次（沒有 xrrate::SynthGate）：被整場的原因擋住就把補幀的配置關掉（不留兩倍高的 swapchain 空跑），
    // 原因消失再開。開關之間至少隔 kReOnMinUs，同 SynthGate。frame thread 每格呼叫；回傳 true＝off() 變了
    class ManualGate {
    public:
        static constexpr uint64_t kReOnMinUs = 5000000ull;
        bool update(bool blocked, uint64_t nowUs)
        {
            if (blocked == m_Off) {
                return false;
            }
            if (!blocked) {
                if (nowUs < m_OffUs) {
                    m_OffUs = nowUs;  // 時鐘來源換了：從這一格重新起算
                }
                if (nowUs - m_OffUs < kReOnMinUs) {
                    return false;
                }
            }
            else {
                m_OffUs = nowUs;
            }
            m_Off = blocked;
            return true;
        }
        bool off() const { return m_Off; }

    private:
        bool m_Off = false;
        uint64_t m_OffUs = 0;
    };

    // ---------------------------------------------------------------- §VR-SYNTH-SLOTS：應補幾格、補成幾格、沒補的原因

    // 補幀那一批的時間（真的那一張做完 → 合成的那一張做完）。影像 render thread 加、frame thread 每個視窗拿走，兩邊都不拿鎖。
    // 不用 10 秒統計的那一份樣本：那一份在印的時候整包換走。每格 0.1 ms，超過 25.5 ms 都算在最後一格
    class TimeHist {
    public:
        static constexpr int kBins = 256;
        static constexpr uint32_t kBinUs = 100;
        struct Summary {
            uint32_t n = 0, p50Us = 0, p95Us = 0;
        };
        void add(uint64_t us)
        {
            const uint64_t b = us / kBinUs;
            m_Bins[b < kBins ? b : kBins - 1].fetch_add(1, std::memory_order_relaxed);
        }
        Summary take()
        {
            uint32_t v[kBins];
            Summary s;
            for (int i = 0; i < kBins; i++) {
                v[i] = m_Bins[i].exchange(0, std::memory_order_relaxed);
                s.n += v[i];
            }
            s.p50Us = at(v, s.n, 50);
            s.p95Us = at(v, s.n, 95);
            return s;
        }

    private:
        static uint32_t at(const uint32_t* v, uint32_t n, uint32_t pct)
        {
            if (n == 0) {
                return 0;
            }
            const uint32_t rank = static_cast<uint32_t>((static_cast<uint64_t>(n) * pct + 99) / 100);  // 第幾個（從 1 起）
            uint32_t seen = 0;
            for (int i = 0; i < kBins; i++) {
                seen += v[i];
                if (seen >= rank) {
                    return static_cast<uint32_t>(i) * kBinUs + kBinUs / 2;
                }
            }
            return kBins * kBinUs;
        }
        std::atomic<uint32_t> m_Bins[kBins] = {};
    };

    // frame thread 每個顯示格餵一次，每 kWindowUs 結算一個視窗。「應補」＝補幀的配置開著時，同一張影像第二次被顯示的那一格
    // （每張影像最多一格：斷流時後面多停的格數不是補幀沒做到，不算）
    class SlotWindow {
    public:
        static constexpr uint64_t kWindowUs = 5000000ull;
        enum class Ev : uint8_t {
            None,
            Restart,  ///< 從這一格重新起算：呼叫端要把上一段留下的時間樣本丟掉
            Full,     ///< last() 是剛結算的視窗
        };
        struct Window {
            uint32_t due = 0, filled = 0, periodUs = 0;
            BareBy why;  ///< due − filled 的分項
        };
        Ev onSlot(bool synthOn, bool newFrame, bool synthShown, NoSynth why, uint32_t periodUs, uint64_t nowUs)
        {
            if (!synthOn || periodUs == 0) {
                m_Running = false;
                return Ev::None;
            }
            Ev ev = Ev::None;
            // 換了顯示更新率：前後的樣本不能和同一個週期比
            const uint32_t dp = periodUs > m_Cur.periodUs ? periodUs - m_Cur.periodUs : m_Cur.periodUs - periodUs;
            if (!m_Running || nowUs < m_StartUs || dp * 20u > m_Cur.periodUs) {
                restart(periodUs, nowUs);
                m_Run = 2;  // 還沒有看到新影像：這一段重複不算
                ev = Ev::Restart;
            }
            else if (nowUs - m_StartUs >= kWindowUs) {
                m_Last = m_Cur;
                restart(periodUs, nowUs);
                ev = Ev::Full;
            }
            if (newFrame) {
                m_Run = 0;
            }
            else if (m_Run < 2 && ++m_Run == 1) {
                ++m_Cur.due;
                if (synthShown) {
                    ++m_Cur.filled;
                }
                else {
                    m_Cur.why.add(why);
                }
            }
            return ev;
        }
        const Window& last() const { return m_Last; }

    private:
        void restart(uint32_t periodUs, uint64_t nowUs)
        {
            m_Running = true;
            m_StartUs = nowUs;
            m_Cur = Window();
            m_Cur.periodUs = periodUs;
        }
        bool m_Running = false;
        uint64_t m_StartUs = 0;
        uint32_t m_Run = 2;
        Window m_Cur, m_Last;
    };

}  // namespace xrsynth
