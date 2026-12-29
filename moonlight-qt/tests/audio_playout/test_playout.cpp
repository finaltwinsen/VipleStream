#include "playout_buffer.h"

#include <cstdio>
#include <vector>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { fails++; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// 模擬播放：arrivals＝每一格到達的時刻（ms，遞增）。裝置照實際時間消耗佇列；回傳斷了幾次（佇列空了超過 1 格）
struct Sim {
    PlayoutBuffer b;
    double depth = 0;
    uint32_t last = 0;
    int dry = 0;
    uint32_t maxDepth = 0;
    void play(const std::vector<uint32_t>& arrivals, uint32_t lag)
    {
        for (size_t i = 0; i < arrivals.size(); i++) {
            const uint32_t t = arrivals[i];
            const double used = t - last;
            if (last != 0 && used > depth + 5) dry++;
            depth = used >= depth ? 0 : depth - used;
            last = t;
            uint32_t pending = 0;
            for (size_t j = i + 1; j < arrivals.size() && arrivals[j] == t; j++) pending += 5;
            depth += b.onSubmit(t, (uint32_t)depth, pending, lag) + 5;
            if (depth > maxDepth) maxDepth = (uint32_t)depth;
        }
    }
};

// 每 5 ms 一格；stallEvery 毫秒一次停 stallMs，停完一次補到
static std::vector<uint32_t> line(uint32_t from, uint32_t secs, uint32_t stallEvery, uint32_t stallMs)
{
    std::vector<uint32_t> v;
    for (uint32_t t = from; t < from + secs * 1000; t += 5) {
        const uint32_t phase = (t - from) % (stallEvery ? stallEvery : 1);
        v.push_back(stallEvery && t - from >= stallEvery && phase < stallMs ? t - phase + stallMs : t);
    }
    return v;
}

int main()
{
    {   // 區網：小抖動不加延遲
        Sim s; s.b.reset(5);
        s.play(line(1000, 60, 1000, 20), 0);
        CHECK(s.b.targetMs() == 0);
        CHECK(s.b.underruns() == 0);
    }
    {   // 每秒停 80 ms：只斷第一次
        Sim s; s.b.reset(5);
        s.play(line(1000, 60, 1000, 80), 80);
        CHECK(s.b.underruns() == 1);
        CHECK(s.dry == 1);
        CHECK(s.b.targetMs() >= 90 && s.b.targetMs() <= 120);
        CHECK(s.maxDepth <= 220);
    }
    {   // 停得比另一條路的落後短：第一次就留到夠另一條路補
        Sim s; s.b.reset(5);
        s.play(line(1000, 5, 2000, 40), 80);
        CHECK(s.b.targetMs() == 90);
    }
    {   // 主機沒有聲音（停很久）不算斷音，也不會因此加延遲
        PlayoutBuffer b; b.reset(5);
        b.onSubmit(1000, 0, 0, 80);
        CHECK(b.onSubmit(5000, 0, 0, 80) == 0);
        CHECK(b.underruns() == 0);
    }
    {   // 上限
        PlayoutBuffer b; b.reset(5);
        b.onSubmit(1000, 0, 0, 0);
        CHECK(b.onSubmit(1400, 0, 0, 0) == 120);
    }
    {   // 很久沒斷就慢慢還回去
        Sim s; s.b.reset(5);
        s.play(line(1000, 5, 2000, 60), 0);
        const uint32_t t0 = s.b.targetMs();
        s.play(line(7000, 200, 0, 0), 0);
        CHECK(s.b.targetMs() == t0 - 20);
        s.play(line(206995, 900, 0, 0), 0);
        CHECK(s.b.targetMs() == 0);
    }
    {   // SDL_GetTicks 繞回
        PlayoutBuffer b; b.reset(5);
        b.onSubmit(0xFFFFFFF0u, 0, 0, 0);
        CHECK(b.onSubmit(0x30u, 0, 0, 0) != 0);
        CHECK(b.underruns() == 1);
    }
    std::printf(fails ? "%d FAILED\n" : "ALL PASS\n", fails);
    return fails ? 1 : 0;
}
