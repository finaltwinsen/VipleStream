// VipleStream 2.0 §VR M3a X4 — XrInput：β 的控制器射線滑鼠。
// 設計：vr_architecture.md β 輸入列（射線滑鼠 One-Euro、trigger 左鍵、grip 或 B 右鍵、搖桿 Y 捲動、
// XR FOCUSED 期間忽略平面滑鼠事件、失去 FOCUSED 送全部放開）。
//
// 分工：
//   - XrRay（純數學，可單元測試）：射線與 quad／cylinder 螢幕求交 → UV（0..1，左上為原點）、One-Euro 濾波。
//   - XrInput（只在 XR frame thread 上用）：action set 與綁定、aim pose 定位、慣用手（最近按過 trigger
//     的那隻）、求交、濾波、產生事件。事件經 Options 的 sink（Session 提供，推 SDL_USEREVENT 到 main
//     thread）交給 SdlInputHandler::handleXr*，最後送 LiSendMousePositionEvent／ButtonEvent／HighResScroll。
//   - dev：--xr-test-pointer 不讀控制器，合成一條從頭部射向螢幕、每 4 s 畫一個圓的射線，圓頂點合成一次
//     trigger 按下／放開；求交之後的路徑與真實輸入完全相同。
//
// 綁定：khr/simple_controller、oculus/touch_controller、valve/index_controller；runtime 有
// XR_VALVE_frame_controller_interaction 時另外建議 /interaction_profiles/valve/frame_controller_valve
// （路徑依 Valve OpenXR Unity 套件文件的 Steam Frame Controller Profile；openxr-loader 1.1.59 的標頭沒收錄
// 此擴充。面鍵左右不同：右手 a/b/x/y、左手 dpad_up/left/down/right；SteamVR 2.17.10 已接受這組綁定）。
//
// 鍵盤（M3a）：自繪虛擬鍵盤見 xrkeyboard.h。鍵盤開啟時射線先對鍵盤求交（優先於影像螢幕），命中時
// 不送滑鼠移動；trigger 按下／放開＝按鍵按下／放開；Shift／Ctrl／Alt／Win 黏滯（按一下保持，下一個一般鍵
// 放開後自動放開）。開關：控制器（Touch 左 menu、Index 左 thumbstick click、Frame 左 view）、熱鍵
// Ctrl+Alt+Shift+K、鍵盤上的 ✕。失去 FOCUSED 或關閉鍵盤時放開按住的鍵與修飾鍵。
// §XR-KBD-DRAG（2026-12-23）：鍵盤下緣外的白條可以拖（幾何與狀態在 xrkbdrag.h）；拖動中不送按鍵、不送滑鼠。
// 一般模式下不記錄按了哪些鍵（避免 log 變成 keylogger），只記數量；dev --xr-test-keyboard 才逐鍵記錄。

#pragma once

#include <openxr/openxr.h>

#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

#include "xrkbdrag.h"
#include "xrkeyboard.h"
#include "xrwheel.h"

// §XR-PADMODE（2026-11-13）：XR 桌面（2D 串流）的 Xbox 手把模式送出的狀態。buttons 用 Limelight 的 *_FLAG。
struct XrPadState {
    uint16_t buttons = 0;
    uint8_t lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool operator==(const XrPadState& o) const
    {
        return buttons == o.buttons && lt == o.lt && rt == o.rt && lx == o.lx && ly == o.ly && rx == o.rx && ry == o.ry;
    }
};

