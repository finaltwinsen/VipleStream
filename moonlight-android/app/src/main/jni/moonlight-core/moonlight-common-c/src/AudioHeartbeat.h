// §LOGFIX-1215 LD-038／LD-007：server 音訊心跳（0x5512）的解析與分類。純邏輯、不碰任何全域狀態，
// 單元測試直接 include（moonlight-qt/tests/audio_heartbeat/）。
//
// 為什麼需要：Windows 主機沒有任何程式在播放時本來就不送音訊封包，client 光看「多久沒收到音訊」
// 分不出「主機沒聲音」和「音訊在半路不見了」。12-15 的匿名 log 裡 30 次中途停音全部是主機沒產生封包，
// 用「N 秒沒音訊」當故障會一直誤判。server 每 2 秒送一則心跳（主機端各階段的累計數），這裡拿來跟
// client 自己的接收數比對，把每一段時間分成下面六類。只分類、不做任何恢復動作。
//
// 線上格式（版本 1，32 位元組，little-endian；server 端的定義在 Sunshine/src/audio_heartbeat.h）：
//   [0] 版本  [1] 旗標  [2] 擷取狀態  [3] 保留  [4..5] 擷取迴圈上次轉動距今毫秒  [6..7] 最後的 RTP 序號
//   [8] encoded  [12] toQuic  [16] quicRefused  [20] udp  [24] dropped  [28] quicLeft（各 u32，累計）
// 以後的版本只會在後面加欄位：長度不足 32 就不解析，超過的部分略過。
#pragma once

#include <stdint.h>
#include <string.h>

#define AUDIO_HB_WIRE_SIZE 32

// 分類結果（LiGetAudioHeartbeatClass 的回傳值）
#define AUDIO_HB_CLASS_NONE              0 // 這一場還沒收到心跳（舊 server）
#define AUDIO_HB_CLASS_SILENT            1 // 主機沒有產生音訊封包（沒聲音，或主機關掉了音訊串流）——不是故障
#define AUDIO_HB_CLASS_OK                2 // 主機有送、傳輸正常
#define AUDIO_HB_CLASS_SEND_DROP         3 // 主機編了音訊，但送出端丟掉了（QUIC 未就緒、不知道 client 連接埠）
#define AUDIO_HB_CLASS_HOST_QUEUE_STARVE 4 // 音訊進了主機的 QUIC 佇列卻出不去
#define AUDIO_HB_CLASS_LOST              5 // 音訊離開了主機，client 卻沒收到（路徑上不見了）
#define AUDIO_HB_CLASS_CAPTURE_DEAD      6 // 主機的音訊擷取沒有在運作

// 擷取狀態（server 的 audio_hb::capture_state_e）
#define AUDIO_HB_CAPTURE_NOT_STARTED 0
#define AUDIO_HB_CAPTURE_RUNNING     1
#define AUDIO_HB_CAPTURE_REINIT      2
#define AUDIO_HB_CAPTURE_EXITED      3
#define AUDIO_HB_CAPTURE_DISABLED    4

#define AUDIO_HB_FLAG_QUIC       0x01 // 音訊走 QUIC datagram（quicLeft 才有意義）
#define AUDIO_HB_FLAG_QSTARVE    0x02 // server 的 §AUDIO-QSTARVE 判定中
#define AUDIO_HB_FLAG_CONTINUOUS 0x04 // 這個主機靜音時也持續送（Linux，或要求了 continuousAudio）

// 門檻
#define AUDIO_HB_MIN_DGRAMS        100  // 一個心跳間隔（2 秒，正常約 400～600 個）至少這麼多才判斷去向
#define AUDIO_HB_TICK_DEAD_MS      3000 // 擷取迴圈這麼久沒轉就算卡住（Windows 靜音時約 10 ms 轉一圈）
#define AUDIO_HB_NOT_STARTED_LIMIT 8    // 連續這麼多則（16 秒）都還沒開始擷取，算沒有在運作
#define AUDIO_HB_CONFIRM           2    // 故障類要連續這麼多則相同才成立（兩端取樣時刻不同步，單一則可能湊巧）

