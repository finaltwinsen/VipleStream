// 瀏覽器串流直連（WebRTC 打洞）的離線 NAT 模擬：純邏輯，不開 socket、不連任何機器。
//
// 兩端各取一種路由器／網路類型，全部組合都跑；一端是主機（閘道），一端是瀏覽器。
// 候選與重試時序盡量接產品程式：閘道端用真正的 rtc_retry_t（重試間隔）與 localize_candidate（mDNS），
// 網頁端的 ICE_SERVERS／候選送出時機照 src_assets/common/assets/browser/rtc.js、session.js、compat.js；
// 對 NAT 的封包規則（EIM＋端點相關過濾、對稱式每目的地換埠、雙層 30 秒逾時、IPv6 只放行先送出的、hairpin、
// VPN 虛擬網卡、mDNS 名稱）都在這支裡模擬。位址全部用文件保留位址，不含任何實機資料。
//
// 用法：test_nat_sim [--table]    --table 輸出 markdown 表（貼進 docs/specs/browser_streaming.md 用）
#include "admission.h"
#include "check.h"
#include "rate_control.h"
#include "rtc_timing.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace gw;

namespace {
  constexpr uint64_t dtls_ms = 100;  ///< ICE 通了之後 DTLS 交握大概還要這麼久（只影響顯示秒數）
  constexpr uint64_t ws_ms = 20;
  constexpr uint64_t probe_ms = 50;
  constexpr uint64_t transit_ms = 20;  ///< 單程；來回 40 ms 的一般線路
  constexpr uint64_t connect_timeout_ms = 20000;  ///< 產品 rtc_connect_ms

  enum class profile_e {
    none,
    home,
    sym_inc,
    sym_rand,
    carrier,
    v6fw,
    hairpin,
    vpn,
    mdns,
  };

  constexpr profile_e kProfiles[] = {
    profile_e::none, profile_e::home, profile_e::sym_inc, profile_e::sym_rand, profile_e::carrier,
    profile_e::v6fw, profile_e::hairpin, profile_e::vpn, profile_e::mdns,
  };

  const char *profile_name(profile_e p) {
    switch (p) {
      case profile_e::none: return "none";
      case profile_e::home: return "home";
      case profile_e::sym_inc: return "sym_inc";
      case profile_e::sym_rand: return "sym_rand";
      case profile_e::carrier: return "carrier";
      case profile_e::v6fw: return "v6fw";
      case profile_e::hairpin: return "hairpin";
      case profile_e::vpn: return "vpn";
      case profile_e::mdns: return "mdns";
    }
    return "?";
  }

  enum class side_e { host, browser };

  struct policy_t {
    bool keep_early {false};       ///< 修正前：offer 之前收到的閘道候選會被清掉
    bool candidate_grace {false};  ///< 修正前：answer 後固定 5 秒，候選晚到也不等
    bool gateway_prflx {true};     ///< 閘道從驗證過的 STUN 請求學對方位址（libjuice agent_dispatch_stun；固定埠時用 ufrag 認人）
    std::array<uint64_t, 2> host_stun_ms {60, 60};  ///< 主機每次重試輪替一家 STUN（第 0/1 家）
    uint64_t browser_stun_ms {60};  ///< 瀏覽器同時問兩家 STUN
    bool unlimited_deadline {false};
    bool retry_after_drop {true};
    int max_attempts {4};
    uint64_t max_elapsed_ms {40000};
  };

  struct mapping_t {
    std::string in_ip;
    uint16_t in_port {};
    std::string dest_ip;
    uint16_t dest_port {};
    std::string ext_ip;
    uint16_t ext_port {};
    uint64_t last {};
    std::set<std::string> allowed;
  };

  std::string pair_key(std::string_view ip, uint16_t port) {
    return std::string {ip} + ":" + std::to_string(port);
  }

  struct nat_layer_t {
    enum class kind_e { cone, sym_inc, sym_rand } kind {kind_e::cone};
    std::string public_ip;
    uint64_t timeout_ms {};
    uint16_t next_port {};
    std::vector<mapping_t> maps;
    uint32_t rng {0x9e3779b9u};

    uint32_t next_rand() {
      rng = rng * 1664525u + 1013904223u;
      return rng;
    }

    uint16_t alloc_port() {
      if (kind == kind_e::sym_rand) {
        for (int i = 0; i < 2000; ++i) {
          const auto p = static_cast<uint16_t>(32768 + next_rand() % 30000);
          bool used = false;
          for (const auto &m : maps) {
            if (m.ext_port == p) {
              used = true;
              break;
            }
          }
          if (!used) return p;
        }
      }
      const auto p = next_port;
      ++next_port;
      if (next_port < 20000) next_port = 20000;
      return p;
    }

    void expire(uint64_t now) {
      if (!timeout_ms) return;
      maps.erase(std::remove_if(maps.begin(), maps.end(), [&](const mapping_t &m) {
        return now > m.last && now - m.last > timeout_ms;
      }), maps.end());
    }

