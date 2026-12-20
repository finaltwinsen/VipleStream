/**
 * @file streaming/vr/vrdualeye.h
 * @brief §VR-DUAL-EYE：一幀裡接著兩隻眼各自的 HEVC 位元流（格式見 VipleVr.h），這裡把它切回兩段。
 *
 * 只有純邏輯（不依賴 Qt、FFmpeg、OpenXR），可以離線測試。
 *
 * 收到的幀和 host 送出的不完全一樣，切的時候要處理兩件事：
 *   (1) HEVC 的最後一個封包不會截到實際長度，尾巴後面還有補齊用的 0。尾巴的最後一個位元組最高位固定是 1，往前跳過 0 就好。
 *   (2) common-c 的 depacketizer 會拿掉幀開頭的 AUD、SEI（還有 P 幀開頭的 PPS）。host 若真的送了，尾巴裡的左眼長度會比
 *       收到的多那幾個位元組，指到的地方不是起始碼；這時改用位元流本身找右眼那張影像從哪裡開始。
 *       指到的地方剛好也是起始碼的情況（兩隻眼開頭的 AUD 一樣長，就會指到右眼的第二個 NAL）另外往回看一小段，
 *       把緊接在前面的 AUD／參數集／SEI 算回右眼——不然右眼的 VPS 可能被切到左眼那一段去。
 */
#pragma once

#include <VipleVr.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace VrDualEye {

// 這一場協商到 dual=1（主執行緒在 /launch 回應之後設，建解碼器時讀）
inline std::atomic<bool>& activeFlag()
{
    static std::atomic<bool> s_Active {false};
    return s_Active;
}
inline void setActive(bool on) { activeFlag().store(on); }
inline bool active() { return activeFlag().load(); }

// p[0..len) 以起始碼開頭就回傳起始碼的長度（3 或 4），否則 0
inline uint32_t startCodeLen(const uint8_t* p, uint32_t len)
{
    if (len >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) {
        return 3;
    }
    return len >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1 ? 4 : 0;
}

// HEVC NAL 的類型；p 指向起始碼之後
inline int nalType(const uint8_t* p) { return (p[0] >> 1) & 0x3f; }

// 這個 NAL 會不會是一張影像的開頭：參數集、AUD、prefix SEI，或 first_slice_segment_in_pic_flag＝1 的 slice
inline bool startsPicture(const uint8_t* nal, uint32_t len)
{
    if (len < 3) {
        return false;
    }
    const int t = nalType(nal);
    return (t >= 32 && t <= 35) || t == 39 || (t < 32 && (nal[2] & 0x80) != 0);
}

struct Parts {
    uint32_t leftOff = 0;     // 左眼：frame[leftOff, leftOff + leftLen)（HEVC＝0、AV1＝VIPLE_VR_DUAL_AV1_HEADER_SIZE）
    uint32_t leftLen = 0;
    uint32_t rightOff = 0;    // 右眼：frame[rightOff, rightOff + rightLen)
    uint32_t rightLen = 0;
    bool realigned = false;   // 尾巴的長度對不上，從位元流找到的
};

// 從頭掃：看過左眼的 slice 之後，下一個「影像開頭」就是右眼的第一個 NAL。找不到回 0
inline uint32_t findSecondPicture(const uint8_t* frame, uint32_t len)
{
    bool seenSlice = false;
    for (uint32_t i = 0; i + 6 <= len; i++) {
        if (frame[i] != 0 || frame[i + 1] != 0 || frame[i + 2] != 1) {
            continue;
        }
        const uint8_t* nal = frame + i + 3;
        if (seenSlice && startsPicture(nal, len - i - 3)) {
            return i > 0 && frame[i - 1] == 0 ? i - 1 : i;  // 4 個位元組的起始碼
        }
        seenSlice = seenSlice || nalType(nal) < 32;
        i += 2;
    }
    return 0;
}

