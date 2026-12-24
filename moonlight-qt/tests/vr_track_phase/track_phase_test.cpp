// §VR-TRACK-LOCK 單元測試與取樣時間點模擬（不連 Qt／SDL／OpenXR）。
// 建置與執行：tests/vr_track_phase/build.sh（執行檔放 repo 的 temp，不入 git）
#include "streaming/xr/xrphase.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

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

using namespace xrphase;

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

struct SimConfig {
    double periodMs = 6944.444444 / 1000.0;  // 144 Hz
    int mul = 4;
    double driftPpm = 0.0;
    double hostOffsetMs = 0.0;
    double baseMs = 46.30;                    // 固定管線延遲，讓 log 的 MTP 落在 47～56 ms 附近
    bool frameLatch = false;                  // true＝加上「影片晚一格顯示」的模型
    double frameSlackMs = 1.5;                // 影格到達抖動 > slack 就晚一格顯示
    uint64_t seed = 1;
};

struct LockRecord {
    bool got = false;
    bool high = false;
    double phaseMs = 0.0;
    double baseMs = 0.0;
    double edgeMs = 0.0;
    double lockedMs = 0.0;
    int tried = 0;
    double lateFrac = 0.0;
    double lockSecMs = 0.0;
};

// 原本 pcvrTrackPhaseStep 的判斷（只留模擬需要的欄位），用來重現舊規則的兩群結果。
struct LegacyState {
    int mode = 0;
    int64_t phaseNs = 0;
    int64_t lastGoodNs = 0;
    uint32_t prevMtpUs = 0;
    int settle = 0;
    int warm = 20;
    uint32_t locks = 0;
};

std::vector<uint32_t> simWindow(const SimConfig& c, int64_t phaseNs, double secStartMs, Rng& rng, double* lateFracOut)
{
    const double P = c.periodMs;
    const double T = P / c.mul;
    const double phase = static_cast<double>(phaseNs) / 1e6;
    const double Ph = P * (1.0 + c.driftPpm * 1e-6);
    const double t0 = secStartMs;
    const double t1 = secStartMs + 1000.0;
    struct Arrival {
        double send;
        double arrive;
    };
    std::vector<Arrival> sends;
    // 前後多留一個週期，讓每個 host tick 都找得到前一筆樣本。
    const int k0 = static_cast<int>(std::floor((t0 - 4.0 * P - phase) / T));
    const int k1 = static_cast<int>(std::ceil((t1 + 4.0 * P - phase) / T));
    sends.reserve(static_cast<size_t>(k1 - k0 + 4));
    for (int k = k0; k <= k1; k++) {
        const double send = phase + static_cast<double>(k) * T;
        sends.push_back({send, send + rng.range(0.2, 1.5)});
    }
    std::vector<double> sendTimes;
    sendTimes.reserve(sends.size());
    for (const auto& s : sends) {
        sendTimes.push_back(s.send);
    }
    const int n0 = static_cast<int>(std::ceil((t0 - c.hostOffsetMs) / Ph));
    const int n1 = static_cast<int>(std::ceil((t1 - c.hostOffsetMs) / Ph));
    std::vector<uint32_t> mtp;
    mtp.reserve(static_cast<size_t>(n1 - n0 + 1));
    std::vector<double> ages;
    for (int n = n0; n < n1; n++) {
        const double tick = c.hostOffsetMs + static_cast<double>(n) * Ph;
        if (tick < t0 - 1e-9 || tick >= t1 - 1e-9) {
            continue;
        }
        int idx = static_cast<int>(std::upper_bound(sendTimes.begin(), sendTimes.end(), tick) - sendTimes.begin()) - 1;
        while (idx >= 0 && sends[static_cast<size_t>(idx)].arrive > tick) {
            idx--;
        }
        if (idx < 0) {
            continue;
        }
        double age = tick - sends[static_cast<size_t>(idx)].send;
        ages.push_back(age);
        double mtpMs = c.baseMs + age;
        if (c.frameLatch && rng.range(0.2, 1.5) > c.frameSlackMs) {
            mtpMs += P;  // 影片趕不上顯示格點：晚一格顯示
        }
        const long long us = static_cast<long long>(std::llround(mtpMs * 1000.0));
        mtp.push_back(static_cast<uint32_t>(us < 0 ? 0 : us));
    }
    if (lateFracOut != nullptr) {
        // 用到的樣本和多數格不是同一筆（差半個 T 以上）的比例＝姿態在兩筆之間跳。不可以數「最新送出的那筆還沒到」：
        // 離邊界夠遠時最新那筆本來就每一格都到不了，用的一直是同一筆，並沒有跳（90 Hz 會被誤算成九成多）
        int off = 0;
        if (!ages.empty()) {
            std::vector<double> sorted = ages;
            std::nth_element(sorted.begin(), sorted.begin() + static_cast<long>(sorted.size() / 2), sorted.end());
            const double mid = sorted[sorted.size() / 2];
            for (const double a : ages) {
                off += std::fabs(a - mid) > T * 0.5 ? 1 : 0;
            }
        }
        *lateFracOut = ages.empty() ? 0.0 : static_cast<double>(off) / static_cast<double>(ages.size());
    }
    return mtp;
}

