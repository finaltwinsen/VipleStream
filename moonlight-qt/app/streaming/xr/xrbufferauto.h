// VipleStream 2.0 §VR-BUFFER-AUTO（2026-11-04）：頭盔端緩衝深度自動在 1、2 格之間切換。
// header-only、不依賴 OpenXR／Vulkan：XrVideo（frame thread）與離線模擬（scripts/vr/bufauto_sim）共用同一份邏輯。
//
// 「缺貨」＝這一格只能重複上一張；深度 2 時另把「只剩最新一張可顯示」也算進去（少一格緩衝時那一格就會重複）。
//  - 深度 1：5 秒內缺貨累計到 10 格（每秒 2 格）就加到上限。遠端行動網路平常每秒約 7 格。
//    升格不跳不重複：只是下一次缺貨時不再追上最新，自然多留一格。
//  - 深度 2：切換後至少 60 秒，且 30 秒視窗內「少一格就會缺貨」< 15 格（每秒 0.5 格）→ 退回 1（會跳過一張）。
//  - §VR-BUFFER-SHED（2026-11-09）：深度 2、全速時，連續 kShedUs 每一格都落後最新 2 張以上（沒有重複）→ 跳過一張，
//    回到落後 1 張。11-09 無人十場：家用 Wi-Fi 斷 ~175 ms 後一口氣補進來，之後整整 60 秒都排兩張（MTP 48→56 ms），
//    要等退回深度 1 才消掉。2.0.113 第一版用「落後 ≥1 張」當條件：正常狀態本來就大多落後 1 張，結果每 5～10 秒
//    就跳一張（shed_1109b），改成 ≥2。
//    2.1.205：原本要「每一格」都落後 2 張，中間只要有一張稍微晚到（落後 1 張）就重新數，實際上幾乎不觸發，
//    有些場次從頭到尾多排一張（MTP 55 而不是 48 ms；12-24 四場：解碼完成以前兩群一樣，差的一格全在解碼之後）。
//    改成看比例：kShedUs 內至少八成落後 2 張以上，而且從來沒有用到最新那張、沒有重複、沒有跳張——
//    表示多排的那一張整段時間都沒派上用場，跳掉之後最差也還有最新那張可以顯示，不會重複。
//    抖動大又常晚到的線路跳掉之後很快又會多排一張（離線模擬最多每分鐘 2 次）：上次跳完 kShedAgainUs 內又要跳，
//    等待時間加倍（最長 kShedMaxUs）；隔得夠久就回到 kShedUs。
//  - §REVIEW-1224 P7-4：不修——不加「深度 0」（穩定時少等一格 6.94 ms）。
//    ．夠穩才降的門檻（30 秒內 99.9% 以上少一格也趕得上）幾乎不會成立：實測 280 個視窗只有 17 個合格。
//    ．主機把相位再提前也補不回來：55% → 上限 65% 只有 0.69 ms，每 10 秒仍約 5 格晚到。
//    ．深度 0 時晚到一次是「重複一格再跳一格」，不是只有重複；使用者選的是流暢優先（§VR-BUFFER-REFILL）。
//    ．0 在 XrVideo::current 代表「還沒初始化」，主機的補緩衝也會把「連續都顯示最新那張」當成緩衝空了一直補，兩邊會打架。
#pragma once

#include <algorithm>
#include <cstdint>

namespace xrbuf {

    struct AutoDepth {
        static constexpr uint64_t kUpWindowUs = 5000000ull;
        static constexpr uint32_t kUpStarve = 10;
        static constexpr uint64_t kDownWindowUs = 30000000ull;
        static constexpr uint32_t kDownStarve = 15;
        static constexpr uint64_t kMinDwellUs = 60000000ull;
        static constexpr uint64_t kShedUs = 3000000ull;
        static constexpr uint32_t kShedPct = 80;
        static constexpr uint64_t kShedAgainUs = 120000000ull;
        static constexpr uint64_t kShedMaxUs = 48000000ull;

