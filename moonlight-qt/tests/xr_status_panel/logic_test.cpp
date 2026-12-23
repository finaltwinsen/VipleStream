// T42：不依賴 Qt 的 xrstatuslogic.h 純邏輯單元測試（版面位置、兩眼可見、resolveMode 常駐規則、stale 標記、隱藏原因）。
// app 內引入這個標頭時 Qt 的巨集已經存在：照樣定義，名稱撞到就在這裡先編不過
#define signals public
#define slots
#define emit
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

static CauseSignals goodSignals()
{
    CauseSignals s;
    s.valid = true;
    s.streamHz = 144;
    s.shownFps = 144;
    s.receivedFps = 144;
    s.hostSuppliedFps = 144;
    s.hostMs = 5;
    s.rttMs = 18;
    s.decodeMs = 2;
    s.renderMs = 2;
    return s;
}

static void testCauseClassify()
{
    // 正常：沒有原因
    CHECK(classifyCause(CauseSignals()) == Cause::Normal);
    CHECK(classifyCause(goodSignals()) == Cause::Normal);
    // 資料不夠、主機供幀／顯示張數都不知道：分不出來就不猜
    {
        CauseSignals s = goodSignals();
        s.valid = false;
        s.receivedFps = s.shownFps = s.hostSuppliedFps = 0;
        CHECK(classifyCause(s) == Cause::Normal);
        s = goodSignals();
        s.receivedFps = s.shownFps = s.hostSuppliedFps = -1;
        CHECK(classifyCause(s) == Cause::Normal);
    }

    // T57：144 Hz 順暢場次就常見的五種值，都不可以亂報
    {
        // 補包每 10 秒幾十次：成功補回、畫面沒事
        CauseSignals s = goodSignals();
        s.repaired10s = 40;
        CHECK(classifyCause(s) == Cause::Normal);
        s.repaired10s = 90;
        CHECK(classifyCause(s) == Cause::Normal);
    }
    {
        // 解碼／合成 p50 5～8 ms：管線化，單張超過一格不代表趕不上
        CauseSignals s = goodSignals();
        s.decodeMs = 8;
        s.renderMs = 8;
        CHECK(classifyCause(s) == Cause::Normal);
    }
    {
        // 主機擷取＋編碼 10～20 ms：同樣是管線
        CauseSignals s = goodSignals();
        s.hostMs = 20;
        CHECK(classifyCause(s) == Cause::Normal);
    }
    {
        // 15 秒 8 格重複（0.4%）：正常場次就有
        CauseSignals s = goodSignals();
        s.hostMissedSlots = 3;
        s.networkSlots = 3;
        s.headsetSlots = 2;
        CHECK(classifyCause(s) == Cause::Normal);
    }
    {
        // 穩定的 80 ms（甚至更高）往返時間：外網常見，不代表不穩
        CauseSignals s = goodSignals();
        s.rttMs = 80;
        CHECK(classifyCause(s) == Cause::Normal);
        s.rttMs = 180;
        CHECK(classifyCause(s) == Cause::Normal);
    }
    // 已經不順時，補包次數與 RTT 也只放進 log，不能單獨當證據
    {
        CauseSignals s = goodSignals();
        s.shownFps = 130;  // 低於 144 的 93%
        s.repaired10s = 80;
        s.rttMs = 150;
        CHECK(classifyCause(s) == Cause::Normal);
    }

    // 目標 fps 用除過分頻的值；重複格門檻用顯示更新率的 15 秒總格數（半速時仍是顯示格）
    {
        CauseSignals s = goodSignals();
        s.streamHz = 72;
        s.panelHz = 144;
        s.shownFps = s.receivedFps = s.hostSuppliedFps = 70;  // 72 的 97%，不算低
        s.hostMs = 10;
        s.decodeMs = 5;
        s.renderMs = 5;
        s.networkSlots = 43;  // 144 Hz 15 秒 2160 格的 2% 是 43.2：還沒超過
        CHECK(classifyCause(s) == Cause::Normal);
        s.networkSlots = 44;  // 超過 2%，而且網路佔全部重複格
        CHECK(classifyCause(s) == Cause::LinkBad);
    }

    // 真的不順：主機沒有出幀
    {
        CauseSignals s = goodSignals();
        s.shownFps = s.receivedFps = s.hostSuppliedFps = 0;
        CHECK(classifyCause(s) == Cause::HostNoFrames);
    }
    // 真的不順：主機跟不上（重複格多數、供幀低、主機時間超標）
    {
        CauseSignals s = goodSignals();
        s.shownFps = s.receivedFps = s.hostSuppliedFps = 96;
        CHECK(classifyCause(s) == Cause::HostSlow);
        s = goodSignals();
        s.hostMissedSlots = 50;  // 15 秒超過 2%，主機佔全部重複格
        CHECK(classifyCause(s) == Cause::HostSlow);
        s = goodSignals();
        s.shownFps = 96;
        s.hostMs = 25;  // 不順成立，只有主機時間超標（25 > 20 ms）
        CHECK(classifyCause(s) == Cause::HostSlow);
    }
    // 真的不順：線路（掉幀、重複格多數）
    {
        CauseSignals s = goodSignals();
        s.dropped10s = 10;  // 144 Hz 的門檻是 7 張
        CHECK(classifyCause(s) == Cause::LinkBad);
        s = goodSignals();
        s.networkSlots = 50;
        CHECK(classifyCause(s) == Cause::LinkBad);
    }
    // 真的不順：頭盔（重複格多數、補幀暫停、解碼／合成超時）
    {
        CauseSignals s = goodSignals();
        s.headsetSlots = 50;
        CHECK(classifyCause(s) == Cause::HeadsetSlow);
        s = goodSignals();
        s.synthPaused = true;
        CHECK(classifyCause(s) == Cause::HeadsetSlow);
        s = goodSignals();
        s.shownFps = 96;
        s.decodeMs = 25;  // > max(2 格, 20 ms)
        CHECK(classifyCause(s) == Cause::HeadsetSlow);
        s = goodSignals();
        s.shownFps = 96;
        s.renderMs = 25;
        CHECK(classifyCause(s) == Cause::HeadsetSlow);
        s = goodSignals();
        s.shownFps = 96;
        s.headsetLate = true;
        CHECK(classifyCause(s) == Cause::HeadsetSlow);
    }

    // 頭盔過載、runtime 把更新率砍半：影像全部收到、只換上一半，沒有重複格、解碼與合成都沒超時
    {
        CauseSignals s = goodSignals();
        s.streamHz = 72;
        s.panelHz = 144;
        s.receivedFps = 72;
        s.shownFps = 36;
        s.renderMs = 24;
        CHECK(classifyCause(s) == Cause::HeadsetSlow);
        s.shownFps = 66;  // 只少一點：網路把兩張擠在一起也會這樣，不猜
        CHECK(classifyCause(s) == Cause::Normal);
        s.shownFps = 36;
        s.receivedFps = 36;  // 收到的本來就少：不是頭盔
        CHECK(classifyCause(s) != Cause::HeadsetSlow);
        s.receivedFps = 72;
        s.hostMissedSlots = s.networkSlots = 30;  // 主機與網路的重複格也多：影像擠在一起才到，不猜
        CHECK(classifyCause(s) == Cause::Normal);
        s.hostMissedSlots = s.networkSlots = 0;
        s.dropped10s = 10;  // 有更直接的線索就用它
        CHECK(classifyCause(s) == Cause::LinkBad);
    }

    // 分不出重複格多數（平手）又沒有輔助訊號：不猜
    {
        CauseSignals s = goodSignals();
        s.hostMissedSlots = 30;
        s.networkSlots = 30;
        CHECK(classifyCause(s) == Cause::Normal);
    }
    // 兩類輔助訊號互相矛盾：不報
    {
        CauseSignals s = goodSignals();
        s.shownFps = 96;
        s.dropped10s = 10;
        s.synthPaused = true;
        CHECK(classifyCause(s) == Cause::Normal);
        s = goodSignals();
        s.shownFps = 96;
        s.dropped10s = 10;
        s.hostMs = 25;
        CHECK(classifyCause(s) == Cause::Normal);
        s = goodSignals();
        s.shownFps = 96;
        s.synthPaused = true;
        s.hostMs = 25;
        CHECK(classifyCause(s) == Cause::Normal);
        // 主機沒出幀加上大量掉幀：同樣互相矛盾
        s = goodSignals();
        s.shownFps = s.receivedFps = s.hostSuppliedFps = 0;
        s.dropped10s = 20;
        CHECK(classifyCause(s) == Cause::Normal);
    }

    // 載入中、暫停、相容性重啟（主機提示期間）：不可報主機沒有出幀（也不報主機跟不上）
    {
        CauseSignals s = goodSignals();
        s.shownFps = s.receivedFps = s.hostSuppliedFps = 0;
        s.hostSuppressed = true;
        CHECK(classifyCause(s) == Cause::Normal);
        s = goodSignals();
        s.shownFps = s.receivedFps = s.hostSuppliedFps = 96;
        s.hostMs = 25;
        s.hostSuppressed = true;
        CHECK(classifyCause(s) == Cause::Normal);
        s = goodSignals();
        s.hostMissedSlots = 50;
        s.hostSuppressed = true;
        CHECK(classifyCause(s) == Cause::Normal);
        // 暫停／靜態畫面：主機主要送重複幀，同樣不當成主機沒出幀或跟不上
        s = goodSignals();
        s.shownFps = s.receivedFps = s.hostSuppliedFps = 0;
        s.hostStatic = true;
        CHECK(classifyCause(s) == Cause::Normal);
        s = goodSignals();
        s.receivedFps = s.shownFps = s.hostSuppliedFps = 96;
        s.hostMs = 25;
        s.hostStatic = true;
        CHECK(classifyCause(s) == Cause::Normal);
        // 提示期間真的有線路問題時，仍可以報線路
        s = goodSignals();
        s.hostSuppressed = true;
        s.dropped10s = 20;
        CHECK(classifyCause(s) == Cause::LinkBad);
    }
    CHECK(std::string(causeName(Cause::Normal)) == "normal");
    CHECK(std::string(causeName(Cause::HostNoFrames)) == "host-no-frames");
    CHECK(std::string(causeName(Cause::HostSlow)) == "host-slow");
    CHECK(std::string(causeName(Cause::LinkBad)) == "link-bad");
    CHECK(std::string(causeName(Cause::HeadsetSlow)) == "headset-slow");
}

