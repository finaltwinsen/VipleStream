// §VR-UPDATE-WAIT：vr_steam_update.h 的 seed() 往回讀 1 MiB 的邊界與 Steam 重啟行。
#include "src/vr/vr_steam_update.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using vr::steam_update::tracker_t;

static int g_Fail = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
      ++g_Fail;                                                           \
    }                                                                     \
  } while (0)

namespace {
  constexpr uint32_t kApp = 488310;
  constexpr const char *kUpdate =
      "[2026-12-24 18:46:09] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,Update Started,\r\n";
  const std::string kFillerLine = "[2026-12-24 18:46:10] Created download interface of type 'SteamCache'\r\n";

  void append_filler(std::ofstream &f, std::size_t bytes) {
    std::size_t written = 0;
    while (written < bytes) {
      f << kFillerLine;
      written += kFillerLine.size();
    }
  }
}  // namespace

int main() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::path("temp") / "vr_steam_update_seed";
  fs::create_directories(dir);
  const fs::path inside = dir / "inside.txt";
  const fs::path outside = dir / "outside.txt";
  const fs::path restarted = dir / "restarted.txt";

  // 1. 更新行在檔案最後 1 MiB 內：seed 要看到 pending/running/installed
  {
    std::ofstream f(inside, std::ios::binary | std::ios::trunc);
    append_filler(f, 2u * 1024u * 1024u + 700u * 1024u);
    f << kUpdate;
  }
  {
    tracker_t t(kApp);
    t.seed(inside);
    CHECK(t.seen());
    CHECK(t.pending());
    CHECK(t.running());
    CHECK(t.installed());
    CHECK(!t.done());
  }

  // 2. 更新行在最後 1 MiB 之前（後面還有超過 1 MiB 的無關行）：開場不該看到它
  {
    std::ofstream f(outside, std::ios::binary | std::ios::trunc);
    f << kUpdate;
    append_filler(f, 1100u * 1024u);
  }
  {
    tracker_t t(kApp);
    t.seed(outside);
    CHECK(!t.seen());
    CHECK(!t.pending());
    CHECK(!t.running());
    CHECK(!t.installed());
    CHECK(!t.app_running());
  }

  // 3. 大檔尾端：Steam 重啟行要清掉上一個 Steam 留下的 App Running／Update Running，pending 留著
  {
    std::ofstream f(restarted, std::ios::binary | std::ios::trunc);
    append_filler(f, 1500u * 1024u);
    f << "[2026-12-24 18:46:09] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,App Running,\r\n";
    f << "[2026-12-24 18:50:00] Client version: 1797911173\r\n";
  }
  {
    tracker_t t(kApp);
    t.seed(restarted);
    CHECK(t.seen());
    CHECK(t.pending());
    CHECK(t.installed());
    CHECK(!t.running());
    CHECK(!t.app_running());
  }

  std::error_code ec;
  fs::remove_all(dir, ec);

  if (g_Fail != 0) {
    std::printf("FAILED: %d\n", g_Fail);
    return 1;
  }
  std::printf("PASS: Steam update log seed window\n");
  return 0;
}
