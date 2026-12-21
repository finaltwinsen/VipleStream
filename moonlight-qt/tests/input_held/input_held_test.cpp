// §INPUT-RESEND-HELD：InputHeld.h 純邏輯單元測試。
// 涵蓋：按下／放開／重複按（更新 modifiers）、修飾鍵排在一般鍵前面且各自保持順序、
// 補送時依仍按著的修飾鍵重算 modifiers、滿 64 個不覆寫舊項目、滑鼠鍵與邊界、手把回到原位／移除不再補送、清空。
// 建置：見 build.sh
#include "InputHeld.h"

#include <cstdio>

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        ++g_Checks;                                                    \
        if (!(cond)) {                                                 \
            g_Fail++;                                                  \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
        }                                                              \
    } while (0)

int main()
{
    INPUT_HELD_STATE st;
    INPUT_HELD_ITEM items[INPUT_HELD_MAX_ITEMS];

    // 1. 初始清空
    inputHeldReset(&st);
    CHECK(inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS) == 0);
    CHECK(inputHeldList(&st, items, 0) == 0);

    // 2. 按下／重複按（只更新 modifiers、不改順序、0x8000|vk 視為同鍵）／放開
    inputHeldKeyDown(&st, static_cast<short>(0x8041), 0x00, 0x01);  // A (flags=1)
    inputHeldKeyDown(&st, 0x57, 0x00, 0x00);                        // W (flags=0)
    inputHeldKeyDown(&st, 0x41, 0x03, 0x01);                        // 同 A (flags=1)，更新 modifiers
    inputHeldKeyDown(&st, 0x41, 0x04, 0x00);                        // 不同 flags，算另一鍵
    CHECK(st.keyCount == 3);
    int n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 3);
    CHECK(items[0].kind == INPUT_HELD_KEY && (items[0].u.key.keyCode & 0x7FFF) == 0x41 && items[0].u.key.flags == 0x01 && items[0].u.key.modifiers == 0x00);
    CHECK(items[1].kind == INPUT_HELD_KEY && items[1].u.key.keyCode == 0x57 && items[1].u.key.flags == 0x00);
    CHECK(items[2].kind == INPUT_HELD_KEY && items[2].u.key.keyCode == 0x41 && items[2].u.key.flags == 0x00 && items[2].u.key.modifiers == 0x00);
    CHECK(st.keys[0].modifiers == 0x03 && st.keys[2].modifiers == 0x04);

    // 放開中間的 W，順序不亂
    inputHeldKeyUp(&st, 0x57, 0x00);
    CHECK(st.keyCount == 2);
    inputHeldKeyUp(&st, 0x41, 0x01);  // 用不帶 0x8000 的 keyCode 也能移除
    CHECK(st.keyCount == 1);
    CHECK(st.keys[0].keyCode == 0x41 && st.keys[0].flags == 0x00);

    // 3. 修飾鍵（0x10..0x12、0x5B、0x5C、0xA0..0xA5）排在一般鍵前面，各自保留按下先後；接著滑鼠、手把
    inputHeldReset(&st);
    inputHeldKeyDown(&st, 0x57, 0x00, 0x00);                        // W
    inputHeldKeyDown(&st, 0xA0, 0x01, 0x00);                        // LSHIFT
    inputHeldKeyDown(&st, 0x44, 0x01, 0x00);                        // D
    inputHeldKeyDown(&st, 0x5B, 0x08, 0x00);                        // LWIN
    inputHeldKeyDown(&st, static_cast<short>(0x80A5), 0x04, 0x00);  // RMENU (帶 0x8000)
    inputHeldKeyDown(&st, 0x10, 0x01, 0x00);                        // VK_SHIFT
    inputHeldKeyDown(&st, 0x11, 0x02, 0x00);                        // VK_CONTROL
    inputHeldKeyDown(&st, 0x12, 0x04, 0x00);                        // VK_MENU
    inputHeldKeyDown(&st, 0x5C, 0x08, 0x00);                        // RWIN
    inputHeldKeyDown(&st, 0xA1, 0x01, 0x00);                        // RSHIFT
    inputHeldKeyDown(&st, 0xA2, 0x02, 0x00);                        // LCTRL
    inputHeldKeyDown(&st, 0xA3, 0x02, 0x00);                        // RCTRL
    inputHeldKeyDown(&st, 0xA4, 0x04, 0x00);                        // LMENU

    inputHeldMouseButton(&st, 3, true);
    inputHeldMouseButton(&st, 1, true);
    inputHeldMouseButton(&st, 0, true);   // 忽略越界
    inputHeldMouseButton(&st, 32, true);  // 忽略越界
    inputHeldMouseButton(&st, -1, true);  // 忽略越界
    inputHeldMouseButton(&st, 3, false);  // 放開右鍵

    inputHeldGamepad(&st, 2, 0x0005, 0x1000, 0, 0, 0, 0, 0, 0);     // slot 2 搖桿按著 A
    inputHeldGamepad(&st, 0, 0x0005, 0x0000, 128, 0, 0, 0, 0, 0);   // slot 0 左扳機按著
    inputHeldGamepad(&st, 1, 0x0007, 0x0000, 0, 0, 0, 0, 0, 0);     // slot 1 在原位，不列出

    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 13 + 1 + 2);
    const short expectedKeys[] = {
        0xA0, 0x5B, static_cast<short>(0x80A5), 0x10, 0x11, 0x12, 0x5C, 0xA1, 0xA2, 0xA3, 0xA4,
        0x57, 0x44
    };
    for (int i = 0; i < 13; i++) {
        CHECK(items[i].kind == INPUT_HELD_KEY);
        CHECK(items[i].u.key.keyCode == expectedKeys[i]);
    }
    CHECK(items[13].kind == INPUT_HELD_MOUSE_BUTTON && items[13].u.mouseButton == 1);
    CHECK(items[14].kind == INPUT_HELD_GAMEPAD && items[14].u.gamepad.controllerNumber == 0 &&
          items[14].u.gamepad.state.leftTrigger == 128);
    CHECK(items[15].kind == INPUT_HELD_GAMEPAD && items[15].u.gamepad.controllerNumber == 2 &&
          items[15].u.gamepad.state.buttonFlags == 0x1000);

    // 4. 滿 64 個按鍵：第 65 個起不記入、不覆寫舊項目；放開一個後再按新鍵可記入
    inputHeldReset(&st);
    for (int i = 0; i < INPUT_HELD_MAX_KEYS; i++) {
        inputHeldKeyDown(&st, static_cast<short>(0x20 + i), 0x00, 0x00);
    }
    CHECK(st.keyCount == INPUT_HELD_MAX_KEYS);
    inputHeldKeyDown(&st, 0x70, 0x00, 0x00);
    inputHeldKeyDown(&st, 0x71, 0x00, 0x00);
    CHECK(st.keyCount == INPUT_HELD_MAX_KEYS);
    CHECK(st.keys[0].keyCode == 0x20);
    CHECK(st.keys[INPUT_HELD_MAX_KEYS - 1].keyCode == static_cast<short>(0x20 + INPUT_HELD_MAX_KEYS - 1));
    // 滿了仍可更新既有按鍵的 modifiers
    inputHeldKeyDown(&st, 0x20, 0x02, 0x00);
    CHECK(st.keys[0].modifiers == 0x02);
    // 放開一個後再按 0x70 即可記入
    inputHeldKeyUp(&st, 0x20, 0x00);
    inputHeldKeyDown(&st, 0x70, 0x00, 0x00);
    CHECK(st.keyCount == INPUT_HELD_MAX_KEYS);
    CHECK(st.keys[INPUT_HELD_MAX_KEYS - 1].keyCode == 0x70);

    // 5. 手把回到原位或從 activeGamepadMask 移除後不再補送（含 slot 15 / bit 15）
    inputHeldReset(&st);
    inputHeldGamepad(&st, 15, static_cast<short>(0x8000), 0, 0, 0, 0, 0, 1000, 0);
    CHECK(inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS) == 1);
    CHECK(items[0].u.gamepad.controllerNumber == 15 && items[0].u.gamepad.state.rightStickX == 1000);
    // 回到原位
    inputHeldGamepad(&st, 15, static_cast<short>(0x8000), 0, 0, 0, 0, 0, 0, 0);
    CHECK(inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS) == 0);
    // 再偏離，接著從 mask 移除
    inputHeldGamepad(&st, 15, static_cast<short>(0x8000), 0, 0, 200, 0, 0, 0, 0);
    CHECK(inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS) == 1);
    inputHeldGamepad(&st, 15, 0x0000, 0, 0, 200, 0, 0, 0, 0);
    CHECK(inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS) == 0);
    // 越界 slot 忽略
    inputHeldGamepad(&st, -1, 0x0001, 0x1000, 0, 0, 0, 0, 0, 0);
    inputHeldGamepad(&st, 16, 0x0001, 0x1000, 0, 0, 0, 0, 0, 0);
    CHECK(inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS) == 0);

    // 6. maxOut 截斷保護
    inputHeldReset(&st);
    inputHeldKeyDown(&st, 0x57, 0, 0);
    inputHeldMouseButton(&st, 1, true);
    inputHeldGamepad(&st, 0, 1, 0x1000, 0, 0, 0, 0, 0, 0);
    CHECK(inputHeldList(&st, items, 2) == 2);
    CHECK(items[0].kind == INPUT_HELD_KEY);
    CHECK(items[1].kind == INPUT_HELD_MOUSE_BUTTON);

    // 7. 清空
    inputHeldReset(&st);
    CHECK(inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS) == 0);

    // 8. 補送時依此刻仍按著的修飾鍵重算 modifiers
    // 8a. 先按 Shift → 按 W → 放開 Shift → 重連：W 不可再帶 Shift
    inputHeldReset(&st);
    inputHeldKeyDown(&st, 0xA0, 0x01, 0x00);
    inputHeldKeyDown(&st, 0x57, 0x01, 0x00);
    inputHeldKeyUp(&st, 0xA0, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 1);
    CHECK(items[0].kind == INPUT_HELD_KEY && items[0].u.key.keyCode == 0x57 && items[0].u.key.modifiers == 0x00);

    // 8b. 先按 W → 按 Shift → 重連：LSHIFT 與 W 都要帶 Shift
    inputHeldReset(&st);
    inputHeldKeyDown(&st, 0x57, 0x00, 0x00);
    inputHeldKeyDown(&st, 0xA0, 0x01, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 2);
    CHECK(items[0].u.key.keyCode == 0xA0 && items[0].u.key.modifiers == 0x01);
    CHECK(items[1].u.key.keyCode == 0x57 && items[1].u.key.modifiers == 0x01);

    // 8c. 左右同類修飾鍵並存：放開 LSHIFT 後仍有 RSHIFT，兩邊都放開才歸零
    inputHeldReset(&st);
    inputHeldKeyDown(&st, 0xA0, 0x01, 0x00);
    inputHeldKeyDown(&st, 0xA1, 0x01, 0x00);
    inputHeldKeyDown(&st, 0x57, 0x01, 0x00);
    inputHeldKeyUp(&st, 0xA0, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 2);
    CHECK(items[0].u.key.keyCode == 0xA1 && items[0].u.key.modifiers == 0x01);
    CHECK(items[1].u.key.keyCode == 0x57 && items[1].u.key.modifiers == 0x01);
    inputHeldKeyUp(&st, 0xA1, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 1);
    CHECK(items[0].u.key.keyCode == 0x57 && items[0].u.key.modifiers == 0x00);

    // 8d. 修飾鍵本身過期的 modifiers 也清除：Shift → Ctrl → W → 放開 Shift → 只剩 Ctrl
    inputHeldReset(&st);
    inputHeldKeyDown(&st, 0xA0, 0x01, 0x00);
    inputHeldKeyDown(&st, 0xA2, 0x03, 0x00);
    inputHeldKeyDown(&st, 0x57, 0x03, 0x00);
    inputHeldKeyUp(&st, 0xA0, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 2);
    CHECK(items[0].u.key.keyCode == 0xA2 && items[0].u.key.modifiers == 0x02);
    CHECK(items[1].u.key.keyCode == 0x57 && items[1].u.key.modifiers == 0x02);

    // 8e. 多修飾鍵累進與 0x8000 遮罩：LWIN → LSHIFT → LMENU → W
    inputHeldReset(&st);
    inputHeldKeyDown(&st, static_cast<short>(0x805B), 0x00, 0x00);
    inputHeldKeyDown(&st, static_cast<short>(0x80A0), 0x00, 0x00);
    inputHeldKeyDown(&st, 0xA4, 0x00, 0x00);
    inputHeldKeyDown(&st, 0x57, 0x00, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 4);
    CHECK(items[0].u.key.keyCode == static_cast<short>(0x805B) && items[0].u.key.modifiers == 0x08);
    CHECK(items[1].u.key.keyCode == static_cast<short>(0x80A0) && items[1].u.key.modifiers == 0x09);
    CHECK(items[2].u.key.keyCode == 0xA4 && items[2].u.key.modifiers == 0x0D);
    CHECK(items[3].u.key.keyCode == 0x57 && items[3].u.key.modifiers == 0x0D);
    inputHeldKeyUp(&st, 0x5B, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 3);
    CHECK(items[0].u.key.keyCode == static_cast<short>(0x80A0) && items[0].u.key.modifiers == 0x01);
    CHECK(items[1].u.key.keyCode == 0xA4 && items[1].u.key.modifiers == 0x05);
    CHECK(items[2].u.key.keyCode == 0x57 && items[2].u.key.modifiers == 0x05);

    // 8f. 通用 VK 修飾鍵（0x10、0x11、0x12、0x5C）涵蓋
    inputHeldReset(&st);
    inputHeldKeyDown(&st, 0x10, 0x00, 0x00);
    inputHeldKeyDown(&st, 0x11, 0x00, 0x00);
    inputHeldKeyDown(&st, 0x12, 0x00, 0x00);
    inputHeldKeyDown(&st, 0x5C, 0x00, 0x00);
    inputHeldKeyDown(&st, 0x57, 0x00, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 5);
    CHECK(items[4].u.key.keyCode == 0x57 && items[4].u.key.modifiers == 0x0F);
    inputHeldKeyUp(&st, 0x10, 0x00);
    inputHeldKeyUp(&st, 0x11, 0x00);
    inputHeldKeyUp(&st, 0x12, 0x00);
    inputHeldKeyUp(&st, 0x5C, 0x00);
    n = inputHeldList(&st, items, INPUT_HELD_MAX_ITEMS);
    CHECK(n == 1);
    CHECK(items[0].u.key.keyCode == 0x57 && items[0].u.key.modifiers == 0x00);

    std::printf("%s: %d checks, %d failed\n", g_Fail == 0 ? "PASS" : "FAIL", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
