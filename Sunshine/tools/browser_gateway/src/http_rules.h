/**
 * @file http_rules.h
 * @brief HTTP 的判斷規則：靜態檔路徑、Origin、明文轉址、cookie。純函式，不碰連線。
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace gw::rules {
  /**
   * @brief 網址路徑 → assetsDir 底下的相對路徑（用 / 分隔）。
   *
   * 白名單：每一段只能是英數、-、_、.，不能以 . 開頭，最後要有認得的副檔名。`..`、反斜線、冒號（Windows 的磁碟機與
   * 替代資料流）、百分號編碼過的分隔符號都因此過不了，不必逐一列黑名單。
   */
  std::optional<std::string> static_path(std::string_view target);
  /// 副檔名對應的 Content-Type；不在白名單回空字串
  std::string_view mime_type(std::string_view path);

  /// `Origin` 的主機（含埠）是否就是這個站。forwarded_host 是反向代理改掉 Host 時補的 X-Forwarded-Host，可以是空的。
  bool origin_matches(std::string_view origin, std::string_view host, std::string_view forwarded_host);

  enum class plain_e {
    accept,
    redirect,  ///< 轉址到 https
    reject  ///< 不是 GET／HEAD，或 Host 不能用：轉過去也沒有意義
  };

  /// 沒有 TLS 的連線要怎麼處理
  plain_e plain_policy(bool from_loopback, std::string_view forwarded_proto, bool get_or_head, std::string_view host);
  /// Host 標頭只含合法字元（要拿來組 Location）
  bool valid_host(std::string_view host);

  std::optional<std::string> cookie_value(std::string_view header, std::string_view name);

  /// `/api/apps/<id>/art` 的 id
  std::optional<int> art_id(std::string_view path);
}  // namespace gw::rules