LockRecord runLegacySession(const SimConfig& c, int maxSec = 120)
{
    Rng rng(c.seed);
    LegacyState st;
    const int64_t periodNs = static_cast<int64_t>(std::llround(c.periodMs * 1e6));
    const int64_t T = periodNs / c.mul;
    const uint32_t jumpUs = static_cast<uint32_t>(T / 2000);
    for (int sec = 0; sec < maxSec; sec++) {
        double lateFrac = 0.0;
        const std::vector<uint32_t> mtp = simWindow(c, st.phaseNs, sec * 1000.0, rng, &lateFrac);
        const uint32_t p50 = trackPctUs(mtp, 0.50);
        if (st.mode == 0) {
            if (st.prevMtpUs != 0 && p50 > st.prevMtpUs + jumpUs) {
                const int64_t locked = st.lastGoodNs - 2000000;
                st.phaseNs = ((locked % T) + T) % T;
                st.mode = 1;
                st.settle = 3;
                st.locks++;
                LockRecord r;
                r.got = true;
                r.phaseMs = st.phaseNs / 1e6;
                r.baseMs = st.prevMtpUs / 1000.0;
                r.edgeMs = p50 / 1000.0;
                r.lockedMs = r.edgeMs;
                r.high = r.edgeMs > 46.3 + 0.6 * c.periodMs;  // 邊界值的絕對位置：低群約 48～50，多一格約 55
                r.lateFrac = lateFrac;
                r.lockSecMs = sec * 1000.0;
                return r;
            }
            st.lastGoodNs = st.phaseNs;
            st.phaseNs = ((st.phaseNs + 250000) % T + T) % T;
            st.prevMtpUs = p50;
        }
        else if (st.settle > 0) {
            st.settle--;
            st.prevMtpUs = p50;
        }
    }
    return {};
}

