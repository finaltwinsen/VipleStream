// §FRUC-SESSION：補幀狀態機（streaming/frucsession.h）的單元測試。照標頭開頭那張轉移表，一格一個案例。
// 不依賴 Qt／SDL，以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。Android 的 FrucSessionTest 測同一組案例。
#include "frucsession.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace FrucSession;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

namespace {
// 一場串流：預設 2 倍、主機 60 fps。每次呼叫 frame() 就是一張真實畫面
struct Sim {
    Machine m;
    Input in;
    Output out;
    int changes = 0;          // hostRatio 變了幾次
    int notices = 0;
    Reason lastNotice = Reason::NoReason;

    explicit Sim(int ratio = 2)
    {
        in.playRatio = ratio;
        setHostRatio(ratio);
        in.nowMs = 1000;
        m.begin(true);
        out.hostRatio = ratio;
    }
    void setHostRatio(int ratio)
    {
        in.expectedGapMs = 1000.0 / 120.0 * ratio;
        in.realGapMs = in.expectedGapMs;
    }
    Output frame(int64_t advanceMs = 16)
    {
        in.nowMs += advanceMs;
        return apply(m.step(in));
    }
    Output stop(Reason r, bool permanent) { return apply(m.stop(r, permanent)); }
    Output apply(const Output& o)
    {
        if (o.hostRatio != out.hostRatio) {
            changes++;
            setHostRatio(o.hostRatio);
        }
        if (o.notify != Reason::NoReason) {
            notices++;
            lastNotice = o.notify;
        }
        out = o;
        return o;
    }
    // 一個 10 秒窗結束，原因是 bad
    Output window(Reason bad)
    {
        in.windowId++;
        in.windowBad = bad;
        return frame();
    }
    void frames(int n, int64_t advanceMs = 16)
    {
        for (int i = 0; i < n; i++) {
            frame(advanceMs);
        }
    }
    Sim& running()
    {
        in.gotVector = true;
        frames(2);
        CHECK(m.state() == State::Running);
        return *this;
    }
    Sim& stoppedFull()
    {
        running();
        in.hostOff = true;
        frame();
        in.hostOff = false;
        CHECK(m.state() == State::StoppedFull && m.reason() == Reason::HostBusy);
        return *this;
    }
    Sim& observing()
    {
        running();
        window(Reason::RenderSlow);
        window(Reason::RenderSlow);
        CHECK(m.state() == State::Observing);
        return *this;
    }
    Sim& stoppedHalf()
    {
        observing();
        window(Reason::RenderSlow);
        CHECK(m.state() == State::StoppedHalf);
        return *this;
    }
    void pause(bool p) { in.userPaused = p; }
};

void testNotPlanned()
{
    Machine m;
    m.begin(false);
    Input in;
    in.gotVector = true;
    for (int i = 0; i < 3; i++) {
        in.nowMs += 5000;
        in.userPaused = i == 1;
        in.resourcesOk = i != 2;
        in.hostOff = i == 2;
        const Output o = m.step(in);
        CHECK(!o.interpolate && o.hostRatio == 1 && !o.changed && o.notify == Reason::NoReason);
    }
    const Output o = m.stop(Reason::RendererCannot, true);
    CHECK(!o.changed && o.notify == Reason::NoReason && m.state() == State::NotPlanned && m.reason() == Reason::NoReason);
}

void testWaiting()
{
    { // 等向量時照補（沒有向量就平均），收到第一筆 → Running
        Sim s;
        const Output o = s.frame();
        CHECK(o.interpolate && o.hostRatio == 2 && !o.changed && s.m.state() == State::Waiting && s.m.reason() == Reason::NoReason);
        s.in.gotVector = true;
        const Output o2 = s.frame();
        CHECK(o2.interpolate && o2.changed && o2.notify == Reason::NoReason && s.m.state() == State::Running);
        CHECK(s.changes == 0);
    }
    { // 滿 2,000 ms 且至少 10 張
        Sim s;
        s.frame();                        // 起點
        s.frames(9, 222);                 // 1,998 ms、10 張
        CHECK(s.m.state() == State::Waiting);
        const Output o = s.frame(2);      // 2,000 ms
        CHECK(!o.interpolate && o.hostRatio == 1 && o.changed && o.notify == Reason::NoVectors);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::NoVectors);
    }
    { // 張數不到 10：滿 2,500 ms 才算
        Sim s;
        s.frame();
        s.frames(4, 500);                 // 2,000 ms、5 張
        CHECK(s.m.state() == State::Waiting);
        s.frame(499);
        CHECK(s.m.state() == State::Waiting);
        CHECK(s.frame(1).notify == Reason::NoVectors);
    }
    { // 時限從第一張畫面起算：談成之後連線、建解碼器花了 8 秒，不可以第一張就判定沒有向量
        Sim s;
        s.frame(8000);
        CHECK(s.m.state() == State::Waiting && s.out.interpolate);
        s.frames(20);
        CHECK(s.m.state() == State::Waiting);
    }
    { // 中途 10 秒沒有畫面（斷線、解碼器重建）只算 500 ms
        Sim s;
        s.frames(12);
        s.frame(10000);
        CHECK(s.m.state() == State::Waiting);
    }
    { // 主機說太忙 → 停補；同一步有向量也一樣
        Sim s;
        s.in.hostOff = s.in.gotVector = true;
        const Output o = s.frame();
        CHECK(!o.interpolate && o.hostRatio == 1 && o.notify == Reason::HostBusy && s.m.state() == State::StoppedFull);
    }
    { // 等待中結束的窗不看
        Sim s;
        s.frame();
        s.window(Reason::RenderSlow);
        s.window(Reason::RenderSlow);
        s.window(Reason::RenderSlow);
        CHECK(s.m.state() == State::Waiting);
    }
}

