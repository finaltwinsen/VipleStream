/**
 * @file src/platform/linux/vr_gpu_probe.h
 * @brief §VR-DUALGPU：一卡一眼的「雙卡」條件。dlopen 驅動附的 libnvidia-ml.so.1（NVML），不帶 NVIDIA 標頭、不需要 root。
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "src/vr/vr_compat_health.h"
#include "src/vr/vr_dualgpu_decision.h"

namespace platf::linux_vr {

  struct dual_gpu_probe_t {
    bool nvml = false;  ///< 載得到 NVML
    std::vector<::vr::dualgpu::gpu_info_t> gpus;  ///< 依 NVML 的編號
    bool ok = false;  ///< 前兩張符合 pair_ok()
    std::string why;
  };

  /// 探一次（約幾十毫秒）；結果快取 30 秒
  dual_gpu_probe_t probe_dual_gpu();

  /// §XID-ATTRIB：右眼編碼器那張卡的 PCI 位址（"0000:01:00.0" 這種字串）。查不到回 false、*why 放原因。
  /// Linux／Windows 共用同一支介面，實作在各自的 vr_gpu_probe.cpp／vr_win_gpu_probe.cpp。
  bool second_eye_gpu_pci(std::string *out, std::string *why = nullptr);

  /// §VR-DUALGPU B5：顯示卡的 Xid（驅動回報的 GPU 錯誤）
  struct xid_event_t {
    unsigned int gpu_index = 0;      ///< NVML 編號
    unsigned long long xid = 0;
    std::string pci;                 ///< 出事那張卡的 PCI 位址（NVML busId；查不到＝空）。§XID-ATTRIB：跟右眼編碼器那張卡比對
  };

  /**
   * §VR-DUALGPU B5：場次期間聽 NVML 的 Xid 事件（nvmlEventSetCreate＋nvmlEventTypeXidCriticalError；一般使用者可用，
   * 不必讀核心 log）。只看前 gpu_count 張卡。背景執行緒每 0.5 秒醒一次，stop()／解構時收掉。
   */
  class xid_watch_t {
  public:
    xid_watch_t() = default;
    ~xid_watch_t();
    xid_watch_t(const xid_watch_t &) = delete;
    xid_watch_t &operator=(const xid_watch_t &) = delete;

    /// 開始聽。失敗（沒有 NVML、驅動不支援事件）回 false、*why 放原因；呼叫端改靠「擷取沒有幀」的後備判斷
    bool start(unsigned int gpu_count, std::string *why);
    void stop();
    /// 取出一個還沒取過的事件；沒有回 false
    bool poll(xid_event_t *out);

  private:
    struct impl_t;
    impl_t *impl_ = nullptr;
  };

  /// 解析 NVML 回傳的 "GPU-xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" 為 16 位元組 UUID；格式不符回 false
  inline bool parse_nvml_uuid(std::string_view s, uint8_t out[16]) {
    if (out == nullptr) {
      return false;
    }
    if (s.starts_with("GPU-") || s.starts_with("gpu-")) {
      s.remove_prefix(4);
    }
    int byte_idx = 0;
    int hi = -1;
    for (const char ch : s) {
      if (ch == '-') {
        continue;
      }
      int nib = -1;
      if (ch >= '0' && ch <= '9') {
        nib = ch - '0';
      } else if (ch >= 'a' && ch <= 'f') {
        nib = ch - 'a' + 10;
      } else if (ch >= 'A' && ch <= 'F') {
        nib = ch - 'A' + 10;
      } else {
        return false;
      }
      if (hi < 0) {
        hi = nib;
      } else {
        if (byte_idx >= 16) {
          return false;
        }
        out[byte_idx++] = static_cast<uint8_t>((hi << 4) | nib);
        hi = -1;
      }
    }
    return hi < 0 && byte_idx == 16;
  }

  /**
   * @brief §VR-COMPAT（dual_overheat）：一卡一眼場次期間讀取第二張 NVIDIA GPU 的溫度、節流狀態與開局門檻（°C）。
   *        載不到 NVML 或不足 2 張卡時 start() 回 false，之後 read_second_gpu() 一律回 nullopt（跳過過熱檢查）。
   */
  struct gpu_thermal_reading_t {
    std::optional<int> temp_c;
    std::optional<uint64_t> throttle_reasons;
    ::vr::compat::gpu_thermal_limits_t limits;
    bool matched_by_uuid = false;
  };

  class temp_watch_t {
  public:
    temp_watch_t() = default;
    ~temp_watch_t();
    temp_watch_t(const temp_watch_t &) = delete;
    temp_watch_t &operator=(const temp_watch_t &) = delete;

    bool start();
    void stop();
    /// 讀第二張卡溫度、時脈節流原因與開局讀到的溫度門檻。uuid16 非空且非全 0 時優先比對右眼擷取 UUID，否則用 NVML index 1。失敗回 nullopt
    std::optional<gpu_thermal_reading_t> read_second_gpu(const uint8_t uuid16[16] = nullptr);
    /// 相容保留：只回溫度（°C）
    std::optional<int> read_second_gpu_c(const uint8_t uuid16[16] = nullptr) {
      const auto r = read_second_gpu(uuid16);
      return r ? r->temp_c : std::nullopt;
    }

  private:
    struct impl_t;
    impl_t *impl_ = nullptr;
  };

  /// §VR-COMPAT：檢查跑這一場的 GPU（uuid16 非空且非全 0 時只查該張；否則查全部 NVIDIA GPU）
  /// 是否被鎖時脈或限功耗低於預設（dev/test 環境）；NVML 不可用時回 eligible=true。
  struct gpu_baseline_eligibility_t {
    bool eligible = true;
    std::string why;
  };

  gpu_baseline_eligibility_t check_baseline_gpu_eligibility(const uint8_t uuid16[16] = nullptr);

}  // namespace platf::linux_vr
