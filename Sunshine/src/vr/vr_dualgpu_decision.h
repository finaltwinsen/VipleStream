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
 * 「不適合雙卡」清單（2026-12-16，vr_dualgpu_profiles.h 的 kDualUnsuitable）：清單裡的遊戲不走一卡一眼，client 選「啟用」也一樣。
 * §VR-COMPAT（2026-12-09）：failed_before 改由相容性階梯（vr_compat.h 的 step_blocked）填：同一個 build 的一卡一眼或單卡
 * runtime 失敗過才算；遊戲更新（buildid 變了）就再試一次。協商時先以 failed_before=false 問「可不可用」，再交給階梯挑。
 */
#pragma once

// standard includes
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

// local includes
#include "src/vr/vr_dualgpu_profiles.h"  // 「不適合雙卡」清單（kDualUnsuitable）

namespace vr::dualgpu {

  enum class chipset_e : uint8_t {
    unknown = 0,
    no,
    yes,
  };

  inline const char *chipset_name(chipset_e c) {
    switch (c) {
      case chipset_e::yes:
        return "yes";
      case chipset_e::no:
        return "no";
      case chipset_e::unknown:
        return "unknown";
    }
    return "unknown";
  }

  /**
   * @brief §VR-PCIE-LINK：依 PCIe 世代與通道數換算大約的單向理論資料傳輸頻寬（GB/s，10^9 B/s；已扣除實體層編碼開銷）。
   *
   * 各代單通道（x1）單向有效速率：
   *   - Gen1 (2.5 GT/s, 8b/10b 編碼, 80% 效率):        2.5  * 0.8        / 8 = 0.2500 GB/s
   *   - Gen2 (5.0 GT/s, 8b/10b 編碼, 80% 效率):        5.0  * 0.8        / 8 = 0.5000 GB/s
   *   - Gen3 (8.0 GT/s, 128b/130b 編碼, 98.46% 效率):  8.0  * 128 / 130  / 8 ≈ 0.9846 GB/s
   *   - Gen4 (16.0 GT/s, 128b/130b 編碼):              16.0 * 128 / 130  / 8 ≈ 1.9692 GB/s
   *   - Gen5 (32.0 GT/s, 128b/130b 編碼):              32.0 * 128 / 130  / 8 ≈ 3.9385 GB/s
   *   - Gen6 (64.0 GT/s, PAM4 / 242B/256B FLIT):       64.0 * 242 / 256  / 8 = 7.5625 GB/s
   * 世代或通道數為 0（未知）時回傳 0.0。
   */
  inline double pcie_bandwidth_gbps(uint32_t gen, uint32_t width) {
    if (gen == 0 || width == 0) {
      return 0.0;
    }
    double per_lane_gbps = 0.0;
    switch (gen) {
      case 1:
        per_lane_gbps = 2.5 * 0.8 / 8.0;
        break;
      case 2:
        per_lane_gbps = 5.0 * 0.8 / 8.0;
        break;
      case 3:
        per_lane_gbps = 8.0 * (128.0 / 130.0) / 8.0;
        break;
      case 4:
        per_lane_gbps = 16.0 * (128.0 / 130.0) / 8.0;
        break;
      case 5:
        per_lane_gbps = 32.0 * (128.0 / 130.0) / 8.0;
        break;
      case 6:
        per_lane_gbps = 64.0 * (242.0 / 256.0) / 8.0;
        break;
      default:
        return 0.0;
    }
    return per_lane_gbps * static_cast<double>(width);
  }

  struct gpu_info_t {
    std::string name;
    uint64_t vram_bytes = 0;
    uint32_t cores = 0;  ///< CUDA 核心數（0＝驅動不回報）
    uint32_t max_clock_mhz = 0;  ///< 最高繪圖時脈（0＝不知道）
    uint32_t pcie_cur_gen = 0;  ///< 目前 PCIe 世代（0＝未知；閒置時可能省電降速）
    uint32_t pcie_cur_width = 0;  ///< 目前 PCIe 寬度（xN，0＝未知）
    uint32_t pcie_max_gen = 0;  ///< 裝置最高 PCIe 世代（0＝未知）
    uint32_t pcie_max_width = 0;  ///< 裝置最高 PCIe 寬度（0＝未知）
    uint32_t pcie_narrowest_gen = 0;  ///< 路徑上最窄一段的最高世代（以 max 計算，避免閒置降速誤判；0＝未知）
    uint32_t pcie_narrowest_width = 0;  ///< 路徑上最窄一段的最高寬度（0＝未知）
    chipset_e pcie_chipset = chipset_e::unknown;  ///< 是否經過晶片組或 PCIe switch
    double pcie_bw_gbps = 0.0;  ///< 最窄段換算成大約的單向頻寬（GB/s；0＝未知）
  };

