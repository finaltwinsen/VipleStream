// VipleStream §UPSCALE-AUTO（2026-12-02，接續 U4 的 §UPSCALE-2D）
//
// U4 的 15afb724 用「獨立顯卡／內顯」決定放大器，但使用者要求功能必須依
// 「量到的訊號」自動調整，不可用硬體類型判斷（同 §VR-FRUC 自動停用的原則）。
// 這裡改成執行期量測：串流開始或解析度改變時，從品質最高的檔位往下，
// 每一檔實際跑幾幀並用 GPU timestamp query 量成本，選「每幀成本 ≤ 預算」
// 的最高檔位。之後持續監看，連續超預算就往下調；長期遠低於預算才試著往上，
// 且失敗會退回並進入長冷卻，避免在邊界來回抖動。
//
// 預算＝幀間隔的 6%。理由：放大只是單一後處理 pass，整個 client 每幀還有
// 解碼、FRUC、浮層與 present；留 94% 給其他工作可避免放大把 frame pacing
// 吃掉。120 fps 的幀間隔 8.33 ms → 0.5 ms，60 fps 的 16.67 ms → 1.0 ms，
// 與任務給的例子一致。
//
// 挑檔位用上面的預算；已經合格、正在用的檔位要持續超過幀間隔的 20%（最多 3.5 ms）才降（keepMs）。顯示卡沒什麼事做時
// 會自己降頻，同一個檔位的耗時變成好幾倍，但空檔其實很多：2026-12-23 在 1660 Ti 上 EWA Lanczos 從 0.18 變 2.9 ms，
// 用挑選的預算去降就一路退到雙線性，畫面白白變糊。真的忙不過來時耗時會遠超過這個上限，照樣會降。
//
// 這份 header 只放共用的選擇邏輯，GPU 量測與 shader/參數套用由各 renderer
// （plvk.cpp、vkfruc.cpp、d3d11va.cpp）負責。

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <SDL_log.h>

