/**
 * @file app/backend/relaytunnelpeers.h
 * @brief 中繼隧道 peer UUID 的宣告格式（純邏輯，不依賴 Qt／SDL）。
 *
 * client 在 /launch、/resume 的 query string 多帶 `viplerelay_tunnels=<tcp>,<udp>`，宣告這一場
 * 實際會用來開 TCP／UDP 中繼隧道的 peer UUID。peer UUID 在送出開場請求前先產生，之後隧道沿用同一
 * 個值（重連訊息也一樣）；每一次新的 /launch、/resume 嘗試（換路備援、resume 改 launch 重試、
 * 下一場）都重新產生並在新請求裡重新宣告。單元測試在 tests/relay_tunnel_peers/。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace RelayTunnelPeers {

  inline constexpr std::string_view kParamName = "viplerelay_tunnels";
  /// 隨機碼長度（十六進位字元）。主機只憑這個值認人，要長到猜不中。
  inline constexpr std::size_t kRandomChars = 16;
  inline constexpr std::size_t kMaxPeers = 4;
  inline constexpr std::size_t kMaxPeerLen = 64;
  inline constexpr std::size_t kMaxParamLen = 256;

  inline bool validId(std::string_view id) {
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

  /// peer UUID：<前綴>-<主機 uuid 前 8 碼>-<16 個十六進位隨機碼>。只留主機端允許的字元。
  inline std::string makeUuid(std::string_view prefix, std::string_view serverUuid, std::string_view randomHex) {
    std::string server;
    for (char c : serverUuid) {
      if (server.size() >= 8) {
        break;
      }
      const bool ok =
        (c >= '0' && c <= '9') ||
        (c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') ||
        c == '.' || c == '_' || c == '-';
      if (ok) {
        server.push_back(c);
      }
    }
    std::string rnd;
    for (char c : randomHex) {
      if (rnd.size() >= kRandomChars) {
        break;
      }
      if (c >= 'A' && c <= 'F') {
        c = static_cast<char>(c - 'A' + 'a');
      }
      if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
        rnd.push_back(c);
      }
    }
    while (rnd.size() < kRandomChars) {
      rnd.push_back('0');
    }
    std::string out(prefix);
    out.push_back('-');
    out += server;
    out.push_back('-');
    out += rnd;
    return out;
  }

  struct Ids {
    std::string tcp;
    std::string udp;

    bool valid() const {
      return validId(tcp) && validId(udp);
    }
  };

  inline Ids make(std::string_view serverUuid, std::string_view tcpRandomHex, std::string_view udpRandomHex) {
    Ids ids;
    ids.tcp = makeUuid("tunnel", serverUuid, tcpRandomHex);
    ids.udp = makeUuid("udptun", serverUuid, udpRandomHex);
    return ids;
  }

  /// 逗號分隔的宣告值（TCP 在前、UDP 在後）；兩者都必須是合法的 peer id。
  inline std::string declarationValue(const Ids &ids) {
    if (!ids.valid()) {
      return {};
    }
    return ids.tcp + "," + ids.udp;
  }

  /// 把 `viplerelay_tunnels=...` 接在路徑尾端（已有 query 用 &）。要加在 relay 簽章之前，讓簽章涵蓋它。
  inline std::string appendRaw(std::string_view path, std::string_view rawValue) {
    if (rawValue.empty()) {
      return std::string(path);
    }
    std::string out(path);
    out.push_back(out.find('?') == std::string::npos ? '?' : '&');
    out.append(kParamName);
    out.push_back('=');
    out.append(rawValue);
    return out;
  }

  inline std::string appendDeclaration(std::string_view path, const Ids &ids) {
    return appendRaw(path, declarationValue(ids));
  }

  /// log 用的短碼：前綴（tunnel／udptun）加隨機碼的最後 4 碼。前 8 碼對每一條隧道都一樣、看不出是誰；
  /// 其餘的隨機碼不寫進 log。
  inline std::string logId(std::string_view id) {
    if (id.size() <= 8) {
      return std::string(id);
    }
    return std::string(id.substr(0, std::min<std::size_t>(id.find('-'), 6))) + "~" + std::string(id.substr(id.size() - 4));
  }

}  // namespace RelayTunnelPeers
