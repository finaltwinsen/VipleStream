#pragma once

#include "settings/streamingpreferences.h"
#include "backend/computermanager.h"

#include "SDL_compat.h"
#include "streaming/input/clientcursor.h"  // §CLIENT-CURSOR

#include <QHash>

struct GamepadState {
    SDL_GameController* controller;
    SDL_JoystickID jsId;
    short index;

#if !SDL_VERSION_ATLEAST(2, 0, 9)
    SDL_Haptic* haptic;
    int hapticMethod;
    int hapticEffectId;
#endif

    SDL_TimerID mouseEmulationTimer;
    uint32_t emulatedMouseButtons;  // §REVIEW-1223 U1：手把模擬滑鼠時按著的滑鼠鍵（1 << BUTTON_*）
    uint32_t lastStartDownTime;

    bool clickpadButtonEmulationEnabled;
    bool emulatedClickpadButtonDown;

#if SDL_VERSION_ATLEAST(2, 0, 14)
    uint16_t gyroReportPeriodMs;
    float lastGyroEventData[SDL_arraysize(SDL_ControllerSensorEvent::data)];
    uint32_t lastGyroEventTime;

    uint16_t accelReportPeriodMs;
    float lastAccelEventData[SDL_arraysize(SDL_ControllerSensorEvent::data)];
    uint32_t lastAccelEventTime;
#endif

    int buttons;
    short lsX, lsY;
    short rsX, rsY;
    unsigned char lt, rt;
};


struct DualSenseOutputReport{
    uint8_t validFlag0;
    uint8_t validFlag1;

    /* For DualShock 4 compatibility mode. */
    uint8_t motorRight;
    uint8_t motorLeft;

    /* Audio controls */
    uint8_t reserved[4];
    uint8_t muteButtonLed;

    uint8_t powerSaveControl;
    uint8_t rightTriggerEffectType;
    uint8_t rightTriggerEffect[DS_EFFECT_PAYLOAD_SIZE];
    uint8_t leftTriggerEffectType;
    uint8_t leftTriggerEffect[DS_EFFECT_PAYLOAD_SIZE];
    uint8_t reserved2[6];

    /* LEDs and lightbar */
    uint8_t validFlag2;
    uint8_t reserved3[2];
    uint8_t lightbarSetup;
    uint8_t ledBrightness;
    uint8_t playerLeds;
    uint8_t lightbarRed;
    uint8_t lightbarGreen;
    uint8_t lightbarBlue;
};

// activeGamepadMask is a short, so we're bounded by the number of mask bits
#define MAX_GAMEPADS 16

#define MAX_FINGERS 2

#define GAMEPAD_HAPTIC_METHOD_NONE 0
#define GAMEPAD_HAPTIC_METHOD_LEFTRIGHT 1
#define GAMEPAD_HAPTIC_METHOD_SIMPLERUMBLE 2

#define GAMEPAD_HAPTIC_SIMPLE_HIFREQ_MOTOR_WEIGHT 0.33
#define GAMEPAD_HAPTIC_SIMPLE_LOWFREQ_MOTOR_WEIGHT 0.8

class SdlInputHandler
{
public:
    explicit SdlInputHandler(StreamingPreferences& prefs, int streamWidth, int streamHeight);

    ~SdlInputHandler();

    void setWindow(SDL_Window* window);

    void handleKeyEvent(SDL_KeyboardEvent* event);

    void handleMouseButtonEvent(SDL_MouseButtonEvent* event);

    void handleMouseMotionEvent(SDL_MouseMotionEvent* event);

    void handleMouseWheelEvent(SDL_MouseWheelEvent* event);

    // §VR M3a X4：XR 射線滑鼠（main thread；由 Session 收 SDL_CODE_XR_* 後呼叫）
    // u16／v16：命中點 UV × 65535（左上為原點）；button：Limelight BUTTON_*；amount：高解析捲動量
    void handleXrPointer(uint16_t u16, uint16_t v16);
    void handleXrButton(int button, bool pressed);
    void handleXrScroll(int amount);
    // §VR M3a：XR 虛擬鍵盤（Win32 VK、Limelight MODIFIER_*、LiSendKeyboardEvent2 的 flags）
    // §KBD-IME-STATE：flags 只有「中/英」為 VIPLE_KBE_FLAG_IME_TOGGLE，其餘為 0
    void handleXrKey(int vk, bool down, uint8_t modifiers, uint8_t flags = 0);
    // §XR-PADMODE：XR 桌面的手把模式——兩支 VR 控制器合成的一支 Xbox 手把（buttons＝Limelight *_FLAG）
    void handleXrGamepad(int buttons, uint8_t lt, uint8_t rt, short lx, short ly, short rx, short ry);