    mapping_t *obtain(const std::string &in_ip, uint16_t in_port, const std::string &dest_ip, uint16_t dest_port, uint64_t now) {
      expire(now);
      for (auto &m : maps) {
        if (m.in_ip != in_ip || m.in_port != in_port) continue;
        if (kind != kind_e::cone && (m.dest_ip != dest_ip || m.dest_port != dest_port)) continue;
        m.allowed.insert(pair_key(dest_ip, dest_port));
        m.last = now;
        return &m;
      }
      mapping_t m;
      m.in_ip = in_ip;
      m.in_port = in_port;
      m.dest_ip = dest_ip;
      m.dest_port = dest_port;
      m.ext_ip = public_ip;
      m.ext_port = alloc_port();
      m.allowed.insert(pair_key(dest_ip, dest_port));
      m.last = now;
      maps.push_back(std::move(m));
      return &maps.back();
    }

    bool inbound(const std::string &dst_ip, uint16_t dst_port, const std::string &src_ip, uint16_t src_port, uint64_t now, std::string &out_ip, uint16_t &out_port) {
      expire(now);
      for (auto &m : maps) {
        if (m.ext_ip != dst_ip || m.ext_port != dst_port) continue;
        if (kind == kind_e::cone) {
          if (!m.allowed.count(pair_key(src_ip, src_port))) return false;
        } else {
          if (m.dest_ip != src_ip || m.dest_port != src_port) return false;
        }
        m.last = now;
        out_ip = m.in_ip;
        out_port = m.in_port;
        return true;
      }
      return false;
    }
  };

  struct endpoint_t {
    side_e side {};
    profile_e profile {};
    std::string lan_ip;
    std::string public_ip;
    std::string v6_ip;
    uint16_t port {};
    std::vector<nat_layer_t> layers;
    std::set<std::string> v6_allowed;
    bool shared_hairpin {};
    bool allow_prflx {};

    bool is_v6() const {
      return profile == profile_e::v6fw;
    }
  };

  struct candidate_t {
    enum class family_e { v4, v6 } family {family_e::v4};
    enum class type_e { host, srflx, mdns, prflx } type {type_e::host};
    std::string addr;
    uint16_t port {};
    uint64_t emitted_at {};
    uint64_t added_at {};
    bool dropped {};
    bool usable_mdns {};
    bool vpn {};
  };

  struct endpoint_state_t {
    endpoint_t ep;
    std::vector<candidate_t> local;
    std::vector<candidate_t> remote;
  };

  struct packet_t {
    uint64_t at {};  ///< 相對這次嘗試開始的到達時間
    side_e from {};
    std::string src_ip;
    uint16_t src_port {};
    std::string dst_ip;
    uint16_t dst_port {};
    bool response {};
  };

  struct sent_t {
    bool ok {};
    std::string src_ip;
    uint16_t src_port {};
  };

  bool is_private_v4(std::string_view ip) {
    return ip.starts_with("192.168.") || ip.starts_with("10.") || ip.starts_with("172.16.") || ip.starts_with("172.17.") ||
           ip.starts_with("172.18.") || ip.starts_with("172.19.") || ip.starts_with("172.2") || ip.starts_with("172.3");
  }

  std::string outer_ip(const endpoint_t &ep) {
    return ep.layers.empty() ? ep.public_ip : ep.layers.back().public_ip;
  }

  void add_layer(endpoint_t &ep, nat_layer_t::kind_e kind, const std::string &public_ip, uint64_t timeout_ms, uint16_t base_port, uint32_t seed) {
    nat_layer_t l;
    l.kind = kind;
    l.public_ip = public_ip;
    l.timeout_ms = timeout_ms;
    l.next_port = base_port;
    l.rng = seed;
    ep.layers.push_back(std::move(l));
  }

