// §ML-PAIR 的單元測試：VrMultiLinkPair.h 的配對規則（不碰 socket、Qt、SDL）。
#include "VrMultiLinkPair.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
static int g_fail;

#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define IP(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#define MASK(n) ((n) == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (n)))

static uint32_t old_first_match(const VRMLP_IFACE *iface, const uint32_t *servers, int n_srv) {
    int k;
    for (k = 0; k < n_srv; k++) {
        const uint32_t mask = iface->prefix_len <= 0 || iface->prefix_len > 32 ? 0 : MASK(iface->prefix_len);
        if (mask != 0 && servers[k] != 0 && ((iface->addr ^ servers[k]) & mask) == 0) {
            return servers[k];
        }
    }
    return 0;
}

static void testSameSubnetTwoCardsPrefersUnused(void) {
    // 主機兩個位址都在 192.168.1.0/24、client 第二張網卡也在同一個網段：
    // 舊規則會兩個都配 .10；新規則讓第二條配 .20，並記下舊配法 .10 當 fallback。
    const VRMLP_IFACE ifs[] = {{IP(192, 168, 1, 50), 24}};
    const uint32_t servers[] = {IP(192, 168, 1, 10), IP(192, 168, 1, 20)};
    VRMLP_PAIR out[1];
    memset(out, 0, sizeof(out));
    CHECK(vrmlp_plan_pairs(ifs, 1, servers, 2, servers[0], out) == 1);
    CHECK(out[0].iface == 0);
    CHECK(out[0].server == IP(192, 168, 1, 20));
    CHECK(out[0].fallback == IP(192, 168, 1, 10));
    CHECK(old_first_match(&ifs[0], servers, 2) == out[0].fallback);  // 舊規則確實會配 .10
    CHECK(out[0].server != out[0].fallback);
}

static void testPrimaryPairingStays(void) {
    // 主連線的 session 位址永遠還是 servers[0]；分散只從其他網卡開始，不會被換到另一張主機網卡。
    // 這裡用一個「較慢」的第二張 server 位址（.99），驗證它只給第二條用，主連線欄位不在輸出裡、不變。
    const VRMLP_IFACE ifs[] = {{IP(10, 0, 0, 8), 24}};
    const uint32_t servers[] = {IP(10, 0, 0, 1), IP(10, 0, 0, 99)};
    VRMLP_PAIR out[1];
    CHECK(vrmlp_plan_pairs(ifs, 1, servers, 2, servers[0], out) == 1);
    CHECK(out[0].server == IP(10, 0, 0, 99));
    CHECK(out[0].fallback == IP(10, 0, 0, 1));
}

static void testDifferentSubnetUsesOnlyMatchingCandidate(void) {
    // 第二張網卡在別的網段：只配同網段的候選；本來就只會配到其中一個，新舊相同。
    const VRMLP_IFACE ifs[] = {{IP(10, 0, 0, 50), 24}};
    const uint32_t servers[] = {IP(192, 168, 1, 10), IP(10, 0, 0, 5)};
    VRMLP_PAIR out[1];
    CHECK(vrmlp_plan_pairs(ifs, 1, servers, 2, servers[0], out) == 1);
    CHECK(out[0].iface == 0);
    CHECK(out[0].server == IP(10, 0, 0, 5));
    CHECK(out[0].fallback == IP(10, 0, 0, 5));

    // 第二張網卡和自己網段的候選都沒有：不配（和舊規則一樣）。
    const VRMLP_IFACE other[] = {{IP(192, 168, 2, 50), 24}};
    memset(out, 0x5a, sizeof(out));
    CHECK(vrmlp_plan_pairs(other, 1, servers, 2, servers[0], out) == 0);
    CHECK(out[0].iface == -1);
    CHECK(out[0].server == 0);
    CHECK(out[0].fallback == 0);
}

static void testOnlyOneClientCard(void) {
    // 只有一張網卡＝只有主連線，沒有其他網卡要配。
    const uint32_t servers[] = {IP(192, 168, 1, 10), IP(192, 168, 1, 20)};
    VRMLP_PAIR out[1];
    memset(out, 0, sizeof(out));
    CHECK(vrmlp_plan_pairs(NULL, 0, servers, 2, servers[0], out) == 0);
}

