/**
 * @file config.h
 * @brief server 從 stdin 給的一行 JSON 設定（docs/specs/browser_streaming.md §3）。
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace gw {
  struct config_t {
    uint16_t port {};  ///< TCP（HTTPS／WSS）與 UDP（WebRTC）同號
    uint16_t http_port {};  ///< server 的 HTTP 埠（迴路）
    std::string token;  ///< X-Viple-Browser 的值
    std::filesystem::path state_dir;  ///< pair.json 與 devices/
    std::filesystem::path assets_dir;
    std::string cert_pem;  ///< 憑證鏈與私鑰的內容。由 server 讀好給：閘道沒有權限讀它的設定資料夾
    std::string key_pem;
    int log_level {2};
    std::string version;
    bool ipv4_only {true};
    std::string bind_address;  ///< 選填：server 的 bind_address；空＝所有介面
  };

  /// 失敗回 nullopt，error 填原因（不含任何設定值）
  std::optional<config_t> parse_config(std::string_view json, std::string &error);

  struct certificate_t {
    std::string cert_pem;
    std::string key_pem;
  };

  /// 執行中 server 再送來的一行（憑證續期）。不是這種內容回 nullopt
  std::optional<certificate_t> parse_certificate(std::string_view json);
}  // namespace gw
