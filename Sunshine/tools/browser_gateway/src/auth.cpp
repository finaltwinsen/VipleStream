/**
 * @file auth.cpp
 */
#include "auth.h"

#include "log.h"
#include "util.h"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace gw {
  namespace {
    using json = nlohmann::json;
    constexpr size_t max_file = 4096;
    constexpr int64_t forget_after = 600;  ///< 配對碼最長的壽命，之後記著誰猜錯也沒用
    constexpr size_t max_sources = 4096;
    constexpr size_t max_ranges = 1024;
    constexpr int64_t last_seen_step = 60;  ///< 最後使用時間一分鐘寫一次就夠

    std::optional<json> read_json(const std::filesystem::path &path) {
      const auto text = read_file(path, max_file);
      if (!text) {
        return std::nullopt;
      }
      auto j = json::parse(*text, nullptr, false);
      if (!j.is_object()) {
        return std::nullopt;
      }
      return j;
    }

    std::string str(const json &j, const char *name) {
      const auto it = j.find(name);
      return it != j.end() && it->is_string() ? it->get<std::string>() : std::string {};
    }

    int64_t num(const json &j, const char *name) {
      const auto it = j.find(name);
      return it != j.end() && it->is_number_integer() ? it->get<int64_t>() : 0;
    }

    bool full(std::deque<int64_t> &recent, size_t limit, int64_t now) {
      while (!recent.empty() && (now - recent.front() >= 60 || recent.front() > now)) {
        recent.pop_front();
      }
      return recent.size() >= limit;
    }

    /// 一分鐘內滿了就回 true，沒滿就記一次
    bool over_limit(std::deque<int64_t> &recent, size_t limit, int64_t now) {
      if (full(recent, limit, now)) {
        return true;
      }
      recent.push_back(now);
      return false;
    }

    std::string dump(const json &j) {
      return j.dump(-1, ' ', false, json::error_handler_t::replace);
    }
  }  // namespace

  auth_t::auth_t(std::filesystem::path state_dir):
      dir {std::move(state_dir)} {
    std::error_code ec;
    std::filesystem::create_directories(dir / "devices", ec);
#ifndef _WIN32
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all, ec);
    std::filesystem::permissions(dir / "devices", std::filesystem::perms::owner_all, ec);
