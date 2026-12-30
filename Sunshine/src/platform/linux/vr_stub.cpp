/**
 * @file src/platform/linux/vr_stub.cpp
 * @brief VipleStream 2.0 §VR：非 Windows 平台的 VR stub。
 *
 * Linux 的 PCVR 預設關（vr_linux_capture=disabled）。開著、而且執行檔旁邊有
 * vr_bgra_to_nv12.ptx 時，pcvr_available() 才回 true，/serverinfo 才設 PCVR bit。
 * platform_supported() 在 Linux 回 true，只表示這個平台有實作。macOS 仍恆回報不支援。
 * macOS 的 cmake 也掛這個檔（macOS 目前不出貨，只是讓連結不缺符號）。
 *
 * M1b（S1-07／S1-19）：`vr::bridge` 的平台中立介面在這裡全部回「不支援」——不起執行緒、
 * 不建任何物件；tracking_wanted() 恆為 false，所以 0x5506 handler 不會走到 publish。
 * Windows 專用的 frame_source_t／frame_reader_t／fence_waiter_t 在 vr_bridge.h 以 _WIN32 包住，
 * 這裡不需要定義。用到 vripc_* 型別的 stub（session config、pacing、haptic／timing sink、publish_tracking）
 * 只在 x64 編譯：vr_ipc_abi.h 在其他架構會 #error，vr_bridge.h 以 VIPLE_VR_BRIDGE_HAS_ABI 把那些宣告拿掉
 * （aarch64 Linux、Apple Silicon 的 server 建置因此仍編得過）。
 */
#include "src/vr/vr_bridge.h"
#include "src/vr/vr_platform.h"

// standard includes
#include <atomic>
#include <cstdint>

#if defined(__linux__)
  #include "src/config.h"
  #include "src/platform/common.h"
  #include "src/platform/linux/linux_vr_pose.h"
  #include "src/platform/linux/vr_gpu_probe.h"
  #include "src/platform/linux/vr_linux_guard.h"
  #include "src/vr/vr_dual_tiles.h"
  #include "src/vr/vr_session.h"

  // standard includes
  #include <algorithm>
  #include <filesystem>

  // platform includes
  #include <unistd.h>
#endif

namespace vr {
  bool platform_supported() {
#if defined(__linux__)
    return true;
#else
    return false;
#endif
  }
}  // namespace vr

// Linux 沒有 SteamVR 編排。pcvr_available() 只有 vr_linux_capture 開著且 PTX 在執行檔旁邊才回 true。macOS 恆不支援。
namespace vr::platform {
  env_t probe_environment(bool, bool) {
    env_t e;
    e.probed = true;
    return e;
  }

  env_t cached_environment() {
    return probe_environment(false);
  }

  void refresh_volatile_environment(env_t &) {
  }

  void refresh_cached_volatile_environment() {
  }

  bool pcvr_available(std::string *reason) {
#if defined(__linux__)
    // 跟 display_linux_vr 的 ptx_beside_executable() 同一條路：/proc/self/exe 的目錄加上 vr_bgra_to_nv12.ptx。
    // 預設關。沒開、或執行檔旁邊沒有 PTX，都不向頭盔宣告 PCVR。
    if (!config::vr.linux_capture) {
      if (reason) {
        *reason = "vr_linux_capture disabled";
      }
      return false;
    }
    // §VR-PKG：執行檔旁邊（開發建置）或安裝的 lib/viplestream/vr（.deb、可攜版）
    const bool ptx_ok = !platf::linux_vr::find_vr_ptx(platf::linux_vr::server_exe_dir()).empty();
    if (!ptx_ok) {
      if (reason) {
        *reason = "vr ptx missing";
      }
      return false;
    }
    // 2026-12-07 起 vr_linux_capture 預設開：擷取與編碼都要 NVIDIA（CUDA＋NVENC），沒有就不宣告
    const platf::linux_vr::dual_gpu_probe_t gpus = platf::linux_vr::probe_dual_gpu();
    if (gpus.gpus.empty()) {
      if (reason) {
        *reason = "no NVIDIA GPU (" + gpus.why + ")";
      }
      return false;
    }
    return true;
#else
    if (reason) {
      *reason = "platform unsupported";
    }
    return false;
#endif
  }