// 尾巴指的位置 off 是某一張影像開頭的 NAL。往回看 kRewindWindow 個位元組：最後一個 slice 之後、off 之前若還有
// AUD／參數集／prefix SEI，右眼其實從那裡開始（見檔頭 (2)）。沒有就回 off。slice 資料裡不會出現起始碼，所以掃到的都是真的 NAL
// §REVIEW-1215 R071：不修——右眼開頭的 AUD／參數集／prefix SEI 合計超過 4096 位元組時回溯會找不到（左眼尾端帶到右眼的
// 參數集）。要觸發得有超過 4 KB 的前綴 NAL（很大的 prefix SEI 之類），自家 server 的編碼器沒有送這種東西的路徑；
// 這個掃描每一張雙眼影像都跑，改成不定長回溯是改切兩眼的規則，要用真的雙卡位元流（兩張顯卡的 host）重驗
constexpr uint32_t kRewindWindow = 4096;
inline uint32_t rewindToPictureStart(const uint8_t* frame, uint32_t off)
{
    uint32_t cand = 0;
    for (uint32_t i = off > kRewindWindow ? off - kRewindWindow : 0; i + 5 <= off; i++) {
        if (frame[i] != 0 || frame[i + 1] != 0 || frame[i + 2] != 1) {
            continue;
        }
        const int t = nalType(frame + i + 3);
        if ((t >= 32 && t <= 35) || t == 39) {
            if (cand == 0) {
                cand = i > 0 && frame[i - 1] == 0 ? i - 1 : i;
            }
        }
        else {
            cand = 0;  // slice、suffix SEI 等等：還在左眼那一張裡
        }
        i += 2;
    }
    return cand != 0 ? cand : off;
}

// 切成左右兩段（都不含尾巴）。沒有尾巴、長度不合理、或切出來的不是兩張影像就回 false
inline bool split(const uint8_t* frame, uint32_t len, Parts* out)
{
    while (len > 0 && frame[len - 1] == 0) {
        len--;
    }
    if (len <= VIPLE_VR_DUAL_TRAILER_SIZE) {
        return false;
    }
    const uint32_t payload = len - VIPLE_VR_DUAL_TRAILER_SIZE;
    Parts r;
    r.leftLen = viple_vr_dual_left_len(frame, len);
    const uint32_t sc = r.leftLen > 0 ? startCodeLen(frame + r.leftLen, payload - r.leftLen) : 0;
    if (sc == 0 || !startsPicture(frame + r.leftLen + sc, payload - r.leftLen - sc)) {
        // 標記在、長度對不上：幀的開頭被 depacketizer 拿掉了幾個 NAL。標記不在就不是雙眼的幀（長度也不可信）
        for (int i = 0; i < VIPLE_VR_DUAL_MAGIC_SIZE; i++) {
            if (frame[payload + i] != static_cast<uint8_t>(VIPLE_VR_DUAL_MAGIC[i])) {
                return false;
            }
        }
        r.leftLen = findSecondPicture(frame, payload);
        r.realigned = true;
    }
    else {
        const uint32_t start = rewindToPictureStart(frame, r.leftLen);
        r.realigned = start != r.leftLen;
        r.leftLen = start;
    }
    if (r.leftLen == 0 || startCodeLen(frame, r.leftLen) == 0) {
        return false;
    }
    r.leftOff = 0;
    r.rightOff = r.leftLen;
    r.rightLen = payload - r.leftLen;
    *out = r;
    return true;
}

// §VR-DUAL-AV1：解析 AV1 雙眼小標頭（12 B 前綴＋左眼＋右眼）；截斷、magic 錯、版本錯、0 長度或超上限都回 false
inline bool splitAv1(const uint8_t* frame, uint32_t len, Parts* out)
{
    if (frame == nullptr || out == nullptr) {
        return false;
    }
    uint32_t leftLen = 0;
    uint32_t rightLen = 0;
    if (!viple_vr_dual_av1_parse_header(frame, len, &leftLen, &rightLen)) {
        return false;
    }
    Parts r;
    r.leftOff = VIPLE_VR_DUAL_AV1_HEADER_SIZE;
    r.leftLen = leftLen;
    r.rightOff = VIPLE_VR_DUAL_AV1_HEADER_SIZE + leftLen;
    r.rightLen = rightLen;
    r.realigned = false;
    *out = r;
    return true;
}

