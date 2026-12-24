/**
 * @file streaming/displaymodepolicy.h
 * @brief 顯示模式選擇，以及「什麼時候可以真的去換模式」的純邏輯（不依賴 Qt／SDL）。
 *
 * §STALL-MODESET（2026-12-12）：匿名 log 的 KKYG47WFBH 主執行緒停了 1313 ms，堆疊是
 * SDL3 → ChangeDisplaySettingsExW →（同步回呼）→ EnumDisplayDevicesW／DXGI 模式列舉。
 * 換一次模式會同步引發 WM_DISPLAYCHANGE，SDL 在那個回呼裡重新列舉監視器與模式；
 * 我們的視窗事件處理就會再算一次「最佳模式」，很容易在事件串裡反覆換模式。
 *
 * 這個檔只放可以用單元測試驗的判斷：
 *   1. shownFps()、pickBestMode()：從一份模式清單挑目標模式（原本寫在 session.cpp 的迴圈）。
 *   2. ModeSetGate：同一個目標不重複換（去重）、換過之後一段時間不再換、
 *      使用者最後一筆輸入之後要安靜一段時間才換（避免換模式時把鍵鼠壓住）。
 * 真正呼叫 SDL_SetWindowDisplayMode 的地方在 session.cpp，仍然只能在主執行緒。
 */
#pragma once

#include <cstdint>

namespace DisplayModePolicy {

/// 一個顯示模式。重新整理率用整數 Hz（與 SDL_DisplayMode::refresh_rate、DEVMODE 同義）。
struct Mode {
    int width = 0;
    int height = 0;
    int refreshHz = 0;
};

inline bool isValid(const Mode& m)
{
    return m.width > 0 && m.height > 0 && m.refreshHz > 0;
}

inline bool sameMode(const Mode& a, const Mode& b)
{
    return a.width == b.width && a.height == b.height && a.refreshHz == b.refreshHz;
}

inline long long area(const Mode& m)
{
    return (long long)m.width * (long long)m.height;
}

/**
 * 挑模式時要用的幀率：螢幕上每秒真的要亮幾張。
 *
 * §REVIEW-1224（補幀時的更新率）：補幀的場次主機只送一半（三倍時三分之一），原本拿那個數字去挑，120 張的場次在
 * {60, 144, 165} 的螢幕會被換到 60 Hz，補出來的張數根本亮不完；而且渲染器補不了、或中途停補改收完整幀率時，
 * 更新率不會重新挑，就一直停在那裡。改用補完之後的張數，三種情況要的都是同一個更新率。
 *
 *   pictureFps：畫面幀率（使用者設定的）；hostFps：主機送的；interpolating：這一場談好要補幀。
 * 主機照送完整幀率、補成兩倍的場次（畫面幀率太低不能再除 2，見 frucfpspolicy.h）是 pictureFps 的兩倍。
 */
inline int shownFps(int pictureFps, int hostFps, bool interpolating)
{
    if (!interpolating || pictureFps <= 0 || hostFps <= 0) {
        return hostFps;
    }
    return hostFps < pictureFps ? pictureFps : pictureFps * 2;
}

/// pickBestMode() 是照哪一條規則挑的（給 log 用；None＝沒有可用資訊）。
enum class Reason {
    None,
    DesktopResolution,  // 桌面解析度、Hz 可被串流 fps 整除
    VideoResolution,    // 畫面解析度以上、Hz 可被 fps 整除
    Fallback,           // 找不到，沿用桌面模式
};

struct Pick {
    Mode mode;
    Reason reason = Reason::None;
};

/**
 * 挑出「進全螢幕時該設定的顯示模式」。
 *
 * 規則沿用 upstream moonlight-qt 的 updateOptimalWindowDisplayMode()：
 *   - 桌面比畫面小 → 先換成面板原生模式（清單裡面積最大者）。
 *   - matchVideo＝假（一般情況）：先找與桌面同解析度、Hz 能被 fps 整除者，取最高 Hz。
 *   - 再不行：找解析度不小於畫面、Hz 能被 fps 整除者，取最高 Hz、且長寬比最接近畫面。
 *   - 都沒有 → 沿用桌面模式（例如 120 fps 串流搬到 60 Hz 螢幕）。
 *
 * modes 可以是 nullptr（count＝0），此時只會回桌面模式。
 */
inline Pick pickBestMode(const Mode& desktopRaw, const Mode* modes, int count,
                         int videoW, int videoH, int fps, bool matchVideo)
{
    Pick pick;

    Mode desktop = desktopRaw;
    // 桌面比畫面小（縮放桌面、或面板原生大於目前桌面）→ 用面板原生模式當起點
    if (videoW > 0 && videoH > 0 && (desktop.width < videoW || desktop.height < videoH)) {
        Mode native {};
        for (int i = 0; i < count; i++) {
            const Mode& m = modes[i];
            if (!isValid(m)) continue;
            const long long a = area(m);
            const long long b = area(native);
            if (a > b || (a == b && m.refreshHz > native.refreshHz)) {
                native = m;
            }
        }
        if (native.width > 0) {
            desktop = native;
        }
    }

    if (!isValid(desktop)) {
        pick.mode = desktop;
        pick.reason = Reason::None;
        return pick;
    }

    // refreshHz＝0 代表「還沒找到」，最後才退回桌面模式
    Mode best = desktop;
    best.refreshHz = 0;

    if (!matchVideo && fps > 0) {
        for (int i = 0; i < count; i++) {
            const Mode& m = modes[i];
            if (!isValid(m)) continue;
            if (m.width == desktop.width && m.height == desktop.height && m.refreshHz % fps == 0) {
                if (m.refreshHz > best.refreshHz) {
                    best = m;
                    pick.reason = Reason::DesktopResolution;
                }
            }
        }
    }

    if (best.refreshHz == 0 && fps > 0) {
        const float videoAspect = videoH > 0 ? (float)videoW / (float)videoH : 16.0f / 9.0f;
        float bestAspect = 0.0f;
        for (int i = 0; i < count; i++) {
            const Mode& m = modes[i];
            if (!isValid(m)) continue;
            if (m.width < videoW || m.height < videoH || m.refreshHz % fps != 0) continue;
            const float modeAspect = (float)m.width / (float)m.height;
            const float diff = modeAspect > videoAspect ? modeAspect - videoAspect : videoAspect - modeAspect;
            const float bestDiff = bestAspect > videoAspect ? bestAspect - videoAspect : videoAspect - bestAspect;
            // §REVIEW-1215 R092：不修——這個條件要「Hz 不低於」與「長寬比不差於」同時成立才換，結果會跟模式清單的順序有關
            // （16:9@120 排在 16:10@144 前面時選到 120）。改成先比 Hz 會讓現有使用者的螢幕換到不同模式（多出黑邊或縮放），
            // 要在有這種模式組合的實體螢幕上確認才能改
            if (m.refreshHz >= best.refreshHz && (bestAspect == 0.0f || diff <= bestDiff)) {
                best = m;
                bestAspect = modeAspect;
                pick.reason = Reason::VideoResolution;
            }
        }
    }

    if (best.refreshHz == 0) {
        pick.mode = desktop;
        pick.reason = Reason::Fallback;
        return pick;
    }

    pick.mode = best;
    return pick;
}

/// 換模式前的安靜期：最後一筆鍵鼠輸入之後至少這麼久才換（毫秒）。
constexpr uint32_t kModeSetQuietMs = 400;
/// 兩次換模式之間至少隔這麼久（毫秒）：顯示器拓撲變化常成串到達。
constexpr uint32_t kModeSetMinIntervalMs = 2000;
/// 最多等這麼久就照換（毫秒）。遊戲中相對滑鼠一直在送事件，「安靜期」可能永遠等不到；
/// 一直不換會讓更新率停在錯的檔位（補幀、節拍都受影響），所以寧可換一次、把耗時記下來。
constexpr uint32_t kModeSetMaxWaitMs = 5000;

/**
 * 決定「現在可不可以呼叫 SDL_SetWindowDisplayMode」。
 *
 * 為什麼需要：SDL_SetWindowDisplayMode 在 Windows 走 ChangeDisplaySettingsExW，
 * 是同步阻塞的系統呼叫（現場 log 400～1300 ms），而且會同步回呼 WM_DISPLAYCHANGE，
 * SDL 在回呼裡重新列舉監視器與 DXGI 模式。使用者的鍵鼠事件在這段期間完全進不來。
 */
class ModeSetGate {
public:
    enum class Decision {
        Apply,          // 可以換
        SkipSameMode,   // 目標與目前相同：不要換（斷開 WM_DISPLAYCHANGE 的回授迴圈）
        SkipNotQuiet,   // 剛有輸入或還有輸入在排隊：等使用者手停下來
        SkipTooSoon,    // 距離上一次換模式太近
    };

