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

}  // namespace platf::linux_vr
