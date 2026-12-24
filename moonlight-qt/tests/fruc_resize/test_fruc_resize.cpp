// §REVIEW-1224 P6-8：補幀貼圖跟著視窗放大（streaming/frucresize.h）的單元測試。
// 不依賴 Qt／SDL／D3D，以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
#include "frucresize.h"

#include <cstdio>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

using namespace FrucResize;

static void testWanted()
{
    CHECK(wanted({3840, 2160}, {1280, 720}, false) == (Size{1280, 720}));
    CHECK(wanted({1920, 1080}, {3840, 2160}, false) == (Size{1920, 1080}));
    CHECK(wanted({3840, 2160}, {3840, 2160}, false) == (Size{3840, 2160}));
    CHECK(wanted({3840, 2160}, {3840, 2160}, true) == (Size{1920, 1080}));
    CHECK(wanted({1920, 1200}, {3840, 2160}, true) == (Size{1920, 1080}));
    CHECK(wanted({1920, 1080}, {1000, 1080}, true) == (Size{1000, 1080}));
    CHECK(wanted({0, 0}, {1600, 900}, false) == (Size{1600, 900}));
}

// 跑一段：每 stepMs 一張，回傳重建了幾次；tex 跟著改
template <typename WindowAt>
static int run(Grower& g, Size& tex, Size stream, bool igpu, double fromMs, double toMs, double stepMs, WindowAt windowAt,
               double* lastMs = nullptr)
{
    int n = 0;
    for (double t = fromMs; t < toMs; t += stepMs) {
        Size next;
        if (g.observe(tex, wanted(stream, windowAt(t), igpu), t, next)) {
            CHECK(next.w >= tex.w && next.h >= tex.h && next != tex);
            tex = next;
            n++;
            if (lastMs) *lastMs = t;
        }
    }
    return n;
}

static void testGrow()
{
    const Size stream = {3840, 2160};
    {
        // 開場 1280×720，1 秒時最大化：只重建一次，在 250～270 ms 之後
        Grower g;
        Size tex = {1280, 720};
        double at = 0;
        const int n = run(g, tex, stream, false, 0, 5000, 16.7,
                          [](double t) { return t < 1000 ? Size{1280, 720} : Size{2560, 1440}; }, &at);
        CHECK(n == 1 && tex == (Size{2560, 1440}));
        CHECK(at >= 1250 && at < 1300);
    }
    {
        // 拖邊框 2 秒，每張都不同：放開之後才重建一次
        Grower g;
        Size tex = {1280, 720};
        double at = 0;
        const int n = run(g, tex, stream, false, 0, 5000, 16.7, [](double t) {
            const int k = t < 2000 ? static_cast<int>(t / 4) : 500;
            return Size{1280 + k, 720 + k / 2};
        }, &at);
        CHECK(n == 1 && tex == (Size{1780, 970}));
        CHECK(at >= 2250);
    }
    {
        // 縮小、再放大回原本的尺寸：都不重建
        Grower g;
        Size tex = {1920, 1080};
        CHECK(run(g, tex, stream, false, 0, 5000, 16.7,
                  [](double t) { return t < 2000 ? Size{800, 450} : Size{1920, 1080}; }) == 0);
        CHECK(tex == (Size{1920, 1080}));
    }
    {
        // 只有一軸變大：另一軸留著原本的
        Grower g;
        Size tex = {1280, 1000};
        CHECK(run(g, tex, stream, false, 0, 1000, 16.7, [](double) { return Size{1600, 900}; }) == 1);
        CHECK(tex == (Size{1600, 1000}));
    }
    {
        // 內顯：到 1080p 為止，之後視窗再大也不重建
        Grower g;
        Size tex = {1280, 720};
        CHECK(run(g, tex, stream, true, 0, 5000, 16.7,
                  [](double t) { return t < 2000 ? Size{2560, 1440} : Size{3840, 2160}; }) == 1);
        CHECK(tex == (Size{1920, 1080}));
    }
    {
        // 串流比視窗小：貼圖已經是串流的大小，放大視窗不重建
        Grower g;
        Size tex = {1280, 720};
        CHECK(run(g, tex, {1280, 720}, false, 0, 5000, 16.7, [](double) { return Size{3840, 2160}; }) == 0);
    }
    {
        // 畫面停了 10 秒（沒有新畫面）再來：第一張只開始計時，不拿停住的時間當成穩定
        Grower g;
        Size tex = {1280, 720};
        Size next;
        CHECK(!g.observe(tex, {1280, 720}, 0, next));
        CHECK(!g.observe(tex, {1920, 1080}, 10000, next));
        CHECK(!g.observe(tex, {1920, 1080}, 10200, next));
        CHECK(g.observe(tex, {1920, 1080}, 10250, next) && next == (Size{1920, 1080}));
    }
    {
        // 時鐘往回走：重新計時
        Grower g;
        Size tex = {1280, 720};
        Size next;
        CHECK(!g.observe(tex, {1920, 1080}, 5000, next));
        CHECK(!g.observe(tex, {1920, 1080}, 100, next));
        CHECK(!g.observe(tex, {1920, 1080}, 200, next));
        CHECK(g.observe(tex, {1920, 1080}, 400, next));
    }
}

static void testFailed()
{
    // 4K 建不起來：同樣大的不再試，小一點的還可以
    Grower g;
    Size tex = {1280, 720};
    Size next;
    CHECK(!g.observe(tex, {3840, 2160}, 0, next));
    CHECK(g.observe(tex, {3840, 2160}, 300, next));
    g.failed(next);
    for (int t = 316; t < 5000; t += 16) {
        CHECK(!g.observe(tex, {3840, 2160}, t, next));
    }
    CHECK(!g.observe(tex, {2560, 1440}, 5000, next));
    CHECK(g.observe(tex, {2560, 1440}, 5300, next) && next == (Size{2560, 1440}));
}

int main()
{
    testWanted();
    testGrow();
    testFailed();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
