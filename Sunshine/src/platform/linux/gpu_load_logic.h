/**
 * @file src/platform/linux/gpu_load_logic.h
 * @brief §FRUC-HOSTHZ：AMD 的 gpu_busy_percent 解析與 /sys/class/drm 掃描（純檔案邏輯，單元測試直接連）。
 */
#pragma once

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace gpu_load::linux_logic {
  /// 只認 card<數字>：/sys/class/drm 底下還有 card0-HDMI-A-1 之類的接頭項目，不能當成另一張卡。
  inline bool is_card_name(std::string_view name) {
    constexpr std::string_view prefix = "card";
    if (!name.starts_with(prefix) || name.size() == prefix.size()) {
      return false;
    }
    for (const char c : name.substr(prefix.size())) {
      if (c < '0' || c > '9') {
        return false;
      }
    }
    return true;
  }

  /// sysfs 的文字是整數百分比（可帶結尾換行）：只收 0～100，空檔、非數字、超過 100 都當讀不到。
  inline std::optional<double> parse_busy_percent(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
      text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
      text.remove_suffix(1);
    }
    if (text.empty()) {
      return std::nullopt;
    }
    unsigned int value = 0;
    const char *begin = text.data();
    const char *end = text.data() + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    if (parsed.ec != std::errc {} || parsed.ptr != end || value > 100) {
      return std::nullopt;
    }
    return static_cast<double>(value);
  }

  /// 掃描 drm_dir 下所有 card<數字>/device/gpu_busy_percent，取最大；路徑可由參數傳入（測試用假目錄）。
  inline std::optional<double> read_busy_percent(const std::filesystem::path &drm_dir) {
    std::error_code ec;
    std::optional<double> best;
    for (std::filesystem::directory_iterator it {drm_dir, ec}, end; !ec && it != end; it.increment(ec)) {
      if (!is_card_name(it->path().filename().string())) {
        continue;
      }
      std::ifstream file(it->path() / "device" / "gpu_busy_percent", std::ios::binary);
      if (!file) {
        continue;
      }
      const std::string text {std::istreambuf_iterator<char> {file}, std::istreambuf_iterator<char> {}};
      if (const auto pct = parse_busy_percent(text)) {
        best = best ? std::max(*best, *pct) : *pct;
      }
    }
    return best;
  }

  inline std::optional<double> read_busy_percent() {
    return read_busy_percent("/sys/class/drm");
  }
}  // namespace gpu_load::linux_logic
