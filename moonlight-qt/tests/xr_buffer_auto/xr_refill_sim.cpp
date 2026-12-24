// §VR-BUFFER-SHED × §VR-BUFFER-REFILL 離線模擬：用真的 xrbufferauto.h 與主機真的 refill_watch_t。
// 每個顯示格照 XrVideo::current 的順序：wantShed → pick → step；每秒照 pcvrTimingTick 送一次累計 lag1/lag0。
// 主機接受補緩衝後模擬 kRefillPpm 的 burst（相位提前一個串流週期，多送一張）。
#include "../../app/streaming/xr/xrbufferauto.h"
#include "../../../Sunshine/src/vr/vr_latch.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {
constexpr double kP = 6944.444;  // 144 Hz（µs）
int g_fail = 0;

void check(bool ok, const char* what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_fail += ok ? 0 : 1;
}

// 舊規則（db0ba9ad 之前）：連續 kShedUs 每一格都落後 ≥2 張才跳。
struct OldShed {
    uint64_t sinceUs = 0;

    bool want(uint64_t lastShown, uint64_t newest, uint64_t now, int depth, int div)
    {
        if (depth < 2 || div > 1 || sinceUs == 0 || now - sinceUs < xrbuf::AutoDepth::kShedUs ||
            newest < lastShown + 3) {
            return false;
        }
        sinceUs = 0;
        return true;
    }

    void onShown(uint64_t shown, uint64_t lastShown, uint64_t newest, uint64_t now, int depth, int div)
    {
        if (depth >= 2 && div <= 1 && lastShown != 0 && shown == lastShown + 1 && newest >= shown + 2) {
            if (sinceUs == 0) {
                sinceUs = now;
            }
        }
        else {
            sinceUs = 0;
        }
    }
};

enum class Rule { New, Old, Off };

struct Params {
    double slackUs;
    double sigmaUs;
    double lateP;
    double secs = 600.0;
    int extra = 2;
    int seed = 1224;
};

struct Stats {
    double skipPerMin = 0.0;
    double refillPerMin = 0.0;
    double repeatPerMin = 0.0;
    double lagAvg = 0.0;
    double lagLastMin = 0.0;
    uint32_t sheds = 0;
    uint32_t refills = 0;
    uint32_t refillThenShed = 0;  // 補過之後（未再跳過前）又跳的次數
    uint32_t skippedFrames = 0;
    uint32_t repeats = 0;
    uint32_t ups = 0;
    uint32_t downs = 0;
    int lastDepth = 1;
};

