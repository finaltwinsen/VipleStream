// §REVIEW-1224 P5-1 的測試：把真的 ControlStream.c 連進來，用替身的 ENet 走一次 startControlStream，看控制連線有沒有設定節流。
//
//   Sunshine 系列的 host、平面場次 → 設成只升不降（5000, 2, 0），而且印一行 [VIPLE-CTRL-THROTTLE]
//   Sunshine 系列的 host、VR 場次   → 相同
//   GFE                             → 不動，維持 ENet 的預設
//
// 替身的 enet_host_service 一次就回「連上」；接著 PltCreateThread 回錯誤，startControlStream 收拾後返回，不必真的跑執行緒。
// 其餘走不到的相依由 run_tests.sh 自動補上「被呼叫就 abort」的替身。
#include "Limelight-internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sockaddr_storage RemoteAddr;
struct sockaddr_storage LocalAddr;
SOCKADDR_LEN AddrLen = sizeof(struct sockaddr_in);
int AppVersionQuad[4];
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
int NegotiatedVideoFormat = 0;
volatile bool ConnectionInterrupted = false;
int VrFlags = 0;
uint16_t ControlPortNumber = 47999;
uint32_t ControlConnectData = 0;
uint32_t EncryptionFeaturesEnabled = 0;
unsigned short LocalControlPort = 0;

int PltCreateMutex(PLT_MUTEX* m) { (void)m; return 0; }
int PltCreatePersistentMutex(PLT_MUTEX* m) { (void)m; return 0; }
void PltDeleteMutex(PLT_MUTEX* m) { (void)m; }
void PltLockMutex(PLT_MUTEX* m) { (void)m; }
void PltUnlockMutex(PLT_MUTEX* m) { (void)m; }
int PltCreateConditionVariable(PLT_COND* c, PLT_MUTEX* m) { (void)c; (void)m; return 0; }
int PltCreatePersistentConditionVariable(PLT_COND* c, PLT_MUTEX* m) { (void)c; (void)m; return 0; }
void PltDeleteConditionVariable(PLT_COND* c) { (void)c; }
int PltCreateEvent(PLT_EVENT* e) { (void)e; return 0; }
void PltCloseEvent(PLT_EVENT* e) { (void)e; }
int LbqInitializeLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE q, int bound) { (void)q; (void)bound; return 0; }
PLINKED_BLOCKING_QUEUE_ENTRY LbqDestroyLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE q) { (void)q; return NULL; }
PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(void) { return (PPLT_CRYPTO_CONTEXT)calloc(1, 64); }
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT c) { free(c); }
uint64_t PltGetMillis(void) { return 123456; }
int PltCreateThread(const char* name, ThreadEntry entry, void* context, PLT_THREAD* thread) {
    (void)name; (void)entry; (void)context; (void)thread;
    return -99;
}

static ENetHost g_host;
static ENetPeer g_peer;
static int g_throttleCalls, g_throttleLogs;
static enet_uint32 g_interval, g_accel, g_decel;

int enet_address_set_address(ENetAddress* a, struct sockaddr* sa, socklen_t len) { (void)a; (void)sa; (void)len; return 0; }
int enet_address_set_port(ENetAddress* a, enet_uint16 port) { (void)a; (void)port; return 0; }
ENetHost* enet_host_create(int family, const ENetAddress* a, size_t peers, size_t channels, enet_uint32 in, enet_uint32 out) {
    (void)family; (void)a; (void)peers; (void)channels; (void)in; (void)out;
    return &g_host;
}
int enet_socket_set_option(ENetSocket s, ENetSocketOption o, int v) { (void)s; (void)o; (void)v; return 0; }
ENetPeer* enet_host_connect(ENetHost* h, const ENetAddress* a, size_t channels, enet_uint32 data) {
    (void)h; (void)a; (void)channels; (void)data;
    return &g_peer;
}
int serviceEnetHost(ENetHost* h, ENetEvent* event, enet_uint32 timeoutMs) {
    (void)h; (void)timeoutMs;
    memset(event, 0, sizeof(*event));
    event->type = ENET_EVENT_TYPE_CONNECT;
    event->peer = &g_peer;
    return 1;
}
void enet_host_flush(ENetHost* h) { (void)h; }
void enet_peer_timeout(ENetPeer* p, enet_uint32 limit, enet_uint32 min, enet_uint32 max) { (void)p; (void)limit; (void)min; (void)max; }
void enet_peer_disconnect_now(ENetPeer* p, enet_uint32 data) { (void)p; (void)data; }
void enet_host_destroy(ENetHost* h) { (void)h; }
void enet_peer_throttle_configure(ENetPeer* p, enet_uint32 interval, enet_uint32 accel, enet_uint32 decel) {
    if (p == &g_peer) {
        g_throttleCalls++;
    }
    g_interval = interval;
    g_accel = accel;
    g_decel = decel;
}

static void testLog(const char* fmt, ...) {
    if (strncmp(fmt, "[VIPLE-CTRL-THROTTLE] ", 22) == 0) {
        g_throttleLogs++;
    }
}

static int g_fail, g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static void run(const char* name, bool sunshine, int vrFlags, bool expectConfigured) {
    AppVersionQuad[0] = 7; AppVersionQuad[1] = 1; AppVersionQuad[2] = 431; AppVersionQuad[3] = sunshine ? -1 : 0;
    VrFlags = vrFlags;
    g_throttleCalls = g_throttleLogs = 0;
    g_interval = g_accel = g_decel = 999;

    CHECK(initializeControlStream() == 0);
    CHECK(startControlStream() == -99);  // 走到「連上之後建執行緒」那一步才停
    CHECK(g_throttleCalls == (expectConfigured ? 1 : 0));
    CHECK(g_throttleLogs == (expectConfigured ? 1 : 0));
    if (expectConfigured) {
        CHECK(g_interval == 5000);
        CHECK(g_accel == 2);
        CHECK(g_decel == 0);
    }
    destroyControlStream();
    printf("  %-22s -> throttle configured: %s\n", name, g_throttleCalls ? "yes" : "no");
}

int main(void) {
    ListenerCallbacks.logMessage = testLog;
    RemoteAddr.ss_family = AF_INET;

    run("Sunshine host, flat", true, 0, true);
    run("Sunshine host, VR", true, VIPLE_VR_SF_ENABLED, true);
    run("GFE", false, 0, false);

    printf("%s: %d checks, %d failed (control throttle)\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
