#include "streaming/session.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "settings/mappingmanager.h"
#include "backend/hidprobe.h"   // §HID-PROBE
#include "streaming/xr/xrhotkeyevent.h"  // §XR-HOTKEYS
#include "streaming/xr/xrstatuslogic.h"  // §VR-HUD

#include <QtMath>
#include <atomic>
#include <cmath>
#include <cstdint>

// How long the Start button must be pressed to toggle mouse emulation
#define MOUSE_EMULATION_LONG_PRESS_TIME 750

// How long between polling the gamepad to send virtual mouse input
#define MOUSE_EMULATION_POLLING_INTERVAL 50

// Determines how fast the mouse will move each interval
#define MOUSE_EMULATION_MOTION_MULTIPLIER 4

// Determines the maximum motion amount before allowing movement
#define MOUSE_EMULATION_DEADZONE 2

// §REVIEW-1215 R055：mouseEmulationTimerCallback 在 SDL 計時器背景執行緒執行，以前直接讀 GamepadState
// 的 lsX/lsY/rsX/rsY（主執行緒同時寫），releaseGamepadState()/解構後還可能讀到已 memset／已釋放的
// 記憶體。改成主執行緒把搖桿值寫進這裡的 atomic 快照，回呼只看靜態 atomic（永遠存活），不持有
// SdlInputHandler 或 GamepadState 指標；param 編碼世代與 slot，取消時世代失效，晚到的回呼直接返回。
static std::atomic<short> s_MouseAxes[MAX_GAMEPADS][4];
static std::atomic<bool> s_MouseActive[MAX_GAMEPADS];
static std::atomic<uint32_t> s_MouseGen[MAX_GAMEPADS];

static void storeMouseEmulationAxes(int slot, const GamepadState* state)
{
    if (slot < 0 || slot >= MAX_GAMEPADS) {
        return;
    }
    s_MouseAxes[slot][0].store(state->lsX, std::memory_order_relaxed);
    s_MouseAxes[slot][1].store(state->lsY, std::memory_order_relaxed);
    s_MouseAxes[slot][2].store(state->rsX, std::memory_order_relaxed);
    s_MouseAxes[slot][3].store(state->rsY, std::memory_order_relaxed);
}

static uint32_t nextMouseEmulationGen(int slot)
{
    uint32_t gen = (s_MouseGen[slot].load(std::memory_order_relaxed) + 1) & 0xFFFFFFu;
    if (gen == 0) {
        gen = 1;
    }
    s_MouseGen[slot].store(gen, std::memory_order_relaxed);
    return gen;
}

static uintptr_t mouseEmulationToken(int slot, uint32_t gen)
{
    return (static_cast<uintptr_t>(gen) << 6) | static_cast<uintptr_t>(slot + 1);
}

// Haptic capabilities (in addition to those from SDL_HapticQuery())
#define ML_HAPTIC_GC_RUMBLE         (1U << 16)
#define ML_HAPTIC_SIMPLE_RUMBLE     (1U << 17)
#define ML_HAPTIC_GC_TRIGGER_RUMBLE (1U << 18)

const int SdlInputHandler::k_ButtonMap[] = {
    A_FLAG, B_FLAG, X_FLAG, Y_FLAG,
    BACK_FLAG, SPECIAL_FLAG, PLAY_FLAG,
    LS_CLK_FLAG, RS_CLK_FLAG,
    LB_FLAG, RB_FLAG,
    UP_FLAG, DOWN_FLAG, LEFT_FLAG, RIGHT_FLAG,
    MISC_FLAG,
    PADDLE1_FLAG, PADDLE2_FLAG, PADDLE3_FLAG, PADDLE4_FLAG,
    TOUCHPAD_FLAG,
};

GamepadState*
SdlInputHandler::findStateForGamepad(SDL_JoystickID id)
{
    int i;

    for (i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].jsId == id) {
            SDL_assert(!m_MultiController || m_GamepadState[i].index == i);
            return &m_GamepadState[i];
        }
    }

    // We can get a spurious removal event if the device is removed
    // before or during SDL_GameControllerOpen(). This is fine to ignore.
    return nullptr;
}

// §XR-PADMODE（2026-11-13）：頭盔 2D 串流的手把模式。固定用第一支（index 0）：很多遊戲只讀第一支 XInput 手把，
// 而頭盔上的 Steam Virtual Gamepad 佔著 index 0 卻不送任何輸入（XR 模式下控制器走 OpenXR）。index 0 還沒有手把時
// 先送一次到達通知，讓 host 插一支 Xbox 手把。
// §XR-HOTKEYS：說明與實作用同一組按鍵常數（xrhotkeys.h 不 include Limelight.h，這裡核對數值）
static_assert(xrhotkeys::kPadBack == BACK_FLAG && xrhotkeys::kPadLB == LB_FLAG && xrhotkeys::kPadRB == RB_FLAG &&
                  xrhotkeys::kPadUp == UP_FLAG && xrhotkeys::kPadDown == DOWN_FLAG && xrhotkeys::kPadA == A_FLAG &&
                  xrhotkeys::kPadY == Y_FLAG,
              "xrhotkeys pad bits must match Limelight's");

// §XR-HOTKEYS／§XR-SCREEN-SIZE（2026-12-01）：XR 桌面（頭盔 2D 串流）時 Back+LB+RB 再加 ↑／↓／A／Y＝螢幕放大／縮小／
// 重新置中／開關快捷鍵說明（結束串流 Start+Back+LB+RB、效能資訊 Back+LB+RB+X 原本就有）。前綴按住／放開也通知（說明面板
// 跟著出現）。回 true＝這一下是組合鍵，呼叫端不要把它送給 host。slot：每支手把各記各的前綴狀態（0..MAX_GAMEPADS，VR 手把模式用最後一格）
// §REVIEW-1215 R055：不修——「前綴按住時按鍵仍送給 host」未查證；吞鍵會改變送給 host 的手把封包，
// 關掉多手把時又被合併迴圈 OR 回來、拔手把時旗標不清，沒有實機驗過，維持原行為。
static bool xrPadHotkey(int slot, int buttons, bool pressed, xrhotkeys::Kind kind)
{
    if (!xrhotkeys::g_Active.load(std::memory_order_relaxed)) {
        return false;
    }
    static bool s_PrefixWas[MAX_GAMEPADS + 1] = {};
    if (slot < 0 || slot > MAX_GAMEPADS) {
        return false;
    }
    const bool prefix = (buttons & xrhotkeys::kPadPrefix) == xrhotkeys::kPadPrefix;
    if (prefix != s_PrefixWas[slot]) {
        s_PrefixWas[slot] = prefix;
        xrhotkeys::postPrefix(prefix, kind);
    }
    const xrhotkeys::Action a = xrhotkeys::padAction(buttons);
    if (a != xrhotkeys::Action::None && pressed) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] %s combo: action %d", xrhotkeys::kindName(kind),
                    static_cast<int>(a));
        xrhotkeys::postAction(a, kind);
        return true;
    }
    return a != xrhotkeys::Action::None;
}

