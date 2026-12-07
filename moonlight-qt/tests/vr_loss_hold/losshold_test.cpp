// §VR-LOSS-HOLD-SHOW 離線測試（streaming/vr/vrlosshold.h）。不連 Qt／FFmpeg。
#include "streaming/vr/vrlosshold.h"

#include <cstdio>

static int g_fail = 0;
#define CHECK(c, msg)                       \
    do {                                    \
        if (!(c)) {                         \
            std::printf("FAIL: %s\n", msg); \
            ++g_fail;                       \
        } else {                            \
            std::printf("ok: %s\n", msg);   \
        }                                   \
    } while (0)

// 送一張、馬上解出來（低延遲解碼）：回傳要不要顯示
static bool step(VrLossHold::Gate& g, uint32_t fn, bool idr, bool done, uint64_t& now)
{
    now += 6944;
    g.onSubmit(fn, idr, done, now);
    return g.shouldShow(fn, now);
}

int main()
{
    uint64_t now = 1000000;
    {
        VrLossHold::Gate g(0);
        CHECK(step(g, 1, true, false, now) && step(g, 3, false, false, now), "disabled: gaps never hold");
    }
    {
        VrLossHold::Gate g(8);
        bool all = true;
        for (uint32_t f = 1; f <= 50; ++f) all &= step(g, f, f == 1, false, now);
        CHECK(all && g.stats().holds == 0, "no loss: every frame shown");
        // 丟 51；52～59 是丟張前就開始的波，59 帶完成標記但起點在 52 之前 → 不算
        bool shown = false;
        for (uint32_t f = 52; f <= 58; ++f) shown |= step(g, f, false, false, now);
        shown |= step(g, 58 + 1, false, true, now);  // 59：D=59 < L(51)+8=59? 59>=59 → 算（起點 52 > 51）
        CHECK(g.stats().holds == 1, "gap starts a hold");
        CHECK(shown, "wave that starts right after the lost frame releases at its last frame");
        CHECK(!g.holding(), "hold ended");
    }
    {
        VrLossHold::Gate g(8);
        for (uint32_t f = 1; f <= 10; ++f) step(g, f, f == 1, false, now);
        // 丟 11；13 是丟張前開始的波（起點 6）的最後一張 → 不放行
        CHECK(!step(g, 12, false, false, now), "frame after the gap is held");
        CHECK(!step(g, 13, false, true, now), "an older wave's done frame does not release");
        bool s = false;
        for (uint32_t f = 14; f <= 20; ++f) s |= step(g, f, false, false, now);
        CHECK(!s, "still held while the new wave runs");
        CHECK(step(g, 21, false, true, now), "new wave (start 14 > 11) releases at 21");
        CHECK(g.stats().releasedWave == 1 && g.stats().held == 9, "stats: one wave release, 9 held");
    }
    {
        VrLossHold::Gate g(8);
        for (uint32_t f = 1; f <= 10; ++f) step(g, f, f == 1, false, now);
        CHECK(!step(g, 12, false, false, now), "held after gap");
        CHECK(step(g, 13, true, false, now), "IDR releases immediately");
        CHECK(g.stats().releasedIdr == 1, "stats: idr release");
    }
    {
        VrLossHold::Gate g(8);
        for (uint32_t f = 1; f <= 10; ++f) step(g, f, f == 1, false, now);
        bool s = false;
        uint32_t f = 12;
        for (; f < 12 + 60 && !s; ++f) s = step(g, f, false, false, now);  // 一直沒有恢復點
        CHECK(s && g.stats().timeouts == 1, "no recovery point: gives up after 250 ms");
        CHECK(f - 12 >= 36 && f - 12 <= 39, "timeout after ~36 frames at 144 Hz");
    }
    {
        VrLossHold::Gate g(8);
        for (uint32_t f = 1; f <= 10; ++f) step(g, f, f == 1, false, now);
        step(g, 12, false, false, now);          // 丟 11
        step(g, 18, false, false, now);          // 暫停中又丟 13～17
        step(g, 19, false, false, now);
        CHECK(!step(g, 20, false, true, now), "second loss: done frame 20 < 17+8 does not release");
        bool s = false;
        for (uint32_t f = 21; f <= 24; ++f) s |= step(g, f, false, false, now);
        CHECK(!s && step(g, 25, false, true, now), "wave after the second loss releases");
    }
    std::printf(g_fail ? "%d FAILED\n" : "ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
