// §VIPLE-2D-PERF：FrameRecvTable 的單元測試（不依賴 Qt／SDL／FFmpeg）。
// 以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
#include "frame_recv_table.h"

#include <cstdio>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

using FrameRecvTable::kCapacity;
using FrameRecvTable::Table;

int main()
{
    // 正常：收到時間與 pts 都對上才算，算完即消耗，不能重複用在同一張或下一張
    {
        Table t;
        const uint32_t token = t.put(12345, 500000);
        CHECK(token >= 1 && token <= kCapacity);
        CHECK(t.take(token, 12345) == 500000);
        CHECK(t.take(token, 12345) == 0);
        CHECK(t.take(token, 54321) == 0);
    }
    // 查不到（模擬主機／合成畫面沒有收到時間）：回 0，totalMs 維持 -1（n/a）
    {
        Table t;
        CHECK(t.put(777, 0) == 0);
        CHECK(t.take(0, 777) == 0);
        CHECK(FrameRecvTable::totalMs(0, 1000000) < 0.0);
        CHECK(FrameRecvTable::totalMs(999500, 1000000) == 0.5);
        CHECK(FrameRecvTable::totalMs(600000, 500000) < 0.0);  // 時鐘倒退不印負數
    }
    // pts 對不上（例如補幀／重送拿到同一個 token 位置）不能拿別張的時間
    {
        Table t;
        const uint32_t token = t.put(100, 1111);
        CHECK(t.take(token, 101) == 0);
        CHECK(t.take(token, 100) == 1111);
    }
    // 表滿了覆寫最舊的一格：舊 token 失效，新項仍可依 token+pts 取回
    {
        Table t;
        uint32_t first_token = 0;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            const uint32_t tok = t.put(1000 + i, 2000 + i);
            if (i == 0) first_token = tok;
        }
        CHECK(first_token == 1);
        const uint32_t newest = t.put(9999, 8888);
        CHECK(newest == 1);  // 環狀覆寫最舊槽
        CHECK(t.take(first_token, 1000) == 0);  // 舊的 pts 對不上新項
        CHECK(t.take(newest, 9999) == 8888);
        // 第 2 格還在
        CHECK(t.take(2, 1001) == 2001);
    }
    // clear 之後全部查不到
    {
        Table t;
        const uint32_t token = t.put(42, 4242);
        t.clear();
        CHECK(t.take(token, 42) == 0);
    }
    // 0 的收到時間不佔用槽位，也不擠掉已記錄的幀
    {
        Table t;
        const uint32_t token = t.put(55, 5555);
        CHECK(t.put(56, 0) == 0);
        CHECK(t.take(token, 55) == 5555);
    }
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
