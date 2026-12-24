// §AUDIO-GAP：FEC 還原之前的音訊資料包序號缺口統計（純邏輯，不依賴 Qt／SDL／網路）。
// 單元測試在 moonlight-qt/tests/audio_gap_log/。這支標頭只記帳與格式化，不改播放行為。
//
// 為什麼在還原之前量：FEC 會把缺的資料包補回序列，還原後就看不出網路上原本掉了多長。
// 這裡只追蹤「已收下、非重複的音訊資料包」的序號；連續缺幾包換算成毫秒，分四桶給決定
// 同位包要不要延後送參考，另存這窗的總資料包數與 FEC 還原成功的封包數。
//
// 亂序晚到的封包不可以算成掉包：等待中的序號放在 256 包的重排窗裡，晚到的封包若補回
// 缺口，窗口往前推進時就不會留下缺口。重複封包（同序號再來）也不重複計入總包數。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// 重排窗的大小（必須是 2 的次方）。音訊 5 ms 一包時約 1.28 秒。
#define AUDIO_GAP_WINDOW 256u
#define AUDIO_GAP_WINDOW_MASK (AUDIO_GAP_WINDOW - 1u)

// 場次中每 60 秒印一行
#define AUDIO_GAP_REPORT_MS 60000u

typedef struct _AUDIO_GAP_STATE {
    bool started;              // 已收到第一個資料包（nextSeq 才有效）
    bool multiLink;            // 這場走多連線收包（重複包由佇列去重）
    uint16_t nextSeq;          // 下一個還沒收到、且在重排窗最前面的序號
    uint16_t head;             // seen[head] 對應 nextSeq
    uint8_t seen[AUDIO_GAP_WINDOW]; // 重排窗內已收到的序號，相對 nextSeq 的位移
    uint32_t gaps;             // 這一窗的連續缺口次數
    uint32_t bucket[4];        // 缺口毫秒數：<=4、>4..<=8、>8..<=20、>20
    uint32_t packets;          // 這一窗收到的唯一音訊資料包數
    uint32_t recovered;        // 這一窗靠 FEC 還原成功的音訊資料包數
} AUDIO_GAP_STATE, *PAUDIO_GAP_STATE;

static inline void audioGapInit(PAUDIO_GAP_STATE st) {
    memset(st, 0, sizeof(*st));
}

static inline void audioGapSetMultiLink(PAUDIO_GAP_STATE st, bool multiLink) {
    st->multiLink = multiLink;
}

static inline void audioGapResetWindow(PAUDIO_GAP_STATE st) {
    st->gaps = 0;
    st->bucket[0] = 0;
    st->bucket[1] = 0;
    st->bucket[2] = 0;
    st->bucket[3] = 0;
    st->packets = 0;
    st->recovered = 0;
}

// 缺口毫秒數 -> 桶：0＝4 ms 以內、1＝4～8、2＝8～20、3＝20 以上（含 8、含 20）。
static inline uint32_t audioGapBucketForMs(uint32_t run, unsigned packetMs) {
    uint64_t ms = (uint64_t)run * (uint64_t)packetMs;

    if (ms <= 4) {
        return 0;
    }
    if (ms <= 8) {
        return 1;
    }
    if (ms <= 20) {
        return 2;
    }
    return 3;
}

static inline void audioGapRecordRun(PAUDIO_GAP_STATE st, uint32_t run, unsigned packetMs) {
    if (run == 0) {
        return;
    }
    st->gaps++;
    st->bucket[audioGapBucketForMs(run, packetMs)]++;
}

// 從窗頭吃掉連續已收到的序號，停在第一個缺口或空位。
static inline void audioGapAdvance(PAUDIO_GAP_STATE st) {
    while (st->seen[st->head]) {
        st->seen[st->head] = 0;
        st->head = (uint16_t)((st->head + 1u) & AUDIO_GAP_WINDOW_MASK);
        st->nextSeq = (uint16_t)(st->nextSeq + 1u);
    }
}

