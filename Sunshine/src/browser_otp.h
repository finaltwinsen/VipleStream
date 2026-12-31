/**
 * @file src/browser_otp.h
 * @brief §BROWSER：已配對的瀏覽器每次使用時要輸入的驗證器 App 6 位數（TOTP，RFC 6238）的規則（docs/specs/browser_streaming.md 第 3 節）。
 *
 * 密鑰只在 server：閘道對外、以低權限執行，只能把使用者打的 6 位數送過來問「可不可以」。
 * 檔案、亂數與 log 由呼叫端給（browser_stream.cpp），單元測試換成假的就能測寫檔失敗、重新啟動與並行。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

// lib includes
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

namespace browser_otp {
  // 各家 App 都支援的一組參數（有些會無視網址裡寫的其他值，所以不給選）
  inline constexpr std::size_t k_secret_bytes = 20;
  inline constexpr std::size_t k_digits = 6;
  inline constexpr std::int64_t k_step_s = 30;
  inline constexpr std::int64_t k_window = 1;  ///< 前後各多收一格，容許兩邊的時鐘差半分鐘左右
  /// 連續錯這麼多次就停用。每次猜中的機會是百萬分之三，30 次合計約萬分之一
  inline constexpr int k_max_failures = 30;
  inline constexpr std::int64_t k_setup_ttl_s = 600;  ///< 顯示密鑰之後多久沒確認就作廢

  // ── 編碼 ──────────────────────────────────────────────────────────────────

  inline std::string base32(std::string_view bytes) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    std::string out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : bytes) {
      acc = acc << 8 | static_cast<unsigned char>(c);
      for (bits += 8; bits >= 5; bits -= 5) {
        out.push_back(alphabet[acc >> (bits - 5) & 31]);
      }
      acc &= (1u << bits) - 1;
    }
    if (bits > 0) {
      out.push_back(alphabet[acc << (5 - bits) & 31]);
    }
    return out;  // 不補 '='：otpauth 的規定，20 位元組本來也剛好整除
  }

  inline std::string percent_encode(std::string_view s) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const char c : s) {
      const auto u = static_cast<unsigned char>(c);
      if ((u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || u == '-' || u == '.' || u == '_' || u == '~') {
        out.push_back(c);
      } else {
        out.push_back('%');
        out.push_back(hex[u >> 4]);
        out.push_back(hex[u & 15]);
      }
    }
    return out;
  }

  /// 給 App 掃的網址。裡面就是密鑰，不可以寫進 log
  inline std::string otpauth_uri(std::string_view secret_base32, std::string_view host_name) {
    return "otpauth://totp/VipleStream:" + percent_encode(host_name) + "?secret=" + std::string {secret_base32} +
           "&issuer=VipleStream&algorithm=SHA1&digits=6&period=30";
  }

  // ── TOTP ──────────────────────────────────────────────────────────────────

  /// 某一個時間格的 6 位數（RFC 4226 的 HOTP）；算不出來時是空的
  inline std::string code_at(std::string_view secret, std::int64_t step) {
    std::array<unsigned char, 8> msg;
    for (std::size_t i = 0; i < msg.size(); ++i) {
      msg[i] = static_cast<unsigned char>(static_cast<std::uint64_t>(step) >> (56 - 8 * i));
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> mac;
    unsigned int len = 0;
    if (!HMAC(EVP_sha1(), secret.data(), static_cast<int>(secret.size()), msg.data(), msg.size(), mac.data(), &len) || len != 20) {
      return {};
    }
    const std::size_t at = mac[19] & 15;
    const std::uint32_t value = static_cast<std::uint32_t>(mac[at] & 127) << 24 | static_cast<std::uint32_t>(mac[at + 1]) << 16 |
                                static_cast<std::uint32_t>(mac[at + 2]) << 8 | mac[at + 3];
    const auto digits = std::to_string(value % 1'000'000);
    return std::string(k_digits - digits.size(), '0') + digits;
  }

  inline bool is_code(std::string_view s) {
    return s.size() == k_digits && s.find_first_not_of("0123456789") == std::string_view::npos;
  }

  /**
   * @brief 這組碼屬於現在前後各一格的哪一個時間格；都不對就是空的。
   * 三格都算、都用常數時間比，花的時間不透露差在哪裡。極少數兩格同碼時取最新的，用掉的範圍比較大，不會多收。
   */
  inline std::optional<std::int64_t> match_step(std::string_view secret, std::string_view code, std::int64_t now) {
    if (!is_code(code) || now < 0) {
      return std::nullopt;
    }
    const auto current = now / k_step_s;
    std::optional<std::int64_t> found;
    for (auto step = current - k_window; step <= current + k_window; ++step) {
      const auto expected = code_at(secret, step);
      if (expected.size() == code.size() && CRYPTO_memcmp(expected.data(), code.data(), code.size()) == 0) {
        found = step;
      }
    }
    return found;
  }

  // ── 存檔的內容 ────────────────────────────────────────────────────────────

  struct record_t {
    std::string secret;  ///< 原始位元組
    std::int64_t last_step = 0;  ///< 最後一次成功用掉的時間格；小於等於它的都不再收
    int failures = 0;  ///< 連續錯誤次數
    bool locked = false;  ///< 錯滿次數而停用，要使用者重新開啟

    record_t() = default;
    record_t(const record_t &) = default;
    record_t &operator=(const record_t &) = default;

    ~record_t() {
      OPENSSL_cleanse(secret.data(), secret.size());
    }
  };

  inline std::string dump(const record_t &r) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string secret;
    secret.reserve(k_secret_bytes * 2);
    for (const char c : r.secret) {
      secret.push_back(hex[static_cast<unsigned char>(c) >> 4]);
      secret.push_back(hex[static_cast<unsigned char>(c) & 15]);
    }
    return nlohmann::json {{"secret", secret}, {"lastStep", r.last_step}, {"failures", r.failures}, {"locked", r.locked}}.dump() + "\n";
  }

  /// 少一個欄位或有一個不合理就整份不要：防重放與防猜的狀態不可以猜一個預設值補上
  inline std::optional<record_t> parse(std::string_view text) {
    const auto j = nlohmann::json::parse(text, nullptr, false);
    if (!j.is_object()) {
      return std::nullopt;
    }
    const auto secret = j.find("secret");
    const auto step = j.find("lastStep");
    const auto failures = j.find("failures");
    const auto locked = j.find("locked");
    if (secret == j.end() || !secret->is_string() || step == j.end() || !step->is_number_integer() || failures == j.end() ||
        !failures->is_number_integer() || locked == j.end() || !locked->is_boolean()) {
      return std::nullopt;
    }
    const auto &hex = secret->get_ref<const std::string &>();
    const auto count = failures->get<std::int64_t>();
    record_t r;
    r.secret.reserve(k_secret_bytes);
    r.last_step = step->get<std::int64_t>();
    if (hex.size() != k_secret_bytes * 2 || hex.find_first_not_of("0123456789abcdef") != std::string::npos || r.last_step < 0 || count < 0) {
      return std::nullopt;
    }
    const auto nibble = [](char c) {
      return c <= '9' ? c - '0' : c - 'a' + 10;
    };
    for (std::size_t i = 0; i < hex.size(); i += 2) {
      r.secret.push_back(static_cast<char>(nibble(hex[i]) << 4 | nibble(hex[i + 1])));
    }
    r.failures = static_cast<int>(std::min<std::int64_t>(count, k_max_failures));
    r.locked = locked->get<bool>() || r.failures >= k_max_failures;
    return r;
  }

  // ── 狀態 ──────────────────────────────────────────────────────────────────

  enum class state_e {
    off,  ///< 沒有設定：瀏覽器不用輸入
    on,
    locked  ///< 錯太多次而鎖住，或檔案在但讀不出來：誰都登入不了，要在 Web UI 處理。不可以當成 off，那等於把這道關卡拿掉
  };

  enum class verify_e {
    ok,
    denied,  ///< 錯的、用過的、沒啟用、已停用
    locked_now,  ///< 錯的，而且就是這一次讓它停用
    storage_failed  ///< 存不了檔：不能確定同一組碼不會再被用一次，所以當成不對
  };

  enum class confirm_e {
    ok,
    wrong,
    expired,  ///< 沒有等著確認的密鑰，或放太久了
    storage_failed
  };

  struct io_t {
    std::function<std::optional<std::string>()> load;  ///< 沒有檔案或讀不到都是空的
    std::function<bool(const std::string &)> save;  ///< 回 true 時內容已經確實換好
    std::function<bool()> erase;  ///< 本來就沒有也算成功
    std::function<bool()> exists;  ///< 檔案在不在；看不出來時要回 true
    std::function<bool(unsigned char *, std::size_t)> random;
  };

  /**
   * @brief 驗證器登入的全部狀態。每個動作從讀檔、判斷到寫檔都在同一把鎖裡：兩個要求同時帶同一組碼來，
   * 後到的一定看得到前一個已經用掉那個時間格，錯誤次數也不會少算。
   */
  class authority_t {
  public:
    explicit authority_t(io_t io):
        io_ {std::move(io)} {
    }

    state_e state() {
      std::lock_guard lk {mtx_};
      const auto r = load();
      if (!r) {
        return io_.exists() ? state_e::locked : state_e::off;
      }
      return r->locked ? state_e::locked : state_e::on;
    }

    /**
     * @brief 產生新的密鑰，等使用者用 App 的碼確認。確認之前原本那一組照常有效：先刪掉的話，設定到一半離開就等於停用。
     * @return base32 的密鑰，只有這一次拿得到；拿不到亂數時是空的
     */
    std::optional<std::string> begin_setup(std::int64_t now) {
      std::lock_guard lk {mtx_};
      clear_pending();
      std::array<unsigned char, k_secret_bytes> raw;
      if (!io_.random(raw.data(), raw.size())) {
        return std::nullopt;
      }
      pending_.assign(reinterpret_cast<const char *>(raw.data()), raw.size());
      OPENSSL_cleanse(raw.data(), raw.size());
      pending_until_ = now + k_setup_ttl_s;
      return base32(pending_);
    }

    /// 放棄還沒確認的密鑰；已經啟用的不受影響
    void cancel_setup() {
      std::lock_guard lk {mtx_};
      clear_pending();
    }

    /// 使用者打的碼對了才存檔、啟用。這一格算用掉了，登入要用 App 的下一組
    confirm_e confirm_setup(std::string_view code, std::int64_t now) {
      std::lock_guard lk {mtx_};
      if (pending_.empty() || now >= pending_until_ || now < pending_until_ - k_setup_ttl_s) {
        clear_pending();
        return confirm_e::expired;
      }
      const auto step = match_step(pending_, code, now);
      if (!step) {
        return confirm_e::wrong;
      }
      record_t r;
      r.secret = pending_;
      r.last_step = *step;
      if (!save(r)) {
        return confirm_e::storage_failed;
      }
      clear_pending();
      return confirm_e::ok;
    }

    /// 停用並丟掉密鑰
    bool disable() {
      std::lock_guard lk {mtx_};
      clear_pending();
      return io_.erase();
    }

    /// 錯太多次而停用之後重新開啟，密鑰不變。用過的時間格照樣不能再用
    bool reopen() {
      std::lock_guard lk {mtx_};
      auto r = load();
      if (!r) {
        return false;
      }
      r->failures = 0;
      r->locked = false;
      return save(*r);
    }

    verify_e verify(std::string_view code, std::int64_t now) {
      std::lock_guard lk {mtx_};
      auto r = load();
      if (!r || r->locked) {
        return verify_e::denied;
      }
      const auto step = match_step(r->secret, code, now);
      if (step && *step > r->last_step) {
        r->last_step = *step;
        r->failures = 0;
        return save(*r) ? verify_e::ok : verify_e::storage_failed;
      }
      r->failures = std::min(r->failures + 1, k_max_failures);
      r->locked = r->failures >= k_max_failures;
      if (!save(*r)) {
        ++unsaved_failures_;  // 磁碟滿的這段時間猜的也要算
        return verify_e::storage_failed;
      }
      return r->locked ? verify_e::locked_now : verify_e::denied;
    }

  private:
    std::optional<record_t> load() {
      auto text = io_.load();
      if (!text) {
        return std::nullopt;
      }
      auto r = parse(*text);
      OPENSSL_cleanse(text->data(), text->size());
      if (r && unsaved_failures_ > 0) {
        r->failures = std::min(r->failures + unsaved_failures_, k_max_failures);
        r->locked = r->locked || r->failures >= k_max_failures;
      }
      return r;
    }

    bool save(const record_t &r) {
      auto text = dump(r);
      const bool ok = io_.save(text);
      OPENSSL_cleanse(text.data(), text.size());
      if (ok) {
        unsaved_failures_ = 0;
      }
      return ok;
    }

    void clear_pending() {
      OPENSSL_cleanse(pending_.data(), pending_.size());
      pending_.clear();
      pending_until_ = 0;
    }

    io_t io_;
    std::mutex mtx_;
    std::string pending_;  ///< 顯示給使用者看、還沒確認的密鑰；只在記憶體
    std::int64_t pending_until_ = 0;
    int unsaved_failures_ = 0;
  };
}  // namespace browser_otp