Stats run(const Params& p, Rule rule)
{
    std::mt19937 rng(static_cast<uint32_t>(p.seed));
    std::normal_distribution<double> jit(0.0, p.sigmaUs);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    const int frames = static_cast<int>(p.secs * 1e6 / kP);

    struct Host {
        std::mt19937& rng;
        std::normal_distribution<double>& jit;
        std::uniform_real_distribution<double>& uni;
        double slackUs;
        double lateP;
        double hostTime = 0.0;
        bool haveHost = false;
        double lastArrival = -1e300;
        double burstRemainingUs = 0.0;

        double next()
        {
            if (!haveHost) {
                hostTime = kP;
                haveHost = true;
            }
            else {
                double cut = 0.0;
                if (burstRemainingUs > 0.0) {
                    cut = std::min(burstRemainingUs, kP * static_cast<double>(vr::latch::controller_t::kRefillPpm) / 1e6);
                    burstRemainingUs -= cut;
                }
                hostTime += kP - cut;
            }
            double a = hostTime - slackUs + jit(rng) + (uni(rng) < lateP ? 5000.0 : 0.0);
            if (a < lastArrival) {
                a = lastArrival;  // 交付照順序
            }
            lastArrival = a;
            return a;
        }
    } host{rng, jit, uni, p.slackUs, p.lateP};

    bool haveNext = false;
    double nextArrival = 0.0;
    auto ensureNext = [&] {
        if (!haveNext) {
            nextArrival = host.next();
            haveNext = true;
        }
    };

    xrbuf::AutoDepth a;
    a.reset(2);
    a.depth = 2;
    OldShed old;

    // 主機：真的 refill_watch_t；控制器只模擬 v2 的 request_refill 接受條件（暖機後、不在盲區）。
    vr::latch::refill_watch_t watch;
    int64_t blindUntilNs = 0;
    const double burstDurUs = std::min(static_cast<double>(vr::latch::controller_t::kRefillMaxUs),
                                       static_cast<double>(std::llround(kP * 1e6 /
                                                                        static_cast<double>(vr::latch::controller_t::kRefillPpm))));

    uint64_t lastShown = 0, newest = 0;
    uint32_t lag1Total = 0, lag0Total = 0;
    bool initialized = false;
    std::vector<double> minLagSum(10, 0.0);
    std::vector<uint32_t> minLagN(10, 0);
    Stats s;
    int64_t nextReportNs = 1000000000ll;
    bool refillSinceLastShed = false;

    for (int n = 4 + p.extra; n < frames; ++n) {
        const double now = n * kP;
        const uint64_t nowUs = static_cast<uint64_t>(std::llround(now));
        ensureNext();
        while (haveNext && nextArrival <= now) {
            newest++;
            haveNext = false;
            ensureNext();
        }
        if (!initialized) {
            lastShown = newest - static_cast<uint64_t>(p.extra);
            initialized = true;
            continue;
        }
        const int minute = std::min(9, static_cast<int>(now / 60000000.0));
        const int depthBefore = a.depth;
        bool shed = false;
        if (rule == Rule::New) {
            if (a.wantShed(lastShown, newest, nowUs, 1)) {
                shed = true;
            }
        }
        else if (rule == Rule::Old) {
            if (old.want(lastShown, newest, nowUs, a.depth, 1)) {
                shed = true;
            }
        }
        if (shed) {
            s.sheds++;
            if (refillSinceLastShed) {
                s.refillThenShed++;
            }
            refillSinceLastShed = false;
        }
        const int pickDepth = shed ? 1 : a.depth;
        const uint64_t shown = std::min(xrbuf::pick(lastShown, newest, pickDepth), newest);
        if (shown == lastShown) {
            s.repeats++;
        }
        else {
            if (shown == newest) {
                lag0Total++;
            }
            else {
                lag1Total++;
            }
            if (lastShown != 0 && shown > lastShown + 1) {
                s.skippedFrames += static_cast<uint32_t>(shown - lastShown - 1);
            }
        }
        if (rule == Rule::Old) {
            old.onShown(shown, lastShown, newest, nowUs, depthBefore, 1);
        }
        a.step(shown, lastShown, newest, nowUs, 1);
        lastShown = shown;

        const double lag = static_cast<double>(newest - shown);
        minLagSum[minute] += lag;
        minLagN[minute]++;

        // 1 Hz CLIENT_TIMING：pcvrTimingTick 的視窗，帶累計值。
        while (static_cast<int64_t>(std::llround(now * 1000.0)) >= nextReportNs) {
            const int64_t nowNs = nextReportNs;
            nextReportNs += 1000000000ll;
            const bool wantRefill = watch.on_report(lag1Total, lag0Total, nowNs);
            if (wantRefill && nowNs >= 3000000000ll && nowNs >= blindUntilNs) {
                watch.on_requested(nowNs);
                s.refills++;
                refillSinceLastShed = true;
                blindUntilNs = nowNs + static_cast<int64_t>(std::llround(burstDurUs * 1000.0)) +
                               vr::latch::controller_t::kRefillSettleNs;
                host.burstRemainingUs += kP;  // 相位提前一整個串流週期（host 多送一張）
            }
        }
    }
    s.skipPerMin = static_cast<double>(s.skippedFrames) / (p.secs / 60.0);
    s.refillPerMin = static_cast<double>(s.refills) / (p.secs / 60.0);
    s.repeatPerMin = static_cast<double>(s.repeats) / (p.secs / 60.0);
    double lagTotal = 0.0;
    uint32_t lagN = 0;
    for (int m = 0; m < 10; ++m) {
        lagTotal += minLagSum[m];
        lagN += minLagN[m];
    }
    s.lagAvg = lagN ? lagTotal / lagN : 0.0;
    s.lagLastMin = minLagN[9] ? minLagSum[9] / minLagN[9] : 0.0;
    s.ups = a.ups;
    s.downs = a.downs;
    s.lastDepth = a.depth;
    return s;
}

}  // namespace

