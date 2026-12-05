// §CTRL-LOCK-ONCE 的測試（Platform.c 那一半）：PltCreatePersistentMutex／PltCreatePersistentConditionVariable
// 建出來的鎖能用，而且不算進 activeMutexes／activeCondVars。debug 建置（LC_DEBUG）的 cleanupPlatform 會斷言
// 這兩個數是 0；只建一次、不刪的鎖若用一般的 PltCreateMutex 建，每一場結束都會在那裡中止。
//
// 直接把真的 Platform.c 含進來（讀得到它的 static 計數），以 LC_DEBUG 編譯，最後真的呼叫 cleanupPlatform。
// Windows 的 LC_ASSERT 是 _ASSERTE：這裡換成計數（crtdbg.h 只在沒定義時才定義它）；其他平台是 assert，
// 斷言不成立會直接中止，測試一樣會失敗。
static int g_assertFails;
#ifdef _WIN32
#define _ASSERTE(x) ((x) ? (void)0 : (void)(g_assertFails++))
#endif
#include "Platform.c"

#include <stdio.h>

// cleanupPlatform／initializePlatform 用到、這個測試不需要真的做的部分
void enterLowLatencyMode(void) {}
void exitLowLatencyMode(void) {}
int initializePlatformSockets(void) { return 0; }
void cleanupPlatformSockets(void) {}
int enet_initialize(void) { return 0; }
void enet_deinitialize(void) {}

static int g_fail, g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

int main(void) {
    static PLT_MUTEX keepMutex;
    static PLT_COND keepCond;
    PLT_MUTEX plainMutex;
    PLT_COND plainCond;
    int session;

    CHECK(activeMutexes == 0);
    CHECK(activeCondVars == 0);

    // 只建一次、不刪的那一組：建完計數不變，鎖可以上
    CHECK(PltCreatePersistentMutex(&keepMutex) == 0);
    CHECK(PltCreatePersistentConditionVariable(&keepCond, &keepMutex) == 0);
    CHECK(activeMutexes == 0);
    CHECK(activeCondVars == 0);

    for (session = 0; session < 3; session++) {
        // 一場裡面照常建、刪的鎖：計數加一再減一
        CHECK(PltCreateMutex(&plainMutex) == 0);
        CHECK(PltCreateConditionVariable(&plainCond, &plainMutex) == 0);
        CHECK(activeMutexes == 1);
        CHECK(activeCondVars == 1);

        PltLockMutex(&keepMutex);
        PltSignalConditionVariable(&keepCond);
        PltUnlockMutex(&keepMutex);

        PltDeleteConditionVariable(&plainCond);
        PltDeleteMutex(&plainMutex);

        // 場次收掉、cleanupPlatform 斷言的那一刻
        CHECK(activeMutexes == 0);
        CHECK(activeCondVars == 0);

        cleanupPlatform();
        CHECK(g_assertFails == 0);

        // 收掉之後晚到的人還上得了鎖
        PltLockMutex(&keepMutex);
        PltUnlockMutex(&keepMutex);
    }

    // 對照：用一般的 PltCreateMutex 建了不刪，計數就留著（cleanupPlatform 的斷言會失敗）
    CHECK(PltCreateMutex(&plainMutex) == 0);
    CHECK(activeMutexes == 1);
#ifdef _WIN32
    cleanupPlatform();
    CHECK(g_assertFails == 1);
#endif
    PltDeleteMutex(&plainMutex);
    CHECK(activeMutexes == 0);

    printf("%s: %d checks, %d failed\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
