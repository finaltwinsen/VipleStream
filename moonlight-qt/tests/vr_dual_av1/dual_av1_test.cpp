// §VR-DUAL-AV1：AV1 雙眼小標頭、VrDualEye::split/splitAv1 惡意輸入防護、HEVC 相容性與三份 VipleVr.h 一致性測試
#include "streaming/vr/vrdualeye.h"

#include <climits>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            std::printf("FAIL line %d: %s\n", __LINE__, msg);         \
            g_Fail++;                                                 \
        }                                                             \
    } while (0)

static std::vector<uint8_t> buildAv1Frame(const std::vector<uint8_t>& left, const std::vector<uint8_t>& right)
{
    std::vector<uint8_t> f(VIPLE_VR_DUAL_AV1_HEADER_SIZE + left.size() + right.size());
    viple_vr_dual_av1_put_header(f.data(), static_cast<uint32_t>(left.size()));
    if (!left.empty()) {
        std::memcpy(f.data() + VIPLE_VR_DUAL_AV1_HEADER_SIZE, left.data(), left.size());
    }
    if (!right.empty()) {
        std::memcpy(f.data() + VIPLE_VR_DUAL_AV1_HEADER_SIZE + left.size(), right.data(), right.size());
    }
    return f;
}

static std::vector<uint8_t> readAll(const std::string& path, bool* ok)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        *ok = false;
        return {};
    }
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    *ok = !in.bad() && !buf.empty();
    return buf;
}

static void testCapBit()
{
    CHECK(VIPLE_VR_CLIENT_CAP_DUAL_AV1 == 0x800u, "VIPLE_VR_CLIENT_CAP_DUAL_AV1 must be 0x800");
    const uint32_t others =
        VIPLE_VR_CLIENT_CAP_RECOVERY_INTRA |
        VIPLE_VR_CLIENT_CAP_TRACK_THREAD |
        VIPLE_VR_CLIENT_CAP_GAZE |
        VIPLE_VR_CLIENT_CAP_SKELETON |
        VIPLE_VR_CLIENT_CAP_MULTILINK |
        VIPLE_VR_CLIENT_CAP_GAZE_FOVEA |
        VIPLE_VR_CLIENT_CAP_FOVEA_INSET |
        VIPLE_VR_CLIENT_CAP_FOVEA_TILES |
        VIPLE_VR_CLIENT_CAP_DUAL_TILES |
        VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX |
        VIPLE_VR_CLIENT_CAP_DUAL_MV;
    CHECK((VIPLE_VR_CLIENT_CAP_DUAL_AV1 & others) == 0u, "VIPLE_VR_CLIENT_CAP_DUAL_AV1 must not collide");

    CHECK(VIPLE_VR_SERVER_CAP_DUAL_AV1 == 0x8000u, "VIPLE_VR_SERVER_CAP_DUAL_AV1 must be 0x8000");
    CHECK(VIPLE_VR_SERVER_CAP_DUAL_AV1 <= static_cast<uint32_t>(INT_MAX),
          "VIPLE_VR_SERVER_CAP_DUAL_AV1 must fit signed 32-bit int");
    const uint32_t serverOthers =
        VIPLE_VR_SERVER_CAP_PROTO_V1 |
        VIPLE_VR_SERVER_CAP_PCVR |
        VIPLE_VR_SERVER_CAP_HAPTICS |
        VIPLE_VR_SERVER_CAP_GAZE_UPLINK |
        VIPLE_VR_SERVER_CAP_QP_FOVEATION |
        VIPLE_VR_SERVER_CAP_RECOVERY_INTRA |
        VIPLE_VR_SERVER_CAP_MULTILINK |
        VIPLE_VR_SERVER_CAP_GAZE_FOVEA |
        VIPLE_VR_SERVER_CAP_MIC |
        VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT |
        VIPLE_VR_SERVER_CAP_FLAT_ML |
        VIPLE_VR_SERVER_CAP_HOTSPOT_STATUS |
        VIPLE_VR_SERVER_CAP_FLAT_FRUC_SRV |
        VIPLE_VR_SERVER_CAP_VR_AV1 |
        VIPLE_VR_SERVER_CAP_VR_AV1_HOLD;
    CHECK((VIPLE_VR_SERVER_CAP_DUAL_AV1 & serverOthers) == 0u, "VIPLE_VR_SERVER_CAP_DUAL_AV1 must not collide");

    CHECK(!VrDualEye::shouldProbeDualAv1(0u, 0, false), "no server cap skips probe");
    CHECK(!VrDualEye::shouldProbeDualAv1(VIPLE_VR_SERVER_CAP_VR_AV1_HOLD, 0, false), "only VR_AV1_HOLD skips probe");
    CHECK(!VrDualEye::shouldProbeDualAv1(VIPLE_VR_SERVER_CAP_DUAL_AV1, 2, false), "dualGpuMode=2 skips probe");
    CHECK(!VrDualEye::shouldProbeDualAv1(VIPLE_VR_SERVER_CAP_DUAL_AV1, 0, true), "forceSoftware skips probe");
    CHECK(!VrDualEye::shouldProbeDualAv1(VIPLE_VR_SERVER_CAP_DUAL_AV1, 1, true), "forceSoftware with on skips probe");
    CHECK(VrDualEye::shouldProbeDualAv1(VIPLE_VR_SERVER_CAP_DUAL_AV1, 0, false), "auto mode with cap probes");
    CHECK(VrDualEye::shouldProbeDualAv1(VIPLE_VR_SERVER_CAP_DUAL_AV1, 1, false), "on mode with cap probes");
    CHECK(VrDualEye::shouldProbeDualAv1(VIPLE_VR_SERVER_CAP_VR_AV1_HOLD | VIPLE_VR_SERVER_CAP_DUAL_AV1, 0, false),
          "combined caps probe");

    CHECK(VrDualEye::offerDualAv1(true, true), "offerDualAv1 true when both locked and dual HW");
    CHECK(!VrDualEye::offerDualAv1(false, true), "offerDualAv1 false when AV1 not locked");
    CHECK(!VrDualEye::offerDualAv1(true, false), "offerDualAv1 false when dual HW unavailable");
}

