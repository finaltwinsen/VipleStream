// §VR-UPLINK-REPLAY 單元測試（不依賴 Qt／SDL／OpenXR）：排程、佇列、實際序列重播與命令列格式。
// 建置與執行：tests/vr_uplink_replay/build.sh（執行檔放 repo 的 temp，不入 git）
#include "streaming/vr/vruplinkreplay.h"
#include "../../../Sunshine/tests/unit/vr_head_replay_data.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

static int g_Fail = 0;
static int g_Checks = 0;

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        g_Checks++;                                                        \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

using namespace vr_uplink_replay;

namespace {

struct Sample {
    uint32_t id;
    int64_t keyUs;
    uint64_t sampleTimeNs;
    uint32_t predictNs;
    uint32_t buttons;
    uint32_t touches;
    uint16_t trigger;
    uint8_t profile;
    std::array<float, 3> pos;
};

static bool sameSample(const Sample& a, const Sample& b)
{
    return a.id == b.id && a.keyUs == b.keyUs && a.sampleTimeNs == b.sampleTimeNs && a.predictNs == b.predictNs &&
           a.buttons == b.buttons && a.touches == b.touches && a.trigger == b.trigger &&
           a.profile == b.profile && a.pos == b.pos;
}

static Sample makeSample(uint32_t id, int64_t nowUs)
{
    Sample s{};
    s.id = id;
    s.keyUs = nowUs;
    s.sampleTimeNs = static_cast<uint64_t>(nowUs) * 1000ull + 123ull;
    s.predictNs = 5208333u;
    s.buttons = id ^ 0xA5A5A5A5u;
    s.touches = id * 17u;
    s.trigger = static_cast<uint16_t>(id & 0xFFFFu);
    s.profile = static_cast<uint8_t>(id % 5u);
    s.pos = {id * 0.001f, -id * 0.002f, 1.5f};
    return s;
}

static int64_t pctUs(std::vector<int64_t> v, double p)
{
    if (v.empty()) {
        return 0;
    }
    std::sort(v.begin(), v.end());
    size_t idx = static_cast<size_t>(std::llround(p * static_cast<double>(v.size() - 1)));
    if (idx >= v.size()) {
        idx = v.size() - 1;
    }
    return v[idx];
}

static void testTablesMatchSunshine()
{
    CHECK(sizeof(k_wan_a) / sizeof(k_wan_a[0]) == sizeof(vr_head_replay::k_wan_a) / sizeof(vr_head_replay::k_wan_a[0]),
          "a rows");
    CHECK(sizeof(k_wan_b) / sizeof(k_wan_b[0]) == sizeof(vr_head_replay::k_wan_b) / sizeof(vr_head_replay::k_wan_b[0]),
          "b rows");
    const size_t na = std::min(sizeof(k_wan_a) / sizeof(k_wan_a[0]),
                               sizeof(vr_head_replay::k_wan_a) / sizeof(vr_head_replay::k_wan_a[0]));
    for (size_t i = 0; i < na; i++) {
        CHECK(k_wan_a[i].t_us == vr_head_replay::k_wan_a[i].t_us &&
                  k_wan_a[i].extrap_us == vr_head_replay::k_wan_a[i].extrap_us,
              "a row %zu", i);
    }
    const size_t nb = std::min(sizeof(k_wan_b) / sizeof(k_wan_b[0]),
                               sizeof(vr_head_replay::k_wan_b) / sizeof(vr_head_replay::k_wan_b[0]));
    for (size_t i = 0; i < nb; i++) {
        CHECK(k_wan_b[i].t_us == vr_head_replay::k_wan_b[i].t_us &&
                  k_wan_b[i].extrap_us == vr_head_replay::k_wan_b[i].extrap_us,
              "b row %zu", i);
    }
}

static void testParseSpec()
{
    Config c;
    CHECK(parseSpec("a", &c) && c.sequence == Sequence::A && c.delayMs == 40, "a default");
    CHECK(parseSpec("b", &c) && c.sequence == Sequence::B && c.delayMs == 40, "b default");
    CHECK(parseSpec("a:0", &c) && c.sequence == Sequence::A && c.delayMs == 0, "a:0");
    CHECK(parseSpec("b:40", &c) && c.sequence == Sequence::B && c.delayMs == 40, "b:40");
    CHECK(parseSpec("a:17", &c) && c.sequence == Sequence::A && c.delayMs == 17, "a:17");
    CHECK(parseSpec("b:07", &c) && c.sequence == Sequence::B && c.delayMs == 7, "b:07");
    for (std::string_view bad : {"", "a:", "b:41", "a:-1", "a:+1", "c", "A", "B", "ab", "a:40x",
                                 "a:1:2", "a: 5", " a", "b:999", "a:0000", "a:40 "}) {
        CHECK(!parseSpec(bad, &c), "bad spec '%.*s'", static_cast<int>(bad.size()), bad.data());
    }
}

static void testImmediateWithZeroDelay()
{
    const Row rows[] = {{0, 5000}, {10000, 5000}, {20000, 5000}, {30000, 5000}};
    Schedule sched(rows, sizeof(rows) / sizeof(rows[0]));
    CHECK(sched.periodUs() == 40000, "period=%lld", static_cast<long long>(sched.periodUs()));
    ReplayQueue<Sample> q(sched, 0);
    for (int i = 0; i < 96; i++) {
        const int64_t nowUs = (static_cast<int64_t>(i) * 1000000) / 576;
        const Sample s = makeSample(static_cast<uint32_t>(i), nowUs);
        q.push(s, nowUs);
        std::vector<Sample> out;
        const size_t n = q.popReady(nowUs, out);
        CHECK(n == 1 && out.size() == 1 && out[0].id == static_cast<uint32_t>(i),
              "tick %d released %zu", i, n);
        CHECK(q.pending() == 0, "tick %d pending %zu", i, q.pending());
    }
    // Fixed delay D must hold even sample 0 until nowUs=D.
    ReplayQueue<Sample> delayed(sched, 40000);
    delayed.push(makeSample(1, 0), 0);
    std::vector<Sample> out;
    CHECK(delayed.popReady(39999, out) == 0, "released before D");
    CHECK(delayed.popReady(40000, out) == 1 && out[0].id == 1, "not released at D");
}

static void testMonotonicAcrossSeam()
{
    for (Sequence seq : {Sequence::A, Sequence::B}) {
        Schedule sched(seq);
        int64_t prev = sched.latestDeliveredUs(0);
        const int64_t limit = sched.periodUs() * 4 + 12345;
        for (int64_t t = 0; t <= limit; t += 137) {
            const int64_t r = sched.latestDeliveredUs(t);
            CHECK(r >= prev, "seq %c t=%lld prev=%lld r=%lld", seq == Sequence::A ? 'a' : 'b',
                  static_cast<long long>(t), static_cast<long long>(prev), static_cast<long long>(r));
            prev = r;
        }
        // 接縫前後逐微秒也不能倒退
        for (int cycle = 1; cycle <= 3; cycle++) {
            const int64_t seam = sched.periodUs() * cycle;
            CHECK(sched.latestDeliveredUs(seam) >= sched.latestDeliveredUs(seam - 1),
                  "seam %d backward", cycle);
        }
    }
    // 開頭 age 很大、結尾 age 很小：接回開頭會讓 R 大幅倒退，必須原地暫停到追上
    const Row rows[] = {{0, 100000}, {10000, 0}};
    Schedule sched(rows, sizeof(rows) / sizeof(rows[0]));
    int64_t prev = sched.latestDeliveredUs(0);
    CHECK(prev == -100000, "raw start %lld", static_cast<long long>(prev));
    for (int64_t t = 0; t <= sched.periodUs() * 3; t += 97) {
        const int64_t r = sched.latestDeliveredUs(t);
        CHECK(r >= prev, "custom t=%lld prev=%lld r=%lld", static_cast<long long>(t),
              static_cast<long long>(prev), static_cast<long long>(r));
        prev = r;
    }
    // 接縫處（第二輪開頭）R 接續第一輪結尾，不倒退且有一小段持平
    const int64_t seam = sched.periodUs();
    CHECK(sched.latestDeliveredUs(seam) == sched.latestDeliveredUs(10000),
          "seam %lld end %lld", static_cast<long long>(sched.latestDeliveredUs(seam)),
          static_cast<long long>(sched.latestDeliveredUs(10000)));
    CHECK(sched.latestDeliveredUs(seam) == sched.latestDeliveredUs(seam - 1000), "pause before seam");
}

static void testOrderContentAndNothingLost()
{
    Schedule sched(Sequence::A);
    const int64_t delayUs = 40000;
    ReplayQueue<Sample> q(sched, delayUs);
    std::vector<Sample> expected;
    std::vector<Sample> got;
    const int64_t pushForUs = 3000000;
    for (int64_t tick = 0;; tick++) {
        const int64_t nowUs = (tick * 1000000) / 576;
        if (nowUs <= pushForUs) {
            Sample s = makeSample(static_cast<uint32_t>(expected.size()), nowUs);
            expected.push_back(s);
            q.push(s, nowUs);
            continue;
        }
        break;
    }
    // 停止推入後讓排程追完所有已取樣的樣本；場次結束時才不用送
    for (int64_t tailUs = 0; tailUs <= 2000000 && q.pending() > 0; tailUs += 1000) {
        const int64_t nowUs = pushForUs + 1000 + tailUs;
        std::vector<Sample> out;
        q.popReady(nowUs, out);
        for (const Sample& s : out) {
            got.push_back(s);
        }
    }
    CHECK(got.size() == expected.size(), "got %zu expected %zu", got.size(), expected.size());
    const size_t n = std::min(got.size(), expected.size());
    for (size_t i = 0; i < n; i++) {
        CHECK(sameSample(got[i], expected[i]), "order/content at %zu (id got %u want %u)", i, got[i].id,
              expected[i].id);
    }
}

static void testQueueFullDoesNotDropAndClear()
{
    const Row rows[] = {{0, 5000}, {10000, 5000}};
    Schedule sched(rows, sizeof(rows) / sizeof(rows[0]));
    // R(-big) 追不上任何樣本：先讓佇列純粹受容量限制
    ReplayQueue<Sample> q(sched, 10000000);
    const uint32_t total = 600;
    for (uint32_t i = 0; i < total; i++) {
        q.push(makeSample(i, static_cast<int64_t>(i) * 1000), static_cast<int64_t>(i) * 1000);
    }
    CHECK(q.waiting() == 512, "waiting=%zu", q.waiting());
    CHECK(q.pending() == total, "pending=%zu", q.pending());
    std::vector<Sample> out;
    const size_t forced = q.popReady(0, out);
    CHECK(forced == 88, "forced=%zu", forced);
    for (size_t i = 0; i < out.size(); i++) {
        CHECK(out[i].id == i, "forced order %zu id=%u", i, out[i].id);
    }
    const size_t rest = q.popReady(10000000 + 700000, out);
    CHECK(rest == 512, "rest=%zu", rest);
    for (size_t i = 0; i < out.size(); i++) {
        CHECK(out[i].id == 88u + i, "rest order %zu id=%u", i, out[i].id);
    }
    CHECK(q.pending() == 0, "pending after drain=%zu", q.pending());

    // 換場清空：舊樣本不應在下一場冒出來
    q.push(makeSample(7, 1000), 1000);
    q.push(makeSample(8, 2000), 2000);
    q.clear();
    CHECK(q.pending() == 0, "after clear pending=%zu", q.pending());
    CHECK(q.popReady(100000000, out) == 0 && out.empty(), "clear should drop old samples");
    q.push(makeSample(9, 100000), 100000);
    CHECK(q.popReady(100000000, out) == 1 && out[0].id == 9, "new scene sample");
}

static void testStallThenBatch()
{
    // k_wan_b 尾段 R 停住約 55 ms，接縫後才追上；停頓期間樣本只進不出，追上時同一拍整批放行
    Schedule sched(Sequence::B);
    const int64_t delayUs = 40000;
    ReplayQueue<Sample> q(sched, delayUs);
    int quietTicks = 0, maxQuiet = 0;
    int maxBatch = 0, maxBatchAfterQuiet = 0;
    uint32_t nextId = 0;
    for (int64_t tick = 0; tick < 900; tick++) {
        const int64_t nowUs = (tick * 1000000) / 576;
        q.push(makeSample(nextId++, nowUs), nowUs);
        std::vector<Sample> out;
        const size_t n = q.popReady(nowUs, out);
        if (n == 0) {
            quietTicks++;
            maxQuiet = std::max(maxQuiet, quietTicks);
        }
        else {
            if (quietTicks >= 5) {
                maxBatchAfterQuiet = std::max(maxBatchAfterQuiet, static_cast<int>(n));
            }
            quietTicks = 0;
        }
        maxBatch = std::max(maxBatch, static_cast<int>(n));
        for (size_t i = 1; i < out.size(); i++) {
            CHECK(out[i].id == out[i - 1].id + 1, "batch FIFO %u then %u", out[i - 1].id, out[i].id);
        }
    }
    CHECK(maxQuiet >= 20, "maxQuiet=%d", maxQuiet);
    CHECK(maxBatch >= 3, "maxBatch=%d", maxBatch);
    CHECK(maxBatchAfterQuiet >= 3, "after quiet batch=%d", maxBatchAfterQuiet);
}

static void testThirtySecondAgeDistribution()
{
    for (Sequence seq : {Sequence::A, Sequence::B}) {
        Schedule sched(seq);
        const Row* rows = seq == Sequence::A ? k_wan_a : k_wan_b;
        const size_t rowCount = seq == Sequence::A ? sizeof(k_wan_a) / sizeof(k_wan_a[0])
                                                   : sizeof(k_wan_b) / sizeof(k_wan_b[0]);
        int64_t minExtrap = rows[0].extrap_us;
        for (size_t i = 1; i < rowCount; i++) {
            minExtrap = std::min<int64_t>(minExtrap, rows[i].extrap_us);
        }
        std::vector<int64_t> original;
        for (size_t i = 0; i < rowCount; i++) {
            original.push_back(static_cast<int64_t>(rows[i].extrap_us) - minExtrap);
        }

        const int64_t delayUs = 40000;
        ReplayQueue<Sample> q(sched, delayUs);
        const int64_t endUs = delayUs + 30000000;
        std::vector<int64_t> measured;
        bool haveLatest = false;
        int64_t latestSampleUs = 0;
        int64_t tickIndex = 0;
        // 576 Hz 送出拍推入新樣本；在 72 Hz 畫面時刻量「最新已送達樣本」的年齡（now − 樣本時刻）再減掉固定延遲 D
        for (int frame = 0;; frame++) {
            const int64_t frameUs = delayUs + (static_cast<int64_t>(frame) * 1000000) / 72;
            if (frameUs > endUs) {
                break;
            }
            while (true) {
                const int64_t tickUs = (tickIndex * 1000000) / 576;
                if (tickUs > frameUs || tickUs > endUs) {
                    break;
                }
                q.push(makeSample(static_cast<uint32_t>(tickIndex), tickUs), tickUs);
                std::vector<Sample> out;
                q.popReady(tickUs, out);
                for (const Sample& s : out) {
                    latestSampleUs = s.keyUs;
                    haveLatest = true;
                }
                tickIndex++;
            }
            if (haveLatest) {
                measured.push_back(frameUs - latestSampleUs - delayUs);
            }
        }

        const int64_t o50 = pctUs(original, 0.50), o95 = pctUs(original, 0.95);
        const int64_t omax = pctUs(original, 1.0);
        const int64_t m50 = pctUs(measured, 0.50), m95 = pctUs(measured, 0.95);
        const int64_t mmax = pctUs(measured, 1.0);
        const char name = seq == Sequence::A ? 'a' : 'b';
        std::printf("seq %c: original p50=%lld p95=%lld max=%lld | replay p50=%lld p95=%lld max=%lld (n=%zu)\n",
                    name, static_cast<long long>(o50), static_cast<long long>(o95), static_cast<long long>(omax),
                    static_cast<long long>(m50), static_cast<long long>(m95), static_cast<long long>(mmax),
                    measured.size());
        CHECK(std::llabs(m50 - o50) < 3000, "seq %c p50 diff %lld", name,
              static_cast<long long>(m50 - o50));
        CHECK(std::llabs(m95 - o95) < 3000, "seq %c p95 diff %lld", name,
              static_cast<long long>(m95 - o95));
        CHECK(std::llabs(mmax - omax) < 3000, "seq %c max diff %lld", name,
              static_cast<long long>(mmax - omax));
    }
}

}  // namespace

int main()
{
    testTablesMatchSunshine();
    testParseSpec();
    testImmediateWithZeroDelay();
    testMonotonicAcrossSeam();
    testOrderContentAndNothingLost();
    testQueueFullDoesNotDropAndClear();
    testStallThenBatch();
    testThirtySecondAgeDistribution();
    std::printf("%d checks, %d failures\n", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
