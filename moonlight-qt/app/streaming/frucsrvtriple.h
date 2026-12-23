// VipleStream §FRUC-SRV-3X：主機協力補幀支援三倍的純邏輯（Vulkan 渲染器）。
// 不依賴 Qt／SDL／Vulkan，單元測試在 moonlight-qt/tests/fruc_srv_triple。
#pragma once

#include <cstdint>

#include "frucfpspolicy.h"
#include "video/ffmpeg-renderers/srvwarp_layout.h"

namespace FrucSrvTriple {

// §FRUC-SRV-3X：Vulkan 渲染器（一般主動與主機協力）與主機協力（含 D3D11／Auto）支援三倍；
// D3D11 的一般補幀（Generic）不支援三倍；Vulkan 非主機協力的被動模式由接收比例動態決定 1x/2x/3x，不吃主動三倍。
inline bool tripleAllowed(bool isVulkanRenderer, bool isServerAssist, bool passivePref)
{
    if (!isVulkanRenderer && !isServerAssist) {
        return false;
    }
    if (!isServerAssist && passivePref) {
        return false;
    }
    return true;
}

// 依畫面目標幀率決定主動倍率：要求三倍但 uiFps / 3 < 30（即低於 90 fps）時退回兩倍。
// uiFps <= 0（未知或測試／dump）時尊重 tripleWanted 回 3。
inline int activeRatioForUiFps(int uiFps, bool tripleWanted)
{
    if (!tripleWanted) {
        return 2;
    }
    if (uiFps > 0 && uiFps / 3 < FrucFpsPolicy::kMinServerFps) {
        return 2;
    }
    return 3;
}

struct SessionFpsPlan {
    int serverFps = 0;
    int ratio = 2;
    bool passive = false;
    bool tripleActive = false;
    FrucFpsPolicy::Reason reason = FrucFpsPolicy::Reason::DefaultDual;
};

// session.cpp 與預設碼率共用的幀率決策：Vulkan 或主機協力可三倍；D3D11／Auto 的一般補幀維持兩倍，
// 主機協力忽略被動模式。
inline SessionFpsPlan planSessionFps(int uiFps, int displayHz,
                                     bool isVulkanRenderer, bool isServerAssist,
                                     bool passivePref, bool triplePref)
{
    SessionFpsPlan out;
    if (isVulkanRenderer && !isServerAssist && passivePref) {
        out.serverFps = uiFps;
        out.ratio = 1;
        out.passive = true;
        out.tripleActive = false;
        out.reason = FrucFpsPolicy::Reason::DefaultDual;
        return out;
    }

    const bool tripleWanted = triplePref && tripleAllowed(isVulkanRenderer, isServerAssist, passivePref);
    const FrucFpsPolicy::Plan p = FrucFpsPolicy::activePlan(uiFps, displayHz, tripleWanted);
    out.serverFps = p.serverFps;
    out.ratio = p.ratio;
    out.passive = false;
    out.tripleActive = (p.ratio == 3);
    out.reason = p.reason;
    return out;
}

// §FRUC-SESSION：只剩主機協力時用這兩個（上面與下面那兩個多參數的之後會刪）。不分渲染器，也沒有被動模式
inline SessionFpsPlan planSessionFps(int uiFps, int displayHz, bool triplePref)
{
    const FrucFpsPolicy::Plan p = FrucFpsPolicy::activePlan(uiFps, displayHz, triplePref);
    SessionFpsPlan out;
    out.serverFps = p.serverFps;
    out.ratio = p.ratio;
    out.tripleActive = p.ratio == 3;
    out.reason = p.reason;
    return out;
}

inline int effectiveBitrateFps(int uiFps, bool triplePref)
{
    return triplePref && uiFps / 3 >= FrucFpsPolicy::kMinServerFps ? uiFps / 3 : uiFps / 2;
}

// 預設碼率用的有效主機幀率（對齊 planSessionFps，避免主機協力開三倍卻照 fps/2 估碼率）。
inline int effectiveBitrateFps(int uiFps, bool isVulkanRenderer, bool isServerAssist,
                               bool passivePref, bool triplePref, bool& outPassiveFullFps)
{
    if (isVulkanRenderer && !isServerAssist && passivePref) {
        outPassiveFullFps = true;
        return uiFps;
    }
    outPassiveFullFps = false;
    if (triplePref && tripleAllowed(isVulkanRenderer, isServerAssist, passivePref) &&
        uiFps / 3 >= FrucFpsPolicy::kMinServerFps) {
        return uiFps / 3;
    }
    return uiFps / 2;
}

// /launch、/resume 的 flatFrucSrvRatio：讓主機挑得出 1/3 與 1/2 都整除的顯示器更新率（舊主機忽略）。
// 看實際要的幀率，不看偏好：目標太低時會從三倍退成兩倍（frucfpspolicy.h）
inline int launchRatio(int uiFps, int hostFps)
{
    return hostFps > 0 && uiFps >= hostFps * 5 / 2 ? 3 : 2;
}

constexpr int kMaxRequestFps = 360;  // 改幀率訊息（0x5504）的上限

// 用 LiRequestFpsChange 要求主機改送的幀率（畫面 fps ÷ ratio；1＝完整幀率）。
// 只用在開場就向主機要 1/2 或 1/3 的場次（HostRatioTracker::active），所以 /2、/3 不必再套 30 fps 下限。
inline int serverFpsForRatio(int uiFps, int ratio)
{
    if (uiFps <= 0) {
        return 0;
    }
    if (ratio <= 1) {
        return uiFps < kMaxRequestFps ? uiFps : kMaxRequestFps;
    }
    return ratio >= 3 ? uiFps / 3 : uiFps / 2;
}

// §FRUC-3X-HOSTFPS：補幀場次目前請主機送的幀率。動態降成兩倍時主機要改送 1/2，否則輸出只剩目標的三分之二
// （小米平板實測：目標 120、主機 40、補成 80）。升回三倍再改回 1/3。主機換幀率要送一次關鍵幀，所以升回有次數上限；
// 用完就留在兩倍（輸出仍是目標幀率）。
// §FRUC-SESSION：停補時改要完整幀率（ratio 1），兩倍起算的場次也要。開場就向主機要完整幀率的場次（沒開補幀、
// 低於 60 fps 而螢幕跟得上的那種）active 是 false，完全不動。
constexpr int kMaxTripleReturns = 3;

struct HostRatioTracker {
    int uiFps = 0;
    int hostFps = 0;
    int returns = 0;     // 改回 1/3 的次數
    bool active = false; // 這一場開場向主機要的是 1/2 或 1/3，中途可以改
    bool triple = false; // 這一場開場向主機要的是 1/3
    bool gpuLimited = false; // 目前因為 GPU 太慢停在兩倍；協力停用再恢復、渲染器重建時從兩倍接著跑

