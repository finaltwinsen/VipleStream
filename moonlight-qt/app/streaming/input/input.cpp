#include <Limelight.h>
#include "SDL_compat.h"
#include "streaming/session.h"
#include "streaming/xr/xrhotkeys.h"  // §XR-HOTKEYS
#include "settings/mappingmanager.h"
#include "path.h"
#include "utils.h"
#include "backend/hidprobe.h"   // §HID-PROBE

#include <QtGlobal>
#include <QDir>
#include <QGuiApplication>

SdlInputHandler::SdlInputHandler(StreamingPreferences& prefs, int streamWidth, int streamHeight)
    : m_MultiController(prefs.multiController),
      m_GamepadDisabled(HidProbe::anyUnresponsive()),   // §HID-PROBE
      m_GamepadMouse(prefs.gamepadMouse),
      m_SwapMouseButtons(prefs.swapMouseButtons),
      m_ReverseScrollDirection(prefs.reverseScrollDirection),
      m_SwapFaceButtons(prefs.swapFaceButtons),
      m_MouseWasInVideoRegion(false),
      m_PendingMouseButtonsAllUpOnVideoRegionLeave(false),
      m_PointerRegionLockActive(false),
      m_PointerRegionLockToggledByUser(false),
      m_FakeCaptureActive(false),
      m_CaptureSystemKeysMode(prefs.captureSysKeysMode),
      m_MouseCursorCapturedVisibilityState(SDL_DISABLE),
      m_LongPressTimer(0),
      m_StreamWidth(streamWidth),
      m_StreamHeight(streamHeight),
      m_AbsoluteMouseMode(prefs.absoluteMouseMode),
      m_AbsoluteTouchMode(prefs.absoluteTouchMode),
      m_DisabledTouchFeedback(false),
      m_LeftButtonReleaseTimer(0),
      m_RightButtonReleaseTimer(0),
      m_DragTimer(0)
{
    // §CLIENT-CURSOR：使用者設定先餵給模式決定（自動切換不改 m_AbsoluteMouseMode）
    m_ClientCursor.setUserAbsolute(prefs.absoluteMouseMode);

    // System keys are always captured when running without a DE
    if (!WMUtils::isRunningDesktopEnvironment()) {
        m_CaptureSystemKeysMode = StreamingPreferences::CSK_ALWAYS;
    }

    // Allow gamepad input when the app doesn't have focus if requested
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, prefs.backgroundGamepad ? "1" : "0");

#if !SDL_VERSION_ATLEAST(2, 0, 15)
    // For older versions of SDL (2.0.14 and earlier), use SDL_HINT_GRAB_KEYBOARD
    SDL_SetHintWithPriority(SDL_HINT_GRAB_KEYBOARD,
                            m_CaptureSystemKeysMode != StreamingPreferences::CSK_OFF ? "1" : "0",
                            SDL_HINT_OVERRIDE);
