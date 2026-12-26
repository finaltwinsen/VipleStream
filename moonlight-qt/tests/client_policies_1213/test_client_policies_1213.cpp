// 12-13 client 修正的單元測試（純邏輯，不依賴 Qt／SDL）：
//   §STARTUP-SUM      streaming/startupsummary.h
//   §VR-NEEDS-VR-MSG  streaming/launcherrorpolicy.h
//   §FRUC-FPS-FLOOR   streaming/frucfpspolicy.h
//   §VR-DEV-NOLEARN   streaming/vr/vrdevsession.h（2026-12-19）
// 用 MSVC 直接編（見同目錄 run_tests.ps1）：
//   pwsh moonlight-qt\tests\client_policies_1213\run_tests.ps1
#include "../../app/streaming/startupsummary.h"
#include "../../app/streaming/launcherrorpolicy.h"
#include "../../app/streaming/frucfpspolicy.h"
#include "../../app/streaming/vr/vrdevsession.h"

#include <cstdio>
#include <string>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void testStartupSummary()
{
    using namespace StartupSummary;
    Timeline t;
    // 什麼都沒記：全部是 -
    CHECK(format(t, -1) == "init=- launch=- connect=- window=- firstIdr=- total=- idrReq=- idrRecv=0");

    t.mark(InitBegin, 1000);
    t.mark(InitDone, 1800);
    t.mark(LaunchRequest, 1900);
    t.mark(LaunchReply, 2400);
    t.mark(FirstStage, 2410);
    t.mark(ConnReturned, 3410);
    t.mark(ExecBegin, 3500);
    t.mark(DecoderReady, 3700);
    t.countIdrFrame(3760);
    // 串流中重建解碼器、再收到 IDR：不蓋掉開場的值，次數照加
    t.mark(DecoderReady, 90000);
    t.countIdrFrame(90100);
    t.countIdrFrame(120000);
    CHECK(t.at(DecoderReady) == 3700);
    CHECK(t.at(FirstIdr) == 3760);
    CHECK(t.idrFrames() == 3);
    CHECK(format(t, 5) == "init=800 launch=500 connect=1000 window=200 firstIdr=60 total=2760 idrReq=5 idrRecv=3");

    // 負的時刻不收；倒退的區間算不出來
    Timeline u;
    u.mark(InitBegin, -5);
    CHECK(u.at(InitBegin) == -1);
    u.mark(LaunchRequest, 500);
    u.mark(LaunchReply, 400);
    CHECK(span(u, LaunchRequest, LaunchReply) == -1);
    // 沒收到 IDR：total 是 -
    u.mark(InitBegin, 100);
    CHECK(span(u, InitBegin, FirstIdr) == -1);

    // reset 清乾淨
    t.reset();
    CHECK(t.at(InitBegin) == -1);
    CHECK(t.idrFrames() == 0);

    // 行程層級的實例是同一個
    CHECK(&current() == &current());
}

static void testLaunchErrorPolicy()
{
    using namespace LaunchErrorPolicy;
    // host 的兩種說明（SteamVR Home 與純 VR 遊戲）都認得
    CHECK(classify(400, "VR_NEEDS_VR_CLIENT: \"SteamVR Home\" needs a VR client (launch with vr=1)") == Kind::NeedsVrClient);
    CHECK(classify(400, "VR_NEEDS_VR_CLIENT: \"Beat Saber\" is a VR-only game. Refresh the app list and start it in VR from a headset") ==
          Kind::NeedsVrClient);
    CHECK(classify(400, "  VR_NEEDS_VR_CLIENT") == Kind::NeedsVrClient);
    // 別的代碼、更長的代碼、沒有訊息
    CHECK(classify(503, "VRLINK_ACTIVE: Steam's own streaming is running") == Kind::Other);
    CHECK(classify(400, "VR_NEEDS_VR_CLIENT_V2: future") == Kind::Other);
    CHECK(classify(400, "Invalid request") == Kind::Other);
    CHECK(classify(400, nullptr) == Kind::Other);
    CHECK(classify(400, "") == Kind::Other);
    // §RESUME-STALE（LD-020）：/resume 時 host 沒有 app 在跑
    CHECK(classify(503, "No running app to resume") == Kind::NoRunningAppToResume);
    CHECK(classify(503, " No running app to resume ") == Kind::NoRunningAppToResume);
    // 狀態碼不對、別的 503、句子更長：都不算
    CHECK(classify(400, "No running app to resume") == Kind::Other);
    CHECK(classify(503, "No running app to resume2") == Kind::Other);
    CHECK(classify(503, "Server in use by another paired device") == Kind::Other);
    CHECK(classify(503, "Failed to start the specified application") == Kind::Other);
}