void testRunning()
{
    { // 主機停用
        Sim s;
        s.running();
        s.in.hostOff = true;
        const Output o = s.frame();
        CHECK(!o.interpolate && o.hostRatio == 1 && o.changed && o.notify == Reason::HostBusy);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::HostBusy && s.changes == 1);
    }
    for (Reason r : { Reason::WarpTooSlow, Reason::VectorsMissing }) {
        Sim s;
        s.running();
        CHECK(!s.window(r).changed);
        CHECK(!s.frame().changed);        // 同一個窗編號不會重算
        const Output o = s.window(r);
        CHECK(o.changed && !o.interpolate && o.hostRatio == 1 && o.notify == r);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == r);
    }
    { // 中間有一窗正常就重算
        Sim s;
        s.running();
        s.window(Reason::WarpTooSlow);
        s.window(Reason::NoReason);
        s.window(Reason::WarpTooSlow);
        CHECK(s.m.state() == State::Running && s.out.interpolate);
    }
    { // 連續兩窗 RenderSlow → 先直通、維持幀率
        Sim s;
        s.running();
        s.window(Reason::RenderSlow);
        const Output o = s.window(Reason::RenderSlow);
        CHECK(o.changed && !o.interpolate && o.hostRatio == 2 && o.notify == Reason::NoReason);
        CHECK(s.m.state() == State::Observing && s.m.reason() == Reason::RenderSlow && s.changes == 0);
    }
    { // 兩窗原因不同也算連續，看最後一窗：補幀慢時兩種原因常常輪流出現，各算各的就永遠停不了
        Sim a;
        a.running();
        a.window(Reason::RenderSlow);
        a.window(Reason::WarpTooSlow);
        CHECK(a.m.state() == State::StoppedFull && a.m.reason() == Reason::WarpTooSlow);
        Sim b;
        b.running();
        b.window(Reason::WarpTooSlow);
        b.window(Reason::RenderSlow);
        CHECK(b.m.state() == State::Observing);
    }
    { // 沒有向量的幾張不影響（退回平均），不看時限
        Sim s;
        s.running();
        s.in.gotVector = false;
        s.frames(400);
        CHECK(s.m.state() == State::Running && s.out.interpolate);
    }
}