// 新序號跳得比重排窗還遠：窗裡所有尚未補回的缺口、以及窗外到 seq 之前的號碼，
// 都已經過了可重排的範圍，一次記成缺口後把窗清空、nextSeq 對到 seq。
static inline void audioGapOverflow(PAUDIO_GAP_STATE st, uint16_t diff, unsigned packetMs) {
    uint32_t run = 0;
    uint32_t i;

    for (i = 0; i < AUDIO_GAP_WINDOW; i++) {
        if (st->seen[(st->head + i) & AUDIO_GAP_WINDOW_MASK]) {
            if (run != 0) {
                audioGapRecordRun(st, run, packetMs);
                run = 0;
            }
        }
        else {
            run++;
        }
    }
    if (diff > AUDIO_GAP_WINDOW) {
        run += (uint32_t)diff - AUDIO_GAP_WINDOW;
    }
    if (run != 0) {
        audioGapRecordRun(st, run, packetMs);
    }
    memset(st->seen, 0, sizeof(st->seen));
    st->head = 0;
}

// 收到一個非 FEC 的音訊資料包序號（只在佇列確認不是重複、且尚未走過 FEC 還原時呼叫）。
static inline void audioGapOnPacket(PAUDIO_GAP_STATE st, uint16_t seq, unsigned packetMs) {
    uint16_t diff;

    if (!st->started) {
        st->started = true;
        st->nextSeq = (uint16_t)(seq + 1u);
        st->packets++;
        return;
    }

    diff = (uint16_t)(seq - st->nextSeq);
    if (diff >= 0x8000u) {
        // 已經在窗頭後面：重複包、或超出重排窗的舊包，不算掉包也不再加總包數
        return;
    }
    if (diff >= AUDIO_GAP_WINDOW) {
        audioGapOverflow(st, diff, packetMs);
        st->nextSeq = (uint16_t)(seq + 1u);
        st->packets++;
        return;
    }

    {
        const uint16_t idx = (uint16_t)((st->head + diff) & AUDIO_GAP_WINDOW_MASK);

        if (st->seen[idx]) {
            return; // 同序號的重複包
        }
        st->seen[idx] = 1;
        st->packets++;
        if (diff == 0) {
            audioGapAdvance(st);
        }
    }
}

static inline void audioGapOnRecovered(PAUDIO_GAP_STATE st, uint32_t count) {
    st->recovered += count;
}

// 把重排窗裡已知收到的最高序號之前的缺口收尾（印每 60 秒那行或場次結束時呼叫）。
// 呼叫後窗內不再有待補的序號，下一個資料包從新的基準繼續追蹤。
static inline void audioGapFlush(PAUDIO_GAP_STATE st, unsigned packetMs) {
    int last = -1;
    int i;
    uint32_t run = 0;

    for (i = (int)AUDIO_GAP_WINDOW - 1; i >= 0; i--) {
        if (st->seen[(st->head + (uint16_t)i) & AUDIO_GAP_WINDOW_MASK]) {
            last = i;
            break;
        }
    }
    if (last < 0) {
        return;
    }
    for (i = 0; i <= last; i++) {
        if (st->seen[(st->head + (uint16_t)i) & AUDIO_GAP_WINDOW_MASK]) {
            if (run != 0) {
                audioGapRecordRun(st, run, packetMs);
                run = 0;
            }
        }
        else {
            run++;
        }
    }
    if (run != 0) {
        audioGapRecordRun(st, run, packetMs);
    }
    memset(st->seen, 0, sizeof(st->seen));
    st->nextSeq = (uint16_t)(st->nextSeq + (uint16_t)last + 1u);
    st->head = 0;
}

// 這一窗有缺口才寫出一行（沒有掉包回 0，呼叫端不印）。final＝場次結束那行加 (final)。
static inline int audioGapFormatLine(const PAUDIO_GAP_STATE st, char* buf, size_t size, bool final) {
    if (st == NULL || buf == NULL || size == 0 || st->gaps == 0) {
        return 0;
    }
    return snprintf(buf, size,
                    "[VIPLE-AUDIO-GAP] 60s: gaps=%u (le4=%u le8=%u le20=%u gt20=%u) packets=%u recovered=%u ml=%d%s",
                    st->gaps, st->bucket[0], st->bucket[1], st->bucket[2], st->bucket[3],
                    st->packets, st->recovered, st->multiLink ? 1 : 0, final ? " (final)" : "");
}

static inline bool audioGapDue(uint64_t nowMs, uint64_t windowStartMs) {
    return nowMs - windowStartMs >= AUDIO_GAP_REPORT_MS;
}