    void handleControllerAxisEvent(SDL_ControllerAxisEvent* event);

    void handleControllerButtonEvent(SDL_ControllerButtonEvent* event);

    void handleControllerDeviceEvent(SDL_ControllerDeviceEvent* event);

    // §SC-HOTPLUG：Steam Controller passthrough 在串流中開到／收掉時由 Session 呼叫
    void setScHidPassthroughPrepared(bool prepared);

#if SDL_VERSION_ATLEAST(2, 0, 14)
    void handleControllerSensorEvent(SDL_ControllerSensorEvent* event);

    void handleControllerTouchpadEvent(SDL_ControllerTouchpadEvent* event);
#endif

#if SDL_VERSION_ATLEAST(2, 24, 0)
    void handleJoystickBatteryEvent(SDL_JoyBatteryEvent* event);
#endif

    void handleJoystickArrivalEvent(SDL_JoyDeviceEvent* event);

    void sendText(QString& string);

    void rumble(uint16_t controllerNumber, uint16_t lowFreqMotor, uint16_t highFreqMotor);

    void rumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger);

    void setMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz);

    void setControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b);

    void setAdaptiveTriggers(uint16_t controllerNumber, DualSenseOutputReport *report);

    void handleTouchFingerEvent(SDL_TouchFingerEvent* event);

    int getAttachedGamepadMask();

    void raiseAllKeys();

    void releaseAllEmulatedMouseButtons();

    void notifyMouseLeave();

    void notifyFocusLost();

    void notifyFocusGained();

    // §CLIENT-CURSOR：協商結果（Session 在連線開始前設定；主執行緒呼叫）
    void setClientCursorEnabled(bool enabled);

    // §CLIENT-CURSOR：common-c 回呼轉送來的狀態／形狀段（主執行緒；
    // chunk 的資料只在呼叫期間有效，純邏輯層會複製留下的段落）
    void handleClientCursorState(const VipleCcState& state);
    void handleClientCursorChunk(const VipleCcShapeChunk& chunk);

    bool isCaptureActive();

    bool isSystemKeyCaptureActive();

    void setCaptureActive(bool active);

    bool isMouseInVideoRegion(int mouseX, int mouseY, int windowWidth = -1, int windowHeight = -1);

    void updateKeyboardGrabState();

    void updatePointerRegionLock();

    static
    QString getUnmappedGamepads();

