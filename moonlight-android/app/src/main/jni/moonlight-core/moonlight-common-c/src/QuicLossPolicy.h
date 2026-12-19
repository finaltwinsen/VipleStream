#pragma once

#include <stdint.h>

// §Q-LOSS-ACKONLY：MP-QUIC client「送出丟包率」的算法（純函式，不碰 picoquic，給單元測試直接編）。
//
// picoquic 的 pq.sent 是封包序號、pq.lost 是 nb_losses_found，兩個都把「純 ACK 封包」算在內。純 ACK 封包不會觸發
// 對方回 ACK（RFC 9000 §13.2.1），要等 client 剛好又送了要確認的封包、對方回的 ACK 範圍才順便蓋到它。等不到時
// picoquic 計時到期就把它從待確認清單拿掉並記成一個 loss，而且直接釋放，之後對方的 ACK 就算蓋到它也不會再算成
// spurious。client 在影像串流裡送的多半是純 ACK，所以沒丟包的區網也會算出三到五成（真的 picoquic 跑模擬量到的）。
// 例外是有兩條以上路徑時的探測逾時：整批移到偵測假遺失的清單，之後會算進 spurious，不算在下面的「不知道」裡。
//
// 這種封包的結果是「不知道」：分子分母都拿掉（unjudged）。對方 ACK 了更後面的封包、卻沒蓋到它的，仍然是真的遺失。

#define QUIC_LOSS_WINDOW_SENT   50   // §Q-LOSS-WINDOW：判得出結果的封包累積到這麼多才評估一次降級
#define QUIC_LOSS_DISPLAY_SENT  20   // 顯示用的 loss% 累積到這麼多才更新
#define QUIC_LOSS_SILENT_PTO     2   // 連續這麼多次探測沒回應，「沒等到 ACK」就不再是正常現象

// 純 ACK 封包計時到期時，要不要算成遺失。nbRetransmit 是 picoquic 這條路徑連續逾時重送的次數（收到 ACK 就歸零）：
// 路徑有在回應就當作不知道；連續探測都沒回應代表整條路徑沒有確認回來，照舊算遺失，真的斷掉的路徑才看得出來。
static inline int quicAckOnlyExpiryIsUnjudged(uint64_t nbRetransmit)
{
    return nbRetransmit < QUIC_LOSS_SILENT_PTO;
}

typedef struct _QUIC_LOSS_WINDOW {
    // 上一次的累積值
    uint64_t prevSent;
    uint64_t prevLost;
    uint64_t prevSpurious;
    uint64_t prevUnjudged;
    // 用有號數累積：遺失後來認成 spurious、或封包後來判成 unjudged，可能落在下一個 tick，單一 tick 的差會是負的
    int64_t winSent;
    int64_t winLost;
    int64_t dispSent;
    int64_t dispLost;
} QUIC_LOSS_WINDOW;

static inline float quicLossPct(int64_t lost, int64_t sent)
{
    if (sent <= 0 || lost <= 0)
        return 0.0f;
    if (lost >= sent)
        return 100.0f;
    return (float)((double)lost / (double)sent * 100.0);
}

// 路徑換任期：降級用的視窗重來，累積值的基準不動。
static inline void quicLossWindowRestart(QUIC_LOSS_WINDOW* w)
{
    w->winSent = 0;
    w->winLost = 0;
}

// 每個統計 tick 餵一次累積值。dispPct 滿 QUIC_LOSS_DISPLAY_SENT 才改寫。
// 回傳 1＝降級視窗滿了，winPct 有效（視窗同時歸零）。
static inline int quicLossWindowUpdate(QUIC_LOSS_WINDOW* w, uint64_t sent, uint64_t lost,
                                       uint64_t spurious, uint64_t unjudged,
                                       float* dispPct, float* winPct)
{
    int64_t dUnjudged = (int64_t)(unjudged - w->prevUnjudged);
    int64_t dSent = (int64_t)(sent - w->prevSent) - dUnjudged;
    int64_t dLost = (int64_t)(lost - w->prevLost) - dUnjudged - (int64_t)(spurious - w->prevSpurious);

    w->prevSent = sent;
    w->prevLost = lost;
    w->prevSpurious = spurious;
    w->prevUnjudged = unjudged;

    w->winSent += dSent;
    w->winLost += dLost;
    w->dispSent += dSent;
    w->dispLost += dLost;

    if (w->dispSent >= QUIC_LOSS_DISPLAY_SENT) {
        *dispPct = quicLossPct(w->dispLost, w->dispSent);
        w->dispSent = 0;
        w->dispLost = 0;
    }
    if (w->winSent >= QUIC_LOSS_WINDOW_SENT) {
        *winPct = quicLossPct(w->winLost, w->winSent);
        quicLossWindowRestart(w);
        return 1;
    }
    return 0;
}
