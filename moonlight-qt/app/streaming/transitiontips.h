#pragma once

// §TIPS（2026-11-12；2.1.188 起抽到這裡）：串流轉場時隨機顯示的一條操作說明——桌面的轉場頁（StreamSegue.qml）、
// 頭盔 VR 介面的「啟動中」遮罩（AppContent.qml）、頭盔串流行程的載入畫面（XrContext::setLoadingTip）共用這一份清單。
//
// 只列程式裡真的有的操作：鍵盤 streaming/input/input.cpp 的組合鍵表、手把 streaming/input/gamepad.cpp、
// 頭盔控制器 streaming/xr/xrinput.cpp（2D 串流）與 xrvrcontrollers.cpp（VR 串流）。改了那邊的組合鍵要回來改這裡。
//
// 挑選是純邏輯、不連 Qt，單元測試在 tests/transition_tips。原文放在這裡讓 lupdate 掃得到，context 沿用 StreamSegue
// （大部分句子早就翻好了）。

#include <cstddef>
#include <vector>

// 這個檔在沒有 Qt 的測試裡也要編得過（同 backend/vrchildend.h）
#ifndef QT_TRANSLATE_NOOP
#define QT_TRANSLATE_NOOP(scope, x) x
#endif

namespace transitiontips {

// 在哪裡看：可以合起來用（kFlat | kVr＝頭盔上的平面轉場頁，還不知道是哪一種串流）
enum Place : unsigned {
    kDesktop = 1u << 0,  // Windows／Linux 桌面
    kFlat = 1u << 1,     // 頭盔裡的 2D 串流（XR 虛擬螢幕）
    kVr = 1u << 2,       // 頭盔裡的 VR 串流
};

// 要有什麼才列
enum Need : unsigned {
    kAlways = 0,
    kPad = 1u << 0,       // 接著手把
    kNoPad = 1u << 1,     // 沒接手把
    kPadMouse = 1u << 2,  // 設定裡的「手把當滑鼠」開著
    kWindowed = 1u << 3,  // 有視窗系統（eglfs 上切換視窗、放開滑鼠、最小化都是關的，見 input.cpp）
};

struct Tip {
    unsigned places;
    unsigned needs;
    int weight;        // 結束串流的那一條出現的機會加倍
    const char* text;  // 原文；%1＝arg
    const char* arg;   // 按鍵組合；nullptr＝沒有
};

// 索引會傳給頭盔的串流子行程（同一支程式，同一張表），所以兩邊看到的是同一條
inline constexpr Tip kTips[] = {
    // 桌面
    {kDesktop, kNoPad, 2, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to disconnect your session"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+Q")},
    {kDesktop, kPad, 2, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to disconnect your session"),
     QT_TRANSLATE_NOOP("StreamSegue", "Start+Select+L1+R1")},
    {kDesktop, kAlways, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to end the stream and close VipleStream"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+E")},
    {kDesktop, kAlways, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to show or hide the performance overlay"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+S")},
    {kDesktop, kWindowed, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to switch between windowed and full-screen"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+X")},
    {kDesktop, kWindowed, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to release or capture the mouse and keyboard"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+Z")},
    {kDesktop, kAlways, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to switch the mouse between game mode and remote desktop mode"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+M")},
    {kDesktop, kAlways, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to show or hide the local mouse cursor"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+C")},
    {kDesktop, kAlways, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to type the clipboard text on the host"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+V")},
    {kDesktop, kWindowed, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to minimize the stream window"),
     QT_TRANSLATE_NOOP("StreamSegue", "Ctrl+Alt+Shift+D")},
    // 手把的按鍵名稱各語系都一樣，不列進翻譯
    {kDesktop, kPad, 1, QT_TRANSLATE_NOOP("StreamSegue", "Press %1 to show or hide the performance overlay"), "Select+L1+R1+X"},
    {kDesktop, kPad | kPadMouse, 1, QT_TRANSLATE_NOOP("StreamSegue", "Gamepad: hold Start to use the gamepad as a mouse"), nullptr},

    // 頭盔：2D 與 VR 串流都有
    // §VR-EXIT-COMBO：頭盔上（XR 桌面與 VR 串流）用 VR 控制器結束
    {kFlat | kVr, kAlways, 2, QT_TRANSLATE_NOOP("StreamSegue", "VR controller: hold A+X+trigger+grip to end the stream"), nullptr},
    {kFlat | kVr, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "Hold both menu buttons for 2 seconds to switch Xbox controller mode (flat-screen and VR streams)"), nullptr},
    {kFlat | kVr, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "Hold both thumbsticks down for 1.5 seconds to switch steering wheel mode (in Xbox controller mode)"), nullptr},
    // 頭盔：2D 串流
    {kFlat, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "Flat-screen stream: press the left menu button to open or close the virtual keyboard"), nullptr},
    {kFlat, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "Flat-screen stream: hold the left menu button to bring the screen back in front of you"), nullptr},
    {kFlat, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "Flat-screen stream: trigger = left click, grip = right click, thumbstick up/down = scroll"), nullptr},
    {kFlat, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "Flat-screen stream: hold a menu button and push the thumbstick up or down to change the screen size"), nullptr},
    {kFlat, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "Flat-screen stream: hold a menu button and press the thumbstick to show or hide the shortcut list"), nullptr},
    // 頭盔：VR 串流
    {kVr, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "VR stream: hold menu+trigger for one second to open the SteamVR dashboard on the PC"), nullptr},
    {kVr, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "VR stream: hold menu+grip on one hand for one second to open or close the virtual keyboard"), nullptr},
    {kVr, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "VR stream: hold menu and press the thumbstick on one hand for one second to show or hide the stream status panel"),
     nullptr},
    {kVr, kAlways, 1,
     QT_TRANSLATE_NOOP("StreamSegue", "VR stream: games without VR controller support get an Xbox controller automatically"), nullptr},
};
inline constexpr int kTipCount = static_cast<int>(sizeof(kTips) / sizeof(kTips[0]));