private:
    enum KeyCombo {
        KeyComboQuit,
        KeyComboUngrabInput,
        KeyComboToggleFullScreen,
        KeyComboToggleStatsOverlay,
        KeyComboToggleMouseMode,
        KeyComboToggleCursorHide,
        KeyComboToggleMinimize,
        KeyComboPasteText,
        KeyComboTogglePointerRegionLock,
        KeyComboQuitAndExit,
        KeyComboToggleFRUC,
        KeyComboCancelTransfer,
        KeyComboXrRecenter,
        KeyComboXrKeyboard,
        KeyComboXrHelp,  // §XR-HOTKEYS：Ctrl+Alt+Shift+H 開關 XR 桌面的快捷鍵說明
        KeyComboMax
    };

    GamepadState*
    findStateForGamepad(SDL_JoystickID id);

    void sendGamepadState(GamepadState* state);

    // §CLIENT-CURSOR：自動模式的執行面（都只可以在主執行緒；m_AbsoluteMouseMode
    // 恆為使用者的設定，本機指標切過去時看的是 absoluteMouseEffective()）
    bool absoluteMouseEffective() const { return m_AbsoluteMouseMode || m_ClientCursorLocal; }
    void clientCursorApply(ClientCursor::Action action, bool remainCaptured);
    bool clientCursorSwitchToLocal();
    void clientCursorSwitchToRelative(bool remainCaptured);
    void clientCursorUserOverride();
    bool clientCursorApplyShapeImage(const ClientCursor::Shape& shape, const SDL_Rect& videoRegion);
    void clientCursorRefreshShape();
    void clientCursorLogSwitch(bool toLocal);

    // 關掉一個手把 slot 並通知 host 它已移除（SDL 移除事件與 §SC-HOTPLUG 共用）
    void releaseGamepadState(GamepadState* state);

    void applyGamepadIgnoreHint(bool scHidPrepared);

    void sendGamepadBatteryState(GamepadState* state, SDL_JoystickPowerLevel level);

    void handleAbsoluteFingerEvent(SDL_TouchFingerEvent* event);

    void emulateAbsoluteFingerEvent(SDL_TouchFingerEvent* event);

    void disableTouchFeedback();

    void handleRelativeFingerEvent(SDL_TouchFingerEvent* event);

    void performSpecialKeyCombo(KeyCombo combo);

    static
    Uint32 longPressTimerCallback(Uint32 interval, void* param);

    static
    Uint32 mouseEmulationTimerCallback(Uint32 interval, void* param);

    static
    Uint32 releaseLeftButtonTimerCallback(Uint32 interval, void* param);

    static
    Uint32 releaseRightButtonTimerCallback(Uint32 interval, void* param);

    static
    Uint32 dragTimerCallback(Uint32 interval, void* param);

    // §REVIEW-1215 R055：讓背景計時器回呼的 token 失效（解構時呼叫）
    static
    void cancelDragTimer();

    static
    void cancelLongPressTimer();
    static
    void invalidateMouseEmulation(int slot);

    SDL_Window* m_Window = nullptr;  // §REVIEW-1103：建構子沒初始化，setWindow 之前讀到的是垃圾值
    bool m_MultiController;
    // §HID-PROBE：探測發現無回應 HID 裝置 → 這場不初始化 JOYSTICK/GAMECONTROLLER
    // （與舊版 HAPTIC）子系統；鍵盤／滑鼠／觸控與所有 Ctrl+Alt+Shift 組合鍵照常。
    // 建構子從 HidProbe::anyUnresponsive() 取值，解構子據此跳過 QuitSubSystem。
    bool m_GamepadDisabled;
    bool m_GamepadMouse;
    bool m_SwapMouseButtons;
    bool m_ReverseScrollDirection;
    bool m_SwapFaceButtons;

    bool m_MouseWasInVideoRegion;
    bool m_PendingMouseButtonsAllUpOnVideoRegionLeave;
    bool m_PointerRegionLockActive;
    bool m_PointerRegionLockToggledByUser;

    int m_GamepadMask;
    GamepadState m_GamepadState[MAX_GAMEPADS];
    // §REVIEW-1103：連同按下時的 flags 一起記（keyCode → flags）。帶 SS_KBE_FLAG_NON_NORMALIZED 按下的 JIS 鍵
    // （¥、＼）原本由 raiseAllKeys 用 flags=0 放開，Sunshine 以 (keyCode, flags) 記狀態對不上 → host 卡鍵。
    QHash<short, char> m_KeysDown;
    bool m_FakeCaptureActive;
    QString m_OldIgnoreDevices;
    QString m_StreamIgnoreDevicesBase;   // 串流期間的忽略清單（不含 SC 家族）
    QString m_OldIgnoreDevicesExcept;
    QStringList m_IgnoreDeviceGuids;
    StreamingPreferences::CaptureSysKeysMode m_CaptureSystemKeysMode;
    int m_MouseCursorCapturedVisibilityState;

    struct {
        KeyCombo keyCombo;
        SDL_Keycode keyCode;
        SDL_Scancode scanCode;
        bool enabled;
    } m_SpecialKeyCombos[KeyComboMax];

    SDL_TouchFingerEvent m_LastTouchDownEvent;
    SDL_TouchFingerEvent m_LastTouchUpEvent;
    SDL_TimerID m_LongPressTimer;
    int m_StreamWidth;
    int m_StreamHeight;
    bool m_AbsoluteMouseMode;
    // §CLIENT-CURSOR：自動切換的狀態（純邏輯在 m_ClientCursor；SDL 那一面在這裡）
    ClientCursor::Controller m_ClientCursor;
    bool m_ClientCursorLocal = false;        // 本機指標顯示中（使用者絕對模式時 m_AbsoluteMouseMode 本來就是 true）
    bool m_ClientCursorDrawOffSent = false;  // 已送 LiSendClientCursorDraw(true)、還沒送回 false
    SDL_Cursor* m_ClientCursorSdlCursor = nullptr;
    uint16_t m_ClientCursorShownShapeId = 0;
    int m_ClientCursorShownDstW = 0;
    int m_ClientCursorShownDstH = 0;
    uint32_t m_ClientCursorButtonMask = 0;
    bool m_ClientCursorButtonHeld = false;
    uint32_t m_ClientCursorLogLastMs = 0;
    uint32_t m_ClientCursorSwitchCount = 0;
    bool m_AbsoluteTouchMode;
    bool m_DisabledTouchFeedback;

    SDL_TouchFingerEvent m_TouchDownEvent[MAX_FINGERS];
    SDL_TimerID m_LeftButtonReleaseTimer;
    SDL_TimerID m_RightButtonReleaseTimer;
    SDL_TimerID m_DragTimer;

    static const int k_ButtonMap[];
};