  endpoint_t make_endpoint(side_e side, profile_e profile, bool shared_hairpin) {
    endpoint_t ep;
    ep.side = side;
    ep.profile = profile;
    ep.lan_ip = side == side_e::host ? "192.168.1.10" : "192.168.1.20";
    const uint16_t base = side == side_e::host ? 51000 : 52000;
    const uint32_t seed = side == side_e::host ? 7u : 23u;
    const std::string pub = side == side_e::host ? "198.51.100.10" : "203.0.113.20";

    if (profile == profile_e::v6fw) {
      ep.public_ip = side == side_e::host ? "2001:db8:100::10" : "2001:db8:200::20";
      ep.v6_ip = ep.public_ip;
      ep.shared_hairpin = shared_hairpin;
      return ep;
    }
    if (profile == profile_e::hairpin) {
      ep.public_ip = "198.51.100.1";
      add_layer(ep, nat_layer_t::kind_e::cone, ep.public_ip, 0, base, seed);
    } else if (profile == profile_e::none) {
      ep.public_ip = pub;
    } else if (profile == profile_e::sym_inc) {
      ep.public_ip = pub;
      add_layer(ep, nat_layer_t::kind_e::sym_inc, ep.public_ip, 0, base, seed);
    } else if (profile == profile_e::sym_rand) {
      ep.public_ip = pub;
      add_layer(ep, nat_layer_t::kind_e::sym_rand, ep.public_ip, 0, base, seed);
    } else if (profile == profile_e::mdns && shared_hairpin) {
      // 瀏覽器只給 mDNS 名稱，而且和主機在同一台不支援 hairpin 的路由器後面
      ep.public_ip = "198.51.100.1";
      add_layer(ep, nat_layer_t::kind_e::cone, ep.public_ip, 0, base, seed);
    } else if (profile == profile_e::carrier) {
      ep.public_ip = pub;
      add_layer(ep, nat_layer_t::kind_e::cone, side == side_e::host ? "10.0.0.1" : "10.0.0.2", 30000, base, seed);
      add_layer(ep, nat_layer_t::kind_e::cone, ep.public_ip, 30000, base + 100, seed + 1);
    } else {
      // home／vpn／mdns：host 端的 mdns 對閘道沒有意義，照 home
      ep.public_ip = pub;
      add_layer(ep, nat_layer_t::kind_e::cone, ep.public_ip, 0, base, seed);
    }
    ep.shared_hairpin = shared_hairpin;
    return ep;
  }

  bool shared_lan_delivery(const endpoint_state_t &from, const endpoint_state_t &to, const std::string &dst_ip, uint16_t dst_port) {
    return from.ep.shared_hairpin && to.ep.shared_hairpin && dst_ip == to.ep.lan_ip && dst_port == to.ep.port;
  }

  sent_t send_packet_path(endpoint_state_t &from, const endpoint_state_t &to, const std::string &dst_ip, uint16_t dst_port, uint64_t now) {
    sent_t out;
    auto &ep = from.ep;
    if (ep.is_v6()) {
      if (dst_ip.find(':') == std::string::npos || ep.v6_ip.empty()) return out;
      if (dst_ip == to.ep.v6_ip && dst_port == to.ep.port) {
        ep.v6_allowed.insert(pair_key(dst_ip, dst_port));
        out.ok = true;
        out.src_ip = ep.v6_ip;
        out.src_port = ep.port;
      }
      return out;
    }
    if (dst_ip.find(':') != std::string::npos) return out;
    if (shared_lan_delivery(from, to, dst_ip, dst_port)) {
      out.ok = true;
      out.src_ip = ep.lan_ip;
      out.src_port = ep.port;
      return out;
    }
    if (ep.shared_hairpin && to.ep.shared_hairpin && dst_ip == ep.public_ip) {
      return out;  // 不支援 hairpin：送到自己的公網位址會掉
    }
    if (is_private_v4(dst_ip)) return out;  // 不同網段的內網／VPN／虛擬網卡位址到不了

    std::string cur_ip = ep.layers.empty() ? ep.public_ip : ep.lan_ip;
    uint16_t cur_port = ep.port;
    for (auto &layer : ep.layers) {
      auto *m = layer.obtain(cur_ip, cur_port, dst_ip, dst_port, now);
      cur_ip = layer.public_ip;
      cur_port = m->ext_port;
    }
    out.ok = true;
    out.src_ip = cur_ip;
    out.src_port = cur_port;
    return out;
  }

  bool receive_packet_path(endpoint_state_t &to, const std::string &dst_ip, uint16_t dst_port, const std::string &src_ip, uint16_t src_port, uint64_t now) {
    auto &ep = to.ep;
    if (ep.is_v6()) {
      if (dst_ip != ep.v6_ip || dst_port != ep.port) return false;
      return ep.v6_allowed.count(pair_key(src_ip, src_port)) != 0;
    }
    if (dst_ip.find(':') != std::string::npos) return false;
    if (ep.layers.empty() || (ep.shared_hairpin && dst_ip == ep.lan_ip && dst_port == ep.port)) {
      if (dst_ip == ep.lan_ip && dst_port == ep.port) return true;
      if (dst_ip == ep.public_ip && dst_port == ep.port) return true;
      return false;
    }
    std::string cur_ip = dst_ip;
    uint16_t cur_port = dst_port;
    for (auto it = ep.layers.rbegin(); it != ep.layers.rend(); ++it) {
      std::string next_ip;
      uint16_t next_port {};
      if (!it->inbound(cur_ip, cur_port, src_ip, src_port, now, next_ip, next_port)) return false;
      cur_ip = next_ip;
      cur_port = next_port;
    }
    return cur_ip == ep.lan_ip && cur_port == ep.port;
  }

  std::string mdns_text(const candidate_t &c) {
    return "candidate:1 1 udp 2122260223 " + c.addr + " " + std::to_string(c.port) + " typ host generation 0";
  }

