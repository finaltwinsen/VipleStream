// §VIEW-PHASE：觀看端回報 pacer 等待給主機的線上格式（client→server，控制訊息 0x5515）。
// 純編碼邏輯、不碰任何全域狀態，單元測試直接 include（moonlight-qt/tests/view_phase/）。
//
// 為什麼需要：觀看端螢幕 60 Hz、串流 60 張時，解完一張後平均還要等約 9.9 ms 才到垂直同步，
// 而且主機與螢幕時脈不同，等待會慢慢漂。觀看端每約 1 秒把等待的 p05／p50 送給主機，主機
// 把擷取時間一點一點往後移，讓畫面剛好在垂直同步前一點點到。主機端的解析與政策在
// Sunshine/src/view_phase_policy.h，兩邊的長度與範圍要一致。
//
// 線上格式（版本 1，固定 28 位元組，little-endian）：
//   [0] 版本  [1] 狀態（0＝停用，只送一次；1＝啟用）  [2..3] 保留（0）
//   [4..7] 序號（每送一則 +1，停用那則也算）
//   [8..11] 等待 p05（µs）  [12..15] 等待 p50（µs）
//   [16..19] 螢幕週期（µs）  [20..23] 串流幀率 ×100
//   [24..25] 樣本數  [26..27] 保留（0）
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define VIPLE_VIEW_PHASE_PTYPE 0x5515
#define VIPLE_VIEW_PHASE_WIRE_VERSION 1
#define VIPLE_VIEW_PHASE_WIRE_SIZE 28
#define VIPLE_VIEW_PHASE_STATE_DISABLED 0
#define VIPLE_VIEW_PHASE_STATE_ENABLED 1

static inline void viewPhasePutU16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline void viewPhasePutU32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

// 編成線上格式。out 至少 VIPLE_VIEW_PHASE_WIRE_SIZE 位元組（28 個位元組全寫）。
static inline void viewPhaseEncode(bool enabled, uint32_t seq, uint32_t waitP05Us, uint32_t waitP50Us,
                                   uint32_t screenPeriodUs, uint32_t streamFpsX100, uint16_t samples,
                                   uint8_t* out)
{
    out[0] = VIPLE_VIEW_PHASE_WIRE_VERSION;
    out[1] = enabled ? VIPLE_VIEW_PHASE_STATE_ENABLED : VIPLE_VIEW_PHASE_STATE_DISABLED;
    viewPhasePutU16(out + 2, 0);
    viewPhasePutU32(out + 4, seq);
    viewPhasePutU32(out + 8, waitP05Us);
    viewPhasePutU32(out + 12, waitP50Us);
    viewPhasePutU32(out + 16, screenPeriodUs);
    viewPhasePutU32(out + 20, streamFpsX100);
    viewPhasePutU16(out + 24, samples);
    viewPhasePutU16(out + 26, 0);
}

// 螢幕頻率與串流幀率相差 1% 內才有意義調相位（差太多時 pacer 本來就靠丟幀或補幀）。
// 整數算法避開浮點：|display − stream| × 100 ≤ stream。
static inline bool viewPhaseFpsWithin1Percent(int displayFps, int streamFps)
{
    if (displayFps <= 0 || streamFps <= 0) {
        return false;
    }
    int diff = displayFps - streamFps;
    if (diff < 0) {
        diff = -diff;
    }
    return diff * 100 <= streamFps;
}
