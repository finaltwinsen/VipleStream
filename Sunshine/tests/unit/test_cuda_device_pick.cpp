/**
 * @file tests/unit/test_cuda_device_pick.cpp
 * @brief §CUDA-CAPTURE-GPU：GL→CUDA 編碼裝置跟著擷取的那張卡。
 */
#include "../tests_common.h"

#include <src/platform/linux/cuda_device_pick.h>

using cuda_pick::cuda_dev_t;
using cuda_pick::k_none;
using cuda_pick::pick_index;

namespace {
  constexpr std::uint64_t card1 = 0xe201;   // 226:1
  constexpr std::uint64_t card2 = 0xe202;   // 226:2
  constexpr std::uint64_t render1 = 0xe280;  // 226:128
}

// 12-20 重現的那台：螢幕接第二張卡（card1），CUDA 第 0 個是另一張（card2）
TEST(CudaDevicePick, FollowsTheCaptureCard) {
  const std::vector<cuda_dev_t> devs {{0, card2}, {1, card1}};
  EXPECT_EQ(pick_index(card1, devs), 1);
  EXPECT_EQ(pick_index(card2, devs), 0);
}

// 擷取沒有回報節點（虛擬螢幕、portal、wlroots）＝照舊第 0 個
TEST(CudaDevicePick, NoCaptureHintKeepsDeviceZero) {
  const std::vector<cuda_dev_t> devs {{0, card2}, {1, card1}};
  EXPECT_EQ(pick_index(k_none, devs), 0);
}

// 擷取的卡不是 CUDA 裝置（內顯接螢幕、NVIDIA 只編碼）＝照舊第 0 個
TEST(CudaDevicePick, CaptureCardIsNotACudaDevice) {
  const std::vector<cuda_dev_t> devs {{0, card2}};
  EXPECT_EQ(pick_index(card1, devs), 0);
}

// 查不到 DRM 節點的裝置不會被 k_none 對上
TEST(CudaDevicePick, UnknownNodesNeverMatch) {
  const std::vector<cuda_dev_t> devs {{0, k_none}, {1, k_none}};
  EXPECT_EQ(pick_index(card1, devs), 0);
  EXPECT_EQ(pick_index(k_none, devs), 0);
}

// 擷取回報的是 render node 也對得上
TEST(CudaDevicePick, MatchesTheRenderNodeToo) {
  const std::vector<cuda_dev_t> devs {{0, card2, 0xe281}, {1, card1, render1}};
  EXPECT_EQ(pick_index(render1, devs), 1);
}

TEST(CudaDevicePick, SingleCardAndEmptyList) {
  EXPECT_EQ(pick_index(card1, {{0, card1}}), 0);
  EXPECT_EQ(pick_index(card1, {}), 0);
}
