/**
 * @file src/tunnel_session.cpp
 * @brief TunnelSession implementation — see header for semantics.
 */
#include "tunnel_session.h"

#include <chrono>

#ifdef _WIN32
  #include <winsock2.h>
#else
  #include <poll.h>
#endif

#include "logging.h"
#include "src/utf_utils.h"
#include "thread_scratch.h"
#include "relay.h"

namespace tunnel_session {

  namespace asio = boost::asio;

  // §REVIEW-1215 R023：接收迴圈每 k_recv_timeout_ms 回來看一次停止旗標；POSIX 上另一執行緒 close() 不會叫醒已阻塞的 recvfrom()。
  // 不用 SO_RCVTIMEO：asio 的同步 receive_from 在 POSIX 遇到 EAGAIN 會自己 poll 無限等，逾時不會傳回來。
  // 改成先等到可讀再呼叫 receive_from。2.1.76 起 _udp_sock 是非阻塞的（§TUNNEL-SEND-DEADLINE：送出最多等 k_wait_ms），
  // 接收一律先 wait_readable，遇到 would_block 就回迴圈再等。
  static constexpr int k_recv_timeout_ms = 200;

  /// @return true＝可讀（或 socket 有錯誤狀態，交給 receive_from 回報）；false＝逾時，或等待本身失敗（被訊號打斷等）。
  /// 等待失敗時不可以接著呼叫阻塞的 receive_from，所以稍等一下再讓呼叫端回去看停止旗標
  static bool wait_readable(asio::ip::udp::socket &sock, int ms) {
    const auto fd = sock.native_handle();
    int r = 0;
#ifdef _WIN32
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(fd, &rd);
    struct timeval tv {};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    r = ::select(0, &rd, nullptr, nullptr, &tv);
#else
    struct pollfd p {};
    p.fd = fd;
    p.events = POLLIN;
    r = ::poll(&p, 1, ms);
#endif
    if (r < 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      return false;
    }
    return r > 0;
  }

  /// §TUNNEL-SEND-DEADLINE：等 socket 可寫，最多等 ms。呼叫端傳入在鎖內複製的 fd，
  /// 避免放鎖等待期間 stop() reset _udp_sock 造成 use-after-free。
  // fd 用 asio 的 socket_type：Windows（IOCP）的 native_handle_type 是沒有預設建構子的類別，不能先宣告再指定
  static bool wait_writable(boost::asio::detail::socket_type fd, int ms) {
    int r = 0;
#ifdef _WIN32
    fd_set wr;
    FD_ZERO(&wr);
    FD_SET(fd, &wr);
    struct timeval tv {};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    r = ::select(0, nullptr, &wr, nullptr, &tv);
#else
    struct pollfd p {};
    p.fd = fd;
    p.events = POLLOUT;
    r = ::poll(&p, 1, ms);
#endif
    return r > 0;
  }

  static bool is_would_block(const boost::system::error_code &ec) {
    return ec == asio::error::would_block || ec == asio::error::try_again;
  }

  TunnelSession::TunnelSession() = default;

  TunnelSession::~TunnelSession() {
    stop();
  }

