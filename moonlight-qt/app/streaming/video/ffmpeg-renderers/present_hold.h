// §PRESENT-HOLD：Vulkan 補幀場次量真幀與補幀各在螢幕上停留多久（量測專用，預設關閉）。
// 只做完成時刻差、分位數、比例與沒量到的張數，不依賴 Qt／SDL／Vulkan。
// 單元測試在 moonlight-qt/tests/present_hold。
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace presenthold {

enum class Kind : uint8_t {
    Real,
    Interp,
};

struct Summary {
    uint32_t realCount = 0;
    uint32_t interpCount = 0;
    double realP50Ms = 0.0;
    double realP95Ms = 0.0;
    double interpP50Ms = 0.0;
    double interpP95Ms = 0.0;
    double ratioP50 = 0.0;  // 真幀 p50 ÷ 補幀 p50
    double ratioP95 = 0.0;  // 真幀 p95 ÷ 補幀 p95
    bool hasRatio = false;
    uint32_t unmeasuredReal = 0;
    uint32_t unmeasuredInterp = 0;

    uint32_t unmeasuredTotal() const
    {
        return unmeasuredReal + unmeasuredInterp;
    }

    bool empty() const
    {
        return realCount == 0 && interpCount == 0 && unmeasuredTotal() == 0;
    }
};

class Tracker
{
public:
    // 兩次完成間隔超過 1 秒通常是暫停、最小化或裝置卡住，不當成停留時間樣本。
    static constexpr uint64_t kMaxGapUs = 1000000ull;

    // 在 present_wait 回報 present id 已完成（已呈現）時呼叫；nowUs 用同一個單調時鐘。
    // 相鄰兩次完成的差就是前一張停在螢幕上的時間，分到前一張的種類。
    void notePresented(uint64_t nowUs, Kind kind)
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        if (m_HaveLast) {
            if (nowUs > m_LastUs && nowUs - m_LastUs <= kMaxGapUs) {
                const double gapMs = static_cast<double>(nowUs - m_LastUs) / 1000.0;
                if (m_LastKind == Kind::Real) {
                    m_RealMs.push_back(gapMs);
                }
                else {
                    m_InterpMs.push_back(gapMs);
                }
            }
            else {
                // 空檔太長或時刻沒有前進：上一張的停留時間算不出來。
                bumpUnmeasured(m_LastKind);
            }
        }
        m_LastUs = nowUs;
        m_LastKind = kind;
        m_HaveLast = true;
    }

    // 這張有送 present 卻量不到停留時間（送出失敗、wait 失敗、重啟前還在等）。
    void noteUnmeasured(Kind kind, uint32_t count = 1)
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        for (uint32_t i = 0; i < count; ++i) {
            bumpUnmeasured(kind);
        }
    }

    // 取出自上次呼叫以來的樣本與沒量到的張數並清空；
    // 上一筆完成時刻留著，跨視窗的第一個間隔仍算。
    Summary takeWindow()
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        Summary s;
        s.realCount = static_cast<uint32_t>(m_RealMs.size());
        s.interpCount = static_cast<uint32_t>(m_InterpMs.size());
        if (!m_RealMs.empty()) {
            std::sort(m_RealMs.begin(), m_RealMs.end());
            s.realP50Ms = percentile(m_RealMs, 0.50);
            s.realP95Ms = percentile(m_RealMs, 0.95);
        }
        if (!m_InterpMs.empty()) {
            std::sort(m_InterpMs.begin(), m_InterpMs.end());
            s.interpP50Ms = percentile(m_InterpMs, 0.50);
            s.interpP95Ms = percentile(m_InterpMs, 0.95);
        }
        if (s.realCount > 0 && s.interpCount > 0 &&
                s.interpP50Ms > 0.0 && s.interpP95Ms > 0.0) {
            s.ratioP50 = s.realP50Ms / s.interpP50Ms;
            s.ratioP95 = s.realP95Ms / s.interpP95Ms;
            s.hasRatio = true;
        }
        s.unmeasuredReal = m_UnmeasuredReal;
        s.unmeasuredInterp = m_UnmeasuredInterp;
        m_RealMs.clear();
        m_InterpMs.clear();
        m_UnmeasuredReal = 0;
        m_UnmeasuredInterp = 0;
        return s;
    }

    // 換 swapchain／停止追蹤時清掉所有狀態（含上一筆完成時刻）。
    void reset()
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        m_RealMs.clear();
        m_InterpMs.clear();
        m_UnmeasuredReal = 0;
        m_UnmeasuredInterp = 0;
        m_HaveLast = false;
        m_LastUs = 0;
        m_LastKind = Kind::Real;
    }

private:
    void bumpUnmeasured(Kind kind)
    {
        if (kind == Kind::Real) {
            ++m_UnmeasuredReal;
        }
        else {
            ++m_UnmeasuredInterp;
        }
    }

    static double percentile(const std::vector<double>& sorted, double q)
    {
        if (sorted.empty()) {
            return 0.0;
        }
        const double pos = q * static_cast<double>(sorted.size() - 1);
        size_t idx = static_cast<size_t>(pos + 0.5);
        if (idx >= sorted.size()) {
            idx = sorted.size() - 1;
        }
        return sorted[idx];
    }

    std::mutex m_Mutex;
    bool m_HaveLast = false;
    uint64_t m_LastUs = 0;
    Kind m_LastKind = Kind::Real;
    std::vector<double> m_RealMs;
    std::vector<double> m_InterpMs;
    uint32_t m_UnmeasuredReal = 0;
    uint32_t m_UnmeasuredInterp = 0;
};

inline std::string formatLine(const Summary& s)
{
    char realBuf[96];
    char interpBuf[96];
    char ratioBuf[96];
    auto fmtSide = [](char* buf, size_t size, uint32_t n, double p50, double p95) {
        if (n == 0) {
            std::snprintf(buf, size, "n=0 p50=n/a p95=n/a");
        }
        else {
            std::snprintf(buf, size, "n=%u p50=%.2f p95=%.2f ms", n, p50, p95);
        }
    };
    fmtSide(realBuf, sizeof(realBuf), s.realCount, s.realP50Ms, s.realP95Ms);
    fmtSide(interpBuf, sizeof(interpBuf), s.interpCount, s.interpP50Ms, s.interpP95Ms);
    if (s.hasRatio) {
        std::snprintf(ratioBuf, sizeof(ratioBuf),
                      "real/interp p50=%.2f p95=%.2f", s.ratioP50, s.ratioP95);
    }
    else {
        std::snprintf(ratioBuf, sizeof(ratioBuf), "real/interp p50=n/a p95=n/a");
    }
    char out[512];
    std::snprintf(out, sizeof(out),
                  "[VIPLE-PRESENT-HOLD] 10s: real %s | interp %s | ratio %s | "
                  "unmeasured real=%u interp=%u total=%u",
                  realBuf, interpBuf, ratioBuf,
                  s.unmeasuredReal, s.unmeasuredInterp, s.unmeasuredTotal());
    return std::string(out);
}

}  // namespace presenthold
