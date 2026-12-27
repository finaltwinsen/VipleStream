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

using VrCodecOffer::AutoCodec;
using VrCodecOffer::ReplyAction;

static void checkAutoVrCodec(const char* label,
                             bool autoSetting, bool v4l2, bool lan, int capKbps,
                             bool hevcAvailable, bool hevcHardware, AutoCodec expected)
{
    const VrCodecOffer::AutoCodecDecision d =
        VrCodecOffer::chooseAutoVrCodec(autoSetting, v4l2, lan, capKbps, hevcAvailable, hevcHardware);
    if (d.codec != expected || d.reason == nullptr || d.reason[0] == '\0') {
        std::printf("FAIL auto codec %s: got %s (%s), expected %s\n", label,
                    VrCodecOffer::autoCodecName(d.codec), d.reason ? d.reason : "null",
                    VrCodecOffer::autoCodecName(expected));
        g_Fail++;
    }
}

int main()
{
    // ── §VR-AUTO-CODEC：自動模式依線路與碼率上限選 HEVC／AV1 ──
    CHECK(VrCodecOffer::kAutoVrHevcMinBitrateKbps == 40000, "auto codec threshold is 40000 kbps");
    checkAutoVrCodec("all good, LAN 40000", true, true, true, 40000, true, true, AutoCodec::PreferHevc);
    checkAutoVrCodec("LAN 40001", true, true, true, 40001, true, true, AutoCodec::PreferHevc);
    checkAutoVrCodec("LAN 39999", true, true, true, 39999, true, true, AutoCodec::Av1);
    checkAutoVrCodec("LAN unknown cap", true, true, true, 0, true, true, AutoCodec::PreferHevc);
    checkAutoVrCodec("non-LAN 40000", true, true, false, 40000, true, true, AutoCodec::Av1);
    checkAutoVrCodec("non-LAN unknown cap", true, true, false, 0, true, true, AutoCodec::Av1);
    checkAutoVrCodec("forced codec setting", false, true, true, 150000, true, true, AutoCodec::Av1);
    checkAutoVrCodec("not V4L2", true, false, true, 150000, true, true, AutoCodec::Av1);
    checkAutoVrCodec("not V4L2 even low bitrate", true, false, false, 20000, true, true, AutoCodec::Av1);
    checkAutoVrCodec("HEVC missing from list/host", true, true, true, 150000, false, true, AutoCodec::Av1);
    checkAutoVrCodec("HEVC only in software", true, true, true, 150000, true, false, AutoCodec::Av1);
    checkAutoVrCodec("negative cap treated as unknown", true, true, true, -1, true, true, AutoCodec::PreferHevc);
    CHECK(VrCodecOffer::isLanPathForAutoVrCodec(true, false, false, false), "LAN: private, no VPN, no Tailscale");
    CHECK(!VrCodecOffer::isLanPathForAutoVrCodec(true, true, false, false), "not LAN: Tailscale address");
    CHECK(!VrCodecOffer::isLanPathForAutoVrCodec(true, false, true, false), "not LAN: VPN path");
    CHECK(!VrCodecOffer::isLanPathForAutoVrCodec(false, false, false, false), "not LAN: public address");
    CHECK(VrCodecOffer::isLanPathForAutoVrCodec(true, false, false, true), "LAN: dedicated hotspot");
    CHECK(VrCodecOffer::isLanPathForAutoVrCodec(false, false, false, true), "LAN: dedicated hotspot even if address check missed");
    CHECK(!VrCodecOffer::isLanPathForAutoVrCodec(true, true, false, true), "Tailscale still not LAN");

    // ── §VR-AV1-DEFAULT：host 收不收 AV1 ──
    CHECK(VIPLE_VR_SERVER_CAP_VR_AV1 == 0x2000 && VIPLE_VR_SERVER_CAP_VR_AV1_HOLD == 0x4000, "capability bits");
    CHECK(VrCodecOffer::hostTakesVrAv1(0x4000), "2.1.28 host, default: only the new bit");
    CHECK(VrCodecOffer::hostTakesVrAv1(0x2000), "2.1.1-2.1.27 host with vr_av1 = enabled: only the old bit");
    CHECK(VrCodecOffer::hostTakesVrAv1(0x6000), "2.1.28 host with vr_av1 = enabled: both bits");
    CHECK(!VrCodecOffer::hostTakesVrAv1(0), "no VR caps");
    CHECK(!VrCodecOffer::hostTakesVrAv1(0x1FFF) && !VrCodecOffer::hostTakesVrAv1(0x8000), "other bits do not count");

    // ── 要 10-bit 時 AV1（8-bit）讓給 HEVC Main10 ──
    CHECK(VrCodecOffer::dropAv1ForTenBit(true, true, true, true), "10-bit wanted and HEVC Main10 available -> drop AV1");
    CHECK(!VrCodecOffer::dropAv1ForTenBit(false, true, true, true), "8-bit session keeps AV1");
    CHECK(!VrCodecOffer::dropAv1ForTenBit(true, false, true, true), "HEVC Main10 not in the list -> keep AV1");
    CHECK(!VrCodecOffer::dropAv1ForTenBit(true, true, false, true), "host cannot encode HEVC Main10 -> keep AV1");
    CHECK(!VrCodecOffer::dropAv1ForTenBit(true, true, true, false), "HEVC Main10 only in software -> keep AV1");

    // ── 強制 AV1＋雙顯卡「啟用」 ──
    CHECK(VrCodecOffer::offerHevcDespiteForcedAv1(1), "dual GPU enabled wins over a forced AV1");
    CHECK(!VrCodecOffer::offerHevcDespiteForcedAv1(0), "dual GPU automatic: forced AV1 stays alone");
    CHECK(!VrCodecOffer::offerHevcDespiteForcedAv1(2), "dual GPU off: forced AV1 stays alone");

    // ── 什麼時候提 vrDualCodecs ──
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN8, VIDEO_FORMAT_H265, true) == VIPLE_VR_CODEC_HEVC,
          "AV1 locked, HEVC left and hardware -> offer HEVC");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN8, VIDEO_FORMAT_H265, false) == 0,
          "HEVC only in software -> no offer");
    CHECK(VrCodecOffer::dualCodecsBesideAv1(VIDEO_FORMAT_AV1_MAIN8, 0, true) == 0,
          "no HEVC left (host without HEVC, or AV1 forced and dual GPU not set to enabled) -> no offer");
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
    // 新 host 一卡一眼，或 AV1 這次不能用（2.1.28 起；沒有 dual=1，處理相同）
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
