/**
 * @file tests/unit/test_nvenc_av1_level.cpp
 * @brief Test src/nvenc/av1_seq_header.h（§SF-PARAMSETS：從 AV1 sequence header 取 level／tier）。
 *
 * 這裡只驗證「解析」這一步。實際把值寫進 NVENC reconfigure 設定、以及驅動接受與否，屬於
 * nvenc_base::pin_level_for_reconfigure() 的責任，需要有 NVENC 的機器才能驗（見
 * temp/agents/1201/STATUS_AV1.md 的實機量測）。
 */
#include "../tests_common.h"

#include <cstdint>
#include <vector>

#include <src/nvenc/av1_seq_header.h>

namespace {
  /// 把位元字串（'0'／'1'）補齊成位元組。
  std::vector<uint8_t> bits_to_bytes(const std::string &bits) {
    std::vector<uint8_t> out((bits.size() + 7) / 8, 0);
    for (size_t i = 0; i < bits.size(); i++) {
      if (bits[i] == '1') {
        out[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
      }
    }
    return out;
  }

  /// 前面接一個 temporal delimiter（type=2、size=0），再放 sequence header OBU（type=1、帶 size）。
  std::vector<uint8_t> wrap_sequence_header(const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> out {0x12, 0x00, 0x0A, static_cast<uint8_t>(payload.size())};
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
  }
}  // namespace

TEST(NvencAv1SeqHeader, ReducedStillPictureHeaderCarriesLevelAndTier) {
  // seq_profile=0、still_picture=1、reduced_still_picture_header=1、seq_level_idx=8（4.0）、seq_tier=1
  const auto payload = bits_to_bytes("000" "1" "1" "01000" "1");
  nvenc_av1::seq_header_info info;
  const auto data = wrap_sequence_header(payload);

  ASSERT_TRUE(nvenc_av1::parse_sequence_params(data.data(), data.size(), info));
  EXPECT_EQ(info.seq_profile, 0u);
  EXPECT_EQ(info.seq_level_idx, 8u);
  EXPECT_EQ(info.seq_tier, 1u);
  EXPECT_TRUE(info.reduced_still_picture_header);
}

TEST(NvencAv1SeqHeader, FullHeaderReadsOperatingPointZero) {
  // profile=0、still=0、reduced=0、timing_info=0、initial_display_delay=0、
  // operating_points_cnt_minus_1=0、op_idc=0、seq_level_idx=13（5.1）、seq_tier=1
  const auto payload = bits_to_bytes("000" "0" "0" "0" "0" "00000" "000000000000" "01101" "1");
  nvenc_av1::seq_header_info info;
  const auto data = wrap_sequence_header(payload);

  ASSERT_TRUE(nvenc_av1::parse_sequence_params(data.data(), data.size(), info));
  EXPECT_EQ(info.seq_level_idx, 13u);
  EXPECT_EQ(info.seq_tier, 1u);
  EXPECT_FALSE(info.reduced_still_picture_header);
}

TEST(NvencAv1SeqHeader, LevelBelowFourHasNoTierBit) {
  // seq_level_idx=7（3.3）：依規範沒有 seq_tier 位元。
  const auto payload = bits_to_bytes("000" "1" "1" "00111");
  nvenc_av1::seq_header_info info;
  const auto data = wrap_sequence_header(payload);

  ASSERT_TRUE(nvenc_av1::parse_sequence_params(data.data(), data.size(), info));
  EXPECT_EQ(info.seq_level_idx, 7u);
  EXPECT_EQ(info.seq_tier, 0u);
}

TEST(NvencAv1SeqHeader, TimingInfoAndDecoderModelAreSkipped) {
  // profile=0、still=0、reduced=0、timing_info=1
  //   num_units_in_display_tick=1、time_scale=60、equal_picture_interval=1、
  //   num_ticks_per_picture_minus_1=0（uvlc "1"）
  // decoder_model_info=1：buffer_delay_length_minus_1=0（長度 1）、num_units_in_decoding_tick=1、
  //   buffer_removal_time_length_minus_1=0、frame_presentation_time_length_minus_1=0
  // initial_display_delay=0、op_cnt=0、op_idc=0、level=16（6.0）、tier=0、
  // decoder_model_present_for_this_op=1：decoder_buffer_delay=1、encoder_buffer_delay=1、low_delay=0
  std::string bits = "000" "0" "0";
  bits += "1";                                     // timing_info_present
  bits += "00000000000000000000000000000001";      // num_units_in_display_tick
  bits += "00000000000000000000000000111100";      // time_scale = 60
  bits += "1";                                     // equal_picture_interval
  bits += "1";                                     // num_ticks_per_picture_minus_1 = 0（uvlc）
  bits += "1";                                     // decoder_model_info_present
  bits += "00000";                                 // buffer_delay_length_minus_1
  bits += "00000000000000000000000000000001";      // num_units_in_decoding_tick
  bits += "00000";                                 // buffer_removal_time_length_minus_1
  bits += "00000";                                 // frame_presentation_time_length_minus_1
  bits += "0";                                     // initial_display_delay_present
  bits += "00000";                                 // operating_points_cnt_minus_1
  bits += "000000000000";                          // operating_point_idc
  bits += "10000";                                 // seq_level_idx = 16
  bits += "0";                                     // seq_tier
  bits += "1";                                     // decoder_model_present_for_this_op
  bits += "1";                                     // decoder_buffer_delay（長度 1）
  bits += "1";                                     // encoder_buffer_delay（長度 1）
  bits += "0";                                     // low_delay_mode_flag

  nvenc_av1::seq_header_info info;
  const auto data = wrap_sequence_header(bits_to_bytes(bits));

  ASSERT_TRUE(nvenc_av1::parse_sequence_params(data.data(), data.size(), info));
  EXPECT_EQ(info.seq_level_idx, 16u);
  EXPECT_EQ(info.seq_tier, 0u);
}

TEST(NvencAv1SeqHeader, FindsHeaderWithoutTemporalDelimiter) {
  const auto payload = bits_to_bytes("000" "1" "1" "10000" "0");
  std::vector<uint8_t> data {0x0A, static_cast<uint8_t>(payload.size())};
  data.insert(data.end(), payload.begin(), payload.end());

  nvenc_av1::seq_header_info info;
  ASSERT_TRUE(nvenc_av1::parse_sequence_params(data.data(), data.size(), info));
  EXPECT_EQ(info.seq_level_idx, 16u);
  EXPECT_EQ(info.seq_tier, 0u);
}

TEST(NvencAv1SeqHeader, RejectsTruncatedPayload) {
  // 只給 OBU header 與 size，沒有酬載。
  const std::vector<uint8_t> data {0x0A, 0x04, 0x00};
  nvenc_av1::seq_header_info info;
  EXPECT_FALSE(nvenc_av1::parse_sequence_params(data.data(), data.size(), info));
}
