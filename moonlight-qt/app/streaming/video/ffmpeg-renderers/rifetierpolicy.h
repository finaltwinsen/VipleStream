// VipleStream §RIFE-TIER-BLIND：RIFE 補幀太慢時的整場判定。純邏輯，不依賴 Qt／SDL／Vulkan 標頭
// （單元測試 moonlight-qt/tests/rife_tier）。
//
// 為什麼不用原本的 latency > budget*0.40：
//   - RIFE 只要放得進一幀預算內就不會掉畫面；用 0.40 會把 10 ms @ 60 fps 這類跑得動的情況也誤降。
//     門檻取 0.90：QUALITY 檔位的卡（推論 256）設計上就是約 14 ms（60 fps 預算的 84%），實測沒有掉格，
//     要留在 RIFE；量到跟不上的是 16 ms 以上（GTX 1660 Ti 16.2～26.9 ms）。
//   - 超過的是解碼延遲（decodeMs）時與 RIFE 無關，要照舊走原本規則，
//     也不可以把這一場標成「RIFE 太慢」。
//
// 判定一次就整場不再開 RIFE，所以不可以被暫時的變慢騙到：
//   - RIFE 剛打開的 3 秒不算：顯示卡時脈還沒升上來，量到的是穩定後的近兩倍。
//   - chain 是 60 筆移動平均，一次長停頓（切換視窗、別的程式搶 GPU）就會讓平均連續 60 幀都超標。
//     所以第一次「連 20 幀超標」只丟掉樣本重量，下一個乾淨的視窗仍然超標才定案。
//
// §RIFE-TIER-FLAP（2.1.73）：chain 還沒量出結果之前，不可以先交給一般規則。
//   三倍補幀（與其他把補幀算在解碼那條執行緒上的路徑）RIFE 一慢，解碼延遲就跟著升高；原本「解碼延遲高就走一般規則」
//   排在暖機之前，RIFE 打開不到一秒就被「延遲超過兩幀、連 3 幀」打到 T0，10 秒後升回來再打開、再被打掉——每 11 秒
//   開關一次，「太慢」永遠判不出來（GTX 1660 Ti、推論 256、40 fps 三倍實測）。所以：
//   - 暖機的 3 秒與收樣本的期間都先不套一般規則；
//   - 等樣本只等有限的時間（kRifeVerdictWait*）。等過頭還收不滿，但已經收到的每一張都超過門檻（一張就比一幀久，
//     樣本當然收得慢），這本身就是一個超標的視窗；
//   - 收不滿又沒有這種證據（不寫樣本的路徑、主機沒送幾張影像）才照舊走一般規則。
//
// §RIFE-TIER-EDGE（2.1.91）：剛好卡在門檻上的卡不可以整場判不出來。
//   GTX 1660 Ti、推論 256、40 fps 三倍退成兩倍之後，chain 在 20.1 與 22.8 ms 之間來回（門檻 22.5 ms）：一個視窗超標、
//   重量的那個視窗又放得下，「連續兩個」永遠湊不齊，「RIFE looks slow」每 3 秒印一次、80 秒印了 24 次。
//   這種卡有一半的時間超標（加上後段的 render pass 已經超過一幀），留著 RIFE 沒有好處。所以另外記「超標的視窗」次數：
//   10 秒內沒有再超標才歸零，累計到 kRifeEdgeStrikes 次就定案。一次長停頓只算一次，不會誤判。
#pragma once

#include <cstdint>

