// §REVIEW-1224 P5-4 的測試：真的 RtspConnection.c＋RtspParser.c，網路與時鐘換成模型（虛擬時間，不開 socket）。
//
// 模型：連線花一個往返、送請求到讀完回應花一個往返加上主機處理時間；可以指定第幾條連線的第一個 SYN 掉了（1 秒後重送）、
// 前幾次連線被拒絕、主機把某一條先關掉。回應照請求的方法給，和主機一樣每回一個就關連線。
#include "Limelight-internal.h"

#include <stdio.h>

static int tRecv(SOCKET s, char* buffer, int size, int flags);
#define recv tRecv
#include "RtspConnection.c"  // 由 run_tests.sh 的 -I 決定測哪一份
#undef recv

// ── 模型 ──
static uint64_t g_now;
static int g_rtt, g_hostMs;
static unsigned g_dropSyn;     // 第 n 條連線的第一個 SYN 掉了（位元遮罩，bit 0＝第一條）
static unsigned g_hostCloses;  // 第 n 條連線一連上就被主機關掉
static int g_refuse;           // 前 n 條連線被拒絕
static bool g_dead;            // 主機完全沒有回應
#define NS 64
static struct { bool open, blocking, sent, refused; uint64_t upAt, replyAt, eofAt; char reply[2048]; int len, off; } S[NS];
static int g_n, g_openNow, g_requests, g_connects;
static char g_order[256];

