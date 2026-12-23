#pragma once

// §AUTO-RECONNECT：網路斷太久、場次結束之後要不要自動接回（純邏輯，只用標準函式庫；測試在 tests/auto_reconnect）。
//
// 影像與控制都斷滿 10 秒，場次就會結束。Wi-Fi 重連或換網路常要 5～9 秒，差一點就得自己再點一次。
// 主機在意外斷線後會把遊戲留約 60 秒，這段時間同一台裝置可以接回去。
// Android 的同一份規則在 nvstream/AutoReconnect.java，改數字要兩邊一起改（Android 沒有 waitForHost() 這段；它同時問每個位址的做法在 nvstream/ReconnectProber.java）。

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace autoreconnect {

// 至少串流過這麼久才自動接回：剛開場就斷多半是別的問題，重試只會一直循環
constexpr uint32_t kMinStreamedSec = 30;
// 等主機重新連得到的上限。主機留遊戲約 60 秒，再晚接回去就是重新啟動了
constexpr int64_t kWaitLimitMs = 30000;
constexpr int64_t kProbeIntervalMs = 1000;
// 單一請求最久等多久。最後一輪在上限前一刻開始時，整段等待最多就是 kWaitLimitMs 再加這麼久
constexpr int64_t kProbeTimeoutMs = 2000;

// §REVIEW-1223 R7M2：換了網路之後，主機往往要從別的位址才連得到，所以也試主機的其他已知位址。
// 先讓原本的位址單獨試這麼久：多張網卡時，另一張網卡上的 VPN 通常馬上就通，太早換過去的話，
// 晚幾秒就回來的區網會整場都用不到
constexpr int64_t kOtherAddressAfterMs = 4000;
// 同一輪裡別的位址先連上時，再給原本的（以及排在前面的）位址這麼久
constexpr int64_t kSettleMs = 1000;
// 接回去的位址是 VPN 時，看一下區網通不通（同 ComputerManager 的 §LAN-PREF）
constexpr int64_t kLanCheckMs = 400;

// 主機還連不到、連得到而且同一個 app 還在跑、連得到但 app 已經不在（或換成別的）
enum class Probe { Unreachable, SameApp, Other };
enum class Step { Wait, Reconnect, GiveUp };

// 結束碼是不是「網路斷掉」。-1 是控制連線逾時；其餘正數是送收時的系統錯誤碼（Windows 的 WSA 代碼到 11999）。
// 0 是正常結束，-100 以下是影像或解碼的問題，主機主動結束時的代碼（0x8003xxxx）轉成 int 是很大的負數
inline bool isNetworkLoss(int errorCode)
{
    return errorCode == -1 || (errorCode > 0 && errorCode < 12000);
}

inline bool shouldTry(int errorCode, uint32_t streamedSec)
{
    return streamedSec >= kMinStreamedSec && isNetworkLoss(errorCode);
}

inline Step next(Probe probe, int64_t waitedMs)
{
    switch (probe) {
    case Probe::SameApp:
        return Step::Reconnect;
    case Probe::Other:
        return Step::GiveUp;
    case Probe::Unreachable:
        break;
    }
    return waitedMs >= kWaitLimitMs ? Step::GiveUp : Step::Wait;
}

// 從等待開始算過了 waitedMs，這一次請求還可以等多久。0＝不要再送了
inline int probeBudgetMs(int64_t waitedMs)
{
    const int64_t left = kWaitLimitMs + kProbeTimeoutMs - waitedMs;
    return static_cast<int>(left <= 0 ? 0 : left < kProbeTimeoutMs ? left : kProbeTimeoutMs);
}

// 要試的位址，照優先順序、不重複。第一個一定是斷線那一場用的；active 是輪詢剛更新的；區網排在公網與 VPN 前面
template<class Address, class List>
std::vector<Address> candidateOrder(const Address& current, const Address& active, const List& lan, const List& known)
{
    std::vector<Address> out;
    const auto add = [&out](const Address& a) {
        if (a.isNull()) {
            return;
        }
        for (const Address& have : out) {
            if (have == a) {
                return;
            }
        }
        out.push_back(a);
    };
    add(current);
    add(active);
    for (const Address& a : lan) {
        add(a);
    }
    for (const Address& a : known) {
        add(a);
    }
    return out;
}

template<class Address>
struct WaitResult {
    Step step = Step::GiveUp;
    Probe probe = Probe::Unreachable;
    bool cancelled = false;
    Address address{};  // probe 不是 Unreachable 時，回答的那個位址
};

// 等主機回來的整段流程。網路與時鐘由 Io 提供，測試用假的：
//   Address                       位址型別（==、isNull()、可預設建構）
//   int64_t elapsedMs()           從開始等到現在
//   bool cancelled()
//   void idle(int ms)             睡一下，連線中的 socket 要能前進
//   vector<Address> candidates()  見 candidateOrder()，每一輪重讀，至少一個
//   vector<Address> lanFor(a)     a 是 VPN 位址時回主機的區網位址，否則空的
//   Probe verify(a, budgetMs)     問一次 serverinfo。有釘選憑證就一定要驗憑證與 uuid，對不上＝Unreachable
//   void connectAll(list)         同時開始 TCP 連線；connected(i)、decided(i)（連上或確定連不上）；closeAll()
// 其他位址先用 TCP 同時試，連得上的才依序送請求：一個一個送的話，每個不通的位址都要等滿 2 秒，一輪就用掉大半的時間
template<class Io>
WaitResult<typename Io::Address> waitForHost(Io& io)
{
    using Address = typename Io::Address;
    WaitResult<Address> out;

    const auto verify = [&io, &out](const Address& a) {
        const int budget = probeBudgetMs(io.elapsedMs());
        if (budget <= 0 || io.cancelled()) {
            return false;
        }
        out.probe = io.verify(a, budget);
        if (out.probe == Probe::Unreachable) {
            return false;
        }
        out.address = a;
        return true;
    };

    const auto tryAll = [&io, &verify](const std::vector<Address>& list) {
        const int64_t startMs = io.elapsedMs();
        const int budget = probeBudgetMs(startMs);
        io.connectAll(list);
        // firstOnly：只等第一個；否則等全部。有別的位址連上而且過了 kSettleMs 就不再等
        const auto wait = [&](bool firstOnly) {
            while (!io.cancelled()) {
                const int64_t ms = io.elapsedMs() - startMs;
                bool undecided = !io.decided(0);
                bool otherUp = false;
                for (size_t i = 1; i < list.size(); i++) {
                    undecided = undecided || (!firstOnly && !io.decided(i));
                    otherUp = otherUp || io.connected(i);
                }
                if (!undecided || ms >= budget || (otherUp && ms >= kSettleMs)) {
                    return;
                }
                io.idle(20);
            }
        };
        bool ok = false;
        wait(true);
        const bool currentTried = io.connected(0);
        if (currentTried) {
            ok = verify(list[0]);
        }
        if (!ok) {
            // 換到別的網路後，同一個區網位址可能是另一台機器：它連得上、驗證不過，其他位址還是要照試
            wait(false);
            for (size_t i = currentTried ? 1 : 0; i < list.size() && !ok; i++) {
                ok = io.connected(i) && verify(list[i]);
            }
        }
        io.closeAll();
        return ok;
    };

    const auto preferLan = [&io, &out]() {
        const std::vector<Address> lan = io.lanFor(out.address);
        if (lan.empty()) {
            return;
        }
        const int64_t startMs = io.elapsedMs();
        io.connectAll(lan);
        while (!io.cancelled() && io.elapsedMs() - startMs < kLanCheckMs) {
            bool up = false;
            bool undecided = false;
            for (size_t i = 0; i < lan.size(); i++) {
                up = up || io.connected(i);
                undecided = undecided || !io.decided(i);
            }
            if (up || !undecided) {
                break;
            }
            io.idle(20);
        }
        for (size_t i = 0; i < lan.size() && !io.cancelled(); i++) {
            const int budget = probeBudgetMs(io.elapsedMs());
            if (budget > 0 && io.connected(i) && io.verify(lan[i], budget) == Probe::SameApp) {
                out.address = lan[i];
                break;
            }
        }
        io.closeAll();
    };

    for (;;) {
        const int64_t roundMs = io.elapsedMs();
        const std::vector<Address> list = io.candidates();
        const bool found = list.size() < 2 || roundMs < kOtherAddressAfterMs ? verify(list[0]) : tryAll(list);
        if (!found) {
            out.probe = Probe::Unreachable;
        }
        out.step = next(out.probe, io.elapsedMs());
        if (out.step == Step::Reconnect) {
            preferLan();
        }
        while (out.step == Step::Wait && io.elapsedMs() - roundMs < kProbeIntervalMs && !io.cancelled()) {
            io.idle(50);
        }
        if (io.cancelled()) {
            out.cancelled = true;
            out.step = Step::GiveUp;
            return out;
        }
        if (out.step != Step::Wait) {
            return out;
        }
    }
}

// 頭盔的平面串流在沒有視窗的子行程裡跑，斷線時由子行程在 stderr 印一整行告訴 VR 介面要問哪一台、哪個 app：
//   VIPLE-NET-LOST <appId> <HTTP 埠> <位址>
// 其他欄位（畫質等）子行程重開時自己讀設定，不用帶
constexpr const char* kChildMarker = "VIPLE-NET-LOST";

struct ChildTarget {
    int appId = 0;
    uint16_t httpPort = 0;
    std::string address;
    bool valid() const { return appId != 0 && httpPort != 0 && !address.empty(); }
};

inline std::string childLine(const ChildTarget& t)
{
    return std::string(kChildMarker) + " " + std::to_string(t.appId) + " " + std::to_string(t.httpPort) + " " + t.address;
}

// 格式不對就回 valid() 為 false 的結果，呼叫端照一般的結束處理
inline ChildTarget parseChildLine(const std::string& line)
{
    const std::string prefix = std::string(kChildMarker) + " ";
    if (line.compare(0, prefix.size(), prefix) != 0) {
        return {};
    }
    ChildTarget t;
    const char* p = line.c_str() + prefix.size();
    char* end = nullptr;
    const long long appId = std::strtoll(p, &end, 10);
    if (end == p || *end != ' ' || appId < INT32_MIN || appId > INT32_MAX) {
        return {};
    }
    p = end + 1;
    const long port = std::strtol(p, &end, 10);
    if (end == p || *end != ' ' || port < 1 || port > 65535) {
        return {};
    }
    t.address = end + 1;
    if (t.address.find(' ') != std::string::npos) {
        return {};
    }
    t.appId = static_cast<int>(appId);
    t.httpPort = static_cast<uint16_t>(port);
    return t;
}

} // namespace autoreconnect
