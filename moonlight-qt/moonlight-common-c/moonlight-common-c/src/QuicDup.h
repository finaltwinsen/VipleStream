#pragma once

#include <stdint.h>
#include <string.h>

// §Q-DUP：MPQUIC 內影像／聲音在每條可用路徑各送一份時的純函式（不碰 picoquic／
// 執行緒，給單元測試直接編）。dup 模式由 StreamConfig.quicDup 決定：協商成立才開，
// 沒協商成功兩端行為與以往逐項相同。
// 收端用 tracker 記每個 seq 的首到路徑與時刻：同一 seq 第二份到時算兩份到達時間差，
// 缺口等待取樣本 p95；第二份是正常複本，不進 reorder／loss 統計。

#define QUIC_DUP_JITTER_SLOTS_NORMAL 256   // 非 dup（或非影像 flow）的 jitter 格數
#define QUIC_DUP_JITTER_SLOTS_VIDEO  1024  // dup 影像 flow：40 Mbps × 85 ms 約 354 包，256 格會爆
#define QUIC_DUP_WAIT_MIN_US         10000 // 等待下限（同正常流程 floor）
#define QUIC_DUP_WAIT_CAP_US         120000 // 慢的那條落後超過這個值就不等它：重要一張畫面比較快，也不讓慢路拖累快路
#define QUIC_DUP_WAIT_MARGIN_US      5000  // p95 之上再留的餘裕
#define QUIC_DUP_CUT_MIN_US          60000u // §Q-DUP-CUT：路徑靜默門檻下限（同 host 端 CUT_MIN_US）
#define QUIC_DUP_LAG_WINDOW_US       3000000ULL // p95 只計近 3 秒的樣本
#define QUIC_DUP_TRACK_WINDOW_US     2000000ULL // seq 首到紀錄有效窗：遠大於等待上限，seq 繞回（65536 包）晚到此窗外才不會誤判複本
#define QUIC_DUP_TRACK_SIZE          2048 // 每個 flow 各一張、以 seq 直接索引（2 的次方）
#define QUIC_DUP_TRACK_FLOWS         4
#define QUIC_DUP_LAG_SAMPLE_GAP_US   4000ULL // 樣本至少隔 4 ms：512 筆約涵蓋 2 秒，不會只剩最近一兩張畫面
#define QUIC_DUP_LAG_SAMPLES         512
#define QUIC_DUP_MAX_PATHS           8    // 與 QUIC_MAX_SUBFLOWS 對應（路徑 key 為 subflow slot 時才計入 firstByPath）
#define QUIC_DUP_FLOW_VIDEO          1    // QUIC_FLOW_VIDEO（QuicTransport.h）；tracker 以 flow 值區分序號空間

#define QUIC_DUP_FEC_GROUPS_NORMAL   32
#define QUIC_DUP_FEC_GROUPS_MAX      256

// jitter 格數：只有 dup 模式的影像 flow 放大到 1024，其餘維持 256。
static inline int quicDupJitterSlotCount(int dupMode, int isVideoFlow)
{
    return (dupMode && isVideoFlow) ? QUIC_DUP_JITTER_SLOTS_VIDEO
                                    : QUIC_DUP_JITTER_SLOTS_NORMAL;
}

// FEC 群組數跟著等待時間放大：等待越久，慢路徑的複本／parity 越晚到，群組要活越久，
// 同時在飛的群組就越多。非 dup 維持原本 32 組。回傳 2 的次方（bucket 以模數取用）。
static inline int quicDupFecGroupCount(int dupMode, uint32_t waitUs)
{
    uint32_t groups = QUIC_DUP_FEC_GROUPS_NORMAL;
    if (!dupMode)
        return (int)groups;
    while (groups < QUIC_DUP_FEC_GROUPS_MAX &&
           waitUs > groups * 1250u) // 32 組對應 40 ms，之後每翻倍多撐一倍等待
        groups *= 2;
    return (int)groups;
}