  bool TunnelSession::start(const udp_tunnel::Flow &flow,
                            udp_tunnel::Mode mode) {
    stop();
    if (!flow.valid()) return false;
    _flow = flow;
    // §RELAY-UDP-V2：新的 flow 是新的金鑰，序號與視窗從頭開始（要在掛 WS handler 之前，掛上去就可能收到封包）
    _tx_seq.reset();
    _tx_oversize_logged.store(false);
    {
      std::lock_guard<std::mutex> l(_rx_mtx);
      _rx_window.reset();
      _rx_drops = {};
      _rx_accepted = 0;
    }

    // Always install the WS binary handler; for UDP_RELAY this acts
    // as a backup so the peer can still reach us via WS if its UDP
    // leg is blocked. Every TunnelSession has its own slot; dispatch()
    // drops frames that belong to another flow.
    relay::add_tunnel_binary_handler(this,
      [this](const uint8_t *data, size_t len) {
        dispatch(data, len);
      });

    const bool try_udp = (mode == udp_tunnel::Mode::AUTO ||
                          mode == udp_tunnel::Mode::UDP_TUNNEL);

    if (try_udp && !_flow.relay_udp_host.empty() &&
        _flow.relay_udp_port > 0) {
      try {
        _udp_io = std::make_unique<asio::io_context>();
        _udp_sock = std::make_unique<asio::ip::udp::socket>(*_udp_io);
        _udp_sock->open(asio::ip::udp::v4());
        // §TUNNEL-SEND-DEADLINE：改用非阻塞，避免出口塞住時卡死所有場次共用的影像執行緒
        _udp_sock->non_blocking(true);
        {
          std::lock_guard<std::mutex> l(_udp_send_mtx);
          _udp_send_wait = {};
        }

        asio::ip::udp::resolver r(*_udp_io);
        auto results = r.resolve(_flow.relay_udp_host,
                                 std::to_string(_flow.relay_udp_port));
        if (results.empty()) {
          throw std::runtime_error("relay host did not resolve");
        }
        _udp_endpoint = results.begin()->endpoint();

        _udp_running.store(true);
        _udp_thread = std::thread([this] { udp_recv_loop(); });
        _carrier.store(udp_tunnel::Carrier::UDP_RELAY);
        BOOST_LOG(info) << "[TUNNEL] flow " << _flow.flow_id
                        << " carrier=UDP_RELAY relay_port="
                        << _flow.relay_udp_port
                        << " proto=" << static_cast<int>(_flow.proto);
        return true;
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[TUNNEL] UDP carrier failed, falling back "
                              "to WS: " << utf_utils::acp_to_utf8(e.what());
        // §REVIEW-1215 R023：關閉與重設都在 _udp_send_mtx 內，避免和 send() 併發存取同一個 asio socket；
        // 若執行緒已起來，先停旗標並 join（接收迴圈每 200 ms 看一次旗標）再關閉。
        _udp_running.store(false);
        if (_udp_thread.joinable()) _udp_thread.join();
        {
          std::lock_guard<std::mutex> l(_udp_send_mtx);
          if (_udp_sock) {
            boost::system::error_code ec;
            _udp_sock->close(ec);
            _udp_sock.reset();
          }
        }
        _udp_io.reset();
      }
    }

    if (mode == udp_tunnel::Mode::DIRECT_ONLY) {
      _carrier.store(udp_tunnel::Carrier::DIRECT);
      return true;
    }

    _carrier.store(udp_tunnel::Carrier::WS_RELAY);
    BOOST_LOG(info) << "[TUNNEL] flow " << _flow.flow_id
                    << " carrier=WS_RELAY proto=" << static_cast<int>(_flow.proto);
    return true;
  }

  void TunnelSession::stop() {
    // §REVIEW-1215 R023：先拔掉自己的 WS handler（別條隧道的不動；會等 in-flight dispatch 結束），
    // 確保後面的 socket 關閉／重設不會和仍在執行的 bridge handler send_to() 併發。
    relay::remove_tunnel_binary_handler(this);
    {
      std::lock_guard<std::mutex> l(_handlers_mtx);
      _handlers.clear();
    }

    // Tear down the ENet loopback bridge first so its send path no
    // longer touches the tunnel state we're about to clear.
    // §REVIEW-1215 R023：先停旗標再 join（接收迴圈每 200 ms 看一次旗標，見 wait_readable），
    // join 完才在鎖內關閉／重設 socket；不可從另一執行緒 close() 來叫醒同步 receive_from。
    _bridge_running.store(false);
    if (_bridge_thread.joinable()) _bridge_thread.join();
    {
      std::lock_guard<std::mutex> l(_bridge_send_mtx);
      if (_bridge_sock) {
        boost::system::error_code ec;
        _bridge_sock->close(ec);
        _bridge_sock.reset();
      }
    }
    if (_bridge_io) _bridge_io->stop();
    _bridge_io.reset();
    _bridge_server_port = 0;
    _bridge_peer_port.store(0);

    _udp_running.store(false);
    if (_udp_thread.joinable()) _udp_thread.join();
    {
      std::lock_guard<std::mutex> l(_udp_send_mtx);
      if (_udp_sock) {
        boost::system::error_code ec;
        _udp_sock->close(ec);
        _udp_sock.reset();
      }
    }
    if (_udp_io) _udp_io->stop();
    _udp_io.reset();

    if (_flow.valid()) {
      if (_flow.proto == 2) {
        std::lock_guard<std::mutex> l(_rx_mtx);
        BOOST_LOG(info) << "[VIPLE-RELAY-UDP2] flow " << _flow.flow_id << " closed: sent " << _tx_seq.last()
                        << ", received " << _rx_accepted << ", replayed or stale " << _rx_drops.replayed_total()
                        << ", rejected " << _rx_drops.rejected_total();
      }
      relay::close_flow(_flow.flow_id);
      _flow = {};
    }

    {
      std::lock_guard<std::mutex> l(_handlers_mtx);
      _handlers.clear();
    }
    _carrier.store(udp_tunnel::Carrier::NONE);
  }

