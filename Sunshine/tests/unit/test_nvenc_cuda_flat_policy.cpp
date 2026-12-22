/**
 * @file tests/unit/test_nvenc_cuda_flat_policy.cpp
 * @brief Linux 平面串流原生 CUDA NVENC 的選路能力對照（src/nvenc/nvenc_cuda_flat_policy.h）
 */
#include "../tests_common.h"

#include <src/nvenc/nvenc_cuda_flat_policy.h>

using namespace nvenc::cuda_flat;

TEST(NvencCudaFlatPolicy, DefaultRequestUsesNative) {
  const auto d = choose(request_t {}, implementation_caps());
  EXPECT_TRUE(d.native);
  EXPECT_EQ(d.reason, "ok");
}

TEST(NvencCudaFlatPolicy, HdrUsesNativeAndYuv444UsesNativeForH264AndHevc) {
  auto req = request_t {};
  req.hdr = true;
  auto d = choose(req, implementation_caps());
  EXPECT_TRUE(d.native);
  EXPECT_EQ(d.reason, "ok");

  req = {};
  req.yuv444 = true;
  d = choose(req, implementation_caps());
  EXPECT_TRUE(d.native);
  EXPECT_EQ(d.reason, "ok");

  req.video_format = 1;
  EXPECT_TRUE(choose(req, implementation_caps()).native);
}

TEST(NvencCudaFlatPolicy, Av1Yuv444FallsBack) {
  auto req = request_t {};
  req.yuv444 = true;
  req.video_format = 2;
  const auto d = choose(req, implementation_caps());
  EXPECT_FALSE(d.native);
  EXPECT_EQ(d.reason, "yuv444-av1");
}

TEST(NvencCudaFlatPolicy, HdrStillFallsBackWhenCapabilityMissing) {
  auto caps = implementation_caps();
  caps.hdr_metadata = false;
  auto req = request_t {};
  req.hdr = true;
  const auto d = choose(req, caps);
  EXPECT_FALSE(d.native);
  EXPECT_EQ(d.reason, "hdr-metadata");
}

TEST(NvencCudaFlatPolicy, ChecksCodecAndBitDepthPerItem) {
  caps_t caps = implementation_caps();
  caps.codec = {true, true, false};
  auto req = request_t {};
  req.video_format = 2;
  auto d = choose(req, caps);
  EXPECT_FALSE(d.native);
  EXPECT_EQ(d.reason, "codec");

  req.video_format = 0;
  EXPECT_TRUE(choose(req, caps).native);
  caps.bit10 = false;
  req.bit_depth = 10;
  d = choose(req, caps);
  EXPECT_FALSE(d.native);
  EXPECT_EQ(d.reason, "10bit");

  caps.bit10 = true;
  EXPECT_TRUE(choose(req, caps).native);
  req.bit_depth = 12;
  d = choose(req, caps);
  EXPECT_FALSE(d.native);
  EXPECT_EQ(d.reason, "bit-depth");
}

TEST(NvencCudaFlatPolicy, EveryBehaviorHasItsOwnReason) {
  struct case_t {
    void (*set)(request_t &, caps_t &);
    const char *reason;
  };
  const case_t cases[] = {
    {[](request_t &r, caps_t &c) { r.hdr = true; c.hdr_metadata = false; }, "hdr-metadata"},
    {[](request_t &r, caps_t &c) { r.yuv444 = true; c.yuv444 = false; }, "yuv444"},
    {[](request_t &r, caps_t &c) { r.yuv444 = true; r.video_format = 2; c.yuv444_av1 = false; }, "yuv444-av1"},
    {[](request_t &, caps_t &c) { c.conversion = false; }, "conversion"},
    {[](request_t &, caps_t &c) { c.force_idr = false; }, "forced-idr"},
    {[](request_t &, caps_t &c) { c.abr = false; }, "bitrate-reconfigure"},
    {[](request_t &, caps_t &c) { c.fps_change = false; }, "framerate-reconfigure"},
    {[](request_t &, caps_t &c) { c.slices = false; }, "slices"},
    {[](request_t &, caps_t &c) { c.vbv = false; }, "vbv"},
    {[](request_t &, caps_t &c) { c.user_tune = false; }, "nvenc-settings"},
    {[](request_t &, caps_t &c) { c.sei_obu = false; }, "sei-obu"},
    {[](request_t &, caps_t &c) { c.probe = false; }, "probe"},
    {[](request_t &, caps_t &c) { c.resolution_change = false; }, "resolution-change"},
    {[](request_t &r, caps_t &) { r.require_rfi = true; }, "rfi"},
  };
  for (const auto &one : cases) {
    request_t req;
    caps_t caps = implementation_caps();
    if (std::string(one.reason) == "rfi") {
      caps.rfi = false;
    }
    one.set(req, caps);
    const auto d = choose(req, caps);
    EXPECT_FALSE(d.native) << one.reason;
    EXPECT_EQ(d.reason, one.reason);
  }
}

TEST(NvencCudaFlatPolicy, OptionalItemsDoNotBlock) {
  caps_t caps = implementation_caps();
  caps.rfi = false;
  EXPECT_TRUE(choose(request_t {}, caps).native);  // 沒要求 RFI 時不擋

  request_t req = {};
  req.slices = false;
  req.vbv = false;
  req.force_idr = false;
  req.abr = false;
  req.fps_change = false;
  req.user_tune = false;
  req.sei_obu = false;
  req.probe = false;
  req.resolution_change = false;
  caps.slices = caps.vbv = caps.force_idr = caps.abr = caps.fps_change = false;
  caps.user_tune = caps.sei_obu = caps.probe = caps.resolution_change = false;
  EXPECT_TRUE(choose(req, caps).native);
}

TEST(NvencCudaFlatPolicy, Yuv444DeclarationRequiresNativeCaptureGpuCapAndRealProbe) {
  yuv444_declaration_t ok {0, true, true, true};
  EXPECT_TRUE(may_declare_yuv444(ok));

  ok.video_format = 1;
  EXPECT_TRUE(may_declare_yuv444(ok));

  ok.video_format = 2;
  EXPECT_FALSE(may_declare_yuv444(ok));  // AV1 不宣告

  auto d = yuv444_declaration_t {0, true, true, true};
  d.capture_native = false;  // NVFBC、記憶體擷取
  EXPECT_FALSE(may_declare_yuv444(d));

  d = yuv444_declaration_t {0, true, true, true};
  d.gpu_yuv444_encode = false;  // NV_ENC_CAPS_SUPPORT_YUV444_ENCODE 不支援
  EXPECT_FALSE(may_declare_yuv444(d));

  d = yuv444_declaration_t {0, true, true, true};
  d.native_probe_encoded = false;  // 沒真的編出 4:4:4（舊快取不算）
  EXPECT_FALSE(may_declare_yuv444(d));
}