void testTriple()
{
    { // 三倍開場：主機 1/3；GPU 太慢降成兩倍 → 主機 1/2，狀態不變；升回再改
        Sim s(3);
        s.running();
        CHECK(s.out.hostRatio == 3 && s.changes == 0);
        s.in.playRatio = 2;
        const Output o = s.frame();
        CHECK(o.interpolate && o.hostRatio == 2 && !o.changed && s.m.state() == State::Running);
        s.in.playRatio = 3;
        CHECK(s.frame().hostRatio == 3);
    }
    { // 降級前後的壞窗不算連續：第一窗是三倍時的成本
        Sim s(3);
        s.running();
        s.window(Reason::WarpTooSlow);
        s.in.playRatio = 2;
        s.frame();
        s.window(Reason::WarpTooSlow);
        CHECK(s.m.state() == State::Running);
        s.window(Reason::WarpTooSlow);
        CHECK(s.m.state() == State::StoppedFull);
    }
    { // 觀察與留在半幀時維持 1/3，不往上加；渲染器報的倍率變了也不跟
        Sim s(3);
        s.observing();
        CHECK(s.out.hostRatio == 3);
        s.in.playRatio = 2;
        CHECK(s.frame().hostRatio == 3);
        const Output o = s.window(Reason::RenderSlow);
        CHECK(o.hostRatio == 3 && s.m.state() == State::StoppedHalf && s.changes == 0);
    }
    { // 停補 → 完整幀率；完整幀率跟不上 → 1/2（不是 1/3）
        Sim s(3);
        s.stoppedFull();
        CHECK(s.out.hostRatio == 1);
        s.window(Reason::RenderSlow);
        CHECK(s.window(Reason::RenderSlow).hostRatio == 2 && s.m.state() == State::StoppedHalf);
    }
    { // 奇怪的倍率
        Sim s(3);
        s.in.playRatio = 7;
        CHECK(s.frame().hostRatio == 3);
        s.in.playRatio = 0;
        CHECK(s.frame().hostRatio == 2);
    }
}

void testObserving()
{
    { // 這一窗正常＝是補幀拖累 → 完整幀率
        Sim s;
        s.observing();
        CHECK(!s.frame().changed);        // 窗還沒結束，等
        const Output o = s.window(Reason::NoReason);
        CHECK(o.changed && o.hostRatio == 1 && !o.interpolate && o.notify == Reason::RenderSlow);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::RenderSlow);
    }
    { // 仍跟不上 → 留在半幀，提示用另一個原因
        Sim s;
        s.observing();
        const Output o = s.window(Reason::RenderSlow);
        CHECK(o.changed && o.hostRatio == 2 && !o.interpolate && o.notify == Reason::CannotKeepUp);
        CHECK(s.m.state() == State::StoppedHalf && s.m.reason() == Reason::CannotKeepUp && s.changes == 0);
    }
    { // 不理 hostOff
        Sim s;
        s.observing();
        s.in.hostOff = true;
        s.frames(10);
        CHECK(s.m.state() == State::Observing);
    }
}

void testStoppedFull()
{
    { // hostOff 消失、向量回來都不會自己恢復
        Sim s;
        s.stoppedFull();
        s.in.gotVector = true;
        s.frames(2000);
        for (int i = 0; i < 10; i++) {
            s.window(Reason::NoReason);
        }
        CHECK(s.m.state() == State::StoppedFull && s.out.hostRatio == 1 && !s.out.interpolate && s.changes == 1 && s.notices == 1);
    }
    { // 一窗跟不上不算；連續兩窗 → StoppedHalf
        Sim s;
        s.stoppedFull();
        s.window(Reason::RenderSlow);
        s.window(Reason::NoReason);
        s.window(Reason::RenderSlow);
        CHECK(s.m.state() == State::StoppedFull);
        const Output o = s.window(Reason::RenderSlow);
        CHECK(o.changed && o.hostRatio == 2 && !o.interpolate && o.notify == Reason::CannotKeepUp && s.m.state() == State::StoppedHalf);
        CHECK(s.changes == 2);
    }
    { // 停補之前的那一窗不能算進去
        Sim s;
        s.running();
        s.window(Reason::RenderSlow);
        s.in.hostOff = true;
        s.frame();
        s.window(Reason::RenderSlow);
        CHECK(s.m.state() == State::StoppedFull);
    }
    { // 同一步又是主機停用又是窗結束：主機停用優先，窗不算
        Sim s;
        s.running();
        s.in.hostOff = true;
        s.window(Reason::RenderSlow);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::HostBusy);
        s.window(Reason::RenderSlow);
        CHECK(s.m.state() == State::StoppedFull);
    }
}