#endif

    // Opt-out of SDL's built-in Alt+Tab handling while keyboard grab is enabled
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");

    // Allow clicks to pass through to us when focusing the window. If we're in
    // absolute mouse mode, this will avoid the user having to click twice to
    // trigger a click on the host if the Moonlight window is not focused. In
    // relative mode, the click event will trigger the mouse to be recaptured.
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");

    // VipleStream v1.4.175 §N.6 — 移除 v1.4.171/172/173/174 加的 mouse
    // hint 嘗試, 回到 SDL3 default. 嘗試紀錄 (forward-fix, 不 revert):
    //   v1.4.171: SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE="0" → no-op
    //             (SDL3 在 Linux X11 default 已是 "0")
    //   v1.4.172: SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE="150" → user 報太快
    //   v1.4.173/174: 改成 Settings UI slider, default 100 →
    //                 user 報「不管用多少滑鼠都亂飄, 連 100 也飄」
    //
    // 推測 v1.4.174 亂飄是 SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE 在 SDL3
    // 行為跟 SDL2 不同 (可能已 deprecated 或語意變了), 或者跟 SDL3 內部
    // motion accumulator 衝突. 不再深追, 接受 SDL3 default 行為.
    //
    // 使用者明確 ack「滑鼠的部分不改了, 用原本的就好」, 回到 SDL3 預設
    // (raw delta from XInput2 valuators_raw, 不套任何 multiplier).

    // Enabling extended input reports allows rumble to function on Bluetooth PS4/PS5
    // controllers, but breaks DirectInput applications. We will enable it because
    // it's likely that working rumble is what the user is expecting. If they don't
    // want this behavior, they can override it with the environment variable.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");

    // Populate special key combo configuration
    m_SpecialKeyCombos[KeyComboQuit].keyCombo = KeyComboQuit;
    m_SpecialKeyCombos[KeyComboQuit].keyCode = SDLK_q;
    m_SpecialKeyCombos[KeyComboQuit].scanCode = SDL_SCANCODE_Q;
    m_SpecialKeyCombos[KeyComboQuit].enabled = true;

    m_SpecialKeyCombos[KeyComboUngrabInput].keyCombo = KeyComboUngrabInput;
    m_SpecialKeyCombos[KeyComboUngrabInput].keyCode = SDLK_z;
    m_SpecialKeyCombos[KeyComboUngrabInput].scanCode = SDL_SCANCODE_Z;
    m_SpecialKeyCombos[KeyComboUngrabInput].enabled = QGuiApplication::platformName() != "eglfs";

    m_SpecialKeyCombos[KeyComboToggleFullScreen].keyCombo = KeyComboToggleFullScreen;
    m_SpecialKeyCombos[KeyComboToggleFullScreen].keyCode = SDLK_x;
    m_SpecialKeyCombos[KeyComboToggleFullScreen].scanCode = SDL_SCANCODE_X;
    m_SpecialKeyCombos[KeyComboToggleFullScreen].enabled = QGuiApplication::platformName() != "eglfs";

    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].keyCombo = KeyComboToggleStatsOverlay;
    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].keyCode = SDLK_s;
    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].scanCode = SDL_SCANCODE_S;
    m_SpecialKeyCombos[KeyComboToggleStatsOverlay].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleMouseMode].keyCombo = KeyComboToggleMouseMode;
    m_SpecialKeyCombos[KeyComboToggleMouseMode].keyCode = SDLK_m;
    m_SpecialKeyCombos[KeyComboToggleMouseMode].scanCode = SDL_SCANCODE_M;
    m_SpecialKeyCombos[KeyComboToggleMouseMode].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleCursorHide].keyCombo = KeyComboToggleCursorHide;
    m_SpecialKeyCombos[KeyComboToggleCursorHide].keyCode = SDLK_c;
    m_SpecialKeyCombos[KeyComboToggleCursorHide].scanCode = SDL_SCANCODE_C;
    m_SpecialKeyCombos[KeyComboToggleCursorHide].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleMinimize].keyCombo = KeyComboToggleMinimize;
    m_SpecialKeyCombos[KeyComboToggleMinimize].keyCode = SDLK_d;
    m_SpecialKeyCombos[KeyComboToggleMinimize].scanCode = SDL_SCANCODE_D;
    m_SpecialKeyCombos[KeyComboToggleMinimize].enabled = QGuiApplication::platformName() != "eglfs";

    m_SpecialKeyCombos[KeyComboPasteText].keyCombo = KeyComboPasteText;
    m_SpecialKeyCombos[KeyComboPasteText].keyCode = SDLK_v;
    m_SpecialKeyCombos[KeyComboPasteText].scanCode = SDL_SCANCODE_V;
    m_SpecialKeyCombos[KeyComboPasteText].enabled = true;

    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].keyCombo = KeyComboTogglePointerRegionLock;
    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].keyCode = SDLK_l;
    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].scanCode = SDL_SCANCODE_L;
    m_SpecialKeyCombos[KeyComboTogglePointerRegionLock].enabled = true;

    m_SpecialKeyCombos[KeyComboQuitAndExit].keyCombo = KeyComboQuitAndExit;
    m_SpecialKeyCombos[KeyComboQuitAndExit].keyCode = SDLK_e;
    m_SpecialKeyCombos[KeyComboQuitAndExit].scanCode = SDL_SCANCODE_E;
    m_SpecialKeyCombos[KeyComboQuitAndExit].enabled = true;

    m_SpecialKeyCombos[KeyComboToggleFRUC].keyCombo = KeyComboToggleFRUC;
    m_SpecialKeyCombos[KeyComboToggleFRUC].keyCode = SDLK_f;
    m_SpecialKeyCombos[KeyComboToggleFRUC].scanCode = SDL_SCANCODE_F;
    m_SpecialKeyCombos[KeyComboToggleFRUC].enabled = true;

    // §N.6 (v1.4.103) — Ctrl+Alt+Shift+T: in-session cancel current file
    // transfer (+X is already KeyComboToggleFullScreen, so T for Transfer
    // cancel).
    // §VR M3a X3：Ctrl+Alt+Shift+R — XR 虛擬螢幕重新置中（非 XR 模式只記 log）
    m_SpecialKeyCombos[KeyComboXrRecenter].keyCombo = KeyComboXrRecenter;
    m_SpecialKeyCombos[KeyComboXrRecenter].keyCode = SDLK_r;
    m_SpecialKeyCombos[KeyComboXrRecenter].scanCode = SDL_SCANCODE_R;
    m_SpecialKeyCombos[KeyComboXrRecenter].enabled = true;

    // §VR M3a：Ctrl+Alt+Shift+K — XR 虛擬鍵盤開關（非 XR 模式只記 log）
    m_SpecialKeyCombos[KeyComboXrKeyboard].keyCombo = KeyComboXrKeyboard;
    m_SpecialKeyCombos[KeyComboXrKeyboard].keyCode = SDLK_k;
    m_SpecialKeyCombos[KeyComboXrKeyboard].scanCode = SDL_SCANCODE_K;
    m_SpecialKeyCombos[KeyComboXrKeyboard].enabled = true;

    m_SpecialKeyCombos[KeyComboCancelTransfer].keyCombo = KeyComboCancelTransfer;
    m_SpecialKeyCombos[KeyComboCancelTransfer].keyCode = SDLK_t;
    m_SpecialKeyCombos[KeyComboCancelTransfer].scanCode = SDL_SCANCODE_T;
    m_SpecialKeyCombos[KeyComboCancelTransfer].enabled = true;

    // §XR-HOTKEYS（2026-12-01）：Ctrl+Alt+Shift+H — XR 桌面的快捷鍵說明開關（非 XR 模式只記 log）
    m_SpecialKeyCombos[KeyComboXrHelp].keyCombo = KeyComboXrHelp;
    m_SpecialKeyCombos[KeyComboXrHelp].keyCode = SDLK_h;
    m_SpecialKeyCombos[KeyComboXrHelp].scanCode = SDL_SCANCODE_H;
    m_SpecialKeyCombos[KeyComboXrHelp].enabled = true;

    // §XR-HOTKEYS：說明面板（xrhotkeys.h）列的鍵盤字母要真的是這張表裡的組合鍵。對不上只記 log（不擋串流），
    // 改組合鍵時忘了改說明會在第一場就看得到
    for (const xrhotkeys::Entry& e : xrhotkeys::kEntries) {
        if (e.kind != xrhotkeys::Kind::Keyboard || e.keyboardKey == 0) {
            continue;
        }
        bool found = false;
        for (int i = 0; i < KeyComboMax; i++) {
            if (m_SpecialKeyCombos[i].enabled && m_SpecialKeyCombos[i].keyCode == static_cast<SDL_Keycode>(e.keyboardKey)) {
                found = true;
                break;
            }
        }
        if (!found) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] help table out of sync: Ctrl+Alt+Shift+%c is listed but not handled",
                        e.keyboardKey);
        }
    }

    m_OldIgnoreDevices = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES);
    m_OldIgnoreDevicesExcept = SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT);

    QString streamIgnoreDevices = qgetenv("STREAM_GAMECONTROLLER_IGNORE_DEVICES");
    QString streamIgnoreDevicesExcept = qgetenv("STREAM_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT");

    if (!streamIgnoreDevices.isEmpty() && !streamIgnoreDevices.endsWith(',')) {
        streamIgnoreDevices += ',';
    }
    streamIgnoreDevices += m_OldIgnoreDevices;

    // §SC-HID / §SC-THREAD-OWNER：Session::start() 已 prepare 好 Steam Controller passthrough
    // （vendor 介面開起來了）→ 把 gen-2 SC 全家族加進忽略清單。SDL 的 Steam hidapi 驅動在
    // HIDAPI_GetDeviceDriver() 就被擋下（SDL 3.4.2 已核對：在 SDL_hid_open_path 之前），連開都
    // 不開，不再與 passthrough 搶 feature 暫存器。session 結束由解構子還原舊清單；
    // gamepad.cpp 的 isPrepared() 抑制保留當第二道防線。SDL3 仍認這個 SDL2 hint 名（SDL_hints.h）。
    // §SC-HOTPLUG：串流中 SC 接上／消失時 setScHidPassthroughPrepared() 會用同一份基底重建。
    m_StreamIgnoreDevicesBase = streamIgnoreDevices;

    // STREAM_IGNORE_DEVICE_GUIDS allows to specify additional devices to be ignored when starting
    // the stream in case the scope of STREAM_GAMECONTROLLER_IGNORE_DEVICES is too broad. One such
    // case is "Steam Virtual Gamepad" where everything is under the same VID/PID, but different GUIDs.
    // Multiple GUIDs can be provided, but need to be separated by commas:
    //
    //     <GUID>,<GUID>,<GUID>,...
    //
    QString streamIgnoreDeviceGuids = qgetenv("STREAM_IGNORE_DEVICE_GUIDS");
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    m_IgnoreDeviceGuids = streamIgnoreDeviceGuids.split(',', Qt::SkipEmptyParts);
#else
    m_IgnoreDeviceGuids = streamIgnoreDeviceGuids.split(',', QString::SkipEmptyParts);
