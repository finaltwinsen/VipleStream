/**
 * @file src/vr/vr_dualgpu_decision.h
 * @brief §VR-DUALGPU（2026-12-07）這一場要不要一卡一眼：平台、雙卡、遊戲三個條件（加上 client 支援與編碼格式）。純函式。
 *
 * 使用者的要求（12-06）：「只要平台、雙同卡、遊戲，三個條件符合就可以啟用」。12-07 放寬「同卡」為「兩張 NVIDIA、效能相近」：
 *   - 平台：Linux 主機；或 Windows 主機而且這一場走得了「我們的 runtime＋CUDA 編碼」那條路（§VR-WIN-DUAL，異色瞳 Windows M2，
 *     設定鍵 vr_windows_runtime_path；條件與開發覆寫見 vr_dualgpu_win.h）。
 *   - 雙卡：兩張 NVIDIA、每張至少 4 GiB 顯示記憶體、效能相近（同型號，或核心數×最高時脈的比值 ≥ 0.5；較慢那張決定幀率，
 *     差太多就不如單卡）。遊戲看到的顯示記憶體由 layer 取兩張的較小值（VIPLE_MIRROR_VRAM_MINHEAP）。
 *   - 遊戲：在白名單（vr/vr_dualgpu_profiles.h），或設定開了「不在清單也試用」。
 * 開發用的 vr_dual_eye = enabled 照舊直接成立（Windows 用它驗 client 的兩路解碼）。
 * §VR-DUALGPU B5：本機失敗紀錄（vr_dualgpu_state.json）裡的遊戲一律單卡，不論在不在白名單。
 * §VR-COMPAT（2026-12-09）：failed_before 改由相容性階梯（vr_compat.h 的 step_blocked）填：同一個 build 的一卡一眼或單卡
 * runtime 失敗過才算；遊戲更新（buildid 變了）就再試一次。協商時先以 failed_before=false 問「可不可用」，再交給階梯挑。
 */
#pragma once

// standard includes
#include <cstdint>
#include <cstdio>
#include <string>

namespace vr::dualgpu {

  struct gpu_info_t {
    std::string name;
    uint64_t vram_bytes = 0;
    uint32_t cores = 0;  ///< CUDA 核心數（0＝驅動不回報）
    uint32_t max_clock_mhz = 0;  ///< 最高繪圖時脈（0＝不知道）
  };

  inline constexpr uint64_t kMinVramBytes = 4ull << 30;
  inline constexpr double kMinPerfRatio = 0.5;

  /// 兩張卡夠不夠一卡一眼。*why 放原因（成立時是描述）
  inline bool pair_ok(const gpu_info_t &a, const gpu_info_t &b, std::string *why) {
    auto say = [&](std::string s) {
      if (why) {
        *why = std::move(s);
      }
    };
    if (a.vram_bytes < kMinVramBytes || b.vram_bytes < kMinVramBytes) {
      say("a GPU has less than 4 GiB of video memory (" + a.name + ", " + b.name + ")");
      return false;
    }
    if (a.name == b.name) {
      say("two " + a.name);
      return true;
    }
    if (a.cores == 0 || b.cores == 0 || a.max_clock_mhz == 0 || b.max_clock_mhz == 0) {
      say("different GPUs (" + a.name + ", " + b.name + ") and the driver does not report enough to compare them");
      return false;
    }
    const double pa = (double) a.cores * a.max_clock_mhz;
    const double pb = (double) b.cores * b.max_clock_mhz;
    const double ratio = pa < pb ? pa / pb : pb / pa;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f", ratio);
    if (ratio < kMinPerfRatio) {
      say("GPUs too different (" + a.name + ", " + b.name + ", speed ratio " + buf + ")");
      return false;
    }
    say(a.name + " + " + b.name + " (speed ratio " + buf + ")");
    return true;
  }

  /// §VR-DUALGPU（2026-12-10）：client 送來的雙顯卡模式
  enum class client_mode_e : uint8_t {
    automatic,
    on,
    off,
  };

  inline const char *client_mode_name(client_mode_e m) {
    switch (m) {
      case client_mode_e::automatic:
        return "auto";
      case client_mode_e::on:
        return "on";
      case client_mode_e::off:
        return "off";
    }
    return "auto";
  }