void testStoppedHalf()
{
    // 進來之後什麼都不會再改幀率（使用者沒有動作時）
    Sim s;
    s.stoppedFull();
    s.window(Reason::RenderSlow);
    s.window(Reason::RenderSlow);
    CHECK(s.m.state() == State::StoppedHalf && s.changes == 2);
    s.in.hostOff = true;
    s.frames(5);
    s.in.hostOff = false;
    for (int i = 0; i < 6; i++) {
        s.window(i % 2 ? Reason::RenderSlow : Reason::NoReason);
    }
    s.frames(500);
    CHECK(s.m.state() == State::StoppedHalf && s.out.hostRatio == 2 && s.changes == 2 && !s.out.interpolate);
    // 渲染器重建失敗也只記下來：完整幀率跟不上，不能因為這樣又要完整幀率
    s.in.resourcesOk = false;
    s.frame();
    CHECK(s.m.state() == State::StoppedHalf && s.changes == 2 && s.m.reason() == Reason::CannotKeepUp);
}

void testUserPaused()
{
    { // 各個狀態暫停 → 完整幀率、不提示
        for (int k = 0; k < 4; k++) {
            Sim s(k == 0 ? 3 : 2);
            switch (k) {
            case 0: s.frame(); break;     // Waiting
            case 1: s.running(); break;
            case 2: s.observing(); break;
            case 3: s.stoppedFull(); break;
            }
            const int before = s.notices;
            s.pause(true);
            const Output o = s.frame();
            CHECK(o.changed && !o.interpolate && o.hostRatio == 1 && o.notify == Reason::NoReason);
            CHECK(s.m.state() == State::UserPaused && s.m.reason() == Reason::UserPaused);
            // 暫停中什麼都不看
            s.in.hostOff = true;
            s.window(Reason::RenderSlow);
            s.window(Reason::RenderSlow);
            s.window(Reason::RenderSlow);
            s.frames(400);
            CHECK(s.m.state() == State::UserPaused && s.out.hostRatio == 1 && s.notices == before);
        }
    }
    { // 恢復 → Resuming、改回半幀；那一步不看留下來的 hostOff
        Sim s;
        s.stoppedFull();
        s.in.hostOff = true;
        s.pause(true);
        s.frame();
        s.pause(false);
        const Output o = s.frame();
        CHECK(o.changed && !o.interpolate && o.hostRatio == 2 && o.notify == Reason::NoReason && s.m.state() == State::Resuming);
    }
    { // 開場就是暫停的（看現在的值，不等它變）
        Sim s;
        s.pause(true);
        CHECK(s.frame().changed && s.m.state() == State::UserPaused && s.out.hostRatio == 1);
    }
    { // 從 StoppedHalf 暫停：維持半幀（已經知道完整幀率跟不上）；恢復照樣重試
        Sim s;
        s.stoppedHalf();
        const int before = s.changes;
        s.pause(true);
        CHECK(s.frame().hostRatio == 2 && s.m.state() == State::UserPaused && s.changes == before);
        s.pause(false);
        CHECK(s.frame().hostRatio == 2 && s.m.state() == State::Resuming);
        s.in.gotVector = true;
        s.frames(3);
        CHECK(s.m.state() == State::Running);
        // 之後再暫停就是一般的暫停
        s.pause(true);
        CHECK(s.frame().hostRatio == 1);
    }
    { // 三倍場次恢復時要的是 1/3，而且只送一次
        Sim s(3);
        s.running();
        s.pause(true);
        s.frame();
        s.pause(false);
        const int before = s.changes;
        s.frames(5);
        CHECK(s.out.hostRatio == 3 && s.changes == before + 1);
    }
}

