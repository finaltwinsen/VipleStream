// §HOTSPOT-5G-FALLBACK 的流程測試（只在 Linux）：真的 FrameHotspot 對一個假的 softapmanager。
// build.sh 從產品的 framehotspot.h 產生 framehotspot_test.h：socket／laststate 換到暫存目錄、讀頻率的函式換成 testMhz()、
// 幾個等待秒數縮短。產品的檔案裡沒有任何測試用的開關。
#include <string>
int testMhz(const char* ifName);
#include "framehotspot_test.h"

#include <mutex>
#include <sys/wait.h>

static int g_fail = 0;
#define CHECK(c)                                                       \
    do {                                                               \
        if (!(c)) {                                                    \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);    \
            ++g_fail;                                                  \
        }                                                              \
    } while (0)

static std::string g_dir;
static const char* kSix = "create\tTestAp\tnotarealkey\thbs6\tnoroute\t--hidden";
static const char* kScs = "create\tTestAp\tnotarealkey\tscs\tnoroute\t--hidden";

static std::string slurp(const std::string& p)
{
    std::string s;
    if (FILE* f = fopen(p.c_str(), "r")) {
        char b[4096];
        const size_t n = fread(b, 1, sizeof(b), f);
        s.assign(b, n);
        fclose(f);
    }
    return s;
}
static void spit(const std::string& p, const std::string& s)
{
    if (FILE* f = fopen(p.c_str(), "w")) {
        fwrite(s.data(), 1, s.size(), f);
        fclose(f);
    }
}
static std::string data(const char* name) { return g_dir + "/viplestream/" + name; }

// 頻率放在檔案裡：子行程也讀得到
int testMhz(const char* ifName) { return atoi(slurp(g_dir + "/mhz-" + ifName).c_str()); }
static void home(int mhz) { spit(g_dir + "/mhz-wlan0", std::to_string(mhz)); }

// 假的 softapmanager：另一個行程，狀態與收到的指令都寫檔
static void serve()
{
    const std::string path = g_dir + "/softapmanager.socket";
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un sa {};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
    unlink(path.c_str());
    if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0 || listen(fd, 8) != 0) {
        _exit(9);
    }
    int upIn = 0;
    for (;;) {
        const int c = accept(fd, nullptr, nullptr);
        char b[1024] = {};
        const ssize_t n = recv(c, b, sizeof(b) - 1, 0);
        const std::string cmd(b, n > 0 ? static_cast<size_t>(n) : 0);
        std::string st = slurp(g_dir + "/state");
        std::string r;
        if (cmd == "status") {
            if (st == "1" && --upIn <= 0) {
                spit(g_dir + "/state", st = "2");
                const bool scs = slurp(g_dir + "/softapmanager.laststate").find("\tscs\t") != std::string::npos;
                spit(g_dir + "/mhz-wlanap", scs ? slurp(g_dir + "/mhz-wlan0") : "6135");
            }
            r = st == "2" ? "2\tSoftAP Running\tTestAp\tnotarealkey" : st == "1" ? "1\tCreating" : "0\tDisabled.";
        }
        else {
            if (FILE* f = fopen((g_dir + "/cmds").c_str(), "a")) {
                fputs((cmd + "\n").c_str(), f);
                fclose(f);
            }
            if (cmd == "teardown") {
                spit(g_dir + "/state", "0");
                spit(g_dir + "/mhz-wlanap", "0");
                r = "1\tTearing down";
            }
            else if (st != "0" || !slurp(g_dir + "/refuse-create").empty()) {
                r = "3\tBusy";  // 沒有先 teardown
            }
            else {
                spit(g_dir + "/softapmanager.laststate", cmd + "\n");
                spit(g_dir + "/state", "1");
                upIn = 3;
                r = "1\tCreating";
            }
        }
        send(c, r.data(), r.size(), MSG_NOSIGNAL);
        close(c);
    }
}

// 剛 create 的熱點起來了（不等假伺服器自己數）
static void apUp()
{
    spit(g_dir + "/state", "2");
    const bool scs = slurp(g_dir + "/softapmanager.laststate").find("\tscs\t") != std::string::npos;
    spit(g_dir + "/mhz-wlanap", scs ? slurp(g_dir + "/mhz-wlan0") : "6135");
}

