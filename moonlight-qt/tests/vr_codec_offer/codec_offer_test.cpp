// VipleStream §VR-DUAL-OFFER（2026-12-09）：VR 場次選了 AV1 時另外提 HEVC 的一幀兩張（vrDualCodecs），以及 host 回的 codec 要不要
// 換格式（streaming/vr/vrcodecoffer.h）。不連 Qt；主機那一半的測試在 Sunshine/tests/unit/test_vr_codec_offer.cpp
#include "streaming/vr/vrcodecoffer.h"

#include <cstdio>

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            std::printf("FAIL line %d: %s\n", __LINE__, msg);         \
            g_Fail++;                                                 \
        }                                                             \
    } while (0)

using VrCodecOffer::ReplyAction;

int main()
{
    // ── 什麼時候提 vrDualCodecs ──
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN8, VIDEO_FORMAT_H265, true) == VIPLE_VR_CODEC_HEVC,
          "AV1 locked, HEVC left and hardware -> offer HEVC");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN8, VIDEO_FORMAT_H265, false) == 0,
          "HEVC only in software -> no offer");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN8, 0, true) == 0,
          "no HEVC left (host without HEVC, or AV1 forced) -> no offer");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_H265, VIDEO_FORMAT_H265, true) == 0,
          "HEVC locked: the old vrDual=1 path, no vrDualCodecs");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_H264, VIDEO_FORMAT_H265, true) == 0, "H.264 locked -> no offer");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN8, VIDEO_FORMAT_H264, true) == 0,
          "the 'HEVC' format must really be HEVC");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN10, VIDEO_FORMAT_H265_MAIN10, true) == VIPLE_VR_CODEC_HEVC,
          "10-bit AV1 with 10-bit HEVC left -> offer");

    // ── host 的回應 ──
    const uint32_t av1 = VIPLE_VR_CODEC_AV1;
    const uint32_t hevc = VIPLE_VR_CODEC_HEVC;
    const uint32_t h264 = VIPLE_VR_CODEC_H264;
    // 舊 host（不認得 vrDualCodecs）一定回 vrCodecs 裡的格式
    CHECK(VrCodecOffer::actionForReply(av1, hevc, "av1", VIDEO_FORMAT_H265) == ReplyAction::Keep, "old host: av1 -> keep");
    // 新 host 一卡一眼
    CHECK(VrCodecOffer::actionForReply(av1, hevc, "hevc", VIDEO_FORMAT_H265) == ReplyAction::Switch, "new host: hevc -> switch");
    CHECK(VrCodecOffer::actionForReply(av1, hevc, "hevc", 0) == ReplyAction::Mismatch, "no HEVC format recorded -> cannot switch");
    CHECK(VrCodecOffer::actionForReply(av1, 0, "hevc", VIDEO_FORMAT_H265) == ReplyAction::Mismatch, "hevc without our offer -> mismatch");
    // 沒有新欄位的場次：跟以前一樣
    CHECK(VrCodecOffer::actionForReply(hevc, 0, "hevc", 0) == ReplyAction::Keep, "HEVC session -> keep");
    CHECK(VrCodecOffer::actionForReply(h264, 0, "h264", 0) == ReplyAction::Keep, "H.264 session -> keep");
    CHECK(VrCodecOffer::actionForReply(av1, 0, "", 0) == ReplyAction::Keep, "no codec in the reply -> keep");
    CHECK(VrCodecOffer::actionForReply(av1, hevc, "h264", VIDEO_FORMAT_H265) == ReplyAction::Mismatch, "h264 not offered -> mismatch");
    CHECK(VrCodecOffer::actionForReply(av1, hevc, "vp9", VIDEO_FORMAT_H265) == ReplyAction::Mismatch, "unknown codec -> mismatch");
    CHECK(VrCodecOffer::codecBit("pyrowave") == VIPLE_VR_CODEC_PYROWAVE && VrCodecOffer::codecBit("x") == 0, "codecBit");

    if (g_Fail == 0) {
        std::printf("vr_codec_offer: all checks passed\n");
    }
    return g_Fail == 0 ? 0 : 1;
}
