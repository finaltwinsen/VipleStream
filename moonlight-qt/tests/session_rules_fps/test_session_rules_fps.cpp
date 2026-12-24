// §FPS-CHANGE：§127「中途改幀率保留精確更新率」的純規則測試（Sunshine/src/session_rules.h）。
// 對應 TODO C 節：59.94／119.88 Hz 螢幕開補幀後停補，X100 要是 11988 而不是 0。
#include "session_rules.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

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

void testTodoScenario() {
  using namespace session_rules;
  // TODO 的實機情境：119.88 Hz 螢幕開補幀（60 fps）後停補，要改收 120 張。
  // 舊的 X100 是 11988，不能清成 0，也不能留成 5994（會讓擷取照 59.94 跑）。
  CHECK(refresh_x100_after_fps_change(120, 60, 5994) == 11988);
  CHECK(refresh_x100_after_fps_change(60, 120, 11988) == 5994);
  // 59.94 調成 60：同一個精確更新率，原值保留。
  CHECK(refresh_x100_after_fps_change(60, 60, 5994) == 5994);
  CHECK(refresh_x100_after_fps_change(120, 120, 11988) == 11988);
  // Android 開場送整數 X100（30 fps 送 3000）：改 60 後清成 0，改回同一個 30 才保留。
  CHECK(refresh_x100_after_fps_change(60, 30, 3000) == 0);
  CHECK(refresh_x100_after_fps_change(30, 30, 3000) == 3000);
  // 29.97 -> 60：2997 * 60 / 30 = 5994。
  CHECK(refresh_x100_after_fps_change(60, 30, 2997) == 5994);
  // 需要四捨五入的倍率：59.94 -> 144 約 143.856 -> 14386（直接截斷會少 1，版面更新率就偏）。
  CHECK(refresh_x100_after_fps_change(144, 60, 5994) == 14386);
  CHECK(refresh_x100_after_fps_change(90, 60, 5994) == 8991);
  CHECK(refresh_x100_after_fps_change(240, 120, 11988) == 23976);
  // 新幀率 0、舊的 X100 0 或與舊幀率對不上：不換算。
  CHECK(refresh_x100_after_fps_change(0, 60, 5994) == 0);
  CHECK(refresh_x100_after_fps_change(60, 30, 0) == 0);
  CHECK(refresh_x100_after_fps_change(60, 30, 12000) == 0);
  CHECK(refresh_x100_after_fps_change(120, 0, 5994) == 0);
  // 1% 容忍內的異常 X100（120 fps 標成 121？不，12000 配 121）不留：寧可回到整數。
  CHECK(refresh_x100_after_fps_change(121, 120, 12000) == 0);
}

void testExhaustiveNtscProperty() {
  using namespace session_rules;
  struct rate_t {
    int fps;
    int x100;
  };
  const rate_t rates[] = {
    {24, 2398}, {30, 2997}, {50, 4995}, {60, 5994}, {90, 8989}, {100, 9990}, {120, 11988}, {144, 14386}, {240, 23976}};
  for (const auto &r : rates) {
    if (!refresh_rate_x100_usable(r.fps, r.x100)) {
      continue;
    }
    for (int new_fps = 24; new_fps <= 240; ++new_fps) {
      const int got = refresh_x100_after_fps_change(new_fps, r.fps, r.x100);
      if ((r.x100 + 50) / 100 == new_fps) {
        CHECK(got == r.x100);
        continue;
      }
      const double ideal = static_cast<double>(r.x100) * static_cast<double>(new_fps) / static_cast<double>(r.fps);
      if (got == 0) {
        // 只有算出來剛好是整數 new_fps*100 才允許清成 0；其他情況 0 代表精確更新率被丟掉。
        CHECK(std::fabs(ideal - new_fps * 100.0) <= 0.5);
      } else {
        CHECK((got + 50) / 100 == new_fps);
        CHECK(got != new_fps * 100);
        CHECK(std::fabs(static_cast<double>(got) - ideal) <= 0.5 + 1e-9);
      }
    }
  }
  // 整數更新率（30 fps 配 X100=3000）改到任何其他整數幀率都要清成 0，不可以留著舊節拍。
  for (int new_fps = 24; new_fps <= 240; ++new_fps) {
    const int got = refresh_x100_after_fps_change(new_fps, 30, 3000);
    CHECK(got == (new_fps == 30 ? 3000 : 0));
  }
}

void testCapturePacingUpdate() {
  using namespace session_rules;
  // Windows 擷取節拍：strict 有值是它優先，只有生效節拍真的不同才要換。
  CHECK(!capture_rate_needs_update(0, 0, 60, 0));
  CHECK(!capture_rate_needs_update(30, 1, 30, 30));
  CHECK(capture_rate_needs_update(30, 1, 30, 60));
  CHECK(capture_rate_needs_update(60000, 1001, 60, 30));
  CHECK(capture_rate_needs_update(60000, 1001, 60, 60));  // NTSC strict 和整數 60 仍是不同節拍
  CHECK(capture_rate_needs_update(0, 0, 30, 60));
  CHECK(!capture_rate_needs_update(0, 0, 60, 60));
  // 改幀率失敗時退回上一個成功幀率：只當新幀率不是已知能用的那一個才退回。
  CHECK(!fps_change_should_fall_back(0, 0, 0, 0));
  CHECK(fps_change_should_fall_back(60, 0, 0, 0));
  CHECK(!fps_change_should_fall_back(60, 0, 60, 0));
  CHECK(fps_change_should_fall_back(120, 0, 60, 0));
  CHECK(fps_change_should_fall_back(60, 0, 60, 5994));
  CHECK(!fps_change_should_fall_back(60, 5994, 60, 5994));
}
}  // namespace

int main() {
  testTodoScenario();
  testExhaustiveNtscProperty();
  testCapturePacingUpdate();
  if (g_failed == 0) {
    std::printf("session_rules_fps: %d checks PASS\n", g_checks);
    return 0;
  }
  std::printf("session_rules_fps: %d/%d checks FAILED\n", g_failed, g_checks);
  return 1;
}