namespace UpscaleAuto {

// 品質排序：數字越小畫質越高、成本通常越高。
enum Tier {
    TIER_EWA_LANCZOS_CAS = 0,  // libplacebo：EWA Lanczos + CAS
    TIER_SPLINE36_CAS    = 1,  // libplacebo：Spline36 + CAS
    TIER_CATMULL_ROM_CAS = 2,  // 所有後端：Catmull-Rom + CAS
    TIER_CATMULL_ROM     = 3,  // 所有後端：Catmull-Rom
    TIER_BILINEAR        = 4,  // 硬體／shader 雙線性
    TIER_COUNT           = 5,
};

inline const char* tierName(int tier)
{
    switch (tier) {
    case TIER_EWA_LANCZOS_CAS: return "EWA Lanczos + CAS";
    case TIER_SPLINE36_CAS:    return "Spline36 + CAS";
    case TIER_CATMULL_ROM_CAS: return "Catmull-Rom + CAS";
    case TIER_CATMULL_ROM:     return "Catmull-Rom";
    case TIER_BILINEAR:        return "bilinear";
    default:                   return "bilinear";
    }
}

struct Candidate {
    int tier;
    const char* name;
};

class Selector {
public:
    // mode：StreamingPreferences::UpscalingMode 的數值（0=關閉、1=平衡、2=品質）。
    // frameRate：串流來源 fps，用來算預算。
    // cands/count：這個後端實際支援的檔位，必須由高品質排到低品質。
    // tag：log 前綴，例如 "libplacebo"、"VkFruc"、"D3D11"。
    // measurementAvailable：GPU timestamp 是否可用；false 時走保守預設。
    // needsBaseline：量測值含固定成本（tone map 等）時，先量雙線性當基線再相減。
    void configure(int mode, int frameRate, const Candidate* cands, int count,
                   const char* tag, bool measurementAvailable, bool needsBaseline)
    {
        m_mode = mode;
        m_tag = tag ? tag : "?";
        m_measureAvailable = measurementAvailable;
        m_needsBaseline = needsBaseline;
        m_frameRate = frameRate > 0 ? frameRate : 60;
        m_budgetMs = (1000.0 / (double)m_frameRate) * kBudgetFraction;
        m_keepMs = (std::max)(m_budgetMs * kOverBudgetFactor,
                              (std::min)((1000.0 / (double)m_frameRate) * kKeepFraction, kKeepMaxMs));

        m_numCands = 0;
        for (int i = 0; i < count && m_numCands < (int)(sizeof(m_cands) / sizeof(m_cands[0])); i++) {
            // 關閉＝只留雙線性；平衡＝上限 Catmull-Rom（不掛 CAS）；
            // 品質＝後端支援的全部檔位。
            if (mode == 0) {
                if (cands[i].tier != TIER_BILINEAR) {
                    continue;
                }
            }
            else if (mode == 1) {
                // 平衡＝上限 Catmull-Rom，不掛 CAS。
                if (cands[i].tier < TIER_CATMULL_ROM) {
                    continue;
                }
            }
            m_cands[m_numCands++] = cands[i];
        }
        if (m_numCands == 0) {
            m_cands[m_numCands++] = { TIER_BILINEAR, tierName(TIER_BILINEAR) };
        }

        m_geometryValid = false;
        m_active = true;

        if (mode == 0) {
            setSteady(TIER_BILINEAR);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto %s: off (bilinear)", m_tag);
            return;
        }

        if (!m_measureAvailable) {
            // 量不到 GPU 時間（沒有 timestamp query）時不能用猜的硬體類型，
            // 只能選一個已知中等成本、各後端都有的檔位。Catmull-Rom 不含
            // CAS，比 CAS 檔位少一次 5-tap 取樣，是保守的中間值。
            int fallback = TIER_CATMULL_ROM;
            bool found = false;
            for (int i = 0; i < m_numCands; i++) {
                if (m_cands[i].tier == TIER_CATMULL_ROM) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                fallback = TIER_BILINEAR;
            }
            setSteady(fallback);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto %s: GPU timestamp unavailable; "
                        "conservative fixed tier=%s (no adaptive probing)",
                        m_tag, tierName(fallback));
            return;
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto %s: budget=%.2fms (%.0f%% of %.2fms), "
                    "candidates=%d, will probe from highest quality",
                    m_tag, m_budgetMs, kBudgetFraction * 100.0,
                    1000.0 / (double)m_frameRate, m_numCands);
        resetProbe(0);
    }

