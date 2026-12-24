// VipleStream 2.0 §ML-PAIR：多連線的 server 位址配對（純邏輯，client 端 VrMultiLink.c 與離線測試共用）。
//
// 現行規則（舊 client 也是這個）：主連線固定是 session 自己的 local→server 位址；其他每張網卡依列舉
// 順序，挑候選清單裡「第一個和這張網卡同子網路」的 server 位址。候選清單第一個是 session 位址，
// 所以主機有兩個同網段位址時，第二張網卡也配到 session 位址，主機第二張網卡沒用到。
//
// 新規則：主連線完全不動；其他網卡仍先挑同子網路的候選，但優先挑「還沒被主連線或其他網卡用掉」
// 的位址。同一個子網路裡找不到未使用的才退回舊規則挑第一個（fallback）。不看網卡速度或類型：
// 主要那條的配對永遠不變，分散只影響後面的連線。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VRMLP_MAX_IFACES  16
#define VRMLP_MAX_SERVERS 16

/// 一張要配對的本機網卡（位址為主機位元組序，prefix_len 為 0～32）
typedef struct _VRMLP_IFACE {
    uint32_t addr;
    int prefix_len;
} VRMLP_IFACE;

typedef struct _VRMLP_PAIR {
    int iface;          ///< 對應輸入 ifs 的索引；-1＝這個子網路沒有候選
    uint32_t server;    ///< 新規則選的 server 位址（主機位元組序）；0＝沒有
    uint32_t fallback;  ///< 舊規則會選的 server 位址（同子網路第一個候選）；0＝沒有
} VRMLP_PAIR;

/// 和平常的 sameSubnet4 同義：兩邊都很寬的遮罩任一都要同網段；prefix_len 不合法一律不算同網段。
static inline bool vrmlp_same_subnet(uint32_t local_addr, uint32_t server_addr, int prefix_len) {
    uint32_t mask;
    if (prefix_len <= 0 || prefix_len > 32) {
        return false;
    }
    mask = prefix_len == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> prefix_len);
    return ((local_addr ^ server_addr) & mask) == 0;
}

static inline bool vrmlp_used_has(const uint32_t *used, int used_count, uint32_t addr) {
    int i;
    for (i = 0; i < used_count; i++) {
        if (used[i] == addr) {
            return true;
        }
    }
    return false;
}

/**
 * @brief 替其他網卡配對 server 位址。
 * @param ifs 已過濾、照原本順序排好的非主連線網卡（主連線那張不要放進來）。
 * @param servers 候選 server 位址（通常第一個是 session 位址）。
 * @param primary_server 主連線已用掉的 server 位址。
 * @param out 至少容納 n_if 筆；每筆都填好（沒有候選時 iface=-1、server=fallback=0）。
 * @return 實際配到候選的網卡數。
 */
static inline int vrmlp_plan_pairs(const VRMLP_IFACE *ifs, int n_if,
                                   const uint32_t *servers, int n_srv,
                                   uint32_t primary_server, VRMLP_PAIR *out) {
    uint32_t used[VRMLP_MAX_IFACES + VRMLP_MAX_SERVERS];
    int used_count = 0;
    int i, k, paired = 0;

    if (n_if > VRMLP_MAX_IFACES) {
        n_if = VRMLP_MAX_IFACES;
    }
    if (n_srv > VRMLP_MAX_SERVERS) {
        n_srv = VRMLP_MAX_SERVERS;
    }
    if (primary_server != 0) {
        used[used_count++] = primary_server;
    }
    for (i = 0; i < n_if; i++) {
        uint32_t old_match = 0;
        uint32_t unused_match = 0;
        out[i].iface = -1;
        out[i].server = 0;
        out[i].fallback = 0;
        for (k = 0; k < n_srv; k++) {
            const uint32_t s = servers[k];
            if (s == 0 || !vrmlp_same_subnet(ifs[i].addr, s, ifs[i].prefix_len)) {
                continue;
            }
            if (old_match == 0) {
                old_match = s;
            }
            if (!vrmlp_used_has(used, used_count, s)) {
                unused_match = s;
                break;
            }
        }
        if (old_match == 0) {
            continue;
        }
        out[i].iface = i;
        out[i].fallback = old_match;
        out[i].server = unused_match != 0 ? unused_match : old_match;
        paired++;
        if (!vrmlp_used_has(used, used_count, out[i].server) &&
            used_count < (int)(sizeof(used) / sizeof(used[0]))) {
            used[used_count++] = out[i].server;
        }
    }
    return paired;
}

/**
 * @brief 這條配到不同 server 位址的連線該不該退回舊配法。
 * 只在協商了熱插拔（server 能同 id 重綁）、這條不是主連線、沒有正在重綁、介面還在、還沒收到任何 PONG 時考慮；
 * server 已拒絕或等滿 timeout_ms 才算連不到。開場不等待、不探測：先照新配對直接連，逾時才在背景退回。
 */
