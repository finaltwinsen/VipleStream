// §LOWRECV-HOST：低收的原因（lowrecvcause.h）
#include "streaming/video/lowrecvcause.h"

#include <cstdio>
#include <cstring>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

using namespace LowRecv;

// 60 秒的視窗：照 ffmpeg.cpp 的寫法一秒一秒推進去
struct Window {
    HostSays ring[60] = {};
    uint64_t bits = 0;
    int idx = 0;
    void push(bool low, HostSays h)
    {
        ring[idx] = h;
        idx = (idx + 1) % 60;
        bits = ((bits << 1) | (low ? 1u : 0u)) & ((1ULL << 60) - 1);
    }
    void push(int n, bool low, HostSays h)
    {
        for (int i = 0; i < n; i++) {
            push(low, h);
        }
    }
    Tally tally() const { return LowRecv::tally(bits, ring, idx); }
};

int main()
{
    // 判定對應；沒收到、不認得、太舊都不採用
    CHECK(fromVerdict(-1, 0) == HostSays::None);
    CHECK(fromVerdict(0, 0) == HostSays::None);
    CHECK(fromVerdict(1, 0) == HostSays::Healthy);
    CHECK(fromVerdict(2, 0) == HostSays::ContentSlow);
    CHECK(fromVerdict(3, 30000) == HostSays::ContentSlow);
    CHECK(fromVerdict(3, 30001) == HostSays::None);
    CHECK(fromVerdict(4, 9999) == HostSays::HostSlow);
    CHECK(fromVerdict(5, 0) == HostSays::HostSlow);
    CHECK(fromVerdict(5, 60000) == HostSays::None);
    CHECK(fromVerdict(6, 0) == HostSays::None);

    // 舊主機：整場沒有判定，行為不變
    {
        Window w;
        w.push(60, true, HostSays::None);
        CHECK(w.tally().low == 60);
        CHECK(classify(1000, 0, w.tally()) == Cause::ServerLimited);
        CHECK(classify(1000, 4, w.tally()) == Cause::ServerLimited);
        CHECK(classify(995, 5, w.tally()) == Cause::Network);  // 剛好 0.5%
        CHECK(classify(0, 0, w.tally()) == Cause::Network);    // 原本的 serverLimited 要求 wndFrames > 0
    }
    // 事件驅動的 Linux 主機：內容更新慢（最前面 10 秒還沒有判定）
    {
        Window w;
        w.push(10, true, HostSays::None);
        w.push(50, true, HostSays::ContentSlow);
        CHECK(w.tally().contentSlow == 50);
        CHECK(classify(600, 0, w.tally()) == Cause::ContentSlow);
        CHECK(classify(600, 60, w.tally()) == Cause::Network);  // 真的有丟包就還是網路
    }
    // 主機真的慢，最後才變成內容慢：不可蓋掉主機的問題
    {
        Window w;
        w.push(50, true, HostSays::HostSlow);
        w.push(10, true, HostSays::ContentSlow);
        CHECK(classify(600, 0, w.tally()) == Cause::ServerLimited);
    }
    // 一半一半：不下「內容慢」的結論
    {
        Window w;
        w.push(30, true, HostSays::HostSlow);
        w.push(30, true, HostSays::ContentSlow);
        CHECK(classify(600, 0, w.tally()) == Cause::ServerLimited);
    }
    // 主機說一切正常卻低收：照舊
    {
        Window w;
        w.push(60, true, HostSays::Healthy);
        CHECK(w.tally().healthy == 60);
        CHECK(classify(600, 0, w.tally()) == Cause::ServerLimited);
    }
    // 只看低收的那些秒；環繞過一圈以上索引也要對
    {
        Window w;
        w.push(37, true, HostSays::HostSlow);
        w.push(18, false, HostSays::HostSlow);
        w.push(42, true, HostSays::ContentSlow);
        const Tally t = w.tally();
        CHECK(t.low == 42 && t.contentSlow == 42 && t.hostSlow == 0);
        CHECK(classify(600, 0, t) == Cause::ContentSlow);
        w.push(true, HostSays::HostSlow);
        CHECK(w.tally().hostSlow == 1 && w.tally().contentSlow == 42);
    }
    CHECK(std::strcmp(causeName(Cause::ContentSlow), "CONTENT_SLOW") == 0);

    std::printf("low_recv_cause: %d failures\n", g_failures);
    return g_failures;
}
