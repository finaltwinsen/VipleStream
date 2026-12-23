// §REVIEW-1224 P5-6 的測試：把真的 InputStream.c 連進來，排進「按鍵、文字、按鍵、滑鼠」，看送出去的順序、內容與花了多久。
//
//   Sunshine 系列的 host、路上永遠有還沒確認的可靠訊息（往返 100 ms 以上就是這樣） → 不等，順序與字數不變
//   GFE、同樣的情況                                                                 → 最多等 500 ms 再加 50 ms，照樣送出
//   GFE、前面的按鍵已經確認                                                         → 只等固定的 50 ms（原本的行為）
//
// 時間是虛擬的（PltSleepMs 才會往前走），佇列用這裡的替身：空了就回「結束」，送出執行緒的迴圈因此跑完就返回。
#include "Limelight-internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sockaddr_storage RemoteAddr;
SOCKADDR_LEN AddrLen;
int AppVersionQuad[4];
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
uint32_t SunshineFeatureFlags;

// ── 平台層 ──
static uint64_t g_nowMs = 1000;
static ThreadEntry g_proc;
uint64_t PltGetMillis(void) { return g_nowMs; }
void PltSleepMs(int ms) { g_nowMs += (uint64_t)ms; }
int PltCreateMutex(PLT_MUTEX* m) { (void)m; return 0; }
void PltDeleteMutex(PLT_MUTEX* m) { (void)m; }
void PltLockMutex(PLT_MUTEX* m) { (void)m; }
void PltUnlockMutex(PLT_MUTEX* m) { (void)m; }
int PltCreateThread(const char* name, ThreadEntry entry, void* context, PLT_THREAD* thread) {
    (void)name; (void)context; (void)thread;
    g_proc = entry;
    return 0;
}
void PltJoinThread(PLT_THREAD* t) { (void)t; }
// 虛擬時間 20 秒後當成被要求結束：等待迴圈真的出不來時，測試才結束得了
bool PltIsThreadInterrupted(PLT_THREAD* t) { (void)t; return g_nowMs > 21000; }
PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(void) { return (PPLT_CRYPTO_CONTEXT)calloc(1, 8); }
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT c) { free(c); }

// ── 佇列：先進先出，空了就回 LBQ_INTERRUPTED ──
int LbqInitializeLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE q, int bound) { memset(q, 0, sizeof(*q)); q->sizeBound = bound; return 0; }
int LbqOfferQueueItem(PLINKED_BLOCKING_QUEUE q, void* data, PLINKED_BLOCKING_QUEUE_ENTRY e) {
    if (q->currentSize == q->sizeBound) return LBQ_BOUND_EXCEEDED;
    e->data = data; e->flink = NULL; e->blink = q->tail;
    if (q->tail != NULL) q->tail->flink = e; else q->head = e;
    q->tail = e;
    q->currentSize++;
    return LBQ_SUCCESS;
}
int LbqPollQueueElement(PLINKED_BLOCKING_QUEUE q, void** data) {
    PLINKED_BLOCKING_QUEUE_ENTRY e = q->head;
    if (e == NULL) return LBQ_NO_ELEMENT;
    q->head = e->flink;
    if (q->head != NULL) q->head->blink = NULL; else q->tail = NULL;
    q->currentSize--;
    *data = e->data;
    return LBQ_SUCCESS;
}
int LbqWaitForQueueElement(PLINKED_BLOCKING_QUEUE q, void** data) { return LbqPollQueueElement(q, data) == LBQ_SUCCESS ? LBQ_SUCCESS : LBQ_INTERRUPTED; }
int LbqPeekQueueElement(PLINKED_BLOCKING_QUEUE q, void** data) { if (q->head == NULL) return LBQ_NO_ELEMENT; *data = q->head->data; return LBQ_SUCCESS; }
int LbqGetItemCount(PLINKED_BLOCKING_QUEUE q) { return q->currentSize; }
PLINKED_BLOCKING_QUEUE_ENTRY LbqDestroyLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE q) { return q->head; }
void LbqSignalQueueShutdown(PLINKED_BLOCKING_QUEUE q) { (void)q; }
void LbqSignalQueueDrain(PLINKED_BLOCKING_QUEUE q) { (void)q; }

// ── 控制連線：記下送出去的輸入 ──
#define MAX_SENT 64
static struct { uint32_t magic; uint8_t channel; uint32_t flags; uint64_t at; bool more; int len; char text[8]; short key; } g_sent[MAX_SENT];
static int g_nSent;
static bool g_inTransit;
bool isControlDataInTransit(void) { return g_inTransit; }
void flushInputOnControlStream(void) { }
int sendInputPacketOnControlStream(unsigned char* data, int length, uint8_t channelId, uint32_t flags, bool moreData) {
    PNV_INPUT_HEADER h = (PNV_INPUT_HEADER)data;
    if (g_nSent < MAX_SENT) {
        g_sent[g_nSent].magic = LE32(h->magic);
        g_sent[g_nSent].channel = channelId;
        g_sent[g_nSent].flags = flags;
        g_sent[g_nSent].at = g_nowMs;
        g_sent[g_nSent].more = moreData;
        g_sent[g_nSent].len = (int)BE32(h->size) - 4;
        memset(g_sent[g_nSent].text, 0, sizeof(g_sent[g_nSent].text));
        if (LE32(h->magic) == UTF8_TEXT_EVENT_MAGIC) {
            memcpy(g_sent[g_nSent].text, ((PNV_UNICODE_PACKET)data)->text, (size_t)(length - (int)sizeof(NV_INPUT_HEADER)));
        }
        else if (LE32(h->magic) == KEY_ACTION_DOWN || LE32(h->magic) == KEY_ACTION_UP) {
            g_sent[g_nSent].key = LE16(((PNV_KEYBOARD_PACKET)data)->keyCode);
        }
    }
    g_nSent++;
    return 0;
}

