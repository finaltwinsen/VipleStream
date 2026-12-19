// §Q-LOSS-ACKONLY：用真的 picoquic 在同一個行程裡跑一條模擬時鐘、模擬鏈路的 multipath 連線（不開 socket），
// 比較舊算法（lost − spurious）/ sent 與新算法算出來的 client 送出丟包率。
// 流量仿照影像串流：host 每幀送一串 datagram，client 幾乎只回 ACK、偶爾送一個小 datagram。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QuicAckOnlyWatch.h"

#define ALPN "viple-loss-sim"
#define MAX_FLIGHT 8192

typedef struct { uint64_t at; size_t len; int toServer; struct sockaddr_storage from, to; uint8_t buf[PICOQUIC_MAX_PACKET_SIZE]; } FLIGHT;
static FLIGHT* g_flight;
static int g_flightCount;
static uint64_t g_now = 1000000;
static uint32_t g_rand;
static picoquic_cnx_t* g_serverCnx;

static double rnd(void)
{
    g_rand = g_rand * 1103515245u + 12345u;
    return ((g_rand >> 16) & 0x7fff) / 32768.0;
}

static int cb(picoquic_cnx_t* cnx, uint64_t id, uint8_t* bytes, size_t len, picoquic_call_back_event_t ev, void* ctx, void* sctx)
{
    (void)id; (void)bytes; (void)len; (void)ev; (void)sctx;
    if (ctx == NULL && !picoquic_is_client(cnx))
        g_serverCnx = cnx;
    return 0;
}

typedef struct { const char* name; double lossUp, lossDown; int pps; int upEveryUs; uint64_t rttUs; double oldMax, newMax; int demote; int paths; } SCENARIO;

// §Q-LOSS-DEMOTE 的計時：視窗 ≥40% 連續 4 秒就會降級。回傳從開始丟包起算的秒數，-1＝沒有。
typedef struct { uint64_t badSince; double at; } DEMOTE;
static void demoteFeed(DEMOTE* d, float pct, uint64_t startLoss)
{
    if (pct < 40.0f) d->badSince = 0;
    else if (d->badSince == 0) d->badSince = g_now;
    if (d->at < 0 && d->badSince && g_now - d->badSince >= 4000000)
        d->at = g_now > startLoss ? (double)(g_now - startLoss) / 1e6 : 0.0;
}

