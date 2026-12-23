// §REVIEW-1224 P5-2 的模擬：真的 InputStream.c＋LinkedBlockingQueue.c＋專案裡的 ENet，在虛擬時間裡跑一條會掉包、有往返時間的
// 控制連線，看主機手上的手把狀態有多舊、按鍵與扳機有沒有漏、停手之後多久對上、指標點下去的位置對不對。
//
// 輸入送出執行緒是真的 inputSendThreadProc，跑在協程裡：它睡覺或等佇列時把控制權交回來，由這裡推進時鐘。ENet 的平台層
//（時間、socket）換成記憶體佇列，不開任何真的 socket。sendInputPacketOnControlStream 照 sendMessageEnet 的寫法：送出後
// 可靠的那幾筆最多等 10 ms 才返回。控制連線的節流照 configureCtrlThrottle 設成只升不降。
#define ENET_BUILDING_LIB 1
#include "Limelight-internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ── 協程 ──
#ifdef _WIN32
static LPVOID g_mainFiber, g_inputFiber;
static ThreadEntry g_proc;
static bool g_procDone;
static void CALLBACK fiberEntry(void* p) { (void)p; g_proc(NULL); g_procDone = true; for (;;) SwitchToFiber(g_mainFiber); }
static void coYield(void) { SwitchToFiber(g_mainFiber); }
static void coResume(void) { SwitchToFiber(g_inputFiber); }
static void coStart(void) { if (g_mainFiber == NULL) g_mainFiber = ConvertThreadToFiber(NULL); g_procDone = false; g_inputFiber = CreateFiber(1 << 20, fiberEntry, NULL); }
static void coEnd(void) { DeleteFiber(g_inputFiber); g_inputFiber = NULL; }
#else
#include <ucontext.h>
static ucontext_t g_mainCtx, g_inputCtx;
static char* g_stack;
static ThreadEntry g_proc;
static bool g_procDone;
static void fiberEntry(void) { g_proc(NULL); g_procDone = true; for (;;) swapcontext(&g_inputCtx, &g_mainCtx); }
static void coYield(void) { swapcontext(&g_inputCtx, &g_mainCtx); }
static void coResume(void) { swapcontext(&g_mainCtx, &g_inputCtx); }
static void coStart(void) {
    g_procDone = false;
    g_stack = malloc(1 << 20);
    getcontext(&g_inputCtx);
    g_inputCtx.uc_stack.ss_sp = g_stack; g_inputCtx.uc_stack.ss_size = 1 << 20; g_inputCtx.uc_link = &g_mainCtx;
    makecontext(&g_inputCtx, fiberEntry, 0);
}
static void coEnd(void) { free(g_stack); g_stack = NULL; }
#endif

// ── 時鐘與平台層（InputStream.c、LinkedBlockingQueue.c 用） ──
static uint32_t g_now;
static uint32_t g_wakeAt;     // 送出執行緒最晚什麼時候要醒（UINT32_MAX＝只等訊號）
static bool g_signalled;
uint64_t PltGetMillis(void) { return g_now; }
void PltSleepMs(int ms) { uint32_t until = g_now + (uint32_t)(ms > 0 ? ms : 0); while (g_now < until) { g_wakeAt = until; coYield(); } }  // 睡著時佇列的訊號叫不醒它
int PltCreateMutex(PLT_MUTEX* m) { (void)m; return 0; }
void PltDeleteMutex(PLT_MUTEX* m) { (void)m; }
void PltLockMutex(PLT_MUTEX* m) { (void)m; }
void PltUnlockMutex(PLT_MUTEX* m) { (void)m; }
int PltCreateConditionVariable(PLT_COND* c, PLT_MUTEX* m) { (void)c; (void)m; return 0; }
void PltDeleteConditionVariable(PLT_COND* c) { (void)c; }
void PltSignalConditionVariable(PLT_COND* c) { (void)c; g_signalled = true; }
void PltWaitForConditionVariable(PLT_COND* c, PLT_MUTEX* m) { (void)c; (void)m; g_wakeAt = UINT32_MAX; g_signalled = false; coYield(); }
bool PltWaitForConditionVariableTimed(PLT_COND* c, PLT_MUTEX* m, int ms) { (void)c; (void)m; g_wakeAt = g_now + (uint32_t)ms; g_signalled = false; coYield(); return g_signalled; }
int PltCreateThread(const char* name, ThreadEntry entry, void* context, PLT_THREAD* thread) { (void)name; (void)context; (void)thread; g_proc = entry; return 0; }
void PltJoinThread(PLT_THREAD* t) { (void)t; while (!g_procDone) { g_now++; coResume(); } }
bool PltIsThreadInterrupted(PLT_THREAD* t) { (void)t; return false; }
PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(void) { return (PPLT_CRYPTO_CONTEXT)calloc(1, 8); }
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT c) { free(c); }
bool PltEncryptMessage(PPLT_CRYPTO_CONTEXT ctx, int algorithm, int flags, unsigned char* key, int keyLength, unsigned char* iv, int ivLength,
                       unsigned char* tag, int tagLength, unsigned char* inputData, int inputDataLength, unsigned char* outputData, int* outputDataLength) {
    (void)ctx; (void)algorithm; (void)flags; (void)key; (void)keyLength; (void)iv; (void)ivLength; (void)tag; (void)tagLength;
    (void)inputData; (void)inputDataLength; (void)outputData; (void)outputDataLength; abort();
}
SOCKET connectTcpSocket(struct sockaddr_storage* a, SOCKADDR_LEN l, unsigned short p, int t) { (void)a; (void)l; (void)p; (void)t; abort(); }
int enableNoDelay(SOCKET s) { (void)s; abort(); }
void shutdownTcpSocket(SOCKET s) { (void)s; abort(); }
void closeSocket(SOCKET s) { (void)s; abort(); }

