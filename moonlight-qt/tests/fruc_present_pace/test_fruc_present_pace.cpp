// §REVIEW-1224 P6-1／P6-2：平面補幀送出節拍（streaming/frucpresentpace.h）的單元測試。
// 不依賴 Qt／SDL／D3D，以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
// 後半是送出佇列的模擬：4 張的交換鏈、每次更新只取一張、Pacer 的丟張規則，桌面合成（視窗模式）多一格。
// 模擬把一組的送出當成同時等緩衝，三倍加桌面合成時會高估延遲，所以三倍只跑視窗外。
#include "frucpresentpace.h"

#include <cstdio>
#include <deque>
#include <random>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

using namespace FrucPresentPace;

struct SimIn {
    double hz = 60;
    double srcFps = 30;
    int ratio = 2;
    int composed = 0;      // 1＝視窗模式（桌面合成多一格）
    bool guard = false;
    int hold = 1;
    double stallEverySec = 0;  // 網路每隔幾秒停 60 ms
    double secs = 300;
};
struct SimOut {
    double latMs = 0;       // 收到→真幀開始亮，平均
    double dropPer10s = 0;  // Pacer 丟掉的真實畫面
    double fewerPer10s = 0; // 少補的張數
    int threshold = 0;
    double shareInterp = 0; // 補幀那幾張佔的顯示時間
};

static SimOut simulate(const SimIn& in)
{
    std::mt19937 rng(7);
    std::gamma_distribution<double> jitter(1.6, 1.0 / 1.6);
    const double tv = 1000.0 / in.hz, ts = 1000.0 / in.srcFps;
    const int n = static_cast<int>(in.secs * in.srcFps);
    std::vector<double> arr(n);
    for (int i = 0; i < n; ++i) {
        arr[i] = i * ts + jitter(rng);
        if (in.stallEverySec > 0 && i * ts > 1000.0) {
            const double phase = std::fmod(i * ts / 1000.0, in.stallEverySec) * 1000.0;
            if (phase < 60.0) {
                arr[i] += 60.0 - phase;
            }
        }
        if (i > 0) {
            arr[i] = std::max(arr[i], arr[i - 1] + 0.05);
        }
    }
    QueueGuard guard;
    std::deque<double> pend;
    std::deque<int> hist;
    std::vector<double> shown;       // 每張開始亮的時間
    std::vector<bool> isReal;
    double t = 0, holdUntil = 0, latSum = 0;
    int i = 0, latN = 0, drops = 0, fewer = 0;
    SimOut out;
    auto pull = [&](double now) {
        while (i < n && arr[i] <= now) {
            if (pend.size() >= 2) { pend.pop_front(); drops++; }
            pend.push_back(arr[i++]);
        }
    };
    const size_t half = std::max(1, static_cast<int>(std::lround(in.srcFps)) / 2);
    for (;;) {
        pull(t);
        if (pend.empty()) {
            if (i >= n) break;
            t = arr[i];
            continue;
        }
        const double arrived = pend.front();
        pend.pop_front();
        int count = in.ratio;
        int waiting = 0;
        for (size_t k = shown.size(); k-- > 0 && shown[k] > t;) waiting++;
        if (in.guard && guard.observe(waiting, t)) {
            count--;
            fewer++;
        }
        for (int c = 0; c < count; ++c) {  // 4 張：第 4 張以前那張開始亮了才有空的緩衝
            const long need = static_cast<long>(shown.size()) + c - 3;
            if (need >= 0 && need < static_cast<long>(shown.size())) {
                t = std::max(t, shown[need]);
            }
        }
        t += 0.3;
        const double ready = t + 1.5;
        for (int c = 0; c < count; ++c) {
            const double d = std::max((std::ceil((ready - 1e-6) / tv - 1e-9) + in.composed) * tv, holdUntil);
            shown.push_back(d);
            isReal.push_back(c == count - 1);
            holdUntil = d + (c < count - 1 ? in.hold : 1) * tv;
        }
        if (arrived > 60000.0) { latSum += shown.back() - arrived; latN++; }
        pull(t);
        const size_t target = std::any_of(hist.begin(), hist.end(), [](int v) { return v == 0; }) ? 2 : 0;
        if (hist.size() == half) hist.pop_front();
        hist.push_back(static_cast<int>(pend.size()));
        while (pend.size() > target) { pend.pop_front(); drops++; }
    }
    double interpMs = 0, totalMs = 0;
    for (size_t k = 0; k + 1 < shown.size(); ++k) {
        if (shown[k] < 60000.0) continue;
        const double d = shown[k + 1] - shown[k];
        totalMs += d;
        if (!isReal[k]) interpMs += d;
    }
    out.latMs = latN ? latSum / latN : 0;
    out.dropPer10s = drops / (in.secs / 10);
    out.fewerPer10s = fewer / (in.secs / 10);
    out.threshold = guard.threshold();
    out.shareInterp = totalMs > 0 ? interpMs / totalMs : 0;
    return out;
}

