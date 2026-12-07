/**
 * @file src/platform/linux/vr_gpu_probe.h
 * @brief §VR-DUALGPU：一卡一眼的「雙卡」條件。dlopen 驅動附的 libnvidia-ml.so.1（NVML），不帶 NVIDIA 標頭、不需要 root。
 */
#pragma once

// standard includes
#include <string>
#include <vector>

// local includes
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

  /// §VR-DUALGPU B5：顯示卡的 Xid（驅動回報的 GPU 錯誤）
  struct xid_event_t {
    unsigned int gpu_index = 0;  ///< NVML 編號
    unsigned long long xid = 0;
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

}  // namespace platf::linux_vr