struct sockaddr_storage RemoteAddr;
SOCKADDR_LEN AddrLen;
int AppVersionQuad[4] = {7, 1, 431, -1};
STREAM_CONFIGURATION StreamConfig;
static int g_terminated;
static void onTerminated(int e) { (void)e; g_terminated++; }
static void onLog(const char* f, ...) { (void)f; }
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks = {.connectionTerminated = onTerminated, .logMessage = onLog};
uint32_t SunshineFeatureFlags = 0xFFFFFFFF;

// ── ENet 的平台層 ──
static uint64_t g_rng;
static double rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (double)(g_rng >> 11) / 9007199254740992.0; }
typedef struct { uint32_t due; int len; unsigned char d[1500]; } PKT;
#define QN 16384
static struct { PKT q[QN]; unsigned h, t; uint32_t lastDue; } g_dir[2];  // [0]=往主機 [1]=回來
static double g_loss, g_jitter;
static int g_rtt;
static uint64_t g_bytesUp, g_pktsUp;
int enet_initialize(void) { return 0; }
void enet_deinitialize(void) {}
enet_uint32 enet_host_random_seed(void) { return 12345; }
enet_uint32 enet_time_get(void) { return g_now; }
void enet_time_set(enet_uint32 v) { (void)v; }
static int g_nextSock;
ENetSocket enet_socket_create(int af, ENetSocketType type) { (void)af; (void)type; return (ENetSocket)(++g_nextSock); }  // 1＝主機、2＝client
int enet_socket_bind(ENetSocket s, const ENetAddress* a) { (void)s; (void)a; return 0; }
int enet_socket_get_address(ENetSocket s, ENetAddress* a) { (void)s; (void)a; return 0; }
int enet_socket_listen(ENetSocket s, int b) { (void)s; (void)b; return 0; }
ENetSocket enet_socket_accept(ENetSocket s, ENetAddress* a) { (void)a; return s; }
int enet_socket_connect(ENetSocket s, const ENetAddress* a) { (void)s; (void)a; return 0; }
int enet_socket_wait(ENetSocket s, enet_uint32* c, enet_uint32 t) { (void)s; (void)t; *c = 0; return 0; }
int enet_socket_set_option(ENetSocket s, ENetSocketOption o, int v) { (void)s; (void)o; (void)v; return 0; }
int enet_socket_get_option(ENetSocket s, ENetSocketOption o, int* v) { (void)s; (void)o; *v = 0; return 0; }
int enet_socket_shutdown(ENetSocket s, ENetSocketShutdown h) { (void)s; (void)h; return 0; }
void enet_socket_destroy(ENetSocket s) { (void)s; }
int enet_address_equal(ENetAddress* a, ENetAddress* b) { return ((struct sockaddr_in*)&a->address)->sin_port == ((struct sockaddr_in*)&b->address)->sin_port; }
int enet_address_set_port(ENetAddress* a, enet_uint16 p) { ((struct sockaddr_in*)&a->address)->sin_port = htons(p); return 0; }
int enet_address_wildcard(const ENetAddress* a) { (void)a; return 0; }
static void mkAddr(ENetAddress* a, int port) {
    struct sockaddr_in* s = (struct sockaddr_in*)&a->address;
    memset(a, 0, sizeof(*a));
    s->sin_family = AF_INET; s->sin_port = htons((unsigned short)port); s->sin_addr.s_addr = htonl(0x7f000001);
    a->addressLength = sizeof(*s);
}
int enet_socket_send(ENetSocket s, const ENetAddress* peerA, const ENetAddress* localA, const ENetBuffer* b, size_t n) {
    int up = (int)s == 2, len = 0;
    size_t i;
    double d;
    uint32_t due;
    PKT* p = &g_dir[!up].q[g_dir[!up].t % QN];
    (void)peerA; (void)localA;
    for (i = 0; i < n; i++) { memcpy(p->d + len, b[i].data, b[i].dataLength); len += (int)b[i].dataLength; }
    p->len = len;
    if (up) { g_bytesUp += (uint64_t)len + 28; g_pktsUp++; }
    if (rnd() < g_loss) return len;
    d = g_rtt / 2.0 + (rnd() - 0.5) * 2 * g_jitter;
    due = g_now + (uint32_t)(d > 0 ? d + 0.5 : 0);
    if ((int32_t)(due - g_dir[!up].lastDue) < 0) due = g_dir[!up].lastDue;
    g_dir[!up].lastDue = due; p->due = due; g_dir[!up].t++;
    return len;
}
int enet_socket_receive(ENetSocket s, ENetAddress* peerA, ENetAddress* localA, ENetBuffer* b, size_t n) {
    int D = (int)s == 1 ? 0 : 1;
    PKT* p;
    (void)n; (void)localA;
    if (g_dir[D].h == g_dir[D].t) return 0;
    p = &g_dir[D].q[g_dir[D].h % QN];
    if ((int32_t)(g_now - p->due) < 0) return 0;
    memcpy(b[0].data, p->d, (size_t)p->len); g_dir[D].h++;
    if (peerA) mkAddr(peerA, (int)s == 1 ? 2 : 1);
    return p->len;
}

