// §CM-TASK-GATE：命令列動作結束時，背景的「加入電腦」工作還在跑的整合測試。
//
// 編的是真的 ComputerManager／ComputerSeeker／NvHTTP／CliListApps／CliPair（見 run.sh），主機、STUN 與連線測試是假的。
// 每個情境一個行程（QCoreApplication 只能建一次），以 AddressSanitizer 執行：碰到已釋放的 manager 或 NvComputer 會直接
// 結束並印出位置。情境：
//   list-unpaired   list <位址>：新主機、還沒配對。印完訊息就刪 manager；同網段由 mDNS 找到的主機還在背景處理
//   list-own-stun   同上，但找到主機的是輪詢（狀態剛好變了）：加入這台主機的工作自己還在 STUN，做完要寫回主機物件
//   list-by-name    list <名稱>：輪詢用存檔的位址先找到主機；另一邊照名稱直接連的那一次還在等逾時
//   pair-starting   pair <位址>：主機的服務剛起來（503），背景工作睡 5 秒再試；10 秒找不到主機就結束
//   exit-mdns       一般結束（quit、stream、圖形介面）：mDNS 找到的主機還在另一個執行緒池處理
//   exit-mdns-late  同上，但那個工作在「準備結束」的通知之後才開始連、主機又不回應：只能靠 5 秒逾時結束，不可以卡住行程
#include "backend/computermanager.h"
#include "cli/listapps.h"
#include "cli/pair.h"
#include "settings/streamingpreferences.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSettings>
#include <QThreadPool>
#include <QTimer>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

// ── 假的外部相依（stubs.cpp 用到）──
std::atomic<int> g_StunMs[2] {};              // 第 1 次、第 2 次以後的 STUN 各要多久
std::atomic<int> g_StunCalls {0};
std::atomic<long long> g_StunDoneAt {-1};     // 最後一次 STUN 做完的時間
std::atomic<int> g_PortTests {0};
QElapsedTimer g_Clock;