#endif

    // For SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, we use the union of SDL_GAMECONTROLLER_IGNORE_DEVICES
    // and STREAM_GAMECONTROLLER_IGNORE_DEVICES while streaming. STREAM_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT
    // overrides SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT while streaming.
    applyGamepadIgnoreHint(Session::get() != nullptr && Session::get()->m_ScHid.isPrepared());
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, streamIgnoreDevicesExcept.toUtf8());

    // §HID-PROBE：有 HID 裝置卡死時，SDL_INIT_JOYSTICK / GAMECONTROLLER 的 hidapi 列舉
    // 會永久阻塞主執行緒（Session::start 在主執行緒 new 本物件，且早於連線）。
    // 這場跳過整組 joystick 初始化。已確認不依賴 joystick 子系統的部分：鍵盤／滑鼠／
    // 觸控 handler、所有 KeyCombo、m_GamepadState 全零（rumble/LED/adaptive trigger
    // 都有 controller != nullptr 守衛）、session.cpp 只在 SDL_CONTROLLER*/SDL_JOY* 事件
    // 到達時才進手把路徑，而子系統沒開就不會有事件。上面已設的 SDL hint 無害。
    if (m_GamepadDisabled) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-HID] SdlInputHandler: joystick/gamecontroller subsystems NOT initialised for this session "
                    "(unresponsive HID device(s) %s) - keyboard/mouse/touch only; unplug and replug the device",
                    HidProbe::describeUnresponsive().toUtf8().constData());
    }
    else {
        // We must initialize joystick explicitly before gamecontroller in order
        // to ensure we receive gamecontroller attach events for gamepads where
        // SDL doesn't have a built-in mapping. By starting joystick first, we
        // can allow mapping manager to update the mappings before GC attach
        // events are generated.
        SDL_assert(!SDL_WasInit(SDL_INIT_JOYSTICK));
        if (SDL_InitSubSystem(SDL_INIT_JOYSTICK) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_InitSubSystem(SDL_INIT_JOYSTICK) failed: %s",
                         SDL_GetError());
        }

        MappingManager mappingManager;
        mappingManager.applyMappings();

        // Flush gamepad arrival and departure events which may be queued before
        // starting the gamecontroller subsystem again. This prevents us from
        // receiving duplicate arrival and departure events for the same gamepad.
        SDL_FlushEvent(SDL_CONTROLLERDEVICEADDED);
        SDL_FlushEvent(SDL_CONTROLLERDEVICEREMOVED);

        // We need to reinit this each time, since you only get
        // an initial set of gamepad arrival events once per init.
        SDL_assert(!SDL_WasInit(SDL_INIT_GAMECONTROLLER));
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) failed: %s",
                         SDL_GetError());
        }

