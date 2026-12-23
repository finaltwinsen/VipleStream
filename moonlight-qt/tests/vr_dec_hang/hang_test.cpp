// VipleStream §VR-DEC-HANG（2026-12-23）：頭盔解碼器長時間沒有進展就重建的純邏輯單元測試
// （不連 Qt、SDL、common-c）。建置與執行見 build.sh。模型：144 Hz，正常 4 ms 解一張
#include "streaming/vr/vrdechang.h"

#include <cstdio>

static int g_Fail = 0;
#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);     \
        }                                                                  \
    } while (0)

using V = VrDecHang::Verdict;
constexpr uint64_t kPeriod = 6944;

static uint64_t normal(VrDecHang& h, uint64_t t, int n)
{
    for (int i = 0; i < n; i++) {
        h.onSubmit(t, t + 3000);
        CHECK(!h.onOutput(t + 4000).report);
        CHECK(h.poll(t + 5000, 0, 0).verdict == V::Ok);
        t += kPeriod;
    }
    return t;
}

int main()
{
    {
        // 205 ms 的短卡（卡在送封包裡，那一張被吞掉，下一張馬上出來）：不重建，回報一筆
        VrDecHang h;
        h.configure(true);
        uint64_t t = normal(h, 1000000, 500);
        for (uint64_t in = 0; in <= 205000; in += 5000) {
            CHECK(h.poll(t + in, in, 0).verdict == V::Ok);
        }
        h.onSubmit(t, t + 205000);
        h.onSubmit(t + 205100, t + 208000);
        const auto r = h.onOutput(t + 209000);
        CHECK(r.report && r.stallUs == 209000 && r.longestCallUs == 205000 && r.sent == 2);
        normal(h, t + 210000, 100);
    }
    {
        // 卡在驅動裡不回來：800 ms 重建；離上一次重建不到 10 秒就先等
        VrDecHang h;
        h.configure(true);
        const uint64_t t = normal(h, 1000000, 10);
        CHECK(h.poll(t + 799000, 799000, 0).verdict == V::Ok);
        const auto p = h.poll(t + 800000, 800000, 0);
        CHECK(p.verdict == V::Rebuild && p.inCall && p.stallUs == 800000);
        CHECK(h.poll(t + 800000, 800000, t - 1000000).verdict == V::Cooldown);
        CHECK(h.poll(t + 800000, 800000, t + 800000 - VrDecHang::kRetryGapUs).verdict == V::Rebuild);
    }
    {
        // 吃得下、吐不出：張數與時間都要到
        VrDecHang h;
        h.configure(true);
        const uint64_t t0 = normal(h, 1000000, 10);
        uint64_t t = t0;
        for (int i = 0; i < 200; i++) {
            h.onSubmit(t, t + 100);
            const auto p = h.poll(t + 200, 0, 0);
            CHECK((p.verdict == V::Rebuild) == (t + 200 - t0 >= VrDecHang::kHangUs));
            t += kPeriod;
        }
    }
    {
        // 主機停送：解碼器手上留著被吞的一張、很久沒有新的。不算卡住，也不回報
        VrDecHang h;
        h.configure(true);
        const uint64_t t = normal(h, 1000000, 10);
        h.onSubmit(t, t + 3000);
        CHECK(h.poll(t + 5000000, 0, 0).verdict == V::Ok);
        h.onSubmit(t + 5000000, t + 5003000);
        CHECK(!h.onOutput(t + 5004000).report);
    }
    {
        // 還沒出過第一張：3 秒才算；第一張輸出不回報成短卡
        VrDecHang h;
        h.configure(true);
        h.onSubmit(1000000, 1500000);
        for (int i = 1; i < 30; i++) {
            h.onSubmit(1500000 + i * kPeriod, 1500100 + i * kPeriod);
        }
        CHECK(h.poll(3900000, 0, 0).verdict == V::Ok);
        CHECK(h.poll(4100000, 0, 0).verdict == V::Rebuild);
        CHECK(!h.onOutput(4100000).report);
    }
    {
        // 沒開（平面串流、不是 v4l2m2m）：什麼都不做
        VrDecHang h;
        h.configure(false);
        h.onSubmit(1, 2);
        CHECK(h.poll(9000000, 9000000, 0).verdict == V::Ok);
        CHECK(!h.onOutput(9000000).report);
    }
    {
        VrDecHangStats::beginSession();
        CHECK(VrDecHangStats::noteSelfRecovered(205000) == 1);
        CHECK(VrDecHangStats::noteRebuild(77, 900000) == 1);
        CHECK(VrDecHangStats::noteSelfRecovered(120000) == 2);
        CHECK(VrDecHangStats::longestMs() == 900);
        CHECK(VrDecHangStats::takeRebuildAsked() == 77 && VrDecHangStats::takeRebuildAsked() == 0);
    }
    std::printf(g_Fail ? "vr_dec_hang: %d check(s) failed\n" : "vr_dec_hang: all passed\n", g_Fail);
    return g_Fail ? 1 : 0;
}
