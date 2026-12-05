// extendBuffer（Misc.c）的測試：把真的 Misc.c 用 -Drealloc=tRealloc -Dfree=tFree 編進來，
// 記下每個指標被釋放幾次。tRealloc(ptr, 0) 照 glibc／MSVC 的做法：釋放 ptr、回 NULL。
#include "Limelight-internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Misc.c 用到的全域（這個測試不會走到那些函式，只要能連結）
int AppVersionQuad[4] = { 7, 1, 431, -1 };
STREAM_CONFIGURATION StreamConfig;
DECODER_RENDERER_CALLBACKS VideoCallbacks;
int NegotiatedVideoFormat = 0;
bool ReferenceFrameInvalidationSupported = false;
uint32_t SunshineFeatureFlags = 0;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
volatile bool ConnectionInterrupted = false;
uint64_t PltGetMicroseconds(void) { return 0; }
uint64_t PltGetMillis(void) { return 0; }
int enet_host_service(ENetHost* host, ENetEvent* event, enet_uint32 timeout) { (void)host; (void)event; (void)timeout; return -1; }
void enet_peer_disconnect_now(ENetPeer* peer, enet_uint32 data) { (void)peer; (void)data; }
void enet_peer_disconnect_later(ENetPeer* peer, enet_uint32 data) { (void)peer; (void)data; }
void enet_packet_destroy(ENetPacket* packet) { (void)packet; }

#undef realloc
#undef free

#define MAX_TRACK 64
static void* g_ptr[MAX_TRACK];
static int g_frees[MAX_TRACK];
static int g_n;
static int g_doubleFree;
static int g_failNext;

static int findPtr(void* p) {
    int i;
    for (i = g_n - 1; i >= 0; i--) {
        if (g_ptr[i] == p) {
            return i;
        }
    }
    return -1;
}

static void track(void* p) {
    if (p != NULL && g_n < MAX_TRACK) {
        g_ptr[g_n] = p;
        g_frees[g_n] = 0;
        g_n++;
    }
}

// 不真的把記憶體還回去（位址不會被重用，重複釋放才數得出來）
void tFree(void* p) {
    int i;
    if (p == NULL) {
        return;
    }
    i = findPtr(p);
    if (i < 0) {
        return;
    }
    if (++g_frees[i] > 1) {
        g_doubleFree++;
    }
}

void* tRealloc(void* p, size_t n) {
    void* q;
    if (n == 0) {
        tFree(p);       // glibc／MSVC：realloc(ptr, 0) 釋放 ptr、回 NULL
        return NULL;
    }
    if (g_failNext) {
        g_failNext = 0;
        return NULL;    // 配置失敗：ptr 原封不動
    }
    q = malloc(n);
    if (q == NULL) {
        return NULL;
    }
    if (p != NULL) {
        memcpy(q, p, 1);  // 內容不重要
        tFree(p);
    }
    track(q);
    return q;
}

static int g_fail, g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static int freesOf(void* p) {
    const int i = findPtr(p);
    return i < 0 ? -1 : g_frees[i];
}

int main(void) {
    void* a;
    void* b;

    // 一般的放大：舊指標釋放一次，回新指標
    a = tRealloc(NULL, 16);
    b = extendBuffer(a, 64);
    CHECK(b != NULL && b != a);
    CHECK(freesOf(a) == 1);
    CHECK(freesOf(b) == 0);

    // 長度 0（ENet 的 RTSP 回應兩個封包都是空的）：回 NULL，舊指標只釋放一次
    CHECK(extendBuffer(b, 0) == NULL);
    CHECK(freesOf(b) == 1);
    CHECK(g_doubleFree == 0);

    // NULL＋長度 0：不釋放任何東西
    CHECK(extendBuffer(NULL, 0) == NULL);
    CHECK(g_doubleFree == 0);

    // NULL＋有長度：等於 malloc
    a = extendBuffer(NULL, 8);
    CHECK(a != NULL && freesOf(a) == 0);

    // 配置失敗：回 NULL，舊指標釋放一次（呼叫端不必再釋放）
    g_failNext = 1;
    CHECK(extendBuffer(a, 1024) == NULL);
    CHECK(freesOf(a) == 1);
    CHECK(g_doubleFree == 0);

    printf("%s: %d checks, %d failed (double frees seen: %d)\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail, g_doubleFree);
    return g_fail == 0 && g_doubleFree == 0 ? 0 : 1;
}