#if !SDL_VERSION_ATLEAST(2, 0, 9)
        SDL_assert(!SDL_WasInit(SDL_INIT_HAPTIC));
        if (SDL_InitSubSystem(SDL_INIT_HAPTIC) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_InitSubSystem(SDL_INIT_HAPTIC) failed: %s",
                         SDL_GetError());
        }
#endif
    }   // §HID-PROBE else

    // Initialize the gamepad mask with currently attached gamepads to avoid
    // causing gamepads to unexpectedly disappear and reappear on the host
    // during stream startup as we detect currently attached gamepads one at a time.
    m_GamepadMask = getAttachedGamepadMask();

    SDL_zero(m_GamepadState);
    SDL_zero(m_LastTouchDownEvent);
    SDL_zero(m_LastTouchUpEvent);
    SDL_zero(m_TouchDownEvent);
}

SdlInputHandler::~SdlInputHandler()
{
    // §CLIENT-CURSOR：收尾兜底（一般路徑在 setCaptureActive(false) 已先還原；
    // 沒送出去或連線已停時 common-c 的閘門會直接回失敗，不影響收尾）
    if (m_ClientCursorDrawOffSent) {
        LiSendClientCursorDraw(false);
        m_ClientCursorDrawOffSent = false;
    }
    if (m_ClientCursorSdlCursor != nullptr) {
        SDL_SetCursor(nullptr);
        SDL_FreeCursor(m_ClientCursorSdlCursor);
        m_ClientCursorSdlCursor = nullptr;
    }

    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].mouseEmulationTimer != 0) {
            Session::get()->notifyMouseEmulationMode(false);
            // §REVIEW-1215 R055：先讓背景回呼的世代失效，再移除計時器
            invalidateMouseEmulation(i);
            SDL_RemoveTimer(m_GamepadState[i].mouseEmulationTimer);
        }
