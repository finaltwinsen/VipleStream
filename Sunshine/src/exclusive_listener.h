/**
 * @file src/exclusive_listener.h
 * @brief TCP 監聽埠的綁定規則（nvhttp、confighttp、rtsp 共用）。
 *
 * Windows 的 SO_REUSEADDR 和 POSIX 的意思不同：只要先綁的那一邊設了它，任何帳號的程式都能再綁一次同一個埠，
 * 綁特定位址的還會優先收到連線。server 以服務身分執行、又會把行程內 token 送到自己的 127.0.0.1 埠
 * （relay 代理、瀏覽器閘道），埠被低權限程式搶走等於把 token 交出去。所以 Windows 一律用 SO_EXCLUSIVEADDRUSE：
 * 別人綁不上來；別人先綁了（即使只綁 127.0.0.1）我們也會失敗，不會在不知情的狀態下共用。
 *
 * Linux 的 SO_REUSEADDR 只是允許在 TIME_WAIT 時重新綁定，不能搶別人的埠，維持原樣。
 */
#pragma once

// standard includes
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

// lib includes
#include <boost/asio.hpp>

namespace net {
  /// 獨占綁定在前一個行程還沒完全結束、或它的連線還有資料沒送完時會失敗；重啟服務不該因此起不來
  inline constexpr std::chrono::seconds k_bind_retry_for {5};
  inline constexpr std::chrono::milliseconds k_bind_retry_every {250};

  /// 埠被占用（或被別人獨占）。等一下可能就好的只有這兩種
  inline bool port_busy(const boost::system::error_code &ec) {
    return ec == boost::asio::error::address_in_use || ec == boost::asio::error::access_denied;
  }

  /// 開 socket、設好選項、綁定。失敗時 acceptor 是關著的，可以直接再試一次
  inline void bind_listener_once(boost::asio::ip::tcp::acceptor &acceptor, const boost::asio::ip::tcp::endpoint &endpoint, boost::system::error_code &ec) {
    acceptor.open(endpoint.protocol(), ec);
    if (ec) {
      return;
    }
#ifdef _WIN32
    acceptor.set_option(boost::asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE> {true}, ec);
#else
    acceptor.set_option(boost::asio::socket_base::reuse_address {true}, ec);
#endif
    if (!ec) {
      acceptor.bind(endpoint, ec);
    }
    if (ec) {
      boost::system::error_code ignored;
      acceptor.close(ignored);
    }
  }

  /**
   * @brief 同上，Windows 上埠忙時重試最多 k_bind_retry_for。
   * @param stopping 回 true 就不再試（server 正在結束）。
   */
  template<class Stop>
  void bind_listener(boost::asio::ip::tcp::acceptor &acceptor, const boost::asio::ip::tcp::endpoint &endpoint, [[maybe_unused]] const Stop &stopping, boost::system::error_code &ec) {
    bind_listener_once(acceptor, endpoint, ec);
#ifdef _WIN32
    const auto deadline = std::chrono::steady_clock::now() + k_bind_retry_for;
    while (port_busy(ec) && std::chrono::steady_clock::now() < deadline && !stopping()) {
      std::this_thread::sleep_for(k_bind_retry_every);
      bind_listener_once(acceptor, endpoint, ec);
    }
#endif
  }

  /**
   * @brief 讓 Simple-Web-Server 的 server 照上面的規則綁埠。
   *
   * 函式庫把「開 socket、綁定、開始聽」寫在同一個不能覆寫的函式裡，選項只有 reuse_address。綁好之後、開始聽之前
   * 它會呼叫 after_bind()，在那裡換成獨占的 socket；這時還沒有任何連線進得來。
   */
  template<class Base>
  class exclusive_server_t: public Base {
  public:
    using Base::Base;

    /**
     * @brief 取代 start()。
     * @param stopping 回 true 就不再重試，也不開始。
     * @param listening 開始接受連線之後呼叫。
     */
    template<class Stop>
    void start_exclusive(const Stop &stopping, const std::function<void(unsigned short)> &listening = nullptr) {
#ifdef _WIN32
      this->config.reuse_address = false;
      const auto deadline = std::chrono::steady_clock::now() + k_bind_retry_for;
      while (!stopping()) {
        try {
          Base::start(listening);
          return;
        } catch (const boost::system::system_error &e) {
          if (!port_busy(e.code()) || std::chrono::steady_clock::now() >= deadline) {
            throw;
          }
        }
        {
          // start() 失敗後 acceptor 還開著，不換新的話下一次會回「已經開啟」
          std::lock_guard lk {this->start_stop_mutex};
          this->acceptor.reset();
        }
        std::this_thread::sleep_for(k_bind_retry_every);
      }
#else
      this->config.reuse_address = true;
      if (!stopping()) {
        Base::start(listening);
      }
#endif
    }

  protected:
    void after_bind() override {
#ifdef _WIN32
      const auto endpoint = this->acceptor->local_endpoint();
      this->acceptor->close();
      boost::system::error_code ec;
      bind_listener_once(*this->acceptor, endpoint, ec);
      if (ec) {
        throw boost::system::system_error {ec, "bind"};
      }
#endif
      Base::after_bind();
    }
  };
}  // namespace net