static void testCaptureFps()
{
    CHECK(captureFpsX100(179.8, 2, 90) == 8989);
    CHECK(captureFpsX100(143.86, 2, 72) == 7192);
    CHECK(captureFpsX100(119.88, 2, 60) == 5993);
    CHECK(captureFpsX100(59.94, 2, 30) == 2996);
    CHECK(captureFpsX100(119.88, 3, 40) == 3995);
    CHECK(captureFpsX100(243.9, 2, 122) == 12193);
    // 螢幕本來就跟得上：不送
    CHECK(captureFpsX100(60.0, 2, 30) == 0);
    CHECK(captureFpsX100(60.02, 2, 30) == 0);
    CHECK(captureFpsX100(119.88, 2, 30) == 0);
    CHECK(captureFpsX100(240.0, 2, 60) == 0);
    // 差超過 1%（張數與螢幕不是倍數關係）、不知道、倍率 1：不送
    CHECK(captureFpsX100(75.0, 2, 40) == 0);
    CHECK(captureFpsX100(59.94, 2, 60) == 0);
    CHECK(captureFpsX100(0.0, 2, 60) == 0);
    CHECK(captureFpsX100(NAN, 2, 60) == 0);
    CHECK(captureFpsX100(59.94, 1, 60) == 0);
    CHECK(captureFpsX100(59.94, 2, 0) == 0);
    // 一定低於螢幕、也在主機的 1% 以內
    for (int hz100 = 5000; hz100 <= 36000; hz100 += 7) {
        for (int ratio = 2; ratio <= 3; ++ratio) {
            const int fps = static_cast<int>(std::lround(hz100 / 100.0 / ratio));
            const int v = captureFpsX100(hz100 / 100.0, ratio, fps);
            if (v == 0) continue;
            CHECK(v * ratio < hz100);
            CHECK((fps * 100 - v) * 100 <= fps * 100);
        }
    }
}

static void testHold()
{
    CHECK(holdRefreshes(60, 30, 2, 2) == 1);
    CHECK(holdRefreshes(120, 60, 2, 2) == 1);
    CHECK(holdRefreshes(144, 72, 2, 4) == 1);
    CHECK(holdRefreshes(165, 60, 2, 4) == 1);
    CHECK(holdRefreshes(180, 60, 2, 4) == 1);
    CHECK(holdRefreshes(240, 60, 2, 2) == 2);
    CHECK(holdRefreshes(244, 60, 2, 2) == 2);
    CHECK(holdRefreshes(239.76, 60, 2, 2) == 2);
    CHECK(holdRefreshes(120, 30, 2, 2) == 2);
    CHECK(holdRefreshes(144, 30, 2, 2) == 2);
    CHECK(holdRefreshes(240, 30, 2, 2) == 2);
    CHECK(holdRefreshes(240, 30, 2, 4) == 4);
    CHECK(holdRefreshes(120, 40, 3, 4) == 1);
    CHECK(holdRefreshes(240, 40, 3, 4) == 2);
    CHECK(holdRefreshes(0, 60, 2, 2) == 1);
    CHECK(holdRefreshes(240, 0, 2, 2) == 1);
    CHECK(holdRefreshes(240, 60, 1, 4) == 1);
    CHECK(holdRefreshes(240, 60, 2, 1) == 1);
    for (int hz = 50; hz <= 500; ++hz) {
        for (int fps = 20; fps <= 240; ++fps) {
            for (int p = 2; p <= 3; ++p) {
                const int k = holdRefreshes(hz, fps, p, 4);
                CHECK(k >= 1 && k <= 4);
                CHECK(k == 1 || k * (p - 1) + 1 <= static_cast<double>(hz) / fps - 0.5 + 1e-9);
            }
        }
    }
}

