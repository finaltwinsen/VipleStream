// §VR-SYNTH-TIMELINE：xrtimeline.h 的單元測試，加一份整條流程的模擬（到達抖動＋停頓、畫圖時間、四條 swapchain 輪流覆寫）
#include "streaming/xr/xrtimeline.h"
#include "timeline_replay_data.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

static int g_Fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_Fail++; } } while (0)

using namespace xrtl;

struct Out { double even, stuck, jump, back, lateMs, jitMs, shownReal; int64_t d; };

// slot＝顯示格 ms；到達＝規則時刻＋|N(0,sig)|＋偶爾停住再一口氣送出（平均每 lam ms 一次、長度平均 dur ms）
// arrivalMs 非空時改用它算到達時刻（ms；t＝這一張的規則時刻＋1.7 ms、i＝第幾張）
static Out simulate(bool timeline, double sig, double lam, double dur, unsigned seed, double secs = 120,
                    double (*arrivalMs)(double t, int i) = nullptr)
{
    const double S = 1000.0 / 144, T = 2 * S, realMs = 1.3, synthMs = 1.8;
    std::mt19937 rng(seed);
    std::normal_distribution<double> nd(0, sig > 0 ? sig : 1);
    std::exponential_distribution<double> gapE(lam > 0 ? 1 / lam : 1), durE(dur > 0 ? 1 / dur : 1);
    const int n = static_cast<int>(secs * 1000 / T);
    std::vector<double> arr(n);
    double g0 = gapE(rng), g1 = g0 + durE(rng), prev = 0;
    for (int i = 0; i < n; i++) {
        double a;
        if (arrivalMs) {
            a = arrivalMs(i * T + 1.7, i);
        }
        else {
            a = i * T + 1.7 + (sig > 0 ? std::fabs(nd(rng)) : 0);
            if (lam > 0) {
                while (a >= g1) { g0 = g1 + gapE(rng); g1 = g0 + durE(rng); }
                if (a >= g0) a = g1;
            }
        }
        arr[i] = prev = std::max(prev, a);
    }
    struct Ev { double t; int slot; Image im; int seq; };  // t 時刻這一條換成 im（之前先失效）
    Image ring[4]; int ringSeq[4] = {-1, -1, -1, -1};
    std::vector<Ev> evs; size_t ei = 0;
    FrameIndex fi; Clock ck; Latch latch; Cadence cad;
    double busy = 0; int next = 0, ringPos = 0, curSeq = -1, done = 0; int64_t curC = 0; bool have = false;
    int newest = -1; int64_t newestC = kNone; int lastSeen = -1; int64_t last = kNone; int shownFor = 0, lastSeq = -1;
    std::vector<double> lag;
    // render thread：在 [.., until) 之前能開始的工作都排進去
    auto render = [&](double until) {
        for (;;) {
            double t = std::max(busy, have ? busy : 0.0);
            // 有新影像在等：拿最新的那一張（信箱只留一張）
            int pend = next - 1;
            while (pend + 1 < n && arr[pend + 1] <= t) pend++;
            if (pend >= next) {
                if (t >= until) return;
                for (int k = next; k <= pend; k++) curC = fi.onFrame(static_cast<int64_t>(k * T * 90), S * 90, 2);
                next = pend + 1; curSeq = pend; done = 0; have = true;
                busy = t + realMs;
                evs.push_back({busy, ringPos++ % 4, {curC, 0}, curSeq});
                continue;
            }
            const double arrive = next < n ? arr[next] : 1e18;
            double start = 1e18; int step = 0;
            if (have && done < (timeline ? kMaxStep : 1)) {
                step = timeline ? nextStep(curC, done, latch.wantAfter(static_cast<uint64_t>((t + synthMs) * 1000))) : 1;
                start = t;
                if (timeline && step > 1 && latch.valid()) {
                    const uint64_t w = latch.whenUs(curC + step);
                    if (w != 0) start = std::max(t, w / 1000.0 - synthMs - 0.8);
                }
            }
            if (start < arrive) {
                if (start >= until) return;
                done = step; busy = start + synthMs;
                evs.push_back({busy, ringPos++ % 4, {curC + step, step}, curSeq});
                continue;
            }
            if (arrive >= until) return;
            busy = std::max(busy, arrive);
        }
    };
    const int slots = static_cast<int>(secs * 1000 / S) - 40;
    int reals = 0, total = 0;
    for (int s = 1; s < slots; s++) {
        const double t = s * S;
        render(t);
        for (; ei < evs.size() && evs[ei].t <= t; ei++) {
            ring[evs[ei].slot] = evs[ei].im; ringSeq[evs[ei].slot] = evs[ei].seq;
            if (evs[ei].im.step == 0) { newest = evs[ei].seq; newestC = evs[ei].im.at; }
        }
        ck.onSlot(static_cast<int64_t>(s * S * 1e6), static_cast<int64_t>(S * 1e6));
        if (newest < 0) continue;
        if (newest != lastSeen) { ck.onArrival(newestC, lastSeen < 0 ? 0 : newest - lastSeen - 1, 2); lastSeen = newest; }
        int at = -1;
        if (timeline) {
            at = pick(ring, 4, ck.want(), last);
        }
        else {
            shownFor = newest == lastSeq ? shownFor + 1 : 0; lastSeq = newest;
            for (int i = 0; i < 4; i++) if (ringSeq[i] == newest && ring[i].step == (shownFor > 0 ? 1 : 0)) at = i;
            if (at < 0) for (int i = 0; i < 4; i++) if (ringSeq[i] == newest) at = i;
        }
        latch.us = static_cast<uint64_t>(t * 1000); latch.periodUs = static_cast<uint32_t>(S * 1000); latch.want = ck.want();
        if (at < 0) continue;
        last = ring[at].at;
        if (s > 600) { cad.onShown(last, ring[at].step, s); lag.push_back(s - static_cast<double>(last)); total++; reals += ring[at].step == 0; }
        else if (s == 600) cad = Cadence();
    }
    Out o{};
    double m = 0; for (double x : lag) m += x; m /= lag.size();
    double j = 0; int jn = 0;
    for (size_t i = 18; i + 18 < lag.size(); i++) { double a = 0; for (int k = -18; k <= 18; k++) a += lag[i + k]; a = lag[i] - a / 37; j += a * a; jn++; }
    o.even = 100.0 * cad.even / cad.total; o.stuck = 100.0 * cad.stuck / cad.total; o.jump = 100.0 * cad.jump / cad.total; o.back = 100.0 * cad.back / cad.total;
    o.lateMs = m * S; o.jitMs = std::sqrt(j / jn) * S; o.shownReal = 100.0 * reals / total; o.d = ck.delay();
    return o;
}

