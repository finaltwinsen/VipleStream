// §DEC-ABANDON-EXIT：streaming/video/decabandonpolicy.h 單元測試。
#include "streaming/video/decabandonpolicy.h"

#include <cstdio>

namespace {

int g_Passed = 0;
int g_Failed = 0;

void check(bool cond, const char* expr, int line)
{
    if (cond) {
        g_Passed++;
    }
    else {
        g_Failed++;
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

}  // namespace

int main()
{
    using DecAbandonPolicy::PacerTeardownAction;
    using DecAbandonPolicy::ProcessExitAction;
    using DecAbandonPolicy::decidePacerTeardown;
    using DecAbandonPolicy::decideProcessExit;
    using DecAbandonPolicy::shouldSkipTeardown;

    // Pacer 拆解決策（全部 4 種組合）
    CHECK(decidePacerTeardown(false, false) == PacerTeardownAction::NormalDelete);
    CHECK(decidePacerTeardown(false, true) == PacerTeardownAction::NormalDelete);
    CHECK(decidePacerTeardown(true, false) == PacerTeardownAction::StopWithTimeoutAndLeak);
    CHECK(decidePacerTeardown(true, true) == PacerTeardownAction::DetachAndLeak);

    // 行程離開決策
    CHECK(decideProcessExit(0, false) == ProcessExitAction::NormalReturn);
    CHECK(decideProcessExit(0, true) == ProcessExitAction::NormalReturn);
    CHECK(decideProcessExit(1, false) == ProcessExitAction::FastExit);
    CHECK(decideProcessExit(1, true) == ProcessExitAction::TerminateSelf);
    CHECK(decideProcessExit(3, false) == ProcessExitAction::FastExit);
    CHECK(decideProcessExit(3, true) == ProcessExitAction::TerminateSelf);

    // 是否跳過解構
    CHECK(!shouldSkipTeardown(ProcessExitAction::NormalReturn));
    CHECK(shouldSkipTeardown(ProcessExitAction::FastExit));
    CHECK(shouldSkipTeardown(ProcessExitAction::TerminateSelf));

    // Pacer 放生停止逾時範圍
    CHECK(DecAbandonPolicy::kPacerAbandonStopTimeoutMs > 0);
    CHECK(DecAbandonPolicy::kPacerAbandonStopTimeoutMs <= 2000);

    std::printf("dec_abandon_policy: %d passed, %d failed\n", g_Passed, g_Failed);
    return g_Failed == 0 ? 0 : 1;
}
