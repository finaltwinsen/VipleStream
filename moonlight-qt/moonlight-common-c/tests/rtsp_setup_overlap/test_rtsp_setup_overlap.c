// 影像與控制 SETUP 同時送出的測試：真的 RtspConnection.c＋RtspParser.c，
// 假 RTSP 伺服器與虛擬時鐘在記憶體裡跑（不開真 socket）。
//
// 假伺服器模擬單執行緒主機：兩則 SETUP 可以依設定由 control 先處理（回應較早、
// 加密序號較小），也可以正常由 video 先回；另可讓第二個回應被拒、連線中斷、
// 完全不回（逾時），以及預開連線不足兩條時退回原本逐則流程。
#include "Limelight-internal.h"

#include <stdio.h>

static int tRecv(SOCKET s, char* buffer, int size, int flags);
#define recv tRecv
#include "RtspConnection.c"  // 由 run_tests.sh 的 -I 決定測哪一份
#undef recv

// ── 假伺服器模型 ──
static uint64_t g_now;
static int g_rtt, g_hostMs;
static unsigned g_dropSyn;     // 第 n 條連線的第一個 SYN 掉了（位元遮罩，bit 0＝第一條）
static unsigned g_hostCloses;  // 第 n 條連線一連上就被主機關掉
static int g_refuse;           // 前 n 條連線被拒絕
static bool g_dead;            // 主機完全沒有回應
static bool g_encrypted;       // RTSP 走加密（rtspenc://）
static bool g_reverseOrder;    // 主機先處理 control 再處理 video
static int g_videoStatus;      // 非 200 時用這個狀態碼回 video SETUP
static int g_controlStatus;    // 非 200 時用這個狀態碼回 control SETUP
static unsigned g_noReplyKind; // bit 0＝video、bit 1＝control 完全不回
static unsigned g_eofKind;     // bit 0＝video、bit 1＝control 直接關掉（EOF）
static unsigned g_resetKind;   // bit 0＝video、bit 1＝control recv 回 ECONNRESET
static unsigned g_sendFailKind; // bit 0＝video、bit 1＝control send 失敗
static int g_failSealAt;       // 第 n 個 seal 失敗（0＝不失敗）
static bool g_advSetupWithoutSession; // DESCRIBE 宣告 x-ss-general.setupWithoutSession:1
static unsigned g_requireSessionKind; // bit 0＝video、bit 1＝control：沒帶 Session 就回 454
static bool g_interruptSilent;        // 模擬使用者按返回：等待完全不回的回應時設 ConnectionInterrupted
static uint64_t g_silentWaitMs;
static bool g_interruptConnect;       // 模擬使用者按返回：TCP 連線一直沒完成時設 ConnectionInterrupted
static uint64_t g_connectWaitMs;
#define NS 64
#define ENC_HEADER_SIZE 24
static struct {
    bool open, blocking, sent, refused;
    uint64_t upAt, replyAt, eofAt;
    int failMode;              // 0 正常、1 EOF、2 reset
    char reply[4096];
    int len, off;
    char kind;
    uint32_t cseq;
    uint64_t reqSeq;
    uint64_t respSeq;
    uint64_t sentAt;
} S[NS];
static int g_n, g_openNow, g_requests, g_connects;
static char g_order[256];
static int g_recvCalls;
static bool g_overlap;
static int g_videoSendRecvCalls;
static SOCKET g_videoSock, g_controlSock, g_audioSock;
static int g_audioSendRecvCalls;
static bool g_tripleOverlap;
static uint64_t g_videoReqSeq, g_controlReqSeq, g_audioReqSeq;
static uint64_t g_videoRespSeq, g_controlRespSeq, g_audioRespSeq;
static uint64_t g_videoReplyAt, g_controlReplyAt;
static int g_videoReads, g_controlReads;
static uint32_t g_hostSeq;
static uint32_t g_pairControlSeq;

