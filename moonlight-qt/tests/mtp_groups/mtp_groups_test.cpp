// §VR-MTP-SPLIT 單元測試與離線模型（不連 Qt／SDL／OpenXR，固定亂數種子）。
// 建置與執行：tests/mtp_groups/build.sh（執行檔放 repo 的 temp，不入 git）
#include "streaming/xr/xrmtpsplit.h"
#include "streaming/xr/xrbufferauto.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static int g_Fail = 0;
#define CHECK(cond, ...)                                                \
    do {                                                                \
        if (!(cond)) {                                                  \
            g_Fail++;                                                   \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond); \
            std::printf(__VA_ARGS__);                                   \
            std::printf("\n");                                          \
        }                                                               \
    } while (0)

using xrmtpsplit::Stage;
using xrmtpsplit::Stages;

namespace {

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 0xD1B54A32D192ED03ull) {}
    uint64_t next()
    {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    double unit() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }
    double range(double lo, double hi) { return lo + (hi - lo) * unit(); }
};

struct Medians {
    Stages st;  // 五段中位數（µs）
    double mtpMs = 0;
    uint32_t lag1 = 0, lag0 = 0;
    bool high = false;
};

enum class Mechanism {
    BufferLag,       // §VR-BUFFER：緩衝深度 1 開場時多排了一張，之後每格到一張，lag1 一直留著
    ExtraBeforeDec,  // 解碼以前（上行／主機／擷取／編碼／傳輸／解碼佇列）多一格
    ExtraMailbox,    // 解碼完成到影像 render thread 開始之間多一格
    ExtraLead,       // latch 到 predictedDisplayTime 之間多一格（runtime 預測往後推一格）
    TrackingPhase,   // 只是取樣相位差一個 T＝P/4（另一包處理的部分）
};

struct Config {
    double periodMs = 6.944444444;  // 144 Hz
    int trackingMul = 4;            // VIPLE_VR_TRACKING_RATE_MUL
    double targetFrac = 0.55;       // §VR-LATCH 的目標 slack
    double s2dMs = 23.281;          // sampleTime→decode complete（含主機與網路）
    double d2rMs = 1.20;            // decode complete→render thread start（mailbox）
    double r2gMs = 1.50;            // render thread start→GPU done
    double l2pMs = 18.50;           // latch→predictedDisplayTime
    double jitterMs = 0.12;
    bool bufferOn = false;
    int bufferDepth = 1;
    uint64_t seed = 20261224;
};

struct Session {
    double p50StageMs[5] = {};  // s2d,d2r,r2g,g2l,l2p
    double p50MtpMs = 0;
    uint32_t lag1 = 0, lag0 = 0;
};

