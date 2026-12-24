// §VR-SYNTH-SHARED（2026-12-24）：補幀與全速共用四條 swapchain 的輪流／切換判斷。
// 純邏輯、不依賴 OpenXR／Qt／libplacebo，tests/xr_synth_auto/swap_ring_test.cpp 直接測。
//
// 四條 swapchain 都是普通高度（兩眼並排一條，不是舊版兩倍高）。每張串流影像的真的那一格寫一條，
// 補出來的那一格寫下一條；四條輪流（真的在第 0 條時補幀在第 1 條，下一張真的從第 2 條開始）。
// 兩眼共用一組，沒有補幀時也照樣輪流，所以全速↔半速補幀只是要不要寫第二條，不必重建。
#pragma once

#include <cstdint>

namespace xrswap {

constexpr int kSharedSlots = 4;

// 這一張真的影像用哪一條（next 是上一張發布後的下一個 slot）
inline int realSlotFor(int next, int rings = kSharedSlots)
{
    return rings > 0 ? next % rings : -1;
}

// 補出來的那一格用哪一條（和真的那一格相鄰；舊版是同一條 swapchain 的上下半）
inline int synthSlotFor(int realSlot, int rings = kSharedSlots)
{
    return (realSlot >= 0 && rings > 1) ? (realSlot + 1) % rings : -1;
}

// 這一張發布之後下一張從哪一條開始。synthPublished＝補出來那張也真的 release 了；
// 補幀遲到／略過／失敗時只有真的那一條發布，下一張往後一條（不會蓋掉剛發布的那一條）。
inline int nextSlotAfter(int realSlot, bool synthPublished, int rings = kSharedSlots)
{
    if (realSlot < 0 || rings <= 0) {
        return -1;
    }
    return (realSlot + (synthPublished ? 2 : 1)) % rings;
}

// 全速 ↔ 半速補幀的切換方式。sharedRing＝這一場有四條同尺寸、同格式的普通高度 swapchain；
// sameGeometry＝這一張要的寬高和現在的一樣（注視點圖層等會改高度的情況不算）。
// 只有兩者都成立才原地切換、不重建；其他情況維持原本的退休重建路徑。
enum class SwitchAction { None, InPlace, Rebuild };

inline SwitchAction switchAction(bool synthOn, bool wantSynth, bool sharedRing, bool sameGeometry)
{
    if (synthOn == wantSynth) {
        return SwitchAction::None;
    }
    return (sharedRing && sameGeometry) ? SwitchAction::InPlace : SwitchAction::Rebuild;
}

// 兩條 swapchain 能不能共用同一組配置：格式由 XrVideo 的候選順序決定（同一場次一致），
// 尺寸不同（解析度、注視點還原倍率、注視點圖層）就不能共用，維持原來的 retired/rebuild。
inline bool canShareSwapchain(int width, int height, int curWidth, int curHeight)
{
    return width > 0 && height > 0 && width == curWidth && height == curHeight;
}

// 10 秒統計行要看得出的切換次數與切換時漏掉的影格數。beginSwitch 開一個視窗，直到下一張成功發布；
// 視窗內 render thread 丟掉的影格（ensureSwapchain 失敗、轉換失敗、map 失敗、GPU 卡住等）都算在內。
// finish() 給場次結束用：還沒關閉的視窗也要結算，pending 才不會跨場次。
class SwitchTracker {
public:
    void beginSwitch()
    {
        ++m_Switches;
        m_Pending = true;
        m_WindowMissed = 0;
    }
    void noteDropped()
    {
        if (m_Pending) {
            ++m_WindowMissed;
        }
    }
    // 回傳 true＝這次發布關掉了切換視窗
    bool notePublished()
    {
        if (!m_Pending) {
            return false;
        }
        m_Missed += m_WindowMissed;
        m_WindowMissed = 0;
        m_Pending = false;
        return true;
    }
    void finish()
    {
        if (m_Pending) {
            m_Missed += m_WindowMissed;
            m_WindowMissed = 0;
            m_Pending = false;
        }
    }
    uint32_t switches() const { return m_Switches; }
    uint32_t missed() const { return m_Missed; }
    bool pending() const { return m_Pending; }
    uint32_t windowMissed() const { return m_WindowMissed; }
    void resetAll() { *this = SwitchTracker(); }

private:
    uint32_t m_Switches = 0;
    uint32_t m_Missed = 0;
    uint32_t m_WindowMissed = 0;
    bool m_Pending = false;
};

// 補幀那一半要不要畫。真的那一張已經 release/發布才走到這裡，所以任何 Skip 都只會讓那一格
// 重複顯示真的、不會送出沒寫完的 swapchain 影像。
enum class SynthDecision { Draw, SkipBusy, SkipReuse, SkipRightMissing };

inline SynthDecision synthDecision(bool newerPending, bool holdFrame, bool targetTooEarly, bool rightMissing)
{
    if (newerPending && !holdFrame) {
        return SynthDecision::SkipBusy;
    }
    if (targetTooEarly) {
        return SynthDecision::SkipReuse;
    }
    if (rightMissing) {
        return SynthDecision::SkipRightMissing;
    }
    return SynthDecision::Draw;
}

}  // namespace xrswap