LockRecord runNewSession(const SimConfig& c, int maxSec = 120, int* eventCount = nullptr)
{
    Rng rng(c.seed);
    TrackPhaseLockState st;
    st.warm = 20;  // 暖機 20 秒已過，直接看搜尋／鎖定
    const int64_t periodNs = static_cast<int64_t>(std::llround(c.periodMs * 1e6));
    int events = 0;
    LockRecord rec;
    for (int sec = 0; sec < maxSec; sec++) {
        double lateFrac = 0.0;
        const std::vector<uint32_t> mtp = simWindow(c, st.phaseNs, sec * 1000.0, rng, &lateFrac);
        const TrackLockStepResult res = trackPhaseLockStep(st, mtp, static_cast<uint64_t>(periodNs), c.mul, false);
        if (res.event.kind == TrackLockEventKind::Locked) {
            events++;
            if (!rec.got) {
                rec.got = true;
                rec.phaseMs = res.event.phaseNs / 1e6;
                rec.baseMs = res.event.baseMtpUs / 1000.0;
                rec.edgeMs = res.event.edgeMtpUs / 1000.0;
                rec.lockedMs = res.event.lockedMtpUs / 1000.0;
                rec.tried = res.event.candTried;
                rec.lateFrac = lateFrac;
                rec.lockSecMs = sec * 1000.0;
            }
            break;
        }
        if (res.event.kind == TrackLockEventKind::LockFailed) {
            events++;
            if (!rec.got) {
                rec.got = true;
                rec.high = true;
                rec.phaseMs = res.event.phaseNs / 1e6;
                rec.baseMs = res.event.baseMtpUs / 1000.0;
                rec.edgeMs = res.event.edgeMtpUs / 1000.0;
                rec.lockedMs = res.event.lockedMtpUs / 1000.0;
                rec.tried = res.event.candTried;
                rec.lateFrac = lateFrac;
                rec.lockSecMs = sec * 1000.0;
            }
            break;
        }
    }
    if (eventCount != nullptr) {
        *eventCount = events;
    }
    return rec;
}

void testPureDecisions()
{
    const int64_t T = 1736111;  // 144 Hz / 4
    CHECK(trackIsSampleEdgeJump(47300, 48850, T), "sample boundary jump ~T accepted");
    CHECK(!trackIsSampleEdgeJump(47300, 55700, T), "full display frame jump rejected");
    CHECK(!trackIsSampleEdgeJump(47300, 55500, T), "P+T jump rejected");
    CHECK(!trackIsSampleEdgeJump(47300, 48000, T), "sub half-T noise rejected");
    CHECK(trackCandidateRetreatNs(T, 0) == T / 6 && trackCandidateRetreatNs(T, 1) == T / 8 &&
              trackCandidateRetreatNs(T, 2) == T / 12,
          "candidate retreats T/6 T/8 T/12");
    // 每個候選點都在一個 T 內（91/90/120 Hz 的 T 比 144 Hz 大）。
    for (const int64_t t : std::vector<int64_t>{T, INT64_C(2083333), INT64_C(2777777)}) {
        CHECK(trackCandidateRetreatNs(t, 0) < t && trackCandidateRetreatNs(t, 2) < t, "candidate retreat inside one sample interval");
    }
    const uint32_t limit = trackLowLimitUs(47300, T / 6, T);
    CHECK(limit == 47300 + static_cast<uint32_t>((T / 6 + 999) / 1000) + static_cast<uint32_t>(T / 2000), "low limit = base + retreat + T/2");
}

std::vector<uint32_t> flatMtp(uint32_t us, size_t n = 144)
{
    return std::vector<uint32_t>(n, us);
}

void testEmptyAndInvalidInput()
{
    // 空視窗、週期 0、trackMul 0 都不可以推進狀態或除 0；原本 lateN／mtpUs.size() 會變 NaN 並把基準清成 0。
    TrackPhaseLockState st;
    st.warm = 20;
    st.mode = 0;
    st.phaseNs = 1234;
    st.lastGoodNs = 1000;
    st.prevMtpUs = 47300;
    st.lateSum = 1.5;
    st.lateN = 7;
    st.bigRun = 0;
    auto r = trackPhaseLockStep(st, {}, 6944444, 4, true);
    CHECK(!r.applyPhase && r.event.kind == TrackLockEventKind::None, "empty window does nothing");
    CHECK(st.mode == 0 && st.phaseNs == 1234 && st.lastGoodNs == 1000 && st.prevMtpUs == 47300,
          "empty window keeps phase state");
    CHECK(st.lateN == 7 && st.lateSum == 1.5 && st.warm == 20, "empty window keeps counters");
    r = trackPhaseLockStep(st, flatMtp(47300), 0, 4, false);
    CHECK(!r.applyPhase && st.phaseNs == 1234 && st.prevMtpUs == 47300 && st.lateN == 7, "zero period does nothing");
    r = trackPhaseLockStep(st, flatMtp(47300), 6944444, 0, false);
    CHECK(!r.applyPhase && st.phaseNs == 1234 && st.prevMtpUs == 47300 && st.lateN == 7, "zero trackMul does nothing");
    r = trackPhaseLockStep(st, flatMtp(47300), 2, 4, false);
    CHECK(!r.applyPhase && st.phaseNs == 1234 && st.prevMtpUs == 47300 && st.lateN == 7, "sub-sample period does nothing");
    CHECK(trackWrapNs(5, 0) == 0 && trackWrapNs(-5, 0) == 0, "wrap with zero period returns zero");
    const std::vector<uint32_t> one = {41000};
    CHECK(trackPctUs(one, 0.5) == 41000 && trackPctUs(one, -1.0) == 41000 && trackPctUs(one, 2.0) == 41000,
          "pct clamps p and handles one sample");
}

