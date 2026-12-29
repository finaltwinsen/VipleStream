/**
 * @file tests/linux_vr/test_proto.cpp
 * @brief 協定大小、版本欄位與既有 viple_xr::InitMsg 的記憶體配置必須一致。
 */
#include "src/platform/linux/vr_linux_capture.h"
#include "tools/linux_vr/common/viple_vr_ipc.h"
#include "viple_xr_proto.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include <unistd.h>  // §REVIEW-1213 M9：getuid

using namespace platf::linux_vr;

static_assert(sizeof(InitMsg) == sizeof(viple_xr::InitMsg), "InitMsg 大小必須跟 runtime 一致");
static_assert(sizeof(FrameMsg) == sizeof(viple_xr::FrameMsg), "FrameMsg 大小必須跟 runtime 一致");
static_assert(sizeof(AckMsg) == sizeof(viple_xr::AckMsg), "AckMsg 大小必須跟 runtime 一致");
static_assert(offsetof(InitMsg, alloc_size) == offsetof(viple_xr::InitMsg, alloc_size), "alloc_size 偏移不一致");
static_assert(offsetof(InitMsg, device_uuid) == offsetof(viple_xr::InitMsg, device_uuid), "device_uuid 偏移不一致");
static_assert(kProtoMagic == viple_xr::kProtoMagic, "magic 必須是 VXR1");

viple_xr::InitMsg sample_init() {
  viple_xr::InitMsg msg {};
  msg.magic = viple_xr::kProtoMagic;
  msg.epoch = 3;
  msg.width = 3840;
  msg.height = 1920;
  msg.eye_width = 1920;
  msg.vk_format = 44;
  msg.pid = 42;
  msg.reserved = 0;
  msg.alloc_size[0] = 11;
  msg.alloc_size[1] = 22;
  msg.alloc_size[2] = 33;
  for (int i = 0; i < 16; ++i) {
    msg.device_uuid[i] = static_cast<uint8_t>(i + 1);
  }
  return msg;
}

TEST(Proto, RuntimeBytesRoundTrip) {
  viple_xr::InitMsg src = sample_init();
  ParsedInit parsed = parse_init_message(&src, sizeof(src));
  EXPECT_TRUE(parsed.ok);
  EXPECT_EQ(parsed.version, 0u);
  EXPECT_EQ(parsed.source, CaptureSource::OpenxrRuntime);
  EXPECT_EQ(parsed.layout, CaptureLayout::Sbs);
  EXPECT_TRUE(parsed.bgr);
  EXPECT_EQ(parsed.msg.epoch, 3u);
  EXPECT_EQ(parsed.msg.alloc_size[2], 33u);
  EXPECT_EQ(parsed.msg.device_uuid[15], 16);
  EXPECT_EQ(parsed.split.left_w, 1920u);
  EXPECT_EQ(parsed.split.right_x, 1920u);
  EXPECT_EQ(parsed.split.right_w, 1920u);
  EXPECT_TRUE(parsed.split.stereo);
  EXPECT_EQ(parsed.split.single_eye, -1);
}

TEST(Proto, VersionZeroIgnoresSourceBits) {
  viple_xr::InitMsg src = sample_init();
  src.reserved = pack_reserved(0, CaptureSource::PresentLayer, CaptureLayout::SeparateEyes, true);
  ParsedInit parsed = parse_init_message(&src, sizeof(src));
  EXPECT_TRUE(parsed.ok);
  EXPECT_EQ(parsed.version, 0u);
  EXPECT_EQ(parsed.source, CaptureSource::OpenxrRuntime);
  EXPECT_EQ(parsed.layout, CaptureLayout::Sbs);
  EXPECT_FALSE(parsed.right_eye);
  EXPECT_EQ(parsed.split.left_w, 1920u);
  EXPECT_EQ(parsed.split.single_eye, -1);
}

TEST(Proto, PresentLayerSbs) {
  viple_xr::InitMsg src = sample_init();
  src.reserved = pack_reserved(1, CaptureSource::PresentLayer, CaptureLayout::Sbs, false);
  ParsedInit parsed = parse_init_message(&src, sizeof(src));
  EXPECT_TRUE(parsed.ok);
  EXPECT_EQ(parsed.version, 1u);
  EXPECT_EQ(parsed.source, CaptureSource::PresentLayer);
  EXPECT_EQ(parsed.layout, CaptureLayout::Sbs);
  EXPECT_TRUE(parsed.source_recognized);
  EXPECT_TRUE(parsed.layout_recognized);
  EXPECT_EQ(parsed.split.left_w, 1920u);
}

TEST(Proto, SeparateRightEye) {
  viple_xr::InitMsg src = sample_init();
  src.width = 1920;
  src.eye_width = 1920;
  src.vk_format = 37;
  src.reserved = pack_reserved(1, CaptureSource::OpenxrRuntime, CaptureLayout::SeparateEyes, true);
  ParsedInit parsed = parse_init_message(&src, sizeof(src));
  EXPECT_TRUE(parsed.ok);
  EXPECT_FALSE(parsed.bgr);
  EXPECT_EQ(parsed.layout, CaptureLayout::SeparateEyes);
  EXPECT_TRUE(parsed.right_eye);
  EXPECT_FALSE(parsed.eyes_swapped);
  EXPECT_EQ(gpu_of_eye(1, parsed.eyes_swapped), 1);
  // 對調的場次：右眼是第一張卡畫的；並排的圖沒有「對調」這回事
  src.reserved |= kReservedSwappedBit;
  parsed = parse_init_message(&src, sizeof(src));
  EXPECT_TRUE(parsed.right_eye);
  EXPECT_TRUE(parsed.eyes_swapped);
  EXPECT_EQ(gpu_of_eye(1, parsed.eyes_swapped), 0);
  EXPECT_EQ(gpu_of_eye(0, parsed.eyes_swapped), 1);
  src.reserved = pack_reserved(1, CaptureSource::OpenxrRuntime, CaptureLayout::Sbs, false) | kReservedSwappedBit;
  EXPECT_FALSE(parse_init_message(&src, sizeof(src)).eyes_swapped);
  src.reserved = pack_reserved(1, CaptureSource::OpenxrRuntime, CaptureLayout::SeparateEyes, true);
  parsed = parse_init_message(&src, sizeof(src));
  EXPECT_EQ(parsed.split.left_w, 0u);
  EXPECT_EQ(parsed.split.right_w, 1920u);
  EXPECT_EQ(parsed.split.single_eye, 1);
  EXPECT_FALSE(parsed.split.stereo);
}

