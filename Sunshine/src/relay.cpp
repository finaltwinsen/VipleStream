/**
 * @file src/relay.cpp
 * @brief VipleStream signaling relay client for Sunshine (server side).
 *
 * Supports both ws:// (plain) and wss:// (TLS via OpenSSL) connections.
 * wss:// is required when relay is behind Cloudflare Tunnel or similar.
 */

#include "relay.h"
#include "relay_tls.h"
#include "relay_ws_frame.h"  // §REVIEW-1213 H22
#include "config.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "relay_auth.h"  // §RELAY-AUTH
#include "relay_peer_bind.h"
#include "relay_pending_flows.h"  // §REVIEW-1214 U092#3／#7
#include "relay_proxy_policy.h"  // §T59
#include "relay_tcp_tunnel.h"  // §REVIEW-1224 P3-1／P3-3
#include "tunnel_binary_handlers.h"
#include "relay_tx_queue.h"  // §WS-LOSS-1214
#include "rtsp.h"
#include "stun.h"
#include "thread_scratch.h"
#include "udp_tunnel.h"
#include "udp_tunnel_alloc.h"  // §RELAY-UDP-V2

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <thread>
#include <random>
#include <sstream>
#include <string_view>
#include <mutex>
#include <map>
#include <optional>
#include <vector>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <poll.h>
  #include <unistd.h>
  #define SOCKET int
  #define INVALID_SOCKET (-1)
  #define SOCKET_ERROR (-1)
  #define closesocket(fd) (::close(fd))
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/bio.h>
#include <openssl/buffer.h>

using namespace std::literals;

namespace {
  // §RELAY-SIGPIPE：對方已經關線時寫 socket 會送 SIGPIPE，server 沒有忽略它（預設動作是結束行程）。
  // 這個檔案裡直接寫 TCP socket 的地方都帶 MSG_NOSIGNAL，改成回 EPIPE；TLS 那邊見 relay_tls.h 的 sigpipe_guard_t。
#ifdef _WIN32
  constexpr int kSendNoSigpipe = 0;
#else
  constexpr int kSendNoSigpipe = MSG_NOSIGNAL;
#endif
}  // namespace

namespace relay {

  static constexpr int RECONNECT_INTERVAL_SEC = 30;
  // Publish more often than Cloudflare's WSS idle timeout (~60 s) so
  // the tunnel isn't torn down between streams. 25 s also fits under
  // most intermediate NAT / LB timeouts.
  static constexpr int ENDPOINT_PUBLISH_SEC = 25;
  static constexpr int RECV_TIMEOUT_MS = 5000;

