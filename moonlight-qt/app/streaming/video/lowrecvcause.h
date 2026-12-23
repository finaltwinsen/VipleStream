#pragma once

#include <cstdint>

// §LOWRECV-HOST：平面串流「近 60 秒多數時間收到的張數不到八成」時，原因是網路、主機跟不上，還是主機上的畫面本來就
// 更新慢。純邏輯，不連 Qt 與 common-c；單元測試在 moonlight-qt/tests/low_recv_cause/。
//
// 原本只看收到的張數與丟包，丟包很少就一律記成 SERVER_LIMITED。Linux 主機的事件驅動擷取不補重複幀，桌面或遊戲更新慢
// 就整場被當成主機供幀不足。主機自己每 10 秒會回報判定（0x5511，server 的 cap_verdict.h），有就用它分。
namespace LowRecv {

enum class HostSays : uint8_t {
    None = 0,     // 沒有判定（舊主機、主機不下結論、判定太舊）
    Healthy,      // 新畫面與送出都跟得上
    ContentSlow,  // 新畫面本來就不足（主機有補重複幀的也算）
    HostSlow,     // 主機擷取／編碼跟不上
};

// 主機每 10 秒送一則；超過這麼久沒有新的就不採用（控制訊息掉了、主機的編碼迴圈停住）
constexpr uint32_t kMaxVerdictAgeMs = 30000;

// verdict＝LiGetServerCaptureStatus() 的回傳值（LI_CAPTURE_VERDICT_*，-1＝沒收到過）
constexpr HostSays fromVerdict(int verdict, uint32_t ageMs)
{
    if (ageMs > kMaxVerdictAgeMs) {
        return HostSays::None;
    }
    switch (verdict) {
    case 1: return HostSays::Healthy;
    case 2:
    case 3: return HostSays::ContentSlow;
    case 4:
    case 5: return HostSays::HostSlow;
    default: return HostSays::None;
    }
}

enum class Cause { Network, ServerLimited, ContentSlow };

struct Tally {
    int low = 0;          // 低收的秒數
    int healthy = 0;      // 以下是低收的那些秒裡，主機當時的說法
    int contentSlow = 0;
    int hostSlow = 0;
};

// lowBits：bit i＝i 秒前那一秒低收。ring：每秒主機的說法，nextIdx＝下一個要寫的位置
template <int N>
constexpr Tally tally(uint64_t lowBits, const HostSays (&ring)[N], int nextIdx)
{
    static_assert(N <= 64, "lowBits only covers 64 seconds");
    Tally t;
    for (int i = 0; i < N; i++) {
        if (((lowBits >> i) & 1u) == 0) {
            continue;
        }
        t.low++;
        switch (ring[(nextIdx - 1 - i + 2 * N) % N]) {
        case HostSays::Healthy: t.healthy++; break;
        case HostSays::ContentSlow: t.contentSlow++; break;
        case HostSays::HostSlow: t.hostSlow++; break;
        default: break;
        }
    }
    return t;
}

// 丟包 0.5% 以上照舊是網路。丟包很少時，低收的那些秒至少一半主機都說「新畫面不足」、而且多過「主機跟不上」，才算
// 內容更新慢；沒有判定（舊主機）或說法不一時照舊是 SERVER_LIMITED
constexpr Cause classify(uint64_t received, uint64_t dropped, const Tally& t)
{
    const uint64_t frames = received + dropped;
    if (frames == 0 || dropped * 200 >= frames) {
        return Cause::Network;
    }
    return t.low > 0 && t.contentSlow * 2 >= t.low && t.contentSlow > t.hostSlow ? Cause::ContentSlow : Cause::ServerLimited;
}

constexpr const char* causeName(Cause c)
{
    return c == Cause::Network ? "NETWORK" : c == Cause::ContentSlow ? "CONTENT_SLOW" : "SERVER_LIMITED";
}

}  // namespace LowRecv
