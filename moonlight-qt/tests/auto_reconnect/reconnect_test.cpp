// §AUTO-RECONNECT：streaming/autoreconnect.h 的測試（規則跟 Android 的 AutoReconnectTest 對應）
#include "streaming/autoreconnect.h"

#include <climits>
#include <cstdio>
#include <map>

static int g_Checks = 0;
static int g_Failed = 0;

#define CHECK(cond) \
    do { \
        ++g_Checks; \
        if (!(cond)) { \
            ++g_Failed; \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond); \
        } \
    } while (0)

namespace {

struct Addr {
    std::string name;
    bool isNull() const { return name.empty(); }
    bool operator==(const Addr& o) const { return name == o.name; }
};

constexpr int64_t kNever = INT64_MAX;

// 一個位址在模擬網路上的樣子
struct Node {
    int64_t upFromMs = kNever;    // 從什麼時候起連得到
    int connectMs = 20;           // 連得到時 TCP 要多久
    bool refused = false;         // 連不到時馬上失敗（沒有路由），不是等到逾時
    bool wrongHost = false;       // TCP 連得上，但憑證或 uuid 對不上
    int verifyMs = 30;
    autoreconnect::Probe answer = autoreconnect::Probe::SameApp;
};

struct FakeIo {
    using Address = Addr;
    std::vector<Addr> list;
    std::map<std::string, Node> net;
    std::vector<Addr> lan;            // lanFor()：winner 名稱以 "vpn" 開頭時回這個
    std::map<int64_t, Addr> learned;  // 時間 → 輪詢到那時才知道的位址
    int64_t cancelAtMs = kNever;
    int64_t now = 0;
    int64_t connectAtMs = 0;
    std::vector<Addr> connecting;
    std::vector<std::string> asked;   // verify() 問過誰
    int othersContactedBefore = 0;    // 太早碰其他位址的次數

