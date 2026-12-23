// 連線限額：單一來源佔不光、滿了請誰走、代理標頭要不要信（docs/specs/browser_streaming.md §4）
#include "admission.h"
#include "check.h"

#include <vector>

using namespace gw;

namespace {
  auto ip(const std::string &s) {
    return boost::asio::ip::make_address(s);
  }

  using slot_p = std::shared_ptr<admission_t::slot_t>;

  /// 真的連線：被請走時放掉自己那一份
  struct client_t {
    slot_p slot;
    bool cut {};

    bool open(admission_t &a, const std::string &address, uint64_t now) {
      slot = a.admit(ip(address), now);
      if (slot) {
        slot->cut = [this] {
          cut = true;
        };
      }
      return slot != nullptr;
    }

    bool alive() const {
      return slot && !cut;
    }
  };
}  // namespace

int main() {
  // 來源
  CHECK(source_key(ip("203.0.113.9")) == "203.0.113.9");
  CHECK(source_key(ip("::ffff:203.0.113.9")) == "203.0.113.9");
  CHECK(source_key(ip("2001:db8:1:2:3:4:5:6")) == source_key(ip("2001:db8:1:2::1")));
  CHECK(source_key(ip("2001:db8:1:2::1")) != source_key(ip("2001:db8:1:3::1")));
  CHECK(is_loopback(ip("::ffff:127.0.0.1")) && is_loopback(ip("::1")) && !is_loopback(ip("10.0.0.1")));

  // 直接從公網連來的，自己寫的標頭不算
  CHECK(client_source(ip("203.0.113.9"), "198.51.100.1", "198.51.100.2") == "203.0.113.9");
  // 代理：最右邊那個才是代理自己加的
  CHECK(client_source(ip("127.0.0.1"), "198.51.100.1, 203.0.113.9", "") == "203.0.113.9");
  CHECK(client_source(ip("192.168.1.2"), "203.0.113.9", "198.51.100.2") == "203.0.113.9");
  CHECK(client_source(ip("127.0.0.1"), "203.0.113.9, 127.0.0.1", "198.51.100.2") == "198.51.100.2");
  CHECK(client_source(ip("127.0.0.1"), "", "198.51.100.2") == "198.51.100.2");
  CHECK(client_source(ip("127.0.0.1"), "192.168.1.7", "") == "192.168.1.7");
  CHECK(client_source(ip("127.0.0.1"), "garbage", "") == "");
  CHECK(client_source(ip("192.168.1.2"), "", "") == "192.168.1.2");

  // 較大的範圍：IPv6 的 /48 與 /32、IPv4 的 /24；內網的是共用的
  {
    const auto a = source_scope(source_key(ip("2001:db8:1:2::1")));
    const auto b = source_scope(source_key(ip("2001:db8:1:ffff::1")));
    const auto c = source_scope(source_key(ip("2001:db8:2:2::1")));
    CHECK(!a.shared && !a.network.empty() && a.network == b.network && a.network != c.network);
    CHECK(!a.region.empty() && a.region == c.region && a.region != source_scope(source_key(ip("2001:db9::1"))).region);
    CHECK(source_scope("203.0.113.9").network.empty() && source_scope("203.0.113.9").region == source_scope("203.0.113.200").region);
    CHECK(source_scope("203.0.113.9").region != source_scope("203.0.112.9").region);
    for (const char *lan : {"192.168.1.2", "100.64.0.9", "fd00:1::/64"}) {
      CHECK(source_scope(lan).shared && source_scope(lan).network.empty() && source_scope(lan).region.empty());
    }
    CHECK(!source_scope("").shared && source_scope("garbage").region.empty());
  }

  CHECK(direct_address(ip("::ffff:192.0.2.7"), false) == "192.0.2.7");
  CHECK(direct_address(ip("2001:db8::7"), false) == "2001:db8::7");
  CHECK(direct_address(ip("192.0.2.7"), true) == "" && direct_address(ip("127.0.0.1"), false) == "" && direct_address(ip("fe80::1"), false) == "");
  {
    const std::string name = "candidate:1 1 udp 2113937151 1b9e0f2a-aaaa-4bbb-8ccc-0123456789ab.local 54321 typ host generation 0";
    const std::string plain = "candidate:2 1 udp 1677729535 203.0.113.9 54321 typ srflx raddr 0.0.0.0 rport 0";
    CHECK(localize_candidate(name, "192.0.2.7") == "candidate:1 1 udp 2113937151 192.0.2.7 54321 typ host generation 0");
    CHECK(localize_candidate(plain, "192.0.2.7") == plain && localize_candidate(plain, "") == plain);
    CHECK(localize_candidate("candidate:1 1", "192.0.2.7") == "candidate:1 1" && localize_candidate("", "x") == "");
    // 給 log 用的種類：不含位址，看不懂的不照抄
    CHECK(candidate_kind(name) == "hostname" && candidate_kind(plain) == "srflx4");
    CHECK(candidate_kind("candidate:3 1 UDP 2122317823 2001:db8::9 40000 typ host") == "host6");
    CHECK(candidate_kind("candidate:3 1 tcp 1518280447 192.0.2.9 9 typ host tcptype active") == "");
    CHECK(candidate_kind("candidate:3 1 udp 1 192.0.2.9 9 typ evil") == "" && candidate_kind("") == "" && candidate_kind("candidate:1 1 udp") == "");
#ifdef _WIN32
    CHECK(localize_candidate(name, "") == name);
#else
    CHECK(localize_candidate(name, "") == "");
#endif
  }

  {  // 單一來源最多 16 條；再來的擠掉它自己最舊的，別人不受影響
    admission_t a;
    std::vector<client_t> bad(20);
    client_t good;
    CHECK(good.open(a, "198.51.100.1", 0));
    for (auto &c : bad) {
      CHECK(c.open(a, "203.0.113.9", 1));
    }
    CHECK(a.http_count() == 17);
    CHECK(bad[0].cut && bad[3].cut && !bad[4].cut && bad[19].alive() && good.alive());
    // 一秒內最多再連 5 條左右
    int accepted = 0;
    for (int i = 0; i < 100; ++i) {
      accepted += a.admit(ip("203.0.113.9"), 1000) != nullptr;
    }
    CHECK(accepted >= 8 && accepted <= 10);  // 額度 24 用掉 20，加一秒補的 5
    client_t other;
    CHECK(other.open(a, "198.51.100.2", 1000));  // 灌爆自己的額度不會扣到大家的
    CHECK(a.refused > 80);
  }
  {  // 滿了：新來的進得來，走的是佔最多的那個來源；登入過的不會被請走
    admission_t a;
    std::vector<client_t> many(48);
    uint64_t t = 0;
    for (size_t i = 0; i < many.size(); ++i) {
      t += 100;
      CHECK(many[i].open(a, i < 16 ? "203.0.113.1" : i < 31 ? "203.0.113.2" : i < 46 ? "203.0.113.3" : "198.51.100." + std::to_string(i), t));
    }
    CHECK(a.http_count() == admission_t::max_http);
    a.on_request(*many[0].slot, true, t);
    a.on_request(*many[1].slot, false, t);  // 正在忙：先請閒著的走
    client_t car;
    CHECK(car.open(a, "192.0.2.7", t));
    CHECK(a.http_count() == admission_t::max_http);
    int cut = 0;
    size_t which = 0;
    for (size_t i = 0; i < many.size(); ++i) {
      if (many[i].cut) {
        ++cut;
        which = i;
      }
    }
    CHECK(cut == 1);
    CHECK(which == 16 || which == 2);  // 扣掉登入過的，三個來源都是 15 條
    CHECK(many[0].alive() && many[46].alive() && many[47].alive());
  }
  {  // 全部都登入過：滿了就真的滿了
    admission_t a;
    std::vector<client_t> many(48);
    for (size_t i = 0; i < many.size(); ++i) {
      CHECK(many[i].open(a, "127.0.0.1", 0));  // 代理背後是很多人：不套單一來源的上限
      a.on_request(*many[i].slot, true, 0);
    }
    client_t late;
    CHECK(!late.open(a, "192.0.2.7", 0));
    many[5].slot.reset();
    CHECK(late.open(a, "192.0.2.7", 0));
  }
  {  // 代理在同一個區網的另一台機器上：跟本機的代理一樣，不套單一來源的條數與速率
    admission_t a;
    std::vector<client_t> many(48);
    for (auto &c : many) {
      CHECK(c.open(a, "192.168.1.2", 0));
      CHECK(!c.slot->local);  // 明文仍然只有本機可以用
      a.on_request(*c.slot, true, 0);
    }
  }
  {  // 全體的速率用完：沒見過的擋下，登入過的來源照進
    admission_t a;
    client_t car;
    CHECK(car.open(a, "192.0.2.7", 0));
    a.on_request(*car.slot, true, 0);
    int accepted = 0;
    for (int i = 0; i < 200; ++i) {
      accepted += a.admit(ip("203.0." + std::to_string(i) + ".1"), 0) != nullptr;
    }
    CHECK(accepted == 79);
    client_t again;
    CHECK(again.open(a, "192.0.2.7", 0));
  }
  {  // 較大範圍的速率：同一個 /48 用不完全體的，別處的人照樣進得來；同一個 /48 裡登入過的也不受影響
    admission_t a;
    client_t friendly;
    CHECK(friendly.open(a, "2001:db8:1:aaaa::1", 0));
    a.on_request(*friendly.slot, true, 0);
    const auto flood = [&a](uint64_t now) {
      int accepted = 0;
      for (int i = 0; i < 200; ++i) {
        accepted += a.admit(ip("2001:db8:1:" + std::to_string(1000 + i) + "::1"), now) != nullptr;
      }
      return accepted;
    };
    CHECK(flood(0) == 47);  // 上面那條也算一次
    CHECK(flood(1000) == 10);
    client_t car;
    client_t again;
    CHECK(car.open(a, "2001:db9:1:1::1", 1000) && again.open(a, "2001:db8:1:aaaa::1", 1000));
    // 換著 /48 也一樣，只是寬一點
    int accepted = 0;
    for (int i = 0; i < 200; ++i) {
      accepted += a.admit(ip("2001:db8:" + std::to_string(1000 + i) + "::1"), 20000) != nullptr;
    }
    CHECK(accepted == 60);
  }
  {  // 一般家庭：同一個 /64 的兩台裝置各開一頁（各六條連線），馬上重新整理一次
    admission_t a;
    std::vector<client_t> page(24);
    for (size_t i = 0; i < page.size(); ++i) {
      CHECK(page[i].open(a, i % 2 ? "2001:db8:1:2::1" : "2001:db8:1:2::2", 0));
    }
  }
  {  // 滿了請誰走：很多 /64 各一條的算同一家，不會先請走開一頁用了六條的人
    admission_t a;
    std::vector<client_t> page(6);
    for (auto &c : page) {
      CHECK(c.open(a, "192.0.2.7", 0));
    }
    std::vector<client_t> many(60);
    for (size_t i = 0; i < many.size(); ++i) {
      CHECK(many[i].open(a, "2001:db8:1:" + std::to_string(1000 + i) + "::1", 200 * i));
    }
    CHECK(a.http_count() == admission_t::max_http);
    for (const auto &c : page) {
      CHECK(c.alive());
    }
  }
  {  // 沒登入的 keep-alive：20 個要求或 30 秒
    admission_t a;
    client_t c;
    c.open(a, "192.0.2.7", 1000);
    for (int i = 0; i < 19; ++i) {
      a.on_request(*c.slot, false, 1000);
    }
    CHECK(!c.slot->expired(1000) && c.slot->expired(31000));
    a.on_request(*c.slot, false, 1000);
    CHECK(c.slot->expired(1000));
    a.on_request(*c.slot, true, 40000);
    CHECK(!c.slot->expired(90000));
    a.on_request(*c.slot, false, 41000);
    CHECK(!c.slot->expired(41000));
  }
  {  // WebSocket 另外算
    admission_t a;
    std::vector<std::shared_ptr<void>> sockets;
    for (size_t i = 0; i < admission_t::max_websocket; ++i) {
      sockets.push_back(a.admit_websocket());
      CHECK(sockets.back() != nullptr);
    }
    CHECK(!a.admit_websocket());
    sockets.pop_back();
    CHECK(a.admit_websocket() != nullptr);
    CHECK(a.http_count() == 0);
  }
  {  // 連線比限額物件晚走（行程結束時）
    client_t c;
    std::shared_ptr<void> w;
    {
      admission_t a;
      c.open(a, "192.0.2.7", 0);
      w = a.admit_websocket();
    }
    c.slot.reset();
    w.reset();
  }
  return report("admission");
}
