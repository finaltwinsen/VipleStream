#pragma once

// §INPUT-RESEND-HELD：記錄 client 目前還按著的鍵盤鍵、滑鼠鍵與手把狀態。
//
// 為什麼要有：host 在控制連線重連時會放開「斷線前從控制連線按下」的輸入（held_inputs.h），
// 若使用者一路按住 W 或搖桿沒放開，重連後 host 不會再收到重複按下。
// 這裡只放純 C 狀態機（static inline、不配置記憶體、不加鎖），由 InputStream.c 用 heldInputMutex 保護；
// 單元測試在 moonlight-qt/tests/input_held/。

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define INPUT_HELD_MAX_KEYS 64
#define INPUT_HELD_MAX_MOUSE_BUTTONS 31
#define INPUT_HELD_MAX_GAMEPADS 16
#define INPUT_HELD_MAX_ITEMS (INPUT_HELD_MAX_KEYS + INPUT_HELD_MAX_MOUSE_BUTTONS + INPUT_HELD_MAX_GAMEPADS)

typedef struct _INPUT_HELD_KEY_ENTRY {
    short keyCode;  // 保留呼叫端原值（例如 0x8000 | vk），比對時遮掉 bit 15
    char modifiers;
    char flags;
} INPUT_HELD_KEY_ENTRY, *PINPUT_HELD_KEY_ENTRY;

typedef struct _INPUT_HELD_GAMEPAD_STATE {
    short activeGamepadMask;
    int buttonFlags;
    unsigned char leftTrigger;
    unsigned char rightTrigger;
    short leftStickX;
    short leftStickY;
    short rightStickX;
    short rightStickY;
    bool active;
} INPUT_HELD_GAMEPAD_STATE, *PINPUT_HELD_GAMEPAD_STATE;

typedef struct _INPUT_HELD_STATE {
    INPUT_HELD_KEY_ENTRY keys[INPUT_HELD_MAX_KEYS];
    int keyCount;
    uint32_t mouseButtonMask;
    INPUT_HELD_GAMEPAD_STATE gamepads[INPUT_HELD_MAX_GAMEPADS];
} INPUT_HELD_STATE, *PINPUT_HELD_STATE;

typedef enum _INPUT_HELD_KIND {
    INPUT_HELD_KEY = 1,
    INPUT_HELD_MOUSE_BUTTON = 2,
    INPUT_HELD_GAMEPAD = 3
} INPUT_HELD_KIND;

typedef struct _INPUT_HELD_ITEM {
    INPUT_HELD_KIND kind;
    union {
        INPUT_HELD_KEY_ENTRY key;
        int mouseButton;
        struct {
            short controllerNumber;
            INPUT_HELD_GAMEPAD_STATE state;
        } gamepad;
    } u;
} INPUT_HELD_ITEM, *PINPUT_HELD_ITEM;

static inline void inputHeldReset(PINPUT_HELD_STATE state) {
    memset(state, 0, sizeof(*state));
}

static inline unsigned char inputHeldModifierBit(short keyCode) {
    uint16_t vk = (uint16_t)keyCode & 0x7FFFu;
    switch (vk) {
        case 0x10u:  // VK_SHIFT
        case 0xA0u:  // VK_LSHIFT
        case 0xA1u:  // VK_RSHIFT
            return 0x01u;  // MODIFIER_SHIFT
        case 0x11u:  // VK_CONTROL
        case 0xA2u:  // VK_LCONTROL
        case 0xA3u:  // VK_RCONTROL
            return 0x02u;  // MODIFIER_CTRL
        case 0x12u:  // VK_MENU
        case 0xA4u:  // VK_LMENU
        case 0xA5u:  // VK_RMENU
            return 0x04u;  // MODIFIER_ALT
        case 0x5Bu:  // VK_LWIN
        case 0x5Cu:  // VK_RWIN
            return 0x08u;  // MODIFIER_META
        default:
            return 0u;
    }
}

static inline bool inputHeldIsModifierKey(short keyCode) {
    return inputHeldModifierBit(keyCode) != 0u;
}

static inline void inputHeldKeyDown(PINPUT_HELD_STATE state, short keyCode, char modifiers, char flags) {
    uint16_t norm = (uint16_t)keyCode & 0x7FFFu;
    for (int i = 0; i < state->keyCount; i++) {
        if ((((uint16_t)state->keys[i].keyCode) & 0x7FFFu) == norm && state->keys[i].flags == flags) {
            state->keys[i].modifiers = modifiers;
            return;
        }
    }
    // 滿 64 個就不再記新的，不可覆寫舊項目
    if (state->keyCount >= INPUT_HELD_MAX_KEYS) {
        return;
    }
    state->keys[state->keyCount].keyCode = keyCode;
    state->keys[state->keyCount].modifiers = modifiers;
    state->keys[state->keyCount].flags = flags;
    state->keyCount++;
}

