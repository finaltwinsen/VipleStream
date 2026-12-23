/**
 * @file tests/unit/test_compositor_gpu.cpp
 * @brief PipeWire 擷取：合成器的 dmabuf 能不能直接匯入 CUDA。
 */
#include "../tests_common.h"

#include <src/platform/linux/compositor_gpu.h>

using compositor_gpu::cuda_can_import;

// 桌機沒關 Intel 內顯、合成器跑在 NVIDIA 上：直接匯入（原本被當成混合系統）
TEST(CompositorGpu, IntelPresentButCompositorOnNvidia) {
  EXPECT_TRUE(cuda_can_import("NVIDIA", "", true));
}

TEST(CompositorGpu, NvidiaOnly) {
  EXPECT_TRUE(cuda_can_import("NVIDIA", "", false));
  EXPECT_TRUE(cuda_can_import("NVIDIA", "1", false));
}

// 筆電：合成器在內顯上，EGL 落到 Mesa
TEST(CompositorGpu, CompositorOnIntegratedGpu) {
  EXPECT_FALSE(cuda_can_import("Mesa Project", "", true));
  EXPECT_FALSE(cuda_can_import("Mesa Project", "", false));
  EXPECT_FALSE(cuda_can_import("", "", false));
}

// 全域開了 PRIME offload：EGL 一律自稱 NVIDIA，有 Intel 內顯時不可信
TEST(CompositorGpu, PrimeOffloadHidesTheRealGpu) {
  EXPECT_FALSE(cuda_can_import("NVIDIA", "1", true));
  EXPECT_TRUE(cuda_can_import("NVIDIA", "0", true));
}
