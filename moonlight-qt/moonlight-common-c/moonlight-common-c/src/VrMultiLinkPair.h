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
 * 只在協商了熱插拔（server 能同 id 重綁）、這條不是主連線、沒有正在重綁、還沒收到任何 PONG 時考慮；
 * server 已拒絕或等滿 timeout_ms 才算連不到。開場不等待、不探測：先照新配對直接連，逾時才在背景退回。
 */
static inline bool vrmlp_should_fallback(bool has_fallback, bool primary, bool pending, bool ready,
                                         bool pong_seen, bool refused, bool hotadd_agreed,
                                         uint64_t now_ms, uint64_t since_ms, uint64_t timeout_ms) {
    if (!has_fallback || primary || pending || pong_seen || !hotadd_agreed) {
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