        int maxDepth = 2;
        int depth = 1;
        uint64_t winUs = 0;      // 目前判斷視窗的起點（0＝還沒開始）
        uint64_t sinceUs = 0;    // 上次切換的時刻
        uint32_t starve = 0;     // 視窗內的缺貨格數
        uint32_t ups = 0, downs = 0;
        uint32_t sameRun = 0;    // §VR-RATE-AUTO：這一張已經連續重複幾格
        uint64_t shedWinUs = 0;    // §VR-BUFFER-SHED：這段「緩衝都沒用到底」的起點（0＝沒有在數）
        uint32_t shedN = 0, shedLag2 = 0;  // 這段的格數、其中落後最新 2 張以上的
        uint32_t sheds = 0;
        uint64_t shedWaitUs = kShedUs;  // 這一次要連續幾秒才跳（重複跳時加倍）
        uint64_t lastShedUs = 0;

        void reset(int maxD)
        {
            maxDepth = std::max(1, maxD);
            depth = 1;
            winUs = sinceUs = 0;
            starve = 0;
            sameRun = 0;
            shedWaitUs = kShedUs;
            lastShedUs = 0;
            resetShed();
        }

        void resetShed()
        {
            shedWinUs = 0;
            shedN = shedLag2 = 0;
        }

        // §VR-BUFFER-SHED：挑選之前問一次；true＝這一格改挑「最新的前一張」（跳過一張）。要真的跳得過去（落後 ≥2）才算
        bool wantShed(uint64_t lastShown, uint64_t newest, uint64_t now, int div = 1)
        {
            if (lastShedUs != 0 && now - lastShedUs >= kShedAgainUs) {
                shedWaitUs = kShedUs;
            }
            if (depth < 2 || div > 1 || shedWinUs == 0 || now - shedWinUs < shedWaitUs || shedLag2 * 100ull < shedN * static_cast<uint64_t>(kShedPct) ||
                newest < lastShown + 3) {
                return false;
            }
            resetShed();
            // 第一次也先加倍：kShedAgainUs 內再來一次才用得到，過了就由上面還原
            shedWaitUs = std::min(shedWaitUs * 2, kShedMaxUs);
            lastShedUs = now;
            sheds++;
            return true;
        }

        // 每顯示一格呼叫一次（shown＝這一格顯示的序號、lastShown＝上一格、newest＝目前最新）。回傳深度有沒有變。
        // §VR-RATE-AUTO：div＝串流每張佔幾格（半速 2）。半速時每張本來就顯示兩格，重複到第 div 格以上才算缺貨；
        // 「只剩最新一張」那一條只在全速時算（半速時最新那一張還有一格可以顯示）
        bool step(uint64_t shown, uint64_t lastShown, uint64_t newest, uint64_t now, int div = 1)
        {
            if (winUs == 0) {
                winUs = now;
                sinceUs = now;
            }
            sameRun = shown == lastShown ? sameRun + 1 : 0;
            if (depth >= 2 && div <= 1 && lastShown != 0 && shown == lastShown + 1 && newest > shown) {
                // 滿一段還不到八成就從這一格重新數；夠了但這一格剛好跳不過去（這張晚到）就等下一格
                if (shedWinUs == 0 || (now - shedWinUs >= shedWaitUs && shedLag2 * 100ull < shedN * static_cast<uint64_t>(kShedPct))) {
                    shedWinUs = now;
                    shedN = shedLag2 = 0;
                }
                shedN++;
                shedLag2 += newest >= shown + 2 ? 1 : 0;
            }
            else {
                resetShed();
            }
            if ((shown == lastShown && sameRun >= static_cast<uint32_t>(div < 1 ? 1 : div)) || (div <= 1 && depth >= 2 && shown == newest)) {
                starve++;
            }
            const int before = depth;
            if (depth <= 1) {
                if (starve >= kUpStarve) {
                    depth = std::min(2, maxDepth);
                }
                else if (now - winUs < kUpWindowUs) {
                    return false;
                }
            }
            else {
                if (now - winUs < kDownWindowUs) {
                    return false;
                }
                if (now - sinceUs >= kMinDwellUs && starve < kDownStarve) {
                    depth = 1;
                }
            }
            winUs = now;
            starve = 0;
            if (depth != before) {
                sinceUs = now;
                (depth > before ? ups : downs)++;
                return true;
            }
            return false;
        }
    };

    // 要顯示的序號＝max(上次顯示的下一張, 最新往前數 depth 張)，不超過最新（XrVideo::current 同一條規則）
    inline uint64_t pick(uint64_t lastShown, uint64_t newest, int depth)
    {
        const uint64_t d = static_cast<uint64_t>(std::max(0, depth));
        uint64_t want = std::max(lastShown + 1, newest > d ? newest - d : 0);
        return std::min(want, newest);
    }

}  // namespace xrbuf
