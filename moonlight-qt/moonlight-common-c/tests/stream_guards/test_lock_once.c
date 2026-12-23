// §CTRL-LOCK-ONCE 的測試：把真的 ControlStream.c 連進來，連開關兩場，看 enetMutex／vrRecMutex／vrSendCond
// 有沒有「只建一次、不刪」，以及收掉之後晚到的公開 API 上鎖時鎖還在不在。
//
// 鎖與條件變數的建立／刪除／上鎖由這裡的替身記錄（以位址辨認）；ControlStream.c 其餘沒用到的相依由
// run_tests.sh 依 nm 的結果自動產生「被呼叫就 abort」的替身（<測試名>.stubs.c）。這個測試只走
// initializeControlStream → destroyControlStream 與兩個只上鎖、看 peer 的公開函式，不會碰到那些替身。
#include "Limelight-internal.h"
#include "HolePunch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ── ControlStream.c 用到的全域 ──
struct sockaddr_storage RemoteAddr;
struct sockaddr_storage LocalAddr;
SOCKADDR_LEN AddrLen;
int AppVersionQuad[4] = { 7, 1, 431, -1 };
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
int NegotiatedVideoFormat = 0;
volatile bool ConnectionInterrupted = false;
int VrFlags = 0;
uint16_t ControlPortNumber = 0;
uint32_t ControlConnectData = 0;
uint32_t EncryptionFeaturesEnabled = 0;
unsigned short LocalControlPort = 0;

// ── 鎖與條件變數的記錄 ──
#define MAX_OBJ 32
typedef struct {
    void* addr;
    int creates, deletes;
    int live;
} OBJ;
static OBJ g_mutex[MAX_OBJ], g_cond[MAX_OBJ];
static int g_nMutex, g_nCond;
static int g_recreateWhileLive;   // 還在的鎖又被建一次（會把別人握著的鎖洗掉）
static int g_lockNotLive;         // 對已經刪掉（或沒建過）的鎖上鎖
static int g_lockDepth;
// debug 建置的 cleanupPlatform 斷言 activeMutexes／activeCondVars 是 0：一般的建立加一、刪除減一，
// PltCreatePersistent* 不算。場次收掉之後這兩個數要回到 0，否則 debug 建置每一場結束都會中止。
static int g_countedMutex, g_countedCond;

static OBJ* obj(OBJ* tab, int* n, void* addr) {
    int i;
    for (i = 0; i < *n; i++) {
        if (tab[i].addr == addr) {
            return &tab[i];
        }
    }
    if (*n >= MAX_OBJ) {
        printf("too many objects\n");
        exit(2);
    }
    tab[*n].addr = addr;
    return &tab[(*n)++];
}

int PltCreateMutex(PLT_MUTEX* mutex) {
    OBJ* o = obj(g_mutex, &g_nMutex, mutex);
    if (o->live) {
        g_recreateWhileLive++;
    }
    o->creates++;
    o->live = 1;
    g_countedMutex++;
    return 0;
}
int PltCreatePersistentMutex(PLT_MUTEX* mutex) {
    int err = PltCreateMutex(mutex);
    g_countedMutex--;
    return err;
}
void PltDeleteMutex(PLT_MUTEX* mutex) {
    OBJ* o = obj(g_mutex, &g_nMutex, mutex);
    o->deletes++;
    o->live = 0;
    g_countedMutex--;
}
void PltLockMutex(PLT_MUTEX* mutex) {
    if (!obj(g_mutex, &g_nMutex, mutex)->live) {
        g_lockNotLive++;
    }
    g_lockDepth++;
}
void PltUnlockMutex(PLT_MUTEX* mutex) {
    (void)mutex;
    g_lockDepth--;
}
int PltCreateConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex) {
    OBJ* o = obj(g_cond, &g_nCond, cond);
    (void)mutex;
    if (o->live) {
        g_recreateWhileLive++;
    }
    o->creates++;
    o->live = 1;
    g_countedCond++;
    return 0;
}
int PltCreatePersistentConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex) {
    int err = PltCreateConditionVariable(cond, mutex);
    g_countedCond--;
    return err;
}
void PltDeleteConditionVariable(PLT_COND* cond) {
    OBJ* o = obj(g_cond, &g_nCond, cond);
    o->deletes++;
    o->live = 0;
    g_countedCond--;
}

// ── initialize／destroy 會走到的其他相依 ──
int PltCreateEvent(PLT_EVENT* event) { (void)event; return 0; }
void PltCloseEvent(PLT_EVENT* event) { (void)event; }
int LbqInitializeLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE queueHead, int sizeBound) { (void)queueHead; (void)sizeBound; return 0; }
PLINKED_BLOCKING_QUEUE_ENTRY LbqDestroyLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE queueHead) { (void)queueHead; return NULL; }
PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(void) { return (PPLT_CRYPTO_CONTEXT)calloc(1, 64); }
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT ctx) { free(ctx); }
uint64_t PltGetMillis(void) { return 123456; }

static int g_fail, g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

int main(void) {
    int i, cycle;
    int liveMutex = 0, liveCond = 0;

    for (cycle = 0; cycle < 2; cycle++) {
        CHECK(initializeControlStream() == 0);
        // 場次進行中：公開函式上的鎖一定在
        (void)isControlDataInTransit();
        flushInputOnControlStream();
        CHECK(g_lockNotLive == 0);
        destroyControlStream();

        // 收掉之後才進來的呼叫（別的執行緒已經過了閘門、正要上鎖）：鎖還在，看到 peer 是 NULL 就返回
        CHECK(isControlDataInTransit() == false);
        flushInputOnControlStream();
        CHECK(g_lockNotLive == 0);
        CHECK(g_lockDepth == 0);
        // 這時 LiStopConnection 會走到 cleanupPlatform：debug 建置的斷言要成立
        CHECK(g_countedMutex == 0);
        CHECK(g_countedCond == 0);
    }

    for (i = 0; i < g_nMutex; i++) {
        liveMutex += g_mutex[i].live;
        CHECK(g_mutex[i].creates == 1);   // 兩場下來每把鎖只建一次
        CHECK(g_mutex[i].deletes == 0);
    }
    for (i = 0; i < g_nCond; i++) {
        liveCond += g_cond[i].live;
        CHECK(g_cond[i].creates == 1);
        CHECK(g_cond[i].deletes == 0);
    }
    CHECK(g_nMutex == 2);   // enetMutex、vrRecMutex
    CHECK(g_nCond == 1);    // vrSendCond
    CHECK(liveMutex == 2);
    CHECK(liveCond == 1);
    CHECK(g_recreateWhileLive == 0);

    printf("%s: %d checks, %d failed (mutexes=%d conds=%d, lock on a deleted mutex: %d, re-created while live: %d)\n",
           g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail, g_nMutex, g_nCond, g_lockNotLive, g_recreateWhileLive);
    return g_fail == 0 ? 0 : 1;
}
