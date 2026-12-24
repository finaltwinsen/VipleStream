// VipleStream 2.0 §XR-HOTKEYS（2026-12-01）：頭盔 2D 串流（XR 虛擬螢幕）的快捷鍵說明——單一資料來源。
//
// 使用者 12-01：「VR 平面串流時，將所有快捷鍵列在虛擬螢幕下方，要根據當時使用的輸入工具來切換快捷鍵種類，例如 VR 手把
// 或 XBOX 手把或 steam controller 或鍵盤」。螢幕下方的說明面板（XrContext::setHelpPanel）就是照這張表畫的
// （xrhotkeys.cpp）；鍵盤這一組的字母另外在 SdlInputHandler 建組合鍵表時逐一核對（input.cpp，對不上記
// `[VIPLE-XR-HOTKEYS] help table out of sync`），避免說明與實作各寫各的。
//
// 純資料與小函式，不依賴 OpenXR（input.cpp、session.cpp 在沒有 OpenXR 的建置也會 include）。
#pragma once

#ifndef XRHOTKEYS_NO_QT
#include <QtGlobal>
#include <QCoreApplication>
#include <QString>
#else
// 單元測試（moonlight-qt/tests/xr_hotkeys/）不連 Qt：只用表與純邏輯
#define QT_TRANSLATE_NOOP(ctx, s) s
#endif

#include <cmath>
#include <cstdint>

