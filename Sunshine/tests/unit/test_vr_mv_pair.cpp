/**
 * @file tests/unit/test_vr_mv_pair.cpp
 * @brief §PALVR-DIRECT 第 2 期：序號配對與 ABI 旗標。不碰 match_mv_frame 的時間窗。
 */
#include "../tests_common.h"

#include <cstdint>

#include <src/vr/vr_mv_pair.h>

namespace {

  vrmv_desc_t desc_at(uint64_t id, uint64_t engine_seq, int64_t gpu_done, int64_t game_present, uint32_t flags) {
    vrmv_desc_t d {};
    d.seq = 2;
    d.generation = 7;
    d.mv_frame_id = id;
    d.grid_w = 2;
    d.grid_h = 1;
    d.payload_bytes = 2u * 1u * VRMV_CELL_BYTES;
    d.flags = flags;
    d.mv_units = VRMV_UNITS_EYE_UV;
    d.mv_scale[0] = 1.0f;
    d.mv_scale[1] = 1.0f;
    d.depth_ref = 1.0f;
    d.gpu_done_qpc = gpu_done;
    d.game_present_qpc = game_present;
    d.reserved1[0] = engine_seq;
    return d;
  }

  vrmv_desc_t valid_both() {
    return desc_at(1, 0, 1000, 900, VRMV_F_BOTH_EYES);
  }

  constexpr int64_t k_freq = 10'000'000;
  constexpr int64_t k_vsync = k_freq / 90;
  constexpr int64_t k_anchor = 5'100'000;

}  // namespace

TEST(VrMvPair, SeqHitPicksMatchingEngineFrame) {
  // 較新的那筆會贏時間窗，但序號對的是較舊的 100。
  const vrmv_desc_t older = desc_at(4, 100, 5'000'000, 4'900'000, VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ);
  const vrmv_desc_t newer = desc_at(5, 101, 5'050'000, 4'950'000, VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ);
  const vrmv_desc_t both[] = {older, newer};
  const auto time = vr::mv_pair::match_mv_frame(both, 2, k_anchor, 0, k_vsync, k_freq);
  ASSERT_TRUE(time.hit);
  EXPECT_EQ(time.matched.mv_frame_id, 5u);

  const auto seq = vr::mv_pair::match_mv_direct(both, 2, 100, k_anchor, 0, k_vsync, k_freq);
  EXPECT_EQ(seq.route, vr::mv_pair::pair_route_e::seq_hit);
  ASSERT_TRUE(seq.result.hit);
  EXPECT_EQ(seq.result.matched.mv_frame_id, 4u);
  EXPECT_EQ(seq.result.matched.reserved1[0], 100u);
  EXPECT_EQ(seq.result.miss_reason, vr::mv_pair::miss_reason_e::none);
}

TEST(VrMvPair, SeqPendingWhenPublishIsOneBehind) {
  const vrmv_desc_t behind = desc_at(4, 99, 5'000'000, 4'900'000, VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ);
  const auto time = vr::mv_pair::match_mv_frame(&behind, 1, k_anchor, 0, k_vsync, k_freq);
  ASSERT_TRUE(time.hit);
  EXPECT_EQ(time.matched.mv_frame_id, 4u);

  const auto seq = vr::mv_pair::match_mv_direct(&behind, 1, 100, k_anchor, 0, k_vsync, k_freq);
  EXPECT_EQ(seq.route, vr::mv_pair::pair_route_e::seq_pending);
  EXPECT_FALSE(seq.result.hit);
  EXPECT_EQ(seq.result.miss_reason, vr::mv_pair::miss_reason_e::pending);
  EXPECT_EQ(seq.result.matched.mv_frame_id, 0u);
}

TEST(VrMvPair, SeqPendingWhenWriterPendingAndRingEmpty) {
  const auto seq = vr::mv_pair::match_mv_direct(nullptr, 0, 50, k_anchor, 0, k_vsync, k_freq, 9, 100);
  EXPECT_EQ(seq.route, vr::mv_pair::pair_route_e::seq_pending);
  EXPECT_FALSE(seq.result.hit);
  EXPECT_EQ(seq.result.miss_reason, vr::mv_pair::miss_reason_e::pending);

  const auto time = vr::mv_pair::match_mv_frame(nullptr, 0, k_anchor, 0, k_vsync, k_freq, 9, 100);
  EXPECT_FALSE(time.hit);
  EXPECT_EQ(time.miss_reason, vr::mv_pair::miss_reason_e::no_data);
}