// SDL 手把是不是 Steam Controller（SDL 自己的 hidapi 驅動接手時；直通時 SDL 看不到它）。Steam 的虛擬手把（28DE:11FF，頭盔的控制器
// 也是被包成這個）不算
static xrhotkeys::Kind padKind(SDL_GameController* gc)
{
    if (gc != nullptr && SDL_GameControllerGetVendor(gc) == 0x28DE && SDL_GameControllerGetProduct(gc) != 0x11FF) {
        return xrhotkeys::Kind::SteamController;
    }
    return xrhotkeys::Kind::Gamepad;
}

void SdlInputHandler::handleXrGamepad(int buttons, uint8_t lt, uint8_t rt, short lx, short ly, short rx, short ry)
{
    // §XR-HOTKEYS：頭盔控制器的 Xbox 手把模式也認 Back+LB+RB+…；觸發的那一下送「全放開」給 host
    static int s_LastButtons = 0;
    const bool pressed = (buttons & ~s_LastButtons) != 0;
    s_LastButtons = buttons;
    if (xrPadHotkey(MAX_GAMEPADS, buttons, pressed, xrhotkeys::Kind::VrPadMode)) {
        buttons = 0;
        lt = rt = 0;
        lx = ly = rx = ry = 0;
    }
    if (!(m_GamepadMask & 0x1)) {
        m_GamepadMask |= 0x1;
        LiSendControllerArrivalEvent(0, m_GamepadMask, LI_CTYPE_XBOX,
                                     A_FLAG | B_FLAG | X_FLAG | Y_FLAG | UP_FLAG | DOWN_FLAG | LEFT_FLAG | RIGHT_FLAG |
                                         LB_FLAG | RB_FLAG | PLAY_FLAG | BACK_FLAG | LS_CLK_FLAG | RS_CLK_FLAG,
                                     LI_CCAP_ANALOG_TRIGGERS);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-PADMODE] virtual Xbox controller attached as gamepad 0");
    }
    LiSendMultiControllerEvent(0, m_GamepadMask, buttons, lt, rt, lx, ly, rx, ry);
}

// §REVIEW-1223 U1（上游 040493b8、5b8f7c4f）：手把模擬滑鼠時按著的鍵要自己記，離開模擬、手把拔掉、結束串流時才放得開
static int emulatedMouseButtonForControllerButton(Uint8 button)
{
    switch (button) {
    case SDL_CONTROLLER_BUTTON_A:
        return BUTTON_LEFT;
    case SDL_CONTROLLER_BUTTON_B:
        return BUTTON_RIGHT;
    case SDL_CONTROLLER_BUTTON_X:
        return BUTTON_MIDDLE;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
        return BUTTON_X1;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
        return BUTTON_X2;
    default:
        return 0;
    }
}

static void releaseEmulatedMouseButtons(GamepadState* state)
{
    for (int button = BUTTON_LEFT; button <= BUTTON_X2; button++) {
        if (state->emulatedMouseButtons & (1U << button)) {
            LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, button);
        }
    }
    state->emulatedMouseButtons = 0;
}

void SdlInputHandler::releaseAllEmulatedMouseButtons()
{
    for (int i = 0; i < MAX_GAMEPADS; i++) {
        releaseEmulatedMouseButtons(&m_GamepadState[i]);
    }
}

void SdlInputHandler::sendGamepadState(GamepadState* state)
{
    SDL_assert(m_GamepadMask == 0x1 || m_MultiController);

    // Handle Select+PS as the clickpad button on PS4/5 controllers without a clickpad mapping
    int buttons = state->buttons;
    if (state->clickpadButtonEmulationEnabled) {
        if (state->buttons == (BACK_FLAG | SPECIAL_FLAG)) {
            buttons = MISC_FLAG;
            state->emulatedClickpadButtonDown = true;
        }
        else if (state->emulatedClickpadButtonDown) {
            buttons &= ~MISC_FLAG;
            state->emulatedClickpadButtonDown = false;
        }
    }

    unsigned char lt = state->lt;
    unsigned char rt = state->rt;
    short lsX = state->lsX;
    short lsY = state->lsY;
    short rsX = state->rsX;
    short rsY = state->rsY;

    // When in single controller mode, merge all gamepad state together
    if (!m_MultiController) {
        for (int i = 0; i < MAX_GAMEPADS; i++) {
            if (m_GamepadState[i].index == state->index) {
                buttons |= m_GamepadState[i].buttons;
                if (lt < m_GamepadState[i].lt) {
                    lt = m_GamepadState[i].lt;
                }
                if (rt < m_GamepadState[i].rt) {
                    rt = m_GamepadState[i].rt;
                }

                // We use abs() here instead of qAbs() for get proper integer promotion to
                // correctly handle abs(-32768), which is not representable in a short.
                if (abs(lsX) < abs(m_GamepadState[i].lsX) || abs(lsY) < abs(m_GamepadState[i].lsY)) {
                    lsX = m_GamepadState[i].lsX;
                    lsY = m_GamepadState[i].lsY;
                }
                if (abs(rsX) < abs(m_GamepadState[i].rsX) || abs(rsY) < abs(m_GamepadState[i].rsY)) {
                    rsX = m_GamepadState[i].rsX;
                    rsY = m_GamepadState[i].rsY;
                }
            }
        }
    }

    LiSendMultiControllerEvent(state->index,
                               m_GamepadMask,
                               buttons,
                               lt,
                               rt,
                               lsX,
                               lsY,
                               rsX,
                               rsY);
}

void SdlInputHandler::sendGamepadBatteryState(GamepadState* state, SDL_JoystickPowerLevel level)
{
    uint8_t batteryPercentage;
    uint8_t batteryState;

    // SDL's battery reporting capabilities are quite limited. Notably, we cannot
    // tell the battery level while charging (or even if a battery is present).
    // We also cannot tell the percentage of charge exactly in any case.
    switch (level)
    {
    case SDL_JOYSTICK_POWER_UNKNOWN:
        batteryState = LI_BATTERY_STATE_UNKNOWN;
        batteryPercentage = LI_BATTERY_PERCENTAGE_UNKNOWN;
        break;
    case SDL_JOYSTICK_POWER_WIRED:
        batteryState = LI_BATTERY_STATE_CHARGING;
        batteryPercentage = LI_BATTERY_PERCENTAGE_UNKNOWN;
        break;
    case SDL_JOYSTICK_POWER_EMPTY:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 5;
        break;
    case SDL_JOYSTICK_POWER_LOW:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 20;
        break;
    case SDL_JOYSTICK_POWER_MEDIUM:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 50;
        break;
    case SDL_JOYSTICK_POWER_FULL:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 90;
        break;
    default:
        return;
    }

    LiSendControllerBatteryEvent(state->index, batteryState, batteryPercentage);
}

