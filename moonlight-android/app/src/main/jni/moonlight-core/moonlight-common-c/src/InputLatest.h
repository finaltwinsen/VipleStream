#pragma once

// §REVIEW-1224 P5-2：「只有最新一筆有用」的輸入怎麼送——手把狀態與絕對座標的滑鼠位置。
//
// 這兩種輸入每一筆都是完整狀態，後一筆就能取代前一筆。全部走可靠有序時，掉一包之後的更新都要排在它後面等重傳
//（約一個往返再加上往返變異的四倍），搖桿和指標因此一頓一頓。改成：
//   - 只有軸值變化的那一筆不保證送達；掉了由下一筆補上。
//   - 按鍵變化、扳機跨過一格、手把增減照舊可靠：這些不能由下一筆代替（按下和放開之間可能只有一兩筆）。同一個 ENet
//     channel 上，不可靠的封包會等排在它前面的可靠封包到了才交出，所以順序不會亂。
//   - 停下來之後補一筆可靠的（下面的 INPUT_CONFIRM_DELAY_MS）：最後一筆掉了的話沒有下一筆會來取代它，搖桿會停在
//     舊位置。每支手把和滑鼠各記各的期限——輸入佇列是大家共用的，體感或滑鼠一直在送時，佇列永遠不會空下來。
//
// 這裡只放純 C 的規則與記錄（static inline、不配置記憶體、不加鎖、不看時鐘），只由輸入送出執行緒使用；
// 測試在 moonlight-common-c/tests/input_enet_sim/。

#include "Input.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// 最後一筆不可靠的狀態送出後，過多久還沒有新的就補一筆可靠的。比常見手把的回報間隔（4～15 ms）長，連續轉搖桿時不會插進來
#define INPUT_CONFIRM_DELAY_MS 30

#define INPUT_LATEST_MAX_PADS 16
#define INPUT_LATEST_ABS_MOUSE INPUT_LATEST_MAX_PADS  // 絕對座標滑鼠用的那一格
#define INPUT_LATEST_SLOTS (INPUT_LATEST_MAX_PADS + 1)

typedef struct _INPUT_LATEST_STATE {
    NV_MULTI_CONTROLLER_PACKET pads[INPUT_LATEST_MAX_PADS];  // 每支手把最後送出去的那一筆（原封不動，補送時直接再送一次）
    NV_ABS_MOUSE_MOVE_PACKET absMouse;                       // 同上，絕對座標滑鼠
    uint64_t dueMs[INPUT_LATEST_SLOTS];                      // pending 時有效：什麼時候要補送
    bool pending[INPUT_LATEST_SLOTS];                        // 最後送出去的那一筆不保證送達，還沒補過可靠的
    bool known[INPUT_LATEST_MAX_PADS];                       // pads[] 可以拿來比對（host 那邊是接著這一筆往下的）
} INPUT_LATEST_STATE, *PINPUT_LATEST_STATE;

static inline void inputLatestReset(PINPUT_LATEST_STATE state) {
    memset(state, 0, sizeof(*state));
}

// 扳機分成「沒按」加 8 格。換格就是邊緣：遊戲多半把扳機當成按鍵用，門檻各家不同，每一格都讓 host 一定收到一次
static inline int inputLatestTriggerLevel(unsigned char value) {
    return value == 0 ? 0 : 1 + (value >> 5);
}

// slot 是 LE16(controllerNumber)，呼叫端已經換算好
static inline bool inputLatestPadIsEdge(const INPUT_LATEST_STATE* state, int slot, const NV_MULTI_CONTROLLER_PACKET* packet) {
    const NV_MULTI_CONTROLLER_PACKET* last;

    if (slot < 0 || slot >= INPUT_LATEST_MAX_PADS || !state->known[slot]) {
        return true;
    }
    last = &state->pads[slot];
    return packet->buttonFlags != last->buttonFlags ||
           packet->buttonFlags2 != last->buttonFlags2 ||
           packet->activeGamepadMask != last->activeGamepadMask ||
           inputLatestTriggerLevel(packet->leftTrigger) != inputLatestTriggerLevel(last->leftTrigger) ||
           inputLatestTriggerLevel(packet->rightTrigger) != inputLatestTriggerLevel(last->rightTrigger);
}

static inline void inputLatestMark(PINPUT_LATEST_STATE state, int slot, bool reliable, uint64_t nowMs) {
    state->pending[slot] = !reliable;
    state->dueMs[slot] = nowMs + INPUT_CONFIRM_DELAY_MS;
}

static inline void inputLatestPadSent(PINPUT_LATEST_STATE state, int slot, const NV_MULTI_CONTROLLER_PACKET* packet,
                                      bool reliable, uint64_t nowMs) {
    if (slot < 0 || slot >= INPUT_LATEST_MAX_PADS) {
        return;
    }
    state->pads[slot] = *packet;
    state->known[slot] = true;
    inputLatestMark(state, slot, reliable, nowMs);
}

static inline void inputLatestAbsMouseSent(PINPUT_LATEST_STATE state, const NV_ABS_MOUSE_MOVE_PACKET* packet,
                                           bool reliable, uint64_t nowMs) {
    state->absMouse = *packet;
    inputLatestMark(state, INPUT_LATEST_ABS_MOUSE, reliable, nowMs);
}

// host 那邊的手把狀態不再是接著上一筆的（剛宣告一支手把、控制連線重連後）：下一筆一律可靠。還沒補送的照樣要補
static inline void inputLatestForgetPad(PINPUT_LATEST_STATE state, int slot) {
    if (slot >= 0 && slot < INPUT_LATEST_MAX_PADS) {
        state->known[slot] = false;
    }
}

static inline void inputLatestForgetAllPads(PINPUT_LATEST_STATE state) {
    memset(state->known, 0, sizeof(state->known));
}

// 找一格期限已到的，沒有就回 -1，並把「離最近的期限還有幾毫秒」寫進 waitMs（完全沒有要補送的是 -1）
static inline int inputLatestNextDue(const INPUT_LATEST_STATE* state, uint64_t nowMs, int* waitMs) {
    int i;

    *waitMs = -1;
    for (i = 0; i < INPUT_LATEST_SLOTS; i++) {
        int left;

        if (!state->pending[i]) {
            continue;
        }
        if (state->dueMs[i] <= nowMs) {
            return i;
        }
        left = (int)(state->dueMs[i] - nowMs);
        if (*waitMs < 0 || left < *waitMs) {
            *waitMs = left;
        }
    }
    return -1;
}
