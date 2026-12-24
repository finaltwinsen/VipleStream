// §VR-BUFFER-SHED：頭盔端緩衝「多排的一張整段都沒用到」要跳掉的離線模擬（真的 xrbufferauto.h，固定亂數種子）。
// 影像每個顯示週期到一張，到達時刻＝週期起點＋餘裕＋抖動；每一格照 XrVideo::current 的順序：wantShed → pick → step。
#include "../../app/streaming/xr/xrbufferauto.h"

#include <cstdio>
#include <functional>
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

struct Result {
    uint32_t sheds = 0, repeats = 0, skips = 0, zero = 0;
    double endLag = 0;   // 最後 10 秒平均落後幾張
    double shedAtS = -1; // 第一次跳張的時刻
};

// extra：開場多排幾張；late(i)：第 i 張比平常晚多少 µs
Result run(int extra, double secs, double slackUs, double sigmaUs, const std::function<double(int, std::mt19937&)>& late, bool shedOn = true)
{
    std::mt19937 rng(1224);
    std::normal_distribution<double> jit(0.0, sigmaUs);
    const int frames = static_cast<int>(secs * 1e6 / kP);
    std::vector<double> arrive(frames + 8);
    double prev = 0;
    for (int i = 0; i < frames + 8; i++) {
        double t = (i + 1) * kP - slackUs + jit(rng) + late(i, rng);
        prev = arrive[i] = t > prev ? t : prev;  // 照順序交付
    }
    xrbuf::AutoDepth a;
    a.reset(2);
    a.depth = 2;
    Result r;
    uint64_t lastShown = 0, newest = 0;
    double lagSum = 0;
    int lagN = 0;
    for (int n = 4 + extra; n < frames; n++) {
        const double now = n * kP;
        while (newest < arrive.size() && arrive[newest] <= now) {
            newest++;
        }
        if (lastShown == 0) {
            lastShown = newest - static_cast<uint64_t>(extra);  // 開場的落後張數
            continue;
        }
        int depth = a.depth;
        if (shedOn && a.wantShed(lastShown, newest, static_cast<uint64_t>(now))) {
            depth = 1;
            if (r.shedAtS < 0) {
                r.shedAtS = now / 1e6;
            }
        }
        const uint64_t shown = xrbuf::pick(lastShown, newest, depth);
        r.repeats += shown == lastShown;
        r.zero += shown != lastShown && shown == newest;
        r.skips += shown > lastShown + 1 ? static_cast<uint32_t>(shown - lastShown - 1) : 0;
        a.step(shown, lastShown, newest, static_cast<uint64_t>(now));
        lastShown = shown;
        if (n > frames - 1440) {
            lagSum += static_cast<double>(newest - shown);
            lagN++;
        }
    }
    r.sheds = a.sheds;
    r.endLag = lagN ? lagSum / lagN : 0;
    return r;
}

void print(const char* name, const Result& r)
{
    printf("%-34s sheds=%u at=%.1fs repeats=%u skips=%u lag0=%u endLag=%.2f\n", name, r.sheds, r.shedAtS, r.repeats, r.skips, r.zero, r.endLag);
}
}  // namespace

int main()
{
    auto none = [](int, std::mt19937&) { return 0.0; };
    // 5% 的影像晚 5 ms：落後兩張時變成一張，舊規則每次都重新數，整場都跳不掉
    auto some = [](int, std::mt19937& g) { return std::uniform_real_distribution<double>(0, 1)(g) < 0.05 ? 5000.0 : 0.0; };
    // 遠端網路：每秒約兩次晚 1.6 格——多排的那一張有用
    auto remote = [](int, std::mt19937& g) { return std::uniform_real_distribution<double>(0, 1)(g) < 0.014 ? 1.6 * kP : 0.0; };

    const Result clean = run(2, 60, 3800, 400, none);
    print("two queued, clean", clean);
    check(clean.sheds == 1 && clean.endLag < 1.1 && clean.repeats == 0, "one frame is dropped once and the queue stays at one");

    const Result jitter = run(2, 60, 3800, 600, some);
    print("two queued, 5% late by 5 ms", jitter);
    check(jitter.sheds >= 1 && jitter.sheds <= 2 && jitter.endLag < 1.1, "occasional late frames no longer keep the extra frame");
    check(jitter.repeats == 0, "no repeated frame after the drop");

    const Result one = run(1, 60, 3800, 600, some);
    print("one queued, 5% late by 5 ms", one);
    check(one.sheds == 0 && one.skips == 0, "the normal one-frame queue is left alone");

    const Result far = run(2, 60, 3800, 600, remote);
    const Result farOff = run(2, 60, 3800, 600, remote, false);
    print("two queued, remote jitter", far);
    print("  same, never dropping", farOff);
    check(far.repeats <= farOff.repeats + 12, "remote jitter: dropping does not cost many repeats");

    // 斷線 175 ms 後一口氣補進來：先重複，之後排很多張，要能回到一張
    auto outage = [](int i, std::mt19937&) { return i >= 1440 && i < 1465 ? (1465 - i) * kP : 0.0; };
    const Result burst = run(1, 60, 3800, 400, outage);
    print("175 ms outage then a burst", burst);
    check(burst.endLag < 1.1, "after an outage the queue returns to one frame");

    printf(g_fail ? "RESULT FAIL (%d)\n" : "RESULT PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