void testStateMachine()
{
    const uint64_t periodNs = 6944444;
    const int64_t T = static_cast<int64_t>(periodNs) / 4;
    // 1) 搜尋 → 邊界 → 候選點 0 驗證通過
    {
        TrackPhaseLockState st;
        st.warm = 20;
        auto r = trackPhaseLockStep(st, flatMtp(47300), periodNs, 4, false);
        CHECK(r.applyPhase && r.event.kind == TrackLockEventKind::None && st.mode == 0 && st.phaseNs == 250000, "search steps 0.25 ms");
        // 這時 lastGood=0、phase=0.25 ms；再送低水位後 boundary（跳 T 左右）
        r = trackPhaseLockStep(st, flatMtp(47300), periodNs, 4, false);
        CHECK(st.phaseNs == 500000 && st.lastGoodNs == 250000, "second search step");
        const uint32_t prevBase = st.prevMtpUs;
        const int64_t lastGood = st.lastGoodNs;
        r = trackPhaseLockStep(st, flatMtp(prevBase + static_cast<uint32_t>(T / 1000)), periodNs, 4, false);
        CHECK(st.mode == 2 && st.settle == 1 && r.event.kind == TrackLockEventKind::None, "sample edge starts candidate 0");
        CHECK(st.phaseNs == trackWrapNs(lastGood - T / 6, T), "candidate 0 is lastGood - T/6");
        // 等一秒，再量到低水位
        (void)trackPhaseLockStep(st, flatMtp(48000), periodNs, 4, false);
        r = trackPhaseLockStep(st, flatMtp(47800), periodNs, 4, false);
        CHECK(r.event.kind == TrackLockEventKind::Locked && st.mode == 1 && st.locks == 1, "candidate 0 verified low");
        CHECK(r.event.candMtpUs[0] == 47800 && r.event.candMtpUs[1] == 0xffffffffu, "locked event carries candidate MTPs");
        CHECK(r.event.candPhaseNs[0] == st.phaseNs && r.event.candTried == 1, "lock log basis phase/count");
    }
    // 2) 候選點 0 太高 → 換候選點 1 → 通過
    {
        TrackPhaseLockState st;
        st.warm = 20;
        st.mode = 0;
        st.phaseNs = 0;
        st.lastGoodNs = 0;
        st.prevMtpUs = 47300;
        // 大跳動（P）不可以觸發鎖定，相位與基準都不動
        auto r = trackPhaseLockStep(st, flatMtp(55700), periodNs, 4, false);
        CHECK(st.mode == 0 && st.phaseNs == 0 && st.prevMtpUs == 47300 && r.event.kind == TrackLockEventKind::None, "frame-late jump ignored");
        // 接下來低水位回來，繼續搜尋一步
        r = trackPhaseLockStep(st, flatMtp(47300), periodNs, 4, false);
        CHECK(st.mode == 0 && st.phaseNs == 250000 && st.lastGoodNs == 0, "search resumes after frame-late jump");
        // 直接由搜尋觸發邊界（lastGood=0），候選 0 量到高
        st.prevMtpUs = 47300;
        (void)trackPhaseLockStep(st, flatMtp(47300 + static_cast<uint32_t>(T / 1000)), periodNs, 4, false);
        CHECK(st.mode == 2 && st.candIdx == 0, "candidate 0 trial");
        (void)trackPhaseLockStep(st, flatMtp(48000), periodNs, 4, false);  // settle
        r = trackPhaseLockStep(st, flatMtp(49600), periodNs, 4, false);
        CHECK(r.event.kind == TrackLockEventKind::CandidateFailed && st.candIdx == 1 && st.mode == 2, "candidate 0 rejected -> candidate 1");
        CHECK(r.event.candTried == 1 && st.candMtpUs[0] == 49600, "candidate 0 MTP kept");
        (void)trackPhaseLockStep(st, flatMtp(48000), periodNs, 4, false);  // settle
        r = trackPhaseLockStep(st, flatMtp(47600), periodNs, 4, false);
        CHECK(r.event.kind == TrackLockEventKind::Locked && r.event.candIdx == 1 && r.event.candTried == 2 && st.mode == 1,
              "candidate 1 verified low");
        CHECK(r.event.candMtpUs[0] == 49600 && r.event.candMtpUs[1] == 47600 && r.event.candMtpUs[2] == 0xffffffffu,
              "lock log lists tried and untried candidates");
    }
    // 3) 三個候選點都太高 → 有上限地停在最低的那一點，不再立刻重找
    {
        TrackPhaseLockState st;
        st.warm = 20;
        st.mode = 0;
        st.phaseNs = 0;
        st.lastGoodNs = 0;
        st.prevMtpUs = 47300;
        (void)trackPhaseLockStep(st, flatMtp(47300 + static_cast<uint32_t>(T / 1000)), periodNs, 4, false);
        int fails = 0;
        int lockedOrFail = 0;
        uint32_t seen[3] = {};
        for (int i = 0; i < 3; i++) {
            (void)trackPhaseLockStep(st, flatMtp(51000), periodNs, 4, false);  // settle
            const auto r = trackPhaseLockStep(st, flatMtp(51000 + static_cast<uint32_t>(i * 100)), periodNs, 4, false);
            if (r.event.kind == TrackLockEventKind::CandidateFailed) {
                fails++;
            }
            else if (r.event.kind == TrackLockEventKind::LockFailed) {
                lockedOrFail++;
                CHECK(r.event.candTried == 3 && st.mode == 1 && st.locks == 1, "all candidates failed -> hold lowest");
                CHECK(r.event.lockedMtpUs == 51000 && r.event.candIdx == 0, "lowest MTP candidate chosen");
                for (int k = 0; k < 3; k++) {
                    seen[k] = r.event.candMtpUs[k];
                }
            }
        }
        CHECK(fails == 2 && lockedOrFail == 1, "bounded 3 candidates then stop");
        CHECK(seen[0] == 51000 && seen[1] == 51100 && seen[2] == 51200, "candidate MTPs recorded");
        // 維持中同一水準（不超過最低＋T/2）不會連續重找
        for (int i = 0; i < 4; i++) {
            const auto r = trackPhaseLockStep(st, flatMtp(51000), periodNs, 4, false);
            CHECK(r.event.kind == TrackLockEventKind::None && st.mode == 1, "holds without oscillating");
        }
    }
    // 4) 影片晚一格：短暫的（1～2 秒）不動基準、不鎖；固定晚一格（連 3 秒）就換基準，繼續找得到樣本邊界
    {
        TrackPhaseLockState st;
        st.warm = 20;
        st.phaseNs = 500000;
        st.lastGoodNs = 250000;
        st.prevMtpUs = 47300;
        for (int i = 0; i < 2; i++) {
            const auto r = trackPhaseLockStep(st, flatMtp(55700), periodNs, 4, false);
            CHECK(st.mode == 0 && st.phaseNs == 500000 && st.prevMtpUs == 47300 && r.event.kind == TrackLockEventKind::None,
                  "short frame-late burst does not move the search baseline");
        }
        trackPhaseLockStep(st, flatMtp(47100), periodNs, 4, false);  // 回來了：重新計數、照常往後掃
        CHECK(st.bigRun == 0 && st.phaseNs == 750000 && st.prevMtpUs == 47100, "search resumes after a short burst");
        for (int i = 0; i < 3; i++) {
            const auto r = trackPhaseLockStep(st, flatMtp(55700), periodNs, 4, false);
            CHECK(st.mode == 0 && r.event.kind == TrackLockEventKind::None, "a whole frame late never counts as a sample edge");
        }
        CHECK(st.prevMtpUs == 55700, "a lasting frame-late level becomes the new baseline");
        trackPhaseLockStep(st, flatMtp(55500), periodNs, 4, false);
        trackPhaseLockStep(st, flatMtp(57100), periodNs, 4, false);  // 高了約一個 T：這才是樣本邊界
        CHECK(st.mode == 2, "the sample edge is still found at the late level");
    }
    // 4b) T 放得下 2 ms 的更新率照舊退 2 ms（90 Hz：T＝2.78 ms）；120、144 Hz 退 T/6
    CHECK(trackCandidateRetreatNs(2777777, 0) == 2000000 && trackCandidateRetreatNs(2083333, 0) == 2083333 / 6 &&
              trackCandidateRetreatNs(1736111, 0) == 1736111 / 6,
          "retreat keeps 2 ms where it fits");
    // 5) 維持中高於基準 3 秒才重找（原本行為）
    {
        TrackPhaseLockState st;
        st.warm = 20;
        st.mode = 1;
        st.phaseNs = 1000000;
        st.prevMtpUs = 48000;
        auto r = trackPhaseLockStep(st, flatMtp(50000), periodNs, 4, false);
        CHECK(r.event.kind == TrackLockEventKind::None && st.clean == 1, "hold clean 1");
        r = trackPhaseLockStep(st, flatMtp(50000), periodNs, 4, false);
        CHECK(r.event.kind == TrackLockEventKind::None && st.clean == 2, "hold clean 2");
        r = trackPhaseLockStep(st, flatMtp(50000), periodNs, 4, false);
        CHECK(r.event.kind == TrackLockEventKind::AboveRelock && st.mode == 0 && st.backoffs == 1, "hold relocks on 3rd high second");
    }
}

