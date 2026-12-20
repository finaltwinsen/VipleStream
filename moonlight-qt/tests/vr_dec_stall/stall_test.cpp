// VipleStream 2.0 §VR-DEC-STALL（2026-12-07）：解碼器卡住之後丟掉堆積、直接等關鍵幀的純邏輯單元測試
// （不連 Qt、不連 OpenXR、不連 common-c）。建置與執行見 build.sh。
//
// 模型：144 Hz，每 6944 µs 到一張；解碼器正常 4 ms 一張（送進去就開始、4 ms 後輸出）。卡住的情境照 2026-12-07
// 配戴的 log：某一張送進去後 199 ms 才有輸出，這段時間到的幀都堆在 common-c 佇列（不在解碼器裡）。
#include "streaming/vr/vrdecstall.h"

#include <cstdio>

static int g_Fail = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

namespace {

constexpr uint64_t kPeriod144 = 6944;
constexpr uint64_t kDecodeUs = 4000;
constexpr int kW = 4320;
constexpr int kH = 2160;

// 跑 n 張正常幀（送進空的解碼器、4 ms 後輸出、後面沒有堆積），回傳觸發次數。t 是下一張到的時刻
int runNormal(VrDecStall& s, uint64_t& t, int n, int w = kW, int h = kH)
{
    int flushes = 0;
    for (int i = 0; i < n; i++) {
        s.onSubmit(t, true);
        if (s.onOutput(t + kDecodeUs, 0, false, w, h).flush) {
            flushes++;
        }
        t += kPeriod144;
    }
    return flushes;
}

void testThreshold()
{
    VrDecStall s;
    s.configure(true, 144);
    CHECK(s.thresholdUs() == 30000, "144 Hz threshold=%llu", (unsigned long long)s.thresholdUs());
    s.configure(true, 72);
    CHECK(s.thresholdUs() == 4 * (1000000 / 72), "72 Hz threshold=%llu", (unsigned long long)s.thresholdUs());
    s.configure(true, 0);
    CHECK(s.thresholdUs() == 4 * (1000000 / 60), "fps unknown threshold=%llu", (unsigned long long)s.thresholdUs());
}

// 配戴 log 的情境：暖機之後卡 199 ms、後面堆 28 張 → 觸發；之後冷卻期內再卡一次不觸發
void testStallTriggers()
{
    VrDecStall s;
    s.configure(true, 144);
    uint64_t t = 1000000;
    CHECK(runNormal(s, t, 600) == 0, "normal frames must not trigger");  // 約 4.2 秒，過了暖機期

    s.onSubmit(t, true);  // 卡住的那一張送進空的解碼器
    const VrDecStall::Decision d = s.onOutput(t + 199000, 28, false, kW, kH);
    CHECK(d.flush, "199 ms stall with 28 queued must trigger (stall=%llu)", (unsigned long long)d.stallUs);
    CHECK(d.stallUs == 199000, "stallUs=%llu", (unsigned long long)d.stallUs);
    CHECK(s.triggers() == 1, "triggers=%u", s.triggers());
    t += 199000 + kPeriod144;

    // 冷卻期內（2 秒）再卡一次：不觸發
    CHECK(runNormal(s, t, 10) == 0, "normal after trigger");
    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 100000, 14, false, kW, kH).flush, "within cooldown must not trigger");
    t += 100000 + kPeriod144;

    // 冷卻期過了：再卡一次會觸發
    CHECK(runNormal(s, t, 300) == 0, "normal after second stall");
    s.onSubmit(t, true);
    CHECK(s.onOutput(t + 60000, 8, false, kW, kH).flush, "after cooldown must trigger again");
    CHECK(s.triggers() == 2, "triggers=%u", s.triggers());
}

// 門檻邊界與堆積下限
void testBoundaries()
{
    VrDecStall s;
    s.configure(true, 144);
    uint64_t t = 1000000;
    runNormal(s, t, 600);

    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 29999, 5, false, kW, kH).flush, "just under the threshold");
    t += 29999 + kPeriod144;
    runNormal(s, t, 5);

    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 199000, 1, false, kW, kH).flush, "one queued frame is not a backlog");
    t += 199000 + kPeriod144;
    runNormal(s, t, 5);

    s.onSubmit(t, true);
    CHECK(s.onOutput(t + 30000, 2, false, kW, kH).flush, "at the threshold with 2 queued");
}