    // 解析度或來源／目標尺寸改變時重新從最高檔位量起。
    // 由 renderer 每幀呼叫；尺寸沒變就什麼都不做。
    void notifyGeometry(int srcW, int srcH, int dstW, int dstH)
    {
        if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
            return;
        }
        if (m_geometryValid && m_srcW == srcW && m_srcH == srcH &&
            m_dstW == dstW && m_dstH == dstH) {
            return;
        }
        m_srcW = srcW; m_srcH = srcH; m_dstW = dstW; m_dstH = dstH;
        m_geometryValid = true;
        if (m_mode != 0 && m_measureAvailable) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto %s: geometry %dx%d -> %dx%d, re-probe",
                        m_tag, srcW, srcH, dstW, dstH);
            resetProbe(0);
        }
    }

    // 目前這一幀應該用哪個檔位。非放大時 renderer 直接走雙線性，不必理會。
    int currentTier() const { return m_selected; }

    bool probing() const { return m_phase == Phase::Probe || m_phase == Phase::Baseline; }

    // 回報「剛剛用 currentTier() 畫完那一幀」的 GPU 成本（奈秒）。
    // 0 表示這一幀量不到（query 尚未就緒／不支援），直接忽略。
    void reportCost(uint64_t ns)
    {
        if (m_mode == 0 || !m_measureAvailable || ns == 0) {
            return;
        }
        const double totalMs = (double)ns / 1e6;

        if (m_phase == Phase::Baseline) {
            if (m_warmup > 0) { m_warmup--; return; }
            addSample(totalMs);
            if ((int)m_samples.size() >= kProbeSamples) {
                m_baselineMs = median();
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-UPSCALE] auto %s: bilinear baseline=%.3fms",
                            m_tag, m_baselineMs);
                resetSamples();
                beginProbeCandidate(m_candIndex);
            }
            return;
        }

        double costMs = totalMs;
        if (m_needsBaseline) {
            costMs -= m_baselineMs;
            if (costMs < 0.0) costMs = 0.0;
        }
        m_costMs.store(costMs);
        m_displayTier.store(m_selected);
        m_framesSinceLog++;

        if (m_phase == Phase::Probe) {
            if (m_warmup > 0) { m_warmup--; return; }
            addSample(costMs);
            // 明確爆表的檔位（例如內顯跑 EWA Lanczos 會到十幾 ms）不用等滿
            // 10 幀，3 幀就夠判斷，減少試探期間的卡頓。
            // 降檔之後的試探是在「剛剛那個檔位太慢」的狀況下量的，用同一個上限，不然會一路降到底
            const double limitMs = m_downProbe ? m_keepMs : m_budgetMs;
            const bool earlyReject = ((int)m_samples.size() >= 3 &&
                                      median() > limitMs * 4.0 &&
                                      m_candIndex < m_numCands - 1);
            if ((int)m_samples.size() >= kProbeSamples || earlyReject) {
                const double med = median();
                const bool fits = med <= limitMs;
                const bool last = (m_candIndex >= m_numCands - 1);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-UPSCALE] auto %s: probe tier=%s cost=%.3fms budget=%.2fms -> %s",
                            m_tag, tierName(m_selected), med, limitMs,
                            fits ? "accept" : (last ? "last tier" : "too slow, step down"));
                if (fits || last) {
                    m_downProbe = false;
                    m_selected = m_cands[m_candIndex].tier;
                    m_phase = Phase::Steady;
                    m_overBudget = 0;
                    m_underBudget = 0;
                    m_stableSinceMs = nowMs();
                    m_upProbeOnFail = false;
                    m_retestLeft = 0;  // 穩定後的降檔已有 90 幀持續超預算的確認
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-UPSCALE] auto %s: selected tier=%s cost=%.3fms budget=%.2fms",
                                m_tag, tierName(m_selected), med, m_budgetMs);
                }
                else if (m_upProbeOnFail) {
                    // 往上一檔的試探失敗：退回原本已穩定的檔位，並進入長冷卻，
                    // 不要在同一個負載下反覆上下切換。
                    m_upProbeOnFail = false;
                    m_candIndex = m_prevIndexBeforeUp;
                    m_selected = m_prevTierBeforeUp;
                    m_displayTier.store(m_selected);
                    m_phase = Phase::Steady;
                    m_overBudget = 0;
                    m_underBudget = 0;
                    m_lastUpProbeMs = nowMs();
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-UPSCALE] auto %s: up-probe failed (%.3f > %.2fms), "
                                "back to %s",
                                m_tag, med, m_budgetMs, tierName(m_selected));
                }
                else if (m_retestLeft > 0) {
                    // §UPSCALE-RETEST：開場（或改解析度）那幾幀 GPU 常有尖峰
                    // （shader 編譯、解碼器暖機），第一個被判太慢的檔位可能只是
                    // 碰上尖峰；直接降檔要等 60 秒的往上試探冷卻才回得來。
                    // 每一輪初次量測只複測一次：先丟掉約半秒的幀讓尖峰過去，
                    // 同一檔再量一次，仍然太慢才往下。
                    m_retestLeft--;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-UPSCALE] auto %s: re-test tier=%s after settle "
                                "(%d frames)",
                                m_tag, tierName(m_selected), retestSettleFrames());
                    beginProbeCandidate(m_candIndex);
                    m_warmup = retestSettleFrames();
                }
                else {
                    m_candIndex++;
                    beginProbeCandidate(m_candIndex);
                }
            }
        }
        else { // Steady：持續監看，超出預算連續一段時間就往下調。
            if (costMs > m_keepMs) {
                m_overBudget++;
                m_underBudget = 0;
            }
            else if (costMs < m_budgetMs * kUnderBudgetFactor) {
                m_underBudget++;
                m_overBudget = 0;
            }
            else {
                m_overBudget = 0;
                m_underBudget = 0;
            }

            if (m_overBudget >= kOverBudgetFrames &&
                m_candIndex < m_numCands - 1 &&
                nowMs() - m_lastDownshiftMs > kDownshiftCooldownMs) {
                m_lastDownshiftMs = nowMs();
                m_overBudget = 0;
                m_underBudget = 0;
                m_candIndex++;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-UPSCALE] auto %s: sustained over budget (%.3f > %.2fms), "
                            "downshift to %s",
                            m_tag, costMs, m_keepMs, tierName(m_cands[m_candIndex].tier));
                m_downProbe = true;
                beginProbeCandidate(m_candIndex);
            }
            else if (m_underBudget >= kUnderBudgetFrames &&
                     m_candIndex > 0 &&
                     nowMs() - m_lastUpProbeMs > kUpProbeCooldownMs) {
                m_lastUpProbeMs = nowMs();
                m_underBudget = 0;
                m_prevTierBeforeUp = m_selected;
                m_prevIndexBeforeUp = m_candIndex;
                m_upProbeOnFail = true;
                m_candIndex--;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-UPSCALE] auto %s: long idle headroom (%.3f < %.2fms), "
                            "try %s",
                            m_tag, costMs, m_budgetMs, tierName(m_cands[m_candIndex].tier));
                beginProbeCandidate(m_candIndex);
            }
        }

        if (m_framesSinceLog >= (uint64_t)(m_frameRate * 5)) {
            m_framesSinceLog = 0;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto %s: status tier=%s cost=%.3fms budget=%.2fms %s",
                        m_tag, tierName(m_selected), costMs, m_budgetMs,
                        m_phase == Phase::Steady ? "steady" : "probing");
        }
    }

    // 量測暫時失敗（query 沒就緒）。保持目前檔位，不當成超預算。
    void reportUnavailable() {}

    const char* displayText() const
    {
        static thread_local char buf[160];
        const int tier = m_displayTier.load();
        const double cost = m_costMs.load();
        if (m_mode == 0 || !m_measureAvailable) {
            std::snprintf(buf, sizeof(buf), "%s", tierName(tier));
        }
        else {
            std::snprintf(buf, sizeof(buf), "%s (%.2f/%.2f ms)",
                          tierName(tier), cost, cost > m_budgetMs ? m_keepMs : m_budgetMs);
        }
        return buf;
    }

    double budgetMs() const { return m_budgetMs; }
    double costMs() const { return m_costMs.load(); }

