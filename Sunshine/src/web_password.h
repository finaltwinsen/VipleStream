/**
 * @file src/web_password.h
 * @brief §WEB-PW-SCRYPT（2026-12-18）：Web UI 密碼的慢速雜湊、舊格式相容與驗證結果快取（純邏輯，可獨立測試）。
 *
 * 為什麼：11-27 審查指出 Web UI 密碼只存「加鹽 SHA-256」，狀態檔外洩時一張顯示卡每秒可試數十億組。
 * 改用 scrypt（記憶體困難；OpenSSL 1.1.0 起就有 EVP_PBE_scrypt，Windows MSYS2 與各版 Ubuntu 都能用，不必新增依賴）。
 * 快取的 HMAC 用 EVP_Q_mac（OpenSSL 3.0 起）；目前各建置的 OpenSSL 都是 3.5 以上。
 * 沒用 Argon2：OpenSSL 要 3.2 起才有，Linux 建置腳本仍支援只有 OpenSSL 3.0 的 Ubuntu 22.04／24.04。
 *
 * 存法（state 檔的 "password" 欄位）：
 *   $scrypt$ln=<log2 N>,r=<r>,p=<p>$<鹽，小寫十六進位>$<導出金鑰，小寫十六進位>
 * 參數寫在字串裡，以後調高預設值時，舊參數的雜湊在下一次登入成功時自動升級。
 * "salt" 欄位照樣寫一個隨機值（新格式不使用）：舊版 server 的 user_creds_exist() 要三個欄位都在，
 * 少了 salt 舊版會當成「還沒設定帳密」並開放首次設定，那比登入失敗危險得多。
 *
 * 舊格式：password = util::hex(SHA-256(密碼 + salt))，也就是摘要「位元組倒序」的 64 個大寫十六進位字元
 * （util::Hex 的 rev=false 從最後一個位元組往前印）。只有「恰好 64 個十六進位字元」才當舊格式；
 * 其他認不得的內容一律驗證失敗，不會退回舊驗證、也不會當成明文。
 */
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

namespace web_password {

  struct scrypt_params_t {
    int log2_n = 15;
    int r = 8;
    int p = 3;
  };

  /// 預設參數：N=2^15、r=8、p=3（OWASP 建議的 scrypt 等效組合之一，記憶體 32 MiB）。
  /// 每次驗證在一般桌機約一兩百毫秒；Web UI 有驗證結果快取，只有快取過期或換帳密時才會再算。
  inline constexpr scrypt_params_t k_default_params {};

  /// 解析已存字串時的上限：壞檔或被改過的檔不可讓 io 執行緒配幾 GB 記憶體或算好幾分鐘。
  inline constexpr int k_max_log2_n = 20;
  inline constexpr int k_max_r = 32;
  inline constexpr int k_max_p = 16;
  inline constexpr std::uint64_t k_max_mem = 256ull * 1024 * 1024;
  inline constexpr std::size_t k_salt_bytes = 16;
  inline constexpr std::size_t k_key_bytes = 32;

  enum class kind_e {
    legacy_sha256,  ///< 舊版的加鹽 SHA-256（64 個十六進位字元）
    scrypt,  ///< 本檔的新格式
    unknown,  ///< 認不得：一律驗證失敗
  };

  struct parsed_t {
    scrypt_params_t params;
    std::vector<unsigned char> salt;
    std::vector<unsigned char> key;
  };

  namespace detail {
    inline int hex_value(char c) {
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

    inline bool from_hex(std::string_view hex, std::vector<unsigned char> &out) {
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
        out.push_back(static_cast<unsigned char>(hi * 16 + lo));
      }
      return true;
    }

    inline std::string to_hex(const unsigned char *data, std::size_t len) {
      static constexpr char digits[] = "0123456789abcdef";
      std::string s;
      s.reserve(len * 2);
      for (std::size_t i = 0; i < len; ++i) {
        s.push_back(digits[data[i] >> 4]);
        s.push_back(digits[data[i] & 0x0f]);
      }
      return s;
    }

    /// "name=<十進位整數>"；只收 1～3 位數，避免溢位。
    inline std::optional<int> parse_kv(std::string_view field, std::string_view name) {
      if (field.size() <= name.size() + 1 || field.substr(0, name.size()) != name || field[name.size()] != '=') {
        return std::nullopt;
      }
      const auto digits = field.substr(name.size() + 1);
      if (digits.empty() || digits.size() > 3) {
        return std::nullopt;
      }
      int v = 0;
      for (const char c : digits) {
        if (c < '0' || c > '9') {
          return std::nullopt;
        }
        v = v * 10 + (c - '0');
      }
      return v;
    }