static void testHostOnlyOneAddress(void) {
    // 主機只有一個位址：其他網卡照舊配到它，fallback 相同（不會觸發退回重綁）。
    const VRMLP_IFACE ifs[] = {{IP(192, 168, 1, 50), 24}, {IP(192, 168, 1, 51), 24}};
    const uint32_t servers[] = {IP(192, 168, 1, 10)};
    VRMLP_PAIR out[2];
    CHECK(vrmlp_plan_pairs(ifs, 2, servers, 1, servers[0], out) == 2);
    CHECK(out[0].server == IP(192, 168, 1, 10));
    CHECK(out[0].fallback == IP(192, 168, 1, 10));
    CHECK(out[1].server == IP(192, 168, 1, 10));
    CHECK(out[1].fallback == IP(192, 168, 1, 10));
}

static void testVpnAddresses(void) {
    // VPN 位址（Tailscale 100.64/10、WireGuard 10.8/24）在 client 和一般網卡一樣只比同子網路：
    // 同網段且還有沒用過的候選就配它，沒有的話照舊；不會因為是 VPN 就另外處理（上層也不看網卡類型）。
    const VRMLP_IFACE ifs[] = {{IP(192, 168, 1, 50), 24}, {IP(10, 8, 0, 2), 24}};
    const uint32_t servers[] = {IP(192, 168, 1, 10), IP(192, 168, 1, 20), IP(10, 8, 0, 1), IP(100, 64, 0, 5)};
    VRMLP_PAIR out[2];
    CHECK(vrmlp_plan_pairs(ifs, 2, servers, 4, servers[0], out) == 2);
    CHECK(out[0].server == IP(192, 168, 1, 20));  // 一般網卡分到第二個同網段位址
    CHECK(out[0].fallback == IP(192, 168, 1, 10));
    CHECK(out[1].server == IP(10, 8, 0, 1));      // VPN 網卡配 VPN 位址
    CHECK(out[1].fallback == IP(10, 8, 0, 1));

    // 只有 VPN 網卡、主機只廣告 session 位址與 VPN 位址：VPN 網卡配 VPN 位址，舊規則也一樣。
    const VRMLP_IFACE vpnOnly[] = {{IP(100, 64, 0, 2), 10}};
    const uint32_t servers2[] = {IP(192, 168, 1, 10), IP(100, 64, 0, 1)};
    CHECK(vrmlp_plan_pairs(vpnOnly, 1, servers2, 2, servers2[0], out) == 1);
    CHECK(out[0].server == IP(100, 64, 0, 1));
    CHECK(out[0].fallback == IP(100, 64, 0, 1));

    // /32 VPN 介面（常見點對點遮罩）只認得完全相同的位址，算不算同網段由 prefix_len 決定。
    const VRMLP_IFACE hostRoute[] = {{IP(100, 64, 0, 2), 32}};
    CHECK(vrmlp_plan_pairs(hostRoute, 1, servers2, 2, servers2[0], out) == 0);
    CHECK(out[0].iface == -1);
}

static void testIPv4OnlyPrefixHandling(void) {
    // 這一層只有 IPv4 位址（上層在非 AF_INET session 就不開多連線，介面也只收 AF_INET）。
    // 不合法的 prefix（0、超過 32、負數）不算同網段，和舊 sameSubnet4 相同。
    CHECK(vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 1, 2), 24));
    CHECK(!vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 2, 2), 24));
    CHECK(vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 2, 2), 16));  // 重疊的 /16 也算同網段
    CHECK(vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 1, 1), 32));
    CHECK(!vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 1, 2), 32));
    CHECK(!vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 1, 1), 0));
    CHECK(!vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 1, 1), 33));
    CHECK(!vrmlp_same_subnet(IP(192, 168, 1, 1), IP(192, 168, 1, 1), -1));

    const VRMLP_IFACE badPrefix[] = {{IP(192, 168, 1, 50), 0}, {IP(192, 168, 1, 51), 33}, {IP(192, 168, 1, 52), -1}};
    const uint32_t servers[] = {IP(192, 168, 1, 10), IP(192, 168, 1, 20)};
    VRMLP_PAIR out[3];
    CHECK(vrmlp_plan_pairs(badPrefix, 3, servers, 2, servers[0], out) == 0);
    CHECK(out[0].iface == -1 && out[1].iface == -1 && out[2].iface == -1);
}