// §VR-DUAL-AV1：依編碼格式分派到 AV1 前綴標頭切包或既有 HEVC 尾端切包
inline bool split(const uint8_t* frame, uint32_t len, bool isAv1, Parts* out)
{
    return isAv1 ? splitAv1(frame, len, out) : split(frame, len, out);
}

// §VR-DUAL-AV1：宣告 VIPLE_VR_CLIENT_CAP_DUAL_AV1 的條件：鎖定 AV1 且能同時開兩個 AV1 硬體解碼器
inline bool offerDualAv1(bool av1Locked, bool dualAv1Hardware)
{
    return av1Locked && dualAv1Hardware;
}

// §VR-DUAL-AV1：只在主機宣告 VIPLE_VR_SERVER_CAP_DUAL_AV1、雙顯卡未關閉且非強制軟體解碼時才在開場前探測雙 AV1 硬解，
// 避免單卡主機或舊主機白開兩個硬體解碼器引發記憶體洩漏或 ENOMEM
inline bool shouldProbeDualAv1(uint32_t hostVrCaps, int dualGpuMode, bool forceSoftware)
{
    return (hostVrCaps & VIPLE_VR_SERVER_CAP_DUAL_AV1) != 0 && dualGpuMode != 2 && !forceSoftware;
}

// 一段位元流開頭的 VPS／SPS／PPS 佔幾個位元組（第一個 slice 之前的全部；v4l2m2m 用來看參數集有沒有變）
inline uint32_t paramSetsLen(const uint8_t* p, uint32_t len)
{
    for (uint32_t i = 0; i + 4 <= len; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            if (nalType(p + i + 3) < 32) {
                return i > 0 && p[i - 1] == 0 ? i - 1 : i;
            }
            i += 2;
        }
    }
    return 0;
}

// ── §VR-DUAL-TILES（2026-12-07）：一卡一眼＋注視點分塊 ──────────────────────────────────────────────
// 每隻眼那段是 tileW x (2·tileH)：上半全視野、下半注視點。左眼畫在左半、右眼畫在右半，拼起來就是單卡分塊的 packed 版面
// （上排兩眼全視野、下排兩眼注視點），之後的顯示（注視點圖層、0x82 的位置）和單卡分塊完全一樣。

// 我們宣告 VIPLE_VR_CLIENT_CAP_DUAL_TILES 的條件：有宣告懂分塊（畫得出注視點圖層）就畫得出這個版面
inline bool offerDualTiles(uint32_t caps)
{
    return (caps & VIPLE_VR_CLIENT_CAP_FOVEA_TILES) != 0;
}

// §VR-DUAL-MV：我們宣告 VIPLE_VR_CLIENT_CAP_DUAL_MV 的條件：XR 的 PCVR 場次（補幀畫得出兩眼，位移場與單顯卡同樣是並排一張）。
// 模擬頭盔（--vr-emulate）沒有補幀，不宣告
inline bool offerDualMv(bool xrPcvr)
{
    return xrPcvr;
}

// 兩隻眼各自解出來的影像能不能拼成分塊的 packed：兩張一樣大、剛好是一欄（tileW x 2·tileH）
inline bool eyesFormTiles(int leftW, int leftH, int rightW, int rightH, int tileW, int tileH)
{
    return tileW > 0 && tileH > 0 && leftW == tileW && leftH == 2 * tileH && rightW == leftW && rightH == leftH;
}

// 一隻眼的影像（自己貼圖裡的範圍）放不放得下自己那一欄。放不下就不可以直接讀 YUV：會讀到影像外面
constexpr bool eyeCoversTiles(float cropW, float cropH, int tileW, int tileH)
{
    return cropW >= static_cast<float>(tileW) && cropH >= static_cast<float>(2 * tileH);
}

// 分塊的影像怎麼畫：Direct＝直接讀 YUV、一趟畫完；DirectPerEye＝一樣直接讀 YUV，一幀兩張影像所以每隻眼一趟（§VR-DUAL-TILES-YUV）。
// 直接那一趟失敗之後改用一般轉換（注視點那塊沒有羽化、沒有銳化）：Halves＝兩眼各畫一半、Plain＝整張 1:1
enum class TileDraw {
    Direct,
    DirectPerEye,
    Halves,
    Plain,
};