struct SimStats {
    int sessions = 0;
    int locked = 0;
    int high = 0;
    int low = 0;
    int failed = 0;
    double avgTried = 0.0;
    double avgLate = 0.0;
    double lateEven = 0.0, lateOdd = 0.0;
    int cntEven = 0, cntOdd = 0;
};

// 固定在 phaseMs 送樣本 10 秒，量「用到前一筆樣本」的比例（不看影片晚一格）。
double measureLockedLate(const SimConfig& c, double phaseMs, double startSecMs, uint64_t seed)
{
    Rng rng(seed);
    SimConfig m = c;
    m.frameLatch = false;
    // 量測時把鎖定當時的等效相位固定住，避免 10 秒的漂移把不同候選點轉到不同的邊界；漂移造成的滑動交給維持期的重找。
    m.hostOffsetMs = c.hostOffsetMs + startSecMs * c.driftPpm * 1e-6;
    m.driftPpm = 0.0;
    double sum = 0.0;
    for (int sec = 0; sec < 10; sec++) {
        double lf = 0.0;
        (void)simWindow(m, static_cast<int64_t>(std::llround(phaseMs * 1e6)), startSecMs + sec * 1000.0, rng, &lf);
        sum += lf;
    }
    return sum / 10.0;
}

SimStats runOldSim(int sessions, bool frameLatch, double P, int mul, uint64_t seedBase)
{
    SimStats s;
    s.sessions = sessions;
    for (int i = 0; i < sessions; i++) {
        Rng meta(seedBase + static_cast<uint64_t>(i) * 17 + 3);
        SimConfig c;
        c.periodMs = P;
        c.mul = mul;
        c.driftPpm = meta.range(-10.0, 10.0);
        c.hostOffsetMs = meta.range(0.0, P);
        c.baseMs = 46.30;
        c.frameLatch = frameLatch;
        // 一部分場次管線有餘裕（低群），一部分貼著顯示格點邊界（隨 jitter 翻成整秒晚一格）。
        c.frameSlackMs = i % 2 == 0 ? meta.range(1.0, 1.5) : meta.range(0.80, 0.90);
        c.seed = seedBase + static_cast<uint64_t>(i) * 101 + 7;
        const LockRecord r = runLegacySession(c);
        if (!r.got) {
            continue;
        }
        s.locked++;
        if (r.high) {
            s.high++;
        }
        else {
            s.low++;
            const double lf = measureLockedLate(c, r.phaseMs, r.lockSecMs, c.seed ^ 0x55aa);
            s.avgLate += lf;
            if (i % 2 == 0) {
                s.lateEven += lf;
                s.cntEven++;
            }
            else {
                s.lateOdd += lf;
                s.cntOdd++;
            }
        }
    }
    return s;
}