typedef struct _AUDIO_HB_REPORT {
    uint8_t version;
    uint8_t flags;
    uint8_t captureState;
    uint16_t tickAgeMs;
    uint16_t lastRtpSeq;
    uint32_t encoded;
    uint32_t toQuic;
    uint32_t quicRefused;
    uint32_t udp;
    uint32_t dropped;
    uint32_t quicLeft;
} AUDIO_HB_REPORT;

// 這一則與上一則之間的增量（log 用）
typedef struct _AUDIO_HB_DELTA {
    uint32_t encoded;
    uint32_t toQuic;
    uint32_t quicRefused;
    uint32_t udp;
    uint32_t dropped;
    uint32_t quicLeft;
    uint64_t clientRecv;
} AUDIO_HB_DELTA;

// 一場串流的分類狀態；開場時全部清成 0
typedef struct _AUDIO_HB_STATE {
    AUDIO_HB_REPORT prev;
    uint64_t prevClientRecv;
    int cls;            // 目前成立的分類
    int pending;        // 還在等確認的故障類
    int pendingCount;
    int notStartedCount;
    AUDIO_HB_DELTA lastDelta;
} AUDIO_HB_STATE;

static inline uint16_t audioHbRd16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t audioHbRd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// 解析一則心跳的內容（不含控制標頭）。回 1＝成功；長度不足或版本是 0 回 0。
static inline int audioHbParse(const uint8_t* p, int len, AUDIO_HB_REPORT* out) {
    if (p == NULL || out == NULL || len < AUDIO_HB_WIRE_SIZE || p[0] == 0) {
        return 0;
    }
    out->version = p[0];
    out->flags = p[1];
    out->captureState = p[2];
    out->tickAgeMs = audioHbRd16(p + 4);
    out->lastRtpSeq = audioHbRd16(p + 6);
    out->encoded = audioHbRd32(p + 8);
    out->toQuic = audioHbRd32(p + 12);
    out->quicRefused = audioHbRd32(p + 16);
    out->udp = audioHbRd32(p + 20);
    out->dropped = audioHbRd32(p + 24);
    out->quicLeft = audioHbRd32(p + 28);
    return 1;
}

static inline const char* audioHbClassName(int cls) {
    switch (cls) {
    case AUDIO_HB_CLASS_SILENT:            return "silent";
    case AUDIO_HB_CLASS_OK:                return "ok";
    case AUDIO_HB_CLASS_SEND_DROP:         return "send-drop";
    case AUDIO_HB_CLASS_HOST_QUEUE_STARVE: return "host-queue-starve";
    case AUDIO_HB_CLASS_LOST:              return "lost";
    case AUDIO_HB_CLASS_CAPTURE_DEAD:      return "capture-dead";
    default:                               return "none";
    }
}