static int feed(QueueGuard& g, int pending, double& now, int windows)
{
    int fired = 0;
    for (int i = 0; i < windows * QueueGuard::kWindow; ++i, now += 1000.0 / 60) {
        fired += g.observe(pending, now) ? 1 : 0;
    }
    return fired;
}

static void testGuard()
{
    double now = 1000;
    {   // 平常值 0～1：不動作
        QueueGuard g;
        CHECK(feed(g, 1, now, 100) == 0 && g.threshold() == 2);
    }
    {   // 平常值就是 2、怎麼少送都沒有用：最多少送兩次就停
        QueueGuard g;
        CHECK(feed(g, 2, now, 200) <= 2 && g.threshold() == 3);
        g.reset();
        CHECK(g.threshold() == 2 && g.lastMin() == 2);
    }
    {   // 一直是 3：學到 4＝停用
        QueueGuard g;
        CHECK(feed(g, 3, now, 200) <= 5 && g.threshold() == 4);
    }
    {   // 隔好幾秒才墊高一次：每次都處理，門檻不變
        QueueGuard g;
        for (int k = 0; k < 50; ++k) {
            CHECK(feed(g, 1, now, 12) == 0);
            CHECK(feed(g, 2, now, 1) == 1);
        }
        CHECK(g.threshold() == 2);
    }
    {   // 統計不可信：不動作，而且這一段重來
        QueueGuard g;
        CHECK(feed(g, -1, now, 10) == 0);
        CHECK(feed(g, 9, now, 10) == 0);
        for (int i = 0; i < QueueGuard::kWindow - 1; ++i) CHECK(!g.observe(2, now));
        CHECK(!g.observe(-1, now));
        CHECK(!g.observe(2, now));
        g.clearWindow();
        CHECK(feed(g, 2, now, 1) == 1);
    }
    {   // 一段裡只要有一次低於門檻就不算墊高
        QueueGuard g;
        int fired = 0;
        for (int i = 0; i < 3000; ++i, now += 16) fired += g.observe(i % 25 ? 3 : 0, now) ? 1 : 0;
        CHECK(fired == 0);
    }
}

static void testScanout()
{
    const ScanoutMode one[] = { { 179.8, 2560, 1440 }, { 59.94, 1920, 1080 } };
    CHECK(pickScanoutHz(one, 2, 180, 2560, 1440) == 179.8);
    CHECK(pickScanoutHz(one, 2, 60, 1, 1) == 59.94);
    CHECK(pickScanoutHz(one, 2, 59, 1, 1) == 59.94);
    CHECK(pickScanoutHz(one, 2, 144, 2560, 1440) == 0.0);
    CHECK(pickScanoutHz(one, 0, 60, 1920, 1080) == 0.0);
    const ScanoutMode two[] = { { 59.94, 3840, 2160 }, { 60.0, 1920, 1080 }, { 60.0, 1920, 1080 } };
    CHECK(pickScanoutHz(two, 3, 60, 1920, 1080) == 60.0);
    CHECK(pickScanoutHz(two, 3, 60, 3840, 2160) == 59.94);
    CHECK(pickScanoutHz(two, 3, 60, 1280, 720) == 0.0);
    const ScanoutMode same[] = { { 59.94, 1920, 1080 }, { 60.0, 1920, 1080 } };
    CHECK(pickScanoutHz(same, 2, 60, 1920, 1080) == 0.0);
}

