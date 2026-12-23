// §LAUNCH-CONNECT-RETRY：/launch、/resume 連線失敗時要不要自動再試（launchconnectretry.h）
#include "backend/launchconnectretry.h"

#include <cstdio>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

int main()
{
    using namespace LaunchConnectRetry;

    // LD-020 模式 A：交握之前就很快失敗
    CHECK(nextDelayMs(0, {false, true, 300}) == 400);
    CHECK(nextDelayMs(1, {false, true, 300}) == 1200);
    CHECK(nextDelayMs(2, {false, true, 300}) == -1);
    // 請求可能已經到主機：絕對不可重送
    CHECK(nextDelayMs(0, {true, true, 10}) == -1);
    // HTTP 狀態、憑證不符、逾時、使用者中止
    CHECK(nextDelayMs(0, {false, false, 10}) == -1);
    // 等很久才失敗＝主機沒回應
    CHECK(nextDelayMs(0, {false, true, kFastFailMs}) == -1);
    CHECK(nextDelayMs(0, {false, true, kFastFailMs - 1}) == 400);
    CHECK(nextDelayMs(-1, {false, true, 10}) == -1);

    std::printf("launch_connect_retry: %d failures\n", g_failures);
    return g_failures;
}