static void testCauseHysteresis()
{
    const CauseSignals good = goodSignals();
    CauseSignals slow = goodSignals();
    slow.receivedFps = slow.shownFps = slow.hostSuppliedFps = 96;
    CauseSignals noFrames = goodSignals();
    noFrames.receivedFps = noFrames.shownFps = noFrames.hostSuppliedFps = 0;
    CauseSignals loadingNoFrames = noFrames;
    loadingNoFrames.hostSuppressed = true;

    // 連續成立約 3 秒才顯示
    {
        CauseTracker t;
        CHECK(t.update(0, slow) == Cause::Normal);
        CHECK(t.update(2999, slow) == Cause::Normal);
        CHECK(t.update(3000, slow) == Cause::HostSlow);
        CHECK(t.shown() == Cause::HostSlow);
    }
    // 中間斷一下要重新算
    {
        CauseTracker t;
        CHECK(t.update(0, noFrames) == Cause::Normal);
        CHECK(t.update(2000, noFrames) == Cause::Normal);
        CHECK(t.update(3000, good) == Cause::Normal);
        CHECK(t.update(4000, noFrames) == Cause::Normal);
        CHECK(t.update(6999, noFrames) == Cause::Normal);
        CHECK(t.update(7000, noFrames) == Cause::HostNoFrames);
    }
    // 恢復約 5 秒才清掉；短暫恢復不閃退
    {
        CauseTracker t;
        t.update(0, slow);
        CHECK(t.update(3000, slow) == Cause::HostSlow);
        CHECK(t.update(4000, good) == Cause::HostSlow);
        CHECK(t.update(8999, good) == Cause::HostSlow);
        CHECK(t.update(9000, good) == Cause::Normal);
        t.update(10000, slow);
        CHECK(t.update(13000, slow) == Cause::HostSlow);
    }
    // 顯示中換原因：新原因要連續約 3 秒；恢復 5 秒的分界仍在
    {
        CauseTracker t;
        t.update(0, slow);
        CHECK(t.update(3000, slow) == Cause::HostSlow);
        CHECK(t.update(4000, noFrames) == Cause::HostSlow);
        CHECK(t.update(6999, noFrames) == Cause::HostSlow);
        CHECK(t.update(7000, noFrames) == Cause::HostNoFrames);
        CHECK(t.update(8000, loadingNoFrames) == Cause::HostNoFrames);
        CHECK(t.update(12999, loadingNoFrames) == Cause::HostNoFrames);
        CHECK(t.update(13000, loadingNoFrames) == Cause::Normal);
    }
    // 載入期間（沒出幀）從頭到尾不出現原因
    {
        CauseTracker t;
        for (uint64_t ms = 0; ms <= 20000; ms += 1000) {
            CHECK(t.update(ms, loadingNoFrames) == Cause::Normal);
        }
    }
    // 面板「自動」模式：原因出現時彈出，消失後照既有 6 秒規則收起
    {
        Visibility v(Mode::Auto);
        CHECK(v.tick(100, true, false, 0, false));
        CHECK(!v.tick(15000, true, false, 0, false));  // 開場 10 秒過完收起
        CHECK(v.tick(1000, true, false, 0, true));      // 原因出現：彈出
        CHECK(v.visible());
        CHECK(v.tick(1000, true, false, 0, true));      // 原因還在：一直看得到
        CHECK(v.visible());
        CHECK(v.tick(1000, true, false, 0, false));     // 原因消失：還在 6 秒內
        CHECK(v.visible());
        CHECK(!v.tick(6000, true, false, 0, false));    // 6 秒後收起
        CHECK(!v.visible() && v.hideReason() == HideReason::AutoExpired);
    }
}

// 原因剛出現時彈出一次；一直成立就照時間收起，60 秒內反覆出現不再彈
static void testCauseAlert()
{
    Visibility v(Mode::Auto);
    bool vis = false;
    for (int i = 0; i < 60; i++) {
        vis = v.tick(1000, true, false, 0);
    }
    CHECK(!vis);
    CHECK(v.tick(1000, true, false, 0, true));
    for (int i = 0; i < 20; i++) {
        vis = v.tick(1000, true, false, 0, true);
    }
    CHECK(!vis);
    CHECK(!v.tick(1000, true, false, 0, false));
    CHECK(!v.tick(1000, true, false, 0, true));
    for (int i = 0; i < 60; i++) {
        vis = v.tick(1000, true, false, 0, false);
    }
    CHECK(!vis);
    CHECK(v.tick(1000, true, false, 0, true));
}

int main()
{
    testPlacement();
    testResolveMode();
    testVisibilityAndReasons();
    testStaleLog();
    testStreamRate();
    testCauseClassify();
    testCauseHysteresis();
    testCauseAlert();
    std::printf("%s: %d checks, %d failure(s)\n", g_Fail ? "FAILED" : "PASSED", g_Checks, g_Fail);
    return g_Fail ? 1 : 0;
}
