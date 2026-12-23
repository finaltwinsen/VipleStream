/**
 * @file admission.cpp
 */
#include "admission.h"

#include <algorithm>
#include <array>
#include <optional>
#include <vector>

namespace gw {
  namespace {
    namespace ip = boost::asio::ip;

    constexpr double source_burst = 24;
    constexpr double source_rate = 5;
    // §REVIEW-1223 R1-L1：較大的範圍也加上上限（都比單一來源寬）
    constexpr double network_burst = 48;
    constexpr double network_rate = 10;
    constexpr double region_burst = 60;
    constexpr double region_rate = 20;
    constexpr uint64_t known_ms = 24 * 3600 * 1000ull;
    constexpr size_t max_known = 256;
    constexpr size_t max_rates = 1024;

    ip::address unmapped(const ip::address &a) {
      if (a.is_v6() && a.to_v6().is_v4_mapped()) {
        return ip::make_address_v4(ip::v4_mapped, a.to_v6());
      }
      return a;
    }

    /// 內網（含電信商 NAT 與 Tailscale 用的 100.64/10）：代理可能在同一個區網的另一台機器上
    bool is_private(const ip::address &address) {
      const auto a = unmapped(address);
      if (a.is_loopback()) {
        return true;
      }
      if (a.is_v6()) {
        const auto b = a.to_v6().to_bytes();
        return (b[0] & 0xFE) == 0xFC || a.to_v6().is_link_local();
      }
      const auto b = a.to_v4().to_bytes();
      return b[0] == 10 || (b[0] == 172 && (b[1] & 0xF0) == 16) || (b[0] == 192 && b[1] == 168) || (b[0] == 169 && b[1] == 254) || (b[0] == 100 && (b[1] & 0xC0) == 64);
    }

