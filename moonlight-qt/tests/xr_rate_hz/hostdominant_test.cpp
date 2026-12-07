// §VR-RATE-HOST-DOMINANT（2026-12-07）離線測試：host 沒出的格遠多於短重複時 AutoRate 不降半速；
// 只有網路造成的短重複時照舊降。不連 Qt／OpenXR。
#include "streaming/xr/xrrateauto.h"

#include <cstdio>
#include <cstdlib>

static int g_fail = 0;
#define CHECK(c, msg)                                   \
    do {                                                \
        if (!(c)) {                                     \
            std::printf("FAIL: %s\n", msg);             \
            ++g_fail;                                   \
        } else {                                        \
            std::printf("ok: %s\n", msg);               \
        }                                               \
    } while (0)

// 144 Hz 跑 seconds 秒。每 repEvery 格插一格預期外的重複；其中每 hostOf 次裡有 hostOf-1 次是 host 少出一張
// （結束這段重複的新影像帶 hostSlots=1），其餘算網路。hostOf=0＝全部算網路。
// 回傳這段期間 poll() 有沒有要求降成 div=2。
static bool run(int seconds, int repEvery, int hostOf, uint32_t* skipsOut)
{
    xrrate::AutoRate a;
    const double periodUs = 1e6 / 144.0;
    uint64_t now = 1000000;
    a.reset(now);
    bool down = false;
    int reps = 0;
    bool lastWasHost = false;
    const int slots = seconds * 144;
    for (int i = 0; i < slots; ++i) {
        now += static_cast<uint64_t>(periodUs);
        const bool repeat = repEvery > 0 && i % repEvery == repEvery - 1;
        uint32_t host = 0;
        if (repeat) {
            ++reps;
            lastWasHost = hostOf > 0 && reps % hostOf != 0;
        } else if (lastWasHost) {
            host = 1;
            lastWasHost = false;
        }
        a.onSlot(!repeat, now, false, false, host);
        const auto r = a.poll(now);
        if (r.div == 2) {
            down = true;
        }
    }
    if (skipsOut) {
        *skipsOut = a.hostDominantSkips();
    }
    return down;
}

int main()
{
    uint32_t skips = 0;
    // 網路：每 10 格 1 格重複（每 5 秒約 72 格），host 不缺 → 照舊降
    CHECK(run(40, 10, 0, &skips), "network-only repeats still drop to half rate");
    CHECK(skips == 0, "network-only: no host-dominant skip");
    // 12-07 一卡一眼：重複很多（每 3 格 1 格），六次裡五次是 host 少出（host 565：網路 117 的比例）→ 不降
    CHECK(!run(40, 3, 6, &skips), "host-dominated repeats do not drop to half rate");
    CHECK(skips > 0, "host-dominated: counted as host-dominant skip");
    // host 只佔一半（host 與網路 1:1）→ 不到 2 倍，照舊降
    CHECK(run(40, 5, 2, &skips), "host gaps not dominant: network drop still happens");
    std::printf(g_fail ? "%d FAILED\n" : "ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