    int64_t elapsedMs() const { return now; }
    bool cancelled() const { return now >= cancelAtMs; }
    void idle(int ms) { now += ms; }
    std::vector<Addr> candidates()
    {
        std::vector<Addr> out = list;
        for (const auto& [at, a] : learned) {
            if (now >= at) {
                out.push_back(a);
            }
        }
        return out;
    }
    std::vector<Addr> lanFor(const Addr& a) const { return a.name.rfind("vpn", 0) == 0 ? lan : std::vector<Addr>(); }
    autoreconnect::Probe verify(const Addr& a, int budgetMs)
    {
        asked.push_back(a.name);
        CHECK(budgetMs > 0);  // 0 在 NvHTTP 是「不限時」
        const Node& n = net[a.name];
        if (now < n.upFromMs) {
            now += n.refused ? 1 : budgetMs;
            return autoreconnect::Probe::Unreachable;
        }
        if (n.verifyMs > budgetMs) {
            now += budgetMs;
            return autoreconnect::Probe::Unreachable;
        }
        now += n.verifyMs;
        return n.wrongHost ? autoreconnect::Probe::Unreachable : n.answer;
    }
    void connectAll(const std::vector<Addr>& l)
    {
        connecting = l;
        connectAtMs = now;
        if (now < autoreconnect::kOtherAddressAfterMs && !(l == lan)) {
            othersContactedBefore++;
        }
    }
    bool connected(size_t i)
    {
        const Node& n = net[connecting[i].name];
        return connectAtMs >= n.upFromMs && now - connectAtMs >= n.connectMs;
    }
    bool decided(size_t i)
    {
        const Node& n = net[connecting[i].name];
        return connected(i) || (connectAtMs < n.upFromMs && n.refused);
    }
    void closeAll() { connecting.clear(); }
};

Node up(int64_t fromMs)
{
    Node n;
    n.upFromMs = fromMs;
    return n;
}

void testWait()
{
    using namespace autoreconnect;
    {   // 只有一個位址，照舊：回來就接
        FakeIo io;
        io.list = {{"lan"}};
        io.net["lan"] = up(6000);
        const auto r = waitForHost(io);
        CHECK(r.step == Step::Reconnect && r.address.name == "lan");
        CHECK(io.now < 9000);
    }
    {   // 換了網路：原本的位址不會再通，VPN 位址排最後，前面還有好幾個不通的
        FakeIo io;
        io.list = {{"lan"}, {"lan2"}, {"wan"}, {"stun"}, {"ip6"}, {"manual"}, {"vpn"}};
        io.net["vpn"] = up(5000);
        const auto r = waitForHost(io);
        CHECK(r.step == Step::Reconnect && r.address.name == "vpn");
        CHECK(io.now < 12000);
    }
    {   // 新網路上原本那個位址是別台機器（連得上、驗證不過）：不能接到它，也不能擋住其他位址
        FakeIo io;
        io.list = {{"lan"}, {"wan"}, {"vpn"}};
        io.net["lan"] = up(0);
        io.net["lan"].wrongHost = true;
        io.net["vpn"] = up(5000);
        io.net["vpn"].connectMs = 150;
        const auto r = waitForHost(io);
        CHECK(r.step == Step::Reconnect && r.address.name == "vpn");
        CHECK(io.now < 12000);
    }
    {   // 其他位址上的別台機器也不算
        FakeIo io;
        io.list = {{"lan"}, {"wan"}};
        io.net["wan"] = up(0);
        io.net["wan"].wrongHost = true;
        const auto r = waitForHost(io);
        CHECK(r.step == Step::GiveUp && r.probe == Probe::Unreachable);
    }
    {   // 多張網卡：VPN 一直都通，區網 3 秒後回來 → 用原本的區網
        FakeIo io;
        io.list = {{"lan"}, {"vpn"}};
        io.net["vpn"] = up(0);
        io.net["lan"] = up(3000);
        const auto r = waitForHost(io);
        CHECK(r.step == Step::Reconnect && r.address.name == "lan");
        CHECK(io.othersContactedBefore == 0);
    }
    {   // 原本的位址慢一點才連上（別的先通）：同一輪裡還是用原本的
        FakeIo io;
        io.list = {{"wan"}, {"vpn"}};
        io.net["wan"] = up(4500);
        io.net["wan"].connectMs = 600;
        io.net["wan"].verifyMs = 600;
        io.net["vpn"] = up(4500);
        const auto r = waitForHost(io);
        CHECK(r.step == Step::Reconnect && r.address.name == "wan");
    }
    {   // 原本就走 VPN：照舊馬上接回；區網通的話改走區網（§LAN-PREF），不通只多等 0.4 秒
        FakeIo io;
        io.list = {{"vpn"}, {"lan"}};
        io.lan = {{"lan"}};
        io.net["vpn"] = up(0);
        auto r = waitForHost(io);
        CHECK(r.step == Step::Reconnect && r.address.name == "vpn");
        CHECK(io.now <= 30 + kLanCheckMs + 20);
        FakeIo home;
        home.list = io.list;
        home.lan = io.lan;
        home.net["vpn"] = up(0);
        home.net["lan"] = up(0);
        r = waitForHost(home);
        CHECK(r.step == Step::Reconnect && r.address.name == "lan");
        FakeIo other = home;  // 那個區網位址是別台機器：維持 VPN
        other.now = 0;
        other.net["lan"].wrongHost = true;
        r = waitForHost(other);
        CHECK(r.step == Step::Reconnect && r.address.name == "vpn");
    }
    {   // 等待期間輪詢才知道的位址也要用到
        FakeIo io;
        io.list = {{"lan"}};
        io.learned[8000] = Addr{"new"};
        io.net["new"] = up(0);
        const auto r = waitForHost(io);
        CHECK(r.step == Step::Reconnect && r.address.name == "new");
    }
    {   // 從別的位址連得到、但 app 已經不在：不用等滿
        FakeIo io;
        io.list = {{"lan"}, {"vpn"}};
        io.net["vpn"] = up(0);
        io.net["vpn"].answer = Probe::Other;
        const auto r = waitForHost(io);
        CHECK(r.step == Step::GiveUp && r.probe == Probe::Other && !r.cancelled);
        CHECK(io.now < 7000);
    }
    for (const bool refused : {false, true}) {  // 全部不通：總時間不能比只問一個位址時長
        for (const int count : {1, 2, 20}) {
            for (const bool accepts : {false, true}) {  // 每個都接受 TCP 卻不回應
                FakeIo io;
                for (int i = 0; i < count; i++) {
                    const std::string name = "a" + std::to_string(i);
                    io.list.push_back({name});
                    io.net[name].refused = refused;
                    if (accepts) {
                        io.net[name].upFromMs = 0;
                        io.net[name].verifyMs = 1000000;
                    }
                }
                const auto r = waitForHost(io);
                CHECK(r.step == Step::GiveUp && r.probe == Probe::Unreachable && !r.cancelled);
                CHECK(io.now >= kWaitLimitMs && io.now <= kWaitLimitMs + kProbeTimeoutMs);
            }
        }
    }
    {   // 取消：正在等連線時也要很快放手，之後不再送請求
        FakeIo io;
        io.list = {{"lan"}, {"wan"}};
        io.cancelAtMs = 9000;
        const auto r = waitForHost(io);
        CHECK(r.cancelled && r.step == Step::GiveUp);
        CHECK(io.now >= 9000 && io.now <= 9050);
    }
}

}  // namespace

