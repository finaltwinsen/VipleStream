/**
 * @file tests/unit/test_nvenc_cuda_flat_hdr.cpp
 * @brief §FLAT-NVENC：平面串流原生 NVENC 的 HDR 中繼資料位元組（src/nvenc/nvenc_hdr_metadata.h）。
 */
#include "../tests_common.h"

#include <cstdint>
#include <vector>

#include <src/nvenc/nvenc_hdr_metadata.h>

using namespace nvenc::hdr_metadata;

namespace {
  metadata_t sample_metadata() {
    metadata_t m {};
    // Rec. 2020 primaries（R、G、B）與 D65 白點，單位 1/50000。
    m.display_primaries[0][0] = 35400;
    m.display_primaries[0][1] = 14600;
    m.display_primaries[1][0] = 8500;
    m.display_primaries[1][1] = 39850;
    m.display_primaries[2][0] = 6550;
    m.display_primaries[2][1] = 2300;
    m.white_point[0] = 15635;
    m.white_point[1] = 16450;
    m.max_display_luminance = 1000;  // nit
    m.min_display_luminance = 50;  // 0.005 nit
    m.max_cll = 1000;
    m.max_fall = 400;
    return m;
  }
}

TEST(NvencCudaFlatHdr, HevcPayloadBytes) {
  const auto m = sample_metadata();
  const std::vector<uint8_t> expected_mdcv {
    0x21, 0x34, 0x9B, 0xAA,  // G x/y
    0x19, 0x96, 0x08, 0xFC,  // B x/y
    0x8A, 0x48, 0x39, 0x08,  // R x/y
    0x3D, 0x13, 0x40, 0x42,  // white point
    0x00, 0x98, 0x96, 0x80,  // max luminance 1000 nit * 10000
    0x00, 0x00, 0x00, 0x32,  // min luminance 0.005 nit * 10000
  };
  EXPECT_EQ(hevc_mastering_display_payload(m), expected_mdcv);
  EXPECT_EQ(hevc_content_light_payload(m), (std::vector<uint8_t> {0x03, 0xE8, 0x01, 0x90}));
}

TEST(NvencCudaFlatHdr, HevcPrefixSeiNalBytesAndEscaping) {
  const auto m = sample_metadata();
  // min luminance 的 00 00 00 需要防偽位元組 03
  const std::vector<uint8_t> expected_escaped {
    0x00, 0x00, 0x01, 0x4E, 0x01,
    0x89, 0x18,
    0x21, 0x34, 0x9B, 0xAA, 0x19, 0x96, 0x08, 0xFC,
    0x8A, 0x48, 0x39, 0x08, 0x3D, 0x13, 0x40, 0x42,
    0x00, 0x98, 0x96, 0x80, 0x00, 0x00, 0x03, 0x00, 0x32,
    0x90, 0x04,
    0x03, 0xE8, 0x01, 0x90,
    0x80,
  };
  EXPECT_EQ(hevc_prefix_sei_nal(m), expected_escaped);
}

TEST(NvencCudaFlatHdr, HevcCllOmittedWhenZero) {
  auto m = sample_metadata();
  m.max_cll = 0;
  m.max_fall = 0;
  const auto nal = hevc_prefix_sei_nal(m);
  // 只有 137 訊息：payloadType 137 後不應出現 144。
  ASSERT_GT(nal.size(), 32u);
  EXPECT_EQ(nal[5], 137);
  EXPECT_EQ(nal[6], 24);
  // 最後一個位元組是 rbsp_trailing_bits；min luminance 的 00 00 00 會多一個防偽 03。
  EXPECT_EQ(nal.back(), 0x80u);
  EXPECT_EQ(nal.size(), 5u + 2u + 24u + 1u + 1u);
}

TEST(NvencCudaFlatHdr, Av1PayloadAndMetadataObus) {
  auto m = sample_metadata();
  const std::vector<uint8_t> expected_mdcv {
    0xB5, 0x3F, 0x4A, 0xC1,  // R x/y
    0x2B, 0x85, 0xCC, 0x08,  // G x/y
    0x21, 0x89, 0x0B, 0xC7,  // B x/y
    0x50, 0x0D, 0x54, 0x39,  // white point
    0x00, 0x03, 0xE8, 0x00,  // max luminance 1000 * 256
    0x00, 0x00, 0x00, 0x52,  // min luminance 0.005 * 16384
  };
  EXPECT_EQ(av1_hdr_mdcv_payload(m), expected_mdcv);
  EXPECT_EQ(av1_hdr_cll_payload(m), (std::vector<uint8_t> {0x03, 0xE8, 0x01, 0x90}));

  const std::vector<uint8_t> expected_obus {
    0x2A, 0x1A, 0x02,  // OBU_METADATA、size 26、METADATA_TYPE_HDR_MDCV
    0xB5, 0x3F, 0x4A, 0xC1, 0x2B, 0x85, 0xCC, 0x08,
    0x21, 0x89, 0x0B, 0xC7, 0x50, 0x0D, 0x54, 0x39,
    0x00, 0x03, 0xE8, 0x00, 0x00, 0x00, 0x00, 0x52,
    0x80,
    0x2A, 0x06, 0x01,  // OBU_METADATA、size 6、METADATA_TYPE_HDR_CLL
    0x03, 0xE8, 0x01, 0x90, 0x80,
  };
  EXPECT_EQ(av1_metadata_obus(m), expected_obus);

  m.max_cll = 0;
  m.max_fall = 0;
  EXPECT_EQ(av1_metadata_obus(m).size(), 28u);  // 只有 MDCV OBU
}