inline TileDraw tileDraw(bool dualFrame, bool directFailed)
{
    if (dualFrame) {
        return directFailed ? TileDraw::Halves : TileDraw::DirectPerEye;
    }
    return directFailed ? TileDraw::Plain : TileDraw::Direct;
}

// §VR-DUAL-TILES-YUV（2026-12-20）：直接讀 YUV 的那幾趟，每一趟的目標範圍與取樣座標。n＝這一幀有幾張影像：
//   n＝1（單顯卡）：一趟畫完整個 packed（2·tw x 2·th），值和還沒有分眼的時候逐位元相同（單元測試守著）。
//   n＝2（一卡一眼）：每隻眼一趟，只畫自己那一欄；e＝0 左、1 右。
// shader 不分眼：它用 gl_FragCoord（packed 裡的位置）加上 crop 的原點算取樣位置。右眼自己那張貼圖從 0 開始、畫的位置卻從 tw 開始，
// 所以把原點往左移 e·tw，同一支 shader 讀到的就是自己貼圖裡對應的那一點。
struct TileRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};
struct TileEyeGeom {
    int dstX0, dstX1;    // 這一趟畫 packed 的哪幾欄
    float cropX, cropY;  // 給 shader 的原點（已經減掉 e·tw）
};
constexpr TileEyeGeom tileEyeGeom(int e, int n, int tw, float cropX, float cropY)
{
    return {e * tw, n > 1 ? (e + 1) * tw : 2 * tw, cropX - static_cast<float>(e * tw), cropY};
}

struct TileEyePass {
    TileRect real;     // 真幀（swapchain 的上半）
    TileRect synth;    // 補出來的那一張（swapchain 的下半，同樣的排法）
    float crop[4];     // vs_crop：真幀（每像素算座標的那一版）與合成用，只有 xy 有作用
    float topCrop[4];  // 縮圖的 vs_crop：上排（兩眼的全視野）在亮度平面裡的範圍。寬一定是兩隻眼——shader 用整張縮圖的寬去除
    float vaY[4][2];   // 頂點屬性版的四個角（左上、右上、左下、右下）：亮度
    float vaC[4][2];   // 同上：色度
};
// crop＝這張影像在自己貼圖裡的範圍（x, y, 寬, 高）；ysz／csz＝亮度／色度平面的大小；rr＝色度的縮小倍數；csh＝色度取樣位置的位移
inline TileEyePass tileEyePass(int e, int n, int tw, int th, const float crop[4], const float ysz[2], const float csz[2],
                               const float rr[2], const float csh[2])
{
    const TileEyeGeom g = tileEyeGeom(e, n, tw, crop[0], crop[1]);
    TileEyePass p = {};
    p.real = {g.dstX0, 0, g.dstX1, 2 * th};
    p.synth = {g.dstX0, 2 * th, g.dstX1, 4 * th};
    p.crop[0] = g.cropX;
    p.crop[1] = g.cropY;
    p.crop[2] = crop[2];
    p.crop[3] = crop[3];
    p.topCrop[0] = g.cropX;
    p.topCrop[1] = g.cropY;
    p.topCrop[2] = static_cast<float>(2 * tw);
    p.topCrop[3] = static_cast<float>(th);
    // 四個角要和 p.real 一致：角上的位置是從這一趟的左上角起算，所以用沒有減過的原點。
    // 亮度的原點先取整：內插到像素中心正好是每像素算的那一版的 floor(lp)＋0.5（crop 不是整數時也一樣）
    const float rcW = static_cast<float>(g.dstX1 - g.dstX0), rcH = static_cast<float>(2 * th);
    const float yOrg[2] = {std::floor(crop[0] + 0.5f), std::floor(crop[1] + 0.5f)};
    for (int i = 0; i < 4; i++) {
        const float fx = (i & 1) != 0 ? rcW : 0.0f;
        const float fy = (i & 2) != 0 ? rcH : 0.0f;
        p.vaY[i][0] = (yOrg[0] + fx) / ysz[0];
        p.vaY[i][1] = (yOrg[1] + fy) / ysz[1];
        p.vaC[i][0] = ((crop[0] + fx - csh[0]) / rr[0]) / csz[0];
        p.vaC[i][1] = ((crop[1] + fy - csh[1]) / rr[1]) / csz[1];
    }
    return p;
}

