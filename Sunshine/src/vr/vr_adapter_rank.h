/**
 * @file src/vr/vr_adapter_rank.h
 * @brief §VR-ADAPTER-RANK：Windows 多顯示卡環境下自動挑選 PCVR 顯示卡的純函式規則。
 *
 * 僅依賴 C++ 標準函式庫（不含 Windows／DXGI 標頭），以便跨平台編譯單元測試。
 *
 * 對照 `Sunshine/src/platform/windows/display_vr.cpp` 的 `kmt_adapter_type()`：
 * `KMTQAITYPE_ADAPTERTYPE`（15）回傳的 `D3DKMT_ADAPTERTYPE` 旗標位元：
 *   - bit 0 (0x0001): RenderSupported（支援 3D 繪圖）
 *   - bit 1 (0x0002): DisplaySupported（支援顯示輸出）
 *   - bit 2 (0x0004): SoftwareDevice（軟體渲染器）
 *   - bit 3 (0x0008): PostDevice（開機 POST 裝置）
 *   - bit 4 (0x0010): HybridDiscrete（混合式架構中的獨立顯示卡）
 *   - bit 5 (0x0020): HybridIntegrated（混合式架構中的內建顯示卡）
 *   - bit 6 (0x0040): IndirectDisplayDevice（IddCx 虛擬顯示卡；display_vr.cpp 已先排除）
 */