static void netReset(int rtt) {
    memset(S, 0, sizeof(S));
    g_now = 1000; g_n = 0; g_openNow = 0; g_requests = 0; g_connects = 0; g_order[0] = 0;
    g_rtt = rtt; g_hostMs = 1; g_dropSyn = 0; g_hostCloses = 0; g_refuse = 0; g_dead = false;
    g_encrypted = false; g_reverseOrder = false; g_videoStatus = 200; g_controlStatus = 200;
    g_noReplyKind = 0; g_eofKind = 0; g_resetKind = 0; g_sendFailKind = 0; g_failSealAt = 0;
    g_advSetupWithoutSession = false; g_requireSessionKind = 0;
    g_interruptSilent = false; g_silentWaitMs = 0;
    g_interruptConnect = false; g_connectWaitMs = 0;
    g_recvCalls = 0; g_overlap = false; g_tripleOverlap = false; g_videoSendRecvCalls = -1;
    g_audioSendRecvCalls = -1;
    g_videoSock = g_controlSock = g_audioSock = INVALID_SOCKET;
    g_videoReqSeq = g_controlReqSeq = g_audioReqSeq = 0;
    g_videoRespSeq = g_controlRespSeq = g_audioRespSeq = 0;
    g_videoReplyAt = g_controlReplyAt = UINT64_MAX;
    g_videoReads = g_controlReads = 0;
    g_hostSeq = 0; g_pairControlSeq = 0;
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
extern volatile bool ConnectionInterrupted;
int pollSockets(struct pollfd* p, int n, int timeoutMs) {
    uint64_t first = UINT64_MAX;
    int i, hits = 0;
    if (g_interruptSilent) {
        for (i = 0; i < n; i++) {
            int j = idx(p[i].fd);
            if (S[j].sent && eventAt(j, p[i].events) == UINT64_MAX) {
                g_silentWaitMs += (uint64_t)timeoutMs;
                g_now += (uint64_t)timeoutMs;
                if (g_silentWaitMs >= 500) ConnectionInterrupted = true;
                return 0;
            }
        }
    }
    if (g_interruptConnect) {
        for (i = 0; i < n; i++) {
            int j = idx(p[i].fd);
            if (!S[j].sent && S[j].upAt == UINT64_MAX) {
                int step = timeoutMs > RTSP_POLL_SLICE_MS ? RTSP_POLL_SLICE_MS : timeoutMs;
                if (step <= 0) step = 1;
                g_connectWaitMs += (uint64_t)step;
                g_now += (uint64_t)step;
                if (g_connectWaitMs >= 300) ConnectionInterrupted = true;
                return 0;
            }
        }
    }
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

static uint32_t be32Get(const unsigned char* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void be32Put(unsigned char* p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v;
}
static void makeIv(unsigned char iv[12], uint32_t seq, char hi, char lo) {
    memset(iv, 0, 12);
    iv[0] = (unsigned char)(seq & 0xff); iv[1] = (unsigned char)((seq >> 8) & 0xff);
    iv[2] = (unsigned char)((seq >> 16) & 0xff); iv[3] = (unsigned char)((seq >> 24) & 0xff);
    iv[10] = (unsigned char)hi; iv[11] = (unsigned char)lo;
}
// 假加密：IV 與明文逐位元 XOR，IV 錯了就解不回可解析的 RTSP。
bool PltEncryptMessage(PPLT_CRYPTO_CONTEXT c, int a, int f, unsigned char* k, int kl, unsigned char* iv, int il, unsigned char* t, int tl,
                       unsigned char* in, int inl, unsigned char* out, int* outl) {
    int i;
    (void)c; (void)a; (void)f; (void)k; (void)kl; (void)iv; (void)il;
    if (g_failSealAt > 0) {
        g_failSealAt--;
        if (g_failSealAt == 0) return false;
    }
    if (t != NULL && tl > 0) memset(t, 0, (size_t)tl);
    for (i = 0; i < inl; i++) out[i] = (unsigned char)(in[i] ^ iv[i % 12]);
    *outl = inl;
    return true;
}
bool PltDecryptMessage(PPLT_CRYPTO_CONTEXT c, int a, int f, unsigned char* k, int kl, unsigned char* iv, int il, unsigned char* t, int tl,
                       unsigned char* in, int inl, unsigned char* out, int* outl) {
    int i;
    (void)c; (void)a; (void)f; (void)k; (void)kl; (void)iv; (void)il; (void)t; (void)tl;
    for (i = 0; i < inl; i++) out[i] = (unsigned char)(in[i] ^ iv[i % 12]);
    *outl = inl;
    return true;
}

int sendMtuSafe(SOCKET s, char* buffer, int size) {
    int i = idx(s);
    int j;
    char method[32] = {0};
    char target[256] = {0};
    char plain[2048];
    const char* req;
    char kind;
    char* cseqp;
    unsigned long cseq;
    uint64_t reqSeq = 0;
    uint32_t respSeq;
    uint64_t base, replyAt;
    unsigned bit = 0;
    int status = 200;
    const char* extra = "";
    const char* payload = "";
    char plainReply[4096];
    int plainLen;
    bool hasSession;

    if (S[i].sent || g_now < S[i].upAt) { printf("FAIL: request on a used or unconnected socket\n"); exit(1); }

    if (g_encrypted) {
        unsigned char iv[12];
        unsigned char* raw = (unsigned char*)buffer;
        uint32_t typeAndLen;
        if (size <= ENC_HEADER_SIZE) { printf("FAIL: encrypted request too short\n"); exit(1); }
        typeAndLen = be32Get(raw);
        if (!(typeAndLen & 0x80000000u)) { printf("FAIL: request not encrypted\n"); exit(1); }
        reqSeq = be32Get(raw + 4);
        makeIv(iv, (uint32_t)reqSeq, 'C', 'R');
        j = size - ENC_HEADER_SIZE;
        if (j >= (int)sizeof(plain)) { printf("FAIL: request too large\n"); exit(1); }
        for (int k = 0; k < j; k++) plain[k] = (char)(raw[ENC_HEADER_SIZE + k] ^ iv[k % 12]);
        plain[j] = 0;
        req = plain;
    } else {
        req = buffer;
        if (size >= (int)sizeof(plain)) { printf("FAIL: request too large\n"); exit(1); }
        memcpy(plain, buffer, (size_t)size);
        plain[size] = 0;
        req = plain;
    }

    if (sscanf(req, "%31s %255s", method, target) != 2) { printf("FAIL: malformed request\n"); exit(1); }
    cseqp = strstr(req, "CSeq: ");
    if (cseqp == NULL) { printf("FAIL: request without CSeq\n"); exit(1); }
    cseq = strtoul(cseqp + 6, NULL, 10);
    hasSession = strstr(req, "Session:") != NULL;

    if (strcmp(method, "OPTIONS") == 0) kind = 'O';
    else if (strcmp(method, "DESCRIBE") == 0) kind = 'D';
    else if (strcmp(method, "ANNOUNCE") == 0) kind = 'A';
    else if (strcmp(method, "PLAY") == 0) kind = 'P';
    else if (strcmp(method, "SETUP") == 0 && strstr(target, "streamid=audio")) kind = 'a';
    else if (strcmp(method, "SETUP") == 0 && strstr(target, "streamid=video")) kind = 'v';
    else if (strcmp(method, "SETUP") == 0 && strstr(target, "streamid=control")) kind = 'c';
    else { printf("FAIL: unexpected request %s %s\n", method, target); exit(1); }
    { size_t gl = strlen(g_order); g_order[gl] = kind; g_order[gl + 1] = 0; }

    S[i].kind = kind;
    S[i].cseq = (uint32_t)cseq;
    S[i].reqSeq = reqSeq;
    S[i].sentAt = g_now;
    g_requests++;

    if (kind == 'a') {
        g_audioSock = s;
        g_audioSendRecvCalls = g_recvCalls;
        g_audioReqSeq = reqSeq;
    } else if (kind == 'v') {
        g_videoSock = s;
        g_videoSendRecvCalls = g_recvCalls;
        g_videoReqSeq = reqSeq;
        if (g_audioSock != INVALID_SOCKET && g_recvCalls == g_audioSendRecvCalls) {
            g_tripleOverlap = true;
        }
    } else if (kind == 'c') {
        g_controlSock = s;
        g_controlReqSeq = reqSeq;
        if (g_videoSock != INVALID_SOCKET && g_videoSendRecvCalls >= 0 && g_recvCalls == g_videoSendRecvCalls) {
            g_overlap = true;
        }
    }

    if (kind == 'v') bit = 1;
    else if (kind == 'c') bit = 2;
    if (bit && (g_sendFailKind & bit)) {
        SetLastSocketError(ECONNRESET);
        return SOCKET_ERROR;
    }
    if (kind == 'v' && g_videoStatus != 200) status = g_videoStatus;
    if (kind == 'c' && g_controlStatus != 200) status = g_controlStatus;
    if (kind == 'v' && (g_requireSessionKind & 1) && !hasSession) status = 454;
    if (kind == 'c' && (g_requireSessionKind & 2) && !hasSession) status = 454;

    if (g_reverseOrder && kind == 'v') {
        uint32_t controlSeq = g_hostSeq + 1;
        respSeq = g_hostSeq + 2;
        g_hostSeq += 2;
        g_pairControlSeq = controlSeq;
    } else if (g_reverseOrder && kind == 'c') {
        respSeq = g_pairControlSeq;
        g_pairControlSeq = 0;
    } else {
        respSeq = ++g_hostSeq;
    }
    S[i].respSeq = respSeq;

    if (kind == 'a') extra = "Session: DEADBEEFCAFE;timeout = 90\r\nTransport: server_port=48000\r\n";
    else if (kind == 'v') extra = "Session: DEADBEEFCAFE;timeout = 90\r\nTransport: server_port=47998\r\n";
    else if (kind == 'c') extra = "Session: DEADBEEFCAFE;timeout = 90\r\nTransport: server_port=47999\r\nX-SS-Connect-Data: 305419896\r\n";
    else if (kind == 'D') {
        payload = g_advSetupWithoutSession
            ? "a=x-ss-general.featureFlags:3\r\na=x-ss-general.setupWithoutSession:1\r\na=fmtp:97 surround-params=21101\r\n"
            : "a=x-ss-general.featureFlags:3\r\na=fmtp:97 surround-params=21101\r\n";
    }

    plainLen = snprintf(plainReply, sizeof(plainReply), "RTSP/1.0 %d %s\r\nCSeq: %lu\r\n%s\r\n%s",
                        status, status == 200 ? "OK" : "ERROR", cseq, extra, payload);
    if (plainLen <= 0 || plainLen >= (int)sizeof(plainReply)) { printf("FAIL: reply formatting\n"); exit(1); }

    base = g_now + (uint64_t)g_rtt + (uint64_t)g_hostMs;
    replyAt = base;
    if (g_reverseOrder && (kind == 'v' || kind == 'c')) {
        if (kind == 'v') replyAt = base + (uint64_t)g_hostMs;
        else replyAt = base;
    }
    S[i].failMode = 0;
    if (bit && (g_noReplyKind & bit)) {
        replyAt = UINT64_MAX;
    } else if (bit && (g_eofKind & bit)) {
        S[i].failMode = 1;
        S[i].len = 0;
    } else if (bit && (g_resetKind & bit)) {
        S[i].failMode = 2;
        S[i].len = 0;
    } else if (g_encrypted) {
        unsigned char iv[12];
        unsigned char* dst = (unsigned char*)S[i].reply;
        be32Put(dst, 0x80000000u | (uint32_t)plainLen);
        be32Put(dst + 4, respSeq);
        memset(dst + 8, 0, 16);
        makeIv(iv, respSeq, 'H', 'R');
        for (j = 0; j < plainLen; j++) dst[ENC_HEADER_SIZE + j] = (unsigned char)((unsigned char)plainReply[j] ^ iv[j % 12]);
        S[i].len = ENC_HEADER_SIZE + plainLen;
    } else {
        memcpy(S[i].reply, plainReply, (size_t)plainLen);
        S[i].len = plainLen;
    }

    S[i].replyAt = replyAt;
    S[i].sent = true;
    if (kind == 'v') { g_videoRespSeq = respSeq; g_videoReplyAt = replyAt; }
    if (kind == 'c') { g_controlRespSeq = respSeq; g_controlReplyAt = replyAt; }
    if (kind == 'a') { g_audioRespSeq = respSeq; }
    return size;
}

static int tRecv(SOCKET s, char* buffer, int size, int flags) {
    int i = idx(s), n;
    (void)flags;
    g_recvCalls++;
    if (S[i].kind == 'v') g_videoReads++;
    if (S[i].kind == 'c') g_controlReads++;
    if (g_now < S[i].replyAt) { printf("FAIL: recv before the reply\n"); exit(1); }
    if (S[i].failMode == 1) {
        S[i].failMode = 0;
        return 0;
    }
    if (S[i].failMode == 2) {
        S[i].failMode = 0;
        SetLastSocketError(ECONNRESET);
        return -1;
    }
    n = S[i].len - S[i].off;
    if (n > size) n = size;
    memcpy(buffer, S[i].reply + S[i].off, (size_t)n); S[i].off += n;
    return n;
}

// ── 其餘替身 ──
uint64_t PltGetMillis(void) { return g_now; }
void PltSleepMs(int ms) { g_now += (uint64_t)ms; }
bool PltSafeStrcpy(char* d, size_t n, const char* s) { if (strlen(s) >= n) return false; strcpy(d, s); return true; }
PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(void) { return (PPLT_CRYPTO_CONTEXT)calloc(1, sizeof(struct _PLT_CRYPTO_CONTEXT)); }
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT c) { free(c); }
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
static char g_log[8192];
static void onLog(const char* f, ...) { va_list ap; size_t n = strlen(g_log); va_start(ap, f); vsnprintf(g_log + n, sizeof(g_log) - n, f, ap); va_end(ap); }
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks = {.logMessage = onLog};

static int g_fail, g_checks;
#define CHECK(c) do { bool ok = (c); g_checks++; if (!ok) { g_fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int shakeUrl(const char* url, bool sunshine, int* ms) {
    SERVER_INFORMATION si;
    uint64_t t0;
    int r;
    memset(&si, 0, sizeof(si));
    si.address = "host"; si.rtspSessionUrl = url;
    AppVersionQuad[0] = 7; AppVersionQuad[1] = 1; AppVersionQuad[2] = 431; AppVersionQuad[3] = sunshine ? -1 : 0;
    AudioPortNumber = VideoPortNumber = ControlPortNumber = 0;
    ControlConnectData = 0;
    ConnectionInterrupted = false; g_log[0] = 0;
    StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO; StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;
    t0 = g_now;
    r = performRtspHandshake(&si);
    *ms = (int)(g_now - t0);
    return r;
}
static int shake(bool sunshine, int* ms) { return shakeUrl("rtsp://host:48010", sunshine, ms); }

// ── 固定種子的解析器亂數測試：從合法 RTSP／SDP 樣本做位元組變異 ─────────────
static uint32_t g_fuzz_state = 0x52545350u;
static uint32_t fuzz_rand(void) {
    g_fuzz_state = g_fuzz_state * 1664525u + 1013904223u;
    return g_fuzz_state;
}
static size_t fuzz_mutate(char* dst, size_t cap, const char* seed, int edits) {
    size_t n = strlen(seed);
    if (n >= cap) n = cap - 1;
    memcpy(dst, seed, n);
    dst[n] = 0;
    for (int i = 0; i < edits; i++) {
        const uint32_t pick = fuzz_rand();
        if ((pick & 3u) == 0u && n > 0) {
            const size_t at = fuzz_rand() % n;
            memmove(dst + at, dst + at + 1, n - at);
            n--;
        } else if ((pick & 3u) == 1u && n + 1 < cap) {
            const size_t at = fuzz_rand() % (n + 1);
            memmove(dst + at + 1, dst + at, n - at + 1);
            dst[at] = (char)(fuzz_rand() % 256u);
            n++;
        } else if ((pick & 3u) == 2u && n > 0) {
            dst[fuzz_rand() % n] = (char)(fuzz_rand() % 256u);
        } else if (n + 1 < cap) {
            dst[n++] = (char)(fuzz_rand() % 256u);
            dst[n] = 0;
        }
    }
    return n;
}
static void fuzz_rtsp_parsers(void) {
    static const char* const kSdpSeed = "v=0\r\na=x-ss-general.featureFlags:3\r\na=x-ss-general.setupWithoutSession:1\r\n"
        "a=x-viple-multilink-rebind:1\r\na=fmtp:97 surround-params=21101\r\n";
    static const char* const kAudioSeed = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nSession: DEADBEEFCAFE;timeout = 90\r\n"
        "Transport: unicast;server_port=48000-48001;source=192.168.1.1\r\n"
        "X-SS-Ping-Payload: 0123456789abcdef0123456789abcdef\r\n\r\n";
    static const char* const kDescribeSeed = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-type: application/sdp\r\n\r\n"
        "v=0\r\na=x-ss-general.featureFlags:3\r\na=x-ss-general.setupWithoutSession:1\r\n"
        "a=x-viple-multilink-rebind:1\r\na=fmtp:97 surround-params=21101\r\n";
    static const char* const kUrlSeed = "rtsp://192.168.1.10:48010/session";
    unsigned int uval = 0;
    int ival = 0;
    char sdp[512], msgtext[1024], url[256];

    // SDP 屬性解析：合法樣本與變異都不可以越界；值只接受完整數字
    StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
    for (int iter = 0; iter < 2500; iter++) {
        const size_t n = fuzz_mutate(sdp, sizeof(sdp), (iter & 1) ? kSdpSeed : "a=x-viple-multilink-rebind:1\r\n", (int)(fuzz_rand() % 7));
        (void)n;
        (void)parseSdpAttributeToUInt(sdp, "x-viple-multilink-rebind", &uval);
        (void)parseSdpAttributeToUInt(sdp, "x-ss-general.setupWithoutSession", &uval);
        (void)parseSdpAttributeToInt(sdp, "x-ss-general.featureFlags", &ival);
        (void)hostAdvertisesMultilinkRebind(sdp);
        (void)hostAdvertisesSetupsWithoutSession(sdp);
        (void)parseOpusConfigurations(&(RTSP_MESSAGE) { .payload = sdp });
    }
    // 合法值仍要照原規則接受／拒絕
    CHECK(parseSdpAttributeToUInt("a=x-viple-multilink-rebind:1\r\n", "x-viple-multilink-rebind", &uval) && uval == 1);
    CHECK(parseSdpAttributeToInt("a=x-ss-general.featureFlags:3\r\n", "x-ss-general.featureFlags", &ival) && ival == 3);
    CHECK(!parseSdpAttributeToUInt("a=x-viple-multilink-rebind:-1\r\n", "x-viple-multilink-rebind", &uval));
    CHECK(!parseSdpAttributeToInt("a=x-ss-general.featureFlags:2147483648\r\n", "x-ss-general.featureFlags", &ival));

    // RTSP 回應解析＋音訊 SETUP 選項解析：任意變異都不能洩漏 session 字串或崩潰
    for (int iter = 0; iter < 2500; iter++) {
        const int mode = (int)(fuzz_rand() % 3u);
        const char* seed = mode == 0 ? kAudioSeed : kDescribeSeed;
        const size_t n = fuzz_mutate(msgtext, sizeof(msgtext), seed, 1 + (int)(fuzz_rand() % 8u));
        RTSP_MESSAGE m;
        memset(&m, 0, sizeof(m));
        const int rc = parseRtspMessage(&m, msgtext, (int)n);
        if (rc == RTSP_ERROR_SUCCESS) {
            if (m.type == TYPE_RESPONSE) {
                AudioPortNumber = 0;
                ControlPortNumber = 0;
                sessionIdString = NULL;
                hasSessionId = false;
                (void)parseServerPortFromTransport(&m, &AudioPortNumber);
                (void)processAudioSetupResponse(&m);
                if (sessionIdString != NULL) {
                    free(sessionIdString);
                    sessionIdString = NULL;
                }
                if (m.payload != NULL) {
                    StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
                    (void)parseOpusConfigurations(&m);
                    (void)hostAdvertisesSetupsWithoutSession(m.payload);
                    (void)hostAdvertisesMultilinkRebind(m.payload);
                }
            }
            freeMessage(&m);
        }
    }

    // URL 解析：目的地前後有哨兵，函式回 true 時結果一定在緩衝內並以 NUL 結尾
    for (int iter = 0; iter < 2000; iter++) {
        const size_t n = fuzz_mutate(url, sizeof(url), kUrlSeed, (int)(fuzz_rand() % 6u));
        (void)n;
        unsigned char guard[96];
        memset(guard, 0x5a, sizeof(guard));
        char* dst = (char*)guard + 16;
        const bool ok = parseUrlAddrFromRtspUrlString(url, dst, 64);
        bool intact = true;
        for (int i = 0; i < 16; i++) {
            if (guard[i] != 0x5a || guard[16 + 64 + i] != 0x5a) intact = false;
        }
        bool terminated = false;
        for (int i = 0; i < 64; i++) {
            if (dst[i] == 0) { terminated = true; break; }
        }
        CHECK(intact);
        if (ok) CHECK(terminated);
    }
}

int main(void) {
    int ms, r;

    // 正常：video 與 control 在同一時間送出、各自等到回應，總時間少一個往返
    netReset(40);
    CHECK(shake(true, &ms) == 0);
    CHECK(ms == 5 * g_rtt + 4 * g_hostMs);
    CHECK(g_connects == 5 && g_requests == 5 && strcmp(g_order, "DavcA") == 0);
    CHECK(g_overlap && !g_tripleOverlap && g_videoSock != g_controlSock && g_videoReads > 0 && g_controlReads > 0);
    CHECK(g_openNow == 0 && VideoPortNumber == 47998 && ControlPortNumber == 47999 && ControlConnectData == 305419896u);
    CHECK(strstr(g_log, "5 request(s) on connections opened in advance") != NULL);

    // 正常加密：兩則請求序號連續，回應依主機處理順序編號，IV 各自組對才解得開
    netReset(40); g_encrypted = true;
    r = shakeUrl("rtspenc://host:48010", true, &ms);
    CHECK(r == 0 && g_overlap && g_requests == 5 && g_openNow == 0);
    CHECK(g_videoReqSeq != g_controlReqSeq && g_controlReqSeq == g_videoReqSeq + 1);
    CHECK(g_controlRespSeq == g_videoRespSeq + 1);
    CHECK(VideoPortNumber == 47998 && ControlPortNumber == 47999);

    // 回應順序顛倒：主機先處理 control（較早回、加密序號較小），client 仍先讀 video 再讀 control
    netReset(40); g_encrypted = true; g_reverseOrder = true;
    r = shakeUrl("rtspenc://host:48010", true, &ms);
    CHECK(r == 0 && g_overlap && g_requests == 5 && g_openNow == 0);
    CHECK(g_controlRespSeq + 1 == g_videoRespSeq);
    CHECK(g_controlReplyAt < g_videoReplyAt);
    CHECK(g_videoReads > 0 && g_controlReads > 0);
    CHECK(VideoPortNumber == 47998 && ControlPortNumber == 47999);

    // 明文版回應順序顛倒也要成功
    netReset(40); g_reverseOrder = true;
    CHECK(shake(true, &ms) == 0 && g_overlap && g_openNow == 0);
    CHECK(g_videoReplyAt > g_controlReplyAt);

    // 第二個（control）被拒：回報 400、控制埠沒被套用、不洩漏 socket
    netReset(40); g_controlStatus = 400;
    r = shake(true, &ms);
    CHECK(r == 400);
    CHECK(g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(VideoPortNumber == 47998 && ControlPortNumber == 0);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed: 400") != NULL);
    CHECK(g_controlReads > 0);
    CHECK(strstr(g_log, "RTSP ANNOUNCE") == NULL);

    // 第一個（video）被拒但 control 已送出：只回報 video、不讀 control 回應、清掉 control socket
    netReset(40); g_videoStatus = 403;
    r = shake(true, &ms);
    CHECK(r == 403);
    CHECK(g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(g_controlReads == 0);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video request failed: 403") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control") == NULL);

    // 連線中斷：video 那條收到 EOF、control 不讀，錯誤碼與逐則流程相同（-1）
    netReset(40); g_eofKind = 1;
    r = shake(true, &ms);
    CHECK(r == -1);
    CHECK(g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(g_controlReads == 0);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video request failed: -1") != NULL);

    // 連線中斷：video 成功後 control 那條收到 EOF
    netReset(40); g_eofKind = 2;
    r = shake(true, &ms);
    CHECK(r == -1);
    CHECK(g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(VideoPortNumber == 47998);
    CHECK(g_controlReads > 0);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed: -1") != NULL);

    // 連線中斷：control recv 直接回 ECONNRESET，錯誤碼要帶出來，log 要和原本一樣
    netReset(40); g_resetKind = 2;
    r = shake(true, &ms);
    CHECK(r == ECONNRESET);
    CHECK(g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(strstr(g_log, "Failed to read RTSP response") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed:") != NULL);

    // 逾時：video 一直不回應，ETIMEDOUT 回傳且 control 不讀
    netReset(40); g_noReplyKind = 1;
    r = shake(true, &ms);
    CHECK(r == ETIMEDOUT);
    CHECK(ms >= 15000 && g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(g_controlReads == 0);
    CHECK(strstr(g_log, "RTSP request timed out") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video request failed:") != NULL);

    // 逾時：video 成功後 control 一直不回應
    netReset(40); g_noReplyKind = 2;
    r = shake(true, &ms);
    CHECK(r == ETIMEDOUT);
    CHECK(ms >= 15000 && ms < 20000 && g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(VideoPortNumber == 47998 && ControlPortNumber == 0);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed:") != NULL);

    // 送出失敗：video 送不出去，control 不嘗試送；log 與錯誤碼照原本
    netReset(40); g_sendFailKind = 1;
    r = shake(true, &ms);
    CHECK(r == ECONNRESET);
    CHECK(!g_overlap && g_requests == 3 && g_openNow == 0);
    CHECK(strstr(g_log, "Failed to send RTSP message:") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video request failed:") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control") == NULL);

    // 送出失敗：video 送出後 control 送失敗，仍先收完 video 再回報 control，且不讀 control
    netReset(40); g_sendFailKind = 2;
    r = shake(true, &ms);
    CHECK(r == ECONNRESET);
    CHECK(g_overlap && g_requests == 4 && g_openNow == 0);
    CHECK(VideoPortNumber == 47998 && g_controlReads == 0);
    CHECK(strstr(g_log, "Failed to send RTSP message:") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed:") != NULL);

    // seal 失敗：和原本一樣回 -1、不印 send 失敗，兩個 request／socket 都不外洩
    netReset(40); g_encrypted = true; g_failSealAt = 3;
    r = shakeUrl("rtspenc://host:48010", true, &ms);
    CHECK(r == -1);
    CHECK(!g_overlap && g_requests == 2 && g_openNow == 0);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video request failed: -1") != NULL);
    CHECK(strstr(g_log, "Failed to send RTSP message:") == NULL);

    // 預開連線不足兩條：退回原本逐則流程，video 先用剩的那條，control 再當場連
    netReset(40); g_hostCloses = (1u << 2) | (1u << 3);
    CHECK(shake(true, &ms) == 0);
    CHECK(!g_overlap && g_requests == 5 && g_connects == 7 && g_openNow == 0);
    CHECK(strcmp(g_order, "DavcA") == 0);
    CHECK(strstr(g_log, "3 request(s) on connections opened in advance") != NULL);

    // 判斷主機宣告的小函式：只有值非 0 才算，舊主機的 SDP 沒有這一行
    CHECK(hostAdvertisesSetupsWithoutSession("a=x-ss-general.setupWithoutSession:1\r\n"));
    CHECK(!hostAdvertisesSetupsWithoutSession("a=x-ss-general.featureFlags:3\r\n"));
    CHECK(!hostAdvertisesSetupsWithoutSession("a=x-ss-general.setupWithoutSession:0\r\n"));
    CHECK(!hostAdvertisesSetupsWithoutSession("v=0\r\n"));
    CHECK(hostAdvertisesMultilinkRebind("a=x-viple-multilink-rebind:1\r\n"));
    CHECK(!hostAdvertisesMultilinkRebind("a=x-ss-general.setupWithoutSession:1\r\n"));

    // 主機宣告可省 Session：音訊、影像、控制三則 SETUP 同時送出，再少一個往返
    netReset(40); g_advSetupWithoutSession = true;
    CHECK(shake(true, &ms) == 0);
    CHECK(ms == 4 * g_rtt + 3 * g_hostMs);
    CHECK(g_connects == 5 && g_requests == 5 && strcmp(g_order, "DavcA") == 0);
    CHECK(g_tripleOverlap && g_overlap);
    CHECK(g_audioSock != INVALID_SOCKET && g_audioSock != g_videoSock && g_videoSock != g_controlSock);
    CHECK(g_openNow == 0 && AudioPortNumber == 48000 && VideoPortNumber == 47998 && ControlPortNumber == 47999);
    CHECK(ControlConnectData == 305419896u);
    CHECK(strstr(g_log, "5 request(s) on connections opened in advance") != NULL);

    // 宣告後加密：三則請求序號連續，回應依主機處理順序編號，IV 各自組對才解得開
    netReset(40); g_advSetupWithoutSession = true; g_encrypted = true;
    r = shakeUrl("rtspenc://host:48010", true, &ms);
    CHECK(r == 0 && g_tripleOverlap && g_requests == 5 && g_openNow == 0);
    CHECK(g_audioReqSeq != 0 && g_videoReqSeq == g_audioReqSeq + 1 && g_controlReqSeq == g_videoReqSeq + 1);
    CHECK(g_audioRespSeq != 0 && g_videoRespSeq == g_audioRespSeq + 1 && g_controlRespSeq == g_videoRespSeq + 1);
    CHECK(AudioPortNumber == 48000 && VideoPortNumber == 47998 && ControlPortNumber == 47999);

    // 宣告後加密且主機處理順序顛倒：client 仍先音訊再影像、控制，各自解密
    netReset(40); g_advSetupWithoutSession = true; g_encrypted = true; g_reverseOrder = true;
    r = shakeUrl("rtspenc://host:48010", true, &ms);
    CHECK(r == 0 && g_tripleOverlap && g_requests == 5 && g_openNow == 0);
    CHECK(g_audioRespSeq + 1 == g_controlRespSeq && g_controlRespSeq + 1 == g_videoRespSeq);
    CHECK(g_controlReplyAt < g_videoReplyAt);
    CHECK(AudioPortNumber == 48000 && VideoPortNumber == 47998 && ControlPortNumber == 47999);

    // 主機宣告了卻仍要求 Session：video 先被 454 拒絕，退回帶 Session 重送，開場照樣成功
    netReset(40); g_advSetupWithoutSession = true; g_requireSessionKind = 3;
    r = shake(true, &ms);
    CHECK(r == 0);
    CHECK(g_tripleOverlap && g_requests == 7 && g_connects == 7 && g_openNow == 0);
    CHECK(strcmp(g_order, "DavcvcA") == 0);
    CHECK(AudioPortNumber == 48000 && VideoPortNumber == 47998 && ControlPortNumber == 47999);
    CHECK(ControlConnectData == 305419896u);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video rejected without Session (454); retrying with Session") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video request failed") == NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed") == NULL);

    // 只有控制被 454 拒絕：影像已套用，只退回重送控制，不重送影像、不重複套用影像埠
    netReset(40); g_advSetupWithoutSession = true; g_requireSessionKind = 2;
    r = shake(true, &ms);
    CHECK(r == 0);
    CHECK(g_tripleOverlap && g_requests == 6 && g_connects == 6 && g_openNow == 0);
    CHECK(strcmp(g_order, "DavccA") == 0);
    CHECK(AudioPortNumber == 48000 && VideoPortNumber == 47998 && ControlPortNumber == 47999);
    CHECK(ControlConnectData == 305419896u);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control rejected without Session (454); retrying with Session") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed") == NULL);

    // 真的被拒（403）：退回重送後仍回原本的錯誤碼，socket 與請求全部釋放
    netReset(40); g_advSetupWithoutSession = true; g_videoStatus = 403;
    r = shake(true, &ms);
    CHECK(r == 403);
    CHECK(g_tripleOverlap && g_requests == 5 && g_openNow == 0);
    CHECK(AudioPortNumber == 48000 && VideoPortNumber == 0 && ControlPortNumber == 0);
    CHECK(strstr(g_log, "RTSP SETUP streamid=video request failed: 403") != NULL);

    // 中繼（不預開連線）即使主機宣告也維持逐則送出，不重疊
    netReset(40); g_advSetupWithoutSession = true; RtspAddrString = "127.0.0.1";
    CHECK(shake(true, &ms) == 0);
    CHECK(!g_tripleOverlap && !g_overlap && g_requests == 5 && g_connects == 5 && g_openNow == 0);
    CHECK(strcmp(g_order, "DavcA") == 0);
    CHECK(ms == 10 * g_rtt + 5 * g_hostMs);
    RtspAddrString = NULL;

    // 開場到一半按返回：主機 control 完全不回時，接收等待要在短段內看到取消，不是等滿 15 秒
    netReset(40); g_advSetupWithoutSession = true; g_noReplyKind = 2; g_interruptSilent = true;
    r = shake(true, &ms);
    CHECK(r == -1);
    CHECK(ms < 5000);
    CHECK(g_requests == 4 && g_openNow == 0);
    CHECK(strstr(g_log, "RTSP read interrupted") != NULL);
    CHECK(strstr(g_log, "RTSP SETUP streamid=control request failed: -1") != NULL);
    CHECK(strstr(g_log, "RTSP request timed out") == NULL);

    // 主機完全沒回應、連線尚未建立時按返回：預開連線的等待在短段內停下
    netReset(40); g_dead = true; g_interruptConnect = true;
    r = shake(true, &ms);
    CHECK(r == -1);
    CHECK(ms < 5000);
    CHECK(g_connects == 5 && g_openNow == 0 && g_requests == 0);
    CHECK(strstr(g_log, "RTSP DESCRIBE request failed: -1") != NULL);
    CHECK(strstr(g_log, "RTSP request timed out") == NULL);

    // 沒有預開連線（中繼）時，當場連線的等待同樣在短段內停下
    netReset(40); g_dead = true; g_interruptConnect = true; RtspAddrString = "127.0.0.1";
    r = shake(true, &ms);
    RtspAddrString = NULL;
    CHECK(r == -1);
    CHECK(ms < 5000);
    CHECK(g_connects == 1 && g_openNow == 0 && g_requests == 0);
    CHECK(strstr(g_log, "RTSP DESCRIBE request failed: -1") != NULL);
    CHECK(strstr(g_log, "Connection timed out after 10 seconds") == NULL);

    fuzz_rtsp_parsers();

    printf("%s: %d checks, %d failed (RTSP SETUP overlap)\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail != 0;
}