#if !SDL_VERSION_ATLEAST(2, 0, 9)
        if (m_GamepadState[i].haptic != nullptr) {
            SDL_HapticClose(m_GamepadState[i].haptic);
        }
#endif
        if (m_GamepadState[i].controller != nullptr) {
            SDL_GameControllerClose(m_GamepadState[i].controller);
        }
    }

    // §REVIEW-1215 R055：先失效背景計時器回呼，再移除計時器
    cancelLongPressTimer();
    cancelDragTimer();
    SDL_RemoveTimer(m_LongPressTimer);
    SDL_RemoveTimer(m_LeftButtonReleaseTimer);
    SDL_RemoveTimer(m_RightButtonReleaseTimer);
    SDL_RemoveTimer(m_DragTimer);

    // §HID-PROBE：建構子被閘控時子系統根本沒開，不能 Quit（SDL 的 init refcount 會被扣成負）
    if (!m_GamepadDisabled) {
#if !SDL_VERSION_ATLEAST(2, 0, 9)
        SDL_QuitSubSystem(SDL_INIT_HAPTIC);
        SDL_assert(!SDL_WasInit(SDL_INIT_HAPTIC));
#endif

        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        SDL_assert(!SDL_WasInit(SDL_INIT_GAMECONTROLLER));

        SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
        SDL_assert(!SDL_WasInit(SDL_INIT_JOYSTICK));
    }

    // Return background event handling to off
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "0");

    // Restore the ignored devices
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, m_OldIgnoreDevices.toUtf8());
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, m_OldIgnoreDevicesExcept.toUtf8());