private:
    enum class Phase { Baseline, Probe, Steady };
    static constexpr double kBudgetFraction = 0.06;
    static constexpr double kOverBudgetFactor = 1.15;
    static constexpr double kKeepFraction = 0.20;
    static constexpr double kKeepMaxMs = 3.5;
    static constexpr double kUnderBudgetFactor = 0.55;
    static constexpr int kProbeSamples = 10;
    static constexpr int kOverBudgetFrames = 90;
    static constexpr int kUnderBudgetFrames = 900;
    static constexpr int64_t kDownshiftCooldownMs = 2000;
    static constexpr int64_t kUpProbeCooldownMs = 60000;
    static constexpr int kRetestsPerRound = 1;

    // 複測前丟掉的幀數：約半秒，至少與一般試探的暖機一樣。
    int retestSettleFrames() const
    {
        const int frames = m_frameRate / 2;
        return frames > 2 ? frames : 2;
    }

    static int64_t nowMs()
    {
        return (int64_t)(SDL_GetTicks64());
    }

    void setSteady(int tier)
    {
        m_selected = tier;
        m_displayTier.store(tier);
        m_phase = Phase::Steady;
    }

    void resetProbe(int startIndex)
    {
        m_candIndex = startIndex;
        m_baselineMs = 0.0;
        m_overBudget = 0;
        m_underBudget = 0;
        m_lastDownshiftMs = 0;
        // §REVIEW-1215 R065：不修——m_lastUpProbeMs 刻意不歸零。重設後是從最高檔重新量一輪，較高的檔位剛被量過；
        // 歸零會讓「往上試探」在剛量完之後馬上再切一次檔位，改掉調校過的 60 秒試探節拍。
        m_upProbeOnFail = false;
        m_downProbe = false;
        m_prevIndexBeforeUp = 0;
        m_retestLeft = kRetestsPerRound;
        if (m_needsBaseline) {
            m_phase = Phase::Baseline;
            m_selected = TIER_BILINEAR;
            m_displayTier.store(m_selected);
            m_warmup = 2;
            resetSamples();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto %s: measuring bilinear baseline first", m_tag);
        }
        else {
            beginProbeCandidate(startIndex);
        }
    }

    void beginProbeCandidate(int index)
    {
        if (index < 0) index = 0;
        if (index >= m_numCands) index = m_numCands - 1;
        m_candIndex = index;
        m_selected = m_cands[index].tier;
        m_displayTier.store(m_selected);
        m_phase = Phase::Probe;
        m_warmup = 2;
        resetSamples();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] auto %s: probing tier=%s",
                    m_tag, tierName(m_selected));
    }

    void resetSamples()
    {
        m_samples.clear();
    }

    void addSample(double v)
    {
        m_samples.push_back(v);
    }

    double median() const
    {
        if (m_samples.empty()) return 0.0;
        std::vector<double> sorted = m_samples;
        std::sort(sorted.begin(), sorted.end());
        const size_t n = sorted.size();
        if (n % 2 == 0) {
            return (sorted[n / 2 - 1] + sorted[n / 2]) / 2.0;
        }
        return sorted[n / 2];
    }

    int m_mode = 2;
    const char* m_tag = "?";
    bool m_measureAvailable = false;
    bool m_needsBaseline = false;
    int m_frameRate = 60;
    double m_budgetMs = 1.0;  // 挑檔位的上限
    double m_keepMs = 3.3;    // 已經在用的檔位：持續超過這個才降
    bool m_active = true;

    Candidate m_cands[TIER_COUNT] = {};
    int m_numCands = 0;
    int m_candIndex = 0;
    int m_selected = TIER_BILINEAR;
    Phase m_phase = Phase::Steady;
    int m_warmup = 0;
    std::vector<double> m_samples;
    double m_baselineMs = 0.0;
    int m_overBudget = 0;
    int m_underBudget = 0;
    int64_t m_lastDownshiftMs = 0;
    int64_t m_lastUpProbeMs = 0;
    bool m_upProbeOnFail = false;
    bool m_downProbe = false;  // 這一輪試探是因為原本的檔位太慢
    int m_retestLeft = 0;
    int m_prevIndexBeforeUp = 0;
    int m_prevTierBeforeUp = TIER_BILINEAR;
    int64_t m_stableSinceMs = 0;
    uint64_t m_framesSinceLog = 0;

    int m_srcW = 0, m_srcH = 0, m_dstW = 0, m_dstH = 0;
    bool m_geometryValid = false;

    // 給其他執行緒（效能浮層）讀的顯示值。只放 atomic，不放整個狀態機。
    std::atomic<int> m_displayTier { TIER_BILINEAR };
    std::atomic<double> m_costMs { 0.0 };
};

} // namespace UpscaleAuto
