// §HOST-ASLEEP 單元測試（不連 Qt）：backend/pointeractivitygate.h——雷射抖動、漂移不算輸入，真的移動才算
#include "backend/pointeractivitygate.h"

#include <cmath>
#include <cstdio>

static int s_Fail = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL line %d: %s\n", __LINE__, #cond); s_Fail++; } } while (0)

int main()
{
    // 放在桌上：每張（11 ms）在 ±12 px 內抖，十分鐘都不能算
    {
        PointerActivityGate g;
        int hits = 0;
        for (int i = 0; i < 54000; i++) {
            hits += g.moved(600 + 12 * std::sin(i * 1.7), 400 + 12 * std::cos(i * 2.3), i * 11) ? 1 : 0;
        }
        CHECK(hits == 0);
    }
    // 零漂：每秒 20 px 慢慢走，走過整個面板也不算
    {
        PointerActivityGate g;
        int hits = 0;
        for (int i = 0; i < 5000; i++) {
            hits += g.moved(i * 11 * 0.020, 400, i * 11) ? 1 : 0;
        }
        CHECK(hits == 0);
    }
    // 手在動：0.3 秒移 120 px
    {
        PointerActivityGate g;
        int hits = 0;
        for (int i = 0; i < 28; i++) {
            hits += g.moved(100 + i * 4.3, 400, i * 11) ? 1 : 0;
        }
        CHECK(hits >= 1);
    }
    // 雷射離開面板再回到另一個位置、追蹤遺失後跳到別處：都只是新的起點
    {
        PointerActivityGate g;
        CHECK(!g.moved(100, 100, 0));
        CHECK(!g.moved(101, 100, 11));
        CHECK(!g.moved(900, 700, 2000));
        CHECK(!g.moved(100, 100, 2011));
        CHECK(!g.moved(102, 100, 2022));
        CHECK(g.moved(160, 100, 2033));
    }
    std::printf("pointer gate: %s\n", s_Fail == 0 ? "PASS" : "FAIL");
    return s_Fail == 0 ? 0 : 1;
}