static void testFrucFpsPolicy()
{
    using namespace FrucFpsPolicy;
    // 現場：1080p30＋補幀、螢幕 120 Hz → 原本 host 15 fps；現在 host 送 30、補幀加倍
    Plan p = activePlan(30, 120, false);
    CHECK(p.serverFps == 30 && p.ratio == 1 && p.reason == Reason::DualFloorFullRate);
    // 60 fps：照舊 ÷2＝30
    p = activePlan(60, 60, false);
    CHECK(p.serverFps == 30 && p.ratio == 2 && p.reason == Reason::DefaultDual);
    // 120 fps：÷2＝60
    p = activePlan(120, 144, false);
    CHECK(p.serverFps == 60 && p.ratio == 2);
    // 3 倍：180 → 60；60 → 退回 2 倍（30）
    p = activePlan(180, 180, true);
    CHECK(p.serverFps == 60 && p.ratio == 3 && p.reason == Reason::TripleRequested);
    p = activePlan(60, 60, true);
    CHECK(p.serverFps == 30 && p.ratio == 2 && p.reason == Reason::TripleFloor);
    // 3 倍退回 2 倍後仍 < 30：螢幕夠快就全幀
    p = activePlan(50, 120, true);
    CHECK(p.serverFps == 50 && p.ratio == 1 && p.reason == Reason::DualFloorFullRate);
    // 螢幕跟不上（30 fps 設定但螢幕 50 Hz）或不知道刷新率：維持 ÷2（原本行為）
    p = activePlan(30, 50, false);
    CHECK(p.serverFps == 15 && p.ratio == 2 && p.reason == Reason::DualFloorDisplayLimited);
    p = activePlan(30, 0, false);
    CHECK(p.serverFps == 15 && p.ratio == 2 && p.reason == Reason::DualFloorDisplayLimited);
    // 剛好兩倍
    p = activePlan(40, 80, false);
    CHECK(p.serverFps == 40 && p.ratio == 1);
    // 不合理的輸入：原樣交回，呼叫端（session.cpp）的 <= 0 檢查會拒絕
    p = activePlan(0, 60, false);
    CHECK(p.serverFps == 0);
    p = activePlan(1, 60, false);
    CHECK(p.serverFps == 1 && p.ratio == 1);  // 1 ÷ 2 < 30、螢幕夠快 → 全幀
    // 每個原因都有文字
    CHECK(std::string(reasonText(Reason::DualFloorFullRate)).find("fps floor") != std::string::npos);
}

// §VR-DEV-NOLEARN：開發用無人場次的 vrDev 遮罩（位元與 Sunshine/src/vr/vr_dev_session.h 相同）
static void testVrDevSession()
{
    using namespace VrDevSession;
    // 一般場次：0（不帶 vrDev，query 跟以前一樣）
    CHECK(mask(Flags{}) == 0u);
    // 每個旗標各自一個位元，數值固定（host 端的測試釘同一組數字）
    Flags f;
    f.emulate = true;
    CHECK(mask(f) == 0x01u);
    f = Flags{};
    f.syntheticHmd = true;
    CHECK(mask(f) == 0x02u);
    f = Flags{};
    f.puppet = true;
    CHECK(mask(f) == 0x04u);
    f = Flags{};
    f.syntheticHands = true;
    CHECK(mask(f) == 0x08u);
    f = Flags{};
    f.syntheticToss = true;
    CHECK(mask(f) == 0x10u);
    f = Flags{};
    f.menuAt = true;
    CHECK(mask(f) == 0x20u);
    f = Flags{};
    f.uplinkGap = true;
    CHECK(mask(f) == 0x40u);
    f = Flags{};
    f.testJitter = true;
    CHECK(mask(f) == 0x80u);
    f = Flags{};
    f.uplinkReplay = true;
    CHECK(mask(f) == 0x100u);
    // 真頭盔的無人場次常見組合：合成頭部姿態＋puppet
    f = Flags{};
    f.syntheticHmd = true;
    f.puppet = true;
    CHECK(mask(f) == (SyntheticHmd | Puppet));
    CHECK(mask(f) == 6u);
    // 全開
    Flags all{true, true, true, true, true, true, true, true, true};
    CHECK(mask(all) == 0x1FFu);
}

int main()
{
    testStartupSummary();
    testLaunchErrorPolicy();
    testFrucFpsPolicy();
    testVrDevSession();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
