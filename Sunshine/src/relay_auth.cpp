/**
 * @file src/relay_auth.cpp
 * @brief §RELAY-AUTH：經 relay 代理的請求的簽章參數解析與 nonce 管理（說明見 relay_auth.h）。
 */
// standard includes
#include <array>
#include <cstring>

// lib includes
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

// local includes
#include "relay_auth.h"

namespace relay_auth {
  namespace {
    constexpr std::size_t kTsBytes = 8;
    constexpr std::size_t kRandBytes = 8;
    constexpr std::size_t kMacBytes = 16;
    constexpr std::size_t kNonceBytes = kTsBytes + kRandBytes + kMacBytes;

    std::string to_hex(const unsigned char *data, std::size_t len) {
      static constexpr char digits[] = "0123456789abcdef";
      std::string out;
      out.reserve(len * 2);
      for (std::size_t i = 0; i < len; ++i) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 0xF]);
      }
      return out;
    }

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

    /// 偶數長度、全是 hex 才成功。
    bool from_hex(std::string_view hex, std::string &out) {
      if (hex.empty() || hex.size() % 2 != 0) {
        return false;
      }
      out.clear();
      out.reserve(hex.size() / 2);
      for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_value(hex[i]);
        const int lo = hex_value(hex[i + 1]);
        if (hi < 0 || lo < 0) {
          return false;
        }
        out.push_back(static_cast<char>((hi << 4) | lo));
      }
      return true;
    }

    std::string lower(std::string_view s) {
      std::string out(s);
      for (auto &c : out) {
        if (c >= 'A' && c <= 'F') {
          c = static_cast<char>(c - 'A' + 'a');
        }
      }
      return out;
    }

    std::array<unsigned char, kMacBytes> mac(const std::string &key, const unsigned char *data, std::size_t len) {
      unsigned char full[EVP_MAX_MD_SIZE];
      unsigned int full_len = 0;
      HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data, len, full, &full_len);
      std::array<unsigned char, kMacBytes> out {};
      std::memcpy(out.data(), full, kMacBytes);
      return out;
    }

    std::int64_t to_ms(nonce_book_t::clock::time_point t) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
    }

    /// 取出 `name=value`（value 到下一個 '&' 或字串結尾）；name 不對時回 false。
    bool take_param(std::string_view &rest, std::string_view name, std::string_view &value) {
      if (rest.size() <= name.size() || rest.substr(0, name.size()) != name || rest[name.size()] != '=') {
        return false;
      }
      rest.remove_prefix(name.size() + 1);
      const auto amp = rest.find('&');
      value = rest.substr(0, amp);
      rest = amp == std::string_view::npos ? std::string_view {} : rest.substr(amp + 1);
      return true;
    }
  }  // namespace

  signed_path_t split_signed_path(std::string_view path) {
    signed_path_t r;

    // 簽章參數一定在最後：找最後一個 "?viplerelay_nonce=" 或 "&viplerelay_nonce="
    const std::string q_key = "?" + std::string(kNonceParam) + "=";
    const std::string a_key = "&" + std::string(kNonceParam) + "=";
    const auto q = path.rfind(q_key);
    const auto a = path.rfind(a_key);
    std::size_t sep = std::string_view::npos;
    if (q != std::string_view::npos && a != std::string_view::npos) {
      sep = q > a ? q : a;
    } else {
      sep = q != std::string_view::npos ? q : a;
    }
    if (sep == std::string_view::npos) {
      return r;
    }
    r.present = true;
    const std::size_t pos = sep + 1;

    std::string_view rest = path.substr(pos);
    std::string_view nonce, cert, sig;
    if (!take_param(rest, kNonceParam, nonce) || !take_param(rest, kCertParam, cert) ||
        !take_param(rest, kSigParam, sig) || !rest.empty()) {
      return r;
    }
    // 第三個參數之後不能再有任何東西（take_param 吃掉了 '&' 的話 rest 會是空的，但路徑原本以 '&' 結尾也不接受）
    if (path.back() == '&') {
      return r;
    }

    std::string bin;
    if (nonce.size() != kNonceBytes * 2 || !from_hex(nonce, bin)) {
      return r;
    }
    if (cert.size() != SHA256_DIGEST_LENGTH * 2 || !from_hex(cert, bin)) {
      return r;
    }
    if (sig.size() > kMaxSignatureBytes * 2 || !from_hex(sig, r.signature)) {
      return r;
    }

    r.nonce = lower(nonce);
    r.cert_fingerprint = lower(cert);
    r.target = std::string(path.substr(0, pos - 1));
    r.well_formed = !r.target.empty() && r.target[0] == '/';
    return r;
  }

  std::string message(std::string_view server_uuid, std::string_view nonce, std::string_view target) {
    std::string m = "VIPLE-RELAY-AUTH-1\n";
    m.append(server_uuid);
    m.push_back('\n');
    m.append(nonce);
    m.push_back('\n');
    m.append(target);
    return m;
  }

  std::string cert_fingerprint(const X509 *cert) {
    if (!cert) {
      return {};
    }
    unsigned char *der = nullptr;
    const int len = i2d_X509(const_cast<X509 *>(cert), &der);
    if (len <= 0 || !der) {
      return {};
    }
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(der, static_cast<std::size_t>(len), digest);
    OPENSSL_free(der);
    return to_hex(digest, sizeof(digest));
  }

  const char *to_string(nonce_check_e e) {
    switch (e) {
      case nonce_check_e::ok:
        return "ok";
      case nonce_check_e::malformed:
        return "malformed";
      case nonce_check_e::bad_mac:
        return "bad_mac";
      case nonce_check_e::expired:
        return "expired";
      case nonce_check_e::replayed:
        return "replayed";
      case nonce_check_e::full:
        return "full";
    }
    return "unknown";
  }

  nonce_book_t::nonce_book_t(std::string key):
      _key(std::move(key)) {
  }

  std::string nonce_book_t::issue(clock::time_point now) {
    if (_key.empty()) {
      return {};
    }
    std::array<unsigned char, kNonceBytes> raw {};
    const auto ms = static_cast<std::uint64_t>(to_ms(now));
    for (std::size_t i = 0; i < kTsBytes; ++i) {
      raw[i] = static_cast<unsigned char>(ms >> (8 * (kTsBytes - 1 - i)));
    }
    if (RAND_bytes(raw.data() + kTsBytes, static_cast<int>(kRandBytes)) != 1) {
      return {};
    }
    const auto m = mac(_key, raw.data(), kTsBytes + kRandBytes);
    std::memcpy(raw.data() + kTsBytes + kRandBytes, m.data(), kMacBytes);
    return to_hex(raw.data(), raw.size());
  }

  nonce_check_e nonce_book_t::check_locked(std::string_view nonce, clock::time_point now) {
    std::string raw;
    if (nonce.size() != kNonceBytes * 2 || !from_hex(nonce, raw)) {
      return nonce_check_e::malformed;
    }
    if (_key.empty()) {
      return nonce_check_e::bad_mac;
    }
    const auto *bytes = reinterpret_cast<const unsigned char *>(raw.data());
    const auto expect = mac(_key, bytes, kTsBytes + kRandBytes);
    if (CRYPTO_memcmp(expect.data(), bytes + kTsBytes + kRandBytes, kMacBytes) != 0) {
      return nonce_check_e::bad_mac;
    }
    std::uint64_t ms = 0;
    for (std::size_t i = 0; i < kTsBytes; ++i) {
      ms = (ms << 8) | bytes[i];
    }
    const auto issued = static_cast<std::int64_t>(ms);
    const auto age = to_ms(now) - issued;
    if (age < 0 || age > std::chrono::duration_cast<std::chrono::milliseconds>(kNonceLifetime).count()) {
      return nonce_check_e::expired;
    }
    if (_used.find(lower(nonce)) != _used.end()) {
      return nonce_check_e::replayed;
    }
    return nonce_check_e::ok;
  }

  void nonce_book_t::purge_locked(clock::time_point now) {
    for (auto it = _used.begin(); it != _used.end();) {
      if (it->second <= now) {
        it = _used.erase(it);
      } else {
        ++it;
      }
    }
  }

  nonce_check_e nonce_book_t::check(std::string_view nonce, clock::time_point now) {
    std::lock_guard<std::mutex> lg(_mtx);
    purge_locked(now);
    return check_locked(nonce, now);
  }

  nonce_check_e nonce_book_t::consume(std::string_view nonce, clock::time_point now) {
    std::lock_guard<std::mutex> lg(_mtx);
    purge_locked(now);
    const auto r = check_locked(nonce, now);
    if (r != nonce_check_e::ok) {
      return r;
    }
    if (_used.size() >= kMaxUsedNonces) {
      return nonce_check_e::full;
    }
    // 記到 nonce 本身的有效期結束之後（多留一段，過期的 nonce 本來就會被 expired 擋下）
    _used.emplace(lower(nonce), now + kNonceLifetime + std::chrono::seconds(1));
    return nonce_check_e::ok;
  }

  nonce_book_t &book() {
    static nonce_book_t instance = [] {
      std::string key(32, '\0');
      if (RAND_bytes(reinterpret_cast<unsigned char *>(key.data()), static_cast<int>(key.size())) != 1) {
        // 拿不到亂數時不發 nonce（issue 回空字串、check 一律不通過），relay 代理的請求就只剩未簽章的精簡版
        key.clear();
      }
      return nonce_book_t(std::move(key));
    }();
    return instance;
  }
}  // namespace relay_auth
