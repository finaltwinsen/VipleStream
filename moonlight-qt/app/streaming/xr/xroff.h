// §XR-OFF-TIME：量「頭盔拿下到停止全速送畫面」多久（2026-12-24）。
// 只做狀態與毫秒換算，不依賴 Qt／SDL／OpenXR；單元測試在 moonlight-qt/tests/xr_off_latency。
#pragma once

#include <cstdint>
#include <cstdio>

namespace xroff {

enum class Source : uint8_t {
    State,         // session 狀態離開 VISIBLE／FOCUSED（IDLE／SYNCHRONIZED）
    Presence,      // XR_EXT_user_presence 回報使用者拿下頭盔
    ShouldRender,  // runtime 回 shouldRender=false
};

enum class End : uint8_t {
    Slowdown,  // 影像路徑進入顯示閒置（每 200 ms 一張）
    Stopped,   // session 停止送畫面（m_SessionBegun=false 的 10 ms 迴圈）
};

struct Result {
    uint64_t ms = 0;
    Source source = Source::ShouldRender;
    End end = End::Slowdown;
};

inline const char* sourceName(Source s)
{
    switch (s) {
    case Source::State: return "state";
    case Source::Presence: return "presence";
    case Source::ShouldRender: return "shouldRender";
    }
    return "unknown";
}

inline const char* endName(End e)
{
    return e == End::Slowdown ? "slowdown" : "stopped";
}

// 每個場次最多一筆：第一次從「有在畫」進入離開事件、再走到降速／停止才回報。
class Tracker
{
public:
    // 畫面正常在畫（shouldRender=true）：標成 active；shouldRender 自己偶爾閃一下 true
    // 不會取消別的事件（presence／state）留下的 pending，避免拿下頭盔當下短暫 true 把起點洗掉。
    void noteRendering(uint64_t nowNs)
    {
        (void)nowNs;
        if (m_Emitted) {
            return;
        }
        m_Active = true;
        if (m_Pending && m_Source == Source::ShouldRender) {
            m_Pending = false;
        }
    }

    // 明確恢復（戴上頭盔、session 回到 VISIBLE／FOCUSED）：取消還沒走到降速的 pending。
    void noteResumed(uint64_t nowNs)
    {
        (void)nowNs;
        if (m_Emitted) {
            return;
        }
        m_Active = true;
        m_Pending = false;
    }

    void noteLeave(uint64_t nowNs, Source source)
    {
        if (m_Emitted || !m_Active || m_Pending) {
            return;
        }
        m_Pending = true;
        m_StartNs = nowNs;
        m_Source = source;
    }

    void noteShouldRenderFalse(uint64_t nowNs)
    {
        if (m_Emitted || m_Pending || !m_Active) {
            return;
        }
        m_Pending = true;
        m_StartNs = nowNs;
        m_Source = Source::ShouldRender;
    }

    bool noteSlowdown(uint64_t nowNs, Result* out)
    {
        return finish(nowNs, End::Slowdown, out);
    }

    bool noteStopped(uint64_t nowNs, Result* out)
    {
        return finish(nowNs, End::Stopped, out);
    }

private:
    bool finish(uint64_t nowNs, End end, Result* out)
    {
        if (m_Emitted || !m_Pending) {
            return false;
        }
        const uint64_t deltaNs = nowNs > m_StartNs ? nowNs - m_StartNs : 0;
        if (out != nullptr) {
            out->ms = deltaNs / 1000000ull;
            out->source = m_Source;
            out->end = end;
        }
        m_Emitted = true;
        m_Pending = false;
        return true;
    }

    bool m_Active = false;
    bool m_Pending = false;
    bool m_Emitted = false;
    uint64_t m_StartNs = 0;
    Source m_Source = Source::ShouldRender;
};

inline int formatLine(const Result& r, const char* stateName, char* buf, size_t size)
{
    if (buf == nullptr || size == 0) {
        return 0;
    }
    return std::snprintf(buf, size,
                         "[VIPLE-XR-OFF] headset off to %s in %llu ms (from %s, state=%s)",
                         endName(r.end), static_cast<unsigned long long>(r.ms), sourceName(r.source),
                         stateName != nullptr ? stateName : "unknown");
}

}  // namespace xroff