static int run(const SCENARIO* sc, const char* cert, const char* key)
{
    struct sockaddr_in ca = {0}, sa = {0};
    uint8_t seed[PICOQUIC_RESET_SECRET_SIZE] = {1};
    ca.sin_family = sa.sin_family = AF_INET;
    ca.sin_addr.s_addr = htonl(0x7f000002); ca.sin_port = htons(1111);
    sa.sin_addr.s_addr = htonl(0x7f000001); sa.sin_port = htons(2222);
    g_now = 1000000; g_flightCount = 0; g_rand = 7; g_serverCnx = NULL;

    picoquic_quic_t* qs = picoquic_create(4, cert, key, NULL, ALPN, cb, NULL, NULL, NULL, seed, g_now, &g_now, NULL, NULL, 0);
    picoquic_quic_t* qc = picoquic_create(4, NULL, NULL, NULL, ALPN, cb, (void*)1, NULL, NULL, seed, g_now, &g_now, NULL, NULL, 0);
    if (!qs || !qc) { printf("create failed\n"); return 1; }
    picoquic_quic_t* qq[2] = { qc, qs };
    for (int i = 0; i < 2; i++) {
        picoquic_set_default_tp_value(qq[i], picoquic_tp_max_datagram_frame_size, 65535);
        picoquic_set_default_multipath_option(qq[i], 1);
        picoquic_set_default_tp_value(qq[i], picoquic_tp_initial_max_path_id, 4);
        picoquic_set_default_congestion_algorithm(qq[i], picoquic_get_congestion_algorithm("bbr"));
    }
    picoquic_set_null_verifier(qc);
    picoquic_cnx_t* cnx = picoquic_create_cnx(qc, picoquic_null_connection_id, picoquic_null_connection_id,
        (struct sockaddr*)&sa, g_now, 0, "sim", ALPN, 1);
    picoquic_set_callback(cnx, cb, (void*)1);
    if (picoquic_start_client_cnx(cnx) != 0) { printf("start failed\n"); return 1; }

    uint64_t unjudged = 0, nextFrame = 0, nextUp = 0, nextStat = 0, startLoss = 0, rx = 0;
    DEMOTE dOld = { 0, -1 }, dNew = { 0, -1 };
    QUIC_LOSS_WINDOW w; memset(&w, 0, sizeof(w));
    float disp = 0, win = 0, newMax = 0, oldMax = 0;
    uint64_t ws = 0, wl = 0, pS = 0, pL = 0, pSp = 0;
    int windows = 0;
    static uint8_t payload[1100];
    uint8_t buf[PICOQUIC_MAX_PACKET_SIZE];

    while (g_now < 1000000 + 22000000ull) {
        int lossy = startLoss && g_now > startLoss;
        for (int i = 0; i < g_flightCount; ) {
            if (g_flight[i].at <= g_now) {
                FLIGHT f = g_flight[i];
                memmove(&g_flight[i], &g_flight[i + 1], sizeof(FLIGHT) * (size_t)(--g_flightCount - i));
                if (!f.toServer) rx++;
                picoquic_incoming_packet(f.toServer ? qs : qc, f.buf, f.len,
                    (struct sockaddr*)&f.from, (struct sockaddr*)&f.to, 0, 0, g_now);
            } else i++;
        }
        if (g_serverCnx && picoquic_get_cnx_state(cnx) == picoquic_state_ready) {
            if (!startLoss) {
                startLoss = g_now + 2000000;
                for (int p = 1; p < sc->paths; p++) {
                    // 備援路徑：client 換一個位址，對 host 同一個位址
                    struct sockaddr_in extra = ca;
                    extra.sin_addr.s_addr = htonl(0x7f000002 + (uint32_t)p);
                    if (picoquic_probe_new_path(cnx, (struct sockaddr*)&sa, (struct sockaddr*)&extra, g_now) != 0 ||
                        picoquic_set_path_status(cnx, (uint64_t)p, picoquic_path_status_backup) != 0) { printf("add path failed\n"); return 1; }
                }
            }
            if (g_now >= nextFrame) {
                for (int k = 0; k < sc->pps / 60; k++) picoquic_queue_datagram_frame(g_serverCnx, sizeof(payload), payload);
                nextFrame = g_now + 16667;
            }
            if (sc->upEveryUs && g_now >= nextUp) {
                picoquic_queue_datagram_frame(cnx, 40, payload);
                nextUp = g_now + (uint64_t)sc->upEveryUs;
            }
        }
        for (int side = 0; side < 2; side++) {
            for (;;) {
                struct sockaddr_storage to, from; int ifi = 0; size_t len = 0; picoquic_connection_id_t cid; picoquic_cnx_t* last = NULL;
                QUIC_ACKONLY_SNAP snap;
                memset(&to, 0, sizeof(to)); memset(&from, 0, sizeof(from));
                if (side == 0) quicAckOnlySnapshot(cnx, &snap);
                int ret = picoquic_prepare_next_packet(qq[side], g_now, buf, sizeof(buf), &len, &to, &from, &ifi, &cid, &last);
                if (side == 0)
                    for (int k = 0; k < snap.count; k++) {
                        uint64_t u = quicAckOnlyUnjudged(cnx, &snap, k);
                        if (snap.path[k].pathId == 0) unjudged += u;
                    }
                if (ret != 0 || len == 0) break;
                // 丟包只加在第一條路徑；最初幾個封包 picoquic 還沒填本機位址
                struct sockaddr_in* clientEnd = (struct sockaddr_in*)(side == 0 ? &from : &to);
                if (clientEnd->sin_family == 0 || clientEnd->sin_addr.s_addr == 0) *clientEnd = ca;
                if (side == 1) memcpy(&from, &sa, sizeof(sa));
                int onPath0 = clientEnd->sin_addr.s_addr == ca.sin_addr.s_addr;
                if (lossy && onPath0 && rnd() < (side == 0 ? sc->lossUp : sc->lossDown)) continue;
                if (g_flightCount < MAX_FLIGHT) {
                    FLIGHT* f = &g_flight[g_flightCount++];
                    f->at = g_now + sc->rttUs / 2; f->len = len; f->toServer = side == 0; f->from = from; f->to = to; memcpy(f->buf, buf, len);
                }
            }
        }
        if (g_now >= nextStat && startLoss) {
            picoquic_path_quality_t pq; memset(&pq, 0, sizeof(pq));
            nextStat = g_now + 100000;
            if (picoquic_get_path_quality(cnx, 0, &pq) == 0) {
                // 舊算法：逐 tick 夾 0，累積到 50 個送出封包
                uint64_t dl = pq.lost - pL, dsp = pq.spurious_losses - pSp;
                ws += pq.sent - pS; wl += dl > dsp ? dl - dsp : 0;
                pS = pq.sent; pL = pq.lost; pSp = pq.spurious_losses;
                int settled = g_now > startLoss + 1000000;
                if (ws >= 50) { float o = quicLossPct((int64_t)wl, (int64_t)ws); demoteFeed(&dOld, o, startLoss); if (settled && o > oldMax) oldMax = o; ws = wl = 0; }
                if (quicLossWindowUpdate(&w, pq.sent, pq.lost, pq.spurious_losses, unjudged, &disp, &win)) {
                    demoteFeed(&dNew, win, startLoss);
                    if (settled) {
                        windows++;
                        if (win > newMax) newMax = win;
                    }
                }
            }
        }
        g_now += 500;   // client 的 IO 迴圈約 1 ms 一圈
    }
    picoquic_path_quality_t pq; memset(&pq, 0, sizeof(pq));
    picoquic_get_path_quality(cnx, 0, &pq);
    // 同一個封包只能扣一次：扣超過代表純 ACK 同時算進 spurious 與 unjudged，會蓋掉真的遺失
    int64_t net = (int64_t)(pq.lost - pq.spurious_losses - unjudged);
    int ok = net >= 0 && oldMax >= sc->oldMax && windows > 0 && newMax <= sc->newMax && (sc->demote ? (dOld.at < 0 || dNew.at >= 0) : dNew.at < 0);
    printf("%-34s sent=%llu lost=%llu timer=%llu spurious=%llu ackOnlyUnjudged=%llu net=%lld | old max=%.1f%% demote=%.1fs | new max=%.1f%% demote=%.1fs (%d windows) %s\n",
        sc->name, (unsigned long long)pq.sent, (unsigned long long)pq.lost, (unsigned long long)pq.timer_losses,
        (unsigned long long)pq.spurious_losses, (unsigned long long)unjudged, (long long)net, oldMax, dOld.at, newMax, dNew.at, windows, ok ? "ok" : "FAIL");
    picoquic_free(qc); picoquic_free(qs);
    return ok ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 3) { printf("usage: sim <cert.pem> <key.pem>\n"); return 2; }
