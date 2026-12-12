/**
 * @file tests/unit/test_vr_xr_ring_policy.cpp
 * @brief Test §VR-XR-RING：runtime 單卡路徑的擷取環尺寸政策（tools/linux_vr/runtime/viple_xr_ring_policy.h）。
 *        驗「新尺寸穩定 30 幀才重建、前 2 次立即、之後每 10 秒最多一次、其餘縮放」，以及尺寸來回跳時重建次數有上限。
 *        純邏輯，不碰 Vulkan；Windows／Linux 都能編。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <cstdint>
#include <vector>

// local imports
#include <tools/linux_vr/runtime/viple_xr_ring_policy.h>

namespace {

  constexpr int64_t kFrameNs = 1000000000ll / 144;  // 144 Hz
  constexpr uint32_t kEyeW = 2160;
  constexpr uint32_t kEyeH = 2160;

  // 模擬擷取端每一幀的呼叫順序：decide → 依動作建環／重建 → note_created／note_rebuilt
  struct sim_t {
    viple_xr::ring_policy_t policy;
    uint32_t ring_w = 0, ring_h = 0;
    uint32_t ring_fmt = 44;  // B8G8R8A8_UNORM
    int64_t now = 0;
    int creations = 0;
    int rebuilds = 0;
    int scales = 0;
    int copies = 0;
    int skips = 0;
    std::vector<int64_t> rebuild_times;

    void frame(uint32_t eye_w, uint32_t eye_h) {
      const uint32_t want_w = eye_w * 2;
      const uint32_t want_h = eye_h;
      const MpRingAction act = policy.decide(ring_w, ring_h, ring_fmt, want_w, want_h, ring_fmt, now, true);
      switch (act) {
        case MpRingAction::Rebuild:
          if (ring_w == 0) {
            creations++;
            policy.note_created(now);
          } else {
            rebuilds++;
            rebuild_times.push_back(now);
            policy.note_rebuilt(now);
          }
          ring_w = want_w;
          ring_h = want_h;
          break;
        case MpRingAction::BlitScale:
          scales++;
          break;
        case MpRingAction::Copy:
          copies++;
          break;
        case MpRingAction::Skip:
          skips++;
          break;
      }
      now += kFrameNs;
    }
  };

}  // namespace

TEST(VrXrRingPolicy, FirstRingIsImmediateAndDoesNotCountAsRebuild) {
  sim_t s;
  s.frame(kEyeW, kEyeH);
  EXPECT_EQ(s.creations, 1);
  EXPECT_EQ(s.rebuilds, 0);
  EXPECT_EQ(s.policy.rebuilds, 0u);
  EXPECT_EQ(s.ring_w, kEyeW * 2);
}

TEST(VrXrRingPolicy, SizeJitterNeverRebuildsTheRing) {
  // 每 7 幀在 100%／94%／88% 之間輪替（跟 layer 的 VIPLE_TEST_RECT_JITTER 一樣）：任何尺寸都撐不到 30 幀
  sim_t s;
  s.frame(kEyeW, kEyeH);
  const uint32_t pcts[3] = {100, 94, 88};
  for (int i = 0; i < 600; i++) {
    const uint32_t p = pcts[(i / 7) % 3];
    s.frame(static_cast<uint32_t>(static_cast<uint64_t>(kEyeW) * p / 100) & ~1u,
      static_cast<uint32_t>(static_cast<uint64_t>(kEyeH) * p / 100) & ~1u);
  }
  EXPECT_EQ(s.creations, 1);
  EXPECT_EQ(s.rebuilds, 0);
  EXPECT_EQ(s.scales + s.copies, 600);  // 100% 的那些幀尺寸與環相同＝原樣複製，其餘縮放
  EXPECT_GT(s.scales, 0);
  EXPECT_GT(s.copies, 0);
}

TEST(VrXrRingPolicy, FirstTwoRebuildsAreImmediateThenCooldownApplies) {
  sim_t s;
  s.frame(kEyeW, kEyeH);  // 建環

  // 縮小並維持 30 幀：第 1 次重建立即
  for (int i = 0; i < 31; i++) s.frame(2000, 2000);
  EXPECT_EQ(s.rebuilds, 1);

  // 再換一個尺寸並維持 30 幀：第 2 次重建也立即（前 2 次不受 10 秒冷卻限制）
  for (int i = 0; i < 31; i++) s.frame(1800, 1800);
  EXPECT_EQ(s.rebuilds, 2);

  // 第 3 次：雖然已穩定 30 幀，但距上次重建不到 10 秒 → 只有縮放，不重建
  for (int i = 0; i < 31; i++) s.frame(1600, 1600);
  EXPECT_EQ(s.rebuilds, 2);
  EXPECT_GT(s.scales, 0);

  // 再等 10 秒、尺寸維持不變（累計穩定幀數持續增加）→ 重建一次
  for (int i = 0; i < 144 * 10; i++) s.frame(1600, 1600);
  EXPECT_EQ(s.rebuilds, 3);
  ASSERT_GE(s.rebuild_times.size(), 3u);
  EXPECT_GE(s.rebuild_times[2] - s.rebuild_times[1], 10000000000ll);
}

TEST(VrXrRingPolicy, RebuildCountIsBoundedWhenSizesKeepSwitching) {
  // 每 45 幀換一次尺寸（每次都穩定超過 30 幀）：1000 幀內最多「前 2 次立即」＋每 10 秒一次
  sim_t s;
  s.frame(kEyeW, kEyeH);
  const uint32_t pcts[3] = {100, 94, 88};
  for (int i = 0; i < 1000; i++) {
    const uint32_t p = pcts[(i / 45) % 3];
    s.frame(static_cast<uint32_t>(static_cast<uint64_t>(kEyeW) * p / 100) & ~1u,
      static_cast<uint32_t>(static_cast<uint64_t>(kEyeH) * p / 100) & ~1u);
  }
  const int64_t span = s.now;
  const int64_t allowed = 2 + span / 10000000000ll;  // 前 2 次立即 + 每 10 秒一次
  EXPECT_LE(s.rebuilds, static_cast<int>(allowed));
  // 沒有這個政策時，每 45 幀就會重建一次（約 22 次）；這裡要明顯少於那個數字
  EXPECT_LT(s.rebuilds, 8);
}