    /// scrypt 實際要的記憶體（OpenSSL 的算法：B 是 128·r·p、V 是 128·r·(N + 2)），給 maxmem 用。
    inline std::uint64_t scrypt_mem(const scrypt_params_t &pr) {
      return 128ull * static_cast<std::uint64_t>(pr.r) * ((1ull << pr.log2_n) + static_cast<std::uint64_t>(pr.p) + 2);
    }

    inline bool params_in_bounds(const scrypt_params_t &pr) {
      return pr.log2_n >= 1 && pr.log2_n <= k_max_log2_n && pr.r >= 1 && pr.r <= k_max_r && pr.p >= 1 && pr.p <= k_max_p &&
             scrypt_mem(pr) <= k_max_mem;
    }
  }  // namespace detail

  /// 用 scrypt 導出金鑰。參數超出上限或 OpenSSL 失敗回 false。
  inline bool derive(std::string_view password, const unsigned char *salt, std::size_t salt_len, const scrypt_params_t &pr, unsigned char *out, std::size_t out_len) {
    if (!detail::params_in_bounds(pr)) {
      return false;
    }
    // maxmem 一定要明確給：傳 0 時 OpenSSL 用 32 MiB 當上限，N=2^15、r=8 剛好超過、直接失敗。
    const std::uint64_t maxmem = detail::scrypt_mem(pr) + 1024 * 1024;
    return EVP_PBE_scrypt(password.data(), password.size(), salt, salt_len, 1ull << pr.log2_n, static_cast<std::uint64_t>(pr.r), static_cast<std::uint64_t>(pr.p), maxmem, out, out_len) == 1;
  }

  /// 已存字串是哪一種格式。
  inline kind_e classify(std::string_view stored) {
    if (stored.size() == 64 && std::all_of(stored.begin(), stored.end(), [](char c) {
          return detail::hex_value(c) >= 0;
        })) {
      return kind_e::legacy_sha256;
    }
    if (stored.substr(0, 8) == "$scrypt$") {
      return kind_e::scrypt;
    }
    return kind_e::unknown;
  }

  /// 解析新格式；任何一段不合規格（含參數超出上限）回 nullopt。
  inline std::optional<parsed_t> parse(std::string_view stored) {
    constexpr std::string_view prefix = "$scrypt$";
    if (stored.substr(0, prefix.size()) != prefix) {
      return std::nullopt;
    }
    auto rest = stored.substr(prefix.size());
    const auto d1 = rest.find('$');
    if (d1 == std::string_view::npos) {
      return std::nullopt;
    }
    const auto param_part = rest.substr(0, d1);
    rest = rest.substr(d1 + 1);
    const auto d2 = rest.find('$');
    if (d2 == std::string_view::npos) {
      return std::nullopt;
    }
    const auto salt_part = rest.substr(0, d2);
    const auto key_part = rest.substr(d2 + 1);

    // 參數固定是 ln=..,r=..,p=.. 三段、照這個順序
    std::array<std::string_view, 3> fields {};
    std::size_t start = 0;
    for (std::size_t i = 0; i < fields.size(); ++i) {
      const auto comma = param_part.find(',', start);
      const bool last = i + 1 == fields.size();
      if (last != (comma == std::string_view::npos)) {
        return std::nullopt;
      }
      fields[i] = param_part.substr(start, last ? std::string_view::npos : comma - start);
      start = comma + 1;
    }
    const auto ln = detail::parse_kv(fields[0], "ln");
    const auto r = detail::parse_kv(fields[1], "r");
    const auto p = detail::parse_kv(fields[2], "p");
    if (!ln || !r || !p) {
      return std::nullopt;
    }
    parsed_t out;
    out.params = {*ln, *r, *p};
    if (!detail::params_in_bounds(out.params)) {
      return std::nullopt;
    }
    if (!detail::from_hex(salt_part, out.salt) || out.salt.size() < 8 || out.salt.size() > 64) {
      return std::nullopt;
    }
    if (!detail::from_hex(key_part, out.key) || out.key.size() < 16 || out.key.size() > 64) {
      return std::nullopt;
    }
    return out;
  }

  /// 用指定的鹽與參數組出新格式字串（測試與 make_hash 共用）；失敗回空字串。
  inline std::string format_with_salt(std::string_view password, const unsigned char *salt, std::size_t salt_len, const scrypt_params_t &pr) {
    std::array<unsigned char, k_key_bytes> key {};
    if (!derive(password, salt, salt_len, pr, key.data(), key.size())) {
      return {};
    }
    std::string s = "$scrypt$ln=" + std::to_string(pr.log2_n) + ",r=" + std::to_string(pr.r) + ",p=" + std::to_string(pr.p) + "$";
    s += detail::to_hex(salt, salt_len);
    s += '$';
    s += detail::to_hex(key.data(), key.size());
    OPENSSL_cleanse(key.data(), key.size());
    return s;
  }