static void netReset(int rtt) {
    memset(S, 0, sizeof(S));
    g_now = 1000; g_n = 0; g_openNow = 0; g_requests = 0; g_connects = 0; g_order[0] = 0;
    g_rtt = rtt; g_hostMs = 1; g_dropSyn = 0; g_hostCloses = 0; g_refuse = 0; g_dead = false;
}
static int idx(SOCKET s) { int i = (int)s - 100; if (i < 0 || i >= g_n || !S[i].open) { printf("FAIL: bad socket\n"); exit(1); } return i; }
SOCKET startTcpConnect(struct sockaddr_storage* a, SOCKADDR_LEN l, unsigned short port) {
    int i = g_n++;
    (void)a; (void)l; (void)port;
    if (i >= NS) exit(1);
    g_connects++; g_openNow++;
    S[i].open = true;
    S[i].refused = i < g_refuse;
    S[i].upAt = g_dead ? UINT64_MAX : g_now + (uint64_t)g_rtt + ((g_dropSyn >> i) & 1 ? 1000 : 0);
    S[i].eofAt = (g_hostCloses >> i) & 1 ? S[i].upAt : UINT64_MAX;
    return (SOCKET)(100 + i);
}
int finishTcpConnect(SOCKET s, int revents) { int i = idx(s); (void)revents; S[i].blocking = true; return S[i].refused ? ECONNREFUSED : 0; }
static uint64_t eventAt(int i, short events) {
    uint64_t t = UINT64_MAX;
    if (events & POLLOUT) t = S[i].upAt;
    if (events & POLLIN) { uint64_t r = S[i].sent ? S[i].replyAt : S[i].eofAt; if (r < t) t = r; }
    return t;
}
int pollSockets(struct pollfd* p, int n, int timeoutMs) {
    uint64_t first = UINT64_MAX;
    int i, hits = 0;
    for (i = 0; i < n; i++) { uint64_t t = eventAt(idx(p[i].fd), p[i].events); p[i].revents = 0; if (t < first) first = t; }
    if (first > g_now + (uint64_t)timeoutMs) { g_now += (uint64_t)timeoutMs; return 0; }
    if (first > g_now) g_now = first;
    for (i = 0; i < n; i++) if (eventAt(idx(p[i].fd), p[i].events) <= g_now) { p[i].revents = p[i].events; hits++; }
    return hits;
}
SOCKET connectTcpSocket(struct sockaddr_storage* a, SOCKADDR_LEN l, unsigned short port, int timeoutSec) {
    SOCKET s = startTcpConnect(a, l, port);
    struct pollfd p;
    int err;
    p.fd = s; p.events = POLLOUT;
    if (pollSockets(&p, 1, timeoutSec * 1000) == 0) { closeSocket(s); SetLastSocketError(ETIMEDOUT); return INVALID_SOCKET; }
    err = finishTcpConnect(s, p.revents);
    if (err) { closeSocket(s); SetLastSocketError(err); return INVALID_SOCKET; }
    return s;
}
void closeSocket(SOCKET s) { S[idx(s)].open = false; g_openNow--; }
bool isSocketReadable(SOCKET s) { return eventAt(idx(s), POLLIN) <= g_now; }
int enableNoDelay(SOCKET s) { if (!S[idx(s)].blocking) { printf("FAIL: socket still non-blocking\n"); exit(1); } return 0; }
int sendMtuSafe(SOCKET s, char* buffer, int size) {
    int i = idx(s);
    char method[32] = {0};
    const char* extra = "";
    const char* payload = "";
    (void)size;
    if (S[i].sent || g_now < S[i].upAt) { printf("FAIL: request on a used or unconnected socket\n"); exit(1); }
    sscanf(buffer, "%31s", method);
    g_requests++;
    if (strstr(buffer, "streamid=audio")) strcat(g_order, "a");
    else if (strstr(buffer, "streamid=video")) strcat(g_order, "v");
    else if (strstr(buffer, "streamid=control") && strcmp(method, "SETUP") == 0) strcat(g_order, "c");
    else { char m[2] = {method[0], 0}; strcat(g_order, m); }
    if (strcmp(method, "DESCRIBE") == 0) payload = "a=x-ss-general.featureFlags:3\r\na=fmtp:97 surround-params=21101\r\n";
    if (strcmp(method, "SETUP") == 0) extra = "Session: DEADBEEFCAFE;timeout = 90\r\nTransport: server_port=47998\r\n";
    S[i].len = snprintf(S[i].reply, sizeof(S[i].reply), "RTSP/1.0 200 OK\r\nCSeq: 1\r\n%s\r\n%s", extra, payload);
    S[i].sent = true;
    S[i].replyAt = S[i].eofAt != UINT64_MAX ? g_now : g_now + (uint64_t)g_rtt + (uint64_t)g_hostMs;
    if (S[i].eofAt != UINT64_MAX) S[i].len = 0;
    return size;
}
static int tRecv(SOCKET s, char* buffer, int size, int flags) {
    int i = idx(s), n = S[i].len - S[i].off;
    (void)flags;
    if (g_now < S[i].replyAt) { printf("FAIL: recv before the reply\n"); exit(1); }
    if (n > size) n = size;
    memcpy(buffer, S[i].reply + S[i].off, (size_t)n); S[i].off += n;
    return n;
}

// ── 其餘替身 ──
uint64_t PltGetMillis(void) { return g_now; }
void PltSleepMs(int ms) { g_now += (uint64_t)ms; }
bool PltSafeStrcpy(char* d, size_t n, const char* s) { if (strlen(s) >= n) return false; strcpy(d, s); return true; }
PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(void) { return (PPLT_CRYPTO_CONTEXT)calloc(1, 8); }
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT c) { free(c); }
bool PltEncryptMessage(PPLT_CRYPTO_CONTEXT c, int a, int f, unsigned char* k, int kl, unsigned char* iv, int il, unsigned char* t, int tl,
                       unsigned char* in, int inl, unsigned char* out, int* outl) { (void)c;(void)a;(void)f;(void)k;(void)kl;(void)iv;(void)il;(void)t;(void)tl;(void)in;(void)inl;(void)out;(void)outl; abort(); }