// ── 控制連線（InputStream.c 呼叫的那幾支） ──
static ENetHost *g_srv, *g_cli;
static ENetPeer* g_peer;
static bool g_ctrlDown;                 // 控制連線斷了：送出會失敗
static bool g_firstPadAfterUp, g_firstPadReliable;
static unsigned g_unreliable, g_reliable;
static volatile bool g_freed;
static void freeCb(ENetPacket* p) { if (p->userData) g_freed = true; }
static bool waitingForAck(ENetPacket* p) {
    ENetListIterator c;
    for (c = enet_list_begin(&g_peer->sentReliableCommands); c != enet_list_end(&g_peer->sentReliableCommands); c = enet_list_next(c))
        if (((ENetOutgoingCommand*)c)->packet == p) return true;
    return false;
}
int sendInputPacketOnControlStream(unsigned char* data, int length, uint8_t channelId, uint32_t flags, bool moreData) {
    ENetPacket* pk;
    int i;
    if (g_ctrlDown) return -1;
    if (flags & ENET_PACKET_FLAG_RELIABLE) g_reliable++; else g_unreliable++;
    if (g_firstPadAfterUp && channelId >= CTRL_CHANNEL_GAMEPAD_BASE && channelId < CTRL_CHANNEL_SENSOR_BASE) {
        g_firstPadAfterUp = false;
        g_firstPadReliable = (flags & ENET_PACKET_FLAG_RELIABLE) != 0;
    }
    pk = enet_packet_create(NULL, (size_t)length + 28, flags);  // 加密標頭、tag 與 V2 標頭
    memcpy(pk->data, data, (size_t)length);
    g_freed = false;
    pk->userData = (void*)1; pk->freeCallback = freeCb;
    enet_peer_send(g_peer, channelId, pk);
    if (!moreData) {
        enet_host_service(g_cli, NULL, 0);
        if (flags & ENET_PACKET_FLAG_RELIABLE) {
            for (i = 0; i < 10 && !g_freed && !waitingForAck(pk); i++) {
                PltSleepMs(1);
                enet_host_service(g_cli, NULL, 0);
            }
        }
    }
    if (!g_freed) { pk->userData = NULL; pk->freeCallback = NULL; }
    return 0;
}
void flushInputOnControlStream(void) { enet_host_flush(g_cli); }
bool isControlDataInTransit(void) { return false; }
bool isControlGraceAvailable(void) { return true; }
bool isEnetConnected(void) { return !g_ctrlDown; }
bool quicIsConnected(void) { return false; }