static inline void inputHeldKeyUp(PINPUT_HELD_STATE state, short keyCode, char flags) {
    uint16_t norm = (uint16_t)keyCode & 0x7FFFu;
    for (int i = 0; i < state->keyCount; i++) {
        if ((((uint16_t)state->keys[i].keyCode) & 0x7FFFu) == norm && state->keys[i].flags == flags) {
            for (int j = i + 1; j < state->keyCount; j++) {
                state->keys[j - 1] = state->keys[j];
            }
            state->keyCount--;
            return;
        }
    }
}

static inline void inputHeldMouseButton(PINPUT_HELD_STATE state, int button, bool pressed) {
    if (button <= 0 || button > INPUT_HELD_MAX_MOUSE_BUTTONS) {
        return;
    }
    uint32_t bit = 1u << button;
    if (pressed) {
        state->mouseButtonMask |= bit;
    }
    else {
        state->mouseButtonMask &= ~bit;
    }
}

static inline void inputHeldGamepad(PINPUT_HELD_STATE state, short controllerNumber, short activeGamepadMask,
                                    int buttonFlags, unsigned char leftTrigger, unsigned char rightTrigger,
                                    short leftStickX, short leftStickY, short rightStickX, short rightStickY) {
    if (controllerNumber < 0 || controllerNumber >= INPUT_HELD_MAX_GAMEPADS) {
        return;
    }
    INPUT_HELD_GAMEPAD_STATE* gp = &state->gamepads[controllerNumber];
    // 先轉 uint16_t 避免 controllerNumber == 15 時發生有號移位或符號擴充
    bool present = (((uint16_t)activeGamepadMask) & (1u << controllerNumber)) != 0;
    gp->activeGamepadMask = activeGamepadMask;
    gp->buttonFlags = buttonFlags;
    gp->leftTrigger = leftTrigger;
    gp->rightTrigger = rightTrigger;
    gp->leftStickX = leftStickX;
    gp->leftStickY = leftStickY;
    gp->rightStickX = rightStickX;
    gp->rightStickY = rightStickY;
    gp->active = present && (buttonFlags != 0 || leftTrigger != 0 || rightTrigger != 0 ||
                             leftStickX != 0 || leftStickY != 0 ||
                             rightStickX != 0 || rightStickY != 0);
}

// 依補送順序列出項目：修飾鍵 → 一般鍵（各自維持按下先後）→ 滑鼠鍵 → 不在原位的手把。
// 補送時依此刻仍按著的修飾鍵重算 modifiers（修飾鍵依序累進，避免提前帶入尚未補送的位元），以免殘留按下當時已放開的修飾鍵。
static inline int inputHeldList(const INPUT_HELD_STATE* state, INPUT_HELD_ITEM* out, int maxOut) {
    int n = 0;
    unsigned char activeMods = 0u;
    if (maxOut <= 0) {
        return 0;
    }

    for (int i = 0; i < state->keyCount && n < maxOut; i++) {
        unsigned char bit = inputHeldModifierBit(state->keys[i].keyCode);
        if (bit != 0u) {
            activeMods |= bit;
            out[n].kind = INPUT_HELD_KEY;
            out[n].u.key = state->keys[i];
            out[n].u.key.modifiers = (char)activeMods;
            n++;
        }
    }

    for (int i = 0; i < state->keyCount && n < maxOut; i++) {
        if (!inputHeldIsModifierKey(state->keys[i].keyCode)) {
            out[n].kind = INPUT_HELD_KEY;
            out[n].u.key = state->keys[i];
            out[n].u.key.modifiers = (char)activeMods;
            n++;
        }
    }

    for (int b = 1; b <= INPUT_HELD_MAX_MOUSE_BUTTONS && n < maxOut; b++) {
        if ((state->mouseButtonMask & (1u << b)) != 0) {
            out[n].kind = INPUT_HELD_MOUSE_BUTTON;
            out[n].u.mouseButton = b;
            n++;
        }
    }

    for (int i = 0; i < INPUT_HELD_MAX_GAMEPADS && n < maxOut; i++) {
        if (state->gamepads[i].active) {
            out[n].kind = INPUT_HELD_GAMEPAD;
            out[n].u.gamepad.controllerNumber = (short)i;
            out[n].u.gamepad.state = state->gamepads[i];
            n++;
        }
    }

    return n;
}

#ifdef __cplusplus
}
#endif
