/**
 * @file http_rules.cpp
 */
#include "http_rules.h"

#include <array>
#include <charconv>
#include <utility>

namespace gw::rules {
  namespace {
    constexpr std::array<std::pair<std::string_view, std::string_view>, 13> mime_types {{
      {"html", "text/html; charset=utf-8"},
      {"js", "text/javascript; charset=utf-8"},
      {"mjs", "text/javascript; charset=utf-8"},
      {"css", "text/css; charset=utf-8"},
      {"json", "application/json; charset=utf-8"},
      {"webmanifest", "application/manifest+json"},
      {"svg", "image/svg+xml"},
      {"png", "image/png"},
      {"jpg", "image/jpeg"},
      {"webp", "image/webp"},
      {"ico", "image/x-icon"},
      {"woff2", "font/woff2"},
      {"wasm", "application/wasm"},
    }};

    char lower(char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
    }

    bool iequal(std::string_view a, std::string_view b) {
      if (a.size() != b.size()) {
        return false;
      }
      for (size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i])) {
          return false;
        }
      }
      return true;
    }

    bool alnum(char c) {
      return (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'z');
    }

    std::string_view trim(std::string_view s) {
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
      }
      while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
      }
      return s;
    }

    /// 代理串起來時是 `a, b`：第一個才是瀏覽器那一端
    std::string_view first_item(std::string_view s) {
      return trim(s.substr(0, s.find(',')));
    }

    std::string_view strip_port(std::string_view host, std::string_view port) {
      if (host.size() > port.size() && host.ends_with(port)) {
        host.remove_suffix(port.size());
      }
      return host;
    }

    /// 只有這台主機自己開得到的名稱（可以帶埠）
    bool local_name(std::string_view host) {
      for (const std::string_view name : {"localhost", "127.0.0.1", "[::1]"}) {
        if (host.size() >= name.size() && iequal(host.substr(0, name.size()), name) && (host.size() == name.size() || host[name.size()] == ':')) {
          return true;
        }
      }
      return false;
    }
  }  // namespace

  std::string_view mime_type(std::string_view path) {
    const auto dot = path.rfind('.');
    if (dot == std::string_view::npos) {
      return {};
    }
    for (const auto &[ext, type] : mime_types) {
      if (iequal(path.substr(dot + 1), ext)) {
        return type;
      }
    }
    return {};
  }

  std::optional<std::string> static_path(std::string_view target) {
    target = target.substr(0, target.find_first_of("?#"));
    if (target.empty() || target.front() != '/' || target.size() > 256) {
      return std::nullopt;
    }
    if (target == "/") {
      return "index.html";
    }
    target.remove_prefix(1);
    std::string out {target};
    size_t start = 0;
    while (start <= out.size()) {
      const auto end = std::min(out.find('/', start), out.size());
      const auto part = std::string_view {out}.substr(start, end - start);
      if (part.empty() || part.front() == '.' || part.back() == '.') {
        return std::nullopt;
      }
      for (const char c : part) {
        if (!alnum(c) && c != '-' && c != '_' && c != '.') {
          return std::nullopt;
        }
      }
      start = end + 1;
    }
    if (mime_type(out).empty()) {
      return std::nullopt;
    }
    return out;
  }

  bool origin_matches(std::string_view origin, std::string_view host, std::string_view forwarded_host, bool allow_http) {
    std::string_view port;
    if (origin.starts_with("https://")) {
      origin.remove_prefix(8);
      port = ":443";
    } else if (allow_http && origin.starts_with("http://")) {
      origin.remove_prefix(7);
      port = ":80";
      // §REVIEW-1223 R1-L2：除了連線來自本機，名稱也要是本機的
      if (!local_name(origin)) {
        return false;
      }
    } else {
      return false;  // 含 "null"（沙箱 iframe、file://）與沒帶
    }
    if (origin.empty() || origin.find('/') != std::string_view::npos) {
      return false;
    }
    const auto same = [&](std::string_view h) {
      h = trim(h);
      return !h.empty() && iequal(strip_port(origin, port), strip_port(h, port));
    };
    // 瀏覽器不會替別的網站送 X-Forwarded-Host（要先過 CORS 預檢，這裡不回），所以有它就是代理加的
    return same(host) || same(first_item(forwarded_host));
  }

  bool own_page_without_origin(bool has_origin, std::string_view page) {
    return !has_origin && page == "compat";
  }

  bool valid_host(std::string_view host) {
    if (host.empty() || host.size() > 255) {
      return false;
    }
    for (const char c : host) {
      if (!alnum(c) && c != '-' && c != '.' && c != ':' && c != '[' && c != ']' && c != '_') {
        return false;
      }
    }
    return true;
  }

  std::string_view public_host(std::string_view host, std::string_view forwarded_host) {
    const auto forwarded = first_item(forwarded_host);
    return valid_host(forwarded) ? forwarded : host;
  }

  bool etag_matches(std::string_view if_none_match, std::string_view tag) {
    // 我們的 ETag 裡沒有逗號，直接切就好
    while (!if_none_match.empty()) {
      const auto end = if_none_match.find(',');
      auto item = trim(if_none_match.substr(0, end));
      if (item.starts_with("W/")) {
        item.remove_prefix(2);
      }
      if (item == tag) {
        return true;
      }
      if (end == std::string_view::npos) {
        break;
      }
      if_none_match.remove_prefix(end + 1);
    }
    return false;
  }

  plain_e plain_policy(bool from_loopback, std::string_view forwarded_proto, bool get_or_head, std::string_view host) {
    const auto proto = first_item(forwarded_proto);
    // 有寫 http 的（使用者用 http:// 開了自己的網域）就算來自 loopback 也要轉去 https：cookie 只在 https 送得出來
    if (iequal(proto, "https") || (from_loopback && proto.empty())) {
      return plain_e::accept;
    }
    return get_or_head && valid_host(host) ? plain_e::redirect : plain_e::reject;
  }

  std::optional<std::string> cookie_value(std::string_view header, std::string_view name) {
    while (!header.empty()) {
      const auto end = header.find(';');
      const auto item = trim(header.substr(0, end));
      const auto eq = item.find('=');
      if (eq != std::string_view::npos && item.substr(0, eq) == name) {
        return std::string {item.substr(eq + 1)};
      }
      if (end == std::string_view::npos) {
        break;
      }
      header.remove_prefix(end + 1);
    }
    return std::nullopt;
  }

  std::optional<int> art_id(std::string_view path) {
    constexpr std::string_view prefix = "/api/apps/";
    constexpr std::string_view suffix = "/art";
    if (!path.starts_with(prefix) || !path.ends_with(suffix) || path.size() <= prefix.size() + suffix.size()) {
      return std::nullopt;
    }
    const auto id = path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    int value = 0;
    const auto [end, ec] = std::from_chars(id.data(), id.data() + id.size(), value);
    if (ec != std::errc {} || end != id.data() + id.size() || value <= 0) {
      return std::nullopt;
    }
    return value;
  }
}  // namespace gw::rules