  inline constexpr uint64_t kMinVramBytes = 4ull << 30;
  inline constexpr double kMinPerfRatio = 0.5;
  /**
   * @brief §VR-PCIE-LINK：雙卡跨 GPU 搬移畫面的最低單向 PCIe 頻寬門檻（GB/s）。
   *
   * 計算依據（單眼 2160×2160 @ 144 Hz）：
   *   - 每秒像素數：2160 × 2160 × 144 = 671,846,400 pixels/s（約 671.85 MP/s）
   *   - NV12 (1.5 B/px)：671,846,400 × 1.5 = 1,007,769,600 B/s ≈ 1.01 GB/s
   *   - RGBA8 / BGRA8 (4 B/px)：671,846,400 × 4 = 2,687,385,600 B/s ≈ 2.69 GB/s
   * 實際需要的跨卡流量（2026-12-12 核對）：
   *   - 一卡一眼（Linux layer 正式設定是各卡就地擷取自己那一半，見 viple_layer.cpp 的 VIPLE_MIRROR_OUT=local）
   *     不搬整張畫面；跨卡的是遊戲上傳資料的鏡像（髒頁），量依遊戲而定、還沒實測。
   *   - 「弱卡編一隻眼」（§VR-ENC-OFFLOAD）在強卡轉成 NV12 後才搬：約 1.01 GB/s。
   * 沒有實測數字之前，門檻只擋「明顯過窄」的鏈路：NV12 一隻眼 1.01 GB/s 的兩倍、再加協定開銷與遊戲上傳的餘裕，
   * 取 3.0 GB/s。Gen3 x4（3.94）、Gen2 x8（4.0）合格；Gen3 x2（1.97）、Gen2 x4（2.0）、Gen1 x8（2.0）不合格。
   * 門檻刻意用「能力上限」（max）而不是目前速率：GPU 閒置時 current_link_speed 會降到 Gen1
   * （CachyOS 實測閒置 Gen1 x8、上限 Gen3 x8），用 current 會把正常主機誤判成不合格。
   * 之後量到一卡一眼的實際上傳流量，再依數據調整。
   */
  inline constexpr double kMinPcieBandwidthGbps = 3.0;

  /// 取得最窄段的有效單向頻寬（GB/s）；永遠只看能力上限（narrowest／max），絕不看會因省電降速的 current
  inline double effective_pcie_bw_gbps(const gpu_info_t &g) {
    if (g.pcie_bw_gbps > 0.0) {
      return g.pcie_bw_gbps;
    }
    if (g.pcie_narrowest_gen > 0 && g.pcie_narrowest_width > 0) {
      return pcie_bandwidth_gbps(g.pcie_narrowest_gen, g.pcie_narrowest_width);
    }
    if (g.pcie_max_gen > 0 && g.pcie_max_width > 0) {
      return pcie_bandwidth_gbps(g.pcie_max_gen, g.pcie_max_width);
    }
    return 0.0;
  }

  /// 單張卡的 PCIe 鏈路是否達標（未知 0.0 時保守放行，不誤判）
  inline bool gpu_pcie_ok(const gpu_info_t &g) {
    const double bw = effective_pcie_bw_gbps(g);
    return bw <= 0.0 || bw >= kMinPcieBandwidthGbps;
  }