static void testMoreCardsThanServerAddresses(void) {
    // 兩張其他網卡、主機只有兩個位址：第一張配到未使用的 .20，第二張沒有第三個位址可用，
    // 退回舊規則的 .10；不會無限重複或改動第一張。
    const VRMLP_IFACE ifs[] = {{IP(192, 168, 1, 50), 24}, {IP(192, 168, 1, 51), 24}};
    const uint32_t servers[] = {IP(192, 168, 1, 10), IP(192, 168, 1, 20)};
    VRMLP_PAIR out[2];
    CHECK(vrmlp_plan_pairs(ifs, 2, servers, 2, servers[0], out) == 2);
    CHECK(out[0].server == IP(192, 168, 1, 20));
    CHECK(out[0].fallback == IP(192, 168, 1, 10));
    CHECK(out[1].server == IP(192, 168, 1, 10));  // 沒有未使用候選 -> 舊配法
    CHECK(out[1].fallback == IP(192, 168, 1, 10));

    // 主機有三個位址：兩張依序配到 .20、.30，都不同於主連線的 .10。
    const uint32_t servers3[] = {IP(192, 168, 1, 10), IP(192, 168, 1, 20), IP(192, 168, 1, 30)};
    memset(out, 0, sizeof(out));
    CHECK(vrmlp_plan_pairs(ifs, 2, servers3, 3, servers3[0], out) == 2);
    CHECK(out[0].server == IP(192, 168, 1, 20));
    CHECK(out[1].server == IP(192, 168, 1, 30));
    CHECK(out[1].fallback == IP(192, 168, 1, 10));
}

static void testCandidateOrderAndDuplicates(void) {
    // 候選清單的先後順序照舊決定 fallback；重複的候選不會讓第二張網卡又挑到已用過的第一個。
    const VRMLP_IFACE ifs[] = {{IP(192, 168, 1, 50), 24}};
    const uint32_t servers[] = {IP(192, 168, 1, 10), IP(192, 168, 1, 10), IP(192, 168, 1, 20), 0, IP(192, 168, 1, 20)};
    VRMLP_PAIR out[1];
    CHECK(vrmlp_plan_pairs(ifs, 1, servers, 5, servers[0], out) == 1);
    CHECK(out[0].server == IP(192, 168, 1, 20));
    CHECK(out[0].fallback == IP(192, 168, 1, 10));

    // 主連線位址不在候選清單裡時，第一個同網段候選本來就沒被用過：新舊相同（fallback == server）。
    const uint32_t noPrimary[] = {IP(192, 168, 1, 20), IP(192, 168, 1, 30)};
    CHECK(vrmlp_plan_pairs(ifs, 1, noPrimary, 2, IP(192, 168, 1, 10), out) == 1);
    CHECK(out[0].server == IP(192, 168, 1, 20));
    CHECK(out[0].fallback == IP(192, 168, 1, 20));
}

static void testFallbackClearing(void) {
    // §ML-PAIR：有效 PONG、重綁開始、重綁提交都會清掉舊配法退回位址；其他時候保留。
    const uint32_t fb = IP(192, 168, 1, 10);
    CHECK(vrmlp_fallback_kept(fb, false, false, false) == fb);
    CHECK(vrmlp_fallback_kept(fb, true, false, false) == 0);
    CHECK(vrmlp_fallback_kept(fb, false, true, false) == 0);
    CHECK(vrmlp_fallback_kept(fb, false, false, true) == 0);
    CHECK(vrmlp_fallback_kept(fb, true, true, true) == 0);
    CHECK(vrmlp_fallback_kept(0, false, false, false) == 0);
}

static void testFallbackTimerStart(void) {
    // §ML-PAIR：計時從第一次 ready 之後送出第一個 PING 起算；還沒 ready 不起算，起算後不再改。
    const uint64_t t0 = 5000;
    CHECK(vrmlp_pair_timer_on_ping(0, false, false, t0) == 0);
    CHECK(vrmlp_pair_timer_on_ping(0, true, true, t0) == 0);
    CHECK(vrmlp_pair_timer_on_ping(0, true, false, t0) == t0);
    CHECK(vrmlp_pair_timer_on_ping(t0, true, false, t0 + 250) == t0);
    CHECK(vrmlp_pair_timer_on_ping(t0, false, false, t0 + 250) == t0);
    const uint64_t since = vrmlp_pair_timer_on_ping(0, true, false, t0);
    CHECK(!vrmlp_should_fallback(true, false, false, true, false, false, true, false, t0 + 1499, since, 1500));
    CHECK(vrmlp_should_fallback(true, false, false, true, false, false, true, false, t0 + 1500, since, 1500));
}