// ── 主機端：照收到的順序套用 ──
static struct {
    uint32_t gen, posGen;       // 搖桿／指標座標裡編的序號
    uint32_t buttons;
    int trigger;
    int peakLevel;              // 這一次扣扳機看到的最高格
} H;
static void hostReset(void) { H.buttons = 0; H.trigger = 0; H.gen = 0; }

#define MAXGEN 200000
static uint32_t g_genAt[MAXGEN + 2], g_posAt[MAXGEN + 2];
static uint32_t g_gen, g_posGen;
#define MAXEV 20000
static struct { uint32_t at, buttons; } g_press[MAXEV];
static int g_nPress, g_seenPress;
static int g_tapsSent, g_tapsSeen, g_badOrder, g_badClick, g_clicks, g_clicksSent;
static uint32_t g_clickPos[MAXEV];

typedef struct { uint32_t* v; int n, cap; } VEC;
static void push(VEC* a, uint32_t x) { if (a->n == a->cap) { a->cap = a->cap ? a->cap * 2 : 4096; a->v = realloc(a->v, sizeof(uint32_t) * (size_t)a->cap); } a->v[a->n++] = x; }
static int cmpu(const void* a, const void* b) { uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b; return x < y ? -1 : x > y; }
static uint32_t pct(VEC* a, double q) { return a->n ? a->v[(int)(q * (a->n - 1) + 0.5)] : 0; }
static VEC g_edgeLat;

static void hostApply(const unsigned char* d) {
    uint32_t magic = LE32(((const NV_INPUT_HEADER*)d)->magic);
    if (magic == MULTI_CONTROLLER_MAGIC_GEN5) {
        const NV_MULTI_CONTROLLER_PACKET* p = (const NV_MULTI_CONTROLLER_PACKET*)d;
        uint32_t gen = (uint32_t)(uint16_t)LE16(p->leftStickX) | ((uint32_t)(uint16_t)LE16(p->leftStickY) << 15);
        uint32_t btn = (uint32_t)(uint16_t)LE16(p->buttonFlags);
        int lvl = p->rightTrigger == 0 ? 0 : 1 + (p->rightTrigger >> 5);
        if (gen < H.gen) g_badOrder++;
        H.gen = gen;
        if (btn != H.buttons) {
            H.buttons = btn;
            if (g_seenPress < g_nPress && g_press[g_seenPress].buttons == btn) {
                push(&g_edgeLat, g_now - g_press[g_seenPress].at);
                g_seenPress++;
            }
        }
        if (lvl > H.peakLevel) H.peakLevel = lvl;
        if (H.trigger != 0 && lvl == 0) { if (H.peakLevel >= 7) g_tapsSeen++; H.peakLevel = 0; }
        H.trigger = lvl;
    }
    else if (magic == MOUSE_MOVE_ABS_MAGIC) {
        const NV_ABS_MOUSE_MOVE_PACKET* p = (const NV_ABS_MOUSE_MOVE_PACKET*)d;
        uint32_t g = (uint32_t)BE16(p->x) | ((uint32_t)BE16(p->y) << 15);
        if (g < H.posGen) g_badOrder++;
        H.posGen = g;
    }
    else if (magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5) {
        if (g_clicks < g_clicksSent && H.posGen < g_clickPos[g_clicks]) g_badClick++;
        g_clicks++;
    }
}

// ── 一場 ──
static struct {
    int period;        // 手把回報間隔（ms），0＝不動手把
    bool motion;       // 體感每 4 ms 一筆，佇列因此不會空
    bool absMouse;     // 絕對座標滑鼠每 8 ms 一筆，加上點擊
    int seconds;
    int downAt, downMs;  // 控制連線斷線的時間點（ms，0＝不斷）
} C;

typedef struct { VEC over, settle, edge; int stalls; double minutes, kbps, pps; int tapsSent, tapsSeen, pressSent, pressSeen, badOrder, badClick, clicks, clicksSent, stuck; unsigned rel, unrel; int fpr; } RES;