#ifdef STEAM_LINK
    // Hide SDL's cursor on Steam Link after quitting the stream.
    // FIXME: We should also do this for other situations where SDL
    // and Qt will draw their own mouse cursors like KMSDRM or RPi
    // video backends.
    SDL_ShowCursor(SDL_DISABLE);
#endif
}

void SdlInputHandler::setWindow(SDL_Window *window)
{
    m_Window = window;
}

void SdlInputHandler::raiseAllKeys()
{
    if (m_KeysDown.isEmpty()) {
        return;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Raising %d keys",
                (int)m_KeysDown.count());

    // §REVIEW-1103：用按下時的 flags 放開（見 input.h m_KeysDown）
    for (auto it = m_KeysDown.cbegin(); it != m_KeysDown.cend(); ++it) {
        LiSendKeyboardEvent2(0x8000 | it.key(), KEY_ACTION_UP, 0, it.value());
    }

    m_KeysDown.clear();
}

void SdlInputHandler::notifyMouseLeave()
{
    // SDL on Windows doesn't send the mouse button up until the mouse re-enters the window
    // after leaving it. This breaks some of the Aero snap gestures, so we'll capture it to
    // allow us to receive the mouse button up events later.
    //
    // On macOS and X11, capturing the mouse allows us to receive mouse motion outside the
    // window (button up already worked without capture).
    if (absoluteMouseEffective() && isCaptureActive()) {
        // NB: Not using SDL_GetGlobalMouseState() because we want our state not the system's
        Uint32 mouseState = SDL_GetMouseState(nullptr, nullptr);
        for (Uint32 button = SDL_BUTTON_LEFT; button <= SDL_BUTTON_X2; button++) {
            if (mouseState & SDL_BUTTON(button)) {
                SDL_CaptureMouse(SDL_TRUE);
                break;
            }
        }
    }
}

void SdlInputHandler::notifyFocusLost()
{
    // §CLIENT-CURSOR：失焦期間不顯示本機指標，先退出（送 draw(false)）；
    // 焦點回來時在 notifyFocusGained 用最新主機狀態重新決定。
    // 全螢幕時既有路徑不放開擷取，這時 remainCaptured=true 直接回到相對模式，
    // 焦點回來不用多一次點擊重新擷取（視窗模式則在下面放開，remainCaptured=false）。
    clientCursorApply(m_ClientCursor.setFocused(false),
                      (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN) != 0);

    // Release mouse cursor when another window is activated (e.g. by using ALT+TAB).
    // This lets user to interact with our window's title bar and with the buttons in it.
    // Doing this while the window is full-screen breaks the transition out of FS
    // (desktop and exclusive), so we must check for that before releasing mouse capture.
    if (!(SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN) && !absoluteMouseEffective()) {
        setCaptureActive(false);
    }

    // Raise all keys that are currently pressed. If we don't do this, certain keys
    // used in shortcuts that cause focus loss (such as Alt+Tab) may get stuck down.
    raiseAllKeys();
}

void SdlInputHandler::notifyFocusGained()
{
    // §CLIENT-CURSOR：焦點回來了，依最新主機狀態重新決定（失焦期間狀態改變了也不在失焦時切）
    clientCursorApply(m_ClientCursor.setFocused(true), isCaptureActive());
}