  // §M1b S1-02：relay_url 被 config::is_secret_key 視為機密（config dump 印 <redacted>），
  // 這裡的連線 log 也不印 host 原文，改印 SHA-256 前 8 hex，仍可跨行、跨次對照同一台 relay。
  static std::string loggable_host(const std::string &host) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!EVP_Digest(host.data(), host.size(), md, &len, EVP_sha256(), nullptr) || len < 4) {
      return "<host>";
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02x%02x%02x%02x", md[0], md[1], md[2], md[3]);
    return std::string("<host#") + buf + ">";
  }

  // ============================================================
  // Transport: abstracts plain TCP vs TLS socket
  // ============================================================

  class Transport;  // forward-declared for tunnel-state block below

  // ============================================================
  // Tunnel control-plane state, shared between the relay thread
  // and the streaming session threads. Declared up here so the
  // WS recv helper can dispatch binary frames to the handler.
  //
  // Locking order: always g_state_mtx before g_send_mtx when both
  // are needed (in practice they are taken disjointly).
  // ============================================================
  namespace {
    // serializes transport->send()。§REVIEW-1214 RELAY-HALFOPEN：改成 timed_mutex——relay 執行緒的文字送出與拆線
    // 只等有限時間（relay_send_text、拆線的迴圈），送出執行緒卡在半開 TCP 的 send 時不會把 relay 執行緒一起卡死。
    std::timed_mutex g_send_mtx;
    // §REVIEW-1214 RELAY-HALFOPEN：串流執行緒（allocate_flow／close_flow）等 g_send_mtx 的上限。要比 server 的場次拆除
    // hang 偵測（10 秒）短得多；平常持鎖的只是一次送出，2 秒拿不到就是送出端卡住了。
    constexpr auto kSessionSendLockWait = std::chrono::seconds(2);
    Transport *g_current_transport = nullptr;
    // §T59：背景代理工作執行緒用世代號確認回應要送的是目前這條連線（避免連線重連後指標位址重用）
    uint64_t g_current_generation = 0;
    uint64_t g_next_generation = 0;

    std::mutex g_state_mtx;
    std::map<std::string, std::function<void(udp_tunnel::Flow)>> g_pending_allocates;
    // §REVIEW-1215 R020：allocate_flow 的 callback 承諾逾時也會被呼叫，這裡記下每個 pending 的期限讓主迴圈清掃
    std::map<std::string, std::chrono::steady_clock::time_point> g_pending_allocate_deadlines;
    constexpr auto kAllocateTimeout = std::chrono::seconds(10);
    // 每條隧道一格，互不覆蓋（見 tunnel_binary_handlers.h）。移除會等執行中的呼叫結束，TunnelSession 解構後不會再被呼叫。
    tunnel_binary_handlers_t g_tunnel_binary_handlers;
    std::function<bool(udp_tunnel::Flow)> g_allocated_notify_handler;
    // 每次換 handler（＝有場次登記）加一，由 g_state_mtx 保護；見 deliver_or_buffer_flow
    uint64_t g_notify_handler_gen = 0;

    // Buffer of role="b" allocated notifications that arrived before a
    // listener had been installed — the relay can forward an "allocated"
    // to us in the brief window between /launch returning and
    // session::start calling set_allocated_notify_handler, and without
    // this buffer that notification is silently dropped and the session
    // deadlocks at control-stream establishment. When the listener
    // registers we drain this buffer into it.
    // §REVIEW-1214 U092#3／#7：改成有上限、會逾時、relay 關掉 flow 時會刪的暫存（規則見 relay_pending_flows.h）
    relay_pending::pending_flows_t<udp_tunnel::Flow> g_pending_notifications;

    // 近期成功開場（/launch、/resume）的 peer 宣告。保留多筆而不是只記最後一筆：另一台裝置
    // 後來的開場（例如被拒前的檢查或自己的 session）不能蓋掉另一場還在用的清單。
    struct launch_binding_t {
      uint32_t launch_session_id = 0;
      std::string client_uuid;
      bool declared = false;
      bool valid = true;
      std::vector<std::string> peers;
      bool via_relay_signed = false;
      std::chrono::steady_clock::time_point at {};
    };
    std::mutex g_launch_bind_mtx;
    std::vector<launch_binding_t> g_launch_bindings;
    constexpr auto kLaunchBindingLifetime = std::chrono::seconds(60);
    constexpr std::size_t kMaxLaunchBindings = 16;

    void prune_launch_bindings_locked(std::chrono::steady_clock::time_point now) {
      for (auto it = g_launch_bindings.begin(); it != g_launch_bindings.end();) {
        if (now - it->at > kLaunchBindingLifetime) {
          it = g_launch_bindings.erase(it);
        } else {
          ++it;
        }
      }
      while (g_launch_bindings.size() > kMaxLaunchBindings) {
        g_launch_bindings.erase(g_launch_bindings.begin());
      }
    }

    // 有效的近期開場清單：宣告過的照清單比對；沒宣告的只有經 relay 簽章代理的開場才維持舊規則。
    std::vector<relay_peer_bind::peer_list_t> recent_opening_lists(std::chrono::steady_clock::time_point now) {
      std::lock_guard<std::mutex> l(g_launch_bind_mtx);
      prune_launch_bindings_locked(now);
      std::vector<relay_peer_bind::peer_list_t> out;
      out.reserve(g_launch_bindings.size());
      for (const auto &b : g_launch_bindings) {
        if (b.declared) {
          relay_peer_bind::peer_list_t list;
          list.declared = true;
          list.valid = b.valid;
          list.peers = b.peers;
          out.push_back(std::move(list));
        } else if (b.via_relay_signed) {
          relay_peer_bind::peer_list_t list;
          list.declared = false;
          list.valid = true;
          out.push_back(std::move(list));
        }
      }
      return out;
    }

    std::string log_uuid(std::string_view id) {
      return id.empty() ? std::string("-") : relay_peer_bind::log_id(id);
    }
  }  // namespace

  bool flow_peer_declared(const std::string &remote_uuid) {
    return relay_peer_bind::match_openings(recent_opening_lists(std::chrono::steady_clock::now()), remote_uuid) ==
           relay_peer_bind::match_e::declared;
  }

  void note_launch_binding(uint32_t launch_session_id, const std::string &client_uuid,
                           bool declared, bool valid, const std::vector<std::string> &peers,
                           bool via_relay_signed) {
    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> l(g_launch_bind_mtx);
      prune_launch_bindings_locked(now);
      launch_binding_t b;
      b.launch_session_id = launch_session_id;
      b.client_uuid = client_uuid;
      b.declared = declared;
      b.valid = valid;
      b.peers = peers;
      b.via_relay_signed = via_relay_signed;
      b.at = now;
      g_launch_bindings.push_back(std::move(b));
      while (g_launch_bindings.size() > kMaxLaunchBindings) {
        g_launch_bindings.erase(g_launch_bindings.begin());
      }
    }
    if (!declared) {
      BOOST_LOG(info) << "[VIPLE-RELAY-BIND] legacy opening without tunnel peer declaration (client="
                      << log_uuid(client_uuid) << ", session=" << launch_session_id << ")";
    } else if (!valid || peers.empty()) {
      BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] malformed tunnel peer declaration on opening; "
                            "its tunnel peers will be rejected (client="
                         << log_uuid(client_uuid) << ", session=" << launch_session_id << ")";
    } else {
      std::string listed;
      for (const auto &p : peers) {
        if (!listed.empty()) {
          listed += ',';
        }
        listed += relay_peer_bind::log_id(p);
      }
      BOOST_LOG(info) << "[VIPLE-RELAY-BIND] opening bound to " << peers.size()
                      << " tunnel peer(s): " << listed << " (client=" << log_uuid(client_uuid)
                      << ", session=" << launch_session_id << ")";
    }
  }

  // §REVIEW-1215 R020：從 pending allocate 取出並在鎖外以失敗 Flow 呼叫 callback（只呼叫一次）
  static void fail_pending_allocate(const std::string &request_id) {
    std::function<void(udp_tunnel::Flow)> cb;
    {
      std::lock_guard<std::mutex> l(g_state_mtx);
      auto it = g_pending_allocates.find(request_id);
      if (it != g_pending_allocates.end()) {
        cb = std::move(it->second);
        g_pending_allocates.erase(it);
      }
      g_pending_allocate_deadlines.erase(request_id);
    }
    if (cb) cb(udp_tunnel::Flow{});
  }

  // §REVIEW-1215 R020：relay 的 udp_tunnel_error 沒帶 request_id（或整條連線斷了）時，全部 pending 都失敗
  static void fail_all_pending_allocates() {
    std::map<std::string, std::function<void(udp_tunnel::Flow)>> dead;
    {
      std::lock_guard<std::mutex> l(g_state_mtx);
      dead.swap(g_pending_allocates);
      g_pending_allocate_deadlines.clear();
    }
    for (auto &p : dead) {
      if (p.second) p.second(udp_tunnel::Flow{});
    }
  }

  // §REVIEW-1215 R020：主迴圈與 tcp_tunnel 巢狀迴圈定期呼叫，逾時未回應的 allocate 以失敗 callback 收尾
  static void expire_pending_allocates() {
    std::vector<std::function<void(udp_tunnel::Flow)>> expired;
    {
      const auto now = std::chrono::steady_clock::now();
      std::lock_guard<std::mutex> l(g_state_mtx);
      for (auto it = g_pending_allocate_deadlines.begin(); it != g_pending_allocate_deadlines.end();) {
        if (it->second <= now) {
          auto a = g_pending_allocates.find(it->first);
          if (a != g_pending_allocates.end()) {
            expired.push_back(std::move(a->second));
            g_pending_allocates.erase(a);
          }
          it = g_pending_allocate_deadlines.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto &cb : expired) {
      if (cb) cb(udp_tunnel::Flow{});
    }
  }

  // §REVIEW-1103：剛失敗的 socket 呼叫是不是只是逾時（SO_RCVTIMEO）／被中斷
  static bool socket_error_is_timeout() {
#ifdef _WIN32
    const int e = WSAGetLastError();
    return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK || e == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
  }

  /// §REVIEW-1224 P3-1：等 socket 可讀，最多等 ms（0＝只看一眼）。對方關閉或有錯誤也算可讀，由接下來的 recv 分辨。
  static bool wait_readable(SOCKET s, int ms) {
#ifdef _WIN32
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    timeval tv {ms / 1000, (ms % 1000) * 1000};
    return ::select(0, &rd, nullptr, nullptr, &tv) > 0;
#else
    pollfd p {s, POLLIN, 0};
    return ::poll(&p, 1, ms) > 0;
#endif
  }

  /**
   * @brief §REVIEW-1214 RELAY-HALFOPEN：中斷 socket，叫醒其他執行緒卡在它上面的 send／recv（不關 handle）。
   *
   * 2026-12-14 在開發機實測（Winsock，兩條執行緒、本機迴路、對端不收）：
   *  - 阻塞 socket 上卡住的 send，別的執行緒 shutdown(SD_BOTH)（或 SD_SEND）之後 5 秒仍不回來——Windows 的 shutdown 叫不醒；
   *  - closesocket 與 CancelIoEx 都是 0 ms 叫醒（send 回 -1，WSAECONNABORTED／WSAEINTR）；
   *  - 先 shutdown(SD_BOTH) 再 CancelIoEx：被叫醒之後同一個 handle 再 send／recv 立刻回 WSAESHUTDOWN，不會再塞住；
   *  - 非阻塞 socket＋select 等可寫（relay_tls 的寫法）：shutdown(SD_BOTH) 後下一輪 select 就回來、send 回 WSAESHUTDOWN。
   * 不用 closesocket：handle 關掉之後送出執行緒（在 g_current_transport 清掉之前）可能再拿同一個數值去 send，那時 handle
   * 若已被別的 socket 重用就會寫到別的連線。CancelIoEx 只取消進行中的 I/O、handle 仍然有效，真正關閉還是在 close()。
   * Linux 的 shutdown(SHUT_RDWR) 本來就會叫醒阻塞中的 send／recv。
   */
  static void abort_socket(SOCKET s) {
    if (s == INVALID_SOCKET) {
      return;
    }
    ::shutdown(s, 2);  // SD_BOTH／SHUT_RDWR
#ifdef _WIN32
    CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
#endif
  }

  class Transport {
  public:
    virtual ~Transport() = default;
    virtual int send(const void *data, int len) = 0;
    virtual int recv(void *buf, int len) = 0;
    // §REVIEW-1103：recv() 回負值時分辨「只是逾時」與「連線已斷」。原本一律當逾時，
    // TCP RST／網路斷掉時主迴圈永遠偵測不到、不會重連。必須緊接在 recv() 之後呼叫。
    virtual bool recvTimedOut(int n) = 0;
    virtual void close() = 0;
    virtual void setRecvTimeout(int ms) = 0;
    // §WS-LOSS-1214：連線要拆了，叫醒卡在 send()／recv() 的其他執行緒（送出執行緒在 TCP 背壓時會卡在 send，
    // 而且持有 g_send_mtx；不先中斷，relay 執行緒清 g_current_transport 時會跟著卡住）。之後仍要 close()。
    virtual void abort() = 0;
  };

  class PlainTransport : public Transport {
    SOCKET _sock;
  public:
    PlainTransport(SOCKET s) : _sock(s) {}
    // Loop until the full buffer is written. A single ::send() can
    // legitimately return short when the OS send buffer is partially
    // full; treating that as a hard failure (as we used to) leaves a
    // truncated WS frame on the wire and the peer's parser drops the
    // whole TCP connection on the next frame. Looping guarantees
    // frame-level atomicity on our side.
    int send(const void *data, int len) override {
      const char *p = (const char *)data;
      int remaining = len;
      while (remaining > 0) {
        int n = ::send(_sock, p, remaining, kSendNoSigpipe);
        if (n <= 0) return (remaining == len) ? n : (len - remaining);
        p += n;
        remaining -= n;
      }
      return len;
    }
    int recv(void *buf, int len) override {
      return ::recv(_sock, (char *)buf, len, 0);
    }
    bool recvTimedOut(int) override {
      return socket_error_is_timeout();
    }
    void close() override {
      closesocket(_sock);
      _sock = INVALID_SOCKET;
    }
    void abort() override {
      abort_socket(_sock);  // §REVIEW-1214 RELAY-HALFOPEN：Windows 上只 shutdown 叫不醒阻塞中的 send
    }
    void setRecvTimeout(int ms) override {
#ifdef _WIN32
      DWORD tv = ms;
      setsockopt(_sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
#else
      struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
      setsockopt(_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }
  };

  // §RELAY-TLS：TLS 與憑證驗證在 relay_tls.h（可獨立測試）。原本這裡用 SSL_VERIFY_NONE，而且 relay 執行緒的
  // SSL_read 與串流執行緒的 SSL_write 沒有共用的鎖；現在兩件事都交給 relay_tls::Connection。
  class TlsTransport : public Transport {
    SOCKET _sock;
    relay_tls::Connection _conn;
  public:
    TlsTransport(SOCKET s) : _sock(s), _conn(s, RECV_TIMEOUT_MS) {}

    bool handshake(const std::string &host, uint16_t port) {
      relay_tls::options_t opt;
      opt.host = host;
      opt.port = port;
      opt.label = loggable_host(host);
      opt.pin_file = platf::appdata() / "relay_tls_pins.txt";
      opt.log = [](bool warn, const std::string &msg) {
        if (warn) {
          BOOST_LOG(warning) << "[RELAY-TLS] " << msg;
        } else {
          BOOST_LOG(info) << "[RELAY-TLS] " << msg;
        }
      };
      return _conn.handshake(opt);
    }

    int send(const void *data, int len) override {
      return _conn.send(data, len);
    }
    int recv(void *buf, int len) override {
      return _conn.recv(buf, len);
    }
    bool recvTimedOut(int) override {
      return _conn.last_recv_timed_out();
    }
    void setRecvTimeout(int ms) override {
      // socket 在握手後是非阻塞的，逾時由 relay_tls::Connection 自己算（不再用 SO_RCVTIMEO）
      _conn.set_recv_timeout(ms);
    }
    void close() override {
      _conn.close();
      closesocket(_sock);
      _sock = INVALID_SOCKET;
    }
    void abort() override {
      abort_socket(_sock);  // SD_BOTH：卡在 select 等可寫的 SSL_write 下一輪就醒來並回錯誤（實測見 abort_socket）
    }
  };

  // ============================================================
  // Utilities
  // ============================================================

  static std::string base64_encode_bytes(const uint8_t *data, int len) {
    BIO *b64 = BIO_new(BIO_f_base64());
    BIO *bmem = BIO_new(BIO_s_mem());
    b64 = BIO_push(b64, bmem);
    BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
    BIO_write(b64, data, len);
    BIO_flush(b64);
    BUF_MEM *bptr;
    BIO_get_mem_ptr(b64, &bptr);
    std::string result(bptr->data, bptr->length);
    BIO_free_all(b64);
    return result;
  }

  static std::string compute_psk_hash(const std::string &psk, const std::string &uuid) {
    if (psk.empty()) return "";
    unsigned char hash[32];
    unsigned int len = 0;
    HMAC(EVP_sha256(), psk.c_str(), (int)psk.size(),
         (const unsigned char *)uuid.c_str(), uuid.size(), hash, &len);
    char hex[17];
    for (int i = 0; i < 8; i++) snprintf(hex + i * 2, 3, "%02x", hash[i]);
    hex[16] = 0;
    return hex;
  }

  // Build one masked WebSocket frame with the given opcode and send it.
  // Returns true iff the full frame was written to the transport.
  // §WS-LOSS-1214：組訊框改用 relay_ws::append_frame；隧道封包不再走這裡（改由送出執行緒整批送），只剩文字訊框。
  // §REVIEW-1214 RELAY-HALFOPEN：卡住的 send 可能在任何一條持 g_send_mtx 的執行緒上——送出執行緒（隧道封包），也可能是
  // relay 執行緒自己的文字送出（對端不讀、TCP 視窗為 0 時，阻塞 socket 的 send 永遠不回來，Windows 的重傳逾時也不會觸發）。
  // 所以兩邊互相看：正在 send 的開始時間記在 g_send_started_ns（0＝沒有在送），另一邊等太久就經 g_abort_target 中斷。
  // g_abort_mtx 只保護 g_abort_target 本身、絕不在 I/O 期間持有；relay 執行緒在 close() 之前先清掉 g_abort_target，
  // 所以中斷的一方不會碰到已關閉（handle 可能被重用）或已釋放的 Transport。
  namespace {
    std::atomic<int64_t> g_send_started_ns {0};
    std::mutex g_abort_mtx;
    Transport *g_abort_target = nullptr;

    int64_t steady_ns() {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    /// 呼叫端持 g_send_mtx：送一段資料並標記「正在送」
    int timed_send(Transport &tr, const void *data, int len) {
      g_send_started_ns.store(steady_ns(), std::memory_order_relaxed);
      const int n = tr.send(data, len);
      g_send_started_ns.store(0, std::memory_order_relaxed);
      return n;
    }
  }  // namespace

  static bool ws_send_frame(Transport &tr, uint8_t opcode,
                            const uint8_t *data, size_t len) {
    // [VIPLE-PERF] per-thread buffer reuses heap allocation across frames.
    // §TLS-EXIT（2026-12-09）：MinGW 上帶解構子的 thread_local 在執行緒結束時會 use-after-free，
    // 改用 util::thread_scratch（見 src/thread_scratch.h）
    struct ws_send_frame_tag;
    auto &frame = util::thread_scratch<std::vector<uint8_t>, ws_send_frame_tag>();
    frame.clear();
    if (frame.capacity() < len + 14) frame.reserve(len + 14);
    // VipleStream: §S.16 RFC 6455 only requires the mask be unpredictable,
    // not cryptographically random. A thread-local mt19937 seeded once from
    // random_device satisfies the spec at a fraction of the cost.
    static thread_local std::mt19937 mask_rng(std::random_device {}());
    const uint32_t mask_word = mask_rng();
    const uint8_t mask[4] = {static_cast<uint8_t>(mask_word), static_cast<uint8_t>(mask_word >> 8),
                             static_cast<uint8_t>(mask_word >> 16), static_cast<uint8_t>(mask_word >> 24)};
    relay_ws::append_frame(frame, opcode, data, len, mask);
    int sent = timed_send(tr, frame.data(), (int)frame.size());  // §REVIEW-1214 RELAY-HALFOPEN
    return sent == (int)frame.size();
  }

  static bool ws_send(Transport &tr, const std::string &data) {
    return ws_send_frame(tr, 0x1,
                         reinterpret_cast<const uint8_t *>(data.data()),
                         data.size());
  }

  // ws_recv_frame opcode sentinels:
  //   0xFE — recv timed out (no data yet, carrier still alive)
  //   0xFF — connection closed or fatal read error
  // Real WebSocket opcodes are 0x0–0xA so these values can never collide.
  //
  // §REVIEW-1213 H22：讀取改由 relay_ws_frame.h 做。原本第一個位元組之後的 recv 一逾時就回失敗、已讀的標頭丟掉，
  // 下一次從訊框中段解析，整條 WS 永久錯位（tcp_tunnel 迴圈把逾時設成 100 ms，WAN 上一個訊框分兩段到就會中）。
  // 現在一個訊框要嘛整筆讀完、要嘛一個位元組都不讀（0xFE）、要嘛連線當成已斷（0xFF，主迴圈會重連）。
  static constexpr auto kMidFrameDeadline = std::chrono::seconds(5);
  using WsFrame = relay_ws::frame_t;

  static WsFrame ws_recv_frame(Transport &tr) {
    // VipleStream: §S.17 lowered from 10 MiB → 1 MiB. WebSocket control
    // signals are well under 64 KiB and binary tunnel datagrams (RTP) are
    // MTU-bounded (<1500 B).
    return relay_ws::read_frame(
      [&tr](void *buf, int len) {
        return tr.recv(buf, len);
      },
      [&tr](int n) {
        return tr.recvTimedOut(n);  // §REVIEW-1103
      },
      [] {
        return std::chrono::steady_clock::now();
      },
      1024 * 1024,
      kMidFrameDeadline
    );
  }

  // Kept for the tcp_tunnel / http_proxy paths: returns text-frame payload
  // as a string, or empty for any non-text frame / timeout / close.
  //
  // Binary frames are routed to the tunnel handler here so that binary
  // tunnel data is never dropped even when the relay thread is parked
  // inside a nested loop (e.g. the tcp_tunnel_open handler).
  // §REVIEW-1103：把 relay 送來的 binary frame 交給每一條登記的隧道
  static void deliver_tunnel_binary(const uint8_t *data, size_t len) {
    g_tunnel_binary_handlers.deliver(data, len);
  }

  static std::string ws_recv(Transport &tr) {
    auto f = ws_recv_frame(tr);
    if (f.opcode == 0x2) {
      deliver_tunnel_binary(f.payload.data(), f.payload.size());
      return "";
    }
    if (f.opcode != 0x1) return "";
    return std::string(f.payload.begin(), f.payload.end());
  }

  static bool ws_handshake(Transport &tr, const std::string &host, uint16_t port) {
    uint8_t rnd[16];
    std::random_device rd;
    for (int i = 0; i < 16; i++) rnd[i] = (uint8_t)rd();
    std::string key = base64_encode_bytes(rnd, 16);

    std::ostringstream req;
    req << "GET / HTTP/1.1\r\n"
        << "Host: " << host << "\r\n"
        << "Upgrade: websocket\r\n"
        << "Connection: Upgrade\r\n"
        << "Sec-WebSocket-Key: " << key << "\r\n"
        << "Sec-WebSocket-Version: 13\r\n"
        << "\r\n";

    std::string reqStr = req.str();
    if (tr.send(reqStr.c_str(), (int)reqStr.size()) != (int)reqStr.size()) return false;

    // Read HTTP response byte-by-byte until \r\n\r\n to avoid consuming WS frames
    std::string resp;
    char c;
    while (resp.size() < 4096) {
      if (tr.recv(&c, 1) != 1) break;
      resp.push_back(c);
      if (resp.size() >= 4 && resp[resp.size() - 4] == '\r' && resp[resp.size() - 3] == '\n' && resp[resp.size() - 2] == '\r' && resp[resp.size() - 1] == '\n') break;
    }
    // §REVIEW-1215 R020：不修——現行 relay 程式算 Sec-WebSocket-Accept 用的常數不是 RFC 6455 的 GUID，驗 Accept 會讓 server 連不上已部署的 relay
    return (resp.rfind("HTTP/1.1 101", 0) == 0 || resp.rfind("HTTP/1.0 101", 0) == 0 || resp.find(" 101 ") != std::string::npos);
  }

  // ============================================================
  // Tunnel control plane — public API implementations.
  // The underlying state (g_send_mtx, g_current_transport,
  // g_state_mtx, g_pending_allocates, g_tunnel_binary_handlers)
  // is declared at the top of this namespace.
  // ============================================================

  namespace {
    std::string gen_request_id() {
      static thread_local std::mt19937_64 rng{std::random_device{}()};
      static constexpr char HEX[] = "0123456789abcdef";
      char buf[17];
      uint64_t v = rng();
      for (int i = 0; i < 16; i++) {
        buf[i] = HEX[(v >> (60 - i * 4)) & 0xF];
      }
      buf[16] = 0;
      return buf;
    }

    // Tiny JSON field extractors. The relay's msg format is
    // stable enough (flat objects, no nested escapes in the fields
    // we read) that avoiding a full JSON dep is worth it here.
    std::string json_str(const std::string &msg, const std::string &key) {
      auto pos = msg.find("\"" + key + "\"");
      if (pos == std::string::npos) return "";
      pos = msg.find(':', pos + key.size() + 2);
      if (pos == std::string::npos) return "";
      auto q1 = msg.find('"', pos + 1);
      if (q1 == std::string::npos) return "";
      auto q2 = msg.find('"', q1 + 1);
      if (q2 == std::string::npos) return "";
      return msg.substr(q1 + 1, q2 - q1 - 1);
    }

    bool json_int(const std::string &msg, const std::string &key, int64_t &out) {
      auto pos = msg.find("\"" + key + "\"");
      if (pos == std::string::npos) return false;
      pos = msg.find(':', pos + key.size() + 2);
      if (pos == std::string::npos) return false;
      auto numStart = msg.find_first_of("-0123456789", pos);
      if (numStart == std::string::npos) return false;
      try {
        out = std::stoll(msg.substr(numStart));
        return true;
      } catch (...) {
        return false;
      }
    }

    // §REVIEW-1213：relay 訊息裡的 tunnel_id／from_uuid 會被拼回送出的 JSON；只留 id 會用到的字元、限制長度
    std::string sanitize_relay_id(const std::string &in) {
      std::string out;
      for (char c : in) {
        if (out.size() >= 96) {
          break;
        }
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.') {
          out += c;
        }
      }
      return out;
    }
  }  // namespace

  void allocate_flow(const std::string &target_uuid,
                     std::function<void(udp_tunnel::Flow)> cb) {
    std::string request_id = gen_request_id();
    {
      std::lock_guard<std::mutex> l(g_state_mtx);
      g_pending_allocates[request_id] = std::move(cb);
      g_pending_allocate_deadlines[request_id] = std::chrono::steady_clock::now() + kAllocateTimeout;  // §REVIEW-1215 R020
    }
    std::string msg = "{\"type\":\"udp_tunnel_allocate\",\"request_id\":\"" +
                      request_id + "\",\"target_uuid\":\"" + target_uuid + "\"}";
    bool sent = false;
    {
      // §REVIEW-1214 RELAY-HALFOPEN：串流執行緒不跟著卡住（拿不到就當沒送出，callback 立刻失敗）
      std::unique_lock<std::timed_mutex> l(g_send_mtx, std::defer_lock);
      if (l.try_lock_for(kSessionSendLockWait)) {
        if (g_current_transport) sent = ws_send(*g_current_transport, msg);
      } else {
        BOOST_LOG(warning) << "[RELAY] udp_tunnel_allocate not sent: the relay connection's sender is blocked";
      }
    }
    if (!sent) {
      // Not connected / send failed — fail the callback immediately.
      std::function<void(udp_tunnel::Flow)> dead;
      {
        std::lock_guard<std::mutex> l(g_state_mtx);
        auto it = g_pending_allocates.find(request_id);
        if (it != g_pending_allocates.end()) {
          dead = std::move(it->second);
          g_pending_allocates.erase(it);
        }
        g_pending_allocate_deadlines.erase(request_id);  // §REVIEW-1215 R020
      }
      if (dead) dead(udp_tunnel::Flow{});
    }
  }

  // §REVIEW-1214 RELAY-HALFOPEN：relay 執行緒拿 g_send_mtx 最多等這麼久。持鎖的只有短的文字送出與送出執行緒的一批
  // 隧道封包（最多 64 KB 酬載，relay_tx_queue.h）。暫時的壅塞（以前 5～15 秒會自己恢復）不可以被當成斷線——中斷之後要等
  // RECONNECT_INTERVAL_SEC（30 秒）才重連，整場串流會跟著斷——所以取 25 秒：比收不到任何訊框就判斷線的 kRxDeadAfter
  // （80 秒）短得多，又不會把幾秒的背壓誤判。等滿代表送出執行緒卡在送不出去的 send（半開的 TCP：對端不收也不回 RST，
  // Windows 要重傳逾時才會失敗）。
  static constexpr auto kSendLockWait = std::chrono::seconds(25);

  /**
   * @brief §REVIEW-1214 RELAY-HALFOPEN：relay 執行緒送一個文字訊框。拿不到鎖（送出執行緒卡在 send）就中斷連線：
   *        不持鎖呼叫 abort() 叫醒卡住的 send，relay 執行緒接下來的 recv 會讀到連線已斷、照原本的路徑重連。
   *        原本用不限時的 lock_guard，relay 執行緒跟著卡住，走不到 kRxDeadAfter 與拆線的 abort，永遠不重連。
   * @return 送出成功
   */
  static bool relay_send_text(Transport &tr, const std::string &msg) {
    std::unique_lock<std::timed_mutex> l(g_send_mtx, std::defer_lock);
    if (!l.try_lock_for(kSendLockWait)) {
      BOOST_LOG(warning) << "[RELAY] send lock busy for " << std::chrono::duration_cast<std::chrono::seconds>(kSendLockWait).count()
                         << " s (the sender is stuck in a blocked send, likely a half-open TCP connection); aborting the connection";
      tr.abort();
      return false;
    }
    return ws_send(tr, msg);
  }

  // §T59：背景代理工作執行緒送回應。連線已重連或已拆掉就丟掉，不可碰舊的 Transport。
  static bool relay_send_text_if_current(uint64_t generation, const std::string &msg) {
    std::unique_lock<std::timed_mutex> l(g_send_mtx, std::defer_lock);
    if (!l.try_lock_for(kSendLockWait)) {
      BOOST_LOG(warning) << "[RELAY] relay proxy response not sent: the sender is blocked";
      return false;
    }
    if (!g_current_transport || g_current_generation != generation) {
      return false;
    }
    return ws_send(*g_current_transport, msg);
  }

  // §T59：/launch、/resume、/cancel 的本機 HTTP 改在背景執行緒做，relay 執行緒才能繼續回應其他 client。
  namespace {
    struct proxy_worker_t {
      std::thread thread;
      std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex g_proxy_workers_mtx;
    std::vector<proxy_worker_t> g_proxy_workers;
    constexpr std::size_t kMaxProxyWorkers = 16;
    std::atomic<bool> g_proxy_stop {false};

    void reap_finished_proxy_workers_locked() {
      for (auto it = g_proxy_workers.begin(); it != g_proxy_workers.end();) {
        if (it->done && it->done->load()) {
          if (it->thread.joinable()) {
            it->thread.join();
          }
          it = g_proxy_workers.erase(it);
        } else {
          ++it;
        }
      }
    }

    void reap_finished_proxy_workers() {
      std::lock_guard<std::mutex> l(g_proxy_workers_mtx);
      reap_finished_proxy_workers_locked();
    }

    bool spawn_proxy_worker(std::function<void()> fn) {
      std::lock_guard<std::mutex> l(g_proxy_workers_mtx);
      reap_finished_proxy_workers_locked();
      if (g_proxy_stop.load() || g_proxy_workers.size() >= kMaxProxyWorkers) {
        return false;
      }
      auto done = std::make_shared<std::atomic<bool>>(false);
      try {
        std::thread t([fn = std::move(fn), done]() mutable {
          try {
            fn();
          } catch (...) {
          }
          done->store(true);
        });
        g_proxy_workers.push_back({std::move(t), done});
      } catch (...) {
        return false;
      }
      return true;
    }

    void stop_proxy_workers() {
      std::vector<proxy_worker_t> workers;
      {
        std::lock_guard<std::mutex> l(g_proxy_workers_mtx);
        workers.swap(g_proxy_workers);
      }
      for (auto &w : workers) {
        if (w.thread.joinable()) {
          w.thread.join();
        }
      }
    }
  }  // namespace

  struct local_http_result_t {
    int status = 500;
    std::string body;
  };

  // 本機 nvhttp 的 HTTP GET。用短間隔的 recv 逾時輪詢停止旗標，服務關閉時最多 200 ms 就回來。
  static local_http_result_t local_http_get(const std::string &path, const std::string &relayClientUuid,
                                            int timeoutMs, const std::function<bool()> &stopping) {
    local_http_result_t out;
    if (!http::local_http_listening) {
      out.status = 502;
      out.body = "local server is still starting";
      return out;
    }
    uint16_t localPort = net::map_port(0);
    SOCKET localSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (localSock == INVALID_SOCKET) {
      return out;
    }
#ifdef _WIN32
    DWORD tv = 200;
    setsockopt(localSock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
#else
    struct timeval tv = {0, 200000};
    setsockopt(localSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    struct sockaddr_in localAddr = {};
    localAddr.sin_family = AF_INET;
    localAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    localAddr.sin_port = htons(localPort);
    if (::connect(localSock, (struct sockaddr *)&localAddr, sizeof(localAddr)) != 0) {
      out.status = 502;
      out.body = "connection to local sunshine failed";
      closesocket(localSock);
      return out;
    }

    // §REVIEW-1127 web_sec #7：帶行程內的隨機 token。nvhttp 的 HTTP 本機端點（/applist、/launch、/resume、/cancel）
    // 只認這個 token，主機上的網頁（no-cors <img>／fetch 帶不了自訂標頭）與其他程式就打不進來。
    std::string httpReq = "GET " + path + " HTTP/1.0\r\nHost: localhost\r\nX-Viple-Relay: " + http::local_proxy_token() + "\r\n";
    if (!relayClientUuid.empty()) {
      // §RELAY-AUTH：上面驗過簽章的配對裝置（uuid 來自配對清單，不是 client 送來的字串）
      httpReq += std::string(relay_auth::kClientHeader) + ": " + relayClientUuid + "\r\n";
    }
    httpReq += "Connection: close\r\n\r\n";
    ::send(localSock, httpReq.c_str(), (int)httpReq.size(), kSendNoSigpipe);

    std::string rawResp;
    char buf[65536];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool stopped = false;
    for (;;) {
      if (stopping()) {
        stopped = true;
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        break;
      }
      int n = ::recv(localSock, buf, sizeof(buf) - 1, 0);
      if (n > 0) {
        rawResp.append(buf, n);
        continue;
      }
      if (n == 0) {
        break;
      }
      bool retry = false;
#ifdef _WIN32
      const int e = WSAGetLastError();
      retry = (e == WSAETIMEDOUT || e == WSAEWOULDBLOCK || e == WSAEINTR);
#else
      retry = (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
#endif
      if (!retry) {
        break;
      }
    }
    closesocket(localSock);
    if (stopped) {
      out.status = 503;
      out.body = "server stopping";
      return out;
    }

    auto headerEnd = rawResp.find("\r\n\r\n");
    if (headerEnd != std::string::npos) {
      auto statusPos = rawResp.find(" ");
      if (statusPos != std::string::npos)
        try { out.status = std::stoi(rawResp.substr(statusPos + 1, 3)); } catch (...) { out.status = 500; }
      out.body = rawResp.substr(headerEnd + 4);
    }
    return out;
  }

  static std::string escape_proxy_id(const std::string &in) {
    std::string out;
    for (char c : in) {
      if (c == '"') out += "\\\"";
      else if (c == '\\') out += "\\\\";
      else if (static_cast<unsigned char>(c) < 0x20) out += ' ';
      else out += c;
    }
    return out;
  }

  static std::string make_proxy_response(const std::string &requestId, const std::string &fromUuid,
                                         int status, const std::string &body) {
    std::string escapedBody;
    for (char c : body) {
      if (c == '"') escapedBody += "\\\"";
      else if (c == '\\') escapedBody += "\\\\";
      else if (c == '\n') escapedBody += "\\n";
      else if (c == '\r') escapedBody += "\\r";
      else if (c == '\t') escapedBody += "\\t";
      else escapedBody += c;
    }
    return "{\"type\":\"http_proxy_response\",\"request_id\":\"" + escape_proxy_id(requestId) +
           "\",\"from_uuid\":\"" + escape_proxy_id(fromUuid) +
           "\",\"status\":" + std::to_string(status) +
           ",\"body\":\"" + escapedBody + "\"}";
  }

  void close_flow(uint16_t flow_id) {
    std::string msg = "{\"type\":\"udp_tunnel_close\",\"flow_id\":" +
                      std::to_string(flow_id) + "}";
    // §REVIEW-1214 RELAY-HALFOPEN：場次結束時呼叫。原本不限時等鎖：送出執行緒卡在半開 TCP 的 send 時，場次拆不掉，
    // 10 秒後 server 的 hang 偵測（Session failed to terminate）直接結束行程（本機暫停 relay 行程實測）。
    // 拿不到鎖就不送：那條連線已經送不出去，relay 斷線時也會自己清 flow。
    std::unique_lock<std::timed_mutex> l(g_send_mtx, std::defer_lock);
    if (!l.try_lock_for(kSessionSendLockWait)) {
      BOOST_LOG(warning) << "[RELAY] udp_tunnel_close for flow " << flow_id << " not sent: the relay connection's sender is blocked";
      return;
    }
    if (g_current_transport) ws_send(*g_current_transport, msg);
  }

  // ============================================================
  // §WS-LOSS-1214：隧道封包的送出佇列與送出執行緒（規則與原因見 relay_tx_queue.h）。
  //
  // 原本 send_tunnel_binary 用 try_lock 搶 g_send_mtx，搶不到（音訊／ENet 橋接／relay 執行緒剛好在寫）就丟。
  // 本機迴路 1500 kbps 實測 host 丟約 1%、relay 0 丟，client 卻每 10 秒丟數十到數百幀。現在入列只拿 g_txq_mtx
  // （不碰 socket），由 tx_thread_proc 整批送出；只有 TCP 真的塞住、佇列超過上限或排太久才丟。
  // 鎖的順序：g_txq_mtx 與 g_send_mtx 不會同時持有。
  // ============================================================
  namespace {
    std::mutex g_txq_mtx;
    std::condition_variable g_txq_cv;  // 只用不帶逾時的 wait＋notify（MinGW 的 wait_for 最短 15.6 ms）
    relay_txq::queue_t g_txq;
    bool g_txq_stop = false;
    bool g_txq_link_up = false;  // g_current_transport 有沒有值（入列時不碰 g_send_mtx，所以另外記；持 g_txq_mtx 讀寫）

    // 送出結果（送出執行緒寫、relay 執行緒讀來印統計）
    std::atomic<uint64_t> g_tx_sent {0};  ///< 寫出去的隧道封包
    std::atomic<uint64_t> g_tx_send_fail {0};  ///< send 失敗（連線已壞）的封包
    std::atomic<uint64_t> g_tx_no_link {0};  ///< 沒有連線（還沒連上／斷線中）就送的封包
    std::atomic<uint64_t> g_tx_batches {0};  ///< send 次數
    std::atomic<int64_t> g_tx_max_wait_us {0};  ///< 這個統計區間裡，封包在佇列裡等最久多少 µs
    std::atomic<uint64_t> g_tx_max_queue_bytes {0};  ///< 這個統計區間裡佇列最多積了幾個位元組

    /// §REVIEW-1214 RELAY-HALFOPEN：別的執行緒的 send 已經卡超過 kSendLockWait：中斷這條連線（只叫醒，不關 handle）
    void send_watchdog_check() {
      const int64_t started = g_send_started_ns.load(std::memory_order_relaxed);
      if (started == 0 || steady_ns() - started < std::chrono::duration_cast<std::chrono::nanoseconds>(kSendLockWait).count()) {
        return;
      }
      std::lock_guard<std::mutex> l(g_abort_mtx);
      if (g_abort_target && g_send_started_ns.load(std::memory_order_relaxed) == started) {
        BOOST_LOG(warning) << "[RELAY] a send has been blocked for " << std::chrono::duration_cast<std::chrono::seconds>(kSendLockWait).count()
                           << " s (likely a half-open TCP connection or a relay that stopped reading); aborting the connection";
        g_abort_target->abort();
        g_send_started_ns.store(steady_ns(), std::memory_order_relaxed);  // 同一個卡住的 send 不要每秒中斷一次
      }
    }

    void tx_thread_proc() {
      std::vector<relay_txq::item_t> batch;
      std::vector<uint8_t> wire;
      std::mt19937 mask_rng(std::random_device {}());
      for (;;) {
        relay_txq::clock::duration wait {};
        {
          std::unique_lock<std::mutex> l(g_txq_mtx);
          // §REVIEW-1214 RELAY-HALFOPEN：閒著時每秒醒一次，看 relay 執行緒的文字送出有沒有卡住（1 秒的逾時不受 MinGW
          // wait_for 15.6 ms 粒度影響；有封包時照舊由 notify 叫醒）
          while (!g_txq_stop && g_txq.empty()) {
            if (g_txq_cv.wait_for(l, std::chrono::seconds(1)) == std::cv_status::timeout) {
              l.unlock();
              send_watchdog_check();
              l.lock();
            }
          }
          if (g_txq_stop) {
            g_txq.clear();
            break;
          }
          g_txq.take(relay_txq::clock::now(), batch, &wait);
        }
        if (batch.empty()) {
          continue;  // 全部排太久、取出時就丟了
        }
        const int64_t wait_us = std::chrono::duration_cast<std::chrono::microseconds>(wait).count();
        int64_t prev = g_tx_max_wait_us.load(std::memory_order_relaxed);
        while (wait_us > prev && !g_tx_max_wait_us.compare_exchange_weak(prev, wait_us, std::memory_order_relaxed)) {}

        wire.clear();
        for (const auto &it : batch) {
          const uint32_t w = mask_rng();
          const uint8_t mask[4] = {static_cast<uint8_t>(w), static_cast<uint8_t>(w >> 8),
                                   static_cast<uint8_t>(w >> 16), static_cast<uint8_t>(w >> 24)};
          relay_ws::append_frame(wire, 0x2, it.data.data(), it.data.size(), mask);
        }
        const auto n = static_cast<uint64_t>(batch.size());
        {
          // §REVIEW-1214 RELAY-HALFOPEN：拿鎖也不無限等：持鎖的（relay 執行緒的文字送出）卡在 send 時由這裡中斷它
          std::unique_lock<std::timed_mutex> l(g_send_mtx, std::defer_lock);
          while (!l.try_lock_for(std::chrono::seconds(1))) {
            send_watchdog_check();
          }
          if (!g_current_transport) {
            g_tx_no_link.fetch_add(n, std::memory_order_relaxed);
          } else if (timed_send(*g_current_transport, wire.data(), (int) wire.size()) == (int) wire.size()) {
            g_tx_sent.fetch_add(n, std::memory_order_relaxed);
            g_tx_batches.fetch_add(1, std::memory_order_relaxed);
          } else {
            // 寫到一半失敗＝連線已壞（PlainTransport／TLS 都是送完才回來）；relay 執行緒的 recv 會發現並重連
            g_tx_send_fail.fetch_add(n, std::memory_order_relaxed);
          }
        }
        std::lock_guard<std::mutex> l(g_txq_mtx);
        g_txq.recycle(batch);
      }
    }

    /// relay 執行緒在連上／斷線時呼叫：斷線時排著的封包作廢（不送到下一條連線）
    void txq_set_link(bool up) {
      std::lock_guard<std::mutex> l(g_txq_mtx);
      g_txq_link_up = up;
      if (!up) {
        g_txq.clear();
      }
    }

    /// 每 10 秒印一次：這段時間的差值（對得上 relay 的 [TUN/STATS]）
    using tx_stats_snapshot_t = relay_txq::totals_t;

    /// §REVIEW-1214 TX-STATS：讀目前的累計值（只讀：不印、不動 max_wait／max_queue），取基準用
    tx_stats_snapshot_t read_tx_stats() {
      tx_stats_snapshot_t cur;
      cur.sent = g_tx_sent.load(std::memory_order_relaxed);
      cur.send_fail = g_tx_send_fail.load(std::memory_order_relaxed);
      cur.no_link = g_tx_no_link.load(std::memory_order_relaxed);
      cur.batches = g_tx_batches.load(std::memory_order_relaxed);
      std::lock_guard<std::mutex> l(g_txq_mtx);
      const auto &c = g_txq.counters();
      cur.queued = c.queued;
      cur.overflow = c.overflow;
      cur.expired = c.expired;
      cur.cleared = c.cleared;
      return cur;
    }

    /// 印 last 到現在的差值（有送或有丟才印），並把 last 推進到現在；max_wait／max_queue 是這段區間的最大值，印完歸零
    void log_tx_stats(tx_stats_snapshot_t &last, std::chrono::steady_clock::duration window, const char *what = "tx_binary") {
      const tx_stats_snapshot_t cur = read_tx_stats();
      const auto d = relay_txq::diff(last, cur);
      const uint64_t d_drop = d.dropped();
      const int64_t max_wait_us = g_tx_max_wait_us.exchange(0, std::memory_order_relaxed);
      const uint64_t max_q = g_tx_max_queue_bytes.exchange(0, std::memory_order_relaxed);
      if (d.sent > 0 || d_drop > 0) {
        BOOST_LOG(info) << "[TUNNEL/STATS] " << what << " "
                        << std::chrono::duration_cast<std::chrono::seconds>(window).count() << "s: sent=" << d.sent
                        << " dropped=" << d_drop
                        << " (" << (d_drop * 100 / (d.sent + d_drop)) << "%)"
                        << " [overflow=" << d.overflow << " expired=" << d.expired
                        << " send_fail=" << d.send_fail << " no_link=" << d.no_link
                        << " cleared=" << d.cleared << "]"
                        << " sends=" << d.batches
                        << " max_wait_ms=" << (max_wait_us / 1000.0)
                        << " max_queue_kb=" << (max_q / 1024)
                        << " | cum sent=" << cur.sent;
      }
      last = cur;
    }
  }  // namespace

  bool send_tunnel_binary(const uint8_t *data, size_t len) {
    // §WS-LOSS-1214：入列就回來（不碰 socket、不等別條執行緒送完）。佇列滿了或還沒連上才回 false。
    bool notify = false;
    {
      std::lock_guard<std::mutex> l(g_txq_mtx);
      if (!g_txq_link_up) {
        g_tx_no_link.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      notify = g_txq.empty();
      if (!g_txq.push(data, len, relay_txq::clock::now())) {
        return false;
      }
      const uint64_t qb = g_txq.bytes();
      if (qb > g_tx_max_queue_bytes.load(std::memory_order_relaxed)) {
        g_tx_max_queue_bytes.store(qb, std::memory_order_relaxed);
      }
    }
    // 佇列原本是空的才需要叫醒（不空＝送出執行緒正在送，送完會再看佇列）
    if (notify) {
      g_txq_cv.notify_one();
    }
    return true;
  }

  relay_txq::backlog_t tunnel_backlog() {
    std::lock_guard<std::mutex> l(g_txq_mtx);
    return g_txq.backlog(relay_txq::clock::now());
  }

  void add_tunnel_binary_handler(const void *owner, std::function<void(const uint8_t *, size_t)> cb) {
    g_tunnel_binary_handlers.add(owner, std::move(cb));
  }

  void remove_tunnel_binary_handler(const void *owner) {
    g_tunnel_binary_handlers.remove(owner);
  }

  // flow 通知是不是來自某次開場宣告過的 peer。有開場宣告清單時，沒在清單上的垃圾不可進暫存，
  // 否則會把真正 client 稍後送到的通知擠出（暫存只有 relay_pending::k_max 筆）。舊 client 沒宣告
  // 就照舊寬鬆收下並記一行 log。
  static bool flow_buffer_allowed(const std::string &remote_uuid) {
    const auto openings = recent_opening_lists(std::chrono::steady_clock::now());
    if (!relay_peer_bind::allow_buffer(openings, remote_uuid)) {
      BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] flow notification from undeclared peer dropped (peer="
                         << log_uuid(remote_uuid) << ")";
      return false;
    }
    if (!openings.empty() &&
        relay_peer_bind::match_openings(openings, remote_uuid) == relay_peer_bind::match_e::legacy) {
      BOOST_LOG(info) << "[VIPLE-RELAY-BIND] legacy flow notification without peer declaration accepted (peer="
                      << log_uuid(remote_uuid) << ")";
    }
    return true;
  }

  // 先問 listener，沒人接就暫存。「讀 handler」與「放進暫存」之間可能剛好有場次登記並領走暫存，
  // 這時放進去的通知沒有人會再來領，所以世代變了就重問一次。
  static void deliver_or_buffer_flow(const udp_tunnel::Flow &flow) {
    if (!flow.valid()) {
      return;
    }
    std::size_t dropped = 0;
    std::size_t buffered = 0;
    bool allowed = false;
    for (;;) {
      std::function<bool(udp_tunnel::Flow)> handler;
      uint64_t gen = 0;
      {
        std::lock_guard<std::mutex> l(g_state_mtx);
        handler = g_allocated_notify_handler;
        gen = g_notify_handler_gen;
      }
      if (handler && handler(flow)) {
        return;
      }
      if (!allowed && !flow_buffer_allowed(flow.remote_uuid)) {
        return;
      }
      allowed = true;
      std::lock_guard<std::mutex> l(g_state_mtx);
      if (gen != g_notify_handler_gen) {
        continue;
      }
      dropped = g_pending_notifications.push(flow, std::chrono::steady_clock::now());
      buffered = g_pending_notifications.size();
      break;
    }
    BOOST_LOG(info) << "[RELAY-TUNNEL] Flow " << flow.flow_id
                    << " buffered (peer=" << log_uuid(flow.remote_uuid)
                    << ", buffered=" << buffered << ")";
    if (dropped > 0) {
      BOOST_LOG(warning) << "[RELAY-TUNNEL] pending flow buffer full (" << relay_pending::k_max
                         << "): dropped " << dropped << " oldest notification(s)";
    }
  }

  void set_allocated_notify_handler(std::function<bool(udp_tunnel::Flow)> cb) {
    std::vector<udp_tunnel::Flow> drain;
    {
      std::lock_guard<std::mutex> l(g_state_mtx);
      g_allocated_notify_handler = cb;
      ++g_notify_handler_gen;
      if (cb) {
        drain = g_pending_notifications.take(std::chrono::steady_clock::now());
      } else {
        g_pending_notifications.clear();
      }
    }
    // 把先前暫存的交給 listener；這個 listener 還接不了的留在暫存等下一場。
    for (auto &flow : drain) {
      if (!cb) {
        break;
      }
      deliver_or_buffer_flow(flow);
    }
  }

  // Dispatch one udp_tunnel_allocated text message received from the relay.
  //
  //  - If `request_id` matches a pending allocate_flow, fire that callback
  //    (this is the requester-side response: role="a").
  //  - Otherwise, treat it as a role="b" notification and hand it to the
  //    allocated-notify handler. Sunshine uses this to pick up flows
  //    initiated by the connecting Moonlight client so both ends share
  //    the same flow_id (and, for proto 1, the same token).
  static void handle_allocated(const std::string &msg) {
    // 欄位不合的那一則得到無效的 Flow：等在 request_id 上的呼叫端收到失敗，對方發起的通知則不處理
    const auto parsed = udp_tunnel::parse_allocated(msg);
    const udp_tunnel::Flow &flow = parsed.flow;
    if (parsed.error) {
      BOOST_LOG(warning) << "[VIPLE-RELAY-UDP2] udp_tunnel_allocated ignored: " << parsed.error;
    }

    std::string request_id = json_str(msg, "request_id");
    if (!request_id.empty()) {
      std::function<void(udp_tunnel::Flow)> cb;
      {
        std::lock_guard<std::mutex> l(g_state_mtx);
        auto it = g_pending_allocates.find(request_id);
        if (it != g_pending_allocates.end()) {
          cb = std::move(it->second);
          g_pending_allocates.erase(it);
        }
        g_pending_allocate_deadlines.erase(request_id);  // §REVIEW-1215 R020
      }
      if (cb) {
        if (flow.valid()) {
          BOOST_LOG(info) << "[RELAY-TUNNEL] Flow " << flow.flow_id
                          << " allocated (peer=" << log_uuid(flow.remote_uuid)
                          << ", udp=" << loggable_host(flow.relay_udp_host) << ":" << flow.relay_udp_port
                          << ", role=" << (flow.is_side_a ? "a" : "b")
                          << ", proto=" << static_cast<int>(flow.proto) << ")";
        }
        cb(flow);
        return;
      }
    }

    // No pending request matched — this is a peer-initiated allocation
    // notification (role="b"). If a listener is registered we deliver
    // now; otherwise we buffer so that a later
    // set_allocated_notify_handler call can drain it. The client may
    // have fired udp_tunnel_allocate before Sunshine's session::start
    // got far enough to register a handler; without buffering the
    // notification is dropped and the session deadlocks.
    if (flow.valid()) {
      BOOST_LOG(info) << "[RELAY-TUNNEL] Flow " << flow.flow_id
                      << " notified (peer=" << log_uuid(flow.remote_uuid)
                      << ", udp=" << loggable_host(flow.relay_udp_host) << ":" << flow.relay_udp_port
                      << ", role=" << (flow.is_side_a ? "a" : "b")
                      << ", proto=" << static_cast<int>(flow.proto) << ")";
      deliver_or_buffer_flow(flow);
    }
  }

  // §REVIEW-1215 R020：relay 回 udp_tunnel_error（target 不在線、上限等）時把對應 pending allocate 以失敗 callback 收尾。
  // relay 的錯誤訊息目前沒帶 request_id（只帶 target_uuid／msg），這種情況把全部 pending 都失敗。
  static void handle_alloc_error(const std::string &msg) {
    const std::string request_id = json_str(msg, "request_id");
    BOOST_LOG(warning) << "[RELAY-TUNNEL] udp_tunnel_error: " << json_str(msg, "msg");
    if (request_id.empty()) {
      fail_all_pending_allocates();
    } else {
      fail_pending_allocate(request_id);
    }
  }

  // §REVIEW-1214 U092#3：relay 關掉一條 flow（udp_tunnel_closed）。原本兩處都只寫 log，暫存裡已死的 flow 之後仍會被
  // 拿去建隧道，同一場後面有效的 allocation 全被忽略。這裡依 flow_id 從暫存刪掉。
  // 已經建好隧道的 flow 被關掉時，換一條新隧道要連 recv_ping 的處理函式與 ENet 橋接一起重掛，現在的 TunnelSession／
  // stream.cpp 做不到乾淨替換，這裡只記 log（設計見報告）。我們自己 close_flow 的回音也會走到這裡：只比對 flow_id，
  // 不會誤刪別的 flow。
  // §REVIEW-1215 R020：已知正在使用的 flow 被 relay 關掉時不會拆除對應的 TunnelSession；不修的原因是要把
  // flow_id→TunnelSession 的關聯搬到 relay／tunnel_session／stream.cpp（本輪範圍外），這裡只保留原設計。
  static void handle_closed(const std::string &msg) {
    int64_t fid = 0;
    if (!json_int(msg, "flow_id", fid) || fid <= 0 || fid > 0xFFFF) {
      return;
    }
    bool was_pending = false;
    {
      std::lock_guard<std::mutex> l(g_state_mtx);
      was_pending = g_pending_notifications.erase(static_cast<uint16_t>(fid));
    }
    BOOST_LOG(info) << "[RELAY-TUNNEL] Flow " << fid << " closed by relay"
                    << (was_pending ? " (dropped from the pending buffer)" : "");
  }

  // ============================================================
  // Relay client thread
  // ============================================================

  static void relay_thread_proc() {
    platf::set_thread_name("relay");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);
    // 2026-10-10：這個檔案等關閉事件一律用 view()（只看、不取走）。原本用的是 pop()：它會把事件「取走」，而這個事件是整個
    // 行程共用的（其他執行緒用 peek()／view() 在看）——這條執行緒在連線中的迴圈每秒 pop 一次，關閉時自己先把事件取走，
    // 接著在下面「30 秒後重連」的地方就等不到它，主執行緒 join 不回來，最後被 main.cpp 的 10 秒強制關閉（debug_trap）收掉；
    // 被取走之後其他還沒醒來的執行緒也看不到關閉。host 的事件記錄三天 68 筆 APPCRASH 0x80000003 就是這個。

    std::string relay_url = config::stream.relay_url;
    std::string relay_psk = config::stream.relay_psk;

    if (relay_url.empty()) {
      BOOST_LOG(info) << "[RELAY] No relay_url configured, relay client disabled";
      return;
    }

    // Parse URL: ws://host:port or wss://host:port or host:port
    std::string host;
    uint16_t port;
    bool useTls = false;
    {
      std::string url = relay_url;
      if (url.substr(0, 6) == "wss://") { url = url.substr(6); useTls = true; port = 443; }
      else if (url.substr(0, 5) == "ws://") { url = url.substr(5); port = 9999; }
      else { port = 9999; }

      auto colonPos = url.rfind(':');
      if (colonPos != std::string::npos) {
        host = url.substr(0, colonPos);
        try {
          int p = std::stoi(url.substr(colonPos + 1));
          if (p > 0 && p <= 65535) port = (uint16_t)p;
        } catch (...) {}
      } else {
        host = url;
      }
    }

    BOOST_LOG(info) << "[RELAY] Target: " << (useTls ? "wss://" : "ws://")
                    << loggable_host(host) << ":" << port
                    << " (TLS=" << (useTls ? "yes" : "no") << ")";

    // Wait for http::unique_id to be initialized (race condition with nvhttp startup)
    // §REVIEW-1213 U092#4：nvhttp 執行緒的 load_state() 與這裡並行，不能直接讀 http::unique_id（無同步的
    // std::string，可能讀到正在被換掉的 buffer）。改讀 set_unique_id() 發布、鎖內複製的那一份。
    std::string server_uuid = http::published_unique_id();
    while (server_uuid.empty() && !shutdown_event->peek()) {
      BOOST_LOG(info) << "[RELAY] Waiting for server UUID to be initialized...";
      if (shutdown_event->view(std::chrono::seconds(2))) return;
      server_uuid = http::published_unique_id();
    }
    if (server_uuid.empty()) return;
    std::string psk_hash = compute_psk_hash(relay_psk, server_uuid);
    std::string resume_token;  // §REVIEW-1213 H2：relay 在註冊成功時給的接手憑證（只在這個行程的記憶體裡）
    BOOST_LOG(info) << "[RELAY] Server UUID: " << server_uuid.substr(0, 8) << "..";

    // §REVIEW-1214 TX-STATS：上一條連線拆線時的快照與時間（印「兩條連線之間」丟了多少用）
    tx_stats_snapshot_t txStatsCarry;
    std::optional<std::chrono::steady_clock::time_point> txStatsDisconnectedAt;
    while (!shutdown_event->peek()) {
      // Resolve host
      struct addrinfo hints = {}, *res = nullptr;
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_STREAM;
      char portStr[8];
      snprintf(portStr, sizeof(portStr), "%u", port);

      if (getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || !res) {
        BOOST_LOG(warning) << "[RELAY] Failed to resolve " << loggable_host(host);
        if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
        continue;
      }

      SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      if (sock == INVALID_SOCKET) {
        freeaddrinfo(res);
        if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
        continue;
      }

#ifdef _WIN32
      DWORD tv = RECV_TIMEOUT_MS;
      setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
#else
      struct timeval tv = { RECV_TIMEOUT_MS / 1000, (RECV_TIMEOUT_MS % 1000) * 1000 };
      setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

      if (connect(sock, res->ai_addr, (int)res->ai_addrlen) != 0) {
        BOOST_LOG(warning) << "[RELAY] TCP connect failed to " << loggable_host(host) << ":" << port;
        closesocket(sock);
        freeaddrinfo(res);
        if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
        continue;
      }
      freeaddrinfo(res);

      // Disable Nagle — tunneled RTP packets are small and need to
      // flush immediately. With Nagle on we see hundreds of ms of
      // extra latency as the TCP stack batches shards.
      {
        int on = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
                   (const char *)&on, sizeof(on));
      }
      // TCP keepalive so dead tunnels get noticed quickly instead of
      // accepting inbound frames that never arrive. Cloudflare's
      // edge also drops idle WSS after ~60 s even with application
      // pings if TCP-level packets stop.
      {
        int ka = 1;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE,
                   (const char *)&ka, sizeof(ka));
#ifdef _WIN32
        // Windows lets us tune idle / interval via SIO_KEEPALIVE_VALS.
        // Start probing after 30 s of silence, probe every 5 s.
        struct tcp_keepalive {
          ULONG onoff;
          ULONG keepalivetime;
          ULONG keepaliveinterval;
        } ka_vals = { 1, 30000, 5000 };
        DWORD bytesRet = 0;
        WSAIoctl(sock, 0x98000004 /* SIO_KEEPALIVE_VALS */,
                 &ka_vals, sizeof(ka_vals),
                 nullptr, 0, &bytesRet, nullptr, nullptr);
#endif
      }
      // IMPORTANT: do NOT set SO_SNDTIMEO here. A timed-out send()
      // returns partial bytes written, which truncates the WS frame
      // on the wire and corrupts the rest of the byte stream for the
      // peer — it interprets subsequent frame headers as garbage and
      // drops the TCP. Previously this manifested as high drop-rate
      // spikes (24%) on the binary tunnel plus stuck reconnects
      // after exiting a session. We now rely on application-level
      // backpressure in send_tunnel_binary (try-lock) so the video
      // thread never blocks on a slow send; a dedicated sender
      // completes each frame fully before the next is attempted.

      // Create transport (plain or TLS)
      std::unique_ptr<Transport> transport;
      if (useTls) {
        auto tls = std::make_unique<TlsTransport>(sock);
        if (!tls->handshake(host, port)) {
          BOOST_LOG(warning) << "[RELAY] TLS handshake or certificate check failed";
          closesocket(sock);
          if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
          continue;
        }
        BOOST_LOG(info) << "[RELAY] TLS connected to " << loggable_host(host);
        transport = std::move(tls);
      } else {
        transport = std::make_unique<PlainTransport>(sock);
      }

      // WebSocket handshake
      if (!ws_handshake(*transport, host, port)) {
        BOOST_LOG(warning) << "[RELAY] WebSocket handshake failed";
        transport->close();
        if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
        continue;
      }

      BOOST_LOG(info) << "[RELAY] WebSocket handshake OK";

      // Register
      // §REVIEW-1213 H2：relay 改成「同一個 UUID 已經在線就拒絕新的註冊」（防止別人用 host 的 UUID 把 host 踢掉、接收
      // /launch）。host 自己斷線重連時舊連線在 relay 上可能還沒逾時：帶上一次註冊拿到的 resume_token，relay 就讓這條接手。
      // 舊版 relay 不認這個欄位，照舊處理。
      std::string regMsg = "{\"type\":\"register\",\"uuid\":\"" + server_uuid +
                           "\",\"role\":\"server\",\"psk_hash\":\"" + psk_hash + "\"";
      // §RELAY-UDP-V2：宣告看得懂第二版隧道封包；舊的中繼不認這個欄位，照舊配置第一版
      regMsg += std::string(",\"caps\":[\"") + udp_tunnel::v2::CAP_NAME + "\"]";
      if (!resume_token.empty()) {
        regMsg += ",\"resume_token\":\"" + resume_token + "\"";
      }
      regMsg += "}";
      BOOST_LOG(info) << "[RELAY] Sending register: uuid=" << server_uuid.substr(0, 8) << "..";
      if (!ws_send(*transport, regMsg)) {
        BOOST_LOG(warning) << "[RELAY] Send register failed";
        transport->close();
        if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
        continue;
      }

      std::string resp = ws_recv(*transport);
      BOOST_LOG(info) << "[RELAY] Register response (" << resp.size() << " bytes)";
      // §REVIEW-1213 H2（R020 low）：原本子字串找 "registered"，"not registered"／"already registered" 也會被當成功
      if (json_str(resp, "type") == "registered") {
        BOOST_LOG(info) << "[RELAY] Registered with relay as server (TLS=" << (useTls ? "yes" : "no") << ")";
        if (auto tok = json_str(resp, "resume_token"); !tok.empty() && tok.size() <= 128 &&
                                                       tok.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
          resume_token = std::move(tok);
        }
      } else {
        BOOST_LOG(warning) << "[RELAY] Registration failed: " << resp.substr(0, 200)
                           << (resp.find("uuid_in_use") != std::string::npos ? " (this host UUID is already online on the relay; retrying)" : "");
        transport->close();
        if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
        continue;
      }

      // §REVIEW-1214 TX-STATS：原本新建全 0 的快照再呼叫 log_tx_stats 取基準，重連後第一行印出整個行程的累計、
      // dropped 含上一條連線清掉的，還把 max_wait／max_queue 歸零。現在：上一條連線的最後一段在拆線時印掉（final），
      // 斷線到這裡之間（沒有連線時）丟的另印一行，這條連線的基準只讀不印；max_wait／max_queue 在這裡歸零是刻意的
      // ——新連線第一個區間的最大值只算新連線的。放在開放入列（txq_set_link(true)）之前，新連線送的不會算進「之間」。
      if (txStatsDisconnectedAt) {
        log_tx_stats(txStatsCarry, std::chrono::steady_clock::now() - *txStatsDisconnectedAt, "tx_binary between connections");
      }
      tx_stats_snapshot_t txStats = read_tx_stats();
      g_tx_max_wait_us.store(0, std::memory_order_relaxed);
      g_tx_max_queue_bytes.store(0, std::memory_order_relaxed);
      // Expose this transport to the public tunnel API. All subsequent
      // sends — from the relay thread and from any caller of
      // allocate_flow / send_tunnel_binary — must hold g_send_mtx.
      uint64_t linkGeneration = 0;
      {
        std::lock_guard<std::timed_mutex> l(g_send_mtx);
        g_current_transport = transport.get();
        g_current_generation = ++g_next_generation;  // §T59
        linkGeneration = g_current_generation;
      }
      {
        std::lock_guard<std::mutex> l(g_abort_mtx);  // §REVIEW-1214 RELAY-HALFOPEN
        g_abort_target = transport.get();
      }
      txq_set_link(true);  // §WS-LOSS-1214

      // §REVIEW-1213 M2：http_proxy_request 的處理抽成 lambda，主迴圈與 tcp_tunnel 的巢狀迴圈都呼叫它。
      // 原本巢狀迴圈（RTSP 握手後最長 30 秒）收到 http_proxy_request 只記一行 RELAY-DISPATCH-WARN 就丟掉，
      // 這段時間別台 client 經 relay 的 /serverinfo、/cancel 全部沒有回應。
      auto handleHttpProxy = [&](const std::string &msg) {
          auto extractField = [&msg](const std::string &key) -> std::string {
            auto pos = msg.find("\"" + key + "\"");
            if (pos == std::string::npos) return "";
            pos = msg.find("\"", pos + key.size() + 3);
            if (pos == std::string::npos) return "";
            auto end = msg.find("\"", pos + 1);
            return (end != std::string::npos) ? msg.substr(pos + 1, end - pos - 1) : "";
          };
          std::string requestId = extractField("request_id");
          std::string fromUuid = extractField("from_uuid");
          std::string path = extractField("path");
          // §REVIEW-1215 R020：request_id／from_uuid 也來自 relay 訊息，所有回應都跳脫
          auto escapeJson = [](const std::string &in) {
            std::string out;
            for (char c : in) {
              if (c == '"') out += "\\\"";
              else if (c == '\\') out += "\\\\";
              else if (static_cast<unsigned char>(c) < 0x20) out += ' ';
              else out += c;
            }
            return out;
          };
          // §REVIEW-1215 R020：拒絕分支也要回 http_proxy_response，不然 requester 只能等到逾時
          auto sendProxyResponse = [&](int status, const std::string &body) {
            std::string proxyResp = "{\"type\":\"http_proxy_response\",\"request_id\":\"" + escapeJson(requestId) +
                                    "\",\"from_uuid\":\"" + escapeJson(fromUuid) +
                                    "\",\"status\":" + std::to_string(status) +
                                    ",\"body\":\"" + escapeJson(body) + "\"}";
            relay_send_text(*transport, proxyResp);
          };
          if (path.empty() || path[0] != '/' || path.find_first_of("\r\n") != std::string::npos) {
            BOOST_LOG(warning) << "[RELAY-PROXY] Malformed or unsafe path rejected: " << path.substr(0, path.find('?'));
            sendProxyResponse(400, "malformed path");
            return;
          }

          // §RELAY-AUTH：路徑尾端有簽章參數時先驗證（nonce＋已配對 client 的簽章），通過就去掉參數、記下配對裝置的 uuid，
          // 轉給 nvhttp 時以 X-Viple-Relay-Client 帶過去。/applist、/launch、/resume、/cancel 與完整 /serverinfo 都要這個身分。
          std::string relayClientUuid;
          const char *relayAuthDeny = nullptr;
          {
            auto signedPath = relay_auth::split_signed_path(path);
            if (signedPath.present) {
              const auto now = std::chrono::steady_clock::now();
              const char *reason = nullptr;
              if (!signedPath.well_formed) {
                relayAuthDeny = "malformed";
              } else if (const auto nc = relay_auth::book().check(signedPath.nonce, now); nc != relay_auth::nonce_check_e::ok) {
                relayAuthDeny = relay_auth::to_string(nc);
              } else if (auto uuid = nvhttp::relay_signature_uuid(signedPath.cert_fingerprint,
                                                                  relay_auth::message(server_uuid, signedPath.nonce, signedPath.target),
                                                                  signedPath.signature, &reason);
                         uuid.empty()) {
                relayAuthDeny = reason ? reason : "denied";
              } else if (const auto used = relay_auth::book().consume(signedPath.nonce, now); used != relay_auth::nonce_check_e::ok) {
                relayAuthDeny = relay_auth::to_string(used);
              } else {
                relayClientUuid = std::move(uuid);
                path = std::move(signedPath.target);
              }
              if (relayAuthDeny) {
                BOOST_LOG(warning) << "[VIPLE-RELAY-AUTH] " << path.substr(0, path.find('?')) << " signature rejected: " << relayAuthDeny
                                   << " (from=" << fromUuid.substr(0, 12) << ")";
              } else {
                BOOST_LOG(info) << "[VIPLE-RELAY-AUTH] " << path.substr(0, path.find('?')) << " signed by paired client uuid="
                                << relayClientUuid.substr(0, 8) << "..";
              }
            }
          }
          // §REVIEW-1103：proxy 是從 127.0.0.1 打本機 HTTP，等於幫 relay 對端繞過 nvhttp 的
          // localhost 檢查 → 只放行 client 經 relay 會用到的端點（Qt／Android 的 relay 路徑只用這幾個）。
          // §REVIEW-1127 server_net #1：host 沒設 relay_psk 時，relay 上任何知道 host UUID 的人都能送 proxy 請求，
          // 而 /launch 的 rikey 由呼叫端提供＝拿到整場串流。沒有 PSK 就不轉發會產生副作用的三個端點。
          const auto endpointClass = relay_proxy::classify_path(path);
          bool proxyDeniedNoPsk = false;
          {
            if (!relay_proxy::allowed(path)) {
              BOOST_LOG(warning) << "[RELAY-PROXY] Path not allowed via relay: " << path.substr(0, path.find('?'));
              sendProxyResponse(403, "path not allowed");  // §REVIEW-1215 R020
              return;
            }
            if (relay_psk.empty() && (endpointClass == relay_proxy::endpoint_e::launch ||
                                      endpointClass == relay_proxy::endpoint_e::resume ||
                                      endpointClass == relay_proxy::endpoint_e::cancel)) {
              proxyDeniedNoPsk = true;
            }
          }

          // §REVIEW-1127 web_sec #7：query string 裡有 rikey，log 只記端點
          BOOST_LOG(info) << "[RELAY-PROXY] Request: " << path.substr(0, path.find('?')) << " (from=" << fromUuid.substr(0, 12) << ")";

          if (relayAuthDeny) {
            BOOST_LOG(info) << "[RELAY-PROXY] Response: 401 (" << std::string("relay request signature rejected").size() << " bytes)";
            sendProxyResponse(401, "relay request signature rejected");
            return;
          }
          if (proxyDeniedNoPsk) {
            BOOST_LOG(warning) << "[RELAY-PROXY] " << path.substr(0, path.find('?'))
                               << " refused: relay_psk is not set on this host (set relay_psk to allow launch/resume/cancel via relay)";
            BOOST_LOG(info) << "[RELAY-PROXY] Response: 403 (" << std::string("relay_psk not configured on host").size() << " bytes)";
            sendProxyResponse(403, "relay_psk not configured on host");
            return;
          }

          // §T59：慢端點放背景做，relay 執行緒繼續回應其他 client 的 /serverinfo 等請求。
          const int timeoutMs = relay_proxy::timeout_ms(path);
          if (relay_proxy::needs_background(path)) {
            if (!spawn_proxy_worker([path, relayClientUuid, requestId, fromUuid, timeoutMs,
                                     linkGeneration, shutdown_event]() {
                  const auto result = local_http_get(path, relayClientUuid, timeoutMs, [&]() {
                    return g_proxy_stop.load() || shutdown_event->peek();
                  });
                  if (g_proxy_stop.load() || shutdown_event->peek()) {
                    return;
                  }
                  BOOST_LOG(info) << "[RELAY-PROXY] Response: " << result.status << " (" << result.body.size() << " bytes)";
                  relay_send_text_if_current(linkGeneration, make_proxy_response(requestId, fromUuid, result.status, result.body));
                })) {
              BOOST_LOG(warning) << "[RELAY-PROXY] " << path.substr(0, path.find('?')) << " rejected: too many background requests";
              sendProxyResponse(503, "relay proxy busy");
              return;
            }
            return;
          }

          const auto result = local_http_get(path, relayClientUuid, timeoutMs, [&]() {
            return g_proxy_stop.load() || shutdown_event->peek();
          });
          BOOST_LOG(info) << "[RELAY-PROXY] Response: " << result.status << " (" << result.body.size() << " bytes)";
          relay_send_text(*transport, make_proxy_response(requestId, fromUuid, result.status, result.body));  // §REVIEW-1214 RELAY-HALFOPEN
      };

      // tcp_tunnel_open 的檢查：連接埠、relay_psk、開隧道的 peer。不合的回關閉並回 false。
      // §REVIEW-1224 P3：抽成 lambda，主迴圈與隧道迴圈（換成新的一條）用同一份。
      auto acceptTunnelOpen = [&](const std::string &msg, std::string &tunnelId, std::string &fromUuid, int &targetPort) -> bool {
        // §REVIEW-1213：兩個 id 會被原樣拼回 JSON，只留 id 會用到的字元
        tunnelId = sanitize_relay_id(json_str(msg, "tunnel_id"));
        fromUuid = sanitize_relay_id(json_str(msg, "from_uuid"));
        targetPort = 0;
        auto portPos = msg.find("\"target_port\"");
        if (portPos != std::string::npos) {
          auto numStart = msg.find_first_of("0123456789", portPos);
          if (numStart != std::string::npos) {
            try { targetPort = std::stoi(msg.substr(numStart)); } catch (...) { targetPort = 0; }
          }
        }
        auto refuse = [&]() {
          relay_send_text(*transport, "{\"type\":\"tcp_tunnel_closed\",\"tunnel_id\":\"" + tunnelId +
                                        "\",\"from_uuid\":\"" + fromUuid + "\"}");
          return false;
        };

        BOOST_LOG(info) << "[RELAY-TUNNEL] Opening TCP tunnel to localhost:" << targetPort
                        << " (from=" << fromUuid.substr(0, 12) << ")";

        // §REVIEW-1103：target_port 來自 relay 訊息，原本不設限 → relay 對端可轉到本機任何埠
        // （Web UI、資料庫…）。client 只會開 RTSP（Qt／Android 都是 RTSP_SETUP_PORT 對應的埠），
        // 依目前設定的基準埠推導，其他一律拒絕。
        if (targetPort != static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))) {
          BOOST_LOG(warning) << "[RELAY-TUNNEL] Rejected tunnel to non-RTSP port " << targetPort;
          return refuse();
        }

        // tcp_tunnel_open 的身分綁定：成功開場時 client 宣告了這一場會用的隧道 peer UUID，開隧道
        // 的 from_uuid 必須在近期某一筆開場的宣告清單內；沒宣告的舊 client 維持原本「近期有簽章的
        // /launch 或 /resume」規則並記一行 log。清單用多筆開場比對，別台裝置後來的開場不會蓋掉
        // 目前還在用的那一份。不合就回關閉，不佔用 relay 執行緒。
        if (relay_psk.empty()) {
          BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] rejected tcp_tunnel_open (peer="
                             << log_uuid(fromUuid) << "): relay_psk is not set on this host";
          return refuse();
        }
        const auto openings = recent_opening_lists(std::chrono::steady_clock::now());
        const auto match = relay_peer_bind::match_openings(openings, fromUuid);
        if (match == relay_peer_bind::match_e::none) {
          BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] rejected tcp_tunnel_open from undeclared peer "
                             << log_uuid(fromUuid) << " (no recent opening declares this peer)";
          return refuse();
        }
        if (match == relay_peer_bind::match_e::declared) {
          BOOST_LOG(info) << "[VIPLE-RELAY-BIND] tcp_tunnel_open accepted for declared peer "
                          << log_uuid(fromUuid);
        } else {
          BOOST_LOG(info) << "[VIPLE-RELAY-BIND] legacy tcp_tunnel_open without peer declaration accepted (peer="
                          << log_uuid(fromUuid) << ")";
        }
        return true;
      };

      // Main loop: publish STUN endpoint + handle incoming proxy requests
      auto lastEndpointPublish = std::chrono::steady_clock::now();
      auto lastTxStats = lastEndpointPublish;  // §WS-LOSS-1214
      // §REVIEW-1103：最後一次收到 relay 任何 frame 的時間。每 ENDPOINT_PUBLISH_SEC 會送 ping、
      // relay 會回 pong，超過三個週期都沒有任何 frame＝連線已死（半開的 TCP 不會回錯誤）→ 重連。
      // rxSeen 讓「處理訊息本身花很久」（例如 tcp_tunnel 的巢狀迴圈）不被誤判成沒收到。
      auto lastRx = lastEndpointPublish;
      bool rxSeen = false;
      constexpr auto kRxDeadAfter = std::chrono::seconds(ENDPOINT_PUBLISH_SEC * 3 + 5);
      // A single failed text-frame send no longer tears down the WS
      // connection. With SO_SNDTIMEO=10ms the send API can briefly
      // return a timeout when the Cloudflare edge is momentarily slow
      // under heavy binary-tunnel load — that is not a terminal
      // connection state. The ws_recv path will still detect an
      // actually-closed socket and break the loop.
      while (!shutdown_event->peek()) {
        expire_pending_allocates();  // §REVIEW-1215 R020
        reap_finished_proxy_workers();  // §T59
        // Publish STUN endpoint periodically
        auto now = std::chrono::steady_clock::now();
        if (rxSeen) {
          lastRx = now;
          rxSeen = false;
        }
        if (now - lastEndpointPublish >= std::chrono::seconds(ENDPOINT_PUBLISH_SEC)) {
          auto ep = stun::get_endpoint();
          if (ep.valid()) {
            std::string epMsg = "{\"type\":\"endpoint\",\"uuid\":\"" + server_uuid +
                                "\",\"stun_ip\":\"" + ep.ip +
                                "\",\"stun_port\":" + std::to_string(ep.port) +
                                ",\"nat_type\":\"" + (ep.nat_type == stun::NAT_SYMMETRIC ? "symmetric" : "punchable") + "\"}";
            if (!relay_send_text(*transport, epMsg)) {  // §REVIEW-1214 RELAY-HALFOPEN
              BOOST_LOG(debug) << "[RELAY] endpoint publish send timed out "
                                  "(transient, not reconnecting)";
            }
          }
          relay_send_text(*transport, "{\"type\":\"ping\"}");  // §REVIEW-1214 RELAY-HALFOPEN
          lastEndpointPublish = now;
        }
        // §WS-LOSS-1214：送出統計改成每 10 秒印這段時間的差值（原本 25 秒印累計），跟 relay 的 [TUN/STATS] 對得起來
        if (now - lastTxStats >= std::chrono::seconds(10)) {
          log_tx_stats(txStats, now - lastTxStats);
          lastTxStats = now;
        }

        // Read incoming messages (short timeout — non-blocking poll)
        // §REVIEW-1103：原本用 ws_recv()，close／錯誤／逾時都變成空字串 → 等 1 秒再試，迴圈沒有
        // 任何跳出點，relay 一斷就永遠不重連。改看 frame 的 opcode：0xFF（關閉／錯誤）跳出重連、
        // 長時間沒收到任何 frame 也跳出；binary frame 照舊交給 tunnel handler，但不再白等 1 秒。
        auto frame = ws_recv_frame(*transport);
        if (frame.opcode == 0xFF) {
          BOOST_LOG(warning) << "[RELAY] Connection closed or read error";
          break;
        }
        if (frame.opcode == 0xFE) {
          const auto afterRecv = std::chrono::steady_clock::now();
          if (afterRecv - lastRx > kRxDeadAfter) {
            BOOST_LOG(warning) << "[RELAY] No frame from relay for "
                               << std::chrono::duration_cast<std::chrono::seconds>(afterRecv - lastRx).count()
                               << "s, treating connection as dead";
            break;
          }
          // §PERF-1113：逾時代表 recv 已經等滿 RECV_TIMEOUT_MS，原本還固定再睡 1 秒，這 1 秒內
          // relay 送來的請求（http_proxy_request／tcp_tunnel_open）只能在 socket 裡等。現在等滿就
          // 直接回去收；只有「沒等就回逾時」（EINTR、WANT_READ 之類）才補到 1 秒，維持原本
          // 每秒最多一圈的上限，不會變成空轉。關機仍由迴圈條件的 peek() 接手。
          const auto waited = afterRecv - now;
          if (waited < std::chrono::seconds(1) &&
              shutdown_event->view(std::chrono::seconds(1) - waited)) {
            break;
          }
          continue;
        }
        rxSeen = true;
        if (frame.opcode == 0x2) {
          deliver_tunnel_binary(frame.payload.data(), frame.payload.size());
          continue;
        }
        if (frame.opcode != 0x1) {
          continue;  // ping／pong／continuation 等：只當存活訊號
        }
        std::string msg(frame.payload.begin(), frame.payload.end());
        if (msg.empty()) {
          continue;
        }

        // Tunnel control plane: allocate / close acknowledgements from relay
        if (msg.find("udp_tunnel_error") != std::string::npos) {
          handle_alloc_error(msg);  // §REVIEW-1215 R020
          continue;
        }
        if (msg.find("udp_tunnel_allocated") != std::string::npos) {
          handle_allocated(msg);
          continue;
        }
        if (msg.find("udp_tunnel_closed") != std::string::npos) {
          handle_closed(msg);  // §REVIEW-1214 U092#3
          continue;
        }

        // Handle http_proxy_request
        if (msg.find("http_proxy_request") != std::string::npos) {
          handleHttpProxy(msg);
          continue;
        }

        // Handle TCP tunnel: connect to local port and relay data
        // moonlight-common-c RTSP uses one TCP connection per request-response:
        //   connect → send request → recv response → server closes → done
        // So we must handle multiple sequential TCP connections over the same WS tunnel.
        if (msg.find("tcp_tunnel_open") != std::string::npos) {
          std::string tunnelId, fromUuid;
          int targetPort = 0;
          if (!acceptTunnelOpen(msg, tunnelId, fromUuid, targetPort)) {
            continue;
          }

          // Switch WS transport to short timeout for tunnel polling
          // §REVIEW-1224 P3-1：等多久由 relay_tcp_tunnel.h 決定（訊框順序與理由寫在那裡）
          relay_tunnel::state_t tunnel {std::chrono::steady_clock::now()};
          int wsWaitMs = tunnel.ws_wait_ms();
          transport->setRecvTimeout(wsWaitMs);

          // Helper lambda: connect to localhost:targetPort with recv timeout
          auto connectLocal = [&]() -> SOCKET {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) return INVALID_SOCKET;
            struct sockaddr_in tAddr = {};
            tAddr.sin_family = AF_INET;
            tAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            tAddr.sin_port = htons((uint16_t)targetPort);
#ifdef _WIN32
            DWORD tv3 = 500;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv3, sizeof(tv3));
#else
            struct timeval tv3 = {0, 500000};
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv3, sizeof(tv3));
#endif
            if (::connect(s, (struct sockaddr *)&tAddr, sizeof(tAddr)) != 0) {
              closesocket(s);
              return INVALID_SOCKET;
            }
            return s;
          };

          // Connect to RTSP for the first request
          SOCKET tunnelSock = connectLocal();
          tunnel.on_open(tunnelSock != INVALID_SOCKET, std::chrono::steady_clock::now());
          int connectionCount = 1;
          if (tunnelSock != INVALID_SOCKET) {
            BOOST_LOG(info) << "[RELAY-TUNNEL] #" << connectionCount << " Connected to localhost:" << targetPort;
          } else {
            BOOST_LOG(warning) << "[RELAY-TUNNEL] Connect to localhost:" << targetPort << " failed";
          }

          // Tunnel loop: handles multiple sequential TCP connections
          // Outer loop runs until tunnel is explicitly closed, timeout, or shutdown.
          // Timeout after 30s of inactivity to avoid blocking the relay thread forever.
          bool tunnelDone = false;
          bool wsDead = false;  // §REVIEW-1213 H22：隧道期間 WS 斷了 → 收掉隧道並重連（原本 0xFF 被當成沒資料，等滿 30 秒）
          while (!shutdown_event->peek() && !tunnelDone) {
            expire_pending_allocates();  // §REVIEW-1215 R020
            const auto roundStart = std::chrono::steady_clock::now();

            // Check idle timeout
            if (tunnel.idle_expired(roundStart)) {
              BOOST_LOG(info) << "[RELAY-TUNNEL] Idle timeout (" << relay_tunnel::k_idle_timeout.count()
                              << "s), closing tunnel after " << connectionCount << " connections";
              tunnelDone = true;
              break;
            }

            // Check for data from relay WS (client → server)
            // §REVIEW-1213 H22：直接看訊框的 opcode，分得出「沒資料（0xFE）」與「連線斷了（0xFF）」
            std::string tunnelMsg;
            auto got = relay_tunnel::got_e::none;
            {
              if (const int want = tunnel.ws_wait_ms(); want != wsWaitMs) {
                wsWaitMs = want;
                transport->setRecvTimeout(wsWaitMs);
              }
              auto tf = ws_recv_frame(*transport);
              if (tf.opcode != relay_ws::k_timeout) {
                got = relay_tunnel::got_e::other;
              }
              if (tf.opcode == relay_ws::k_closed) {
                BOOST_LOG(warning) << "[RELAY-TUNNEL] relay connection closed during the tunnel";
                wsDead = true;
                tunnelDone = true;
                break;
              }
              if (tf.opcode == 0x2) {
                deliver_tunnel_binary(tf.payload.data(), tf.payload.size());
              } else if (tf.opcode == 0x1) {
                tunnelMsg.assign(tf.payload.begin(), tf.payload.end());
              }
            }
            // §REVIEW-1215 R020：缺少 tunnel_id 或對不上都當成別的隧道；from_uuid 要跟開隧道那一則相同（relay 轉送時蓋上的值，
            // 開隧道時是空的就只接受同樣是空的，不另外要求非空，免得不蓋這個欄位的 relay 整條隧道不通）
            auto otherTunnel = [&](const std::string &m) {
              const auto tid = sanitize_relay_id(json_str(m, "tunnel_id"));
              const auto from = sanitize_relay_id(json_str(m, "from_uuid"));
              return tid.empty() || tid != tunnelId || from != fromUuid;
            };
            if (!tunnelMsg.empty()) {
              if (tunnelMsg.find("http_proxy_request") != std::string::npos) {
                // §REVIEW-1213 M2：原本在這裡被丟掉（RELAY-DISPATCH-WARN）
                handleHttpProxy(tunnelMsg);
              } else if (tunnelMsg.find("tcp_tunnel_open") != std::string::npos) {
                const auto otherId = sanitize_relay_id(json_str(tunnelMsg, "tunnel_id"));
                const auto otherFrom = sanitize_relay_id(json_str(tunnelMsg, "from_uuid"));
                if (tunnel.replaceable(roundStart)) {
                  // §REVIEW-1224 P3：目前這一條的交握已經做完（client 不會通知），換成新的一條。原本這 30 秒內的開場一律回絕，
                  // 退出後馬上再開就連不上。先檢查再換：不合規定的開啟不影響現有的這一條。
                  std::string newId, newFrom;
                  int newPort = 0;
                  if (acceptTunnelOpen(tunnelMsg, newId, newFrom, newPort)) {
                    BOOST_LOG(info) << "[RELAY-TUNNEL] previous tunnel ended after " << connectionCount
                                    << " connections (a new one took over)";
                    if (tunnelSock != INVALID_SOCKET) {
                      closesocket(tunnelSock);
                      relay_send_text(*transport, "{\"type\":\"tcp_tunnel_closed\",\"tunnel_id\":\"" + tunnelId +
                                                    "\",\"from_uuid\":\"" + fromUuid + "\"}");
                    }
                    tunnelId = std::move(newId);
                    fromUuid = std::move(newFrom);
                    targetPort = newPort;
                    tunnelSock = connectLocal();
                    tunnel.on_open(tunnelSock != INVALID_SOCKET, std::chrono::steady_clock::now());
                    connectionCount = 1;
                    if (tunnelSock != INVALID_SOCKET) {
                      BOOST_LOG(info) << "[RELAY-TUNNEL] #" << connectionCount << " Connected to localhost:" << targetPort;
                    } else {
                      BOOST_LOG(warning) << "[RELAY-TUNNEL] Connect to localhost:" << targetPort << " failed";
                    }
                  }
                } else {
                  // 同時只處理一條隧道：另一條直接回關閉，讓那邊馬上失敗重試，而不是等到逾時
                  BOOST_LOG(warning) << "[RELAY-TUNNEL] second tcp_tunnel_open while a tunnel is active (from=" << otherFrom.substr(0, 12) << "), refusing";
                  relay_send_text(*transport, "{\"type\":\"tcp_tunnel_closed\",\"tunnel_id\":\"" + otherId +
                                                "\",\"from_uuid\":\"" + otherFrom + "\"}");
                }
              } else if ((tunnelMsg.find("tcp_tunnel_data") != std::string::npos ||
                          tunnelMsg.find("tcp_tunnel_reconnect") != std::string::npos ||
                          tunnelMsg.find("tcp_tunnel_close_all") != std::string::npos) &&
                         otherTunnel(tunnelMsg)) {
                BOOST_LOG(warning) << "[RELAY-TUNNEL] message for another tunnel ignored";
              } else if (tunnelMsg.find("tcp_tunnel_data") != std::string::npos) {
                // If TCP socket is not connected, reconnect (shouldn't happen normally)
                if (tunnelSock == INVALID_SOCKET) {
                  tunnelSock = connectLocal();
                  tunnel.on_open(tunnelSock != INVALID_SOCKET, std::chrono::steady_clock::now());
                  if (tunnelSock != INVALID_SOCKET) {
                    connectionCount++;
                    BOOST_LOG(info) << "[RELAY-TUNNEL] #" << connectionCount
                                    << " Auto-reconnected to localhost:" << targetPort;
                  }
                }

                if (tunnelSock != INVALID_SOCKET) {
                  // Extract base64 data
                  auto dataPos = tunnelMsg.find("\"data\"");
                  if (dataPos != std::string::npos) {
                    auto qStart = tunnelMsg.find("\"", dataPos + 7);
                    auto qEnd = tunnelMsg.find("\"", qStart + 1);
                    if (qStart != std::string::npos && qEnd != std::string::npos) {
                      std::string b64 = tunnelMsg.substr(qStart + 1, qEnd - qStart - 1);
                      BIO *bio = BIO_new_mem_buf(b64.c_str(), (int)b64.size());
                      BIO *b64bio = BIO_new(BIO_f_base64());
                      BIO_set_flags(b64bio, BIO_FLAGS_BASE64_NO_NL);
                      bio = BIO_push(b64bio, bio);
                      char decoded[65536];
                      int decodedLen = BIO_read(bio, decoded, sizeof(decoded));
                      BIO_free_all(bio);

                      if (decodedLen > 0) {
                        ::send(tunnelSock, decoded, decodedLen, kSendNoSigpipe);
                        tunnel.on_request(std::chrono::steady_clock::now());
                        got = relay_tunnel::got_e::request;
                        BOOST_LOG(info) << "[RELAY-TUNNEL] #" << connectionCount
                                        << " WS→TCP: " << decodedLen << " bytes";
                      }
                    }
                  }
                }
              } else if (tunnelMsg.find("tcp_tunnel_reconnect") != std::string::npos) {
                // Client requests a new TCP connection (next RTSP request)
                if (tunnelSock != INVALID_SOCKET) {
                  closesocket(tunnelSock);
                }
                tunnelSock = connectLocal();
                tunnel.on_open(tunnelSock != INVALID_SOCKET, std::chrono::steady_clock::now());
                connectionCount++;
                if (tunnelSock != INVALID_SOCKET) {
                  BOOST_LOG(info) << "[RELAY-TUNNEL] #" << connectionCount
                                  << " Reconnected to localhost:" << targetPort;
                } else {
                  BOOST_LOG(warning) << "[RELAY-TUNNEL] #" << connectionCount
                                     << " Reconnect to localhost:" << targetPort << " failed";
                }
              } else if (tunnelMsg.find("tcp_tunnel_close_all") != std::string::npos) {
                // Client done with all requests
                BOOST_LOG(info) << "[RELAY-TUNNEL] Client closed tunnel after "
                                << connectionCount << " connections";
                tunnelDone = true;
              } else if (tunnelMsg.find("ping") != std::string::npos) {
                relay_send_text(*transport, "{\"type\":\"pong\"}");
              } else if (tunnelMsg.find("udp_tunnel_error") != std::string::npos) {
                handle_alloc_error(tunnelMsg);  // §REVIEW-1215 R020
              } else if (tunnelMsg.find("udp_tunnel_allocated") != std::string::npos) {
                handle_allocated(tunnelMsg);
              } else if (tunnelMsg.find("udp_tunnel_closed") != std::string::npos) {
                handle_closed(tunnelMsg);  // §REVIEW-1214 U092#3
              } else if (!tunnelMsg.empty()) {
                // §RELAY-OBS: 非本 tunnel 的 control 訊息在 polling loop 內被讀到且無法
                // route 給正確 handler（e.g. udp_tunnel_allocated 會讓 allocate_flow 死鎖）。
                // 若此 log 出現在 prod，代表多 client 並發場景需要展開計畫一階段 A。
                BOOST_LOG(warning) << "[RELAY-DISPATCH-WARN] non-tunnel msg dropped in tcp_tunnel "
                                   << "polling loop (potential deadlock vector): "
                                   << tunnelMsg.substr(0, 120);
              }
            }

            // Check for data from local TCP (server → client)
            // §REVIEW-1224 P3-1：只有請求送進本機之後才等；原本每一輪都等滿 500 ms，交握每個請求都多半秒
            bool localActivity = false;
            for (int reads = 0; tunnelSock != INVALID_SOCKET && reads < relay_tunnel::k_local_reads_per_round; ++reads) {
              if (!wait_readable(tunnelSock, tunnel.local_wait_ms(got))) {
                break;
              }
              char tcpBuf[65536];
              int tcpN = ::recv(tunnelSock, tcpBuf, sizeof(tcpBuf), 0);
              if (tcpN > 0) {
                std::string b64data = base64_encode_bytes((const uint8_t *)tcpBuf, tcpN);
                std::string dataResp = "{\"type\":\"tcp_tunnel_data\",\"tunnel_id\":\"" + tunnelId +
                                       "\",\"from_uuid\":\"" + fromUuid +
                                       "\",\"data\":\"" + b64data + "\"}";
                relay_send_text(*transport, dataResp);  // §REVIEW-1214 RELAY-HALFOPEN
                tunnel.on_reply(std::chrono::steady_clock::now());
                localActivity = true;
                BOOST_LOG(info) << "[RELAY-TUNNEL] #" << connectionCount
                                << " TCP→WS: " << tcpN << " bytes";
              } else if (tcpN == 0 || !socket_error_is_timeout()) {
                // RTSP server closed TCP — this is NORMAL (one conn per request)
                // §REVIEW-1224 P3：RST 也算關閉。原本負值一律當成「還沒有資料」，client 不知道已經斷了，要等自己逾時
                BOOST_LOG(info) << "[RELAY-TUNNEL] #" << connectionCount
                                << (tcpN == 0 ? " RTSP server closed TCP (normal per-request close)" : " RTSP server reset the connection");
                std::string closeMsg = "{\"type\":\"tcp_tunnel_closed\",\"tunnel_id\":\"" + tunnelId +
                                        "\",\"from_uuid\":\"" + fromUuid + "\"}";
                relay_send_text(*transport, closeMsg);
                closesocket(tunnelSock);
                tunnelSock = INVALID_SOCKET;
                tunnel.on_local_closed(std::chrono::steady_clock::now());
                localActivity = true;
                // DON'T leave the tunnel — wait for next tcp_tunnel_data or tcp_tunnel_reconnect
              } else {
                break;
              }
            }

            // §REVIEW-1224 P3-3：原本沒事的那一輪固定睡 5 ms（Windows 實際約 15 ms），而隧道封包不算有事，交握後 30 秒內進來的
            // 輸入每秒只處理得了約 64 個。等待已經在上面的讀取裡，這裡只防「沒等就回逾時」（EINTR 之類）空轉。
            if (got == relay_tunnel::got_e::none && !localActivity &&
                std::chrono::steady_clock::now() - roundStart < std::chrono::milliseconds(2)) {
              std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
          }

          // Clean up
          if (tunnelSock != INVALID_SOCKET) closesocket(tunnelSock);
          transport->setRecvTimeout(RECV_TIMEOUT_MS);
          BOOST_LOG(info) << "[RELAY-TUNNEL] Tunnel ended after " << connectionCount
                          << " connections, restored normal timeout";
          if (wsDead) {
            break;  // §REVIEW-1213 H22：主迴圈跟著結束、走重連
          }
        }
      }

      // Remove transport pointer so other threads stop routing sends
      // through a dying carrier, then fail any in-flight allocate_flow
      // callbacks so the streaming path doesn't hang on us.
      // §WS-LOSS-1214：先停止入列、清掉排著的，再中斷 socket——送出執行緒若因 TCP 塞住卡在 send（持 g_send_mtx），
      // 不中斷的話下面這把鎖會一直等下去。
      txq_set_link(false);
      transport->abort();
      {
        // §REVIEW-1214 RELAY-HALFOPEN：有時限地等；萬一一次 abort 沒叫醒送出執行緒，再 abort 一次（不會永久卡在這裡）
        std::unique_lock<std::timed_mutex> l(g_send_mtx, std::defer_lock);
        while (!l.try_lock_for(kSendLockWait)) {
          BOOST_LOG(warning) << "[RELAY] sender still holds the send lock after abort; aborting again";
          transport->abort();
        }
        g_current_transport = nullptr;
        g_current_generation = 0;  // §T59：背景代理回應不會再送到已拆掉的連線
      }
      {
        // §REVIEW-1214 RELAY-HALFOPEN：close() 之前清掉，送出執行緒的看門狗之後不會再碰這個 Transport
        std::lock_guard<std::mutex> l(g_abort_mtx);
        g_abort_target = nullptr;
      }
      // §REVIEW-1214 TX-STATS：這條連線最後不滿 10 秒的那段（含斷線時清掉的）印掉，不留到下一條連線的第一行
      {
        const auto downAt = std::chrono::steady_clock::now();
        log_tx_stats(txStats, downAt - lastTxStats, "tx_binary final");
        txStatsCarry = txStats;
        txStatsDisconnectedAt = downAt;
      }
      fail_all_pending_allocates();  // §REVIEW-1215 R020：斷線也清 pending 期限

      transport->close();
      BOOST_LOG(info) << "[RELAY] Disconnected"
                      << ", reconnecting in " << RECONNECT_INTERVAL_SEC << "s";
      if (shutdown_event->view(std::chrono::seconds(RECONNECT_INTERVAL_SEC))) break;
    }

    BOOST_LOG(info) << "[RELAY] Client stopped";
  }

  class deinit_t : public platf::deinit_t {
  public:
    deinit_t() {
      g_proxy_stop.store(false);
      {
        std::lock_guard<std::mutex> l(g_txq_mtx);
        g_txq_stop = false;
      }
      _tx_thread = std::thread(tx_thread_proc);  // §WS-LOSS-1214
      _thread = std::thread(relay_thread_proc);
    }
    ~deinit_t() override {
      // §T59：先叫背景代理停止（本機 HTTP 每 200 ms 看一次旗標），再依序收掉 relay 執行緒與代理執行緒
      g_proxy_stop.store(true);
      {
        std::lock_guard<std::mutex> l(g_txq_mtx);
        g_txq_stop = true;
      }
      g_txq_cv.notify_one();
      if (_thread.joinable()) _thread.join();
      stop_proxy_workers();
      if (_tx_thread.joinable()) _tx_thread.join();
    }
  private:
    std::thread _thread;
    std::thread _tx_thread;
  };

  std::unique_ptr<platf::deinit_t> start() {
    if (config::stream.relay_url.empty()) {
      BOOST_LOG(info) << "[RELAY] No relay_url configured, skipping";
      return nullptr;
    }
    return std::make_unique<deinit_t>();
  }

}  // namespace relay
