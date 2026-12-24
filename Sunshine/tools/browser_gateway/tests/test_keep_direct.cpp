// §TS-ALWAYS（瀏覽器閘道）：哪些位址要請主機打洞、什麼時候叫，以及對 server 的 keep_direct 要求
#include "check.h"
#include "host_client.h"
#include "keep_direct.h"

#include <algorithm>
#include <boost/asio.hpp>
#include <string>
#include <thread>
#include <vector>

using namespace gw;
namespace asio = boost::asio;
using asio::ip::tcp;

namespace {
  struct fake_server_t {
    asio::io_context io;
    tcp::acceptor acceptor {io, tcp::endpoint {asio::ip::address_v4::loopback(), 0}};
    std::vector<std::string> replies;
    std::vector<std::string> requests;
    std::thread thread;

    explicit fake_server_t(std::vector<std::string> r): replies {std::move(r)} {
      thread = std::thread {[this] {
        for (const auto &reply : replies) {
          tcp::socket s {io};
          boost::system::error_code ec;
          acceptor.accept(s, ec);
          if (ec) {
            return;
          }
          std::string req;
          asio::read_until(s, asio::dynamic_buffer(req), "\r\n\r\n", ec);
          requests.push_back(req);
          asio::write(s, asio::buffer(reply), ec);
          s.close(ec);
        }
      }};
    }

    ~fake_server_t() {
      boost::system::error_code ec;
      acceptor.close(ec);
      if (thread.joinable()) {
        thread.join();
      }
    }

    uint16_t port() const {
      return acceptor.local_endpoint().port();
    }
  };

  std::string response(int status, const std::string &body) {
    return "HTTP/1.1 " + std::to_string(status) + " OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  }
}  // namespace

int main() {
  // 只認合法的點分 IPv4，且在 100.64.0.0/10
  for (const char *yes : {"100.64.0.0", "100.64.1.2", "100.100.100.100", "100.127.255.255"}) {
    CHECK(keep_direct::is_tailscale_ipv4(yes));
  }
  for (const char *no : {"", "100.63.255.255", "100.128.0.0", "99.64.0.1", "101.64.0.1", "100.64.0", "100.64.0.1.2", "100.64.0.256", "100.64.00.1",
                         "100.64.0.01", "0100.64.0.1", "100.64.0.1 ", " 100.64.0.1", "100.64.0.1x", "::ffff:100.64.0.1", "::1", "localhost"}) {
    CHECK(!keep_direct::is_tailscale_ipv4(no));
  }

  {
    keep_direct::plan_t plan;
    CHECK(!plan.active());
    CHECK(!plan.next_ms());
    CHECK(!plan.update({"192.168.1.2", "8.8.8.8", ""}, 100));
    CHECK(!plan.next_ms());
    CHECK(plan.due(100).empty());

    // 同一個位址多條連線只叫一次；第一次出現的當下就叫
    CHECK(plan.update({"100.64.0.2", "100.64.0.2", "10.0.0.1"}, 1000));
    CHECK(plan.active());
    CHECK(plan.next_ms() == 1000);
    CHECK(plan.due(999).empty());
    CHECK(plan.next_ms() == 1000);
    const auto first = plan.due(1000);
    CHECK(first == std::vector<std::string> {"100.64.0.2"});
    CHECK(plan.next_ms() == 1000 + keep_direct::interval_ms);
    CHECK(plan.due(1000 + keep_direct::interval_ms - 1).empty());

    // 上一次還沒回來：這一輪跳過，不堆積，也不把時間提前
    CHECK(plan.due(1000 + keep_direct::interval_ms).empty());
    CHECK(plan.next_ms() == 1000 + 2 * keep_direct::interval_ms);
    plan.finished("100.64.0.2");
    CHECK(plan.due(1000 + 2 * keep_direct::interval_ms) == std::vector<std::string> {"100.64.0.2"});
    plan.finished("100.64.0.2");

    // 多個位址各叫各的，同一輪各一次
    CHECK(plan.update({"100.64.0.2", "100.64.0.10", "100.64.0.3"}, 2000));
    auto many = plan.due(1000 + 3 * keep_direct::interval_ms);
    std::sort(many.begin(), many.end());
    CHECK((many == std::vector<std::string> {"100.64.0.10", "100.64.0.2", "100.64.0.3"}));
    for (const auto &ip : many) {
      plan.finished(ip);
    }

    // 連線全關：不再排下一次
    CHECK(!plan.update({}, 9000));
    CHECK(!plan.active());
    CHECK(!plan.next_ms());
    CHECK(plan.due(20000).empty());
  }

  {
    // 多個位址設上限：只留字典序最小的 max_addresses 個
    keep_direct::plan_t plan;
    std::vector<std::string> addresses;
    for (int i = 1; i <= 12; ++i) {
      addresses.push_back("100.64.0." + std::to_string(i));
    }
    CHECK(plan.update(addresses, 0));
    const auto due = plan.due(0);
    CHECK(due.size() == keep_direct::max_addresses);
    CHECK((due == std::vector<std::string> {"100.64.0.1", "100.64.0.10", "100.64.0.11", "100.64.0.12", "100.64.0.2", "100.64.0.3", "100.64.0.4", "100.64.0.5"}));
  }

  {
    // 要求格式：只帶 token 標頭與 ip 參數；狀態碼原樣回來（404 讓閘道知道是舊主機）
    fake_server_t s {{response(200, R"({"ok":true})"), response(404, "")}};
    const host_client_t c {s.port(), "secret-token"};
    CHECK(c.keep_direct("100.64.1.2") == 200);
    CHECK(c.keep_direct("100.64.1.3") == 404);
    s.thread.join();
    CHECK(s.requests.size() == 2);
    CHECK(!s.requests.empty() && s.requests[0].starts_with("GET /viple/browser/keepdirect?ip=100.64.1.2 HTTP/1.1\r\n"));
    CHECK(!s.requests.empty() && s.requests[0].find("X-Viple-Browser: secret-token\r\n") != std::string::npos);
    CHECK(s.requests.size() > 1 && s.requests[1].starts_with("GET /viple/browser/keepdirect?ip=100.64.1.3 HTTP/1.1\r\n"));
  }

  return report("keep_direct");
}
