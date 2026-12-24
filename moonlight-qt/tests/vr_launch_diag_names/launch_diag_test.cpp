// §VR-RELAUNCH-DIAG：vr_steam_relaunch.h 的診斷代碼（VM 與 Linux 殘留啟動共用）。
#include "src/vr/vr_steam_relaunch.h"

#include <cstdio>
#include <string>

using namespace vr::steam_relaunch;

static int g_Fail = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
      ++g_Fail;                                                           \
    }                                                                     \
  } while (0)

#define CHECK_STR(got, want)                                              \
  do {                                                                    \
    const std::string g = (got);                                          \
    const std::string w = (want);                                         \
    if (g != w) {                                                         \
      std::printf("FAIL %s:%d: %s -> \"%s\", expected \"%s\"\n",          \
                  __FILE__, __LINE__, #got, g.c_str(), w.c_str());        \
      ++g_Fail;                                                           \
    }                                                                     \
  } while (0)

int main() {
  CHECK_STR(reason_name(reason_e::connected), "connected");
  CHECK_STR(reason_name(reason_e::game_running_no_runtime), "game-running-no-runtime");
  CHECK_STR(reason_name(reason_e::game_exited), "game-exited");
  CHECK_STR(reason_name(reason_e::previous_still_running), "previous-still-running");
  CHECK_STR(reason_name(reason_e::steam_restarted), "steam-restarted");
  CHECK_STR(reason_name(reason_e::host_dialog), "host-dialog");
  CHECK_STR(reason_name(reason_e::game_updating), "game-updating");
  CHECK_STR(reason_name(reason_e::steam_busy), "steam-busy");
  CHECK_STR(reason_name(reason_e::steam_reacted_no_process), "steam-reacted-no-process");
  CHECK_STR(reason_name(reason_e::previous_was_running), "previous-was-running");
  CHECK_STR(reason_name(reason_e::no_steam_reaction), "no-steam-reaction");

  CHECK_STR(track_state_name(0), "none");
  CHECK_STR(track_state_name(1), "pending");
  CHECK_STR(track_state_name(2), "asking");
  CHECK_STR(track_state_name(3), "done");
  CHECK_STR(track_state_name(-1), "unknown");
  CHECK_STR(track_state_name(99), "unknown");

  // 診斷行只留白名單字元；task／dialog／busy 碰到空白或標點就截斷（不可把路徑或換行帶進 log）
  diag_input_t d;
  d.appid = 617290;
  d.elapsed_ms = 46000;
  d.stopped = true;
  d.track_state = 99;
  d.track_task = "ProcessingShaderCache C:\\Games\\Secret Game";
  d.dialog = "ShowEula;rm -rf /home/alice";
  d.busy = std::string(80, 'a');
  const std::string line = format_diag(d);
  CHECK(line.rfind("[VIPLE-VR-LAUNCH-DIAG] appid=617290 why=no-steam-reaction elapsedMs=46000 stopped=1", 0) == 0);
  CHECK(line.find(" track=unknown task=ProcessingShaderCache ") != std::string::npos);
  CHECK(line.find(" dialogSeen=0 dialog=ShowEula ") != std::string::npos);
  CHECK(line.find(" steamBusy=0 busy=" + std::string(64, 'a') + " ") != std::string::npos);
  CHECK(line.find("C:\\") == std::string::npos);
  CHECK(line.find("Secret") == std::string::npos);
  CHECK(line.find("alice") == std::string::npos);
  CHECK(line.find('\n') == std::string::npos);

  if (g_Fail != 0) {
    std::printf("FAILED: %d\n", g_Fail);
    return 1;
  }
  std::printf("PASS: launch diagnostic labels and safe fields\n");
  return 0;
}