// 缺口等待時間：量得到 lag 時用近窗 p95 ＋餘裕；還沒量到時用兩條路徑 smoothed
// RTT 的差（保守用整個差，不取一半）。
static inline uint32_t quicDupWaitUs(int haveLagSample, uint32_t lagP95Us, uint32_t rttDiffUs)
{
    uint32_t w;
    if (haveLagSample) {
        if (lagP95Us >= QUIC_DUP_WAIT_CAP_US)
            return QUIC_DUP_WAIT_MIN_US;
        w = lagP95Us + QUIC_DUP_WAIT_MARGIN_US;
    } else {
        if (rttDiffUs >= QUIC_DUP_WAIT_CAP_US)
            return QUIC_DUP_WAIT_MIN_US;
        w = rttDiffUs;
    }
    if (w < QUIC_DUP_WAIT_MIN_US)
        w = QUIC_DUP_WAIT_MIN_US;
    if (w > QUIC_DUP_WAIT_CAP_US)
        w = QUIC_DUP_WAIT_CAP_US;
    return w;
}

// §Q-DUP-CUT：收不到東西多久算「這條路不在送了」（µs）＝ max(3×RTT, 60ms)，溢位飽和。
// 下限擋正常封包間隔（60fps 每幀約 16.7ms、聲音約 20ms 一包）與 ACK 合併，高 RTT 跟 RTT 走。
static inline uint32_t quicDupCutThresholdUs(uint32_t rttUs)
{
    uint64_t thr = (uint64_t)rttUs * 3u;
    if (thr < QUIC_DUP_CUT_MIN_US)
        thr = QUIC_DUP_CUT_MIN_US;
    if (thr > 0xffffffffULL)
        thr = 0xffffffffULL;
    return (uint32_t)thr;
}

// §Q-DUP-CUT：這條路徑現在還算不算「在送」（jitter 等待要不要等它的複本／把它算進雙路 lag）。
// 從沒收過（lastRecvUs=0）、時鐘倒退、或靜默超過門檻都不算：在主路斷掉時等它的複本只會把
// 缺口等待拉成整段雙路 lag（舊版固定等到 1 秒）。只在 dupMode 走這條，非 dup 行為不變。
static inline int quicDupPathStillSending(uint64_t nowUs, uint64_t lastRecvUs, uint32_t rttUs)
{
    if (lastRecvUs == 0 || nowUs < lastRecvUs)
        return 0;
    return (nowUs - lastRecvUs) < quicDupCutThresholdUs(rttUs) ? 1 : 0;
}

typedef struct _QUIC_DUP_TRACK_ENTRY {
    uint16_t seq;
    uint64_t firstUs;
    int32_t pathKey;    // 呼叫端給的路徑識別（subflow slot）；只做相等比較
    uint8_t flow;
    uint8_t valid;
    uint32_t pathMask;  // 已到過的路徑 bit（pathKey 0..30 時有效）
} QUIC_DUP_TRACK_ENTRY;

typedef struct _QUIC_DUP_LAG_SAMPLE {
    uint32_t lagUs;
    uint64_t atUs;
    uint8_t valid;
} QUIC_DUP_LAG_SAMPLE;

typedef struct _QUIC_DUP_TRACKER {
    QUIC_DUP_TRACK_ENTRY entries[QUIC_DUP_TRACK_FLOWS][QUIC_DUP_TRACK_SIZE];
    QUIC_DUP_LAG_SAMPLE samples[QUIC_DUP_LAG_SAMPLES];
    int nextSample;
    uint64_t lastSampleUs;
    uint64_t firstByPath[QUIC_DUP_MAX_PATHS];
    uint64_t dupCount;
    uint64_t lagSampleCount;
} QUIC_DUP_TRACKER;

static inline void quicDupTrackerInit(QUIC_DUP_TRACKER* t)
{
    memset(t, 0, sizeof(*t));
}

