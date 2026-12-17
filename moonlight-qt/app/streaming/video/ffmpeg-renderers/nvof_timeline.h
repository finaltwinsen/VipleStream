// VipleStream §NVOF-TIMELINE：Vulkan 補幀（NVIDIA 光流）兩條執行緒之間的 timeline 值交接。純邏輯，不依賴 Vulkan 標頭
// （單元測試 moonlight-qt/tests/fruc_rules）。
//
// 一次光流用掉同一個 timeline semaphore 的兩個值：
//   in ：繪圖佇列寫完輸入影像。繪製執行緒送的 marker submit 會 signal。
//   out：光流寫完向量。worker 執行緒呼叫 nvOFExecuteVk，正常時由 SDK signal。
// 繪製執行緒把工作交給 worker 就往前走，下一幀的 submit 在 GPU 上等 out。
//
// 原本會永久卡住的順序（§REVIEW-1215 R067）：
//   1. 第 N 幀：marker signal V+1、工作交給 worker、帳面值推到 V+2。
//   2. worker 的 nvOFExecuteVk 回錯誤，沒有人 signal V+2。
//   3. 第 N+1 幀的主 submit 在 GPU 上等 V+2，等不到，同一條佇列後面的工作全部停住。
//   4. 輪回同一個 slot 時繪製執行緒的 vkWaitForFences(UINT64_MAX) 不返回，畫面凍結，結束串流也卡住。
//
// 規則：
//   - 拿去等的值一定有人負責 signal。交給 worker 之後由 worker 負責：成功由 SDK signal，失敗由 worker 補（releaseAfterFailure）。
//   - 值只往上走。marker 一送出就佔用 in，後面任何一步提早返回，下一次都從更大的值開始，不會 signal 同一個值兩次。
//   - worker 補完 signal 才清 in-flight 旗標，繪製執行緒那時才會送下一個 marker，所以補的值不會落在新 marker 後面。
#pragma once

#include <cstdint>

namespace NvOfTimeline {

struct Ticket {
    uint64_t in = 0;
    uint64_t out = 0;
};

// 繪製執行緒這一邊的帳本（只在繪製執行緒讀寫，worker 只拿到 Ticket 的複本）
class Ledger {
public:
    void reset()
    {
        m_Reserved = 0;
        m_Waitable = 0;
    }

    Ticket next() const { return Ticket{m_Reserved + 1, m_Reserved + 2}; }

    // marker submit 已被接受：in 一定會到（由繪圖佇列 signal）
    void markerSubmitted(const Ticket& t) { m_Reserved = t.in; }

    // worker 已接單：out 一定會到（SDK 或 worker signal），之後的 submit 才可以等它
    void handedOff(const Ticket& t)
    {
        m_Reserved = t.out;
        m_Waitable = t.out;
    }

    // 下一個 submit 可以等的值；0＝還沒有交出去過任何工作，不要等
    uint64_t waitValue() const { return m_Waitable; }
    bool everHandedOff() const { return m_Waitable != 0; }

private:
    uint64_t m_Reserved = 0;  // 已經有人會 signal 的最大值
    uint64_t m_Waitable = 0;  // 交給 worker 的最後一個 out
};

enum class Wait {
    Reached,
    TimedOut,
    Error,  // 裝置遺失等
};

enum class Release {
    Signaled,     // 由 worker 補上
    SdkSignaled,  // SDK 回了錯誤，但工作其實有送出、自己 signal 了
    Stopped,      // 正在結束（teardown 已等過 GPU 閒置，或裝置已遺失）
    Failed,       // 等待或 signal 失敗（裝置遺失）：補不上
};

inline const char* releaseName(Release r)
{
    switch (r) {
    case Release::Signaled: return "signaled from the host";
    case Release::SdkSignaled: return "already signaled by the SDK";
    case Release::Stopped: return "stopping";
    case Release::Failed: return "could not signal";
    }
    return "?";
}

// 每次等 marker 的長度（中間檢查要不要結束）
constexpr uint64_t kMarkerPollNs = 100ull * 1000 * 1000;
// 參數錯誤這一類失敗，SDK 確定不會 signal（RTX 3060、驅動 621.47 用真的 nvofapi64.dll 試，500 ms 內都沒有）；其他錯誤
// 有沒有把工作送出去無從得知（不開源）。先給它這段時間自己 signal，否則同一個值會 signal 兩次。
// 4K 的光流約 5～10 ms；只有失敗時才會多等，下一幀最多晚這麼久。
constexpr uint64_t kSdkGraceNs = 20ull * 1000 * 1000;

// worker 執行緒：nvOFExecuteVk 失敗之後呼叫，保證 t.out 有人 signal。
// Ops 要有：Wait waitValue(uint64_t value, uint64_t timeoutNs)、bool signalValue(uint64_t value)、bool stopRequested()。
template<class Ops>
Release releaseAfterFailure(Ops& ops, const Ticket& t)
{
    // 先等 marker：太早把值推到 out，後到的 marker 就變成往回 signal（規格不允許，之後等待的行為沒有定義）
    for (;;) {
        const Wait w = ops.waitValue(t.in, kMarkerPollNs);
        if (w == Wait::Reached) {
            break;
        }
        if (w == Wait::Error) {
            return Release::Failed;
        }
        if (ops.stopRequested()) {
            return Release::Stopped;
        }
    }
    switch (ops.waitValue(t.out, kSdkGraceNs)) {
    case Wait::Reached: return Release::SdkSignaled;
    case Wait::Error: return Release::Failed;
    case Wait::TimedOut: break;
    }
    return ops.signalValue(t.out) ? Release::Signaled : Release::Failed;
}

} // namespace NvOfTimeline