namespace xrhotkeys {

// 目前正在用的輸入工具（說明面板顯示哪一組）
enum class Kind : int {
    VrController = 0,   // 頭盔的控制器（雷射指標）
    VrPadMode = 1,      // 頭盔的控制器在「Xbox 手把模式」（§XR-PADMODE）
    Gamepad = 2,        // SDL 看到的手把（Xbox 等）
    SteamController = 3,// §SC-HID 直通的 Steam Controller
    Keyboard = 4,       // 鍵盤／滑鼠
    Count = 5,
};

inline const char* kindName(Kind k)
{
    switch (k) {
    case Kind::VrController: return "vr-controller";
    case Kind::VrPadMode: return "vr-padmode";
    case Kind::Gamepad: return "gamepad";
    case Kind::SteamController: return "steam-controller";
    case Kind::Keyboard: return "keyboard";
    default: return "?";
    }
}

// 說明面板裡的一行：keys＝按法、desc＝作用（兩者都會經 QCoreApplication::translate("XrHotkeys", …) 翻譯）。
// keyboardKey：鍵盤這一組 Ctrl+Alt+Shift+<字母> 的字母（小寫，等於 SDL 的 SDLK_*），給 input.cpp 核對；0＝不核對
struct Entry {
    Kind kind;
    const char* keys;
    const char* desc;
    char keyboardKey;
};

// 鍵盤以外各組裡「調整螢幕大小」「開關這份說明」等組合鍵的按鍵位元（實作端也用這些常數，說明與實作同一份）
// SDL／Xbox 手把：gamepad.cpp 的 *_FLAG（Limelight.h）。這裡不 include Limelight.h，數值相同、由 gamepad.cpp 的 static_assert 核對
constexpr int kPadBack = 0x0020;
constexpr int kPadLB = 0x0100;
constexpr int kPadRB = 0x0200;
constexpr int kPadUp = 0x0001;
constexpr int kPadDown = 0x0002;
constexpr int kPadA = 0x1000;
constexpr int kPadY = 0x8000;
constexpr int kPadPrefix = kPadBack | kPadLB | kPadRB;
// Steam Controller（gen-2，Triton 報告的 uint32 buttons；SDL controller_structs.h／SDL_hidapi_steam_triton.c 的定義）
constexpr uint32_t kScA = 0x00000001;
constexpr uint32_t kScY = 0x00000008;
constexpr uint32_t kScView = 0x00000040;
constexpr uint32_t kScR = 0x00000200;
constexpr uint32_t kScDown = 0x00000400;
constexpr uint32_t kScUp = 0x00002000;
constexpr uint32_t kScMenu = 0x00004000;
constexpr uint32_t kScL = 0x00080000;
constexpr uint32_t kScPrefix = kScView | kScL | kScR;

// 組合鍵觸發的動作（各組共用）
enum class Action : int { None = 0, Quit, Recenter, SizeUp, SizeDown, Help };

// Xbox 手把（SDL）／頭盔 Xbox 手把模式合成的狀態：Back+LB+RB 再加一顆。Quit／Stats 在 gamepad.cpp 原本就有，這裡只回新的四個
inline Action padAction(int buttons)
{
    if ((buttons & kPadPrefix) != kPadPrefix) {
        return Action::None;
    }
    const int rest = buttons & ~kPadPrefix;
    if (rest == kPadUp) return Action::SizeUp;
    if (rest == kPadDown) return Action::SizeDown;
    if (rest == kPadA) return Action::Recenter;
    if (rest == kPadY) return Action::Help;
    return Action::None;
}

// Steam Controller：View+L1+R1 再加一顆（Menu＝結束串流，與 Xbox 的 Start+Back+LB+RB 對應）。
// 效能資訊（平面串流的 Ctrl+Alt+Shift+S、Back+LB+RB+X）在 XR 虛擬螢幕裡沒有畫面，不列也不做
inline Action scAction(uint32_t buttons)
{
    if ((buttons & kScPrefix) != kScPrefix) {
        return Action::None;
    }
    const uint32_t rest = buttons & ~kScPrefix & 0x000FFFFFu;  // 只看實體按鍵（高位是觸碰感測）
    if (rest == kScMenu) return Action::Quit;
    if (rest == kScUp) return Action::SizeUp;
    if (rest == kScDown) return Action::SizeDown;
    if (rest == kScA) return Action::Recenter;
    if (rest == kScY) return Action::Help;
    return Action::None;
}

// ── 螢幕大小（§XR-SCREEN-SIZE）──
// 百分比＝螢幕寬度相對於預設（前方 1.5 m、水平 60°）的倍數；距離不變，只改大小。全域記住（不分主機）：
// 舒適的大小看的是使用者與頭盔，不是主機；XR 桌面的串流解析度也固定（2560x1440）
constexpr int kScaleMinPct = 40;
constexpr int kScaleMaxPct = 300;
constexpr int kScaleStepPct = 10;
constexpr int kScaleDefaultPct = 100;

inline int clampScalePct(int pct)
{
    if (pct < kScaleMinPct) return kScaleMinPct;
    if (pct > kScaleMaxPct) return kScaleMaxPct;
    return pct;
}

// 一步：先對齊到 10 的倍數再走一格（設定頁拉到 95 之後按放大 → 100，不是 105）
inline int stepScalePct(int pct, int dir)
{
    pct = clampScalePct(pct);
    int snapped = (pct / kScaleStepPct) * kScaleStepPct;
    if (dir > 0) {
        snapped += kScaleStepPct;
    }
    else if (snapped == pct) {
        snapped -= kScaleStepPct;
    }
    return clampScalePct(snapped);
}

// 百分比 → 水平張角（度）：寬度是弦長 2·d·tan(fov/2)，乘上倍數再換回角度
inline float fovForScale(float baseFovDeg, int pct)
{
    const double halfRad = static_cast<double>(baseFovDeg) * 0.5 * 3.14159265358979 / 180.0;
    const double w = std::tan(halfRad) * (clampScalePct(pct) / 100.0);
    return static_cast<float>(2.0 * std::atan(w) * 180.0 / 3.14159265358979);
}

// ── 說明面板的顯示方式（設定：xrhotkeyhelp）──
enum class HelpMode : int { Auto = 0, Always = 1, Off = 2 };

// 設定檔的鍵（QSettings 根層；SettingsView.qml 用 QtCore Settings 讀寫同樣的鍵）。放這裡而不放 StreamingPreferences：
// 那個標頭被大量引用，頭盔建置會整個重編
constexpr const char* kPrefScreenScale = "xrscreenscale";
constexpr const char* kPrefHelpMode = "xrhotkeyhelp";

// ── 表 ──
// 只列 XR 虛擬螢幕裡真的有作用的組合（全螢幕切換、最小化、游標鎖定之類在 XR 裡沒意義的不列）
static const Entry kEntries[] = {
    // 頭盔控制器（雷射指標）
    {Kind::VrController, QT_TRANSLATE_NOOP("XrHotkeys", "A + X + Trigger + Grip"), QT_TRANSLATE_NOOP("XrHotkeys", "Stop streaming"), 0},
    {Kind::VrController, QT_TRANSLATE_NOOP("XrHotkeys", "Menu (press)"), QT_TRANSLATE_NOOP("XrHotkeys", "Virtual keyboard"), 0},
    {Kind::VrController, QT_TRANSLATE_NOOP("XrHotkeys", "Menu (hold 1 s)"), QT_TRANSLATE_NOOP("XrHotkeys", "Recenter the screen"), 0},
    {Kind::VrController, QT_TRANSLATE_NOOP("XrHotkeys", "Hold Menu + Stick up / down"), QT_TRANSLATE_NOOP("XrHotkeys", "Screen size"), 0},
    {Kind::VrController, QT_TRANSLATE_NOOP("XrHotkeys", "Hold Menu + Stick click"), QT_TRANSLATE_NOOP("XrHotkeys", "Show / hide this list"), 0},
    {Kind::VrController, QT_TRANSLATE_NOOP("XrHotkeys", "Both Menu buttons (hold 2 s)"), QT_TRANSLATE_NOOP("XrHotkeys", "Xbox controller mode"), 0},
    {Kind::VrController, QT_TRANSLATE_NOOP("XrHotkeys", "Trigger / Grip / Stick"), QT_TRANSLATE_NOOP("XrHotkeys", "Click / right-click / scroll"), 0},
    // 頭盔控制器在 Xbox 手把模式（兩支控制器合成一支 Xbox 手把）
    {Kind::VrPadMode, QT_TRANSLATE_NOOP("XrHotkeys", "A + X + Trigger + Grip"), QT_TRANSLATE_NOOP("XrHotkeys", "Stop streaming"), 0},
    {Kind::VrPadMode, QT_TRANSLATE_NOOP("XrHotkeys", "Both Menu buttons (hold 2 s)"), QT_TRANSLATE_NOOP("XrHotkeys", "Back to laser pointer"), 0},
    {Kind::VrPadMode, QT_TRANSLATE_NOOP("XrHotkeys", "Both sticks (hold 1.5 s)"), QT_TRANSLATE_NOOP("XrHotkeys", "Steering wheel on / off"), 0},
    {Kind::VrPadMode, QT_TRANSLATE_NOOP("XrHotkeys", "Back + LB + RB + Up / Down"), QT_TRANSLATE_NOOP("XrHotkeys", "Screen size"), 0},
    {Kind::VrPadMode, QT_TRANSLATE_NOOP("XrHotkeys", "Back + LB + RB + A"), QT_TRANSLATE_NOOP("XrHotkeys", "Recenter the screen"), 0},
    {Kind::VrPadMode, QT_TRANSLATE_NOOP("XrHotkeys", "Back + LB + RB + Y"), QT_TRANSLATE_NOOP("XrHotkeys", "Show / hide this list"), 0},
    // Xbox 手把（SDL）
    {Kind::Gamepad, QT_TRANSLATE_NOOP("XrHotkeys", "Start + Back + LB + RB"), QT_TRANSLATE_NOOP("XrHotkeys", "Stop streaming"), 0},
    {Kind::Gamepad, QT_TRANSLATE_NOOP("XrHotkeys", "Back + LB + RB + Up / Down"), QT_TRANSLATE_NOOP("XrHotkeys", "Screen size"), 0},
    {Kind::Gamepad, QT_TRANSLATE_NOOP("XrHotkeys", "Back + LB + RB + A"), QT_TRANSLATE_NOOP("XrHotkeys", "Recenter the screen"), 0},
    {Kind::Gamepad, QT_TRANSLATE_NOOP("XrHotkeys", "Back + LB + RB + Y"), QT_TRANSLATE_NOOP("XrHotkeys", "Show / hide this list"), 0},
    // Steam Controller（直通 host）
    {Kind::SteamController, QT_TRANSLATE_NOOP("XrHotkeys", "View + L1 + R1 + Menu"), QT_TRANSLATE_NOOP("XrHotkeys", "Stop streaming"), 0},
    {Kind::SteamController, QT_TRANSLATE_NOOP("XrHotkeys", "View + L1 + R1 + Up / Down"), QT_TRANSLATE_NOOP("XrHotkeys", "Screen size"), 0},
    {Kind::SteamController, QT_TRANSLATE_NOOP("XrHotkeys", "View + L1 + R1 + A"), QT_TRANSLATE_NOOP("XrHotkeys", "Recenter the screen"), 0},
    {Kind::SteamController, QT_TRANSLATE_NOOP("XrHotkeys", "View + L1 + R1 + Y"), QT_TRANSLATE_NOOP("XrHotkeys", "Show / hide this list"), 0},
    // 鍵盤（Ctrl+Alt+Shift+…）
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift+Q"), QT_TRANSLATE_NOOP("XrHotkeys", "Stop streaming"), 'q'},
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift+E"), QT_TRANSLATE_NOOP("XrHotkeys", "Quit the game and stop streaming"), 'e'},
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift+R"), QT_TRANSLATE_NOOP("XrHotkeys", "Recenter the screen"), 'r'},
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift+K"), QT_TRANSLATE_NOOP("XrHotkeys", "Virtual keyboard"), 'k'},
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift + + / -"), QT_TRANSLATE_NOOP("XrHotkeys", "Screen size"), 0},
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift+V"), QT_TRANSLATE_NOOP("XrHotkeys", "Paste text"), 'v'},
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift+M"), QT_TRANSLATE_NOOP("XrHotkeys", "Mouse mode"), 'm'},
    {Kind::Keyboard, QT_TRANSLATE_NOOP("XrHotkeys", "Ctrl+Alt+Shift+H"), QT_TRANSLATE_NOOP("XrHotkeys", "Show / hide this list"), 'h'},
};

#ifndef XRHOTKEYS_NO_QT
// 標題（面板第一行）
inline QString kindTitle(Kind k)
{
    switch (k) {
    case Kind::VrController: return QCoreApplication::translate("XrHotkeys", "Shortcuts: headset controllers");
    case Kind::VrPadMode: return QCoreApplication::translate("XrHotkeys", "Shortcuts: headset controllers (Xbox controller mode)");
    case Kind::Gamepad: return QCoreApplication::translate("XrHotkeys", "Shortcuts: gamepad");
    case Kind::SteamController: return QCoreApplication::translate("XrHotkeys", "Shortcuts: Steam Controller");
    case Kind::Keyboard: return QCoreApplication::translate("XrHotkeys", "Shortcuts: keyboard");
    default: return QString();
    }
}
#endif

// 這一組有幾行（測試與版面用）
inline int entryCount(Kind k)
{
    int n = 0;
    for (const Entry& e : kEntries) {
        if (e.kind == k) {
            n++;
        }
    }
    return n;
}

// ── 目前輸入工具的判斷（遲滯）──
// 規則：最近一次有實際輸入的那一種，但要「連續 holdMs 都是它」才切換（兩種同時在動時不會來回閃）；
// 頭盔控制器同時也被 Steam 包成一支虛擬手把（SDL 看得到），所以手把事件在頭盔控制器動過的 vrShadowMs 之內一律算頭盔控制器。
class Tracker
{
public:
    static constexpr uint32_t kHoldMs = 600;
    static constexpr uint32_t kVrShadowMs = 400;

