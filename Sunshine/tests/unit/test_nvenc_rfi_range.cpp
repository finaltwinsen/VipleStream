/**
 * @file tests/unit/test_nvenc_rfi_range.cpp
 * @brief Test src/nvenc/nvenc_rfi_range.h（§VR-RFI：作廢參考的範圍規則與 HEVC VR 參考緩衝上限）。
 */
#include "../tests_common.h"

#include <cstdint>
#include <limits>

#include <src/nvenc/nvenc_rfi_range.h>

TEST(NvencRfiRange, InitialAndResetCannotCover) {
  nvenc::rfi_range_t r;
  EXPECT_FALSE(r.can_cover(0, 5));
  EXPECT_FALSE(r.can_cover(1, 7));

  r.note_encoded(0, true);
  r.note_encoded(1, false);
  EXPECT_FALSE(r.can_cover(1, 0));
  EXPECT_FALSE(r.can_cover(1, 1));
  EXPECT_FALSE(r.can_cover(2, 5));  // 尚未編到的幀
  EXPECT_TRUE(r.can_cover(1, 5));

  r.note_invalidated(1, 1);
  r.reset();
  EXPECT_FALSE(r.have_last);
  EXPECT_FALSE(r.have_idr);
  EXPECT_FALSE(r.have_inval);
  EXPECT_FALSE(r.can_cover(1, 7));
}

TEST(NvencRfiRange, SingleLossRespectsBufferLimit) {
  nvenc::rfi_range_t r;
  r.note_encoded(0, true);
  for (uint64_t f = 1; f <= 10; ++f) {
    r.note_encoded(f, false);
  }
  // 5 張緩衝最多可作廢 4 張（last - first + 1 < 5）
  EXPECT_TRUE(r.can_cover(7, 5));
  EXPECT_FALSE(r.can_cover(6, 5));
  // 7 張緩衝最多可作廢 6 張（last - first + 1 < 7）
  EXPECT_TRUE(r.can_cover(5, 7));
  EXPECT_FALSE(r.can_cover(4, 7));
}

TEST(NvencRfiRange, SingleRefFrameCannotCoverAnyRange) {
  nvenc::rfi_range_t r;
  r.note_encoded(0, true);
  for (uint64_t f = 1; f <= 5; ++f) {
    r.note_encoded(f, false);
  }
  // max_ref_frames=1 時沒有多餘參考幀可用，任何範圍都不能作廢
  for (uint64_t f = 0; f <= 5; ++f) {
    EXPECT_FALSE(r.can_cover(f, 1));
  }
  EXPECT_TRUE(r.can_cover(5, 2));
}

TEST(NvencRfiRange, NegotiatedRfiLetsTheEncoderPickRefs) {
  // 協商啟用 RFI 的場次不照 client SDP 的 maxNumReferenceFrames（頭盔送 1）：回 0＝由編碼器決定
  EXPECT_EQ(nvenc::vr_num_ref_frames(true, 1), 0);
  EXPECT_EQ(nvenc::vr_num_ref_frames(true, 0), 0);
  EXPECT_EQ(nvenc::vr_num_ref_frames(false, 1), 1);
  EXPECT_EQ(nvenc::vr_num_ref_frames(false, 0), 0);
  // 2.1.69 實機那一場（每眼 2160、144 Hz）：idr=6、編到 575 時回報 574 丟了。
  // 1 張參考做不到，改由編碼器決定（並排 4320x2160 是 7 張）就做得到
  nvenc::rfi_range_t r;
  r.note_encoded(6, true);
  for (uint64_t f = 7; f <= 575; ++f) {
    r.note_encoded(f, false);
  }
  EXPECT_FALSE(r.can_cover(574, 1));
  EXPECT_TRUE(r.can_cover(574, nvenc::hevc_vr_ref_frames(4320, 2160)));
}

TEST(NvencRfiRange, ConsecutiveLossesChainRanges) {
  nvenc::rfi_range_t r;
  r.note_encoded(0, true);
  r.note_encoded(1, false);
  r.note_encoded(2, false);
  r.note_encoded(3, false);

  ASSERT_TRUE(r.can_cover(2, 5));
  r.note_invalidated(2, 3);
  EXPECT_EQ(r.inval_first, 2u);
  EXPECT_EQ(r.inval_last, 3u);

  // 編出恢復點 4 後又丟掉 3（落在先前作廢範圍內）：實際起點應接回 2
  r.note_encoded(4, false);
  EXPECT_EQ(r.effective_first(3), 2u);
  EXPECT_TRUE(r.can_cover(3, 5));  // [2..4] 共 3 張 < 5
  r.note_invalidated(3, 4);
  EXPECT_EQ(r.inval_first, 2u);
  EXPECT_EQ(r.inval_last, 4u);

  // 再編出 5、6 後，接回 2 會變成 [2..6] 共 5 張 == refs=5，必須退回 IDR
  r.note_encoded(5, false);
  r.note_encoded(6, false);
  EXPECT_EQ(r.effective_first(4), 2u);
  EXPECT_FALSE(r.can_cover(4, 5));
  EXPECT_TRUE(r.can_cover(4, 7));
}