static void testFallbackDecision(void) {
    const uint64_t t0 = 10000;
    // 沒有 fallback／主連線／重綁中／已收過 PONG／沒協商熱插拔：都不退回
    CHECK(!vrmlp_should_fallback(false, false, false, true, false, false, true, false, t0 + 5000, t0, 1500));
    CHECK(!vrmlp_should_fallback(true, true, false, true, false, false, true, false, t0 + 5000, t0, 1500));
    CHECK(!vrmlp_should_fallback(true, false, true, true, false, false, true, false, t0 + 5000, t0, 1500));
    CHECK(!vrmlp_should_fallback(true, false, false, true, true, false, true, false, t0 + 5000, t0, 1500));
    CHECK(!vrmlp_should_fallback(true, false, false, true, false, false, false, false, t0 + 5000, t0, 1500));

    // 已 Ready、時鐘走滿才退回；邊界剛好等於 timeout 算到
    CHECK(!vrmlp_should_fallback(true, false, false, true, false, false, true, false, t0 + 1499, t0, 1500));
    CHECK(vrmlp_should_fallback(true, false, false, true, false, false, true, false, t0 + 1500, t0, 1500));
    // 還沒 Ready 不因逾時就重綁（等 server 的 LINK_READY，避免和晚到的回覆打架）
    CHECK(!vrmlp_should_fallback(true, false, false, false, false, false, true, false, t0 + 5000, t0, 1500));
    // 被 server 直接拒絕：不用等 timeout，可以立刻換舊配法
    CHECK(vrmlp_should_fallback(true, false, false, false, false, true, true, false, t0 + 1, t0, 1500));
    // 時鐘倒退／沒起點不亂觸發
    CHECK(!vrmlp_should_fallback(true, false, false, true, false, false, true, false, t0 + 5000, t0 + 6000, 1500));
    CHECK(!vrmlp_should_fallback(true, false, false, true, false, false, true, false, t0 + 5000, 0, 1500));
    // 網卡不見了：不管逾時或被拒絕都不退回（等網卡回來再重新計時）
    CHECK(!vrmlp_should_fallback(true, false, false, true, false, false, true, true, t0 + 5000, t0, 1500));
    CHECK(!vrmlp_should_fallback(true, false, false, false, false, true, true, true, t0 + 1, t0, 1500));
}

// 亂數比對：fallback 一定要等於舊規則的「第一個同網段候選」；選到的 server 一定同網段；
// 只要當下還有同網段且未被用過的候選，就一定要選它；否則就是舊規則的 fallback。
static void testRandomizedAgainstOldRule(void) {
    uint32_t seed = 0x12345678u;
    int round;
    for (round = 0; round < 2000; round++) {
        VRMLP_IFACE ifs[5];
        uint32_t servers[6];
        VRMLP_PAIR out[5];
        uint32_t used[16];
        int usedCount = 0;
        int n_if, n_srv, i, k, paired;

        seed = seed * 1664525u + 1013904223u;
        n_if = (int)(seed % 6u);
        seed = seed * 1664525u + 1013904223u;
        n_srv = 1 + (int)(seed % 6u);
        for (k = 0; k < n_srv; k++) {
            seed = seed * 1664525u + 1013904223u;
            servers[k] = IP(10, 0, (uint32_t)((seed >> 8) % 3u), (uint32_t)(seed & 0xFFu));
        }
        for (i = 0; i < n_if; i++) {
            seed = seed * 1664525u + 1013904223u;
            ifs[i].addr = IP(10, 0, (uint32_t)((seed >> 8) % 3u), (uint32_t)(seed & 0xFFu));
            ifs[i].prefix_len = (seed & 1u) ? 24 : 16;
        }
        paired = vrmlp_plan_pairs(ifs, n_if, servers, n_srv, servers[0], out);
        CHECK(paired >= 0 && paired <= n_if);
        used[usedCount++] = servers[0];
        for (i = 0; i < n_if; i++) {
            uint32_t oldS = old_first_match(&ifs[i], servers, n_srv);
            uint32_t want = 0;
            int foundUnused = 0;
            for (k = 0; k < n_srv; k++) {
                int u;
                int already = 0;
                for (u = 0; u < usedCount; u++) {
                    if (used[u] == servers[k]) already = 1;
                }
                if (servers[k] != 0 && old_first_match(&ifs[i], &servers[k], 1) == servers[k] && !already) {
                    want = servers[k];
                    foundUnused = 1;
                    break;
                }
            }
            if (oldS == 0) {
                CHECK(out[i].iface == -1 && out[i].server == 0 && out[i].fallback == 0);
            }
            else {
                CHECK(out[i].iface == i);
                CHECK(out[i].fallback == oldS);
                CHECK(out[i].server == (foundUnused ? want : oldS));
                CHECK(vrmlp_same_subnet(ifs[i].addr, out[i].server, ifs[i].prefix_len));
                if (out[i].server != 0) {
                    int u, seen = 0;
                    for (u = 0; u < usedCount; u++) if (used[u] == out[i].server) seen = 1;
                    if (!seen && usedCount < (int)(sizeof(used) / sizeof(used[0]))) used[usedCount++] = out[i].server;
                }
            }
        }
    }
}

