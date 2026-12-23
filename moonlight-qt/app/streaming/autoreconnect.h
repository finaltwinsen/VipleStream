#pragma once

// §AUTO-RECONNECT：網路斷太久、場次結束之後要不要自動接回（純邏輯，只用標準函式庫；測試在 tests/auto_reconnect）。
//
// 影像與控制都斷滿 10 秒，場次就會結束。Wi-Fi 重連或換網路常要 5～9 秒，差一點就得自己再點一次。
// 主機在意外斷線後會把遊戲留約 60 秒，這段時間同一台裝置可以接回去。
// Android 的同一份規則在 nvstream/AutoReconnect.java，改數字要兩邊一起改。

#include <cstdint>
#include <cstdlib>
#include <string>

namespace autoreconnect {

// 至少串流過這麼久才自動接回：剛開場就斷多半是別的問題，重試只會一直循環
constexpr uint32_t kMinStreamedSec = 30;
// 等主機重新連得到的上限。主機留遊戲約 60 秒，再晚接回去就是重新啟動了
constexpr int64_t kWaitLimitMs = 30000;
constexpr int64_t kProbeIntervalMs = 1000;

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