  candidate_t localize_browser_candidate(const candidate_t &c, const std::string &known_address) {
    candidate_t out = c;
    if (c.type != candidate_t::type_e::mdns) return out;
    const std::string localized = localize_candidate(mdns_text(c), known_address);
    if (localized.empty()) {
      out.dropped = true;
      return out;
    }
    std::string_view sv {localized};
    std::array<std::string_view, 6> fields {};
    for (auto &f : fields) {
      const auto sp = sv.find(' ');
      f = sv.substr(0, sp);
      if (sp != std::string_view::npos) sv.remove_prefix(sp + 1);
    }
    if (fields[4].ends_with(".local")) {
      out.dropped = true;  // 模擬裡沒有 mDNS 名稱解析（Windows 也只是留著名稱等逾時）
      return out;
    }
    out.addr = std::string {fields[4]};
    return out;
  }

  bool known_remote(const endpoint_state_t &st, const std::string &ip, uint16_t port) {
    for (const auto &c : st.remote) {
      if (!c.dropped && c.addr == ip && c.port == port) return true;
    }
    return false;
  }

  struct attempt_result_t {
    bool success {};
    uint64_t connected_at {};
    uint64_t drop_at {};
    bool gateway_path {};
  };

  struct scenario_t {
    profile_e host_profile {};
    profile_e browser_profile {};
    bool direct_entry {true};
  };

  struct runner_t {
    policy_t policy;
    scenario_t sc;

    endpoint_state_t host;
    endpoint_state_t browser;
    std::deque<packet_t> packets;
    std::map<std::pair<int, size_t>, uint64_t> next_probe[2];
    std::vector<std::pair<uint64_t, candidate_t>> browser_pending;
    std::vector<std::pair<uint64_t, candidate_t>> gateway_pending;

    uint64_t global_start {};
    int attempt_no {};
    uint64_t offer_arrive {};
    uint64_t browser_ready {};
    uint64_t answer_local {};
    uint64_t candidate_at_abs {};
    bool path_up[2] {};
    uint64_t path_local[2] {};

    std::string gateway_known_browser_address() const {
      if (!sc.direct_entry) return {};
      if (host.ep.shared_hairpin && browser.ep.shared_hairpin) return browser.ep.lan_ip;
      return outer_ip(browser.ep);
    }

    static candidate_t make_host_candidate(const endpoint_state_t &st, uint64_t emit_at) {
      candidate_t c;
      c.type = candidate_t::type_e::host;
      c.port = st.ep.port;
      c.emitted_at = emit_at;
      if (st.ep.is_v6()) {
        c.family = candidate_t::family_e::v6;
        c.addr = st.ep.v6_ip;
        return c;
      }
      if (st.ep.profile == profile_e::none) {
        c.addr = st.ep.public_ip;
      } else if (st.ep.side == side_e::browser && st.ep.profile == profile_e::mdns) {
        c.type = candidate_t::type_e::mdns;
        c.addr = "browser-4f2a.local";
      } else {
        c.addr = st.ep.lan_ip;
      }
      return c;
    }

    std::vector<candidate_t> vpn_candidates(const endpoint_state_t &st, uint64_t emit_at) const {
      std::vector<candidate_t> out;
      if (st.ep.profile == profile_e::vpn && !st.ep.is_v6()) {
        candidate_t c;
        c.type = candidate_t::type_e::host;
        c.port = st.ep.port;
        c.vpn = true;
        c.emitted_at = emit_at;
        c.addr = st.ep.side == side_e::host ? "10.9.0.10" : "10.8.0.20";
        out.push_back(std::move(c));
      }
      return out;
    }

    candidate_t stun_candidate(endpoint_state_t &st, int server, uint64_t emit_at) {
      candidate_t c;
      c.type = candidate_t::type_e::srflx;
      c.port = 0;
      if (st.ep.is_v6()) return c;
      const std::string stun_ip = server == 0 ? "192.0.2.53" : "192.0.2.54";
      endpoint_state_t dummy = st;
      const auto sent = send_packet_path(st, dummy, stun_ip, 3478, global_start + emit_at);
      if (!sent.ok) return c;
      c.addr = sent.src_ip;
      c.port = sent.src_port;
      c.emitted_at = emit_at;
      return c;
    }

    void add_remote_gateway(candidate_t c, uint64_t arrival_local) {
      if (c.dropped) return;
      for (const auto &old : gateway_pending) {
        if (!old.second.dropped && old.second.addr == c.addr && old.second.port == c.port) return;
      }
      for (const auto &old : host.remote) {
        if (!old.dropped && old.addr == c.addr && old.port == c.port) return;
      }
      c.added_at = std::max(arrival_local, answer_local);
      if (arrival_local < answer_local) {
        gateway_pending.push_back({arrival_local, c});
      } else {
        host.remote.push_back(c);
      }
    }

    void add_remote_browser(candidate_t c, uint64_t arrival_local) {
      if (c.dropped) return;
      for (const auto &old : browser.remote) {
        if (!old.dropped && old.addr == c.addr && old.port == c.port) return;
      }
      if (arrival_local < browser_ready) {
        if (!policy.keep_early && arrival_local < offer_arrive) {
          return;  // 修正前：offer 還沒有到，先收到的候選被清掉
        }
        browser_pending.push_back({arrival_local, c});
        return;
      }
      c.added_at = arrival_local;
      browser.remote.push_back(c);
    }

