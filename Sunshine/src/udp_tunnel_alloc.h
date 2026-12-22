/**
 * @file src/udp_tunnel_alloc.h
 * @brief 解析中繼送來的 udp_tunnel_allocated（第一版與 §RELAY-UDP-V2 的第二版）。
 *
 * 用真正的 JSON 解析器而不是 relay.cpp 的子字串擷取：remote_uuid 是對方自己取的字串，取名成 "proto" 或
 * "send_token" 會讓子字串擷取讀到別的欄位。
 *
 *  - 沒有 proto（舊中繼，或有一端是舊版）：第一版，要有 "token"。
 *  - proto＝2：第二版，要有 "send_token"、"recv_token"（各 32 個十六進位字元、不可相同）與 role＝a／b。
 *    就算帶了 "token" 也不看，不會退回第一版。
 *  - 其他 proto：不認得，整則不收。
 */
#pragma once

#include "udp_tunnel.h"

#include <cstdint>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace udp_tunnel {

  struct alloc_result_t {
    Flow flow;  ///< error 非空時一定是無效的（flow_id＝0）
    const char *error = nullptr;  ///< 固定字串，可以直接印進 log（不含收到的內容）
  };

  inline alloc_result_t parse_allocated(const std::string &msg) {
    const auto fail = [](const char *why) {
      alloc_result_t r;
      r.error = why;
      return r;
    };
    const auto j = nlohmann::json::parse(msg, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
      return fail("not a JSON object");
    }
    const auto integer = [&j](const char *key) -> std::optional<std::int64_t> {
      const auto it = j.find(key);
      if (it == j.end() || !it->is_number_integer()) {
        return std::nullopt;
      }
      return it->get<std::int64_t>();
    };
    const auto text = [&j](const char *key) -> std::string {
      const auto it = j.find(key);
      return it != j.end() && it->is_string() ? it->get<std::string>() : std::string {};
    };

    alloc_result_t r;
    Flow &flow = r.flow;

    const auto fid = integer("flow_id");
    if (!fid || *fid <= 0 || *fid > 0xFFFF) {
      return fail("bad flow_id");
    }
    const std::string role = text("role");

    if (!j.contains("proto") || integer("proto") == 1) {
      if (!hex_to_token(text("token"), flow.token)) {
        return fail("bad token");
      }
    } else if (integer("proto") == 2) {
      if (!hex_to_token(text("send_token"), flow.send_token)) {
        return fail("bad send_token");
      }
      if (!hex_to_token(text("recv_token"), flow.recv_token)) {
        return fail("bad recv_token");
      }
      // 兩個方向同一把金鑰的話，自己送出去的封包被彈回來也驗得過
      if (flow.send_token == flow.recv_token) {
        return fail("send_token equals recv_token");
      }
      if (role != "a" && role != "b") {
        return fail("bad role");
      }
      flow.proto = 2;
    } else {
      return fail("unsupported proto");
    }

    flow.flow_id = static_cast<std::uint16_t>(*fid);
    flow.relay_udp_host = text("relay_udp_host");
    if (const auto port = integer("relay_udp_port"); port && *port > 0 && *port < 65536) {
      flow.relay_udp_port = static_cast<std::uint16_t>(*port);
    }
    flow.remote_uuid = text("remote_uuid");
    flow.is_side_a = role == "a";
    return r;
  }

}  // namespace udp_tunnel