static std::string takeCmds()
{
    const std::string s = slurp(g_dir + "/cmds");
    unlink((g_dir + "/cmds").c_str());
    std::string out;
    for (size_t p = 0; p < s.size();) {
        const size_t nl = s.find('\n', p);
        const std::string line = s.substr(p, nl - p);
        out += line == "teardown" ? "T " : line == kSix ? "6 " : line == kScs ? "5 " : "? ";
        p = nl + 1;
    }
    return out;
}

static void reset(const char* state, int homeMhz)
{
    for (const char* n : {"hotspot-paused", "hotspot-opened", "hotspot-nojoin", "hotspot-need5"}) {
        unlink(data(n).c_str());
    }
    unlink((g_dir + "/refuse-create").c_str());
    spit(g_dir + "/state", state);
    spit(g_dir + "/softapmanager.laststate", std::string(kSix) + "\n");
    spit(g_dir + "/mhz-wlanap", state[0] == '2' ? "6135" : "0");
    home(homeMhz);
    takeCmds();
    testLog().clear();
}

static void open(FrameHotspot& h, const char* host)
{
    std::string s = "TestAp", k = "notarealkey";
    h.pauseIfUnused(false);
    h.setServerReports(true);
    h.openForLan(s, k, host);
}
static unsigned g_seq = 0;
static void status(FrameHotspot& h, int state, int flags) { h.onHostStatus(state, flags, 1, 0, 10, 0, ++g_seq); }
static bool waitSwitch(FrameHotspot& h)
{
    for (int i = 0; i < 400 && h.reopenRunning(); ++i) {
        if (h.finishReopen()) {
            return true;
        }
        usleep(25000);
    }
    return false;
}
static bool info(FrameHotspot& h, int json, int* band, int* ch)
{
    int auth = 0;
    return h.infoOverride(json, json == 6 ? 37 : 149, band, ch, &auth) && auth == VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE;
}
// 主迴圈的一輪（回報已經另外餵）
static void loop(FrameHotspot& h, int link)
{
    h.tick(link);
    h.pauseIfIdle(link);
}
// 在子行程跑一場（擁有者是這個測試行程＝App）
template<class F> static void child(F f)
{
    fflush(stdout);
    const pid_t p = fork();
    if (p == 0) {
        g_fail = 0;
        f();
        fflush(stdout);
        _exit(g_fail != 0 ? 1 : 0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

constexpr int kNeed = VIPLE_VR_HS_F_NEED_5GHZ;

int main()
{
    const char* run = getenv("VIPLE_TEST_RUN");  // build.sh 建的暫存目錄
    if (run == nullptr || run[0] != '/') {
        return 2;
    }
    g_dir = run;
    setenv("XDG_DATA_HOME", g_dir.c_str(), 1);
    mkdir((g_dir + "/viplestream").c_str(), 0700);
    const pid_t srv = fork();
    if (srv == 0) {
        serve();
    }
    usleep(200000);
    int band = 0, ch = 0;

    // A：使用者自己開的 6 GHz；host 要 5 GHz → 切一次、連上、結束還原
    reset("2", 5745);
    {
        FrameHotspot h;
        open(h, "hostA");
        CHECK(takeCmds().empty() && h.advertiseToHost() && !info(h, 6, &band, &ch));
        status(h, VIPLE_VR_HS_TRYING, 0);
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(h.reopenRunning() && !h.advertiseToHost() && h.waitingForHost());
        CHECK(waitSwitch(h) && takeCmds() == "T 5 ");
        CHECK(slurp(data("hotspot-paused")).find(kSix) != std::string::npos && slurp(data("hotspot-paused")).find("scs") == std::string::npos);
        CHECK(h.advertiseToHost() && info(h, 6, &band, &ch) && band == 5 && ch == 149);
        CHECK(slurp(data("hotspot-nojoin")).empty());
        status(h, VIPLE_VR_HS_UNREACHABLE, 0);  // 切換期間的舊結論
        CHECK(slurp(data("hotspot-nojoin")).empty());
        status(h, VIPLE_VR_HS_TRYING, 0);
        loop(h, 0);
        status(h, VIPLE_VR_HS_JOINED, 0);
        home(5180);  // 連著的時候家用換頻道：不更新，host 才不會重來一輪
        spit(g_dir + "/mhz-wlanap", "5180");
        CHECK(info(h, 5, &band, &ch) && ch == 149);
        status(h, VIPLE_VR_HS_LEFT, 0);
        CHECK(info(h, 5, &band, &ch) && ch == 36);
        status(h, VIPLE_VR_HS_JOINED, 0);
        sleep(3);
        loop(h, 1);
        CHECK(takeCmds().empty());
        h.resume();
        CHECK(takeCmds() == "T 6 " && slurp(data("hotspot-paused")).empty());
        CHECK(slurp(g_dir + "/softapmanager.laststate").find("hbs6") != std::string::npos);
    }
    CHECK(FrameHotspot::usedFiveGHz() && FrameHotspot::allHostsHeldOff({"hostA"}) && !FrameHotspot::allHostsHeldOff({"hostA", "hostB"}));

    // B：下一場同一台：一開場就切；這次連不上 → 期限到暫停，不切回來，結束只還原一次；再下一場照退避、不再切
    spit(g_dir + "/state", "2");
    home(5745);
    {
        FrameHotspot h;
        open(h, "hostA");
        CHECK(h.reopenRunning() && waitSwitch(h) && takeCmds() == "T 5 ");
        status(h, VIPLE_VR_HS_TRYING, 0);
        loop(h, 0);
        CHECK(takeCmds().empty() && h.waitingForHost());
        sleep(3);
        loop(h, 0);
        CHECK(takeCmds() == "T " && !h.advertiseToHost() && h.takeStateToSend() == VIPLE_VR_HOTSPOT_STATE_CLOSED);
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(!h.reopenRunning() && takeCmds().empty());
        CHECK(slurp(data("hotspot-nojoin")).find("hostA") != std::string::npos);
        h.resume();
        CHECK(takeCmds() == "6 ");
    }
    spit(g_dir + "/state", "2");
    sleep(1);
    {
        FrameHotspot h;
        open(h, "hostA");
        CHECK(!h.reopenRunning() && takeCmds().empty());
    }

    // B2：切過之後 host 給了結論（連不到）→ 暫停、記失敗
    reset("2", 5745);
    {
        FrameHotspot h;
        open(h, "hostA");
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(waitSwitch(h) && takeCmds() == "T 5 ");
        status(h, VIPLE_VR_HS_TRYING, 0);
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(!h.reopenRunning());
        sleep(2);
        loop(h, 0);
        CHECK(takeCmds() == "T " && slurp(data("hotspot-nojoin")).find("hostA\tR\t1\t") == 0);
        h.resume();
        CHECK(takeCmds() == "6 ");
    }

    // C：家用不在 5 GHz、讀不到：不切，照原本的流程暫停＋紀錄
    for (const int mhz : {2437, 0, 6135}) {
        reset("2", mhz);
        FrameHotspot h;
        open(h, "hostA");
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(!h.reopenRunning() && slurp(data("hotspot-nojoin")).find("hostA") == 0);
        sleep(2);
        loop(h, 0);
        CHECK(takeCmds() == "T ");
        h.resume();
        CHECK(takeCmds() == "6 ");
    }

    // C2：家用在 6 GHz、熱點（hbs6）其實開在 5 GHz：第一則就送 5 GHz；host 還說要 5 GHz 時不切、不記失敗、重新等
    reset("2", 6135);
    spit(g_dir + "/mhz-wlanap", "5180");
    {
        FrameHotspot h;
        open(h, "hostA");
        CHECK(info(h, 6, &band, &ch) && band == 5 && ch == 36);
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(!h.reopenRunning() && h.advertiseToHost() && h.waitingForHost());
        CHECK(info(h, 6, &band, &ch) && band == 5 && ch == 36);
        status(h, VIPLE_VR_HS_TRYING, 0);
        loop(h, 0);
        status(h, VIPLE_VR_HS_JOINED, 0);
        spit(g_dir + "/mhz-wlanap", "0");
        CHECK(info(h, 6, &band, &ch) && band == 5 && ch == 36);  // 連著的時候內容不變
        sleep(3);
        loop(h, 1);
        CHECK(takeCmds().empty() && slurp(data("hotspot-nojoin")).empty() && slurp(data("hotspot-paused")).empty());
        h.resume();
        CHECK(takeCmds().empty());
    }
    // 同上，但一直沒連上：期限到照樣暫停、記一筆，結束還原
    reset("2", 6135);
    spit(g_dir + "/mhz-wlanap", "5180");
    {
        FrameHotspot h;
        open(h, "hostA");
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        status(h, VIPLE_VR_HS_TRYING, 0);
        loop(h, 0);
        CHECK(takeCmds().empty());
        sleep(3);
        loop(h, 0);
        CHECK(takeCmds() == "T " && slurp(data("hotspot-nojoin")).find("hostA") == 0);
        h.resume();
        CHECK(takeCmds() == "6 ");
    }
    // 我們開的：熱點還沒起來就先照家用的頻段送 5 GHz，起來之後補頻道；連不到的舊結論不關它
    reset("0", 6135);
    child([] {
        FrameHotspot h;
        int b = 0, c = 0;
        open(h, "hostA");
        CHECK(takeCmds() == "6 " && info(h, 6, &b, &c) && b == 5 && c == 0);
        apUp();
        spit(g_dir + "/mhz-wlanap", "5200");
        CHECK(info(h, 6, &b, &c) && b == 5 && c == 40);
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(!h.reopenRunning() && h.advertiseToHost() && takeCmds().empty() && slurp(data("hotspot-nojoin")).empty());
        status(h, VIPLE_VR_HS_JOINED, 0);
        loop(h, 1);
        h.resume();
        CHECK(takeCmds().empty());
    });

    // D：切過之後當掉 → recoverStale 還原成原本那一則
    reset("2", 5745);
    child([] {
        FrameHotspot h;
        open(h, "hostA");
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(waitSwitch(h));
        _exit(g_fail ? 1 : 0);  // 不跑解構
    });
    CHECK(takeCmds() == "T 5 " && !slurp(data("hotspot-paused")).empty());
    FrameHotspot::recoverStale();
    CHECK(takeCmds() == "T 6 " && slurp(data("hotspot-paused")).empty());
    FrameHotspot::recoverStale();
    CHECK(takeCmds().empty());

    // E：我們開的（App 擁有）：6 GHz → 5 GHz；同一台下一場接手不重開；換一台改回 6 GHz；再換回來直接 5 GHz；App 結束關掉
    reset("0", 5745);
    child([] {
        FrameHotspot h;
        int b = 0, c = 0;
        open(h, "hostA");
        CHECK(takeCmds() == "6 ");
        apUp();
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(waitSwitch(h));
        CHECK(takeCmds() == "T 5 " && slurp(data("hotspot-paused")).empty() && slurp(data("hotspot-opened")).find("hostA") != std::string::npos);
        CHECK(info(h, 6, &b, &c) && b == 5 && c == 149);
        status(h, VIPLE_VR_HS_JOINED, 0);
        loop(h, 1);
        h.resume();
    });
    CHECK(takeCmds().empty() && slurp(g_dir + "/state") == "2");
    child([] {
        FrameHotspot h;
        int b = 0, c = 0;
        open(h, "hostA");
        CHECK(takeCmds().empty() && h.advertiseToHost() && info(h, 5, &b, &c) && b == 5 && c == 149);
        status(h, VIPLE_VR_HS_JOINED, 0);
        loop(h, 1);
        h.resume();
    });
    child([] {
        FrameHotspot h;
        int b = 0, c = 0;
        open(h, "hostB");
        CHECK(takeCmds() == "T 6 " && info(h, 5, &b, &c) && b == 6 && c == 0);
        status(h, VIPLE_VR_HS_JOINED, 0);
        loop(h, 1);
        h.resume();
    });
    apUp();
    child([] {
        FrameHotspot h;
        int b = 0, c = 0;
        open(h, "hostA");
        CHECK(takeCmds() == "T 5 " && info(h, 6, &b, &c) && b == 5 && c == 149 && !h.reopenRunning());
        // 5 GHz 上也連不到：關掉，不再切。紀錄以秒計，要比 hotspot-need5 晚才算「5 GHz 也失敗過」（真的切換要好幾秒，這裡不到一秒）
        sleep(1);
        status(h, VIPLE_VR_HS_TRYING, 0);
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(takeCmds() == "T " && !h.reopenRunning() && !h.advertiseToHost());
        h.resume();
    });
    CHECK(takeCmds().empty() && slurp(data("hotspot-opened")).empty());
    child([] {
        FrameHotspot h;
        sleep(1);
        open(h, "hostA");  // 退避中：不開
        CHECK(takeCmds().empty() && !h.advertiseToHost());
    });

    // E2：我們開的，5 GHz 期限內沒有連上 → 關掉、記失敗
    reset("0", 5745);
    child([] {
        FrameHotspot h;
        open(h, "hostA");
        apUp();
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(waitSwitch(h) && takeCmds() == "6 T 5 ");
        loop(h, 0);
        sleep(3);
        loop(h, 0);
        CHECK(takeCmds() == "T " && slurp(data("hotspot-nojoin")).find("hostA") == 0);
    });

    // F：切到一半場次就結束：等它做完、照樣還原
    reset("2", 5745);
    {
        FrameHotspot h;
        open(h, "hostA");
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        usleep(700000);
        h.resume();
        const std::string c = takeCmds();
        CHECK(c == "T 5 T 6 " || c.empty());
        CHECK(slurp(data("hotspot-paused")).empty());
        CHECK(slurp(g_dir + "/softapmanager.laststate").find("hbs6") != std::string::npos);
    }

    // G：新的沒開起來：這一場關著，結束還原
    reset("2", 5745);
    {
        FrameHotspot h;
        open(h, "hostA");
        spit(g_dir + "/refuse-create", "1");
        status(h, VIPLE_VR_HS_UNREACHABLE, kNeed);
        CHECK(waitSwitch(h) && !h.advertiseToHost() && h.takeStateToSend() == VIPLE_VR_HOTSPOT_STATE_CLOSED);
        CHECK(slurp(data("hotspot-paused")).find(kSix) != std::string::npos);
        unlink((g_dir + "/refuse-create").c_str());
        takeCmds();
        h.resume();
        CHECK(takeCmds() == "6 " && slurp(data("hotspot-paused")).empty());
    }

    // H：照紀錄暫停的寬限（縮短成 1 秒）：重啟過網卡的「正在連」要多等；同一輪讀到的 JOINED 優先
    reset("2", 5745);
    spit(data("hotspot-nojoin"), "hostC\tR\t1\t" + std::to_string(time(nullptr)) + "\t8\n");
    {
        FrameHotspot h;
        open(h, "hostC");
        CHECK(h.waitingForHost() && h.advertiseToHost());  // 等待期間每秒輪詢
        status(h, VIPLE_VR_HS_TRYING, VIPLE_VR_HS_F_RESTARTED);
        sleep(2);
        loop(h, 0);
        CHECK(takeCmds().empty());
        h.tick(0);
        status(h, VIPLE_VR_HS_JOINED, 0);
        h.pauseIfIdle(0);
        CHECK(takeCmds().empty() && !h.waitingForHost());
    }
    spit(data("hotspot-nojoin"), "hostC\tR\t1\t" + std::to_string(time(nullptr)) + "\t8\n");
    {
        FrameHotspot h;
        open(h, "hostC");
        status(h, VIPLE_VR_HS_TRYING, 0);
        sleep(2);
        h.tick(0);
        status(h, VIPLE_VR_HS_JOINED, 0);
        h.pauseIfIdle(0);
        CHECK(takeCmds().empty());
    }
    spit(data("hotspot-nojoin"), "hostC\tR\t1\t" + std::to_string(time(nullptr)) + "\t8\n");
    {
        FrameHotspot h;
        open(h, "hostC");
        status(h, VIPLE_VR_HS_TRYING, VIPLE_VR_HS_F_RESTARTED);
        status(h, VIPLE_VR_HS_UNREACHABLE, VIPLE_VR_HS_F_RESTARTED);  // 有結論了：延長的寬限收回來
        sleep(2);
        loop(h, 0);
        CHECK(takeCmds() == "T ");
    }

    CHECK(testLog().find("notarealkey") == std::string::npos && testLog().find("TestAp") == std::string::npos);
    kill(srv, SIGKILL);
    waitpid(srv, nullptr, 0);
    if (g_fail != 0) {
        std::printf("%s", testLog().c_str());
    }
    std::printf(g_fail == 0 ? "frame_hotspot flow: all passed\n" : "frame_hotspot flow: %d failed\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