namespace XrRay {

struct Vec3 {
    float x, y, z;
};

// 以單位四元數旋轉／反旋轉向量
Vec3 rotate(const XrQuaternionf& q, const Vec3& v);
Vec3 rotateInv(const XrQuaternionf& q, const Vec3& v);

// quad：pose 為中心，local +Z 朝向使用者，寬 w、高 h（公尺）。命中回 true，u 往右、v 往下，0..1。
bool intersectQuad(const XrPosef& pose, float w, float h, const Vec3& origin, const Vec3& dir,
                   float* u, float* v, float* t);

// cylinder：pose 為軸心（local +Y 為軸），可見弧段以 local -Z 為中心、張角 centralAngle，
// 高度 = radius·centralAngle / aspect（與 XrCompositionLayerCylinderKHR 一致）。射線從圓柱內部出發。
bool intersectCylinder(const XrPosef& pose, float radius, float centralAngle, float aspect,
                       const Vec3& origin, const Vec3& dir, float* u, float* v, float* t);

// UV → 螢幕上的世界座標（quad／cylinder）；test pointer 與指標 quad 擺放用
Vec3 quadPoint(const XrPosef& pose, float w, float h, float u, float v);
Vec3 cylinderPoint(const XrPosef& pose, float radius, float centralAngle, float aspect, float u, float v);

// One-Euro 濾波（Casiez 2012）。單一維度；x 與 dt 單位不限，截止頻率單位為 Hz。
class OneEuro
{
public:
    OneEuro(float minCutoff, float beta, float dCutoff) : m_MinCutoff(minCutoff), m_Beta(beta), m_DCutoff(dCutoff) {}
    float filter(float x, float dtSec);
    void reset() { m_Init = false; }
    float lastCutoffHz() const { return m_LastCutoff; }

private:
    float m_MinCutoff, m_Beta, m_DCutoff;
    bool m_Init = false;
    float m_X = 0.0f, m_Dx = 0.0f;
    float m_LastCutoff = 0.0f;
};

// 已知案例自測；回傳失敗數。每個案例呼叫 report(名稱, 是否通過, 細節)
int selfTest(const std::function<void(const char*, bool, const QString&)>& report);

}  // namespace XrRay

struct XrInputSink {
    std::function<void(float u, float v)> pointer;         // 命中點（濾波後），0..1
    std::function<void(int button, bool pressed)> button;  // Limelight BUTTON_LEFT／BUTTON_RIGHT
    std::function<void(int amount)> scroll;                 // 高解析捲動量（120＝一格）
    // §VR-SHELL-SMOOTH（2026-12-22）：有設就改用這個、不呼叫 scroll。同一個單位，但不取整數（取整數時每一步大小不一，看起來抖）
    std::function<void(float amount)> scrollExact;
    // 虛擬鍵盤：Win32 VK、Limelight MODIFIER_*、LiSendKeyboardEvent2 的 flags。
    // flags 只有「中/英」帶 VIPLE_KBE_FLAG_IME_TOGGLE，其餘為 0（§KBD-IME-STATE）
    std::function<void(int vk, bool down, uint8_t modifiers, uint8_t flags)> key;
    // §VR-PLAYER（影片模式）：有設才用。stick＝慣用手搖桿（每格，focused 時；死區內為 0）；menu＝鍵盤開關那顆鍵的上升緣
    // （設了就不開虛擬鍵盤，交給呼叫端，例如切換控制列）；panel＝射線指在控制列上的位置（沒指在上面 u＝v＝-1）、
    // panelClick＝在控制列上按下扳機（那一次的按壓不會變成螢幕上的左鍵）
    std::function<void(float x, float y)> stick;
    std::function<void()> menu;
    std::function<void(float u, float v)> panel;
    std::function<void(float u, float v)> panelClick;
    // §VR-PLAYER：任一手按下的上升緣（focused 時每格都讀，不論控制列在不在、有沒有平面螢幕）。有設 playerButton 就不再把
    // 扳機／B／握把當成滑鼠鍵送出：扳機（沒指在控制列上）、A、B、握把各自交給呼叫端
    enum class PlayerButton { Trigger, A, B, Grip };
    std::function<void(PlayerButton b)> playerButton;
    // §VR-SHELL（頭盔 VR 介面，backend/xrshell.cpp）：介面與影片模式共用同一個 session，上面這組影片模式的出口一直都設著，
    // 由 playerActive 在執行期決定用哪一套：true＝影片模式（同只設 playerButton 的行為）；false＝一般射線滑鼠（扳機＝左鍵、
    // 握把＝右鍵、搖桿捲動、選單鍵開關鍵盤；不呼叫 playerButton／menu／stick）。沒設＝看 playerButton 有沒有設
    std::function<bool()> playerActive;
    // §VR-SHELL：一般模式下 B 的上升緣交給呼叫端（介面的「返回」），不當成右鍵。沒設＝B 照舊是右鍵
    std::function<void()> back;
    // §VR-EXIT-COMBO：A＋X＋扳機＋握把同時按住（各取任一手）的上升緣＝結束串流。VR 串流與 XR 桌面沒有平面視窗，
    // 實體鍵盤的 Ctrl+Alt+Shift+Q 收不到、頭盔手把也不是 SDL 手把（Start+Select+L1+R1 不會觸發）。沒設＝不偵測
    std::function<void()> exitCombo;
    // §VR-WHEEL：PCVR 時兩支搖桿同時按住 1.5 秒切換方向盤模式，on＝切換後的狀態（frame thread 呼叫，只推事件）。沒設＝不偵測
    std::function<void(bool on)> wheelToggled;
    // §VR-HUD：PCVR 時同一手按住選單鍵＋按下搖桿 1 秒＝開關「串流狀態」面板（frame thread 呼叫，只推事件）。沒設＝不偵測
    std::function<void()> statusToggle;
    // §VR-RECENTER（2026-11-09）：一般模式（不是影片模式）長按選單鍵（開關鍵盤那顆）kRecenterHoldNs＝把螢幕／介面重新擺到正前方。
    // 短按照舊開關鍵盤（改成放開時才切換，長按就不切）。XrContext 沒設時自己接到 requestRecenter()
    std::function<void()> recenter;
    // §XR-PADMODE：有設 gamepad 才有手把模式（只有 2D 串流設；介面與影片模式不設）。操作與 VR 串流一致：
    // 兩支選單鍵同時按住 2 秒＝切換 Xbox 手把模式（padMode 回報切換後的狀態）、兩支搖桿同時按住 1.5 秒＝切換方向盤
    // （wheelToggled）。手把模式開著時不送射線滑鼠，兩支控制器合成一支 Xbox 手把，狀態有變就呼叫 gamepad。
    std::function<void(const XrPadState& s)> gamepad;
    std::function<void(bool on)> padMode;
    // §XR-SCREEN-SIZE／§XR-HOTKEYS（2026-12-01，只有 2D 串流設）：按住選單鍵（開關鍵盤那顆）時——
    // 同一手的搖桿上／下＝螢幕放大／縮小（dir ±1，按住約每 0.25 秒再一步）、按下搖桿＝開關快捷鍵說明。
    // 用過任一個，這次的按住就不算短按（不開鍵盤）也不算長按（不重新置中）；按住選單鍵期間搖桿不捲動
    std::function<void(int dir)> screenSize;
    std::function<void()> helpToggle;
    // §XR-HOTKEYS：按住選單鍵（有設 helpToggle 時）。held＝true 在按下後 0.35 秒、false 在放開時（說明面板跟著出現）
    std::function<void(bool held)> menuHeld;
};

