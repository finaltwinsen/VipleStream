// §XR-APPKEY（2026-12-13）單元測試：給定環境變數 → 要不要設 STEAMVR_APPKEY、拿掉 SteamAppId（app/backend/xrappkeyenv.h）。
// 不連 Qt、OpenXR。向量取自頭盔實測（temp/frame_launch/xrinst/env_a1.txt：非 Steam 捷徑「VipleStream」）。
#include "backend/xrappkeyenv.h"

#include <cstdio>
#include <string>

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        ++g_Checks;                                                        \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

using xrappkey::Outcome;
using xrappkey::plan;

int main()
{
    const char* kGameId = "10171046121095299072";  // 非 Steam 捷徑：高 32 位元 2368131215、種類 2
    const char* kAppId = "2368131215";             // Steam 給捷徑的 SteamAppId（大於 24 位元）

    // 頭盔實際情況：換
    {
        const auto p = plan(kAppId, kGameId, nullptr);
        CHECK(p.outcome == Outcome::Applied, "outcome=%s", xrappkey::outcomeName(p.outcome));
        CHECK(p.key == "steam.app.2368131215", "key=%s", p.key.c_str());
        CHECK(xrappkey::describe(p) == "set=steam.app.2368131215 stripped=SteamAppId", "describe=%s", xrappkey::describe(p).c_str());
    }
    // STEAMVR_APPKEY 設成空字串＝沒設
    CHECK(plan(kAppId, kGameId, "").outcome == Outcome::Applied, "empty STEAMVR_APPKEY counts as unset");
    // 已經有 STEAMVR_APPKEY（從套用過的 GUI 繼承，或 SteamVR 自己啟動）：不動
    {
        const auto p = plan(nullptr, kGameId, "steam.app.2368131215");
        CHECK(p.outcome == Outcome::AlreadySet, "outcome=%s", xrappkey::outcomeName(p.outcome));
        CHECK(p.key == "steam.app.2368131215", "key=%s", p.key.c_str());
        CHECK(!p.apply(), "already set: nothing to apply");
    }
    CHECK(plan(kAppId, kGameId, "steam.app.1").outcome == Outcome::AlreadySet, "existing key wins even with SteamAppId");
    // 沒有 SteamAppId（不是從 Steam 啟動）：不動
    CHECK(plan(nullptr, kGameId, nullptr).outcome == Outcome::NoSteamAppId, "no SteamAppId");
    CHECK(plan("", kGameId, nullptr).outcome == Outcome::NoSteamAppId, "empty SteamAppId");
    CHECK(plan(nullptr, nullptr, nullptr).outcome == Outcome::NoSteamAppId, "nothing set");
    // 關閉：不管環境
    CHECK(plan(kAppId, kGameId, nullptr, true).outcome == Outcome::Disabled, "disabled");
    CHECK(plan(nullptr, nullptr, "steam.app.1", true).outcome == Outcome::Disabled, "disabled wins over already-set");
    // 只有 SteamAppId（Steam 上的正式程式、沒有 SteamGameId）：用 appid
    {
        const auto p = plan("250820", nullptr, nullptr);
        CHECK(p.outcome == Outcome::Applied && p.key == "steam.app.250820", "outcome=%s key=%s", xrappkey::outcomeName(p.outcome),
              p.key.c_str());
    }
    // 算不出 key：SteamAppId 不是數字、或超過 24 位元又沒有 SteamGameId（捷徑的 id 只能從 SteamGameId 算）
    CHECK(plan("abc", nullptr, nullptr).outcome == Outcome::NoKey, "non-numeric SteamAppId");
    CHECK(plan(kAppId, nullptr, nullptr).outcome == Outcome::NoKey, "shortcut id without SteamGameId");
    CHECK(plan("0", nullptr, nullptr).outcome == Outcome::NoKey, "zero SteamAppId");
    // SteamGameId 是 Steam 正式程式（種類 0）
    {
        const auto p = plan("250820", "250820", nullptr);
        CHECK(p.outcome == Outcome::Applied && p.key == "steam.app.250820", "key=%s", p.key.c_str());
    }
    // 沒套用時的 log
    CHECK(xrappkey::describe(plan(nullptr, nullptr, nullptr)) == "not applied (no-SteamAppId)", "describe no-SteamAppId");
    CHECK(xrappkey::describe(plan(nullptr, nullptr, "steam.app.9")) == "inherited STEAMVR_APPKEY=steam.app.9 (not changed)",
          "describe inherited");

    // argv 的關閉旗標
    {
        char a0[] = "viplestream", a1[] = "stream", a2[] = "--no-xr-appkey", a3[] = "--", a4[] = "host", a5[] = "--no-xr-appkey";
        char* v1[] = {a0, a1, a2, a3, a4};
        CHECK(xrappkey::argvDisables(5, v1), "--no-xr-appkey before --");
        char* v2[] = {a0, a1, a3, a5};
        CHECK(!xrappkey::argvDisables(4, v2), "after -- it is a positional argument");
        char s1[] = "-no-xr-appkey";
        char* v3[] = {a0, s1};
        CHECK(xrappkey::argvDisables(2, v3), "single dash form");
        char s2[] = "--no-xr-appkeyx", s3[] = "no-xr-appkey";
        char* v4[] = {a0, s2, s3};
        CHECK(!xrappkey::argvDisables(3, v4), "prefix and bare word do not match");
        char* v5[] = {a0};
        CHECK(!xrappkey::argvDisables(1, v5), "no arguments");
    }

    std::printf("%d checks, %d failed\n", g_Checks, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