bool PltDecryptMessage(PPLT_CRYPTO_CONTEXT c, int a, int f, unsigned char* k, int kl, unsigned char* iv, int il, unsigned char* t, int tl,
                       unsigned char* in, int inl, unsigned char* out, int* outl) { (void)c;(void)a;(void)f;(void)k;(void)kl;(void)iv;(void)il;(void)t;(void)tl;(void)in;(void)inl;(void)out;(void)outl; abort(); }
char* getSdpPayloadForStreamConfig(int v, int* length) { (void)v; *length = 3; return strdup("v=0"); }
void addrToUrlSafeString(struct sockaddr_storage* a, char* s, size_t n) { (void)a; PltSafeStrcpy(s, n, "host"); }
int resolveHostName(const char* h, int f, int p, struct sockaddr_storage* a, SOCKADDR_LEN* l) { (void)h; (void)f; (void)p; memset(a, 0, sizeof(*a)); *l = sizeof(struct sockaddr_in); return 0; }
void* extendBuffer(void* p, size_t n) { return realloc(p, n); }
int notifyAudioPortNegotiationComplete(void) { return 0; }
int serviceEnetHost(ENetHost* h, ENetEvent* e, enet_uint32 t) { (void)h; (void)e; (void)t; abort(); }
int gracefullyDisconnectEnetPeer(ENetHost* h, ENetPeer* p, enet_uint32 t, enet_uint32 d) { (void)h; (void)p; (void)t; (void)d; abort(); }
struct sockaddr_storage RemoteAddr;
SOCKADDR_LEN AddrLen = sizeof(struct sockaddr_in);
char* RtspAddrString;
uint16_t RtspPortNumber = 48010, AudioPortNumber, VideoPortNumber, ControlPortNumber, OverrideAudioPort, OverrideVideoPort, OverrideControlPort;
int AppVersionQuad[4];
STREAM_CONFIGURATION StreamConfig;
AUDIO_RENDERER_CALLBACKS AudioCallbacks;
OPUS_MULTISTREAM_CONFIGURATION NormalQualityOpusConfig, HighQualityOpusConfig;
int NegotiatedVideoFormat;
volatile bool ConnectionInterrupted;
bool HighQualitySurroundSupported, HighQualitySurroundEnabled, ReferenceFrameInvalidationSupported, AudioEncryptionEnabled;
uint32_t SunshineFeatureFlags, EncryptionFeaturesSupported, EncryptionFeaturesRequested, EncryptionFeaturesEnabled, ControlConnectData;
SS_PING AudioPingPayload, VideoPingPayload;
static char g_log[4096];
static void onLog(const char* f, ...) { va_list ap; size_t n = strlen(g_log); va_start(ap, f); vsnprintf(g_log + n, sizeof(g_log) - n, f, ap); va_end(ap); }
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks = {.logMessage = onLog};

static int g_fail, g_checks;
static bool g_measure;
#define CHECK(c) do { bool ok = (c); g_checks++; if (!ok && !g_measure) { g_fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int shake(bool sunshine, int* ms) {
    SERVER_INFORMATION si;
    uint64_t t0;
    int r;
    memset(&si, 0, sizeof(si));
    si.address = "host"; si.rtspSessionUrl = "rtsp://host:48010";
    AppVersionQuad[0] = 7; AppVersionQuad[1] = 1; AppVersionQuad[2] = 431; AppVersionQuad[3] = sunshine ? -1 : 0;
    AudioPortNumber = VideoPortNumber = ControlPortNumber = 0;
    ConnectionInterrupted = false; g_log[0] = 0;
    StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO; StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;
    t0 = g_now;
    r = performRtspHandshake(&si);
    *ms = (int)(g_now - t0);
    return r;
}

