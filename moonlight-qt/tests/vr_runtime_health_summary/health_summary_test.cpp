// §VR-RUNTIME-HEALTH：vr_runtime_health.h 的 monitor_t 摘要欄位（10 秒 log 用）。
#include "src/vr/vr_runtime_health.h"

#include <cstdint>
#include <cstdio>

using namespace vr::runtime_health;

static int g_Fail = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
      ++g_Fail;                                                           \
    }                                                                     \
  } while (0)

int main() {
  constexpr int64_t ms = 1'000'000;
  const int64_t t0 = 1000 * ms;

  monitor_t m;
  m.configure(true, 120, vr::capture::overload_mode_e::late, t0);
  CHECK(m.margin_ns() == 5 * ms);  // first_wait_ns(120) = clamp(700/120, 2, 6) = 5 ms

  // 左 3／右 5：較慢的是右眼
  m.on_image(3 * ms, 5 * ms, 1, t0 + 1 * ms);
  // 左 7／右 4：較慢的是左眼
  m.on_image(7 * ms, 4 * ms, 2, t0 + 2 * ms);
  // 只有單一影像（右眼 -1）：較慢的是左眼
  m.on_image(2 * ms, -1, 3, t0 + 3 * ms);
  // 兩個時間都沒有：計入 images 與 no_time，不算 worst
  m.on_image(-1, -1, 4, t0 + 4 * ms);
  // 等不到另一隻眼而退回 5 張；0 張呼叫不影響
  m.on_lost(5, 5, t0 + 5 * ms);
  m.on_lost(0, 6, t0 + 6 * ms);

  const monitor_t::summary_t s = m.take_summary();
  CHECK(s.images == 4);
  CHECK(s.no_time == 1);
  CHECK(s.lost == 5);
  CHECK(s.worst[0] == 2);  // 第二、三張
  CHECK(s.worst[1] == 1);  // 第一張
  CHECK(s.wait_max_ns == 7 * ms);
  // 有時間的 3 張：(5 + 7 + 2) ms / 3 = 4.666666 ms
  CHECK(s.wait_avg_ns == 14000000 / 3);

  // 取走後歸零
  const monitor_t::summary_t z = m.take_summary();
  CHECK(z.images == 0);
  CHECK(z.no_time == 0);
  CHECK(z.lost == 0);
  CHECK(z.worst[0] == 0 && z.worst[1] == 0);
  CHECK(z.wait_avg_ns == 0 && z.wait_max_ns == 0);

  if (g_Fail != 0) {
    std::printf("FAILED: %d\n", g_Fail);
    return 1;
  }
  std::printf("PASS: runtime health summary\n");
  return 0;
}
