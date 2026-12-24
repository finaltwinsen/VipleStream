// §SHUTDOWN-BUSY（LD-018）：關閉時每條伺服器執行緒正在處理哪個請求（http_busy.h）。
// 對應 TODO C 節「主機關閉每一步都有期限」：處理常式要登記在 busy_slot，卡住被強制結束時
// 才印得出端點；慢的請求另記一行。用假的 SimpleWeb 伺服器表，不開 socket、不連網路。
// 只用標準函式庫與 Boost.Log 的標頭，執行檔放 repo 的 temp（不入 git）。
#include "../../../Sunshine/src/http_busy.h"

#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace {
  int g_failed = 0;
  int g_checks = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    ++g_checks;                                                       \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failed;                                                     \
    }                                                                 \
  } while (0)

  struct route_key_t {
    std::string str;
    bool operator<(const route_key_t &o) const { return str < o.str; }
  };
  struct request_t {
    std::string path;
  };
  struct response_t {
    std::string body;
  };
  using handler_t = std::function<void(std::shared_ptr<response_t>, std::shared_ptr<request_t>)>;

  struct server_t {
    std::map<route_key_t, std::map<std::string, handler_t>> resource;
    std::map<std::string, handler_t> default_resource;
  };

  void call(const handler_t &h, const std::string &path) {
    auto resp = std::make_shared<response_t>();
    h(resp, std::make_shared<request_t>(request_t {path}));
  }
}  // namespace

// Boost.Log 的全域 logger 由程式本身提供；這裡只編這一個標頭，不跑 logging::init
boost::log::sources::severity_logger<int> verbose;
boost::log::sources::severity_logger<int> debug;
boost::log::sources::severity_logger<int> info;
boost::log::sources::severity_logger<int> warning;
boost::log::sources::severity_logger<int> error;
boost::log::sources::severity_logger<int> fatal;

int main() {
  busy_slot::slot_t slot {"test-http"};
  server_t server;
  int called = 0;
  std::string seen;
  handler_t handler = [&](std::shared_ptr<response_t> resp, std::shared_ptr<request_t> req) {
    ++called;
    seen = busy_slot::describe(slot, 1000);
    resp->body = "ok:" + req->path;
  };
  server.resource[route_key_t {"^/launch$"}]["POST"] = handler;
  server.resource[route_key_t {"^/empty$"}]["GET"] = nullptr;
  server.default_resource["GET"] = handler;

  http_busy::track_handlers(server, slot);
  CHECK(!server.resource[route_key_t {"^/empty$"}]["GET"]);
  CHECK(static_cast<bool>(server.resource[route_key_t {"^/launch$"}]["POST"]));

  // 處理期間 busy_slot 要指到這條路由，處理完還原成閒置
  auto resp = std::make_shared<response_t>();
  server.resource[route_key_t {"^/launch$"}]["POST"](resp, std::make_shared<request_t>(request_t {"/launch"}));
  CHECK(called == 1);
  CHECK(resp->body == "ok:/launch");
  CHECK(seen.find("test-http ^/launch$ ") == 0);
  CHECK(busy_slot::describe(slot, 1000).empty());
  CHECK(busy_slot::describe_all(1000) == "none");

  // default_resource 也算 default，不能從強制結束的 log 消失
  auto r2 = std::make_shared<response_t>();
  server.default_resource["GET"](r2, std::make_shared<request_t>(request_t {"/other"}));
  CHECK(called == 2);
  CHECK(r2->body == "ok:/other");
  CHECK(seen.find("test-http default ") == 0);
  CHECK(busy_slot::describe(slot, 1000).empty());

  // 巢狀處理（例如 default 再進另一條）結束後要還原成外層，時間照外層算
  server_t s2;
  busy_slot::slot_t slot2 {"outer-test"};
  s2.resource[route_key_t {"^/outer$"}]["GET"] = [&](std::shared_ptr<response_t>, std::shared_ptr<request_t>) {
    const std::string outer = busy_slot::describe(slot2, 1000);
    CHECK(outer.find("outer-test ^/outer$ ") == 0);
    busy_slot::scope_t inner {slot2, "^/inner$", 2000};
    const std::string mid = busy_slot::describe(slot2, 2000);
    CHECK(mid.find("outer-test ^/inner$ ") == 0);
    CHECK(busy_slot::describe(slot2, 9000).find("outer-test ^/inner$ 7000ms") == 0);
  };
  http_busy::track_handlers(s2, slot2);
  call(s2.resource[route_key_t {"^/outer$"}]["GET"], "/outer");
  CHECK(busy_slot::describe(slot2, 3000).empty());

  // 處理超過 k_slow_handler_ms 會留一行 log（這裡只確認常數與處理常式照常完成）
  CHECK(http_busy::k_slow_handler_ms == 5000);

  std::printf("http_busy: %d checks, %d failure(s)\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
