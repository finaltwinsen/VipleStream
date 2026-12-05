// §VR-SWAP-REUSE 的時序模型（不連 Qt／OpenXR）：補幀時每張串流影像用兩張 swapchain 影像，swapchain 只有 3 張、
// 照順序輪流給，runtime 不擋。模型把影像 render thread（acquire → 畫 → release，真的一半、再來補出來的一半；
// 下一張已經在等就略過補的那一半）和 XR frame thread（每個顯示週期送出「最後 release 的那一張」）排在同一條時間軸上，
// 數「某一格送出去的那張影像，在合成器取樣之前就被拿去畫別的內容」的次數。
//
// 合成器在送出後多久取樣沒有量過，模型假設「一個顯示週期之內」。要檢查的是：
//   1. 平常的節奏（影像等間隔到）不管有沒有這條規則都不會太早改寫，而且規則一次都不必等；
//   2. 兩張影像擠在一起到的時候，沒有規則會太早改寫（＝那一格顯示新內容配舊姿態），有規則就不會；
//   3. 規則只用 release 的時刻推「最後一次可能被送出去」，結果要蓋得住 frame thread 實際送出的時刻。
// 建置與執行：tests/xr_synth_auto/build.sh
#include "streaming/xr/xrsynthguard.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            std::printf("FAIL line %d: %s | %s\n", __LINE__, #cond, msg); \
            g_Fail++;                                                 \
        }                                                             \
    } while (0)

