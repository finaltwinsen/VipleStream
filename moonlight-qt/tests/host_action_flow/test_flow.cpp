// app/backend/hostactionflow.cpp 的流程測試：主機的回應（VrHostHold::query）用替身，計時照真的跑（約 25 秒）。
//   pwsh moonlight-qt\tests\host_action_flow\run_tests.ps1
#include "hostactionflow.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>

#include <atomic>
#include <cstdio>

void testLogLine(const char*, const char*) {}  // vr_preflight/stubs/SDL_compat.h 的 log 出口

namespace {
std::atomic<int> g_State{0};  // VrHostHold::State
std::atomic<bool> g_NoDialog{false};
std::atomic<int> g_DelayMs{0};
std::atomic<int> g_FailFirst{0};
std::atomic<int> g_Queries{0};
std::atomic<int> g_Cancels{0};
int g_Desktop = 0;
int g_Vr = 0;
int g_Bad = 0;

void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_Bad += ok ? 0 : 1;
}

template<class F>
bool pump(int ms, F&& done)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (done()) {
            return true;
        }
        QThread::msleep(5);
    }
    return done();
}

void reset(VrHostHold::State s, bool noDialog, int delayMs = 0, int failFirst = 0)
{
    g_State = static_cast<int>(s);
    g_NoDialog = noDialog;
    g_DelayMs = delayMs;
    g_FailFirst = failFirst;
    g_Queries = g_Cancels = 0;
    g_Desktop = g_Vr = 0;
}
}  // namespace

namespace VrHostHold {
Status query(const Target&, bool cancel, int)
{
    if (cancel) {
        g_Cancels++;
        return Status();
    }
    g_Queries++;
    QThread::msleep(static_cast<unsigned long>(g_DelayMs.load()));
    Status st;
    if (g_FailFirst > 0) {
        g_FailFirst--;
        return st;
    }
    st.state = static_cast<State>(g_State.load());
    st.task = QStringLiteral("KickingOtherSession");
    st.noDialog = g_NoDialog;
    return st;
}
const char* stateName(State) { return "x"; }
}  // namespace VrHostHold

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    HostActionFlow* f = HostActionFlow::get();
    QObject::connect(f, &HostActionFlow::desktopRequested, [] { g_Desktop++; });
    QObject::connect(f, &HostActionFlow::vrRequested, [] { g_Vr++; });
    using S = VrHostHold::State;

    // 主機上有對話框：照舊倒數後開桌面
    reset(S::Waiting, false);
    f->begin(QStringLiteral("Game"), VrHostHold::Target());
    check(pump(4000, [] { return g_Desktop > 0; }) && !f->accountInUse(), "a dialog on the host still opens the desktop");
    f->cancel();
    pump(300, [] { return g_Cancels > 0; });

    // 主機上沒有對話框：不開桌面，停在面板；再開一次不送取消
    reset(S::Waiting, true);
    f->begin(QStringLiteral("Game"), VrHostHold::Target());
    pump(4500, [] { return false; });
    check(g_Desktop == 0 && f->stage() == HostActionFlow::StageStillWaiting && f->accountInUse(), "no dialog: stays on the panel");
    f->startAgain();
    check(g_Vr == 1 && f->stage() == HostActionFlow::StageNone && g_Cancels == 0, "start again relaunches without cancelling");

    // 第一次查詢失敗、第二次比倒數晚回來：等到知道了才決定
    reset(S::Waiting, true, 2200, 1);
    f->begin(QStringLiteral("Game"), VrHostHold::Target());
    pump(5500, [] { return false; });
    check(g_Desktop == 0 && f->stage() == HostActionFlow::StageStillWaiting, "a slow first answer does not open the desktop early");

    // 停在面板上時定時問：查不到不關、主機 ready 就回 VR
    reset(S::Unknown, true);
    pump(6500, [] { return false; });
    check(g_Queries >= 1 && f->stage() == HostActionFlow::StageStillWaiting, "an unanswered poll keeps the panel");
    g_State = static_cast<int>(S::Ready);
    check(pump(6500, [] { return g_Vr == 1; }) && f->stage() == HostActionFlow::StageNone, "ready goes back to VR");

    std::printf("bad=%d\n", g_Bad);
    return g_Bad == 0 ? 0 : 1;
}