  void disable_pcvr_until_restart() {
  }

  bool console_user_present() {
    return false;
  }

  uint32_t console_user_rid() {
    return 0;
  }

  uint32_t vrserver_pid() {
    return 0;
  }

  bool vrserver_exiting() {
    return false;
  }

  proc_snapshot_t snapshot_procs() {
    return {};
  }

  uint32_t vrserver_uptime_ms() {
    return 0;
  }

  uint32_t wait_steamvr_settled() {
    return 0;
  }

  std::wstring expected_driver_host_image() {
    return {};
  }

  std::wstring expected_driver_host_image(const proc_snapshot_t &) {
    return {};
  }

  bool steam_logged_in() {
    return false;
  }

  bool steam_auto_login_configured() {
    return false;
  }

  bool steam_running() {
    return false;
  }

  bool start_steam_silent() {
    return false;
  }

  bool request_steam_shutdown() {
    return false;
  }

  int kill_steam_processes() {
    return 0;
  }

  bool close_steam_husk(const std::function<bool()> &) {
    return false;
  }

  bool steam_ui_loaded() {
    return false;
  }

  bool steam_active_ready() {
    return false;
  }

  steam_process_t steam_process_identity() {
    return {};
  }

  uint32_t steam_running_app_id() {
    return 0;
  }

  uint32_t steam_any_game_running() {
    return 0;
  }

  bool launch_steamvr() {
    return false;
  }

  bool launch_vr_app(const std::string &, const std::string &, const std::string &) {
    return false;
  }

  bool run_launch_hook(const std::string &) {
    return false;
  }

  bool terminate_pid(uint32_t) {
    return false;
  }

  uint64_t process_start_id(uint32_t) {
    return 0;
  }

  bool terminate_pid_if_same(uint32_t, uint64_t) {
    return false;
  }

  bool process_running(const std::string &) {
    return false;
  }

  const char *foreground_kind() {
    return "none";
  }

  bool request_vrmonitor_quit() {
    return false;
  }

  quit_e quit_steamvr(bool) {
    return quit_e::not_running;
  }

  run_result_t run_vrpathreg(const std::string &, const std::string &) {
    return {};
  }

  std::optional<std::vector<std::string>> registered_viplestream_drivers() {
    return std::nullopt;
  }

  deploy_result_t deploy_driver() {
    deploy_result_t r;
    r.reason = "unsupported";
    return r;
  }

  int remove_other_registrations(const std::string &) {
    return 0;
  }

  void prune_old_versions(const std::string &) {
  }

  guard_report_t guard_apply() {
    return {};
  }

  guard_report_t guard_restore() {
    guard_report_t g;
    g.result = guard_e::nothing_to_do;
    return g;
  }

  bool guard_pending() {
    return false;
  }

  std::string guard_keys_snapshot() {
    return {};
  }

  bool safe_mode_blocked() {
    return false;
  }

  std::string steamvr_log_tail(const std::string &, size_t) {
    return {};
  }

  conflict_t detect_conflicts(bool, uint32_t) {
    return {};
  }

  conflict_t detect_conflicts(bool, uint32_t, const proc_snapshot_t &) {
    return {};
  }

  conflict_t cached_conflicts() {
    return {};
  }

  bool openxr_controller_bindings(const std::string &) {
    return false;
  }

  std::map<std::string, std::string> vr_manifest_app_ids(bool) {
    return {};
  }
}  // namespace vr::platform

namespace vr::bridge {
  bool start() {
    return false;
  }

  void stop() {
  }

  status_t status() {
    status_t s;
    s.pipe_reason = "unsupported";
    return s;
  }

  counters_t counters() {
    return {};
  }

#if VIPLE_VR_BRIDGE_HAS_ABI
  bool set_session_config(const vripc_session_config_t &) {
    return false;
  }
#endif

  void clear_session_config() {
  }

  void set_armed(bool) {
  }

  void request_steamvr_quit() {
  }

#if VIPLE_VR_BRIDGE_HAS_ABI
  // §VR-RT-PACE（2026-12-20）：Linux 的場次全部走我們自己的 runtime，虛擬 vsync 在 runtime 的 xrWaitFrame。macOS 沒有
  void set_pacing_ppm([[maybe_unused]] int32_t ppm) {
  #if defined(__linux__) && !defined(__FreeBSD__)
    platf::linux_vr::pace_ppm(ppm);
  #endif
  }

