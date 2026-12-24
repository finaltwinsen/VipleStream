// §XFER-IMPACT：串流中傳檔前 30 秒、傳檔中、結束後 30 秒的平均 RTT 與碼率（2026-12-24）。
// 只做時間窗與平均值，不依賴 Qt／SDL／網路；單元測試在 moonlight-qt/tests/xfer_impact。
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace xferimpact {

constexpr uint64_t kWindowMs = 30000ull;
constexpr uint64_t kHistoryKeepMs = 31000ull;

struct Sample {
    uint64_t atMs = 0;
    double rttMs = -1.0;       // <=0 或非有限值＝這個 tick 沒有 RTT 樣本
    double bitrateMbps = -1.0; // <0 或非有限值＝這個 tick 沒有碼率樣本
};

struct Summary {
    uint32_t samples = 0;
    uint32_t rttSamples = 0;
    uint32_t bitrateSamples = 0;
    double avgRttMs = 0.0;
    double avgBitrateMbps = 0.0;
};

struct Result {
    Summary before;
    Summary during;
    Summary after;
    uint64_t duringMs = 0;
};

class Tracker
{
public:
    enum class State {
        Idle,
        Measuring,
        After,
        Done,
    };

    bool hasTransfer() const { return m_State != State::Idle; }
    bool finished() const { return m_State == State::Done; }

    // 一場只量第一次傳輸；第二次以後（或已完成後）忽略，維持每場最多一行。
    void onTransferStart(uint64_t nowMs)
    {
        if (m_State != State::Idle) {
            return;
        }
        m_StartMs = nowMs;
        m_FinishMs = 0;
        m_Before.clear();
        m_During.clear();
        m_After.clear();
        for (const Sample& s : m_History) {
            if (s.atMs <= nowMs && nowMs - s.atMs <= kWindowMs) {
                m_Before.push_back(s);
            }
        }
        m_History.clear();
        m_State = State::Measuring;
    }

    void onTransferFinish(uint64_t nowMs)
    {
        if (m_State != State::Measuring) {
            return;
        }
        m_FinishMs = nowMs > m_StartMs ? nowMs : m_StartMs;
        m_State = State::After;
    }

    // 每秒採樣一次。回 true 表示這一筆完成了「結束後 30 秒」，*out 是整份結果。
    bool onSample(uint64_t nowMs, double rttMs, double bitrateMbps, Result* out)
    {
        Sample sample;
        sample.atMs = nowMs;
        sample.rttMs = rttMs;
        sample.bitrateMbps = bitrateMbps;

        switch (m_State) {
        case State::Idle:
            m_History.push_back(sample);
            pruneHistory(nowMs);
            return false;
        case State::Measuring:
            if (nowMs >= m_StartMs) {
                m_During.push_back(sample);
            }
            return false;
        case State::After:
            if (nowMs <= m_FinishMs) {
                if (nowMs >= m_StartMs) {
                    m_During.push_back(sample);
                }
                return false;
            }
            if (nowMs - m_FinishMs >= kWindowMs) {
                finalize(out);
                return true;
            }
            m_After.push_back(sample);
            return false;
        case State::Done:
            return false;
        }
        return false;
    }

    // 串流在結束後 30 秒滿之前就收了（或傳輸還沒結束）：用目前樣本收尾並回一行。
    bool flush(uint64_t nowMs, Result* out)
    {
        if (m_State == State::Measuring) {
            m_FinishMs = nowMs > m_StartMs ? nowMs : m_StartMs;
            m_State = State::After;
            finalize(out);
            return true;
        }
        if (m_State == State::After) {
            finalize(out);
            return true;
        }
        return false;
    }

private:
    void pruneHistory(uint64_t nowMs)
    {
        const uint64_t cutoff = nowMs > kHistoryKeepMs ? nowMs - kHistoryKeepMs : 0;
        size_t drop = 0;
        while (drop < m_History.size() && m_History[drop].atMs < cutoff) {
            ++drop;
        }
        if (drop > 0) {
            m_History.erase(m_History.begin(), m_History.begin() + static_cast<std::ptrdiff_t>(drop));
        }
        // 防止異常密集呼叫讓歷史無限長（正常每秒一筆，31 筆內）
        if (m_History.size() > 64) {
            m_History.erase(m_History.begin(), m_History.end() - 64);
        }
    }

    static Summary summarize(const std::vector<Sample>& v)
    {
        Summary s;
        s.samples = static_cast<uint32_t>(v.size());
        double rttSum = 0.0;
        double mbpsSum = 0.0;
        for (const Sample& x : v) {
            if (std::isfinite(x.rttMs) && x.rttMs > 0.0) {
                rttSum += x.rttMs;
                ++s.rttSamples;
            }
            if (std::isfinite(x.bitrateMbps) && x.bitrateMbps >= 0.0) {
                mbpsSum += x.bitrateMbps;
                ++s.bitrateSamples;
            }
        }
        if (s.rttSamples > 0) {
            s.avgRttMs = rttSum / static_cast<double>(s.rttSamples);
        }
        if (s.bitrateSamples > 0) {
            s.avgBitrateMbps = mbpsSum / static_cast<double>(s.bitrateSamples);
        }
        return s;
    }

    void finalize(Result* out)
    {
        Result r;
        r.before = summarize(m_Before);
        r.during = summarize(m_During);
        r.after = summarize(m_After);
        r.duringMs = m_FinishMs > m_StartMs ? m_FinishMs - m_StartMs : 0;
        if (out != nullptr) {
            *out = r;
        }
        m_Before.clear();
        m_During.clear();
        m_After.clear();
        m_History.clear();
        m_State = State::Done;
    }

    State m_State = State::Idle;
    uint64_t m_StartMs = 0;
    uint64_t m_FinishMs = 0;
    std::vector<Sample> m_History;
    std::vector<Sample> m_Before;
    std::vector<Sample> m_During;
    std::vector<Sample> m_After;
};

inline std::string formatLine(const Result& r)
{
    auto summarize = [](const Summary& s, char* buf, size_t size) {
        char rtt[32];
        char mbps[32];
        if (s.rttSamples == 0) {
            std::snprintf(rtt, sizeof(rtt), "n/a");
        }
        else {
            std::snprintf(rtt, sizeof(rtt), "%.1f", s.avgRttMs);
        }
        if (s.bitrateSamples == 0) {
            std::snprintf(mbps, sizeof(mbps), "n/a");
        }
        else {
            std::snprintf(mbps, sizeof(mbps), "%.2f", s.avgBitrateMbps);
        }
        std::snprintf(buf, size, "n=%u rttMs=%s mbps=%s", s.samples, rtt, mbps);
    };
    char before[96];
    char during[96];
    char after[96];
    summarize(r.before, before, sizeof(before));
    summarize(r.during, during, sizeof(during));
    summarize(r.after, after, sizeof(after));
    char out[384];
    std::snprintf(out, sizeof(out),
                  "[VIPLE-XFER-IMPACT] before[%s] during[%s ms=%llu] after[%s]",
                  before, during, static_cast<unsigned long long>(r.duringMs), after);
    return std::string(out);
}

}  // namespace xferimpact