    void on_browser_candidate_arrives(candidate_t c, uint64_t arrival_local) {
      c = localize_browser_candidate(c, gateway_known_browser_address());
      if (c.dropped) return;
      candidate_at_abs = std::max(candidate_at_abs, global_start + arrival_local);
      add_remote_gateway(c, arrival_local);
    }

    void send_ice(side_e from_side, const std::string &dst_ip, uint16_t dst_port, uint64_t at_local, bool response) {
      auto &from = from_side == side_e::host ? host : browser;
      auto &to = from_side == side_e::host ? browser : host;
      if (from.ep.is_v6() && dst_ip.find(':') == std::string::npos) return;
      if (!from.ep.is_v6() && dst_ip.find(':') != std::string::npos) return;
      const auto sent = send_packet_path(from, to, dst_ip, dst_port, global_start + at_local);
      if (!sent.ok) return;
      packet_t p;
      p.at = at_local + transit_ms;
      p.from = from_side;
      p.src_ip = sent.src_ip;
      p.src_port = sent.src_port;
      p.dst_ip = dst_ip;
      p.dst_port = dst_port;
      p.response = response;
      packets.push_back(std::move(p));
    }

    void process_packets(uint64_t local) {
      while (true) {
        auto it = std::find_if(packets.begin(), packets.end(), [&](const packet_t &p) { return p.at <= local; });
        if (it == packets.end()) return;
        const packet_t p = std::move(*it);
        packets.erase(it);
        const uint64_t abs_at = global_start + p.at;
        auto &receiver = p.from == side_e::host ? browser : host;
        if (!receive_packet_path(receiver, p.dst_ip, p.dst_port, p.src_ip, p.src_port, abs_at)) continue;
        if (p.response) {
          const int side = p.from == side_e::host ? 1 : 0;  // 回應回到送 probe 的那一端
          if (!path_up[side]) {
            path_up[side] = true;
            path_local[side] = p.at;
          }
          continue;
        }
        if (!known_remote(receiver, p.src_ip, p.src_port) && !receiver.ep.allow_prflx) continue;
        if (receiver.ep.allow_prflx && !known_remote(receiver, p.src_ip, p.src_port)) {
          candidate_t pr;
          pr.type = candidate_t::type_e::prflx;
          pr.addr = p.src_ip;
          pr.port = p.src_port;
          pr.added_at = p.at;
          receiver.remote.push_back(std::move(pr));
        }
        send_ice(receiver.ep.side, p.src_ip, p.src_port, p.at, true);
      }
    }

    void send_probes(uint64_t local) {
      auto one = [&](int side_idx, side_e side) {
        auto &st = side == side_e::host ? host : browser;
        for (size_t li = 0; li < st.local.size(); ++li) {
          for (size_t ri = 0; ri < st.remote.size(); ++ri) {
            const auto &rc = st.remote[ri];
            if (rc.dropped) continue;
            const uint64_t avail = std::max(st.local[li].emitted_at, rc.added_at);
            if (local < avail) continue;
            const auto key = std::make_pair(side_idx, li * 4096 + ri);
            auto it = next_probe[side_idx].find(key);
            if (it == next_probe[side_idx].end()) {
              it = next_probe[side_idx].emplace(key, local).first;
            }
            if (local >= it->second) {
              send_ice(side, rc.addr, rc.port, local, false);
              it->second = local + probe_ms;
            }
          }
        }
      };
      one(0, side_e::host);
      one(1, side_e::browser);
    }

    bool deadline_expired(uint64_t local) const {
      if (policy.unlimited_deadline) return false;
      const uint64_t abs_now = global_start + local;
      if (!answer_local) return false;
      if (abs_now - global_start > connect_timeout_ms) return true;
      const uint64_t answered_abs = global_start + answer_local;
      const uint64_t deadline = policy.candidate_grace ? rtc_path_deadline(answered_abs, candidate_at_abs) : answered_abs + rtc_path_ms;
      return abs_now > deadline && (abs_now % 250 == 0);
    }