// 開場暖機：第一張輸出之後 3 秒內卡住不觸發
void testWarmup()
{
    VrDecStall s;
    s.configure(true, 144);
    uint64_t t = 1000000;
    runNormal(s, t, 100);  // 約 0.7 秒
    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 199000, 28, false, kW, kH).flush, "stall during warmup must not trigger");

    // 第一張輸出本身就慢（開場 IDR 之前的等待）也不觸發
    VrDecStall s2;
    s2.configure(true, 144);
    s2.onSubmit(1000, true);
    CHECK(!s2.onOutput(500000, 50, false, kW, kH).flush, "first output must not trigger");
}

// 解析度變了：重新暖機（新尺寸的第一張卡住、之後 3 秒內卡住都不觸發）
void testResolutionChange()
{
    VrDecStall s;
    s.configure(true, 144);
    uint64_t t = 1000000;
    runNormal(s, t, 600);

    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 150000, 20, false, 3840, 1920).flush, "first frame at the new size must not trigger");
    t += 150000 + kPeriod144;
    CHECK(runNormal(s, t, 100, 3840, 1920) == 0, "normal at the new size");
    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 100000, 14, false, 3840, 1920).flush, "within warmup after the change");
    t += 100000 + kPeriod144;
    runNormal(s, t, 450, 3840, 1920);
    s.onSubmit(t, true);
    CHECK(s.onOutput(t + 100000, 14, false, 3840, 1920).flush, "after warmup at the new size");
}

// 關鍵幀解得慢不觸發
void testKeyframeExempt()
{
    VrDecStall s;
    s.configure(true, 144);
    uint64_t t = 1000000;
    runNormal(s, t, 600);
    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 60000, 8, true, kW, kH).flush, "slow keyframe must not trigger");
}

// 停用（HEVC、非 v4l2m2m、平面串流）：什麼都不觸發
void testDisabled()
{
    VrDecStall s;
    s.configure(false, 144);
    uint64_t t = 1000000;
    runNormal(s, t, 600);
    s.onSubmit(t, true);
    CHECK(!s.onOutput(t + 199000, 28, false, kW, kH).flush, "disabled must not trigger");
    CHECK(s.triggers() == 0, "triggers=%u", s.triggers());
}

// 網路空檔：解碼器是空的（沒有幀在裡面），之後一次到很多張。從送進去算起解碼正常，不算卡住
void testNetworkGapNotAStall()
{
    VrDecStall s;
    s.configure(true, 144);
    uint64_t t = 1000000;
    runNormal(s, t, 600);
    t += 130000;  // 130 ms 沒有任何幀
    // 一口氣到 18 張：每張送進空的解碼器、4 ms 後輸出，後面堆著其餘的
    for (int i = 0; i < 18; i++) {
        s.onSubmit(t, true);
        CHECK(!s.onOutput(t + kDecodeUs, 17 - i, false, kW, kH).flush, "burst after a network gap (i=%d)", i);
        t += kDecodeUs + 50;
    }
}

// 解碼器手上一直有幀（管線深度 2）：卡住時間從上一張輸出算，不從更早的送出算
void testPipelinedDecoder()
{
    VrDecStall s;
    s.configure(true, 144);
    uint64_t t = 1000000;
    // 先送一張進空的解碼器，之後每張都在解碼器還有一張時送進去（decoderWasEmpty=false），輸出間隔＝幀週期
    s.onSubmit(t, true);
    for (int i = 0; i < 700; i++) {
        s.onSubmit(t + kPeriod144, false);
        CHECK(!s.onOutput(t + kPeriod144 + kDecodeUs, 0, false, kW, kH).flush, "pipelined normal (i=%d)", i);
        t += kPeriod144;
    }
    // 卡住：上一張輸出之後 120 ms 才有下一張，後面堆 16 張
    const uint64_t lastOut = t + kDecodeUs;
    const VrDecStall::Decision d = s.onOutput(lastOut + 120000, 16, false, kW, kH);
    CHECK(d.flush, "pipelined stall must trigger");
    CHECK(d.stallUs == 120000, "stallUs=%llu (from the previous output)", (unsigned long long)d.stallUs);
}