  bool TunnelSession::enable_local_bridge(uint16_t bound_port) {
    if (_bridge_running.load()) return true;   // already set up
    if (bound_port == 0) return false;
    auto c = _carrier.load();
    if (c == udp_tunnel::Carrier::NONE) return false;

    try {
      _bridge_io = std::make_unique<asio::io_context>();
      _bridge_sock = std::make_unique<asio::ip::udp::socket>(*_bridge_io);
      _bridge_sock->open(asio::ip::udp::v4());

      // Bind to 127.0.0.1:ephemeral. We intentionally use loopback-only
      // so no external traffic can reach ENet through this shim.
      asio::ip::udp::endpoint any(asio::ip::make_address_v4("127.0.0.1"), 0);
      _bridge_sock->bind(any);

      // Target for injection: Sunshine's ENet listener on this host.
      _bridge_loopback = asio::ip::udp::endpoint(
        asio::ip::make_address_v4("127.0.0.1"), bound_port);
      _bridge_server_port = bound_port;
      _bridge_peer_port.store(0);

      _bridge_running.store(true);
      _bridge_thread = std::thread([this] { bridge_recv_loop(); });

      // When a tunnel packet arrives with dst_port==bound_port, inject
      // it into ENet via the shim socket. ENet sees the peer at
      // 127.0.0.1:<shim_ephemeral>. We also remember the client's
      // src_port so the reply path can tunnel back to the right peer.
      // Hot-path handler: no per-packet log. Captures the client's
      // ENet ephemeral port on the first packet (and any time it
      // changes) so the reply path can tunnel replies back to it.
      set_handler(bound_port,
        [this](const uint8_t *data, size_t len, uint16_t src_port) {
          bool peer_changed =
            _bridge_peer_port.exchange(src_port) != src_port;
          if (peer_changed) {
            BOOST_LOG(info) << "[TUNNEL/BRIDGE] learned client ENet "
                               "port " << src_port;
          }

          boost::system::error_code ec;
          std::lock_guard<std::mutex> l(_bridge_send_mtx);
          if (!_bridge_sock) return;
          _bridge_sock->send_to(asio::buffer(data, len),
                                _bridge_loopback, 0, ec);
        });

      BOOST_LOG(info) << "[TUNNEL] ENet loopback bridge up for port "
                      << bound_port;
      return true;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[TUNNEL] ENet bridge setup failed: " << utf_utils::acp_to_utf8(e.what());
      _bridge_running.store(false);
      // §REVIEW-1215 R023：與 stop() 一致，先 join 再於 _bridge_send_mtx 內關閉／重設
      if (_bridge_thread.joinable()) _bridge_thread.join();
      {
        std::lock_guard<std::mutex> l(_bridge_send_mtx);
        if (_bridge_sock) {
          boost::system::error_code ec;
          _bridge_sock->close(ec);
          _bridge_sock.reset();
        }
      }
      _bridge_io.reset();
      _bridge_server_port = 0;
      return false;
    }
  }