// 每 10 秒一次的三角形排隊：1.2 秒由基準 1.7 ms 升到 peakMs、停 0.3 秒、1.2 秒降回
static double triQueue(double t, double peakMs)
{
    const double phase = std::fmod(t, 10000.0), base = 1.7;
    double q = 0;
    if (phase < 1200) q = phase / 1200;
    else if (phase < 1500) q = 1;
    else if (phase < 2700) q = 1 - (phase - 1500) / 1200;
    return t + (peakMs - base) * q;
}

// 每 10 秒停 190 ms，停的期間到的都一起在結束時到
static double stop190(double t, int)
{
    const double phase = std::fmod(t, 10000.0);
    return phase < 190 ? t + (190 - phase) : t;
}

// 重播錄到的到達情形（timeline_replay_data.h）。以顯示格為單位模擬四條 ring 與補幀：真的那一張畫進 ring 約 0.19 格、
// 補一張約 0.26 格（都不到一格）；補幀照 Latch 要的時刻排。只統計 [from, to] 的顯示格。
static Out replayQueue(const int16_t (*q)[3], size_t nrows, int from, int to)
{
    const double realSlots = 1.3 * 144.0 / 1000.0, synthSlots = 1.8 * 144.0 / 1000.0;
    const int n = static_cast<int>(nrows);
    std::vector<double> arr(n);
    std::vector<int64_t> content(n);
    std::vector<int> skipPref(n + 1, 0);
    for (int i = 0; i < n; i++) {
        arr[i] = q[i][0]; content[i] = q[i][1]; skipPref[i + 1] = skipPref[i] + q[i][2];
    }
    struct Ev { double t; int slot; Image im; int seq; };
    Image ring[4]; std::vector<Ev> evs; size_t ei = 0;
    Clock ck; Latch latch; Cadence cad;
    double busy = 0; int next = 0, ringPos = 0, curSeq = -1, done = 0; int64_t curC = 0; bool have = false;
    int newest = -1; int64_t newestC = kNone; int lastSeen = -1; int64_t last = kNone;
    auto render = [&](double until) {
        for (;;) {
            const double t = busy;
            int pend = next - 1;
            while (pend + 1 < n && arr[pend + 1] <= t) pend++;
            if (pend >= next) {
                if (t >= until) return;
                curC = content[pend]; next = pend + 1; curSeq = pend; done = 0; have = true;
                busy = t + realSlots;
                evs.push_back({busy, ringPos++ % 4, {curC, 0}, curSeq});
                continue;
            }
            const double arrive = next < n ? arr[next] : 1e18;
            double start = 1e18; int step = 0;
            if (have && done < kMaxStep) {
                step = nextStep(curC, done, latch.wantAfter(static_cast<uint64_t>((t + synthSlots) * 1e6)));
                start = t;
                if (step > 1 && latch.valid()) {
                    const uint64_t w = latch.whenUs(curC + step);
                    if (w != 0) start = std::max(t, w / 1e6 - synthSlots - 0.1);
                }
            }
            if (start < arrive) {
                if (start >= until) return;
                done = step; busy = start + synthSlots;
                evs.push_back({busy, ringPos++ % 4, {curC + step, step}, curSeq});
                continue;
            }
            if (arrive >= until) return;
            busy = std::max(busy, arrive);
        }
    };
    int reals = 0, total = 0;
    for (int s = 0; s <= to + 30; s++) {
        render(s);
        for (; ei < evs.size() && evs[ei].t <= s; ei++) {
            ring[evs[ei].slot] = evs[ei].im;
            if (evs[ei].im.step == 0) { newest = evs[ei].seq; newestC = evs[ei].im.at; }
        }
        ck.onSlot(static_cast<int64_t>(s) * 1000000, 1000000);
        if (newest < 0) continue;
        if (newest != lastSeen) {
            int skipped = 0;
            if (lastSeen >= 0) skipped = (newest - lastSeen - 1) + (skipPref[newest + 1] - skipPref[lastSeen + 1]);
            ck.onArrival(newestC, skipped, 2);
            lastSeen = newest;
        }
        const int at = pick(ring, 4, ck.want(), last);
        latch.us = static_cast<uint64_t>(s) * 1000000ull; latch.periodUs = 1000000; latch.want = ck.want();
        if (at < 0) continue;
        last = ring[at].at;
        if (s >= from && s <= to) { cad.onShown(last, ring[at].step, s); reals += ring[at].step == 0; total++; }
    }
    Out o{};
    o.even = 100.0 * cad.even / cad.total; o.stuck = 100.0 * cad.stuck / cad.total; o.jump = 100.0 * cad.jump / cad.total;
    o.back = 100.0 * cad.back / cad.total; o.lateMs = 0; o.jitMs = 0; o.shownReal = 100.0 * reals / total; o.d = ck.delay();
    return o;
}