static int g_fail, g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

// 照順序找下一筆：找到回它的時刻，找不到回 0
static int g_cursor;
static uint64_t nextKey(uint32_t action, short key) {
    if (g_cursor < g_nSent && g_sent[g_cursor].magic == action && g_sent[g_cursor].key == key) {
        CHECK(g_sent[g_cursor].channel == CTRL_CHANNEL_KEYBOARD);
        CHECK(g_sent[g_cursor].flags & ENET_PACKET_FLAG_RELIABLE);
        return g_sent[g_cursor++].at;
    }
    return 0;
}
static uint64_t nextText(const char* text) {
    if (g_cursor < g_nSent && g_sent[g_cursor].magic == UTF8_TEXT_EVENT_MAGIC && strcmp(g_sent[g_cursor].text, text) == 0) {
        CHECK(g_sent[g_cursor].channel == CTRL_CHANNEL_KEYBOARD);
        CHECK(g_sent[g_cursor].flags & ENET_PACKET_FLAG_RELIABLE);
        return g_sent[g_cursor++].at;
    }
    return 0;
}

// 回傳文字送出時距離開始幾毫秒（最後一個字）；順序、字數、內容不對就記失敗
static int run(const char* name, bool sunshine, bool inTransit) {
    static const char text[] = "a\xE4\xB8\xAD\xF0\x9F\x98\x80z";  // 1、3、4、1 位元組的字
    uint64_t start, textAt;
    int i;

    AppVersionQuad[0] = 7; AppVersionQuad[1] = 1; AppVersionQuad[2] = 431; AppVersionQuad[3] = sunshine ? -1 : 0;
    g_nSent = g_cursor = 0;
    g_inTransit = inTransit;
    g_nowMs = 1000;
    initializeInputStream();
    CHECK(startInputStream() == 0);
    CHECK(LiSendKeyboardEvent(0x11, KEY_ACTION_UP, 0) == 0);     // Ctrl 放開
    CHECK(LiSendUtf8TextEvent(text, (unsigned int)strlen(text)) == 0);
    CHECK(LiSendKeyboardEvent(0x0D, KEY_ACTION_DOWN, 0) == 0);   // Enter
    CHECK(LiSendUtf8TextEvent("b", 1) == 0);
    CHECK(LiSendMouseMoveEvent(3, 4) == 0);
    start = g_nowMs;
    g_proc(NULL);

    // GFE 開場另外送一則「開啟震動」，跳過
    while (g_cursor < g_nSent && g_sent[g_cursor].magic == ENABLE_HAPTICS_MAGIC) {
        g_cursor++;
    }
    CHECK(nextKey(KEY_ACTION_UP, 0x11) != 0);
    CHECK(nextText("a") != 0);
    CHECK(nextText("\xE4\xB8\xAD") != 0);
    CHECK(nextText("\xF0\x9F\x98\x80") != 0);
    textAt = nextText("z");
    CHECK(textAt != 0);
    CHECK(g_cursor > 0 && !g_sent[g_cursor - 1].more);           // 最後一個字要馬上送出，不留在佇列
    CHECK(nextKey(KEY_ACTION_DOWN, 0x0D) != 0);
    CHECK(nextText("b") != 0);
    for (i = g_cursor; i < g_nSent; i++) {
        CHECK(g_sent[i].magic == MOUSE_MOVE_REL_MAGIC_GEN5);
    }
    CHECK(g_nSent == g_cursor + 1);
    printf("  %-44s -> first text after %d ms, everything after %d ms\n", name, (int)(textAt - start), (int)(g_nowMs - start));

    stopInputStream();
    destroyInputStream();
    return textAt == 0 ? -1 : (int)(textAt - start);
}

int main(void) {
    int ms;

    ms = run("Sunshine, reliable data always in transit", true, true);
    CHECK(ms == 0);
    CHECK(g_nowMs - 1000 <= 5);   // 兩段文字都不停；只剩滑鼠合併的 1 ms
    ms = run("Sunshine, nothing in transit", true, false);
    CHECK(ms == 0);
    ms = run("GFE, reliable data always in transit", false, true);
    CHECK(ms >= 500 && ms <= 560);
    ms = run("GFE, nothing in transit", false, false);
    CHECK(ms == 50);

    printf("%s: %d checks, %d failed (text input)\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