static void testAv1RoundtripAndMalicious()
{
    const std::vector<uint8_t> left = {0x12, 0x00, 0x0A, 0x10, 0x20, 0x30};
    const std::vector<uint8_t> right = {0x12, 0x00, 0x32, 0x44};
    const std::vector<uint8_t> frame = buildAv1Frame(left, right);

    VrDualEye::Parts parts;
    CHECK(VrDualEye::splitAv1(frame.data(), static_cast<uint32_t>(frame.size()), &parts), "splitAv1 valid frame");
    CHECK(parts.leftOff == VIPLE_VR_DUAL_AV1_HEADER_SIZE, "leftOff is header size");
    CHECK(parts.leftLen == left.size(), "leftLen matches");
    CHECK(parts.rightOff == VIPLE_VR_DUAL_AV1_HEADER_SIZE + left.size(), "rightOff matches");
    CHECK(parts.rightLen == right.size(), "rightLen matches");
    CHECK(!parts.realigned, "AV1 frame is never realigned");
    CHECK(std::memcmp(frame.data() + parts.leftOff, left.data(), left.size()) == 0, "left bytes match");
    CHECK(std::memcmp(frame.data() + parts.rightOff, right.data(), right.size()) == 0, "right bytes match");

    VrDualEye::Parts viaDispatch;
    CHECK(VrDualEye::split(frame.data(), static_cast<uint32_t>(frame.size()), true, &viaDispatch), "dispatch isAv1=true");
    CHECK(viaDispatch.leftOff == parts.leftOff && viaDispatch.leftLen == parts.leftLen &&
          viaDispatch.rightOff == parts.rightOff && viaDispatch.rightLen == parts.rightLen, "dispatch matches splitAv1");

    // 惡意／異常輸入
    CHECK(!VrDualEye::splitAv1(nullptr, 20, &parts), "null frame rejected");
    CHECK(!VrDualEye::splitAv1(frame.data(), static_cast<uint32_t>(frame.size()), nullptr), "null out rejected");
    for (uint32_t len = 0; len <= VIPLE_VR_DUAL_AV1_HEADER_SIZE; len++) {
        CHECK(!VrDualEye::splitAv1(frame.data(), len, &parts), "truncated header rejected");
    }
    {
        auto bad = frame;
        bad[0] ^= 0x01;
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "bad magic rejected");
    }
    {
        auto bad = frame;
        bad[4] = 0;
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "version 0 rejected");
        bad[4] = 2;
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "version 2 rejected");
    }
    for (int r = 5; r <= 7; r++) {
        auto bad = frame;
        bad[r] = 1;
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "non-zero reserved rejected");
    }
    {
        auto bad = frame;
        viple_vr_dual_av1_put_header(bad.data(), 0);
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "leftLen=0 rejected");
    }
    {
        auto bad = frame;
        viple_vr_dual_av1_put_header(bad.data(), static_cast<uint32_t>(left.size() + right.size()));
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "rightLen=0 rejected");
    }
    {
        auto bad = frame;
        viple_vr_dual_av1_put_header(bad.data(), static_cast<uint32_t>(left.size() + right.size() + 1));
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "leftLen > payload rejected");
    }
    {
        auto bad = frame;
        viple_vr_dual_av1_put_header(bad.data(), 0xFFFFFFFFu);
        CHECK(!VrDualEye::splitAv1(bad.data(), static_cast<uint32_t>(bad.size()), &parts), "leftLen=UINT32_MAX rejected");
    }
    {
        uint8_t hdr[VIPLE_VR_DUAL_AV1_HEADER_SIZE];
        viple_vr_dual_av1_put_header(hdr, VIPLE_VR_DUAL_AV1_MAX_EYE_BYTES + 1u);
        uint32_t l = 0, r = 0;
        CHECK(viple_vr_dual_av1_parse_header(hdr, VIPLE_VR_DUAL_AV1_MAX_EYE_BYTES + 64u, &l, &r) == 0,
              "leftLen > MAX_EYE_BYTES rejected");
        viple_vr_dual_av1_put_header(hdr, 100u);
        CHECK(viple_vr_dual_av1_parse_header(hdr, VIPLE_VR_DUAL_AV1_HEADER_SIZE + 100u + VIPLE_VR_DUAL_AV1_MAX_EYE_BYTES + 1u, &l, &r) == 0,
              "rightLen > MAX_EYE_BYTES rejected");
    }
    // AV1 資料餵給 HEVC split 要安全拒絕
    CHECK(!VrDualEye::split(frame.data(), static_cast<uint32_t>(frame.size()), false, &parts), "AV1 frame rejected by HEVC split");
}

