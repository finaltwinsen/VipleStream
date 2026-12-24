// §VR-XR-RING：viple_xr_ring_policy.h 的待定尺寸在回到目前尺寸時要歸零，
// 否則前一次差一點滿 30 幀的尺寸會在下次出現時立刻重建。
#include "viple_xr_ring_policy.h"

#include <cstdint>
#include <cstdio>

static int g_Fail = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
      ++g_Fail;                                                           \
    }                                                                     \
  } while (0)

int main() {
  constexpr int64_t kFrameNs = 6944444;  // 144 Hz
  const uint32_t fmt = 44;
  viple_xr::ring_policy_t p;
  int64_t now = 1000000000;

  CHECK(p.decide(0, 0, 0, 200, 200, fmt, now, true) == MpRingAction::Rebuild);
  p.note_created(now);
  CHECK(p.pend_stable == 0 && p.pend_w == 0);

  // 新尺寸 180x180 連續 29 幀：還不到 30 幀，只縮放，待定計數是 29
  for (int i = 0; i < 29; ++i) {
    now += kFrameNs;
    CHECK(p.decide(200, 200, fmt, 180, 180, fmt, now, true) == MpRingAction::BlitScale);
  }
  CHECK(p.pend_stable == 29);
  CHECK(p.pend_w == 180 && p.pend_h == 180);

  // 回到目前環尺寸 200x200：Copy 並把待定尺寸歸零
  now += kFrameNs;
  CHECK(p.decide(200, 200, fmt, 200, 200, fmt, now, true) == MpRingAction::Copy);
  CHECK(p.pend_stable == 0 && p.pend_w == 0 && p.pend_h == 0);

  // 180x180 再次出現：要重新數 30 幀，前兩幀仍是縮放而不是立刻重建
  for (int i = 0; i < 2; ++i) {
    now += kFrameNs;
    CHECK(p.decide(200, 200, fmt, 180, 180, fmt, now, true) == MpRingAction::BlitScale);
  }
  CHECK(p.rebuilds == 0u);

  // 再連續到第 30 幀才重建
  for (int i = 2; i < 29; ++i) {
    now += kFrameNs;
    CHECK(p.decide(200, 200, fmt, 180, 180, fmt, now, true) == MpRingAction::BlitScale);
  }
  now += kFrameNs;
  CHECK(p.decide(200, 200, fmt, 180, 180, fmt, now, true) == MpRingAction::Rebuild);
  p.note_rebuilt(now);
  CHECK(p.rebuilds == 1u && p.pend_stable == 0);

  if (g_Fail != 0) {
    std::printf("FAILED: %d\n", g_Fail);
    return 1;
  }
  std::printf("PASS: ring pending reset on copy\n");
  return 0;
}