    attempt_result_t run_attempt(uint64_t start_abs, int no) {
      global_start = start_abs;
      attempt_no = no;
      packets.clear();
      browser_pending.clear();
      gateway_pending.clear();
      for (auto &m : next_probe) m.clear();
      for (bool &b : path_up) b = false;
      for (auto &t : path_local) t = 0;
      candidate_at_abs = 0;

      const bool shared = sc.host_profile == profile_e::hairpin &&
                         (sc.browser_profile == profile_e::hairpin || sc.browser_profile == profile_e::mdns);
      host = endpoint_state_t {};
      browser = endpoint_state_t {};
      host.ep = make_endpoint(side_e::host, sc.host_profile, shared);
      browser.ep = make_endpoint(side_e::browser, sc.browser_profile, shared);
      host.ep.port = 48019;
      browser.ep.port = static_cast<uint16_t>(40000 + (no % 100) * 2);
      host.ep.allow_prflx = policy.gateway_prflx;
      browser.ep.allow_prflx = true;

      offer_arrive = 2 + ws_ms;  // 22
      browser_ready = offer_arrive + 10;  // 32
      answer_local = browser_ready + 20 + ws_ms;  // 72
      const uint64_t browser_gather = browser_ready;
      const uint64_t host_stun_delay = policy.host_stun_ms[no % 2];

      struct event_t {
        uint64_t at;
        int kind;  // 0 host local emit, 1 browser local emit, 2 host deliver to browser, 3 browser deliver to gateway, 4 ready, 5 answer
        candidate_t cand;
        side_e from {};
      };
      std::vector<event_t> events;
      auto schedule_emit = [&](side_e side, candidate_t cand, uint64_t emit_at) {
        event_t ev;
        ev.at = emit_at;
        ev.kind = side == side_e::host ? 0 : 1;
        ev.cand = cand;
        ev.from = side;
        events.push_back(ev);
        event_t dv;
        dv.at = emit_at + ws_ms;
        dv.kind = side == side_e::host ? 2 : 3;
        dv.cand = cand;
        dv.from = side;
        events.push_back(dv);
      };

      // host 的候選：libjuice 同步收 host 候選，可能在 offer 之前就送出
      schedule_emit(side_e::host, make_host_candidate(host, 0), 0);
      for (auto &c : vpn_candidates(host, 0)) schedule_emit(side_e::host, c, 0);
      {
        auto c = stun_candidate(host, no % 2, host_stun_delay);
        if (c.port) schedule_emit(side_e::host, c, host_stun_delay);
      }
      // 瀏覽器收到 offer 後才收集候選
      schedule_emit(side_e::browser, make_host_candidate(browser, browser_gather), browser_gather);
      for (auto &c : vpn_candidates(browser, browser_gather)) schedule_emit(side_e::browser, c, browser_gather);
      {
        const uint64_t emit_at = browser_gather + policy.browser_stun_ms;
        const auto c0 = stun_candidate(browser, 0, emit_at);
        if (c0.port) schedule_emit(side_e::browser, c0, c0.emitted_at);
        const auto c1 = stun_candidate(browser, 1, emit_at);
        if (c1.port && (c1.addr != c0.addr || c1.port != c0.port)) schedule_emit(side_e::browser, c1, c1.emitted_at);
      }
      events.push_back({browser_ready, 4, {}, side_e::browser});
      events.push_back({answer_local, 5, {}, side_e::browser});
      std::stable_sort(events.begin(), events.end(), [](const event_t &a, const event_t &b) { return a.at < b.at; });

      bool answered = false;
      attempt_result_t result;
      size_t ei = 0;
      const uint64_t loop_limit = policy.unlimited_deadline ? 12000 : 6000;  // 單次嘗試不會比連線逾時更久
      for (uint64_t local = 0; local <= loop_limit; local += 10) {
        while (ei < events.size() && events[ei].at <= local) {
          const auto &ev = events[ei];
          if (ev.kind == 0 || ev.kind == 1) {
            auto &st = ev.from == side_e::host ? host : browser;
            candidate_t c = ev.cand;
            c.emitted_at = ev.at;
            st.local.push_back(c);
            if (ev.from == side_e::host) {
              candidate_at_abs = std::max(candidate_at_abs, global_start + ev.at);
            }
          } else if (ev.kind == 2) {
            add_remote_browser(ev.cand, ev.at);
          } else if (ev.kind == 3) {
            on_browser_candidate_arrives(ev.cand, ev.at);
          } else if (ev.kind == 4) {
            for (auto &p : browser_pending) {
              auto c = p.second;
              c.added_at = browser_ready;
              bool dup = false;
              for (const auto &old : browser.remote) {
                if (!old.dropped && old.addr == c.addr && old.port == c.port) {
                  dup = true;
                  break;
                }
              }
              if (!dup) browser.remote.push_back(std::move(c));
            }
            browser_pending.clear();
          } else if (ev.kind == 5) {
            answered = true;
            for (auto &p : gateway_pending) {
              host.remote.push_back(p.second);
            }
            gateway_pending.clear();
          }
          ++ei;
        }
        process_packets(local);
        if (path_up[0] && path_up[1]) {
          result.success = true;
          result.connected_at = global_start + std::max(path_local[0], path_local[1]) + dtls_ms;
          result.gateway_path = true;
          return result;
        }
        if (answered && deadline_expired(local)) {
          result.success = false;
          result.drop_at = global_start + local;
          result.gateway_path = path_up[0];
          return result;
        }
        send_probes(local);
      }
      result.success = false;
      result.drop_at = global_start + loop_limit;
      result.gateway_path = path_up[0];
      return result;
    }

