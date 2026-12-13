/**
 * @file src/relay_pending_flows.h
 * @brief §REVIEW-1214 U092#3／#7：還沒有 session 接手的 relay flow 通知（udp_tunnel_allocated, role=b）的暫存規則。
 *
 * 為什麼要有：relay 可能在 /launch 回去之後、session::start 裝上通知處理函式之前就轉來 udp_tunnel_allocated，
 * 所以 relay.cpp 先暫存，裝上時再依序交出去。原本的暫存有兩個問題：
 *   - U092#3：udp_tunnel_closed 只寫 log，已經被 relay 關掉的 flow 還留在暫存裡；裝上處理函式時第一筆（已死的）
 *     會被拿去建隧道，同一場後面有效的 allocation 全部被忽略（stream.cpp 的回呼看到已有隧道就 return）。
 *   - U092#7：沒有上限也沒有逾時。host 閒置（沒有 session 在聽）時，relay 每轉來一則就多存一筆，直到記憶體耗盡；
 *     裝上的那一下還會把全部舊 flow 同步跑一遍。
 * 規則：關閉時依 flow_id 刪掉；最多 k_max 筆，滿了丟最舊的；超過 k_max_age 的丟掉（那麼久還沒人接，client 早就放棄）。
 * 純邏輯（模板參數只要求有 flow_id 欄位），單元測試在 tests/unit/test_relay_tunnel.cpp。
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace relay_pending {

  constexpr std::size_t k_max = 8;
  constexpr std::chrono::seconds k_max_age {60};

  template<class FlowT>
  class pending_flows_t {
  public:
    using clock = std::chrono::steady_clock;

    /// 存一筆。回傳因為滿了而丟掉的筆數（呼叫端記 log）
    std::size_t push(const FlowT &flow, clock::time_point now) {
      prune(now);
      // 同一個 flow_id 重送：用新的蓋掉舊的
      erase(flow.flow_id);
      std::size_t dropped = 0;
      while (_items.size() >= k_max) {
        _items.pop_front();
        dropped++;
      }
      _items.emplace_back(flow, now);
      return dropped;
    }

    /// relay 關掉這條 flow：刪掉。回傳有沒有刪到
    bool erase(std::uint16_t flow_id) {
      for (auto it = _items.begin(); it != _items.end(); ++it) {
        if (it->first.flow_id == flow_id) {
          _items.erase(it);
          return true;
        }
      }
      return false;
    }

    /// 丟掉太舊的
    std::size_t prune(clock::time_point now) {
      std::size_t n = 0;
      while (!_items.empty() && now - _items.front().second > k_max_age) {
        _items.pop_front();
        n++;
      }
      return n;
    }

    /// 全部交出去（照收到的順序），暫存清空
    std::vector<FlowT> take(clock::time_point now) {
      prune(now);
      std::vector<FlowT> out;
      out.reserve(_items.size());
      for (auto &it : _items) {
        out.push_back(std::move(it.first));
      }
      _items.clear();
      return out;
    }

    void clear() {
      _items.clear();
    }

    std::size_t size() const {
      return _items.size();
    }

  private:
    std::deque<std::pair<FlowT, clock::time_point>> _items;
  };

}  // namespace relay_pending