SimStats runNewSim(int sessions, bool frameLatch, double P, int mul, uint64_t seedBase)
{
    SimStats s;
    s.sessions = sessions;
    for (int i = 0; i < sessions; i++) {
        Rng meta(seedBase + static_cast<uint64_t>(i) * 17 + 3);
        SimConfig c;
        c.periodMs = P;
        c.mul = mul;
        c.driftPpm = meta.range(-10.0, 10.0);
        c.hostOffsetMs = meta.range(0.0, P);
        c.baseMs = 46.30;
        c.frameLatch = frameLatch;
        c.frameSlackMs = i % 2 == 0 ? meta.range(1.0, 1.5) : meta.range(0.80, 0.90);
        c.seed = seedBase + static_cast<uint64_t>(i) * 101 + 7;
        int events = 0;
        const LockRecord r = runNewSession(c, 120, &events);
        if (!r.got) {
            continue;
        }
        if (r.high) {
            s.failed++;
        }
        else {
            s.locked++;
            s.low++;
            s.avgTried += r.tried;
            const double lf = measureLockedLate(c, r.phaseMs, r.lockSecMs, c.seed ^ 0x55aa);
            s.avgLate += lf;
            if (i % 2 == 0) {
                s.lateEven += lf;
                s.cntEven++;
            }
            else {
                s.lateOdd += lf;
                s.cntOdd++;
            }
        }
    }
    return s;
}