    attempt_result_t run_with_retries() {
      rtc_retry_t retry;
      uint64_t start = 0;
      for (int attempt = 0; attempt < policy.max_attempts; ++attempt) {
        if (start > policy.max_elapsed_ms) break;
        auto r = run_attempt(start, attempt);
        if (r.success) return r;
        if (!policy.retry_after_drop) break;
        uint64_t drop = r.drop_at ? r.drop_at : start + rtc_path_ms;
        const uint64_t wait = retry.on_dropped(drop, true);
        uint64_t next = drop + wait;
        // 主控 tick 每 250 ms 一次，retry_at 到了下一個 tick 才開始
        start = ((next + 249) / 250) * 250;
      }
      return {};
    }
  };

  struct result_t {
    bool theory {};
    bool ok_direct {};
    bool ok_tunnel {};
    uint64_t ms_direct {};
    uint64_t ms_tunnel {};
    bool over5_direct {};
    bool over5_tunnel {};
    std::string why;
  };

  policy_t current_policy() {
    policy_t p;
    p.keep_early = true;
    p.candidate_grace = true;
    p.gateway_prflx = true;
    return p;
  }

  bool run_ok(profile_e h, profile_e b, bool direct, policy_t p, uint64_t &ms) {
    runner_t r;
    r.policy = p;
    r.sc = {h, b, direct};
    const auto res = r.run_with_retries();
    ms = res.success ? res.connected_at : 0;
    return res.success;
  }

  result_t classify(profile_e h, profile_e b, const policy_t &cur) {
    result_t out;
    policy_t theory;
    theory.keep_early = true;
    theory.candidate_grace = true;
    theory.gateway_prflx = true;
    theory.unlimited_deadline = true;
    theory.retry_after_drop = false;
    theory.max_attempts = 1;
    theory.browser_stun_ms = cur.browser_stun_ms;
    theory.host_stun_ms = cur.host_stun_ms;
    uint64_t tms = 0;
    out.theory = run_ok(h, b, true, theory, tms);
    out.ok_direct = run_ok(h, b, true, cur, out.ms_direct);
    out.ok_tunnel = run_ok(h, b, false, cur, out.ms_tunnel);
    out.over5_direct = out.ok_direct && out.ms_direct > 5000;
    out.over5_tunnel = out.ok_tunnel && out.ms_tunnel > 5000;
    if (out.theory && (!out.ok_direct || out.over5_direct) && !out.why.empty()) {
      // 下面填
    }
    return out;
  }

  std::string failure_reason(profile_e h, profile_e b, bool direct, const policy_t &cur) {
    uint64_t ms = 0;
    auto try_p = [&](bool keep_early, bool gateway_prflx, bool grace) {
      policy_t p = cur;
      p.keep_early = keep_early;
      p.gateway_prflx = gateway_prflx;
      p.candidate_grace = grace;
      return run_ok(h, b, direct, p, ms);
    };
    if (!try_p(true, true, true)) return "nat-matrix-or-other";
    if (!cur.keep_early && try_p(true, cur.gateway_prflx, cur.candidate_grace)) return "early-candidate-dropped";
    if (!cur.gateway_prflx && try_p(cur.keep_early, true, cur.candidate_grace)) return "gateway-no-prflx";
    if (!cur.candidate_grace && try_p(cur.keep_early, cur.gateway_prflx, true)) return "late-candidate-timeout";
    if (!cur.keep_early && !cur.gateway_prflx) return "both-early-and-prflx";
    return "other";
  }

  std::string fmt_ms(uint64_t ms) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f", static_cast<double>(ms) / 1000.0);
    return buf;
  }

  std::string cell(const result_t &r, bool direct) {
    if (!r.theory) return "×";
    const bool ok = direct ? r.ok_direct : r.ok_tunnel;
    const uint64_t ms = direct ? r.ms_direct : r.ms_tunnel;
    const bool over5 = direct ? r.over5_direct : r.over5_tunnel;
    if (!ok) return "—";
    return fmt_ms(ms) + (over5 ? "*" : "");
  }
}  // namespace

