/**
 * @file util.cpp
 */
#include "util.h"

#include <chrono>
#include <fstream>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdexcept>
#include <system_error>

namespace gw {
  namespace {
    const auto start_time = std::chrono::steady_clock::now();

    int hex_value(char c) {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
      }
      if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
      }
      return -1;
    }

    /// 回傳這個 UTF-8 字元的位元組數；不合格（含過長編碼、代理區、超過 U+10FFFF）回 0
    size_t utf8_char(std::string_view s, size_t i) {
      const auto b = [&](size_t k) {
        return static_cast<unsigned char>(s[k]);
      };
      const unsigned char c = b(i);
      if (c < 0x80) {
        return 1;
      }
      size_t n = 0;
      uint32_t cp = 0;
      if ((c & 0xE0) == 0xC0) {
        n = 2;
        cp = c & 0x1F;
      } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        cp = c & 0x0F;
      } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        cp = c & 0x07;
      } else {
        return 0;
      }
      if (i + n > s.size()) {
        return 0;
      }
      for (size_t k = 1; k < n; ++k) {
        if ((b(i + k) & 0xC0) != 0x80) {
          return 0;
        }
        cp = (cp << 6) | (b(i + k) & 0x3F);
      }
      constexpr uint32_t least[5] = {0, 0, 0x80, 0x800, 0x10000};
      if (cp < least[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
      }
      return n;
    }
  }  // namespace

  uint64_t now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_time).count());
  }

  int64_t unix_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  }

  std::string to_hex(std::span<const uint8_t> data) {
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (const uint8_t b : data) {
      out += digits[b >> 4];
      out += digits[b & 15];
    }
    return out;
  }

  std::string base64_encode(std::span<const uint8_t> data) {
    static constexpr char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    for (size_t i = 0; i < data.size(); i += 3) {
      const auto left = data.size() - i;
      const uint32_t v = static_cast<uint32_t>(data[i]) << 16 |
                         (left > 1 ? static_cast<uint32_t>(data[i + 1]) << 8 : 0) |
                         (left > 2 ? data[i + 2] : 0);
      out += digits[(v >> 18) & 63];
      out += digits[(v >> 12) & 63];
      out += left > 1 ? digits[(v >> 6) & 63] : '=';
      out += left > 2 ? digits[v & 63] : '=';
    }
    return out;
  }

  std::optional<bytes_t> from_hex(std::string_view hex) {
    if (hex.size() % 2 != 0) {
      return std::nullopt;
    }
    bytes_t out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
      const int hi = hex_value(hex[i]);
      const int lo = hex_value(hex[i + 1]);
      if (hi < 0 || lo < 0) {
        return std::nullopt;
      }
      out.push_back(static_cast<uint8_t>(hi << 4 | lo));
    }
    return out;
  }

  bool is_hex(std::string_view s, size_t exact_length) {
    if (s.size() != exact_length) {
      return false;
    }
    for (const char c : s) {
      if (hex_value(c) < 0) {
        return false;
      }
    }
    return true;
  }

  bytes_t random_bytes(size_t n) {
    bytes_t out(n);
    if (RAND_bytes(out.data(), static_cast<int>(n)) != 1) {
      throw std::runtime_error("RAND_bytes failed");
    }
    return out;
  }

  std::string random_hex(size_t n_bytes) {
    return to_hex(random_bytes(n_bytes));
  }

  bytes_t sha256(std::string_view data) {
    bytes_t out(32);
    unsigned int len = 0;
    if (EVP_Digest(data.data(), data.size(), out.data(), &len, EVP_sha256(), nullptr) != 1 || len != out.size()) {
      throw std::runtime_error("SHA-256 failed");
    }
    return out;
  }

  std::string sha256_hex(std::string_view data) {
    return to_hex(sha256(data));
  }

  bool ct_equal(std::string_view a, std::string_view b) {
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
  }

  std::filesystem::path path_from_utf8(std::string_view utf8) {
    return std::filesystem::path {std::u8string {utf8.begin(), utf8.end()}};
  }

  std::optional<std::string> read_file(const std::filesystem::path &path, size_t max_size) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
      return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > max_size) {
      return std::nullopt;
    }
    std::ifstream in {path, std::ios::binary};
    if (!in) {
      return std::nullopt;
    }
    std::string out(static_cast<size_t>(size), '\0');
    in.read(out.data(), static_cast<std::streamsize>(out.size()));
    if (static_cast<size_t>(in.gcount()) != out.size()) {
      return std::nullopt;
    }
    return out;
  }

  bool write_file_atomic(const std::filesystem::path &path, std::string_view content) {
    std::error_code ec;
    auto temp = path;
    temp += ".tmp" + random_hex(4);
    {
      std::ofstream out {temp, std::ios::binary | std::ios::trunc};
      if (!out) {
        return false;
      }
#ifndef _WIN32
      std::filesystem::permissions(temp, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec);
#endif
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
      out.flush();
      if (!out) {
        out.close();
        std::filesystem::remove(temp, ec);
        return false;
      }
    }
    std::filesystem::rename(temp, path, ec);
    if (ec) {
      std::error_code ignored;
      std::filesystem::remove(temp, ignored);
      return false;
    }
    return true;
  }

  bool overwrite_existing(const std::filesystem::path &path, std::string_view content) {
    std::fstream out {path, std::ios::binary | std::ios::in | std::ios::out};  // 有 in 沒有 trunc＝檔案要先存在
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    return static_cast<bool>(out);
  }

  bool valid_utf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
      const size_t n = utf8_char(s, i);
      if (n == 0) {
        return false;
      }
      i += n;
    }
    return true;
  }

  size_t utf8_length(std::string_view s) {
    size_t count = 0;
    for (const char c : s) {
      count += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    }
    return count;
  }

  std::string clean_name(std::string_view s, size_t max_chars, std::string_view fallback) {
    if (!valid_utf8(s)) {
      return std::string {fallback};
    }
    std::string out;
    size_t chars = 0;
    for (size_t i = 0; i < s.size() && chars < max_chars;) {
      const size_t n = utf8_char(s, i);
      if (n != 1 || (static_cast<unsigned char>(s[i]) >= 0x20 && s[i] != 0x7f)) {
        out.append(s, i, n);
        ++chars;
      }
      i += n;
    }
    const auto first = out.find_first_not_of(' ');
    if (first == std::string::npos) {
      return std::string {fallback};
    }
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
  }

  std::string clean_note(std::string_view s) {
    std::string out {s.substr(0, 400)};
    for (auto &c : out) {
      const bool keep = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || std::string_view {" .,:=+-()@_"}.find(c) != std::string_view::npos;
      if (!keep) {
        c = '?';
      }
    }
    return out;
  }
}  // namespace gw
