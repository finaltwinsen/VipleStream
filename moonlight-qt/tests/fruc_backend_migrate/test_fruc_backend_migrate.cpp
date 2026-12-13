// §NO-DML（2026-12-14）：補幀方式設定轉換（settings/frucbackendmigrate.h）的單元測試。純邏輯，不依賴 Qt／SDL。
// 用 MSVC 直接編（見同目錄 run_tests.ps1）：
//   pwsh moonlight-qt\tests\fruc_backend_migrate\run_tests.ps1
#include "../../app/settings/frucbackendmigrate.h"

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

int main()
{
    using namespace FrucBackendMigrate;

    // 有效值不論渲染器都原樣保留（數值不可位移）
    const int valid[] = { kGeneric, kNvidiaOf, kNcnn, kServerAssist, kServerAssistLl };
    for (int v : valid) {
        CHECK(isValid(v));
        CHECK(migrate(v, false) == v);
        CHECK(migrate(v, true) == v);
    }
    static_assert(kGeneric == 0 && kNvidiaOf == 1 && kRemovedDirectMl == 2 && kNcnn == 3 && kServerAssist == 4 && kServerAssistLl == 5, "values");

    // 2＝已移除的 DirectML：D3D11／自動 → 主機協力；Vulkan 渲染器 → Generic（原本就不吃這個設定）
    CHECK(!isValid(kRemovedDirectMl));
    CHECK(migrate(kRemovedDirectMl, false) == kServerAssist);
    CHECK(migrate(kRemovedDirectMl, true) == kGeneric);

    // 損毀或未來版本的值也轉成有效值
    const int bogus[] = { -1, 6, 7, 100, -2147483647 - 1, 2147483647 };
    for (int v : bogus) {
        CHECK(!isValid(v));
        CHECK(migrate(v, false) == kServerAssist);
        CHECK(migrate(v, true) == kGeneric);
    }

    // 轉換結果一定有效、再轉一次不變（冪等）
    for (int v = -3; v <= 8; v++) {
        for (int vk = 0; vk <= 1; vk++) {
            const int m = migrate(v, vk != 0);
            CHECK(isValid(m));
            CHECK(migrate(m, vk != 0) == m);
        }
    }

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