Uint32 SdlInputHandler::mouseEmulationTimerCallback(Uint32 interval, void *param)
{
    // §REVIEW-1215 R055：唯讀靜態 atomic 快照，不碰 GamepadState／SdlInputHandler
    const uintptr_t token = reinterpret_cast<uintptr_t>(param);
    const int slot = static_cast<int>(token & 0x3Fu) - 1;
    const uint32_t gen = static_cast<uint32_t>((token >> 6) & 0xFFFFFFu);
    if (slot < 0 || slot >= MAX_GAMEPADS ||
        !s_MouseActive[slot].load(std::memory_order_relaxed) ||
        s_MouseGen[slot].load(std::memory_order_relaxed) != gen) {
        return 0;
    }

    const int lsX = s_MouseAxes[slot][0].load(std::memory_order_relaxed);
    const int lsY = s_MouseAxes[slot][1].load(std::memory_order_relaxed);
    const int rsX = s_MouseAxes[slot][2].load(std::memory_order_relaxed);
    const int rsY = s_MouseAxes[slot][3].load(std::memory_order_relaxed);

    int rawX;
    int rawY;

    // Determine which analog stick is currently receiving the strongest input
    if (abs(lsX) + abs(lsY) > abs(rsX) + abs(rsY)) {
        rawX = lsX;
        rawY = -lsY;
    }
    else {
        rawX = rsX;
        rawY = -rsY;
    }

    float deltaX;
    float deltaY;

    // Produce a base vector for mouse movement with increased speed as we deviate further from center
    deltaX = qPow(rawX / 32766.0f * MOUSE_EMULATION_MOTION_MULTIPLIER, 3);
    deltaY = qPow(rawY / 32766.0f * MOUSE_EMULATION_MOTION_MULTIPLIER, 3);

    // Enforce deadzones
    // §REVIEW-1103：原本 delta - DEADZONE 對負值是往外推（−2.1 → −4.1），左／上比右／下靈敏、跨過死區會跳；
    // 改成往零收縮
    deltaX = qAbs(deltaX) > MOUSE_EMULATION_DEADZONE ? std::copysign(qAbs(deltaX) - MOUSE_EMULATION_DEADZONE, deltaX) : 0;
    deltaY = qAbs(deltaY) > MOUSE_EMULATION_DEADZONE ? std::copysign(qAbs(deltaY) - MOUSE_EMULATION_DEADZONE, deltaY) : 0;

    if ((deltaX != 0 || deltaY != 0) &&
        s_MouseActive[slot].load(std::memory_order_relaxed) &&
        s_MouseGen[slot].load(std::memory_order_relaxed) == gen) {
        LiSendMouseMoveEvent((short)deltaX, (short)deltaY);
    }

    return interval;
}

void SdlInputHandler::invalidateMouseEmulation(int slot)
{
    // §REVIEW-1215 R055：取消／釋放手把／解構時讓背景回呼的世代失效
    if (slot < 0 || slot >= MAX_GAMEPADS) {
        return;
    }
    s_MouseActive[slot].store(false, std::memory_order_relaxed);
    nextMouseEmulationGen(slot);
}

void SdlInputHandler::handleControllerAxisEvent(SDL_ControllerAxisEvent* event)
{
    SDL_JoystickID gameControllerId = event->which;
    GamepadState* state = findStateForGamepad(gameControllerId);
    if (state == NULL) {
        return;
    }
    const int slot = static_cast<int>(state - m_GamepadState);

    // Batch all pending axis motion events for this gamepad to save CPU time
    SDL_Event nextEvent;
    for (;;) {
        switch (event->axis)
        {
            case SDL_CONTROLLER_AXIS_LEFTX:
                state->lsX = event->value;
                break;
            case SDL_CONTROLLER_AXIS_LEFTY:
                // Signed values have one more negative value than
                // positive value, so inverting the sign on -32768
                // could actually cause the value to overflow and
                // wrap around to be negative again. Avoid that by
                // capping the value at 32767.
                state->lsY = -qMax(event->value, (short)-32767);
                break;
            case SDL_CONTROLLER_AXIS_RIGHTX:
                state->rsX = event->value;
                break;
            case SDL_CONTROLLER_AXIS_RIGHTY:
                state->rsY = -qMax(event->value, (short)-32767);
                break;
            case SDL_CONTROLLER_AXIS_TRIGGERLEFT:
                state->lt = (unsigned char)(event->value * 255UL / 32767);
                break;
            case SDL_CONTROLLER_AXIS_TRIGGERRIGHT:
                state->rt = (unsigned char)(event->value * 255UL / 32767);
                break;
            default:
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Unhandled controller axis: %d",
                            event->axis);
                return;
        }
        // §REVIEW-1215 R055：把搖桿值同步到背景計時器讀的 atomic 快照
        storeMouseEmulationAxes(slot, state);

        // Check for another event to batch with
        if (SDL_PeepEvents(&nextEvent, 1, SDL_PEEKEVENT, SDL_CONTROLLERAXISMOTION, SDL_CONTROLLERAXISMOTION) <= 0) {
            break;
        }

        event = &nextEvent.caxis;
        if (event->which != gameControllerId) {
            // Stop batching if a different gamepad interrupts us
            break;
        }

        // Remove the next event to batch
        SDL_PeepEvents(&nextEvent, 1, SDL_GETEVENT, SDL_CONTROLLERAXISMOTION, SDL_CONTROLLERAXISMOTION);
    }

    // Only send the gamepad state to the host if it's not in mouse emulation mode
    if (state->mouseEmulationTimer == 0) {
        sendGamepadState(state);
    }
}

