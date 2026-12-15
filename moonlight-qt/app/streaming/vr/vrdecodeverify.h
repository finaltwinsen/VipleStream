/**
 * @file streaming/vr/vrdecodeverify.h
 * @brief §VR-AV1-LOSS：恢復之後 decoder 有沒有真的出畫面（純邏輯，不依賴 Qt／OpenXR／common-c，可獨立測試）。
 *
 * 恢復狀態機（common-c 的 vrRecoveryOnFrame）在「組好」IDR 或 intra refresh 波的最後一張時就算恢復，不看 decoder。
 * 2026-12-03 配戴：AV1 丟一張之後頭盔的 decoder 一路吞幀（送進去、沒有輸出），狀態機卻記成 recovered，
 * 畫面壞到場次結束。這裡拿 decoder 的輸出核對：恢復點送進 decoder 之後，
 *   (a) 再有送進去的幀被吞（後面的幀已經出來，它沒有），或
 *   (b) 連續送了好幾張卻一張都沒出來，
 * 就是還沒恢復 → 回報一次，host 再給一個恢復點；連續幾個恢復點都救不回來就直接要 IDR。
 *
 * 不算異常的吞幀：丟幀之後、恢復點之前送進去的幀本來就缺參考（HEVC 每次丟幀 1 張；AV1 沒有停送時是丟幀到
 * IDR 之間的每一張）。decoder 只是慢（一直有輸出）也不算。
 *
 * 只在 decoder 執行緒使用（submit 與 receive 同一條），不加鎖。幀號是 32 位元、會迴繞。
 */
#pragma once

#include <cstdint>

class VrDecodeVerify {
public:
    enum class Action {
        None,
        ReportLoss,  ///< 回報一次 LOSS（reason＝DECODE_ERROR）：host 以 intra refresh 波或 IDR 回應
        RequestIdr,  ///< 連續幾個恢復點之後都還在吞：直接要 IDR
    };

    /// 連續幾個恢復點都沒救回來就改要 IDR
    static constexpr int kStrikesBeforeIdr = 3;
    /// 恢復點之後連續這麼多張正常輸出，才把連續失敗的計數歸零
    static constexpr uint32_t kCleanFramesToReset = 120;
    /// 恢復點之後連續送了這麼多張、一張都沒出來，就當成 decoder 不出畫面（144 Hz 約 83 ms、72 Hz 約 167 ms；
    /// 頭盔的硬體 decoder 平常 1～3 張內就出來）
    static constexpr uint32_t kStallFrames = 12;
    /// 等恢復點等了這麼多張都沒有（回報丟了、host 認為不需要、或週期性的波關掉了）：以目前這一張為基準重新開始核對
    static constexpr uint32_t kRearmFrames = 300;

    struct Stats {
        uint32_t swallowed = 0;       ///< decoder 吞掉的幀（全部，含預期內的）
        uint32_t unexpected = 0;      ///< 恢復點之後才被吞的事件數
        uint32_t stalls = 0;          ///< 恢復點之後連續沒有輸出的事件數
        uint32_t lossReports = 0;
        uint32_t idrRequests = 0;
    };

    void reset() {
        *this = VrDecodeVerify();
    }

    /**
     * @brief 一張幀送進 decoder（依送入順序呼叫）。
     * @param isRecoveryPoint IDR，或 intra refresh 波的最後一張（REFRESH_DONE）。
     * @param lossFirst,lossLast 回傳 ReportLoss 時要回報的範圍。
     */
    Action onSubmit(uint32_t frame, bool isRecoveryPoint, uint32_t* lossFirst, uint32_t* lossLast) {
        if (m_HaveLast && frame != m_LastSubmitted + 1) {
            // 送進 decoder 的幀號跳號＝中間有幀沒送（網路掉幀，或丟幀後停送）：之後的幀缺參考，直到下一個恢復點
            m_Covered = false;
            m_Waiting = 0;
        }
        m_HaveLast = true;
        m_LastSubmitted = frame;

        if (isRecoveryPoint || (!m_Covered && ++m_Waiting >= kRearmFrames)) {
            m_Covered = true;
            m_RecoveryPoint = frame;
            m_SinceOutput = 0;  // 從恢復點起算：它之前沒出來的那幾張是預期內的
            m_CleanSince = 0;
            m_Waiting = 0;
        }

        m_SinceOutput++;
        // decoder 建好之後第一張輸出可能要等很久（硬體 decoder 初始化 200～500 ms）：出過第一張才開始看
        if (m_Covered && m_AnyOutput && m_SinceOutput >= kStallFrames) {
            // (b) 恢復點之後連續送了好幾張，一張都沒出來
            m_Stats.stalls++;
            *lossFirst = m_RecoveryPoint;
            *lossLast = frame;
            return escalate();
        }
        return Action::None;
    }

