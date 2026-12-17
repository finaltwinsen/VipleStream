// §VR-COMPAT-RETRY：主機回代碼 26 之後自動重開的純邏輯單元測試（不連 Qt）。
// 測 backend/vrcompatretry.h：使用者每點一次遊戲最多自動重開一次；自動重開的那一次又回 26 就顯示錯誤；
// 使用者再點一次遊戲時重新給一次機會。記號字串是子行程與 VR 介面之間的約定，不能改。
// 建置：見 build.sh
#include "backend/vrcompatretry.h"

#include <cstdio>
#include <cstring>

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        ++g_Checks;                                                    \
        if (!(cond)) {                                                 \
            g_Fail++;                                                  \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
        }                                                              \
    } while (0)

int main()
{
    CHECK(std::strcmp(vrcompatretry::kChildMarker, "VIPLE-VR-COMPAT-NEXT-MODE") == 0);

    // 點了遊戲 → 26 → 自動重開；重開那一次又 26 → 不再重開（顯示錯誤）
    vrcompatretry::Gate g;
    CHECK(!g.used());
    g.userLaunch();
    CHECK(g.take());
    CHECK(g.used());
    CHECK(!g.take());
    CHECK(!g.take());

    // 使用者再點一次遊戲：重新給一次
    g.userLaunch();
    CHECK(!g.used());
    CHECK(g.take());
    CHECK(!g.take());

    // 自動重開的那一次成功了，之後使用者點別款遊戲：一樣只有一次
    vrcompatretry::Gate h;
    h.userLaunch();
    CHECK(h.take());
    h.userLaunch();
    CHECK(h.take());
    CHECK(!h.take());

    std::printf("%s: %d checks, %d failed\n", g_Fail == 0 ? "PASS" : "FAIL", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
