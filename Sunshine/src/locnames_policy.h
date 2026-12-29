/**
 * @file src/locnames_policy.h
 * @brief §LOCNAMES：主機 /applist 輸出遊戲別名前的純函式整理（排序、去重、過濾）。
 *
 * 原始別名來自 Steam 的 appinfo.vdf（common/name_localized），是不可信輸入：
 *   - lang 只收 Steam 語言代碼的形狀 [a-z][a-z0-9_]{0,31}
 *   - 名稱必須是合法 UTF-8，去掉控制字元後 1～256 位元組
 *   - 跟顯示名相同、或跟同一款先出現的別名相同的都不輸出
 *   - 每款最多 32 個，照 lang 排序（同 lang 只留第一個，不同 lang 但名稱相同也只留第一個）
 *
 * 名稱裡的 <、>、&、引號不是控制字元也不在過濾範圍：它們是合法字元，
 * 由輸出端的 XML 寫入器負責跳脫（見 nvhttp.cpp 用 boost property_tree 寫 /applist）。
 * 單元測試在 tests/unit/test_locnames_policy.cpp。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace locnames_policy {

  inline constexpr std::size_t kMaxAliasesPerApp = 32;  ///< 每款遊戲最多輸出的別名數
  inline constexpr std::size_t kMaxNameBytes = 256;     ///< 單個別名名稱（去控制字元後）的位元組上限
  inline constexpr std::size_t kMaxLangBytes = 32;      ///< lang 最長位元組數（[a-z] 後接最多 31 個 a-z／0-9／_）

  struct alias_t {
    std::string lang;  ///< Steam 語言代碼（例 tchinese、schinese）
    std::string name;  ///< 該語言的名稱
  };

  inline bool operator==(const alias_t &a, const alias_t &b) {
    return a.lang == b.lang && a.name == b.name;
  }

  /// lang 是否符合 [a-z][a-z0-9_]{0,31}
  [[nodiscard]] inline bool valid_lang(std::string_view lang) {
    if (lang.empty() || lang.size() > kMaxLangBytes) {
      return false;
    }
    const auto first = static_cast<unsigned char>(lang[0]);
    if (first < 'a' || first > 'z') {
      return false;
    }
    for (size_t i = 1; i < lang.size(); ++i) {
      const auto c = static_cast<unsigned char>(lang[i]);
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
        return false;
      }
    }
    return true;
  }

  namespace detail {

    /// 解一個 UTF-8 字元：嚴格檢查（拒過長編碼、surrogate、超過 U+10FFFF、截斷）。
    /// 成功時回傳 codepoint 與長度（位元組），pos 不動。
    inline bool decode_utf8(std::string_view s, size_t pos, uint32_t &cp, size_t &len) {
      if (pos >= s.size()) {
        return false;
      }
      const auto b0 = static_cast<unsigned char>(s[pos]);
      const auto cont = [&](size_t i, unsigned char lo, unsigned char hi) {
        return pos + i < s.size() && static_cast<unsigned char>(s[pos + i]) >= lo && static_cast<unsigned char>(s[pos + i]) <= hi;
      };
      if (b0 < 0x80) {
        cp = b0;
        len = 1;
        return true;
      }
      if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (!cont(1, 0x80, 0xBF)) {
          return false;
        }
        cp = (static_cast<uint32_t>(b0 & 0x1F) << 6) | static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F);
        len = 2;
        return cp >= 0x80;
      }
      if (b0 >= 0xE0 && b0 <= 0xEF) {
        const unsigned char lo = b0 == 0xE0 ? 0xA0 : 0x80;   // E0 的第二位元組下限擋過長編碼
        const unsigned char hi = b0 == 0xED ? 0x9F : 0xBF;   // ED 的第二位元組上限擋 surrogate
        if (!cont(1, lo, hi) || !cont(2, 0x80, 0xBF)) {
          return false;
        }
        cp = (static_cast<uint32_t>(b0 & 0x0F) << 12) |
             (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 6) |
             static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2]) & 0x3F);
        len = 3;
        return cp >= 0x80 && !(cp >= 0xD800 && cp <= 0xDFFF);
      }
      if (b0 >= 0xF0 && b0 <= 0xF4) {
        const unsigned char lo = b0 == 0xF0 ? 0x90 : 0x80;   // F0 的第二位元組下限擋過長編碼
        const unsigned char hi = b0 == 0xF4 ? 0x8F : 0xBF;   // F4 的第二位元組上限擋超過 U+10FFFF
        if (!cont(1, lo, hi) || !cont(2, 0x80, 0xBF) || !cont(3, 0x80, 0xBF)) {
          return false;
        }
        cp = (static_cast<uint32_t>(b0 & 0x07) << 18) |
             (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 12) |
             (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2]) & 0x3F) << 6) |
             static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 3]) & 0x3F);
        len = 4;
        return cp >= 0x10000 && cp <= 0x10FFFF;
      }
      return false;  // C0／C1（過長）、F5～FF、孤立的延續位元組都不是合法開頭
    }

    inline bool is_control(uint32_t cp) {
      return cp < 0x20 || (cp >= 0x7F && cp <= 0x9F);  // C0、DEL 與 C1
    }

  }  // namespace detail

  /// 是否是嚴格合法的 UTF-8
  [[nodiscard]] inline bool is_valid_utf8(std::string_view s) {
    size_t pos = 0;
    while (pos < s.size()) {
      uint32_t cp = 0;
      size_t len = 0;
      if (!detail::decode_utf8(s, pos, cp, len)) {
        return false;
      }
      pos += len;
    }
    return true;
  }

  /// 去掉控制字元（C0、DEL、C1；包含 \t、\r、\n，不換成空白、直接刪）。
  /// 不是合法 UTF-8 回 nullopt（整筆丟掉，不猜編碼）。
  [[nodiscard]] inline std::optional<std::string> strip_control_chars(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
      uint32_t cp = 0;
      size_t len = 0;
      if (!detail::decode_utf8(s, pos, cp, len)) {
        return std::nullopt;
      }
      if (!detail::is_control(cp)) {
        out.append(s.substr(pos, len));
      }
      pos += len;
    }
    return out;
  }

  /**
   * 把同一款遊戲的原始別名整理成要輸出的清單：
   * 過濾（lang 形狀、UTF-8、控制字元、空的、超過 256 位元組、跟顯示名相同）→
   * 照 lang（再照名稱）排序 → 同 lang 或同名稱只留前一個 → 每款最多 32 個。
   * @param app_title 顯示名（AppTitle），原始比對（別名先去控制字元再比）
   */
  [[nodiscard]] inline std::vector<alias_t> sanitize_aliases(std::string_view app_title, std::span<const alias_t> in) {
    std::vector<alias_t> cand;
    cand.reserve(in.size());
    for (const auto &a : in) {
      if (!valid_lang(a.lang)) {
        continue;
      }
      const auto clean = strip_control_chars(a.name);
      if (!clean || clean->empty() || clean->size() > kMaxNameBytes) {
        continue;
      }
      if (*clean == app_title) {
        continue;
      }
      cand.push_back({a.lang, *clean});
    }
    std::sort(cand.begin(), cand.end(), [](const alias_t &a, const alias_t &b) {
      if (a.lang != b.lang) {
        return a.lang < b.lang;
      }
      return a.name < b.name;
    });
    std::vector<alias_t> out;
    std::set<std::string> seen_lang;
    std::set<std::string> seen_name;
    for (auto &a : cand) {
      if (seen_lang.count(a.lang) != 0 || seen_name.count(a.name) != 0) {
        continue;
      }
      seen_lang.insert(a.lang);
      seen_name.insert(a.name);
      out.push_back(std::move(a));
      if (out.size() >= kMaxAliasesPerApp) {
        break;
      }
    }
    return out;
  }

}  // namespace locnames_policy