#endif
  }

  std::filesystem::path auth_t::device_path(std::string_view id) const {
    return dir / "devices" / (std::string {id} + ".json");
  }

  auth_t::source_t &auth_t::source_of(const std::string &source, int64_t now) {
    if (sources.size() >= max_sources && !sources.contains(source)) {
      std::erase_if(sources, [now](const auto &s) {
        return now - s.second.last > forget_after || s.second.last > now;
      });
      if (sources.size() >= max_sources) {
        sources.erase(std::min_element(sources.begin(), sources.end(), [](const auto &a, const auto &b) {
          return a.second.last < b.second.last;
        }));
      }
    }
    auto &s = sources[source];
    s.last = now;
    return s;
  }

  bool auth_t::over_shared_limits(std::deque<int64_t> &all, const source_scope_t &scope, int64_t now) {
    const std::pair<const std::string &, size_t> limits[] {{scope.network, max_per_minute_network}, {scope.region, max_per_minute_region}};
    for (const auto &[key, limit] : limits) {
      if (const auto it = ranges.find(key); it != ranges.end() && full(it->second, limit, now)) {
        return true;
      }
    }
    if (over_limit(all, max_per_minute_all, now)) {
      return true;
    }
    // 走到這裡的一分鐘最多兩百多次，清掉過期的就不會一直長
    if (ranges.size() >= max_ranges) {
      std::erase_if(ranges, [now](auto &r) {
        return !full(r.second, 1, now);
      });
    }
    for (const auto &[key, limit] : limits) {
      if (!key.empty()) {
        ranges[key].push_back(now);
      }
    }
    return false;
  }

  auth_t::pair_t auth_t::pair(std::string_view code, std::string_view name, int64_t now, const std::string &source) {
    if (code.size() != 8 || code.find_first_not_of("0123456789") != std::string_view::npos) {
      return {pair_result_e::bad_request, {}};
    }
    source_t *from = source.empty() ? nullptr : &source_of(source, now);
    const auto scope = source_scope(source);
    if (from && over_limit(from->recent, scope.shared ? max_per_minute_shared : max_per_minute, now)) {
      return {pair_result_e::rate_limited, {}};
    }

    const auto file = dir / "pair.json";
    std::error_code ec;
    const auto pending = read_json(file);
    if (!pending) {
      return {pair_result_e::invalid, {}};  // 沒有東西可猜，不扣大家的額度
    }
    const auto expected = str(*pending, "hash");
    const auto salt = from_hex(str(*pending, "salt"));
    if (num(*pending, "expires") <= now || !salt || salt->empty() || !is_hex(expected, 64)) {
      std::filesystem::remove(file, ec);
      return {pair_result_e::invalid, {}};
    }
    if (from) {
      if (from->code != expected) {
        from->code = expected;
        from->wrong = 0;
      }
      if (from->wrong >= max_tries && !scope.shared) {
        return {pair_result_e::invalid, {}};  // 對這個來源來說這組碼已經作廢，也不再扣大家的額度
      }
    }
    if (over_shared_limits(attempts, scope, now)) {
      return {pair_result_e::rate_limited, {}};
    }

    std::string lower = expected;
    for (char &c : lower) {
      c = static_cast<char>(c >= 'A' && c <= 'F' ? c + 32 : c);
    }
    const std::string plain = std::string {salt->begin(), salt->end()} + std::string {code};
    if (!ct_equal(sha256_hex(plain), lower)) {
      const int wrong = from ? ++from->wrong : 0;
      if (wrong == max_tries && !scope.shared) {
        log::print(log::warning, "[pair] too many wrong codes from one address; it has to wait for a new pairing code");
      } else {
        log::print(log::info, "[pair] wrong code");
      }
      return {pair_result_e::invalid, {}};
    }

    // 用過即失效。刪不掉就不配對：同一個配對碼不能配兩台
    if (!std::filesystem::remove(file, ec) || ec) {
      return {pair_result_e::failed, {}};
    }
    return add_device(name, now);
  }

  bool auth_t::is_otp(std::string_view code) {
    return code.size() == 6 && code.find_first_not_of("0123456789") == std::string_view::npos;
  }

  auth_t::pair_result_e auth_t::admit_otp(int64_t now, const std::string &source) {
    const auto scope = source_scope(source);
    if (!source.empty() && over_limit(source_of(source, now).recent, scope.shared ? max_per_minute_shared : max_per_minute, now)) {
      return pair_result_e::rate_limited;
    }
    return over_shared_limits(otp_attempts, scope, now) ? pair_result_e::rate_limited : pair_result_e::ok;
  }

  auth_t::pair_t auth_t::add_device(std::string_view name, int64_t now) {
    const auto id = random_hex(8);
    const auto token = random_hex(32);
    const json device {
      {"id", id},
      {"name", std::string {name}},
      {"hash", sha256_hex(token)},
      {"created", now},
      {"lastSeen", now},
    };
    if (!write_file_atomic(device_path(id), dump(device))) {
      log::print(log::error, "[pair] cannot write the device file");
      return {pair_result_e::failed, {}};
    }
    log::print(log::info, "[pair] new browser paired, id={}...", id.substr(0, 4));
    return {pair_result_e::ok, id + "." + token};
  }

  std::optional<device_t> auth_t::authenticate(std::string_view cookie, int64_t now) {
    // 先驗格式才拿 id 去組檔名
    if (cookie.size() != 16 + 1 + 64 || cookie[16] != '.') {
      return std::nullopt;
    }
    const auto id = cookie.substr(0, 16);
    const auto token = cookie.substr(17);
    if (id.find_first_not_of("0123456789abcdef") != std::string_view::npos || token.find_first_not_of("0123456789abcdef") != std::string_view::npos) {
      return std::nullopt;
    }
    if (revoked.contains(id)) {
      return std::nullopt;
    }
    const auto path = device_path(id);
    const auto text = read_file(path, max_file);
    auto j = text ? json::parse(*text, nullptr, false) : json {};
    if (!j.is_object()) {
      j = nullptr;
    }
    const bool ok = ct_equal(sha256_hex(token), j.is_object() ? str(j, "hash") : std::string(64, '0'));
    if (!j.is_object() || !ok) {
      return std::nullopt;
    }
    device_t d {std::string {id}, clean_name(str(j, "name"), 64, "Browser")};
    if (now - num(j, "lastSeen") >= last_seen_step) {
      j["lastSeen"] = now;
      auto updated = dump(j);
      if (updated.size() < text->size()) {
        updated.resize(text->size(), ' ');  // 原地寫不會變短，剩下的舊內容要蓋掉
      }
      // 不可以用「寫暫存檔再改名」：這中間使用者按了撤銷（檔案刪掉）的話，改名會把它放回來，撤銷就無聲失敗
      overwrite_existing(path, updated);
    }
    return d;
  }

  bool auth_t::exists(std::string_view id) const {
    std::error_code ec;
    return is_hex(id, 16) && !revoked.contains(id) && std::filesystem::is_regular_file(device_path(id), ec);
  }

  // §REVIEW-1223 R1-L5：防毒或列裝置的程式正開著檔案時會刪不掉。先記住再刪，結果照實回報
  bool auth_t::revoke(std::string_view id) {
    if (!is_hex(id, 16)) {
      return true;
    }
    std::error_code ec;
    std::filesystem::remove(device_path(id), ec);
    if (ec) {
      revoked.emplace(id);
      return false;
    }
    revoked.erase(std::string {id});
    return true;
  }

  bool auth_t::retry_revoked() {
    std::erase_if(revoked, [this](const std::string &id) {
      std::error_code ec;
      std::filesystem::remove(device_path(id), ec);
      return !ec;
    });
    return revoked.empty();
  }
}  // namespace gw
