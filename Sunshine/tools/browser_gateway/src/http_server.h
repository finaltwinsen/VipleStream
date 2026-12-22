/**
 * @file http_server.h
 * @brief 對外的 TCP 埠：分辨 TLS 與明文、靜態檔、API、WebSocket 交握（docs/specs/browser_streaming.md §4）。
 */
#pragma once

#include "auth.h"
#include "config.h"
#include "controller.h"
#include "host_client.h"

#include <boost/asio/io_context.hpp>
#include <memory>
#include <stdexcept>

namespace gw {
  class http_server_t {
  public:
    http_server_t(boost::asio::io_context &io, const config_t &config, auth_t &auth, const host_client_t &host, controller_t &controller);
    ~http_server_t();

    /// 載入憑證並開始聽。失敗丟例外：config_error_t＝設定或憑證有錯（重啟也不會好），其他＝埠被佔用之類
    void start();
    void stop();
    /// 換憑證（自動續期）：新的連線馬上用新的，已經連著的不受影響。不能用就留著舊的
    void set_certificate(const certificate_t &c);
    uint16_t port() const;  ///< 實際聽的埠

    struct impl_t;

  private:
    std::shared_ptr<impl_t> impl;
  };

  struct config_error_t: std::runtime_error {
    using std::runtime_error::runtime_error;
  };
}  // namespace gw
