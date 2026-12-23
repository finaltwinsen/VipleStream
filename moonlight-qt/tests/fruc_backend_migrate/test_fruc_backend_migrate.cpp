// 補幀設定搬移（settings/frucbackendmigrate.h）與預設碼率（settings/defaultbitrate.h）的單元測試。純邏輯，不依賴 Qt／SDL。
//   bash moonlight-qt/tests/fruc_backend_migrate/build.sh          （g++）
//   pwsh moonlight-qt\tests\fruc_backend_migrate\run_tests.ps1    （MSVC）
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

// 設定版本 3（2.1.196）算出來的預設碼率，用那一版的程式跑出來抄在這裡。設定檔裡存的就是這些數字，差 1 就認不出來
struct Golden {
    int width, height, fps;
    bool yuv444;
    int off;      // 沒開補幀
    int dual;     // 主機協力兩倍；一般補幀也是這個值
    int triple;   // 三倍
    int passive;  // Vulkan 被動模式：主機送完整幀率
};
static const Golden kGolden[] = {
    { 1280, 720, 30, false, 5000, 3000, 3000, 5000 },
    { 1280, 720, 60, false, 10000, 6000, 6000, 10000 },
    { 1280, 720, 90, false, 12000, 9000, 6000, 12000 },
    { 1280, 720, 120, false, 14000, 12000, 8000, 14000 },
    { 1280, 720, 144, false, 15000, 13000, 9000, 15000 },
    { 1280, 720, 240, false, 20000, 16000, 13000, 20000 },
    { 1920, 1080, 30, false, 10000, 6000, 6000, 10000 },
    { 1920, 1080, 30, true, 20000, 12000, 12000, 20000 },
    { 1920, 1080, 60, false, 20000, 12000, 12000, 20000 },
    { 1920, 1080, 60, true, 40000, 23000, 23000, 40000 },
    { 1920, 1080, 90, false, 24000, 17000, 12000, 24000 },
    { 1920, 1080, 90, true, 49000, 35000, 23000, 49000 },
    { 1920, 1080, 120, false, 28000, 23000, 15000, 28000 },
    { 1920, 1080, 120, true, 57000, 46000, 31000, 57000 },
    { 1920, 1080, 144, false, 31000, 25000, 18000, 31000 },
    { 1920, 1080, 144, true, 62000, 50000, 37000, 62000 },
    { 1920, 1080, 240, false, 40000, 33000, 27000, 40000 },
    { 1920, 1080, 240, true, 80000, 65000, 53000, 80000 },
    { 2560, 1440, 30, false, 20000, 12000, 12000, 20000 },
    { 2560, 1440, 60, false, 40000, 23000, 23000, 40000 },
    { 2560, 1440, 90, false, 49000, 35000, 23000, 49000 },
    { 2560, 1440, 120, false, 57000, 46000, 31000, 57000 },
    { 2560, 1440, 144, false, 62000, 50000, 37000, 62000 },
    { 2560, 1440, 240, false, 80000, 65000, 53000, 80000 },
    { 3440, 1440, 30, false, 26000, 15000, 15000, 26000 },
    { 3440, 1440, 60, false, 51000, 29000, 29000, 51000 },
    { 3440, 1440, 90, false, 62000, 44000, 29000, 62000 },
    { 3440, 1440, 120, false, 72000, 59000, 39000, 72000 },
    { 3440, 1440, 144, false, 79000, 64000, 47000, 79000 },
    { 3440, 1440, 240, false, 102000, 83000, 68000, 102000 },
    { 3840, 2160, 30, false, 40000, 23000, 23000, 40000 },
    { 3840, 2160, 60, false, 80000, 46000, 46000, 80000 },
    { 3840, 2160, 90, false, 98000, 69000, 46000, 98000 },
    { 3840, 2160, 120, false, 113000, 92000, 61000, 113000 },
    { 3840, 2160, 144, false, 124000, 101000, 74000, 124000 },
    { 3840, 2160, 240, false, 160000, 130000, 106000, 160000 },
};

static void testDefaultBitrate()
{
    for (const Golden& g : kGolden) {
        // 新規則：沒開補幀、兩倍、三倍都跟舊版的主機協力一樣，存著的預設值不必換
        CHECK(DefaultBitrate::forSettings(g.width, g.height, g.fps, g.yuv444, false, false) == g.off);
        CHECK(DefaultBitrate::forSettings(g.width, g.height, g.fps, g.yuv444, false, true) == g.off);
        CHECK(DefaultBitrate::forSettings(g.width, g.height, g.fps, g.yuv444, true, false) == g.dual);
        CHECK(DefaultBitrate::forSettings(g.width, g.height, g.fps, g.yuv444, true, true) == g.triple);
        // 被動模式：完整幀率、不多給
        CHECK(DefaultBitrate::forHostFps(g.width, g.height, g.fps, g.yuv444, false) == g.passive);
    }
    // 表以外的解析度、離譜的值
    CHECK(DefaultBitrate::forSettings(320, 200, 60, false, false, false) == 2000);
    CHECK(DefaultBitrate::forSettings(7680, 4320, 60, false, false, false) == 80000);
    CHECK(DefaultBitrate::forSettings(60000, 60000, 60, false, false, false) == 80000);
    CHECK(DefaultBitrate::forSettings(1280, 720, 0, false, false, false) == 500);
    CHECK(DefaultBitrate::forSettings(1280, 720, 1, false, true, true) == 500);
}

