/**
 * @file src/mdns_name.h
 * @brief mDNS 服務實例名稱的產生（§REVIEW-1213 U091#3，純邏輯、可單元測試）。
 *
 * 舊做法把 char 直接丟進 std::isalnum（非 ASCII 是未定義行為），而且第一個非 ASCII
 * 位元組就截斷：中文電腦名稱整個變成空字串、回傳固定的 "VipleStream"，同一個區網上
 * 每台非 ASCII 主機的實例名稱都相同，用戶端分不出來。
 *
 * RFC 6763 §4.1.1 的實例名稱可以是任意 UTF-8（不含控制字元）。現在：
 *  - ASCII 只保留英數字與 '-'，空白換成 '-'，碰到其他 ASCII（例如 '.'）照舊截斷；
 *  - 完整、合法的 UTF-8 多位元組序列（U+00A0 以上）原樣保留；不合法的序列或 C1 控制字元就截斷；
 *  - 截到 63 位元組（RFC 6763 §7.2）時不切在碼點中間；
 *  - 整理完是空的：主機名稱本身非空就回 "VipleStream-xxxx"（原始位元組的雜湊），
 *    兩台都整理不出名稱的主機才不會撞名；主機名稱本身是空的才回 "VipleStream"。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace net::mdns_name {

  /**
   * 從 s[i] 開始解一個 UTF-8 碼點，回傳位元組長度；不合法回 0。
   * 只接受最短編碼、不接受代理區（U+D800–U+DFFF）與超過 U+10FFFF。
   */
  inline std::size_t utf8_len(std::string_view s, std::size_t i, char32_t &cp) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    std::size_t n;
    char32_t min;
    if (b0 < 0x80) {
      cp = b0;
      return 1;
    } else if ((b0 & 0xE0) == 0xC0) {
      n = 2;
      cp = b0 & 0x1F;
      min = 0x80;
    } else if ((b0 & 0xF0) == 0xE0) {
      n = 3;
      cp = b0 & 0x0F;
      min = 0x800;
    } else if ((b0 & 0xF8) == 0xF0) {
      n = 4;
      cp = b0 & 0x07;
      min = 0x10000;
    } else {
      return 0;
    }
    if (i + n > s.size()) {
      return 0;
    }
    for (std::size_t k = 1; k < n; ++k) {
      const auto b = static_cast<unsigned char>(s[i + k]);
      if ((b & 0xC0) != 0x80) {
        return 0;
      }
      cp = (cp << 6) | (b & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return 0;
    }
    return n;
  }

  inline std::string fallback_for(std::string_view hostname) {
    if (hostname.empty()) {
      return "VipleStream";
    }
    // FNV-1a 32 位元：只為了讓不同的原始名稱得到不同的後綴，不是安全用途
    std::uint32_t h = 2166136261u;
    for (char c : hostname) {
      h ^= static_cast<unsigned char>(c);
      h *= 16777619u;
    }
    char buf[24];
    std::snprintf(buf, sizeof(buf), "VipleStream-%04x", static_cast<unsigned>((h ^ (h >> 16)) & 0xFFFFu));
    return buf;
  }

  inline std::string instance_name(std::string_view hostname) {
    constexpr std::size_t kMaxBytes = 63;  // RFC 6763 §7.2
    std::string out;
    out.reserve(std::min(hostname.size(), kMaxBytes));
    std::size_t i = 0;
    while (i < hostname.size()) {
      const auto c = static_cast<unsigned char>(hostname[i]);
      if (c < 0x80) {
        char o;
        if (c == ' ') {
          o = '-';
        } else if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-') {
          o = static_cast<char>(c);
        } else {
          break;  // 照舊：第一個不允許的 ASCII 字元（例如網域的 '.'）就停
        }
        if (out.size() + 1 > kMaxBytes) {
          break;
        }
        out.push_back(o);
        ++i;
        continue;
      }
      char32_t cp = 0;
      const std::size_t n = utf8_len(hostname, i, cp);
      if (n == 0 || cp < 0xA0) {
        break;  // 不合法的 UTF-8，或 C1 控制字元／U+0080–U+009F
      }
      if (out.size() + n > kMaxBytes) {
        break;  // 不切在碼點中間
      }
      out.append(hostname.substr(i, n));
      i += n;
    }
    return !out.empty() ? out : fallback_for(hostname);
  }

}  // namespace net::mdns_name