  void TunnelSession::bridge_recv_loop() {
    std::vector<uint8_t> buf(2048);
    asio::ip::udp::endpoint sender;
    while (_bridge_running.load() && _bridge_sock) {
      if (!wait_readable(*_bridge_sock, k_recv_timeout_ms)) continue;
      boost::system::error_code ec;
      size_t n = _bridge_sock->receive_from(asio::buffer(buf), sender, 0, ec);
      if (ec) {
        if (!_bridge_running.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      if (sender != _bridge_loopback) continue;
      uint16_t peer_port = _bridge_peer_port.load();
      if (peer_port == 0) continue;  // client port not learned yet
      send(_bridge_server_port, peer_port, buf.data(), n);
    }
  }

  bool TunnelSession::send(uint16_t src_port, uint16_t dst_port,
                           const uint8_t *payload, size_t len) {
    if (!_flow.valid()) return false;
    auto c = _carrier.load();
    if (c == udp_tunnel::Carrier::NONE ||
        c == udp_tunnel::Carrier::DIRECT) {
      return false;
    }

    // [VIPLE-PERF] thread_local buffer reuses heap allocation across
    // packets — send() is called per shard (3000+ times/sec at 120fps).
    // §TLS-EXIT（2026-12-09）：原本是 static thread_local std::vector<uint8_t>（videoBroadcast／audio 執行緒會走到這裡），
    // MinGW 上執行緒結束時 use-after-free，改用 util::thread_scratch（見 src/thread_scratch.h）
    struct tunnel_send_buf_tag;
    auto &buf = util::thread_scratch<std::vector<uint8_t>, tunnel_send_buf_tag>();
    if (_flow.proto == 2) {
      // §RELAY-UDP-V2：這一包後面不管走 UDP、等可寫後重送、或改走 WS，都是同一個序號（對方最多收到一次）
      if (!udp_tunnel::encode_packet_v2(_flow, _tx_seq.next(), src_port, dst_port, payload, len, buf)) {
        if (!_tx_oversize_logged.exchange(true)) {
          BOOST_LOG(warning) << "[VIPLE-RELAY-UDP2] flow " << _flow.flow_id << " cannot send a " << len
                             << "-byte payload (limit " << udp_tunnel::v2::MAX_PAYLOAD_LEN << "); dropping such packets";
        }
        return false;
      }
    } else {
      udp_tunnel::encode_packet(_flow, src_port, dst_port,
                                payload, len, buf);
    }
    _tx_bytes.fetch_add(buf.size(), std::memory_order_relaxed);  // §RELAY-WS-RATE

    if (c == udp_tunnel::Carrier::UDP_RELAY) {
      boost::system::error_code ec;
      bool have_sock = false;
      bool need_wait = false;
      bool dropped = false;
      tunnel_send_wait::drop_log_t drop_log;
      boost::asio::detail::socket_type fd = boost::asio::detail::invalid_socket;
      {
        // §REVIEW-1103：_udp_sock 的 null 檢查移進鎖內（stop() 在同一把鎖下 reset），避免檢查完才被清掉
        std::lock_guard<std::mutex> l(_udp_send_mtx);
        if (_udp_sock) {
          have_sock = true;
          _udp_sock->send_to(asio::buffer(buf), _udp_endpoint, 0, ec);
          if (is_would_block(ec)) {
            const auto now = tunnel_send_wait::steady::now();
            if (_udp_send_wait.should_wait(now)) {
              need_wait = true;
              fd = _udp_sock->native_handle();
            } else {
              dropped = true;
              drop_log = _udp_send_wait.note_drop(now);
            }
          }
        }
      }
      if (!have_sock) return relay::send_tunnel_binary(buf.data(), buf.size());  // 同舊行為：沒有 socket 就走 WS
      if (!ec) return true;

      if (need_wait) {
        // §TUNNEL-SEND-DEADLINE：等待可寫期間放開 _udp_send_mtx，不擋音訊與控制
        const bool ready = wait_writable(fd, tunnel_send_wait::k_wait_ms);
        bool still_same_sock = false;
        ec.clear();
        {
          std::lock_guard<std::mutex> l(_udp_send_mtx);
          if (_udp_sock && static_cast<boost::asio::detail::socket_type>(_udp_sock->native_handle()) == fd) {
            still_same_sock = true;
            if (ready) {
              _udp_sock->send_to(asio::buffer(buf), _udp_endpoint, 0, ec);
            }
            if (!ready || is_would_block(ec)) {
              const auto now = tunnel_send_wait::steady::now();
              _udp_send_wait.note_timeout(now);
              dropped = true;
              drop_log = _udp_send_wait.note_drop(now);
            }
          }
        }
        if (!still_same_sock) return false;
        if (ready && !ec) return true;
      }

      if (dropped) {
        if (drop_log.should_log) {
          BOOST_LOG(warning) << "[TUNNEL] send buffer full: dropped " << drop_log.count
                             << " packets in the last " << drop_log.secs
                             << " s (the uplink cannot keep up)";
        }
        // UDP 本來就可以丟；回 false 或切 WS 會把影像改走 TCP，更糟
        return true;
      }

      BOOST_LOG(debug) << "[TUNNEL] UDP send failed (" << utf_utils::errmsg(ec)
                       << "), failing over to WS";
      _carrier.store(udp_tunnel::Carrier::WS_RELAY);
    }

    return relay::send_tunnel_binary(buf.data(), buf.size());
  }

  void TunnelSession::set_handler(uint16_t dst_port, PortHandler handler) {
    std::lock_guard<std::mutex> l(_handlers_mtx);
    if (handler) {
      _handlers[dst_port] = std::move(handler);
    } else {
      _handlers.erase(dst_port);
    }
  }

  void TunnelSession::udp_recv_loop() {
    // Max UDP payload is 65507 bytes; Sunshine's RTP packets are much
    // smaller (≤ MTU). 2048 covers tunnel header + payload generously.
    std::vector<uint8_t> buf(2048);
    asio::ip::udp::endpoint sender;

    while (_udp_running.load() && _udp_sock) {
      if (!wait_readable(*_udp_sock, k_recv_timeout_ms)) continue;
      boost::system::error_code ec;
      size_t n = _udp_sock->receive_from(asio::buffer(buf), sender, 0, ec);
      if (ec) {
        if (!_udp_running.load()) break;
        // §TUNNEL-SEND-DEADLINE：non-blocking 下 would_block 只代表這次沒資料，直接 continue
        if (is_would_block(ec)) continue;
        // Transient error (interrupt, bad source, etc.) — back off.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      // Silently ignore datagrams from unexpected sources: the relay
      // endpoint is the only valid peer and the HMAC check would reject
      // anything else anyway, but rejecting by address saves CPU.
      if (sender != _udp_endpoint) continue;
      dispatch(buf.data(), n);
    }
  }

  // §RELAY-UDP-V2：第一次丟馬上印一行，之後最多每 10 秒一行
  void TunnelSession::note_rx_drop(bool replay) {
    udp_tunnel::v2::rx_drop_stats_t::report_t report;
    {
      std::lock_guard<std::mutex> l(_rx_mtx);
      report = _rx_drops.note(replay, std::chrono::steady_clock::now());
    }
    if (report.should_log) {
      BOOST_LOG(warning) << "[VIPLE-RELAY-UDP2] flow " << _flow.flow_id << " dropped " << report.replayed
                         << " replayed or stale and " << report.rejected
                         << " rejected packet(s) from the relay since the last report";
    }
  }

  void TunnelSession::dispatch(const uint8_t *data, size_t len) {
    if (!_flow.valid()) return;

    uint16_t src_port = 0;
    uint16_t dst_port = 0;
    const uint8_t *payload = nullptr;
    size_t payload_len = 0;
    if (_flow.proto == 2) {
      std::uint64_t seq = 0;
      const auto r = udp_tunnel::parse_packet_v2(_flow, data, len, seq,
                                                 src_port, dst_port,
                                                 payload, payload_len);
      if (r == udp_tunnel::parse_e::not_ours) return;
      if (r != udp_tunnel::parse_e::ok) {
        note_rx_drop(false);
        return;
      }
      bool fresh = false;
      {
        std::lock_guard<std::mutex> l(_rx_mtx);
        fresh = _rx_window.accept(seq);
        if (fresh) ++_rx_accepted;
      }
      if (!fresh) {
        note_rx_drop(true);
        return;
      }
    } else if (!udp_tunnel::parse_packet(_flow, data, len,
                                         src_port, dst_port,
                                         payload, payload_len)) {
      return;  // magic/flow/HMAC mismatch — silent drop
    }

    PortHandler h;
    {
      std::lock_guard<std::mutex> l(_handlers_mtx);
      auto it = _handlers.find(dst_port);
      if (it != _handlers.end()) h = it->second;
    }
    if (h) h(payload, payload_len, src_port);
  }

}  // namespace tunnel_session