#ifdef _WINDOWS
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    picoquic_register_all_congestion_control_algorithms();
    g_flight = malloc(sizeof(FLIGHT) * MAX_FLIGHT);
    // oldMax＝舊算法至少要重現到多少；newMax＝新算法任何視窗的上限；demote＝1：舊算法會降級的，新算法也要會；0：新算法不可以降級
    static const SCENARIO s[] = {
        { "clean LAN, desktop 300 pps",      0.0,  0.0,  300,  0,      300, 40, 3, 0 },
        { "clean LAN, desktop, uplink 10/s", 0.0,  0.0,  300,  100000, 300, 30, 3, 0 },
        { "clean LAN, 3000 pps",             0.0,  0.0,  3000, 100000, 300, 10, 3, 0 },
        { "clean 30 ms, 900 pps",            0.0,  0.0,  900,  100000, 30000, 0, 3, 0 },
        { "uplink loses 5%, 900 pps",        0.05, 0.0,  900,  100000, 300, 0, 30, 0 },
        { "uplink loses 80%, 900 pps",       0.8,  0.0,  900,  100000, 300, 0, 100, 1 },
        { "both ways lose 80%, 900 pps",     0.8,  0.8,  900,  100000, 300, 0, 100, 1 },
        { "downlink loses 80%, 900 pps",     0.0,  0.8,  900,  100000, 300, 0, 100, 0 },
        { "path dead",                       1.0,  1.0,  900,  100000, 300, 0, 100, 1 },
        // 只有上行全斷時影像還在收、picoquic 的計時器一直被新封包往後推，兩種算法都看不到；由 host 端處理
        { "uplink dead, downlink alive",     1.0,  0.0,  900,  100000, 300, 0, 100, 0 },
        // 兩條路徑：探測逾時會把純 ACK 一起移進偵測假遺失的清單，之後算進 spurious
        { "2 paths, clean LAN, desktop",     0.0,  0.0,  300,  100000, 300, 20, 8, 0, 2 },
        { "2 paths, clean LAN, 3000 pps",    0.0,  0.0,  3000, 100000, 300, 20, 8, 0, 2 },
        { "2 paths, uplink loses 80%",       0.8,  0.0,  900,  100000, 300, 0, 100, 1, 2 },
        { "2 paths, path 0 dead, uplink 100/s", 1.0, 1.0, 900, 10000,  300, 0, 100, 1, 2 },
    };
    int bad = 0;
    for (int i = 0; i < (int)(sizeof(s) / sizeof(s[0])); i++) bad += run(&s[i], argv[1], argv[2]);
    printf(bad ? "FAILED %d\n" : "ALL OK\n", bad);
    return bad != 0;
}