// §VR-SYNTH-DUAL-TILES：補幀的縮圖（上排的 1/8）有多寬。兩隻眼各畫一半，所以一定要是偶數；單顯卡照舊
constexpr int tilesSmallW(int n, int tw)
{
    const int w = 2 * tw / 8 > 16 ? 2 * tw / 8 : 16;
    return n > 1 ? w & ~1 : w;
}
// 第 e 隻眼畫縮圖的哪一塊。n＝1 回全 0＝整張（pl_dispatch_params.rect 的約定，和原本沒填一樣）
constexpr TileRect tilesSmallRect(int e, int n, int sw, int sh)
{
    return n > 1 ? TileRect {e * (sw / 2), 0, (e + 1) * (sw / 2), sh} : TileRect {};
}

// ── §VR-DUAL-EYE：雙路影像匯入（Quest AhbImporter）每眼一組資源的純邏輯判斷 ─────────────────────
// 0＝左眼（單路共用）、1＝右眼（延遲建立，單路時不配置）。
constexpr int kAhbEyeCount = 2;
constexpr int ahbEyeSlot(bool right) { return right ? 1 : 0; }

struct AhbSlotPlan {
    int slot = 0;
    bool createSlot = false;         // 這一組尚未建起，需初始化
    bool checkPendingFence = false;  // 上一次轉換逾時，進任何破壞性操作前要先查 fence
    bool logDualFirstUse = false;    // 第一次用到第二組（右眼）才印 info log
};

constexpr AhbSlotPlan ahbSlotPlan(bool right, bool slotInitialized, bool slotFencePending, bool dualSlotLogged)
{
    return {ahbEyeSlot(right), !slotInitialized, slotInitialized && slotFencePending, right && !dualSlotLogged};
}

enum class AhbReleaseAction {
    None,          // 仍是雙路，或第二組從未建過
    DeferGpuBusy,  // 已切回單路，但第二組的 GPU fence 還沒完成，不可釋放
    Destroy,       // 可安全釋放第二組
};

constexpr AhbReleaseAction ahbReleaseRightAction(bool dualFrame, bool rightInitialized, bool rightFencePending,
                                                 bool rightFenceSignaled)
{
    if (dualFrame || !rightInitialized) {
        return AhbReleaseAction::None;
    }
    if (rightFencePending && !rightFenceSignaled) {
        return AhbReleaseAction::DeferGpuBusy;
    }
    return AhbReleaseAction::Destroy;
}

struct AhbDestroyPlan {
    bool abandonSlot[kAhbEyeCount] = {false, false};
    bool destroyRenderPass = true;  // 任一組還在 GPU 上跑時共用 renderPass 也不可銷毀
};

constexpr AhbDestroyPlan ahbDestroyPlan(bool gpuWedged, bool slot0PendingUnfinished, bool slot1PendingUnfinished)
{
    if (gpuWedged) {
        return {{true, true}, false};
    }
    return {{slot0PendingUnfinished, slot1PendingUnfinished}, !slot0PendingUnfinished && !slot1PendingUnfinished};
}

// 雙路影像匯入的整幀結果：任一眼失敗＝這一張兩眼都不畫，避免一眼新一眼舊
struct DualMapOutcome {
    bool draw = false;       // 這一張能不能往下畫
    bool unmapLeft = false;  // 左眼已成功但右眼失敗：需先 unmap 左眼再走失敗路徑
    bool useRight = false;   // 左右都成功：掛上右眼給後續繪製使用
};

constexpr DualMapOutcome dualMapOutcome(bool hasRight, bool leftOk, bool rightOk)
{
    if (!hasRight) {
        return {leftOk, false, false};
    }
    if (!leftOk) {
        return {false, false, false};
    }
    if (!rightOk) {
        return {false, true, false};
    }
    return {true, false, true};
}

}  // namespace VrDualEye