// 只看這一則（與上一則的差）會怎麼判；不含「連續幾則才成立」。
// clientRecvValid＝clientRecv 是不是可以跟主機送出數（QUIC 看 quicLeft、UDP 看 udp）比的數。
static inline int audioHbInstant(const AUDIO_HB_STATE* st, const AUDIO_HB_REPORT* r,
                                 const AUDIO_HB_DELTA* d, int clientRecvValid) {
    // 擷取端：這幾種情況主機不會有聲音可送
    if (r->captureState == AUDIO_HB_CAPTURE_DISABLED) {
        return AUDIO_HB_CLASS_SILENT;
    }
    if (r->captureState == AUDIO_HB_CAPTURE_EXITED || r->captureState == AUDIO_HB_CAPTURE_REINIT) {
        return AUDIO_HB_CLASS_CAPTURE_DEAD;
    }
    if (r->captureState == AUDIO_HB_CAPTURE_RUNNING && r->tickAgeMs >= AUDIO_HB_TICK_DEAD_MS) {
        // Linux 的擷取是阻塞讀：音訊服務不給資料時迴圈就停在那裡。Linux 沒有音量計（§AUD-MON 停用），只能靠這個看。
        return AUDIO_HB_CLASS_CAPTURE_DEAD;
    }
    if (r->captureState == AUDIO_HB_CAPTURE_NOT_STARTED && st->notStartedCount >= AUDIO_HB_NOT_STARTED_LIMIT) {
        return AUDIO_HB_CLASS_CAPTURE_DEAD;
    }

    if (d->encoded == 0) {
        // 主機沒有產生任何音訊封包。靜音時也持續送的主機（Linux）不該發生：擷取在轉卻沒有東西出來
        if ((r->flags & AUDIO_HB_FLAG_CONTINUOUS) && r->captureState == AUDIO_HB_CAPTURE_RUNNING) {
            return AUDIO_HB_CLASS_CAPTURE_DEAD;
        }
        return AUDIO_HB_CLASS_SILENT;
    }

    // 送出端：編了很多，交給傳輸的不到兩成
    if (d->encoded >= AUDIO_HB_MIN_DGRAMS &&
        ((uint64_t)d->toQuic + d->udp) * 5 < d->encoded) {
        return AUDIO_HB_CLASS_SEND_DROP;
    }

    if (r->flags & AUDIO_HB_FLAG_QUIC) {
        if ((r->flags & AUDIO_HB_FLAG_QSTARVE) ||
            (d->toQuic >= AUDIO_HB_MIN_DGRAMS && d->quicLeft == 0)) {
            return AUDIO_HB_CLASS_HOST_QUEUE_STARVE;
        }
        if (clientRecvValid && d->quicLeft >= AUDIO_HB_MIN_DGRAMS && d->clientRecv * 5 < d->quicLeft) {
            return AUDIO_HB_CLASS_LOST;
        }
    }
    else if (clientRecvValid && d->udp >= AUDIO_HB_MIN_DGRAMS && d->clientRecv * 5 < d->udp) {
        // §AUDIO-HB-UDP：走 UDP 時原本不判 lost（匿名 log 有一半以上的場次是這條路）。client 還在等 QUIC、
        // 主機卻改送 UDP 的情況也會落在這裡
        return AUDIO_HB_CLASS_LOST;
    }
    return AUDIO_HB_CLASS_OK;
}

// 餵一則心跳，回傳目前成立的分類。clientRecv＝client 到目前為止收到的音訊封包累計：走 QUIC 時是 QUIC 音訊
// datagram 數，走 UDP 時是接收執行緒讀到的封包數（拿不到時傳 0 並把 clientRecvValid 設 0，那樣就不判 lost）。
// 傳輸換邊的那一則兩種計數接不起來，差值可能是 0；故障類要連續兩則才成立，不會因此誤判。
// silent 與 ok 立刻成立；故障類要連續 AUDIO_HB_CONFIRM 則相同才成立，中間維持原本的分類。
static inline int audioHbUpdate(AUDIO_HB_STATE* st, const AUDIO_HB_REPORT* r,
                                uint64_t clientRecv, int clientRecvValid) {
    AUDIO_HB_DELTA d;
    int instant;

    // u32 累計數取差值（繞回也正確）
    d.encoded = r->encoded - st->prev.encoded;
    d.toQuic = r->toQuic - st->prev.toQuic;
    d.quicRefused = r->quicRefused - st->prev.quicRefused;
    d.udp = r->udp - st->prev.udp;
    d.dropped = r->dropped - st->prev.dropped;
    d.quicLeft = r->quicLeft - st->prev.quicLeft;
    d.clientRecv = clientRecv >= st->prevClientRecv ? clientRecv - st->prevClientRecv : 0;

    if (r->captureState == AUDIO_HB_CAPTURE_NOT_STARTED) {
        if (st->notStartedCount < 1000000) {
            st->notStartedCount++;
        }
    }
    else {
        st->notStartedCount = 0;
    }

    instant = audioHbInstant(st, r, &d, clientRecvValid);

    if (instant == AUDIO_HB_CLASS_SILENT || instant == AUDIO_HB_CLASS_OK) {
        st->cls = instant;
        st->pending = AUDIO_HB_CLASS_NONE;
        st->pendingCount = 0;
    }
    else {
        if (st->pending == instant) {
            st->pendingCount++;
        }
        else {
            st->pending = instant;
            st->pendingCount = 1;
        }
        // 還沒確認之前維持原本的分類（第一則就是故障類時維持 none）
        if (st->pendingCount >= AUDIO_HB_CONFIRM) {
            st->cls = instant;
        }
    }

    st->prev = *r;
    st->prevClientRecv = clientRecv;
    st->lastDelta = d;
    return st->cls;
}