TEST(NvencCudaFlatHdr, HevcInjectsBeforeFirstVclAndKeepsSuffix) {
  // VPS、SPS、IDR slice、尾端平面向量後綴 SEI（40）。
  std::vector<uint8_t> au {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0xAA,
    0x00, 0x00, 0x01, 0x42, 0x01, 0xBB,
    0x00, 0x00, 0x01, 0x26, 0x01, 0xCC,
    0x00, 0x00, 0x01, 0x50, 0x01, 0xDD,
  };
  const auto original_suffix = std::vector<uint8_t> {0x00, 0x00, 0x01, 0x50, 0x01, 0xDD};
  const auto original_slice = std::vector<uint8_t> {0x00, 0x00, 0x01, 0x26, 0x01, 0xCC};
  const auto m = sample_metadata();
  ASSERT_TRUE(inject_idr_metadata(1, au, m));
  const auto sei = hevc_prefix_sei_nal(m);
  // 開頭兩個 NAL（VPS、SPS）保持原樣，SEI 夾在 SPS 與 slice 之間。
  const size_t slice_start = 13;
  EXPECT_EQ(std::vector<uint8_t>(au.begin(), au.begin() + slice_start), (std::vector<uint8_t> {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0xAA,
    0x00, 0x00, 0x01, 0x42, 0x01, 0xBB,
  }));
  EXPECT_EQ(std::vector<uint8_t>(au.begin() + slice_start, au.begin() + slice_start + sei.size()), sei);
  EXPECT_EQ(std::vector<uint8_t>(au.begin() + slice_start + sei.size(), au.begin() + slice_start + sei.size() + original_slice.size()), original_slice);
  EXPECT_EQ(std::vector<uint8_t>(au.begin() + slice_start + sei.size() + original_slice.size(), au.end()), original_suffix);
}

TEST(NvencCudaFlatHdr, HevcUnrecognizedAuUnchanged) {
  std::vector<uint8_t> au {0x11, 0x22, 0x33, 0x44};
  const auto copy = au;
  EXPECT_FALSE(inject_idr_metadata(1, au, sample_metadata()));
  EXPECT_EQ(au, copy);
}

TEST(NvencCudaFlatHdr, Av1InjectsBeforeFrameKeepsPadding) {
  // TD、SEQ、FRAME，尾端平面向量 OBU_PADDING。
  std::vector<uint8_t> au {
    0x12, 0x00,                    // temporal delimiter
    0x0A, 0x01, 0xAA,              // sequence header
    0x32, 0x03, 0x11, 0x22, 0x33,  // frame
    0x7A, 0x01, 0x44,              // OBU_PADDING
  };
  const auto obus = av1_metadata_obus(sample_metadata());
  ASSERT_TRUE(inject_idr_metadata(2, au, sample_metadata()));
  const std::vector<uint8_t> expected_front {0x12, 0x00, 0x0A, 0x01, 0xAA};
  const std::vector<uint8_t> expected_back {0x32, 0x03, 0x11, 0x22, 0x33, 0x7A, 0x01, 0x44};
  EXPECT_EQ(std::vector<uint8_t>(au.begin(), au.begin() + expected_front.size()), expected_front);
  EXPECT_EQ(std::vector<uint8_t>(au.begin() + expected_front.size(), au.begin() + expected_front.size() + obus.size()), obus);
  EXPECT_EQ(std::vector<uint8_t>(au.begin() + expected_front.size() + obus.size(), au.end()), expected_back);
}

TEST(NvencCudaFlatHdr, Av1UnrecognizedAuUnchanged) {
  std::vector<uint8_t> au {0x12, 0x00, 0x0A, 0x05};  // sequence header 長度超過資料
  const auto copy = au;
  EXPECT_FALSE(inject_idr_metadata(2, au, sample_metadata()));
  EXPECT_EQ(au, copy);
}

TEST(NvencCudaFlatHdr, H264DoesNothing) {
  std::vector<uint8_t> au {0x00, 0x00, 0x01, 0x65, 0x88};
  const auto copy = au;
  EXPECT_FALSE(inject_idr_metadata(0, au, sample_metadata()));
  EXPECT_EQ(au, copy);
}

TEST(NvencCudaFlatHdr, ZeroMasteringDisplayIsNotWritten) {
  nvenc::hdr_metadata::metadata_t m {};
  std::vector<uint8_t> au {0, 0, 0, 1, 0x26, 0x01, 0xAA};
  const auto before = au;
  EXPECT_TRUE(nvenc::hdr_metadata::inject_idr_metadata(1, au, m));
  EXPECT_EQ(au, before);
  m.max_cll = 1000;
  const auto sei = nvenc::hdr_metadata::hevc_prefix_sei_nal(m);
  ASSERT_GT(sei.size(), 5u);
  EXPECT_EQ(sei[5], 144);
}
