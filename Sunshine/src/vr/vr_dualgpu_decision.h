/**
 * @file src/vr/vr_dualgpu_decision.h
 * @brief §VR-DUALGPU（2026-12-07）這一場要不要一卡一眼：平台、雙卡、遊戲三個條件（加上 client 支援與編碼格式）。純函式。
 *
 * §DUAL-RULES（2026-12-17，使用者：「不能寫死名單，速度判斷也要拿掉，讓使用者自己去決定」「偵測到分眼有問題才可以跳回單卡，
 * 否則『啟用』就是強制使用」）。條件分成兩種：
 *   - 做不到（三種模式都是一張卡）：不是 PCVR／沒有 Steam appid；client 沒提 HEVC 的一幀兩張；主機設定停用；NVIDIA 卡少於兩張；
 *     任一張沒有 HEVC 編碼器；Windows 的 runtime 路徑收不了這一場（隨附檔、使用者自己開著 SteamVR、反作弊、繪圖方式，見
 *     vr_win_runtime_policy.h）。
 *   - 不合適（只擋「自動」，「啟用」照用、log 寫一行）：兩張卡型號差太多、顯示記憶體少、PCIe 窄（pair_ok()）。
 * 遊戲不看名單：「自動」也給沒有已知設定的遊戲（§AUTO-ALL，auto_all_games＝viple_vr_ipc::kAutoDualAllGames）。false 時才只給
 * 有已知設定的（vr_dualgpu_profiles.h）。「啟用」不受那個常數影響。Linux 的「自動」另外略過帶反作弊的遊戲（vr_dualgpu_negotiate.h）。
 * 每個「一張卡」都帶 VIPLE_VR_DUAL_UNAVAIL_* 代碼（NOTICE 7 與 STATS.gpuReason 直接用），不再拿英文字串反推。
 * 失敗紀錄（failed_before）由相容性階梯（vr_compat.h 的 step_blocked）填，「啟用」與「自動」擋的種類不同。
 * 組輸入與 /resume 在 vr_dualgpu_negotiate.h。
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <utility>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

// local includes
#include "vr_dualgpu_record.h"  // §VR-DUAL-AUTO：「自動」量測紀錄與選擇規則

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

  /// §DUAL-RULES：這張卡有沒有 HEVC 編碼器（NVML 的 nvmlDeviceGetEncoderCapacity）。查不到一律 unknown＝照用
  enum class hevc_enc_e : uint8_t {
    unknown = 0,
    no,
    yes,
  };

  /// NVML 的回傳碼 → 有沒有 HEVC 編碼器。只有 NOT_SUPPORTED（3）才當沒有；其他錯誤（函式太舊、忙、逾時）都是不知道。
  /// 成功時不看容量的數值：0 可能只是別的程式正在用滿它
  inline hevc_enc_e hevc_encoder_from_nvml(int nvml_return) {
    return nvml_return == 0 ? hevc_enc_e::yes : nvml_return == 3 ? hevc_enc_e::no : hevc_enc_e::unknown;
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
    hevc_enc_e hevc_encoder = hevc_enc_e::unknown;  ///< 有沒有 HEVC 編碼器
    std::string driver_version;                     ///< 系統驅動版本（NVML；空＝查不到）。§VR-DUAL-AUTO 指紋用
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

  /// 兩張卡合不合適（「自動」的條件；「啟用」不看，見檔頭）。*why 放原因（成立時是描述）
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

  /// 這台主機的兩張卡：能不能用（硬性）與合不合適（只給「自動」看）
  struct pair_state_t {
    bool usable = false;  ///< 至少兩張 NVIDIA 卡，前兩張都沒有查到「沒有 HEVC 編碼器」
    bool suitable = false;  ///< usable 而且 pair_ok()
    std::string why;  ///< 不能用或不合適的原因；都成立時是描述
    /// §VR-DUAL-AUTO：前兩張卡的名稱與驅動版本（指紋用，evaluate_pair 從 gpu_info 抄；查不到是空）
    std::string gpu0_name;
    std::string gpu1_name;
    std::string driver_version;
  };

  /// nvml_ok＝載得到驅動的 NVML；a、b＝前兩張卡（不足兩張時給 nullptr）；pair_is_ok／pair_why＝pair_ok() 的結果（或「只有 N 張」）
  inline pair_state_t evaluate_pair(bool nvml_ok, const gpu_info_t *a, const gpu_info_t *b, bool pair_is_ok, const std::string &pair_why) {
    pair_state_t r;
    r.why = pair_why;
    if (!nvml_ok || !a || !b) {
      if (r.why.empty()) {
        r.why = "no usable pair of GPUs";
      }
      return r;
    }
    for (const gpu_info_t *g : {a, b}) {
      if (g->hevc_encoder == hevc_enc_e::no) {
        r.why = (g->name.empty() ? std::string("a GPU") : g->name) + " has no HEVC encoder (each GPU encodes the eye it renders)";
        return r;
      }
    }
    r.usable = true;
    r.suitable = pair_is_ok;
    // §VR-DUAL-AUTO：指紋要的前兩張卡名稱與驅動版本（a、b 一定非空，見開頭的檢查）
    r.gpu0_name = a->name;
    r.gpu1_name = b->name;
    r.driver_version = !a->driver_version.empty() ? a->driver_version : b->driver_version;
    return r;
  }

  /// §VR-DUAL-AV1：雙顯卡 AV1 開啟失敗的獨立紀錄（絕不寫進 NvencCuda::av1_support 快取，避免單卡 AV1 被暫時占用拖累到 server 重啟）。
  /// §REVIEW-1223 R5-4：開不起來多半是暫時的（編碼 session 用完、顯示記憶體不足），所以隔 k_cooldown 之後的下一場再試；
  /// 連續 k_max_failures 次都不行才停用到 server 重啟。查到那張卡沒有 AV1 是固定的事實，直接停用。開成功一次就從頭算。
  class dual_av1_failure_log_t {
  public:
    using clock = std::chrono::steady_clock;
    static constexpr std::chrono::minutes k_cooldown {10};
    static constexpr int k_max_failures = 3;

    struct verdict_t {
      int failures = 0;  ///< 連續第幾次
      bool disabled = false;  ///< 這次 server 執行期間不再試
    };

    /// 開不起來。冷卻中又失敗（同一場重建編碼器）算同一次
    verdict_t mark_failed(int cuda_device, clock::time_point now = clock::now()) {
      if (cuda_device < 0) {
        return {};
      }
      std::lock_guard lock(mu_);
      auto &e = failed_[cuda_device];
      if (e.failures == 0 || now >= e.retry_at) {
        ++e.failures;
        e.retry_at = now + k_cooldown;
      }
      e.disabled = e.disabled || e.failures >= k_max_failures;
      return {e.failures, e.disabled};
    }

    /// 那張卡沒有 AV1 編碼器：不再試
    void mark_unsupported(int cuda_device) {
      if (cuda_device < 0) {
        return;
      }
      std::lock_guard lock(mu_);
      failed_[cuda_device].disabled = true;
    }

    /// 雙顯卡 AV1 在這張卡上開成功
    void mark_ok(int cuda_device) {
      std::lock_guard lock(mu_);
      if (const auto it = failed_.find(cuda_device); it != failed_.end() && !it->second.disabled) {
        failed_.erase(it);
      }
    }

    /// 現在不該試：停用了，或還在冷卻
    bool has_failed(int cuda_device, clock::time_point now = clock::now()) const {
      std::lock_guard lock(mu_);
      return blocked_locked(cuda_device, now);
    }

    bool any_failed(int dev0, int dev1, clock::time_point now = clock::now()) const {
      std::lock_guard lock(mu_);
      return blocked_locked(dev0, now) || blocked_locked(dev1, now);
    }

    void clear() {
      std::lock_guard lock(mu_);
      failed_.clear();
    }

  private:
    struct entry_t {
      int failures = 0;
      bool disabled = false;
      clock::time_point retry_at {};
    };

    bool blocked_locked(int cuda_device, clock::time_point now) const {
      const auto it = cuda_device < 0 ? failed_.end() : failed_.find(cuda_device);
      return it != failed_.end() && (it->second.disabled || now < it->second.retry_at);
    }

    mutable std::mutex mu_;
    std::map<int, entry_t> failed_;
  };

  inline dual_av1_failure_log_t &dual_av1_failures() {
    static dual_av1_failure_log_t log;
    return log;
  }

  /// §VR-DUAL-AV1：/serverinfo 要不要宣告 VIPLE_VR_SERVER_CAP_DUAL_AV1（0x8000）的純函式判斷。
  struct dual_av1_server_cap_inputs_t {
    bool is_windows = false;            ///< Windows 平台（雙卡 AV1 只在 Windows runtime 路徑）
    bool av1_allowed = false;           ///< ::vr::av1_allowed(...) 成立
    bool capture_supports_av1 = false;  ///< ::vr::av1_capture_supported 成立
    bool host_dual_enabled = false;     ///< 雙顯卡未被主機停用（含 PCVR、vr_dual_gpu 與 vr_windows_runtime_path）
    bool gpus_usable = false;           ///< 有兩張可用 NVIDIA 卡（query_gpu_pair().usable）
    int gpu0_av1 = -1;                  ///< 第一張實際編碼卡 av1_support（1 有、0 無、-1 未知）
    int gpu1_av1 = -1;                  ///< 第二張實際編碼卡 av1_support（1 有、0 無、-1 未知）
    bool dual_av1_failed = false;       ///< 雙卡 AV1 獨立失敗紀錄是否已標記任一張卡失敗
  };

  constexpr bool should_advertise_dual_av1(const dual_av1_server_cap_inputs_t &in) {
    return in.is_windows && in.av1_allowed && in.capture_supports_av1 && in.host_dual_enabled &&
           in.gpus_usable && in.gpu0_av1 == 1 && in.gpu1_av1 == 1 && !in.dual_av1_failed;
  }

  /// §VR-DUAL-AV1：一卡一眼要不要用 AV1 的純函式判斷（不看顯卡型號或名單，只看能力查詢結果）。
  /// 只有「client 選 AV1 ＋ 平台擷取支援 ＋ client 宣告 VIPLE_VR_CLIENT_CAP_DUAL_AV1 ＋ 兩張實際編碼卡皆支援 AV1」全成立才回 true。
  struct dual_av1_inputs_t {
    bool client_chose_av1 = false;  ///< client 選 AV1（且 server 允許 VR AV1）
    bool client_cap_dual_av1 = false;  ///< client 在 vrCaps 宣告 VIPLE_VR_CLIENT_CAP_DUAL_AV1
    int gpu0_av1 = -1;  ///< 第一張實際編碼卡的 av1_support（1 有、0 無、-1 未知）
    int gpu1_av1 = -1;  ///< 第二張實際編碼卡的 av1_support（1 有、0 無、-1 未知）
    bool capture_supports_av1 = false;  ///< 此平台 VR 擷取／編碼路徑收 AV1（Windows runtime 路徑）
    bool dual_av1_failed = false;  ///< 雙卡 AV1 獨立失敗紀錄是否已標記任一張編碼卡失敗
  };

  struct dual_av1_decision_t {
    bool use_av1 = false;
    const char *reason = "";  ///< 英文短因，供 [VIPLE-VR-DUAL] log 印出
  };

  inline dual_av1_decision_t decide_dual_av1(const dual_av1_inputs_t &in) {
    if (!in.client_chose_av1) {
      return {false, "client did not choose AV1"};
    }
    if (!in.capture_supports_av1) {
      return {false, "this host capture path does not support AV1"};
    }
    if (!in.client_cap_dual_av1) {
      return {false, "client did not declare dual-AV1 capability (vrCaps 0x800)"};
    }
    const bool ok0 = in.gpu0_av1 == 1;
    const bool ok1 = in.gpu1_av1 == 1;
    if (!ok0 && !ok1) {
      if (in.gpu0_av1 == 0 && in.gpu1_av1 == 0) {
        return {false, "neither encoding GPU supports AV1 NVENC"};
      }
      return {false, "AV1 NVENC support is missing or unknown on both encoding GPUs"};
    }
    if (!ok0) {
      return {false, in.gpu0_av1 == 0 ? "first encoding GPU has no AV1 NVENC" : "first encoding GPU AV1 NVENC support is unknown"};
    }
    if (!ok1) {
      return {false, in.gpu1_av1 == 0 ? "second encoding GPU has no AV1 NVENC" : "second encoding GPU AV1 NVENC support is unknown"};
    }
    if (in.dual_av1_failed) {
      return {false, "dual-GPU AV1 encoder failed earlier on one of the encoding GPUs"};
    }
    return {true, "client chose AV1, declared dual-AV1 capability, and both encoding GPUs support AV1 NVENC"};
  }

  struct decision_inputs_t {
    bool client_dual = false;  ///< client 解得了 HEVC 的一幀兩張
    client_mode_e client_mode = client_mode_e::automatic;  ///< client 帶的 vrDualGpu（auto｜on｜off）
    bool pcvr = false;
    bool hevc = false;
    std::string host_disabled;  ///< 主機設定關掉了這個功能：放那個設定的說明；空＝沒關
    uint32_t steam_appid = 0;
    bool gpus_usable = false;  ///< pair_state_t::usable
    bool gpus_suitable = false;  ///< pair_state_t::suitable（只擋「自動」）
    std::string gpus_why;
    bool auto_all_games = false;  ///< 「自動」對所有遊戲開放（viple_vr_ipc::kAutoDualAllGames）
    bool known_game = false;  ///< 有已知的 layer 設定（vr_dualgpu_profiles.h）
    bool failed_before = false;  ///< 失敗紀錄在這個模式下擋著（vr_compat.h 的 step_blocked）
    uint8_t failed_code = VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE;
    std::string failed_reason;
    bool platform_ok = false;  ///< Linux 主機；或 Windows 的 runtime 路徑收得了這一場（vr_win_runtime_policy.h 的 decide()）
    uint8_t platform_code = VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION;
    std::string platform_why;
    bool dual_av1 = false;  ///< §VR-DUAL-AV1：decide_dual_av1().use_av1 成立（預設 false，與原本 HEVC 行為相同）
    /// §VR-DUAL-AUTO：「自動」用這台主機的量測紀錄（已由呼叫端比對過指紋，同方式最近三場的中位數）。
    /// 都沒有（nullopt）＝照舊的行為：同級卡用兩張卡、強弱配用一張卡。
    std::optional<record_t> auto_one;
    std::optional<record_t> auto_split;
    bool auto_prev_dual = false;  ///< 上一次「自動」選了兩張卡（比較的遲滯用）
    /// 假輸入探測（要不要查顯示卡／平台）時關掉：探測問的是「其他條件都成立時會不會用兩張卡」，
    /// 自動量測選的一張卡（量單卡一次）不該讓探測以為硬性條件不成立
    bool auto_records_apply = true;
  };

  struct decision_t {
    bool dual = false;
    uint8_t code = VIPLE_VR_DUAL_UNAVAIL_OTHER;  ///< dual＝false 時的原因（VIPLE_VR_DUAL_UNAVAIL_*）；dual＝true 時是 0
    std::string reason_text;  ///< log 用
  };

  /// 順序：便宜的、說得最準的在前，要讀遊戲檔案的平台條件放最後（單卡主機不會為了這個判斷去讀遊戲資料夾）
  inline decision_t decide(const decision_inputs_t &in) {
    auto single = [](uint8_t code, std::string why) {
      return decision_t {false, code, std::move(why)};
    };
    if (!in.pcvr) {
      return single(VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, "not a PC VR session");
    }
    if (in.client_mode == client_mode_e::off) {
      return single(VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF, "client turned dual-GPU VR off");
    }
    if (!in.client_dual && !in.dual_av1) {
      return single(VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER, "client does not decode two pictures per frame in HEVC");
    }
    if (!in.hevc && !in.dual_av1) {
      return single(VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, "needs HEVC");
    }
    if (!in.host_disabled.empty()) {
      return single(VIPLE_VR_DUAL_UNAVAIL_DISABLED, in.host_disabled);
    }
    if (in.steam_appid == 0) {
      return single(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "not a Steam game");
    }
    if (!in.gpus_usable) {
      return single(VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU, in.gpus_why.empty() ? std::string("no usable pair of GPUs") : in.gpus_why);
    }
    const bool on = in.client_mode == client_mode_e::on;
    if (!on && !in.gpus_suitable) {
      // §VR-DUAL-AUTO：強弱配（pair_ok 不成立）時「自動」自己不試兩張卡。只有使用者選「啟用」留下的
      // 兩張卡紀錄加上單卡紀錄、而且比較判兩張卡贏，才放行到下面的判斷；其他照舊用一張卡（代碼 PAIR）
      const bool records_win = in.auto_records_apply && in.client_mode == client_mode_e::automatic &&
                               auto_choose(false, in.auto_one, in.auto_split, in.auto_prev_dual).dual;
      if (!records_win) {
        return single(VIPLE_VR_DUAL_UNAVAIL_PAIR, in.gpus_why.empty() ? std::string("the two GPUs are not a suitable pair") : in.gpus_why);
      }
    }
    if (!on && !in.auto_all_games && !in.known_game) {
      return single(VIPLE_VR_DUAL_UNAVAIL_OTHER, "automatic only uses two GPUs for games with known settings; choose On to use them for this game");
    }
    if (in.failed_before) {
      return single(in.failed_code, in.failed_reason.empty() ? std::string("one GPU per eye failed for this game before") : in.failed_reason);
    }
    if (!in.platform_ok) {
      return single(in.platform_code, in.platform_why.empty() ? std::string("this host cannot run the session through the VipleStream runtime") : in.platform_why);
    }
    // §VR-DUAL-AUTO：「自動」照這台主機的量測結果選（相容性階梯的失敗紀錄已在上面先擋，優先於這裡）。
    // 「啟用」「關閉」完全不受影響（off 已在開頭回一張卡，on 不走這段）。自動選單卡時代碼用 OTHER：
    // 不是做不到、也不是配不起來，是量測說這一場用兩張卡不划算（原因字串寫得出兩筆數字）。
    std::string auto_note;
    if (!on && in.auto_records_apply) {
      const auto_verdict_t v = auto_choose(in.gpus_suitable, in.auto_one, in.auto_split, in.auto_prev_dual);
      if (!v.dual) {
        return single(VIPLE_VR_DUAL_UNAVAIL_OTHER, std::string("automatic measured on this host: ") + v.why);
      }
      auto_note = std::string("; automatic measured: ") + v.why;
    }
    if (on && !in.gpus_suitable) {
      // 不合適不是做不到：使用者選了「啟用」就照用，只在 log 留一行
      return {true, 0, "client asked for two GPUs; using a pair that automatic would not (" + in.gpus_why + ")"};
    }
    return {true, 0, std::string(on ? "client asked for two GPUs" : in.known_game ? "automatic, game has known settings" : "automatic") + "; " + in.gpus_why + auto_note};
  }

}  // namespace vr::dualgpu
