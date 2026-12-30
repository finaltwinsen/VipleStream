/**
 * @file streaming/vr/vrcodecoffer.h
 * @brief §VR-DUAL-OFFER（2026-12-09）：VR 場次選了 AV1 時另外提「HEVC＋一幀兩張」（/launch 的 vrDualCodecs），以及 host 回的
 *        codec 跟送出去的不同時要改用哪個解碼格式。§VR-AV1-DEFAULT（2026-12-17）：VR 的清單留不留 AV1 的條件也在這裡。
 *        純邏輯（不連 Qt），單元測試在 tests/vr_codec_offer/。
 *
 * 線上格式：vrCodecs 照舊只帶這一場想用的格式（AV1）、不帶 vrDual；另帶 &vrDualCodecs=2（VIPLE_VR_CODEC_HEVC）＝「HEVC 我也解得了，
 * 而且解得了一幀兩張」。舊 host 不認得這個鍵、直接略過，收到的參數跟以前一字不差，一定回 codec=av1。新 host 在一卡一眼成立時
 * 回 codec=hevc;dual=1（Sunshine/src/vr/vr_codec_offer.h）；這時 client 要在 RTSP 之前把格式換成 HEVC，解碼器才會照 HEVC 建。
 * 2.1.28 起的 host 在「AV1 這次不能用」時也會回 codec=hevc（沒有 dual=1），處理相同。
 */
#pragma once

#include <Limelight.h>
#include <VipleVr.h>

#include <cstdint>
#include <string_view>

namespace VrCodecOffer {

// host 收不收 AV1 的 VR 場次。兩個位元意思相同，差在哪些 client 認得（見 VipleVr.h）：2.1.28 起的 host 預設只宣告
// VR_AV1_HOLD；較舊的 host（2.1.1～2.1.27）設定寫了 vr_av1 = enabled 時只有 VR_AV1。任一個有就可以送 AV1
inline bool hostTakesVrAv1(uint32_t hostVrCaps)
{
    return (hostVrCaps & (VIPLE_VR_SERVER_CAP_VR_AV1 | VIPLE_VR_SERVER_CAP_VR_AV1_HOLD)) != 0;
}

// 要 10-bit 的 VR 場次（--vr-10bit）要不要把 AV1 從清單拿掉。host 的 VR 只有 HEVC 才編 10-bit，AV1 一律 8-bit
// （Sunshine 的 rtsp.cpp），而清單裡 AV1 排在 HEVC 前面，不拿掉就會靜靜變成 8-bit。只有 HEVC Main10 真的拿得到
// （清單還有、host 編得出、這個尺寸是硬體解碼）才拿掉；拿不到時留著 AV1，反正都是 8-bit
inline bool dropAv1ForTenBit(bool wantsTenBit, bool hevcMain10InList, bool hostHevcMain10, bool hevcMain10Hardware)
{
    return wantsTenBit && hevcMain10InList && hostHevcMain10 && hevcMain10Hardware;
}

// 使用者在「影像編碼」強制 AV1 時，要不要照樣以 vrDualCodecs 提 HEVC。雙顯卡選「啟用」是強制的、而雙顯卡只能用 HEVC
// （GTX 16 系列沒有 AV1 編碼器），兩個設定衝突時雙顯卡優先；自動與關閉時照使用者選的 AV1，不提。
// dualGpuMode＝StreamingPreferences::vrDualGpuMode（0 自動、1 啟用、2 關閉）
inline bool offerHevcDespiteForcedAv1(int dualGpuMode)
{
    return dualGpuMode == 1;
}

// 這一場鎖定的格式是 AV1、這台 host 有 HEVC（hevcFormat＝驗證後清單裡第一個 HEVC 格式，0＝沒有）、而且 HEVC 在這個尺寸是硬體解碼
// → 回傳要放進 vrDualCodecs 的遮罩（VIPLE_VR_CODEC_HEVC），否則 0。使用者強制 AV1 時清單裡已經沒有 HEVC，自然不提；
// 例外是雙顯卡選了「啟用」（offerHevcDespiteForcedAv1），呼叫端會傳強制之前記下的 HEVC 格式
inline uint32_t dualCodecsBesideAv1(int lockedFormat, int hevcFormat, bool hevcHardware)
{
    if (!(lockedFormat & VIDEO_FORMAT_MASK_AV1) || !(hevcFormat & VIDEO_FORMAT_MASK_H265) || !hevcHardware) {
        return 0;
    }
    return VIPLE_VR_CODEC_HEVC;
}

enum class ReplyAction {
    Keep,      // host 回的是 vrCodecs 裡的格式（或沒回 codec）：照鎖定的格式
    Switch,    // host 回了 vrDualCodecs 提的 HEVC（一卡一眼，或 AV1 這次不能用）：改用 dualHevcFormat
    Mismatch,  // host 回了我們沒提的格式：照原本的格式建解碼器，log 記警告（畫面多半會壞）
};

// <VipleStreamVRSession> 的 codec 字串（Sunshine 的 codec_name()）換成 VIPLE_VR_CODEC_* 的一位；不認得回 0
inline uint32_t codecBit(std::string_view replyCodec)
{
    if (replyCodec == "h264") {
        return VIPLE_VR_CODEC_H264;
    }
    if (replyCodec == "hevc") {
        return VIPLE_VR_CODEC_HEVC;
    }
    if (replyCodec == "av1") {
        return VIPLE_VR_CODEC_AV1;
    }
    if (replyCodec == "pyrowave") {
        return VIPLE_VR_CODEC_PYROWAVE;
    }
    return 0;
}

// host 回的 codec 對上我們送出去的 vrCodecs（sentCodecs）與 vrDualCodecs（sentDualCodecs）。比的是送出去的遮罩、不是鎖定的格式：
// 鎖定 PyroWave 時 vrCodecs 帶的是 H.264（session.cpp 的既有對應），那種場次照舊不動。
// dualHevcFormat＝送 vrDualCodecs 時記下的 HEVC 格式（0＝沒送）
inline ReplyAction actionForReply(uint32_t sentCodecs, uint32_t sentDualCodecs, std::string_view replyCodec, int dualHevcFormat)
{
    if (replyCodec.empty()) {
        return ReplyAction::Keep;
    }
    const uint32_t bit = codecBit(replyCodec);
    if (bit != 0 && (bit & sentCodecs)) {
        return ReplyAction::Keep;
    }
    if (bit == VIPLE_VR_CODEC_HEVC && (sentDualCodecs & VIPLE_VR_CODEC_HEVC) && (dualHevcFormat & VIDEO_FORMAT_MASK_H265)) {
        return ReplyAction::Switch;
    }
    return ReplyAction::Mismatch;
}

}  // namespace VrCodecOffer