    // 回 true＝目前的種類換了
    bool note(Kind k, uint32_t nowMs)
    {
        if ((k == Kind::Gamepad) && m_LastVrMs != 0 && nowMs - m_LastVrMs < kVrShadowMs) {
            k = Kind::VrController;
        }
        // §REVIEW-1215 R073：不修——上面被改判成 VrController 的手把事件也會刷新 m_LastVrMs，所以頭盔控制器之後
        // 400 ms 內開始、而且間隔一直小於 400 ms 的實體手把輸入會一直被當成頭盔控制器。改成「只有原始的 VR 來源才刷新」
        // 有反方向的風險：按住頭盔控制器的搖桿時，Steam 包的虛擬手把會連續送事件，原始的 VR 來源若只在按鍵邊緣才
        // 通知，400 ms 後說明面板就會跳成手把那一組。兩種來源各多久通知一次要在頭盔上看 log 才知道
        if (k == Kind::VrController || k == Kind::VrPadMode) {
            m_LastVrMs = nowMs == 0 ? 1 : nowMs;
        }
        if (!m_Have) {
            m_Have = true;
            m_Current = k;
            m_Candidate = k;
            m_CandidateSinceMs = nowMs;
            return true;
        }
        if (k == m_Current) {
            m_Candidate = k;
            m_CandidateSinceMs = nowMs;
            return false;
        }
        if (k != m_Candidate) {
            m_Candidate = k;
            m_CandidateSinceMs = nowMs;
        }
        // 候選要持續（期間沒有被目前的種類打斷）才換；單一一下按鍵（間隔超過 hold）也算：第一下記成候選，
        // 之後第二次輸入離第一次超過 hold 就換。一直只有新種類在動時，第一下之後 hold 毫秒內任何一次輸入就換過去
        if (nowMs - m_CandidateSinceMs >= kHoldMs) {
            m_Current = k;
            return true;
        }
        return false;
    }
    // 沒有新輸入也要能換：候選從 since 起沒被打斷、已滿 hold（main loop 定期呼叫）
    bool tick(uint32_t nowMs)
    {
        if (m_Have && m_Candidate != m_Current && nowMs - m_CandidateSinceMs >= kHoldMs) {
            m_Current = m_Candidate;
            return true;
        }
        return false;
    }
    // §XR-LOOP-WAIT：沒有新輸入也要切換的下一個期限（ms；0＝不用等）——主迴圈要睡到這個時刻才會及時換工具
    uint32_t nextChangeMs() const
    {
        return m_Have && m_Candidate != m_Current ? m_CandidateSinceMs + kHoldMs : 0u;
    }
    bool have() const { return m_Have; }
    Kind current() const { return m_Current; }
    void force(Kind k) { m_Have = true; m_Current = k; m_Candidate = k; }

private:
    bool m_Have = false;
    Kind m_Current = Kind::VrController;
    Kind m_Candidate = Kind::VrController;
    uint32_t m_CandidateSinceMs = 0;
    uint32_t m_LastVrMs = 0;
};

}  // namespace xrhotkeys
