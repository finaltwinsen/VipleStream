// §FRUC-SESSION 最小化時跳過呈現的狀態判斷單元測試（不依賴 Qt／SDL）。
// 以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
#include "present_skip.h"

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

using PresentSkip::Change;
using PresentSkip::Gate;

int main()
{
    Gate g;
    CHECK(g.observe(false) == Change::Unchanged);
    CHECK(!g.hidden());
    CHECK(g.observe(false) == Change::Unchanged);
    // 第一次最小化：通知渲染器重設補幀狀態，之後每一張都維持跳過
    CHECK(g.observe(true) == Change::Hidden);
    CHECK(g.hidden());
    CHECK(g.observe(true) == Change::Unchanged);
    CHECK(g.observe(true) == Change::Unchanged);
    // 還原：只通知一次，下一張恢復正常呈現
    CHECK(g.observe(false) == Change::Visible);
    CHECK(!g.hidden());
    CHECK(g.observe(false) == Change::Unchanged);
    // 再縮小一次仍會重新通知
    CHECK(g.observe(true) == Change::Hidden);
    g.reset();
    CHECK(!g.hidden());
    // 統計：只有跳過呈現的渲染器在最小化時不算呈現；沒跳過的照舊算
    CHECK(!PresentSkip::countsAsPresented(true, true));
    CHECK(PresentSkip::countsAsPresented(false, true));
    CHECK(PresentSkip::countsAsPresented(true, false));
    CHECK(PresentSkip::countsAsPresented(false, false));
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