void testPermanent()
{
    { // 解碼器初始化時：渲染器不會補幀
        Sim s;
        const Output o = s.stop(Reason::RendererCannot, true);
        CHECK(o.changed && !o.interpolate && o.hostRatio == 1 && o.notify == Reason::RendererCannot);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::RendererCannot);
        // 解碼器又重建一次：重複呼叫無害
        const Output o2 = s.stop(Reason::RendererCannot, true);
        CHECK(!o2.changed && o2.notify == Reason::NoReason && o2.hostRatio == 1);
        // 快速鍵：不會變 Resuming
        s.pause(true);
        s.frame();
        s.pause(false);
        const Output o3 = s.frame();
        CHECK(o3.changed && o3.hostRatio == 1 && o3.notify == Reason::NoReason);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::RendererCannot);
    }
    { // 補幀資源建不起來：各個還在補的狀態
        for (int k = 0; k < 4; k++) {
            Sim s;
            switch (k) {
            case 0: s.frame(); break;
            case 1: s.running(); break;
            case 2: s.observing(); break;
            case 3:
                s.running();
                s.pause(true);
                s.frame();
                s.pause(false);
                s.frame();
                CHECK(s.m.state() == State::Resuming);
                break;
            }
            s.in.resourcesOk = false;
            const Output o = s.frame();
            CHECK(o.changed && !o.interpolate && o.hostRatio == 1 && o.notify == Reason::InitFailed);
            CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::InitFailed);
            // 資源後來又好了也不恢復
            s.in.resourcesOk = true;
            s.pause(true);
            s.frame();
            s.pause(false);
            s.frame();
            CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::InitFailed);
        }
    }
    { // 已經因為別的原因停補：狀態與原因不變；使用者重試時才告訴他真正的原因
        Sim s;
        s.stoppedFull();
        s.in.resourcesOk = false;
        const Output o = s.frame();
        CHECK(!o.changed && o.notify == Reason::NoReason && s.m.reason() == Reason::HostBusy);
        s.pause(true);
        s.frame();
        s.pause(false);
        const Output o2 = s.frame();
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::InitFailed && o2.notify == Reason::InitFailed);
    }
    { // 使用者暫停中重建解碼器、新的渲染器不會補：留在暫停，恢復時才停補
        Sim s;
        s.running();
        s.pause(true);
        s.frame();
        const Output o = s.stop(Reason::RendererCannot, true);
        CHECK(!o.changed && o.notify == Reason::NoReason && s.m.state() == State::UserPaused);
        s.pause(false);
        CHECK(s.frame().notify == Reason::RendererCannot && s.m.state() == State::StoppedFull);
    }
    { // 暫停與資源失敗同一步：暫停優先，提示留到恢復時
        Sim s;
        s.running();
        s.pause(true);
        s.in.resourcesOk = false;
        CHECK(s.frame().notify == Reason::NoReason && s.m.state() == State::UserPaused);
        s.pause(false);
        CHECK(s.frame().notify == Reason::InitFailed && s.m.state() == State::StoppedFull);
    }
    { // 從 StoppedHalf 暫停、又有永久原因：恢復後回到 StoppedHalf，不要完整幀率
        Sim s;
        s.stoppedHalf();
        s.stop(Reason::RendererCannot, true);
        CHECK(s.m.state() == State::StoppedHalf);
        const int before = s.changes;
        s.pause(true);
        s.frame();
        s.pause(false);
        s.frame();
        CHECK(s.m.state() == State::StoppedHalf && s.out.hostRatio == 2 && s.changes == before && s.m.reason() == Reason::CannotKeepUp);
    }
    { // 非永久的停補可以手動重試
        Sim s;
        s.running();
        s.stop(Reason::WarpTooSlow, false);
        CHECK(s.m.state() == State::StoppedFull);
        s.pause(true);
        s.frame();
        s.pause(false);
        s.frame();
        CHECK(s.m.state() == State::Resuming);
    }
}