int main(int argc, char **argv) {
  const bool table = argc > 1 && std::strcmp(argv[1], "--table") == 0;
  const policy_t cur = current_policy();

  std::map<std::pair<profile_e, profile_e>, result_t> results;
  int theory_yes = 0;
  int theory_no = 0;
  int ours_fail = 0;
  int ours_over5 = 0;
  for (const auto h : kProfiles) {
    for (const auto b : kProfiles) {
      auto r = classify(h, b, cur);
      if (r.theory) {
        ++theory_yes;
        if (!r.ok_direct) {
          r.why = failure_reason(h, b, true, cur);
          ++ours_fail;
        } else if (r.over5_direct) {
          r.why = "over5-retry-or-wait";
          ++ours_over5;
        }
      } else {
        ++theory_no;
      }
      results[{h, b}] = r;
    }
  }

  // 單元檢查：基本 NAT 組合的結論
  const auto at = [&](profile_e h, profile_e b) -> const result_t & {
    return results[std::make_pair(h, b)];
  };
  CHECK(at(profile_e::home, profile_e::home).theory);
  CHECK(at(profile_e::home, profile_e::home).ok_direct);
  CHECK(!at(profile_e::sym_inc, profile_e::home).theory);
  CHECK(!at(profile_e::home, profile_e::sym_inc).theory);
  CHECK(!at(profile_e::sym_inc, profile_e::sym_rand).theory);
  CHECK(at(profile_e::v6fw, profile_e::v6fw).theory);
  CHECK(at(profile_e::v6fw, profile_e::v6fw).ok_direct);  // 先到的閘道候選要留著，瀏覽器才送得出 IPv6 探測
  CHECK(at(profile_e::none, profile_e::sym_inc).ok_direct);  // 來源埠跟 srflx 不同，靠閘道從封包學到的位址回應
  CHECK(at(profile_e::none, profile_e::sym_rand).ok_direct);
  CHECK(at(profile_e::hairpin, profile_e::mdns).ok_tunnel);  // 只有 .local 名稱也一樣
  for (const auto &[key, r] : results) {
    CHECK(!r.theory || (r.ok_direct && r.ok_tunnel));  // 理論可通的都要打得通
  }
  CHECK(!at(profile_e::v6fw, profile_e::home).theory);
  CHECK(!at(profile_e::home, profile_e::v6fw).theory);

  // 晚到的候選：主機第一次問到慢的 STUN（5.15 秒才回），下一次重試輪到另一家（0.06 秒）
  {
    policy_t slow = cur;
    slow.host_stun_ms = {5220, 60};
    policy_t old = slow;
    old.candidate_grace = false;
    policy_t grace = slow;
    grace.candidate_grace = true;
    uint64_t old_ms = 0;
    uint64_t grace_ms = 0;
    const bool old_ok = run_ok(profile_e::home, profile_e::home, true, old, old_ms);
    const bool grace_ok = run_ok(profile_e::home, profile_e::home, true, grace, grace_ms);
    if (table) {
      std::printf("\n慢 STUN 情境（一般家用×一般家用）：沒有寬限 %s%s，有晚到候選寬限 %s%s\n",
                  old_ok ? fmt_ms(old_ms).c_str() : "fail", old_ok ? " 秒" : "",
                  grace_ok ? fmt_ms(grace_ms).c_str() : "fail", grace_ok ? " 秒" : "");
    }
    CHECK(old_ok && old_ms > 6000);
    CHECK(grace_ok && grace_ms < old_ms && grace_ms <= 5500);
  }

  if (table) {
    std::printf("| 主機＼瀏覽器 |");
    for (const auto b : kProfiles) std::printf(" `%s` |", profile_name(b));
    std::printf("\n|---|");
    for (size_t i = 0; i < std::size(kProfiles); ++i) std::printf("---|");
    std::printf("\n");
    for (const auto h : kProfiles) {
      std::printf("| `%s` |", profile_name(h));
      for (const auto b : kProfiles) {
        const auto &r = results[{h, b}];
        const bool mdns = b == profile_e::mdns;
        if (mdns && r.ok_direct != r.ok_tunnel) {
          std::printf(" %s / %s |", cell(r, true).c_str(), cell(r, false).c_str());
        } else if (mdns && r.over5_direct != r.over5_tunnel) {
          std::printf(" %s / %s |", cell(r, true).c_str(), cell(r, false).c_str());
        } else {
          std::printf(" %s |", cell(r, true).c_str());
        }
      }
      std::printf("\n");
    }
    std::printf("\n理論可通 %d、理論不可通 %d；目前直接走入口可通但打不通 %d、可通但超過 5 秒 %d\n", theory_yes, theory_no, ours_fail, ours_over5);
    for (const auto h : kProfiles) {
      for (const auto b : kProfiles) {
        const auto &r = results[{h, b}];
        if (r.theory && (!r.ok_direct || r.over5_direct || !r.ok_tunnel || r.over5_tunnel)) {
          const std::string why_direct = (!r.ok_direct || r.over5_direct) ? failure_reason(h, b, true, cur) : "";
          const std::string why_tunnel = (!r.ok_tunnel || r.over5_tunnel) ? failure_reason(h, b, false, cur) : "";
          std::printf("- `%s` × `%s`：direct=%s%s%s，tunnel=%s%s%s，原因 %s%s%s\n", profile_name(h), profile_name(b),
                      r.ok_direct ? fmt_ms(r.ms_direct).c_str() : "fail", r.over5_direct ? "*" : "", "",
                      r.ok_tunnel ? fmt_ms(r.ms_tunnel).c_str() : "fail", r.over5_tunnel ? "*" : "", "",
                      why_direct.c_str(), why_direct.empty() || why_tunnel.empty() || why_direct == why_tunnel ? "" : " / ",
                      why_direct == why_tunnel ? "" : why_tunnel.c_str());
        }
      }
    }
  } else {
    std::printf("nat sim: theory %d yes / %d no; ours direct fail %d, over5 %d\n", theory_yes, theory_no, ours_fail, ours_over5);
  }
  return report("test_nat_sim");
}