    Decision evaluate(const Mode& want, const Mode& current, uint32_t nowMs, uint32_t lastInputMs) const
    {
        if (sameMode(want, current)) {
            return Decision::SkipSameMode;
        }
        if (m_hasApplied && (uint32_t)(nowMs - m_lastApplyMs) < kModeSetMinIntervalMs) {
            return Decision::SkipTooSoon;
        }
        if ((uint32_t)(nowMs - lastInputMs) < kModeSetQuietMs) {
            return Decision::SkipNotQuiet;
        }
        return Decision::Apply;
    }

    void noteApplied(uint32_t nowMs)
    {
        m_hasApplied = true;
        m_lastApplyMs = nowMs;
    }

    void reset()
    {
        m_hasApplied = false;
        m_lastApplyMs = 0;
    }

    bool hasApplied() const { return m_hasApplied; }
    uint32_t lastApplyMs() const { return m_lastApplyMs; }

    static const char* decisionName(Decision d)
    {
        switch (d) {
        case Decision::Apply: return "apply";
        case Decision::SkipSameMode: return "same-mode";
        case Decision::SkipNotQuiet: return "input-active";
        case Decision::SkipTooSoon: return "too-soon";
        }
        return "?";
    }

private:
    bool m_hasApplied = false;
    uint32_t m_lastApplyMs = 0;
};

}  // namespace DisplayModePolicy
