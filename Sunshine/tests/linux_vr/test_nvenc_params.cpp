/**
 * @file tests/linux_vr/test_nvenc_params.cpp
 * @brief 不開 GPU，鎖住 HEVC 參數與每幀 IDR／intra refresh 的組裝結果。
 */
#include "src/platform/linux/nvenc_cuda.h"

#include <gtest/gtest.h>

using namespace platf::linux_vr;

EncoderRequest base_request() {
  EncoderRequest request;
  request.cuda_device = 1;
  request.width = 3840;
  request.height = 1920;
  request.fps = 90;
  request.bitrate_kbps = 150000;
  request.vr_intra_refresh = true;
  request.pixel = PixelInput::Nv12;
  return request;
}

TEST(NvencParams, BitrateDeviceAndGop) {
  EncoderRequest request = base_request();
  HevcParams params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok) << params.error;
  EXPECT_EQ(params.cuda_device, 1);
  EXPECT_EQ(params.average_bitrate_bps, 150000000u);
  EXPECT_EQ(params.max_bitrate_bps, 150000000u);
  EXPECT_EQ(params.fps, 90u);
  EXPECT_EQ(params.vbv_buffer_size, 150000000u / 90u);
  EXPECT_EQ(params.vbv_initial_delay, params.vbv_buffer_size);
  EXPECT_EQ(params.gop_length, kGopInfinite);
  EXPECT_EQ(params.idr_period, kGopInfinite);
  EXPECT_EQ(params.frame_interval_p, 1u);
  EXPECT_EQ(params.rate_control_mode, kRateControlCbr);
  EXPECT_TRUE(params.enable_ptd);
  EXPECT_TRUE(params.repeat_sps_pps);
  EXPECT_EQ(params.chroma_format_idc, 1u);
  EXPECT_EQ(params.max_num_ref_frames, 5u);
  EXPECT_EQ(params.num_ref_l0, 1u);
  EXPECT_EQ(params.buffer_format, kBufferNv12);

  request.cuda_device = 0;
  params = assemble_hevc_params(request);
  EXPECT_TRUE(params.ok);
  EXPECT_EQ(params.cuda_device, 0);
}

TEST(NvencParams, IntraRefreshClamp) {
  EncoderRequest request = base_request();
  request.intra_refresh_cnt = 8;
  request.intra_refresh_period = 4;
  HevcParams params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_EQ(params.intra_refresh_cnt, 8u);
  EXPECT_EQ(params.intra_refresh_period, 9u);
  EXPECT_TRUE(params.periodic_intra_refresh);
  EXPECT_TRUE(params.enable_intra_refresh);
  EXPECT_TRUE(params.single_slice_intra_refresh);
  EXPECT_TRUE(params.output_recovery_point_sei);

  request.intra_refresh_cnt = 1;
  request.intra_refresh_period = 0;
  params = assemble_hevc_params(request);
  EXPECT_EQ(params.intra_refresh_cnt, 2u);
  EXPECT_EQ(params.intra_refresh_period, kIntraPeriodOff);
  EXPECT_FALSE(params.periodic_intra_refresh);

  request.intra_refresh_cnt = 100;
  request.intra_refresh_period = 30;
  params = assemble_hevc_params(request);
  EXPECT_EQ(params.intra_refresh_cnt, 60u);
  EXPECT_EQ(params.intra_refresh_period, 61u);

  request.intra_refresh_cnt = 0;
  request.intra_refresh_period = 0;
  params = assemble_hevc_params(request);
  EXPECT_EQ(params.intra_refresh_cnt, 8u);
  EXPECT_EQ(params.intra_refresh_period, kIntraPeriodOff);
}

TEST(NvencParams, IdrWinsOverIntraRefresh) {
  HevcParams session = assemble_hevc_params(base_request());
  ASSERT_TRUE(session.ok);
  PicParams idr = assemble_pic_params(session, true, 8);
  EXPECT_TRUE(idr.ok);
  EXPECT_TRUE(idr.force_idr);
  EXPECT_EQ(idr.encode_pic_flags, kPicFlagForceIdr | kPicFlagOutputSpsPps);
  EXPECT_EQ(idr.encode_pic_flags, 0x6u);
  EXPECT_EQ(idr.force_intra_refresh_with_frame_cnt, 0u);

  PicParams refresh = assemble_pic_params(session, false, 8);
  EXPECT_TRUE(refresh.ok);
  EXPECT_FALSE(refresh.force_idr);
  EXPECT_EQ(refresh.encode_pic_flags, 0u);
  EXPECT_EQ(refresh.force_intra_refresh_with_frame_cnt, 8u);

  PicParams plain = assemble_pic_params(session, false, 0);
  EXPECT_EQ(plain.force_intra_refresh_with_frame_cnt, 0u);
}

