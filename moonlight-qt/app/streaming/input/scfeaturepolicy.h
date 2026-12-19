#pragma once

// §SC-HID-NOREPLY：feature SET 之後要等回應等多久（純邏輯，不依賴 SDL／hidapi；
// 單元測試 moonlight-qt/tests/sc_feature_policy）。
//
// 實測（2026-12-20，0x28DE:0x1302 USB 直連，bcdDevice 4.04）：查詢類（0x83、0xAE、0x89）在 SET 完成後
// 不到 1 ms 就讀得到回應；設定類（0x87、0x81）裝置只接受 SET（控制傳輸的 ACK），之後對 report id 0x01
// 的 GET 一律 STALL，等多久都不會有資料。經 Puck 時同一個 0x87 會在 7～14 ms 後收到一筆回應。
// 所以「哪些 type 沒有回應」跟連線方式與韌體有關，不寫死名單，由執行期學：
//   - 某個 type 在「控制器醒著、SET 成功」的情況下連續 kLearnMisses 次等滿都沒有回應
//     → 之後只短等（本場最久回應時間的兩倍，限制在 kShortMinMs～kShortMaxMs），不再每次占住 feature 佇列。
//   - 只要這個 type 有過一次回應，就一律用完整的等待時間，等不到仍算異常（呼叫端照舊記 empty）。
//   - 每 kReprobeMs 用完整的等待時間再試一次（韌體或接收器狀態變了也能回復）。
// 控制器睡著時的沒有回應不算數（呼叫端以「等待期間有沒有收到手把狀態」判斷）。

#include <cstdint>

namespace ScFeaturePolicy {

static constexpr uint8_t  kLearnMisses   = 2;
static constexpr uint32_t kShortMinMs    = 8;
static constexpr uint32_t kShortMaxMs    = 40;
static constexpr uint32_t kReprobeMs     = 60000;

class ReplyTracker {
public:
    void reset() { *this = ReplyTracker(); }

    // 這個 type 目前被當成「裝置不回資料」
    bool noReplyExpected(uint8_t type) const {
        return !m_answered[type] && m_misses[type] >= kLearnMisses;
    }

    // 這個 type 本場有過回應：之後等不到就是回應掉了，不是「只有 ACK」
    bool answered(uint8_t type) const { return m_answered[type]; }

    uint32_t shortBudgetMs() const {
        const uint32_t ms = m_maxReplyMs * 2;
        return ms < kShortMinMs ? kShortMinMs : (ms > kShortMaxMs ? kShortMaxMs : ms);
    }

    // 這次 SET 之後最多等多久（fullBudgetMs＝沒學到東西時的上限）
    uint32_t budgetMs(uint8_t type, uint32_t fullBudgetMs, uint32_t nowMs) const {
        if (!noReplyExpected(type) || nowMs - m_lastFullMs[type] >= kReprobeMs) {
            return fullBudgetMs;
        }
        const uint32_t ms = shortBudgetMs();
        return fullBudgetMs < ms ? fullBudgetMs : ms;
    }

    void onReply(uint8_t type, uint32_t latencyMs) {
        if (latencyMs > m_maxReplyMs) m_maxReplyMs = latencyMs;
        m_answered[type] = true;
        m_misses[type] = 0;
    }

    // SET 成功但等不到回應。fullWait＝這次等的是完整時間；awake＝等待期間控制器有在送手把狀態。
    // 回傳 true＝就是這一次讓它被認定為「裝置不回資料」（呼叫端印一行用）。
    bool onNoReply(uint8_t type, bool fullWait, bool awake, uint32_t nowMs) {
        if (!fullWait || !awake) return false;
        m_lastFullMs[type] = nowMs;
        if (m_answered[type] || m_misses[type] >= kLearnMisses) return false;
        return ++m_misses[type] == kLearnMisses;
    }

private:
    bool     m_answered[256] = {};
    uint8_t  m_misses[256] = {};
    uint32_t m_lastFullMs[256] = {};
    uint32_t m_maxReplyMs = 0;
};

}  // namespace ScFeaturePolicy