    std::optional<ip::address> parse(std::string_view s) {
      while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
      }
      while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
      }
      if (s.empty() || s.size() > 64) {
        return std::nullopt;
      }
      boost::system::error_code ec;
      const auto a = ip::make_address(std::string {s}, ec);
      return ec ? std::nullopt : std::optional {a};
    }

    std::string v6_prefix(const ip::address_v6 &a, int bytes) {
      auto b = a.to_bytes();
      std::fill(b.begin() + bytes, b.end(), static_cast<unsigned char>(0));
      return ip::address_v6 {b}.to_string() + "/" + std::to_string(bytes * 8);
    }
  }  // namespace

  bool is_loopback(const ip::address &address) {
    return unmapped(address).is_loopback();
  }

  std::string source_key(const ip::address &address) {
    const auto a = unmapped(address);
    if (a.is_v4()) {
      return a.to_string();
    }
    return v6_prefix(a.to_v6(), 8);
  }

  source_scope_t source_scope(std::string_view source) {
    const auto a = parse(source.substr(0, source.find('/')));
    if (!a) {
      return {};
    }
    if (is_private(*a)) {
      return {true, {}, {}};
    }
    if (a->is_v6()) {
      return {false, v6_prefix(a->to_v6(), 6), v6_prefix(a->to_v6(), 4)};
    }
    auto b = a->to_v4().to_bytes();
    b[3] = 0;
    return {false, {}, ip::address_v4 {b}.to_string() + "/24"};
  }

  std::string client_source(const ip::address &peer, std::string_view forwarded_for, std::string_view cf_connecting_ip) {
    if (!is_private(peer)) {
      return source_key(peer);
    }
    const auto comma = forwarded_for.rfind(',');
    const auto last = parse(comma == std::string_view::npos ? forwarded_for : forwarded_for.substr(comma + 1));
    if (last && !is_private(*last)) {
      return source_key(*last);
    }
    if (const auto cf = parse(cf_connecting_ip); cf && !is_private(*cf)) {
      return source_key(*cf);
    }
    if (last && !is_loopback(*last)) {
      return source_key(*last);
    }
    return is_loopback(peer) ? std::string {} : source_key(peer);
  }

  std::string direct_address(const ip::address &peer, bool forwarded) {
    const auto a = unmapped(peer);
    if (forwarded || is_loopback(a) || (a.is_v6() && a.to_v6().is_link_local())) {
      return {};
    }
    return a.to_string();
  }

  std::string localize_candidate(const std::string &candidate, const std::string &address) {
    // candidate:<foundation> <component> <protocol> <priority> <address> <port> typ …
    std::size_t begin = 0;
    for (int i = 0; i < 4; ++i) {
      begin = candidate.find(' ', begin);
      if (begin == std::string::npos) {
        return candidate;
      }
      ++begin;
    }
    const auto end = candidate.find(' ', begin);
    if (end == std::string::npos || !std::string_view {candidate}.substr(begin, end - begin).ends_with(".local")) {
      return candidate;
    }
    if (!address.empty()) {
      return candidate.substr(0, begin) + address + candidate.substr(end);
    }
#ifdef _WIN32
    return candidate;  // Windows 的名稱查詢自己會做 mDNS
#else
    return {};
#endif
  }

  std::string candidate_kind(std::string_view candidate) {
    std::array<std::string_view, 8> field {};
    for (auto &f : field) {
      const auto space = candidate.find(' ');
      f = candidate.substr(0, space);
      candidate.remove_prefix(space == std::string_view::npos ? candidate.size() : space + 1);
    }
    const auto protocol = field[2];
    const auto address = field[4];
    const auto type = field[7];
    if ((protocol != "udp" && protocol != "UDP") || field[6] != "typ") {
      return {};
    }
    // 只收認得的：這裡的字串會進 log，頁面送什麼來都不能照抄
    if (type != "host" && type != "srflx" && type != "prflx" && type != "relay") {
      return {};
    }
    return std::string {type} + (address.ends_with(".local") ? "name" : address.find(':') != std::string_view::npos ? "6" : "4");
  }

  bool token_bucket_t::available(uint64_t now) {
    if (now > last) {
      tokens = std::min(burst, tokens + rate * static_cast<double>(now - last) / 1000);
      last = now;
    }
    return tokens >= 1;
  }

  bool admission_t::take_rate(const std::string &source, bool shared, uint64_t now) {
    if (shared) {
      if (!proxies.available(now)) {
        return false;
      }
      proxies.take();
      return true;
    }
    struct limit_t {
      std::string key;
      double burst;
      double rate;
    };

    std::vector<limit_t> limits {{source, source_burst, source_rate}};
    const auto friendly = known.find(source);
    const bool stranger = friendly == known.end() || now - friendly->second > known_ms;
    if (stranger) {
      // 登入過的只看自己的額度：同一家業者有別人在灌，也不可以把他擋在外面
      auto scope = source_scope(source);
      if (!scope.network.empty()) {
        limits.push_back({std::move(scope.network), network_burst, network_rate});
      }
      if (!scope.region.empty()) {
        limits.push_back({std::move(scope.region), region_burst, region_rate});
      }
    }
    // 先看自己與所在範圍的額度：單一來源再怎麼灌，也不可以扣到大家共用的那份
    for (const auto &l : limits) {
      if (const auto it = rates.find(l.key); it != rates.end() && !it->second.available(now)) {
        return false;
      }
    }
    if (stranger) {
      if (!everyone.available(now)) {
        return false;
      }
      everyone.take();
    }
    if (rates.size() >= max_rates) {
      std::erase_if(rates, [now](auto &r) {
        return r.second.full(now);  // 額度已滿的跟沒見過的一樣
      });
    }
    for (const auto &l : limits) {
      auto &bucket = rates.try_emplace(l.key, l.burst, l.rate).first->second;
      bucket.available(now);
      bucket.take();
    }
    return true;
  }

  bool admission_t::make_room(const std::string &source, bool only_source) {
    std::string target = source;
    if (!only_source) {
      std::map<std::string_view, size_t> counts;
      size_t most = 0;
      for (const auto *s : book->slots) {
        if (!s->trusted && ++counts[s->group] > most) {
          most = counts[s->group];
          target = s->group;
        }
      }
    }
    // slots 照連上的先後排：第一個閒著的就是最舊的；都在忙就拿最舊的（對方可能故意不收回應）
    slot_t *victim = nullptr;
    for (auto *s : book->slots) {
      if (s->trusted || (only_source ? s->source : s->group) != target) {
        continue;
      }
      if (!s->busy) {
        victim = s;
        break;
      }
      victim = victim ? victim : s;
    }
    if (!victim) {
      return false;
    }
    book->slots.remove(victim);
    const auto cut = std::move(victim->cut);
    victim->cut = nullptr;
    if (cut) {
      cut();  // 之後 victim 可能已經不在了
    }
    return true;
  }

  std::shared_ptr<admission_t::slot_t> admission_t::admit(const ip::address &peer, uint64_t now) {
    // 代理背後是很多人，不能把它當成一個來源。代理可能在同一個區網的另一台機器上（路由器、NAS），這時還沒收到要求、
    // 分不出是代理還是區網裡的瀏覽器，所以內網的對端一律當成代理
    const bool shared = is_private(peer);
    const auto source = source_key(peer);
    if (!take_rate(source, shared, now)) {
      ++refused;
      return nullptr;
    }
    const auto same = std::count_if(book->slots.begin(), book->slots.end(), [&](const auto *s) {
      return s->source == source;
    });
    if ((!shared && static_cast<size_t>(same) >= max_per_source && !make_room(source, true)) || (book->slots.size() >= max_http && !make_room(source, false))) {
      ++refused;
      return nullptr;
    }
    auto slot = std::shared_ptr<slot_t> {new slot_t, [b = book](slot_t *s) {
                                           b->slots.remove(s);
                                           delete s;
                                         }};
    slot->source = source;
    slot->group = source_scope(source).network;
    if (slot->group.empty()) {
      slot->group = source;
    }
    slot->local = is_loopback(peer);
    slot->since = now;
    book->slots.push_back(slot.get());
    return slot;
  }

  std::shared_ptr<void> admission_t::admit_websocket() {
    if (book->websockets >= max_websocket) {
      ++refused;
      return nullptr;
    }
    ++book->websockets;
    return {book.get(), [b = book](void *) {
              --b->websockets;
            }};
  }

  void admission_t::on_request(slot_t &slot, bool logged_in, uint64_t now) {
    slot.busy = true;
    slot.trusted = logged_in;
    if (!logged_in) {
      ++slot.requests;
      return;
    }
    slot.requests = 0;
    slot.since = now;
    if (!slot.local) {
      if (known.size() >= max_known && !known.contains(slot.source)) {
        known.erase(std::min_element(known.begin(), known.end(), [](const auto &a, const auto &b) {
          return a.second < b.second;
        }));
      }
      known[slot.source] = now;
    }
  }
}  // namespace gw
