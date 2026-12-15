/**
 * @file src/vr/vr_xid_attrib.h
 * @brief §VR-DUALGPU B5（2026-12-12）：Xid 事件的歸屬。NVML 的編號和「哪張卡畫哪一眼」沒有可靠對照，不能直接用編號 0 判斷；
 *        做法是把 Xid 那張卡的 PCI 位址（nvmlDeviceGetPciInfo）跟右眼編碼器那張卡（cuDeviceGetPCIBusId）比對，同一張卡才算
 *        第二張卡出錯（記進相容紀錄、結束這一場）；第一張卡的 Xid 只記 log，不算這款遊戲在一卡一眼上的失敗。
 *        純字串邏輯，單元測試直接打（tests/unit/test_vr_xid_attrib.cpp）。
 */
#pragma once

// standard includes
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace vr::xid {

  namespace detail {
    inline std::string trimmed_lower(std::string_view s) {
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
      }
      while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
      }
      std::string out;
      out.reserve(s.size());
      for (const char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      }
      return out;
    }

    /// "00000000:01:00.0"／"0001:01:00.0"／"01:00.0" → "1:00.0" 或 "1:1:00.0"：非零網域保留並去掉前導 0，bus 去掉前導 0
    inline std::string normalize_pci(std::string_view raw) {
      std::string s = trimmed_lower(raw);
      if (s.empty()) {
        return {};
      }
      // 只收十六進位、冒號、點；其他字元（含空白、路徑）一律視為查不到
      for (const char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == ':' || c == '.';
        if (!ok) {
          return {};
        }
      }
      // [domain:]bus:device.function
      std::string_view parts[3];
      size_t n = 0;
      size_t begin = 0;
      for (;;) {
        const size_t at = s.find(':', begin);
        if (n >= 3) {
          return {};
        }
        parts[n++] = std::string_view(s).substr(begin, at == std::string::npos ? std::string::npos : at - begin);
        if (at == std::string::npos) {
          break;
        }
        begin = at + 1;
      }
      if (n != 2 && n != 3) {
        return {};
      }
      // §REVIEW-1215 R087：非零 PCI domain 的 bus 編號可以重複，不能忽略；網域必須是 1～8 位十六進位（NVML 8 位、CUDA 4 位），
      // 零網域照舊省略前綴以維持既有正規化格式。
      std::string_view domain;
      if (n == 3) {
        domain = parts[0];
        if (domain.empty() || domain.size() > 8) {
          return {};
        }
        for (const char c : domain) {
          if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return {};
          }
        }
        while (domain.size() > 1 && domain.front() == '0') {
          domain.remove_prefix(1);
        }
        if (domain == "0") {
          domain = {};
        }
      }
      std::string_view bus = n == 3 ? parts[1] : parts[0];
      const std::string_view devfn = n == 3 ? parts[2] : parts[1];
      if (bus.empty() || bus.size() > 2) {
        return {};
      }
      for (const char c : bus) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
          return {};
        }
      }
      // §REVIEW-1215 R087：device.function 只能有一個小數點、前後都要是十六進位（原版只檢查有沒有點，畸形輸入會被當合法）。
      size_t dot = std::string_view::npos;
      for (size_t i = 0; i < devfn.size(); ++i) {
        const char c = devfn[i];
        if (c == '.') {
          if (dot != std::string_view::npos) {
            return {};
          }
          dot = i;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
          return {};
        }
      }
      if (dot == std::string_view::npos || dot == 0 || dot + 1 >= devfn.size()) {
        return {};
      }
      while (bus.size() > 1 && bus.front() == '0') {
        bus.remove_prefix(1);
      }
      std::string out;
      if (!domain.empty()) {
        out.append(domain);
        out.push_back(':');
      }
      out.append(bus);
      out.push_back(':');
      out.append(devfn);
      return out;
    }
  }  // namespace detail

  enum class target_e : uint8_t {
    second,   ///< 就是右眼編碼器那張卡（第二張卡）
    other,    ///< 另一張卡（第一張卡）
    unknown,  ///< 兩邊有一邊查不到 PCI，無法判斷
  };

  inline const char *target_name(target_e t) {
    switch (t) {
      case target_e::second:
        return "second";
      case target_e::other:
        return "other";
      case target_e::unknown:
        return "unknown";
    }
    return "unknown";
  }

  /// 比對 Xid 那張卡與右眼編碼器那張卡的 PCI 位址；只有兩邊都查得到且相同才算第二張卡。
  inline target_e classify(std::string_view xid_pci, std::string_view second_pci) {
    const std::string a = detail::normalize_pci(xid_pci);
    const std::string b = detail::normalize_pci(second_pci);
    if (a.empty() || b.empty()) {
      return target_e::unknown;
    }
    return a == b ? target_e::second : target_e::other;
  }

  /// 這次 Xid 要不要記成「第二張卡出錯」：只有確認是同卡才算；查不到時沿用舊行為（保守地當成第二張卡），
  /// 避免舊驅動沒有 PCI 資訊時第二張卡 Xid 完全抓不到。
  inline bool counts_as_second_gpu(target_e t) {
    return t != target_e::other;
  }

}  // namespace vr::xid
