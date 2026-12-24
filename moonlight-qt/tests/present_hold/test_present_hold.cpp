// §PRESENT-HOLD：Vulkan 補幀真幀／補幀螢幕停留時間統計（present_hold.h）的單元測試。
// 不依賴 Qt／SDL／Vulkan，以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
#include "present_hold.h"

#include <cmath>
#include <cstdio>
#include <string>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static bool near(double a, double b, double eps = 0.005)
{
    return std::fabs(a - b) <= eps;
}

using namespace presenthold;

static void testAttributionAndRatio()
{
    Tracker t;

    // 第一個完成沒有前一張可比，不產生樣本。
    t.notePresented(1000000ull, Kind::Interp);
    CHECK(t.takeWindow().empty());

    // 補幀停 8.000ms、真幀停 8.600ms、補幀停 7.900ms、真幀停 9.000ms。
    t.notePresented(1008000ull, Kind::Real);    // interp 8.000
    t.notePresented(1016600ull, Kind::Interp);  // real 8.600
    t.notePresented(1024500ull, Kind::Real);    // interp 7.900
    t.notePresented(1033500ull, Kind::Real);    // real 9.000
    const Summary s = t.takeWindow();
    CHECK(s.realCount == 2);
    CHECK(s.interpCount == 2);
    CHECK(near(s.realP50Ms, 9.000));
    CHECK(near(s.realP95Ms, 9.000));
    CHECK(near(s.interpP50Ms, 8.000));
    CHECK(near(s.interpP95Ms, 8.000));
    CHECK(s.hasRatio);
    CHECK(near(s.ratioP50, 9.0 / 8.0));
    CHECK(near(s.ratioP95, 9.0 / 8.0));
    CHECK(s.unmeasuredTotal() == 0);

    const std::string line = formatLine(s);
    CHECK(line.find("[VIPLE-PRESENT-HOLD] 10s: real n=2 p50=9.00 p95=9.00 ms") != std::string::npos);
    CHECK(line.find("| interp n=2 p50=8.00 p95=8.00 ms") != std::string::npos);
    CHECK(line.find("ratio real/interp p50=1.12 p95=1.12") != std::string::npos);
    CHECK(line.find("unmeasured real=0 interp=0 total=0") != std::string::npos);
}

static void testPercentiles()
{
    Tracker t;
    uint64_t now = 0;
    t.notePresented(now, Kind::Real);
    // 連續 100 個真幀停留樣本，長度 1..100 ms；每次前一個真幀的停留由下一個完成決定。
    for (int i = 1; i <= 100; ++i) {
        now += static_cast<uint64_t>(i) * 1000ull;
        t.notePresented(now, Kind::Real);
    }
    const Summary s = t.takeWindow();
    CHECK(s.realCount == 100);
    CHECK(s.interpCount == 0);
    // 最近鄰取整：索引 (100-1)*0.50+0.5=50 → 第 51 個值 51ms；p95 索引 94.55→94 → 95ms。
    CHECK(near(s.realP50Ms, 51.0));
    CHECK(near(s.realP95Ms, 95.0));
    CHECK(!s.hasRatio);
    const std::string line = formatLine(s);
    CHECK(line.find("interp n=0 p50=n/a p95=n/a") != std::string::npos);
    CHECK(line.find("ratio real/interp p50=n/a p95=n/a") != std::string::npos);
}

static void testGapAndClockReset()
{
    Tracker t;
    t.notePresented(0ull, Kind::Real);
    // 5 秒空檔：上一張真幀停留算不出來，記成沒量到；這筆新的補幀仍成為下一筆的起點。
    t.notePresented(5000000ull, Kind::Interp);
    t.notePresented(5008000ull, Kind::Real);  // interp 8.000ms
    Summary s = t.takeWindow();
    CHECK(s.realCount == 0);
    CHECK(s.interpCount == 1);
    CHECK(near(s.interpP50Ms, 8.000));
    CHECK(s.unmeasuredReal == 1);
    CHECK(s.unmeasuredInterp == 0);
    CHECK(s.unmeasuredTotal() == 1);

    // 時刻相同算不出上一張停留；時刻倒帶也一樣，之後以新時刻重新開始。
    t.notePresented(6000000ull, Kind::Interp);
    t.takeWindow();  // 丟掉上一段與這筆播種，只留上一筆完成時刻
    t.notePresented(6000000ull, Kind::Real);  // 上一張 interp 沒量到
    t.notePresented(6007000ull, Kind::Interp);  // real 7.000ms
    s = t.takeWindow();
    CHECK(s.realCount == 1);
    CHECK(s.interpCount == 0);
    CHECK(near(s.realP50Ms, 7.000));
    CHECK(s.unmeasuredInterp == 1);
}

static void testWindowCarryAndReset()
{
    Tracker t;
    t.notePresented(1000000ull, Kind::Real);
    t.noteUnmeasured(Kind::Interp, 2);
    Summary first = t.takeWindow();
    CHECK(first.realCount == 0);
    CHECK(first.interpCount == 0);
    CHECK(first.unmeasuredReal == 0);
    CHECK(first.unmeasuredInterp == 2);
    CHECK(first.unmeasuredTotal() == 2);

    // 跨視窗仍保留上一筆完成時刻，第一個停留樣本算得出來；沒量到的張數則只算該視窗。
    t.notePresented(1008000ull, Kind::Interp);
    Summary second = t.takeWindow();
    CHECK(second.realCount == 1);
    CHECK(second.interpCount == 0);
    CHECK(near(second.realP50Ms, 8.000));
    CHECK(second.unmeasuredTotal() == 0);

    // 另一個視窗只記沒量到；reset 後連上一筆時刻也清掉，下一個完成不產生樣本。
    t.noteUnmeasured(Kind::Real, 3);
    t.noteUnmeasured(Kind::Interp, 1);
    Summary third = t.takeWindow();
    CHECK(third.realCount == 0);
    CHECK(third.interpCount == 0);
    CHECK(third.unmeasuredReal == 3);
    CHECK(third.unmeasuredInterp == 1);
    CHECK(third.unmeasuredTotal() == 4);
    CHECK(third.empty() == false);

    t.notePresented(2000000ull, Kind::Real);
    t.reset();
    t.notePresented(2008000ull, Kind::Interp);
    Summary afterReset = t.takeWindow();
    CHECK(afterReset.empty());
    CHECK(afterReset.unmeasuredTotal() == 0);

    const std::string line = formatLine(Summary());
    CHECK(line ==
          "[VIPLE-PRESENT-HOLD] 10s: real n=0 p50=n/a p95=n/a | "
          "interp n=0 p50=n/a p95=n/a | ratio real/interp p50=n/a p95=n/a | "
          "unmeasured real=0 interp=0 total=0");
}

int main()
{
    testAttributionAndRatio();
    testPercentiles();
    testGapAndClockReset();
    testWindowCarryAndReset();

    if (g_failures != 0) {
        printf("FAILED %d of %d checks\n", g_failures, g_checks);
        return 1;
    }
    printf("PASS %d checks\n", g_checks);
    return 0;
}
