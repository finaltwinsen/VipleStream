/**
 * @file tests/unit/test_dualgpu_wcread.cpp
 * @brief §WC-READ：串流讀取對任何對齊與長度都要跟 memcpy 逐位元組相同，而且不寫出範圍。
 */
#include "../tests_common.h"

#include "../../tools/linux_vr/dualgpu/viple_layer_wcread.h"

#include <vector>

TEST(DualGpuWcRead, MatchesMemcpyForEveryAlignmentAndLength) {
  std::vector<std::uint8_t> src(4096 + 64);
  for (std::size_t i = 0; i < src.size(); ++i) {
    src[i] = static_cast<std::uint8_t>(i * 131 + (i >> 8) * 7 + 3);
  }
  std::vector<std::uint8_t> dst(src.size() + 64);
  for (std::size_t so = 0; so < 20; ++so) {
    for (std::size_t dof = 0; dof < 3; ++dof) {
      for (std::size_t n : {0u, 1u, 3u, 15u, 16u, 17u, 63u, 64u, 65u, 127u, 200u, 1000u, 4000u}) {
        std::fill(dst.begin(), dst.end(), std::uint8_t {0xEE});
        viple_dual_wc::read(dst.data() + 1 + dof, src.data() + so, n);
        ASSERT_EQ(std::memcmp(dst.data() + 1 + dof, src.data() + so, n), 0) << so << ' ' << dof << ' ' << n;
        ASSERT_EQ(dst[dof], 0xEE);
        ASSERT_EQ(dst[1 + dof + n], 0xEE);
      }
    }
  }
}