double median(std::vector<double> v)
{
    if (v.empty()) {
        return 0.0;
    }
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// 離線模型：每個顯示格有一個 latch 時刻 L_n＝n·P + latchOffset 與這一格的 predictedDisplayTime＝L_n + l2p。
// 主機每格送出一張新影像；§VR-LATCH 把「最新一張」的 GPU 完成時刻釘在 latch 前 targetFrac·P（所以主機看的
// slack 兩群相同）。緩衝開著時，XrVideo::current() 依 xrbuf::pick(lastShown, newest, depth) 挑顯示的序號；
// 開場時若顯示格前已經有兩張（主機／解碼追趕造成的 startup prefill），第一格就挑 newest−1，之後每格到一張，
// lag1 會一直留著；開始時只有一張則是 lag0。緩衝關著時每格顯示最新那一張。
// 每個 session 產生 frames 格，記下每個「第一次顯示的新影像」的五段分解，取中位數。
Session simulateSession(const Config& c, Mechanism mech, Rng& rng)
{
    const double P = c.periodMs;
    const double target = c.targetFrac * P;
    const double T = P / c.trackingMul;
    const int frames = 600;

    // 開場隨機量：主機第一張發布比顯示格 latch 早多少（以顯示週期為單位）。>1 個週期就是開場 prefill 2 張。
    // 另一個量是分支（其他假設：管線狀態碼／預測時間晚一格）。
    const double prefillAheadPeriods = rng.range(0.0, 2.0);
    const bool highBranch = rng.unit() < 0.5;
    // 取樣相位差一個 T（TrackingPhase）：每個 session 的取樣落在顯示格內哪個 T 相位，固定亂數
    const double samplePhaseMs = rng.range(0.0, T);

    int newest = static_cast<int>(std::floor(prefillAheadPeriods)) + 1;  // 第一格前已發布幾張
    int lastShown = 0;

    std::vector<double> stages[5];
    std::vector<double> mtps;
    uint32_t lag1 = 0, lag0 = 0;

    for (int n = 0; n < frames; n++) {
        if (n > 0) {
            newest++;  // 這個 latch 之前又到了下一張（每格一張；§VR-LATCH 把它釘在 latch 前 target）
        }
        int shown = newest;
        if (c.bufferOn) {
            // 和 XrVideo::current() 同一條 xrbuf::pick 規則
            shown = static_cast<int>(xrbuf::pick(static_cast<uint64_t>(lastShown), static_cast<uint64_t>(newest), c.bufferDepth));
        }
        if (shown != lastShown) {
            if (shown == newest) {
                lag0++;
            }
            else {
                lag1++;
            }
            lastShown = shown;
            const double g2l = target + (newest - shown) * P;
            double s[5] = {
                c.s2dMs + rng.range(-c.jitterMs, c.jitterMs),
                c.d2rMs + rng.range(-c.jitterMs, c.jitterMs),
                c.r2gMs + rng.range(-c.jitterMs, c.jitterMs),
                g2l + rng.range(-c.jitterMs, c.jitterMs),
                c.l2pMs + rng.range(-c.jitterMs, c.jitterMs),
            };
            if (highBranch) {
                if (mech == Mechanism::ExtraBeforeDec) {
                    s[0] += P;
                }
                else if (mech == Mechanism::ExtraMailbox) {
                    s[1] += P;
                }
                else if (mech == Mechanism::ExtraLead) {
                    s[4] += P;
                }
                else if (mech == Mechanism::TrackingPhase) {
                    // 取樣相位差一個 T：只影響 sampleTime→decode 這一段，最多差 T，不是整個顯示週期
                    s[0] += T * (samplePhaseMs > T / 2 ? 0.5 : 1.0);
                }
            }
            for (int k = 0; k < 5; k++) {
                stages[k].push_back(s[k]);
            }
            mtps.push_back(s[0] + s[1] + s[2] + s[3] + s[4]);
        }
    }

    Session out;
    for (int k = 0; k < 5; k++) {
        out.p50StageMs[k] = median(stages[k]);
    }
    out.p50MtpMs = out.p50StageMs[0] + out.p50StageMs[1] + out.p50StageMs[2] + out.p50StageMs[3] + out.p50StageMs[4];
    out.lag1 = lag1;
    out.lag0 = lag0;
    return out;
}

Stages toStagesUs(const double ms[5])
{
    Stages s;
    s.valid = true;
    s.s2dUs = static_cast<uint32_t>(std::llround(ms[0] * 1000.0));
    s.d2rUs = static_cast<uint32_t>(std::llround(ms[1] * 1000.0));
    s.r2gUs = static_cast<uint32_t>(std::llround(ms[2] * 1000.0));
    s.g2lUs = static_cast<uint32_t>(std::llround(ms[3] * 1000.0));
    s.l2pUs = static_cast<uint32_t>(std::llround(ms[4] * 1000.0));
    return s;
}

Stages avgStages(const std::vector<Medians>& v)
{
    double a[5] = {};
    for (const auto& m : v) {
        const double q[5] = {static_cast<double>(m.st.s2dUs), static_cast<double>(m.st.d2rUs),
                             static_cast<double>(m.st.r2gUs), static_cast<double>(m.st.g2lUs),
                             static_cast<double>(m.st.l2pUs)};
        for (int k = 0; k < 5; k++) {
            a[k] += q[k];
        }
    }
    if (!v.empty()) {
        for (double& x : a) {
            x /= static_cast<double>(v.size());
        }
    }
    Stages s;
    s.valid = true;
    s.s2dUs = static_cast<uint32_t>(std::llround(a[0]));
    s.d2rUs = static_cast<uint32_t>(std::llround(a[1]));
    s.r2gUs = static_cast<uint32_t>(std::llround(a[2]));
    s.g2lUs = static_cast<uint32_t>(std::llround(a[3]));
    s.l2pUs = static_cast<uint32_t>(std::llround(a[4]));
    return s;
}

// 跑 N 個 session（同一個固定種子），依 MTP 中位數分成低／高兩群。
void splitSessions(const Config& cfg, Mechanism mech, int sessions, uint64_t seed, std::vector<Medians>& lows,
                   std::vector<Medians>& highs)
{
    Rng rng(seed);
    for (int i = 0; i < sessions; i++) {
        const Session s = simulateSession(cfg, mech, rng);
        Medians m;
        m.st = toStagesUs(s.p50StageMs);
        m.mtpMs = s.p50MtpMs;
        m.lag1 = s.lag1;
        m.lag0 = s.lag0;
        m.high = s.p50MtpMs > 52.0;
        (m.high ? highs : lows).push_back(m);
    }
}

uint32_t periodUs(const Config& c)
{
    return static_cast<uint32_t>(std::llround(c.periodMs * 1000.0));
}

}  // namespace

