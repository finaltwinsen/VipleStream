// T42：不依賴 Qt 的 xrstatuslogic.h 純邏輯單元測試（版面位置、兩眼可見、resolveMode 常駐規則、stale 標記、隱藏原因）。
#include "streaming/xr/xrstatuslogic.h"

#include <cmath>
#include <cstdio>

using namespace xrstatus;

static int g_Fail = 0;
static int g_Checks = 0;
#define CHECK(c) \
    do { \
        ++g_Checks; \
        if (!(c)) { \
            std::printf("FAIL line %d: %s\n", __LINE__, #c); \
            ++g_Fail; \
        } \
    } while (0)

static void testPlacement()
{
    // 水平正中、深度固定 1.5~2.0 m、中心俯角 12~15 度
    CHECK(kPosX == 0.0f);
    CHECK(kPosZ <= -1.5f && kPosZ >= -2.0f);
    const double dist = -static_cast<double>(kPosZ);
    const double pitchDeg = std::atan2(-static_cast<double>(kPosY), dist) * 180.0 / 3.141592653589793;
    CHECK(pitchDeg >= 12.0 && pitchDeg <= 15.0);
    // 上緣不擋正中央（至少低於中心 5 度）
    const double topPitchDeg = std::atan2(-(static_cast<double>(kPosY) + static_cast<double>(kHeightM) * 0.5), dist) * 180.0 / 3.141592653589793;
    CHECK(topPitchDeg >= 5.0);

    // 兩眼都看得到且在視野中下方
    const float fov[4] = {-1.0f, 1.0f, 1.0f, -1.0f};
    const float leftEye[3] = {-0.032f, 0.0f, 0.0f};
    const float rightEye[3] = {0.032f, 0.0f, 0.0f};
    const float unit[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float cL[4][2], cR[4][2];
    CHECK(projectPanel(fov, leftEye, unit, 2000, 2000, cL));
    CHECK(projectPanel(fov, rightEye, unit, 2000, 2000, cR));
    for (int i = 0; i < 4; ++i) {
        CHECK(cL[i][0] > 0.0f && cL[i][0] < 2000.0f && cL[i][1] > 1000.0f && cL[i][1] < 2000.0f);
        CHECK(cR[i][0] > 0.0f && cR[i][0] < 2000.0f && cR[i][1] > 1000.0f && cR[i][1] < 2000.0f);
    }
}

static void testResolveMode()
{
    CHECK(resolveMode("on", false) == Mode::Always);
    CHECK(resolveMode("on", true) == Mode::Always);
    CHECK(resolveMode("auto", true) == Mode::Always);
    CHECK(resolveMode("", true) == Mode::Always);
    CHECK(resolveMode("auto", false) == Mode::Auto);
    CHECK(resolveMode("", false) == Mode::Auto);
    CHECK(resolveMode("off", false) == Mode::Off);
    CHECK(resolveMode("off", true) == Mode::Off);
}

static void testVisibilityAndReasons()
{
    Visibility v(Mode::Always);
    CHECK(v.tick(1000, false, false, 0));
    CHECK(v.wantVisible() && v.hideReason() == HideReason::Shown);
    // 暫時 blocked 時 wantVisible 仍為真（貼圖照常預先上傳，解除同一格就顯示）
    CHECK(!v.tick(1000, true, true, 0));
    CHECK(v.wantVisible() && v.hideReason() == HideReason::Blocked);
    CHECK(v.tick(1000, true, false, 0));
    CHECK(v.hideReason() == HideReason::Shown);

    // 手動收起後回報 ManualHidden
    CHECK(!v.toggle());
    CHECK(!v.tick(1000, true, false, 0));
    CHECK(!v.wantVisible() && v.hideReason() == HideReason::ManualHidden);

    Visibility autoV(Mode::Auto);
    CHECK(!autoV.tick(100, false, false, 0));
    CHECK(autoV.hideReason() == HideReason::AutoWaitingGame);
    CHECK(autoV.tick(100, true, false, 0));
    CHECK(autoV.hideReason() == HideReason::Shown);
    CHECK(!autoV.tick(15000, true, false, 0));
    CHECK(autoV.hideReason() == HideReason::AutoExpired);

    Visibility offV(Mode::Off);
    CHECK(!offV.tick(100, true, false, 0));
    CHECK(offV.hideReason() == HideReason::ModeOff);
}

static void testStaleLog()
{
    State s;
    std::snprintf(s.codec, sizeof(s.codec), "AV1");
    s.streamHz = 144;
    s.shownFps = 144;
    CHECK(logFields(s).find("stale=1") == std::string::npos);
    s.stale = true;
    CHECK(logFields(s).find("stale=1") != std::string::npos);
}

static State videoState(int streamHz, bool halfRate = false)
{
    State s;
    std::snprintf(s.codec, sizeof(s.codec), "HEVC");
    s.streamHz = streamHz;
    s.halfRate = halfRate;
    return s;
}

static void testStreamRate()
{
    // 開場第一筆立刻採用，即使量到的和開場值不同
    {
        StreamRate r;
        CHECK(r.update(143.2f, 1, 144) == 144);
        StreamRate first;
        CHECK(first.update(90.0f, 1, 144) == 90);
    }
    // 144 中間插一次 72（漏一格量成一半）：維持 144，不觸發影像類的變更
    {
        StreamRate r;
        ChangeTracker t;
        State s = videoState(r.update(144.0f, 1, 144));
        CHECK(s.streamHz == 144);
        CHECK(t.update(s) == 0);
        s.streamHz = r.update(72.0f, 1, 144);
        CHECK(s.streamHz == 144);
        CHECK(t.update(s) == 0);
        s.streamHz = r.update(144.0f, 1, 144);
        CHECK(s.streamHz == 144);
        CHECK(t.update(s) == 0);
    }
    // 連續兩次 90 才換成 90；中間跳回 144 就不算連續
    {
        StreamRate r;
        ChangeTracker t;
        State s = videoState(r.update(144.0f, 1, 144));
        CHECK(t.update(s) == 0);
        s.streamHz = r.update(90.0f, 1, 144);
        CHECK(s.streamHz == 144 && t.update(s) == 0);
        s.streamHz = r.update(144.0f, 1, 144);
        CHECK(s.streamHz == 144 && t.update(s) == 0);
        s.streamHz = r.update(90.0f, 1, 144);
        CHECK(s.streamHz == 144 && t.update(s) == 0);
        s.streamHz = r.update(90.0f, 1, 144);
        CHECK(s.streamHz == 90);
        CHECK(t.update(s) == (1u << kRowVideo));
        CHECK(t.update(s) == 0);
    }
    // x.div 1→2（真的切半速）立刻生效，不等第二次取樣
    {
        StreamRate r;
        ChangeTracker t;
        State s = videoState(r.update(144.0f, 1, 144));
        CHECK(s.streamHz == 144 && t.update(s) == 0);
        s.halfRate = true;
        s.streamHz = r.update(144.0f, 2, 144);
        CHECK(s.streamHz == 72);
        CHECK(t.update(s) == (1u << kRowVideo));
        CHECK(t.update(s) == 0);
        // 之後同一個 72 不會被當成新的更新率再等一次
        s.streamHz = r.update(144.0f, 2, 144);
        CHECK(s.streamHz == 72 && t.update(s) == 0);
    }
}

int main()
{
    testPlacement();
    testResolveMode();
    testVisibilityAndReasons();
    testStaleLog();
    testStreamRate();
    std::printf("%s: %d checks, %d failure(s)\n", g_Fail ? "FAILED" : "PASSED", g_Checks, g_Fail);
    return g_Fail ? 1 : 0;
}