    void begin(int ui, int launchFps, bool frucOn)
    {
        uiFps = ui;
        hostFps = launchFps;
        returns = 0;
        gpuLimited = false;
        active = frucOn && ui > 0 && launchFps > 0 && launchFps < ui;
        triple = frucOn && ui > 0 && ui / 3 >= FrucFpsPolicy::kMinServerFps && launchFps == ui / 3;
    }

    bool mayReturnToTriple() const { return !triple || returns < kMaxTripleReturns; }

    // 回傳要請主機改送的幀率；0＝不用動（主機開場就送完整幀率，或已經是這個幀率）
    int change(int ratio)
    {
        if (!active) {
            return 0;
        }
        if (ratio >= 3 && !triple) {
            ratio = 2;  // 兩倍起算的場次沒有 1/3（可能低於 30 fps）
        }
        const int target = serverFpsForRatio(uiFps, ratio);
        if (target <= 0 || target == hostFps) {
            return 0;
        }
        if (ratio >= 3 && hostFps == serverFpsForRatio(uiFps, 2)) {
            ++returns;  // 只算 1/2 → 1/3；停補後使用者恢復（完整幀率 → 1/3）不算
        }
        hostFps = target;
        return target;
    }
};

struct WarpPass {
    float t = 0.5f;
    uint32_t mode = SrvWarp::kModeInterp;
};

struct WarpPlan {
    int count = 1;
    WarpPass pass[2] = {};
};

// 主機協力 srv_warp 每一張真實畫面的派送計畫：
//   - 內插模式（mode=0）：3x 取 t=1/3、2/3（prev 與 curr 之間等分）；2x 或降級成 2x 取 t=1/2。
//   - 外推模式（mode=1）：srv_warp.comp 用 sampleCurr(p + pc.t * vb) 從真實幀 curr 往前推，
//     1.0 等於一個主機幀間隔。2x 為 real(0) → +1/2；3x 依同一基準等分為 real(0) → +1/3 → +2/3。
//   - 信心不足（repeatMode != 0）：兩張補幀都套用同一個 repeatMode（內插 2＝重複前幀，外推 3＝重複現幀）。
//   - 首幀內插（firstFrame && !extrapolate）：沒有前一張可內插，維持原本的直接拷貝（t=0, mode=Extrap）。
inline WarpPlan buildWarpPlan(bool effectiveTriple, bool extrapolate, bool firstFrame, int repeatMode)
{
    WarpPlan plan;
    const bool firstInterpDirect = firstFrame && !extrapolate;
    const uint32_t mode = (repeatMode != 0)
        ? static_cast<uint32_t>(repeatMode)
        : ((extrapolate || firstInterpDirect) ? SrvWarp::kModeExtrap : SrvWarp::kModeInterp);

    if (effectiveTriple) {
        plan.count = 2;
        plan.pass[0].t = firstInterpDirect ? 0.0f : (1.0f / 3.0f);
        plan.pass[0].mode = mode;
        plan.pass[1].t = firstInterpDirect ? 0.0f : (2.0f / 3.0f);
        plan.pass[1].mode = mode;
    } else {
        plan.count = 1;
        plan.pass[0].t = firstInterpDirect ? 0.0f : 0.5f;
        plan.pass[0].mode = mode;
    }
    return plan;
}

enum class PresentSlot : int {
    Real = 0,
    Interp1 = 1,
    Interp2 = 2,
};

struct PresentOrder {
    int count = 1;
    PresentSlot order[3] = { PresentSlot::Real, PresentSlot::Real, PresentSlot::Real };
};

// 呈現順序：
//   - 內插：補幀在真幀之前（2x: Interp1 → Real；3x: Interp1 → Interp2 → Real）
//   - 外推：真幀先出再接往未來外推的補幀（2x: Real → Interp1；3x: Real → Interp1 → Interp2）
inline PresentOrder buildPresentOrder(bool dualPresent, bool triplePresent, bool extrapolate)
{
    PresentOrder ord;
    if (!dualPresent) {
        ord.count = 1;
        ord.order[0] = PresentSlot::Real;
        return ord;
    }
    if (triplePresent) {
        ord.count = 3;
        if (extrapolate) {
            ord.order[0] = PresentSlot::Real;
            ord.order[1] = PresentSlot::Interp1;
            ord.order[2] = PresentSlot::Interp2;
        } else {
            ord.order[0] = PresentSlot::Interp1;
            ord.order[1] = PresentSlot::Interp2;
            ord.order[2] = PresentSlot::Real;
        }
        return ord;
    }
    ord.count = 2;
    if (extrapolate) {
        ord.order[0] = PresentSlot::Real;
        ord.order[1] = PresentSlot::Interp1;
    } else {
        ord.order[0] = PresentSlot::Interp1;
        ord.order[1] = PresentSlot::Real;
    }
    return ord;
}

// 3x 主機協力動態降級門檻。分母是主機每張的間隔：那段時間內要補完兩張（三倍）或一張（兩倍），做得完就不該降級。
//   - 降級：兩張合計超過 75%（剩下的留給解碼後的轉換與貼圖）。
//   - 升回：降成兩倍後只補一張，單張低於 28%（換算兩張 56%），跟 75% 之間留遲滯。
// 這是量到的時間，不是 GPU 的極限：負載輕時 GPU 會降頻，同樣的工作量到的時間會變長。門檻訂得低，跑得動的裝置
// 會因為省電降頻被判成太慢（小米平板 2.1.134 用 50%，開場 3 秒就降級）。
constexpr double kSrvDowngradeBudgetFrac = 0.75;
constexpr double kSrvUpgradeBudgetFrac = 0.28;
// 協力補幀整個停用（退回一般補幀）的門檻，同一個分母。三倍要比降級的寬，太慢時才會先降成兩倍，而不是整個停用
constexpr double kSrvAutoOffBudgetFrac = 0.60;
constexpr double kSrvAutoOffBudgetFracTriple = 0.90;
inline double autoOffBudgetFrac(bool triple)
{
    return triple ? kSrvAutoOffBudgetFracTriple : kSrvAutoOffBudgetFrac;
}
constexpr int kSrvDowngradeFrames = 30;

inline double outputFrameBudgetMs(int streamFps, int ratio)
{
    const int fps = streamFps > 0 ? streamFps : 60;
    const int r = ratio >= 1 ? ratio : 2;
    return 1000.0 / static_cast<double>(fps * r);
}

inline double downgradeThresholdMs(int streamFps)
{
    return outputFrameBudgetMs(streamFps, 1) * kSrvDowngradeBudgetFrac;
}

inline double upgradeThresholdMs(int streamFps)
{
    return outputFrameBudgetMs(streamFps, 1) * kSrvUpgradeBudgetFrac;
}

enum class DowngradeAction {
    Keep = 0,
    DowngradeToDual = 1,
    UpgradeToTriple = 2,
};

inline DowngradeAction evaluateDowngrade(double meanWarpMs, int streamFps,
                                         bool currentlyDowngraded, bool inCooldown,
                                         int upgradeFramesNeeded,
                                         int& aboveCount, int& belowCount)
{
    const double downThresh = downgradeThresholdMs(streamFps);
    const double upThresh = upgradeThresholdMs(streamFps);

    if (!currentlyDowngraded && meanWarpMs > downThresh) {
        belowCount = 0;
        if (++aboveCount >= kSrvDowngradeFrames) {
            aboveCount = 0;
            return DowngradeAction::DowngradeToDual;
        }
        return DowngradeAction::Keep;
    }

    if (currentlyDowngraded && !inCooldown && meanWarpMs < upThresh) {
        aboveCount = 0;
        const int need = upgradeFramesNeeded > 0 ? upgradeFramesNeeded : 1;
        if (++belowCount >= need) {
            belowCount = 0;
            return DowngradeAction::UpgradeToTriple;
        }
        return DowngradeAction::Keep;
    }

    if (meanWarpMs <= downThresh) {
        aboveCount = 0;
    }
    if (meanWarpMs >= upThresh) {
        belowCount = 0;
    }
    return DowngradeAction::Keep;
}

} // namespace FrucSrvTriple
