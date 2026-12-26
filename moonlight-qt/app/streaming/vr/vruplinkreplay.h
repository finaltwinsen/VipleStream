/**
 * @file streaming/vr/vruplinkreplay.h
 * @brief §VR-UPLINK-REPLAY（2026-12-26）：把量到的外地線路外插長度序列變成追蹤樣本的放行時刻（開發用，純標頭）。
 *
 * 外地線路每張畫面的外插長度一直在變（約 70～190 ms），頭部位置跟著抖；上行停頓時外插撞到上限、樣本補到後一次跳回。
 * 這裡把實際量到的序列減去該段最小外插長度，只留下「額外樣本年齡」，令
 *   R(τ) = τ − age(τ)
 * 表示在 τ 這一刻已經送達的最新樣本時刻；樣本時刻 s 最早在 R(now − D) ≥ s 時放行。
 * 減去最小值是因為區網重播時樣本從本地時鐘 0 開始，原本固定的最低延遲由參數的固定延遲 D 取代。
 * 不能 include Sunshine 的測試資料，所以兩段 k_wan_a／k_wan_b 的數字原樣抄在下面，另有測試逐列比對兩邊。
 *
 * 本檔不依賴 Qt／SDL／OpenXR，單元測試：moonlight-qt/tests/vr_uplink_replay。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string_view>
#include <utility>
#include <vector>

namespace vr_uplink_replay {

struct Row {
    int32_t t_us;        // 相對第一張畫面的顯示時刻（us）
    int32_t extrap_us;   // 那張畫面用的樣本外插長度（us）
};

// 外地線路，第一段（數字原樣抄自 Sunshine/tests/unit/vr_head_replay_data.h）
inline constexpr Row k_wan_a[] = {
    {0, 82436}, {13067, 85879}, {26978, 75506}, {40978, 84173}, {54889, 98079}, {68511, 80682},
    {82044, 94575}, {96044, 92837}, {110133, 84148}, {124178, 77183}, {137978, 91052}, {152133, 87550},
    {165756, 77163}, {179411, 89302}, {193600, 78872}, {207267, 80615}, {221444, 92762}, {235144, 91036},
    {248922, 87538}, {263156, 101254}, {276689, 109568}, {290933, 123813}, {304722, 137602}, {318611, 151491},
    {332378, 165257}, {346811, 179691}, {360378, 89321}, {374256, 103080}, {388233, 78879}, {402244, 78954},
    {415956, 89326}, {429867, 103145}, {443711, 116990}, {458044, 131323}, {471689, 144967}, {485500, 158779},
    {499122, 172401}, {513311, 186590}, {526944, 80590}, {541300, 87511}, {555078, 76960}, {568656, 90836},
    {582244, 101056}, {596344, 89023}, {610111, 97550}, {624589, 85452}, {638167, 78449}, {651722, 90480},
    {665722, 74851}, {679522, 85176}, {693211, 100000}, {707022, 95489}, {720767, 78137}, {734589, 88417},
    {748100, 102028}, {762389, 86577}, {775822, 96939}, {790067, 77763}, {803611, 81159}, {817456, 88041},
    {830867, 82780}, {845044, 75785}, {858911, 89620}, {872633, 79187}, {886556, 86022}, {900144, 100000},
    {914289, 106796}, {928222, 118982}, {941933, 84289}, {956344, 77318}, {970200, 91219}, {983778, 79041},
    {997900, 79051}, {1011722, 85963}, {1025533, 84233}, {1039656, 92909}, {1053578, 92892}, {1067400, 89471},
    {1080844, 79004}, {1094978, 85780}, {1108900, 80713}, {1123078, 82462},
  
};

// 外地線路，第二段（數字原樣抄自 Sunshine/tests/unit/vr_head_replay_data.h）
inline constexpr Row k_wan_b[] = {
    {0, 78345}, {13889, 73207}, {27856, 78153}, {41889, 87062}, {55611, 73053}, {69222, 86755},
    {83600, 83009}, {97589, 84840}, {111189, 98941}, {125078, 76617}, {139256, 73250}, {152633, 79698},
    {166878, 74639}, {180633, 71055}, {194789, 83595}, {208444, 85249}, {222211, 74657}, {236367, 81424},
    {250200, 74353}, {264044, 80965}, {278100, 93683}, {292089, 79796}, {305956, 76529}, {319744, 85357},
    {333222, 93695}, {347311, 82146}, {361267, 84654}, {375322, 77841}, {388989, 85164}, {402733, 71704},
    {416856, 85413}, {430511, 85248}, {444522, 98997}, {458400, 113160}, {472544, 127305}, {486433, 141194},
    {500422, 73113}, {514300, 81473}, {528133, 71035}, {541856, 69859}, {555722, 83923}, {569667, 97090},
    {583756, 110940}, {597244, 124429}, {611800, 138984}, {625444, 152629}, {639578, 80568}, {653089, 81477},
    {667200, 95979}, {680778, 85070}, {694800, 82201}, {708556, 83187}, {722544, 91854}, {736411, 71669},
    {750656, 77725}, {764411, 92726}, {778500, 105640}, {792356, 119496}, {806367, 133507}, {819933, 147074},
    {833833, 160974}, {847667, 174807}, {861911, 78578}, {875489, 86792}, {889744, 72583}, {903267, 70523},
    {917122, 74093}, {930933, 76606}, {945356, 73045}, {959044, 86526}, {973144, 93908}, {986411, 92029},
    {1000511, 105648}, {1014267, 69184}, {1028633, 81022}, {1042067, 93739}, {1055967, 89607}, {1070022, 98751},
    {1083733, 92270}, {1097300, 69180}, {1111433, 83295}, {1125067, 81500}, {1139322, 74720}, {1152633, 81282},
    {1166789, 95690}, {1180411, 109177}, {1194611, 123377}, {1208222, 136989},
  
};

enum class Sequence { A, B };

inline constexpr int kDefaultDelayMs = 40;
inline constexpr int kMaxDelayMs = 40;

struct Config {
    Sequence sequence = Sequence::A;
    int delayMs = kDefaultDelayMs;
};

// 命令列的形式 <a|b>[:<固定延遲 ms>]；延遲 0～40，省略＝40。只收小寫 a／b 與十進位數字，
// 格式不對就回 false（呼叫端負責 showError，不可以默默當成沒設）。
inline bool parseSpec(std::string_view spec, Config* out)
{
    if (spec.empty()) {
        return false;
    }
    Sequence sequence;
    if (spec[0] == 'a') {
        sequence = Sequence::A;
    }
    else if (spec[0] == 'b') {
        sequence = Sequence::B;
    }
    else {
        return false;
    }
    int delayMs = kDefaultDelayMs;
    if (spec.size() > 1) {
        if (spec[1] != ':') {
            return false;
        }
        if (spec.size() == 2) {
            return false;
        }
        int value = 0;
        int digits = 0;
        for (size_t i = 2; i < spec.size(); i++) {
            const char c = spec[i];
            if (c < '0' || c > '9' || ++digits > 3) {
                return false;
            }
            value = value * 10 + (c - '0');
            if (value > kMaxDelayMs) {
                return false;
            }
        }
        delayMs = value;
    }
    if (out) {
        out->sequence = sequence;
        out->delayMs = delayMs;
    }
    return true;
}

// 一個循環的放行時刻表：R 在相鄰列之間線性內插、不可倒退，接縫處也一樣。
// 循環週期取最後一列時刻再加平均幀距，這樣接回第一列時仍是一個正常幀距，不會有兩張畫面黏在同一時刻。
class Schedule {
public:
    explicit Schedule(Sequence sequence)
    {
        if (sequence == Sequence::A) {
            build(k_wan_a, sizeof(k_wan_a) / sizeof(k_wan_a[0]));
        }
        else {
            build(k_wan_b, sizeof(k_wan_b) / sizeof(k_wan_b[0]));
        }
    }

    template <size_t N>
    explicit Schedule(const Row (&rows)[N])
    {
        build(rows, N);
    }

    Schedule(const Row* rows, size_t count) { build(rows, count); }

    int64_t periodUs() const { return m_PeriodUs; }
    int64_t minExtrapUs() const { return m_MinExtrapUs; }
    size_t rowCount() const { return m_RowCount; }
    int64_t startUs() const { return m_Start0; }

    // R(τ)：τ 這一刻已經送達的最新樣本時刻（us）。τ<0 往開頭之前延伸成 m_Start0+τ，
    // 這樣固定延遲 D 之內不會提前放行樣本（零延遲表也一樣，s=0 要等到 now=D）。
    int64_t latestDeliveredUs(int64_t tauUs) const
    {
        if (m_RowCount == 0) {
            return tauUs;
        }
        if (tauUs <= 0) {
            return m_Start0 + tauUs;
        }
        const int64_t k = tauUs / m_PeriodUs;
        const int64_t phase = tauUs - k * m_PeriodUs;
        if (k == 0) {
            return eval(m_Times, m_R, phase);
        }
        return k * m_PeriodUs + eval(m_Times, m_RSteady, phase);
    }

    // d(τ)＝τ−R(τ)：τ 時刻的額外樣本年齡（us）；τ<0 沒有定義，回 0。
    int64_t extraAgeUs(int64_t tauUs) const
    {
        if (tauUs < 0) {
            return 0;
        }
        return tauUs - latestDeliveredUs(tauUs);
    }

    // 樣本時刻 s 最早可放行的本地時刻：最早讓 R(now−D) ≥ s 的 now。
    int64_t releaseTimeUs(int64_t sampleTimeUs, int64_t delayUs) const
    {
        if (m_RowCount == 0) {
            return sampleTimeUs + delayUs;
        }
        if (latestDeliveredUs(0) >= sampleTimeUs) {
            return delayUs;
        }
        int64_t lo = 0;
        int64_t hi = std::max<int64_t>(1, sampleTimeUs - m_Start0 + m_PeriodUs);
        while (latestDeliveredUs(hi) < sampleTimeUs) {
            lo = hi;
            hi *= 2;
        }
        while (lo < hi) {
            const int64_t mid = lo + (hi - lo) / 2;
            if (latestDeliveredUs(mid) >= sampleTimeUs) {
                hi = mid;
            }
            else {
                lo = mid + 1;
            }
        }
        return lo + delayUs;
    }

private:
    static int64_t eval(const std::vector<int64_t>& xs, const std::vector<int64_t>& ys, int64_t phase)
    {
        if (phase <= xs.front()) {
            return ys.front();
        }
        if (phase >= xs.back()) {
            return ys.back();
        }
        const auto it = std::upper_bound(xs.begin(), xs.end(), phase);
        const size_t j = static_cast<size_t>(it - xs.begin());
        const int64_t x0 = xs[j - 1], x1 = xs[j];
        const int64_t y0 = ys[j - 1], y1 = ys[j];
        if (y1 <= y0) {
            return y0;
        }
        const int64_t dx = x1 - x0;
        const int64_t dy = y1 - y0;
        const int64_t pos = phase - x0;
        return y0 + (dy * pos) / dx;
    }

    void build(const Row* rows, size_t count)
    {
        m_RowCount = count;
        if (count == 0) {
            m_PeriodUs = 1;
            return;
        }
        m_MinExtrapUs = rows[0].extrap_us;
        for (size_t i = 1; i < count; i++) {
            if (rows[i].extrap_us < m_MinExtrapUs) {
                m_MinExtrapUs = rows[i].extrap_us;
            }
        }
        const int64_t t0 = rows[0].t_us;
        std::vector<int64_t> times(count);
        std::vector<int64_t> rawR(count);
        for (size_t i = 0; i < count; i++) {
            const int64_t t = static_cast<int64_t>(rows[i].t_us) - t0;
            const int64_t age = static_cast<int64_t>(rows[i].extrap_us) - m_MinExtrapUs;
            times[i] = t;
            rawR[i] = t - age;
        }
        const int64_t lastT = times.back();
        const int64_t meanStep = count > 1 ? lastT / static_cast<int64_t>(count - 1) : 1;
        m_PeriodUs = lastT + std::max<int64_t>(1, meanStep);

        // 第一輪照原始 R；後續輪的開頭若會讓 R 倒退，開頭的 age 就由上一輪結尾接續（R 原地等，直到追上）。
        std::vector<int64_t> base(count);
        int64_t run = rawR[0];
        base[0] = run;
        for (size_t i = 1; i < count; i++) {
            run = (std::max)(run, rawR[i]);
            base[i] = run;
        }
        const int64_t endR = base.back();
        const int64_t steadyStart = (std::max)(rawR[0], endR - m_PeriodUs);
        m_Start0 = rawR[0];

        m_Times.clear();
        m_R.clear();
        m_RSteady.clear();
        m_Times.reserve(count + 1);
        m_R.reserve(count + 1);
        m_RSteady.reserve(count + 1);
        run = steadyStart;
        for (size_t i = 0; i < count; i++) {
            m_Times.push_back(times[i]);
            m_R.push_back(base[i]);
            run = (std::max)(run, rawR[i]);
            m_RSteady.push_back(run);
        }
        // 接縫：從最後一列到下一個循環的第一列。下一步的 R 至少是 endR，不能倒退。
        m_Times.push_back(m_PeriodUs);
        const int64_t seamR = m_PeriodUs + steadyStart;
        m_R.push_back((std::max)(endR, seamR));
        m_RSteady.push_back((std::max)(endR, seamR));
    }

    size_t m_RowCount = 0;
    int64_t m_MinExtrapUs = 0;
    int64_t m_PeriodUs = 1;
    int64_t m_Start0 = 0;
    std::vector<int64_t> m_Times;
    std::vector<int64_t> m_R;
    std::vector<int64_t> m_RSteady;
};

// 可測的待送佇列：push 依取樣時刻排隊，popReady 把 R(now−D) 已經追上的從最舊開始整批放行。
// 容量滿了把最舊的移到待放行清單，下一次 popReady 先送，不丟任何一筆；換場 clear。
template <typename T, size_t Capacity = 512>
class ReplayQueue {
public:
    struct Entry {
        T sample;
        int64_t sampleTimeUs;
    };

    ReplayQueue(const Schedule& schedule, int64_t delayUs) : m_Schedule(&schedule), m_DelayUs(delayUs) {}

    void push(const T& sample, int64_t sampleTimeUs)
    {
        static_assert(Capacity > 0, "queue capacity must be positive");
        if (m_Waiting.size() >= Capacity) {
            m_Forced.push_back(std::move(m_Waiting.front()));
            m_Waiting.pop_front();
        }
        m_Waiting.push_back(Entry{sample, sampleTimeUs});
    }

    // out 先清空；回傳這次附加了幾筆（強制放行的在前，接著是這拍已到齊的，維持 FIFO）
    size_t popReady(int64_t nowUs, std::vector<T>& out)
    {
        out.clear();
        const int64_t readyUs = m_Schedule->latestDeliveredUs(nowUs - m_DelayUs);
        for (Entry& e : m_Forced) {
            out.push_back(std::move(e.sample));
        }
        m_Forced.clear();
        while (!m_Waiting.empty() && m_Waiting.front().sampleTimeUs <= readyUs) {
            out.push_back(std::move(m_Waiting.front().sample));
            m_Waiting.pop_front();
        }
        return out.size();
    }

    void clear()
    {
        m_Waiting.clear();
        m_Forced.clear();
    }

    size_t waiting() const { return m_Waiting.size(); }
    size_t pending() const { return m_Waiting.size() + m_Forced.size(); }
    int64_t delayUs() const { return m_DelayUs; }

private:
    const Schedule* m_Schedule;
    int64_t m_DelayUs;
    std::deque<Entry> m_Waiting;
    std::deque<Entry> m_Forced;
};

}  // namespace vr_uplink_replay
