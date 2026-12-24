#pragma once

// §IDR-RETRY-OPEN：開場（還沒解出任何一張）的關鍵幀計時重試規則（純邏輯，單元測試在
// moonlight-qt/tests/opening_idr_retry/）。與 VideoDepacketizer.c 的 §IDR-RETRY 同一組數字：
// 第一次 300 ms，之後 600、1200，封頂 1200；有往返時間樣本時下限是 2×rtt＋100（rtt 封頂 4000）。
//
// 原本的計時重試只在收到一張完整幀時才檢查（idrRetryPoll），開場第一張如果缺了一段，
// 整張不會交給 depacketizer，就沒有完整幀可以觸發檢查。所以收到第一個影像封包之後，改由接收逾時／封包
// 到達的 heartbeat 呼叫同一個計時重試，等到第一張 IDR 的 NAL 或解碼成功就停止，正常
// 開場在第一個間隔內完成，不會多要關鍵幀。

#include <stdbool.h>
#include <stdint.h>

#define OIDR_RETRY_FIRST_MS 300u
#define OIDR_RETRY_MAX_MS 1200u
#define OIDR_RETRY_RTT_CAP_MS 4000u

// 第 retryCount 次重試之前要等多久（毫秒）。
static inline uint32_t oidrIntervalMs(unsigned int retryCount, bool haveRtt, uint32_t rttMs) {
    uint32_t interval = OIDR_RETRY_FIRST_MS;
    unsigned int i;

    for (i = 0; i < retryCount && interval < OIDR_RETRY_MAX_MS; i++) {
        interval *= 2;
    }
    if (interval > OIDR_RETRY_MAX_MS) {
        interval = OIDR_RETRY_MAX_MS;
    }
    if (haveRtt) {
        uint32_t capped = rttMs > OIDR_RETRY_RTT_CAP_MS ? OIDR_RETRY_RTT_CAP_MS : rttMs;
        uint32_t floorMs = 2 * capped + 100;
        if (floorMs > interval) {
            interval = floorMs;
        }
    }
    return interval;
}

// 這一輪等待的基準時刻：等待開始之後若有新的請求，以那一次為準（與 §IDR-RETRY 相同）。
static inline uint32_t oidrBaseMs(uint32_t waitStartMs, bool haveLastReq, uint32_t lastReqMs) {
    if (haveLastReq && (int32_t)(lastReqMs - waitStartMs) > 0) {
        return lastReqMs;
    }
    return waitStartMs;
}

// 到了可以再要一次關鍵幀的時間了嗎？有號比較處理 millis 迴繞與另一執行緒晚 1 ms 寫入。
static inline bool oidrDue(uint32_t nowMs, uint32_t baseMs, unsigned int retryCount,
                           bool haveRtt, uint32_t rttMs) {
    uint32_t intervalMs = oidrIntervalMs(retryCount, haveRtt, rttMs);
    return (int32_t)(nowMs - baseMs) >= (int32_t)intervalMs;
}

// 開場計時重試只在「不適用（VR、PyroWave）為假、第一張還沒解出來、而且正在等 IDR」時跑。
static inline bool oidrShouldPoll(bool applies, bool idrFrameProcessed, bool waitingForIdrFrame) {
    return applies && !idrFrameProcessed && waitingForIdrFrame;
}
