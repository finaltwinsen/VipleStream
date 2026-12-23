/**
 * @file src/platform/linux/vr_linux_game.h
 * @brief §VR-LINUX-GAME：Linux VR 場次由 Steam 開遊戲、認出遊戲的行程、收場時結束它們。
 *
 * - 開：`steam steam://rungameid/<appid>`（server 自己的環境，繼承圖形工作階段）。server 是 systemd 使用者服務時
 *   經 `systemd-run --user --scope` 開，Steam 這時才第一次啟動的話不會落在 server 的 cgroup 裡、server 重啟時被一起收掉。
 *   不由 server 直接跑 Proton。
 * - 認：Steam 對它開的遊戲整棵行程都設 `SteamAppId=<appid>`（Wine fork 出來、改了名字的行程也一樣），
 *   所以掃 /proc/<pid>/environ，只看自己 uid 的行程。Steam 本身（steam、steamwebhelper 等）一律排除。
 * - 收：先 SIGTERM 遊戲本體（Wine、Proton 腳本等），啟動外殼（Steam 的 reaper、pressure-vessel、bwrap）等它們的子行程
 *   結束後自己會走；遊戲本體走完、只剩 Wine 的服務行程（或寬限期過了還有行程在）就連外殼也 SIGTERM 一次（讓 Steam 照正常流程
 *   收尾），還在的才 SIGKILL。送訊號前用 pidfd 鎖住行程並重新核對 environ 與 uid，
 *   不會打到 PID 被重用的別的行程。只結束掃到的那些 PID，不用 pkill／killall／行程群組。
 *
 * /proc 的根目錄是參數，單元測試用假的目錄樹。不依賴 Boost 與 server 的全域狀態。
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// platform includes
#include <sys/types.h>

namespace platf::linux_vr {

  struct game_proc_t {
    pid_t pid = 0;
    pid_t ppid = 0;
    std::string comm;
    bool supervisor = false;  ///< 啟動外殼（reaper、pressure-vessel…）：第一輪不送 SIGTERM
  };

  /// /proc/<pid>/environ 的內容（以 '\0' 分隔）裡有沒有剛好 `SteamAppId=<appid>` 這一項
  bool environ_has_appid(std::string_view environ_blob, uint32_t appid);
  /// Steam 用戶端本身（絕不可結束）。comm 是 /proc/<pid>/comm（最多 15 字元，可帶結尾換行）
  bool is_steam_client_comm(std::string_view comm);
  /// Steam／pressure-vessel 的啟動外殼
  bool is_launch_supervisor_comm(std::string_view comm);

  /// 掃 proc_root（一般是 "/proc"）：uid 相符、environ 有 SteamAppId=<appid>、不是 Steam 用戶端、不是 self_pid 的行程。
  /// appid 0 一律回空
  std::vector<game_proc_t> find_game_processes(const std::filesystem::path &proc_root, uid_t uid, uint32_t appid, pid_t self_pid);
  /// 同上，取真的 /proc、自己的 uid 與 pid
  std::vector<game_proc_t> find_game_processes(uint32_t appid);
  /// 給 log：「comm(pid) comm(pid) …」，最多 max 筆
  std::string describe_procs(const std::vector<game_proc_t> &procs, size_t max = 8);

  /// §REVIEW-1213 M24：收場要不要結束這款遊戲。開場前就在跑的行程（before，PRECHECK 掃到的）還有任何一個活著＝那是使用者
  /// 自己開的那一份（guard 切換之前就啟動、不會載入我們的 runtime），不替使用者關掉；開場前沒有、或它們都已經不在了才結束。
  inline bool should_stop_game_at_end(const std::vector<game_proc_t> &before, const std::vector<game_proc_t> &now) {
    for (const auto &b : before) {
      for (const auto &n : now) {
        if (n.pid == b.pid) {
          return false;
        }
      }
    }
    return true;
  }

  /// 第一輪送 SIGTERM 的對象：非外殼的行程；全部都是外殼時（遊戲本體已經沒了）就是全部
  std::vector<pid_t> first_round_targets(const std::vector<game_proc_t> &procs);

  /**
   * §REVIEW-1224 P11-6：遊戲本體已經走完，只剩要由外殼收掉的——啟動外殼，加上送過 SIGTERM 的 winedevice.exe。
   * winedevice.exe 是 Wine 的驅動服務行程，不理 SIGTERM；外殼又在等它，所以誰都不會先走：不看這個條件的話，每一場都把
   * 寬限期等滿。遊戲還在存檔時一定還有別的行程在，不成立。
   * 只剩外殼時回 false：外殼的子行程都走了，它們自己馬上會結束，照舊等。只剩 winedevice.exe、沒有外殼可以收它時也回 false。
   * @param termed 已經送過 SIGTERM 的 pid
   */
  inline bool only_wine_services_left(const std::vector<game_proc_t> &procs, const std::vector<pid_t> &termed) {
    bool service = false;
    bool wrapper = false;
    for (const auto &p : procs) {
      if (p.supervisor) {
        wrapper = true;
        continue;
      }
      if (p.comm != "winedevice.exe" || std::find(termed.begin(), termed.end(), p.pid) == termed.end()) {
        return false;
      }
      service = true;
    }
    return service && wrapper;
  }

  /// 上面的條件要連續成立這麼久才算數（掃 /proc 不是同一瞬間的快照，新 fork 的行程可能剛好沒掃到）
  inline constexpr std::chrono::milliseconds k_wine_services_settle {300};

  struct terminate_result_t {
    size_t found = 0;  ///< 開始時掃到幾個
    size_t termed = 0;  ///< 送出 SIGTERM 幾個
    size_t killed = 0;  ///< 送出 SIGKILL 幾個
    std::vector<game_proc_t> remaining;  ///< 最後還在的
    std::chrono::milliseconds elapsed {0};
  };

  /// 結束這款遊戲的行程：SIGTERM → 等到遊戲本體走完（最多 grace）→ 還有剩就 SIGTERM 外殼、再等 min(grace, 3 秒) → 還在的 SIGKILL → 再等
  /// kill_wait。會阻塞呼叫端到結束或逾時（Proton 遊戲：本體結束的時間＋0.3 秒＋外殼收尾約 2 秒）
  terminate_result_t terminate_game(uint32_t appid, std::chrono::milliseconds grace = std::chrono::seconds(5),
    std::chrono::milliseconds kill_wait = std::chrono::seconds(3));

  // ── 開遊戲 ─────────────────────────────────────────────────────────

  /// 有沒有圖形工作階段（WAYLAND_DISPLAY 或 DISPLAY 不是空的）。參數可為 nullptr
  bool has_graphical_session(const char *wayland_display, const char *display);
  /// 在 PATH（冒號分隔；nullptr 或空＝找不到）裡找可執行的 name，回絕對路徑；找不到回空
  std::filesystem::path find_in_path(std::string_view name, const char *path_env);

  struct launch_result_t {
    bool ok = false;
    std::string how;  ///< "systemd-run" 或 "direct"
    std::string detail;  ///< 給 log
  };

  /// 執行 `<steam> <url>`（必要時經 systemd-run）。最多阻塞約 5 秒：Steam 已開著時 steam 會把網址轉給它然後結束，
  /// 看得到結束碼；Steam 這時才啟動的話 5 秒後還在跑，算成功、不再等它
  launch_result_t launch_steam_url(const std::filesystem::path &steam_exe, const std::string &url);

  // ── 等 runtime 逾時的判斷 ───────────────────────────────────────────

  enum class wait_fail_e {
    host_action_required,  ///< 遊戲行程從沒出現：Steam 多半在主機桌面跳了對話框（第一次開的 EULA 等）
    game_exited,  ///< 遊戲起來過、還沒接上 runtime 就結束了
    game_was_running,  ///< 開場前遊戲就開著，它的 runtime 沒有重新接上這一場
    guard_not_switched,  ///< 設定檔沒切換（沒有 VR runtime 安裝、別的 VR runtime 在用），遊戲走的是別的 runtime
    runtime_not_connected,  ///< 遊戲在跑、設定檔也切了，但 runtime 沒連上（原生 Linux 遊戲、容器內載不到 runtime 等）
  };

  /// game_seen＝等待期間看過遊戲行程；running_now＝現在還在；pre_running＝開場前就在跑；guarded＝設定檔有切換
  wait_fail_e classify_wait_failure(bool game_seen, bool running_now, bool pre_running, bool guarded);
  /// 對應的 VIPLE_VR_STATE_CODE_*
  uint16_t wait_failure_code(wait_fail_e f);
  const char *wait_failure_name(wait_fail_e f);

}  // namespace platf::linux_vr
