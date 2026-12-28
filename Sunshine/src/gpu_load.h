/**
 * @file src/gpu_load.h
 * @brief §FRUC-HOSTHZ：量測顯示卡使用率的共用介面（0～100）。Windows 用 PDH，Linux 用 NVML 與 sysfs。
 */
#pragma once

#include <memory>
#include <optional>

namespace gpu_load {
  class sampler_t {
  public:
    sampler_t() = default;
    virtual ~sampler_t() = default;
    sampler_t(const sampler_t &) = delete;
    sampler_t &operator=(const sampler_t &) = delete;

    /// 目前顯示卡使用率百分比（0～100）；這台主機量不到時回 nullopt。
    virtual std::optional<double> sample() = 0;
  };

  /// 建立平台的取樣器；量不到時 sample() 會回 nullopt，不影響呼叫端流程。
  std::unique_ptr<sampler_t> make();
}  // namespace gpu_load