int main()
{
    {   // 每張影像不是整數格：不可以越差越遠；時刻抖一點點時每張仍是兩格
        for (double per : {7.2, 6.8, 2.5, 3.3}) {
            FrameIndex f; int64_t first = f.onFrame(1000, 625.0, 2), last = first;
            for (int i = 1; i <= 1000; i++) last = f.onFrame(1000 + std::llround(per * 625.0 * i), 625.0, 2);
            CHECK(std::fabs(static_cast<double>(last - first) - per * 1000.0) < per * 1000.0 * 0.012);
        }
        FrameIndex f; int64_t p = f.onFrame(1000, 625.0, 2), bad = 0;
        for (int i = 1; i <= 1000; i++) { const int64_t n = f.onFrame(1000 + 1250 * i + (i % 3 - 1) * 90, 625.0, 2); bad += n - p != 2; p = n; }
        CHECK(bad == 0);
    }
    {   // peek 只看不前進，而且和真的前進一樣
        FrameIndex f; int64_t at = f.onFrame(1000, 625.0, 2);
        for (int i = 1; i <= 200; i++) {
            const int64_t pts = 1000 + 1500 * i, g = f.peek(pts, 625.0, 2), n = f.onFrame(pts, 625.0, 2);
            CHECK(f.peek(-1, 625.0, 2) == 2 && g == n - at && (g == 2 || g == 3));
            at = n;
        }
    }
    {   // 內容時刻：規則間隔、少一張、時戳抖動、沒有時戳
        FrameIndex f; const double s90 = 625;
        const int64_t a = f.onFrame(1000, s90, 2);
        CHECK(f.onFrame(2250, s90, 2) == a + 2);
        CHECK(f.onFrame(4750 + 200, s90, 2) == a + 6);
        CHECK(f.onFrame(-1, s90, 2) == a + 8);
        CHECK(f.onFrame(9000, s90, 2) == a + 10);
        FrameIndex g; int64_t c0 = g.onFrame(0, s90, 2), c = 0;
        for (int i = 1; i <= 20000; i++) c = g.onFrame(static_cast<int64_t>(i * 1250.07) + (i % 3) * 150, s90, 2);
        CHECK(c == c0 + 40000);  // 主機時鐘快一點、時戳抖 ±1.7 ms：每張仍是兩格
    }
    {   // 挑影像：最接近、不往回、同樣近挑推得少的
        const Image im[4] = {{10, 0}, {11, 1}, {12, 2}, {12, 0}};
        CHECK(pick(im, 4, 10, kNone) == 0);
        CHECK(pick(im, 4, 12, 11) == 3);
        CHECK(pick(im, 4, 10, 11) == 1);
        CHECK(pick(im, 4, 14, 11) == 3);
        const Image old[2] = {{kNone, 0}, {5, 0}};
        CHECK(pick(old, 2, 9, 7) == 1);
        CHECK(pick(old, 1, 9, 7) == -1);
        const Image jump[1] = {{100, 0}};
        CHECK(pick(jump, 1, 9, 900) == 0);
    }
    {   // 補哪一格
        CHECK(nextStep(10, 0, kNone) == 1);
        CHECK(nextStep(10, 0, 9) == 1);
        CHECK(nextStep(10, 0, 12) == 2);
        CHECK(nextStep(10, 1, 11) == 2);
        CHECK(nextStep(10, 0, 40) == 5);
        CHECK(nextStep(10, 5, 40) == 0);
        CHECK(nextStep(10, 3, 14) == 4);
        {   // 執行期上限：--vr-test-max-step 調回 3 時，同一支程式回到舊上限
            const int saved = maxStep.load();
            maxStep.store(3);
            CHECK(nextStep(10, 0, 40) == 3);
            maxStep.store(saved);
        }
        Latch l; CHECK(l.wantAfter(5) == kNone); CHECK(l.whenUs(5) == 0);
        l.us = 100000; l.periodUs = 7000; l.want = 50;
        CHECK(l.wantAfter(100001) == 51); CHECK(l.wantAfter(107000) == 51); CHECK(l.wantAfter(107001) == 52);
        CHECK(l.whenUs(52) == 114000); CHECK(l.whenUs(50) == 0);
    }
    {   // 時鐘：漏格照時間補、換更新率從頭來、路徑延遲一次多 10 格很快跟上
        Clock c; c.onSlot(1000000, 7000000); const int64_t s0 = c.slot();
        c.onSlot(1000000 + 21000000, 7000000); CHECK(c.slot() == s0 + 3);
        CHECK(c.want() == kNone);
        c.onArrival(100, 0, 2); CHECK(c.want() == 100);
        // 漏一格時 runtime 回報的週期偏掉一次：照原本的週期算格數，學到的 D 與格號都留著
        c.onSlot(1000000 + 35000000, 14000000); CHECK(c.slot() == s0 + 5); CHECK(c.want() == 102);
        c.onSlot(1000000 + 42000000, 7000000); CHECK(c.slot() == s0 + 6); CHECK(c.want() == 103);
        // 更新率真的換了（連續幾次都是新的週期）：從頭來；統計要跟著重新起算，不可以停在舊的格號
        Cadence cad; cad.onShown(102, 0, c.slot() - 1); cad.onShown(103, 0, c.slot()); CHECK(cad.total == 1 && cad.even == 1);
        int64_t p = 1000000 + 42000000;
        for (int i = 0; i < 3; i++) { c.onSlot(p += 8333333, 8333333); CHECK(c.want() != kNone); }
        c.onSlot(p += 8333333, 8333333); CHECK(c.want() == kNone); CHECK(c.slot() == 0);
        cad.onShown(200, 0, c.slot());
        c.onSlot(p += 8333333, 8333333); cad.onShown(201, 0, c.slot()); CHECK(cad.total == 2 && cad.even == 2);
        Clock f; int64_t q = 1000000; for (int i = 0; i < 2360; i++) f.onSlot(q += 4237288, 6944444);  // 迴圈每秒 236 次、更新率 144
        CHECK(f.slot() > 1420 && f.slot() < 1460);
        Clock v; q = 1000000; for (int i = 0; i < 20000; i++) v.onSlot((q += 6944900) + (i % 2) * 900000, 6944444);  // 時刻抖 ±0.9 ms
        CHECK(std::llabs(v.slot() - 19999) <= 1);
        Clock d; int64_t t = 1000000; int64_t content = 0;
        for (int i = 0; i < 400; i++) { d.onSlot(t += 7000000, 7000000); if (i % 2 == 0) d.onArrival(content += 2, 0, 2); }
        const int64_t d0 = d.delay(); content -= 10;
        for (int i = 0; i < 400; i++) { d.onSlot(t += 7000000, 7000000); if (i % 2 == 0) d.onArrival(content += 2, 0, 2); }
        CHECK(std::llabs(d.delay() - (d0 + 10)) <= 1);
        content += 6;  // 忽然早到三張的量（停頓後補上）：不到半秒就要跟上
        for (int i = 0; i < 60; i++) { d.onSlot(t += 7000000, 7000000); if (i % 2 == 0) d.onArrival(content += 2, 0, 2); }
        CHECK(std::llabs(d.delay() - (d0 + 4)) <= 1);
        int worst = 0;  // 內容一直走得比顯示快（載入時會有）：D 要一路跟著，不可以越差越遠
        for (int i = 0; i < 400; i++) {
            d.onSlot(t += 7000000, 7000000);
            if (i % 2 == 0) d.onArrival(content += i % 4 == 0 ? 3 : 2, 0, 2);
            worst = std::max<int>(worst, static_cast<int>(std::llabs(d.want() - content)));
        }
        CHECK(worst <= 20);  // 連續 2 張同側就調，中間最多差幾格
    }
    struct Case { const char* name; double sig, lam, dur; } cases[] = {
        {"steady", 0, 0, 0}, {"light 1 ms", 1, 0, 0}, {"A", 5, 150, 14}, {"B (12-26)", 7, 200, 18}, {"C", 5, 90, 14}, {"D worse", 7, 120, 25}};
    for (const Case& k : cases) {
        const Out a = simulate(false, k.sig, k.lam, k.dur, 7), b = simulate(true, k.sig, k.lam, k.dur, 7);
        for (const Out* o : {&a, &b})
            std::printf("%-11s %-8s even=%5.1f%% stuck=%4.1f jump=%4.1f back=%4.1f lag=%5.1f ms jitter=%4.1f ms real=%4.1f%% D=%lld\n", k.name,
                        o == &a ? "old" : "timeline", o->even, o->stuck, o->jump, o->back, o->lateMs, o->jitMs, o->shownReal, static_cast<long long>(o->d));
        CHECK(b.even >= a.even - 0.01);
        CHECK(b.jitMs <= a.jitMs + 0.01);
        CHECK(b.lateMs <= a.lateMs + 1000.0 / 144);
        if (k.sig > 1) CHECK(b.even > a.even + 20.0);
        if (k.sig == 0) { CHECK(b.even > 99.9); CHECK(b.shownReal > 49.0); }
    }
    {   // 三角形排隊：每 10 秒升到 85 ms／140 ms，不均（100−even）要跟得上
        const Out a = simulate(true, 0, 0, 0, 7, 120, [](double t, int) { return triQueue(t, 85.0); });
        const Out b = simulate(true, 0, 0, 0, 7, 120, [](double t, int) { return triQueue(t, 140.0); });
        std::printf("tri 85 ms      timeline even=%5.1f%% uneven=%5.1f%% stuck=%4.1f jump=%4.1f back=%4.1f D=%lld\n",
                    a.even, 100.0 - a.even, a.stuck, a.jump, a.back, static_cast<long long>(a.d));
        std::printf("tri 140 ms     timeline even=%5.1f%% uneven=%5.1f%% stuck=%4.1f jump=%4.1f back=%4.1f D=%lld\n",
                    b.even, 100.0 - b.even, b.stuck, b.jump, b.back, static_cast<long long>(b.d));
        CHECK(100.0 - a.even <= 4.0);
        CHECK(100.0 - b.even <= 5.0);
    }
    {   // 每 10 秒停 190 ms 再一次到齊（防退步）
        const Out a = simulate(true, 0, 0, 0, 7, 120, stop190);
        std::printf("stop 190 ms    timeline even=%5.1f%% uneven=%5.1f%% stuck=%4.1f jump=%4.1f back=%4.1f D=%lld\n",
                    a.even, 100.0 - a.even, a.stuck, a.jump, a.back, static_cast<long long>(a.d));
        CHECK(100.0 - a.even <= 3.0);
    }
    {   // 重播兩段錄到的排隊（只統計 From～To）
        const Out a = replayQueue(kQueue1, sizeof(kQueue1) / sizeof(kQueue1[0]), kQueue1From, kQueue1To);
        const Out b = replayQueue(kQueue2, sizeof(kQueue2) / sizeof(kQueue2[0]), kQueue2From, kQueue2To);
        std::printf("replay Q1      timeline even=%5.1f%% uneven=%5.1f%% stuck=%4.1f jump=%4.1f back=%4.1f D=%lld\n",
                    a.even, 100.0 - a.even, a.stuck, a.jump, a.back, static_cast<long long>(a.d));
        std::printf("replay Q2      timeline even=%5.1f%% uneven=%5.1f%% stuck=%4.1f jump=%4.1f back=%4.1f D=%lld\n",
                    b.even, 100.0 - b.even, b.stuck, b.jump, b.back, static_cast<long long>(b.d));
        CHECK(100.0 - a.even <= 12.0);
        CHECK(100.0 - b.even <= 12.0);
    }
    std::printf(g_Fail ? "timeline_test: %d FAILED\n" : "timeline_test: all passed\n", g_Fail);
    return g_Fail ? 1 : 0;
}