void testResuming()
{
    auto resuming = [](Sim& s) {
        s.stoppedFull();
        s.in.gotVector = false;
        s.pause(true);
        s.frame();
        s.pause(false);
        s.frame();
        CHECK(s.m.state() == State::Resuming);
    };
    { // 有向量、間隔變長，連續 3 張 → Running
        Sim s;
        resuming(s);
        s.in.gotVector = true;
        s.frames(2);
        CHECK(s.m.state() == State::Resuming && !s.out.interpolate);
        const Output o = s.frame();
        CHECK(o.changed && o.interpolate && o.hostRatio == 2 && s.m.state() == State::Running);
    }
    { // 1/2 → 1/3：主機還在送 1/2 時（間隔是新的 0.67）不開始
        Sim s(3);
        resuming(s);
        s.in.gotVector = true;
        s.in.realGapMs = 1000.0 / 60.0;
        s.frames(30);
        CHECK(s.m.state() == State::Resuming);
        s.in.realGapMs = 1000.0 / 40.0;
        s.frames(3);
        CHECK(s.m.state() == State::Running);
    }
    { // 等向量等到停補之後按快速鍵重試：時限從零算起
        Sim s;
        s.in.gotVector = false;
        s.frames(130);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::NoVectors);
        s.pause(true);
        s.frame();
        s.pause(false);
        s.frame();
        s.frames(60);
        CHECK(s.m.state() == State::Resuming);
    }
    { // 舊主機改回半幀之前也附向量：間隔還是完整幀率的，不開始
        Sim s;
        resuming(s);
        s.in.gotVector = true;
        s.in.realGapMs = 1000.0 / 120.0;
        s.frames(30, 8);
        CHECK(s.m.state() == State::Resuming);
        s.in.realGapMs = 1000.0 / 60.0;
        s.frames(3);
        CHECK(s.m.state() == State::Running);
    }
    { // 中間斷一張重算；間隔不知道（剛重建渲染器）也不算
        Sim s;
        resuming(s);
        s.in.gotVector = true;
        s.frames(2);
        s.in.gotVector = false;
        s.frame();
        s.in.gotVector = true;
        s.frames(2);
        CHECK(s.m.state() == State::Resuming);
        s.in.realGapMs = 0;
        s.frame();
        s.in.realGapMs = 16.7;
        s.frames(2);
        CHECK(s.m.state() == State::Resuming);
        s.frame();
        CHECK(s.m.state() == State::Running);
    }
    { // 等太久：時限重新起算
        Sim s;
        resuming(s);
        s.frames(124);                    // 1,984 ms
        CHECK(s.m.state() == State::Resuming);
        const Output o = s.frame();
        CHECK(o.changed && o.hostRatio == 1 && o.notify == Reason::NoVectors && s.m.state() == State::StoppedFull);
    }
    { // 主機又說太忙：停補，同一場同一個原因不再提示
        Sim s;
        resuming(s);
        const int before = s.notices;
        s.in.hostOff = true;
        const Output o = s.frame();
        CHECK(o.changed && o.hostRatio == 1 && s.m.reason() == Reason::HostBusy && s.notices == before);
    }
    { // 恢復中再暫停
        Sim s;
        resuming(s);
        s.pause(true);
        CHECK(s.frame().hostRatio == 1 && s.m.state() == State::UserPaused);
    }
}

void testClockAndWindows()
{
    { // 時間倒退：當成沒有前進，之後照常累計
        Sim s;
        s.frames(60);                     // 約 944 ms
        s.frame(-500000);
        CHECK(s.m.state() == State::Waiting);
        s.frames(60);                     // 又 960 ms
        CHECK(s.m.state() == State::Waiting);
        s.frames(10);
        CHECK(s.m.state() == State::StoppedFull && s.m.reason() == Reason::NoVectors);
    }
    { // 窗編號接著上一場的（呼叫端不歸零）：第一步只記下來，不當成一個窗
        Sim s;
        s.in.windowId = 41;
        s.in.windowBad = Reason::RenderSlow;
        s.in.gotVector = true;
        s.frames(3);
        CHECK(s.m.state() == State::Running);
        s.in.windowId = 42;
        s.frame();
        CHECK(s.m.state() == State::Running);
        s.in.windowId = 43;
        s.frame();
        CHECK(s.m.state() == State::Observing);
    }
    { // 新的一場全部重來：永久原因、提示過的原因、狀態
        Sim s;
        s.stop(Reason::InitFailed, true);
        s.m.begin(true);
        CHECK(s.m.state() == State::Waiting && s.m.reason() == Reason::NoReason);
        CHECK(s.stop(Reason::InitFailed, true).notify == Reason::InitFailed);
    }
}

