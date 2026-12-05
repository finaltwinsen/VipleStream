// §TS-RELAY：真的 VrPreflightCheck（app/backend/vrpreflightcheck.cpp）接上假的打洞函式。
// 往返時間用 --vr-test-preflight 的腳本給，VPN 路徑由測試決定什麼時候從中繼變直連；不連線、不碰 Tailscale。
// 建置：同目錄的 run_qt_test.ps1（Qt Core＋Network，SDL_compat.h 用 ../vr_preflight/stubs 的替身）。約 35 秒。

#include "vrpreflightcheck.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QStringList>

#include <cstdio>
#include <functional>

static QStringList g_Log;

void testLogLine(const char* level, const char* line)
{
    Q_UNUSED(level);
    g_Log << QString::fromUtf8(line);
}

namespace {

int g_Checks = 0;
int g_Failures = 0;
const char* g_Case = "";

void check(bool ok, const char* expr, int line)
{
    g_Checks++;
    if (!ok) {
        g_Failures++;
        printf("FAIL %s (line %d): %s\n", g_Case, line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void beginCase(const char* name)
{
    g_Case = name;
    g_Log.clear();
    printf("-- %s\n", name);
}

bool logHas(const char* needle)
{
    for (const QString& l : std::as_const(g_Log)) {
        if (l.contains(QLatin1String(needle))) {
            return true;
        }
    }
    return false;
}

bool waitFor(const std::function<bool()>& cond, int timeoutMs)
{
    QElapsedTimer t;
    t.start();
    while (!cond()) {
        if (t.elapsed() > timeoutMs) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    return true;
}

// 假的 VPN：測試直接改 path
struct FakeVpn {
    int path = 0;
    int starts = 0;
    int stops = 0;
    int hostPunches = 0;
    bool isVpnAddress = true;
    QString startedHost;
    QString punchedHost;

    VrPreflightPunchHooks hooks()
    {
        VrPreflightPunchHooks h;
        h.start = [this](const QString& host) {
            if (!isVpnAddress) {
                return false;
            }
            starts++;
            startedHost = host;
            return true;
        };
        h.stop = [this]() { stops++; };
        h.path = [this]() { return path; };
        h.hostPunch = [this](const QString& host) {
            hostPunches++;
            punchedHost = host;
        };
        return h;
    }
};

struct Watch {
    int proceed = 0;
    int cancelled = 0;
    int changed = 0;
    explicit Watch(VrPreflightCheck* c)
    {
        QObject::connect(c, &VrPreflightCheck::proceed, c, [this]() { proceed++; });
        QObject::connect(c, &VrPreflightCheck::cancelled, c, [this]() { cancelled++; });
        QObject::connect(c, &VrPreflightCheck::changed, c, [this]() { changed++; });
    }
};

const QString kHost = QStringLiteral("100.64.0.9");

void testRelayThenDirect()
{
    beginCase("relay -> both ends punch -> direct -> starts on the first good probe");
    FakeVpn vpn;
    vpn.path = 2;
    VrPreflightCheck::setPunchHooks(vpn.hooks());
    CHECK(VrPreflightCheck::setTestScript(QStringLiteral("81*3,24")));

    VrPreflightCheck c;
    Watch w(&c);
    QElapsedTimer t;
    t.start();
    CHECK(c.begin(kHost, 47989));
    CHECK(vpn.starts == 0);                                  // 還在量開頭那幾次：不碰 VPN
    CHECK(waitFor([&]() { return c.waiting(); }, 2000));
    CHECK(vpn.starts == 1);                                  // 判定太慢的那一刻就開始
    CHECK(vpn.startedHost == kHost);
    CHECK(waitFor([&]() { return c.pathView() == 1; }, 1000));   // 「正在建立直接連線」
    CHECK(vpn.hostPunches == 1);                             // 一看到中繼就請主機也打
    CHECK(vpn.punchedHost == kHost);
    CHECK(logHas("preflight: path: watching the VPN path to the host"));
    CHECK(logHas("preflight: path: relay - trying to get a direct connection"));
    CHECK(w.proceed == 0);

    // 約 1 秒後打通
    CHECK(!waitFor([&]() { return w.proceed > 0; }, 700));
    vpn.path = 1;
    CHECK(waitFor([&]() { return w.proceed == 1; }, 1500)); // 不等下一個 2 秒、也不等連續三次
    printf("    started %lld ms after the request\n", static_cast<long long>(t.elapsed()));
    CHECK(t.elapsed() < 2600);
    CHECK(c.pathView() == 3);                                // 結束之後保留，對話框淡出時不換字
    CHECK(!c.busy());
    CHECK(vpn.stops == 1);                                   // 開子行程之前停掉監看
    CHECK(w.cancelled == 0);
    CHECK(logHas("preflight: path: direct"));
    CHECK(logHas("preflight: path: the VPN went from relay to direct after"));
    CHECK(logHas("(fast enough 1/1)"));
    CHECK(logHas("on 1 probes in a row (last 24 ms)"));

    // 下一次檢查從頭來
    const int punches = vpn.hostPunches;
    vpn.path = 1;
    CHECK(VrPreflightCheck::setTestScript(QStringLiteral("20")));
    CHECK(c.begin(kHost, 47989));
    CHECK(waitFor([&]() { return w.proceed == 2; }, 1000));
    CHECK(c.pathView() == 0);
    CHECK(vpn.starts == 1);                                  // 夠快：完全不碰 VPN
    CHECK(vpn.hostPunches == punches);
}

void testRelayStays()
{
    beginCase("relay stays: punching for 25 s, then the choices; the host keeps being asked");
    FakeVpn vpn;
    vpn.path = 2;
    VrPreflightCheck::setPunchHooks(vpn.hooks());
    CHECK(VrPreflightCheck::setTestScript(QStringLiteral("81")));

    VrPreflightCheck c;
    Watch w(&c);
    CHECK(c.begin(kHost, 47989));
    CHECK(waitFor([&]() { return c.pathView() == 1; }, 3000));
    QElapsedTimer t;
    t.start();
    CHECK(!waitFor([&]() { return c.pathView() != 1; }, 23000));
    CHECK(c.waiting());
    CHECK(waitFor([&]() { return c.pathView() == 2; }, 4000));
    printf("    choices shown %lld ms after punching began, host asked %d times\n", static_cast<long long>(t.elapsed()), vpn.hostPunches);
    CHECK(t.elapsed() >= 24000 && t.elapsed() <= 26500);
    CHECK(vpn.hostPunches >= 8 && vpn.hostPunches <= 10);    // 每 3 秒一次
    CHECK(logHas("preflight: path: still on the relay - showing the choices"));
    CHECK(w.proceed == 0);
    CHECK(vpn.stops == 0);

    // 夠快的量測不會因為「還在中繼」被擋：連續三次照樣自動開始（這裡不等，直接讓使用者決定）
    c.startAnyway();
    CHECK(w.proceed == 1);
    CHECK(vpn.stops == 1);
    CHECK(c.pathView() == 2);
    const int punches = vpn.hostPunches;
    CHECK(!waitFor([&]() { return vpn.hostPunches != punches; }, 3500));   // 結束之後不再請主機打
}

void testCancelWhilePunching()
{
    beginCase("cancel while punching stops the watch");
    FakeVpn vpn;
    vpn.path = 2;
    VrPreflightCheck::setPunchHooks(vpn.hooks());
    CHECK(VrPreflightCheck::setTestScript(QStringLiteral("120")));
    {
        VrPreflightCheck c;
        Watch w(&c);
        CHECK(c.begin(kHost, 47989));
        CHECK(waitFor([&]() { return c.pathView() == 1; }, 3000));
        c.cancel("the user");
        CHECK(w.cancelled == 1);
        CHECK(vpn.stops == 1);

        // 還在等的時候物件被刪掉：一樣要停
        CHECK(c.begin(kHost, 47989));
        CHECK(waitFor([&]() { return c.pathView() == 1; }, 3000));
        CHECK(vpn.starts == 2);
    }
    CHECK(vpn.stops == 2);
}

void testNotVpnAndNoHooks()
{
    beginCase("not a VPN address: nothing to recover, behaves as before");
    FakeVpn vpn;
    vpn.isVpnAddress = false;
    vpn.path = 2;
    VrPreflightCheck::setPunchHooks(vpn.hooks());
    CHECK(VrPreflightCheck::setTestScript(QStringLiteral("150")));
    {
        VrPreflightCheck c;
        Watch w(&c);
        CHECK(c.begin(QStringLiteral("192.0.2.7"), 47989));
        CHECK(waitFor([&]() { return c.waiting(); }, 2000));
        CHECK(!waitFor([&]() { return c.pathView() != 0; }, 1200));
        CHECK(vpn.hostPunches == 0);
        CHECK(logHas("preflight: path: the host address is not a VPN address"));
        c.cancel("the user");
        CHECK(vpn.stops == 0);                               // 沒有開始過就不 stop
    }

    beginCase("no hooks installed: behaves as before");
    VrPreflightCheck::setPunchHooks(VrPreflightPunchHooks());
    {
        VrPreflightCheck c;
        Watch w(&c);
        CHECK(c.begin(kHost, 47989));
        CHECK(waitFor([&]() { return c.waiting(); }, 2000));
        CHECK(!waitFor([&]() { return c.pathView() != 0; }, 800));
        CHECK(!logHas("preflight: path:"));
        c.cancel("the user");
        CHECK(w.cancelled == 1);
    }

    beginCase("path unknown (cannot read the VPN state): stays on the old screen, no host requests");
    FakeVpn blind;
    blind.path = 0;
    VrPreflightCheck::setPunchHooks(blind.hooks());
    {
        VrPreflightCheck c;
        Watch w(&c);
        CHECK(c.begin(kHost, 47989));
        CHECK(waitFor([&]() { return c.waiting(); }, 2000));
        CHECK(blind.starts == 1);
        CHECK(!waitFor([&]() { return c.pathView() != 0; }, 1200));
        CHECK(blind.hostPunches == 0);
        c.cancel("the user");
        CHECK(blind.stops == 1);
    }
    VrPreflightCheck::setPunchHooks(VrPreflightPunchHooks());
    CHECK(VrPreflightCheck::setTestScript(QString()));
}

}  // namespace

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    testRelayThenDirect();
    testCancelWhilePunching();
    testNotVpnAndNoHooks();
    testRelayStays();
    printf("ts_relay preflight punch: %d checks, %d failure(s)\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
