/**
 * @file tests/unit/test_vr_dual_frame.cpp
 * @brief Test src/nvenc/nvenc_dual_frame.h（§VR-DUAL-EYE：左右眼兩張影像接成一幀）。
 *
 * 兩個編碼器真的編出來的位元流要有 NVENC 的機器才驗得到，這裡只驗接起來的格式與「不可以送出去」的情況。
 */
#include "../tests_common.h"

#include <cstdint>
#include <vector>

#include <src/nvenc/nvenc_dual_frame.h>

namespace {
  nvenc::nvenc_encoded_frame picture(std::vector<uint8_t> data, uint64_t index = 7, bool idr = false) {
    return {std::move(data), index, idr, false};
  }
}  // namespace

TEST(VrDualFrame, JoinsLeftThenRightAndTheClientCanSplitIt) {
  const std::vector<uint8_t> l {0, 0, 0, 1, 2, 3, 4};
  const std::vector<uint8_t> r {0, 0, 0, 1, 9};
  const auto f = nvenc::join_dual_frame(picture(l, 42, true), picture(r, 42, true));
  EXPECT_EQ(f.frame_index, 42u);
  EXPECT_TRUE(f.idr);
  ASSERT_EQ(f.data.size(), l.size() + r.size() + VIPLE_VR_DUAL_TRAILER_SIZE);
  const auto n = viple_vr_dual_left_len(f.data.data(), (uint32_t) f.data.size());
  ASSERT_EQ(n, l.size());
  EXPECT_EQ(std::vector<uint8_t>(f.data.begin(), f.data.begin() + n), l);
  EXPECT_EQ(std::vector<uint8_t>(f.data.begin() + n, f.data.end() - VIPLE_VR_DUAL_TRAILER_SIZE), r);
}

TEST(VrDualFrame, TrailerLengthSurvivesLargePictures) {
  for (const std::size_t n : {std::size_t {1}, std::size_t {127}, std::size_t {128}, std::size_t {16384}, std::size_t {3'000'001}}) {
    const auto f = nvenc::join_dual_frame(picture(std::vector<uint8_t>(n, 0xAB)), picture({1}));
    EXPECT_EQ(viple_vr_dual_left_len(f.data.data(), (uint32_t) f.data.size()), n);
    // 尾巴不可以是 0 結尾（收包端會把結尾的 0 當成填充）
    EXPECT_NE(f.data.back(), 0);
  }
}

TEST(VrDualFrame, EitherEyeMissingDropsTheWholeFrame) {
  EXPECT_TRUE(nvenc::join_dual_frame(picture({}), picture({1})).data.empty());
  EXPECT_TRUE(nvenc::join_dual_frame(picture({1}), picture({})).data.empty());
  EXPECT_TRUE(nvenc::join_dual_frame(picture({1}, 7), picture({1}, 8)).data.empty());
  EXPECT_TRUE(nvenc::join_dual_frame(picture({1}, 7, true), picture({1}, 7, false)).data.empty());
}

TEST(VrDualFrame, RecoveryMarkerOfEitherEyeIsKept) {
  auto r = picture({2});
  r.after_ref_frame_invalidation = true;
  EXPECT_TRUE(nvenc::join_dual_frame(picture({1}), r).after_ref_frame_invalidation);
  EXPECT_FALSE(nvenc::join_dual_frame(picture({1}), picture({2})).after_ref_frame_invalidation);
}

TEST(VrDualFrame, BitrateIsSplitWithoutLoss) {
  for (const int total : {1, 2, 4999, 5000, 150000}) {
    EXPECT_EQ(nvenc::dual_eye_kbps(total, true) + nvenc::dual_eye_kbps(total, false), total);
    EXPECT_LE(nvenc::dual_eye_kbps(total, true) - nvenc::dual_eye_kbps(total, false), 1);
  }
}