class XrInput
{
public:
    struct Screen {
        bool valid = false;
        bool cylinder = false;
        XrPosef pose = {};  // quad：中心；cylinder：軸心
        float widthM = 0.0f;  // quad 寬
        float heightM = 0.0f;  // quad 高
        float radiusM = 0.0f;  // cylinder
        float angleRad = 0.0f;
        float aspect = 16.0f / 9.0f;
        // 虛擬鍵盤 quad（XrContext 擺放；鍵盤開啟且擺好時 kbValid）
        bool kbValid = false;
        XrPosef kbPose = {};
        float kbWidthM = 0.0f;
        float kbHeightM = 0.0f;
        // §VR-PLAYER：控制列 quad（優先於影像螢幕；360° 模式沒有螢幕、只有它）
        bool panelValid = false;
        XrPosef panelPose = {};
        float panelWidthM = 0.0f;
        float panelHeightM = 0.0f;
    };

    XrInput(const XrInputSink& sink, bool testPointer, const QString& testKeyboardText = QString());
    ~XrInput();

    // bring-up 執行緒：建 action set、actions、各 profile 綁定、attach、aim action space
    bool create(XrInstance instance, XrSession session, const QStringList& enabledExts, QString* error);
    void destroy();

    XrActionSet actionSet() const { return m_Set; }
    XrSpace eyeGazeSpace() const { return m_EyeGazeSpace; }

    // frame thread：XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED
    void onProfileChanged();

    // frame thread：xrSyncActions 之後每幀呼叫
    void update(XrTime displayTime, XrSpace local, XrSpace view, const Screen& screen, bool focused, uint64_t nowNs);