static void testHevcUnchanged()
{
    // 兩段最簡 HEVC（VPS/SPS + IDR slice 帶 first_slice_segment_in_pic_flag=1）＋ 13 B 尾巴
    const std::vector<uint8_t> left = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C,
                                       0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF, 0x11};
    const std::vector<uint8_t> right = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C,
                                        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAF, 0x22};
    std::vector<uint8_t> frame = left;
    frame.insert(frame.end(), right.begin(), right.end());
    frame.resize(frame.size() + VIPLE_VR_DUAL_TRAILER_SIZE);
    viple_vr_dual_put_trailer(frame.data() + left.size() + right.size(), static_cast<uint32_t>(left.size()));

    VrDualEye::Parts parts;
    CHECK(VrDualEye::split(frame.data(), static_cast<uint32_t>(frame.size()), false, &parts), "HEVC split still works");
    CHECK(parts.leftOff == 0, "HEVC leftOff is 0");
    CHECK(parts.leftLen == left.size(), "HEVC leftLen matches");
    CHECK(parts.rightOff == left.size(), "HEVC rightOff matches");
    CHECK(parts.rightLen == right.size(), "HEVC rightLen matches");
    CHECK(!VrDualEye::splitAv1(frame.data(), static_cast<uint32_t>(frame.size()), &parts), "HEVC frame rejected by splitAv1");
}

static void testThreeVipleVrHeadersIdentical(const std::string& repoRoot)
{
    const std::string paths[3] = {
        repoRoot + "/Sunshine/third-party/moonlight-common-c/src/VipleVr.h",
        repoRoot + "/moonlight-qt/moonlight-common-c/moonlight-common-c/src/VipleVr.h",
        repoRoot + "/moonlight-android/app/src/main/jni/moonlight-core/moonlight-common-c/src/VipleVr.h",
    };
    bool ok0 = false, ok1 = false, ok2 = false;
    const auto b0 = readAll(paths[0], &ok0);
    const auto b1 = readAll(paths[1], &ok1);
    const auto b2 = readAll(paths[2], &ok2);
    CHECK(ok0 && ok1 && ok2, "all three VipleVr.h readable");
    CHECK(b0 == b1, "Sunshine and moonlight-qt VipleVr.h byte-identical");
    CHECK(b0 == b2, "Sunshine and moonlight-android VipleVr.h byte-identical");
}

int main(int argc, char** argv)
{
    const std::string repoRoot = argc >= 2 ? argv[1] : ".";
    testCapBit();
    testAv1RoundtripAndMalicious();
    testHevcUnchanged();
    testThreeVipleVrHeadersIdentical(repoRoot);
    if (g_Fail != 0) {
        std::printf("vr_dual_av1: %d check(s) failed\n", g_Fail);
        return 1;
    }
    std::printf("vr_dual_av1: all checks passed\n");
    return 0;
}