  /// 產生新格式的雜湊（隨機鹽）。亂數或 KDF 失敗回空字串，呼叫端要當成失敗（不可寫進檔案）。
  inline std::string make_hash(std::string_view password, const scrypt_params_t &pr = k_default_params) {
    std::array<unsigned char, k_salt_bytes> salt {};
    if (RAND_bytes(salt.data(), static_cast<int>(salt.size())) != 1) {
      return {};
    }
    return format_with_salt(password, salt.data(), salt.size(), pr);
  }

  /// 舊格式的值：SHA-256(密碼 + salt) 的位元組倒序、大寫十六進位，和 util::hex(crypto::hash(...)) 完全一樣。
  inline std::string legacy_hash(std::string_view password, std::string_view legacy_salt) {
    std::string input;
    input.reserve(password.size() + legacy_salt.size());
    input.append(password);
    input.append(legacy_salt);
    std::array<unsigned char, 32> md {};
    unsigned int md_len = 0;
    const bool ok = EVP_Digest(input.data(), input.size(), md.data(), &md_len, EVP_sha256(), nullptr) == 1 && md_len == md.size();
    OPENSSL_cleanse(input.data(), input.size());
    if (!ok) {
      return {};
    }
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string s;
    s.reserve(64);
    for (std::size_t i = md.size(); i-- > 0;) {
      s.push_back(digits[md[i] >> 4]);
      s.push_back(digits[md[i] & 0x0f]);
    }
    return s;
  }

  /// 這組參數是否比預設值弱（要升級）。以後調高預設值時，比較新的 server 寫的更強參數不會被舊版改弱。
  inline bool weaker_than(const scrypt_params_t &have, const scrypt_params_t &want) {
    const auto work = [](const scrypt_params_t &x) {
      return (1ull << x.log2_n) * static_cast<std::uint64_t>(x.r) * static_cast<std::uint64_t>(x.p);
    };
    return work(have) < work(want) || detail::scrypt_mem(have) < detail::scrypt_mem(want);
  }

  struct verify_result_t {
    bool ok = false;  ///< 密碼正確
    bool needs_upgrade = false;  ///< 正確，但存的是舊格式或較弱的參數：應該就地改存新格式
    kind_e kind = kind_e::unknown;
  };

  /// 驗證密碼。legacy_salt 只有舊格式會用到。比對一律常數時間。
  inline verify_result_t verify(std::string_view password, std::string_view stored, std::string_view legacy_salt, const scrypt_params_t &current = k_default_params) {
    verify_result_t res;
    res.kind = classify(stored);
    switch (res.kind) {
      case kind_e::legacy_sha256:
        {
          // 舊版寫的是大寫；比對前統一成大寫，長度固定 64，CRYPTO_memcmp 不因內容提早結束
          const auto computed = legacy_hash(password, legacy_salt);
          std::string want(stored);
          std::transform(want.begin(), want.end(), want.begin(), [](char c) {
            return (c >= 'a' && c <= 'f') ? static_cast<char>(c - 'a' + 'A') : c;
          });
          res.ok = computed.size() == want.size() && CRYPTO_memcmp(computed.data(), want.data(), want.size()) == 0;
          res.needs_upgrade = res.ok;
          return res;
        }
      case kind_e::scrypt:
        {
          const auto parsed = parse(stored);
          if (!parsed) {
            return res;
          }
          std::vector<unsigned char> key(parsed->key.size());
          if (!derive(password, parsed->salt.data(), parsed->salt.size(), parsed->params, key.data(), key.size())) {
            return res;
          }
          res.ok = CRYPTO_memcmp(key.data(), parsed->key.data(), key.size()) == 0;
          OPENSSL_cleanse(key.data(), key.size());
          res.needs_upgrade = res.ok && weaker_than(parsed->params, current);
          return res;
        }
      case kind_e::unknown:
        break;
    }
    return res;
  }

  /**
   * @brief 驗證結果快取。
   *
   * 為什麼要有：Web UI 沒有 session，每個 API 請求都帶 Basic Auth 重新驗證，confighttp 又只有一條 io 執行緒；
   * 不快取的話每個請求都卡住整個 Web UI 一兩百毫秒。
   *
   * 為什麼不是旁路：
   * - 鍵是 HMAC-SHA256(每個行程隨機的金鑰, 帳號 ‖ 0 ‖ 密碼)，不存明文、也不用 std::hash（會碰撞）；
   *   沒有正確的密碼就算不出命中的鍵。命中時用 CRYPTO_memcmp 比完整 32 位元組。
   * - 每筆綁「當時驗證用的已存帳號＋雜湊字串」（世代）：帳密被改（網頁改密碼、--creds 後重新載入、就地升級）之後，
   *   舊的項目全部自動失效，不必每個改帳密的地方都記得清快取。
   * - 有效期是從驗證成功起算的固定時間，不因命中延長；筆數有上限。
   * - 也記「最近驗證失敗」的鍵（同樣綁世代、同樣短期）：拿舊密碼輪詢的分頁或本機托盤不會每次都跑 scrypt
   *   拖慢介面；它只會讓請求更快被拒，不可能讓錯的密碼通過。
   */
  class verify_cache_t {
  public:
    using clock = std::chrono::steady_clock;
    using digest_t = std::array<unsigned char, 32>;