  struct pair_relax_result_t {
    bool ok = false;
    std::string why;
    bool relaxed = false;
  };

  /// client 選 "on" 時放寬 GPU 配對條件：只要有兩張可用的 NVIDIA 卡（NVML 找得到 ≥ 2 張），
  /// 速度或記憶體比例不符也允許；只有 0 或 1 張 NVIDIA 卡（例如內顯＋一張 NVIDIA 獨顯）仍然不允許
  inline pair_relax_result_t relax_pair_for_on(bool nvml_ok, size_t gpu_count, bool probe_ok, const std::string &probe_why) {
    pair_relax_result_t r {probe_ok, probe_why, false};
    if (probe_ok) {
      return r;
    }
    if (!nvml_ok || gpu_count < 2) {
      return r;
    }
    r.ok = true;
    r.relaxed = true;
    r.why = "client enabled dual-GPU VR (allowing mismatched NVIDIA GPUs: " +
            (probe_why.empty() ? std::string("pair check did not pass") : probe_why) + ")";
    return r;
  }

  struct decision_inputs_t {
    bool client_dual = false;  ///< client 帶了 vrDual（解得了兩路）
    client_mode_e client_mode = client_mode_e::automatic;  ///< client 帶的 vrDualGpu（auto｜on｜off）
    bool pcvr = false;
    bool hevc = false;
    bool dev_switch = false;  ///< vr_dual_eye = enabled（開發用）
    bool linux_host = false;
    /// §VR-WIN-DUAL：Windows 主機、這一場以一卡一眼的條件走得了 runtime 路徑（vr_win_runtime_policy.h 的 decide()，HEVC＋layer）
    bool windows_runtime_host = false;
    std::string platform_why;  ///< windows_runtime_host 不成立的原因（log 用）
    bool auto_enabled = true;  ///< vr_dual_gpu = auto
    bool try_unlisted = false;  ///< vr_dual_gpu_try_unlisted
    bool gpus_ok = false;  ///< pair_ok() 的結果
    std::string gpus_why;
    uint32_t steam_appid = 0;
    bool listed = false;  ///< 在白名單
    /// §VR-DUALGPU B5：這款遊戲在本機的失敗紀錄裡（vr_dualgpu_state.h）＝一律單卡，網頁清除之後才再試
    bool failed_before = false;
    std::string failed_reason;
  };

  struct decision_t {
    bool dual = false;
    std::string reason;
  };

  inline decision_t decide(const decision_inputs_t &in) {
    if (!in.pcvr) {
      return {false, "not a PC VR session"};
    }
    if (in.client_mode == client_mode_e::off) {
      return {false, "client turned dual-GPU VR off"};
    }
    if (!in.client_dual) {
      return {false, "client does not decode two pictures per frame"};
    }
    if (!in.hevc) {
      return {false, "needs HEVC"};
    }
    if (in.dev_switch) {
      return {true, "development switch vr_dual_eye is on"};
    }
    if (!in.auto_enabled) {
      return {false, "vr_dual_gpu is disabled"};
    }
    if (!in.linux_host && !in.windows_runtime_host) {
      return {false, "one GPU per eye needs Linux, or the Windows runtime path (vr_windows_runtime_path)" +
                       (in.platform_why.empty() ? std::string() : " which this session cannot use: " + in.platform_why)};
    }
    if (!in.gpus_ok) {
      return {false, in.gpus_why.empty() ? std::string("no usable pair of GPUs") : in.gpus_why};
    }
    if (in.steam_appid == 0) {
      return {false, "not a Steam game"};
    }
    if (in.failed_before) {
      return {false, "one GPU per eye failed for this game before (" + (in.failed_reason.empty() ? std::string("no reason recorded") : in.failed_reason) +
                       "); clear it on the web UI's VR tab to try again"};
    }
    if (in.listed) {
      return {true, "game is on the list; " + in.gpus_why};
    }
    if (in.try_unlisted || in.client_mode == client_mode_e::on) {
      return {true, (in.client_mode == client_mode_e::on && !in.try_unlisted ?
                       "client enabled dual-GPU VR for unlisted game; " : "trying a game that is not on the list; ") +
                      in.gpus_why};
    }
    return {false, "game is not on the one-GPU-per-eye list"};
  }

}  // namespace vr::dualgpu
