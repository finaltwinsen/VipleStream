/**
 * @file http_rules.h
 * @brief HTTP 的判斷規則：靜態檔路徑、Origin、明文轉址、cookie。純函式，不碰連線。
 */
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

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

  struct versioned_path_t {
    std::string version;
    std::string relative;
  };

  /**
   * @brief `/v/<版本>/<靜態檔>` → 版本與相對路徑；不是這種網址回 nullopt。
   *
   * 版本只收小寫十六進位，長度有限；後面的路徑照 static_path 的白名單驗過，不會繞出 assetsDir。
   */
  std::optional<versioned_path_t> split_versioned_path(std::string_view target);

  /**
   * @brief 從 relative 這個檔所在的資料夾往上走到根，再多走 extra 層的 `../`。
   *
   * 轉址用相對路徑：放在反向代理的子路徑後面時，閘道看不到前綴，寫成 `/v/…` 會跑出去變成 404。
   */
  std::string climb(std::string_view relative, int extra);

  /**
   * @brief 入口 HTML 裡的靜態檔 `href`／`src` 加上 `v/<版本>/`（相對路徑，放在子路徑後面也能用）：帶版本路徑的檔可長期快取，入口頁每次重新驗證。
   *
   * 只改相對路徑、而且 is_asset 認得出來的檔；`http(s)://`、`/` 開頭、`#`、`?` 與 `.html` 入口頁不動。
   * 圖示或字型的片段（`#`）與查詢字串會接在版本路徑後面。純文字掃描，不改 HTML 其他部分。
   */
  std::string versioned_html(std::string_view html, std::string_view version, const std::function<bool(std::string_view)> &is_asset);

  /**
   * @brief 相容版頁面的 `compat.js` 用相對網址讀 `i18n.js`、`lang/<id>.js`、`compat-audio.js` 與 `probe4k.mp4`（不是模組 import，路徑不會隨文件版本走）。
   *
   * 只改這幾個字串常數；改成 `v/<版本>/…` 之後，舊頁面請新檔時也不會 404。
   */
  std::string versioned_compat_js(std::string_view js, std::string_view version);

  /**
   * @brief `Origin` 的主機（含埠）是否就是這個站。
   * @param forwarded_host 反向代理改掉 Host 時補的 X-Forwarded-Host，可以是空的
   * @param allow_http 收不收 http:// 的頁面（連線來自本機才會是 true）。就算是 true 也只收本機自己的名稱
   *                   （http://localhost:48019）：公開網址的 http 頁面可能是同網路的中間人寫的，而 Firefox 與 Safari 的
   *                   SameSite 不分 http／https，cookie 會照帶。
   */
  bool origin_matches(std::string_view origin, std::string_view host, std::string_view forwarded_host, bool allow_http);

  /**
   * @brief §BROWSER-COMPAT：沒帶 `Origin` 的 POST 是不是自己的相容版頁面送的。
   *
   * 舊的瀏覽器（Firefox 69 以前）同站的 POST 不帶 `Origin`。相容版頁面會加 `X-Viple-Page: compat`：別的網站的表單加不了
   * 自訂標頭，用程式加的話瀏覽器要先問過（CORS 預檢），這裡不回。有帶 `Origin` 的一律照 origin_matches 判斷。只用在 POST，
   * WebSocket 不行（舊的瀏覽器在那裡都有帶）。
   */
  bool own_page_without_origin(bool has_origin, std::string_view page);

  enum class plain_e {
    accept,
    redirect,  ///< 轉址到 https
    reject  ///< 不是 GET／HEAD，或 Host 不能用：轉過去也沒有意義
  };

  /// 沒有 TLS 的連線要怎麼處理
  plain_e plain_policy(bool from_loopback, std::string_view forwarded_proto, bool get_or_head, std::string_view host);
  /// Host 標頭只含合法字元（要拿來組 Location）
  bool valid_host(std::string_view host);

  /// 瀏覽器看到的主機：反向代理改掉 Host 時用它補的 X-Forwarded-Host，沒有或不合法就是 Host
  std::string_view public_host(std::string_view host, std::string_view forwarded_host);
  /// If-None-Match 對不對得上：弱比較（會壓縮的代理把 ETag 改成 W/"…"），可以是用逗號分開的好幾個
  bool etag_matches(std::string_view if_none_match, std::string_view tag);

  std::optional<std::string> cookie_value(std::string_view header, std::string_view name);

  /// `/api/apps/<id>/art` 的 id
  std::optional<int> art_id(std::string_view path);
}  // namespace gw::rules
