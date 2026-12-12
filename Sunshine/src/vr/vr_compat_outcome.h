/**
 * @file src/vr/vr_compat_outcome.h
 * @brief §VR-COMPAT-LOGDROP（2026-12-09）：PCVR 遊戲單次啟動結果行的純邏輯組裝與字元過濾。
 *        不依賴 Boost、nlohmann 與 server 全域狀態，單元測試直接打（tests/unit/test_vr_compat_outcome.cpp）。
 *        絕不輸出路徑、使用者名稱、主機名稱、遊戲名稱或任何自由文字。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "vr_compat.h"

namespace vr::compat {

  inline constexpr std::size_t kMaxOutcomeChecks = 6;

  enum class os_e : uint8_t {
    win,
    linux_os,  ///< 不用 linux：避免與 GCC 內建巨集衝突
  };

  inline const char *os_name(os_e os) {
    return os == os_e::linux_os ? "linux" : "win";
  }

  enum class shim_e : uint8_t {
    none,
    opencomposite,
    xrizer,
    native,
  };

  inline const char *shim_name(shim_e s) {
    switch (s) {
      case shim_e::opencomposite:
        return "opencomposite";
      case shim_e::xrizer:
        return "xrizer";
      case shim_e::native:
        return "native";
      case shim_e::none:
        return "-";
    }
    return "-";
  }

  enum class result_e : uint8_t {
    ok,
    fallback,
    failed,
    aborted,
  };

  inline const char *result_name(result_e r) {
    switch (r) {
      case result_e::ok:
        return "ok";
      case result_e::fallback:
        return "fallback";
      case result_e::failed:
        return "failed";
      case result_e::aborted:
        return "aborted";
    }
    return "aborted";
  }

  enum class pair_e : uint8_t {
    none,
    dual,
    single,
  };

  inline const char *pair_name(pair_e p) {
    switch (p) {
      case pair_e::dual:
        return "dual";
      case pair_e::single:
        return "single";
      case pair_e::none:
        return "-";
    }
    return "-";
  }

  namespace outcome_detail {

    /// buildid 只收 1–20 位數字；含有其他字元（例如路徑、空白）一律退回 "?"
    inline std::string sanitize_build(std::string_view b) {
      if (b.empty() || b.size() > 20) {
        return "?";
      }
      for (const char c : b) {
        if (c < '0' || c > '9') {
          return "?";
        }
      }
      return std::string(b);
    }

    /// check 名稱只收小寫 ASCII 字母、數字、'_' 與 '-'（上限 32）；含有空白、斜線或其他字元就整段拒絕
    inline std::string sanitize_check(std::string_view c) {
      if (c.empty() || c.size() > 32) {
        return {};
      }
      for (const char ch : c) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) {
          return {};
        }
      }
      return std::string(c);
    }

  }  // namespace outcome_detail

  struct outcome_t {
    uint32_t appid = 0;
    std::string build;
    os_e os = os_e::win;
    shim_e shim = shim_e::none;
    step_e first = step_e::runtime;
    step_e final = step_e::runtime;
    result_e result = result_e::aborted;
    std::vector<std::string> checks;
    int64_t streamed_sec = 0;
    std::optional<double> mean_fps;
    std::optional<uint32_t> split_permille;
    int gpus = 1;
    pair_e pair = pair_e::none;
    std::optional<double> single_fps;  ///< §VR-COMPAT：若已知此 build 的單卡基準幀率則附加 single=
    std::string consist;  ///< §VR-DUAL-CONSIST：ok／warn／bad（只有一卡一眼場次有；空＝沒有取樣）
  };

  /// 記錄一項失敗檢查名稱：過濾不安全字元、去重、保留發生順序、最多 6 個
  inline void add_outcome_check(outcome_t &o, std::string_view check) {
    if (o.checks.size() >= kMaxOutcomeChecks) {
      return;
    }
    std::string clean = outcome_detail::sanitize_check(check);
    if (clean.empty()) {
      return;
    }
    if (std::find(o.checks.begin(), o.checks.end(), clean) != o.checks.end()) {
      return;
    }
    o.checks.push_back(std::move(clean));
  }

  /// §VR-COMPAT-LOGDROP：由「實際推出的幀數」與「第一張到最近一張的時間差（毫秒）」算平均幀率。
  /// 幀數不足 2（沒有間隔）或時間不足 1 秒回 nullopt（outcome 印 '-'）。
  inline std::optional<double> compute_mean_fps(uint64_t frames, int64_t span_ms) {
    if (frames < 2 || span_ms < 1000) {
      return std::nullopt;
    }
    const double fps = static_cast<double>(frames - 1) / (static_cast<double>(span_ms) / 1000.0);
    return std::isfinite(fps) && fps >= 0.0 ? std::optional<double>(fps) : std::nullopt;
  }

  /// 組裝單行 [VIPLE-VR-COMPAT] outcome；所有欄位皆嚴格白名單過濾，不含路徑／空白／自由文字
  inline std::string format_outcome(const outcome_t &o) {
    std::string checks_str;
    std::vector<std::string> unique_checks;
    unique_checks.reserve(kMaxOutcomeChecks);
    for (const auto &raw : o.checks) {
      if (unique_checks.size() >= kMaxOutcomeChecks) {
        break;
      }
      std::string clean = outcome_detail::sanitize_check(raw);
      if (clean.empty()) {
        continue;
      }
      if (std::find(unique_checks.begin(), unique_checks.end(), clean) != unique_checks.end()) {
        continue;
      }
      if (!checks_str.empty()) {
        checks_str.push_back(',');
      }
      checks_str += clean;
      unique_checks.push_back(std::move(clean));
    }
    if (checks_str.empty()) {
      checks_str = "-";
    }

    const int64_t streamed = o.streamed_sec > 0 ? o.streamed_sec : 0;

    std::string fps_str = "-";
    if (o.mean_fps && std::isfinite(*o.mean_fps) && *o.mean_fps >= 0.0) {
      char buf[32] {};
      const double clamped = std::min(*o.mean_fps, 9999.9);
      std::snprintf(buf, sizeof(buf), "%.1f", clamped);
      fps_str = buf;
    }

    std::string split_str = "-";
    if (o.final == step_e::dual && o.split_permille) {
      const uint32_t pm = std::min<uint32_t>(*o.split_permille, 1000u);
      split_str = std::to_string(pm);
    }

    const int gpus = o.gpus >= 2 ? 2 : 1;

    std::string out = "[VIPLE-VR-COMPAT] outcome";
    out += " appid=" + std::to_string(o.appid);
    out += " build=" + outcome_detail::sanitize_build(o.build);
    out += " os=" + std::string(os_name(o.os));
    out += " shim=" + std::string(shim_name(o.shim));
    out += " first=" + std::string(step_name(o.first));
    out += " final=" + std::string(step_name(o.final));
    out += " result=" + std::string(result_name(o.result));
    out += " checks=" + checks_str;
    out += " streamed=" + std::to_string(streamed);
    out += " fps=" + fps_str;
    out += " split=" + split_str;
    out += " gpus=" + std::to_string(gpus);
    out += " pair=" + std::string(pair_name(o.pair));
    if (!o.consist.empty()) {
      std::string consist_v;
      for (const char c : o.consist) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
          consist_v.push_back(c);
        }
      }
      if (!consist_v.empty()) {
        out += " consist=";
        out += consist_v;
      }
    }
    if (o.single_fps && std::isfinite(*o.single_fps) && *o.single_fps > 0.0) {
      char buf[32] {};
      const double clamped = std::min(*o.single_fps, 9999.9);
      std::snprintf(buf, sizeof(buf), "%.1f", clamped);
      out += " single=";
      out += buf;
    }
    return out;
  }

}  // namespace vr::compat