    explicit verify_cache_t(clock::duration ttl = std::chrono::minutes(5), clock::duration neg_ttl = std::chrono::seconds(30), std::size_t max_entries = 8):
        _ttl(ttl),
        _neg_ttl(neg_ttl),
        _max(max_entries) {
      _secret_ok = RAND_bytes(_secret.data(), static_cast<int>(_secret.size())) == 1;
    }

    ~verify_cache_t() {
      OPENSSL_cleanse(_secret.data(), _secret.size());
    }

    verify_cache_t(const verify_cache_t &) = delete;
    verify_cache_t &operator=(const verify_cache_t &) = delete;

    enum class lookup_e {
      miss,
      ok,  ///< 最近驗證成功過
      bad,  ///< 最近驗證失敗過
    };

    /// 查快取。stored_user／stored_hash 是目前記憶體裡的帳密（世代）。
    lookup_e lookup(std::string_view user, std::string_view password, std::string_view stored_user, std::string_view stored_hash, clock::time_point now) {
      digest_t key {};
      if (!make_key(user, password, key)) {
        return lookup_e::miss;
      }
      std::lock_guard lg {_mutex};
      sync_generation(stored_user, stored_hash);
      for (auto it = _entries.begin(); it != _entries.end(); ++it) {
        if (CRYPTO_memcmp(it->key.data(), key.data(), key.size()) != 0) {
          continue;
        }
        if (now >= it->expires) {
          _entries.erase(it);
          return lookup_e::miss;
        }
        return it->ok ? lookup_e::ok : lookup_e::bad;
      }
      return lookup_e::miss;
    }

    /// 記下一次 KDF 驗證的結果。
    void store(std::string_view user, std::string_view password, std::string_view stored_user, std::string_view stored_hash, bool ok, clock::time_point now) {
      digest_t key {};
      if (!make_key(user, password, key)) {
        return;
      }
      std::lock_guard lg {_mutex};
      sync_generation(stored_user, stored_hash);
      std::erase_if(_entries, [&](const entry_t &e) {
        return now >= e.expires || CRYPTO_memcmp(e.key.data(), key.data(), key.size()) == 0;
      });
      if (_entries.size() >= _max && !_entries.empty()) {
        // 丟最早到期的那筆
        _entries.erase(std::min_element(_entries.begin(), _entries.end(), [](const entry_t &a, const entry_t &b) {
          return a.expires < b.expires;
        }));
      }
      _entries.push_back({key, ok, now + (ok ? _ttl : _neg_ttl)});
    }

    void clear() {
      std::lock_guard lg {_mutex};
      _entries.clear();
    }

    std::size_t size() const {
      std::lock_guard lg {_mutex};
      return _entries.size();
    }

  private:
    struct entry_t {
      digest_t key;
      bool ok;
      clock::time_point expires;
    };

    bool make_key(std::string_view user, std::string_view password, digest_t &out) const {
      if (!_secret_ok) {
        return false;  // 沒有隨機金鑰就不快取（每次都跑 KDF），不可退回固定金鑰
      }
      std::string msg;
      msg.reserve(user.size() + 1 + password.size());
      msg.append(user);
      msg.push_back('\0');
      msg.append(password);
      std::size_t out_len = 0;
      const auto *r = EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA256", nullptr, _secret.data(), _secret.size(), reinterpret_cast<const unsigned char *>(msg.data()), msg.size(), out.data(), out.size(), &out_len);
      OPENSSL_cleanse(msg.data(), msg.size());
      return r != nullptr && out_len == out.size();
    }

    void sync_generation(std::string_view stored_user, std::string_view stored_hash) {
      if (_gen_user != stored_user || _gen_hash != stored_hash) {
        _entries.clear();
        _gen_user.assign(stored_user);
        _gen_hash.assign(stored_hash);
      }
    }

    clock::duration _ttl;
    clock::duration _neg_ttl;
    std::size_t _max;
    std::array<unsigned char, 32> _secret {};
    bool _secret_ok = false;
    mutable std::mutex _mutex;
    std::vector<entry_t> _entries;
    std::string _gen_user;
    std::string _gen_hash;
  };

}  // namespace web_password