  void set_pacing_step([[maybe_unused]] int32_t base_ppm, [[maybe_unused]] int32_t burst_ppm, [[maybe_unused]] uint32_t burst_us) {
  #if defined(__linux__) && !defined(__FreeBSD__)
    platf::linux_vr::pace_step(base_ppm, burst_ppm, burst_us);
  #endif
  }

  void set_pacing(const vripc_pacing_t &) {
  }

  int32_t pacing_ppm_now() {
  #if defined(__linux__) && !defined(__FreeBSD__)
    return platf::linux_vr::pace_ppm_now();
  #else
    return 0;
  #endif
  }
#endif

  void set_dev_mode(bool) {
  }

  bool send_set_v2p(uint32_t) {
    return false;
  }

  bool send_set_render_scale(uint32_t) {
    return false;
  }

  // §VR-RATE-HZ：Linux host 沒有 SteamVR driver。2026-12-20（§VR-RT-PACE）起由我們自己的 runtime 換；遊戲載入的是舊的
  // runtime、或還沒接上時 refresh_capable() 是 false，client 收到「不支援」就維持原本的行為
  bool send_set_refresh([[maybe_unused]] uint32_t mhz) {
#if defined(__linux__) && !defined(__FreeBSD__)
    return platf::linux_vr::pace_request_refresh(mhz);
#else
    return false;
#endif
  }

  bool refresh_capable() {
#if defined(__linux__) && !defined(__FreeBSD__)
    return platf::linux_vr::pace_runtime_ready();
#else
    return false;
#endif
  }

  uint32_t requested_refresh_mhz() {
#if defined(__linux__) && !defined(__FreeBSD__)
    return platf::linux_vr::pace_requested_mhz();
#else
    return 0;
#endif
  }

  uint32_t live_refresh_mhz() {
#if defined(__linux__) && !defined(__FreeBSD__)
    return platf::linux_vr::pace_live_mhz();
#else
    return 0;
#endif
  }

  // §VR-HALF-STRIDE：Linux 走我們自己的 runtime；macOS 沒有 runtime 場次，不動作
  bool set_pace_stride([[maybe_unused]] uint32_t stride) {
#if defined(__linux__) && !defined(__FreeBSD__)
    return platf::linux_vr::pace_set_stride(stride);
#else
    return false;
#endif
  }

  void on_user_session_changed() {
  }

  bool allow_selftest_peer(std::uintptr_t) {
    return false;
  }

  void revoke_selftest_peer() {
  }

  void set_expected_driver_host_image(const std::wstring &) {
  }

  void request_teardown(uint64_t, uint32_t) {
  }

  void set_event_sink(event_cb) {
  }

#if VIPLE_VR_BRIDGE_HAS_ABI
  void set_haptic_sink(haptic_cb cb) {
#if defined(__linux__) && !defined(__FreeBSD__)
    // in-tree OpenXR runtime 寫回的震動（擷取 socket 目錄下的 haptic 檔）→ 跟 Windows 的 driver 走同一個 sink
    if (!cb) {
      platf::linux_vr::set_haptic_handler(nullptr);
      return;
    }
    platf::linux_vr::set_haptic_handler([cb = std::move(cb)](uint32_t device, uint32_t duration_us, float frequency_hz, float amplitude, int64_t time_ns) {
      vripc_haptic_evt_t e {};
      e.device = device;
      e.duration_us = duration_us;
      e.frequency_hz = frequency_hz;
      e.amplitude = amplitude;
      e.qpc = time_ns;
      cb(e);
    });
#else
    (void) cb;
#endif
  }

  void set_timing_sink(timing_cb) {
  }
#endif