static inline bool vrmlp_should_fallback(bool has_fallback, bool primary, bool pending, bool ready,
                                         bool pong_seen, bool refused, bool hotadd_agreed, bool if_gone,
                                         uint64_t now_ms, uint64_t since_ms, uint64_t timeout_ms) {
    if (!has_fallback || primary || pending || if_gone || pong_seen || !hotadd_agreed) {
        return false;
    }
    if (refused) {
        return true;
    }
    if (!ready || since_ms == 0 || now_ms < since_ms) {
        return false;
    }
    return now_ms - since_ms >= timeout_ms;
}

/// 主機能中途換位址（連不到可以退回）才用分散的新配法；不能就用原本的配法。
static inline uint32_t vrmlp_server_for_host(bool can_rebind, uint32_t spread, uint32_t fallback) {
    return can_rebind || fallback == 0 ? spread : fallback;
}

/// §ML-PAIR：舊配法退回資訊什麼時候作廢。收到有效 PONG 已確認這條可用、或開始重綁／提交重綁時清掉，
/// 免得之後重綁把 lastPongMs 歸零又拿同一個舊位址再退一次。
static inline uint32_t vrmlp_fallback_kept(uint32_t fallback, bool valid_pong, bool rebind_start, bool rebind_commit) {
    if (valid_pong || rebind_start || rebind_commit) {
        return 0;
    }
    return fallback;
}

/// §ML-PAIR：退回計時從這條連線第一次 ready 之後送出第一個 PING 起算；已起算或還沒 ready 就不改。
static inline uint64_t vrmlp_pair_timer_on_ping(uint64_t since_ms, bool ready, bool pong_seen, uint64_t now_ms) {
    if (since_ms != 0 || !ready || pong_seen) {
        return since_ms;
    }
    return now_ms;
}

// §ML-PAIR-RETRY（2026-12-24）：新配對位址收不到 PONG 時，先停送舊位址的 PING，等主機的同 id 重綁靜默門檻
// （2 s，加 500 ms 餘裕，和既有 ifGone 等待一致）過了才送 HELLO 回舊配法；失敗／被拒絕後再加長間隔重試，
// 次數有上限。狀態全部由 ping 執行緒持有；純邏輯，VrMultiLink.c 與離線測試共用。
#define VRMLP_FALLBACK_SILENCE_MS   2500u  // 主機 hotadd_rebind_allowed 要 2 s 沒有 PING；多留 500 ms 給抖動
#define VRMLP_FALLBACK_MAX_TRIES    4u     // 最多送出 4 次退回 HELLO（第一次 + 3 次重試）
#define VRMLP_FALLBACK_RETRY_BASE_MS 2000u // 第 1 次重試間隔；之後每次加倍
#define VRMLP_FALLBACK_RETRY_MAX_MS  8000u

typedef enum _VRMLP_FB_PHASE {
    VRMLP_FB_IDLE = 0,     // 沒有退回流程
    VRMLP_FB_SILENCE = 1,  // 已停送舊位址 PING，等主機靜默門檻（atMs）
    VRMLP_FB_ATTEMPT = 2,  // 已送出／正在送一次退回重綁的 HELLO
    VRMLP_FB_BACKOFF = 3,  // 上一次失敗，等間隔到（atMs）再送
} VRMLP_FB_PHASE;

typedef enum _VRMLP_FB_STEP {
    VRMLP_FB_STEP_NONE = 0,
    VRMLP_FB_STEP_LAUNCH = 1,  // 現在送退回重綁的 HELLO（hotaddStartRebind）
    VRMLP_FB_STEP_RETRY = 2,   // 這次失敗了，已排下一次（atMs）
    VRMLP_FB_STEP_GIVE_UP = 3, // 次數用完，放棄（狀態已清）
} VRMLP_FB_STEP;

typedef struct _VRMLP_FALLBACK {
    uint32_t target;  // 舊配法 server 位址（呼叫端位址表示法；0＝沒有）
    uint8_t phase;    // VRMLP_FB_PHASE
    uint8_t tries;    // 已送出的退回嘗試次數
    uint64_t atMs;    // SILENCE／BACKOFF 的下一個動作時刻
} VRMLP_FALLBACK;

static inline bool vrmlp_fallback_active(const VRMLP_FALLBACK* fb) {
    return fb != NULL && fb->phase != VRMLP_FB_IDLE;
}

static inline void vrmlp_fallback_clear(VRMLP_FALLBACK* fb) {
    if (fb == NULL) {
        return;
    }
    fb->target = 0;
    fb->phase = VRMLP_FB_IDLE;
    fb->tries = 0;
    fb->atMs = 0;
}