// 整場的統計：解碼器重建不歸零、新的一場才歸零；「多久前」用呼叫端的時鐘
void testSessionStats()
{
    VrDecStallStats::beginSession();
    VrDecStallStats::Snapshot s = VrDecStallStats::read(123456);
    CHECK(!s.monitored && s.count == 0 && s.sinceLastUs == 0, "a new session starts empty");

    VrDecStallStats::setMonitored(true);
    s = VrDecStallStats::read(123456);
    CHECK(s.monitored && s.count == 0 && s.sinceLastUs == 0, "monitored, no stall yet");

    CHECK(VrDecStallStats::note(10000000, 204000) == 1, "first stall");
    s = VrDecStallStats::read(13000000);
    CHECK(s.count == 1 && s.lastMs == 204 && s.longestMs == 204 && s.sinceLastUs == 3000000, "count=%u last=%u since=%llu",
          s.count, s.lastMs, (unsigned long long)s.sinceLastUs);

    VrDecStallStats::setMonitored(true);  // 解碼器中途重建：執行緒重新開始，次數留著
    CHECK(VrDecStallStats::note(20000000, 60000) == 2, "second stall after a decoder rebuild");
    s = VrDecStallStats::read(20000000);
    CHECK(s.count == 2 && s.lastMs == 60 && s.longestMs == 204 && s.sinceLastUs == 0, "last and longest are separate");
    CHECK(VrDecStallStats::read(19999999).sinceLastUs == 0, "a reader slightly behind must not wrap around");

    VrDecStallStats::beginSession();
    s = VrDecStallStats::read(30000000);
    CHECK(!s.monitored && s.count == 0 && s.longestMs == 0, "the next session starts over");
}

// §VR-DUAL-AV1：雙眼卡住偵測涵蓋左右眼，兩眼同時卡住共用冷卻只觸發一次
void testDualStall()
{
    VrDualDecStall dual;
    dual.configure(true, 144);
    uint64_t t = 1000000;
    for (int i = 0; i < 600; i++) {
        dual.onSubmit(0, t, true);
        dual.onSubmit(1, t, true);
        CHECK(!dual.onOutput(0, t + kDecodeUs, 0, false, kW / 2, kH).flush, "dual L normal");
        CHECK(!dual.onOutput(1, t + kDecodeUs, 0, false, kW / 2, kH).flush, "dual R normal");
        t += kPeriod144;
    }

    // 只有右眼卡住也要觸發
    dual.onSubmit(0, t, true);
    dual.onSubmit(1, t, true);
    CHECK(!dual.onOutput(0, t + kDecodeUs, 0, false, kW / 2, kH).flush, "dual L ok while R stalls");
    const VrDualDecStall::Decision dr = dual.onOutput(1, t + 120000, 12, false, kW / 2, kH);
    CHECK(dr.flush && dr.eye == 1 && dr.stallUs == 120000, "dual R stall must trigger (eye=%d flush=%d)", dr.eye, dr.flush ? 1 : 0);

    // 緊接著左眼也報同一波卡住：共用冷卻不應重複觸發
    const VrDualDecStall::Decision dlSame = dual.onOutput(0, t + 125000, 11, false, kW / 2, kH);
    CHECK(!dlSame.flush, "shared cooldown prevents duplicate trigger on the other eye");
    t += 130000 + kPeriod144;

    // 過了冷卻期後左眼單獨卡住
    for (int i = 0; i < 320; i++) {
        dual.onSubmit(0, t, true);
        dual.onSubmit(1, t, true);
        dual.onOutput(0, t + kDecodeUs, 0, false, kW / 2, kH);
        dual.onOutput(1, t + kDecodeUs, 0, false, kW / 2, kH);
        t += kPeriod144;
    }
    dual.onSubmit(0, t, true);
    dual.onSubmit(1, t, true);
    const VrDualDecStall::Decision dl = dual.onOutput(0, t + 80000, 6, false, kW / 2, kH);
    CHECK(dl.flush && dl.eye == 0 && dl.stallUs == 80000, "dual L stall must trigger (eye=%d flush=%d)", dl.eye, dl.flush ? 1 : 0);
    CHECK(dual.triggers() == 2, "dual triggers=%u", dual.triggers());

    // 關鍵幀與停用不觸發
    t += 3000000;
    dual.onSubmit(1, t, true);
    CHECK(!dual.onOutput(1, t + 100000, 10, true, kW / 2, kH).flush, "dual keyframe exempt");
    dual.configure(false, 144);
    dual.onSubmit(0, t, true);
    CHECK(!dual.onOutput(0, t + 100000, 10, false, kW / 2, kH).flush, "dual disabled exempt");
}

}  // namespace

int main()
{
    testThreshold();
    testStallTriggers();
    testBoundaries();
    testWarmup();
    testResolutionChange();
    testKeyframeExempt();
    testDisabled();
    testNetworkGapNotAStall();
    testPipelinedDecoder();
    testSessionStats();
    testDualStall();
    if (g_Fail != 0) {
        std::printf("vr_dec_stall: %d check(s) failed\n", g_Fail);
        return 1;
    }
    std::printf("vr_dec_stall: all checks passed\n");
    return 0;
}
