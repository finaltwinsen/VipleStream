/**
 * @file src/platform/windows/gpu_load.cpp
 * @brief §FRUC-HOSTHZ：Windows 的顯示卡使用率（PDH 的 3D 引擎計數器）。
 */
// clang-format off
#include <winsock2.h>
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
// clang-format on

#include <algorithm>
#include <map>
#include <string_view>
#include <vector>

#include "src/gpu_load.h"

using namespace std::literals;

namespace gpu_load {
  namespace {
    /// 兩次 sample() 之間最忙的那個 3D 引擎的平均使用率（任何廠牌都有的 Windows 計數器）
    class windows_sampler_t : public sampler_t {
    public:
      windows_sampler_t() {
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
          query_ = nullptr;
          return;
        }
        if (PdhAddEnglishCounterW(query_, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &counter_) != ERROR_SUCCESS) {
          PdhCloseQuery(query_);
          query_ = nullptr;
          return;
        }
        PdhCollectQueryData(query_);  // 使用率要兩次取樣相減，第一次只是起點
      }

      ~windows_sampler_t() override {
        if (query_) {
          PdhCloseQuery(query_);
        }
      }

      std::optional<double> sample() override {
        if (!query_ || PdhCollectQueryData(query_) != ERROR_SUCCESS) {
          return std::nullopt;
        }
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA) || !bytes) {
          return std::nullopt;
        }
        std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> buffer(bytes / sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) + 1);
        bytes = static_cast<DWORD>(buffer.size() * sizeof(PDH_FMT_COUNTERVALUE_ITEM_W));
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, buffer.data()) != ERROR_SUCCESS) {
          return std::nullopt;
        }
        // 名稱是 pid_<行程>_luid_<顯示卡>_phys_<n>_eng_<n>_engtype_3D：同一張卡同一個引擎的各行程加起來
        std::map<std::wstring_view, double> engines;
        for (DWORD i = 0; i < count; ++i) {
          const auto &it = buffer[i];
          if (it.FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && it.FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) {
            continue;
          }
          const std::wstring_view instance {it.szName};
          const auto at = instance.find(L"luid_"sv);
          if (at != std::wstring_view::npos) {
            engines[instance.substr(at)] += it.FmtValue.doubleValue;
          }
        }
        if (engines.empty()) {
          return std::nullopt;
        }
        double top = 0;
        for (const auto &[engine, pct] : engines) {
          top = std::max(top, pct);
        }
        return std::min(top, 100.0);
      }

    private:
      PDH_HQUERY query_ = nullptr;
      PDH_HCOUNTER counter_ = nullptr;
    };
  }  // namespace

  std::unique_ptr<sampler_t> make() {
    return std::make_unique<windows_sampler_t>();
  }
}  // namespace gpu_load
