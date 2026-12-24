/**
 * @file main.cpp
 * @brief 瀏覽器串流閘道的進入點。由 server 啟動，設定從 stdin 讀一行（之後只會再收到換新的憑證）；stdin 關閉就結束。
 *
 * 結束碼：0 正常；3 設定或憑證有錯（server 看到這個不會重啟）；其他＝可以重試的失敗。
 */
#include "auth.h"
#include "config.h"
#include "controller.h"
#include "host_client.h"
#include "http_server.h"
#include "log.h"
#include "moonlight_session.h"
#include "timer_resolution.h"

#include <boost/asio.hpp>
#include <cstdio>
#include <iostream>
#include <rtc/global.hpp>
#include <thread>

#ifdef _WIN32
  #include <fcntl.h>
  #include <io.h>
  #include <timeapi.h>
#else
  #include <csignal>
#endif

namespace {
  constexpr int exit_config = 3;
  constexpr int exit_retry = 1;
  constexpr size_t max_config = 64 * 1024;

  std::optional<std::string> read_line() {
    std::string line;
    int c;
    while ((c = std::fgetc(stdin)) != EOF && c != '\n') {
      line.push_back(static_cast<char>(c));
      if (line.size() > max_config) {
        return std::nullopt;
      }
    }
    return line;
  }
}  // namespace

int main() {
  using namespace gw;
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#else
  std::signal(SIGPIPE, SIG_IGN);  // 對方斷線或 server 先走時不可以整個行程被收掉
#endif

  const auto line = read_line();
  std::string error = "the configuration line is too long";
  const auto config = line ? parse_config(*line, error) : std::nullopt;
  if (!config) {
    log::print(log::fatal, "[config] {}", error);
    return exit_config;
  }
  log::set_level(config->log_level);

  int code = 0;
  try {
    boost::asio::io_context io {1};
    auth_t auth {config->state_dir};
    const host_client_t host {config->http_port, config->token};
    moonlight_session_t session {host};

    rtc_config_t rtc;
    rtc.udp_port = config->port;
    rtc.bind_address = config->bind_address;
    boost::system::error_code ec;
    if (const auto a = boost::asio::ip::make_address(config->bind_address, ec); ec || !a.is_loopback()) {
      rtc.stun = {"stun.cloudflare.com:3478", "stun.l.google.com:19302"};
    }
    timer_resolution_t timer_resolution {[](bool wanted) {
#ifdef _WIN32
      // 佇列與計時都以毫秒算，預設的 15.6 ms 太粗；只在有場次時要求，場次結束就還
      if (wanted) {
        timeBeginPeriod(1);
      } else {
        timeEndPeriod(1);
      }
#else
      (void)wanted;
#endif
    }};
    controller_t controller {io, session, auth, rtc, &timer_resolution};
    http_server_t server {io, *config, auth, host, controller};
    server.start();
    log::print(log::info, "[http] listening on port {}, version {}", server.port(), config->version);

    boost::asio::steady_timer leaving {io};
    bool quitting = false;
    std::function<void(int)> wait_idle = [&](int left) {
      if (controller.idle() || left <= 0) {
        io.stop();
        return;
      }
      leaving.expires_after(std::chrono::milliseconds {50});
      leaving.async_wait([&, left](boost::system::error_code) {
        wait_idle(left - 1);
      });
    };

    // stdin 是行程的生命線：server 正常結束、當掉或被強制關閉，這裡都會讀到結尾。中途只會收到換新的憑證
    std::thread stdin_watch {[&] {
      while (!std::feof(stdin) && !std::ferror(stdin)) {
        if (const auto more = read_line()) {
          if (auto renewed = parse_certificate(*more)) {
            boost::asio::post(io, [&server, renewed = std::move(*renewed)] {
              server.set_certificate(renewed);
            });
          }
        }
      }
      boost::asio::post(io, [&] {
        if (!quitting) {
          quitting = true;
          log::print(log::info, "[main] stdin closed; leaving");
          server.stop();
          controller.shutdown();
          wait_idle(30);  // server 只等 2 秒左右就會強制結束
        }
      });
    }};
    stdin_watch.detach();

    try {
      io.run();
    } catch (const std::exception &e) {
      // 在這裡就結束：離開這一層會先解構上面那些東西，卡在裡面的話 server 不知道要重啟它
      log::print(log::error, "[main] {}", e.what());
      std::fflush(stdout);
      std::_Exit(exit_retry);
    }
    std::fflush(stdout);
    // 卡住的 LiStopConnection 或第三方執行緒不該拖住結束；沒有需要解構才會保存的狀態
    std::_Exit(0);
  } catch (const config_error_t &e) {
    log::print(log::fatal, "[config] {}", e.what());
    code = exit_config;
  } catch (const std::exception &e) {
    log::print(log::error, "[main] {}", e.what());
    code = exit_retry;
  }
  std::fflush(stdout);
  std::_Exit(code);
}
