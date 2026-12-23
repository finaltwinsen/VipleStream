/**
 * @file src/display_mode_pick.h
 * @brief §H.4-SNAP：從顯示器的模式表挑一個設得下去的模式（純函式，沒有平台相依，單元測試直接 include）。
 *
 * Windows 設定顯示模式時，要求的解析度或更新率只要不在目標顯示器的模式表裡就整個失敗（錯誤 1610），
 * 連解析度都不切，場次只好照桌面原本的模式串流。這裡把要求對到表裡最接近的模式：
 *   - 解析度在表裡：解析度不動；更新率差不到 1 Hz 視為有，否則取 ≥ 要求值的最小者，沒有就取最高。
 *   - 解析度不在表裡，依序：
 *     1. 長寬比完全相同、比要求大（每邊最多 2 倍）的：桌面照要求的比例排版，縮小後填滿整個畫面。
 *        1366x768 不是剛好的 16:9，縮成 1280x720 時差半條線，整張畫面跟著重新取樣。
 *     2. 長寬比差 1% 內的；3. 全部。
 *     同一級取寬高相對差距總和最小的（同分取面積大的），更新率再照上一條挑。
 * 編碼的解析度與 fps 仍照 client 要求（擷取端自己縮放與節拍），被調整的只有顯示器模式。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace display_mode_pick {
  /// 長寬比差在這個比例以內算相同（1366x768 與 1360x768 都算 16:9）。
  inline constexpr double k_aspect_tolerance = 0.01;
  /// 比例完全相同的較大模式，每邊最多放大到這個倍數（720p 的要求最多用到 1440p，不會為了比例把桌面設成 4K）。
  inline constexpr double k_exact_max_scale = 2.0;

  struct entry_t {
    unsigned int width;
    unsigned int height;
    unsigned int hz;
  };

  struct pick_t {
    bool found = false;  ///< false＝模式表是空的或沒有要求解析度，呼叫端照原本的要求去設
    bool resolution_changed = false;
    bool refresh_changed = false;
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int hz = 0;  ///< 0＝沒有要求更新率（requested_hz <= 0），呼叫端不要改更新率
  };

  /// 更新率：差不到 1 Hz 的算符合（59.94 對 60）；否則先取要求值整數倍（差 1 Hz 內）中最小的，
  /// 再來才是 ≥ 要求值的最小者；都比要求低就取最高。
  /// §FRUC-HZ-MULT（12-18）：補幀把 144 減半成 72 時，VDD 沒有 72 Hz，原本挑到 90 Hz；
  /// 90 Hz 的桌面抓 72 fps 每 4 張就重複一張，擷取節拍本身不均，client 補出來的畫面就跳格。
  /// 整數倍（144 Hz）時每張擷取都對到一次桌面更新。
  /// @return 0＝rates 是空的或沒有要求更新率；exact 回報表裡有沒有符合的。
  inline unsigned int pick_refresh(const std::vector<unsigned int> &rates, double requested_hz, bool &exact) {
    exact = false;
    if (rates.empty() || !(requested_hz > 0.0)) {
      return 0;
    }
    unsigned int best_ge = 0;
    unsigned int best_mult = 0;
    unsigned int highest = 0;
    unsigned int nearest = 0;
    for (const auto r : rates) {
      if (std::abs(static_cast<double>(r) - requested_hz) < 1.0) {
        if (!exact || std::abs(static_cast<double>(r) - requested_hz) < std::abs(static_cast<double>(nearest) - requested_hz)) {
          nearest = r;
        }
        exact = true;
      }
      if (static_cast<double>(r) >= requested_hz && (best_ge == 0 || r < best_ge)) {
        best_ge = r;
      }
      const double k = std::round(static_cast<double>(r) / requested_hz);
      if (k >= 2.0 && std::abs(static_cast<double>(r) - k * requested_hz) < 1.0 && (best_mult == 0 || r < best_mult)) {
        best_mult = r;
      }
      if (r > highest) {
        highest = r;
      }
    }
    if (exact) {
      return nearest;
    }
    if (best_mult) {
      return best_mult;
    }
    return best_ge ? best_ge : highest;
  }

  /**
   * @param modes         目標顯示器的模式表（呼叫端先濾掉交錯與更新率 ≤ 1 的項目）。
   * @param want_w,want_h 要求的解析度；任一為 0 時回傳 found=false。
   * @param requested_hz  要求的更新率；≤ 0＝沒有要求，只處理解析度。
   * @param prefer_exact_larger  false＝略過第 1 級，只照差距挑（套用失敗後換模式用：設不上去的多半是頻寬或驅動
   *                      的限制，這時不該優先往更大的解析度試）。
   */
  inline pick_t pick(const std::vector<entry_t> &modes, unsigned int want_w, unsigned int want_h, double requested_hz, bool prefer_exact_larger = true) {
    pick_t out;
    if (modes.empty() || want_w == 0 || want_h == 0) {
      return out;
    }

    // 先找要用的解析度：表裡有就用它，沒有就取最接近的。
    bool have_res = false;
    for (const auto &m : modes) {
      if (m.width == want_w && m.height == want_h) {
        have_res = true;
        break;
      }
    }
    unsigned int use_w = want_w;
    unsigned int use_h = want_h;
    if (!have_res) {
      double best_score = -1.0;
      unsigned long long best_area = 0;
      int best_tier = 0;
      const double want_aspect = static_cast<double>(want_w) / want_h;
      for (const auto &m : modes) {
        if (m.width == 0 || m.height == 0) {
          continue;
        }
        const double dw = std::abs(static_cast<double>(m.width) - want_w) / want_w;
        const double dh = std::abs(static_cast<double>(m.height) - want_h) / want_h;
        const double score = dw + dh;
        const unsigned long long area = static_cast<unsigned long long>(m.width) * m.height;
        // 長寬比相同（差 1% 內，1366x768 算 16:9）的優先：比例不同的話擷取端縮放時會補黑邊，
        // 桌面與遊戲也會照另一個比例排版；原本切換失敗時至少還是桌面自己的比例。
        const bool same_aspect = std::abs(static_cast<double>(m.width) / m.height - want_aspect) <= want_aspect * k_aspect_tolerance;
        const bool exact_larger = prefer_exact_larger && m.width > want_w && m.width / k_exact_max_scale <= want_w &&
                                  static_cast<unsigned long long>(m.width) * want_h == static_cast<unsigned long long>(m.height) * want_w;
        const int tier = exact_larger ? 2 : same_aspect ? 1 : 0;
        if (tier != best_tier && best_score >= 0.0) {
          if (tier < best_tier) {
            continue;
          }
          best_score = -1.0;  // 第一個更好的等級：前面等級較低的候選作廢
        }
        if (best_score < 0.0 || score < best_score || (score == best_score && area > best_area)) {
          best_tier = tier;
          best_score = score;
          best_area = area;
          use_w = m.width;
          use_h = m.height;
        }
      }
      if (best_score < 0.0) {
        return out;
      }
    }

    std::vector<unsigned int> rates;
    for (const auto &m : modes) {
      if (m.width == use_w && m.height == use_h) {
        rates.push_back(m.hz);
      }
    }
    bool exact = false;
    const unsigned int hz = pick_refresh(rates, requested_hz, exact);

    out.found = true;
    out.width = use_w;
    out.height = use_h;
    out.resolution_changed = !have_res;
    out.hz = hz;
    // 表裡有差不到 1 Hz 的更新率時不動它（原本的行為：59.94 的要求照原值交給系統）。
    out.refresh_changed = hz != 0 && !exact;
    return out;
  }

  /**
   * §H.4-DIAG：套用顯示模式失敗時給 log 用的一句話（英文），說明要求的模式在不在模式表裡。
   * 光看 Windows 回的錯誤碼（ERROR_GEN_FAILURE 或 1610）分不出「模式不在表裡」與「在表裡但系統不肯設」，這兩種的處理方向完全不同。
   *   - 解析度在表裡：列出該解析度的更新率，並說明要求的更新率有沒有（差不到 1 Hz 算有，跟 pick_refresh 一致）。
   *   - 解析度不在表裡：列出最接近的幾個解析度與各自的更新率（寬高相對差距總和小的在前，同分面積大的在前；
   *     只看尺寸，不像 pick() 會優先同長寬比，所以第一個不一定是 pick() 挑的那個）。
   * @param modes         目標顯示器的模式表（同 pick()）。
   * @param requested_hz  ≤ 0＝沒有要求更新率。
   * @param max_nearest   解析度不在表裡時最多列幾個。
   */
  inline std::string describe(const std::vector<entry_t> &modes, unsigned int want_w, unsigned int want_h, double requested_hz, std::size_t max_nearest = 4) {
    if (modes.empty()) {
      return "mode list is empty";
    }

    struct res_t {
      unsigned int width;
      unsigned int height;
      std::vector<unsigned int> rates;
      double score;
    };
    std::vector<res_t> table;
    for (const auto &m : modes) {
      if (m.width == 0 || m.height == 0) {
        continue;
      }
      auto it = std::find_if(table.begin(), table.end(), [&m](const res_t &r) {
        return r.width == m.width && r.height == m.height;
      });
      if (it == table.end()) {
        double score = 0.0;
        if (want_w != 0 && want_h != 0) {
          score = std::abs(static_cast<double>(m.width) - want_w) / want_w + std::abs(static_cast<double>(m.height) - want_h) / want_h;
        }
        table.push_back({m.width, m.height, {}, score});
        it = table.end() - 1;
      }
      if (std::find(it->rates.begin(), it->rates.end(), m.hz) == it->rates.end()) {
        it->rates.push_back(m.hz);
      }
    }

    const auto rates_text = [](std::vector<unsigned int> rates) {
      std::sort(rates.begin(), rates.end());
      std::string text;
      for (const auto r : rates) {
        if (!text.empty()) {
          text += '/';
        }
        text += std::to_string(r);
      }
      return text;
    };

    const std::string total = std::to_string(modes.size()) + " modes, " + std::to_string(table.size()) + " resolutions";
    if (want_w == 0 || want_h == 0) {
      return "no resolution requested (" + total + ")";
    }

    const std::string want = std::to_string(want_w) + "x" + std::to_string(want_h);
    const auto have = std::find_if(table.begin(), table.end(), [&](const res_t &r) {
      return r.width == want_w && r.height == want_h;
    });
    if (have != table.end()) {
      std::string text = want + " is listed with " + rates_text(have->rates) + " Hz";
      if (requested_hz > 0.0) {
        bool exact = false;
        pick_refresh(have->rates, requested_hz, exact);
        text += exact ? "; requested refresh rate is listed" : "; requested refresh rate is NOT listed";
      }
      return text + " (" + total + ")";
    }

    std::stable_sort(table.begin(), table.end(), [](const res_t &a, const res_t &b) {
      if (a.score != b.score) {
        return a.score < b.score;
      }
      return static_cast<unsigned long long>(a.width) * a.height > static_cast<unsigned long long>(b.width) * b.height;
    });
    std::string text = want + " is NOT listed; nearest by size:";
    for (std::size_t i = 0; i < table.size() && i < max_nearest; ++i) {
      text += (i == 0 ? " " : ", ") + std::to_string(table[i].width) + "x" + std::to_string(table[i].height) + "@" + rates_text(table[i].rates);
    }
    return text + " (" + total + ")";
  }

  enum class fallback_e {
    try_mode,
    topology_only,
    give_up
  };

  struct fallback_t {
    fallback_e action = fallback_e::give_up;
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int hz = 0;
  };

  /**
   * §RES-FALLBACK（LD-012）：套用顯示模式失敗後決定下一步。
   * @param modes         目前列得到的模式表（裝置未啟用或列不到＝空）。
   * @param want_w,want_h 原先要求的解析度。
   * @param requested_hz  原先要求的更新率；≤ 0＝沒有要求更新率。
   * @param tried         已經試過、失敗的模式（含第一次）；hz == 0 代表沒要求更新率，同解析度全算試過。
   * @param topology_done    是否已經套過只套拓撲（不含解析度／更新率）。
   * @param deadline_reached 是否已超過重試時間上限（true＝不再嘗試新模式，拓撲未套時仍回傳 topology_only）。
   */
  inline fallback_t next_fallback(
    const std::vector<entry_t> &modes,
    unsigned int want_w,
    unsigned int want_h,
    double requested_hz,
    const std::vector<entry_t> &tried,
    bool topology_done,
    bool deadline_reached = false
  ) {
    if (!deadline_reached && !modes.empty() && tried.size() < 3) {
      std::vector<entry_t> remaining;
      remaining.reserve(modes.size());
      for (const auto &m : modes) {
        const bool already_tried = std::any_of(tried.begin(), tried.end(), [&m](const entry_t &t) {
          return m.width == t.width && m.height == t.height && (t.hz == 0 || m.hz == t.hz);
        });
        if (!already_tried) {
          remaining.push_back(m);
        }
      }
      if (!remaining.empty()) {
        const auto picked = pick(remaining, want_w, want_h, requested_hz, false);
        if (picked.found) {
          return {fallback_e::try_mode, picked.width, picked.height, picked.hz};
        }
      }
    }
    if (!topology_done) {
      return {fallback_e::topology_only, 0, 0, 0};
    }
    return {fallback_e::give_up, 0, 0, 0};
  }
}  // namespace display_mode_pick
