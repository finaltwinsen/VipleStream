// §WIN-RESCUE／§FRUC-GPU-SLOW：streaming/video/winrescue.h 單元測試。
#include "streaming/video/winrescue.h"

#include <cstdio>

using namespace WinRescue;

static int g_Failed = 0;
#define CHECK(e) do { if (!(e)) { g_Failed++; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #e); } } while (0)

// 跑 secs 秒：每張畫 renderUs，兩張開頭至少隔 periodUs。回傳第幾秒要求換卡，沒有就 -1
static int run(uint64_t renderUs, uint64_t periodUs, uint64_t sourceUs, int secs)
{
    SlowRender s;
    uint64_t t = 5000000;
    const uint64_t begin = t;
    while (t < begin + (uint64_t)secs * 1000000) {
        const uint64_t end = t + renderUs;
        if (s.onFrame(t, end, sourceUs)) {
            return (int)((end - begin) / 1000000);
        }
        t = end > t + periodUs ? end : t + periodUs;
    }
    return -1;
}

int main()
{
    CHECK(decide(0, 0, false) == Action::None);
    CHECK(decide(kStuckUs - 1, kStuckUs - 1, false) == Action::None);
    CHECK(decide(kStuckUs, 0, false) == Action::DecoderStuck);
    CHECK(decide(0, kStuckUs, false) == Action::RendererStuck);
    CHECK(decide(kStuckUs * 2, kStuckUs, false) == Action::RendererStuck);
    CHECK(decide(kStuckUs * 2, kStuckUs * 2, true) == Action::None);

    const uint64_t s60 = 16667;
    const int oncePerSecond = run(1000000, 0, s60, 40);
    CHECK(oncePerSecond > 0 && oncePerSecond <= 12);      // 一秒一張：十幾秒內換
    CHECK(run(120000, 0, s60, 40) > 0);
    CHECK(run(5000, s60, s60, 60) == -1);                 // 正常
    CHECK(run(16000, s60, s60, 60) == -1);                // 等垂直同步
    CHECK(run(33000, 0, s60, 60) == -1);                  // 只有一半張數：不夠慢，不換
    CHECK(run(3000, 1000000, s60, 60) == -1);             // 主機一秒才送一張
    CHECK(run(100000, 0, 100000, 60) == -1);              // 內容本來就 10 張

    // 開場編 pipeline 卡三秒，之後正常
    SlowRender s;
    uint64_t t = 1000000;
    CHECK(!s.onFrame(t, t + 3000000, s60));
    t += 3000000;
    bool fired = false;
    for (int i = 0; i < 1800; i++, t += s60) {
        fired |= s.onFrame(t, t + 4000, s60);
    }
    CHECK(!fired);

    std::printf("win_rescue: %s\n", g_Failed ? "FAILED" : "PASS");
    return g_Failed ? 1 : 0;
}
