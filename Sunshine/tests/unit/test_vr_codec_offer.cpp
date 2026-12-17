/**
 * @file tests/unit/test_vr_codec_offer.cpp
 * @brief Test §VR-DUAL-OFFER：src/vr/vr_codec_offer.h（VR /launch 的格式提議與 server 的格式選擇），以及 vrDualCodecs 的解析。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <map>
#include <string>
#include <string_view>

// local imports
#include <src/vr/vr_codec_offer.h>
#include <src/vr/vr_session.h>

namespace co = vr::codec_offer;

namespace {
  constexpr uint32_t kH264 = VIPLE_VR_CODEC_H264;
  constexpr uint32_t kHevc = VIPLE_VR_CODEC_HEVC;
  constexpr uint32_t kAv1 = VIPLE_VR_CODEC_AV1;
  constexpr uint32_t kPyro = VIPLE_VR_CODEC_PYROWAVE;

  /// 整條選擇：first_choice、沒有共同格式時的退路、再看要不要為了一卡一眼改 HEVC（nvhttp.cpp 的 vr_negotiate 照這個順序呼叫）
  uint32_t pick(uint32_t codecs, bool dual, uint32_t dual_codecs, co::server_codecs_t server, bool dual_if_hevc) {
    uint32_t first = co::first_choice(codecs, server);
    if (first == 0) {
      first = co::fallback_choice(codecs, dual_codecs, server);
    }
    return co::switch_to_hevc(first, co::dual_mask(codecs, dual, dual_codecs), server.hevc, dual_if_hevc) ? kHevc : first;
  }

  const co::server_codecs_t kAll {true, true, true};
  const co::server_codecs_t kNoAv1 {false, false, true};  // Linux、vr_av1 = disabled、編碼卡沒有 AV1、不是 NVENC
  const co::server_codecs_t kH264Only {false, false, false};
  const co::server_codecs_t kNoHevc {false, true, false};

  using query_map_t = std::map<std::string, std::string, std::less<>>;

  vr::parse_result_t parse_map(const query_map_t &args) {
    return vr::parse_launch_params([&args](std::string_view name) -> std::optional<std::string> {
      auto it = args.find(name);
      if (it == args.end()) {
        return std::nullopt;
      }
      return it->second;
    });
  }

  query_map_t minimal_args() {
    return {{"vr", "1"}, {"vrEye", "1728x1728"}, {"vrHz", "90"}, {"vrCodecs", "4"}, {"vrCaps", "3"}};
  }
}  // namespace

// 改版前 vr_negotiate 的順序原樣保留
TEST(VrCodecOfferTest, FirstChoiceKeepsTheOldOrder) {
  EXPECT_EQ(co::first_choice(kPyro | kAv1 | kHevc | kH264, kAll), kPyro);
  EXPECT_EQ(co::first_choice(kPyro | kHevc, {false, true, true}), kHevc);  // server 沒有 PyroWave
  EXPECT_EQ(co::first_choice(kAv1 | kHevc | kH264, kAll), kAv1);
  EXPECT_EQ(co::first_choice(kAv1 | kHevc | kH264, kNoAv1), kHevc);
  EXPECT_EQ(co::first_choice(kHevc | kH264, {false, false, false}), kH264);
  EXPECT_EQ(co::first_choice(kAv1, kNoAv1), 0u);  // 沒有共同格式：再問 fallback_choice
  EXPECT_EQ(co::first_choice(kHevc, {false, true, false}), 0u);
  EXPECT_EQ(co::first_choice(0, kAll), 0u);
}

// vrDual=1 只在 vrCodecs 有 HEVC 時算數；vrDualCodecs 只認 HEVC 那一位
TEST(VrCodecOfferTest, DualMask) {
  EXPECT_EQ(co::dual_mask(kHevc, true, 0), kHevc);  // 舊 client：HEVC＋vrDual=1
  EXPECT_EQ(co::dual_mask(kHevc, false, 0), 0u);
  EXPECT_EQ(co::dual_mask(kAv1, true, 0), 0u);  // vrDual=1 卻沒有 HEVC：不算
  EXPECT_EQ(co::dual_mask(kAv1, false, kHevc), kHevc);  // 新 client：AV1＋vrDualCodecs=2
  EXPECT_EQ(co::dual_mask(kAv1, false, kAv1 | 0x100), 0u);  // 不認得的位元略過
  EXPECT_EQ(co::dual_mask(kAv1, false, kHevc | kAv1 | 0x80000000u), kHevc);
  EXPECT_TRUE(co::dual_hevc(kAv1, false, kHevc));
  EXPECT_FALSE(co::dual_hevc(kAv1, false, 0));
}

// 新 client（AV1＋vrDualCodecs=HEVC）對新 server：一卡一眼成立才改 HEVC
TEST(VrCodecOfferTest, NewClientNewServer) {
  EXPECT_EQ(pick(kAv1, false, kHevc, kAll, true), kHevc);  // 一卡一眼 → HEVC
  EXPECT_EQ(pick(kAv1, false, kHevc, kAll, false), kAv1);  // 不會一卡一眼 → 照舊 AV1 單卡
  EXPECT_EQ(pick(kAv1, false, kHevc, kNoHevc, true), kAv1);  // server 沒有 HEVC
  // §VR-AV1-DEFAULT：client 照較早的 /serverinfo 選了 AV1、這次卻不能用：改用它以 vrDualCodecs 提的 HEVC，不回 400。
  // 會不會一卡一眼由後面的判斷決定，這裡都是 HEVC
  EXPECT_EQ(pick(kAv1, false, kHevc, kNoAv1, false), kHevc);
  EXPECT_EQ(pick(kAv1, false, kHevc, kNoAv1, true), kHevc);
}

// AV1 不能用時的退路只有一種情況：client 要 AV1、以 vrDualCodecs 提了 HEVC、server 有 HEVC
TEST(VrCodecOfferTest, FallbackChoice) {
  EXPECT_EQ(co::fallback_choice(kAv1, kHevc, kNoAv1), kHevc);
  EXPECT_EQ(co::fallback_choice(kAv1, kHevc | 0x100, kNoAv1), kHevc);  // 不認得的位元略過
  EXPECT_EQ(co::fallback_choice(kAv1, 0, kNoAv1), 0u);  // client 沒提（Quest、舊 client）：照舊 400
  EXPECT_EQ(co::fallback_choice(kAv1, kAv1, kNoAv1), 0u);
  EXPECT_EQ(co::fallback_choice(kAv1, kHevc, kH264Only), 0u);  // server 也沒有 HEVC
  EXPECT_EQ(co::fallback_choice(kAv1, kHevc, kAll), 0u);  // AV1 能用就輪不到退路
  EXPECT_EQ(co::fallback_choice(kPyro, kHevc, kNoAv1), 0u);  // 要的不是 AV1
  EXPECT_EQ(co::fallback_choice(0, kHevc, kNoAv1), 0u);
}

// 舊 client 對新 server：選擇跟改版前一樣
TEST(VrCodecOfferTest, OldClientNewServer) {
  EXPECT_EQ(pick(kAv1, false, 0, kAll, true), kAv1);  // 只帶 AV1：維持 AV1 單卡
  EXPECT_EQ(pick(kHevc, true, 0, kAll, true), kHevc);  // HEVC＋vrDual=1
  EXPECT_EQ(pick(kHevc, false, 0, kAll, false), kHevc);
  EXPECT_EQ(pick(kH264, false, 0, kAll, true), kH264);
  // 2296767d 起就認得的寫法（vrCodecs 兩位＋vrDual=1）照舊成立
  EXPECT_EQ(pick(kAv1 | kHevc, true, 0, kAll, true), kHevc);
  EXPECT_EQ(pick(kAv1 | kHevc, true, 0, kAll, false), kAv1);
  // Android（不帶 vrDual）：多位元的 vrCodecs 照順序挑，不會改格式
  EXPECT_EQ(pick(kAv1 | kHevc | kH264, false, 0, kAll, true), kAv1);
}

// 只有第一步選了 AV1 才可能改
TEST(VrCodecOfferTest, OnlyAv1IsSwitched) {
  EXPECT_FALSE(co::switch_to_hevc(kHevc, kHevc, true, true));
  EXPECT_FALSE(co::switch_to_hevc(kH264, kHevc, true, true));
  EXPECT_FALSE(co::switch_to_hevc(kPyro, kHevc, true, true));
  EXPECT_FALSE(co::switch_to_hevc(0, kHevc, true, true));
  EXPECT_TRUE(co::switch_to_hevc(kAv1, kHevc, true, true));
}

TEST(VrCodecOfferTest, KeepReason) {
  EXPECT_STREQ(co::keep_reason(0, true), "the client did not offer HEVC with two pictures per frame");
  EXPECT_STREQ(co::keep_reason(kHevc, false), "this server has no HEVC encoder");
  EXPECT_STREQ(co::keep_reason(kHevc, true), "");
}

// vrDualCodecs 的解析：選填、十進位、收整個 32 位元；格式化只在有值時多一項
TEST(VrCodecOfferTest, ParseAndFormat) {
  auto none = parse_map(minimal_args());
  ASSERT_TRUE(none.params.has_value()) << none.error;
  EXPECT_EQ(none.params->dual_codecs, 0u);
  EXPECT_EQ(vr::format_launch_params(*none.params).find("vrDualCodecs"), std::string::npos);

  auto args = minimal_args();
  args["vrDualCodecs"] = "2";
  auto two = parse_map(args);
  ASSERT_TRUE(two.params.has_value()) << two.error;
  EXPECT_EQ(two.params->dual_codecs, kHevc);
  EXPECT_FALSE(two.params->dual);
  const std::string qs = vr::format_launch_params(*two.params);
  EXPECT_NE(qs.find("&vrDualCodecs=2"), std::string::npos) << qs;

  args["vrDualCodecs"] = "4294967295";  // 以後的 client 多帶別的位元：不回 400
  auto wide = parse_map(args);
  ASSERT_TRUE(wide.params.has_value()) << wide.error;
  EXPECT_EQ(wide.params->dual_codecs, 0xFFFFFFFFu);

  args["vrDualCodecs"] = "x";
  EXPECT_FALSE(parse_map(args).params.has_value());
  args["vrDualCodecs"] = "-1";
  EXPECT_FALSE(parse_map(args).params.has_value());
}
