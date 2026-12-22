/**
 * @file src/relay.h
 * @brief VipleStream signaling relay client.
 *
 * Connects to the relay server via WebSocket, registers the server UUID
 * and periodically publishes the STUN endpoint so clients can discover us.
 *
 * Also exposes a tunnel API used by the streaming path when direct UDP
 * and hole-punched UDP both fail. The tunnel uses:
 *   - relay-issued flow allocations (one per client session), and
 *   - WebSocket binary frames (opcode 0x2) over the same signaling WSS as
 *     a fallback carrier when outbound UDP to the relay is blocked.
 * The UDP-relay carrier is handled entirely in stream.cpp with its own
 * UDP socket; this module only covers the control plane and the WS
 * binary-frame fallback.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "platform/common.h"
#include "relay_tx_queue.h"
#include "udp_tunnel.h"

namespace relay {

  /**
   * Start the relay client background thread.
   * Reads relay_url and relay_psk from config.
   * No-op if relay_url is empty.
   */
  std::unique_ptr<platf::deinit_t> start();

  /**
   * Request a tunnel flow from the relay to the given remote UUID.
   *
   * `cb` is invoked exactly once (on the relay thread or the calling thread)
   * with a populated Flow on success, or a default-constructed Flow
   * (flow_id == 0) on send failure, disconnect, or timeout.
   *
   * Thread-safe.
   */
  void allocate_flow(const std::string &target_uuid,
                     std::function<void(udp_tunnel::Flow)> cb);

  /**
   * Inform the relay we are done with a flow. No-op if not connected.
   * Thread-safe.
   */
  void close_flow(uint16_t flow_id);

  /**
   * Send the exact bytes as a single WebSocket binary frame (opcode 0x2).
   * Callers must have already built the tunnel header + HMAC (v1 or v2) via
   * `udp_tunnel::encode_packet` — this function is transport-only.
   *
   * Returns true if the frame was queued for send. Returns false if the
   * relay is not currently connected. Thread-safe.
   */
  bool send_tunnel_binary(const uint8_t *data, size_t len);

  /**
   * §RELAY-WS-RATE: what the WebSocket carrier has not handed to the OS yet,
   * including the batch a blocked send() is still holding. Read-only (does not
   * touch the 10-second statistics). Thread-safe.
   */
  relay_txq::backlog_t tunnel_backlog();

  /**
   * Register a callback invoked for every inbound WS binary frame. One slot
   * per owner: several tunnels can be up at once, and each one filters by its
   * own flow id and HMAC. Runs on the relay thread — the handler must not
   * block, and must not add or remove handlers. Thread-safe.
   */
  void add_tunnel_binary_handler(const void *owner, std::function<void(const uint8_t *, size_t)> cb);

  /**
   * Drop the owner's callback (other owners keep theirs). Returns only after a
   * call in progress has finished, so the owner can be destroyed afterwards.
   * Safe to call twice.
   */
  void remove_tunnel_binary_handler(const void *owner);

  /**
   * Register a callback invoked when the relay sends a `udp_tunnel_allocated`
   * message that does NOT match a pending allocate_flow request — i.e. a
   * notification that another peer initiated an allocation for us. Sunshine
   * uses this to pick up flows that its connecting client has created so the
   * two sides share a single flow_id/token.
   *
   * The callback returns true when a session consumed the notification; false
   * leaves it buffered for a session that has not started listening yet (the
   * peer declaration filter still applies). Called on the relay thread.
   * Pass an empty std::function to clear. Thread-safe.
   */
  void set_allocated_notify_handler(std::function<bool(udp_tunnel::Flow)> cb);

  /** 這個 peer 是不是近期某次開場宣告過的（有主的 flow 不可給沒宣告的舊 client 場次）。Thread-safe。 */
  bool flow_peer_declared(const std::string &remote_uuid);

  /**
   * 記下一次成功的 /launch 或 /resume 開場所宣告的中繼隧道 peer 清單。
   * declared=false＝舊 client 沒宣告（只記 via_relay_signed 的開場供舊規則比對）。
   * 同一時間保留多筆開場，後來的別台裝置不會蓋掉還在用的清單。Thread-safe。
   */
  void note_launch_binding(uint32_t launch_session_id, const std::string &client_uuid,
                           bool declared, bool valid, const std::vector<std::string> &peers,
                           bool via_relay_signed);

}  // namespace relay