namespace RifeTierPolicy {

inline constexpr double       kDefaultDemoteRatio   = 0.40;
inline constexpr double       kRifeChainDemoteRatio = 0.90;
inline constexpr int          kRifeDemoteFrames     = 20;
inline constexpr int          kRifeSlowWindows      = 2;
inline constexpr std::int64_t kRifeWarmupMs         = 3000;
// §RIFE-TIER-FLAP：等 chain 樣本收滿的時間上限＝max(2 秒, 90 幀)。樣本環是 60 筆，補幀實際跑的速度掉到串流的 2/3 也收得滿
inline constexpr std::int64_t kRifeVerdictWaitMinMs  = 2000;
inline constexpr int          kRifeVerdictWaitFrames = 90;
inline constexpr int          kRifeEdgeStrikes       = 4;      // §RIFE-TIER-EDGE：超標的視窗累計幾次就定案
inline constexpr std::int64_t kRifeEdgeForgetMs      = 10000;  // 這麼久沒有再超標，之前的次數不算
inline constexpr int          kRifeStarvedMinSamples = 4;   // 等過頭時至少要有這麼多筆才拿來當證據

enum class Action {
    Hold,        // RIFE 放得下，或樣本還沒收滿：不降級，也不走一般規則
    WarmingUp,   // RIFE 剛打開：同 Hold，呼叫端把這段時間的 chain 樣本丟掉
    Remeasure,   // 第一個視窗超標：同 Hold，呼叫端把已收的 chain 樣本丟掉重量
    DemoteToT2,  // 確定太慢：這一場改用一般補幀（呼叫端同樣要丟掉樣本）
    UseDefault,  // 走一般規則
};

struct Input {
    bool         rifeActive        = false;
    double       decodeMs          = 0.0;
    double       chainMs           = 0.0;  // 收滿 60 筆才有值
    bool         chainSamplesReady = false;
    int          chainSamples      = 0;    // 目前收到幾筆（沒收滿時用）
    double       chainPartialMs    = 0.0;  // 已收到的那幾筆的平均（沒收滿時用）
    double       frameBudgetMs     = 0.0;
    std::int64_t nowMs             = 0;    // 單調遞增的時鐘
};

class Judge {
public:
    Action step(const Input& in)
    {
        if (!in.rifeActive) {
            m_RifeOn = false;
            m_SlowFrames = 0;
            m_SlowWindows = 0;
            m_EdgeStrikes = 0;
            return Action::UseDefault;
        }
        if (in.frameBudgetMs <= 0.0) {
            m_SlowFrames = 0;
            return Action::UseDefault;
        }
        if (!m_RifeOn) {
            m_RifeOn = true;
            m_RifeOnSinceMs = in.nowMs;
            m_PendingSinceMs = in.nowMs + kRifeWarmupMs;
        }
        // §RIFE-TIER-FLAP：暖機排在解碼延遲之前（原因見檔頭）
        if (in.nowMs - m_RifeOnSinceMs < kRifeWarmupMs) {
            m_SlowFrames = 0;
            return Action::WarmingUp;
        }
        const double slowMs = in.frameBudgetMs * kRifeChainDemoteRatio;
        const bool decodeHigh = in.decodeMs > in.frameBudgetMs * kDefaultDemoteRatio;
        if (!in.chainSamplesReady) {
            m_SlowFrames = 0;
            if (in.nowMs - m_PendingSinceMs < verdictWaitMs(in.frameBudgetMs)) {
                return Action::Hold;
            }
            if (in.chainSamples >= kRifeStarvedMinSamples && in.chainPartialMs > slowMs) {
                // 等過頭還收不滿，而且收到的每一張平均就超過門檻：當成一個超標的視窗（同樣要連續兩個才定案）
                m_PendingSinceMs = in.nowMs;
                if (++m_SlowWindows < kRifeSlowWindows && !edgeStrike(in.nowMs)) {
                    return Action::Remeasure;
                }
                m_SlowWindows = 0;
                m_EdgeStrikes = 0;
                return Action::DemoteToT2;
            }
            return decodeHigh ? Action::UseDefault : Action::Hold;
        }
        m_PendingSinceMs = in.nowMs;
        const bool chainSlow = in.chainMs > slowMs;

        // chain 已經超標時先看 chain：弱卡上解碼偶爾也會衝高，兩個計數器互相打斷就誰都數不到 20
        if (!chainSlow && decodeHigh) {
            m_SlowFrames = 0;
            return Action::UseDefault;
        }
        if (!chainSlow) {
            m_SlowFrames = 0;
            m_SlowWindows = 0;
            return Action::Hold;
        }
        if (++m_SlowFrames < kRifeDemoteFrames) {
            return Action::Hold;
        }
        m_SlowFrames = 0;
        if (++m_SlowWindows < kRifeSlowWindows && !edgeStrike(in.nowMs)) {
            return Action::Remeasure;
        }
        m_SlowWindows = 0;
        m_EdgeStrikes = 0;
        return Action::DemoteToT2;
    }

    // 補幀的做法變了（三倍↔兩倍：三倍一幀推論兩次）：之前數到的都不算，從頭數兩個視窗。
    // 不重新暖機（RIFE 一直開著，時脈已經在高檔）。呼叫端同時要丟掉樣本
    void restart(std::int64_t nowMs)
    {
        m_SlowFrames = 0;
        m_SlowWindows = 0;
        m_EdgeStrikes = 0;
        if (m_RifeOn && nowMs > m_PendingSinceMs) {
            m_PendingSinceMs = nowMs;  // 樣本剛丟掉，等樣本的時間從現在起算（還在暖機就維持「暖機結束起算」）
        }
    }

    static std::int64_t verdictWaitMs(double frameBudgetMs)
    {
        const auto byFrames = (std::int64_t)(frameBudgetMs * kRifeVerdictWaitFrames);
        return byFrames > kRifeVerdictWaitMinMs ? byFrames : kRifeVerdictWaitMinMs;
    }

private:
    // §RIFE-TIER-EDGE：記一次超標的視窗；回 true＝累計夠了，直接定案
    bool edgeStrike(std::int64_t nowMs)
    {
        if (m_EdgeStrikes > 0 && nowMs - m_LastEdgeStrikeMs > kRifeEdgeForgetMs) {
            m_EdgeStrikes = 0;
        }
        m_LastEdgeStrikeMs = nowMs;
        return ++m_EdgeStrikes >= kRifeEdgeStrikes;
    }

    bool         m_RifeOn        = false;
    std::int64_t m_RifeOnSinceMs = 0;
    std::int64_t m_PendingSinceMs = 0;  // 從什麼時候開始等 chain 樣本（暖機結束，或上一次樣本還是滿的時候）
    int          m_SlowFrames    = 0;  // 連續幾幀的平均超標
    int          m_SlowWindows   = 0;  // 連續幾個乾淨視窗都超標
    int          m_EdgeStrikes   = 0;  // §RIFE-TIER-EDGE：超標的視窗累計次數（不要求連續）
    std::int64_t m_LastEdgeStrikeMs = 0;
};

} // namespace RifeTierPolicy
