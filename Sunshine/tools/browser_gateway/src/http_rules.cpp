/**
 * @file http_rules.cpp
 */
#include "http_rules.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <utility>

namespace gw::rules {
  namespace {
    constexpr std::array<std::pair<std::string_view, std::string_view>, 14> mime_types {{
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
      {"mp4", "video/mp4"},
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

  std::string climb(std::string_view relative, int extra) {
    std::string up;
    for (auto n = std::count(relative.begin(), relative.end(), '/') + extra; n > 0; --n) {
      up += "../";
    }
    return up;
  }

  std::optional<versioned_path_t> split_versioned_path(std::string_view target) {
    target = target.substr(0, target.find_first_of("?#"));
    if (!target.starts_with("/v/") || target.size() > 300) {
      return std::nullopt;
    }
    target.remove_prefix(3);
    const auto slash = target.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash > 32) {
      return std::nullopt;
    }
    const auto version = target.substr(0, slash);
    for (const char c : version) {
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
        return std::nullopt;
      }
    }
    const auto relative = target.substr(slash + 1);
    const auto path = static_path("/" + std::string {relative});
    if (!path || *path != relative) {
      return std::nullopt;
    }
    return versioned_path_t {std::string {version}, std::string {relative}};
  }

  namespace {
    std::optional<std::string> versioned_ref(std::string_view value, std::string_view version, const std::function<bool(std::string_view)> &is_asset) {
      if (value.empty() || value.front() == '/' || value.front() == '#' || value.front() == '?' || value.starts_with("data:") || value.find("://") != std::string_view::npos) {
        return std::nullopt;
      }
      const auto suffix_at = value.find_first_of("?#");
      auto base = value.substr(0, suffix_at);
      const auto suffix = suffix_at == std::string_view::npos ? std::string_view {} : value.substr(suffix_at);
      while (base.starts_with("./")) {
        base.remove_prefix(2);
      }
      if (base.empty() || base.ends_with(".html") || !is_asset(base)) {
        return std::nullopt;
      }
      return "v/" + std::string {version} + "/" + std::string {base} + std::string {suffix};
    }
  }  // namespace

  std::string versioned_html(std::string_view html, std::string_view version, const std::function<bool(std::string_view)> &is_asset) {
    std::string out;
    out.reserve(html.size() + 128);
    size_t copied = 0;
    for (size_t i = 0; i < html.size();) {
      const bool boundary = i == 0 || html[i - 1] == ' ' || html[i - 1] == '\t' || html[i - 1] == '\r' || html[i - 1] == '\n' || html[i - 1] == '<';
      size_t name_len = 0;
      if (boundary && html.substr(i, 5) == "href=") {
        name_len = 5;
      } else if (boundary && html.substr(i, 4) == "src=") {
        name_len = 4;
      }
      if (!name_len || i + name_len >= html.size() || (html[i + name_len] != '"' && html[i + name_len] != '\'')) {
        ++i;
        continue;
      }
      const char quote = html[i + name_len];
      const auto value_at = i + name_len + 1;
      const auto end = html.find(quote, value_at);
      if (end == std::string_view::npos) {
        ++i;
        continue;
      }
      if (const auto replacement = versioned_ref(html.substr(value_at, end - value_at), version, is_asset)) {
        out.append(html.substr(copied, value_at - copied));
        out.append(*replacement);
        copied = end;
      }
      i = end + 1;
    }
    out.append(html.substr(copied));
    return out;
  }

  std::string versioned_compat_js(std::string_view js, std::string_view version) {
    std::string out {js};
    const std::string prefix = "'v/" + std::string {version} + "/";
    for (const std::string_view literal : {"'i18n.js'", "'lang/'", "'compat-audio.js'", "'probe4k.mp4'"}) {
      const std::string replacement = prefix + std::string {literal.substr(1)};
      size_t at = 0;
      while ((at = out.find(literal, at)) != std::string::npos) {
        out.replace(at, literal.size(), replacement);
        at += replacement.size();
      }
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