void SdlInputHandler::handleControllerButtonEvent(SDL_ControllerButtonEvent* event)
{
    if (event->button >= SDL_arraysize(k_ButtonMap)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "No mapping for gamepad button: %u",
                    event->button);
        return;
    }

    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }
    const int slot = static_cast<int>(state - m_GamepadState);

    if (m_SwapFaceButtons) {
        switch (event->button) {
        case SDL_CONTROLLER_BUTTON_A:
            event->button = SDL_CONTROLLER_BUTTON_B;
            break;
        case SDL_CONTROLLER_BUTTON_B:
            event->button = SDL_CONTROLLER_BUTTON_A;
            break;
        case SDL_CONTROLLER_BUTTON_X:
            event->button = SDL_CONTROLLER_BUTTON_Y;
            break;
        case SDL_CONTROLLER_BUTTON_Y:
            event->button = SDL_CONTROLLER_BUTTON_X;
            break;
        }
    }

    if (event->state == SDL_PRESSED) {
        state->buttons |= k_ButtonMap[event->button];

        if (event->button == SDL_CONTROLLER_BUTTON_START) {
            state->lastStartDownTime = SDL_GetTicks();
        }
        else if (state->mouseEmulationTimer != 0) {
            const int emulatedButton = emulatedMouseButtonForControllerButton(event->button);
            if (emulatedButton != 0) {
                state->emulatedMouseButtons |= (1U << emulatedButton);
                LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, emulatedButton);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_UP) {
                LiSendScrollEvent(1);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) {
                LiSendScrollEvent(-1);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) {
                LiSendHScrollEvent(1);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_LEFT) {
                LiSendHScrollEvent(-1);
            }
        }
    }
    else {
        state->buttons &= ~k_ButtonMap[event->button];

        if (event->button == SDL_CONTROLLER_BUTTON_START) {
            if (SDL_GetTicks() - state->lastStartDownTime > MOUSE_EMULATION_LONG_PRESS_TIME) {
                if (state->mouseEmulationTimer != 0) {
                    // §REVIEW-1215 R055：先失效背景回呼世代，再移除計時器
                    invalidateMouseEmulation(slot);
                    SDL_RemoveTimer(state->mouseEmulationTimer);
                    state->mouseEmulationTimer = 0;
                    releaseEmulatedMouseButtons(state);

                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Mouse emulation deactivated");
                    Session::get()->notifyMouseEmulationMode(false);
                }
                else if (m_GamepadMouse) {
                    // Send the start button up event to the host, since we won't do it below
                    sendGamepadState(state);

                    // §REVIEW-1215 R055：快照目前搖桿值並以世代／slot token 啟動背景回呼（不傳 state 指標）
                    storeMouseEmulationAxes(slot, state);
                    const uint32_t gen = nextMouseEmulationGen(slot);
                    s_MouseActive[slot].store(true, std::memory_order_relaxed);
                    state->mouseEmulationTimer = SDL_AddTimer(
                        MOUSE_EMULATION_POLLING_INTERVAL, SdlInputHandler::mouseEmulationTimerCallback,
                        reinterpret_cast<void*>(mouseEmulationToken(slot, gen)));

                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Mouse emulation active");
                    Session::get()->notifyMouseEmulationMode(true);
                }
            }
        }
        else if (state->mouseEmulationTimer != 0) {
            const int emulatedButton = emulatedMouseButtonForControllerButton(event->button);
            if (emulatedButton != 0 && (state->emulatedMouseButtons & (1U << emulatedButton))) {
                state->emulatedMouseButtons &= ~(1U << emulatedButton);
                LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, emulatedButton);
            }
        }
    }

    // §XR-HOTKEYS：XR 桌面的 Back+LB+RB+↑／↓／A／Y
    // §REVIEW-1215 R055：用陣列 slot（不是 state->index；單手把模式多支控制器 index 都是 0），
    // 讓吞鍵狀態和 sendGamepadState 的遮罩用同一個格子。
    if (xrPadHotkey(slot, state->buttons, event->state == SDL_PRESSED, padKind(state->controller))) {
        LiSendMultiControllerEvent(state->index, m_GamepadMask, 0, 0, 0, 0, 0, 0, 0);
        return;
    }

    // Handle Start+Select+L1+R1 as a gamepad quit combo
    // [VIPLE-PERF] Cache env var — qgetenv allocates a QByteArray per call.
    static const bool s_gamepadQuitEnabled = (qgetenv("NO_GAMEPAD_QUIT") != "1");
    if (state->buttons == (PLAY_FLAG | BACK_FLAG | LB_FLAG | RB_FLAG) && s_gamepadQuitEnabled) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Detected quit gamepad button combo");

        // Push a quit event to the main loop
        SDL_Event event;
        event.type = SDL_QUIT;
        event.quit.timestamp = SDL_GetTicks();
        SDL_PushEvent(&event);

        // Clear buttons down on this gamepad
        LiSendMultiControllerEvent(state->index, m_GamepadMask,
                                   0, 0, 0, 0, 0, 0, 0);
        return;
    }

    // Handle Select+L1+R1+X as a gamepad overlay combo
    if (state->buttons == (BACK_FLAG | LB_FLAG | RB_FLAG | X_FLAG)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Detected stats toggle gamepad combo");

        if (xrstatus::g_PanelActive.load(std::memory_order_relaxed)) {
            Session::get()->vrStatusToggle("gamepad");  // §VR-HUD：頭盔裡看不到效能浮層，改成開關「串流狀態」面板
        }
        else {
            // Toggle the stats overlay
            Session::get()->getOverlayManager().setOverlayState(Overlay::OverlayDebug,
                                                                !Session::get()->getOverlayManager().isOverlayEnabled(Overlay::OverlayDebug));
        }

        // Clear buttons down on this gamepad
        LiSendMultiControllerEvent(state->index, m_GamepadMask,
                                   0, 0, 0, 0, 0, 0, 0);
        return;
    }

    // Only send the gamepad state to the host if it's not in mouse emulation mode
    if (state->mouseEmulationTimer == 0) {
        sendGamepadState(state);
    }
}

#if SDL_VERSION_ATLEAST(2, 0, 14)

void SdlInputHandler::handleControllerSensorEvent(SDL_ControllerSensorEvent* event)
{
    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }

    switch (event->sensor) {
    case SDL_SENSOR_ACCEL:
        if (state->accelReportPeriodMs &&
                SDL_TICKS_PASSED(event->timestamp, state->lastAccelEventTime + state->accelReportPeriodMs) &&
                memcmp(event->data, state->lastAccelEventData, sizeof(event->data)) != 0) {
            memcpy(state->lastAccelEventData, event->data, sizeof(event->data));
            state->lastAccelEventTime = event->timestamp;

            LiSendControllerMotionEvent((uint8_t)state->index, LI_MOTION_TYPE_ACCEL, event->data[0], event->data[1], event->data[2]);
        }
        break;
    case SDL_SENSOR_GYRO:
        if (state->gyroReportPeriodMs &&
                SDL_TICKS_PASSED(event->timestamp, state->lastGyroEventTime + state->gyroReportPeriodMs) &&
                memcmp(event->data, state->lastGyroEventData, sizeof(event->data)) != 0) {
            memcpy(state->lastGyroEventData, event->data, sizeof(event->data));
            state->lastGyroEventTime = event->timestamp;

            // Convert rad/s to deg/s
            LiSendControllerMotionEvent((uint8_t)state->index, LI_MOTION_TYPE_GYRO,
                                        event->data[0] * 57.2957795f,
                                        event->data[1] * 57.2957795f,
                                        event->data[2] * 57.2957795f);
        }
        break;
    }
}