void testSimulation()
{
    // 1) 只照題目列出的因素（主機每 6.94 ms 取姿態、client 每 1.74 ms 送、jitter 0.2～1.5 ms、時鐘漂移）：
    //    舊規則只會鎖到低群（約 base+T）；不會出現 base+P 的高群。
    const double P144 = 1000.0 / 144.0;
    SimStats oldPoseOnly = runOldSim(300, false, P144, 4, 1000);
    std::printf("sim pose-only old: sessions=%d locked=%d low=%d high=%d\n", oldPoseOnly.sessions, oldPoseOnly.locked,
                oldPoseOnly.low, oldPoseOnly.high);
    CHECK(oldPoseOnly.low > 0 && oldPoseOnly.high == 0, "pose-only host sampling reproduces only the low group");

    // 2) 加上影片晚一格顯示（終端顯示格點）後，舊規則會把約一個 P 的 p50 跳動也當成樣本邊界而鎖到高群。
    SimStats oldLatch = runOldSim(300, true, P144, 4, 2000);
    std::printf("sim frame-latch old: even=%.1f%%(%d) odd=%.1f%%(%d)\n", oldLatch.cntEven ? 100.0 * oldLatch.lateEven / oldLatch.cntEven : 0.0,
                oldLatch.cntEven, oldLatch.cntOdd ? 100.0 * oldLatch.lateOdd / oldLatch.cntOdd : 0.0, oldLatch.cntOdd);
    std::printf("sim frame-latch old: sessions=%d locked=%d low=%d high=%d avgLate=%.1f%%\n", oldLatch.sessions,
                oldLatch.locked, oldLatch.low, oldLatch.high,
                oldLatch.low ? 100.0 * oldLatch.avgLate / oldLatch.low : 0.0);
    CHECK(oldLatch.low > 0 && oldLatch.high > 0, "frame-latch model reproduces both low and high clusters");

    // 3) 新規則：拒絕大跳動、驗證候選點（最多 3 點）。鎖定事件全部在低水位；無法確認的場次進 LockFailed 且不震盪。
    SimStats newLatch = runNewSim(300, true, P144, 4, 2000);
    std::printf("sim frame-latch new: even=%.1f%%(%d) odd=%.1f%%(%d)\n", newLatch.cntEven ? 100.0 * newLatch.lateEven / newLatch.cntEven : 0.0,
                newLatch.cntEven, newLatch.cntOdd ? 100.0 * newLatch.lateOdd / newLatch.cntOdd : 0.0, newLatch.cntOdd);
    std::printf("sim frame-latch new: sessions=%d low=%d failed=%d avgTried=%.2f avgLate=%.1f%%\n", newLatch.sessions,
                newLatch.low, newLatch.failed, newLatch.locked ? newLatch.avgTried / newLatch.locked : 0.0,
                newLatch.low ? 100.0 * newLatch.avgLate / newLatch.low : 0.0);
    CHECK(newLatch.low > 0 && newLatch.high == 0 && newLatch.failed < newLatch.sessions / 4,
          "new rule locks low group and only rarely exhausts its bounded retries");
    // 同一個「影片有餘裕」的管線子集合（偶數場次）比起來，新規則的晚到比例不比舊版差。
    if (newLatch.cntEven && oldLatch.cntEven) {
        const double newEvenLate = newLatch.lateEven / newLatch.cntEven;
        const double oldEvenLate = oldLatch.lateEven / oldLatch.cntEven;
        std::printf("sim frame-latch even-only late: old=%.1f%% new=%.1f%%\n", 100.0 * oldEvenLate, 100.0 * newEvenLate);
        CHECK(newEvenLate <= oldEvenLate + 0.01, "144 Hz new lock does not increase late-sample rate");
    }

    // 4) 90 / 120 / 144 Hz 的純取樣模型都還能正常鎖定在低群
    for (const double hz : {90.0, 120.0, 144.0}) {
        const double P = 1000.0 / hz;
        SimStats oldRate = runOldSim(120, false, P, 4, 3000 + static_cast<uint64_t>(hz));
        SimStats newRate = runNewSim(120, false, P, 4, 3000 + static_cast<uint64_t>(hz));
        std::printf("rate %.0f Hz pose-only: old locked=%d low=%d late=%.1f%% | new locked=%d low=%d failed=%d "
                    "avgTried=%.2f late=%.1f%%\n",
                    hz, oldRate.locked, oldRate.low, oldRate.low ? 100.0 * oldRate.avgLate / oldRate.low : 0.0,
                    newRate.locked, newRate.low, newRate.failed,
                    newRate.locked ? newRate.avgTried / newRate.locked : 0.0,
                    newRate.low ? 100.0 * newRate.avgLate / newRate.low : 0.0);
        CHECK(newRate.locked >= static_cast<int>(0.75 * newRate.sessions), "new rule locks most sessions at %.0f Hz", hz);
        CHECK(newRate.failed == 0, "no failed verification in pose-only model at %.0f Hz", hz);
        if (newRate.low && oldRate.low) {
            CHECK(newRate.avgLate / newRate.low <= oldRate.avgLate / oldRate.low + 0.005,
                  "new rule does not increase late-sample rate at %.0f Hz", hz);
            CHECK(newRate.avgLate / newRate.low <= 0.25, "locked phase rarely jumps between two samples at %.0f Hz", hz);
        }
    }
}

}  // namespace

int main()
{
    testPureDecisions();
    testEmptyAndInvalidInput();
    testStateMachine();
    testSimulation();
    if (g_Fail == 0) {
        std::printf("track_phase_test: all checks passed\n");
        return 0;
    }
    std::printf("track_phase_test: %d check(s) FAILED\n", g_Fail);
    return 1;
}
