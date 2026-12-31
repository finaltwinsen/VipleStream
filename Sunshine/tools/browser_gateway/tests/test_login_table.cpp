// 驗證碼登入的有效期：連著的時候一直有效、斷線後從那一刻算閒置、只認同一個裝置。時間由測試給
#include "check.h"
#include "login_table.h"

using namespace gw;

int main() {
  constexpr auto idle = login_table_t::k_idle_ms;
  const auto nobody = [](std::string_view) {
    return false;
  };
  login_table_t t;
  const auto a = t.create("dev-a", 1000);
  CHECK(a.size() == 64);
  CHECK(t.use("", "dev-a", 1000).empty() && t.use("x", "dev-a", 1000).empty());
  CHECK(t.use(a, "dev-b", 1000).empty());  // 別的裝置拿到也不能用
  const auto key = t.use(a, "dev-a", 1000);
  CHECK(!key.empty() && key != a);
  CHECK(!t.use(a, "dev-a", 1000 + idle - 1).empty());  // 有在用就往後延
  CHECK(!t.use(a, "dev-a", 1000 + 2 * idle - 2).empty());
  CHECK(t.use(a, "dev-a", 1000 + 3 * idle).empty());

  // 串流三小時、期間沒有任何 HTTP 要求：斷線時才開始算閒置
  const auto b = t.create("dev-a", 0);
  const auto kb = t.use(b, "dev-a", 0);
  t.connections(10, [&](std::string_view k) {
    return k == kb;
  });
  const uint64_t later = 3 * 3600 * 1000;
  t.connections(later, nobody);
  CHECK(!t.use(b, "dev-a", later + idle - 1).empty());
  t.connections(later + 2 * idle, nobody);  // 別人的連線變動不可以把已經閒置的救回來
  CHECK(t.use(b, "dev-a", later + 2 * idle).empty());

  const auto c = t.create("dev-a", 0);
  const auto d = t.create("dev-b", 0);
  t.drop_device("dev-a");
  CHECK(t.use(c, "dev-a", 1).empty() && !t.use(d, "dev-b", 1).empty());
  t.clear();
  CHECK(t.use(d, "dev-b", 2).empty());

  // 滿了請走最久沒用而且沒有連著的
  const auto kept = t.create("dev-a", 5);
  const auto kk = t.use(kept, "dev-a", 5);
  t.connections(5, [&](std::string_view k) {
    return k == kk;
  });
  const auto oldest = t.create("dev-a", 6);
  for (size_t i = 0; i < login_table_t::k_max - 1; ++i) {
    t.create("dev-a", 7 + i);
  }
  CHECK(!t.use(kept, "dev-a", 100).empty() && t.use(oldest, "dev-a", 100).empty());
  return report("login_table");
}