TEST(Proto, UnknownSourceFallsBack) {
  viple_xr::InitMsg src = sample_init();
  src.reserved = pack_reserved(1, static_cast<CaptureSource>(9), static_cast<CaptureLayout>(9), false);
  ParsedInit parsed = parse_init_message(&src, sizeof(src));
  EXPECT_TRUE(parsed.ok);
  EXPECT_EQ(parsed.source, CaptureSource::OpenxrRuntime);
  EXPECT_EQ(parsed.layout, CaptureLayout::Sbs);
  EXPECT_FALSE(parsed.source_recognized);
  EXPECT_FALSE(parsed.layout_recognized);
}

TEST(Proto, RejectsBadInit) {
  EXPECT_FALSE(parse_init_message(nullptr, 72).ok);
  viple_xr::InitMsg src = sample_init();
  EXPECT_FALSE(parse_init_message(&src, 71).ok);
  src.magic = 0;
  EXPECT_FALSE(parse_init_message(&src, sizeof(src)).ok);
  src = sample_init();
  src.eye_width = src.width + 1;
  EXPECT_FALSE(parse_init_message(&src, sizeof(src)).ok);
  src = sample_init();
  src.width = 0;
  EXPECT_FALSE(parse_init_message(&src, sizeof(src)).ok);
}

TEST(Proto, EyeWidthZeroSplitsInHalf) {
  viple_xr::InitMsg src = sample_init();
  src.eye_width = 0;
  ParsedInit parsed = parse_init_message(&src, sizeof(src));
  EXPECT_TRUE(parsed.ok);
  EXPECT_EQ(parsed.split.left_w, 1920u);
  EXPECT_EQ(parsed.split.right_w, 1920u);
}

TEST(Proto, LongerInitKeepsHead) {
  viple_xr::InitMsg src = sample_init();
  src.reserved = pack_reserved(2, CaptureSource::PresentLayer, CaptureLayout::Sbs, false);
  std::vector<uint8_t> bytes(sizeof(src) + 8, 0xab);
  std::memcpy(bytes.data(), &src, sizeof(src));
  ParsedInit parsed = parse_init_message(bytes.data(), bytes.size());
  EXPECT_TRUE(parsed.ok);
  EXPECT_EQ(parsed.version, 2u);
  EXPECT_EQ(parsed.source, CaptureSource::PresentLayer);
  EXPECT_EQ(parsed.msg.width, 3840u);
}

TEST(Proto, FrameMustBeExact) {
  FrameMsg frame {};
  frame.tick = 7;
  frame.epoch = 3;
  frame.slot = 1;
  EXPECT_FALSE(parse_frame_message(nullptr, 40).ok);
  EXPECT_FALSE(parse_frame_message(&frame, 39).ok);
  EXPECT_FALSE(parse_frame_message(&frame, 41).ok);
  ParsedFrame parsed = parse_frame_message(&frame, sizeof(frame));
  EXPECT_TRUE(parsed.ok);
  EXPECT_EQ(parsed.msg.tick, 7u);
  EXPECT_EQ(parsed.msg.slot, 1u);
}

TEST(Proto, DefaultSocketFollowsXdg) {
  const char *old = std::getenv("XDG_RUNTIME_DIR");
  std::string saved = old != nullptr ? old : "";
  const bool had = old != nullptr;
  const std::string xdg = (std::filesystem::temp_directory_path() / "b6-xdg").string();
  ASSERT_EQ(::setenv("XDG_RUNTIME_DIR", xdg.c_str(), 1), 0);
  EXPECT_EQ(default_capture_socket_path(), xdg + "/viple-vr/capture.sock");
  // §REVIEW-1224 S4-7：layer 的路徑式連線要連到 server 聽的那一個
  EXPECT_EQ(viple_vr_ipc::runtime_socket_dir(std::getenv("XDG_RUNTIME_DIR"), ::getuid()) + "/capture.sock", default_capture_socket_path());
  ASSERT_EQ(::unsetenv("XDG_RUNTIME_DIR"), 0);
  // §REVIEW-1213 M9：沒有 XDG_RUNTIME_DIR 時是每個 uid 一個目錄
  EXPECT_EQ(default_capture_socket_path(), "/tmp/viple-vr-" + std::to_string((unsigned long) ::getuid()) + "/capture.sock");
  EXPECT_EQ(viple_vr_ipc::runtime_socket_dir(nullptr, ::getuid()) + "/capture.sock", default_capture_socket_path());
  EXPECT_EQ(viple_vr_ipc::runtime_socket_dir("", 7), "/tmp/viple-vr-7");
  if (had) {
    ASSERT_EQ(::setenv("XDG_RUNTIME_DIR", saved.c_str(), 1), 0);
  }
}
