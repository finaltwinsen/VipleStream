// 排空解碼器錯誤追蹤（playerdrain.h）的單元測試，只用標準函式庫。
#include "streaming/player/playerdrain.h"

#include <cstdio>

using namespace playerdrain;

namespace {

int g_Failed = 0;
int g_Checks = 0;

#define CHECK(cond) \
    do { \
        g_Checks++; \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_Failed++; \
        } \
    } while (0)

void testSendError()
{
    Tracker t;
    CHECK(t.onSendError() == Action::TreatAsEof);
    CHECK(t.errors == 1);
    CHECK(t.reportedErrors() == 1);
}

void testReceiveErrors()
{
    Tracker t;
    for (int i = 1; i < kMaxDrainRetries; i++) {
        CHECK(t.onReceiveError() == Action::Retry);
        CHECK(t.errors == i);
    }
    CHECK(t.onReceiveError() == Action::TreatAsEof);
    CHECK(t.errors == kMaxDrainRetries);
    CHECK(t.reportedErrors() == kMaxDrainRetries);
}

void testErrorsDoNotResetOnFrame()
{
    Tracker t;
    for (int i = 0; i < 3; i++) {
        CHECK(t.onReceiveError() == Action::Retry);
    }
    t.onFrame();
    for (int i = 0; i < kMaxDrainRetries - 4; i++) {
        CHECK(t.onReceiveError() == Action::Retry);
    }
    CHECK(t.errors == kMaxDrainRetries - 1);
    CHECK(t.onReceiveError() == Action::TreatAsEof);
    CHECK(t.errors == kMaxDrainRetries);
    CHECK(t.reportedErrors() == kMaxDrainRetries);
}

void testEagainRun()
{
    Tracker t;
    for (int i = 1; i < kMaxDrainRetries; i++) {
        CHECK(t.onEagain() == Action::Retry);
    }
    CHECK(t.onEagain() == Action::TreatAsEof);
    CHECK(t.errors == 0);
    CHECK(t.eagainRun == kMaxDrainRetries);
    CHECK(t.reportedErrors() == kMaxDrainRetries);

    Tracker t2;
    for (int i = 0; i < kMaxDrainRetries - 1; i++) {
        CHECK(t2.onEagain() == Action::Retry);
    }
    t2.onFrame();
    CHECK(t2.eagainRun == 0);
    for (int i = 1; i < kMaxDrainRetries; i++) {
        CHECK(t2.onEagain() == Action::Retry);
    }
    CHECK(t2.onEagain() == Action::TreatAsEof);
}

void testReportedErrorsPrefersRealErrors()
{
    Tracker t;
    CHECK(t.onReceiveError() == Action::Retry);
    CHECK(t.onReceiveError() == Action::Retry);
    for (int i = 1; i < kMaxDrainRetries; i++) {
        CHECK(t.onEagain() == Action::Retry);
    }
    CHECK(t.onEagain() == Action::TreatAsEof);
    CHECK(t.reportedErrors() == 2);
}

}  // namespace

int main()
{
    testSendError();
    testReceiveErrors();
    testErrorsDoNotResetOnFrame();
    testEagainRun();
    testReportedErrorsPrefersRealErrors();
    std::printf("drain_test: %d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