bool SdlInputHandler::isCaptureActive()
{
    if (SDL_GetRelativeMouseMode()) {
        return true;
    }

    // Some platforms don't support SDL_SetRelativeMouseMode
    return m_FakeCaptureActive;
}

void SdlInputHandler::updateKeyboardGrabState()
{
    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_OFF) {
        return;
    }

    bool shouldGrab = isCaptureActive();
    Uint32 windowFlags = SDL_GetWindowFlags(m_Window);
    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_FULLSCREEN &&
            !(windowFlags & SDL_WINDOW_FULLSCREEN)) {
        // Ungrab if it's fullscreen only and we left fullscreen
        shouldGrab = false;
    }

    // Don't close the window on Alt+F4 when keyboard grab is enabled
    SDL_SetHint(SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4, shouldGrab ? "1" : "0");

#if SDL_VERSION_ATLEAST(2, 0, 15)
    // On SDL 2.0.15+, we can get keyboard-only grab on Win32, X11, and Wayland.
    // SDL 2.0.18 adds keyboard grab on macOS (if built with non-AppStore APIs).
    SDL_SetWindowKeyboardGrab(m_Window, shouldGrab ? SDL_TRUE : SDL_FALSE);
#endif
}

bool SdlInputHandler::isSystemKeyCaptureActive()
{
    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_OFF) {
        return false;
    }

    if (m_Window == nullptr) {
        return false;
    }

    Uint32 windowFlags = SDL_GetWindowFlags(m_Window);
    if (!(windowFlags & SDL_WINDOW_INPUT_FOCUS)
#if SDL_VERSION_ATLEAST(2, 0, 15)
            || !(windowFlags & SDL_WINDOW_KEYBOARD_GRABBED)
#else
            || !(windowFlags & SDL_WINDOW_INPUT_GRABBED)
#endif
            )
    {
        return false;
    }

    if (m_CaptureSystemKeysMode == StreamingPreferences::CSK_FULLSCREEN &&
            !(windowFlags & SDL_WINDOW_FULLSCREEN)) {
        return false;
    }

    return true;
}

void SdlInputHandler::setCaptureActive(bool active)
{
    if (active) {
        // §N.5.linux H1 diagnostic — Linux client (Hyper-V VM / Wayland / 某些
        // desktop env) 可能 silent SDL_SetRelativeMouseMode fail 落 m_FakeCapture
        // path; fake capture 不送 xrel/yrel → host 收 0 deltas → mouse 看似不傳.
        // 拆 short-circuit 為獨立變數方便 log return value + SDL error 訊息.
        const bool relModeSkipped = absoluteMouseEffective();  // §CLIENT-CURSOR：本機指標顯示中也不重新進相對模式
        const int  relModeResult  = relModeSkipped ? 0
                                                   : SDL_SetRelativeMouseMode(SDL_TRUE);
        const char* relModeErr    = (!relModeSkipped && relModeResult < 0)
                                  ? SDL_GetError() : "";
        // If we're in relative mode, try to activate SDL's relative mouse mode
        if (relModeSkipped || relModeResult < 0) {
            // Relative mouse mode didn't work or was disabled, so we'll just hide the cursor
            // §CLIENT-CURSOR：本機指標圖案顯示中不要藏（解碼器重建會走這條）
            SDL_ShowCursor(m_ClientCursorLocal ? SDL_ENABLE : m_MouseCursorCapturedVisibilityState);
            m_FakeCaptureActive = true;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-INPUT] §N.5.linux setCaptureActive: absMouse=%d relModeSkipped=%d "
            "rc=%d err='%s' fakeCapture=%d",
            (int)absoluteMouseEffective(), (int)relModeSkipped, relModeResult,
            relModeErr, (int)m_FakeCaptureActive);
#if defined(Q_OS_LINUX)
        // 診斷散文只在 Linux 有意義（Hyper-V VM console / Wayland 常見）
        if (m_FakeCaptureActive) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-INPUT] §N.5.linux fake capture active — 不送 xrel/yrel; "
                "若 mouse 不傳, 檢查上一行 SDL err 是否 platform constraint");
        }
