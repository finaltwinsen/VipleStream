// §FRUC-RGB-SWAP：兩張 RGB 輪替的規則測試（正常、跳過、重複幀、還原、少送）。
#include "fruc_rgb_swap.h"

#include <cstdio>

using FrucRgbSwap::Roles;
using FrucRgbSwap::State;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static bool validRoles(const Roles& r)
{
    return r.curr >= 0 && r.curr < FrucRgbSwap::kBufferCount
        && r.prev >= 0 && r.prev < FrucRgbSwap::kBufferCount
        && (r.prevStale ? (r.prev == r.curr) : (r.prev != r.curr));
}

static void test_normal()
{
    State s;
    // 第一張還沒有上一張：prev 指自己，不能讀未初始化資料。
    Roles r0 = s.roles();
    CHECK(validRoles(r0));
    CHECK(r0.curr == 0 && r0.prev == 0 && r0.prevStale);
    s.commitChain();

    Roles r1 = s.roles();
    CHECK(validRoles(r1));
    CHECK(r1.curr == 1 && r1.prev == 0 && !r1.prevStale);
    s.commitChain();

    Roles r2 = s.roles();
    CHECK(validRoles(r2));
    CHECK(r2.curr == 0 && r2.prev == 1 && !r2.prevStale);
    s.commitChain();

    Roles r3 = s.roles();
    CHECK(r3.curr == 1 && r3.prev == 0 && !r3.prevStale);
}

static void test_skipped()
{
    State s;
    s.commitChain();  // 正常一張
    Roles before = s.roles();
    s.skipped();      // 節流／尺寸不符：沒有 GPU 寫入也沒有呈現
    s.skipped();
    Roles after = s.roles();
    CHECK(after.curr == before.curr);
    CHECK(after.prev == before.prev);
    CHECK(after.prevStale == before.prevStale);
    CHECK(!after.prevStale && after.prev == 0 && after.curr == 1);

    // 下一張真的跑補幀鏈，仍然用同一張 curr，前一次的 prev 還指上一次真的畫出的畫面。
    s.commitChain();
    Roles next = s.roles();
    CHECK(next.curr == 0 && next.prev == 1 && !next.prevStale);
}

static void test_duplicate_frame()
{
    State s;
    // 重複幀（主機重送上一張，或低信心時 shader 重複這一張／上一張）仍走 Stage 0＋srv_warp，
    // 所以照常輪替；不可以因為內容相同就停在原地。
    for (int i = 0; i < 6; ++i) {
        Roles r = s.roles();
        CHECK(validRoles(r));
        CHECK(r.curr == (i % 2));
        if (i == 0) {
            CHECK(r.prevStale && r.prev == r.curr);
        } else {
            CHECK(!r.prevStale && r.prev == ((i - 1) % 2));
        }
        s.commitChain();
    }
    Roles after = s.roles();
    CHECK(after.curr == 0 && after.prev == 1 && !after.prevStale);
}

static void test_restore()
{
    State s;
    s.commitChain();
    s.commitChain();
    Roles before = s.roles();
    CHECK(before.curr == 0 && before.prev == 1 && !before.prevStale);

    // 最小化／還原：期間沒有補幀，還原後第一張不可拿最小化前（兩張以前）的內容當上一張。
    s.hidden();
    Roles restored = s.roles();
    CHECK(validRoles(restored));
    CHECK(restored.prevStale && restored.curr == before.curr && restored.prev == restored.curr);
    s.commitChain();
    Roles afterRestore = s.roles();
    CHECK(validRoles(afterRestore));
    CHECK(afterRestore.curr == 1 && afterRestore.prev == 0 && !afterRestore.prevStale);

    // 停補／直接顯示真幀同理：不輪替，但標記 stale，恢復的第一張重複自己。
    s.directDisplay();
    Roles direct = s.roles();
    CHECK(direct.prevStale && direct.curr == 1 && direct.prev == direct.curr);
    s.directDisplay();
    Roles direct2 = s.roles();
    CHECK(direct2.curr == 1 && direct2.prevStale);
    s.commitChain();
    Roles resumed = s.roles();
    CHECK(resumed.curr == 0 && resumed.prev == 1 && !resumed.prevStale);
}

static void test_skip_interp_still_rotates()
{
    State s;
    // 佇列墊高少送一張補幀：真幀與 Stage 0 照跑，只是不送 interp；仍算完成一次補幀鏈。
    for (int i = 0; i < 5; ++i) {
        Roles r = s.roles();
        CHECK(validRoles(r));
        s.commitChain();
        Roles n = s.roles();
        CHECK(validRoles(n));
        CHECK(n.curr == 1 - r.curr);
        CHECK(n.prev == r.curr && !n.prevStale);
    }
}

static void test_reset()
{
    State s;
    s.commitChain();
    s.commitChain();
    s.directDisplay();
    s.reset();
    Roles r = s.roles();
    CHECK(r.curr == 0 && r.prev == 0 && r.prevStale);
}

int main()
{
    test_normal();
    test_skipped();
    test_duplicate_frame();
    test_restore();
    test_skip_interp_still_rotates();
    test_reset();
    std::printf("fruc_rgb_swap: %d checks, %d failures - %s\n",
                g_checks, g_failures, g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