static void pumpInput(void) {
    int guard;
    for (guard = 0; guard < 10000 && !g_procDone && (g_signalled || g_now >= g_wakeAt); guard++) {
        g_signalled = false;
        g_wakeAt = UINT32_MAX;
        coResume();
    }
    if (guard >= 10000) { printf("FAIL: input thread spins\n"); exit(1); }
}

static void run(int seed, RES* R) {
    ENetAddress a;
    ENetEvent ev;
    bool up = false;
    double loss = g_loss;
    uint32_t t0, lastPing = 0, holdFrom = 0, posHoldFrom = 0;
    int i, t, trig = 0;
    uint32_t btn = 0;
    bool settled = true, posSettled = true, inStall = false;

    g_rng = 88172645463325252ull + 7919ull * (uint64_t)(seed + 1) * 1000003ull;
    for (i = 0; i < 20; i++) rnd();
    g_now = 1000; g_nextSock = 0; g_bytesUp = g_pktsUp = 0;
    for (i = 0; i < 2; i++) { g_dir[i].h = g_dir[i].t = 0; g_dir[i].lastDue = 0; }
    memset(&H, 0, sizeof(H));
    g_gen = g_posGen = 0; g_nPress = g_seenPress = g_tapsSent = g_tapsSeen = g_badOrder = g_badClick = g_clicks = g_clicksSent = 0;
    g_edgeLat.n = 0; g_unreliable = g_reliable = 0; g_ctrlDown = false; g_firstPadAfterUp = false; g_terminated = 0;

    mkAddr(&a, 1); g_srv = enet_host_create(AF_INET, &a, 4, 0, 0, 0);
    mkAddr(&a, 2); g_cli = enet_host_create(AF_INET, &a, 1, CTRL_CHANNEL_COUNT, 0, 0);
    mkAddr(&a, 1); g_peer = enet_host_connect(g_cli, &a, CTRL_CHANNEL_COUNT, 0);
    g_loss = 0;
    for (i = 0; i < 3000 && !up; i++) {
        g_now++;
        while (enet_host_service(g_srv, &ev, 0) > 0) {}
        while (enet_host_service(g_cli, &ev, 0) > 0) if (ev.type == ENET_EVENT_TYPE_CONNECT) up = true;
    }
    g_loss = loss;
    enet_peer_timeout(g_peer, 2, 10000, 10000);
    enet_peer_throttle_configure(g_peer, VIPLE_VR_ENET_THROTTLE_INTERVAL, VIPLE_VR_ENET_THROTTLE_ACCELERATION, VIPLE_VR_ENET_THROTTLE_DECELERATION);

    initializeInputStream();
    g_wakeAt = 0; g_signalled = false;
    startInputStream();
    coStart();
    t0 = g_now;
    for (t = 0; t < C.seconds * 1000; t++) {
        const int c = t % 2000;            // 2 秒一輪：1.5 秒一直動、0.5 秒停住
        const bool moving = c < 1500;
        g_now++;
        while (enet_host_service(g_srv, &ev, 0) > 0) {
            if (ev.type == ENET_EVENT_TYPE_RECEIVE) { hostApply(ev.packet->data); enet_packet_destroy(ev.packet); }
        }
        while (enet_host_service(g_cli, &ev, 0) > 0) if (ev.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(ev.packet);
        if (g_now - lastPing >= 100) {     // lossStatsThread 的定期 ping
            ENetPacket* pk = enet_packet_create(NULL, 36, ENET_PACKET_FLAG_RELIABLE);
            memset(pk->data, 0, 36);
            lastPing = g_now; enet_peer_send(g_peer, 0, pk); enet_host_service(g_cli, NULL, 0);
        }
        if (C.downMs && t == C.downAt) g_ctrlDown = true;
        if (C.downMs && t == C.downAt + C.downMs) {
            g_ctrlDown = false; hostReset(); g_firstPadAfterUp = true;  // 主機重連時把手把歸零，client 補送還按著的
            inputResendHeld();
        }

        if (C.period) {
            bool send = false;
            int ph = c - 600;              // 扣一下扳機：20 ms 按到底、停 20 ms、20 ms 放開
            int nt = ph < 0 || ph >= 60 ? 0 : ph < 20 ? 12 * (ph + 1) : ph < 40 ? 255 : 12 * (60 - ph);
            if (moving && t % C.period == 0 && g_gen < MAXGEN) { g_gen++; g_genAt[g_gen] = g_now; send = true; holdFrom = g_now; settled = false; }
            if (t % C.period == 0 && nt != trig) { if (trig == 0) g_tapsSent++; trig = nt; send = true; }
            // 有體感的那一組停手時不按鍵：按鍵那一筆帶著完整狀態，會把「停下來沒有補送」蓋掉
            if (t > 0 && t % 370 == 0 && g_nPress < MAXEV && (moving || !C.motion)) { btn ^= 0x1000; g_press[g_nPress].at = g_now; g_press[g_nPress].buttons = btn; g_nPress++; send = true; }
            if (send) LiSendMultiControllerEvent(0, 1, (int)btn, 0, (unsigned char)trig, (short)(g_gen & 0x7fff), (short)(g_gen >> 15), 0, 0);
        }
        if (C.motion && t % 4 == 0) LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, (float)t, 1.0f, 2.0f);
        if (C.absMouse) {
            if (moving && t % 8 == 0) { g_posGen++; g_posAt[g_posGen] = g_now; LiSendMousePositionEvent((short)(g_posGen & 0x7fff), (short)(g_posGen >> 15), 1920, 1080); posHoldFrom = g_now; posSettled = false; }
            if (c == 1300 || c == 1504) { g_clickPos[g_clicksSent++] = g_posGen; LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT); }
            if (c == 1340 || c == 1560) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);
        }
        pumpInput();

        // 主機手上的狀態從什麼時候開始過時：扣掉單程時間，剩下的就是掉包與排隊造成的
        if (t > 2000 && !(C.downMs && t >= C.downAt - 200 && t < C.downAt + C.downMs + 1000)) {
            uint32_t have = C.absMouse ? H.posGen : H.gen, want = C.absMouse ? g_posGen : g_gen;
            uint32_t stale = have < want ? g_now - (C.absMouse ? g_posAt : g_genAt)[have + 1] : 0;
            uint32_t over = stale > (uint32_t)(g_rtt / 2) ? stale - (uint32_t)(g_rtt / 2) : 0;
            if (moving) push(&R->over, over);
            if (over > 50) { if (!inStall) R->stalls++; inStall = true; } else inStall = false;
        }
        if (!settled && !moving && H.gen == g_gen) { settled = true; if (t > 2000) push(&R->settle, g_now - holdFrom > (uint32_t)(g_rtt / 2) ? g_now - holdFrom - (uint32_t)(g_rtt / 2) : 0); }
        if (!posSettled && !moving && H.posGen == g_posGen) { posSettled = true; if (t > 2000) push(&R->settle, g_now - posHoldFrom > (uint32_t)(g_rtt / 2) ? g_now - posHoldFrom - (uint32_t)(g_rtt / 2) : 0); }
        if (c == 1999 && ((C.period && H.gen != g_gen) || (C.absMouse && H.posGen != g_posGen))) R->stuck++;  // 停了 0.5 秒還沒對上
    }
    R->minutes += (C.seconds - 2) / 60.0;
    R->kbps += (double)g_bytesUp * 8 / (g_now - t0); R->pps += (double)g_pktsUp * 1000 / (g_now - t0);
    // 收尾：再給 3 秒讓在路上的到齊
    for (t = 0; t < 3000; t++) {
        g_now++;
        while (enet_host_service(g_srv, &ev, 0) > 0) if (ev.type == ENET_EVENT_TYPE_RECEIVE) { hostApply(ev.packet->data); enet_packet_destroy(ev.packet); }
        while (enet_host_service(g_cli, &ev, 0) > 0) if (ev.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(ev.packet);
        pumpInput();
    }
    if ((C.period && (H.gen != g_gen || H.buttons != btn)) || (C.absMouse && H.posGen != g_posGen)) R->stuck += 1000;
    for (i = 0; i < g_edgeLat.n; i++) push(&R->edge, g_edgeLat.v[i] > (uint32_t)(g_rtt / 2) ? g_edgeLat.v[i] - (uint32_t)(g_rtt / 2) : 0);
    R->tapsSent += g_tapsSent; R->tapsSeen += g_tapsSeen; R->pressSent += g_nPress; R->pressSeen += g_seenPress;
    R->badOrder += g_badOrder; R->badClick += g_badClick; R->clicks += g_clicks; R->clicksSent += g_clicksSent;
    R->rel += g_reliable; R->unrel += g_unreliable; R->fpr = g_firstPadReliable;
    stopInputStream();
    destroyInputStream();
    coEnd();
    enet_host_destroy(g_cli); enet_host_destroy(g_srv);
}

