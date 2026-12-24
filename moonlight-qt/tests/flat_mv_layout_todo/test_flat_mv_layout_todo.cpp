// TODO C 節「主機自己加黑邊時協力補幀的向量對不齊（§FLAT-MV-LAYOUT）」的補格與轉正測試。
// 重點案例：Windows 主機擷取 1920x1200、編碼輸出 1600x1500 時，主機端要把上下黑邊補成零向量格。
#include "flat_mv_layout.h"

#include <cstdint>
#include <cstdio>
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

using namespace flat_mv_layout;

void testLetterbox1920x1200To1600x1500() {
  // 擷取 1920x1200（1600x1000 等比縮放後上下各留 250 px 黑邊），向量格 120x75、每格 16 px。
  // scalar = min(1600/1920, 1500/1200) = 0.833333；enc_h / scalar = 1800，
  // off_y = (1800 - 1200) / 2 = 300 px；300 / 16 = 18.75 → 四捨五入補 19 格。
  const auto l = plan(1920, 1200, 120, 75, 16, 1600, 1500, 0);
  CHECK(l.rotation == 0);
  CHECK(l.pad_x == 0);
  CHECK(l.pad_y == 19);
  CHECK(l.grid_w == 120);
  CHECK(l.grid_h == 75 + 2 * 19);
  CHECK(l.src_w == 1920);
  CHECK(l.src_h == 1200 + 2 * 19 * 16);
  CHECK(!l.identity());

  // apply()：真實向量落在中間，上下補出來的格子必須是 (0, 0)。
  constexpr int gw = 120;
  constexpr int gh = 75;
  std::vector<std::int16_t> qx(gw * gh), qy(gw * gh);
  for (int y = 0; y < gh; ++y) {
    for (int x = 0; x < gw; ++x) {
      qx[static_cast<std::size_t>(y * gw + x)] = static_cast<std::int16_t>(x + 1);
      qy[static_cast<std::size_t>(y * gw + x)] = static_cast<std::int16_t>(-(y + 1));
    }
  }
  std::vector<std::int16_t> ox, oy;
  apply(l, qx.data(), qy.data(), gw, gh, ox, oy);
  CHECK(ox.size() == static_cast<std::size_t>(l.grid_w * l.grid_h));
  CHECK(oy.size() == static_cast<std::size_t>(l.grid_w * l.grid_h));
  if (ox.size() == static_cast<std::size_t>(l.grid_w * l.grid_h)) {
    for (int y = 0; y < l.grid_h; ++y) {
      for (int x = 0; x < l.grid_w; ++x) {
        const std::size_t di = static_cast<std::size_t>(y * l.grid_w + x);
        if (y < l.pad_y || y >= l.pad_y + gh) {
          CHECK(ox[di] == 0 && oy[di] == 0);
        } else {
          const int sy = y - l.pad_y;
          const std::size_t si = static_cast<std::size_t>(sy * gw + x);
          CHECK(ox[di] == qx[si] && oy[di] == qy[si]);
        }
      }
    }
  }
}

void testPaddingNeverExceedsEncodedImage() {
  // 對幾種常見比例掃過：補完的來源尺寸換算回編碼解析度後，不可超過編碼高度／寬度太多（半格以內）。
  struct case_t {
    int sw, sh, gw, gh, cell, ew, eh;
  };
  const case_t cases[] = {
    {1920, 1200, 120, 75, 16, 1600, 1500},
    {1920, 1080, 120, 68, 16, 1920, 1200},
    {2560, 1600, 160, 100, 16, 1920, 1080},
    {3440, 1440, 215, 90, 16, 1920, 1080},
  };
  for (const auto &c : cases) {
    const auto l = plan(c.sw, c.sh, c.gw, c.gh, c.cell, c.ew, c.eh, 0);
    CHECK(l.pad_x >= 0 && l.pad_y >= 0);
    const double sx = static_cast<double>(l.src_w) * c.eh / static_cast<double>(l.src_h) / c.ew;
    if (!l.identity()) {
      CHECK(sx > 0.98 && sx < 1.02);
    }
  }
}

void testRotationKeepsSourceReadable() {
  // 四種旋轉都要保持網格完整大小，且向量不會超出標頭來源尺寸。
  for (int rot = 0; rot <= 3; ++rot) {
    const auto l = plan(1920, 1080, 120, 68, 16, 1920, 1200, rot);
    CHECK(l.rotation == rot);
    CHECK(l.grid_w > 0 && l.grid_h > 0);
    const int base_w = (rot == 1 || rot == 3) ? 68 : 120;
    const int base_h = (rot == 1 || rot == 3) ? 120 : 68;
    CHECK(l.grid_w >= base_w && l.grid_h >= base_h);
    CHECK(l.pad_x == (l.grid_w - base_w) / 2);
    CHECK(l.pad_y == (l.grid_h - base_h) / 2);
    // 不合法尺寸：不要算補格，也不要回負數。
    const auto bad = plan(0, 1080, 120, 68, 16, 1920, 1200, rot);
    CHECK(bad.pad_x == 0 && bad.pad_y == 0);
  }
}
}  // namespace

int main() {
  testLetterbox1920x1200To1600x1500();
  testPaddingNeverExceedsEncodedImage();
  testRotationKeepsSourceReadable();
  if (g_failed == 0) {
    std::printf("flat_mv_layout_todo: %d checks PASS\n", g_checks);
    return 0;
  }
  std::printf("flat_mv_layout_todo: %d/%d checks FAILED\n", g_failed, g_checks);
  return 1;
}
