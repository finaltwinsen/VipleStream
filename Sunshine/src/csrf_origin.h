/**
 * @file src/csrf_origin.h
 * @brief §REVIEW-1213 H28：Web UI 的 CSRF 同源判斷（純函式，可獨立測試）。
 *
 * validate_csrf_token() 原本只認 csrf_allowed_origins（預設只有 localhost 幾個變體）。前端從來沒有帶 X-CSRF-Token，
 * 所以 origin_web_ui_allowed 設成 lan／wan 之後，用區網位址開 Web UI 的寫入請求全部回 400，連「把這個來源加進清單」
 * 的存設定本身也被擋。瀏覽器送出的 Origin／Referer 不能由網頁腳本偽造：來源的 scheme://host[:port] 跟這個請求的
 * Host 標頭一模一樣，就是 Web UI 自己的頁面發出的同源請求，可以放行。跨站的網頁送來的 Origin 是它自己的網域，對不上。
 */
#pragma once

#include <cctype>
#include <string_view>

namespace csrf_origin {

  inline bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief 取出 URL 的 authority（host[:port]）。只接受 https://（Web UI 只走 HTTPS）；格式不對回空字串。
   */
  inline std::string_view https_authority(std::string_view url) {
    constexpr std::string_view scheme = "https://";
    if (url.size() <= scheme.size() || !iequals(url.substr(0, scheme.size()), scheme)) {
      return {};
    }
    auto rest = url.substr(scheme.size());
    const auto end = rest.find_first_of("/?#");
    auto authority = end == std::string_view::npos ? rest : rest.substr(0, end);
    // 帶帳密（user@host）的不認：瀏覽器的 Origin 不會有，有的話就不是單純的同源請求
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
      return {};
    }
    for (const char c : authority) {
      const auto u = static_cast<unsigned char>(c);
      if (u <= 0x20 || u >= 0x7F) {
        return {};
      }
    }
    return authority;
  }

  /**
   * @brief Origin（或 Referer）與請求的 Host 標頭是不是同一個來源（https、host、port 都相同，大小寫不計）。
   */
  inline bool same_origin_as_host(std::string_view origin_or_referer, std::string_view host_header) {
    // Host 標頭前後可能有空白
    while (!host_header.empty() && (host_header.front() == ' ' || host_header.front() == '\t')) {
      host_header.remove_prefix(1);
    }
    while (!host_header.empty() && (host_header.back() == ' ' || host_header.back() == '\t')) {
      host_header.remove_suffix(1);
    }
    if (host_header.empty()) {
      return false;
    }
    const auto authority = https_authority(origin_or_referer);
    return !authority.empty() && iequals(authority, host_header);
  }

}  // namespace csrf_origin