static void testRules()
{
    using namespace FrucBackendMigrate;
    for (int v = -3; v <= 100; v++) {
        CHECK(normalizeBackend(v) == (v == 5 ? 5 : 4));
        CHECK(normalizeBackend(normalizeBackend(v)) == normalizeBackend(v));
    }

    //                backend vulkan passive triple
    CHECK(keepTriple(0, false, false, true) == false);  // D3D11 的一般補幀只有兩倍
    CHECK(keepTriple(1, false, false, true) == false);
    CHECK(keepTriple(3, false, false, true) == false);
    CHECK(keepTriple(0, true, false, true) == true);    // Vulkan 內建補幀用得到三倍
    CHECK(keepTriple(0, true, true, true) == false);    // 被動模式不看這個設定
    CHECK(keepTriple(4, false, false, true) == true);
    CHECK(keepTriple(4, true, true, true) == true);     // 主機協力不看被動模式
    CHECK(keepTriple(5, false, false, true) == true);
    CHECK(keepTriple(4, true, false, false) == false);  // 不會自己打開

    CHECK(legacyHostFps(120, true, 0, true, true) == 120);
    CHECK(legacyHostFps(120, true, 0, false, true) == 40);
    CHECK(legacyHostFps(120, false, 0, false, true) == 60);
    CHECK(legacyHostFps(120, false, 4, true, true) == 40);
    CHECK(legacyHostFps(60, false, 4, false, true) == 30);  // 1/3 低於 30 fps 退回兩倍
    CHECK(legacyHostFps(90, false, 4, false, true) == 30);
    CHECK(legacyHostFps(89, false, 4, false, true) == 44);
}

// 引擎 × 渲染器 × 三倍 × 被動 × 碼率是不是預設值，每一種組合都跟「照舊版行為推出來的答案」比
static void testMigrationMatrix()
{
    using namespace FrucBackendMigrate;
    const int backends[] = { 0, 1, 2, 3, 4, 5, 99, -1 };
    enum BitrateCase { OldDefault, NewDefault, FullDefault, Custom, Missing };
    for (const Golden& g : kGolden) {
        for (int backend : backends) {
            for (int bits = 0; bits < 32; bits++) {
                const bool vulkan = bits & 1, triple = bits & 2, passive = bits & 4, interp = bits & 8, follows = bits & 16;
                const bool assist = backend == 4 || backend == 5;
                const bool tripleUsed = triple && (assist || (vulkan && !passive));
                const int oldDefault = !interp ? g.off
                                     : !assist && vulkan && passive ? g.passive
                                     : tripleUsed ? g.triple : g.dual;
                const int newDefault = !interp ? g.off : tripleUsed ? g.triple : g.dual;

                for (int c = OldDefault; c <= Missing; c++) {
                    Stored in;
                    in.width = g.width;
                    in.height = g.height;
                    in.fps = g.fps;
                    in.yuv444 = g.yuv444;
                    in.interpolation = interp;
                    in.vulkanRenderer = vulkan;
                    in.backend = backend;
                    in.passive = passive;
                    in.triple = triple;
                    in.bitrateFollowsDefault = follows;
                    in.bitrateKbps = c == OldDefault ? oldDefault : c == NewDefault ? newDefault : c == FullDefault ? g.off
                                   : c == Custom ? 77777 : 0;

                    const Migrated out = migrate(in);
                    CHECK(out.backend == (backend == 5 ? 5 : 4));
                    CHECK(out.triple == tripleUsed);
                    const bool wasDefault = follows && interp && in.bitrateKbps == oldDefault;
                    CHECK(out.bitrateWasDefault == wasDefault);
                    CHECK(out.bitrateKbps == (wasDefault ? newDefault : in.bitrateKbps));
                    if (follows && c == OldDefault) {
                        // 本來跟著預設值的，搬移之後仍認得出是預設值
                        CHECK(out.bitrateKbps == DefaultBitrate::forSettings(g.width, g.height, g.fps, g.yuv444, interp, out.triple));
                    }

                    // 還沒存檔、下次再搬一次：結果相同（輸入沒變）。存檔之後不會再搬，但降版再升版會：也不能再變
                    Stored again = in;
                    again.backend = out.backend;
                    again.passive = false;
                    again.triple = out.triple;
                    again.bitrateKbps = out.bitrateKbps;
                    const Migrated twice = migrate(again);
                    CHECK(twice.backend == out.backend);
                    CHECK(twice.triple == out.triple);
                    CHECK(twice.bitrateKbps == out.bitrateKbps);
                }
            }
        }
    }

    // 規格裡的例子：1080p120、Vulkan 被動模式的預設值 28 Mbps → 23 Mbps
    Stored in;
    in.width = 1920;
    in.height = 1080;
    in.fps = 120;
    in.interpolation = true;
    in.vulkanRenderer = true;
    in.backend = 0;
    in.passive = true;
    in.triple = true;
    in.bitrateKbps = 28000;
    Migrated out = migrate(in);
    CHECK(out.backend == 4 && !out.triple && out.bitrateKbps == 23000 && out.bitrateWasDefault);
    in.bitrateFollowsDefault = false;  // 使用者拖過滑桿，剛好停在一樣的值
    out = migrate(in);
    CHECK(out.bitrateKbps == 28000 && !out.bitrateWasDefault);
}

int main()
{
    testDefaultBitrate();
    testRules();
    testMigrationMatrix();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
