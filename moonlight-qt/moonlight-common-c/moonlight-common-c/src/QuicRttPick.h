#pragma once

#include <stdint.h>

// §Q-RTT-PICK：多路徑時依延遲挑路的門檻（純函式，不碰 picoquic／ENet，給單元測試直接編）。

#define QUIC_RTT_PICK_MARGIN_MS   30   // 至少快這麼多毫秒才值得換路
#define QUIC_RTT_PICK_PROBES       3   // standby 連續這麼多次探測都比較快才換（探測約 10 秒一次）
#define QUIC_RTT_PICK_HOLD_MS  10000   // 控制連線比最快的路慢這麼久才搬
#define QUIC_RTT_PICK_GAP_MS   60000   // 兩次搬動控制連線至少隔這麼久

// candMs 比 refMs 明顯快：差距至少 30 ms，而且不到七成。兩個都要成立，區網幾毫秒的抖動與本來就慢的兩條路互相比都不會來回換。
// 0 以下＝不知道，一律不換。
static inline int quicRttClearlyFaster(float candMs, float refMs)
{
    return candMs > 0 && refMs > 0 &&
           candMs + QUIC_RTT_PICK_MARGIN_MS <= refMs && candMs <= refMs * 0.7f;
}

// 控制連線要不要搬到比較快的路。sinceMs 是「開始變慢」的時刻（0＝沒有），由呼叫端保存。
static inline int quicCtrlShouldMove(float pathMs, float ctrlMs, uint64_t nowMs, uint64_t lastMoveMs, uint64_t* sinceMs)
{
    if (!quicRttClearlyFaster(pathMs, ctrlMs)) {
        *sinceMs = 0;
        return 0;
    }
    if (*sinceMs == 0) {
        *sinceMs = nowMs;
        return 0;
    }
    return nowMs - *sinceMs >= QUIC_RTT_PICK_HOLD_MS &&
           (lastMoveMs == 0 || nowMs - lastMoveMs >= QUIC_RTT_PICK_GAP_MS);
}