namespace {

const char* const kHostIp = "10.99.0.1";    // run.sh 在自己的網路命名空間裡設給 lo
const char* const kDeadIp = "10.99.0.9";    // 同網段、沒有人回應：連線會一直等到逾時
const char* const kHostUuid = "00000000-1111-2222-3333-444444444444";

int g_Failures = 0;
std::atomic<long long> g_ManagerGoneAt {-1};

void check(bool ok, const char* what)
{
    if (!ok) {
        g_Failures++;
        std::printf("  FAIL %s\n", what);
    }
}

struct Reply {
    int delayMs = 0;
    int status = 200;
    int runningGame = 0;
};

std::string serverInfo(int runningGame)
{
    return std::string("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root status_code=\"200\">") +
           "<hostname>FAKEHOST</hostname><appversion>7.1.431.-1</appversion><GfeVersion>3.23.0.74</GfeVersion>"
           "<uniqueid>" + kHostUuid + "</uniqueid><HttpsPort>47984</HttpsPort><ExternalPort>47989</ExternalPort>"
           "<mac>00:00:00:00:00:00</mac><LocalIP>" + kHostIp + "</LocalIP><PairStatus>0</PairStatus>"
           "<currentgame>" + std::to_string(runningGame) + "</currentgame><state>" +
           (runningGame != 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE") + "</state></root>";
}

// 只懂 /serverinfo 的明文 HTTP 伺服器。第 n 次連線照 script(n) 決定延遲與狀態碼
class FakeHost
{
public:
    explicit FakeHost(std::function<Reply(int)> script) : m_Script(std::move(script))
    {
        m_Fd = ::socket(AF_INET, SOCK_STREAM, 0);
        int on = 1;
        ::setsockopt(m_Fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        sockaddr_in a {};
        a.sin_family = AF_INET;
        a.sin_port = htons(47989);
        ::inet_pton(AF_INET, kHostIp, &a.sin_addr);
        if (::bind(m_Fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(m_Fd, 16) != 0) {
            std::printf("cannot listen on %s:47989 - run this through run.sh\n", kHostIp);
            std::_Exit(2);
        }
        m_Thread = std::thread([this] { accept(); });
    }
    ~FakeHost()
    {
        m_Stop = true;
        m_Thread.join();
        for (std::thread& t : m_Clients) {
            t.join();
        }
        ::close(m_Fd);
    }

private:
    void accept()
    {
        for (int n = 0; !m_Stop;) {
            pollfd p {m_Fd, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) {
                continue;
            }
            const int c = ::accept(m_Fd, nullptr, nullptr);
            if (c < 0) {
                continue;
            }
            const Reply r = m_Script(n++);
            m_Clients.emplace_back([this, c, r] {
                char buf[4096];
                (void)!::read(c, buf, sizeof(buf));
                for (int waited = 0; waited < r.delayMs && !m_Stop; waited += 20) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                const std::string body = r.status == 200 ? serverInfo(r.runningGame) : std::string();
                const std::string head = "HTTP/1.1 " + std::to_string(r.status) + " X\r\nContent-Type: text/xml\r\nConnection: close\r\n"
                                         "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
                (void)!::send(c, (head + body).data(), head.size() + body.size(), MSG_NOSIGNAL);
                ::close(c);
            });
        }
    }

    std::function<Reply(int)> m_Script;
    int m_Fd = -1;
    std::atomic<bool> m_Stop {false};
    std::thread m_Thread;
    std::vector<std::thread> m_Clients;
};

ComputerManager* newManager()
{
    auto* cm = new ComputerManager(StreamingPreferences::get());
    QObject::connect(cm, &QObject::destroyed, [] { g_ManagerGoneAt = g_Clock.elapsed(); });
    return cm;
}

// main.cpp 在 app.exec() 之後做的事：等兩個執行緒池，各最多 30 秒
long long waitLikeMain()
{
    const long long t0 = g_Clock.elapsed();
    QThreadPool::globalInstance()->waitForDone(30000);
    ComputerManager::waitForMdnsTasks(30000);
    return g_Clock.elapsed() - t0;
}

void saveHost(const char* name, const char* ip)
{
    QSettings s;
    s.beginWriteArray("hosts");
    s.setArrayIndex(0);
    s.setValue("hostname", name);
    s.setValue("customname", true);
    s.setValue("uuid", kHostUuid);
    s.setValue("localaddress", ip);
    s.setValue("localport", 47989);
    s.endArray();
    s.sync();
}

void listUnpaired(QCoreApplication& app)
{
    FakeHost host([](int) { return Reply {}; });
    g_StunMs[0] = 400;
    g_StunMs[1] = 1500;
    CliListApps::Launcher launcher(QString::fromLatin1(kHostIp), ListCommandLineParser());
    ComputerManager* cm = newManager();
    launcher.execute(cm);
    // startPolling() 開的 mDNS 探索在這裡用不了（命名空間裡沒有多播），直接送它找到主機時會做的那一步
    QTimer::singleShot(150, &app, [cm] {
        cm->addNewHost(NvAddress(QHostAddress(QString::fromLatin1(kHostIp)), 47989), true, QStringLiteral("FAKEHOST"));
    });
    const int rc = app.exec();
    const long long gone = g_ManagerGoneAt;
    waitLikeMain();
    check(rc == -1, "list on an unpaired computer returns -1");
    check(g_StunCalls == 2, "both add-computer tasks reached the STUN step");
    check(gone >= 0 && g_StunDoneAt > gone, "the manager was gone while the mDNS task was still in STUN (the race was exercised)");
}

void listOwnStun(QCoreApplication& app)
{
    // 第 2 次起回報有遊戲在跑：輪詢發現狀態變了，比加入主機的那個工作先通知
    FakeHost host([](int n) { return Reply {0, 200, n == 0 ? 0 : 7}; });
    g_StunMs[0] = 1500;
    CliListApps::Launcher launcher(QString::fromLatin1(kHostIp), ListCommandLineParser());
    launcher.execute(newManager());
    const int rc = app.exec();
    const long long gone = g_ManagerGoneAt;
    const long long waited = waitLikeMain();
    check(rc == -1, "list on an unpaired computer returns -1");
    check(g_StunCalls == 1, "the add-computer task reached the STUN step");
    check(gone >= 0 && g_StunDoneAt > gone, "the manager was gone before STUN answered (the race was exercised)");
    check(waited < 5000, "the process does not hang on exit");
}

void listByName(QCoreApplication& app)
{
    FakeHost host([](int) { return Reply {}; });
    // 名稱解析不到的主機：用一個沒有人回應的位址當名稱，連線會等到逾時（5 秒）
    saveHost(kDeadIp, kHostIp);
    CliListApps::Launcher launcher(QString::fromLatin1(kDeadIp), ListCommandLineParser());
    launcher.execute(newManager());
    const int rc = app.exec();
    const long long gone = g_ManagerGoneAt;
    const long long waited = waitLikeMain();
    check(rc == -1, "list finds the saved computer by name and reports that it is not paired");
    check(gone >= 0 && gone < 4000, "the manager was gone while the direct connection was still waiting");
    check(waited < 5000, "the process does not hang on exit");
}

void pairStarting(QCoreApplication& app)
{
    // 第 1 次：4 秒後回 503；背景工作睡 5 秒再連一次（約第 9 秒），這一次不回應。10 秒到，pair 放棄
    FakeHost host([](int n) { return n == 0 ? Reply {4000, 503} : Reply {20000, 200}; });
    CliPair::Launcher launcher(QString::fromLatin1(kHostIp), QStringLiteral("1234"));
    ComputerManager* cm = newManager();
    // 同 main.cpp 的 finishPair
    const auto finish = [&app, cm](int rc) {
        QTimer::singleShot(0, &app, [&app, cm, rc] {
            delete cm;
            app.exit(rc);
        });
    };
    QObject::connect(&launcher, &CliPair::Launcher::failed, [finish](QString) { finish(1); });
    QObject::connect(&launcher, &CliPair::Launcher::success, [finish] { finish(0); });
    launcher.execute(cm);
    const int rc = app.exec();
    const long long gone = g_ManagerGoneAt;
    const long long waited = waitLikeMain();
    check(rc == 1, "pair gives up when the computer does not come up in time");
    check(gone >= 9000, "the manager was deleted at the 10 s seek timeout");
    check(waited < 6000, "the process does not hang on exit");
}

void exitMdns(QCoreApplication& app)
{
    FakeHost host([](int) { return Reply {}; });
    g_StunMs[0] = 3000;
    ComputerManager* cm = newManager();
    cm->addNewHost(NvAddress(QHostAddress(QString::fromLatin1(kHostIp)), 47989), true, QStringLiteral("FAKEHOST"));
    QTimer::singleShot(1500, &app, [&app] { app.exit(0); });  // 這時 /serverinfo 早就拿到了，正在等 STUN
    const int rc = app.exec();
    const long long waited = waitLikeMain();
    delete cm;  // main 返回時：QML 引擎帶著 ComputerManager 一起解構，app 在它之後
    check(rc == 0, "normal exit");
    check(waited < 5000, "the process does not hang on exit");
    check(g_StunCalls == 1 && g_StunDoneAt >= 0, "the mDNS task was still in STUN at exit and was allowed to finish");
}

void exitMdnsLate(QCoreApplication& app)
{
    // 接了連線、但不回應。不收掉它：關掉連線會讓那個工作提早結束，就不是「主機不回應」了
    new FakeHost([](int) { return Reply {300000, 200}; });
    ComputerManager* cm = newManager();
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [cm] {
        cm->addNewHost(NvAddress(QHostAddress(QString::fromLatin1(kHostIp)), 47989), true, QStringLiteral("FAKEHOST"));
    });
    QTimer::singleShot(300, &app, [&app] { app.exit(0); });
    const int rc = app.exec();
    // main 在這中間還有別的收尾；讓那個工作先連上去，不然它還沒開始就發現 manager 收掉了
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const long long waited = waitLikeMain();
    delete cm;
    check(rc == 0, "normal exit");
    check(waited > 3000 && waited < 9000, "the request started after aboutToQuit ends with its own timeout");
}

}  // namespace

int main(int argc, char** argv)
{
    const std::string scenario = argc > 1 ? argv[1] : "";
    g_Clock.start();
    QCoreApplication::setOrganizationName(QStringLiteral("VipleCliExitTest"));
    QCoreApplication::setApplicationName(QStringLiteral("VipleCliExitTest"));
    {
        QCoreApplication app(argc, argv);
        StreamingPreferences* prefs = StreamingPreferences::get();
        prefs->enableMdns = false;
        prefs->autoWakeOnLan = false;
        prefs->detectNetworkBlocking = true;
        prefs->relayUrl.clear();
        if (scenario == "list-unpaired") {
            listUnpaired(app);
        }
        else if (scenario == "list-own-stun") {
            listOwnStun(app);
        }
        else if (scenario == "list-by-name") {
            listByName(app);
        }
        else if (scenario == "pair-starting") {
            pairStarting(app);
        }
        else if (scenario == "exit-mdns") {
            exitMdns(app);
        }
        else if (scenario == "exit-mdns-late") {
            exitMdnsLate(app);
        }
        else {
            std::printf("unknown scenario \"%s\"\n", scenario.c_str());
            return 2;
        }
    }  // app 的解構會等 mDNS 用的那個執行緒池，那時候 Qt 已經不派送事件：還有工作沒做完就會永遠卡在這裡
    std::printf("%s: %s (manager gone at %lld ms, %d STUN call(s), %d port test(s), done at %lld ms)\n", scenario.c_str(),
                g_Failures == 0 ? "PASS" : "FAIL", static_cast<long long>(g_ManagerGoneAt), g_StunCalls.load(), g_PortTests.load(),
                g_Clock.elapsed());
    return g_Failures == 0 ? 0 : 1;
}