  /// §VR-PCIE-LINK：格式化每張卡的 [VIPLE-PCIE] log 行
  inline std::string format_pcie_log_line(const gpu_info_t &g) {
    const uint32_t ng = g.pcie_narrowest_gen > 0 ? g.pcie_narrowest_gen : g.pcie_max_gen;
    const uint32_t nw = g.pcie_narrowest_width > 0 ? g.pcie_narrowest_width : g.pcie_max_width;
    const double bw = effective_pcie_bw_gbps(g);
    char link[32];
    if (g.pcie_cur_gen > 0 && g.pcie_cur_width > 0) {
      std::snprintf(link, sizeof(link), "Gen%u x%u", g.pcie_cur_gen, g.pcie_cur_width);
    } else {
      std::snprintf(link, sizeof(link), "unknown");
    }
    char max_link[32];
    if (g.pcie_max_gen > 0 && g.pcie_max_width > 0) {
      std::snprintf(max_link, sizeof(max_link), "Gen%u x%u", g.pcie_max_gen, g.pcie_max_width);
    } else {
      std::snprintf(max_link, sizeof(max_link), "unknown");
    }
    char narrow[32];
    if (ng > 0 && nw > 0) {
      std::snprintf(narrow, sizeof(narrow), "Gen%u x%u", ng, nw);
    } else {
      std::snprintf(narrow, sizeof(narrow), "unknown");
    }
    char buf[256];
    std::snprintf(
      buf,
      sizeof(buf),
      "[VIPLE-PCIE] gpu=%s link=%s (max %s) narrowest=%s chipset=%s bw=%.2f",
      g.name.empty() ? "unknown" : g.name.c_str(),
      link,
      max_link,
      narrow,
      chipset_name(g.pcie_chipset),
      bw
    );
    return std::string(buf);
  }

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
    {
      std::string bad;
      auto check_link = [&](const gpu_info_t &g) {
        const double bw = effective_pcie_bw_gbps(g);
        if (bw > 0.0 && bw < kMinPcieBandwidthGbps) {
          const uint32_t ng = g.pcie_narrowest_gen > 0 ? g.pcie_narrowest_gen : g.pcie_max_gen;
          const uint32_t nw = g.pcie_narrowest_width > 0 ? g.pcie_narrowest_width : g.pcie_max_width;
          char bbuf[32];
          std::snprintf(bbuf, sizeof(bbuf), "%.2f", bw);
          if (!bad.empty()) {
            bad += ", ";
          }
          bad += (g.name.empty() ? std::string("GPU") : g.name) + ": Gen" + std::to_string(ng) + " x" + std::to_string(nw) +
                 " (" + bbuf + " GB/s" + (g.pcie_chipset == chipset_e::yes ? ", behind chipset" : "") + ")";
        }
      };
      check_link(a);
      check_link(b);
      if (!bad.empty()) {
        char req_buf[32];
        std::snprintf(req_buf, sizeof(req_buf), "%.1f", kMinPcieBandwidthGbps);
        say("PCIe link too narrow (" + bad + "; needs >= " + req_buf + " GB/s)");
        return false;
      }
    }
    auto chipset_note = [&]() -> std::string {
      std::string who;
      if (a.pcie_chipset == chipset_e::yes) {
        who += a.name;
      }
      if (b.pcie_chipset == chipset_e::yes) {
        if (!who.empty()) {
          who += ", ";
        }
        who += b.name;
      }
      return who.empty() ? std::string() : "; note: behind chipset (" + who + ")";
    };
    if (a.name == b.name) {
      say("two " + a.name + chipset_note());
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
    say(a.name + " + " + b.name + " (speed ratio " + buf + ")" + chipset_note());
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
    // §VR-PCIE-LINK：PCIe 鏈路頻寬是實體限制，不是「卡種不同」那種可以放寬的偏好；client 選 On 也不繞過
    if (probe_why.find("PCIe link too narrow") != std::string::npos) {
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
    // 「不適合雙卡」清單（2026-12-16）：client 選「啟用」（強制）、設定開了「不在清單也試用」也不走雙卡。放在失敗紀錄之前，
    // 原因才會是清單而不是某一次的失敗。上面的開發開關 vr_dual_eye 不受限（改 layer 的人要能重現）
    if (const excluded_t *bad = find_dual_unsuitable(in.steam_appid, in.linux_host ? platform_e::linux_os : platform_e::windows)) {
      return {false, dual_unsuitable_reason(*bad)};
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

  /// §VR-DUALGPU（2026-12-10）：把沒走成一卡一眼的原因（decide() 或相容性階梯的 reason 字串）
  /// 分類成 NOTICE 7 的 reason 代碼（VIPLE_VR_DUAL_UNAVAIL_*）。純函式。
  inline uint8_t classify_unavailable_reason(std::string_view reason) {
    if (reason.empty()) {
      return VIPLE_VR_DUAL_UNAVAIL_OTHER;
    }
    // 1：主機關閉了雙顯卡 VR 加速（vr_dual_gpu=disabled 或 Windows 的 vr_windows_runtime_path=disabled）
    if (reason.find("vr_dual_gpu is disabled") != std::string_view::npos ||
        reason.find("vr_windows_runtime_path is disabled") != std::string_view::npos) {
      return VIPLE_VR_DUAL_UNAVAIL_DISABLED;
    }
    // 3（介面掃描不支援）：先於失敗紀錄比對，避免 wrapped reason 被判成 4
    if (reason.find("uses OpenVR interfaces the shipped translation layer lacks") != std::string_view::npos) {
      return VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED;
    }
    // 4：先於 GPU／遊戲／runtime 子字串比對，避免失敗紀錄本身的 reason 文字誤中其他類別
    if (reason.find("failed for this game before") != std::string_view::npos ||
        reason.find("failed before on ") != std::string_view::npos ||
        reason.starts_with("the compatibility ladder chose ")) {
      return VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE;
    }
    // 3：這款遊戲不支援（反作弊、只用 D3D12、拒絕清單、不是 Steam 遊戲、無自動設定檔等）
    if (reason == "not a Steam game" ||
        reason.find(kDualUnsuitablePrefix) != std::string_view::npos ||
        reason == "game is not on the one-GPU-per-eye list" ||
        reason.find("the app has no Steam appid") != std::string_view::npos ||
        reason.find("the shortcut is marked direct") != std::string_view::npos ||
        reason.find("cannot use automatic Windows runtime profile") != std::string_view::npos ||
        reason.find("is not in the Windows runtime game list") != std::string_view::npos) {
      return VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED;
    }
    // 2：主機沒有兩張可用的 NVIDIA 顯示卡
    if (reason == "no usable pair of GPUs" ||
        reason.find("NVIDIA GPU") != std::string_view::npos ||
        reason.find("NVIDIA driver library") != std::string_view::npos ||
        reason.find("NVML did not initialise") != std::string_view::npos ||
        reason.find("less than 4 GiB of video memory") != std::string_view::npos ||
        reason.find("different GPUs") != std::string_view::npos ||
        reason.find("GPUs too different") != std::string_view::npos ||
        reason.find("PCIe link too narrow") != std::string_view::npos ||
        reason.find("pair check did not pass") != std::string_view::npos) {
      return VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU;
    }
    // 5：主機這次無法使用（隨附檔不在、使用者自己開著 SteamVR、編碼格式、非 PCVR 等 runtime 路徑條件不成立）
    if (reason == "not a PC VR session" ||
        reason == "not a PCVR session" ||
        reason == "network test session" ||
        reason == "needs HEVC" ||
        reason.find("one GPU per eye needs Linux, or the Windows runtime path") != std::string_view::npos ||
        reason.find("one GPU per eye needs the runtime path") != std::string_view::npos ||
        reason.find("one GPU per eye needs HEVC") != std::string_view::npos ||
        reason.find("neither HEVC nor AV1") != std::string_view::npos ||
        reason.find("AV1 negotiated but") != std::string_view::npos ||
        reason.find("runtime files beside the server") != std::string_view::npos ||
        reason.find("vr_bgra_to_nv12.ptx not found") != std::string_view::npos ||
        reason.find("SteamVR is running") != std::string_view::npos) {
      return VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
    }
    return VIPLE_VR_DUAL_UNAVAIL_OTHER;
  }

  inline uint8_t classify_unavailable_reason(const decision_t &d) {
    return classify_unavailable_reason(d.reason);
  }

}  // namespace vr::dualgpu