    // frame thread：目前命中點（世界座標，LOCAL 空間），沒命中回 false
    bool pointerPose(XrPosef* pose) const;

    // frame thread：10 s 彙總（呼叫後清零）
    QString takeStatsLine();

    // §XR-PADMODE：方向盤模式的初始值與轉向總角度（bring-up 時設一次）
    void setWheel(bool on, int rangeDeg)
    {
        m_WheelOn = on;
        m_WheelRangeDeg = rangeDeg;
    }
    bool padMode() const { return m_PadMode; }
    // §XR-HOTKEYS：頭盔控制器最後一次有實際輸入（按鍵、扳機、握把、搖桿推過半）的時刻（SDL_GetTicks 毫秒）。任何執行緒
    uint32_t activityMs() const { return m_ActivityMs.load(std::memory_order_relaxed); }

    // ── 虛擬鍵盤 ──
    // 任何執行緒：要求切換開關（熱鍵），frame thread 下一幀處理
    void requestKeyboardToggle() { m_KbToggleReq.fetch_add(1, std::memory_order_acq_rel); }
    // §VR-SHELL：任何執行緒：要求開（true）或關鍵盤（介面的文字欄位拿到／失去焦點），frame thread 下一幀處理
    void requestKeyboardOpen(bool open) { m_KbSetReq.store(open ? 1 : 0, std::memory_order_release); }
    // frame thread
    bool keyboardOpen() const { return m_KbOpen; }
    const XrKeyboard& keyboard() const { return m_Kb; }
    uint8_t stickyModifiers() const { return m_Sticky; }
    // 鍵盤貼圖要畫哪一種狀態：黏滯修飾鍵｜Caps 鎖定｜頁面（XrKeyboard::kMod*／kState*）
    uint8_t keyboardRenderState() const { return static_cast<uint8_t>((m_Sticky & 0x0F) | m_KbLocks); }
    // 貼圖需要重畫（黏滯修飾鍵變了）；取回即清除
    bool takeKeyboardDirty() { const bool d = m_KbDirty; m_KbDirty = false; return d; }
    // 高亮：目前射線指著的鍵（-1＝沒有）與是否按住中
    // §XR-KBD-DRAG：白條的狀態（0＝平常、1＝射線指著、2＝拖動中）
    int keyboardBarState() const { return m_KbDrag.active() ? 2 : (m_KbBarHover ? 1 : 0); }
    // §XR-KBD-DRAG：拖動中這一格鍵盤中心要移到哪（LOCAL 空間）；取回即清除，沒有回 false
    bool takeKeyboardMove(XrVector3f* center)
    {
        if (!m_KbMoveReq) {
            return false;
        }
        m_KbMoveReq = false;
        *center = m_KbMovePos;
        return true;
    }
    int keyboardHover(bool* pressed) const { *pressed = m_KbActiveKey >= 0 && m_KbActiveKey == m_KbHover; return m_KbHover; }

private:
    void releaseAll(const char* why);
    void setKeyboardOpen(bool open, const char* why);
    void releaseKeyboard(const char* why);
    void kbPress(int idx);
    void kbRelease();
    void sendKey(int vk, bool down, uint8_t mods, uint8_t flags = 0);
    bool syntheticKeyboardRay(XrTime t, XrSpace local, XrSpace view, const Screen& s, uint64_t nowNs,
                              XrRay::Vec3* origin, XrRay::Vec3* dir, bool* trigger);
    void setButton(int idx, bool pressed);
    bool padBool(XrAction a, int hand);
    bool updatePad(XrTime displayTime, XrSpace local, uint64_t nowNs);
    void setPadMode(bool on, const char* why);
    bool locateAim(int hand, XrTime t, XrSpace local, XrRay::Vec3* origin, XrRay::Vec3* dir);
    bool syntheticRay(XrTime t, XrSpace local, XrSpace view, const Screen& s, uint64_t nowNs,
                      XrRay::Vec3* origin, XrRay::Vec3* dir, bool* trigger);