#endif

        // Synchronize the client and host cursor when activating absolute capture
        if (absoluteMouseEffective()) {
            int mouseX, mouseY;
            int windowX, windowY;

            // We have to use SDL_GetGlobalMouseState() because macOS may not reflect
            // the new position of the mouse when outside the window.
            SDL_GetGlobalMouseState(&mouseX, &mouseY);

            // Convert global mouse state to window-relative
            SDL_GetWindowPosition(m_Window, &windowX, &windowY);
            mouseX -= windowX;
            mouseY -= windowY;

            if (isMouseInVideoRegion(mouseX, mouseY)) {
                // Synthesize a mouse event to synchronize the cursor
                SDL_MouseMotionEvent motionEvent = {};
                motionEvent.type = SDL_MOUSEMOTION;
                motionEvent.timestamp = SDL_GetTicks();
                motionEvent.windowID = SDL_GetWindowID(m_Window);
                motionEvent.x = mouseX;
                motionEvent.y = mouseY;
                handleMouseMotionEvent(&motionEvent);
            }
        }
    }
    else {
        // §CLIENT-CURSOR：放開擷取時先退出本機指標（送 draw(false)、還原指標），
        // 不重新進相對模式；重新擷取時在函式末尾依現況再決定。
        clientCursorApply(m_ClientCursor.setCaptured(false), false);
        if (m_FakeCaptureActive) {
            // Display the cursor again
            SDL_ShowCursor(SDL_ENABLE);
            m_FakeCaptureActive = false;
        }
        else {
            SDL_SetRelativeMouseMode(SDL_FALSE);
        }
    }

    // Update mouse pointer region constraints
    updatePointerRegionLock();

    // Now update the keyboard grab
    updateKeyboardGrabState();

    // §CLIENT-CURSOR：重新擷取之後依現在的主機狀態決定（放開的那條在入口已還原）
    if (active) {
        // 開場時視窗可能早就有焦點，不會再來一次「取得焦點」的事件
        const bool focused = (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        clientCursorApply(m_ClientCursor.setCaptured(true), true);
        clientCursorApply(m_ClientCursor.setFocused(focused), true);
    }
}

void SdlInputHandler::handleTouchFingerEvent(SDL_TouchFingerEvent* event)
{
#if SDL_VERSION_ATLEAST(2, 0, 10)
    if (SDL_GetTouchDeviceType(event->touchId) != SDL_TOUCH_DEVICE_DIRECT) {
        // Ignore anything that isn't a touchscreen. We may get callbacks
        // for trackpads, but we want to handle those in the mouse path.
        return;
    }
#elif defined(Q_OS_DARWIN)
    // SDL2 sends touch events from trackpads by default on
    // macOS. This totally screws our actual mouse handling,
    // so we must explicitly ignore touch events on macOS
    // until SDL 2.0.10 where we have SDL_GetTouchDeviceType()
    // to tell them apart.
    return;
#endif

    if (m_AbsoluteTouchMode) {
        handleAbsoluteFingerEvent(event);
    }
    else {
        handleRelativeFingerEvent(event);
    }
}

void SdlInputHandler::applyGamepadIgnoreHint(bool scHidPrepared)
{
    QString devices = m_StreamIgnoreDevicesBase;
    if (scHidPrepared) {
        if (!devices.isEmpty() && !devices.endsWith(',')) {
            devices += ',';
        }
        devices += ScHidPassthrough::sdlIgnoreDevicesSpec();
    }
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, devices.toUtf8());
    if (scHidPrepared) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[SC-HID] passthrough prepared - SDL gamepad path disabled for %s this session",
                    ScHidPassthrough::sdlIgnoreDevicesSpec());
    }
}