TEST(NvencRfiRange, LostRecoveryPointChainsButLaterFrameDoesNot) {
  nvenc::rfi_range_t r;
  r.note_encoded(0, true);
  r.note_encoded(1, false);
  r.note_encoded(2, false);
  r.note_encoded(3, false);

  ASSERT_TRUE(r.can_cover(2, 7));
  r.note_invalidated(2, 3);

  // 恢復點 4 編出來（但假設編碼 5 失敗未呼叫 note_encoded）：狀態不應被清掉
  r.note_encoded(4, false);
  EXPECT_EQ(r.last_index, 4u);
  EXPECT_TRUE(r.have_inval);
  // 恢復點 4 又丟了（4 == inval_last + 1）：可用的參考其實是 1，範圍接回 2
  EXPECT_EQ(r.effective_first(4), 2u);
  EXPECT_TRUE(r.can_cover(4, 7));

  // 編出 5 之後若丟的是 5（5 > inval_last + 1）：恢復點 4 仍可用，不接回 2
  r.note_encoded(5, false);
  EXPECT_EQ(r.effective_first(5), 5u);
  EXPECT_TRUE(r.can_cover(5, 5));
}

TEST(NvencRfiRange, IdrClearsRangeAndBlocksEarlierFrames) {
  nvenc::rfi_range_t r;
  r.note_encoded(0, true);
  r.note_encoded(1, false);
  r.note_encoded(2, false);
  r.note_invalidated(1, 2);

  // 編出新的 IDR（幀 3）會清掉先前的作廢範圍
  r.note_encoded(3, true);
  EXPECT_FALSE(r.have_inval);
  EXPECT_TRUE(r.have_idr);
  EXPECT_EQ(r.idr_index, 3u);

  r.note_encoded(4, false);
  r.note_encoded(5, false);
  EXPECT_FALSE(r.can_cover(2, 7));  // IDR 之前
  EXPECT_FALSE(r.can_cover(3, 7));  // IDR 本身
  EXPECT_EQ(r.effective_first(4), 4u);
  EXPECT_TRUE(r.can_cover(4, 7));

  // 若人工留下跨過 IDR 的舊作廢範圍，effective_first <= idr_index 也必須拒絕
  r.inval_first = 3;
  r.inval_last = 4;
  r.have_inval = true;
  EXPECT_FALSE(r.can_cover(4, 7));
}

TEST(NvencRfiRange, DiscontinuousFrameIndicesAndOverflowGuard) {
  nvenc::rfi_range_t r;
  r.note_encoded(0, true);
  r.note_encoded(1, false);
  r.note_encoded(2, false);
  r.note_encoded(5, false);  // 跳過 3、4

  // 仍保守以幀號差計算：5 - 2 + 1 = 4 < 5（可行）；5 - 1 + 1 = 5 >= 5（不可行）
  EXPECT_TRUE(r.can_cover(2, 5));
  EXPECT_FALSE(r.can_cover(1, 5));
  EXPECT_TRUE(r.can_cover(1, 7));

  r.note_invalidated(2, 5);
  // 下次從 7 開始丟：7 > 5 + 1，不接回 2
  r.note_encoded(7, false);
  EXPECT_EQ(r.effective_first(7), 7u);
  EXPECT_TRUE(r.can_cover(7, 5));

  // 邊界：inval_last == UINT64_MAX 時不可發生加一溢位
  r.reset();
  const uint64_t m = std::numeric_limits<uint64_t>::max();
  r.note_encoded(m - 2, false);
  r.note_encoded(m, false);
  r.note_invalidated(m - 2, m);
  EXPECT_EQ(r.effective_first(m - 2), m - 2);
  EXPECT_EQ(r.effective_first(0), 0u);
}

TEST(NvencRfiRange, HevcVrRefFramesFollowsAnnexA42) {
  // 規格範例
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(3456, 1728), 7u);
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(4096, 2048), 5u);
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(4320, 2160), 7u);
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(2112, 2112), 7u);

  // 空尺寸與 level 5.x（MaxLumaPs=8912896）分界
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(0, 2160), 5u);
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(2160, 0), 5u);
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(2228224, 1), 7u);  // <= 1/4 → 16-1 夾到 7
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(4456448, 1), 7u);  // <= 1/2 → 12-1 夾到 7
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(6684672, 1), 7u);  // <= 3/4 → 8-1 = 7
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(6684673, 1), 5u);  // > 3/4  → 6-1 = 5
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(8912896, 1), 5u);  // level 5.x 上限

  // level 6.x（MaxLumaPs=35651584）分界與超過上限
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(4096, 2178), 7u);  // > L5 上限、<= L6 1/2
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(17825792, 1), 7u);  // <= L6 1/2
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(26738688, 1), 7u);  // <= L6 3/4 → 8-1 = 7
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(26738689, 1), 5u);  // > L6 3/4  → 6-1 = 5
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(6000, 4500), 5u);
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(35651584, 1), 5u);  // level 6.x 上限
  EXPECT_EQ(nvenc::hevc_vr_ref_frames(35651585, 1), 5u);  // 超過 level 6.x
}
