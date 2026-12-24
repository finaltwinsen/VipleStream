// TODO C 節「要求的解析度沒有時改用同比例的較大模式」與 LD-012 的純規則測試。
// 直接 include 產品標頭 display_mode_pick.h，用假的顯示器模式表。
#include "display_mode_pick.h"

#include <algorithm>
#include <cstdio>
#include <set>
#include <tuple>
#include <vector>

namespace {
int g_failed = 0;
int g_checks = 0;

#define CHECK(cond)                                                   \
  do {                                                                \
    ++g_checks;                                                       \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failed;                                                     \
    }                                                                 \
  } while (0)

using display_mode_pick::entry_t;
using display_mode_pick::fallback_e;
using display_mode_pick::next_fallback;
using display_mode_pick::pick;

std::vector<entry_t> virtual_display_modes() {
  return {
      {1600, 900, 60},  {1366, 768, 60},  {1280, 800, 60},  {1280, 800, 120},
      {1920, 1080, 60}, {1920, 1080, 120}, {1920, 1080, 144}, {2560, 1440, 60},
      {2560, 1440, 120}, {2560, 1440, 144}, {3840, 2160, 60},
  };
}

void testRequested720p() {
  const auto modes = virtual_display_modes();
  // 要求 1280x720@30：表裡沒有 720p，要挑同為 16:9 的較大模式，不是 1366x768。
  auto p = pick(modes, 1280, 720, 30.0);
  CHECK(p.found);
  CHECK(p.resolution_changed);
  CHECK(p.width * 9 == p.height * 16);
  CHECK(p.width >= 1280 && p.height >= 720);
  CHECK(p.width != 1366 || p.height != 768);
  CHECK(p.hz == 60);  // 30 不在表裡，往上找整數倍的 60
  CHECK(p.refresh_changed);

  // 若表裡只有 1366x768 與 1920x1080，同比例較大的 1920x1080 要贏，且不受排列順序影響。
  const std::vector<entry_t> subset {{1366, 768, 60}, {1920, 1080, 60}, {2560, 1440, 60}};
  std::vector<int> order {0, 1, 2};
  std::tuple<unsigned, unsigned, unsigned> first {0, 0, 0};
  bool have_first = false;
  do {
    std::vector<entry_t> permuted;
    for (const int i : order) {
      permuted.push_back(subset[static_cast<size_t>(i)]);
    }
    const auto r = pick(permuted, 1280, 720, 60.0);
    CHECK(r.found && r.width == 1920 && r.height == 1080);
    const auto key = std::make_tuple(r.width, r.height, r.hz);
    if (!have_first) {
      first = key;
      have_first = true;
    }
    CHECK(key == first);
  } while (std::next_permutation(order.begin(), order.end()));

  // 剛好兩倍的 2560x1440 仍可用；超過兩倍的 3840x2160 不為了比例硬放大。
  CHECK(pick({{1366, 768, 60}, {2560, 1440, 60}}, 1280, 720, 60.0).width == 2560);
  CHECK(pick({{1366, 768, 60}, {3840, 2160, 60}}, 1280, 720, 60.0).width == 1366);
}

void testOrderDoesNotChangeChoice() {
  auto modes = virtual_display_modes();
  std::sort(modes.begin(), modes.end(), [](const entry_t &a, const entry_t &b) {
    return std::tie(a.width, a.height, a.hz) < std::tie(b.width, b.height, b.hz);
  });
  const auto base = pick(modes, 1440, 900, 90.0);
  CHECK(base.found && base.width == 1280 && base.height == 800 && base.hz == 120);
  int rotations = 0;
  for (int k = 0; k < 7; ++k) {
    std::rotate(modes.begin(), modes.begin() + 1, modes.end());
    const auto r = pick(modes, 1440, 900, 90.0);
    CHECK(r.found && r.width == base.width && r.height == base.height && r.hz == base.hz);
    ++rotations;
  }
  CHECK(rotations == 7);
}

void testFallbackSequenceTerminatesWithoutRepeats() {
  const auto modes = virtual_display_modes();
  // 模擬套用模式失敗後依 next_fallback 一輪一輪重試（最多 10 次防止無限迴圈）。
  std::vector<entry_t> tried;
  bool topology_done = false;
  int loops = 0;
  int tries = 0;
  while (loops < 10) {
    ++loops;
    const auto f = next_fallback(modes, 1280, 720, 60.0, tried, topology_done);
    if (f.action == fallback_e::topology_only) {
      CHECK(!topology_done);
      topology_done = true;
      continue;
    }
    if (f.action == fallback_e::give_up) {
      break;
    }
    CHECK(f.action == fallback_e::try_mode);
    const entry_t picked {f.width, f.height, f.hz};
    // 提議的模式必須真的在模式表裡，且沒試過同一個組合。
    CHECK(std::any_of(modes.begin(), modes.end(), [&](const entry_t &m) {
      return m.width == picked.width && m.height == picked.height && m.hz == picked.hz;
    }));
    CHECK(std::find_if(tried.begin(), tried.end(), [&](const entry_t &t) {
      return t.width == picked.width && t.height == picked.height && t.hz == picked.hz;
    }) == tried.end());
    tried.push_back(picked);
    ++tries;
  }
  CHECK(loops < 10);
  CHECK(tries <= 3);  // next_fallback 的設計上限是試三個不同模式
  CHECK(topology_done);

  // 已經套過拓撲仍失敗 → give_up。
  const auto done = next_fallback(modes, 1280, 720, 60.0, tried, true, true);
  CHECK(done.action == fallback_e::give_up);
}
}  // namespace

int main() {
  testRequested720p();
  testOrderDoesNotChangeChoice();
  testFallbackSequenceTerminatesWithoutRepeats();
  if (g_failed == 0) {
    std::printf("display_mode_pick_extra: %d checks PASS\n", g_checks);
    return 0;
  }
  std::printf("display_mode_pick_extra: %d/%d checks FAILED\n", g_failed, g_checks);
  return 1;
}
