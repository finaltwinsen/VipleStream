/**
 * @file streaming/vr/vrcodecoffer.h
 * @brief §VR-DUAL-OFFER（2026-12-09）：VR 場次選了 AV1 時另外提「HEVC＋一幀兩張」（/launch 的 vrDualCodecs），以及 host 回的
 *        codec 跟送出去的不同時要改用哪個解碼格式。純邏輯（不連 Qt），單元測試在 tests/vr_codec_offer/。
 *
 * 線上格式：vrCodecs 照舊只帶這一場想用的格式（AV1）、不帶 vrDual；另帶 &vrDualCodecs=2（VIPLE_VR_CODEC_HEVC）＝「HEVC 我也解得了，
 * 而且解得了一幀兩張」。舊 host 不認得這個鍵、直接略過，收到的參數跟以前一字不差，一定回 codec=av1。新 host 在一卡一眼成立時
 * 回 codec=hevc;dual=1（Sunshine/src/vr/vr_codec_offer.h）；這時 client 要在 RTSP 之前把格式換成 HEVC，解碼器才會照 HEVC 建。
 */
#pragma once

#include <Limelight.h>
#include <VipleVr.h>

#include <cstdint>
#include <string_view>

namespace VrCodecOffer {

// 這一場鎖定的格式是 AV1、這台 host 有 HEVC（hevcFormat＝驗證後清單裡第一個 HEVC 格式，0＝沒有）、而且 HEVC 在這個尺寸是硬體解碼
// → 回傳要放進 vrDualCodecs 的遮罩（VIPLE_VR_CODEC_HEVC），否則 0。使用者強制 AV1 時清單裡已經沒有 HEVC，自然不提
inline uint32_t dualCodecsBesideAv1(int lockedFormat, int hevcFormat, bool hevcHardware)
{
    if (!(lockedFormat & VIDEO_FORMAT_MASK_AV1) || !(hevcFormat & VIDEO_FORMAT_MASK_H265) || !hevcHardware) {
        return 0;
    }
    return VIPLE_VR_CODEC_HEVC;
}

enum class ReplyAction {
    Keep,      // host 回的是 vrCodecs 裡的格式（或沒回 codec）：照鎖定的格式
    Switch,    // host 回了 vrDualCodecs 提的 HEVC：改用 dualHevcFormat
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