// 觀察一封包的到達。回傳 1＝複本（同 flow＋seq 已在有效窗內先到過），0＝首到（已記下）。
// 複本且 sampleLag、又是一條新路徑第一次帶到這 seq 時，*lagUsOut＝距首到的時間差。
// pathKey 不限範圍；0..7 時另計入 firstByPath 給每 10 秒彙總 log 用。
static inline int quicDupTrackerObserve(QUIC_DUP_TRACKER* t, int flow, uint16_t seq,
                                        int pathKey, uint64_t nowUs, int sampleLag,
                                        uint32_t* lagUsOut)
{
    uint32_t bit = (pathKey >= 0 && pathKey < 31) ? (1u << (unsigned)pathKey) : 0u;
    if (lagUsOut)
        *lagUsOut = 0;
    // 每個封包都會走到這裡（兩條路時每秒上萬次），所以用 seq 直接索引、不掃表
    QUIC_DUP_TRACK_ENTRY* e =
        &t->entries[flow & (QUIC_DUP_TRACK_FLOWS - 1)][seq & (QUIC_DUP_TRACK_SIZE - 1)];
    // 超過有效窗的舊紀錄（seq 已繞回）當首到處理
    if (e->valid && e->flow == (uint8_t)flow && e->seq == seq &&
        nowUs >= e->firstUs && nowUs - e->firstUs <= QUIC_DUP_TRACK_WINDOW_US) {
        // 複本：不存、只計數。lag 只在「新路徑」第一次帶到這 seq 時量。
        t->dupCount++;
        if (e->pathKey == (int32_t)pathKey || (bit != 0 && (e->pathMask & bit) != 0))
            return 1; // 同一路徑又帶到同一 seq，不重複量 lag
        e->pathMask |= bit;
        if (sampleLag) {
            uint32_t lag = (uint32_t)(nowUs - e->firstUs);
            if (lagUsOut)
                *lagUsOut = lag;
            if (t->lagSampleCount == 0 || nowUs < t->lastSampleUs ||
                nowUs - t->lastSampleUs >= QUIC_DUP_LAG_SAMPLE_GAP_US) {
                QUIC_DUP_LAG_SAMPLE* s = &t->samples[t->nextSample];
                t->nextSample = (t->nextSample + 1) & (QUIC_DUP_LAG_SAMPLES - 1);
                t->lastSampleUs = nowUs;
                s->lagUs = lag;
                s->atUs = nowUs;
                s->valid = 1;
                t->lagSampleCount++;
            }
        }
        return 1;
    }
    e->seq = seq;
    e->firstUs = nowUs;
    e->pathKey = (int32_t)pathKey;
    e->flow = (uint8_t)flow;
    e->valid = 1;
    e->pathMask = bit;
    if (pathKey >= 0 && pathKey < QUIC_DUP_MAX_PATHS)
        t->firstByPath[pathKey]++;
    return 0;
}

#define QUIC_CELL_CAP_ACTION_NONE        0
#define QUIC_CELL_CAP_ACTION_CLOSE       1  // 已達上限，關掉這條計量路徑（還剩別條活著）
#define QUIC_CELL_CAP_ACTION_NOTIFY_ONLY 2  // 已達上限但只剩這條活著：不關，只提示一次

// §CELL-CAP：計量路徑的用量判斷（純函式，呼叫端在 QuicTransport.c 的 IO 健康檢查跑）。
// capBytes=0（未設定／不限）或這場從頭就只有計量路徑（hadNonMeteredAtStart=0；
// 使用者關 Wi-Fi 整場走行動網路）都不套用上限。
static inline int quicCellCapAction(uint64_t meteredBytes, uint64_t capBytes, int onlyLivePath, int hadNonMeteredAtStart)
{
    if (capBytes == 0 || !hadNonMeteredAtStart)
        return QUIC_CELL_CAP_ACTION_NONE;
    if (meteredBytes < capBytes)
        return QUIC_CELL_CAP_ACTION_NONE;
    return onlyLivePath ? QUIC_CELL_CAP_ACTION_NOTIFY_ONLY : QUIC_CELL_CAP_ACTION_CLOSE;
}

// 近窗 lag 樣本的 p95（微秒）。窗內無樣本回 0。
static inline int quicDupLagP95(const QUIC_DUP_TRACKER* t, uint64_t nowUs, uint32_t* outUs)
{
    uint32_t vals[QUIC_DUP_LAG_SAMPLES];
    int n = 0;
    for (int i = 0; i < QUIC_DUP_LAG_SAMPLES; i++) {
        const QUIC_DUP_LAG_SAMPLE* s = &t->samples[i];
        if (!s->valid)
            continue;
        if (nowUs < s->atUs || nowUs - s->atUs > QUIC_DUP_LAG_WINDOW_US)
            continue;
        vals[n++] = s->lagUs;
    }
    if (n == 0)
        return 0;
    // 樣本數有限（<=512），插入排序足夠；呼叫端會快取結果，不必每封包重算。
    for (int i = 1; i < n; i++) {
        uint32_t v = vals[i];
        int j = i - 1;
        while (j >= 0 && vals[j] > v) {
            vals[j + 1] = vals[j];
            j--;
        }
        vals[j + 1] = v;
    }
    int idx = (int)(((uint64_t)n * 95u + 99u) / 100u) - 1; // ceil(0.95n) - 1
    if (idx < 0)
        idx = 0;
    if (idx >= n)
        idx = n - 1;
    *outUs = vals[idx];
    return 1;
}