void testJudgeWindow()
{
    WindowFacts ok;                       // 60 fps 的一窗
    ok.shown = ok.received = ok.withVectors = ok.interpolated = 600;
    ok.expectedGapMs = 1000.0 / 60.0;
    ok.gapP95Ms = 18;
    ok.warpP95Ms = 5;
    ok.warpBudgetFrac = 0.6;
    for (State s : { State::NotPlanned, State::Waiting, State::Running, State::Observing, State::StoppedFull,
                     State::StoppedHalf, State::UserPaused, State::Resuming }) {
        CHECK(judgeWindow(s, ok) == Reason::NoReason);
    }
    {
        WindowFacts w = ok;               // 間隔超過 1.5 倍、收得準時
        w.gapP95Ms = 26;
        CHECK(judgeWindow(State::Running, w) == Reason::RenderSlow);
        CHECK(judgeWindow(State::Waiting, w) == Reason::NoReason && judgeWindow(State::UserPaused, w) == Reason::NoReason);
        w.sourceSlow = true;              // 收到的本來就慢
        CHECK(judgeWindow(State::Running, w) == Reason::NoReason);
        w.sourceSlow = false;
        w.shown = 29;                     // 太少張
        CHECK(judgeWindow(State::Running, w) == Reason::NoReason);
    }
    {
        // 直接顯示：120 fps 在 144 Hz 上，p95 是目標的 1.67 倍但一張都沒少，不是跟不上
        WindowFacts w = ok;
        w.expectedGapMs = 1000.0 / 120.0;
        w.gapP95Ms = 13.9;
        w.shown = w.received = 1200;
        CHECK(judgeWindow(State::StoppedFull, w) == Reason::NoReason);
        CHECK(judgeWindow(State::Observing, w) == Reason::NoReason);
        w.shown = 1000;                   // 只畫出八成三
        CHECK(judgeWindow(State::StoppedFull, w) == Reason::RenderSlow);
        CHECK(judgeWindow(State::Observing, w) == Reason::RenderSlow);
    }
    {
        WindowFacts w = ok;
        w.warpP95Ms = 10.1;               // 預算 16.7 的六成
        CHECK(judgeWindow(State::Running, w) == Reason::WarpTooSlow);
        CHECK(judgeWindow(State::Observing, w) == Reason::NoReason && judgeWindow(State::StoppedFull, w) == Reason::NoReason);
        w.warpBudgetFrac = 0.9;           // 三倍的門檻較寬
        CHECK(judgeWindow(State::Running, w) == Reason::NoReason);
    }
    {
        WindowFacts w = ok;
        w.withVectors = 359;
        CHECK(judgeWindow(State::Running, w) == Reason::VectorsMissing);
        CHECK(judgeWindow(State::StoppedFull, w) == Reason::NoReason);  // 完整幀率時主機本來就停算
        w.withVectors = 360;
        CHECK(judgeWindow(State::Running, w) == Reason::NoReason);
        w.withVectors = 0;
        w.received = 99;                  // 太少張
        CHECK(judgeWindow(State::Running, w) == Reason::NoReason);
    }
}

void testLaunchBlocker()
{
    LaunchFacts ok;
    ok.vipleHost = ok.hostChangesRate = ok.hostOffersVectors = true;
    CHECK(launchBlocker(ok) == Reason::NoReason);

    LaunchFacts f = ok;
    f.yuv444 = true;
    CHECK(launchBlocker(f) == Reason::Yuv444);
    f.hostOffersVectors = false;
    CHECK(launchBlocker(f) == Reason::HostUnsupported);
    f.hostChangesRate = false;            // 太舊的主機也沒有能力位元：先講可以靠更新解決的
    CHECK(launchBlocker(f) == Reason::HostTooOld);
    f.headsetDesktop = true;
    CHECK(launchBlocker(f) == Reason::HeadsetDesktop);
    f.platformCan = false;
    CHECK(launchBlocker(f) == Reason::ClientPlatform);

    // §FLAT-SYNTH：頭盔虛擬螢幕那條路會補（headsetCan）就不再被 HeadsetDesktop 擋下
    LaunchFacts h;
    h.vipleHost = h.hostChangesRate = h.hostOffersVectors = true;
    h.headsetDesktop = true;
    h.headsetCan = true;
    CHECK(launchBlocker(h) == Reason::NoReason);
    h.hostChangesRate = false;
    CHECK(launchBlocker(h) == Reason::HostTooOld);
    h.hostChangesRate = true;
    h.hostOffersVectors = false;
    CHECK(launchBlocker(h) == Reason::HostUnsupported);
    h.hostOffersVectors = true;
    h.yuv444 = true;
    CHECK(launchBlocker(h) == Reason::Yuv444);
    h.platformCan = false;
    CHECK(launchBlocker(h) == Reason::ClientPlatform);
    // headsetCan 只影響頭盔桌面那一條：其他場次傳 true 也不會改變原本判斷
    LaunchFacts otherHeadset;
    otherHeadset.vipleHost = otherHeadset.hostChangesRate = otherHeadset.hostOffersVectors = true;
    otherHeadset.headsetCan = true;
    CHECK(launchBlocker(otherHeadset) == Reason::NoReason);
    otherHeadset.headsetDesktop = true;
    CHECK(launchBlocker(otherHeadset) == Reason::NoReason);

    // 不是 VipleStream 的主機沒有版號，不能說它太舊
    LaunchFacts other;
    CHECK(launchBlocker(other) == Reason::HostUnsupported);
}