TEST(NvencParams, IntraIgnoredWhenDisabled) {
  EncoderRequest request = base_request();
  request.vr_intra_refresh = false;
  HevcParams session = assemble_hevc_params(request);
  ASSERT_TRUE(session.ok);
  EXPECT_FALSE(session.enable_intra_refresh);
  EXPECT_FALSE(session.single_slice_intra_refresh);
  EXPECT_EQ(session.intra_refresh_cnt, 0u);
  PicParams pic = assemble_pic_params(session, false, 8);
  EXPECT_TRUE(pic.ok);
  EXPECT_EQ(pic.force_intra_refresh_with_frame_cnt, 0u);
  EXPECT_EQ(pic.encode_pic_flags, 0u);
}

TEST(NvencParams, BufferFormatsAndOddSize) {
  EncoderRequest request = base_request();
  request.pixel = PixelInput::Argb;
  EXPECT_EQ(assemble_hevc_params(request).buffer_format, kBufferArgb);
  request.pixel = PixelInput::Abgr;
  EXPECT_EQ(assemble_hevc_params(request).buffer_format, kBufferAbgr);
  request.pixel = PixelInput::Abgr10;
  EXPECT_EQ(assemble_hevc_params(request).buffer_format, kBufferAbgr10);
  request.pixel = PixelInput::Argb10;
  EXPECT_EQ(assemble_hevc_params(request).buffer_format, kBufferArgb10);

  request.pixel = PixelInput::Nv12;
  request.width = 1921;
  HevcParams odd = assemble_hevc_params(request);
  EXPECT_FALSE(odd.ok);
  EXPECT_NE(odd.error, nullptr);

  request.width = 1920;
  request.fps = 0;
  EXPECT_FALSE(assemble_hevc_params(request).ok);
  request.fps = 90;
  request.bitrate_kbps = 0;
  EXPECT_FALSE(assemble_hevc_params(request).ok);
}

TEST(NvencParams, VuiColorDescription) {
  // §VR-COLOR-RANGE：一律寫 video_signal_type 與 BT.709 色彩描述，範圍照 request
  EncoderRequest request = base_request();
  HevcParams params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_TRUE(params.video_signal_type_present);
  EXPECT_EQ(params.video_format, kVuiVideoFormatUnspecified);
  EXPECT_FALSE(params.full_range);
  EXPECT_TRUE(params.colour_description_present);
  EXPECT_EQ(params.colour_primaries, 1u);
  EXPECT_EQ(params.transfer_characteristics, 1u);
  EXPECT_EQ(params.colour_matrix, 1u);

  request.full_range = true;
  params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_TRUE(params.full_range);
  EXPECT_TRUE(params.video_signal_type_present);
  EXPECT_EQ(params.colour_matrix, 1u);
}

TEST(NvencParams, Av1VbvTwoFrames) {
  // §VR-AV1-IDR-QUALITY（2026-12-14）：AV1（只有 VR 用這個編碼器）的 VBV＝縮放後 average 的兩張，跟 Windows nvenc_base 同一條式子；
  // HEVC 照舊一張（BitrateDeviceAndGop 鎖著）
  EncoderRequest request = base_request();
  request.codec = VideoCodec::Av1;
  request.fps = 144;
  request.bitrate_kbps = 75000;
  HevcParams params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok) << params.error;
  const uint32_t avg = av1_cbr_average_bps(75000000u);
  EXPECT_EQ(params.average_bitrate_bps, avg);
  EXPECT_EQ(params.max_bitrate_bps, 75000000u);
  EXPECT_EQ(params.vbv_buffer_size, (avg / 144u) * 2u);
  EXPECT_EQ(params.vbv_initial_delay, params.vbv_buffer_size);

  request.codec = VideoCodec::Hevc;
  params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_EQ(params.vbv_buffer_size, 75000000u / 144u);
}

// §VR-FOVEA-QP：周邊加粗預設關；有給就原樣帶進編碼參數（重試與搬卡重開都從這裡拿）
TEST(NvencParams, PeripheryQp) {
  EncoderRequest request = base_request();
  HevcParams params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_EQ(params.periph_qp_delta, 0);
  EXPECT_EQ(params.periph_rows, 0);
  request.periph_qp_delta = 26;
  request.periph_rows = 960;
  params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_EQ(params.periph_qp_delta, 26);
  EXPECT_EQ(params.periph_rows, 960);
}

// §VR-CUDA-TUNE：沒給設定＝內建值，VBV 一張；HEVC 照 nvenc_vbv_increase 放大，AV1 固定兩張不看它
TEST(NvencParams, TuneVbv) {
  EncoderRequest request = base_request();
  HevcParams params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_TRUE(params.tune.built_in());
  EXPECT_EQ(params.vbv_buffer_size, 150000000u / 90u);

  request.tune.preset = 4;
  request.tune.vbv_increase_pct = 50;
  params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_EQ(params.tune, request.tune);
  EXPECT_EQ(params.average_bitrate_bps, 150000000u);
  EXPECT_EQ(params.vbv_buffer_size, 150000000u / 90u + 150000000u / 90u / 2u);
  EXPECT_EQ(params.vbv_initial_delay, params.vbv_buffer_size);

  request.codec = VideoCodec::Av1;
  params = assemble_hevc_params(request);
  ASSERT_TRUE(params.ok);
  EXPECT_EQ(params.vbv_buffer_size, (av1_cbr_average_bps(150000000u) / 90u) * 2u);
}