#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace vr::adapter_rank {

  inline constexpr uint32_t k_vendor_nvidia = 0x10DEu;
  inline constexpr uint32_t k_vendor_amd = 0x1002u;
  inline constexpr uint32_t k_vendor_intel = 0x8086u;

  inline constexpr uint32_t k_kmt_render_supported = 1u << 0;
  inline constexpr uint32_t k_kmt_hybrid_discrete = 1u << 4;
  inline constexpr uint32_t k_kmt_hybrid_integrated = 1u << 5;
  inline constexpr uint32_t k_kmt_indirect_display = 1u << 6;

  /// 沒有 HybridDiscrete／HybridIntegrated 旗標時，專用顯示記憶體小於 1 GiB 視為內顯
  inline constexpr uint64_t k_igpu_vram_threshold = 1ull << 30;

  /// AMD APU 的 UMA 在 BIOS 可能設到 2～4 GiB 以上；同系統另有顯著較大的卡（>= 2 倍）時，
  /// 沒有 HybridDiscrete 旗標的非 NVIDIA 卡視為內顯（避免誤把雙 NVIDIA 中較小的獨顯降級）
  inline constexpr uint64_t k_uma_vram_ratio = 2ull;

  inline constexpr std::string_view k_probe_store_magic = "VIPLE-VR-PROBE-STORE\t1";
  inline constexpr size_t k_probe_store_entry_fields = 26;

  enum class tier_e : int {
    other = 0,
    integrated = 1,
    intel_discrete = 2,
    amd_discrete = 3,
    nvidia_discrete = 4,
  };

  struct candidate_t {
    uint32_t vendor_id = 0;
    uint64_t dedicated_vram = 0;
    std::optional<uint32_t> kmt_type;
    bool has_output = false;
    bool last_used = false;
  };

  struct result_t {
    size_t index = 0;
    std::string_view reason;
  };

  /// 硬體身分（跨重開機穩定；不包含 LUID）
  struct hw_id_t {
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t subsys_id = 0;
    uint32_t revision = 0;

    bool valid() const {
      return vendor_id != 0 || device_id != 0;
    }

    bool operator==(const hw_id_t &) const = default;
  };

  struct identity_t {
    hw_id_t hw;
    uint64_t luid = 0;
  };

  struct remembered_t {
    hw_id_t hw;
    std::optional<uint64_t> luid;
  };

  namespace detail {
    inline std::string_view tier_reason(tier_e tier) {
      switch (tier) {
        case tier_e::nvidia_discrete:
          return "NVIDIA discrete";
        case tier_e::amd_discrete:
          return "AMD discrete";
        case tier_e::intel_discrete:
          return "Intel discrete";
        case tier_e::integrated:
          return "integrated GPU";
        case tier_e::other:
        default:
          return "hardware GPU";
      }
    }

    inline bool parse_hex_u32(std::string_view s, uint32_t &out) {
      if (s.empty()) {
        return false;
      }
      const auto r = std::from_chars(s.data(), s.data() + s.size(), out, 16);
      return r.ec == std::errc {} && r.ptr == s.data() + s.size();
    }

    inline bool parse_i64(std::string_view s, int64_t &out) {
      if (s.empty()) {
        return false;
      }
      const auto r = std::from_chars(s.data(), s.data() + s.size(), out, 10);
      return r.ec == std::errc {} && r.ptr == s.data() + s.size();
    }

    inline std::vector<std::string_view> split_char(std::string_view line, char sep) {
      std::vector<std::string_view> out;
      size_t pos = 0;
      while (true) {
        const size_t next = line.find(sep, pos);
        if (next == std::string_view::npos) {
          out.push_back(line.substr(pos));
          break;
        }
        out.push_back(line.substr(pos, next - pos));
        pos = next + 1;
      }
      return out;
    }
  }  // namespace detail

  /**
   * @brief 依優先順序從候選硬體顯示卡中挑選一張（多張候選必定挑得出結果）。
   *
   * 規則（前一條分出高下就不再看下一條）：
   *   1. 廠商與種類：NVIDIA 獨顯 > AMD 獨顯 > Intel 獨顯 > 任何內顯 > 其他廠商。
   *   2. 同級中只有一張接著顯示輸出 → 選那張。
   *   3. 同級且輸出狀況相同 → 選上一次成功用過的那張。
   *   4. 專用顯示記憶體較大的。
   *   5. DXGI 列舉順序在前的。
   */
  inline std::optional<result_t> pick(const std::vector<candidate_t> &candidates) {
    if (candidates.empty()) {
      return std::nullopt;
    }
    if (candidates.size() == 1) {
      return result_t {0, "only candidate"};
    }

    const size_t n = candidates.size();
    std::vector<bool> explicit_discrete(n, false);
    std::vector<bool> explicit_integrated(n, false);
    std::vector<bool> integrated(n, false);

    uint64_t max_vram = 0;
    for (size_t i = 0; i < n; ++i) {
      const auto &c = candidates[i];
      if (c.kmt_type) {
        const bool hd = (*c.kmt_type & k_kmt_hybrid_discrete) != 0;
        const bool hi = (*c.kmt_type & k_kmt_hybrid_integrated) != 0;
        if (hd && !hi) {
          explicit_discrete[i] = true;
        } else if (hi && !hd) {
          explicit_integrated[i] = true;
        }
      }
      if (explicit_integrated[i]) {
        integrated[i] = true;
      } else {
        if (!explicit_discrete[i] && c.dedicated_vram < k_igpu_vram_threshold) {
          integrated[i] = true;
        }
        max_vram = std::max(max_vram, c.dedicated_vram);
      }
    }

    // 處理沒有 Hybrid 旗標、但 BIOS 切了 2～4 GiB UMA 的內顯（例如 AMD APU）
    for (size_t i = 0; i < n; ++i) {
      const auto &c = candidates[i];
      if (!explicit_discrete[i] && !integrated[i] && c.vendor_id != k_vendor_nvidia && c.dedicated_vram > 0 &&
          max_vram / k_uma_vram_ratio >= c.dedicated_vram) {
        integrated[i] = true;
      }
    }

    // 規則 1：廠商與獨顯／內顯層級
    std::vector<tier_e> tiers(n, tier_e::other);
    tier_e best_tier = tier_e::other;
    for (size_t i = 0; i < n; ++i) {
      const auto v = candidates[i].vendor_id;
      const bool known = (v == k_vendor_nvidia || v == k_vendor_amd || v == k_vendor_intel);
      if (!known) {
        tiers[i] = tier_e::other;
      } else if (integrated[i]) {
        tiers[i] = tier_e::integrated;
      } else if (v == k_vendor_nvidia) {
        tiers[i] = tier_e::nvidia_discrete;
      } else if (v == k_vendor_amd) {
        tiers[i] = tier_e::amd_discrete;
      } else {
        tiers[i] = tier_e::intel_discrete;
      }
      if (static_cast<int>(tiers[i]) > static_cast<int>(best_tier)) {
        best_tier = tiers[i];
      }
    }

    std::vector<size_t> pool;
    pool.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      if (tiers[i] == best_tier) {
        pool.push_back(i);
      }
    }
    if (pool.size() == 1) {
      return result_t {pool.front(), detail::tier_reason(best_tier)};
    }

    // 規則 2：同級只有一張接顯示器 → 那張
    size_t output_count = 0;
    size_t output_idx = 0;
    for (const size_t idx : pool) {
      if (candidates[idx].has_output) {
        ++output_count;
        output_idx = idx;
      }
    }
    if (output_count == 1) {
      return result_t {output_idx, "only display output"};
    }

    // 規則 3：上一次成功用過的那張
    std::vector<size_t> used;
    for (const size_t idx : pool) {
      if (candidates[idx].last_used) {
        used.push_back(idx);
      }
    }
    if (used.size() == 1) {
      return result_t {used.front(), "last used"};
    }
    if (used.size() > 1) {
      pool = std::move(used);
    }

    // 規則 4：專用顯示記憶體較大的
    uint64_t best_vram = 0;
    for (const size_t idx : pool) {
      best_vram = std::max(best_vram, candidates[idx].dedicated_vram);
    }
    std::vector<size_t> vram_best;
    for (const size_t idx : pool) {
      if (candidates[idx].dedicated_vram == best_vram) {
        vram_best.push_back(idx);
      }
    }
    if (vram_best.size() == 1) {
      return result_t {vram_best.front(), "larger VRAM"};
    }

    // 規則 5：DXGI 列舉順序在前的
    return result_t {vram_best.front(), "first enumerated"};
  }

  /**
   * @brief 以硬體身分比對「上一次成功用過的那張」；絕不只比 LUID（重開機會變）。
   *        同型號多張都符合時，有紀錄 LUID 才用 LUID 區分。
   */
  inline std::vector<bool> match_last_used(const std::vector<identity_t> &ids, const remembered_t &rem) {
    std::vector<bool> matched(ids.size(), false);
    if (!rem.hw.valid()) {
      return matched;
    }

    std::vector<size_t> hw_hits;
    for (size_t i = 0; i < ids.size(); ++i) {
      if (ids[i].hw == rem.hw) {
        hw_hits.push_back(i);
      }
    }
    if (hw_hits.size() == 1) {
      matched[hw_hits.front()] = true;
    } else if (hw_hits.size() > 1 && rem.luid.has_value()) {
      for (const size_t idx : hw_hits) {
        if (ids[idx].luid == *rem.luid) {
          matched[idx] = true;
        }
      }
    }
    return matched;
  }

  /// 解析 `adapter_topology()` 產生的前四欄十六進位硬體身分：`vendor:device:subsys:rev:...`
  inline std::optional<hw_id_t> parse_hw_id_prefix(std::string_view adapter) {
    uint32_t parts[4] {};
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
      const size_t sep = adapter.find(':', pos);
      std::string_view tok;
      if (sep == std::string_view::npos) {
        if (i < 3) {
          return std::nullopt;
        }
        tok = adapter.substr(pos);
        pos = adapter.size();
      } else {
        tok = adapter.substr(pos, sep - pos);
        pos = sep + 1;
      }
      if (!detail::parse_hex_u32(tok, parts[i])) {
        return std::nullopt;
      }
    }
    hw_id_t hw {parts[0], parts[1], parts[2], parts[3]};
    if (!hw.valid()) {
      return std::nullopt;
    }
    return hw;
  }

  /**
   * @brief 從 `vr_probe_cache.txt`（`vr_probe_store.h` 格式）擷取最近一筆的顯示卡硬體身分。
   *        不驗證 caps 旗標數，讓舊版留下的紀錄在剛升級後仍能提供硬體身分提示；檔頭不符則放棄。
   */
  inline std::optional<hw_id_t> extract_last_adapter_from_probe_store(std::string_view text) {
    const auto lines = detail::split_char(text, '\n');
    size_t first_non_empty = 0;
    auto strip_cr = [](std::string_view l) {
      if (!l.empty() && l.back() == '\r') {
        l.remove_suffix(1);
      }
      return l;
    };
    while (first_non_empty < lines.size() && strip_cr(lines[first_non_empty]).empty()) {
      ++first_non_empty;
    }
    if (first_non_empty >= lines.size() || strip_cr(lines[first_non_empty]) != k_probe_store_magic) {
      return std::nullopt;
    }

    std::optional<hw_id_t> best_hw;
    int64_t best_unix = 0;
    for (size_t i = first_non_empty + 1; i < lines.size(); ++i) {
      const auto line = strip_cr(lines[i]);
      if (!line.starts_with("E\t")) {
        continue;
      }
      const auto f = detail::split_char(line, '\t');
      if (f.size() != k_probe_store_entry_fields) {
        continue;
      }
      int64_t stored_unix = 0;
      if (!detail::parse_i64(f[1], stored_unix)) {
        continue;
      }
      const auto hw = parse_hw_id_prefix(f[8]);
      if (!hw) {
        continue;
      }
      if (!best_hw || stored_unix >= best_unix) {
        best_unix = stored_unix;
        best_hw = hw;
      }
    }
    return best_hw;
  }

}  // namespace vr::adapter_rank