// 主機不能中途換位址時用原本的配法；能的話才分散
static void testHostWithoutRebind(void) {
    CHECK(vrmlp_server_for_host(false, 2, 1) == 1);
    CHECK(vrmlp_server_for_host(true, 2, 1) == 2);
    CHECK(vrmlp_server_for_host(false, 2, 0) == 2);
}

static void testFallbackSilenceWait(void) {
    // 停送舊位址 PING 後，要等主機的 2 s 靜默門檻（這裡多留 500 ms）才送退回 HELLO；
    // 從沒送過 PING 或已經等夠久就可以馬上去。
    CHECK(vrmlp_fallback_first_ms(5000, 0) == 5000);
    CHECK(vrmlp_fallback_first_ms(1000, 2000) == 2000u + VRMLP_FALLBACK_SILENCE_MS);  // 時鐘倒退也不提前
    CHECK(vrmlp_fallback_first_ms(2000, 1000) == 1000u + VRMLP_FALLBACK_SILENCE_MS);
    CHECK(vrmlp_fallback_first_ms(10000, 1000) == 10000);
    CHECK(VRMLP_FALLBACK_SILENCE_MS >= 2000u);
}

static void testFallbackRetrySchedule(void) {
    // 間隔遞增、有上限：2 s、4 s、8 s，第 4 次失敗就放棄並清掉狀態。
    CHECK(vrmlp_fallback_retry_ms(1) == 2000u);
    CHECK(vrmlp_fallback_retry_ms(2) == 4000u);
    CHECK(vrmlp_fallback_retry_ms(3) == 8000u);
    CHECK(vrmlp_fallback_retry_ms(4) == 8000u);
    CHECK(vrmlp_fallback_retry_ms(20) == 8000u);
    CHECK(vrmlp_fallback_retry_ms(1) < vrmlp_fallback_retry_ms(2));
    CHECK(vrmlp_fallback_retry_ms(2) < vrmlp_fallback_retry_ms(3));

    VRMLP_FALLBACK fb;
    const uint64_t target = IP(192, 168, 1, 10);
    memset(&fb, 0, sizeof(fb));
    CHECK(!vrmlp_fallback_active(&fb));
    vrmlp_fallback_begin(&fb, target, 2000, 1000);
    CHECK(vrmlp_fallback_active(&fb));
    CHECK(fb.target == target);
    CHECK(fb.phase == VRMLP_FB_SILENCE);
    CHECK(fb.tries == 0);
    CHECK(fb.atMs == 1000u + VRMLP_FALLBACK_SILENCE_MS);
    // 時間還沒到不送；到點第一次嘗試
    CHECK(vrmlp_fallback_step(&fb, fb.atMs - 1, false, true) == VRMLP_FB_STEP_NONE);
    CHECK(vrmlp_fallback_step(&fb, fb.atMs, false, true) == VRMLP_FB_STEP_LAUNCH);
    CHECK(fb.phase == VRMLP_FB_ATTEMPT);
    CHECK(fb.tries == 1);
    // pending 中不動作
    CHECK(vrmlp_fallback_step(&fb, fb.atMs + 100, true, false) == VRMLP_FB_STEP_NONE);
    // pending 結束卻沒 ready＝失敗，排 2 s 後重試
    const uint64_t t1 = fb.atMs + 500;
    CHECK(vrmlp_fallback_step(&fb, t1, false, false) == VRMLP_FB_STEP_RETRY);
    CHECK(fb.phase == VRMLP_FB_BACKOFF);
    CHECK(fb.atMs == t1 + 2000u);
    CHECK(vrmlp_fallback_step(&fb, fb.atMs - 1, false, false) == VRMLP_FB_STEP_NONE);
    CHECK(vrmlp_fallback_step(&fb, fb.atMs, false, false) == VRMLP_FB_STEP_LAUNCH);
    CHECK(fb.tries == 2);
    // 第 2 次失敗：4 s
    const uint64_t t2 = fb.atMs + 500;
    CHECK(vrmlp_fallback_step(&fb, t2, false, false) == VRMLP_FB_STEP_RETRY);
    CHECK(fb.atMs == t2 + 4000u);
    CHECK(vrmlp_fallback_step(&fb, fb.atMs, false, false) == VRMLP_FB_STEP_LAUNCH);
    CHECK(fb.tries == 3);
    // 第 3 次失敗：8 s
    const uint64_t t3 = fb.atMs + 500;
    CHECK(vrmlp_fallback_step(&fb, t3, false, false) == VRMLP_FB_STEP_RETRY);
    CHECK(fb.atMs == t3 + 8000u);
    CHECK(vrmlp_fallback_step(&fb, fb.atMs, false, false) == VRMLP_FB_STEP_LAUNCH);
    CHECK(fb.tries == 4);
    // 第 4 次失敗：次數用完，放棄並清乾淨
    CHECK(vrmlp_fallback_step(&fb, fb.atMs + 500, false, false) == VRMLP_FB_STEP_GIVE_UP);
    CHECK(!vrmlp_fallback_active(&fb));
    CHECK(fb.target == 0 && fb.tries == 0 && fb.atMs == 0 && fb.phase == VRMLP_FB_IDLE);

    // 開 socket 失敗走同一條排程；ready 已成立就收掉狀態
    vrmlp_fallback_begin(&fb, target, 0, 0);
    CHECK(vrmlp_fallback_step(&fb, 0, false, false) == VRMLP_FB_STEP_LAUNCH);
    CHECK(vrmlp_fallback_launch_failed(&fb, 1000) == VRMLP_FB_STEP_RETRY);
    CHECK(fb.atMs == 1000u + 2000u);
    vrmlp_fallback_step(&fb, fb.atMs, false, false);
    CHECK(vrmlp_fallback_step(&fb, fb.atMs + 10, false, true) == VRMLP_FB_STEP_NONE);
    CHECK(!vrmlp_fallback_active(&fb));
    // 主連線不進退回流程
    CHECK(!vrmlp_should_fallback(true, true, false, true, false, false, true, false, 999999, 1, 1500));

    // 網卡消失：進行中的退回取消，目標位址還給 fallbackServerBe，等網卡回來再退回
    VRMLP_FALLBACK gone;
    memset(&gone, 0, sizeof(gone));
    vrmlp_fallback_begin(&gone, target, 1000, 0);
    CHECK(vrmlp_fallback_active(&gone));
    CHECK(vrmlp_fallback_resume_on_if_gone(0, &gone) == target);
    CHECK(!vrmlp_fallback_active(&gone));
    CHECK(gone.target == 0 && gone.phase == VRMLP_FB_IDLE);
    // 已經有舊配法位址時不覆蓋；沒在退回中也不動 target
    CHECK(vrmlp_fallback_resume_on_if_gone(IP(10, 0, 0, 1), &gone) == IP(10, 0, 0, 1));
    vrmlp_fallback_begin(&gone, target, 1000, 0);
    CHECK(vrmlp_fallback_resume_on_if_gone(IP(10, 0, 0, 1), &gone) == IP(10, 0, 0, 1));
    CHECK(!vrmlp_fallback_active(&gone));
    // 安全處理 NULL
    CHECK(vrmlp_fallback_resume_on_if_gone(0, NULL) == 0);
}

int main(void) {
    testSameSubnetTwoCardsPrefersUnused();
    testPrimaryPairingStays();
    testDifferentSubnetUsesOnlyMatchingCandidate();
    testOnlyOneClientCard();
    testHostOnlyOneAddress();
    testVpnAddresses();
    testIPv4OnlyPrefixHandling();
    testMoreCardsThanServerAddresses();
    testCandidateOrderAndDuplicates();
    testFallbackClearing();
    testFallbackTimerStart();
    testFallbackDecision();
    testHostWithoutRebind();
    testFallbackSilenceWait();
    testFallbackRetrySchedule();
    testRandomizedAgainstOldRule();
    if (g_fail != 0) {
        printf("%d/%d checks failed\n", g_fail, g_checks);
        return 1;
    }
    printf("%d checks passed\n", g_checks);
    return 0;
}
