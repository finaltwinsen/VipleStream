#pragma once

// §REVIEW-1214 U007#3'：host→client 加密控制封包的防重放視窗（純邏輯，單元測試在
// moonlight-qt/tests/control_replay_window/）。
//
// 為什麼要有：控制串流走 ENet 時外層沒有認證，只有內層 AES-GCM。GCM 在 IV（由封包裡的 seq 決定）與密文原樣
// 重放時 tag 照樣會過；ENet 的序號是外層的，攻擊者用新的 ENet 序號把抓到的舊密文再送一次，client 就會再處理一次
// （終止訊息把場次關掉、VR 0x5508 再跑一次等）。
//
// 做法（不改封包格式、不動 host）：Sunshine 每個 session 只有一個 control.seq，每送一則加密控制訊息就加 1，
// 整場不歸零（ENet 重連也不歸零）。client 記住「解密成功過」的 seq：
//   - 比目前最大值新的：收下，視窗往前移；
//   - 落在視窗內、沒看過的：收下（容許亂序，例如不同 ENet 通道或 QUIC 備援晚到）；
//   - 落在視窗內、看過的：重放，丟掉；
//   - 比視窗還舊的：丟掉。視窗開到 4096 則，正常亂序遠小於這個（VR 每秒百則左右也有數十秒的餘裕）。
// 只能在解密（GCM 驗證）成功之後才呼叫 ctlReplayMark：沒有金鑰的人送不出能過驗證的 seq，視窗不會被他推走。
// 序號比較用 32 位元差值，跨越 2^32 迴繞也正確。

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define CTL_REPLAY_WINDOW_BITS 4096u
#define CTL_REPLAY_WINDOW_WORDS (CTL_REPLAY_WINDOW_BITS / 32u)

typedef struct _CTL_REPLAY_WINDOW {
    bool initialized;
    uint32_t top;  // 收過的最大 seq
    uint32_t bits[CTL_REPLAY_WINDOW_WORDS];  // 以 seq % CTL_REPLAY_WINDOW_BITS 為索引的環形點陣
} CTL_REPLAY_WINDOW, *PCTL_REPLAY_WINDOW;

static inline void ctlReplayReset(PCTL_REPLAY_WINDOW w) {
    memset(w, 0, sizeof(*w));
}

static inline bool ctlReplayTestBit(const CTL_REPLAY_WINDOW* w, uint32_t seq) {
    uint32_t idx = seq % CTL_REPLAY_WINDOW_BITS;
    return (w->bits[idx / 32u] & (1u << (idx % 32u))) != 0;
}

static inline void ctlReplaySetBit(PCTL_REPLAY_WINDOW w, uint32_t seq, bool on) {
    uint32_t idx = seq % CTL_REPLAY_WINDOW_BITS;
    if (on) {
        w->bits[idx / 32u] |= (1u << (idx % 32u));
    }
    else {
        w->bits[idx / 32u] &= ~(1u << (idx % 32u));
    }
}

// seq 能不能收（沒看過、也沒有舊到超出視窗）。不改狀態。
static inline bool ctlReplayCheck(const CTL_REPLAY_WINDOW* w, uint32_t seq) {
    if (!w->initialized) {
        return true;
    }
    int32_t diff = (int32_t)(seq - w->top);
    if (diff > 0) {
        return true;
    }
    if ((uint32_t)(-(int64_t)diff) >= CTL_REPLAY_WINDOW_BITS) {
        return false;  // 比視窗還舊
    }
    return !ctlReplayTestBit(w, seq);
}

// 記下這個 seq（呼叫前必須已經 ctlReplayCheck 過、且解密成功）。
static inline void ctlReplayMark(PCTL_REPLAY_WINDOW w, uint32_t seq) {
    if (!w->initialized) {
        memset(w->bits, 0, sizeof(w->bits));
        w->initialized = true;
        w->top = seq;
        ctlReplaySetBit(w, seq, true);
        return;
    }
    int32_t diff = (int32_t)(seq - w->top);
    if (diff > 0) {
        // 視窗往前移：top+1..seq 這段的位元要先清掉（它們在環上代表的是舊的 seq）
        if ((uint32_t)diff >= CTL_REPLAY_WINDOW_BITS) {
            memset(w->bits, 0, sizeof(w->bits));
        }
        else {
            for (uint32_t s = w->top + 1; s != seq; s++) {
                ctlReplaySetBit(w, s, false);
            }
        }
        w->top = seq;
    }
    ctlReplaySetBit(w, seq, true);
}