static void runAll(int seeds, RES* R) {
    int s;
    memset(R, 0, sizeof(*R));
    for (s = 0; s < seeds; s++) run(s, R);
    qsort(R->over.v, (size_t)R->over.n, 4, cmpu); qsort(R->settle.v, (size_t)R->settle.n, 4, cmpu); qsort(R->edge.v, (size_t)R->edge.n, 4, cmpu);
    R->kbps /= seeds; R->pps /= seeds;
}
static void freeRes(RES* R) { free(R->over.v); free(R->settle.v); free(R->edge.v); }
static void show(const char* name, RES* R) {
    printf("%-26s late p95/p99/max %3u/%3u/%4u  >50ms/min %5.1f  settle p99/max %3u/%4u  edge p99/max %3u/%4u  press %d/%d trig %d/%d click %d/%d bad %d  %3.0f pps %3.0f kbps\n",
           name, pct(&R->over, .95), pct(&R->over, .99), pct(&R->over, 1), R->stalls / R->minutes, pct(&R->settle, .99), pct(&R->settle, 1),
           pct(&R->edge, .99), pct(&R->edge, 1), R->pressSeen, R->pressSent, R->tapsSeen, R->tapsSent, R->clicks, R->clicksSent, R->badClick, R->pps, R->kbps);
}

