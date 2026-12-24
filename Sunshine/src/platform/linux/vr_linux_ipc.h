/**
 * @file src/platform/linux/vr_linux_ipc.h
 * @brief §VR-IPC：給遊戲行程（OpenXR runtime、雙卡 layer）連的 abstract 控制 socket，與三個共享 memfd。
 *
 * 協定在 tools/linux_vr/common/viple_vr_ipc.h（runtime、layer 共用同一份）。這裡是 server 端：
 *   - ipc_region()：tracking／stamp／haptic 三個 memfd（4096 bytes、封住縮放），整個 server 行程只建一次；
 *     linux_vr_pose.cpp 除了原本 $XDG_RUNTIME_DIR/viple-vr 的檔案之外也讀寫這三塊（舊的路徑式 runtime 照常可用）。
 *   - ipc_arm()／ipc_disarm()：VR 場次 ACTIVE 期間聽 "viplestream-vr-<uid>"，收到 Hello 就回這一場的參數＋三個 memfd。
 *     只在場次期間聽：同一個帳號同時跑兩個 server（常駐的與測試用的）時，名稱歸正在跑場次的那一個。
 *   - ControlServer：不碰全域狀態的本體，單元測試直接打。
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <string>

// platform includes
#if !defined(_WIN32)
  #include <sys/types.h>
#endif

// local includes
#include "tools/linux_vr/common/viple_vr_ipc.h"

// §VR-WIN-RUNTIME（異色瞳 Windows M1）：Windows 的實作在 src/platform/windows/vr_win_ipc.cpp（named pipe＋CreateFileMapping，
// 傳輸是 tools/linux_vr/common/viple_vr_ipc_win32.h），宣告共用這一份；平台不同的幾項用 #if 分開。
// 名稱：控制 \\.\pipe\viplestream-vr-<遊戲所在的工作階段>、擷取同名加 -cap；server 以 SYSTEM 跑，遊戲在主控台使用者的工作階段，
// 兩條 pipe 都只收「那個工作階段、那個使用者」的連線（listen_pipe 的 expect_user_sid／expect_session）。

namespace platf::linux_vr {

  /// 一場的參數（server 下發給 runtime／layer）
  struct ipc_session_t {
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    uint32_t hz_milli = 0;
    viple_vr_ipc::LayerMode layer_mode = viple_vr_ipc::LayerMode::Off;
    bool layer_capture = false;  ///< layer 分眼成立時由 layer 擷取
    bool wait_capture = false;  ///< §VR-CAP-WAIT：xrWaitFrame 等第 k−2 幀的擷取 fence
    /// 這一場的遊戲（0＝不限定）。不是 0 時，Hello 的 SteamAppId 對不上的 layer 一律拿到 Off（場次期間 implicit layer
    /// 也會載進使用者別的 Vulkan 程式）
    uint32_t steam_appid = 0;
    /// layer_mode 不是 Off 時下發給 layer 的設定（KEY=VALUE，vr/vr_dualgpu_profiles.h）；空＝不送
    std::string layer_profile;
  };

  /// 共享區在 server 這邊的 handle 型別（make_reply 用）：Linux 是 memfd、Windows 是 CreateFileMapping 的 HANDLE
#if defined(_WIN32)
  using region_handle_t = viple_vr_ipc::PlatformHandle;
#else
  using region_handle_t = int;
#endif

  /// 三個共享區之一的對映（server 端讀寫用）。建不出來回 nullptr（之後每次呼叫都會再試）。
  void *ipc_region(uint32_t region);
#if !defined(_WIN32)
  /// 同上的 fd（給 SCM_RIGHTS），沒有回 -1
  int ipc_region_fd(uint32_t region);

  /// 建一個 4096 bytes 的 memfd、對映成可讀寫、封住 SHRINK／GROW／SEAL；read_only 時另加 F_SEAL_FUTURE_WRITE
  /// （tracking 區只准 runtime 唯讀對映）。失敗回 -1（*ptr 不動）。單元測試也用。
  int make_region_memfd(const char *name, void **ptr, bool read_only = false);
#else
  /// 同上的 HANDLE（server 複製進 runtime 行程用），沒有回 nullptr
  region_handle_t ipc_region_handle(uint32_t region);

  /// 遊戲所在的工作階段與它的使用者 SID：主控台工作階段（WTSGetActiveConsoleSessionId，跟 vr_platform_win.cpp 的
  /// console_user 同一個來源）。server 不是 SYSTEM（開發時以使用者身分跑）而且自己就在主控台工作階段時，用自己的 SID。
  /// 拿不到（沒有人登入）回 false，*why 放原因
  bool ipc_game_identity(std::wstring *user_sid, uint32_t *session_id, std::string *why);

  /// 這一場遊戲的 runtime 連線還在幾條（送過 Hello、連線沒斷；Wine 輔助程式不算）。沒有 arm＝0
  int ipc_live_runtimes();

  /// 結束這一場遊戲送過 Hello 的行程（SteamAppId 完全相符、不是 0 的才算；握著接上時開的行程 handle，不靠 pid：pid 可能已被別的程式重用）。
  /// 回傳結束了幾個；*detail 放每一個的結果（log 用）
  int ipc_terminate_runtimes(std::string *detail);
#endif

  /// 擷取 socket 的 abstract 名稱（"viplestream-vr-<uid>-cap"）；Windows 是擷取 pipe 的名稱（"viplestream-vr-<工作階段>-cap"）
  std::string ipc_capture_name();

  void ipc_arm(const ipc_session_t &session);
  void ipc_disarm();
  /// §VR-LINUX-GAME：控制 socket 現在有沒有在聽（ipc_arm 綁不到名稱時是 false：同帳號的另一個 server 正在場次中）
  bool ipc_armed();
  /// §VR-LINUX-GAME：這一次 arm 以來，有幾個屬於這一場遊戲的 runtime 送了 Hello、拿到參數（沒有 arm＝0）；
  /// *last_pid 放最後一個的 pid（可為 nullptr）
  uint64_t ipc_runtime_hellos(uint32_t *last_pid = nullptr);

  /// §VR-DUALGPU B5：這一場的遊戲裡的 layer 回報「中途停分眼」
  struct layer_degraded_t {
    uint32_t pid = 0;
    uint32_t reason = 0;  ///< viple_vr_ipc::DegradeReason
    std::string detail;
  };

  /// 這一次 arm 以來收到幾則屬於這一場遊戲的 DualDegraded（沒有 arm＝0）；*last 放最後一則（可為 nullptr）
  uint64_t ipc_layer_degraded(layer_degraded_t *last = nullptr);

  /// §DUAL-VERIFY：layer 核對一次「兩張卡各畫一份右眼」的結果（viple_vr_ipc::LayerState::VerifyResult）
  struct layer_verify_t {
    uint32_t pid = 0;
    uint32_t outcome = 0;  ///< viple_vr_ipc::VerifyOutcome
    uint32_t worst_block = 0;  ///< 最不一樣那一塊的平均差（0～255）
    uint32_t bad_permille = 0;  ///< 不一樣的塊佔全部的千分比
    uint32_t frames = 0;  ///< 這次核對用了幾幀
    std::string detail;
  };

  /// 這一次 arm 以來收到幾則這一場遊戲的 VerifyResult（沒有 arm＝0；舊 layer 不送）；*last 放最後一則（可為 nullptr）
  uint64_t ipc_layer_verify(layer_verify_t *last = nullptr);

  /// §DUAL-BFAIL／§DUAL-VERIFY：送一個命令給這一場遊戲的 layer（任何執行緒都可以叫；只排進佇列，不等、不阻塞，由控制連線的執行緒送）。
  /// 回傳序號（1 起）；0＝沒有 arm 或佇列滿了，沒有排進去。送的當下沒有這一場遊戲的 layer 連著就丟掉、記一行 log
  /// （之後才連上的 layer 不補送，要的話再送一次）。layer 每個擷取幀才讀一次：遊戲停在載入畫面、沒有交幀時，命令留在連線的緩衝裡，
  /// 等下一個擷取幀才執行；已經連上、還沒開始分眼的也一樣，在第一個擷取幀執行。
  /// StopSplit 的結果看 ipc_layer_degraded()、VerifyNow 的看 ipc_layer_verify()；舊 layer 收到不會有反應
  uint32_t ipc_send_layer_command(viple_vr_ipc::LayerCmd cmd, viple_vr_ipc::DegradeReason reason = viple_vr_ipc::DegradeReason::Unknown,
    const std::string &detail = {});

  /// §VR-COMPAT：layer 每個 MP-STAT 視窗（約 5 秒）報的分眼統計（viple_vr_ipc::LayerState::SplitStats）
  struct layer_split_t {
    uint32_t split_permille = 0;  ///< 分到單眼的 draw 佔全部的千分比
    uint32_t one_gpu_permille = 0;  ///< 只送一張卡的 draw 佔全部的千分比
    uint32_t draws_per_frame = 0;
    std::string detail;
  };

  /// 這一次 arm 以來收到幾則這一場遊戲的 SplitStats（沒有 arm＝0；舊 layer 不送）；*last 放最後一則
  uint64_t ipc_layer_split(layer_split_t *last = nullptr);

#if !defined(_WIN32)
  /// §VR-CAP-RETRY：場次事件（收場或換場）用的世代號。開擷取失敗要重試時先記下它，
  /// 等待期間世代變了（ipc_arm／ipc_disarm）就代表這一場已經不是原來那一場，立刻放棄重試。
  /// 目前只有 Linux 的擷取 socket／雙卡編碼器重試在用；Windows 的收場由各層自己的 stop 標記處理。
  uint64_t ipc_session_epoch();
  /// 等到世代號不等於 epoch 或逾時；回 true＝場次已收場／換場。
  bool ipc_wait_session_change(uint64_t epoch, std::chrono::milliseconds timeout);
#endif

  /// §VR-DUALGPU B5：雙卡擷取的每一眼最近一次收到幀的時刻（擷取端呼叫；eye 0／1）。給「第二條擷取連線 2 秒沒有幀」的後備判斷
  void note_capture_frame(int eye);
  /// 多久沒收到這一眼的幀（毫秒）；reset 之後還沒收到過回 -1
  int64_t capture_frame_age_ms(int eye);
  /// reset 之後第一幀到最近一幀隔了多久（毫秒）：這一眼已經穩定送了多久；還沒收到過回 -1
  int64_t capture_streamed_ms(int eye);
  void reset_capture_frames();

  /// §VR-COMPAT：記錄雙卡擷取配對模式（DualMode::Pair）下兩眼各自的 GPU device UUID（16 位元組）。
  /// 供過熱檢查（dual_overheat）以 UUID 精確對應右眼所在的第二張卡。
  void note_capture_eye_uuid(int eye, const uint8_t uuid[16]);
  bool capture_first_gpu_uuid(uint8_t out[16]);
  bool capture_second_gpu_uuid(uint8_t out[16]);

  /// §VR-COMPAT：擷取 server 收下的每一張幀（任何模式：單卡並排、一卡一眼的兩條連線都算；擷取 server 呼叫）。
  /// 相容性階梯的「runtime 接上之後有沒有幀」判斷用（vr/vr_compat_health.h）
  void note_capture_any();
  /// reset 之後第一張到最近一張隔多久（毫秒）；還沒收到過回 -1
  int64_t capture_any_streamed_ms();
  /// 任何一眼最近一次收到幀距今多久（毫秒）；reset 之後還沒收到過回 -1
  int64_t capture_any_frame_age_ms();
  void reset_capture_any();

  /// §VR-COMPAT-LOGDROP：runtime／雙卡路徑真正推給編碼端的擷取幀（每次推一幀算 1，雙卡配對後也只算 1；
  /// 由 display_linux_vr.cpp 在單卡 on_frame 與雙卡 dual_push 呼叫）。與 capture_any 共用 reset_capture_any()。
  void note_capture_pushed();
  struct capture_pushed_stats_t {
    uint64_t frames = 0;
    int64_t span_ms = -1;
  };
  capture_pushed_stats_t capture_pushed_stats();

  class ControlServer {
  public:
    struct Options {
      std::string name;  ///< abstract 名稱（不含開頭 '\0'）；Windows：pipe 名稱（不含 \\.\pipe\）
#if defined(_WIN32)
      std::wstring user_sid;  ///< 只接受這個使用者（另外也接受 server 自己）的連線
      uint32_t session_id = 0;  ///< 只接受這個工作階段的連線（viple_vr_ipc::kAnySession＝不核對，只給開發工具）
      region_handle_t region_fd[viple_vr_ipc::kRegionCount] = {nullptr, nullptr, nullptr};  ///< 呼叫端擁有；server 只拿來複製給 runtime
#else
      uid_t uid = 0;  ///< 只接受這個 uid 的連線
      int region_fd[viple_vr_ipc::kRegionCount] = {-1, -1, -1};  ///< 呼叫端擁有；server 只拿來送（不 close）
#endif
      std::string capture_name;  ///< 寫進 Session.capture_name
      int hello_timeout_ms = 2000;  ///< 連上之後多久沒送 Hello 就斷
    };

    struct Stats {
      uint64_t accepted = 0;
      uint64_t rejected_uid = 0;
      uint64_t sessions_sent = 0;
      uint64_t version_mismatch = 0;
      uint64_t bad_hello = 0;
      /// role=Runtime 的 Hello（appid 對得上這一場，或任一邊是 0）已回覆幾次；編排器靠它判斷遊戲接上了沒
      uint64_t runtime_hellos = 0;
      uint32_t last_runtime_pid = 0;
      /// §VR-DUALGPU B5：這一場遊戲的 layer 送來的 DualDegraded 則數與最後一則
      uint64_t layer_degraded = 0;
      layer_degraded_t last_degraded;
      /// §VR-COMPAT：SplitStats 則數與最後一則
      uint64_t layer_split = 0;
      layer_split_t last_split;
      /// §DUAL-VERIFY：VerifyResult 則數與最後一則
      uint64_t layer_verify = 0;
      layer_verify_t last_verify;
      /// 命令：送出去的（每個 layer 算一次）、沒有 layer 可送或送不出去而丟掉的
      uint64_t commands_sent = 0;
      uint64_t commands_dropped = 0;
    };

    ControlServer();
    ~ControlServer();
    ControlServer(const ControlServer &) = delete;
    ControlServer &operator=(const ControlServer &) = delete;

    bool start(const Options &options, const ipc_session_t &session, uint32_t generation);
    void stop();
    bool running() const;
    Stats stats() const;
    /// 見 ipc_send_layer_command()
    uint32_t send_layer_command(viple_vr_ipc::LayerCmd cmd, viple_vr_ipc::DegradeReason reason, const std::string &detail);
    static constexpr size_t kMaxQueuedCommands = 32;
    std::string last_error() const;
#if defined(_WIN32)
    /// §VR-WIN-RUNTIME：見 ipc_live_runtimes()／ipc_terminate_runtimes()
    int live_runtimes() const;
    int terminate_runtimes(std::string *detail);
#endif

    /// 純函式：照 hello 組回覆（status、region_mask）。單元測試用；server 內部也走這裡。
    static viple_vr_ipc::Session make_reply(const viple_vr_ipc::Hello &hello, const ipc_session_t &session, uint32_t generation,
      const region_handle_t region_fd[viple_vr_ipc::kRegionCount], const std::string &capture_name);

  private:
    struct Impl;
    Impl *impl_;
  };

}  // namespace platf::linux_vr