  bool tracking_wanted() {
#if defined(__linux__)
    return platf::linux_vr::tracking_is_open();
#else
    return false;
#endif
  }

#if VIPLE_VR_BRIDGE_HAS_ABI
  void publish_tracking(const tracked_sample_t &sample) {
#if defined(__linux__) && !defined(__FreeBSD__)
    platf::linux_vr::publish_openxr_pose(sample.pose[0].pos, sample.pose[0].rot, sample.sample_id);
    // 整筆（兩手的姿態、速度、按鍵）給 in-tree OpenXR runtime 的動作系統
    platf::linux_vr::full_sample_t full;
    full.sample_id = sample.sample_id;
    full.space_epoch = sample.space_epoch;
    full.flags = sample.flags;
    full.predict_ns = sample.predict_ns;
    full.pose_time_ns = sample.target_server_qpc;
    full.arrival_ns = sample.arrival_qpc != 0 ? sample.arrival_qpc : platf::vr_clock_ticks();
    full.pose = sample.pose;
    full.input = sample.input;
    platf::linux_vr::publish_tracking_sample(full);
    // §VR-DUAL-TILES：一卡一眼＋分塊時注視點那塊跟著視線移（display_linux_vr.cpp 的擷取端讀最新一筆）
    {
      platf::linux_vr::gaze_sample_t gz;
      gz.present = (sample.flags & VIPLE_VR_TRK_GAZE) != 0;
      gz.yaw = ::vr::dual_tiles::half_to_float(sample.gaze_yaw_f16);
      gz.pitch = ::vr::dual_tiles::half_to_float(sample.gaze_pitch_f16);
      gz.conf = sample.gaze_conf;
      gz.age_ms = sample.gaze_sample_age_ms;
      gz.arrival_ns = full.arrival_ns;
      platf::linux_vr::publish_gaze(gz);
    }
    // 協商到的視角與眼距：每場第一筆追蹤時寫一次（這時 vr::active() 已經是這一場）
    if (platf::linux_vr::session_config_wanted()) {
      if (const auto s = ::vr::active()) {
        const auto &p = s->negotiated().params;
        platf::linux_vr::session_cfg_t cfg;
        cfg.eye_width = (uint32_t) p.eye_width;
        cfg.eye_height = (uint32_t) p.eye_height;
        cfg.hz = (uint32_t) p.hz;
        for (int e = 0; e < 2; e++) {
          for (int i = 0; i < 4; i++) {
            cfg.fov_tan[e][i] = (float) p.fov[e * 4 + i] / 10000.0f;
          }
        }
        cfg.ipd_m = (float) p.ipd / 100000.0f;  // mm×100 → m
        // §VR-PLAYAREA-LINUX：client 帶了 vrPlayArea 才給（沒帶時 params 裡是 10×10 m 的預設值，那不是量到的）
        if (p.has_play_area) {
          cfg.play_w_cm = (uint16_t) std::clamp(p.play_area_w_mm / 10, 1, 65535);
          cfg.play_d_cm = (uint16_t) std::clamp(p.play_area_d_mm / 10, 1, 65535);
        }
        platf::linux_vr::publish_session_config(cfg);
      }
    }
#else
    (void) sample;
#endif
  }
#endif

  // §VR-RUNTIME-HEALTH：Linux 的 VR 擷取（display_linux_vr.cpp）會發布，stream.cpp 從別的執行緒讀，所以要真的存（同 Windows 的
  // vr_bridge_win.cpp：一個 atomic 交換整份快照）。macOS 沒有人發布，恆為預設值
  namespace {
    std::atomic<uint64_t> g_capture_health {0};
    std::atomic<uint64_t> g_capture_pushed_total {0};  // §VR-DUAL-AUTO：累計推幀數（同 Windows）
  }

  void set_capture_health(const capture::snapshot_t &snapshot) {
    g_capture_health.store(capture::pack(snapshot), std::memory_order_relaxed);
  }

  capture::snapshot_t capture_health() {
    return capture::unpack(g_capture_health.load(std::memory_order_relaxed));
  }

  void set_capture_pushed_total(uint64_t total) {
    g_capture_pushed_total.store(total, std::memory_order_relaxed);
  }

  uint64_t capture_pushed_total() {
    return g_capture_pushed_total.load(std::memory_order_relaxed);
  }

  pipe_sd_report_t check_pipe_security(bool) {
    pipe_sd_report_t r;
    r.pipe_reason = "unsupported";
    return r;
  }

  consume_report_t selftest_consume(std::chrono::milliseconds, const std::function<bool()> &) {
    consume_report_t r;
    r.error = "unsupported";
    return r;
  }
}  // namespace vr::bridge