int main(int argc, char** argv) {
    static const int rtts[] = {1, 20, 40, 60, 120};
    int i, ms;
    g_measure = argc > 1 && strcmp(argv[1], "--measure") == 0;

    for (i = 0; i < 5; i++) {
        netReset(rtts[i]);
        CHECK(shake(true, &ms) == 0);
        printf("rtt %3d ms: handshake %4d ms, %d connections, order %s\n", rtts[i], ms, g_connects, g_order);
        // 影像與控制 SETUP 同時送，四段等待取代原本五段
        CHECK(ms == 5 * g_rtt + 4 * g_hostMs);
        CHECK(g_connects == 5 && g_requests == 5 && strcmp(g_order, "DavcA") == 0);
        CHECK(g_openNow == 0);
        CHECK(strstr(g_log, "5 request(s) on connections opened in advance") != NULL);
    }

    // 掉一個 SYN：掉在預先開好的任何一條都不必等 1 秒重送
    for (i = 0; i < 5; i++) {
        netReset(40); g_dropSyn = 1u << i;
        CHECK(shake(true, &ms) == 0);
        printf("rtt  40 ms, SYN of connection %d lost: %4d ms, %d connections\n", i + 1, ms, g_connects);
        CHECK(ms <= 7 * g_rtt + 5 * g_hostMs && g_requests == 5 && strcmp(g_order, "DavcA") == 0 && g_openNow == 0);
    }
    // 每一條的第一個 SYN 都掉了：最多等 1 秒就改走原本的路
    netReset(40); g_dropSyn = 0x1f;
    CHECK(shake(true, &ms) == 0);
    printf("rtt  40 ms, every SYN lost: %d ms\n", ms);
    CHECK(ms <= 1000 + 7 * g_rtt + 5 * g_hostMs && g_requests == 5 && g_openNow == 0);

    // 主機先關掉其中幾條：改用別條，不可以把請求送進已經關掉的
    netReset(40); g_hostCloses = 0x0a;
    CHECK(shake(true, &ms) == 0);
    CHECK(g_requests == 5 && g_openNow == 0 && strcmp(g_order, "DavcA") == 0);

    // 主機還沒開始聽（全部被拒絕）：照舊每 500 ms 重試，直到連上
    netReset(20); g_refuse = 5 + 3;
    CHECK(shake(true, &ms) == 0);
    CHECK(g_requests == 5 && g_openNow == 0 && ms >= 1500);
    // 一直被拒絕、完全沒回應：照舊失敗，不留 socket
    netReset(20); g_refuse = NS;
    CHECK(shake(true, &ms) != 0);
    CHECK(g_openNow == 0 && g_requests == 0);
    netReset(20); g_dead = true;
    CHECK(shake(true, &ms) != 0);
    CHECK(g_openNow == 0 && ms >= 10000 && ms <= 11000);

    // 中繼隧道、GFE：照舊一條一條開
    netReset(40); RtspAddrString = "127.0.0.1";
    CHECK(shake(true, &ms) == 0);
    CHECK(ms == 10 * g_rtt + 5 * g_hostMs && g_connects == 5 && g_openNow == 0);
    RtspAddrString = NULL;
    // UDP 也走中繼：沒有另外給位址，但目標就是本機
    netReset(40);
    ((struct sockaddr_in*)&RemoteAddr)->sin_family = AF_INET;
    ((unsigned char*)&((struct sockaddr_in*)&RemoteAddr)->sin_addr)[0] = 127;
    ((unsigned char*)&((struct sockaddr_in*)&RemoteAddr)->sin_addr)[3] = 1;
    CHECK(shake(true, &ms) == 0);
    CHECK(ms == 10 * g_rtt + 5 * g_hostMs && g_connects == 5 && g_openNow == 0);
    CHECK(strstr(g_log, "0 request(s) on connections opened in advance") != NULL);
    memset(&RemoteAddr, 0, sizeof(RemoteAddr));
    netReset(40);
    CHECK(shake(false, &ms) == 0);
    CHECK(ms == 14 * g_rtt + 7 * g_hostMs && g_connects == 7 && g_openNow == 0 && strcmp(g_order, "ODavcAP") == 0);

    if (g_measure) return 0;
    printf("%s: %d checks, %d failed (RTSP connections opened in advance)\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail != 0;
}