static int g_fail, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)

// 不論掉不掉包都要成立的：按鍵、扳機、點擊一次都不漏，不會倒退，停手之後一定對得上
static void invariants(RES* R) {
    CHECK(R->pressSeen == R->pressSent);
    CHECK(R->tapsSeen == R->tapsSent);
    CHECK(R->clicks == R->clicksSent);
    CHECK(R->badClick == 0);
    CHECK(R->badOrder == 0);
    CHECK(R->stuck == 0);
    CHECK(g_terminated == 0);
}

int main(int argc, char** argv) {
    static const int rtts[] = {20, 60, 120};
    static const double losses[] = {0, 0.01, 0.05};
    const bool measure = argc > 1 && strcmp(argv[1], "--measure") == 0;  // 只印表，不判定（給改動前的版本用）
    const int seeds = measure ? 5 : 2;
    int i, j, k;
    RES R;
    char n[80];

    setvbuf(stdout, NULL, _IONBF, 0);
    g_jitter = 1;
    for (k = 0; k < 4; k++) {
        static const char* names[] = {"pad 250Hz", "pad 125Hz", "pad 250Hz + gyro", "abs mouse 125Hz"};
        memset(&C, 0, sizeof(C));
        C.period = k == 0 || k == 2 ? 4 : k == 1 ? 8 : 0;
        C.motion = k == 2; C.absMouse = k == 3; C.seconds = measure ? 122 : 42;
        for (i = 0; i < 3; i++) {
            for (j = 0; j < 3; j++) {
                g_rtt = rtts[i]; g_loss = losses[j];
                runAll(seeds, &R);
                sprintf(n, "%s %d ms %.0f%%", names[k], g_rtt, g_loss * 100);
                show(n, &R);
                if (!measure) {
                    invariants(&R);
                    if (g_loss <= 0.01) CHECK(pct(&R.over, .95) <= 2);  // 掉一包由下一筆補上，不必等重傳
                }
                freeRes(&R);
            }
        }
    }

    // 控制連線斷 700 ms 再接回來：主機已經歸零，接回來後第一筆要可靠，狀態要對得上、按鍵照補
    memset(&C, 0, sizeof(C));
    C.period = 4; C.seconds = 12; C.downAt = 6300; C.downMs = 700;
    g_rtt = 60; g_loss = 0.05;
    runAll(seeds, &R);
    show("pad 250Hz, link down", &R);
    if (!measure) {
        CHECK(R.stuck == 0);
        CHECK(R.fpr == 1);
        CHECK(g_terminated == 0);
    }
    freeRes(&R);

    // GFE：全部照舊可靠
    AppVersionQuad[3] = 0;
    memset(&C, 0, sizeof(C));
    C.period = 4; C.seconds = 6; g_rtt = 20; g_loss = 0;
    runAll(1, &R);
    if (!measure) CHECK(R.unrel == 0 && R.rel > 500);
    freeRes(&R);

    if (measure) return 0;
    printf("%s: %d checks, %d failed (input over a lossy ENet link)\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