void SdlInputHandler::handleControllerTouchpadEvent(SDL_ControllerTouchpadEvent* event)
{
    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }

    uint8_t eventType;
    switch (event->type) {
    case SDL_CONTROLLERTOUCHPADDOWN:
        eventType = LI_TOUCH_EVENT_DOWN;
        break;
    case SDL_CONTROLLERTOUCHPADUP:
        eventType = LI_TOUCH_EVENT_UP;
        break;
    case SDL_CONTROLLERTOUCHPADMOTION:
        eventType = LI_TOUCH_EVENT_MOVE;
        break;
    default:
        return;
    }

    LiSendControllerTouchEvent((uint8_t)state->index, eventType, event->finger, event->x, event->y, event->pressure);
}

#endif

#if SDL_VERSION_ATLEAST(2, 24, 0)

void SdlInputHandler::handleJoystickBatteryEvent(SDL_JoyBatteryEvent* event)
{
    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }

    sendGamepadBatteryState(state, event->level);
}

#endif

void SdlInputHandler::handleControllerDeviceEvent(SDL_ControllerDeviceEvent* event)
{
    GamepadState* state;

    if (event->type == SDL_CONTROLLERDEVICEADDED) {
        int i;
        const char* name;
        SDL_GameController* controller;
        const char* mapping;
        char guidStr[33];
        uint32_t hapticCaps;

        controller = SDL_GameControllerOpen(event->which);
        if (controller == NULL) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to open gamepad: %s",
                         SDL_GetError());
            return;
        }

        // SDL_CONTROLLERDEVICEADDED can be reported multiple times for the same
        // gamepad in rare cases, because SDL doesn't fixup the device index in
        // the SDL_CONTROLLERDEVICEADDED event if an unopened gamepad disappears
        // before we've processed the add event.
        for (int i = 0; i < MAX_GAMEPADS; i++) {
            if (m_GamepadState[i].controller == controller) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Received duplicate add event for controller index: %d",
                            event->which);
                SDL_GameControllerClose(controller);
                return;
            }
        }

        // We used to use SDL_GameControllerGetPlayerIndex() here but that
        // can lead to strange issues due to bugs in Windows where an Xbox
        // controller will join as player 2, even though no player 1 controller
        // is connected at all. This pretty much screws any attempt to use
        // the gamepad in single player games, so just assign them in order from 0.
        i = 0;

        for (; i < MAX_GAMEPADS; i++) {
            SDL_assert(m_GamepadState[i].controller != controller);
            if (m_GamepadState[i].controller == NULL) {
                // Found an empty slot
                break;
            }
        }

        if (i == MAX_GAMEPADS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "No open gamepad slots found!");
            SDL_GameControllerClose(controller);
            return;
        }

        SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(SDL_GameControllerGetJoystick(controller)),
                                  guidStr, sizeof(guidStr));
        if (m_IgnoreDeviceGuids.contains(guidStr, Qt::CaseInsensitive))
        {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Skipping ignored device with GUID: %s",
                        guidStr);
            SDL_GameControllerClose(controller);
            return;
        }

        // §SC-HID：若 raw HID passthrough 已開到裝置且此手把是 Valve 裝置 (VID 0x28DE)，
        // 抑制標準 SDL gamepad 路徑。保留此路徑會讓 host 同時有 VipleSCHid 虛擬裝置 ＋
        // ViGEm Xbox360，Steam 顯示 Xbox360 而非 Steam Controller。
        // 改為只走 raw HID：input 透過 VipleSCHid 注入，Steam 透過 VID/PID + GetControllerInfo 識別。
        // §SC-TYPE-FIX：用 isPrepared() 而非 isActive()——手把 arrival 在 LiStartConnection 期間
        // 就到，那時讀取執行緒還沒起（isActive 為 false），本機 Steam 鏡像 SC 的「Steam Virtual
        // Gamepad」(28DE:11FF) 會漏過去變成第二份輸入。
        if (SDL_GameControllerGetVendor(controller) == 0x28DE) {
            Session* sess = Session::get();
            if (sess != nullptr && sess->m_ScHid.isPrepared()) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[SC-HID] Suppressing SDL gamepad for Steam Controller "
                            "(VID 0x28DE) — raw HID passthrough active, skipping ViGEm path");
                SDL_GameControllerClose(controller);
                return;
            }
        }

        state = &m_GamepadState[i];
        if (m_MultiController) {
            state->index = i;

#if SDL_VERSION_ATLEAST(2, 0, 12)
            // This will change indicators on the controller to show the assigned
            // player index. For Xbox 360 controllers, that means updating the LED
            // ring to light up the corresponding quadrant for this player.
            SDL_GameControllerSetPlayerIndex(controller, state->index);
#endif
        }
        else {
            // Always player 1 in single controller mode
            state->index = 0;
        }

        state->controller = controller;
        state->jsId = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(state->controller));

        hapticCaps = 0;
#if SDL_VERSION_ATLEAST(2, 0, 18)
        hapticCaps |= SDL_GameControllerHasRumble(controller) ? ML_HAPTIC_GC_RUMBLE : 0;
        hapticCaps |= SDL_GameControllerHasRumbleTriggers(controller) ? ML_HAPTIC_GC_TRIGGER_RUMBLE : 0;
#elif SDL_VERSION_ATLEAST(2, 0, 9)
        // Perform a tiny rumbles to see if haptics are supported.
        // NB: We cannot use zeros for rumble intensity or SDL will not actually call the JS driver
        // and we'll get a (potentially false) success value returned.
        hapticCaps |= SDL_GameControllerRumble(controller, 1, 1, 1) == 0 ? ML_HAPTIC_GC_RUMBLE : 0;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        hapticCaps |= SDL_GameControllerRumbleTriggers(controller, 1, 1, 1) == 0 ? ML_HAPTIC_GC_TRIGGER_RUMBLE : 0;
#endif
#else
        state->haptic = SDL_HapticOpenFromJoystick(SDL_GameControllerGetJoystick(state->controller));
        state->hapticEffectId = -1;
        state->hapticMethod = GAMEPAD_HAPTIC_METHOD_NONE;
        if (state->haptic != nullptr) {
            // Query for supported haptic effects
            hapticCaps = SDL_HapticQuery(state->haptic);
            hapticCaps |= SDL_HapticRumbleSupported(state->haptic) ?
                            ML_HAPTIC_SIMPLE_RUMBLE : 0;

            if ((SDL_HapticQuery(state->haptic) & SDL_HAPTIC_LEFTRIGHT) == 0) {
                if (SDL_HapticRumbleSupported(state->haptic)) {
                    if (SDL_HapticRumbleInit(state->haptic) == 0) {
                        state->hapticMethod = GAMEPAD_HAPTIC_METHOD_SIMPLERUMBLE;
                    }
                }
                if (state->hapticMethod == GAMEPAD_HAPTIC_METHOD_NONE) {
                    SDL_HapticClose(state->haptic);
                    state->haptic = nullptr;
                }
            } else {
                state->hapticMethod = GAMEPAD_HAPTIC_METHOD_LEFTRIGHT;
            }
        }
        else {
            hapticCaps = 0;
        }