namespace {

struct Rel {
    uint64_t t;
    int idx;
    int seq;      // 這次 release 之後，發布的是第幾張串流影像
    bool synth;   // 這次 release 之後，那一張有補出來的那一半可以顯示
};
struct Write {
    uint64_t t;
    int idx;
    bool lower;   // 連下半也畫
};

struct Result {
    int tooEarly = 0;          // 送出去的那一塊在一個顯示週期內就被開始改寫的格數
    uint64_t minGapUs = ~0ull; // 送出 → 同一塊開始被改寫，最短隔多久
    int waits = 0;             // 拿到影像之後等了幾次（只有 waitReal 的對照組會等；程式不等）
    int early = 0;             // 拿到影像時不到一個顯示週期、照樣畫了的次數（程式的 reuseEarly）
    uint64_t waitMaxUs = 0;
    int reuseSkipped = 0;      // 規則讓補幀那一半不畫的張數
    int synthSkipped = 0;      // 下一張已經在等、略過補出來那一半的張數（§VR-SYNTH-BUSY）
    int synthDrawn = 0;
    int overwritten = 0;       // 在信箱裡被後面的蓋掉的張數
};

// arrivals：每張串流影像解碼完、交到影像 render thread 的時刻（µs，遞增）
Result simulate(const std::vector<uint64_t>& arrivals, uint32_t displayPeriodUs, uint64_t framePhaseUs, bool guard,
                uint64_t realGpuUs = 1500, uint64_t synthGpuUs = 3000, int images = 3, bool waitReal = false)
{
    Result res;
    xrsynth::SwapReuse reuse;
    reuse.reset(static_cast<size_t>(images));
    std::vector<Rel> releases;
    std::vector<Write> writes;
    int nextIdx = 0;
    int seq = 0;
    uint64_t t = 0;
    size_t i = 0;
    bool havePending = false;
    auto absorb = [&]() {  // 這段時間裡到的影像進信箱（只有一格，後到的蓋掉先到的）
        while (i < arrivals.size() && arrivals[i] <= t) {
            res.overwritten += havePending ? 1 : 0;
            havePending = true;
            i++;
        }
    };
    auto drawOne = [&](uint64_t gpuUs, bool lower) {
        const int idx = nextIdx;  // runtime 照順序給
        nextIdx = (nextIdx + 1) % images;
        if (guard) {
            const uint32_t w = reuse.waitUs(idx, t, displayPeriodUs, lower);
            if (w > 0 && waitReal) {  // 對照組：拿到之後等到夠久（程式沒有這樣做）
                res.waits++;
                res.waitMaxUs = std::max<uint64_t>(res.waitMaxUs, w);
                t += w;
            }
            else if (w > 0) {  // 程式的做法：只記次數（行尾的 reuseEarly）
                res.early++;
                res.waitMaxUs = std::max<uint64_t>(res.waitMaxUs, w);
            }
        }
        reuse.onAcquire(idx);
        writes.push_back({t, idx, lower});
        t += gpuUs;
        reuse.onRelease(t, lower);
        if (!lower) {
            seq++;
        }
        releases.push_back({t, idx, seq, lower});
    };
    while (i < arrivals.size() || havePending) {
        if (!havePending) {
            t = std::max(t, arrivals[i]);
            i++;
        }
        havePending = false;
        drawOne(realGpuUs, false);  // 真的那一半
        absorb();
        if (havePending) {
            res.synthSkipped++;  // §VR-SYNTH-BUSY
            continue;
        }
        if (guard && reuse.waitUs(reuse.predictNext(), t, displayPeriodUs, true) > 0) {
            res.reuseSkipped++;  // §VR-SWAP-REUSE：這一張不補
            continue;
        }
        drawOne(synthGpuUs, true);  // 真的＋補出來的
        res.synthDrawn++;
        absorb();
    }
    // XR frame thread：每個顯示週期送出「這一刻最後 release 的那一張」。一張串流影像第一次被顯示用上半，
    // 之後有補出來的那一半就用下半（XrVideo::current() 的規則）
    const uint64_t end = releases.empty() ? 0 : releases.back().t;
    size_t r = 0;
    int last = -1, lastSeq = 0, firstShown = 0;
    bool lastSynth = false;
    for (uint64_t te = framePhaseUs; te < end; te += displayPeriodUs) {
        while (r < releases.size() && releases[r].t <= te) {
            last = releases[r].idx;
            lastSeq = releases[r].seq;
            lastSynth = releases[r].synth;
            r++;
        }
        if (last < 0) {
            continue;
        }
        bool lowerShown = false;
        if (lastSeq != firstShown) {
            firstShown = lastSeq;
        }
        else {
            lowerShown = lastSynth;
        }
        for (const Write& w : writes) {
            // 每一次改寫都會畫上半；下半只有補幀那一次會畫
            if (w.idx == last && w.t > te && (!lowerShown || w.lower)) {
                const uint64_t gap = w.t - te;
                res.minGapUs = std::min(res.minGapUs, gap);
                res.tooEarly += gap < displayPeriodUs ? 1 : 0;
                break;
            }
        }
    }
    return res;
}

std::vector<uint64_t> steady(int n, uint64_t streamPeriodUs)
{
    std::vector<uint64_t> a;
    for (int k = 0; k < n; k++) {
        a.push_back(1000 + static_cast<uint64_t>(k) * streamPeriodUs);
    }
    return a;
}

// 每 every 張有一張晚 lateUs 到（它和下一張就擠在一起）
std::vector<uint64_t> bunched(int n, uint64_t streamPeriodUs, int every, uint64_t lateUs)
{
    std::vector<uint64_t> a = steady(n, streamPeriodUs);
    for (int k = 0; k < n; k++) {
        if (k % every == every / 2) {
            a[static_cast<size_t>(k)] += lateUs;
        }
    }
    return a;
}

}  // namespace

