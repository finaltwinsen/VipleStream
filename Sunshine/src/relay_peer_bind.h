/**
 * @file src/relay_peer_bind.h
 * @brief 中繼隧道 peer UUID 宣告的純邏輯：解析、比對與緩衝挑選。
 *
 * client 在 /launch、/resume 的 query string 多帶一個 `viplerelay_tunnels` 參數，列出這一場會用來開
 * TCP／UDP 中繼隧道的 peer UUID。主機把清單記在成功的開場與對應 session 上，之後開隧道只接受清單裡的
 * peer。沒帶參數的舊 client 維持原本的「近期簽章開場即可」規則。
 *
 * 不依賴其他專案標頭，單元測試在 tests/unit/test_relay_peer_bind.cpp。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace relay_peer_bind {

  inline constexpr std::string_view kParamName = "viplerelay_tunnels";
  inline constexpr std::size_t kMaxPeers = 4;
  inline constexpr std::size_t kMaxPeerLen = 64;
  inline constexpr std::size_t kMaxParamLen = 256;

  /// 一次 declare 的結果。declared＝query 裡有這個參數（即使是空的或壞的）。
  struct peer_list_t {
    bool declared = false;
    bool valid = true;
    std::vector<std::string> peers;
  };

  /// peer UUID 只允許 ASCII 英數與 . _ -，長度 1..kMaxPeerLen；避免控制字元進 log 或被拼進其他路徑。
  inline bool valid_peer_id(std::string_view id) {
    if (id.empty() || id.size() > kMaxPeerLen) {
      return false;
    }
    for (char c : id) {
      const bool ok =
        (c >= '0' && c <= '9') ||
        (c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') ||
        c == '.' || c == '_' || c == '-';
      if (!ok) {
        return false;
      }
    }
    return true;
  }

  /// 逗號分隔的 UUID 清單。數量、單項長度、總長度都有上限；重複項視為格式錯誤。
  inline peer_list_t parse_value(std::string_view value) {
    peer_list_t r;
    r.declared = true;
    r.valid = false;
    if (value.empty() || value.size() > kMaxParamLen) {
      return r;
    }
    std::vector<std::string> out;
    std::size_t start = 0;
    for (;;) {
      const std::size_t comma = value.find(',', start);
      const std::size_t end = comma == std::string_view::npos ? value.size() : comma;
      const std::string_view item = value.substr(start, end - start);
      if (!valid_peer_id(item) || out.size() >= kMaxPeers) {
        return r;
      }
      for (const auto &seen : out) {
        if (seen == item) {
          return r;
        }
      }
      out.emplace_back(item);
      if (comma == std::string_view::npos) {
        break;
      }
      start = comma + 1;
    }
    r.valid = true;
    r.peers = std::move(out);
    return r;
  }

  /// 從路徑（含 query string）找出 `viplerelay_tunnels=`。沒出現＝declared=false；出現但格式不對＝declared=true、valid=false。
  inline peer_list_t parse_path(std::string_view path) {
    const std::size_t q = path.find('?');
    if (q == std::string_view::npos) {
      return {};
    }
    std::size_t pos = q + 1;
    while (pos <= path.size()) {
      const std::size_t amp = path.find('&', pos);
      const std::size_t end = amp == std::string_view::npos ? path.size() : amp;
      const std::string_view part = path.substr(pos, end - pos);
      const std::size_t eq = part.find('=');
      const std::string_view name = eq == std::string_view::npos ? part : part.substr(0, eq);
      if (name == kParamName) {
        if (eq == std::string_view::npos) {
          peer_list_t bad;
          bad.declared = true;
          bad.valid = false;
          return bad;
        }
        return parse_value(part.substr(eq + 1));
      }
      if (amp == std::string_view::npos) {
        break;
      }
      pos = amp + 1;
    }
    return {};
  }

  inline bool contains(const peer_list_t &list, std::string_view peer) {
    if (!list.declared || !list.valid || peer.empty()) {
      return false;
    }
    for (const auto &p : list.peers) {
      if (p == peer) {
        return true;
      }
    }
    return false;
  }

  enum class match_e {
    none,
    declared,
    legacy,
  };

  /// 多筆近期成功開場中找 peer：任何宣告清單有它＝declared（優先）；否則有舊 client 開場＝legacy。
  inline match_e match_openings(const std::vector<peer_list_t> &openings, std::string_view peer) {
    bool legacy = false;
    for (const auto &o : openings) {
      if (!o.declared) {
        legacy = true;
        continue;
      }
      if (contains(o, peer)) {
        return match_e::declared;
      }
    }
    return legacy ? match_e::legacy : match_e::none;
  }

  /// 沒有 listener 時要不要暫存這則 flow 通知：有宣告清單時只留清單內的，避免垃圾把正牌擠出緩衝。
  /// 還沒有任何開場紀錄時沿用舊行為先存著。
  inline bool allow_buffer(const std::vector<peer_list_t> &openings, std::string_view peer) {
    if (openings.empty()) {
      return true;
    }
    return match_openings(openings, peer) != match_e::none;
  }

  enum class flow_route_e {
    accept_declared,
    accept_legacy,
    reject_invalid,
    reject_mismatch,
  };

  /// 一則 flow 通知對某一場 session：有宣告就必須在清單內；沒宣告（舊 client）照舊接受。
  inline flow_route_e route_to_session(const peer_list_t &session, std::string_view peer) {
    if (!session.declared) {
      return flow_route_e::accept_legacy;
    }
    if (!session.valid) {
      return flow_route_e::reject_invalid;
    }
    return contains(session, peer) ? flow_route_e::accept_declared : flow_route_e::reject_mismatch;
  }

  inline bool session_accepts(const peer_list_t &session, std::string_view peer) {
    const auto r = route_to_session(session, peer);
    return r == flow_route_e::accept_declared || r == flow_route_e::accept_legacy;
  }

  /// 從暫存清單挑出第一筆屬於這場 session 的 flow；找沒有回 flows.size()。
  template<class FlowT, class PeerFn>
  std::size_t pick_buffered(const std::vector<FlowT> &flows, const peer_list_t &session, PeerFn peer_of) {
    for (std::size_t i = 0; i < flows.size(); ++i) {
      if (session_accepts(session, peer_of(flows[i]))) {
        return i;
      }
    }
    return flows.size();
  }

  /// 從暫存清單取出屬於這場 session 的 flow（維持原順序），其餘留在 flows。
  template<class FlowT, class PeerFn>
  std::vector<FlowT> take_buffered_matching(std::vector<FlowT> &flows, const peer_list_t &session, PeerFn peer_of) {
    std::vector<FlowT> taken;
    std::vector<FlowT> remain;
    for (auto &f : flows) {
      if (session_accepts(session, peer_of(f))) {
        taken.push_back(std::move(f));
      } else {
        remain.push_back(std::move(f));
      }
    }
    flows = std::move(remain);
    return taken;
  }

  /// log 用的短碼：前綴（tunnel／udptun）加隨機碼的最後 4 碼。前 8 碼對每一條隧道都一樣、看不出是誰；
  /// 其餘的隨機碼不寫進 log。
  inline std::string log_id(std::string_view id) {
    if (id.size() <= 8) {
      return std::string(id);
    }
    return std::string(id.substr(0, std::min<std::size_t>(id.find('-'), 6))) + "~" + std::string(id.substr(id.size() - 4));
  }

}  // namespace relay_peer_bind