static void testSimulation()
{
    printf("%-22s %-5s | %-21s | %-29s | %s\n", "螢幕／主機 ×倍率", "", "現況 ms（丟）", "少補規則 ms（丟／少補／門檻）", "＋精確值");
    struct Row { double hz; int fps; int ratio; } rows[] = {
        { 243.90, 122, 2 }, { 179.80, 90, 2 }, { 143.86, 72, 2 }, { 119.88, 60, 2 }, { 59.94, 30, 2 },
        { 244.02, 122, 2 }, { 180.02, 90, 2 }, { 144.00, 72, 2 }, { 120.01, 60, 2 }, { 60.00, 30, 2 },
        { 179.80, 60, 3 }, { 119.88, 40, 3 } };
    for (const Row& r : rows) {
        const int x100 = captureFpsX100(r.hz, r.ratio, r.fps);
        for (int composed = 0; composed < (r.ratio == 2 ? 2 : 1); ++composed) {
            SimIn a;
            a.hz = r.hz; a.srcFps = r.fps; a.ratio = r.ratio; a.composed = composed;
            SimIn b = a; b.guard = true;
            SimIn c = b; if (x100) c.srcFps = x100 / 100.0;
            SimIn d = c; d.stallEverySec = 20;
            SimIn e = a; e.stallEverySec = 20;
            const SimOut A = simulate(a), B = simulate(b), C = simulate(c), D = simulate(d), E = simulate(e);
            printf("%6.2f／%3d ×%d %-6s | %5.1f (%4.2f) | %5.1f (%4.2f/%4.2f/%d) | %5.1f (%4.2f/%4.2f/%d) | 每 20 秒停 60 ms %5.1f -> %5.1f\n",
                   r.hz, r.fps, r.ratio, composed ? "視窗" : "", A.latMs, A.dropPer10s,
                   B.latMs, B.dropPer10s, B.fewerPer10s, B.threshold,
                   C.latMs, C.dropPer10s, C.fewerPer10s, C.threshold, E.latMs, D.latMs);
            // 不能比現況差（容許 0.3 ms 的雜訊），少補要很少，不可以一直誤觸發
            CHECK(B.latMs <= A.latMs + 0.3);
            CHECK(C.latMs <= A.latMs + 0.3);
            CHECK(D.latMs <= E.latMs + 0.3);
            CHECK(B.dropPer10s <= A.dropPer10s + 0.05);
            CHECK(B.fewerPer10s <= 3.0);
            CHECK(C.fewerPer10s <= 1.0);  // 固定門檻 2 在視窗模式是每 10 秒 4～12 張
            CHECK(C.dropPer10s <= 0.05);
            if (x100) {
                CHECK(A.latMs - C.latMs > (composed ? 0.4 : 1.0) * 1000.0 / r.hz);  // 會一直長的要真的變短
            }
        }
    }
    // P6-2：補幀佔的顯示時間；前面幾張多亮幾格不會讓佇列變長
    printf("%-22s | %s\n", "螢幕／主機 ×倍率", "補幀佔的顯示時間（改前 → 改後）、收到→真幀亮");
    struct HoldRow { double hz; int fps; int ratio; double before, after; } holds[] = {
        { 240, 60, 2, 0.25, 0.50 }, { 244, 60, 2, 0.25, 0.50 }, { 120, 30, 2, 0.25, 0.50 }, { 144, 30, 2, 0.21, 0.42 },
        { 240, 40, 3, 0.33, 0.67 }, { 165, 60, 2, 0.36, 0.36 }, { 120, 60, 2, 0.50, 0.50 } };
    for (const HoldRow& r : holds) {
        for (int composed = 0; composed < (r.ratio == 2 ? 2 : 1); ++composed) {
            SimIn a;
            a.hz = r.hz; a.srcFps = r.fps; a.ratio = r.ratio; a.composed = composed; a.guard = true;
            SimIn b = a; b.hold = holdRefreshes(r.hz, r.fps, r.ratio, 2);
            const SimOut A = simulate(a), B = simulate(b);
            printf("%6.2f／%3d ×%d %-6s | k=%d %.2f -> %.2f，%.1f -> %.1f ms，少補 %.2f\n", r.hz, r.fps, r.ratio,
                   composed ? "視窗" : "", b.hold, A.shareInterp, B.shareInterp, A.latMs, B.latMs, B.fewerPer10s);
            CHECK(std::fabs(A.shareInterp - r.before) < 0.03);
            CHECK(std::fabs(B.shareInterp - r.after) < 0.03);
            CHECK(B.dropPer10s <= 0.05);
            CHECK(B.fewerPer10s <= 0.1);
            const double extra = (b.hold - 1) * (r.ratio - 1) * 1000.0 / r.hz;
            CHECK(B.latMs <= A.latMs + extra + 0.5);
        }
    }
}

int main()
{
    testCaptureFps();
    testHold();
    testGuard();
    testScanout();
    testSimulation();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