    XrInputSink m_Sink;
    bool m_TestPointer;
    XrInstance m_Instance = XR_NULL_HANDLE;
    XrSession m_Session = XR_NULL_HANDLE;
    XrPath m_Hands[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrActionSet m_Set = XR_NULL_HANDLE;
    XrAction m_Aim = XR_NULL_HANDLE;
    XrAction m_Trigger = XR_NULL_HANDLE;
    XrAction m_Squeeze = XR_NULL_HANDLE;
    XrAction m_Secondary = XR_NULL_HANDLE;
    XrAction m_Primary = XR_NULL_HANDLE;  // §VR-PLAYER：A（影片模式的播放／暫停；串流時沒有用到）
    // §VR-EXIT-COMBO：A 只綁右手 a。不能沿用 m_Primary：Touch 的 m_Primary 也綁左手 x，
    // 單手 X＋扳機＋握把就會成立（code review 抓到）
    XrAction m_ComboA = XR_NULL_HANDLE;
    XrAction m_ComboX = XR_NULL_HANDLE;   // §VR-EXIT-COMBO：X（Frame 在右手、Touch 在左手；Index 沒有）
    bool m_PlayerWas[4][2] = {};          // §VR-PLAYER：PlayerButton × 手 的上一格狀態
    XrAction m_Stick = XR_NULL_HANDLE;
    XrAction m_KbToggleAction = XR_NULL_HANDLE;
    bool m_KbToggleWas[2] = {false, false};
    uint64_t m_MenuDownNs[2] = {0, 0};      // §VR-RECENTER：選單鍵按下的時刻（一般模式）
    bool m_MenuLongFired[2] = {false, false};  // 這次按住已經觸發重新置中（放開時不切鍵盤）
    XrSpace m_AimSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    // §XR-PADMODE：手把模式多讀的鍵。Frame：右手 a/b/x/y＝A/B/X/Y、左手 dpad＝十字鍵、shoulder＝LB/RB、
    // 右手 menu＝Start、左手 view＝Back；Touch／Index 沒有的鍵就不綁
    XrAction m_PadA = XR_NULL_HANDLE, m_PadB = XR_NULL_HANDLE, m_PadX = XR_NULL_HANDLE, m_PadY = XR_NULL_HANDLE;
    XrAction m_PadUp = XR_NULL_HANDLE, m_PadDown = XR_NULL_HANDLE, m_PadLeft = XR_NULL_HANDLE, m_PadRight = XR_NULL_HANDLE;
    XrAction m_PadBumper = XR_NULL_HANDLE, m_PadStickClick = XR_NULL_HANDLE;
    XrAction m_PadStart = XR_NULL_HANDLE, m_PadBack = XR_NULL_HANDLE;
    bool m_PadBound = false;     // 至少有一個 profile 接受了手把模式的綁定
    bool m_PadMode = false;
    XrPadState m_PadSent;
    xrwheel::Hold m_PadMenuHold;   // 兩支選單鍵
    xrwheel::Hold m_PadWheelHold;  // 兩支搖桿
    xrwheel::Wheel m_Wheel;
    bool m_WheelOn = false;
    int m_WheelRangeDeg = 360;
    uint64_t m_StatPadSends = 0;
    XrAction m_EyeGazeAction = XR_NULL_HANDLE;
    XrSpace m_EyeGazeSpace = XR_NULL_HANDLE;

    int m_Dominant = 1;  // 0 左、1 右
    bool m_TriggerDown[2] = {false, false};
    bool m_Pressed[2] = {false, false};  // [0] 左鍵、[1] 右鍵（已送出 press、尚未 release）
    bool m_PlayerModeWas = false;        // §REVIEW-1104：上一格是否影片模式（上升緣放開滑鼠鍵並關鍵盤）
    bool m_WasFocused = false;

    XrRay::OneEuro m_FiltU, m_FiltV;
    uint64_t m_LastFilterNs = 0;
    bool m_Hit = false;
    float m_U = 0.0f, m_V = 0.0f;       // 濾波後
    float m_SentU = -1.0f, m_SentV = -1.0f;
    XrPosef m_HitPose = {};
    float m_ScrollAccum = 0.0f;
    XrTime m_LastScrollTime = 0;  // §VR-SHELL-SMOOTH：上一格的顯示時間（捲動量照它算，不照執行緒醒來的時間）

    // dev test pointer
    uint64_t m_TestStartNs = 0;
    bool m_TestTriggerDown = false;
    int m_TestLastCycle = -1;

    // 虛擬鍵盤
    XrKeyboard m_Kb;
    bool m_KbOpen = false;
    bool m_KbDirty = true;
    std::atomic<int> m_KbToggleReq{0};
    std::atomic<int> m_KbSetReq{-1};  // §VR-SHELL：-1＝沒有要求、0＝關、1＝開
    bool m_BackWas = false;           // §VR-SHELL：B 上一格（back 的上升緣）
    bool m_ComboWas = false;          // §VR-EXIT-COMBO：上一格是否整組按住
    // §XR-HOTKEYS／§XR-SCREEN-SIZE
    std::atomic<uint32_t> m_ActivityMs{0};
    uint32_t m_ActSig = 0;                   // 上一格的輸入狀態摘要（變了＝有輸入）
    uint64_t m_MenuStickNextNs[2] = {0, 0};  // 選單鍵＋搖桿調大小：下一步的時刻（0＝搖桿在中間）
    bool m_MenuClickWas[2] = {false, false};
    bool m_MenuHeldSent = false;
    uint8_t m_Sticky = 0;          // 黏滯修飾鍵（XrKeyboard::kMod*）
    uint8_t m_KbLocks = 0;         // §KBD-CAPS／§KBD-NUMPAD：Caps 鎖定與頁面（XrKeyboard::kState*）；關鍵盤時歸零
    int m_KbHover = -1;            // 射線指著的鍵
    int m_KbActiveKey = -1;        // 已送出按下、尚未放開的一般鍵
    uint8_t m_KbActiveMods = 0;    // 該鍵按下時送出的修飾鍵
    bool m_KbTrigPrev = false;
    // 審查 11-21：失焦或離開手把模式後，下一格讀到扳機時把上一格狀態對齊實際狀態（吞掉假的上升緣）
    bool m_SwallowTriggerRise = false;
    bool m_TrigOnKb = false;       // 這次 trigger 按下發生在鍵盤上：放開前不轉成滑鼠左鍵
    bool m_KbHit = false;
    // §XR-KBD-DRAG
    xrkbdrag::Drag m_KbDrag;
    bool m_KbBarHover = false;
    bool m_KbMoveReq = false;
    XrVector3f m_KbMovePos = {};
    uint64_t m_StatKeys = 0;
    // §VR-PLAYER：控制列
    bool m_PanelHit = false;
    bool m_TrigOnPanel = false;    // 這次扳機按下發生在控制列上：放開前不轉成螢幕上的左鍵

    // dev --xr-test-keyboard
    static constexpr int kTestKbDrag = -2;  // §XR-KBD-DRAG："{drag}" 這一步拖白條（往右 15 cm、往上 10 cm）
    struct TestKbStep {
        int key;  // -1＝空的一步
        bool holdPast = false;  // 這一步按下後不放，一直按到下一步的前半（測「按鍵讓鍵盤消失之後扳機還按著」）
    };
    XrRay::Vec3 m_TestKbLastOrigin = {0, 0, 0};  // 上一次合成射線（鍵盤關掉之後沿用同一條）
    XrRay::Vec3 m_TestKbLastDir = {0, 0, -1};
    bool m_TestKbHaveLast = false;
    int m_TestKbDragStep = -1;                   // §XR-KBD-DRAG：m_TestKbDragFrom 是哪一步量的
    XrRay::Vec3 m_TestKbDragFrom = {0, 0, 0};    // 這一步開始時白條的中心
    QString m_TestKbText;
    std::vector<TestKbStep> m_TestKbSteps;
    uint64_t m_TestKbStartNs = 0;
    uint64_t m_TestKbShownNs = 0;  // 鍵盤第一次顯示（序列從這裡起算，不受貼圖準備時間影響）
    bool m_TestKbOpened = false;
    bool m_TestKbDone = false;
    int m_TestKbSent = 0;

    // 10 s 統計
    uint64_t m_StatFrames = 0, m_StatHits = 0, m_StatMoves = 0, m_StatButtons = 0, m_StatScrolls = 0;
    double m_StatLatencySumMs = 0.0;
    uint64_t m_StatLatencyN = 0;
};