int main()
{
    // 1. 五段拆解：和、負值／缺值夾住
    {
        const uint64_t ns = 1000000ull;  // 1 ms
        const Stages s = xrmtpsplit::decompose(ns + 1000000, ns + 6000000, ns + 7000000, ns + 8500000, ns + 11000000,
                                               ns + 30000000);
        CHECK(s.valid, "decompose should be valid");
        CHECK(s.s2dUs == 5000 && s.d2rUs == 1000 && s.r2gUs == 1500 && s.g2lUs == 2500 && s.l2pUs == 19000,
              "got %u/%u/%u/%u/%u", s.s2dUs, s.d2rUs, s.r2gUs, s.g2lUs, s.l2pUs);
        CHECK(s.sumUs() == 29000, "sum=%llu", static_cast<unsigned long long>(s.sumUs()));
        const Stages bad = xrmtpsplit::decompose(0, 1, 2, 3, 4, 5);
        CHECK(!bad.valid, "missing sample should be invalid");
        const Stages rev = xrmtpsplit::decompose(100, 90, 80, 70, 60, 50);
        CHECK(!rev.valid, "pdt before sample should be invalid");
        const Stages clamp = xrmtpsplit::decompose(1000000, 500000, 1500000, 1400000, 1400000, 2000000);
        CHECK(clamp.valid && clamp.s2dUs == 0 && clamp.d2rUs == 1000 && clamp.r2gUs == 0 && clamp.g2lUs == 0 &&
                  clamp.l2pUs == 600,
              "clamped stages %u/%u/%u/%u/%u", clamp.s2dUs, clamp.d2rUs, clamp.r2gUs, clamp.g2lUs, clamp.l2pUs);
    }

    // 2. 哪一段多一格的分類
    {
        Stages low;
        low.valid = true;
        low.s2dUs = 24000;
        low.d2rUs = 1200;
        low.r2gUs = 1500;
        low.g2lUs = 3800;
        low.l2pUs = 18500;
        Stages high = low;
        high.g2lUs += 6944;
        CHECK(xrmtpsplit::locateExtraFrame(low, high, 6944) == Stage::G2l, "expected g2l");
        Stages high2 = low;
        high2.s2dUs += 6944;
        CHECK(xrmtpsplit::locateExtraFrame(low, high2, 6944) == Stage::S2d, "expected s2d");
        Stages high3 = low;
        high3.d2rUs += 6944;
        CHECK(xrmtpsplit::locateExtraFrame(low, high3, 6944) == Stage::D2r, "expected d2r");
        Stages high4 = low;
        high4.r2gUs += 6944;
        CHECK(xrmtpsplit::locateExtraFrame(low, high4, 6944) == Stage::R2g, "expected r2g");
        Stages high5 = low;
        high5.l2pUs += 6944;
        CHECK(xrmtpsplit::locateExtraFrame(low, high5, 6944) == Stage::L2p, "expected l2p");
        Stages noise = low;
        noise.r2gUs += 500;
        CHECK(xrmtpsplit::locateExtraFrame(low, noise, 6944) == Stage::None, "small shift is not a frame");
        Stages two = high;
        two.s2dUs += 6944;
        CHECK(xrmtpsplit::locateExtraFrame(low, two, 6944) == Stage::None, "two shifted stages -> none");
        CHECK(std::string(xrmtpsplit::stageName(Stage::G2l)) == "g2l", "stage name");
    }

    // 3. 離線模型：固定種子重現 47～50 / 54～56 ms 兩群，且多的一格落在客戶端緩衝（g2l＋P、buf lag1）。
    Config bufCfg;
    bufCfg.bufferOn = true;
    bufCfg.bufferDepth = 1;
    bufCfg.seed = 20261224;
    {
        std::vector<Medians> lows, highs;
        splitSessions(bufCfg, Mechanism::BufferLag, 240, bufCfg.seed, lows, highs);
        std::vector<double> lowMtp, highMtp;
        uint32_t lowLag1 = 0, lowLag0 = 0, highLag1 = 0, highLag0 = 0;
        for (const auto& m : lows) {
            lowMtp.push_back(m.mtpMs);
            lowLag1 += m.lag1;
            lowLag0 += m.lag0;
        }
        for (const auto& m : highs) {
            highMtp.push_back(m.mtpMs);
            highLag1 += m.lag1;
            highLag0 += m.lag0;
        }
        const double lowMed = median(lowMtp), highMed = median(highMtp);
        std::printf("model(buffer lag) sessions=%zu low=%zu p50=%.3f ms high=%zu p50=%.3f ms gap=%.3f ms\n",
                    lows.size() + highs.size(), lows.size(), lowMed, highs.size(), highMed, highMed - lowMed);
        CHECK(lows.size() > 10 && highs.size() > 10, "both clusters present (%zu/%zu)", lows.size(), highs.size());
        CHECK(lowMed >= 47.0 && lowMed <= 50.0, "low cluster %.3f ms", lowMed);
        CHECK(highMed >= 54.0 && highMed <= 56.0, "high cluster %.3f ms", highMed);
        CHECK(std::fabs((highMed - lowMed) - bufCfg.periodMs) < 0.15, "gap %.3f vs period %.3f", highMed - lowMed,
              bufCfg.periodMs);
        const Stages lowS = avgStages(lows), highS = avgStages(highs);
        CHECK(xrmtpsplit::locateExtraFrame(lowS, highS, periodUs(bufCfg)) == Stage::G2l,
              "buffer lag should show in g2l");
        CHECK(highLag1 > highLag0 && highLag1 > highMtp.size() * 100, "high group is lag1 (lag1=%u lag0=%u)", highLag1,
              highLag0);
        CHECK(lowLag0 > lowLag1 && lowLag0 > lowMtp.size() * 100, "low group is lag0 (lag1=%u lag0=%u)", lowLag1, lowLag0);
        CHECK(highLag1 > lowLag1, "lag1 counts distinguish the groups");

        // 同一模型把緩衝關掉：高群消失（只剩低的一群）
        Config noBuf = bufCfg;
        noBuf.bufferOn = false;
        std::vector<Medians> l2, h2;
        splitSessions(noBuf, Mechanism::BufferLag, 60, bufCfg.seed + 1, l2, h2);
        CHECK(h2.empty(), "without buffer no high cluster (%zu)", h2.size());
    }

    // 4. 其他假設的簽名：多一格落在哪一段、各要看到什麼欄位
    {
        Config c;
        for (Mechanism mech : {Mechanism::ExtraBeforeDec, Mechanism::ExtraMailbox, Mechanism::ExtraLead}) {
            std::vector<Medians> lows, highs;
            splitSessions(c, mech, 80, c.seed + static_cast<uint64_t>(mech) * 13, lows, highs);
            CHECK(!lows.empty() && !highs.empty(), "mechanism %d both branches", static_cast<int>(mech));
            const Stage want = mech == Mechanism::ExtraBeforeDec ? Stage::S2d
                               : mech == Mechanism::ExtraMailbox ? Stage::D2r
                                                                 : Stage::L2p;
            const Stage got = xrmtpsplit::locateExtraFrame(avgStages(lows), avgStages(highs), periodUs(c));
            CHECK(got == want, "mechanism %d expected %s got %s", static_cast<int>(mech), xrmtpsplit::stageName(want),
                  xrmtpsplit::stageName(got));
        }

        // 取樣相位差一個 T（1.736 ms）：不會被當成一個顯示週期、也不會形成 54～56 ms 的高群
        std::vector<Medians> tLows, tHighs;
        splitSessions(c, Mechanism::TrackingPhase, 80, c.seed + 99, tLows, tHighs);
        CHECK(tHighs.empty(), "tracking phase T alone makes no high cluster (%zu)", tHighs.size());
        const Stages tAll = avgStages(tLows);
        std::printf("model(tracking phase T) low p50=%.3f ms, high sessions=%zu (T=%.3f ms)\n",
                    (tAll.s2dUs + tAll.d2rUs + tAll.r2gUs + tAll.g2lUs + tAll.l2pUs) / 1000.0, tHighs.size(),
                    c.periodMs / c.trackingMul);
    }

    std::printf("%s: %d failure(s)\n", g_Fail == 0 ? "PASS" : "FAIL", g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
