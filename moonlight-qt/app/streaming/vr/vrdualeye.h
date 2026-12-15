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
    uint32_t leftLen = 0;     // 左眼：frame[0, leftLen)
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
    r.rightOff = r.leftLen;
    r.rightLen = payload - r.leftLen;
    *out = r;
    return true;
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

// 兩隻眼各自解出來的影像能不能拼成分塊的 packed：兩張一樣大、剛好是一欄（tileW x 2·tileH）
inline bool eyesFormTiles(int leftW, int leftH, int rightW, int rightH, int tileW, int tileH)
{
    return tileW > 0 && tileH > 0 && leftW == tileW && leftH == 2 * tileH && rightW == leftW && rightH == leftH;
}

// 分塊的影像怎麼畫：Direct＝直接讀 YUV 那一趟（只讀得到一張影像，一卡一眼時用不了）、Halves＝兩眼各畫一半（一般轉換）、
// Plain＝整張 1:1（直接那一趟失敗之後）
enum class TileDraw {
    Direct,
    Halves,
    Plain,
};

inline TileDraw tileDraw(bool dualFrame, bool directFailed)
{
    if (dualFrame) {
        return TileDraw::Halves;
    }
    return directFailed ? TileDraw::Plain : TileDraw::Direct;
}

}  // namespace VrDualEye
