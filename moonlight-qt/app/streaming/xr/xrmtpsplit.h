// VipleStream 2.0 §VR-MTP-SPLIT：把一張顯示影像的 MTP 拆成五段（純邏輯，不依賴 Qt／SDL／網路）。
//
// MTP（[VIPLE-VR-MTP10] 的 p50）＝ predictedDisplayTime − sampleTime（都是 client steady 時鐘）。畫面從
// 頭部取樣到顯示經過好幾個新增一整格的位置；只加總 MTP 看不出多出來的那個顯示週期落在哪一段。
// 這裡用同一張影像、同一個時鐘的五個時刻拆開：
//   s2d：sampleTime → 解碼完成（VrRenderMetaRing::publish 的時刻；含上行、主機、擷取／編碼、傳輸、解碼）
//   d2r：解碼完成 → 影像 render thread 開始處理（含 decoder 輸出與 mailbox 等待）
//   r2g：render thread 開始 → GPU 做完（map／render／GPU 工作）
//   g2l：GPU 做完 → frame thread 挑到這張影像（latch；含 xrReleaseSwapchainImage 發布、緩衝排隊、等格點）
//   l2p：latch → 這一格的 predictedDisplayTime（含 runtime 的提前量、合成器排隊格數）
// 五段相加就是 MTP；各段都是 µs，時間不單調（時鐘跳動或舊資料）時夾成 0。
//
// 另附 locateExtraFrame：比較兩個 10 s 視窗的中位數，指出哪一段多了接近一個顯示週期（離群或雜訊太大回 None）。
#pragma once

#include <cstdint>

namespace xrmtpsplit {

struct Stages {
    bool valid = false;
    uint32_t s2dUs = 0;  // sampleTime → decode complete
    uint32_t d2rUs = 0;  // decode complete → image render thread start
    uint32_t r2gUs = 0;  // render thread start → GPU done
    uint32_t g2lUs = 0;  // GPU done → latch（picked）
    uint32_t l2pUs = 0;  // latch → predictedDisplayTime

    uint64_t sumUs() const
    {
        return static_cast<uint64_t>(s2dUs) + d2rUs + r2gUs + g2lUs + l2pUs;
    }
};

inline uint32_t clampDiffUs(uint64_t laterNs, uint64_t earlierNs)
{
    if (laterNs <= earlierNs) {
        return 0;
    }
    const uint64_t d = (laterNs - earlierNs) / 1000ull;
    return static_cast<uint32_t>(d > 0xffffffffull ? 0xffffffffull : d);
}

// 五個時刻都是 client steady 時鐘的奈秒。sampleNs／decodeNs／gpuNs／latchNs／pdtNs 有任何一個是 0
// （沒有回聲樣本、沒有解碼時間、沒有顯示格點）就不算，回 valid=false；pdtNs <= sampleNs 也當無效。
inline Stages decompose(uint64_t sampleNs, uint64_t decodeNs, uint64_t arriveNs, uint64_t gpuNs, uint64_t latchNs,
                        uint64_t pdtNs)
{
    Stages s;
    if (sampleNs == 0 || decodeNs == 0 || arriveNs == 0 || gpuNs == 0 || latchNs == 0 || pdtNs == 0 || pdtNs <= sampleNs) {
        return s;
    }
    s.s2dUs = clampDiffUs(decodeNs, sampleNs);
    s.d2rUs = clampDiffUs(arriveNs, decodeNs);
    s.r2gUs = clampDiffUs(gpuNs, arriveNs);
    s.g2lUs = clampDiffUs(latchNs, gpuNs);
    s.l2pUs = clampDiffUs(pdtNs, latchNs);
    s.valid = true;
    return s;
}

enum class Stage { None, S2d, D2r, R2g, G2l, L2p };

inline const char* stageName(Stage s)
{
    switch (s) {
    case Stage::S2d: return "s2d";
    case Stage::D2r: return "d2r";
    case Stage::R2g: return "r2g";
    case Stage::G2l: return "g2l";
    case Stage::L2p: return "l2p";
    case Stage::None: return "none";
    }
    return "?";
}

// 兩個視窗的五段中位數（µs）。哪一段的高−低最接近一個顯示週期 periodUs（±tolUs 內）就回那一段；
// 沒有這種段落（雜訊、差小於半格、或好幾段同時接近）回 Stage::None。只看各段中位數，不代表統計顯著性。
inline Stage locateExtraFrame(const Stages& low, const Stages& high, uint32_t periodUs, uint32_t tolUs = 1000)
{
    if (!low.valid || !high.valid || periodUs == 0) {
        return Stage::None;
    }
    const uint32_t lows[5] = {low.s2dUs, low.d2rUs, low.r2gUs, low.g2lUs, low.l2pUs};
    const uint32_t highs[5] = {high.s2dUs, high.d2rUs, high.r2gUs, high.g2lUs, high.l2pUs};
    const Stage ids[5] = {Stage::S2d, Stage::D2r, Stage::R2g, Stage::G2l, Stage::L2p};
    Stage best = Stage::None;
    uint32_t bestErr = tolUs + 1;
    int matches = 0;
    for (int i = 0; i < 5; i++) {
        if (highs[i] < lows[i]) {
            continue;
        }
        const uint32_t d = highs[i] - lows[i];
        const uint32_t err = d > periodUs ? d - periodUs : periodUs - d;
        if (err <= tolUs) {
            matches++;
            if (err < bestErr) {
                bestErr = err;
                best = ids[i];
            }
        }
    }
    return matches == 1 ? best : Stage::None;
}

}  // namespace xrmtpsplit