// 這個情境可以列的索引；weight 是幾就放幾次，之後平均抽就好。have＝Need 的組合（kPad／kNoPad 恰好一個）
inline std::vector<int> candidates(unsigned places, unsigned have)
{
    std::vector<int> out;
    for (int i = 0; i < kTipCount; i++) {
        const Tip& t = kTips[i];
        if ((t.places & places) == 0 || (t.needs & ~have) != 0) {
            continue;
        }
        out.insert(out.end(), static_cast<std::size_t>(t.weight), i);
    }
    return out;
}

// r＝[0, 1) 的亂數；超出範圍也不會讀到外面。沒有可列的回 -1
inline int pick(unsigned places, unsigned have, double r)
{
    const std::vector<int> c = candidates(places, have);
    if (c.empty()) {
        return -1;
    }
    const std::size_t n = c.size();
    std::size_t at = r > 0.0 ? static_cast<std::size_t>(r * static_cast<double>(n)) : 0;
    if (at >= n) {
        at = n - 1;
    }
    return c[at];
}

// 別的行程傳來的索引能不能用在這裡
inline bool usable(int index, unsigned places)
{
    return index >= 0 && index < kTipCount && (kTips[index].places & places) != 0;
}

// ── 頭盔載入畫面上的那一條什麼時候收掉（XrContext 的 frame thread 用）──
// 串流畫面出來之前一直顯示；畫面很快就來的時候，從第一次真的看得到起算留滿 kMinReadMs 才收（疊在畫面上，不延後任何東西）。
// 畫面來之前一次都沒顯示過（例如頭盔沒戴著）就不補顯示了
class LoadingGate
{
public:
    static constexpr long long kMinReadMs = 4000;

    void shown(long long nowMs)
    {
        if (!m_Shown) {
            m_Shown = true;
            m_ShownAtMs = nowMs;
        }
    }
    bool visible(long long nowMs, bool contentUp) const
    {
        return !contentUp || (m_Shown && nowMs - m_ShownAtMs < kMinReadMs);
    }

private:
    bool m_Shown = false;
    long long m_ShownAtMs = 0;
};

}  // namespace transitiontips

#ifndef TRANSITIONTIPS_NO_QT
#include <QCoreApplication>
#include <QRandomGenerator>
#include <QString>

#include <atomic>
#include <chrono>

namespace transitiontips {

inline int pickRandom(unsigned places, unsigned have)
{
    return pick(places, have, QRandomGenerator::global()->generateDouble());
}

// 「提示：……」；索引不對就是空字串
inline QString text(int index)
{
    if (index < 0 || index >= kTipCount) {
        return QString();
    }
    const Tip& t = kTips[index];
    QString s = QCoreApplication::translate("StreamSegue", t.text);
    if (t.arg != nullptr) {
        s = s.arg(QCoreApplication::translate("StreamSegue", t.arg));
    }
    return QCoreApplication::translate("StreamSegue", "Tip:") + QLatin1Char(' ') + s;
}

// VR 介面的遮罩挑好的那一條，接手頭盔的串流要顯示同一條（看到一半換句子會讀不完）。
// 同一個行程（Quest）直接讀這個值；子行程（Frame）由父行程用環境變數帶過去——只是兩個行程之間傳一個索引，不是使用者設定
inline constexpr const char* kHandoffEnv = "VIPLE_TRANSITION_TIP";
inline std::atomic<int> g_Handoff{-1};

inline int handoff()
{
    const int local = g_Handoff.load(std::memory_order_relaxed);
    if (local >= 0) {
        return local;
    }
    bool ok = false;
    const int v = qEnvironmentVariableIntValue(kHandoffEnv, &ok);
    return ok ? v : -1;
}

// 桌面的轉場頁：主機接通得快的時候一秒多就換成串流畫面，那一條根本來不及讀。記下是哪一條、什麼時候出現的，
// 串流畫面起來時還沒留滿 LoadingGate::kMinReadMs 就在角落再留一次（Session::exec）。頭盔由 LoadingGate 自己管，不走這裡
inline std::atomic<int> g_DesktopTip{-1};
inline std::atomic<qint64> g_DesktopTipAtMs{0};

inline qint64 monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void noteDesktopTip(int index)
{
    g_DesktopTipAtMs.store(monotonicMs(), std::memory_order_relaxed);
    g_DesktopTip.store(index, std::memory_order_relaxed);
}

// 取走（一次轉場只補一次）；讀得夠久或沒有就是空字串
inline QString takeUnreadDesktopTip()
{
    const int index = g_DesktopTip.exchange(-1, std::memory_order_relaxed);
    if (index < 0 || monotonicMs() - g_DesktopTipAtMs.load(std::memory_order_relaxed) >= LoadingGate::kMinReadMs) {
        return QString();
    }
    return text(index);
}

}  // namespace transitiontips
#endif  // TRANSITIONTIPS_NO_QT
