/**
 * @file tests/unit/test_http_gate.cpp
 * @brief Test src/http_gate.h（每個請求進處理常式之前先確認可不可以處理）。用一個只有路由表的假伺服器，不開連線。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_http_gate。
 */
#include "../tests_common.h"

#include <functional>
#include <map>
#include <memory>
#include <src/http_gate.h>
#include <string>

namespace {
  struct request_t {
    std::string who;
  };

  struct response_t {
    std::string text;
  };

  // 與 SimpleWeb::ServerBase 同樣形狀的兩張表
  struct server_t {
    using handler_t = std::function<void(std::shared_ptr<response_t>, std::shared_ptr<request_t>)>;
    std::map<std::string, std::map<std::string, handler_t>> resource;
    std::map<std::string, handler_t> default_resource;
  };

  struct HttpGateTest: testing::Test {
    std::map<std::string, bool> devices {{"a", true}, {"b", true}};  // 名稱 → 有沒有啟用；不在裡面＝沒有配對
    int handled = 0;
    server_t server;

    void SetUp() override {
      const auto handler = [this](std::shared_ptr<response_t> resp, std::shared_ptr<request_t>) {
        ++handled;
        resp->text = "ok";
      };
      server.resource["^/launch$"]["GET"] = handler;
      server.resource["^/transfer/blob$"]["POST"] = handler;
      server.resource["^/empty$"]["GET"] = nullptr;
      server.default_resource["GET"] = handler;
      http_gate::guard_handlers(
        server,
        [this](const std::shared_ptr<request_t> &req) {
          const auto it = devices.find(req->who);
          return it != devices.end() && it->second;
        },
        [](std::shared_ptr<response_t> resp, std::shared_ptr<request_t>) {
          resp->text = "401";
        }
      );
    }

    static std::string call(const server_t::handler_t &handler, const std::string &who) {
      auto resp = std::make_shared<response_t>();
      handler(resp, std::make_shared<request_t>(request_t {who}));
      return resp->text;
    }
  };
}  // namespace

TEST_F(HttpGateTest, EveryRouteAsksAgainForEachRequest) {
  const auto &launch = server.resource["^/launch$"]["GET"];
  const auto &upload = server.resource["^/transfer/blob$"]["POST"];
  const auto &other = server.default_resource["GET"];
  EXPECT_EQ(call(launch, "a"), "ok");

  devices["a"] = false;
  EXPECT_EQ(call(launch, "a"), "401");
  EXPECT_EQ(call(upload, "a"), "401");
  EXPECT_EQ(call(other, "a"), "401");
  EXPECT_EQ(call(launch, "b"), "ok");  // 別台不受影響
  EXPECT_EQ(handled, 2);  // 被拒絕的沒有進到處理常式

  devices["a"] = true;
  EXPECT_EQ(call(launch, "a"), "ok");

  devices.erase("b");
  EXPECT_EQ(call(launch, "b"), "401");
}

TEST_F(HttpGateTest, UnknownIdentityIsRefused) {
  EXPECT_EQ(call(server.default_resource["GET"], ""), "401");
  EXPECT_EQ(handled, 0);
}

TEST_F(HttpGateTest, EmptyHandlersStayEmpty) {
  EXPECT_FALSE(server.resource["^/empty$"]["GET"]);
}