#endif

        mapping = SDL_GameControllerMapping(state->controller);
        name = SDL_GameControllerName(state->controller);

        uint16_t vendorId = SDL_GameControllerGetVendor(state->controller);
        uint16_t productId = SDL_GameControllerGetProduct(state->controller);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Gamepad %d (player %d) is: %s (VID/PID: 0x%.4x/0x%.4x) (haptic capabilities: 0x%x) (mapping: %s -> %s)",
                    i,
                    state->index,
                    name != nullptr ? name : "<null>",
                    vendorId,
                    productId,
                    hapticCaps,
                    guidStr,
                    mapping != nullptr ? mapping : "<null>");
        if (mapping != nullptr) {
            SDL_free((void*)mapping);
        }

        // Add this gamepad to the gamepad mask
        if (m_MultiController) {
            // NB: Don't assert that it's unset here because we will already
            // have the mask set for initially attached gamepads to avoid confusing
            // apps running on the host.
            m_GamepadMask |= (1 << state->index);
        }
        else {
            SDL_assert(m_GamepadMask == 0x1);
        }

        SDL_JoystickPowerLevel powerLevel = SDL_JoystickCurrentPowerLevel(SDL_GameControllerGetJoystick(state->controller));

#if SDL_VERSION_ATLEAST(2, 0, 14)
        // On SDL 2.0.14 and later, we can provide enhanced controller information to the host PC
        // for it to use as a hint for the type of controller to emulate.
        uint32_t supportedButtonFlags = 0;
        for (int i = 0; i < (int)SDL_arraysize(k_ButtonMap); i++) {
            if (SDL_GameControllerHasButton(state->controller, (SDL_GameControllerButton)i)) {
                supportedButtonFlags |= k_ButtonMap[i];
            }
        }

        uint32_t capabilities = 0;
        if (SDL_GameControllerGetBindForAxis(state->controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT).bindType == SDL_CONTROLLER_BINDTYPE_AXIS ||
            SDL_GameControllerGetBindForAxis(state->controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT).bindType == SDL_CONTROLLER_BINDTYPE_AXIS) {
            // We assume these are analog triggers if the binding is to an axis rather than a button
            capabilities |= LI_CCAP_ANALOG_TRIGGERS;
        }
        if (hapticCaps & ML_HAPTIC_GC_RUMBLE) {
            capabilities |= LI_CCAP_RUMBLE;
        }
        if (hapticCaps & ML_HAPTIC_GC_TRIGGER_RUMBLE) {
            capabilities |= LI_CCAP_TRIGGER_RUMBLE;
        }
        if (SDL_GameControllerGetNumTouchpads(state->controller) > 0) {
            capabilities |= LI_CCAP_TOUCHPAD;
        }
        if (SDL_GameControllerHasSensor(state->controller, SDL_SENSOR_ACCEL)) {
            capabilities |= LI_CCAP_ACCEL;
        }
        if (SDL_GameControllerHasSensor(state->controller, SDL_SENSOR_GYRO)) {
            capabilities |= LI_CCAP_GYRO;
        }
        if (powerLevel != SDL_JOYSTICK_POWER_UNKNOWN || SDL_VERSION_ATLEAST(2, 24, 0)) {
            capabilities |= LI_CCAP_BATTERY_STATE;
        }
        if (SDL_GameControllerHasLED(state->controller)) {
            capabilities |= LI_CCAP_RGB_LED;
        }

        uint8_t type;
        switch (SDL_GameControllerGetType(state->controller)) {
        case SDL_CONTROLLER_TYPE_XBOX360:
        case SDL_CONTROLLER_TYPE_XBOXONE:
            type = LI_CTYPE_XBOX;
            break;
        case SDL_CONTROLLER_TYPE_PS3:
        case SDL_CONTROLLER_TYPE_PS4:
        case SDL_CONTROLLER_TYPE_PS5:
            type = LI_CTYPE_PS;
            break;
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
#endif
            type = LI_CTYPE_NINTENDO;
            break;
        default:
            // §SC-TYPE-FIX（2026-10-24）：host 把 LI_CTYPE_STEAM 解讀成「輸入走 SC-HID 原始通道」，
            // 不建 ViGEm 手把——SDL 路徑的標準手把狀態因此整個被丟掉。走到這裡的 Valve 裝置
            // 都不是 passthrough 在處理的（passthrough 開著時上面已抑制）：Steam Virtual Gamepad
            // (28DE:11FF)、passthrough 沒開到的 SC、Steam Deck 等，一律當 Xbox 手把回報。
            if (SDL_GameControllerGetVendor(state->controller) == 0x28DE) {
                type = LI_CTYPE_XBOX;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[SC-HID] Valve gamepad 0x28de/0x%04x is not on the raw HID passthrough - "
                            "reporting it as an Xbox controller so the host creates a virtual gamepad",
                            SDL_GameControllerGetProduct(state->controller));
            } else {
                type = LI_CTYPE_UNKNOWN;
            }
            break;
        }

        // If this is a PlayStation controller that doesn't have a touchpad button mapped,
        // we'll allow the Select+PS button combo to act as the touchpad.
        state->clickpadButtonEmulationEnabled =
#if SDL_VERSION_ATLEAST(2, 0, 14)
            SDL_GameControllerGetBindForButton(state->controller, SDL_CONTROLLER_BUTTON_TOUCHPAD).bindType == SDL_CONTROLLER_BINDTYPE_NONE &&
#endif
            type == LI_CTYPE_PS;

        LiSendControllerArrivalEvent(state->index, m_GamepadMask, type, supportedButtonFlags, capabilities);
#else

        // Send an empty event to tell the PC we've arrived
        sendGamepadState(state);
#endif

        // Send a power level if it's known at this time
        if (powerLevel != SDL_JOYSTICK_POWER_UNKNOWN) {
            sendGamepadBatteryState(state, powerLevel);
        }
    }
    else if (event->type == SDL_CONTROLLERDEVICEREMOVED) {
        state = findStateForGamepad(event->which);
        if (state != NULL) {
            releaseGamepadState(state);
        }
    }
}