void testCodes()
{
    CHECK(!std::strcmp(reasonCode(Reason::HostBusy), "host_busy"));
    CHECK(!std::strcmp(stateCode(State::StoppedFull), "stopped_full"));
    for (int i = 0; i <= static_cast<int>(Reason::CannotKeepUp); i++) {
        CHECK(std::strcmp(reasonCode(static_cast<Reason>(i)), "?") != 0);
        for (int j = 0; j < i; j++) {
            CHECK(std::strcmp(reasonCode(static_cast<Reason>(i)), reasonCode(static_cast<Reason>(j))) != 0);
        }
    }
    for (int i = 0; i <= static_cast<int>(State::Resuming); i++) {
        CHECK(std::strcmp(stateCode(static_cast<State>(i)), "?") != 0);
    }
}
}

void testFullRateWatch()
{
    FullRateWatch w;
    // 補幀中只收一半是正常的
    for (int i = 0; i < 20; ++i) {
        CHECK(!w.step(State::Running, 60, 60));
    }
    // 停補、主機照做
    for (int i = 0; i < 20; ++i) {
        CHECK(!w.step(State::StoppedFull, 120, i == 0 ? 60 : 118));
    }
    // 訊息丟了：第一秒不算，之後每 3 秒再請一次，3 次為止
    FullRateWatch lost;
    int asks = 0;
    for (int i = 0; i < 60; ++i) {
        const bool ask = lost.step(State::UserPaused, 120, 60);
        CHECK(ask == (i == 3 || i == 6 || i == 9));
        asks += ask ? 1 : 0;
    }
    CHECK(asks == 3 && lost.asked() == 3);
    // 再請一次之後恢復，計數停住；中間好一秒就重新算
    FullRateWatch once;
    CHECK(!once.step(State::StoppedFull, 120, 60));
    CHECK(!once.step(State::StoppedFull, 120, 60));
    CHECK(!once.step(State::StoppedFull, 120, 60));
    CHECK(!once.step(State::StoppedFull, 120, 84));  // 剛好七成
    CHECK(!once.step(State::StoppedFull, 120, 60));
    CHECK(!once.step(State::StoppedFull, 120, 60));
    CHECK(once.step(State::StoppedFull, 120, 60));
    CHECK(!once.step(State::StoppedFull, 120, 120));
    CHECK(once.asked() == 1);
    // 恢復補幀再停：重新開始
    CHECK(!once.step(State::Resuming, 60, 60));
    CHECK(!once.step(State::Running, 60, 60));
    CHECK(!once.step(State::StoppedFull, 120, 60));
    CHECK(once.asked() == 0);
    // 退回半幀直接顯示的場次不請
    for (int i = 0; i < 10; ++i) {
        CHECK(!once.step(State::StoppedHalf, 60, 30));
    }
}

int main()
{
    testNotPlanned();
    testWaiting();
    testRunning();
    testTriple();
    testObserving();
    testStoppedFull();
    testStoppedHalf();
    testUserPaused();
    testPermanent();
    testResuming();
    testClockAndWindows();
    testJudgeWindow();
    testLaunchBlocker();
    testFullRateWatch();
    testCodes();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