/// 停送舊位址 PING 之後，最早什麼時候可以送退回重綁的 HELLO。從最後一次送出舊位址 PING 起算靜默門檻；
/// 還沒送過 PING 就不用等。
static inline uint64_t vrmlp_fallback_first_ms(uint64_t now_ms, uint64_t last_ping_ms) {
    uint64_t not_before;
    if (last_ping_ms == 0) {
        return now_ms;
    }
    not_before = last_ping_ms + (uint64_t)VRMLP_FALLBACK_SILENCE_MS;
    return not_before > now_ms ? not_before : now_ms;
}

/// 第 tries 次嘗試失敗後要等多久（tries 是已送出的次數，1 起算）：2 s、4 s、8 s…上限 8 s。
static inline uint32_t vrmlp_fallback_retry_ms(uint8_t tries) {
    uint32_t delay = VRMLP_FALLBACK_RETRY_BASE_MS;
    uint8_t i;
    for (i = 1; i < tries && delay < VRMLP_FALLBACK_RETRY_MAX_MS; i++) {
        delay *= 2;
    }
    return delay > VRMLP_FALLBACK_RETRY_MAX_MS ? VRMLP_FALLBACK_RETRY_MAX_MS : delay;
}

static inline void vrmlp_fallback_begin(VRMLP_FALLBACK* fb, uint32_t target, uint64_t now_ms, uint64_t last_ping_ms) {
    if (fb == NULL) {
        return;
    }
    fb->target = target;
    fb->phase = VRMLP_FB_SILENCE;
    fb->tries = 0;
    fb->atMs = vrmlp_fallback_first_ms(now_ms, last_ping_ms);
}

static inline VRMLP_FB_STEP vrmlp_fallback_schedule_retry(VRMLP_FALLBACK* fb, uint64_t now_ms) {
    if (fb == NULL || fb->phase != VRMLP_FB_ATTEMPT) {
        return VRMLP_FB_STEP_NONE;
    }
    if (fb->tries >= VRMLP_FALLBACK_MAX_TRIES) {
        vrmlp_fallback_clear(fb);
        return VRMLP_FB_STEP_GIVE_UP;
    }
    fb->phase = VRMLP_FB_BACKOFF;
    fb->atMs = now_ms + (uint64_t)vrmlp_fallback_retry_ms(fb->tries);
    return VRMLP_FB_STEP_RETRY;
}

/// 每次 ping 迴圈呼叫：時間到就回 LAUNCH（呼叫端送 HELLO 並把狀態留在 ATTEMPT）；重綁成功由呼叫端
/// vrmlp_fallback_clear；pending 中不動作；pending 結束卻沒 ready＝這次失敗，排下一次或放棄。
static inline VRMLP_FB_STEP vrmlp_fallback_step(VRMLP_FALLBACK* fb, uint64_t now_ms, bool pending, bool ready) {
    if (fb == NULL || fb->phase == VRMLP_FB_IDLE) {
        return VRMLP_FB_STEP_NONE;
    }
    if (fb->phase == VRMLP_FB_SILENCE || fb->phase == VRMLP_FB_BACKOFF) {
        if (now_ms < fb->atMs) {
            return VRMLP_FB_STEP_NONE;
        }
        if (fb->tries >= VRMLP_FALLBACK_MAX_TRIES) {
            vrmlp_fallback_clear(fb);
            return VRMLP_FB_STEP_GIVE_UP;
        }
        fb->tries++;
        fb->phase = VRMLP_FB_ATTEMPT;
        fb->atMs = 0;
        return VRMLP_FB_STEP_LAUNCH;
    }
    // ATTEMPT
    if (pending) {
        return VRMLP_FB_STEP_NONE;
    }
    if (ready) {
        vrmlp_fallback_clear(fb);  // 已連上（正常 commit 會清；這裡保險）
        return VRMLP_FB_STEP_NONE;
    }
    return vrmlp_fallback_schedule_retry(fb, now_ms);
}

/// 呼叫端收到 LAUNCH 後開 socket／送 HELLO 失敗（例如暫時開不起 socket）：和一次失敗的嘗試一樣處理。
static inline VRMLP_FB_STEP vrmlp_fallback_launch_failed(VRMLP_FALLBACK* fb, uint64_t now_ms) {
    return vrmlp_fallback_schedule_retry(fb, now_ms);
}

/// 網卡消失時取消進行中的退回流程，並把目標位址還給 fallbackServerBe：
/// 停在這裡只會對著不存在的本機位址重試；等網卡回來（同一個本機位址）再從頭計時。
static inline uint32_t vrmlp_fallback_resume_on_if_gone(uint32_t fallback_be, VRMLP_FALLBACK* fb) {
    if (fallback_be == 0 && vrmlp_fallback_active(fb)) {
        fallback_be = fb->target;
    }
    vrmlp_fallback_clear(fb);
    return fallback_be;
}