int main()
{
    const double slacks[] = {1000.0, 2000.0, 3000.0, 4000.0, 5000.0, 6000.0};
    const double sigmas[] = {200.0, 600.0, 1000.0, 1500.0};
    const double lates[] = {0.0, 0.05, 0.10};

    printf("slack_ms sigma_ms late_pct | rule skip/min refill/min repeat/min avgLag lastMinLag sheds refillThenShed up down finalDepth\n");
    uint32_t totalNewRefills = 0, totalOldRefills = 0;
    uint32_t totalNewSheds = 0, totalOldSheds = 0;
    uint32_t totalRefillThenShed = 0;
    uint32_t maxNewRefills = 0, maxOldRefills = 0;
    double maxNewLag = 0.0, maxOldLag = 0.0;
    for (double slack : slacks) {
        for (double sigma : sigmas) {
            for (double late : lates) {
                Params p{slack, sigma, late};
                const Stats nw = run(p, Rule::New);
                const Stats od = run(p, Rule::Old);
                totalNewRefills += nw.refills;
                totalOldRefills += od.refills;
                totalNewSheds += nw.sheds;
                totalOldSheds += od.sheds;
                totalRefillThenShed += nw.refillThenShed + od.refillThenShed;
                maxNewRefills = std::max(maxNewRefills, nw.refills);
                maxOldRefills = std::max(maxOldRefills, od.refills);
                maxNewLag = std::max(maxNewLag, nw.lagAvg);
                maxOldLag = std::max(maxOldLag, od.lagAvg);
                printf("%.1f %.1f %.0f | new %.3f %.3f %.3f %.3f %.3f %u %u %u %u %d\n",
                       slack / 1000.0, sigma / 1000.0, late * 100.0,
                       nw.skipPerMin, nw.refillPerMin, nw.repeatPerMin, nw.lagAvg, nw.lagLastMin,
                       nw.sheds, nw.refillThenShed, nw.ups, nw.downs, nw.lastDepth);
                printf("%.1f %.1f %.0f | old %.3f %.3f %.3f %.3f %.3f %u %u %u %u %d\n",
                       slack / 1000.0, sigma / 1000.0, late * 100.0,
                       od.skipPerMin, od.refillPerMin, od.repeatPerMin, od.lagAvg, od.lagLastMin,
                       od.sheds, od.refillThenShed, od.ups, od.downs, od.lastDepth);
            }
        }
    }
    printf("TOTAL new sheds=%u refills=%u maxRefills=%u maxAvgLag=%.3f\n", totalNewSheds, totalNewRefills, maxNewRefills,
           maxNewLag);
    printf("TOTAL old sheds=%u refills=%u maxRefills=%u maxAvgLag=%.3f\n", totalOldSheds, totalOldRefills, maxOldRefills,
           maxOldLag);
    printf("TOTAL refillThenShed=%u\n", totalRefillThenShed);

    // 「跳→補→跳」的判定：任一條規則在補過之後、下一次跳之前有沒有又補又跳。
    check(totalRefillThenShed == 0, "no shed after a refill in any 10-minute run (no ping-pong loop)");

    // 直接檢查真的 refill_watch_t 規則有接上：連續兩秒都只有最新那張（≥90%）才要求補。
    {
        vr::latch::refill_watch_t w;
        check(!w.on_report(0, 0, 1000000000ll), "refill_watch: first report only seeds");
        check(!w.on_report(0, 144, 2000000000ll), "refill_watch: one empty second is not enough");
        check(w.on_report(0, 288, 3000000000ll), "refill_watch: two empty seconds request refill");
        w.on_requested(3000000000ll);
        check(!w.on_report(1, 430, 4000000000ll), "refill_watch: backoff after request");
        check(!w.on_report(100, 430, 9000000000ll), "refill_watch: buffer present does not request");
        check(!w.on_report(100, 574, 10000000000ll), "refill_watch: empty run restarts from zero");
        check(w.on_report(100, 718, 11000000000ll), "refill_watch: two new empty seconds request again");
    }

    printf(g_fail ? "RESULT FAIL (%d)\n" : "RESULT PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