void SdlInputHandler::releaseGamepadState(GamepadState* state)
{
    if (state->mouseEmulationTimer != 0) {
        Session::get()->notifyMouseEmulationMode(false);
        // §REVIEW-1215 R055：先失效背景回呼世代，再移除計時器、memset state
        invalidateMouseEmulation(static_cast<int>(state - m_GamepadState));
        SDL_RemoveTimer(state->mouseEmulationTimer);
        releaseEmulatedMouseButtons(state);
    }

    SDL_GameControllerClose(state->controller);

#if !SDL_VERSION_ATLEAST(2, 0, 9)
    if (state->haptic != nullptr) {
        SDL_HapticClose(state->haptic);
    }
#endif

    // Remove this from the gamepad mask in MC-mode
    if (m_MultiController) {
        SDL_assert(m_GamepadMask & (1 << state->index));
        m_GamepadMask &= ~(1 << state->index);
    }
    else {
        SDL_assert(m_GamepadMask == 0x1);
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Gamepad %d is gone",
                state->index);

    // Send a final event to let the PC know this gamepad is gone
    LiSendMultiControllerEvent(state->index, m_GamepadMask,
                               0, 0, 0, 0, 0, 0, 0);

    // Clear all remaining state from this slot
    SDL_memset(state, 0, sizeof(*state));
}

void SdlInputHandler::setScHidPassthroughPrepared(bool prepared)
{
    // §SC-HOTPLUG：串流中 Steam Controller 接上／消失時，Session 依 passthrough 狀態重建
    // SDL 忽略清單；開到時再把已經走 SDL 路徑的 Valve 手把（SC 本身或本機 Steam 鏡像它的
    // Steam Virtual Gamepad）收掉，避免 host 同時收到原始通道與 ViGEm 兩份輸入。
    applyGamepadIgnoreHint(prepared);
    if (!prepared) {
        // passthrough 收掉了：之前被抑制的 Valve 手把（例如 Steam Virtual Gamepad）重新走
        // SDL 路徑。重複的 add 由 handleControllerDeviceEvent 自己濾掉。
        if (m_GamepadDisabled) {
            return;
        }
        for (int i = 0; i < SDL_NumJoysticks(); i++) {
            if (!SDL_IsGameController(i) || SDL_JoystickGetDeviceVendor(i) != 0x28DE) {
                continue;
            }
            SDL_ControllerDeviceEvent ev = {};
            ev.type = SDL_CONTROLLERDEVICEADDED;
            ev.timestamp = SDL_GetTicks();
            ev.which = i;
            handleControllerDeviceEvent(&ev);
        }
        return;
    }
    for (int i = 0; i < MAX_GAMEPADS; i++) {
        GamepadState* state = &m_GamepadState[i];
        if (state->controller == nullptr ||
                SDL_GameControllerGetVendor(state->controller) != 0x28DE) {
            continue;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[SC-HID] Releasing SDL gamepad %d (0x28de/0x%04x) - raw HID passthrough took over",
                    state->index, SDL_GameControllerGetProduct(state->controller));
        releaseGamepadState(state);
    }
}

void SdlInputHandler::handleJoystickArrivalEvent(SDL_JoyDeviceEvent* event)
{
    SDL_assert(event->type == SDL_JOYDEVICEADDED);

    if (!SDL_IsGameController(event->which)) {
        char guidStr[33];
        SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(event->which),
                                  guidStr, sizeof(guidStr));
        const char* name = SDL_JoystickNameForIndex(event->which);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Joystick discovered with no mapping: %s %s",
                    name ? name : "<UNKNOWN>",
                    guidStr);
        SDL_Joystick* joy = SDL_JoystickOpen(event->which);
        if (joy != nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Number of axes: %d | Number of buttons: %d | Number of hats: %d",
                        SDL_JoystickNumAxes(joy), SDL_JoystickNumButtons(joy),
                        SDL_JoystickNumHats(joy));
            SDL_JoystickClose(joy);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Unable to open joystick for query: %s",
                        SDL_GetError());
        }
    }
}

void SdlInputHandler::rumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

#if SDL_VERSION_ATLEAST(2, 0, 9)
    if (m_GamepadState[controllerNumber].controller != nullptr) {
        SDL_GameControllerRumble(m_GamepadState[controllerNumber].controller, lowFreqMotor, highFreqMotor, 30000);
    }
#else
    // Check if the controller supports haptics (and if the controller exists at all)
    SDL_Haptic* haptic = m_GamepadState[controllerNumber].haptic;
    if (haptic == nullptr) {
        return;
    }

    // Stop the last effect we played
    if (m_GamepadState[controllerNumber].hapticMethod == GAMEPAD_HAPTIC_METHOD_LEFTRIGHT) {
        if (m_GamepadState[controllerNumber].hapticEffectId >= 0) {
            SDL_HapticDestroyEffect(haptic, m_GamepadState[controllerNumber].hapticEffectId);
        }
    } else if (m_GamepadState[controllerNumber].hapticMethod == GAMEPAD_HAPTIC_METHOD_SIMPLERUMBLE) {
        SDL_HapticRumbleStop(haptic);
    }

    // If this callback is telling us to stop both motors, don't bother queuing a new effect
    if (lowFreqMotor == 0 && highFreqMotor == 0) {
        return;
    }

    if (m_GamepadState[controllerNumber].hapticMethod == GAMEPAD_HAPTIC_METHOD_LEFTRIGHT) {
        SDL_HapticEffect effect;
        SDL_memset(&effect, 0, sizeof(effect));
        effect.type = SDL_HAPTIC_LEFTRIGHT;

        // The effect should last until we are instructed to stop or change it
        effect.leftright.length = SDL_HAPTIC_INFINITY;

        // SDL haptics range from 0-32767 but XInput uses 0-65535, so divide by 2 to correct for SDL's scaling
        effect.leftright.large_magnitude = lowFreqMotor / 2;
        effect.leftright.small_magnitude = highFreqMotor / 2;

        // Play the new effect
        m_GamepadState[controllerNumber].hapticEffectId = SDL_HapticNewEffect(haptic, &effect);
        if (m_GamepadState[controllerNumber].hapticEffectId >= 0) {
            SDL_HapticRunEffect(haptic, m_GamepadState[controllerNumber].hapticEffectId, 1);
        }
    } else if (m_GamepadState[controllerNumber].hapticMethod == GAMEPAD_HAPTIC_METHOD_SIMPLERUMBLE) {
        SDL_HapticRumblePlay(haptic,
                             std::min(1.0, (GAMEPAD_HAPTIC_SIMPLE_HIFREQ_MOTOR_WEIGHT*highFreqMotor +
                                            GAMEPAD_HAPTIC_SIMPLE_LOWFREQ_MOTOR_WEIGHT*lowFreqMotor) / 65535.0),
                             SDL_HAPTIC_INFINITY);
    }
#endif
}

void SdlInputHandler::rumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (m_GamepadState[controllerNumber].controller != nullptr) {
        SDL_GameControllerRumbleTriggers(m_GamepadState[controllerNumber].controller, leftTrigger, rightTrigger, 30000);
    }
#endif
}