    /**
     * @brief decoder 吞掉了 [first, last]：它們送進去了，之後的幀已經出來，所以永遠不會出來。
     */
    Action onSwallowed(uint32_t first, uint32_t last, uint32_t* lossFirst, uint32_t* lossLast) {
        m_Stats.swallowed += last - first + 1;
        if (!m_Covered) {
            return Action::None;  // 還在等恢復點：缺參考的幀被吞是預期內的
        }
        if (isBefore(last, m_RecoveryPoint)) {
            return Action::None;  // 恢復點之前送進去的幀，現在才發現被吞
        }
        // (a) 恢復點本身或它之後的幀被吞
        m_Stats.unexpected++;
        *lossFirst = isBefore(first, m_RecoveryPoint) ? m_RecoveryPoint : first;
        *lossLast = last;
        return escalate();
    }

    /// 一張幀從 decoder 出來
    void onDecoded(uint32_t frame) {
        m_SinceOutput = 0;
        m_AnyOutput = true;
        if (m_Covered && !isBefore(frame, m_RecoveryPoint)) {
            if (++m_CleanSince >= kCleanFramesToReset) {
                m_Strikes = 0;
            }
        }
    }

    /// decoder 有輸出，但沒有帶回幀號（pts）：只知道它還在出畫面
    void onOutputWithoutFrameNumber() {
        m_SinceOutput = 0;
        m_AnyOutput = true;
    }

    const Stats& stats() const {
        return m_Stats;
    }
    bool covered() const {
        return m_Covered;
    }
    uint32_t recoveryPoint() const {
        return m_RecoveryPoint;
    }
    int strikes() const {
        return m_Strikes;
    }

private:
    static bool isBefore(uint32_t a, uint32_t b) {
        return (int32_t)(a - b) < 0;
    }

    // 同一個恢復點只回報一次：回報之後等 host 的下一個恢復點（或 kRearmFrames 張之後重新開始）
    Action escalate() {
        m_Covered = false;
        m_Waiting = 0;
        m_SinceOutput = 0;
        m_CleanSince = 0;
        if (++m_Strikes >= kStrikesBeforeIdr) {
            // §REVIEW-1215 R071：不修——要過 IDR 之後次數歸零是刻意的退避（IDR 沒救回來時，下一次吞幀先回報 LOSS、
            // 不連發 IDR；連發 IDR 會讓碼率與延遲一起抖）。這是有單元測試的狀態機（tests/vr_decode_verify），不動
            m_Strikes = 0;
            m_Stats.idrRequests++;
            return Action::RequestIdr;
        }
        m_Stats.lossReports++;
        return Action::ReportLoss;
    }

    bool m_HaveLast = false;
    uint32_t m_LastSubmitted = 0;
    bool m_Covered = false;  ///< 最近一次跳號之後已經送進一個恢復點（之後的幀都該解得出來）
    uint32_t m_RecoveryPoint = 0;
    uint32_t m_SinceOutput = 0;  ///< 上一張輸出（或恢復點）之後送進去幾張
    bool m_AnyOutput = false;  ///< 這個 decoder 出過畫面了（reset 之後重新算）
    uint32_t m_CleanSince = 0;  ///< 恢復點之後連續正常輸出幾張
    uint32_t m_Waiting = 0;  ///< 沒有恢復點涵蓋的狀態下已經送進去幾張
    int m_Strikes = 0;
    Stats m_Stats;
};