int main()
{
    using namespace autoreconnect;
    testWait();

    CHECK(probeBudgetMs(0) == 2000);
    CHECK(probeBudgetMs(30000) == 2000);
    CHECK(probeBudgetMs(31500) == 500);
    CHECK(probeBudgetMs(32000) == 0);
    CHECK(probeBudgetMs(99999) == 0);
    {
        const std::vector<Addr> lan = {{"wired"}, {"wifi"}};
        const std::vector<Addr> known = {{"active"}, {"wifi"}, {""}, {"wan"}, {"vpn"}};
        const std::vector<Addr> want = {{"cur"}, {"active"}, {"wired"}, {"wifi"}, {"wan"}, {"vpn"}};
        CHECK(candidateOrder(Addr{"cur"}, Addr{"active"}, lan, known) == want);
        CHECK(candidateOrder(Addr{"cur"}, Addr{""}, std::vector<Addr>(), std::vector<Addr>()).size() == 1);
    }

    CHECK(isNetworkLoss(-1));
    CHECK(isNetworkLoss(101));     // Linux ENETUNREACH
    CHECK(isNetworkLoss(10051));   // Windows WSAENETUNREACH
    CHECK(!isNetworkLoss(0));      // 正常結束
    CHECK(!isNetworkLoss(-100));   // 一直沒有影像
    CHECK(!isNetworkLoss(-104));   // 轉檔失敗
    CHECK(!isNetworkLoss((int)0x80030023u));  // 主機主動結束
    CHECK(!isNetworkLoss(INT_MIN));

    CHECK(shouldTry(-1, 30));
    CHECK(!shouldTry(-1, 29));
    CHECK(!shouldTry(0, 600));

    CHECK(next(Probe::Unreachable, 0) == Step::Wait);
    CHECK(next(Probe::Unreachable, 29999) == Step::Wait);
    CHECK(next(Probe::Unreachable, 30000) == Step::GiveUp);
    CHECK(next(Probe::SameApp, 40000) == Step::Reconnect);
    CHECK(next(Probe::Other, 100) == Step::GiveUp);

    // 子行程的記號：印出來的要讀得回來，壞掉的不能當成目標
    ChildTarget t;
    t.appId = -881448767;
    t.httpPort = 47989;
    t.address = "fe80::1%eth0";
    const ChildTarget back = parseChildLine(childLine(t));
    CHECK(back.valid() && back.appId == t.appId && back.httpPort == t.httpPort && back.address == t.address);
    CHECK(!parseChildLine("").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 0 47989 host").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 0 host").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 70000 host").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 47989 ").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 47989 a b").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST x 47989 host").valid());
    CHECK(!parseChildLine("Stream error: VIPLE-NET-LOST 5 47989 host").valid());

    std::printf("%d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
