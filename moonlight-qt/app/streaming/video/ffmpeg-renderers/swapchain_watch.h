// VipleStream §SWAPCHAIN-WATCH：Vulkan 補幀 renderer 的 swapchain 失效時，什麼時候要請 session 重建。純邏輯，不依賴
// Vulkan／SDL 標頭（單元測試 moonlight-qt/tests/fruc_rules）。
//
// 原本會停住的順序（§REVIEW-1215 R067）：
//   1. 最小化還原、顯示器休眠喚醒或換顯示模式之後，acquire 回 OUT_OF_DATE／SURFACE_LOST，視窗大小沒變。
//   2. renderFrame 只 return；session 只在視窗大小或所在螢幕改變時重建 renderer，所以沒有人處理。
//   3. 每一幀都失敗，畫面停在最後一張（聲音與輸入照常），直到使用者改變視窗大小。
// 另外，雙張 acquire 只拿到第一張時會立刻請求重建；如果那時視窗剛最小化，surface 是 0×0，新的 swapchain 建不起來。
//
// 規則：
//   - 視窗大小真的改變時 session 會自己重建，通常幾十毫秒內。失敗持續超過寬限才由這裡請求，兩邊不會搶著做；
//     就算同時發生，session 重建時會清掉多餘的請求與視窗事件，也只重建一次。
//   - surface 0×0（Windows 最小化）時不請求，看得到之後才開始算寬限。
//   - 重建完很快又失敗（顯示器睡著、合成器還沒好）就拉長間隔，不會一直重建。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace SwapchainWatch {

// 跨 renderer 實例的退避：重建會銷毀舊的 renderer，次數要記在外面。
// 同一時間只有一個 renderer 在畫；用 atomic 只是讓換手的兩條執行緒之間沒有資料競爭。
class Backoff {
public:
    static constexpr uint64_t kSteps[] = {500, 1000, 3000, 10000};
    static constexpr uint64_t kForgetMs = 30000;  // 距離上次重建這麼久就從頭算

    // abandoned：已經拿了部分 image、這個 swapchain 不能再用，第一次不必再等
    uint64_t graceMs(uint64_t nowMs, bool abandoned) const
    {
        const uint32_t streak = streakAt(nowMs);
        if (streak == 0 && abandoned) {
            return 0;
        }
        const size_t last = sizeof(kSteps) / sizeof(kSteps[0]) - 1;
        return kSteps[streak < last ? streak : last];
    }

    uint32_t streakAt(uint64_t nowMs) const
    {
        const uint64_t lastMs = m_LastMs.load();
        return m_Streak.load() != 0 && nowMs - lastMs < kForgetMs ? m_Streak.load() : 0;
    }

    void noteRecreate(uint64_t nowMs)
    {
        const uint32_t streak = streakAt(nowMs) + 1;
        m_LastMs.store(nowMs);
        m_Streak.store(streak);
    }

private:
    std::atomic<uint64_t> m_LastMs{0};
    std::atomic<uint32_t> m_Streak{0};
};

enum class Event {
    Nothing,    // 不叫 None：X11 的標頭把它定義成巨集
    Failing,    // 開始失敗（寫一行 log）
    Hidden,     // 看不到（最小化），先不重建
    Recovered,  // 同一個 swapchain 又能用了
    Recreate,   // 現在請 session 重建
};

class Watch {
public:
    // acquire 拿不到 image，或 present 回報 swapchain 已失效
    Event onFailure(bool hidden, uint64_t nowMs, const Backoff& backoff)
    {
        if (m_Requested) {
            return Event::Nothing;
        }
        m_Failures++;
        if (hidden) {
            m_Counting = false;  // 看得到之後才開始算寬限
            if (m_HiddenReported) {
                return Event::Nothing;
            }
            m_HiddenReported = true;
            return Event::Hidden;
        }
        m_HiddenReported = false;
        const bool first = !m_Counting;
        if (first) {
            m_Counting = true;
            m_SinceMs = nowMs;
        }
        if (nowMs - m_SinceMs >= backoff.graceMs(nowMs, m_Abandoned)) {
            m_Requested = true;
            return Event::Recreate;
        }
        return first ? Event::Failing : Event::Nothing;
    }

    // present 成功。只有 acquire 成功不算：有的驅動 acquire 照給、present 才回報失效
    Event onPresented()
    {
        if (m_Abandoned || m_Requested || m_Failures == 0) {
            return Event::Nothing;
        }
        m_Failures = 0;
        m_Counting = false;
        m_HiddenReported = false;
        return Event::Recovered;
    }

    // 拿到部分 image 之後失敗：已取得的還不回去，這個 swapchain 只能重建
    void abandon() { m_Abandoned = true; }
    // 這個 swapchain 不要再用（已放棄，或已經請求重建）
    bool abandoned() const { return m_Abandoned || m_Requested; }
    bool requested() const { return m_Requested; }

    // 事件沒能送出去（佇列滿）：下一幀再試
    void requestFailed() { m_Requested = false; }

    uint32_t failures() const { return m_Failures; }
    uint64_t failingForMs(uint64_t nowMs) const { return m_Counting ? nowMs - m_SinceMs : 0; }

private:
    uint64_t m_SinceMs = 0;
    uint32_t m_Failures = 0;
    bool m_Counting = false;
    bool m_HiddenReported = false;
    bool m_Abandoned = false;
    bool m_Requested = false;
};

} // namespace SwapchainWatch