int main()
{
    // ---- SwapReuse 本身
    {
        xrsynth::SwapReuse u;
        u.reset(3);
        CHECK(u.waitUs(0, 5000, 6944, true) == 0 && u.predictNext() == -1, "no record: never waits, nothing to predict");
        u.onAcquire(0);
        u.onRelease(1000, false);  // 0 是最後 release 的那一張
        CHECK(u.predictNext() == 1, "images are handed out in order");
        CHECK(u.waitUs(0, 2000, 6944, true) == 0, "still the last released image: nothing to compare with");
        u.onAcquire(1);
        u.onRelease(4000, true);  // 0 從 4000 起不會再被新的 xrEndFrame 引用
        CHECK(u.img[0].useEndUs == 4000 && u.img[1].useEndUs == 0, "the previous image's last possible use is the next release");
        CHECK(u.waitUs(0, 4000 + 6944, 6944, true) == 0, "one display period has passed");
        CHECK(u.waitUs(0, 4000 + 2000, 6944, true) == 6944 - 2000, "reused 2 ms later: the rest of one display period");
        CHECK(u.goneUs(0, 6000, 6944, true) == 2000 && xrsynth::SwapReuse::gapClass(2000, 6944) == 0, "2 ms: less than half a period");
        CHECK(xrsynth::SwapReuse::gapClass(4000, 6944) == 1 && xrsynth::SwapReuse::gapClass(6000, 6944) == 2 &&
                  xrsynth::SwapReuse::gapClass(8000, 6944) == 3 && xrsynth::SwapReuse::gapClass(9000, 6944) == 4,
              "gap classes: <0.75, <1, <1.25, longer");
        CHECK(u.goneUs(1, 6000, 6944, true) == xrsynth::SwapReuse::kUnknown, "the last released image has no gap yet");
        CHECK(u.waitUs(0, 6000, 0, true) == 0, "display period unknown: never waits");
        CHECK(u.waitUs(7, 6000, 6944, true) == 0 && u.waitUs(-1, 6000, 6944, true) == 0, "index out of range");
        // 帶補幀那一半的影像（1 號，4000 release）：之後的格用的是下半，上半只在 release 後頭兩格可能被用到
        u.onAcquire(2);
        u.onRelease(40000, false);  // 1 號一直是最後一張到 40000（下一張晚到）
        CHECK(u.waitUs(1, 41000, 6944, true) == 6944 - 1000, "rewriting the lower half: last used at 40000");
        CHECK(u.waitUs(1, 41000, 6944, false) == 0, "rewriting only the top half: it was last used two periods after its release");
        u.reset(3);
        CHECK(u.waitUs(0, 6000, 6944, true) == 0 && u.lastReleased == -1, "reset forgets everything");
    }

    // ---- 平常的節奏：不會太早改寫，規則也不必等（144/72、120/60、90/45；補幀那一半的 GPU 時間 3 與 4 ms）
    struct Mode { uint32_t display; uint64_t stream; };
    const Mode modes[] = {{6944, 13889}, {8333, 16667}, {11111, 22222}};
    for (const Mode& m : modes) {
        for (uint64_t synthGpu : {3000ull, 4000ull}) {
            for (uint64_t phase = 0; phase < m.display; phase += 500) {
                const Result off = simulate(steady(200, m.stream), m.display, phase, false, 1500, synthGpu);
                const Result on = simulate(steady(200, m.stream), m.display, phase, true, 1500, synthGpu);
                CHECK(off.tooEarly == 0, "steady arrivals: nothing is rewritten early even without the rule");
                CHECK(on.tooEarly == 0 && on.early == 0 && on.reuseSkipped == 0, "steady arrivals: the rule never skips, nothing is early");
                CHECK(on.synthDrawn == off.synthDrawn, "steady arrivals: as many synthesized halves as before");
            }
        }
    }

    // ---- 兩張擠在一起到（每 10 張有一張晚 9 ms，和下一張只差 4.9 ms）：12-05 外地場次每秒都有
    {
        int offEarly = 0, onEarly = 0, onWaits = 0, onSkips = 0, offSynth = 0, onSynth = 0;
        uint64_t offMin = ~0ull, onMin = ~0ull, onWaitMax = 0;
        int phases = 0;
        for (uint64_t phase = 0; phase < 6944; phase += 250) {
            const std::vector<uint64_t> arr = bunched(400, 13889, 10, 9000);
            const Result off = simulate(arr, 6944, phase, false);
            const Result on = simulate(arr, 6944, phase, true);
            offEarly += off.tooEarly;
            onEarly += on.tooEarly;
            onWaits += on.early;
            onSkips += on.reuseSkipped;
            offSynth += off.synthDrawn;
            onSynth += on.synthDrawn;
            offMin = std::min(offMin, off.minGapUs);
            onMin = std::min(onMin, on.minGapUs);
            onWaitMax = std::max(onWaitMax, on.waitMaxUs);
            phases++;
        }
        std::printf("bunched arrivals (400 frames x %d phases): without the rule %d slots rewritten early (min gap %llu us), %d synthesized; "
                    "with it %d (min gap %llu us), %d synthesized, %d skipped, %d early real halves (short by at most %llu us)\n",
                    phases, offEarly, static_cast<unsigned long long>(offMin), offSynth, onEarly,
                    static_cast<unsigned long long>(onMin), onSynth, onSkips, onWaits, static_cast<unsigned long long>(onWaitMax));
        CHECK(offEarly > 0, "REPRO: without the rule a submitted image is rewritten within one display period");
        CHECK(offMin < 5000, "REPRO: the shortest submit-to-rewrite gap is a few ms");
        CHECK(onEarly == 0, "with the rule nothing is rewritten within one display period of being submitted");
        CHECK(onMin >= 6944, "with the rule every submitted region stays untouched for one display period");
        CHECK(onSkips > 0 && onSkips <= 40 * phases, "at most one synthesized half is given up per bunch");
        CHECK(onWaits == 0, "the real half is never early in this pattern: skipping the synthesized half is enough");
        CHECK(onSynth >= offSynth - 40 * phases, "everything else is still synthesized");
    }

    // ---- 三張擠在一起，而且第三張比平常早到（一張晚 12 ms、下一張準時、再下一張早 11 ms）：略過補的那一半（§VR-SYNTH-BUSY）
    // 之後，第三張「真的那一半」會拿到剛剛才送出去的那一張影像。真的影像不能不畫；等到夠久（對照組）就不會太早改寫，
    // 但影像 render thread 要停最長 5.4 ms。程式不等、只記次數（reuseEarly）：這種情況照舊會太早改寫，不比沒有規則時多
    {
        std::vector<uint64_t> arr = steady(400, 13889);
        for (size_t k = 5; k + 2 < arr.size(); k += 10) {
            arr[k] += 12000;
            arr[k + 1] += 0;
            arr[k + 2] -= 11000;
        }
        std::sort(arr.begin(), arr.end());
        int offEarly = 0, onEarly = 0, skipped = 0, counted = 0, refEarly = 0, refWaits = 0;
        uint64_t refWaitMax = 0;
        for (uint64_t phase = 0; phase < 6944; phase += 250) {
            offEarly += simulate(arr, 6944, phase, false).tooEarly;
            const Result on = simulate(arr, 6944, phase, true);
            onEarly += on.tooEarly;
            skipped += on.synthSkipped;
            counted += on.early;
            CHECK(on.waits == 0, "the code never holds the render thread");
            const Result ref = simulate(arr, 6944, phase, true, 1500, 3000, 3, true);
            refEarly += ref.tooEarly;
            refWaits += ref.waits;
            refWaitMax = std::max(refWaitMax, ref.waitMaxUs);
        }
        std::printf("three bunched frames: without the rule %d early; with it %d (%d counted as reuseEarly), busy-skips %d; "
                    "if the real half waited: %d early, %d waits (longest %llu us)\n",
                    offEarly, onEarly, counted, skipped, refEarly, refWaits, static_cast<unsigned long long>(refWaitMax));
        CHECK(offEarly > 0, "REPRO: three bunched frames rewrite a submitted image early");
        CHECK(skipped > 0, "the model does exercise the busy-skip path");
        CHECK(onEarly <= offEarly, "not waiting is never worse than having no rule");
        CHECK(onEarly == 0 || counted > 0, "what is left over shows up in the reuseEarly counter");
        CHECK(refEarly == 0 && refWaits > 0 && refWaitMax <= 6944,
              "reference: waiting on the real half would remove it, at up to one display period");
    }

    if (g_Fail == 0) {
        std::printf("swap_reuse_test: all checks passed\n");
        return 0;
    }
    std::printf("swap_reuse_test: %d check(s) FAILED\n", g_Fail);
    return 1;
}