void SdlInputHandler::setMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (m_GamepadState[controllerNumber].controller != nullptr) {
        // §REVIEW-1223 U1（上游 dab3e23c）：8 位元裝不下 3 Hz 以下的間隔；超過 1000 Hz 算出 0 會被當成關閉
        const uint16_t reportPeriodMs = reportRateHz ? (uint16_t)SDL_max(1000 / reportRateHz, 1) : 0;

        switch (motionType) {
        case LI_MOTION_TYPE_ACCEL:
            m_GamepadState[controllerNumber].accelReportPeriodMs = reportPeriodMs;
            SDL_GameControllerSetSensorEnabled(m_GamepadState[controllerNumber].controller, SDL_SENSOR_ACCEL, reportRateHz ? SDL_TRUE : SDL_FALSE);
            break;

        case LI_MOTION_TYPE_GYRO:
            m_GamepadState[controllerNumber].gyroReportPeriodMs = reportPeriodMs;
            SDL_GameControllerSetSensorEnabled(m_GamepadState[controllerNumber].controller, SDL_SENSOR_GYRO, reportRateHz ? SDL_TRUE : SDL_FALSE);
            break;
        }
    }
#endif
}

void SdlInputHandler::setControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (m_GamepadState[controllerNumber].controller != nullptr) {
        SDL_GameControllerSetLED(m_GamepadState[controllerNumber].controller, r, g, b);
    }
#endif
}

void SdlInputHandler::setAdaptiveTriggers(uint16_t controllerNumber, DualSenseOutputReport *report){

#if SDL_VERSION_ATLEAST(2, 0, 16)
        // Make sure the controller number is within our supported count
    if (controllerNumber < MAX_GAMEPADS &&   // wire 來的值；<= 會讀到 m_GamepadState[16]（opt B047）
        // and we have a valid controller
        m_GamepadState[controllerNumber].controller != nullptr &&
        // and it's a PS5 controller
        SDL_GameControllerGetType(m_GamepadState[controllerNumber].controller) == SDL_CONTROLLER_TYPE_PS5) {
        SDL_GameControllerSendEffect(m_GamepadState[controllerNumber].controller, report, sizeof(*report));
    }
#endif

    SDL_free(report);
}

QString SdlInputHandler::getUnmappedGamepads()
{
    QString ret;

    // §HID-PROBE：探測發現有 HID 裝置對 control transfer 無回應時，下面的
    // SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) 會在 hidapi 逐裝置同步呼叫
    // HidD_GetProductString 的地方在核心永久阻塞（2026-09-19 事故的 cdb 堆疊就停在
    // 這一行）。兩個呼叫者——啟動 SystemProperties::startAsyncLoad 與每場
    // Session::validateLaunch——都在主執行緒。這一輪直接跳過手把偵測、回空。
    if (HidProbe::anyUnresponsive()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-HID] getUnmappedGamepads skipped: unresponsive HID device(s) %s - "
                    "gamepad detection disabled; unplug and replug the device",
                    HidProbe::describeUnresponsive().toUtf8().constData());
        return ret;
    }

    // §PERF-1113 A31：手把子系統已經開著＝介面的手把導覽（SdlGamepadKeyNavigation::enable()，GUI 啟動時先跑）
    // 開的，對應表已經載入、它也正在用 SDL 的事件佇列。這時只借用（下面的 Init／Quit 只動引用計數）：
    // 不重載對應表，結尾也不清事件——清掉的話導覽會漏掉這段時間剛接上的手把
    const bool alreadyUp = SDL_WasInit(SDL_INIT_GAMECONTROLLER) != 0;

    const bool inited = SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0;
    if (!inited) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) failed: %s",
                     SDL_GetError());
    }

    if (!alreadyUp) {
        MappingManager mappingManager;
        mappingManager.applyMappings();
    }

    int numJoysticks = SDL_NumJoysticks();
    for (int i = 0; i < numJoysticks; i++) {
        if (!SDL_IsGameController(i)) {
            char guidStr[33];
            SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i),
                                      guidStr, sizeof(guidStr));
            const char* name = SDL_JoystickNameForIndex(i);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Unmapped joystick: %s %s",
                        name ? name : "<UNKNOWN>",
                        guidStr);
            SDL_Joystick* joy = SDL_JoystickOpen(i);
            if (joy != nullptr) {
                int numButtons = SDL_JoystickNumButtons(joy);
                int numHats = SDL_JoystickNumHats(joy);
                int numAxes = SDL_JoystickNumAxes(joy);

                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Number of axes: %d | Number of buttons: %d | Number of hats: %d",
                            numAxes, numButtons, numHats);

                if ((numAxes >= 4 && numAxes <= 8) && numButtons >= 8 && numHats <= 1) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Joystick likely to be an unmapped game controller");
                    if (!ret.isEmpty()) {
                        ret += ", ";
                    }

                    // §REVIEW-1215 R055：SDL_JoystickNameForIndex 可回 nullptr，沿用上面 log 的防護值
                    ret += name ? name : "<UNKNOWN>";
                }

                SDL_JoystickClose(joy);
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Unable to open joystick for query: %s",
                            SDL_GetError());
            }
        }
    }

    // Init 失敗時 SDL 自己已經收掉；這裡再 Quit 一次，在借用的情況下會把別人的引用計數扣掉
    if (inited) {
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    }

    if (!alreadyUp) {
        // Flush stale events so they aren't processed by the main session event loop
        SDL_FlushEvents(SDL_JOYDEVICEADDED, SDL_JOYDEVICEREMOVED);
        SDL_FlushEvents(SDL_CONTROLLERDEVICEADDED, SDL_CONTROLLERDEVICEREMAPPED);
    }

    return ret;
}

int SdlInputHandler::getAttachedGamepadMask()
{
    int count;
    int mask;

    if (!m_MultiController) {
        // Player 1 is always present in non-MC mode
        return 0x1;
    }

    // §HID-PROBE：joystick 子系統這場沒有初始化（見 SdlInputHandler 建構子），別去問 SDL。
    // 附帶記錄一個既有事實：Session::startConnectionAsync 在非主執行緒呼叫本函式
    // （上游遺留的 off-main-thread joystick 呼叫）；被閘控時直接回 0 反而更安全，
    // 日後不要「修正」成又去問 SDL。
    if (m_GamepadDisabled) {
        return 0;
    }

    count = mask = 0;
    int numJoysticks = SDL_NumJoysticks();
    for (int i = 0; i < numJoysticks; i++) {
        if (SDL_IsGameController(i)) {
            char guidStr[33];
            SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i),
                                      guidStr, sizeof(guidStr));

            // §REVIEW-1103：協定遮罩只有 MAX_GAMEPADS 位，超過的不算（原本 31 支以上會位移溢位）
            if (!m_IgnoreDeviceGuids.contains(guidStr, Qt::CaseInsensitive) && count < MAX_GAMEPADS)
            {
                mask |= (1 << count++);
            }
        }
    }

    return mask;
}