TEST(VrMvPair, SeqDoesNotFallBackToOlder) {
  const vrmv_desc_t gone_past[] = {
    desc_at(8, 102, 5'000'000, 4'900'000, VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ),
    desc_at(9, 103, 5'050'000, 4'950'000, VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ),
  };
  const auto seq = vr::mv_pair::match_mv_direct(gone_past, 2, 100, k_anchor, 0, k_vsync, k_freq, 10, 5'080'000);
  EXPECT_EQ(seq.route, vr::mv_pair::pair_route_e::seq_miss);
  EXPECT_FALSE(seq.result.hit);
  EXPECT_EQ(seq.result.matched.mv_frame_id, 0u);
}

TEST(VrMvPair, TimeFallbackWhenFrameSeqMissing) {
  const vrmv_desc_t d = desc_at(3, 0, 5'000'000, 4'900'000, VRMV_F_BOTH_EYES);
  const auto time = vr::mv_pair::match_mv_frame(&d, 1, k_anchor, 0, k_vsync, k_freq);
  const auto seq = vr::mv_pair::match_mv_direct(&d, 1, 0, k_anchor, 0, k_vsync, k_freq);
  EXPECT_EQ(seq.route, vr::mv_pair::pair_route_e::time_fallback);
  EXPECT_EQ(seq.result.hit, time.hit);
  EXPECT_EQ(seq.result.miss_reason, time.miss_reason);
  EXPECT_EQ(seq.result.matched.mv_frame_id, time.matched.mv_frame_id);
  EXPECT_TRUE(time.hit);
}

TEST(VrMvPair, TimeFallbackWhenMvHasNoFrameSeq) {
  // 旗標有設但 reserved1[0] 是 0：這一筆沒有序號，退回時間窗。
  const vrmv_desc_t d = desc_at(3, 0, 5'000'000, 4'900'000, VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ);
  const auto time = vr::mv_pair::match_mv_frame(&d, 1, k_anchor, 0, k_vsync, k_freq);
  const auto seq = vr::mv_pair::match_mv_direct(&d, 1, 77, k_anchor, 0, k_vsync, k_freq);
  EXPECT_EQ(seq.route, vr::mv_pair::pair_route_e::time_fallback);
  EXPECT_EQ(seq.result.hit, time.hit);
  EXPECT_EQ(seq.result.miss_reason, time.miss_reason);
  EXPECT_EQ(seq.result.matched.mv_frame_id, time.matched.mv_frame_id);
  EXPECT_TRUE(seq.result.hit);
}

TEST(VrMvPair, Abi1RejectsFrameSeqFlag) {
  vrmv_desc_t d = valid_both();
  EXPECT_TRUE(vr::mv_pair::validate_desc(d, 7));
  d.flags = VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ;
  d.reserved1[0] = 11;
  EXPECT_FALSE(vr::mv_pair::validate_desc(d, 7));
  EXPECT_FALSE(vr::mv_pair::validate_desc(d, 7, VRMV_ABI_VERSION_MIN));
  EXPECT_FALSE(vr::mv_pair::validate_desc(d, 7, 1));
}

TEST(VrMvPair, Abi2AllowsFrameSeqFlag) {
  vrmv_desc_t d = valid_both();
  d.flags = VRMV_F_BOTH_EYES | VRMV_F_FRAME_SEQ;
  d.reserved1[0] = 11;
  EXPECT_TRUE(vr::mv_pair::validate_desc(d, 7, VRMV_ABI_VERSION));
  EXPECT_TRUE(vr::mv_pair::validate_desc(d, 7, 2));
  d.flags |= 0x40u;
  EXPECT_FALSE(vr::mv_pair::validate_desc(d, 7, 2));
}
