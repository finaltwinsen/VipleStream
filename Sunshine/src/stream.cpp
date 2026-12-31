/**
 * @file src/stream.cpp
 * @brief Definitions for the streaming protocols.
 */

// standard includes
#include <array>
#include <bit>  // §VR：std::endian（0x81 header 直接以 little-endian 版面上線）
#include <cmath>
#include <cstddef>  // §VR-BUFFER-REFILL：offsetof（CLIENT_TIMING 的姿態欄位結尾）
#include <cstring>  // §ABR-ADAPT：strcmp（fast-loss 判斷）
#include <format>
#include <fstream>
#include <future>
#include <condition_variable>  // §HOTSPOT-JOIN（2026-11-26）：背景執行緒的睡眠要能被關閉打斷，不能用拆不掉的 sleep_for
#include <cstdlib>  // §HOTSPOT-JOIN（2026-11-26）：atexit，在靜態物件解構前匯合背景執行緒
#include <map>  // §Q-DUP-INPUT：dupInputPending
#include <mutex>  // §S11 (review batch 2)：decryptMutex / abrMutex
#include <queue>
#include <thread>  // §HOTSPOT-JOIN（2026-11-26）：熱點背景執行緒改為可匯合（macOS／FreeBSD 的 libc++ 沒有 std::jthread）
#include <utility>

// lib includes
#include <boost/endian/arithmetic.hpp>
#include <openssl/err.h>

extern "C" {
  // clang-format off
#include <moonlight-common-c/src/Limelight-internal.h>
#include "rswrapper.h"
  // clang-format on
}

// local includes
#include "browser_policy.h"
#include "config.h"
#include "desktop_fec.h"
#include "display_device.h"
#include "flat_mv_wire.h"
#include "flat_pace.h"  // §PACE-2D
#include "opening_pace.h"  // §PACE-2D 開場
#include "flat_path_guard.h"
#include "mv_packet_room.h"  // §MV-PKT-1024
#include "globals.h"
#include "host_stall.h"
#include "input.h"
#include "logging.h"
#include "logdrop.h"
#include "media_share.h"
#include "network.h"
#include "platform/common.h"
#include "process.h"
#include "steam_relaunch.h"  // §VR-GAME-NOT-IN-VR：proc::steam_game_closing()
#include "abr_congestion.h"
#include "abr_local.h"
#include "abr_signals.h"
#include "nvenc_ff_ramp_policy.h"
#include "audio_fec_delay.h"
#include "audio_heartbeat.h"
#include "bcast_guard.h"
#include "ctrl_app_exit.h"
#include "bcast_session_gate.h"
#include "cap_verdict.h"
#include "view_phase_policy.h"  // §VIEW-PHASE
#include "control_replay_window.h"
#include "input_dup_classify.h"  // §Q-DUP-INPUT
#include "input_dup_filter.h"  // §Q-DUP-INPUT
#include "client_cursor.h"  // §CLIENT-CURSOR
#include "client_cursor_watch.h"  // §CLIENT-CURSOR
#include "cursor_watch.h"  // §BROWSER-CURSOR
#include "ctrl_bad_tag.h"
#include "ctrl_wake.h"  // §REVIEW-1224 P3-2
#include "send_deadline.h"
#include "relay.h"
#include "relay_peer_bind.h"
#include "rtp_video_clock.h"  // §RTP-MONO
#include "rtsp.h"
#include "src/utf_utils.h"
#include "stream.h"
#include "sync.h"
#include "system_tray.h"
#include "tailscale_path.h"
#include "tailscale_relay_rate.h"
#include "relay_tunnel_rate.h"  // §RELAY-WS-RATE
#include "rollback_guard.h"  // §T61
#include "thread_safe.h"
#include "tunnel_session.h"
#include "udp_tunnel.h"
#include "utility.h"
#include "vr/vr_multilink.h"
#include "vr/vr_pace_auto.h"
#include "vr/vr_bridge.h"
#include "vr/vr_orchestrator.h"
#include "vr/vr_padmode.h"
#include "vr/vr_platform.h"
#include "vr/vr_rate_guard.h"
#include "vr/vr_shortcuts.h"
#include "vr/vr_scene_focus.h"
#include "vr/vr_abr_outage.h"
#include "vr/vr_abr_fast.h"
#include "vr/vr_link_cap_policy.h"
#include "vr/vr_radio_budget.h"
#include "vr/vr_fec_spread.h"
#include "vr/vr_game_mv_job.h"
#include "vr/vr_gpu_prio_auto.h"
#include "vr/vr_mv_codec.h"
#include "vr/vr_game_mv_late.h"
#include "vr/vr_mv_late.h"
#include "vr/vr_predict.h"
#include "vr/vr_runtime_lead.h"  // §DUAL-CTRL-LAG-1214
#include "vr/vr_render_scale.h"
#include "vr/vr_session.h"
#if defined(_WIN32) || defined(__linux__)
  #include "fruc_display_learn.h"
  #include "fruc_display_rate.h"
#endif
#ifdef _WIN32
  #include "platform/windows/vr_mv_bridge_win.h"
  #include "platform/windows/palvr_bridge_win.h"
  #include "vr/vr_palvr_hands.h"
#endif

#ifdef VIPLE_MPQUIC
#include "quic_server.h"
#endif

constexpr int IDX_START_A = 0;
constexpr int IDX_START_B = 1;
constexpr int IDX_INVALIDATE_REF_FRAMES = 2;
constexpr int IDX_LOSS_STATS = 3;
constexpr int IDX_INPUT_DATA = 5;
constexpr int IDX_RUMBLE_DATA = 6;
constexpr int IDX_TERMINATION = 7;
constexpr int IDX_PERIODIC_PING = 8;
constexpr int IDX_REQUEST_IDR_FRAME = 9;
constexpr int IDX_ENCRYPTED = 10;
constexpr int IDX_HDR_MODE = 11;
constexpr int IDX_RUMBLE_TRIGGER_DATA = 12;
constexpr int IDX_SET_MOTION_EVENT = 13;
constexpr int IDX_SET_RGB_LED = 14;
constexpr int IDX_SET_ADAPTIVE_TRIGGERS = 15;
constexpr int IDX_FPS_CHANGE = 16;  // VipleStream: dynamic FPS change
constexpr int IDX_SC_HID_FEATURE_REQ = 17;  // VipleStream §SC-HID: feature tunnel (server→client)

// VipleStream §ABR: SS_FRAME_FEC_PTYPE from moonlight-common-c.
// Client sends per-frame FEC status on this packet type.
// Upstream Sunshine uses 0x5502 for server→client RGB LED, but it has
// no client→server handler mapped — so we claim it for ABR input.
constexpr short SS_FRAME_FEC_PTYPE_VALUE = 0x5502;

static const short packetTypes[] = {
  0x0305,  // Start A
  0x0307,  // Start B
  0x0301,  // Invalidate reference frames
  0x0201,  // Loss Stats
  0x0204,  // Frame Stats (unused)
  0x0206,  // Input data
  0x010b,  // Rumble data
  0x0109,  // Termination
  0x0200,  // Periodic Ping
  0x0302,  // IDR frame
  0x0001,  // fully encrypted
  0x010e,  // HDR mode
  0x5500,  // Rumble triggers (Sunshine protocol extension)
  0x5501,  // Set motion event (Sunshine protocol extension)
  0x5502,  // Set RGB LED (Sunshine protocol extension)
  0x5503,  // Set Adaptive triggers (Sunshine protocol extension)
  0x5504,  // FPS change (VipleStream protocol extension)
  0x5505,  // SC-HID feature tunnel request (VipleStream §SC-HID)
};

namespace asio = boost::asio;
namespace sys = boost::system;

using asio::ip::tcp;
using asio::ip::udp;

using namespace std::literals;

namespace stream {

  enum class socket_e : int {
    video,  ///< Video
    audio  ///< Audio
  };

#pragma pack(push, 1)

  struct video_short_frame_header_t {
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    std::uint8_t headerType;  // Always 0x01 for short headers

    // Sunshine extension
    // Frame processing latency, in 1/10 ms units
    //     zero when the frame is repeated or there is no backend implementation
    boost::endian::little_uint16_at frame_processing_latency;

    // Currently known values:
    // 1 = Normal P-frame
    // 2 = IDR-frame
    // 4 = P-frame with intra-refresh blocks
    // 5 = P-frame after reference frame invalidation
    std::uint8_t frameType;

    // Length of the final packet payload for codecs that cannot handle
    // zero padding, such as AV1 (Sunshine extension).
    boost::endian::little_uint16_at lastPayloadLen;

    std::uint8_t unknown[2];
  };

  static_assert(
    sizeof(video_short_frame_header_t) == 8,
    "Short frame header must be 8 bytes"
  );

  struct video_packet_raw_t {
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    RTP_PACKET rtp;
    char reserved[4];

    NV_VIDEO_PACKET packet;
  };

  struct video_packet_enc_prefix_t {
    std::uint8_t iv[12];  // 12-byte IV is ideal for AES-GCM
    std::uint32_t frameNumber;
    std::uint8_t tag[16];
  };

  struct audio_packet_t {
    RTP_PACKET rtp;
  };

  struct control_header_v2 {
    std::uint16_t type;
    std::uint16_t payloadLength;

    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }
  };

  struct control_terminate_t {
    control_header_v2 header;

    std::uint32_t ec;
  };

  struct control_rumble_t {
    control_header_v2 header;

    std::uint32_t useless;

    std::uint16_t id;
    std::uint16_t lowfreq;
    std::uint16_t highfreq;
  };

  struct control_rumble_triggers_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint16_t left;
    std::uint16_t right;
  };

  struct control_set_motion_event_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint16_t reportrate;
    std::uint8_t type;
  };

  struct control_set_rgb_led_t {
    control_header_v2 header;

    std::uint16_t id;
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
  };

  struct control_adaptive_triggers_t {
    control_header_v2 header;

    std::uint16_t id;
    /**
     * 0x04 - Right trigger
     * 0x08 - Left trigger
     */
    std::uint8_t event_flags;
    std::uint8_t type_left;
    std::uint8_t type_right;
    std::uint8_t left[DS_EFFECT_PAYLOAD_SIZE];
    std::uint8_t right[DS_EFFECT_PAYLOAD_SIZE];
  };

  // §AUD-MON：音訊擷取健康狀態（server→client，0x5510）。舊 client 不認得這個 type，直接略過。
  // 0x5506–0x550F 留給 VR，所以從 0x5510 開始。
  constexpr std::uint16_t VIPLE_AUDIO_STATUS_PTYPE = 0x5510;

  struct control_audio_status_t {
    control_header_v2 header;
    std::uint8_t version;  // 1
    std::uint8_t state;  // audio::status_e
    std::uint16_t reserved;
  };

  // §LOGFIX-1215 LD-038／LD-007：音訊心跳（server→client，0x5512，每 2 秒）。舊 client 不認得這個 type，直接略過
  // （ControlStream.c 的接收迴圈：不是 needsAsyncCallback 的型別、也不是 TERMINATION 就 free 掉）。
  // 內容的版面在 audio_heartbeat.h；第一個位元組是版本，client 依 payloadLength 決定讀到哪裡，以後加欄位接在後面。
  constexpr std::uint16_t VIPLE_AUDIO_HEARTBEAT_PTYPE = 0x5512;

  struct control_audio_heartbeat_t {
    control_header_v2 header;
    std::uint8_t body[audio_hb::wire_size];
  };

  // §SRV-LIMIT（2026-12-13）：2D 擷取／編碼 10 秒判定（server→client，0x5511）。舊 client 不認得這個 type，直接略過。
  // client 用它把 SERVER_LIMITED 分成「主機上的新畫面不足」與「主機擷取／編碼跟不上」。
  constexpr std::uint16_t VIPLE_CAPTURE_STATUS_PTYPE = 0x5511;

  struct control_capture_status_t {
    control_header_v2 header;
    std::uint8_t version;  // 1
    std::uint8_t verdict;  // cap_verdict::verdict_e
    std::uint8_t flags;  // bit0＝事件驅動的擷取（畫面不動就不送、不補重複幀）
    std::uint8_t reserved;
    std::uint16_t target_fps;
    std::uint16_t new_fps_x10;  // 新畫面每秒張數 ×10
    std::uint16_t sent_fps_x10;  // 實際編出去的每秒張數 ×10
    std::uint16_t busy_p95_x10;  // convert＋encode p95，毫秒 ×10
  };

  // §BROWSER-CURSOR：游標有沒有被程式藏起來（server→client，0x5514）。只送給瀏覽器閘道那一場、只在改變時送，不帶座標。
  // 0x5513 是 client→server 的 BYE（bcast_guard.h）。
  constexpr std::uint16_t VIPLE_CURSOR_STATE_PTYPE = 0x5514;

  struct control_cursor_state_t {
    control_header_v2 header;
    std::uint8_t version;  // 1
    std::uint8_t state;  // cursor_visibility::state_e
    std::uint16_t reserved;
  };

  // §SC-HID Phase 2C：透明 feature proxy 請求（server→client，0x5505）。
  // 帶上 Steam 實際送出的 query bytes + seq，讓 client 原樣轉發給實體 SC。
  struct control_sc_hid_feature_req_t {
    control_header_v2 header;
    uint8_t reportId;     // HID report id Steam targeted (0x01)
    uint8_t op;           // 1=GET (read real SC), 2=SET (forward query to real SC)
    uint8_t seq;          // round-trip cookie
    uint8_t queryLen;     // valid bytes in query (op=SET)
    uint8_t query[64];    // bytes Steam sent via SET_FEATURE
  };

  struct control_hdr_mode_t {
    control_header_v2 header;

    std::uint8_t enabled;

    // Sunshine protocol extension
    SS_HDR_METADATA metadata;
  };

  typedef struct control_encrypted_t {
    std::uint16_t encryptedHeaderType;  // Always LE 0x0001
    std::uint16_t length;  // sizeof(seq) + 16 byte tag + secondary header and data

    // seq is accepted as an arbitrary value in Moonlight
    std::uint32_t seq;  // Monotonically increasing sequence number (used as IV for AES-GCM)

    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    // encrypted control_header_v2 and payload data follow
  } *control_encrypted_p;

  struct audio_fec_packet_t {
    RTP_PACKET rtp;
    AUDIO_FEC_HEADER fecHeader;
  };

#pragma pack(pop)

  constexpr std::size_t round_to_pkcs7_padded(std::size_t size) {
    return ((size + 15) / 16) * 16;
  }

  constexpr std::size_t MAX_AUDIO_PACKET_SIZE = 1400;

  using audio_aes_t = std::array<char, round_to_pkcs7_padded(MAX_AUDIO_PACKET_SIZE)>;

  using av_session_id_t = std::variant<asio::ip::address, std::string>;  // IP address or SS-Ping-Payload from RTSP handshake
  using message_queue_t = std::shared_ptr<safe::queue_t<std::pair<udp::endpoint, std::string>>>;
  using message_queue_queue_t = std::shared_ptr<safe::queue_t<std::tuple<socket_e, av_session_id_t, message_queue_t>>>;
  // §CTRL-FLAT-GRACE（2026-12-13）：client 影像／音訊 UDP PING 的最近時刻（steady 毫秒，0＝還沒收過）。
  // 接收執行緒寫、控制執行緒讀；session 與 broadcast_ctx 各持一份 shared_ptr，拆除時不會留下懸空指標。
  using udp_alive_t = std::shared_ptr<std::atomic<int64_t>>;

  // return bytes written on success
  // return -1 on error
  static inline int encode_audio(bool encrypted, const audio::buffer_t &plaintext, uint8_t *destination, crypto::aes_t &iv, crypto::cipher::cbc_t &cbc) {
    // If encryption isn't enabled
    if (!encrypted) {
      std::copy(std::begin(plaintext), std::end(plaintext), destination);
      return (int) plaintext.size();
    }

    return cbc.encrypt(std::string_view {(char *) std::begin(plaintext), plaintext.size()}, destination, &iv);
  }

  static inline void while_starting_do_nothing(std::atomic<session::state_e> &state) {
    while (state.load(std::memory_order_acquire) == session::state_e::STARTING) {
      // §ENC-PACE：MinGW 的 sleep_for(1ms) 實際 15.6 ms，開場第一幀會多等最多一格；改用 platf::short_sleep
      platf::short_sleep(1ms);
    }
  }

  namespace session {
    extern std::atomic_uint running_sessions;  // 定義在本檔後段
  }

  /// 行程內正在跑的 session 數（2D 與 VR 都算）。獨立成函式：用到的地方參數也叫 session，不在那裡寫 session::
  static unsigned abr_running_sessions() {
    return session::running_sessions.load(std::memory_order_relaxed);
  }

  // §REVIEW-1224 P3-2：回饋一產生就叫醒控制迴圈（做法見 ctrl_wake.h）。行程層級、不解構：別的執行緒在關閉途中還可能呼叫。
  static ctrl_wake::waker_t g_ctrl_wake;

  /// 任何執行緒：已經把要送給 client 的東西放進佇列，請控制執行緒馬上來拿
  static void wake_control_loop() {
    g_ctrl_wake.wake();
  }

  // VipleStream: Hole punch magic for intercept detection
  static constexpr uint32_t HOLEPUNCH_MAGIC = 0x56504C50;

  /**
   * ENet intercept callback: catches hole punch packets on the control port.
   * Returns 1 to consume the packet (don't pass to ENet), 0 to let ENet handle it.
   */
  static int holePunchIntercept(ENetHost *host, ENetEvent *event) {
    // §REVIEW-1224 P3-2：自己送來的喚醒封包。型別填 NONE 以外的值，enet_host_service 才會立刻返回；iterate() 會先看
    // take_woken()，不會把這個沒有 peer 的事件往下處理
    if (host && g_ctrl_wake.intercept(host->receivedData, host->receivedDataLength)) {
      if (event) {
        event->type = ENET_EVENT_TYPE_RECEIVE;
      }
      return 1;
    }
    if (host && host->receivedData && host->receivedDataLength >= 38) { // sizeof(HOLEPUNCH_PACKET)
      uint32_t magic;
      memcpy(&magic, host->receivedData, 4);
      if (magic == HOLEPUNCH_MAGIC) {
        // §PUNCH-RATELIMIT (ultrareview #7)：這裡在任何 session 查詢與驗證之前執行，控制埠
        // 對外開放時任何人都能灌。以前每包都 info log＋回 ACK（無界 log、UDP 反射）。正常
        // 打洞一個 session 只要幾個 SYN／CONFIRM：每秒最多回 20 個 ACK、印 5 行，多的靜默丟。
        // 只在 controlBroadcastThread 上執行，不需要鎖。
        static auto windowStart = std::chrono::steady_clock::now();
        static int repliesInWindow = 0;
        static int logsInWindow = 0;
        static uint64_t suppressed = 0;
        auto nowPunch = std::chrono::steady_clock::now();
        if (nowPunch - windowStart >= std::chrono::seconds(1)) {
          if (suppressed > 0 && logsInWindow < 5) {
            BOOST_LOG(warning) << "[PUNCH] rate limit: suppressed " << suppressed << " hole-punch packet(s)";
          }
          windowStart = nowPunch;
          repliesInWindow = 0;
          logsInWindow = 0;
          suppressed = 0;
        }
        uint8_t type = host->receivedData[5];
        if (type == 0) { // SYN → reply ACK
          if (repliesInWindow >= 20) {
            suppressed++;
            return 1;
          }
          repliesInWindow++;
          // Modify type to ACK and send back（只回固定長度，不反射多出來的資料）
          host->receivedData[5] = 1; // ACK
          ENetBuffer buf;
          buf.data = host->receivedData;
          buf.dataLength = 38;
          // §REVIEW-1213 H27：enet_socket_send 的參數是（socket, 目的位址, 來源位址）。原本把 host 的 bind 位址當目的、
          // client 位址當來源，ACK 永遠回不到 client（Linux 的 IP_PKTINFO 還可能直接失敗），NAT 打洞實質失效。
          // 目的用收到 SYN 的對方位址；來源照 protocol.c 的寫法：wildcard bind 時用這包進來的本機位址，否則交給系統。
          enet_socket_send(host->socket, &host->receivedPeerAddress, host->wildcardBind ? &host->receivedLocalAddress : nullptr, &buf, 1);

          if (logsInWindow++ < 5) {
            auto addr_str = platf::from_sockaddr((sockaddr *)&host->receivedPeerAddress.address);
            BOOST_LOG(info) << "[PUNCH] Received SYN from " << addr_str << ", sent ACK";
          }
        }
        else if (type == 2) { // CONFIRM
          if (logsInWindow++ < 5) {
            auto addr_str = platf::from_sockaddr((sockaddr *)&host->receivedPeerAddress.address);
            BOOST_LOG(info) << "[PUNCH] Received CONFIRM from " << addr_str << " — hole punched!";
          }
          else {
            suppressed++;
          }
        }
        return 1; // Consume packet (don't pass to ENet)
      }
    }
    return 0; // Not a punch packet, let ENet handle it
  }

  /**
   * §F4 2026-09-23：controlBroadcastThread 每輪 enet_host_service 的預設逾時。
   *
   * 沿用上游的 150 ms（原本寫死在 server->iterate(150ms)）。改成每個
   * session 的 control.loopTimeout 成員，預設就是這個值，行為不變；
   * M1 的 VR session 會把自己的 loopTimeout 設成 4 ms，讓 S→C 即時
   * 訊息（haptics 等）與 feedback 佇列的處理延遲壓到一幀以內。
   *
   * §REVIEW-1224 P3-2：Windows 的 ENet 原本用 15.6 ms 一格的時鐘，4 ms 實際約 16 ms，上面那個目的並沒有達到。回饋改成一產生
   * 就叫醒控制迴圈（ctrl_wake.h）；這個逾時只剩 VR 震動的冗餘重送與其他定時工作在用。
   * §REVIEW-1224 P3-5：ENet 的時鐘改成 1 ms 精度之後（win32.c），4 ms 就是 4～5 ms。
   */
  constexpr std::chrono::milliseconds kControlLoopTimeoutDefault {150};

  class control_server_t {
  public:
    int bind(net::af_e address_family, std::uint16_t port) {
      _host = net::host_create(address_family, _addr, port);

      // VipleStream: install hole punch intercept callback
      if (_host) {
        _host->intercept = holePunchIntercept;

        // §REVIEW-1224 P3-2：開不了就照原本的等待跑（回饋晚一點送），不影響串流
        ctrl_wake::token_t token;
        const auto random = crypto::rand(token.size());
        if (random.size() == token.size()) {
          std::copy(random.begin(), random.end(), token.begin());
        }
        if (random.size() != token.size() || !g_ctrl_wake.open(reinterpret_cast<const sockaddr *>(&_host->address.address), token)) {
          BOOST_LOG(warning) << "[VIPLE-CTRL-FB] could not open the local wake-up socket; rumble and lights wait for the control loop"sv;
        }
      }

      return !(bool) _host;
    }

    ~control_server_t() {
      g_ctrl_wake.close();  // 控制執行緒已經結束（end_broadcast 先 join）
    }

    // Get session associated with address.
    // If none are found, try to find a session not yet claimed. (It will be marked by a port of value 0
    // If none of those are found, return nullptr
    session_t *get_session(const net::peer_t peer, uint32_t connect_data);

    // Circular dependency:
    //   iterate refers to session
    //   session refers to broadcast_ctx_t
    //   broadcast_ctx_t refers to control_server_t
    // Therefore, iterate is implemented further down the source file
    void iterate(std::chrono::milliseconds timeout);

    /**
     * @brief Call the handler for a given control stream message.
     * @param type The message type.
     * @param session The session the message was received on.
     * @param payload The payload of the message.
     * @param reinjected `true` if this message is being reprocessed after decryption.
     */
    void call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected);

    void map(uint16_t type, std::function<void(session_t *, const std::string_view &)> cb) {
      _map_type_cb.emplace(type, std::move(cb));
    }

    /**
     * @brief 以 channel 0 + RELIABLE 送出控制訊息（上游原本的行為）。
     *
     * §F4 2026-09-23：改成轉呼叫下面可指定 channel/flags 的 overload，
     * 參數固定 (0, ENET_PACKET_FLAG_RELIABLE)。既有呼叫點（gamepad
     * feedback、HDR mode、termination）全部走這裡，送出行為與舊版相同。
     */
    int send(const std::string_view &payload, net::peer_t peer) {
      return send(payload, peer, 0, ENET_PACKET_FLAG_RELIABLE);
    }

    /**
     * @brief §F4 2026-09-23：可指定 ENet channel 與 packet flags 的控制訊息送出。
     *
     * 為什麼需要：2.0 的 haptics 等 S→C 即時訊息要走 ch 0x07
     * （CTRL_CHANNEL_VR，M1a 由 VipleVr.h 統一定義，這裡不重複定義）＋
     * ENET_PACKET_FLAG_UNSEQUENCED，不能排在 channel 0 reliable 佇列後面
     * 被重傳卡住（head-of-line blocking）。本項只提供介面，不新增任何
     * 實際送出的訊息。
     *
     * channel 上限：server 端 host 以 channelLimit=0 建立（network.cpp
     * host_create），ENet 視為 ENET_PROTOCOL_MAXIMUM_CHANNEL_COUNT（255），
     * 所以 server 本身允許 0x07。實際可用數是連線時與 client 要求值取小
     * 的 peer->channelCount（moonlight-common-c 要求 CTRL_CHANNEL_COUNT=0x30；
     * 較舊或第三方 client 可能更少）。channel ≥ peer->channelCount 時
     * enet_peer_send 會直接失敗，所以比照 client 端 ControlStream.c
     * sendMessageEnet 的慣例退回 channel 0，flags 維持呼叫端指定的值
     * （UNSEQUENCED 封包不走 channel 的序號，退回 channel 0 也不會卡住
     * 該 channel 上的 reliable 訊息）。
     *
     * @param payload 已由 encode_control 處理過的封包內容。
     * @param peer 目標 ENet peer；nullptr 時直接回 -1。
     * @param channel ENet channel ID。
     * @param flags ENetPacketFlag 組合（例如 ENET_PACKET_FLAG_RELIABLE、ENET_PACKET_FLAG_UNSEQUENCED）。
     * @return 0 表示已排入送出佇列；-1 表示失敗（封包已釋放）。
     */
    int send(const std::string_view &payload, net::peer_t peer, std::uint8_t channel, enet_uint32 flags) {
      if (!peer) {
        return -1;
      }

      if (channel >= peer->channelCount) {
        // 只在舊 client 連線時才會發生；前幾次留證據即可，避免高頻訊息刷 log。
        static std::atomic<int> fallbackLogCount {0};
        if (fallbackLogCount.fetch_add(1, std::memory_order_relaxed) < 5) {
          BOOST_LOG(info) << "[VIPLE-CTRL-TX] §F4: channel "sv << (unsigned) channel
                          << " >= peer channelCount "sv << peer->channelCount
                          << ", falling back to channel 0"sv;
        }
        channel = 0;
      }

      auto packet = enet_packet_create(payload.data(), payload.size(), flags);
      if (!packet) {
        return -1;
      }

      if (enet_peer_send(peer, channel, packet)) {
        enet_packet_destroy(packet);

        return -1;
      }

      return 0;
    }

    void flush() {
      enet_host_flush(_host.get());
    }

    // Callbacks
    std::unordered_map<std::uint16_t, std::function<void(session_t *, const std::string_view &)>> _map_type_cb;

    // All active sessions (including those still waiting for a peer to connect)
    sync_util::sync_t<std::vector<session_t *>> _sessions;
    // §REVIEW-1223 R5-1：控制迴圈已經離開，不會再服務新的場次。讀寫都要持有 _sessions 的鎖
    bool _loop_ended = false;

    // ENet peer to session mapping for sessions with a peer connected
    sync_util::sync_t<std::map<net::peer_t, session_t *>> _peer_to_session;

    ENetAddress _addr;
    net::host_t _host;
  };

  struct broadcast_ctx_t {
    message_queue_queue_t message_queue_queue;

    // §CTRL-FLAT-GRACE：單一路徑場次的 client UDP PING 存活時刻（key 是影像 ping payload 或 legacy 的來源位址）。
    // 只有 ping 封包（約 2 個／秒）與場次開始／結束會碰這把鎖，不在每個影像封包上鎖。
    std::mutex udp_ping_mutex;
    std::map<av_session_id_t, udp_alive_t> udp_ping;

    std::thread recv_thread;
    std::thread video_thread;
    std::thread audio_thread;
    std::thread control_thread;

    asio::io_context io_context;

    udp::socket video_sock {io_context};
    udp::socket audio_sock {io_context};

    control_server_t control_server;
  };

#ifdef VIPLE_MPQUIC
  /**
   * §F3 2026-09-23：QUIC recv handler 的 per-session 存活閘門。
   *
   * 為什麼需要：recv handler 在 picoquic IO 執行緒執行，要解參考
   * session_t。§F3 把註冊時機從「video 第一次走 QUIC」提前到
   * 「session 開始／QUIC 連線建立」，註冊來源多了 rtsp 執行緒與 IO
   * 執行緒，不再只是生命週期被 join 綁住的 video 執行緒；而且舊版
   * 「join 時 setRecvHandler({})」只能擋住後續呼叫，擋不住正在 IO
   * 執行緒上跑到一半的那一次（§Q-RECVHANDLER-CLEAR-FIX 的殘餘競態）。
   *
   * 作法：handler 只捕獲這個閘門的 shared_ptr（不捕獲裸 session_t*），
   * 每次執行都在 mtx 內讀 session；join 拆除時取得 mtx 再把 session
   * 清成 nullptr——取得 mtx 本身就保證沒有執行中的 callback，之後即使
   * 有殘留 handler 被呼叫也只會變成 no-op。閘門隨 handler 的 copy 存活，
   * 比 session_t 活得久，不會 use-after-free。
   */
  struct quic_recv_gate_t {
    std::mutex mtx;                 // handler 本體執行期間持有
    session_t *session = nullptr;   // nullptr = session 已拆除；start 寫一次、join 在 mtx 內清除
    asio::ip::address addr;         // RTSP 對端位址；start 寫入後不再變動（IO 執行緒比對用）
    bool f3Logged = false;          // §F3 註冊 log 每條 session 只印一次（quic_f3_mutex 保護）
  };
#endif

  // §CLIENT-CURSOR：「影像裡不畫游標」旗標的擁有者守衛。旗標本身在 globals（擷取端讀），
  // 這裡只記得是哪一場設的；場次物件解構時若還是自己設的就清掉，任何結束路徑漏了都不留殘留旗標。
  static void client_cursor_clear_suppress(void *owner);
  struct client_cursor_suppress_guard_t {
    std::atomic<void *> owner {nullptr};
    ~client_cursor_suppress_guard_t() {
      if (void *o = owner.load(std::memory_order_relaxed)) {
        client_cursor_clear_suppress(o);
      }
    }
  };

  struct session_t: std::enable_shared_from_this<session_t> {  // §BCAST-KEEPALIVE：join 逾時時把擁有權交給廣播閘門
    config_t config;

    safe::mail_t mail;

    std::shared_ptr<input::input_t> input;
    std::shared_ptr<void> vr_focus;  // §VR-FOCUS：PCVR 期間讓遊戲視窗保持前景

    std::thread audioThread;
    std::thread videoThread;

    // §S11-PING-ATOMIC-FIX (review batch 2)：QUIC stream #0 的 0x50 ping
    // handler 在 picoquic ioLoop 執行緒寫入，與 controlBroadcastThread 的
    // 讀寫（ping timeout 檢查 / §Q-SERVER-GRACE 延長）競態。atomic 的
    // operator= 與隱式轉換讓既有呼叫點語法零改動。
    std::atomic<std::chrono::steady_clock::time_point> pingTimeout;
    std::chrono::steady_clock::time_point quicStallNextCheck {};  // §Q-STALL-FALLBACK（只在控制執行緒存取）
    // §CTRL-PING-GRACE（2026-12-06）：控制連線斷了、多連線不可用但 client 的 PING 還在進來時保留場次的計時。只在控制執行緒存取
    ::bcast_guard::ctrl_loss_grace_t ctrlLossGrace;
    // §CTRL-FLAT-GRACE（2026-12-13）：沒有多連線的 2D 場次，控制連線斷掉／ping 逾時時的寬限。只在控制執行緒存取
    ::flat_path::ctrl_grace_t flatCtrlGrace;
    // §CTRL-FLAT-GRACE：client 的影像／音訊 UDP PING 最近時刻（接收執行緒寫、控制執行緒讀）
    udp_alive_t clientUdpPing;
    std::optional<av_session_id_t> clientUdpPingKey;

    safe::shared_t<broadcast_ctx_t>::ptr_t broadcast_ref;

    boost::asio::ip::address localAddress;

    struct {
      std::string ping_payload;

      int lowseq;
      rtp_video::clock_t rtpClock;  // §RTP-MONO（影像送出執行緒）
      udp::endpoint peer;

      std::optional<crypto::cipher::gcm_t> cipher;
      std::uint64_t gcm_iv_counter;

      safe::mail_raw_t::event_t<bool> idr_events;
      safe::mail_raw_t::event_t<std::pair<int64_t, int64_t>> invalidate_ref_frames_events;
      // §FPS-CHANGE（2026-12-14）：場次一建立就持有 mail::fps_change。mail 只用 weak_ptr 記 event，
      // 沒人持有時 raise 完就消失：0x5504 比編碼執行緒早到（Android 補幀失敗退回第 2 層常常就是這樣），要求整個不見。
      safe::mail_raw_t::event_t<int> fps_events;
      // §VIEW-PHASE：場次持有事件，0x5515 比編碼執行緒早到時最新一則留得住（同 fps_events 的理由）
      safe::mail_raw_t::event_t<view_phase::report_t> view_phase_events;

      std::unique_ptr<platf::deinit_t> qos;

      // VipleStream: adaptive FEC based on client loss reports
      std::atomic<int> adaptiveFecPercentage{0};  // 0 = use config default
      std::chrono::steady_clock::time_point lastLossTime;
      int zeroLossStreak{0};
      ::vr::multilink::phantom_loss_t phantomLoss;  // §ML-PHANTOM-LOSS（abrMutex）
      std::array<::vr::multilink::local_drop_t, ::vr::multilink::kMaxLinks> phantomLocalDrop;
      std::chrono::steady_clock::time_point phantomLossLog;
      std::chrono::steady_clock::time_point lastFecDecayTime{};  // 2D：上一次回降（握 abrMutex；規則見 desktop_fec.h）

      // VipleStream: adaptive bitrate (AIMD) based on client loss reports
      // §ABR-RAMP v1.5.218：target / applied 分離。
      // adaptiveBitrateKbps = 已套用到 encoder 的值（video.cpp 讀這個）；
      // targetBitrateKbps   = AIMD 追蹤的目標（無 hysteresis，回升累積用）。
      // 舊版單一值 + 10% hysteresis 會讓 +5%max 的回升在 current > 50%max
      // 時永遠過不了門檻 → bitrate 卡在半山腰回不去。
      std::atomic<int> adaptiveBitrateKbps{0};  // 0 = use configured bitrate
      std::atomic<int> targetBitrateKbps{0};    // 0 = uninitialized
      int configuredBitrateKbps{0};             // original client-requested bitrate
      int bitrateZeroLossStreak{0};
      bool autoAdjustBitrate{true};
      // §NVENC-FF-RAMP：上一次送出 bitrate_change 事件的時刻（不論哪一條路送的、升或降；預設值＝這一場還沒送過）。
      // 握 abrMutex，一律經 abr_mark_bitrate_event 寫。改碼率會強制 IDR 的編碼器（Linux 的 FFmpeg *_nvenc）用它把平面場次的
      // 回升合併成較少次（規則在 nvenc_ff_ramp_policy.h）；abrRampHeldLogAt＝「這一輪沒送」那一行 log 的限流
      std::chrono::steady_clock::time_point abrRateEventAt{};
      std::chrono::steady_clock::time_point abrRampHeldLogAt{};

      // VipleStream §ABR: accumulated FEC loss stats from SS_FRAME_FEC_PTYPE
      std::atomic<int> fecLossAccum{0};
      std::atomic<int> fecFrameAccum{0};
      // §RELAY-WS-RATE：經 relay 的 WebSocket 時的碼率控制（規則在 relay_tunnel_rate.h）。到 relayLogBytes 為止都握 abrMutex；
      // relayVideoBytes 與 relayPicture* 影像執行緒寫、控制執行緒讀；relayFec（fec_e）反過來
      relay_tunnel_rate::controller_t relayRate;
      std::shared_ptr<void> relayRateEvent;  // 持有碼率事件：編碼執行緒訂閱之前，沒人持有的事件會連同值一起消失
      std::shared_ptr<void> browserRateEvent;  // §BROWSER：同上（set_browser_bitrate）
      int browserFps {0};  // §BROWSER：閘道要求過的張數；0＝沒有，照這一場的（abrMutex）
      std::chrono::steady_clock::time_point relayTickAt {};
      std::chrono::steady_clock::time_point relayLogAt {};
      std::uint64_t relayLogBytes {0};
      net::peer_t relayPeer {nullptr};  // 只在控制執行緒存取：用來看控制連線有沒有換過
      std::atomic<std::uint64_t> relayVideoBytes {0};
      std::atomic<std::uint64_t> relayPictureBytes {0};  // 其中有新畫面的幀（不含 §ENC-DUP 的重複幀）
      std::atomic<std::uint64_t> relayPictureFrames {0};
      std::atomic<int> relayFec {0};

      // §FRZ-GAP-CLAMP 2026-07-17：同窗口實際送出的 video shard 數。
      // client 的 §FRZ-GAP-FEC synthetic status 在 RTP 佇列重置後可能
      // 虛報數萬 missing（07-17 事故：watchdog reset → frameNumber=1
      // → gap clamp 4096 × shards）。任何窗口的真實丟失不可能超過
      // 實發量，排空時以此為 count 上限。與 fecLossAccum 同步歸零。
      std::atomic<int> videoShardsSentAccum{0};
      std::chrono::steady_clock::time_point fecAccumStart{std::chrono::steady_clock::now()};
      // §VR-LINK-REPAIR：補包救回來的缺包數（下一次 run_abr_aimd 取走）。不進 fecLossAccum，見 kVrAbrRepairHoldPct
      std::atomic<int> vrRepairAccum{0};
      // §VR-ABR-WAN-HITCH：要等補包（一輪算一次）或救不回（一筆 LOSS 回報算一次）的幀數，下一次 run_abr_aimd 取走；
      // vrHitchAt＝上一次取走的時刻（握 abrMutex）
      std::atomic<int> vrHitchAccum{0};
      std::chrono::steady_clock::time_point vrHitchAt{};
      // 第三輪審查 C07／C08：vrRepairAccum 上一次取走的時刻（補包比例的分母＝實際經過時間）。握 abrMutex
      ::vr::abr::repair_window_t vrRepairWin;
      // §ABR-ADAPT（第 2 期）：每幀送完的時間（server 單調時鐘 µs）與送出的位元組（影像＋FEC）。videoBroadcastThread 寫、
      // control 執行緒讀 client 的 FRAME_FEEDBACK 時對照，算單向延遲（相對值）與實際送達速率。只有 VR session 會寫。
      // §VIPLE-VR-LAT10：擴充記錄各階段時間戳（server steady µs），供幀延遲分解統計使用。
      struct abr_tx_slot_t {
        std::atomic<uint32_t> frame {0xFFFFFFFFu};
        std::atomic<int64_t> us {0};
        std::atomic<int64_t> present_us {0};
        std::atomic<int64_t> enc_start_us {0};
        std::atomic<int64_t> enc_end_us {0};
        std::atomic<int64_t> first_send_us {0};
        std::atomic<int64_t> last_send_us {0};
      };
      std::array<abr_tx_slot_t, 2048> abrTx {};  // 120 fps 約 17 s：數秒級的排隊延遲也對得上
      std::atomic<uint64_t> abrTxBytes {0};
      // §ABR-ADAPT：session 開始時發的「起始碼率」事件。mail 的事件只用 weak_ptr 掛著，沒人持有就連同值一起消失
      // （2026-11-04 實測：編碼器前 12 s 以上限 150 Mbps 在送）——在這裡持有到編碼執行緒自己訂閱為止
      std::shared_ptr<void> vrStartBitrateEvent;
      // 以下握 abrMutex（control 執行緒）
      bool abrRxHave = false;
      uint32_t abrRxPrevLo = 0;      ///< client 時間（µs）低 32 位元的上一筆，用來展開繞回
      int64_t abrRxHi = 0;           ///< 展開後的高位（每繞回一次 +2^32）
      bool abrOwdHave = false;
      int64_t abrOwdOffsetUs = 0;    ///< 第一筆的 client−server 時間差（之後只看相對變化）
      uint64_t abrRxBytesWin = 0;    ///< 這個速率視窗 client 回報收到的位元組
      uint64_t abrTxBytesWinStart = 0;
      std::chrono::steady_clock::time_point abrRateWinStart {};
      uint32_t abrFbLastFrame = 0;   ///< §VR-ABR-WAN：收包報告涵蓋到哪一幀（0＝還沒有）
      int abrFbFramesExpected = 0;   ///< §VR-ABR-WAN：這個速率視窗應該有報告的幀數／實際有報告的幀數
      int abrFbFramesGot = 0;
      int abrFeedbackRecs = 0;       ///< 10 s 統計：收到幾筆幀紀錄
      int abrFeedbackMiss = 0;       ///< 10 s 統計：對不到送出紀錄的幀
      std::chrono::steady_clock::time_point vrRepairHoldLog{};  // 「補包量大、暫停回升」的 log 節流（握 abrMutex）
      // §VR-REPAIR-RTT（量測）：client 回報的 FEC status 這 10 秒的分類（握 abrMutex；vr_control_tick 印出並歸零）。
      // 只記帳，位元率與 FEC 的調整不看它
      ::vr::fecspread::status_stats_t vrFecStat;
      // 量測：FEC 高於基準的這段期間，多送的 parity 有沒有用到（握 abrMutex；規則見 vr_fec_spread.h 的 episode_t）
      ::vr::fecspread::episode_t vrFecEpisode;

      // §ABR-RAMP-TICK：periodic ping 驅動的零丟包 tick 節流（500ms 一輪）。
      // client 只在有 missing 時送 FEC status，零丟包輪由 ping handler 合成。
      std::chrono::steady_clock::time_point lastAbrPingTick{};
      // 上次收到 FEC status 的時刻（ENet 或 QUIC）。ping tick 以此判斷
      // 「FEC 回報是否活躍」：>600ms 無 status = 上個窗口零 missing。
      std::chrono::steady_clock::time_point lastFecStatusTime{};

      // §S11-ABR-LOCK-FIX (review batch 2)：ABR / adaptive-FEC 狀態鎖。
      // QUIC recv handler 在 picoquic ioLoop 執行緒跑 FEC 調整 +
      // run_abr_aimd，與 controlBroadcastThread 的 loss-stats /
      // SS_FRAME_FEC / ping-tick 併發——zeroLossStreak、lastLossTime、
      // fecAccumStart、lastFecStatusTime、bitrateZeroLossStreak 與
      // target/applied 的 check-then-act 全是 data race。所有 AIMD / FEC
      // 入口一律先取這把鎖（run_abr_aimd 由呼叫者持鎖呼叫）。
      std::mutex abrMutex;

      // §Q-ABR-FLOOR-ESCAPE 2026-07-02 (Fix C)：ABR 低檔困死偵測狀態。
      // 2026-07-01 事故：VPN 路徑持續 loss → AIMD cut/hold 平衡點
      // ~11Mbps（31% of max，注意不是 floor）釘死 90 分鐘。持續 loss
      // 是「路徑品質問題」不是壅塞，永遠餓死位元率沒有意義——target
      // 貼著 low band（max(floor, 35% max)）≥30s 且期間 ≥20 輪有 loss
      // → 請求 MP-QUIC 層重評估路徑（§Q-STICKY-ESCAPE），每 30s 至多
      // 一發。abrMutex 保護。
      std::chrono::steady_clock::time_point abrLowSince{};
      std::chrono::steady_clock::time_point abrLastFloorSignal{};
      int abrLowLossRounds{0};

      // §ABR-DELAY 2026-08-27：delay-based 壅塞偵測（bufferbloat）。
      //
      // 為什麼需要：AIMD 只看丟包，而 bufferbloat 的特徵正是「先塞爆
      // 延遲、很久以後才丟包」。2026-08-27 事故實測（client log
      // VipleStream-1787406642.log 場次 #3，走 CloudflareWARP）：控制通道
      // RTT 從常態 40-50ms 一路衝到 2827→4194ms，而丟包率只有 0.12%。
      // 對 AIMD 來說那是「零丟包」→ ping-tick 持續 +5% 回升 → 等於在
      // 管線已經積壓 4 秒的情況下繼續加碼，主動把情況弄得更糟。
      // 同期 §FRZ-WATCHDOG 連 5 次 reset+IDR 全無效（IDR 是最大的幀，
      // 塞住時再要一張只會加重壅塞）。
      //
      // 基線用「兩段式視窗最小值」而不是 ENet 自己的 lowestRoundTripTime：
      // ENet 每個 throttle interval（預設 5s）會把 lowest 重置成當前 RTT，
      // 持續壅塞下基線會跟著漲、膨脹比失效（classic min-RTT 污染問題）。
      // 兩段各 30s 輪換、取 min(cur, prev) → 基線至少涵蓋 30s，
      // 又不會被短期壅塞永久污染。
      //
      // 取樣只在 ENet 的 IDX_PERIODIC_PING handler（controlBroadcastThread）
      // 進行——peer 由 ENet 執行緒管理，斷線後指標會失效，不可從
      // QUIC ioLoop 執行緒碰。run_abr_aimd 只讀這裡存下來的數值。
      uint32_t abrRttLastMs{0};        // 最近取樣值（log / 判定用）
      uint32_t abrRttMinCurMs{0};      // 本視窗最小
      uint32_t abrRttMinPrevMs{0};     // 上一視窗最小
      std::chrono::steady_clock::time_point abrRttWindowStart{};
      int abrRttCongestedRounds{0};    // 連續判定壅塞的輪數
      // §ABR-ADAPT（2D）：自適應延遲趨勢（同 VR 控制器用的估計器）；abr_sample_rtt 餵、run_abr_aimd 讀（都握 abrMutex）。
      // 桌面 session 用它取代固定門檻（2 倍且 +50 ms）的壅塞判斷；VR 有自己的（在 vrAbrFast 裡）
      ::vr::abr::delay_trend_t abrTrend;
      std::chrono::steady_clock::time_point abrRttLastCutTime{};
      // §ABR-DELAY heartbeat：健康路徑下 rttCongested 永遠是 false、
      // 一行都不會印，導致「正確地沒觸發」與「程式根本沒跑到這裡」
      // 在 log 上完全無法區分（2026-08-27 驗測實際踩到：收了整份
      // server log 也無從判斷取樣路徑是否活著）。沿用 §LOGHYG-A4
      // DEC-DEPTH 的做法，安靜時每 60 秒印一次存活確認。
      std::chrono::steady_clock::time_point abrRttLastHeartbeat{};
      bool abrRttSampled{false};       // 是否已取得過任何 RTT 樣本（0 也算）
      // §P2（審查 11-20）：最近一次取樣的時刻（abr_sample_rtt 寫，握 abrMutex）。2D 的 run_abr_aimd 用它判斷樣本新不新：
      // ENet 的 ping 停了但 peer 還沒逾時的那段，abrRttLastMs 凍結在壅塞時的高值，不可以拿來當成「現在還在塞」。
      std::chrono::steady_clock::time_point abrRttSampleAt{};
      // §ABR-TAKEOVER-HOLD（2026-11-22）：控制連線被同一個 client 換路接手時，舊 peer 的 RTT 不能再拿來判斷，
      // 但壅塞本身還在。作廢前有樣本才把這三個設起來（握 abrMutex，和 abrRttSampled 一樣）：2D 在新連線的第一筆
      // RTT 之前沿用壅塞等級，最長 rtt_hold_window(作廢前的 RTT)。真的斷線會清掉旗標，避免沒有連線時還維持舊等級。
      bool abrRttTakeover{false};
      std::chrono::steady_clock::time_point abrRttTakeoverAt{};
      uint32_t abrRttTakeoverLastMs{0};
      bool abrRttWindowRolled{false};  // 兩段視窗是否已輪換過一次
      // §P2（2026-11-20）：2D 的壅塞等級、分級降幅、緊急降碼冷卻、塞車點記憶（規則見 abr_congestion.h）。
      // 握 abrMutex：run_abr_aimd（ENet control 執行緒或 picoquic IO 執行緒）每輪更新，
      // abr_on_idr_request（同樣兩條執行緒）在收到 client 的 IDR 請求時讀寫。VR session 不碰。
      ::abr_cong::congestion_t abrCong;
      ::abr_cong::stale_loss_dedup_t abrStaleDedup;  // §ABR-STALE-ONCE；握 abrMutex
      ::abr_cong::delivered_cut_t abrDeliveredCut;  // §ABR-DELIVERED；握 abrMutex
      // §DESK-LOSSRATE-TRIAL（2026-12-24）：2D 延遲沒升的重度掉包先分塞車或線路自己的隨機掉包（規則在 abr_congestion.h）。
      // 握 abrMutex：run_abr_aimd 每輪更新。VR 完全不碰。
      ::abr_cong::desk_loss_trial_t abrDeskLoss;
      std::chrono::steady_clock::time_point abrDeskLossLogAt{};  // 「已知線路掉包、這次不降」log 限頻（握 abrMutex）
      // §DESK-LOSSRATE-TRIAL：換路結算：試驗自己造成的尾段降碼先不記 flatPace 天花板，確認塞車才補記一次
      int abrDeskTailCutKbps = 0;  // 0＝這次試驗沒有尾段降碼（握 abrMutex）
      // §DESK-LOSSRATE-TRIAL D1-1：換網路的世代（ctl 的位址確認／接手時加一；握 abrMutex 讀）
      std::atomic<std::uint64_t> abrDeskPathEvents {0};
      // §PACE-2D：尾段遺失的判斷與自動分散送出（平面場次）。flatPace 與記 log 的時刻由 abrMutex 保護，flatPaceTx 給送影像的執行緒
      ::flat_pace::auto_t flatPace;
      ::flat_pace::shared_t flatPaceTx;
      std::chrono::steady_clock::time_point flatPaceLogAt {};
      // §PACE-2D 開場：這一場還沒送出第一張影像（只在送影像執行緒讀寫）；用過一次就 false
      bool openingFirstFrame {true};
      int abrIdrReq{0};  // 上一輪 ABR 之後收到幾次 client 的 IDR 請求（只給 log 用；握 abrMutex）

      // §ABR-LOCAL：2D 多連線送出端自己的降碼訊號（規則在 abr_local.h，逐條連線的基準也在那裡）。
      // 只在 !vr && vrLinks 時由控制迴圈更新。abrLocal、pending、回報時刻握 abrMutex。
      ::abr_local::local_signal_t abrLocal;
      bool abrLocalCutPending = false;
      ::abr_local::local_out_t abrLocalCutOut {};
      long long abrLocalFeedbackAgeMs = -1;  // 觸發這一刀時 client 回報的年齡（ms）；−1＝這一場還沒收過
      std::chrono::steady_clock::time_point abrClientFeedbackAt {};
      bool abrClientFeedbackSeen = false;
      // §BCAST-GUARD（2026-12-06）：影像執行緒在單一路徑上的送出卡住（本機出口反壓）。影像執行緒寫、控制迴圈讀：
      // bcastSendSinceUs＝目前這一次阻塞送出的開始時刻（steady µs；0＝沒有在送），控制迴圈看得到「正在卡」；
      // bcastStallMs＝送完才知道的卡住長度（取最大值，控制迴圈 exchange 取走）。兩者都交給 abr_local_tick 當送出端飽和
      std::atomic<long long> bcastSendSinceUs {0};
      std::atomic<long long> bcastStallMs {0};
      // §ABR-RTT-GUARD（2026-12-13）：最近一次路徑出問題（本機送出卡住或大量丟包）的時刻；握 abrMutex。控制迴圈在
      // abr_local_tick 看到 bcastStallMs、run_abr_aimd 看到大量丟包回報時寫：這段時間內的 ENet RTT 可能只是遲到的舊 ACK。
      std::chrono::steady_clock::time_point abrPathTroubleAt{};
      ::flat_path::rtt_guard_t abrRttGuard;  // 遲到 ACK 防護狀態（握 abrMutex；規則在 flat_path_guard.h）
      bool abrRttGuardLogged{false};  // 這一輪 IGNORE 的 log 是否已印（握 abrMutex）

      // §VR-ABR-OUTAGE（2026-10-04）：VR 斷訊事件（斷訊前的位元率，恢復後直接拉回）。abrMutex 保護。
      vr::abr::outage_state_t vrOutage;
      // §VR-ABR-FAST（2026-10-30）：VR 反應式快速降碼率控制器。abrMutex 保護。
      std::unique_ptr<vr::abr::fast_controller_t> vrAbrFast;
      // §VR-LINKCAP（2026-12-13）：單連線碼率上限（只看實測品質）。vrLinkCapCuts＝上一次判斷時控制器的降碼次數。abrMutex 保護
      ::vr::linkcap::policy_t vrLinkCap;
      int vrLinkCapCuts{0};
      int vrLinkCapRandom{0};  // 上一次判斷時控制器的 random loss 計數
      // §VR-RADIO-BUDGET-1214：同一顆無線電兩條都送時兩條合計的線上預算（規則在 vr/vr_radio_budget.h）。abrMutex 保護
      ::vr::radiobudget::policy_t vrRadioBudget;
      vr::abr::wan_fec_t vrWanFec;  // §VR-FEC-WAN：外地線路的 FEC 回降（握 abrMutex）
      // §VIPLE-VR-LAT10：PCVR 每幀延遲分解統計向量（握 abrMutex 保護）
      std::vector<double> latPresentToEnc;
      std::vector<double> latEnc;
      std::vector<double> latEncToSend;
      std::vector<double> latSend;
      std::vector<double> latOneway;
      std::vector<double> latHost;
      std::vector<double> latToClient;
      std::vector<double> latKB;  ///< 每幀實際收到的大小（KB，含 FEC）：看單向延遲的尖峰是不是大畫面造成的
      // §PERF-1113（審查 05 第 8 項）：多連線時「入列完成 → 幀尾真正交給系統送出」的時間（送出執行緒的佇列＋逐包送出）；
      // latWireFrames＝其中查得到實際送出時刻的幀數（查不到的幀，send／oneway／host 仍用入列時刻）
      std::vector<double> latTxQueue;
      int latWireFrames {0};
      int latMatchedFrames {0};
      std::chrono::steady_clock::time_point latLastLog {};
      // §HOST-STALL（2026-12-24）：逐幀各階段時間點的固定環狀緩衝與停頓判定（規則在 host_stall.h）。
      // 編碼執行緒寫、廣播執行緒讀；不配置記憶體、不加鎖、熱路徑不格式化字串
      host_stall::recorder_t hostStall;
    } video;

    struct {
      crypto::cipher::cbc_t cipher;
      std::string ping_payload;

      std::uint16_t sequenceNumber;
      // avRiKeyId == util::endian::big(First (sizeof(avRiKeyId)) bytes of launch_session->iv)
      std::uint32_t avRiKeyId;
      std::uint32_t timestamp;
      udp::endpoint peer;

      util::buffer_t<char> shards;
      util::buffer_t<uint8_t *> shards_p;

      audio_fec_packet_t fec_packet;
      // §AUDIO-FEC-DELAY：協商成功時，這一組的兩個同位包先複製到這裡，各自等下一組第
      // audio_fec_delay_follow_index() 個資料包送出之後再送（shards_p 會被下一組覆寫，
      // 所以內容與 fec 標頭都要自己存）。只在 audioBroadcastThread 讀寫；固定大小，
      // 熱路徑不配置記憶體，場次結束還沒送也不影響（緩衝大小同 alloc 的 max_block_size）。
      struct {
        bool pending[RTPA_FEC_SHARDS] {};
        std::uint16_t baseSequenceNumber {0};
        std::size_t bytes {0};
        audio_fec_packet_t packet[RTPA_FEC_SHARDS];
        std::array<std::uint8_t, crypto::cipher::round_to_pkcs7_padded(2048)> data[RTPA_FEC_SHARDS];
      } fecDelay;
      bool fecDelayLogged {false};  // §AUDIO-FEC-DELAY：每場音訊只印一次開始行
      std::unique_ptr<platf::deinit_t> qos;

      // §AUDIO-PORT-LEARN (ultrareview #7)：§Q-REMOTE Fix R.1 略過 recv_ping 時 peer.port()
      // 一直是 0；背景執行緒稍後從 client 的 UDP ping 學到的 port 放這裡，QUIC 中途消失、
      // 退回 UDP 時才送得到（以前整場送往 port 0）。
      std::atomic<uint16_t> learnedPort {0};
      // §AUDIO-HOLD（2026-12-06）：只在 audioBroadcastThread 存取（規則同影像的 §BCAST-GUARD，bcast_guard.h）。
      // 平面多連線短暫不可用時不退回單一路徑，改送最近有 PING 的連線
      bcast_guard::links_hold_t linksHold;
      // §K.5 diag：每場一份（同影像的 k5VideoLog）。只在 audioBroadcastThread 存取
      send_deadline::state_log_t k5Log;
      // §LOGFIX-1215 LD-038／LD-007：送出端的去向計數（audioBroadcastThread 寫、control 執行緒讀，放進音訊心跳 0x5512）。
      // 單位是 datagram（資料封包與 FEC 封包各算一個）。以前「QUIC 拒收」與「不知道 client 連接埠」兩種丟包
      // 既不計數也不留 log，主機有聲音、client 卻整場收不到時兩端都看不出來。
      struct {
        std::atomic<std::uint32_t> encoded {0};
        std::atomic<std::uint32_t> toQuic {0};
        std::atomic<std::uint32_t> quicRefused {0};
        std::atomic<std::uint32_t> udp {0};
        std::atomic<std::uint32_t> dropped {0};
        std::atomic<std::uint16_t> lastSeq {0};
        std::atomic<bool> viaQuic {false};
      } tx;
      audio_hb::drop_log_t dropLog;  // 只在 audioBroadcastThread 存取
      bool quicViaVideoPeer {false};  // 只在 audioBroadcastThread 存取：音訊位址查不到 QUIC 連線，改用影像位址查到的那一條
      // 擷取執行緒的存活狀態（audio::capture 寫、control 執行緒讀）
      std::shared_ptr<audio::capture_stats_t> captureStats {std::make_shared<audio::capture_stats_t>()};
#ifdef VIPLE_MPQUIC
      // §AUDIO-QUIC-CACHE (ultrareview #7)：getSession 的結果快取 100 ms（只有音訊廣播
      // 執行緒讀寫）。以前每個音訊封包（~200/s）都去拿 listener 的 session map 鎖。
      std::shared_ptr<quic_server::QuicSession> quicCache;
      std::chrono::steady_clock::time_point quicCacheAt {};
#endif
    } audio;

    struct {
      crypto::cipher::gcm_t cipher;
      crypto::aes_t legacy_input_enc_iv;  // Only used when the client doesn't support full control stream encryption
      crypto::aes_t incoming_iv;
      crypto::aes_t outgoing_iv;

      std::uint32_t connect_data;  // Used for new clients with ML_FF_SESSION_ID_V1
      std::string expected_peer_address;  // Only used for legacy clients without ML_FF_SESSION_ID_V1
      // §CTRL-FLAT-GRACE：這一場的控制連線曾經連上過（用來區分「開場還沒連上」與「連上後又斷掉」）。只在控制執行緒存取
      bool was_connected {false};
      // §REVIEW-1223 R5-1：App 結束的處理（ctrl_app_exit.h）。都只在 controlBroadcastThread 上碰
      std::uint64_t seen_pass {0};  // 最後一次被控制迴圈掃到的輪次
      bool term_notified {false};  // 已經送過「正常結束」的通知
      std::chrono::steady_clock::time_point term_notified_at {};

      net::peer_t peer;
      std::uint32_t seq;

      platf::feedback_queue_t feedback_queue;
      safe::mail_raw_t::event_t<video::hdr_info_t> hdr_queue;
      safe::mail_raw_t::queue_t<int> audio_status_queue;  // §AUD-MON（audio::status_e）
      safe::mail_raw_t::event_t<cap_verdict::status_t> capture_status_event;  // §SRV-LIMIT（只留最新一筆）
      int capture_status_logged = -1;  // §SRV-LIMIT：上一次印 log 的判定（control 執行緒專用）
      // §BROWSER-CURSOR：只有瀏覽器閘道那一場有。start() 在 session 進控制迴圈之前建好，跟 session 一起結束
      std::unique_ptr<cursor_visibility::watch_t> cursor_watch;
      // §CLIENT-CURSOR：只有協商成功的場次有（start() 建好，跟 session 一起結束）
      std::unique_ptr<client_cursor::watch_t> client_cursor_watch;
      std::atomic<bool> client_cursor_started {false};       // 已印 started（結束時 exchange 掉，只印一次 ended）
      std::atomic<bool> client_cursor_end_logged {false};    // ended 已印
      std::atomic<bool> client_cursor_no_draw {false};       // 最近一次 0x5517 是否為 1（還沒收到是 false）
      std::atomic<int> client_cursor_effective {static_cast<int>(client_cursor::state_e::unknown)};  // 最新有效狀態（handler 讀）
      // 下面六個控制執行緒專用（sender 的讀寫也只在這條執行緒，0x5517 旗標每圈同步過去）
      client_cursor::sender_t client_cursor_sender;
      std::optional<client_cursor::state_e> client_cursor_last_effective;
      unsigned client_cursor_switches = 0;
      std::chrono::steady_clock::time_point client_cursor_switch_log_at {};
      // §BROWSER-CURSOR：下面三個控制執行緒專用
      std::optional<cursor_visibility::state_e> cursor_sent;
      std::chrono::steady_clock::time_point cursor_log_at {};
      unsigned cursor_changes = 0;
      // §LOGFIX-1215 LD-038／LD-007：音訊心跳（0x5512）的送出時刻與 log 節流（control 執行緒專用）
      std::chrono::steady_clock::time_point audio_hb_at {};
      std::chrono::steady_clock::time_point audio_hb_log_at {};
      bool audio_hb_started {false};

      // §S11-DECRYPT-LOCK-FIX (review batch 2)：control 解密狀態鎖。
      // cipher（EVP ctx）與 incoming_iv 由 controlBroadcastThread（ENet）
      // 與 picoquic ioLoop 執行緒（§Q-INPUT-QUIC-FALLBACK 經
      // control_server.call 重入 IDX_ENCRYPTED handler）共用——併發解密
      // 會撕裂 IV / EVP 內部狀態 → 'Failed to verify tag' →
      // session::stop() 誤殺整條串流。
      std::mutex decryptMutex;
      // §CTRL-REPLAY（R022）：解密成功過的 seq（規則與重現順序在 control_replay_window.h）。每場一份、整場不重設：
      // client 的 seq 跨 ENet 重連與 QUIC 接著數。兩個都由 decryptMutex 保護
      ::ctrl_replay::window_t replayWindow;
      ::ctrl_replay::drop_log_t replayLog;
      // §CTRL-BADTAG-BUDGET：控制訊息解密失敗額度（規則在 ctrl_bad_tag.h），由 decryptMutex 保護
      ::ctrl_bad_tag::budget_t badTagBudget;

      // §Q-DUP-INPUT：協商了輸入去重（config.quicDupInput）時，IDX_ENCRYPTED handler 在認證成功後
      // 經 dupInputFilter 分派（規則在 input_dup_filter.h）。filter 的 seq 只能在解密成功後記下：
      // 本來就有的 §CTRL-REPLAY 視窗先擋重播（V2），filter 補非 V2 的副本與重排。
      // 全部由 dupInputMutex 保護；admit 決定後必須在同一把鎖內依序執行，否則兩個執行緒會倒過順序。
      // dupInputOnLogged／dupInputLogAt 只在 controlBroadcastThread 的 tick 用，不必進鎖。
      struct dup_input_pending_t {
        std::vector<std::uint8_t> plaintext;
        bool via_quic = false;
      };
      std::atomic<bool> dupPingPending {false};  // §Q-DUP-INPUT：ping 從 QUIC 先到，RTT 取樣留給控制執行緒補
      std::mutex dupInputMutex;
      ::input_dup::filter_t dupInputFilter;
      std::map<std::uint32_t, dup_input_pending_t> dupInputPending;
      bool dupInputOnLogged {false};
      std::chrono::steady_clock::time_point dupInputLogAt {};

      // §F4 2026-09-23：這個 session 要求的控制迴圈逾時
      // （controlBroadcastThread 每輪 enet_host_service 的等待上限）。
      // 預設 kControlLoopTimeoutDefault（150 ms，與舊版寫死的值相同）；
      // M1 的 VR session 會設成 4 ms。控制迴圈由所有 session 共用，
      // 實際逾時取存活 session 的最小值（見 controlBroadcastThread）。
      // atomic：由 controlBroadcastThread 讀，M1 可能從其他執行緒寫。
      std::atomic<std::chrono::milliseconds> loopTimeout {kControlLoopTimeoutDefault};
    } control;

    // §TS-PATH：這次監看的代號（on_session_start 的回傳）。0＝沒有監看。
    // stop 只拿這個代號去停，已經不是目前那一次就不動。
    std::uint64_t tsPathGen = 0;
    std::uint64_t tsPathUpgradesSeen = 0;  // §ABR-PATH-UPGRADE：上次看到的「中繼 → 直連」次數
    ts_relay_rate::tracker_t tsRelayRate;  // §TS-RELAY-RATE：中繼期間壓低碼率的記帳（video.abrMutex 底下讀寫）
    // §VR-PACE-AB（vr_pace_ab_s）：同一場內輪流開關攤開送的下一個切換時刻與目前狀態（只在控制執行緒的 10 秒統計裡讀寫）
    std::chrono::steady_clock::time_point paceAbNext {};
    bool paceAbOn = true;
    // §VR-PACE-AUTO：攤開送的自動開關（vr_pace_spread_pct = auto；只在控制執行緒的 10 秒統計裡讀寫）
    ::vr::pace::auto_t paceAuto;
    uint32_t paceResendRequests = 0;  ///< 這個 10 秒視窗收到幾份補包請求

    std::uint32_t launch_session_id;

    // VipleStream: NAT-traversal relay tunnel. When the client cannot
    // reach us on direct UDP (even after hole-punching), the streaming
    // datagram plane is carried over the relay via this object.
    // Remains null when `udp_tunnel_mode == "direct"` or allocation
    // fails — the direct UDP sockets are used as before in that case.
    // §REVIEW-1103：relay 執行緒（flow 通知回呼）寫、broadcast 執行緒每幀讀，原本無鎖指派同一個
    // shared_ptr＝資料競態。一律經 get_tunnel()／tunnel_mtx 存取，用的人先複製一份再用。
    std::shared_ptr<tunnel_session::TunnelSession> tunnel;
    std::mutex tunnel_mtx;
    std::shared_ptr<tunnel_session::TunnelSession> get_tunnel() {
      std::lock_guard<std::mutex> lk(tunnel_mtx);
      return tunnel;
    }
    // §REVIEW-1103：relay flow 通知回呼的存活閘門。回呼持鎖執行、session 結束時持鎖把 alive 設 false，
    // 這樣拆除會等執行中的回呼做完，之後殘留的回呼也不會再碰已解構的 session。
    struct tunnel_notify_gate_t {
      std::mutex m;
      bool alive = true;
    };
    std::shared_ptr<tunnel_notify_gate_t> tunnel_notify_gate;
    std::string remote_uuid;  ///< Peer UUID, used to allocate a tunnel flow.
    // 這一場宣告會用來開中繼隧道的 peer UUID（TCP／UDP 共用清單）。舊 client 沒宣告時 declared=false。
    bool relay_peer_declared = false;
    bool relay_peer_valid = true;
    std::vector<std::string> relay_peer_uuids;

    // §M01-D 2026-09-23：建立這條 session 的 client 身分（TLS 憑證 UUID，
    // 由 launch_session 複製；空 = 未知，例如 relay 的 HTTP 路徑）。alloc
    // 寫一次後不再變動。rtsp.cpp 的 clear_for_client 以它挑出「同一 client
    // 殘留的舊 session」。
    std::string client_cert_uuid;

    // §STREAM-ID：launch session 複製過來。空字串印成 id=-。
    // 開始時刻在放進控制迴圈之前寫好；控制執行緒只讀編號、只推進下一次心跳。
    std::string viple_stream_id;
    std::atomic<bool> viple_stream_logged {false};
    std::chrono::steady_clock::time_point viple_stream_started {};
    std::chrono::steady_clock::time_point viple_stream_next_alive {};

    // §M01-D：被同一 client 的新 /resume、/launch 取代（rtsp.cpp 在 stop
    // 之前標記）。join 拆除時若為 true，就把這條 session 擁有的 QUIC 連線
    // 從 listener map 退役（見 quic_f3_on_session_end）。
    std::atomic<bool> superseded {false};
    // 場次還在 start() 裡就收到結束（/cancel、接管）：session::request_stop 設定，start() 標成 RUNNING 之後補查
    std::atomic<bool> stopRequested {false};
    // start() 失敗、正在收尾。這段期間 session::state() 對外仍回 STOPPED（還沒啟動）：清理端看到 STOPPING 會去 join，
    // 跟回滾搶同一條執行緒（重複 join 會讓行程結束）。
    std::atomic<bool> startRollback {false};

    safe::mail_raw_t::event_t<bool> shutdown_event;
    safe::signal_t controlEnd;

    // §CLIENT-CURSOR：這一場有沒有設定「影像裡不畫游標」全域旗標（場次解構時兜底清掉，見 guard 定義）。
    client_cursor_suppress_guard_t client_cursor_guard;

    std::atomic<session::state_e> state;

#ifdef VIPLE_MPQUIC
    // §F3：QUIC recv handler 存活閘門（session::start 建立，join 拆除）。
    std::shared_ptr<quic_recv_gate_t> quicRecvGate;
#endif

    // ── VipleStream 2.0 §VR（M1a）──
    // 協商過 VR 的 session 才有值（alloc 時由 launch_session 建立，之後不再變動）；
    // nullptr = 一般 session，所有 VR 分支都不會進去（不變式 5）。
    std::shared_ptr<::vr::session_state_t> vr;

    // LOSS → encoder 開一波 intra refresh（mail::vr_refresh，值 = wave 長度）。只有 VR session 建立。
    safe::mail_raw_t::event_t<int> vrRefreshEvents;

    // 非 VR session 收到 VR ptype 時只記一次 log（handler 可能在 control 或 QUIC IO 執行緒）
    std::atomic<bool> vrDropLogged {false};

    // §HOTSPOT-ADAPT（2026-11-20）：熱點狀態回報（S2C HOTSPOT_STATUS）。atomic 的幾個由收訊息的執行緒寫
    // （control 或 QUIC IO），控制迴圈也讀。
    // §HOTSPOT-JOIN（2026-11-26）：非 atomic 欄位與同一輪要一起看的狀態用 mu。兩條執行緒交錯寫時，沒有這把鎖會把上一輪快照當成這一輪送出。
    struct {
      std::mutex mu;
      std::atomic<bool> report {false};  // client 送過 version ≥ 2 的 HOTSPOT_INFO 或 HOTSPOT_STATE：會認回報
      std::atomic<bool> closed {false};  // 最後一則是 HOTSPOT_STATE CLOSED：這一輪不再回報
      std::atomic<std::uint8_t> local {0};  // 這裡就能決定的狀態（DISABLED／REMOTE／UNSUPPORTED）；0＝看平台的快照
      std::atomic<std::uint32_t> base_seq {0};  // 收到那一則時平台快照的序號：和它不同的才是這一輪的結果
      std::atomic<std::uint32_t> gen {0};  // 每收到一則 INFO／QUERY 加一
      // 審查 11-20 第三輪 C04：這一場自己把熱點資訊交給 host 去連（看門狗是這一場 arm 的）才替看門狗續命。
      // 平台的 vr_hotspot_keepalive 不分是哪一場 arm 的；沒送熱點資訊、REMOTE／DISABLED、送了 CLOSED 或 QUERY 的場次
      // 不續命，上一場留下的看門狗 25 秒內自己收工
      std::atomic<bool> watch {false};
      // 審查 11-21／11-22：這一場最後排進 hotspot_next 的 INFO 世代（0＝沒排）。
      // 背景執行緒取走 hotspot_next 之後這裡仍留著（arm 不會清），直到 CLOSED 或 session::stop 清成 0。
      // stop 拿它叫 vr_hotspot_cancel_pending：還沒 arm 的標過期；已 arm 但從沒連上的停掉看門狗。
      std::atomic<std::uint32_t> queued_gen {0};
      std::chrono::steady_clock::time_point keepalive_at {};  // 平面場次續命的 10 秒間隔（只在 controlBroadcastThread 用）
      std::uint32_t sent_gen = 0;
      std::uint32_t sent_seq = 0;
      bool sent_any = false;
      int fail_logs = 0;
      std::chrono::steady_clock::time_point sent_at {};
      std::chrono::steady_clock::time_point polled_at {};
    } hotspot;

    // 以下只在 controlBroadcastThread 存取
    struct {
      net::peer_t statePeer = nullptr;  // STATE 已送給這個 peer（§Q-ENET-RECONNECT 換 peer 後重送）
      uint64_t stateSeq = UINT64_MAX;  // M1b V5：pcvr 最近一次送出的編排器快照 seq
      uint64_t rscaleSeq = UINT64_MAX;  // §VR-RSCALE-AUTO：最近一次送出的算圖比例快照 seq（換 peer 也重送）
      uint32_t videoNoticeSeq = UINT32_MAX;  // §VR-DXVK：看過的「影片顯示不出來」通知 seq（同上）
      uint32_t steamBusyNoticeSeq = UINT32_MAX;  // §VR-STEAM-BUSY：看過的「Steam 正在忙」通知 seq（同上）
      uint32_t relaunchResetSeq = UINT32_MAX;  // §VR-RATE-AUTO：看過的「退回重啟完成並已出幀」序號
      uint32_t dualNoticeSeq = UINT32_MAX;  // §VR-DUALGPU B5：看過的一卡一眼通知 seq（UINT32_MAX＝還沒看過；第一次只記下、不送舊的）
      bool dualUnavailableSent = false;  // §VR-DUALGPU：client 選 on 卻改用單卡的 NOTICE 7 是否已送出
      // §VR-HUD：這一場中途改成一張卡了（看到編排器的 NOTICE 6）與當時的原因；STATS.gpuState 從此是 DUAL_STOPPED
      bool hudDualStopped = false;
      uint8_t hudStopReason = 0;
      ::vr::hud::render_hold_t hudRender;  // 渲染解析度的 5% 遲滯
      std::chrono::steady_clock::time_point hudLogAt {};  // 上一次印 [VIPLE-VR-HUD] 的時間（10 秒一行）
      std::chrono::steady_clock::time_point lastRscalePersist {};  // §VR-RSCALE-AUTO：上一次寫檔的時間
      std::chrono::steady_clock::time_point lastStats {};  // 上次排 STATS 的時間（1 Hz）
      std::chrono::steady_clock::time_point lastLog {};  // 上次印 10 秒統計的時間
      ::vr::stats_snapshot_t lastLogStats {};  // 上次 10 秒統計時的累計值（算區間差）
      int sendFailLogs = 0;  // S→C 送出失敗的 log 次數（只印前幾次）
      // M4a R3：LATCH pacing log 節流（LATCH 也可能從 QUIC IO 執行緒進來，所以用 atomic）
      std::atomic<int> latchLogs {0};
      std::atomic<int32_t> latchLoggedPpm {0};
      std::atomic<int64_t> latchLoggedAtMs {0};  // 上次印 pacing 行的時間（steady clock，ms）
      // 2026-10-08：上一行 [VIPLE-VR-TIMING] 10s 印出的 framesPresented（算 newPer10s：client 這 10 s 顯示了幾張新影像）
      uint32_t lastPresented = 0;
      bool havePresented = false;
      // §VR-BUFFER-REFILL：上一行 [VIPLE-VR-TIMING] 10s 印出的緩衝累計值（算這 10 s 顯示「最新的前一張」／「最新那張」各幾次）
      uint32_t lastBufLag1 = 0;
      uint32_t lastBufLag0 = 0;
      // §VR-RATE-HZ：場次中途換更新率之前 driver 的 vsync_to_photons（µs；0＝沒換過）。換回協商的更新率時送回去
      uint32_t hzBaseV2pUs = 0;
      int64_t hzResendMs = 0;  // §VR-RT-PACE：上次替重新開啟的遊戲補送更新率的時刻（steady ms）
      // §VR-MULTILINK-HOTADD：上一次送出的 server 位址快照（1 Hz 比對；只在 control 執行緒存取）
      std::vector<std::array<uint8_t, 4>> linkAddrs;
      bool linkAddrsSent = false;
      // §VR-CTRL-DOWN-S2C（2026-11-08）：ENet 斷線、多連線還活著的期間（只在 control 執行緒存取）：震動照樣走連線，
      // 要可靠送達的訊息先留著，ENet 回來再補送；其餘即時訊息過期就沒用，丟掉
      std::vector<::vr::s2c_msg_t> heldReliable;
      uint32_t heldDropped = 0;
      uint32_t downHaptics = 0;
      uint32_t downDropped = 0;
      // vr_dev_haptic_every_ms（dev）：下一次送測試震動的時刻與輪到哪一手
      std::chrono::steady_clock::time_point devHapticNext {};
      bool devHapticRight = false;
      // §LOGDROP-1127：VR-LINK 完整統計每 60 秒一次（其餘 10 秒只印短摘要）
      std::chrono::steady_clock::time_point lastLinkFullLog {};
      // §LOGDROP-1127：POSE-RX／UPLINK／CLK／TIMING 降到 30 秒一次
      std::chrono::steady_clock::time_point lastSlowStatsLog {};
    } vrCtrl;

    // 只在 videoBroadcastThread 存取：[VIPLE-VR-TX] 每個 session 印一次
    bool vrTxLogged = false;
    // M1b S1-08（§C.4）：pcvr（captureSource=1）的 present→首封包（now − frame_timestamp）10 秒統計
    std::vector<double> vrTxPresentToFirstPktMs;
    std::chrono::steady_clock::time_point vrTxLastLog {};
    uint64_t vrTxFrames = 0;

    // §BCAST-GUARD（2026-12-06）：只在 videoBroadcastThread 存取（規則在 bcast_guard.h）
    bcast_guard::links_hold_t bcastHold;  // 平面多連線：多連線短暫不可用時丟幀，不退回阻塞的單一路徑
    bcast_guard::keyframe_gate_t bcastKey;  // 丟過幀／卡過之後要一次關鍵幀
    bcast_guard::stall_log_t bcastStallLog;  // [VIPLE-BCAST-STALL] 限頻
    bcast_guard::stall_log_t bcastQueueLog;  // 編碼→廣播佇列整批清掉的 log 限頻（借用同一個彙總）
    bcast_guard::stall_log_t bcastKeyLog;  // 「恢復後要關鍵幀」的 log 限頻（借用同一個彙總）
    std::chrono::steady_clock::time_point bcastStaleUntil {};  // 卡住結束後這段時間內丟掉過舊的幀
    uint32_t bcastStaleDropped = 0;  // 這個 stale 視窗內丟了幾幀（只給 log）
    // §MV-PKT-1024：§FLAT-FRUC-SRV 的送出統計（只在 videoBroadcastThread 存取）
    ::mv_packet_room::flat_tx_stats_t flatMvTx;
    // §VIDEO-SEND-DEADLINE（2026-12-06）：單一路徑送出到期限、剩下沒送的幀數（上一行 [VIPLE-BCAST-STALL] 之後；只給 log）
    uint32_t bcastCutFrames = 0;
    // §VR-SEND-DEADLINE（R022）：VR 的幀被截斷之後由誰要恢復（規則在 bcast_guard.h）。只在 videoBroadcastThread 存取
    bcast_guard::vr_cut_recovery_t bcastVrCut;
    // client 最近一次要求恢復（LOSS、RFI、IDR）的時刻（steady µs；0＝沒有過）。收訊息的執行緒寫、videoBroadcastThread 讀
    std::atomic<long long> clientRecoveryAskUs {0};
    // §K.5 diag：每場一份（原本是整個程式共用的 static，第二場以後看不到 FOUND／NULL）。只在 videoBroadcastThread 存取
    send_deadline::state_log_t k5VideoLog;

    // §FLAT-ML（2026-11-18）：平面場次的多連線。hub 和 VR 用同一個（下面的 vrLinks），但沒有 session->vr：
    // 不走連線上的 VR 控制訊息、不收追蹤；週期工作（LINK_ADDRS、10 秒統計）在控制迴圈的平面分支做
    // §FLAT-REPAIR（2026-11-20）：client 提了 VIPLE_VR_LINK_F_REPAIR_FLAT 時補包（連線上只收 NACK，見 flat_handle_c2s_from_link）
    bool flatMl = false;
    std::atomic<bool> flatRepairFirstLogged {false};  // 這一場第一次補送已經印過（hub 的接收執行緒）
    std::atomic<bool> flatRepairRefuseLogged {false};  // 這一場第一次因為壅塞不補已經印過
    std::vector<std::array<std::uint8_t, 4>> flatLinkAddrs;
    bool flatLinkAddrsSent = false;
    std::chrono::steady_clock::time_point flatAddrsAt {};
    std::chrono::steady_clock::time_point flatStatsAt {};
    std::chrono::steady_clock::time_point flatLinkFullLogAt {};  // §LOGDROP-1127：完整 VR-LINK 統計每 60 秒一次

    // §VR-MULTILINK：/launch 協商了多連線的 VR session 才有值（alloc 建立，join 時 stop）。
    // 有連線可用時影像與音訊改由它在每條連線各送一份，原本的單一路徑暫停；nullptr 時行為完全不變。
    // 宣告在最後：hub 的接收執行緒會經 callback 碰這個 session 的其他成員（§VR-LINK-CTRL），成員反序解構時
    // 它必須第一個解構（解構會停掉並 join 那些執行緒）。正常路徑是 session::join 先 stop()。
    std::shared_ptr<::vr::multilink::hub_t> vrLinks;
  };

  // §REVIEW-1215 R022：session->video/audio.peer 由 recv_ping（videoThread／audioThread）寫入，控制與廣播執行緒
  // 同時讀取；原本直接指派／讀 .address() 是資料競爭，統一經這把鎖取快照與發布（只在 stream.cpp 內存取）。
  static std::mutex g_sessionPeerMutex;
  static udp::endpoint peer_snapshot(session_t *session, socket_e type) {
    std::lock_guard<std::mutex> lk(g_sessionPeerMutex);
    return type == socket_e::video ? session->video.peer : session->audio.peer;
  }
  static void peer_publish(session_t *session, socket_e type, const udp::endpoint &ep) {
    std::lock_guard<std::mutex> lk(g_sessionPeerMutex);
    (type == socket_e::video ? session->video.peer : session->audio.peer) = ep;
  }

#ifdef VIPLE_MPQUIC
  // §F3 已 start、尚未 join 的 session 閘門（依 start 先後排列）。宣告提前到 quic_session_for 之前：
  // 那裡要讀 quic_f3_gates 算同 IP 的場次數（鎖序 quic_f3_mutex → QuicListener::_sessionMutex）。
  static std::mutex quic_f3_mutex;
  static std::vector<std::shared_ptr<quic_recv_gate_t>> quic_f3_gates;

  /**
   * @brief §T55：同一個 IP（正規化後）上還沒協商場次證明的串流場次數。有證明的場次走 getSessionFor，不算。
   * 呼叫端須持有 quic_f3_mutex；必須在拿 _sessionMutex 之前呼叫（不可在 _sessionMutex 內回頭拿 quic_f3_mutex）。
   */
  static std::size_t quic_unproven_sessions_on_ip_locked(const asio::ip::address &addr) {
    const auto key = net::addr_to_normalized_string(addr);
    return quic_session_registry::count_unproven_sessions_on_ip(quic_f3_gates, [&](const std::shared_ptr<quic_recv_gate_t> &gate) {
      const bool on_ip = gate && net::addr_to_normalized_string(gate->addr) == key;
      const bool requires_proof = gate && gate->session && gate->session->config.quicSessionProof.has_value();
      return std::pair<bool, bool> {on_ip, requires_proof};
    });
  }

  /**
   * @brief §Q-SESSION-TOKEN（R020）：場次查自己的 QUIC 連線。協商了場次證明的場次只接受驗證過的連線。
   *
   * listener 的 getSession 只看得到「這個 IP 上有沒有要求證明的場次」；用影像／音訊對端位址查、而那個位址跟 RTSP
   * 位址不同時（例如 RTSP 經 relay 通道）它擋不到同 IP 先連上、沒驗證的連線，要在這裡用場次自己的條件再擋。
   * 拆除時清自己裝的 handler（quic_f3_on_session_end）不經這裡：那時要找到的是自己裝過的那條，不管驗證狀態。
   * 呼叫端須持有 quic_f3_mutex。
   */
  static std::shared_ptr<quic_server::QuicSession> quic_session_for_locked(const session_t *session, const asio::ip::address &addr,
                                                                          quic_server::QuicListener *listener) {
    if (!listener) {
      return nullptr;
    }
    // §Q-SESSION-TOKEN（SV-R020）：協商了證明的場次只認「證明綁到自己」的連線（同一 NAT 的兩台不會互蓋）；
    // 舊 client 沒有證明才照舊用 IP 查（§T55：同 IP 有兩個以上未協商證明的場次才不猜）
    if (session->config.quicSessionProof) {
      const auto &gate = session->quicRecvGate;
      if (!gate) {
        return nullptr;
      }
      auto qs = listener->getSessionFor(gate.get());
      if (!qs || !qs->proofVerified()) {
        return nullptr;
      }
      return qs;
    }
    const std::size_t unproven = quic_unproven_sessions_on_ip_locked(addr);
    auto qs = listener->getSession(addr, unproven);
    if (qs && !quic_session_proof::lookup_visible(false, false, qs->proofVerified())) {
      return nullptr;
    }
    return qs;
  }

  static std::shared_ptr<quic_server::QuicSession> quic_session_for(const session_t *session, const asio::ip::address &addr,
                                                                     quic_server::QuicListener *listener = quic_server::g_listener) {
    std::lock_guard<std::mutex> lk(quic_f3_mutex);
    return quic_session_for_locked(session, addr, listener);
  }
#endif

  // VipleStream 2.0 §VR：這次 control handler 呼叫是否來自 QUIC fallback。flow 0x04 →
  // IDX_ENCRYPTED → reinject 全程在同一個 picoquic IO 執行緒上，所以用 thread_local 標記，
  // VR handler 據此把 viaQuic 計入統計。
  static thread_local bool t_ctrl_via_quic = false;

  /**
   * §Q-STALL-FALLBACK（12-18）：一個方向的 QUIC 封包停住時，picoquic 要等 30 秒的閒置逾時才放棄，這段時間影像卡在 QUIC 上。
   * client 的控制連線（ENet，另一個埠）還在回 ACK＝網路通、只有 QUIC 死了：QUIC ready 滿 10 秒之後，6 秒沒收到 client 任何
   * QUIC 封包（client 對影像與音訊的 ACK 一直在送）、而 ENet 2 秒內收過 ACK，就把這條 QUIC 退役，之後影像與音訊改走 UDP。
   * client 端用同一條規則自己關掉 QUIC。ENet 也沒有 ACK＝整條網路斷了，交給原本的 ping 逾時。多連線場次（VR、平面多連線）
   * 的影像不走 QUIC，不看。控制執行緒呼叫，每 500 ms 看一次。
   * 已知限制：client 的 ACK 是跟著影像來的；host 自己的影像停 6 秒以上（擷取或編碼器重建拖太久）時也會退役——串流照常走 UDP，
   * 只是這場不再用 QUIC。
   */
  static void quic_stall_fallback_tick(session_t *session, std::chrono::steady_clock::time_point now) {
#ifdef VIPLE_MPQUIC
    if (!config::stream.mpquic_enabled || !quic_server::g_listener || session->vrLinks || session->flatMl) {
      return;
    }
    if (now < session->quicStallNextCheck) {
      return;
    }
    session->quicStallNextCheck = now + std::chrono::milliseconds {500};
    auto *peer = session->control.peer;
    if (!peer || peer->state != ENET_PEER_STATE_CONNECTED || peer->lastReceiveTime == 0) {
      return;
    }
    const uint32_t enetAckAgeMs = enet_time_get() - peer->lastReceiveTime;
    if (enetAckAgeMs > 2000) {
      return;
    }
    auto qs = quic_session_for(session, peer_snapshot(session, socket_e::video).address());
    if (!qs || !qs->isReady() || qs->readyAgeUs() < 10000000 || qs->rxAgeUs() < 6000000) {
      return;
    }
    BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-STALL-FALLBACK: no QUIC packet from the client for "sv << qs->rxAgeUs() / 1000
                       << " ms while its ENet control connection answers (last ACK "sv << enetAckAgeMs
                       << " ms ago) - retiring QUIC, video and audio continue over UDP"sv;
    quic_server::g_listener->retireSession(qs);
    session->video.idr_events->raise(true);  // UDP 那一頭從關鍵幀開始
#else
    (void) session;
    (void) now;
#endif
  }

  /**
   * §ENET-SRC-CHECK（R076）：ENet 剛換到新的來源位址（舊位址安靜了 1 秒才換），第一則就驗不過＝那不是 client：
   * 退回原本的位址、只丟這一則，不結束場次。否則任何猜到 peer ID 的人等連線空檔送一包就能讓串流結束。
   * 回傳 true＝已退回（呼叫端不要結束場次）。只看 ENet 路徑（QUIC 有自己的驗證）。
   */
  static bool ctrl_addr_revert_on_bad_tag(session_t *session) {
    if (t_ctrl_via_quic || !session->control.peer || !enet_peer_revert_address(session->control.peer, 10000)) {
      return false;
    }
    BOOST_LOG(warning) << "[VIPLE-CTRL-ADDR] a control packet from the new address failed verification - "sv
                       << "went back to the previous address, session kept"sv;
    return true;
  }

  /// §ENET-SRC-CHECK（R076）：換位址之後第一則驗過的訊息＝確定是 client 換了網路
  static void ctrl_addr_confirm(session_t *session) {
    if (t_ctrl_via_quic || !session->control.peer || session->control.peer->addressAdoptedTime == 0) {
      return;
    }
    enet_peer_confirm_address(session->control.peer);
    session->video.abrDeskPathEvents.fetch_add(1, std::memory_order_relaxed);
    TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
    BOOST_LOG(info) << "[VIPLE-CTRL-ADDR] control connection moved to "sv << addr << ':' << port
                    << " (verified; changes="sv << session->control.peer->addressChanges
                    << " foreign_dropped="sv << session->control.peer->foreignDatagramsDropped << ')';
  }

  // §ABR-RTT-STALE（定義在 abr_sample_rtt 前）。takeover：同一個 client 接手控制連線。
  // 回傳 2D 接手維持窗的毫秒數（這次有記下舊樣本才非 0），給接手那一行印 log；斷線呼叫點用預設 false、忽略回傳值。
  int abr_forget_enet_rtt(session_t *session, bool takeover = false);

  /**
   * §CTRL-HOST-GONE（2026-12-06）：多連線場次的控制連線在這端「不在／回來了」。設著的期間 hub 回的每個 PONG 附
   * VIPLE_VR_LINK_PONG_F_CTRL_GONE，client 看到持續 1 秒就重連控制連線（host 出口長時間阻塞解除後，client 的 ENet 被
   * 出口佇列裡遲到的舊 ACK 撐著、自己 19～23 秒才發現——2.0.446 實測）。只在控制執行緒呼叫；沒有多連線的場次不做事。
   */
  static void set_ctrl_gone(session_t *session, bool gone) {
    if (!session->vrLinks || session->vrLinks->ctrl_gone() == gone) {
      return;
    }
    session->vrLinks->set_ctrl_gone(gone);
    if (gone) {
      BOOST_LOG(info) << "[VIPLE-CTRL-GONE] control connection is gone on this side - PONGs now ask the client to reconnect it";
    }
    else {
      BOOST_LOG(info) << "[VIPLE-CTRL-GONE] control connection is back - PONGs no longer carry the flag";
    }
  }

  /**
   * First part of cipher must be struct of type control_encrypted_t
   *
   * returns empty string_view on failure
   * returns string_view pointing to payload data
   */
  template<std::size_t max_payload_size>
  static inline std::string_view encode_control(session_t *session, const std::string_view &plaintext, std::array<std::uint8_t, max_payload_size> &tagged_cipher) {
    static_assert(
      max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size),
      "max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size)"
    );

    if (session->config.controlProtocolType != 13) {
      return plaintext;
    }

    auto seq = session->control.seq++;

    auto &iv = session->control.outgoing_iv;
    if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'CH' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 control stream messages
      // to be sent to each client before the IV repeats.
      iv.resize(12);
      std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
      iv[10] = 'H';  // Host originated
      iv[11] = 'C';  // Control stream
    } else {
      // Nvidia's old style encryption uses a 16-byte IV
      iv.resize(16);

      iv[0] = (std::uint8_t) seq;
    }

    auto packet = (control_encrypted_p) tagged_cipher.data();

    auto bytes = session->control.cipher.encrypt(plaintext, packet->payload(), &iv);
    if (bytes <= 0) {
      BOOST_LOG(error) << "Couldn't encrypt control data"sv;
      return {};
    }

    std::uint16_t packet_length = bytes + crypto::cipher::tag_size + sizeof(control_encrypted_t::seq);

    packet->encryptedHeaderType = util::endian::little(0x0001);
    packet->length = util::endian::little(packet_length);
    packet->seq = util::endian::little(seq);

    return std::string_view {(char *) tagged_cipher.data(), packet_length + sizeof(control_encrypted_t) - sizeof(control_encrypted_t::seq)};
  }

  int start_broadcast(broadcast_ctx_t &ctx);
  void end_broadcast(broadcast_ctx_t &ctx);

  static auto broadcast = safe::make_shared<broadcast_ctx_t>(start_broadcast, end_broadcast);

  session_t *control_server_t::get_session(const net::peer_t peer, uint32_t connect_data) {
    {
      // Fast path - look up existing session by peer
      auto lg = _peer_to_session.lock();
      auto it = _peer_to_session->find(peer);
      if (it != _peer_to_session->end()) {
        return it->second;
      }
    }

    // Slow path - process new session
    TUPLE_2D(peer_port, peer_addr, platf::from_sockaddr_ex((sockaddr *) &peer->address.address));
    auto lg = _sessions.lock();
    for (auto pos = std::begin(*_sessions); pos != std::end(*_sessions); ++pos) {
      auto session_p = *pos;

      // Skip sessions that are already established
      if (session_p->control.peer) {
        // §CTRL-TAKEOVER（2026-11-18）：多連線的場次（VR 或平面）裡，client 發現控制連線走的那條路不通，會改從另一條
        // 連線的位址重連。這時 host 的舊 peer 多半還沒逾時（ENet 要幾秒到幾十秒才判定），以前一律當成「已經有連線」
        // 拒絕——11-17 配戴的 VR 場次被拒 20 多次、控制通道斷了 77 秒；平面場次輸入斷 8 秒。
        // 連線識別碼（connect data，每場隨機、經 RTSP 協商）相同、多連線還有連線活著、來源和舊 peer 不同：就是同一個
        // client 換路，舊 peer 直接作廢、由新的接手。控制訊息本身仍要通過加密驗證，光有識別碼只能打斷一次連線
        const bool vrTakeover = session_p->vrLinks && session_p->vrLinks->any_alive() &&
                                (session_p->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) &&
                                connect_data != 0 && session_p->control.connect_data == connect_data &&
                                session_p->control.peer != peer;
        // §CTRL-FLAT-GRACE（2026-12-13）：沒有多連線的 2D 場次也一樣。host 出口被掐住時，client 的 ENet 可能先逾時，
        // 重連卻被 host 還掛著的舊 peer 拒絕（host 這端只擋送出，進來的 PING 與 ACK 都正常，peer 不會逾時）。
        // 同一個 connect data、同一場、舊 peer 不是這一個：就是 client 重連，直接接手。connect data 每場隨機，
        // 控制訊息仍要通過加密驗證；沒帶 session id 的舊 client 不適用（行為不變）。
        const bool flatTakeover = !session_p->vrLinks && !session_p->vr &&
                                  session_p->state == session::state_e::RUNNING &&
                                  (session_p->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) &&
                                  connect_data != 0 && session_p->control.connect_data == connect_data &&
                                  session_p->control.peer != peer;
        const bool takeover = vrTakeover || flatTakeover;
        if (!takeover) {
          continue;
        }
        if (vrTakeover) {
          BOOST_LOG(info) << "[VIPLE-VR-LINK] control connection taken over by a new connection from the same client ("sv
                          << peer_addr << ':' << peer_port << ") - the old one is dropped"sv;
        }
        else {
          BOOST_LOG(info) << "[VIPLE-CTRL-GRACE] single-path control connection taken over by a new connection from the same client ("sv
                          << peer_addr << ':' << peer_port << ") - the old one is dropped"sv;
        }
        session_p->video.abrDeskPathEvents.fetch_add(1, std::memory_order_relaxed);
        {
          auto ptslg = _peer_to_session.lock();
          _peer_to_session->erase(session_p->control.peer);
        }
        enet_peer_reset(session_p->control.peer);
        session_p->control.peer = nullptr;
        if (vrTakeover) {
          // §ABR-RTT-STALE／§ABR-TAKEOVER-HOLD：回傳非 0 才是 2D、而且舊樣本還新鮮或還在原本的維持窗裡。
          // 樣本早就逾時、等級已歸零時不重新開窗。換的是控制路徑，等級先維持。
          if (const int takeoverHoldMs = abr_forget_enet_rtt(session_p, true)) {
            BOOST_LOG(info) << "[VIPLE-ABR] control takeover: congestion state is held until the new connection has an RTT sample (up to "
                            << takeoverHoldMs << " ms)";
          }
        }
        else {
          // §ABR-RTT-GUARD：單一路徑的接手是因為出口被掐住，舊 peer 的 RTT 正是遲到 ACK 撐大的值，不能帶進新連線。
          // 不設維持窗：新連線的第一筆樣本就是真實的往返，讓零丟包回升立刻開始。
          abr_forget_enet_rtt(session_p);
          BOOST_LOG(info) << "[VIPLE-ABR] single-path control takeover: stale ENet RTT sample dropped, ramp may start as soon as the new connection is sampled";
        }
      }

      // Identify the connection by the unique connect data if the client supports it.
      // Only fall back to IP address matching for clients without session ID support.
      if (session_p->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) {
        if (session_p->control.connect_data != connect_data) {
          continue;
        } else {
          BOOST_LOG(debug) << "Initialized new control stream session by connect data match [v2]"sv;
        }
      } else {
        if (session_p->control.expected_peer_address != peer_addr) {
          continue;
        } else {
          BOOST_LOG(debug) << "Initialized new control stream session by IP address match [v1]"sv;
        }
      }

      // Once the control stream connection is established, RTSP session state can be torn down
      rtsp_stream::launch_session_clear(session_p->launch_session_id);

      session_p->control.peer = peer;
      session_p->control.term_notified = false;  // §REVIEW-1223 R5-1：通知是送給上一條連線的，換了就要再送
      if (session_p->control.was_connected) {
        // §INPUT-RECONNECT-RELEASE（SV-R078）：這一場的控制連線是重連的（斷線後接回，或上面的接手）。斷線期間的「放開」
        // 排在 client 的舊連線裡一起丟掉了，host 上那些鍵會一直按著。新連線的訊息從這裡之後才會進來，順序由輸入佇列保證
        input::release_lost_inputs(session_p->input);
      }

      // Use the local address from the control connection as the source address
      // for other communications to the client. This is necessary to ensure
      // proper routing on multi-homed hosts.
      auto local_address = platf::from_sockaddr((sockaddr *) &peer->localAddress.address);
      try {
        session_p->localAddress = boost::asio::ip::make_address(local_address);
      } catch (const boost::system::system_error &e) {
        BOOST_LOG(error) << "boost::system::system_error in address parsing: " << utf_utils::acp_to_utf8(e.what()) << " (code: " << e.code() << ")"sv;
        throw;
      }

      BOOST_LOG(debug) << "Control local address ["sv << local_address << ']';
      BOOST_LOG(debug) << "Control peer address ["sv << peer_addr << ':' << peer_port << ']';

      // Insert this into the map for O(1) lookups in the future
      auto ptslg = _peer_to_session.lock();
      _peer_to_session->emplace(peer, session_p);
      return session_p;
    }

    return nullptr;
  }

  /**
   * 2026-10-05（VR 上行空窗診斷）：控制執行緒的單輪耗時。controlBroadcastThread 一輪只處理一個 ENet 事件，
   * 本體或某個 callback 慢，排在後面的 tracking 樣本就會成串晚到。只做診斷，數值在 [VIPLE-VR-UPLINK] 10s 行。
   * callback 也可能從 QUIC IO 執行緒重入，所以用 atomic（max 的競爭只影響統計）。
   */
  struct ctrl_loop_stats_t {
    int64_t body_max_us = 0;  ///< 迴圈本體（session 處理、vr_control_tick），不含 enet_host_service 的等待
    int64_t cb_max_us = 0;  ///< 單一 control 訊息 callback（加密訊息算內層的型別）
    uint16_t cb_max_type = 0;
    uint64_t slow_cb = 0;  ///< callback ≥ 2 ms 的次數
    uint64_t events = 0;  ///< 處理的 ENet 事件數
  };

  namespace {
    std::atomic<int64_t> g_ctrl_body_max_us {0};
    std::atomic<int64_t> g_ctrl_cb_max_us {0};
    std::atomic<uint16_t> g_ctrl_cb_max_type {0};
    std::atomic<uint64_t> g_ctrl_slow_cb {0};
    std::atomic<uint64_t> g_ctrl_events {0};

    void note_max(std::atomic<int64_t> &slot, int64_t v) {
      int64_t cur = slot.load(std::memory_order_relaxed);
      while (v > cur && !slot.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
      }
    }

    int64_t us_since(std::chrono::steady_clock::time_point t0) {
      return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    }
  }  // namespace

  static ctrl_loop_stats_t take_ctrl_loop_stats() {
    ctrl_loop_stats_t s;
    s.body_max_us = g_ctrl_body_max_us.exchange(0, std::memory_order_relaxed);
    s.cb_max_us = g_ctrl_cb_max_us.exchange(0, std::memory_order_relaxed);
    s.cb_max_type = g_ctrl_cb_max_type.exchange(0, std::memory_order_relaxed);
    s.slow_cb = g_ctrl_slow_cb.exchange(0, std::memory_order_relaxed);
    s.events = g_ctrl_events.exchange(0, std::memory_order_relaxed);
    return s;
  }

  /**
   * @brief Call the handler for a given control stream message.
   * @param type The message type.
   * @param session The session the message was received on.
   * @param payload The payload of the message.
   * @param reinjected `true` if this message is being reprocessed after decryption.
   */
  void control_server_t::call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected) {
    // If we are using the encrypted control stream protocol, drop any messages that come off the wire unencrypted
    if (session->config.controlProtocolType == 13 && !reinjected && type != packetTypes[IDX_ENCRYPTED]) {
      BOOST_LOG(error) << "Dropping unencrypted message on encrypted control stream: "sv << util::hex(type).to_string_view();
      return;
    }

    auto cb = _map_type_cb.find(type);
    if (cb == std::end(_map_type_cb)) {
      BOOST_LOG(debug)
        << "type [Unknown] { "sv << util::hex(type).to_string_view() << " }"sv << std::endl
        << "---data---"sv << std::endl
        << util::hex_vec(payload) << std::endl
        << "---end data---"sv;
    } else if (type == packetTypes[IDX_ENCRYPTED]) {
      cb->second(session, payload);  // 解密後以內層型別重入 call()，耗時記在內層
    } else {
      const auto t0 = std::chrono::steady_clock::now();
      cb->second(session, payload);
      const int64_t us = us_since(t0);
      if (us > g_ctrl_cb_max_us.load(std::memory_order_relaxed)) {
        note_max(g_ctrl_cb_max_us, us);
        g_ctrl_cb_max_type.store(type, std::memory_order_relaxed);
      }
      if (us >= 2000) {
        g_ctrl_slow_cb.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  void control_server_t::iterate(std::chrono::milliseconds timeout) {
    ENetEvent event;
    auto res = enet_host_service(_host.get(), &event, (enet_uint32) timeout.count());

    if (g_ctrl_wake.take_woken()) {
      return;  // §REVIEW-1224 P3-2：只是被叫醒回去抽佇列，event 沒有 peer 也沒有封包，不可以往下走
    }

    if (res > 0) {
      g_ctrl_events.fetch_add(1, std::memory_order_relaxed);
      auto session = get_session(event.peer, event.data);
      if (!session) {
        BOOST_LOG(warning) << "Rejected connection from ["sv << platf::from_sockaddr((sockaddr *) &event.peer->address.address) << "]: it's not properly set up"sv;
        enet_peer_disconnect_now(event.peer, 0);

        return;
      }

      session->pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      switch (event.type) {
        case ENET_EVENT_TYPE_RECEIVE:
          {
            net::packet_t packet {event.packet};
            if (!packet || !packet->data || packet->dataLength < sizeof(std::uint16_t)) {
              BOOST_LOG(warning) << "Dropping runt or invalid ENet control packet"sv;
              break;
            }

            auto type = *(std::uint16_t *) packet->data;
            std::string_view payload {(char *) packet->data + sizeof(type), packet->dataLength - sizeof(type)};

            call(type, session, payload, false);
          }
          session->ctrlLossGrace.reset();  // §CTRL-PING-GRACE：控制連線有東西進來
          session->flatCtrlGrace.reset();  // §CTRL-FLAT-GRACE：控制連線恢復
          session->control.was_connected = true;
          set_ctrl_gone(session, false);  // §CTRL-HOST-GONE
          break;
        case ENET_EVENT_TYPE_CONNECT:
          BOOST_LOG(info) << "CLIENT CONNECTED"sv;
          // §REVIEW-1223 U1：不修——上游 Sunshine aa21069b 在這裡把 ENet 的重送時限拉長到 ping_timeout，讓短暫斷線不結束場次。
          // 我們斷線後不直接結束：下面 DISCONNECT 的各段保留（多連線、PING、平面、QUIC）會等 client 重連，它們與 client 的重連
          // 時間都照 ENet 預設的 5 秒調過；拉長反而晚好幾秒才讓備援接手。
          session->ctrlLossGrace.reset();  // §CTRL-PING-GRACE：client 重連成功
          session->flatCtrlGrace.reset();  // §CTRL-FLAT-GRACE：client 重連成功
          session->control.was_connected = true;
          set_ctrl_gone(session, false);  // §CTRL-HOST-GONE
          break;
        case ENET_EVENT_TYPE_DISCONNECT:
          BOOST_LOG(info) << "CLIENT DISCONNECTED"sv;
          // §CTRL-BYE：client 主動結束串流時跳過所有保留場次的分支，直接落入收尾
          if (::bcast_guard::is_client_bye(event.data)) {
            BOOST_LOG(info) << "[VIPLE-CTRL-BYE] client ended the session - closing now"sv;
            if (session->state == session::state_e::RUNNING) {
              session::stop(*session);
            }
            break;
          }
          // §VR-LINK-GRACE（2026-10-08）：ENet 斷了但 VR 多連線還有連線活著 → 不結束 session。影像、音訊、追蹤與
          // 時間敏感的控制訊息都在連線上送；清掉舊 peer 等 client 的 ENet 重連（同 §Q-ENET-RECONNECT）。
          // client 真的不見了的話連線 2 s 內也會全部失效，ping timeout 照常收尾。
          // §CTRL-PING-GRACE（2026-12-06）：多連線不可用、但 client 的 PING 還在進來（本機出口被掐住，PONG 與 ENet 的 ACK
          // 都送不出去；2.0.441 實測 0.1 Mbps 5.5 秒就走到這裡結束場次）也保留，總長最多 k_ctrl_ping_grace，每次延 1 秒，
          // PING 一停就照常收尾。client 真的離開時 PING 1 秒內就停，多佔用的時間不超過原本 any_alive 那條的 5 秒。
          if (session->vrLinks) {
            const auto now_dc = std::chrono::steady_clock::now();
            const bool links_alive = session->vrLinks->any_alive();
            const bool pings = !links_alive && session->vrLinks->any_ping_within(::bcast_guard::k_ping_recent_ms);
            const auto keep = session->ctrlLossGrace.step(links_alive, pings, now_dc);
            if (keep != ::bcast_guard::ctrl_keep_e::stop) {
              if (keep == ::bcast_guard::ctrl_keep_e::links) {
                BOOST_LOG(info) << "[VIPLE-VR-LINK] ENet disconnected but a link is still alive - keeping the session, waiting for the control channel to reconnect";
              }
              else {
                BOOST_LOG(info) << "[VIPLE-CTRL-GRACE] ENet disconnected; links not usable but client PINGs still arriving (local egress choked?) - keeping the session up to "
                                << ::bcast_guard::k_ctrl_ping_grace.count() << " ms for the control connection to come back";
              }
              {
                auto ptslg = _peer_to_session.lock();
                _peer_to_session->erase(session->control.peer);
              }
              enet_peer_reset(session->control.peer);
              session->control.peer = nullptr;
              set_ctrl_gone(session, true);  // §CTRL-HOST-GONE：PONG 告訴 client 這端的控制連線已經不在
              abr_forget_enet_rtt(session);  // §ABR-RTT-STALE
              session->pingTimeout = now_dc + (keep == ::bcast_guard::ctrl_keep_e::links ? std::chrono::milliseconds {5000} : ::bcast_guard::k_ctrl_ping_grace_step);
              break;
            }
          }
#ifdef VIPLE_MPQUIC
          // §Q-SERVER-GRACE 2026-05-27: 若 QUIC multipath 仍有可用路徑，
          // 不立即 teardown session。ENet 死了只是失去控制通道（input），
          // 視訊 / 音訊繼續透過 QUIC 備援路徑送出。
          // 對應 client 端 §Q-ENET-GRACE（壓住 connectionTerminated 對話框）。
          if (config::stream.mpquic_enabled && quic_server::g_listener) {
            auto quicSession = quic_session_for(session,
                peer_snapshot(session, socket_e::video).address());
            if (quicSession && quicSession->isReady()) {
              BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SERVER-GRACE: ENet disconnected "
                  << "but QUIC session still alive — keeping stream active "
                  << "(input lost, video/audio continue on backup path)";

              // §Q-ENET-RECONNECT v1.5.182: 清除舊 peer，讓後續 client
              // 重連時 get_session() 的慢速路徑能匹配到同一 session。
              // 不清除的話 line 562 `if (session_p->control.peer)` 會
              // skip 這個 session → 重連被拒絕。
              // connect_data 不清除，用於匹配重連的新 peer。
              {
                auto ptslg = _peer_to_session.lock();
                _peer_to_session->erase(session->control.peer);
              }
              enet_peer_reset(session->control.peer);
              session->control.peer = nullptr;
              set_ctrl_gone(session, true);  // §CTRL-HOST-GONE：PONG 告訴 client 這端的控制連線已經不在
              abr_forget_enet_rtt(session);  // §ABR-RTT-STALE
              BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-ENET-RECONNECT: cleared stale "
                  << "control.peer — ready for client ENet reconnect";

              // §Q-SERVER-GRACE-SHORT (ultrareview #7)：以前一次延 30 秒等重連。正常結束串流時
              // client 先拆 ENet、後關 QUIC，這裡一定看到 QUIC 還活著 → session 多撐 30 s
              //（繼續擷取編碼、把影像送給已離開的 client、VR /launch 被 BUSY 擋）。改延 5 s：
              // 到期時控制迴圈會再查 QUIC，還活著就再延 5 s，等重連的時間不變。
              session->pingTimeout = std::chrono::steady_clock::now()
                  + std::chrono::seconds(5);
              break;
            }
          }
#endif
          // §CTRL-FLAT-GRACE（2026-12-13）：沒有多連線、沒有 QUIC 的 2D 場次。client 的影像／音訊 UDP PING 只走上行，
          // host 出口阻塞時照樣進來；它還在就代表 client 還活著，只是 PONG 與 ACK 送不出去。保留場次等控制連線重連
          // （最多 flat_path::k_ctrl_grace），PING 一停就照原規則收尾。VR 的單一路徑不動（§VR-LINK-GRACE 的既有行為）。
          if (!session->vrLinks && !session->vr && session->state == session::state_e::RUNNING) {
            const auto now_flat = std::chrono::steady_clock::now();
            const bool pings = session->clientUdpPing &&
                               ::flat_path::ping_recent(session->clientUdpPing->load(std::memory_order_relaxed), now_flat, ::flat_path::k_ping_recent);
            if (session->flatCtrlGrace.step(pings, now_flat) == ::flat_path::ctrl_keep_e::keep) {
              BOOST_LOG(info) << "[VIPLE-CTRL-GRACE] ENet disconnected; single path with client UDP PINGs still arriving "
                                 "(local egress choked?) - keeping the session up to "
                              << ::flat_path::k_ctrl_grace.count() << " ms for the control connection to reconnect"sv;
              {
                auto ptslg = _peer_to_session.lock();
                _peer_to_session->erase(session->control.peer);
              }
              enet_peer_reset(session->control.peer);
              session->control.peer = nullptr;
              abr_forget_enet_rtt(session);  // §ABR-RTT-GUARD：不要讓遲到 ACK 撐大的 RTT 帶進重連後的 ABR
              session->pingTimeout = now_flat + ::flat_path::k_ctrl_step;
              break;
            }
          }
          // No more clients to send video data to ^_^
          if (session->state == session::state_e::RUNNING) {
            session::stop(*session);
          }
          break;
        case ENET_EVENT_TYPE_NONE:
          break;
      }
    }
  }

  namespace fec {
    using rs_t = util::safe_ptr<reed_solomon, [](reed_solomon *rs) {
      reed_solomon_release(rs);
    }>;

    // §PERF-R3（2026-11-26）：三塊緩衝改成 std::vector 並由 encode() 的 thread_local 實例重複使用。原本每個 FEC block
    // （每幀 1–4 次）都 make_unique 配置並清零 parity／header／指標陣列，用完即丟；內容每次都會整片覆寫（見 encode()），
    // 清零與配置都是白做。encode() 回傳的參考只在同一執行緒下一次呼叫 encode() 之前有效（呼叫端在同一輪 block 就送完）。
    struct fec_t {
      size_t data_shards = 0;
      size_t nr_shards = 0;
      size_t percentage = 0;

      size_t blocksize = 0;
      size_t prefixsize = 0;
      std::vector<char> shards;
      std::vector<char> headers;
      std::vector<uint8_t *> shards_p;

      std::vector<platf::buffer_descriptor_t> payload_buffers;

      char *data(size_t el) {
        return (char *) shards_p[el];
      }

      char *prefix(size_t el) {
        return prefixsize ? &headers[el * prefixsize] : nullptr;
      }

      size_t size() const {
        return nr_shards;
      }
    };

    // §TLS-EXIT（2026-12-09）：encode() 重複使用的狀態（輸出緩衝＋Reed-Solomon 編碼矩陣）由呼叫端持有，
    // 不再是 static thread_local。MinGW 上 thread_local 物件的解構子在 emutls 已經 free 掉物件儲存區之後才跑：
    // winpthreads 的執行緒外殼在執行緒函式回傳後先跑 pthread key 解構子（emutls_destroy 釋放這條執行緒所有
    // thread_local 的儲存區），_endthreadex 之後 mingw-w64 CRT 的 TLS callback（tls_atexit.c）才拿原位址呼叫解構子
    // ＝每次執行緒結束都 use-after-free。2.0.545 場次結束時 videoBroadcast 執行緒結束，~fec_t 讀 this+0x70 就 AV
    // （0xc0000005、位移 0x21a8728）。改成 videoBroadcastThread 的區域變數，執行緒函式回傳時照一般 RAII 解構。
    struct encoder_t {
      fec_t out;
      rs_t rs {nullptr};
      int rs_data_shards = 0;
      int rs_parity_shards = 0;
    };

    static fec_t &encode(encoder_t &enc, const std::string_view &payload, size_t blocksize, size_t fecpercentage, size_t minparityshards, size_t prefixsize) {
      // §PERF-R3（2026-11-26）：重複使用呼叫端的實例（容量留著），見 fec_t 的說明
      auto &out = enc.out;
      // 不合法的輸入回空結果（與原本的 return {} 相同：0 片、沒有 payload 描述、沒有 header）
      auto empty_result = [&]() -> fec_t & {
        out.data_shards = 0;
        out.nr_shards = 0;
        out.percentage = 0;
        out.blocksize = 0;
        out.prefixsize = 0;
        out.shards.clear();
        out.headers.clear();
        out.shards_p.clear();
        out.payload_buffers.clear();
        return out;
      };
      if (blocksize == 0) {
        return empty_result();
      }
      auto payload_size = payload.size();

      auto pad = payload_size % blocksize != 0;

      auto aligned_data_shards = payload_size / blocksize;
      auto data_shards = aligned_data_shards + (pad ? 1 : 0);
      if (data_shards == 0) {
        return empty_result();
      }
      auto parity_shards = (data_shards * fecpercentage + 99) / 100;

      // increase the FEC percentage for this frame if the parity shard minimum is not met
      if (parity_shards < minparityshards && fecpercentage != 0) {
        // §REVIEW-1111：Reed-Solomon 一個區塊最多 255 片；超過時 reed_solomon_new 回空指標，下面直接解參考
        parity_shards = data_shards < DATA_SHARDS_MAX ? std::min<size_t>(minparityshards, DATA_SHARDS_MAX - data_shards) : 0;
        fecpercentage = (100 * parity_shards) / data_shards;

        BOOST_LOG(verbose) << "Increasing FEC percentage to "sv << fecpercentage << " to meet parity shard minimum"sv << std::endl;
      }

      auto nr_shards = data_shards + parity_shards;

      // If we need to store a zero-padded data shard, allocate that first to
      // to keep the shards in order and reduce buffer fragmentation
      auto parity_shard_offset = pad ? 1 : 0;
      // §PERF-R3（2026-11-26）：resize 只在變大時配置。不需要清零：補零的那一片下面 memcpy＋memset 整片寫滿，
      // parity 片由 reed_solomon_encode 的 gemm 先 memset 再累加（third-party/nanors/rs.c），header 片在加密時整片寫入
      // （iv＋frameNumber＋tag，struct 沒有填充位元組；不加密時 prefixsize＝0、一個位元組都不送）。
      auto &shards = out.shards;
      auto &shards_p = out.shards_p;
      auto &payload_buffers = out.payload_buffers;
      shards.resize((parity_shard_offset + parity_shards) * blocksize);
      shards_p.resize(nr_shards);
      payload_buffers.clear();
      // header 緩衝至少留 1 個位元組：原本 make_unique<char[]>(0) 也是非空指標，platf::send_batch 以 headers 是否為空
      // 決定走「每包 header＋payload 交錯」還是「連續 payload」路徑，必須維持非空才與原本走同一條路徑
      out.headers.resize(std::max<size_t>(nr_shards * prefixsize, 1));

      // Point into the payload buffer for all except the final padded data shard
      auto next = const_cast<char *>(payload.data());
      for (auto x = 0; x < aligned_data_shards; ++x) {
        shards_p[x] = (uint8_t *) next;
        next += blocksize;
      }
      payload_buffers.emplace_back(payload.data(), aligned_data_shards * blocksize);

      // If the last data shard needs to be zero-padded, we must use the shards buffer
      if (pad) {
        shards_p[aligned_data_shards] = (uint8_t *) &shards[0];

        // GCC doesn't figure out that std::copy_n() can be replaced with memcpy() here
        // and ends up compiling a horribly slow element-by-element copy loop, so we
        // help it by using memcpy()/memset() directly.
        auto copy_len = std::min<size_t>(blocksize, (payload.data() + payload.size()) - next);
        std::memcpy(shards_p[aligned_data_shards], next, copy_len);
        if (copy_len < blocksize) {
          // Zero any additional space after the end of the payload
          std::memset(shards_p[aligned_data_shards] + copy_len, 0, blocksize - copy_len);
        }
      }

      // Add a payload buffer describing the shard buffer
      payload_buffers.emplace_back(shards.data(), shards.size());

      if (fecpercentage != 0) {
        // Point into our allocated buffer for the parity shards
        for (auto x = 0; x < parity_shards; ++x) {
          shards_p[data_shards + x] = (uint8_t *) &shards[(parity_shard_offset + x) * blocksize];
        }

        // [VIPLE-PERF] Cache the Reed-Solomon context across encode() calls.
        // encode() is invoked 1-4× per frame (once per FEC block); consecutive
        // blocks nearly always use the same (data_shards, parity_shards) pair.
        // reed_solomon_encode() only reads the encoding matrix via gemm(), so
        // reuse across calls is safe.
        // §TLS-EXIT：快取放在呼叫端的 encoder_t（原本是 static thread_local，見 encoder_t 的說明）
        if ((int) data_shards != enc.rs_data_shards || (int) parity_shards != enc.rs_parity_shards) {
          enc.rs.reset(reed_solomon_new((int) data_shards, (int) parity_shards));
          enc.rs_data_shards = (int) data_shards;
          enc.rs_parity_shards = (int) parity_shards;
        }

        if (!enc.rs) {
          // 片數組合不合法（不該發生：上游已限制每區塊的資料片數）：這一塊不送，不要對空指標編碼
          enc.rs_data_shards = enc.rs_parity_shards = 0;
          return empty_result();
        }
        reed_solomon_encode(enc.rs.get(), shards_p.data(), (int) nr_shards, (int) blocksize);
      }

      out.data_shards = data_shards;
      out.nr_shards = nr_shards;
      out.percentage = fecpercentage;
      out.blocksize = blocksize;
      out.prefixsize = prefixsize;
      return out;
    }
  }  // namespace fec

  /**
   * @brief Combines two buffers and inserts new buffers at each slice boundary of the result.
   * @param result Output buffer — resized (never shrunk) to fit. Capacity is
   *               reused across calls, avoiding per-frame heap allocation.
   * @param insert_size The number of bytes to insert.
   * @param slice_size The number of bytes between insertions.
   * @param data1 The first data buffer.
   * @param data2 The second data buffer.
   */
  void concat_and_insert(std::vector<uint8_t> &result, uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2) {
    if (slice_size == 0) {
      result.clear();
      return;
    }
    auto data_size = data1.size() + data2.size();
    auto pad = data_size % slice_size != 0;
    auto elements = data_size / slice_size + (pad ? 1 : 0);

    result.resize(elements * insert_size + data_size);

    auto next = std::begin(data1);
    auto end = std::end(data1);
    for (auto x = 0; x < elements; ++x) {
      void *p = &result[x * (insert_size + slice_size)];

      // For the last iteration, only copy to the end of the data
      if (x == elements - 1) {
        slice_size = data_size - (x * slice_size);
      }

      // Test if this slice will extend into the next buffer
      if (next + slice_size > end) {
        // Copy the first portion from the first buffer
        auto copy_len = end - next;
        std::memcpy((char *) p + insert_size, next, copy_len);

        // Copy the remaining portion from the second buffer
        next = std::begin(data2);
        end = std::end(data2);
        std::memcpy((char *) p + copy_len + insert_size, next, slice_size - copy_len);
        next += slice_size - copy_len;
      } else {
        std::memcpy((char *) p + insert_size, next, slice_size);
        next += slice_size;
      }
    }
  }

  std::vector<uint8_t> replace(const std::string_view &original, const std::string_view &old, const std::string_view &_new) {
    if (old.empty()) {
      return {original.begin(), original.end()};
    }
    std::vector<uint8_t> replaced;
    if (original.size() + _new.size() >= old.size()) {
      replaced.reserve(original.size() + _new.size() - old.size());
    } else {
      replaced.reserve(original.size());
    }

    auto begin = std::begin(original);
    auto end = std::end(original);
    auto next = std::search(begin, end, std::begin(old), std::end(old));

    std::copy(begin, next, std::back_inserter(replaced));
    if (next != end) {
      std::copy(std::begin(_new), std::end(_new), std::back_inserter(replaced));
      std::copy(next + old.size(), end, std::back_inserter(replaced));
    }

    return replaced;
  }

  /**
   * @brief Pass gamepad feedback data back to the client.
   * @param session The session object.
   * @param msg The message to pass.
   * @return 0 on success.
   */
  int send_feedback_msg(session_t *session, platf::gamepad_feedback_msg_t &msg) {
    if (!session || !session->broadcast_ref || !session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send gamepad feedback data, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    std::string payload;
    if (msg.type == platf::gamepad_feedback_e::rumble) {
      control_rumble_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble;

      plaintext.useless = 0xC0FFEE;
      plaintext.id = util::endian::little(msg.id);
      plaintext.lowfreq = util::endian::little(data.lowfreq);
      plaintext.highfreq = util::endian::little(data.highfreq);

      BOOST_LOG(verbose) << "Rumble: "sv << msg.id << " :: "sv << util::hex(data.lowfreq).to_string_view() << " :: "sv << util::hex(data.highfreq).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::rumble_triggers) {
      control_rumble_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_TRIGGER_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble_triggers;

      plaintext.id = util::endian::little(msg.id);
      plaintext.left = util::endian::little(data.left_trigger);
      plaintext.right = util::endian::little(data.right_trigger);

      BOOST_LOG(verbose) << "Rumble triggers: "sv << msg.id << " :: "sv << util::hex(data.left_trigger).to_string_view() << " :: "sv << util::hex(data.right_trigger).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_motion_event_state) {
      control_set_motion_event_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_MOTION_EVENT];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.motion_event_state;

      plaintext.id = util::endian::little(msg.id);
      plaintext.reportrate = util::endian::little(data.report_rate);
      plaintext.type = data.motion_type;

      BOOST_LOG(verbose) << "Motion event state: "sv << msg.id << " :: "sv << util::hex(data.report_rate).to_string_view() << " :: "sv << util::hex(data.motion_type).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_rgb_led) {
      control_set_rgb_led_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_RGB_LED];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rgb_led;

      plaintext.id = util::endian::little(msg.id);
      plaintext.r = data.r;
      plaintext.g = data.g;
      plaintext.b = data.b;

      BOOST_LOG(verbose) << "RGB: "sv << msg.id << " :: "sv << util::hex(data.r).to_string_view() << util::hex(data.g).to_string_view() << util::hex(data.b).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_adaptive_triggers) {
      control_adaptive_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_ADAPTIVE_TRIGGERS];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      plaintext.id = util::endian::little(msg.id);
      plaintext.event_flags = msg.data.adaptive_triggers.event_flags;
      plaintext.type_left = msg.data.adaptive_triggers.type_left;
      std::ranges::copy(msg.data.adaptive_triggers.left, plaintext.left);
      plaintext.type_right = msg.data.adaptive_triggers.type_right;
      std::ranges::copy(msg.data.adaptive_triggers.right, plaintext.right);

      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::sc_hid_feature_request) {
      control_sc_hid_feature_req_t plaintext {};
      plaintext.header.type = packetTypes[IDX_SC_HID_FEATURE_REQ];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);
      plaintext.reportId = msg.data.sc_hid_feature.reportId;
      plaintext.op = msg.data.sc_hid_feature.op;
      plaintext.seq = msg.data.sc_hid_feature.seq;
      plaintext.queryLen = msg.data.sc_hid_feature.queryLen;
      for (int i = 0; i < 64; i++) plaintext.query[i] = msg.data.sc_hid_feature.query[i];

      // 同一筆事件 input.cpp 已經印過「Steam feature → client」（握手取證 G4 看那一行），這裡只留 debug。
      // driver 端的節流只管 GET；client 沒有實體 SC 時 Steam 等不到回應，SET 每秒重送 5～24 筆、整場不停。
      BOOST_LOG(debug) << "[SC-HID] Sending feature request to client: reportId=0x"sv
                       << util::hex(msg.data.sc_hid_feature.reportId).to_string_view()
                       << " op="sv << (unsigned)msg.data.sc_hid_feature.op
                       << " seq="sv << (unsigned)msg.data.sc_hid_feature.seq;

      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else {
      BOOST_LOG(error) << "Unknown gamepad feedback message type"sv;
      return -1;
    }

    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send gamepad feedback to ["sv << addr << ':' << port << ']';

      return -1;
    }

    return 0;
  }

  int send_hdr_mode(session_t *session, video::hdr_info_t hdr_info) {
    if (!session || !session->broadcast_ref || !session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send HDR mode, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    control_hdr_mode_t plaintext {};
    plaintext.header.type = packetTypes[IDX_HDR_MODE];
    plaintext.header.payloadLength = sizeof(control_hdr_mode_t) - sizeof(control_header_v2);

    plaintext.enabled = hdr_info->enabled;
    plaintext.metadata = hdr_info->metadata;

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send HDR mode to ["sv << addr << ':' << port << ']';

      return -1;
    }

    BOOST_LOG(debug) << "Sent HDR mode: " << hdr_info->enabled;
    return 0;
  }

  /**
   * @brief §AUD-MON：把一筆音訊擷取狀態送給 client（control 執行緒，RELIABLE）。
   */
  static int send_audio_status(session_t *session, int state) {
    if (!session || !session->broadcast_ref || !session->control.peer) {
      return -1;
    }

    control_audio_status_t plaintext {};
    plaintext.header.type = VIPLE_AUDIO_STATUS_PTYPE;
    plaintext.header.payloadLength = sizeof(control_audio_status_t) - sizeof(control_header_v2);
    plaintext.version = 1;
    plaintext.state = (std::uint8_t) state;

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      BOOST_LOG(warning) << "[VIPLE-AUD-MON] couldn't send audio status "sv << state << " to client"sv;
      return -1;
    }

    BOOST_LOG(info) << "[VIPLE-AUD-MON] sent audio status "sv << state << " to client"sv;
    return 0;
  }

  /**
   * @brief §LOGFIX-1215 LD-038／LD-007：每 2 秒把主機端的音訊事實送給 client（control 執行緒，RELIABLE，0x5512）。
   *
   * client 拿這些累計數跟自己的接收數比對，才分得出「主機沒聲音」（Windows 靜音時本來就不送封包）與
   * 「音訊在半路不見了」。這裡只回報、不做任何恢復動作。
   */
  static void audio_heartbeat_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    constexpr auto k_interval = 2s;
    constexpr auto k_log_interval = 60s;
    if (!session || !session->broadcast_ref || !session->control.peer) {
      return;
    }
    auto &ctl = session->control;
    if (ctl.audio_hb_started && now - ctl.audio_hb_at < k_interval) {
      return;
    }
    ctl.audio_hb_at = now;

    auto &tx = session->audio.tx;
    audio_hb::report_t r;
    r.encoded = tx.encoded.load(std::memory_order_relaxed);
    r.to_quic = tx.toQuic.load(std::memory_order_relaxed);
    r.quic_refused = tx.quicRefused.load(std::memory_order_relaxed);
    r.udp = tx.udp.load(std::memory_order_relaxed);
    r.dropped = tx.dropped.load(std::memory_order_relaxed);
    r.last_rtp_seq = tx.lastSeq.load(std::memory_order_relaxed);
    if (const auto &cs = session->audio.captureStats) {
      r.capture_state = cs->state.load(std::memory_order_relaxed);
      if (r.capture_state == audio_hb::capture_running) {
        r.tick_age_ms = audio_hb::clamp_age_ms(audio::capture_clock_ms() - cs->last_tick_ms.load(std::memory_order_relaxed));
      }
      if (cs->continuous.load(std::memory_order_relaxed)) {
        r.flags |= audio_hb::flag_continuous;
      }
    }
#ifdef VIPLE_MPQUIC
    if (tx.viaQuic.load(std::memory_order_relaxed) && quic_server::g_listener) {
      // 跟 audioBroadcastThread 同樣的找法：先用音訊位址，查不到再用影像位址
      auto qs = quic_session_for(session, peer_snapshot(session, socket_e::audio).address());
      if (!qs) {
        qs = quic_session_for(session, peer_snapshot(session, socket_e::video).address());
      }
      if (qs) {
        const auto qst = qs->audioQueueStats();
        r.flags |= audio_hb::flag_quic;
        if (qst.starving) {
          r.flags |= audio_hb::flag_qstarve;
        }
        r.quic_left = (std::uint32_t) qst.left;
      }
    }
#endif

    control_audio_heartbeat_t plaintext {};
    plaintext.header.type = VIPLE_AUDIO_HEARTBEAT_PTYPE;
    plaintext.header.payloadLength = sizeof(control_audio_heartbeat_t) - sizeof(control_header_v2);
    audio_hb::encode(r, plaintext.body);

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    const bool failed = session->broadcast_ref->control_server.send(payload, session->control.peer);

    // log：第一則印一次，之後每 60 秒一行（給成對場次對帳用），送不出去也在同一個節奏裡講
    if (!ctl.audio_hb_started || now - ctl.audio_hb_log_at >= k_log_interval) {
      ctl.audio_hb_log_at = now;
      BOOST_LOG(info) << "[VIPLE-AUDIO-HB] "sv << (ctl.audio_hb_started ? "heartbeat"sv : "audio heartbeat (0x5512) started, every 2 s:"sv)
                      << " capture="sv << (int) r.capture_state << " tickAgeMs="sv << r.tick_age_ms
                      << " flags=0x"sv << util::hex(r.flags).to_string_view()
                      << " encoded="sv << r.encoded << " toQuic="sv << r.to_quic << " quicRefused="sv << r.quic_refused
                      << " udp="sv << r.udp << " dropped="sv << r.dropped << " quicLeft="sv << r.quic_left
                      << " rtpSeq="sv << r.last_rtp_seq << (failed ? " (send failed)"sv : ""sv);
    }
    ctl.audio_hb_started = true;
  }

  /**
   * @brief §SRV-LIMIT：把一個視窗的擷取／編碼判定送給 client（control 執行緒）。判定變了才印 log。
   */
  static int send_capture_status(session_t *session, const cap_verdict::status_t &st) {
    if (!session || !session->broadcast_ref || !session->control.peer) {
      return -1;
    }

    control_capture_status_t plaintext {};
    plaintext.header.type = VIPLE_CAPTURE_STATUS_PTYPE;
    plaintext.header.payloadLength = sizeof(control_capture_status_t) - sizeof(control_header_v2);
    plaintext.version = 1;
    plaintext.verdict = st.verdict;
    plaintext.flags = st.flags;
    plaintext.target_fps = util::endian::little(st.target_fps);
    plaintext.new_fps_x10 = util::endian::little(st.new_fps_x10);
    plaintext.sent_fps_x10 = util::endian::little(st.sent_fps_x10);
    plaintext.busy_p95_x10 = util::endian::little(st.busy_p95_x10);

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      BOOST_LOG(warning) << "[VIPLE-SRV-LIMIT] couldn't send capture status to client"sv;
      return -1;
    }

    if (session->control.capture_status_logged != st.verdict) {
      session->control.capture_status_logged = st.verdict;
      BOOST_LOG(info) << "[VIPLE-SRV-LIMIT] sent capture status verdict="sv << cap_verdict::name(static_cast<cap_verdict::verdict_e>(st.verdict))
                      << " newFps="sv << st.new_fps_x10 / 10.0 << " sentFps="sv << st.sent_fps_x10 / 10.0 << " target="sv << st.target_fps
                      << " busyP95Ms="sv << st.busy_p95_x10 / 10.0 << " eventDriven="sv << ((st.flags & cap_verdict::flag_event_driven) ? 1 : 0);
    }
    return 0;
  }

  /**
   * @brief §BROWSER-CURSOR：游標狀態變了就告訴瀏覽器閘道（control 執行緒，RELIABLE，0x5514）。
   */
  static void cursor_state_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    auto &ctl = session->control;
    if (!ctl.cursor_watch || !session->broadcast_ref || !ctl.peer) {
      return;
    }
    const auto state = ctl.cursor_watch->state();
    if (!state || state == ctl.cursor_sent) {
      return;
    }

    control_cursor_state_t plaintext {};
    plaintext.header.type = VIPLE_CURSOR_STATE_PTYPE;
    plaintext.header.payloadLength = sizeof(control_cursor_state_t) - sizeof(control_header_v2);
    plaintext.version = 1;
    plaintext.state = static_cast<std::uint8_t>(*state);

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    if (session->broadcast_ref->control_server.send(payload, ctl.peer)) {
      return;  // 下一圈再試
    }
    ctl.cursor_sent = state;
    ++ctl.cursor_changes;
    // 有的遊戲會一直藏了又放出來，log 不可以跟著洗版
    if (ctl.cursor_changes == 1 || now - ctl.cursor_log_at >= 10s) {
      ctl.cursor_log_at = now;
      BOOST_LOG(info) << "[VIPLE-BROWSER] cursor "sv << cursor_visibility::name(*state) << " (change "sv << ctl.cursor_changes << ')';
    }
  }

  // ── VipleStream 2.0 §VR（M1a）：控制通道（docs/vr_protocol.md §4.3、§4.5）──────

  /**
   * @brief 送出一則 0x5508 VR_S2C（TLV）。只能在 control 執行緒呼叫：encode_control
   *        會動 control.seq／outgoing_iv，ENet 也不是 thread-safe。
   *
   * reliable 走 channel 0 RELIABLE；其餘走 VIPLE_VR_CTRL_CHANNEL＋UNSEQUENCED（§F4 的
   * send overload；peer 的 channel 數不夠時該 overload 會退回 channel 0）。
   */
  static int send_vr_s2c(session_t *session, const ::vr::s2c_msg_t &msg) {
    if (!session->control.peer || msg.tlv.empty() || msg.tlv.size() > VIPLE_VR_MAX_CTRL_PAYLOAD) {
      return -1;
    }

    std::array<std::uint8_t, sizeof(control_header_v2) + VIPLE_VR_MAX_CTRL_PAYLOAD> plaintext;
    auto *header = (control_header_v2 *) plaintext.data();
    header->type = VIPLE_VR_PTYPE_S2C;
    header->payloadLength = (std::uint16_t) msg.tlv.size();
    std::copy(msg.tlv.begin(), msg.tlv.end(), plaintext.begin() + sizeof(control_header_v2));

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(control_header_v2) + VIPLE_VR_MAX_CTRL_PAYLOAD) + crypto::cipher::tag_size>
      encrypted_payload;

    auto payload = encode_control(session, std::string_view {(const char *) plaintext.data(), sizeof(control_header_v2) + msg.tlv.size()}, encrypted_payload);
    if (payload.empty()) {
      return -1;
    }

    return session->broadcast_ref->control_server.send(
      payload,
      session->control.peer,
      msg.reliable ? 0 : VIPLE_VR_CTRL_CHANNEL,
      msg.reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED
    );
  }

  /**
   * @brief 非 VR session 收到 VR ptype：丟棄，每個 session 只記一次 log。
   */
  static void vr_drop_non_vr(session_t *session, std::uint16_t type) {
    if (!session->vrDropLogged.exchange(true)) {
      BOOST_LOG(warning) << "[VIPLE-VR-SESSION] dropping VR control message 0x"sv << util::hex(type).to_string_view()
                         << " on a non-VR session (logged once per session)"sv;
    }
  }

  // §HOTSPOT-LINUX（2026-12-07）：會自己加入頭盔熱點的平台。Windows 用 wlanapi；Linux 用 NetworkManager（vr_linux_hotspot.cpp）。
  // macOS、FreeBSD 仍回 UNSUPPORTED。
#if defined(_WIN32) || defined(__linux__)
  #define VIPLE_HOTSPOT_JOIN 1
#else
  #define VIPLE_HOTSPOT_JOIN 0
#endif

  // §HOTSPOT-ADAPT：等著交給背景執行緒的那一則熱點資訊（只留最新的一份）。原本是 vr_hotspot_info_received 裡的
  // static，搬出來是因為 HOTSPOT_STATE CLOSED 要能把還沒處理的那一則拿掉
  struct hotspot_req_t {
    VIPLE_VR_TLV_HOTSPOT_INFO info;
    std::string ssid;
    std::string key;
    std::uint32_t req_gen = 0;  // 審查 11-21：排程當下的世代，交給 vr_hotspot_connect，不在函式裡重讀全域
  };
  static std::mutex hotspot_mtx;
  static bool hotspot_running = false;
  static std::optional<hotspot_req_t> hotspot_next;

  // §HOTSPOT-JOIN（2026-11-26）：查詢、連線、網卡位址三條背景執行緒以前 detach。
  // server 關閉、hotspot_mtx 與平台的熱點靜態物件解構之後，它們還會醒來去碰。
  // 控制代碼放在不釋放的堆積上（跟網卡位址快照一樣），atexit 在那些靜態物件解構前 join。
  // 平常串流結束不在這裡等，避免把「等網卡回來」拖進場次拆除。
  struct hotspot_bg_t {
    std::mutex mtx;
    std::atomic<bool> stop {false};  // 關閉：不要再排新工作，迴圈看到就離開
    bool joined = false;  // 已做過匯合，atexit 與 end_broadcast 都可能進來
    std::mutex sleep_mtx;
    std::condition_variable sleep_cv;  // 網卡位址執行緒的 1 秒睡眠；stop 時叫醒
    std::thread connect;
    std::atomic<bool> connect_busy {false};  // 正在 vr_hotspot_connect（可能卡在平台的 1 秒睡眠）
    struct query_slot_t {
      std::thread thr;
      std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<query_slot_t> queries;
    std::thread addrs;
  };

  static hotspot_bg_t &hotspot_bg() {
    static hotspot_bg_t *const inst = new hotspot_bg_t;
    return *inst;
  }

  static void hotspot_req_wipe(hotspot_req_t &req) {
    if (!req.key.empty()) {
#if defined(_WIN32)
      SecureZeroMemory(req.key.data(), req.key.size());
#else
      explicit_bzero(req.key.data(), req.key.size());
#endif
    }
#if defined(_WIN32)
    SecureZeroMemory(&req.info, sizeof(req.info));
#else
    explicit_bzero(&req.info, sizeof(req.info));
#endif
  }

  static void hotspot_bg_join();  // 定義在下面；atexit 與 server 關閉都會叫

  static void hotspot_bg_arm_atexit() {
    static std::once_flag once;
    std::call_once(once, [] {
      // 註冊時機在第一次拉起背景執行緒之後，早於行程結束。處理函式會比啟動前就建好的靜態物件先跑。
      std::atexit([] { hotspot_bg_join(); });
    });
  }

  static void hotspot_bg_reap_queries_locked(hotspot_bg_t &bg) {
    for (auto it = bg.queries.begin(); it != bg.queries.end();) {
      if (it->done->load(std::memory_order_acquire)) {
        if (it->thr.joinable()) {
          it->thr.join();  // 已經跑完，不會再拿 bg.mtx
        }
        it = bg.queries.erase(it);
      } else {
        ++it;
      }
    }
  }

  // 連線執行緒：一次只跑一則，做完再看有沒有下一則。stop 之後不再開新的 vr_hotspot_connect。
  static void hotspot_connect_thread_main() {
    platf::set_thread_name("vr_hotspot_conn");
    for (;;) {
      std::optional<hotspot_req_t> req;
      {
        std::lock_guard hlk2(hotspot_mtx);
        if (hotspot_bg().stop.load(std::memory_order_acquire) || !hotspot_next) {
          // §HOTSPOT-JOIN（2026-11-26）：關閉時把還沒送去連的金鑰清掉，不要留到靜態物件解構。
          if (hotspot_next) {
            hotspot_req_wipe(*hotspot_next);
            hotspot_next.reset();
          }
          hotspot_running = false;
          return;
        }
        req = std::move(*hotspot_next);
        hotspot_req_wipe(*hotspot_next);  // §REVIEW-1215 SV-R022：同類——搬走後 info 結構裡還留著一份金鑰，reset 前清零
        hotspot_next.reset();
        hotspot_bg().connect_busy.store(true, std::memory_order_release);
      }
      platf::vr_hotspot_connect(req->info.version, req->info.authType, req->info.band, req->info.channel, std::move(req->ssid), std::move(req->key), req->req_gen);
      hotspot_bg().connect_busy.store(false, std::memory_order_release);
    }
  }

  // §HOTSPOT-JOIN（2026-11-26）：server 關閉時把三條背景執行緒停下來並匯合。
  // 連線若卡在平台「等網卡回來」的 1 秒睡眠，把世代往前推，它下一次檢查就放棄（不寫快照、不 arm）。
  // 不呼叫 vr_hotspot_stop：那會當成頭盔把熱點關了，也會停掉已經連上、要跨場留著的看門狗。
  static void hotspot_bg_join() {
    auto &bg = hotspot_bg();
    std::thread connect;
    std::vector<hotspot_bg_t::query_slot_t> queries;
    std::thread addrs;
    {
      std::lock_guard lk(bg.mtx);
      if (bg.joined) {
        return;
      }
      bg.joined = true;
      {
        std::lock_guard sl(bg.sleep_mtx);
        bg.stop.store(true, std::memory_order_release);
      }
      bg.sleep_cv.notify_all();
      connect = std::move(bg.connect);
      queries.swap(bg.queries);
      addrs = std::move(bg.addrs);
    }
    const bool any = connect.joinable() || addrs.joinable() || !queries.empty();
    if (any) {
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] server shutdown - joining background threads"sv;
    }
#if VIPLE_HOTSPOT_JOIN
    if (connect.joinable()) {
      bool busy = false;
      {
        std::lock_guard hlk(hotspot_mtx);
        busy = bg.connect_busy.load(std::memory_order_acquire);
      }
      // 只在它已經進了 vr_hotspot_connect 時推世代。還沒進去的會看到 stop，自己離開。
      if (busy) {
        platf::vr_hotspot_expect();
      }
    }
#endif
    if (connect.joinable()) {
      connect.join();
    }
    for (auto &q : queries) {
      if (q.thr.joinable()) {
        q.thr.join();
      }
    }
    if (addrs.joinable()) {
      addrs.join();
    }
    {
      std::lock_guard hlk(hotspot_mtx);
      if (hotspot_next) {
        hotspot_req_wipe(*hotspot_next);
        hotspot_next.reset();
      }
      hotspot_running = false;
    }
  }

  // §HOTSPOT-ADAPT：這一則（INFO 或 QUERY）在這裡就有答案的情況。回傳 0＝要問平台
  static std::uint8_t vr_hotspot_local_state(session_t *session) {
#if VIPLE_HOTSPOT_JOIN
    if (!config::vr.hotspot_autoconnect) {
      return VIPLE_VR_HS_DISABLED;
    }
    if (session->tsPathGen != 0) {
      return VIPLE_VR_HS_REMOTE;
    }
    return 0;
#else
    (void) session;
    return VIPLE_VR_HS_UNSUPPORTED;
#endif
  }

  // §HOTSPOT-ADAPT：新的一輪（收到 INFO 或 QUERY）。local≠0＝狀態在這裡就決定了；否則記下平台快照目前的序號。
  // 回傳排程當下的 req_gen（非 Windows 或狀態在這裡就決定時是 0）。審查 11-21：這個值要一路傳進 query／connect。
  // enable_report：這一則就要開始認回報（INFO version ≥ 2）。跟 local／base_seq 同一把鎖寫完，避免只看到 report。
  static std::uint32_t vr_hotspot_round_begin(session_t *session, std::uint8_t local, bool enable_report) {
    auto &hs = session->hotspot;
    // §HOTSPOT-JOIN（2026-11-26）：local 先寫、base_seq 後寫時，另一條執行緒會把上一輪快照當成這一輪。
    // expect 只加世代、不開 WLAN，放在同一把鎖裡，兩則同時到才不會交叉覆寫。
    std::lock_guard lk(hs.mu);
    if (enable_report) {
      hs.report.store(true);
    }
    hs.local.store(local);
    hs.watch.store(false);  // C04：新的一輪先不續命；真的交給 vr_hotspot_connect 時才打開
    std::uint32_t gen = 0;
#if VIPLE_HOTSPOT_JOIN
    if (local == 0) {
      const auto exp = platf::vr_hotspot_expect();
      hs.base_seq.store(exp.seq);
      gen = exp.gen;
    }
#endif
    hs.closed.store(false);
    hs.gen.fetch_add(1);
    return gen;
  }

  // §HOTSPOT-ADAPT：C2S HOTSPOT_STATE（VR 與平面場次共用）。body 至少 sizeof(VIPLE_VR_TLV_HOTSPOT_STATE)
  static void vr_hotspot_state_received(session_t *session, const std::uint8_t *body) {
    VIPLE_VR_TLV_HOTSPOT_STATE st {};
    std::memcpy(&st, body, sizeof(st));
    auto &hs = session->hotspot;
    if (st.state == VIPLE_VR_HOTSPOT_STATE_CLOSED) {
      // 頭盔的熱點關了（或這一場不開）：還沒處理的熱點資訊拿掉、重試與看門狗立刻停、這一輪不再回報
      {
        // §HOTSPOT-JOIN（2026-11-26）：report 與 closed 要一起看到，不然狀態回報會在「已關」之前多送一則。
        std::lock_guard lk(hs.mu);
        hs.report.store(true);
        hs.closed.store(true);
        hs.watch.store(false);  // C04
      }
      {
        std::lock_guard hlk(hotspot_mtx);
        if (hotspot_next) {
          hotspot_req_wipe(*hotspot_next);
          hotspot_next.reset();
        }
        hs.queued_gen.store(0, std::memory_order_release);  // 審查 11-21：這一則已經作廢，session 結束不要再拿它去標世代
      }
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] received state=closed from the client"sv;
#if VIPLE_HOTSPOT_JOIN
      platf::vr_hotspot_stop();
#endif
    } else if (st.state == VIPLE_VR_HOTSPOT_STATE_QUERY) {
      {
        // §HOTSPOT-JOIN（2026-11-26）：report 與後面 round_begin 寫的欄位同一把鎖，避免只寫到一半。
        std::lock_guard lk(hs.mu);
        hs.report.store(true);
      }
      const auto local = vr_hotspot_local_state(session);
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] received state=query from the client"sv;
      const auto hotspot_gen = vr_hotspot_round_begin(session, local, false);
#if VIPLE_HOTSPOT_JOIN
      if (local == 0) {
        // 審查 11-21：世代在排程當下就綁進這條執行緒。進 vr_hotspot_query 才讀全域 req_gen 的話，
        // 晚一步執行的查詢會把後到的 HOTSPOT_INFO 的世代標成 closed。
        // §HOTSPOT-JOIN（2026-11-26）：不再 detach。關掉時還在列舉網卡的話，要能 join，避免碰已解構的靜態物件。
        auto done = std::make_shared<std::atomic<bool>>(false);
        auto &bg = hotspot_bg();
        std::lock_guard lk(bg.mtx);
        if (!bg.stop.load(std::memory_order_acquire) && !bg.joined) {
          hotspot_bg_reap_queries_locked(bg);
          bg.queries.reserve(bg.queries.size() + 1);
          // §HOTSPOT-JOIN（2026-11-26）：先登記 atexit 再建立。登記失敗時還沒有可匯合的執行緒，解構才不會 terminate。
          hotspot_bg_arm_atexit();
          hotspot_bg_t::query_slot_t slot;
          slot.done = std::move(done);
          slot.thr = std::thread([hotspot_gen, done = slot.done] {
            platf::set_thread_name("vr_hotspot_query");
            if (!hotspot_bg().stop.load(std::memory_order_acquire)) {
              platf::vr_hotspot_query(hotspot_gen);  // 會開 WLAN handle，不可卡住 control 執行緒
            }
            done->store(true, std::memory_order_release);
          });
          bg.queries.push_back(std::move(slot));
        }
      }
#endif
    } else {
      // 不認得的狀態：跟以前一樣只記住「這個 client 會認回報」
      std::lock_guard lk(hs.mu);
      hs.report.store(true);
    }
  }

  // §HOTSPOT-ADAPT：把 host 這一端的熱點狀態送給頭盔。只在 control 執行緒呼叫（send_vr_s2c 的限制）。
  // 狀態改變時送一則，之後每 5 秒重送同一則（reliable；只有改變時記 log）。舊 client（沒送過 version 2）一則都不送
  static void vr_hotspot_status_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    auto &hs = session->hotspot;
    VIPLE_VR_TLV_HOTSPOT_STATUS st {};
    st.version = 1;
    std::uint32_t seq = 0;
    std::uint32_t gen = 0;
    bool changed = false;
    {
      // §HOTSPOT-JOIN（2026-11-26）：送出紀錄不是 atomic，而且要跟 local／base_seq 同一輪一起讀。
      // 送出本身不拿鎖，避免卡住另一條執行緒上的熱點訊息。
      std::lock_guard lk(hs.mu);
      if (!hs.report.load(std::memory_order_relaxed) || hs.closed.load(std::memory_order_relaxed) || now - hs.polled_at < 200ms) {
        return;
      }
      hs.polled_at = now;
      gen = hs.gen.load();
      if (const auto local = hs.local.load(); local != 0) {
        st.state = local;
      } else {
#if VIPLE_HOTSPOT_JOIN
        const auto snap = platf::vr_hotspot_status();
        if (snap.state == 0 || snap.seq == hs.base_seq.load()) {
          return;  // 這一輪還沒有結果（背景執行緒還在挑介面、建設定檔）
        }
        seq = snap.seq;
        st.state = snap.state;
        st.flags = snap.flags;
        st.attempts = snap.attempts;
        st.restarts = snap.restarts;
        st.elapsedDs = snap.elapsed_ds;
        st.wlanReason = snap.reason;
#else
        return;
#endif
      }
      if (gen == 0) {
        return;  // 還沒有任何一輪（只收過 CLOSED 之類）
      }
      changed = !hs.sent_any || gen != hs.sent_gen || seq != hs.sent_seq;
      if (!changed && now - hs.sent_at < 5s) {
        return;
      }
      hs.sent_at = now;  // 送不出去也等下一個 5 秒，不要每 200 ms 重試
    }
    ::vr::s2c_msg_t msg;
    msg.tlv.resize(2 + sizeof(st));
    msg.tlv[0] = VIPLE_VR_S2C_HOTSPOT_STATUS;
    msg.tlv[1] = (std::uint8_t) sizeof(st);
    std::memcpy(msg.tlv.data() + 2, &st, sizeof(st));
    msg.reliable = true;
    if (send_vr_s2c(session, msg)) {
      bool log_fail = false;
      {
        std::lock_guard lk(hs.mu);
        log_fail = hs.fail_logs < 3;
        if (log_fail) {
          ++hs.fail_logs;
        }
      }
      if (log_fail) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOTSPOT] could not send status state=" << (int) st.state;
      }
      return;
    }
    {
      std::lock_guard lk(hs.mu);
      hs.sent_any = true;
      hs.sent_gen = gen;
      hs.sent_seq = seq;
    }
    if (changed) {
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] status sent state=" << (int) st.state
                      << std::format(" flags=0x{:x} attempts={} restarts={} elapsed={:.1f}s reason=0x{:x}", (unsigned) st.flags, (unsigned) st.attempts,
                                     (unsigned) st.restarts, (unsigned) st.elapsedDs / 10.0, (std::uint32_t) st.wlanReason);
    }
  }

  // §HOTSPOT-FLAT：C2S HOTSPOT_INFO 的處理（VR 與平面場次共用）。body 至少 sizeof(VIPLE_VR_TLV_HOTSPOT_INFO)
  static void vr_hotspot_info_received(session_t *session, const std::uint8_t *body) {
    VIPLE_VR_TLV_HOTSPOT_INFO hotspot {};
    std::memcpy(&hotspot, body, sizeof(hotspot));
    if (hotspot.ssidLen > 0 && hotspot.ssidLen <= 32 && hotspot.keyLen > 0 && hotspot.keyLen <= 64) {
      // §HOTSPOT-ADAPT：version ≥ 2 的 client 認得 HOTSPOT_STATUS；新的一輪從這裡開始（要在交給背景執行緒之前）
      // §HOTSPOT-JOIN（2026-11-26）：report 與這一輪的 local／base_seq 在 round_begin 裡一起寫。
      const auto hotspot_gen = vr_hotspot_round_begin(session, vr_hotspot_local_state(session), hotspot.version >= VIPLE_VR_HOTSPOT_VERSION_2);
      std::string ssid(reinterpret_cast<const char *>(hotspot.ssid), hotspot.ssidLen);
      std::string key(reinterpret_cast<const char *>(hotspot.key), hotspot.keyLen);
      // §REVIEW-1215 SV-R022：金鑰沒交出去的離開路徑（經 Tailscale 連入、vr_hotspot_autoconnect 關閉、例外）原本不清零就釋放。
      // 離開這個區塊時清一次；已經 std::move 給 hotspot_next 的長度是 0，不做事。不影響任何連線行為。
      auto key_wipe = util::fail_guard([&key]() {
        if (!key.empty()) {
#if defined(_WIN32)
          SecureZeroMemory(key.data(), key.size());
#else
          explicit_bzero(key.data(), key.size());
#endif
        }
      });

      // 安全鐵律：log 只印 SSID 長度、金鑰長度（§LOGDROP-NAME 11-27：原本的前 3 個字元已足以辨識家用網路，拿掉）
      const char *band_name = (hotspot.band == VIPLE_VR_HOTSPOT_BAND_6GHZ || hotspot.band == 0) ? "6GHz" :
                              (hotspot.band == VIPLE_VR_HOTSPOT_BAND_5GHZ) ? "5GHz" : "2.4GHz";
      BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] received ssidlen=" << ssid.size() << " keylen=" << (int) hotspot.keyLen << " band=" << band_name;

      if (config::vr.hotspot_autoconnect && session->tsPathGen != 0) {
        // 11-04：client 經 Tailscale 連進來（人在外面）時頭盔熱點不在附近，連了也連不上，
        // 看門狗還會在 30 s 後重啟 host 的熱點網卡——這場不連、不監看
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] client is on Tailscale (remote) - not joining the headset hotspot this session"sv;
      } else if (config::vr.hotspot_autoconnect) {
        // 丟到背景執行緒處理（不可卡住 control 執行緒）
        // §REVIEW-1111：同時最多一條背景執行緒。原本每一則 HOTSPOT_INFO 都另起一條去連 Wi-Fi，client 連續送就一直堆
        // （每條都開 WLAN handle、可以跑好幾秒）。已經有一條在連時，把這一則記成「下一則」（只留最新的一份），
        // 那條做完會接著處理——client 只在內容改變時才送，所以不能直接丟掉。
        std::thread retired_connect;
        try {
          {
            std::lock_guard hlk(hotspot_mtx);
            // 審查 11-21：stop 先清掉佇列、場次已是 STOPPING 時，不能再把這一則排進去（否則清完才放上，結束後仍會 arm）。
            if (session->state.load(std::memory_order_acquire) == session::state_e::STOPPING) {
#if defined(_WIN32)
              SecureZeroMemory(key.data(), key.size());
#else
              explicit_bzero(key.data(), key.size());
#endif
            } else {
              session->hotspot.watch.store(true);  // C04：這一場 arm 的看門狗由這一場續命
              session->hotspot.queued_gen.store(hotspot_gen, std::memory_order_release);
              if (hotspot_next) {
                hotspot_req_wipe(*hotspot_next);  // §REVIEW-1215 SV-R022：被新的一則蓋掉的舊請求先清零（原本直接覆蓋）
              }
              hotspot_next = hotspot_req_t {hotspot, std::move(ssid), std::move(key), hotspot_gen};
              if (!hotspot_running) {
                // §HOTSPOT-JOIN（2026-11-26）：不再 detach。關閉時這條還在連線，要能 join。
                auto &bg = hotspot_bg();
                std::lock_guard blk(bg.mtx);
                if (!bg.stop.load(std::memory_order_acquire) && !bg.joined) {
                  // §HOTSPOT-JOIN（2026-11-26）：先登記 atexit 再建立。登記失敗時舊的還在 bg.connect，也不會留下可匯合的區域執行緒。
                  hotspot_bg_arm_atexit();
                  std::thread thr(hotspot_connect_thread_main);
                  // 上一條已結束才會進到這裡（hotspot_running 為 false）。出鎖再 join。
                  retired_connect = std::move(bg.connect);
                  bg.connect = std::move(thr);
                  hotspot_running = true;
                } else {
                  if (hotspot_next) {
                    hotspot_req_wipe(*hotspot_next);
                    hotspot_next.reset();
                  }
                  session->hotspot.watch.store(false);
                  session->hotspot.queued_gen.store(0, std::memory_order_release);
                }
              }
            }
          }
          if (retired_connect.joinable()) {
            // §HOTSPOT-JOIN（2026-11-26）：上一條已跑完，join 只收回控制代碼。不可在持有 hotspot_mtx 時做。
            retired_connect.join();
          }
        } catch (...) {
          // §HOTSPOT-JOIN（2026-11-26）：例外送出去之前先 join。可匯合的 std::thread 解構會 terminate。
          if (retired_connect.joinable()) {
            retired_connect.join();
          }
          throw;
        }
      } else {
        BOOST_LOG(info) << "[VIPLE-VR-HOTSPOT] vr_hotspot_autoconnect is disabled - not joining the headset hotspot"sv;
      }
    }
#if defined(_WIN32)
    SecureZeroMemory(&hotspot, sizeof(hotspot));
#else
    explicit_bzero(&hotspot, sizeof(hotspot));
#endif
  }

  // §VR-FEC-LOSS（2026-10-03，Frame 實測）：VR 的 FEC 跟著「救不回的幀」調，而不是跟著缺包數調。
  // 第二輪實測 584 s 有 124 幀救不回（每次靠 intra refresh 約 125 ms 才恢復），其中 44% 只差不到 10% 的
  // 封包、71% 差不到 20%——缺口是 Wi-Fi 一次聚合框（數十個封包、不到 1 ms）的損失，FEC 10% 補不滿。
  // server 端記到的 67 筆 LOSS 有 66 筆只掉 1 幀，剩下 1 筆是斷線（連掉數十幀）。
  //   - client 回報 LOSS、掉的是 1～2 幀（開始一波 intra refresh）→ FEC +10%，上限 40%；
  //   - 連續掉 3 幀以上是斷線，FEC 再多也補不回來：不加，只把回降往後延；
  //   - FEC status 的缺包比例 ≥ 1% 也只延後回降、不加（FEC 不夠會直接表現成救不回的幀，由上面那條處理）；
  //   - 之後 30 s 沒有上述任何一種才開始降，每 5 s −5%，降回設定的基準值；
  //   - FEC 多佔的份額從影像位元率的上限扣（run_abr_aimd），線上總流量大致維持在使用者設定的位元率。
  // 連線乾淨時 FEC 停在基準值，不付這個成本。只影響 VR session。
  constexpr int kVrFecLossStep = 10;
  constexpr int kVrFecLossMax = 40;
  constexpr std::uint32_t kVrFecLossMaxSpan = 2;
  constexpr auto kVrFecHold = std::chrono::seconds(30);
  constexpr auto kVrFecDecayEvery = std::chrono::seconds(5);

  /// §VR-ABR-OUTAGE：斷訊訊號（丟包 ≥ 30% 的視窗或 client 回報連掉多幀）。applied＝降碼前的已套用位元率；
  /// resend＝client 重送的 LOSS（只延長事件）。ABR 關閉時不開事件（不會有人拉回）。呼叫者持 abrMutex。
  /// §VR-ABR-OUTAGE 診斷（11-08）：斷訊事件進行中時，把拉回的條件印在 10 秒行（ref＝要拉回的值、clean＝之後的乾淨視窗數、
  /// quiet＝距最後一個斷訊訊號、progress＝距 LATCH 幀號最後一次前進）。11-08 傍晚一次斷訊後 30 秒都沒拉回、原因看不出來。呼叫者持 abrMutex
  static std::string vr_outage_diag(const vr::abr::outage_state_t &st, std::chrono::steady_clock::time_point now) {
    if (st.ref_kbps == 0) {
      return {};
    }
    const auto ago = [&](std::chrono::steady_clock::time_point t) -> long long {
      return t == std::chrono::steady_clock::time_point {} ? -1 : (long long) std::chrono::duration_cast<std::chrono::milliseconds>(now - t).count();
    };
    return std::format(" outage=ref{}/clean{}/quiet{}ms/progress{}ms{}", st.ref_kbps, st.clean_windows, ago(st.last_outage), ago(st.last_progress),
                       st.restored_at != std::chrono::steady_clock::time_point {} ? "/restored" : "");
  }

  static void vr_abr_mark_outage_locked(session_t *session, int applied, std::chrono::steady_clock::time_point now, const char *src, bool resend = false) {
    if (!session->video.autoAdjustBitrate || session->video.configuredBitrateKbps <= 0 || applied <= 0) {
      return;
    }
    auto &st = session->video.vrOutage;
    switch (vr::abr::on_outage(st, applied, now, resend)) {
      case vr::abr::outage_e::started:
        BOOST_LOG(info) << "[VIPLE-ABR] VR outage (src=" << src << "): will restore " << st.ref_kbps << " kbps once the link is clean again";
        break;
      case vr::abr::outage_e::lowered:
        BOOST_LOG(info) << "[VIPLE-ABR] VR outage again right after restoring (src=" << src << "): restore target lowered to " << st.ref_kbps << " kbps";
        break;
      case vr::abr::outage_e::extended:
        break;
    }
  }

  /// VR session：有丟包跡象，FEC 的回降重新計時。呼叫者持 abrMutex。
  static void vr_fec_hold_locked(session_t *session, std::chrono::steady_clock::time_point now) {
    session->video.lastLossTime = now;
    session->video.zeroLossStreak = 0;
  }

  /// VR session：FEC 百分比剛變動（升或降）。印這段升高期間到目前為止的實效——只是量測，調整規則不看它。
  /// 欄位見 vr_fec_spread.h 的 episode_t；FEC 停在高檔不動的期間由 [VIPLE-VR-FECSTAT] 10s 行帶同一組數字。呼叫者持 abrMutex。
  static void vr_fec_episode_changed_locked(session_t *session, int pct, std::chrono::steady_clock::time_point now) {
    const std::string line = session->video.vrFecEpisode.on_fec_changed(pct, config::stream.fec_percentage, now);
    if (!line.empty()) {
      BOOST_LOG(info) << "[VIPLE-FEC] VR episode: " << line;
    }
  }

  /// client 回報了救不回的幀（新的 refresh wave）。lostFrames＝這筆 LOSS 涵蓋的幀數；resend＝client 重送的 LOSS。
  /// 任何執行緒；內部取 abrMutex。
  void run_abr_aimd(session_t *session, int lossCount, long long elapsedMs, const char *src);

  /// 對方位址是公網或 Tailscale（100.64.0.0/10，net::from_address 把它算成 LAN）＝可能在外地。解析不了的當成區網
  bool peer_address_is_far(const std::string &address) {
    boost::system::error_code ec;
    const auto addr = boost::asio::ip::make_address(address, ec);
    if (ec) {
      return false;
    }
    const auto norm = net::normalize_address(addr);
    const bool cgnat = norm.is_v4() && (norm.to_v4().to_uint() & 0xFFC00000u) == 0x64400000u;
    return cgnat || net::from_address(address) == net::net_e::WAN;
  }

  /// §VR-FEC-WAN：這一場目前用外地線路的 FEC 回降規則（區網恆為 false，走原本那一套）。呼叫者持 abrMutex
  static bool vr_fec_wan_locked(const session_t *session) {
    return session->vr && session->video.vrAbrFast && session->video.vrAbrFast->remote();
  }

  static void vr_fec_on_loss(session_t *session, std::uint32_t lostFrames, bool resend) {
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    const auto now = std::chrono::steady_clock::now();
    vr_fec_hold_locked(session, now);
    int cur = session->video.adaptiveFecPercentage.load();
    if (cur == 0) {
      cur = config::stream.fec_percentage;
    }
    {  // §VR-ABR-FAST：救不回幀事件通知反應式快速降碼率
    if (session->vr && session->video.vrAbrFast && !resend) {
      if (lostFrames > kVrFecLossMaxSpan) {
        // §VR-ABR-WAN-CEIL：一次掉好幾張（下面印 VR outage 的同一個條件）＝這個碼率出過事。要在 on_loss 之前：
        // 那一刀可能被保底或等待期擋掉，這裡照樣要記。區網規則下控制器不理會
        session->video.vrAbrFast->on_wan_outage(session->video.vrAbrFast->applied_kbps(), now);
      }
      session->video.vrAbrFast->on_loss(lostFrames, now);
      if (lostFrames >= 2) {
        run_abr_aimd(session, 0, 0, "fast-loss");
      }
    }
    }
    if (lostFrames > kVrFecLossMaxSpan) {
      session->video.vrWanFec.on_lost(cur, cur, now);  // §VR-FEC-WAN
      BOOST_LOG(info) << "[VIPLE-FEC] VR outage (" << lostFrames << " frames lost), FEC stays " << cur << '%';
      // §VR-ABR-OUTAGE：client 看到的斷訊也開始／延長斷訊事件，恢復後 ABR 直接拉回斷訊前的位元率
      int applied = session->video.adaptiveBitrateKbps.load();
      if (applied <= 0) {
        applied = session->video.configuredBitrateKbps;
      }
      vr_abr_mark_outage_locked(session, applied, now, "client-loss", resend);
      return;
    }
    if (!resend) {
      session->video.vrHitchAccum.fetch_add(1);  // §VR-ABR-WAN-HITCH：救不回的幀（斷訊那種在上面就回去了，不算）
    }
    const int next = cur >= kVrFecLossMax ? cur : std::min(cur + kVrFecLossStep, kVrFecLossMax);
    session->video.vrWanFec.on_lost(cur, next, now);  // §VR-FEC-WAN
    if (next != cur) {
      session->video.adaptiveFecPercentage.store(next);
      BOOST_LOG(info) << "[VIPLE-FEC] VR unrecoverable frame, FEC: " << cur << "% -> " << next << '%';
      vr_fec_episode_changed_locked(session, next, now);
    }
  }

  /// VR session：距上次丟包跡象超過 30 s 後每 5 s 降 5%，降回基準值。呼叫者持 abrMutex。
  static void vr_fec_decay_locked(session_t *session, std::chrono::steady_clock::time_point now) {
    int cur = session->video.adaptiveFecPercentage.load();
    const int base = config::stream.fec_percentage;
    if (cur > base && vr_fec_wan_locked(session)) {
      // §VR-FEC-WAN：看「再低一階還救不救得回」，不看有沒有補包（規則在 vr_abr_fast.h 的 wan_fec_t）
      auto &v = session->video;
      const bool nack = session->vrLinks && (session->vrLinks->features() & VIPLE_VR_LINK_F_REPAIR);
      const int lower = v.vrWanFec.next(cur, base, nack, v.vrAbrFast->remote_cut_at(), now);
      if (lower != cur) {
        v.adaptiveFecPercentage.store(lower);
        BOOST_LOG(info) << "[VIPLE-FEC] VR WAN: the extra parity is not what saves frames here, FEC: " << cur << "% -> " << lower
                        << "% (hold " << v.vrWanFec.hold_s() << " s, takeBackMisses=" << v.vrWanFec.take_back_misses() << ')';
        vr_fec_episode_changed_locked(session, lower, now);
      }
      return;
    }
    if (cur == 0 || cur <= base || now - session->video.lastLossTime < kVrFecHold) {
      return;
    }
    const int next = std::max(cur - 5, base);
    session->video.adaptiveFecPercentage.store(next);
    // 下一階再等 5 s：把基準點往後推，維持「距 lastLossTime ≥ 30 s」的同一個判斷
    session->video.lastLossTime = now - kVrFecHold + kVrFecDecayEvery;
    BOOST_LOG(info) << "[VIPLE-FEC] VR no unrecoverable frame for a while, FEC: " << cur << "% -> " << next << '%';
    vr_fec_episode_changed_locked(session, next, now);
  }

  /// 2D session：沒有缺包的一輪（FEC status 的零缺包視窗或 ping tick），該回降就降一階。規則在 desktop_fec.h。
  /// 呼叫者持 abrMutex，並且已經把這一輪算進 zeroLossStreak。
  static void desktop_fec_decay_locked(session_t *session, std::chrono::steady_clock::time_point now) {
    const int cur = session->video.adaptiveFecPercentage.load();
    const auto sinceLoss = now - session->video.lastLossTime;
    const int next = desktop_fec::decayed(cur, config::stream.fec_percentage, sinceLoss, session->video.zeroLossStreak,
                                          now - session->video.lastFecDecayTime);
    if (next == cur) {
      return;
    }
    session->video.adaptiveFecPercentage.store(next);
    session->video.lastFecDecayTime = now;
    BOOST_LOG(info) << "[VIPLE-FEC] No loss for " << std::chrono::duration_cast<std::chrono::seconds>(sinceLoss).count()
                    << "s, FEC: " << cur << "% -> " << next << "%";
  }

  /// §VR-LINK-CTRL：協商了連線層控制通道（任何執行緒）
  static bool vr_link_ctrl(const session_t *session) {
    return session->vrLinks && (session->vrLinks->features() & VIPLE_VR_LINK_F_CTRL);
  }

  /// §VR-LINK-CTRL：REFRESH_START 立刻在每條連線各送一份——不等 control tick，也不受 ENet 那條鏈路影響。任何執行緒。
  static void vr_links_send_refresh(session_t *session, const ::vr::wave_info_t &wave) {
    if (vr_link_ctrl(session)) {
      const auto tlv = ::vr::session_state_t::refresh_start_tlv(wave);
      session->vrLinks->send_s2c(std::string_view {(const char *) tlv.data(), tlv.size()});
    }
  }

  /// §VR-SEND-DEADLINE：client 要求恢復畫面（LOSS、RFI、IDR 都算）。任何執行緒
  static void note_client_recovery_ask(session_t *session) {
    session->clientRecoveryAskUs.store(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),
      std::memory_order_relaxed);
  }

  /**
   * @brief 處理一筆 0x5507/09 LOSS（control 執行緒、QUIC IO 執行緒，或 §VR-LINK-CTRL 的連線接收執行緒）。
   */
  static void vr_handle_loss(session_t *session, ::vr::session_state_t &vr_state, const VIPLE_VR_TLV_LOSS &rx) {
    note_client_recovery_ask(session);
    // §VR-LOSS-SANE（2026-12-05）：掉的幀不可能比已經編到的還新。client 把別的資料當成影像讀出亂數幀號時，會報出幾十億張，
    // 夾成 10 萬張仍然被當成長斷訊、碼率一路砍到底。log 照印 client 送來的原始值
    VIPLE_VR_TLV_LOSS loss = rx;
    if (const uint32_t next = vr_state.next_frame(); next != 0 && static_cast<int32_t>(loss.lastLost - next) >= 0) {
      loss.lastLost = next - 1;
      if (static_cast<int32_t>(loss.lastLost - loss.firstLost) < 0) {
        loss.firstLost = loss.lastLost;
      }
    }
    const auto action = vr_state.on_loss(loss.firstLost, loss.lastLost, loss.reason);
    switch (action) {
      case ::vr::loss_action_e::new_wave:
        // §VR-FEC-LOSS：decoder 自己出錯（reason=DECODE_ERROR）不是網路掉包，加 FEC 沒有用
        if (loss.reason != VIPLE_VR_LOSS_DECODE_ERROR) {
          // uint32 相減，迴繞也成立。§REVIEW-1111（第二輪）：但差值要夾住——範圍寫反或亂填時差值接近 2^32，
          // 後面轉成 int 會變成負的「掉幀數」，整段剛好是 2^32 時則變成 0 被忽略。
          const uint32_t lost_span = std::clamp<uint32_t>(loss.lastLost - loss.firstLost + 1, 1u, 100000u);
          vr_fec_on_loss(session, lost_span, loss.reason == VIPLE_VR_LOSS_RESEND);
        }
        session->vrRefreshEvents->raise(vr_state.negotiated().ir_frames);
        // 接受 LOSS 當下就回 REFRESH_START（startFrame = encoder 即將編的幀號）。等 wave 第一幀
        // 打包才送會多等最多一個幀間隔（M1a 實測平均 32 ms，超過 client 的 2×RTT+20 ms 重送門檻，
        // 每個 LOSS 都白白重送一次）；改成這樣約 1 RTT。encoder 做不到 IR 而改送 IDR 時，
        // 打包端另外補一則 reason=IDR 的 REFRESH_START。
        {
          // on_loss() 排定時已經記下同一個估計值；encoder 在這幾微秒內就開始的話拿到的是精確值
          const ::vr::wave_info_t estimate {vr_state.next_frame(), (uint8_t) vr_state.negotiated().client_ir_frames(), VIPLE_VR_REFRESH_LOSS};
          const ::vr::wave_info_t wave = vr_state.scheduled_wave().value_or(estimate);
          vr_state.queue_refresh_start(wave);
          vr_links_send_refresh(session, wave);
        }
        break;
      case ::vr::loss_action_e::idr:
        session->video.idr_events->raise(true);
        break;
      case ::vr::loss_action_e::absorbed:
        {
          // wave 已排定、第一幀還沒編時，回的是排定當下記的估計值（和第一份 REFRESH_START 相同，見 scheduled_wave()）
          const ::vr::wave_info_t estimate {vr_state.next_frame(), (uint8_t) vr_state.negotiated().client_ir_frames(), VIPLE_VR_REFRESH_LOSS};
          // §VR-RFI：沒有排定或進行中的波、LOSS 是被上一個恢復點涵蓋的（恢復點只有一張，早就結束了）→ 回那個恢復點
          const auto scheduled = vr_state.scheduled_wave();
          const ::vr::wave_info_t wave = scheduled ? *scheduled : vr_state.last_recovery().value_or(estimate);
          // client 在 2×RTT+20 ms 內沒收到 REFRESH_START 才會送 RESEND：進行中那一波的
          // REFRESH_START 很可能兩份都掉了，再送一次（排定中的 wave 開始時本來就會送）。
          if (loss.reason == VIPLE_VR_LOSS_RESEND) {
            vr_state.queue_refresh_start(wave);
          }
          // §VR-LINK-CTRL：走連線的回覆很便宜（一個小資料報），被吸收的 LOSS 也立刻回——client 若還沒收到這一波的
          // REFRESH_START，不必等一輪重送
          vr_links_send_refresh(session, wave);
        }
        break;
      case ::vr::loss_action_e::duplicate:
        break;
    }

    std::uint32_t suppressed = 0;
    if (vr_state.loss_log_gate(suppressed)) {
      BOOST_LOG(info) << "[VIPLE-VR-LOSS] rx first=" << rx.firstLost
                      << " last=" << rx.lastLost
                      << " reason=" << (int) loss.reason
                      << " -> " << ::vr::loss_action_name(action)
                      << (t_ctrl_via_quic ? " viaQuic" : "")
                      << " (+" << suppressed << " suppressed, total=" << vr_state.stats().loss_rx << ')';
    }
  }

  // ── §VR M1b S1-12：時鐘對映與 bridge 的 tracking 寫入 ──────────────────────
  //
  // 與時鐘模組（vr_clock.h／vr_session.h，§F.1）的契約：
  //   - session_state_t 建構時給 platf::vr_clock_frequency()（session::alloc）；
  //   - 0x5506 handler 一進來取 arrival = platf::vr_clock_ticks()，呼叫
  //     on_tracking(sample, via_quic, arrival, &timing)，timing 帶回 target_server_ticks 與時鐘事件；
  //   - RTT：QUIC 的 rtt_min 由本檔 control 執行緒每秒 set_rtt_quic_min_ns()；ENet 的基線由
  //     IDX_PERIODIC_PING handler（持 abrMutex）set_rtt_enet_ms()；「很小的值當 0」在 clk::select_rtt() 做；
  //   - log 由呼叫端印：step／transport-switch／clock-reset 事件、10 秒與 (final) 行（clk::format_stats）。
  // 時間一律是 platf::vr_clock_ticks()（Windows = raw QPC），不跨模組傳 steady_clock。

  /**
   * @brief 把 QUIC path 的 rtt_min 交給時鐘對映（control 執行緒，每秒一次；只有 VR session 會走到）。
   *        沒有 QUIC session 或還沒有樣本時發布 -1，時鐘改用 ENet 基線（見 IDX_PERIODIC_PING handler）。
   *        0x5506 handler 只讀 session_state_t 裡的 atomic，絕不自己碰 QuicSession（scout F §2.2）。
   */
  static void vr_publish_quic_rtt(session_t *session, ::vr::session_state_t &vr_state) {
    int64_t rtt_ns = -1;
#ifdef VIPLE_MPQUIC
    if (config::stream.mpquic_enabled && quic_server::g_listener) {
      auto quicSession = quic_session_for(session, peer_snapshot(session, socket_e::video).address());
      if (quicSession && quicSession->isReady()) {
        float best = 0;
        for (const auto &s : quicSession->getStats()) {
          if (s.active && s.rttMinMs > 0 && (best == 0 || s.rttMinMs < best)) {
            best = s.rttMinMs;
          }
        }
        if (best > 0) {
          rtt_ns = (int64_t) std::llround((double) best * 1e6);
        }
      }
    }
#endif
    vr_state.set_rtt_quic_min_ns(rtt_ns);
  }

  /**
   * @brief 時鐘對映的罕見事件 log（handler 執行緒；step／transport-switch／clock-reset 都是低頻事件）。
   *        離群與夾值只計數，由 10 秒行的 outliers=／clamped= 呈現，不逐筆印。
   */
  static void vr_log_clock_events(const ::vr::session_state_t &vr_state, const ::vr::tracking_timing_t &timing, bool via_quic) {
    const auto &c = timing.clock;
    if (!c.step && !c.transport_switch && !c.clock_reset) {
      return;
    }
    // 每種事件每秒最多一行（handler 在 ENet 與 picoquic 兩條執行緒上跑、每秒可達 180 筆；ENet 與 QUIC 並行時
    // transport 可能來回切），被略過的次數加在下一行的 suppressed=；總數另見 10 秒行的 steps=／switches=／clockResets=。
    // 同一時間只有一個 VR session（vr::busy_for），所以計數用行程層級的 atomic 即可。
    struct limiter_t {
      std::atomic<int64_t> last {0};
      std::atomic<uint64_t> suppressed {0};

      bool take(int64_t now, int64_t freq, uint64_t &skipped) {
        int64_t prev = last.load(std::memory_order_relaxed);
        if (prev != 0 && now - prev < freq) {
          suppressed.fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        if (!last.compare_exchange_strong(prev, now, std::memory_order_relaxed)) {
          suppressed.fetch_add(1, std::memory_order_relaxed);
          return false;
        }
        skipped = suppressed.exchange(0, std::memory_order_relaxed);
        return true;
      }
    };

    static limiter_t step_lim, switch_lim, reset_lim;
    const int64_t now = timing.arrival_ticks;
    const int64_t freq = platf::vr_clock_frequency();
    uint64_t skipped = 0;
    if (c.step && step_lim.take(now, freq, skipped)) {
      BOOST_LOG(info) << "[VIPLE-VR-CLK] step=" << c.step_ns / 1000 << "us offset=" << c.offset_ns / 1000
                      << "us suppressed=" << skipped << " session=" << ::vr::log_guid(vr_state.negotiated().guid);
    }
    if (c.transport_switch && switch_lim.take(now, freq, skipped)) {
      BOOST_LOG(info) << "[VIPLE-VR-CLK] transport-switch to=" << (via_quic ? "quic" : "enet")
                      << " suppressed=" << skipped << " session=" << ::vr::log_guid(vr_state.negotiated().guid);
    }
    if (c.clock_reset && reset_lim.take(now, freq, skipped)) {
      BOOST_LOG(warning) << "[VIPLE-VR-CLK] clock-reset (client clock jumped; estimator re-warming) suppressed=" << skipped
                         << " session=" << ::vr::log_guid(vr_state.negotiated().guid);
    }
  }

  static void vr_publish_tracking(const VIPLE_VR_TRACKING &sample, const ::vr::tracking_timing_t &timing);

  /**
   * @brief 0x5506 的共同處理：ENet／QUIC 的 control handler 與 §VR-MULTILINK 的連線接收執行緒共用。
   *        只碰 session_state_t 自己的鎖與 bridge 的 writer mutex，可以在任何一條執行緒呼叫。
   * @return true＝這一份被採為最新樣本（另一條路先送到時是 false）
   */
  static bool vr_handle_tracking(::vr::session_state_t &vr_state, const std::string_view &payload, bool via_quic, int64_t arrival) {
    if (payload.size() < sizeof(VIPLE_VR_TRACKING)) {
      vr_state.count_bad_tracking();
      return false;
    }

    // 比 232 B 長的部分是之後版本的欄位，只讀前 232 B（前向相容）
    VIPLE_VR_TRACKING sample;
    std::memcpy(&sample, payload.data(), sizeof(sample));
    ::vr::tracking_timing_t timing;
    const bool latest = vr_state.on_tracking(sample, via_quic, arrival, &timing);
    vr_log_clock_events(vr_state, timing, via_quic);
    if (latest) {
      // §VR-PADMODE：手把模式時把兩手的狀態轉給虛擬 Xbox 手把（只做對應與長按偵測，不阻塞）
      if (const auto pad = vr_state.padmode()) {
        // §VR-WHEEL：兩手的姿態有效才帶位置（方向盤模式要用）；packed 結構先複製出來，不取成員位址
        const bool lp = (sample.flags & VIPLE_VR_TRK_LEFT) != 0;
        const bool rp = (sample.flags & VIPLE_VR_TRK_RIGHT) != 0;
        float lpos[3];
        float rpos[3];
        std::memcpy(lpos, sample.pose[VIPLE_VR_POSE_LEFT].pos, sizeof(lpos));
        std::memcpy(rpos, sample.pose[VIPLE_VR_POSE_RIGHT].pos, sizeof(rpos));
        // §REVIEW-1111：姿勢先發布、再處理虛擬手把。原本手把這段（上鎖、可能排工作）排在前面，
        // 每一筆追蹤樣本進 driver 都被它晚一點。
        vr_publish_tracking(sample, timing);
        // §PALVR-HANDS P1：只有帕魯直接提交場次（palvr 已武裝）才帶右手方向；其他場次維持 nullptr＝行為不變
        const ::vr::padmode::hand_view_in_t *hv = nullptr;
#ifdef _WIN32
        ::vr::padmode::hand_view_in_t hv_val;
        if (::vr::palvr::session_armed()) {
          hv_val = ::vr::palvr_hands::right_hand_view(sample);
          // §PALVR-VIEW-TOGGLE：兩手握把一起按住是「切換視角」手勢，這段時間右手不轉視角
          if (!(::vr::padmode::hand_view_clutch(sample.input[0]) && ::vr::padmode::hand_view_clutch(sample.input[1]))) {
            hv = &hv_val;
          }
        }
#endif
        pad->on_sample(sample.input,
                       lp ? lpos : nullptr,
                       rp ? rpos : nullptr,
                       hv,
                       std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
      }
      else {
        // pcvr：接受為最新樣本之後才寫進 bridge（stub／disabled 時 tracking_wanted() 恆為 false，立即返回）
        vr_publish_tracking(sample, timing);
      }
#ifdef _WIN32
      // §PALVR-HANDS P0：直接提交才盤點。session_armed() 為假時只多這一次分支，不改發布與手把。
      if (::vr::palvr::session_armed()) {
        ::vr::palvr_hands::log_tracking(sample);
        // §PALVR-VIEW-TOGGLE：兩手握把一起按住 1 秒 → 計數加一（palvr 收到後在第三人稱／第一人稱之間切換）。
        // 握把沒有 Xbox 對應，不會觸發遊戲動作。樣本可能來自 ENet 與 picoquic 兩條執行緒，用鎖保護長按狀態。
        static std::mutex toggle_mu;
        static ::vr::padmode::combo_t toggle_combo;
        const bool both = ::vr::padmode::hand_view_clutch(sample.input[0]) && ::vr::padmode::hand_view_clutch(sample.input[1]);
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        bool fire = false;
        {
          std::lock_guard<std::mutex> lk(toggle_mu);
          fire = toggle_combo.step(both, now_ms, 1000);
        }
        if (fire) {
          const uint32_t n = ::vr::palvr::bump_view_toggle();
          BOOST_LOG(info) << "[VIPLE-PALVR] view toggle n="sv << n << " (both grips held 1 s)"sv;
        }
      }
#endif
    }
    return latest;
  }

  /**
   * @brief pcvr：已接受的 tracking 樣本 → bridge 的 tracking ring（K26：bridge 內部的 writer mutex 序列化
   *        ENet、picoquic、selftest 三個來源）。
   *
   * 只在 on_tracking() 把樣本當成最新之後呼叫。bridge 沒有帶 session config 的 generation 時
   * tracking_wanted() 為 false，這裡立刻返回：`vr_pcvr == disabled`（bridge 沒啟動）與 stub（沒有人設
   * session config）都是這樣，M1a 的回聲路徑完全不變。只碰 bridge 自己的鎖，不碰 quic_f3_mutex。
   */
  static void vr_publish_tracking(const VIPLE_VR_TRACKING &sample, const ::vr::tracking_timing_t &timing) {
#if defined(_WIN32)
    // §PALVR-DIRECT：直接提交或條碼模式時，把頭盔姿態再寫進 palvr 共享記憶體。
    // pose_wanted() 為假時只多這一次分支。沒有 HMD 旗標就不寫，避免把空姿態送進環。
    if (::vr::palvr::pose_wanted() && (sample.flags & VIPLE_VR_TRK_HMD) != 0) {
      ::vr::palvr::pose_in_t p;
      p.sample_id = sample.sampleId;
      p.space_epoch = sample.spaceEpoch;
      const auto &head = sample.pose[VIPLE_VR_POSE_HMD];
      std::memcpy(p.head_pos, head.pos, sizeof p.head_pos);
      std::memcpy(p.head_rot, head.rot, sizeof p.head_rot);
      std::memcpy(p.lin_vel, head.linVel, sizeof p.lin_vel);
      std::memcpy(p.ang_vel, head.angVel, sizeof p.ang_vel);
      p.vel_valid = true;
      p.sample_ticks = timing.arrival_ticks;
      const int64_t pred = ::vr::clk::ns_to_ticks((int64_t) sample.predictNs, platf::vr_clock_frequency());
      if (timing.clock_enabled && timing.clock_fed) {
        p.predicted_display_ticks = timing.target_server_ticks;
        if (timing.target_server_ticks >= pred) {
          p.sample_ticks = timing.target_server_ticks - pred;
        }
      } else {
        p.predicted_display_ticks = timing.arrival_ticks + pred;
      }
      ::vr::palvr::publish_pose(p);
    }
#endif
    if (!::vr::bridge::tracking_wanted()) {
      return;
    }
#if VIPLE_VR_BRIDGE_HAS_ABI
    static_assert(sizeof(VIPLE_VR_POSE) == sizeof(vripc_pose_t), "0x5506 pose 與 IPC pose 版面必須一致");
    static_assert(sizeof(VIPLE_VR_CONTROLLER_INPUT) == sizeof(vripc_ctrl_input_t), "0x5506 input 與 IPC input 版面必須一致");
    // M4a 收尾：interaction profile 原樣經 memcpy 帶給 driver（選控制器外觀）
    static_assert(offsetof(VIPLE_VR_CONTROLLER_INPUT, profile) == offsetof(vripc_ctrl_input_t, profile), "input.profile 位移必須一致");
    static_assert(VIPLE_VR_CTRL_PROFILE_TOUCH == VRIPC_CTRL_PROFILE_TOUCH && VIPLE_VR_CTRL_PROFILE_INDEX == VRIPC_CTRL_PROFILE_INDEX &&
                    VIPLE_VR_CTRL_PROFILE_FRAME == VRIPC_CTRL_PROFILE_FRAME && VIPLE_VR_CTRL_PROFILE_OTHER == VRIPC_CTRL_PROFILE_OTHER,
                  "VIPLE_VR_CTRL_PROFILE_* 與 VRIPC_CTRL_PROFILE_* 必須同值");

    ::vr::bridge::tracked_sample_t t;
    t.sample_id = sample.sampleId;
    t.space_epoch = sample.spaceEpoch;
    t.flags = sample.flags;
    t.sample_time_ns = sample.sampleTimeNs;
    t.arrival_qpc = timing.arrival_ticks;
    t.predict_ns = sample.predictNs;
    std::memcpy(t.pose, sample.pose, sizeof t.pose);
    std::memcpy(t.input, sample.input, sizeof t.input);
    t.gaze_yaw_f16 = sample.gaze.yawF16;
    t.gaze_pitch_f16 = sample.gaze.pitchF16;
    t.gaze_conf = sample.gaze.confidence;
    t.gaze_flags = sample.gaze.flags;
    t.gaze_sample_age_ms = sample.gaze.sampleAgeMs;

    // target = sampleTime + predictNs + offset（時鐘對映已換成 server tick 並夾在到達 ±1 s 內）。
    // 時鐘對映停用（不該發生：session::alloc 一律給頻率）時退回 arrival + predict，與 selftest 合成來源同一個定義。
    if (timing.clock_enabled && timing.clock_fed) {
      t.target_server_qpc = timing.target_server_ticks;
    } else {
      t.target_server_qpc = timing.arrival_ticks + ::vr::clk::ns_to_ticks((int64_t) sample.predictNs, platf::vr_clock_frequency());
    }
    ::vr::bridge::publish_tracking(t);
#else
    // 非 x64（aarch64 Linux、Apple Silicon）：沒有 VR IPC ABI（vr_ipc_abi.h 只支援 x64），tracking_wanted() 恆為
    // false，走不到這裡；保留函式讓呼叫端不必分平台
    (void) sample;
    (void) timing;
#endif
  }

  static int64_t vr_steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  /**
   * @brief M4a R3：套用 LATCH 頻率鎖的結果。pcvr 才寫 driver pacing；stub 只記錄（沒有 driver）。
   */
  static void vr_apply_latch(session_t *session, ::vr::session_state_t &vr_state, const ::vr::latch::result_t &r) {
    if (r.intro_reset) {
      BOOST_LOG(info) << "[VIPLE-VR-LATCH] intro reset: host phase became " << ::vr::latch::sample_name(r.sample)
                      << " integWas=" << std::format("{:.1f}", r.intro_reset_prev_integ);
    }
    if (r.period_reset) {
      BOOST_LOG(info) << "[VIPLE-VR-LATCH] period reset: old=" << std::format("{:.2f}", r.period_reset_old_ns / 1e6)
                      << "ms new=" << std::format("{:.2f}", r.period_reset_new_ns / 1e6)
                      << "ms integWas=" << std::format("{:.1f}", r.period_reset_prev_integ);
    }
    if (r.acq_closed) {
      // §VR-LATCH-V2-ACQ：開場的一次對準到此為止（換更新率才會重新開放）
      BOOST_LOG(info) << "[VIPLE-VR-LATCH] opening acquire closed after " << std::format("{:.1f}", r.acq_open_s) << (r.acq_noisy ? " s (arrival jitter: the steps kept reversing)" : " s (phase settled)");
    }
    if (!r.update) {
      return;
    }
    const bool pcvr = vr_state.negotiated().pcvr;
#if VIPLE_VR_BRIDGE_HAS_ABI
    if (pcvr) {
      if (r.burst_us > 0) {
        // 定時 burst——先寫 burst_ppm，burst_us 之後由 bridge 執行緒改回基準（r.ppm）
        ::vr::bridge::set_pacing_step(r.ppm, r.burst_ppm, r.burst_us);
      } else {
        ::vr::bridge::set_pacing_ppm(r.ppm);
      }
    }
#endif
    if (r.burst_us > 0 && r.step_why == ::vr::latch::kStepRefill) {
      // §VR-BUFFER-REFILL：每一次都印（有退避，最多每 5 s 一次）
      BOOST_LOG(info) << "[VIPLE-VR-BUFFER] refill #" << r.refills << ": burst=" << r.burst_ppm << "ppm x " << std::format("{:.0f}", r.burst_us / 1000.0)
                      << "ms (phase " << std::format("{:.0f}", r.step_err_us) << "us, one stream frame earlier) base=" << r.ppm << "ppm"
                      << (pcvr ? "" : " (stub: log only)");
    } else if (r.burst_us > 0) {
      // 每一步都印（不節流）：一個 session 開場 2～3 步，之後只有負載改變時才有
      BOOST_LOG(info) << "[VIPLE-VR-LATCH] step why=" << ::vr::latch::step_why_name(r.step_why) << " err=" << std::format("{:.0f}", r.step_err_us)
                      << "us center=" << std::format("{:.0f}", r.center_us) << "us target=" << std::format("{:.0f}", r.target_us)
                      << "us burst=" << r.burst_ppm << "ppm x " << std::format("{:.0f}", r.burst_us / 1000.0) << "ms base=" << r.ppm << "ppm"
                      << (pcvr ? "" : " (stub: log only)");
    }
    auto &ctl = session->vrCtrl;
    {
      // 前 5 次照印；之後數值變化 ≥ 50 ppm 且距上次 ≥ 5 s 才印。Frame 實測（Wi-Fi）ppm 每 100 ms 都在 ±數十
      // 之間跳，「變化 ≥ 10 ppm 就印」每秒 3～4 行；例行數值看每 10 s 的 [VIPLE-VR-LATCH] 10s 行就夠。
      const int logs = ctl.latchLogs.load(std::memory_order_relaxed);
      const int32_t logged = ctl.latchLoggedPpm.load(std::memory_order_relaxed);
      const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      const int64_t logged_at = ctl.latchLoggedAtMs.load(std::memory_order_relaxed);
      if (logs < 5 || (std::abs(r.ppm - logged) >= 50 && now_ms - logged_at >= 5000)) {
        ctl.latchLogs.store(logs + 1, std::memory_order_relaxed);
        ctl.latchLoggedPpm.store(r.ppm, std::memory_order_relaxed);
        ctl.latchLoggedAtMs.store(now_ms, std::memory_order_relaxed);
        BOOST_LOG(info) << "[VIPLE-VR-LATCH] pacing ppm=" << r.ppm << " slackEma=" << std::format("{:.0f}", r.slack_ema_us)
                        << "us target=" << std::format("{:.0f}", r.target_us) << "us"
                        << (pcvr ? " (applied)" : " (stub: log only)");
      }
    }
  }

  /// 0x5507/08 LATCH 的共同處理（control 執行緒、QUIC IO 執行緒，或 §VR-LINK-CTRL 的連線接收執行緒）
  /// §VR-NETSEL-HOLD（11-08）：頭盔要暫停／接回家用 Wi-Fi。ENet 與每條連線各送一份，重複收到只延長結束時間；只在新的一次切換時記 log
  static void vr_handle_net_switch(session_t *session, const std::uint8_t *body, std::uint8_t len) {
    if (len < sizeof(VIPLE_VR_TLV_NET_SWITCH)) {
      return;
    }
    VIPLE_VR_TLV_NET_SWITCH ns {};
    std::memcpy(&ns, body, sizeof(ns));
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    if (!session->video.vrAbrFast) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    const bool was = session->video.vrAbrFast->net_switch_active(now);
    session->video.vrAbrFast->begin_net_switch(ns.holdMs, now);
    if (!was) {
      BOOST_LOG(info) << "[VIPLE-VR-NETSEL] headset is "
                      << (ns.phase == VIPLE_VR_NET_SWITCH_PAUSE_HOME  ? "pausing home Wi-Fi" :
                          ns.phase == VIPLE_VR_NET_SWITCH_RESUME_HOME ? "reconnecting home Wi-Fi" :
                                                                        "switching networks")
                      << ": no network-driven bitrate cuts for " << std::min<int>(ns.holdMs, ::vr::abr::k_fast_net_switch_max_ms) << " ms (now "
                      << session->video.vrAbrFast->applied_kbps() << " kbps)";
    }
  }

  static void vr_handle_latch(session_t *session, ::vr::session_state_t &vr_state, const VIPLE_VR_TLV_LATCH &latch) {
    // M4a R3：LATCH 相位回授 → 頻率鎖（pcvr 寫 driver pacing；stub 只記錄）。
    // 補過包的幀比正常晚到，它的相位不是節拍造成的；但 frameId 是 client 的發布序號、不是線上的幀號，這裡認不出是
    // 哪一幀。LATCH 每秒只取 10 個樣本，補過包的幀佔極少數，控制器的 EMA 與 ±200 ppm 上限吸收得掉——不特別排除。
    //
    // §VR-FENCE-LATE：host 擷取端回報過載（遊戲把 GPU 壓滿，影像晚到是因為 GPU 排隊、不是節拍）時，這一筆不餵進
    // 控制器——2026-10-09 的事故裡 ppm 頂到 +200、積分一路累積到 +118。改走 hold_latch：積分不動、
    // 輸出只留積分（比例項拿掉：旗標設起來之前漏進去的幾筆已經把它帶偏，不能原樣凍結）。
    // 被擋掉的筆數記在 10 s 行尾的 overloadHeld。
    // §VR-CADENCE：看的是擷取端發布的 latch_hold。預設（vr_capture_overload = late）它就等於過載旗標，和之前相同；
    // cadence 時改成「合成器的 Present 鎖不住虛擬 vsync」或放棄的影像太多才擋——只是每一張都晚、仍然跑滿更新率的遊戲
    // 相位是穩定的，照常取樣。
    // 只有 `vr_capture_late = enabled` 的 PCVR 擷取會設（§VR-RUNTIME-HEALTH 起含 runtime 路徑：一卡一眼、Linux）；
    // 其他情況恆為 false，這裡走的就是原本的 on_latch。
    const bool held = ::vr::bridge::capture_health().latch_hold;
    const auto r = held ? vr_state.hold_latch(latch, vr_steady_ns()) : vr_state.on_latch(latch, vr_steady_ns());
    vr_apply_latch(session, vr_state, r);
    // §VR-ABR-OUTAGE：幀號前進＝影像確實在送達（斷訊後拉回位元率的條件之一）
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    vr::abr::on_progress(session->video.vrOutage, latch.frameId, std::chrono::steady_clock::now());
    if (session->video.vrAbrFast) {
      session->video.vrAbrFast->on_latch_slack(latch.slackUs, std::chrono::steady_clock::now());
    }
  }

  /**
   * @brief §VIPLE-VR-LAT10：計算並格式化延遲統計（p50/p95/max，單位 ms 保留兩位小數）。
   */
  static std::string vr_format_lat_stats(std::vector<double> &v, bool is_clk_dependent, bool clk_unlocked) {
    if (v.empty()) {
      if (is_clk_dependent && clk_unlocked) {
        return "clk=unlocked";
      }
      return "n/a";
    }
    std::sort(v.begin(), v.end());
    const auto at = [&](double q) {
      return v[std::min(v.size() - 1, static_cast<std::size_t>(q * (double) (v.size() - 1) + 0.5))];
    };
    return std::format("{:.2f}/{:.2f}/{:.2f}", at(0.50), at(0.95), v.back());
  }

  /**
   * @brief §VIPLE-VR-LAT10：輸出延遲分解統計（呼叫端需持 abrMutex）。
   */
  static void vr_log_lat_summary(session_t *session, bool is_final) {
    auto &v = session->video;
    if (v.latMatchedFrames == 0) {
      return;
    }
    const auto cs = session->vr ? session->vr->clock_stats(false) : std::nullopt;
    const bool clk_unlocked = !cs.has_value() || !cs->ready;
    // §LOGDROP-1127：時鐘偏移 |offset| > 1 s（例：兩端時鐘差好幾天）時 oneway 沒有意義，印 n/a。
    const bool clk_offset_unusable = clk_unlocked || cs->offset_ns > 1'000'000'000LL || cs->offset_ns < -1'000'000'000LL;

    BOOST_LOG(info) << "[VIPLE-VR-LAT10] " << (is_final ? "(final) " : "") << "frames=" << v.latMatchedFrames
                    << " | present->enc " << vr_format_lat_stats(v.latPresentToEnc, false, clk_unlocked)
                    << " | enc " << vr_format_lat_stats(v.latEnc, false, clk_unlocked)
                    << " | enc->send " << vr_format_lat_stats(v.latEncToSend, false, clk_unlocked)
                    << " | send " << vr_format_lat_stats(v.latSend, false, clk_unlocked)
                    << " | oneway " << (clk_offset_unusable ? std::string {"n/a"} : vr_format_lat_stats(v.latOneway, true, clk_unlocked))
                    << " | host " << vr_format_lat_stats(v.latHost, false, clk_unlocked)
                    << " | to-client " << vr_format_lat_stats(v.latToClient, true, clk_unlocked)
                    << " | KB " << vr_format_lat_stats(v.latKB, false, clk_unlocked)
                    // §PERF-1113：新欄位加在行尾。txq＝入列完成到幀尾送出；wire＝這 10 秒有幾幀的 send／oneway／host 是用
                    // 實際送出時刻算的（多連線才有；0＝全部仍是入列時刻，和之前的定義相同）
                    << " | txq " << vr_format_lat_stats(v.latTxQueue, false, clk_unlocked)
                    << " wire=" << v.latWireFrames;
    v.latTxQueue.clear();
    v.latWireFrames = 0;
    v.latPresentToEnc.clear();
    v.latEnc.clear();
    v.latEncToSend.clear();
    v.latSend.clear();
    v.latOneway.clear();
    v.latHost.clear();
    v.latToClient.clear();
    v.latKB.clear();
    v.latMatchedFrames = 0;
  }

  /**
   * @brief §ABR-ADAPT（第 2 期）：client 的收包報告（0x5507/07 FRAME_FEEDBACK）。每筆紀錄是一幀「最後一個封包到達的 client 時間」
   *        與收到的位元組；對上 videoBroadcastThread 記下的送完時間，得到單向延遲（含固定時鐘偏移，只看相對變化）餵給控制器的
   *        owd 趨勢，並每 500 ms 算一次收／送速率（都含 FEC）。ENet 與連線層兩條路都會進來（control 執行緒或連線接收執行緒）。
   */
  static void vr_handle_frame_feedback(session_t *session, const std::uint8_t *body, std::size_t len) {
    if (len < sizeof(VIPLE_VR_TLV_FRAME_FEEDBACK_HDR)) {
      return;
    }
    VIPLE_VR_TLV_FRAME_FEEDBACK_HDR hdr;
    std::memcpy(&hdr, body, sizeof(hdr));
    const std::size_t n = std::min<std::size_t>({(std::size_t) hdr.count, (std::size_t) VIPLE_VR_FRAME_FEEDBACK_MAX,
                                                 (len - sizeof(hdr)) / sizeof(VIPLE_VR_FRAME_FEEDBACK_REC)});
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    auto &v = session->video;

    const auto now = std::chrono::steady_clock::now();
    const auto cs = session->vr ? session->vr->clock_stats(false) : std::nullopt;
    const bool clk_ready = cs.has_value() && cs->ready;
    const int64_t clk_offset_us = clk_ready ? (cs->offset_ns / 1000) : 0;

    // §VR-ABR-WAN：報告只列收齊的幀，救不回的幀另外給張數。那些是真的沒收到，不是報告在上行丟了，不可以拿來補回收到量
    v.abrFbFramesGot += hdr.droppedFrames;
    for (std::size_t i = 0; i < n; ++i) {
      VIPLE_VR_FRAME_FEEDBACK_REC rec;
      std::memcpy(&rec, body + sizeof(hdr) + i * sizeof(rec), sizeof(rec));
      v.abrRxBytesWin += rec.bytes;
      ++v.abrFeedbackRecs;
      const uint32_t frame = hdr.baseFrame + rec.frameDelta;
      if (frame > v.abrFbLastFrame) {  // §VR-ABR-WAN：報告在上行丟掉時幀號會跳，收送速率要知道漏了幾幀
        v.abrFbFramesExpected += v.abrFbLastFrame != 0 ? (int) std::min<uint32_t>(frame - v.abrFbLastFrame, 1000) : 1;
        v.abrFbLastFrame = frame;
      }
      ++v.abrFbFramesGot;
      const auto &slot = v.abrTx[frame & 2047];
      if (slot.frame.load(std::memory_order_acquire) != frame) {
        ++v.abrFeedbackMiss;
        continue;
      }
      int64_t txUs = slot.us.load(std::memory_order_relaxed);
      // §VR-PACE：攤開送時，幀尾實際離開的時刻比「入列完成」（slot.us）晚，而且晚多少跟著幀的大小變（封包少的幀間隔
      // 有 1 ms 上限、攤得短；一般的幀攤滿設定的比例）。照入列時刻算，單向延遲會隨幀的大小起伏好幾毫秒，趨勢偵測
      // 會把「畫面變複雜、幀變大」當成線路開始塞。所以「攤開送出去的那一幀」改用送出執行緒記下的幀尾送完時刻。
      // 依的是那一幀送出時有沒有攤開（紀錄上的旗標），不是現在的設定——同場切換、收包報告晚到時才不會拿錯起點。
      // 沒攤開的幀、沒經過 hub 的幀（退回原本的 socket，本來就一次送完）、紀錄已經被蓋掉的幀都照舊用入列時刻，
      // 不可以整筆丟掉：線路塞住時正是最需要這個訊號的時候（複核 client-1：丟掉之後控制器只剩往返時間的趨勢）。
      // 沒開攤開送時旗標恆為假，控制器看到的數字和之前相同。
      if (session->vrLinks) {
        bool paced = false;
        const int64_t wireUs = session->vrLinks->frame_sent_us(frame, &paced);
        if (wireUs > 0 && paced) {
          txUs = wireUs;
        }
      }
      // client 時間只有低 32 位元（µs，約 71 分鐘繞回一次）：照順序展開
      const uint32_t lo = hdr.baseTimeUs + rec.lastArrOffUs;
      if (v.abrRxHave && lo < v.abrRxPrevLo && v.abrRxPrevLo - lo > 0x80000000u) {
        v.abrRxHi += (int64_t) 1 << 32;
      } else if (v.abrRxHave && lo > v.abrRxPrevLo && lo - v.abrRxPrevLo > 0x80000000u) {
        continue;  // 繞回前的舊紀錄晚到：丟掉，不要讓展開倒退
      }
      v.abrRxHave = true;
      v.abrRxPrevLo = lo;
      const int64_t rxUs = v.abrRxHi + lo;
      const int64_t diff = rxUs - txUs;
      if (!v.abrOwdHave) {
        v.abrOwdHave = true;
        v.abrOwdOffsetUs = diff;
      }
      // 相對值＋10 s：delay_trend 只收正值；第一筆之後若更快（偏移變小）仍為正
      const double owdMs = (double) (diff - v.abrOwdOffsetUs) / 1000.0 + 10000.0;  // 餘裕 10 s（第一筆可能是慢的）
      if (v.vrAbrFast && owdMs > 0.0) {
        v.vrAbrFast->on_owd(owdMs, now);
      }

      // §VIPLE-VR-LAT10：收集每幀延遲分解統計（各階段若缺少時間戳則略過該階段）
      ++v.latMatchedFrames;
      if (v.latKB.size() < 4096) {
        v.latKB.push_back((double) rec.bytes / 1024.0);
      }
      const int64_t presentUs = slot.present_us.load(std::memory_order_relaxed);
      const int64_t encStartUs = slot.enc_start_us.load(std::memory_order_relaxed);
      const int64_t encEndUs = slot.enc_end_us.load(std::memory_order_relaxed);
      const int64_t firstSendUs = slot.first_send_us.load(std::memory_order_relaxed);
      int64_t lastSendUs = slot.last_send_us.load(std::memory_order_relaxed);
      // §PERF-1113（審查 05 第 8 項）：多連線時 slot 裡記的是「複製進各連線佇列完成」的時刻，封包要等送出執行緒逐包送完才
      // 離開。向 hub 查幀尾那一批實際送完的時刻（多條連線取最早的），查得到就用它算 send／oneway／host，並另外統計兩者的差
      // （txq）。查不到（單一路徑、幀尾沒送完）維持原值。ABR 的單向延遲趨勢用的 slot.us 不動，控制器看到的數字不變。
      if (lastSendUs > 0 && session->vrLinks) {
        const int64_t wireUs = session->vrLinks->frame_sent_us(frame);
        if (wireUs > 0 && (firstSendUs <= 0 || wireUs >= firstSendUs)) {
          ++v.latWireFrames;
          if (v.latTxQueue.size() < 4096) {
            v.latTxQueue.push_back((double) std::max<int64_t>(0, wireUs - lastSendUs) / 1000.0);
          }
          lastSendUs = wireUs;
        }
      }
      // client 時間只有低 32 位元（rxUs 的高位是從 0 展開的，只能看相對變化）：用時鐘偏移推出 client 現在大約的時間，
      // 再把低 32 位元補到離它最近的那一圈，得到完整的 client 時間，才能換成 server 時鐘
      // 時鐘偏移是「server 的 vr_clock（QPC）− client」，這裡的各段時間戳是 steady_clock，兩者起點不同：用同一刻的兩個讀數換算
      int64_t arrivalServerUs = 0;
      if (clk_ready) {
        const int64_t nowSteadyUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const int64_t nowQpcUs = (int64_t) ((double) platf::vr_clock_ticks() * 1e6 / (double) platf::vr_clock_frequency());
        const int64_t clientNowUs = nowQpcUs - clk_offset_us;
        int64_t full = (clientNowUs & ~(int64_t) 0xFFFFFFFF) + (int64_t) lo;
        if (full - clientNowUs > ((int64_t) 1 << 31)) {
          full -= (int64_t) 1 << 32;
        } else if (clientNowUs - full > ((int64_t) 1 << 31)) {
          full += (int64_t) 1 << 32;
        }
        arrivalServerUs = full + clk_offset_us - (nowQpcUs - nowSteadyUs);
      }

      if (presentUs > 0 && encStartUs > 0 && v.latPresentToEnc.size() < 4096) {
        v.latPresentToEnc.push_back((double) (encStartUs - presentUs) / 1000.0);
      }
      if (encStartUs > 0 && encEndUs > 0 && v.latEnc.size() < 4096) {
        v.latEnc.push_back((double) (encEndUs - encStartUs) / 1000.0);
      }
      if (encEndUs > 0 && firstSendUs > 0 && v.latEncToSend.size() < 4096) {
        v.latEncToSend.push_back((double) (firstSendUs - encEndUs) / 1000.0);
      }
      if (firstSendUs > 0 && lastSendUs > 0 && v.latSend.size() < 4096) {
        v.latSend.push_back((double) (lastSendUs - firstSendUs) / 1000.0);
      }
      if (clk_ready && lastSendUs > 0 && v.latOneway.size() < 4096) {
        v.latOneway.push_back((double) (arrivalServerUs - lastSendUs) / 1000.0);
      }
      if (presentUs > 0 && lastSendUs > 0 && v.latHost.size() < 4096) {
        v.latHost.push_back((double) (lastSendUs - presentUs) / 1000.0);
      }
      if (clk_ready && presentUs > 0 && v.latToClient.size() < 4096) {
        v.latToClient.push_back((double) (arrivalServerUs - presentUs) / 1000.0);
      }
    }
    // 收／送速率：每 500 ms 一次（僅在 vrAbrFast 啟用時通知控制器）
    if (v.vrAbrFast) {
      if (v.abrRateWinStart == std::chrono::steady_clock::time_point {}) {
        v.abrRateWinStart = now;
        v.abrTxBytesWinStart = v.abrTxBytes.load(std::memory_order_relaxed);
        v.abrRxBytesWin = 0;
        v.abrFbFramesExpected = v.abrFbFramesGot = 0;
      } else if (now - v.abrRateWinStart >= std::chrono::milliseconds(500)) {
        const double sec = std::chrono::duration<double>(now - v.abrRateWinStart).count();
        const uint64_t tx = v.abrTxBytes.load(std::memory_order_relaxed);
        const int recvKbps = (int) (v.abrRxBytesWin * 8.0 / 1000.0 / sec);
        const int sendKbps = (int) ((tx - v.abrTxBytesWinStart) * 8.0 / 1000.0 / sec);
        v.vrAbrFast->on_rates(recvKbps, sendKbps, now, v.abrFbFramesExpected, v.abrFbFramesGot);
        v.abrRateWinStart = now;
        v.abrTxBytesWinStart = tx;
        v.abrRxBytesWin = 0;
        v.abrFbFramesExpected = v.abrFbFramesGot = 0;
      }
      // §VR-ABR-WAN：外地線路排了一刀就馬上套用，等下一個 500 ms 的 tick 佇列還會再長（區網恆為 false）
      if (v.vrAbrFast->remote_cut_pending()) {
        run_abr_aimd(session, 0, 0, "fast-loss");
      }
    }

    // §VIPLE-VR-LAT10：每 10 秒輸出一次延遲分解統計
    if (v.latLastLog == std::chrono::steady_clock::time_point {}) {
      v.latLastLog = now;
    } else if (now - v.latLastLog >= 10s) {
      vr_log_lat_summary(session, false);
      v.latLastLog = now;
    }
  }

  /**
   * @brief §VR-LINK-CTRL：連線層送來的 0x5507（hub 的接收執行緒；已解密、已去重）。只收時間敏感、處理函式可以在
   *        別條執行緒跑的那幾種；其餘（CONFIG、CLIENT_TIMING、LINK_HELLO…）只走 ENet，從這裡來的一律忽略。
   */
  static void vr_handle_c2s_from_link(session_t *session, ::vr::session_state_t &vr_state, const std::string_view &payload) {
    const auto *p = (const std::uint8_t *) payload.data();
    const std::size_t size = payload.size();
    std::size_t off = 0;
    while (off + 2 <= size) {
      const std::uint8_t type = p[off];
      const std::uint8_t len = p[off + 1];
      if (off + 2 + len > size) {
        vr_state.count_c2s_truncated();
        break;
      }
      const std::uint8_t *body = p + off + 2;
      if (type == VIPLE_VR_C2S_LOSS && len >= sizeof(VIPLE_VR_TLV_LOSS)) {
        VIPLE_VR_TLV_LOSS loss;
        std::memcpy(&loss, body, sizeof(loss));
        vr_handle_loss(session, vr_state, loss);
      } else if (type == VIPLE_VR_C2S_LATCH && len >= VIPLE_VR_TLV_LATCH_MIN) {
        vr_state.count_c2s(type);
        VIPLE_VR_TLV_LATCH latch {};  // 舊 client 沒有 hostFrame：留 0
        std::memcpy(&latch, body, std::min<std::size_t>(len, sizeof(latch)));
        vr_handle_latch(session, vr_state, latch);
      } else if (type == VIPLE_VR_C2S_FRAME_FEEDBACK) {
        vr_state.count_c2s(type);
        vr_handle_frame_feedback(session, body, len);
      } else if (type == VIPLE_VR_C2S_NET_SWITCH) {
        vr_state.count_c2s(type);
        vr_handle_net_switch(session, body, len);
      } else if (type == VIPLE_VR_C2S_NACK && session->vrLinks) {
        // §VR-LINK-REPAIR：client 回報某個 FEC block 缺哪些 shard；補哪些、走哪條由 hub 決定
        vr_state.count_c2s(type);
        const auto r = session->vrLinks->on_nack(body, len);
        if (r.resent > 0) {
          // 「補之前還差幾個才夠還原」＝這份回報救回來的缺包數（多補的餘裕不算）。另外記在 vrRepairAccum：補得回來的
          // 不當成丟包、不降碼，量大時只擋回升（見 kVrAbrRepairHoldPct）；補完還剩的洞由 client 的 FEC status 照常
          // 回報。不碰 fecLossAccum 與 lastFecStatusTime：ping tick 與 FEC status 的排空節奏不受補包影響。
          // FEC 百分比仍然只跟「救不回的幀」（LOSS）調，這裡只延後它的回降。
          std::lock_guard<std::mutex> lk(session->video.abrMutex);
          session->video.vrRepairAccum.fetch_add((int) r.needed);
          session->video.vrHitchAccum.fetch_add(1);  // §VR-ABR-WAN-HITCH：這一幀在 client 那邊停下來等了
          session->video.videoShardsSentAccum.fetch_add((int) r.resent);
          vr_fec_hold_locked(session, std::chrono::steady_clock::now());
          session->video.vrFecEpisode.on_nack_hold();  // 量測：升高期間有幾次是補包在延後回降
        }
      }
      off += 2 + len;
    }
  }

  /**
   * @brief §VR-REPAIR-RTT（量測）：把一份 client 的 FEC status（0x5502）依「靠 FEC 還原成功／收到的不夠而放棄／幀號跳號時
   *        合成的那一份」記進這 10 秒的計數（vr_control_tick 印成 [VIPLE-VR-FECSTAT]；最後一類印成 wholeFrame，是份數、
   *        不是整幀沒到的幀數，見 vr_fec_spread.h）。只記帳，不影響位元率與 FEC 的調整。
   * @param fec SS_FRAME_FEC_STATUS 的本體（big-endian；呼叫端已經確認至少 18 B）。呼叫端握著 abrMutex。
   */
  static void vr_note_fec_status_locked(session_t *session, const uint8_t *fec) {
    if (!session->vr) {
      return;
    }
    const auto be16 = [fec](std::size_t off) {
      return (unsigned) ((uint16_t(fec[off]) << 8) | fec[off + 1]);
    };
    // 10：totalDataPackets、12：totalParityPackets、14：receivedDataPackets、16：receivedParityPackets
    const unsigned totalData = be16(10);
    const unsigned totalParity = be16(12);
    const unsigned recvData = be16(14);
    const unsigned recvParity = be16(16);
    session->video.vrFecStat.add(totalData, totalParity, recvData, recvParity);
    {
      // 量測：這一份相對於基準 FEC 與再高一級的位置（升高的 parity 有沒有用到、差一級就救得回的失敗）。
      // 「再高一級」照 vr_fec_on_loss 的升法；status 比 FEC 變動晚到的那幾份會差一級，只影響變動當下
      const int base = config::stream.fec_percentage;
      int cur = session->video.adaptiveFecPercentage.load();
      if (cur == 0) {
        cur = base;
      }
      const int next = cur >= kVrFecLossMax ? cur : std::min(cur + kVrFecLossStep, kVrFecLossMax);
      const auto use = ::vr::fecspread::account_status(totalData, totalParity, recvData, recvParity, base, next,
                                                       (unsigned) std::max(session->config.minRequiredFecPackets, 0));
      session->video.vrFecStat.elevated_use += use.elevated_use ? 1 : 0;
      session->video.vrFecStat.near_miss += use.near_miss ? 1 : 0;
      session->video.vrFecEpisode.on_status(use, std::chrono::steady_clock::now());
      // §VR-FEC-WAN：再低一階（−5%）的 parity 就不夠還原這個 block
      if (use.st == ::vr::fecspread::status_e::recovered && cur > base &&
          totalData - recvData > ::vr::fecspread::parity_for(totalData, std::max(cur - ::vr::abr::k_wan_fec_step, base),
                                                             (unsigned) std::max(session->config.minRequiredFecPackets, 0))) {
        session->video.vrWanFec.on_need(std::chrono::steady_clock::now());
      }
    }
    if (session->video.vrAbrFast) {
      const auto st = ::vr::fecspread::classify_status(totalData, totalParity, recvData, recvParity);
      if (st == ::vr::fecspread::status_e::failed) {
        // §VR-ABR-WAN-DROP：這一幀收到幾成。送出時刻查得到才用（幀號對得上）；區網規則下控制器不理會
        const uint32_t frame = ((uint32_t) be16(0) << 16) | be16(2);
        const auto &slot = session->video.abrTx[frame & 2047];
        if (slot.frame.load(std::memory_order_acquire) == frame) {
          const std::chrono::steady_clock::time_point tx {std::chrono::microseconds(slot.us.load(std::memory_order_relaxed))};
          session->video.vrAbrFast->on_short_frame(frame, (int) (totalData + totalParity), (int) (recvData + recvParity), (int) be16(8), tx,
                                                   std::chrono::steady_clock::now());
        }
        session->video.vrAbrFast->on_fec_failed(1, std::chrono::steady_clock::now());
      }
    }
  }

  /**
   * @brief VR session 的控制迴圈工作（只在 control 執行緒、peer 已連上時呼叫）：
   *        STATE（連上後一次）、1 Hz STATS 與 RTT 下限、drain outbox、10 秒統計 log。
   */
  /**
   * @brief §VR-CTRL-DOWN-S2C（2026-11-08）：ENet 斷線、多連線還活著時（control 執行緒）。以前這段期間整個 outbox 不動，
   *        震動全卡在 host，ENet 回來才一次送出、多半已過期（頭盔自動網路選擇暫停家用 Wi-Fi 時，手把震動消失 18～25 秒）。
   *        震動照樣走連線；可靠訊息留到 ENet 回來（上限 256 則）；其餘即時訊息丟掉。
   */
  static void vr_drain_s2c_ctrl_down(session_t *session) {
    auto &ctl = session->vrCtrl;
    for (auto &msg : session->vr->drain_s2c()) {
      if (msg.tlv.empty()) {
        continue;
      }
      if (msg.tlv[0] == VIPLE_VR_S2C_HAPTIC && vr_link_ctrl(session)) {
        session->vrLinks->send_s2c(std::string_view {(const char *) msg.tlv.data(), msg.tlv.size()});
        ++ctl.downHaptics;
      } else if (msg.reliable) {
        if (ctl.heldReliable.size() < 256) {
          ctl.heldReliable.push_back(std::move(msg));
        } else {
          ++ctl.heldDropped;
        }
      } else {
        ++ctl.downDropped;
      }
    }
  }

  /**
   * @brief 現在這一刻換算成 client 的時鐘（ns），給震動事件判斷過期用；時鐘還沒對上時回 0（client 不判斷過期）。
   */
  static uint64_t vr_client_now_ns(::vr::session_state_t &vr_state) {
    const auto cs = vr_state.clock_stats(false);
    if (!cs || !cs->ready) {
      return 0;
    }
    const int64_t now_server_ns = ::vr::clk::ticks_to_ns(platf::vr_clock_ticks(), platf::vr_clock_frequency());
    const int64_t client_now_ns = now_server_ns - cs->offset_ns;
    return client_now_ns > 0 ? (uint64_t) client_now_ns : 0;
  }

  /**
   * @brief vr_dev_haptic_every_ms（dev）：定時排一次短震動，左右手輪流（control 執行緒）。
   *        控制連線在不在都排：排進同一個 outbox，由平常的送出路徑決定走控制連線還是影像連線。
   */
  static void vr_dev_haptic_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    const int every = config::vr.dev_haptic_every_ms;
    auto &ctl = session->vrCtrl;
    if (every <= 0 || now < ctl.devHapticNext) {
      return;
    }
    ctl.devHapticNext = now + std::chrono::milliseconds(every);
    const uint8_t device = ctl.devHapticRight ? VIPLE_VR_POSE_RIGHT : VIPLE_VR_POSE_LEFT;
    ctl.devHapticRight = !ctl.devHapticRight;
    (void) session->vr->queue_haptic(device, 10'000, 0.0f, 0.3f, vr_client_now_ns(*session->vr));
  }

  // §REVIEW-1111：§VR-MULTILINK-HOTADD 用的主機 IPv4 位址快照。第一次要的時候起一條背景執行緒每秒更新一次，
  // 5 秒沒有人要就自己結束（下次再起）。快照本身放在不釋放的堆積物件上。
  // §HOTSPOT-JOIN（2026-11-26）：執行緒不再 detach。列舉網卡會用到行程裡的靜態物件，關閉時要能叫醒並 join。
  static bool vr_link_addr_snapshot(std::vector<std::array<uint8_t, 4>> &out) {
    struct state_t {
      std::mutex mtx;
      std::vector<std::array<uint8_t, 4>> addrs;
      bool valid = false;
      std::atomic<int64_t> last_req_ms {0};
      std::atomic<bool> running {false};
    };
    static state_t *const st = new state_t;
    const auto now_ms = []() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    st->last_req_ms.store(now_ms(), std::memory_order_relaxed);
    if (!st->running.exchange(true)) {
      auto &bg = hotspot_bg();
      std::thread retired;
      bool started = false;
      try {
        {
          std::lock_guard lk(bg.mtx);
          if (!bg.stop.load(std::memory_order_acquire) && !bg.joined) {
            // §HOTSPOT-JOIN（2026-11-26）：先登記 atexit 再建立。建立失敗要把 running 還原，不然這條快照再也不會重起。
            hotspot_bg_arm_atexit();
            std::thread thr([now_ms, st] {
              platf::set_thread_name("vr_link_addrs");
              auto &bg = hotspot_bg();
              for (;;) {
                if (bg.stop.load(std::memory_order_acquire)) {
                  std::lock_guard lk(st->mtx);
                  st->valid = false;
                  st->running.store(false);
                  return;
                }
                std::vector<std::array<uint8_t, 4>> addrs;
                for (const auto &iface : platf::enum_net_interfaces()) {
                  boost::system::error_code ec;
                  const auto a = boost::asio::ip::make_address_v4(iface.address, ec);
                  if (!ec) {
                    addrs.push_back(a.to_bytes());
                  }
                }
                std::sort(addrs.begin(), addrs.end());
                addrs.erase(std::unique(addrs.begin(), addrs.end()), addrs.end());
                {
                  std::lock_guard lk(st->mtx);
                  st->addrs = std::move(addrs);
                  st->valid = true;
                }
                {
                  std::unique_lock sl(bg.sleep_mtx);
                  // 沒有 stop 就等滿 1 秒（跟原本的 sleep_for 一樣）。stop 會立刻回來。
                  bg.sleep_cv.wait_for(sl, 1s, [&bg] {
                    return bg.stop.load(std::memory_order_acquire);
                  });
                }
                if (bg.stop.load(std::memory_order_acquire) || now_ms() - st->last_req_ms.load(std::memory_order_relaxed) > 5000) {
                  std::lock_guard lk(st->mtx);
                  st->valid = false;  // 下次重新起來之前不要給舊資料
                  st->running.store(false);
                  return;
                }
              }
            });
            retired = std::move(bg.addrs);
            bg.addrs = std::move(thr);
            started = true;
          }
        }
        if (!started) {
          st->running.store(false);
        }
        if (retired.joinable()) {
          retired.join();  // 上一條已在收尾，不拿 bg.mtx
        }
      } catch (...) {
        // §HOTSPOT-JOIN（2026-11-26）：建立沒完成就把 running 還原；已經移出來的上一條先 join，避免解構時 terminate。
        if (!started) {
          st->running.store(false);
        }
        if (retired.joinable()) {
          retired.join();
        }
        throw;
      }
    }
    std::lock_guard lk(st->mtx);
    if (!st->valid) {
      return false;
    }
    out = st->addrs;
    return true;
  }

  /**
   * @brief §FLAT-REPAIR（2026-11-20）：平面（2D）場次從連線層收到的 0x5507（hub 的接收執行緒；已解密、已去重）。
   *        只認 NACK——LOSS／LATCH 等綁著 VR 的恢復狀態機，平面場次沒有 session->vr，一律忽略。
   *
   * 保護（補包不可以讓壅塞更嚴重）：
   *   - hub 自己的額度：每秒補送的封包數不超過影像封包率的 15%（repair_budget_t，最多存 600 個），用完回 GONE；
   *   - 壅塞等級到 L2（延遲降碼的條件成立）以上、而且 RTT 夠長（≥ 150 ms，遲滯到 100 ms；與 IDR 提示同一個條件
   *     abr_cong::congestion_t::congested_for_recovery）就不補：這時掉的包是佇列滿出來的，再送只會更滿，交給 ABR 降碼與 IDR；
   *   - 補不了的一律回 REPAIR_GONE，client 立刻照原本的方式放棄這一幀（要 IDR），不會白等到期限。
   * 補送的封包記進 videoShardsSentAccum（實際送出的 shard 數）；丟包的帳不動——補回來的在 client 看來就是收到了，
   * 補不回來的照原本的 FEC status／loss stats 回報。
   */
  static void flat_handle_c2s_from_link(session_t *session, const std::string_view &payload) {
    if (!session->flatMl || !session->vrLinks) {
      return;
    }
    const auto *p = (const std::uint8_t *) payload.data();
    const std::size_t size = payload.size();
    std::size_t off = 0;
    while (off + 2 <= size) {
      const std::uint8_t type = p[off];
      const std::uint8_t len = p[off + 1];
      if (off + 2 + len > size) {
        break;
      }
      if (type == VIPLE_VR_C2S_NACK) {
        ::abr_cong::level_e level;
        bool refuse;
        uint32_t rttMs;
        {
          std::lock_guard<std::mutex> lk(session->video.abrMutex);
          level = session->video.abrCong.level();
          // 審查 11-20 第二輪（C09）：和 IDR 提示同一個條件（L2 以上且 RTT ≥ 150 ms，遲滯到 100 ms）。
          // 以前 L2 就拒補：區網 Wi-Fi 一陣停頓讓趨勢判成過載時，IDR 閘門照 §IDR-FAST 快速補送（不是壅塞），
          // 補包卻被關掉（是壅塞），本來幾毫秒救得回來的幀變成凍結到 IDR 進來
          // 審查 11-21：另外要等級還新鮮。ABR 停在 L3、不再有新的一輪時 last_update_ 不前進，不看新鮮度會永久拒補。
          refuse = session->video.abrCong.refuse_repair(std::chrono::steady_clock::now());
          rttMs = session->video.abrRttLastMs;
        }
        const auto r = session->vrLinks->on_nack(p + off + 2, len, refuse);
        if (refuse) {
          if (!session->flatRepairRefuseLogged.exchange(true, std::memory_order_relaxed)) {
            BOOST_LOG(info) << "[VIPLE-FLAT-REPAIR] first refusal this session: congestion level L" << (int) level << " rtt=" << rttMs
                            << "ms (rttSlow=1) - lost packets are not resent while the link is congested (IDR and bitrate control take over)";
          }
        } else if (r.resent > 0) {
          session->video.videoShardsSentAccum.fetch_add((int) r.resent, std::memory_order_relaxed);
          if (!session->flatRepairFirstLogged.exchange(true, std::memory_order_relaxed)) {
            BOOST_LOG(info) << "[VIPLE-FLAT-REPAIR] first resend this session: " << r.resent << " packets (" << r.needed
                            << " needed to rebuild the block)";
          }
        }
      }
      off += 2 + len;
    }
  }

  // §FLAT-ML：平面場次的多連線週期工作（控制執行緒；放在函式裡——控制迴圈在 KITTY_WHILE_LOOP 巨集內，逗號會被當成引數分隔）
  static void flat_link_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    // §FLAT-ML：VR 場次在 vr_control_tick 做的兩件事——熱加入的位址通知、每條連線的 10 秒統計
    if (session->flatMl && session->vrLinks) {
      if (now - session->flatAddrsAt >= 1s && (session->vrLinks->features() & VIPLE_VR_LINK_F_HOTADD)) {
        session->flatAddrsAt = now;
        std::vector<std::array<uint8_t, 4>> addrs;
        if (vr_link_addr_snapshot(addrs) && (!session->flatLinkAddrsSent || addrs != session->flatLinkAddrs)) {
          ::vr::s2c_msg_t msg;
          msg.tlv = ::vr::multilink::format_addrs_tlv(addrs);
          msg.reliable = true;
          if (!send_vr_s2c(session, msg)) {
            session->flatLinkAddrs = addrs;
            session->flatLinkAddrsSent = true;
            BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add server link addresses updated (" << addrs.size() << ")";
          }
        }
      }
      if (now - session->flatStatsAt >= 10s) {
        session->flatStatsAt = now;
        // §LOGDROP-1127：每 10 秒只印短摘要；完整行每 60 秒一次（或 debug 等級）。
        std::string summary;
        if (const auto line = session->vrLinks->take_stats_line(&summary); !line.empty()) {
          const bool full = now - session->flatLinkFullLogAt >= 60s || config::sunshine.min_log_level <= 1;
          if (full) {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] 10s full: " << line;
            session->flatLinkFullLogAt = now;
          } else {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] 10s: " << summary;
          }
        }
        // §FLAT-REPAIR：補包的 10 秒彙總（這 10 秒沒有任何回報時是空字串，不印）
        if (const auto line = session->vrLinks->take_repair_line(); !line.empty()) {
          BOOST_LOG(info) << "[VIPLE-FLAT-REPAIR] 10s: " << line;
        }
      }
    }
  }

  /// 這一場走我們自己的 OpenXR runtime（Linux 全部、Windows 協商成 runtime 路徑的場次），不是 SteamVR driver
  static bool vr_own_runtime(const ::vr::negotiated_t &neg) {
#if defined(__linux__)
    return neg.pcvr;
#else
    return neg.pcvr && neg.win_runtime;
#endif
  }

  // ── §VR-RATE-HZ（2026-12-05）：場次中途換更新率（規則在 vr/vr_refresh.h）──────────────────────────────
  static ::vr::refresh::ctx_t vr_refresh_ctx(::vr::session_state_t &vr_state) {
    ::vr::refresh::ctx_t c;
    c.pcvr = vr_state.negotiated().pcvr;
    const bool own = vr_own_runtime(vr_state.negotiated());
    // 編排器還沒走到 runtime 的場次之前，bridge 問到的是 SteamVR driver（上一場留著的），不算數
    c.driver_capable = c.pcvr && own == ::vr::runtime_lead::active() && ::vr::bridge::refresh_capable();
    c.dual_steamvr = vr_state.negotiated().dual_eye && !own;
    c.session_hz_x10 = vr_state.refresh().session_hz_x10();
    c.live_hz_x10 = vr_state.refresh().live_hz_x10();
    c.pending = vr_state.refresh().pending();
    c.div = vr_state.rate_div();  // 半速中不接受會讓串流低於 45 fps 的更新率
    return c;
  }

  /// 排一則 S2C_HZ：現在的更新率、能不能換、編碼器的平均 QP 與碼率目標（頭盔拿 QP 判斷要不要降一階）
  static void vr_refresh_status(session_t *session, ::vr::session_state_t &vr_state, uint8_t result, uint16_t seq, uint32_t first_frame, bool reliable) {
    // 同時兩場以上時 QP 是「不知道」：全域值分不出是哪一場的
    const auto sig = abr_signals::read(abr_running_sessions());
    int target = session->video.configuredBitrateKbps;
    if (session->video.vrAbrFast) {
      std::lock_guard<std::mutex> lk(session->video.abrMutex);
      target = session->video.vrAbrFast->applied_kbps();
    }
    vr_state.queue_hz_status(result, seq, ::vr::refresh::capable(vr_refresh_ctx(vr_state)), sig.avg_qp_x100, sig.codec, target, first_frame, reliable,
                             vr_own_runtime(vr_state.negotiated()));
  }

  /// §VR-HUD：每秒 STATS 後面那 16 bytes（頭盔「串流狀態」面板要的主機端數字；規則見 vr/vr_hud.h）。每 10 秒一行 [VIPLE-VR-HUD]
  static ::vr::hud::fields_t vr_hud_fields(session_t *session, ::vr::session_state_t &vr_state, std::chrono::steady_clock::time_point now) {
    auto &ctl = session->vrCtrl;
    const auto &neg = vr_state.negotiated();
    ::vr::hud::stats_in_t in;
    in.gpu.pcvr = neg.pcvr;
#if defined(__linux__)
    constexpr bool own_runtime_host = true;
#else
    constexpr bool own_runtime_host = false;
#endif
    // 兩張卡各畫一眼：Linux 與 Windows runtime 路徑的 dual_eye。Windows SteamVR 的 dual_eye 是開發用的雙影像，同一張卡編兩次
    in.gpu.two_gpus = neg.dual_eye && (own_runtime_host || neg.win_runtime);
    in.gpu.gpu_reason = neg.gpu_reason;
    in.gpu.stopped = ctl.hudDualStopped;
    in.gpu.stop_reason = ctl.hudStopReason;
    in.split_permille = ::vr::hud::live::split_permille.load(std::memory_order_relaxed);
    in.eyes_differ = ::vr::hud::live::eyes_differ.load(std::memory_order_relaxed);
    // 碼率目標與 QP：和 S2C_HZ（vr_refresh_status）同一個來源
    in.target_kbps = session->video.configuredBitrateKbps;
    if (session->video.vrAbrFast) {
      std::lock_guard<std::mutex> lk(session->video.abrMutex);
      in.target_kbps = session->video.vrAbrFast->applied_kbps();
    }
    in.avg_qp_x100 = abr_signals::read(abr_running_sessions()).avg_qp_x100;
    in.fovea_state = neg.fovea_state;
    // 渲染解析度：我們的 runtime 擷取到的每眼大小 > SteamVR driver 量到的場景層大小 > 建議值（分塊協商的算圖尺寸、或 driver 回給遊戲的比例）
    const uint32_t cap = ::vr::hud::live::capture_eye_wh.load(std::memory_order_relaxed);
    const uint32_t drv = ::vr::hud::live::driver_render_wh.load(std::memory_order_relaxed);
    uint32_t sugg_w = 0, sugg_h = 0;
    if (neg.tiles()) {
      sugg_w = (uint32_t) std::max(0, neg.params.tile_render_w);
      sugg_h = (uint32_t) std::max(0, neg.params.tile_render_h);
    } else if (const auto rs = ::vr::rscale::snapshot(); rs.active && neg.params.eye_width > 0) {
      // 和 driver 的 GetRecommendedRenderTargetSize 同一條式子；我們自己的 runtime（§VR-RSCALE-RT）下發的也是這個尺寸
      sugg_w = ((uint32_t) neg.params.eye_width * rs.applied_pct / 100u) & ~1u;
      sugg_h = ((uint32_t) neg.params.eye_height * rs.applied_pct / 100u) & ~1u;
    }
    in.render = ctl.hudRender.update(::vr::hud::pick_render(::vr::hud::live::unpack_w(cap), ::vr::hud::live::unpack_h(cap), ::vr::hud::live::unpack_w(drv),
                                                            ::vr::hud::live::unpack_h(drv), sugg_w, sugg_h));
    const ::vr::hud::fields_t f = ::vr::hud::compose(in);
    if (neg.pcvr && (ctl.hudLogAt == std::chrono::steady_clock::time_point {} || now - ctl.hudLogAt >= std::chrono::seconds(10))) {
      ctl.hudLogAt = now;
      BOOST_LOG(info) << "[VIPLE-VR-HUD] " << ::vr::hud::format_log(f) << " (session=" << ::vr::log_guid(neg.guid) << ')';
    }
    return f;
  }

  /// host 的更新率換好了（driver 已回報）：跟著週期走的東西一起換
  static void vr_refresh_applied(session_t *session, ::vr::session_state_t &vr_state, int from_hz_x10) {
    auto &ctl = session->vrCtrl;
    const int hz_x10 = vr_state.refresh().live_hz_x10();
    const int64_t period_ns = ::vr::refresh::period_ns(hz_x10);
    // LATCH 控制器：模數與 pacing 的基準都是 host 的虛擬 vsync 週期
    const auto period_u32 = (uint32_t) std::clamp<int64_t>(period_ns, 0, 50'000'000);
    vr_state.retune_latch_period(period_u32);
    // 影像批次（與補包）的期限＝兩個送出週期
    if (session->vrLinks) {
      const int64_t period_us = period_ns / 1000 * std::max(1, vr_state.rate_div());
      session->vrLinks->set_video_max_age(std::chrono::microseconds {std::clamp<int64_t>(2 * period_us, 8000, 40000)});
    }
    // 姿態預測的提前量（vsync_to_photons）：管線裡跟著顯示週期走的那一段照比例換算（和跨場次換算同一條式子）。
    // 離開協商的更新率時記下當時的值，回來時送回去；中間那一段不讓控制器學（值會記到協商更新率的名下，見 CLIENT_TIMING）
    const int session_hz_x10 = vr_state.refresh().session_hz_x10();
    if (vr_own_runtime(vr_state.negotiated())) {
      // §VR-RT-PACE：沒有 driver 可收 v2p，改調追蹤發布的時間提前量；新的週期名下照常繼續學
      const uint32_t lead = vr::runtime_lead::session_retune(period_ns);
      BOOST_LOG(info) << "[VIPLE-VR-HZ] applied " << std::format("{:.1f}", from_hz_x10 / 10.0) << " -> " << std::format("{:.1f}", hz_x10 / 10.0)
                      << " Hz (negotiated " << std::format("{:.1f}", session_hz_x10 / 10.0) << " Hz) by the game's OpenXR runtime: vsync period "
                      << std::format("{:.3f}", period_ns / 1e6) << " ms, latch controller restarted, leadUs=" << lead
                      << ", rateDiv=" << vr_state.rate_div() << ", changes this session=" << vr_state.refresh().changes();
      return;
    }
    if (ctl.hzBaseV2pUs == 0 && vr_state.refresh().changed()) {
      ctl.hzBaseV2pUs = vr::predict::current_us();
    }
    uint32_t v2p = 0;
    if (ctl.hzBaseV2pUs != 0 && session_hz_x10 > 0 && hz_x10 > 0) {
      v2p = vr_state.refresh().changed() ?
              vr::predict::convert_for_period(ctl.hzBaseV2pUs, (uint32_t) (10'000'000 / session_hz_x10), (uint32_t) (10'000'000 / hz_x10)) :
              ctl.hzBaseV2pUs;
      vr::bridge::send_set_v2p(v2p);
      if (!vr_state.refresh().changed()) {
        ctl.hzBaseV2pUs = 0;
      }
    }
    BOOST_LOG(info) << "[VIPLE-VR-HZ] applied " << std::format("{:.1f}", from_hz_x10 / 10.0) << " -> " << std::format("{:.1f}", hz_x10 / 10.0)
                    << " Hz (negotiated " << std::format("{:.1f}", session_hz_x10 / 10.0) << " Hz): host vsync period "
                    << std::format("{:.3f}", period_ns / 1e6) << " ms, latch controller restarted, vsync_to_photons_us="
                    << (v2p != 0 ? std::to_string(v2p) : std::string {"unchanged"}) << ", rateDiv=" << vr_state.rate_div()
                    << ", changes this session=" << vr_state.refresh().changes();
  }

  /// C2S_HZ：頭盔的面板更新率換了、要 host 跟上（或只是查詢）
  static void vr_refresh_request(session_t *session, ::vr::session_state_t &vr_state, const std::uint8_t *body) {
    VIPLE_VR_TLV_HZ req {};
    std::memcpy(&req, body, sizeof(req));
    auto &rf = vr_state.refresh();
    rf.note_client();
    const bool query = req.reason == VIPLE_VR_HZ_REASON_QUERY;
    const auto ctx = vr_refresh_ctx(vr_state);
    const auto verdict = ::vr::refresh::judge(req.hzX10, query, ctx);
    const char *why = req.reason == VIPLE_VR_HZ_REASON_QUERY       ? "query" :
                      req.reason == VIPLE_VR_HZ_REASON_AUTO_DOWN   ? "auto-down (picture quality)" :
                      req.reason == VIPLE_VR_HZ_REASON_AUTO_UP     ? "auto-up" :
                      req.reason == VIPLE_VR_HZ_REASON_FOLLOW      ? "follow the headset panel" :
                      req.reason == VIPLE_VR_HZ_REASON_REVERT      ? "revert" :
                      req.reason == VIPLE_VR_HZ_REASON_REPEAT_DOWN ? "auto-down (repeated frames)" :
                                                                     "?";
    BOOST_LOG(info) << "[VIPLE-VR-HZ] request " << std::format("{:.1f}", req.hzX10 / 10.0) << " Hz seq=" << req.seq << " reason=" << why
                    << " (now " << std::format("{:.1f}", ctx.live_hz_x10 / 10.0) << " Hz, negotiated " << std::format("{:.1f}", ctx.session_hz_x10 / 10.0)
                    << " Hz, " << (vr_own_runtime(vr_state.negotiated()) ? "runtime" : "driver") << " capable=" << ctx.driver_capable << ") -> " << ::vr::refresh::verdict_name(verdict);
    switch (verdict) {
      case ::vr::refresh::verdict_e::apply:
        {
          const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
          const uint32_t mhz = rf.begin(req.hzX10, req.seq, now_ms);
          if (!::vr::bridge::send_set_refresh(mhz)) {
            // driver 剛好斷線（或 runtime 的場次剛結束）：當成逾時處理（下一輪 poll 不會等到回報），直接拒絕
            (void) rf.poll(0, now_ms + ::vr::refresh::k_driver_timeout_ms);
            BOOST_LOG(warning) << "[VIPLE-VR-HZ] " << (vr_own_runtime(vr_state.negotiated()) ? "runtime" : "driver") << " not reachable; refresh stays " << std::format("{:.1f}", rf.live_hz_x10() / 10.0) << " Hz";
            vr_refresh_status(session, vr_state, VIPLE_VR_HZ_RESULT_REFUSED, req.seq, 0, true);
          }
          break;
        }
      case ::vr::refresh::verdict_e::already:
        vr_refresh_status(session, vr_state, VIPLE_VR_HZ_RESULT_APPLIED, req.seq, vr_state.next_frame(), true);
        break;
      default:
        vr_refresh_status(session, vr_state, VIPLE_VR_HZ_RESULT_REFUSED, req.seq, 0, true);
        break;
    }
  }

  /// control 執行緒每輪：等 driver 回報、每秒的狀態
  static void vr_refresh_tick(session_t *session, ::vr::session_state_t &vr_state, std::chrono::steady_clock::time_point now) {
    auto &rf = vr_state.refresh();
    if (!rf.client_seen()) {
      return;  // 舊 client：什麼都不送
    }
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    if (rf.pending()) {
      const int from_hz_x10 = rf.live_hz_x10();
      const uint32_t live_mhz = ::vr::bridge::live_refresh_mhz();
      const bool attached = vr_own_runtime(vr_state.negotiated()) && ::vr::bridge::refresh_capable();
      const uint32_t confirmed = ::vr::refresh::confirmed_mhz(live_mhz, rf.pending_mhz(), rf.pending_ms(now_ms), attached);
      if (const auto o = rf.poll(confirmed, now_ms)) {
        if (o->applied) {
          if (confirmed != live_mhz) {
            BOOST_LOG(info) << "[VIPLE-VR-HZ] the game has not started a frame for " << o->took_ms
                            << " ms (loading?); its OpenXR runtime switches at the next one";
          }
          vr_refresh_applied(session, vr_state, from_hz_x10);
          vr_refresh_status(session, vr_state, VIPLE_VR_HZ_RESULT_APPLIED, o->seq, vr_state.next_frame(), true);
        } else {
          // driver 沒有在時限內套用：叫它回到原本的值（它可能晚一點才套用），拒絕這一筆
          ::vr::bridge::send_set_refresh(o->revert_mhz);
          BOOST_LOG(warning) << "[VIPLE-VR-HZ] " << (vr_own_runtime(vr_state.negotiated()) ? "the game's OpenXR runtime" : "driver") << " did not confirm the new refresh rate within " << o->took_ms << " ms; staying at "
                             << std::format("{:.1f}", o->hz_x10 / 10.0) << " Hz";
          vr_refresh_status(session, vr_state, VIPLE_VR_HZ_RESULT_REFUSED, o->seq, 0, true);
        }
      }
    } else if (vr_own_runtime(vr_state.negotiated()) &&
               ::vr::refresh::should_resend(rf.changed(), false, ::vr::bridge::requested_refresh_mhz(), rf.live_hz_x10(), now_ms - session->vrCtrl.hzResendMs)) {
      // §VR-RT-PACE：同一場裡遊戲重新開啟（§VR-COMPAT 換一種開法）：指令從頭開始，runtime 會照協商的更新率跑
      session->vrCtrl.hzResendMs = now_ms;
      if (::vr::bridge::send_set_refresh((uint32_t) rf.live_hz_x10() * 100u)) {
        BOOST_LOG(info) << "[VIPLE-VR-HZ] the game was started again in this session; asking its OpenXR runtime for "
                        << std::format("{:.1f}", rf.live_hz_x10() / 10.0) << " Hz again";
      }
    }
    if (rf.status_due(now_ms)) {
      vr_refresh_status(session, vr_state, VIPLE_VR_HZ_RESULT_STATUS, 0, 0, false);
    }
  }

  static void vr_control_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    auto &vr_state = *session->vr;
    auto &ctl = session->vrCtrl;

    if (ctl.lastLog == std::chrono::steady_clock::time_point {}) {
      ctl.lastLog = now;
      ctl.lastStats = now;
      ctl.lastLogStats = vr_state.stats();
      ctl.lastRscalePersist = now;
    }

    // control 連上（或 §Q-ENET-RECONNECT 換了 peer）之後送一次 STATE（reliable）
    const bool pcvr = vr_state.negotiated().pcvr;
    if (ctl.statePeer != session->control.peer) {
      ctl.statePeer = session->control.peer;
      if (!pcvr) {
        vr_state.queue_state(VIPLE_VR_STATE_STUB_ECHO, 100, VIPLE_VR_STATE_CODE_NONE);
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] control connected, STATE stub-echo queued (session="
                        << ::vr::log_guid(vr_state.negotiated().guid) << ')';
      } else {
        ctl.stateSeq = UINT64_MAX;  // 換 peer：重送目前的編排狀態
        ctl.rscaleSeq = UINT64_MAX;  // §VR-RSCALE-AUTO：算圖比例也重送
      }
      // §VR-DUALGPU：client 選 on 卻改用單卡 → VR 控制通道建好後送一次 NOTICE 7
      if (!ctl.dualUnavailableSent) {
        ctl.dualUnavailableSent = true;
        if (const auto reason = vr_state.negotiated().dual_gpu_unavailable_reason) {
          vr_state.queue_notice(VIPLE_VR_NOTICE_DUAL_GPU_UNAVAILABLE, *reason);
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] NOTICE dual-unavailable reason=" << (int) *reason
                          << " (session=" << ::vr::log_guid(vr_state.negotiated().guid) << ')';
        }
      }
    }
    // §VR-NETBENCH：網路測試不經過編排器，直接回報 HMD_ACTIVE（client 等這個才開始顯示）
    if (pcvr && vr_state.negotiated().bench) {
      if (ctl.stateSeq != 1) {
        ctl.stateSeq = 1;
        vr_state.queue_state(VIPLE_VR_STATE_HMD_ACTIVE, 100, VIPLE_VR_STATE_CODE_NONE);
        BOOST_LOG(info) << "[VIPLE-VR-NETBENCH] STATE hmd-active (network test, session=" << ::vr::log_guid(vr_state.negotiated().guid) << ')';
      }
    }
    // M1b V5（§D.2）：pcvr 每 tick 比對編排器快照，變了就送 STATE（reliable）
    else if (pcvr) {
      const auto snap = ::vr::orchestrator::state();
      if (snap.seq != ctl.stateSeq) {
        ctl.stateSeq = snap.seq;
        vr_state.queue_state(snap.stream_state, snap.progress, snap.code);
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] STATE state=" << (int) snap.stream_state << " progress=" << (int) snap.progress << " code=" << snap.code
                        << " orch=" << ::vr::orchestrator::state_name(snap.state) << " (session=" << ::vr::log_guid(vr_state.negotiated().guid) << ')';
      }
      // §VR-DUALGPU B5：一卡一眼中途停了（畫面不斷，第一張卡改畫兩眼）→ 頭盔顯示原因
      const auto dn = ::vr::orchestrator::dual_notice();
      if (ctl.dualNoticeSeq == UINT32_MAX) {
        ctl.dualNoticeSeq = dn.seq;
      } else if (dn.seq != ctl.dualNoticeSeq) {
        ctl.dualNoticeSeq = dn.seq;
        ctl.hudDualStopped = true;
        ctl.hudStopReason = dn.reason;
        vr_state.queue_notice(VIPLE_VR_NOTICE_DUAL_GPU_DEGRADED, dn.reason);
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] NOTICE dual-degraded reason=" << (int) dn.reason << " (session=" << ::vr::log_guid(vr_state.negotiated().guid) << ')';
      }
      // §VR-RATE-AUTO：相容性退回重啟（dual -> runtime）完成、新擷取已有幀後，若目前是自動降下的半速就回全速重新評估（不動手動半速）
      const uint32_t rs = ::vr::orchestrator::relaunch_completed_seq();
      if (ctl.relaunchResetSeq == UINT32_MAX) {
        ctl.relaunchResetSeq = rs;
      } else if (rs != ctl.relaunchResetSeq) {
        ctl.relaunchResetSeq = rs;
        if (::vr::rate_guard::should_reset_after_relaunch(vr_state.rate_div(), vr_state.rate_reason())) {
          const int was_div = vr_state.rate_div();
          const int fps = vr_state.live_hz();
          if (session->vrLinks && fps > 0) {
            const int64_t period_us = 1000000 / fps;
            session->vrLinks->set_video_max_age(std::chrono::microseconds {std::clamp<int64_t>(2 * period_us, 8000, 40000)});
          }
          // seq=0 代表主機主動重設：client 收到後直接回全速重新評估，不進試升期
          vr_state.request_rate(1, 0, VIPLE_VR_RATE_REASON_AUTO_UP);
          BOOST_LOG(info) << "[VIPLE-VR-RATE] reset to full rate after relaunch (was div=" << was_div
                          << ", session=" << ::vr::log_guid(vr_state.negotiated().guid) << ')';
        }
      }
      // §VR-DXVK：「啟用」時這款遊戲的影片在雙顯卡加速下顯示不出來（編排器看到 DXVK 開不了共用貼圖）。第一次只記下 seq
      const uint32_t vn = ::vr::orchestrator::video_notice_seq();
      if (ctl.videoNoticeSeq == UINT32_MAX) {
        ctl.videoNoticeSeq = vn;
      } else if (vn != ctl.videoNoticeSeq) {
        ctl.videoNoticeSeq = vn;
        vr_state.queue_notice(VIPLE_VR_NOTICE_GAME_VIDEO_BLANK, 0);
        BOOST_LOG(info) << "[VIPLE-VR-DXVK] NOTICE game-video-blank (session=" << ::vr::log_guid(vr_state.negotiated().guid) << ')';
      }
      // §VR-STEAM-BUSY：主機的 Steam 正在更新或準備遊戲（編排器每 30 秒遞增 seq，忙完就停）。第一次只記下 seq
      const auto sb = ::vr::orchestrator::steam_busy_notice();
      if (ctl.steamBusyNoticeSeq == UINT32_MAX) {
        ctl.steamBusyNoticeSeq = sb.seq;
      } else if (sb.seq != ctl.steamBusyNoticeSeq) {
        ctl.steamBusyNoticeSeq = sb.seq;
        vr_state.queue_notice(VIPLE_VR_NOTICE_STEAM_BUSY, sb.kind);
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] NOTICE steam-busy kind=" << (int) sb.kind
                        << " task=" << ::vr::orchestrator::steam_busy_notice_task()
                        << " (session=" << ::vr::log_guid(vr_state.negotiated().guid) << ')';
      }
    }

    // §VR-RSCALE-AUTO：目前這一場的建議算圖比例（開始時送一次；中途調整會遞增 seq）。
    // 寫檔（persist）搬到這裡：bridge 執行緒只做判斷，不在 hot path 上碰檔案。
    if (now - ctl.lastRscalePersist >= 1s) {
      ctl.lastRscalePersist = now;
      ::vr::rscale::persist();
    }
    if (const auto rs = ::vr::rscale::snapshot(); rs.active && rs.seq != ctl.rscaleSeq) {
      ctl.rscaleSeq = rs.seq;
      session->video.hostStall.note_rscale_seq(rs.seq);  // §HOST-STALL：這一幀到下一幀之間算圖比例有變動
      VIPLE_VR_TLV_RSCALE t {};
      t.appliedPct = rs.applied_pct;
      t.nextPct = rs.next_pct;
      t.basePct = rs.base_pct;
      t.mode = rs.mode;
      t.reason = rs.reason;
      vr_state.queue_render_scale(t);
      BOOST_LOG(info) << "[VIPLE-VR-RSCALE] session info applied=" << t.appliedPct << "% next=" << t.nextPct << "% base=" << t.basePct
                      << "% mode=" << (t.mode == 0 ? "auto" : "fixed") << " reason=" << ::vr::rscale::reason_name(t.reason);
    }

    if (now - ctl.lastStats >= 1s) {
      ctl.lastStats = now;
      vr_publish_quic_rtt(session, vr_state);  // §M1b S1-12：時鐘對映的 RTT 來源（STATS 的 clkOffset 會用到）
      vr_state.queue_stats(vr_hud_fields(session, vr_state, now));
      vr_apply_latch(session, vr_state, vr_state.latch_idle(vr_steady_ns()));  // M4a R3：LATCH 停了就衰減

      // §VR-MULTILINK-HOTADD：1 Hz 比對主機網卡，位址集合變了就送一則 LINK_ADDRS（完整快照，ENet reliable）。
      // 不在 vr_hotspot_connect 裡直接送：那是 worker 執行緒，而 send_vr_s2c 限定 control 執行緒。
      // 只在 client 也協商了 F_HOTADD 時才送（舊 client 完全不會收到 0x09）。
      if (session->vrLinks && (session->vrLinks->features() & VIPLE_VR_LINK_F_HOTADD)) {
        // §REVIEW-1111：列舉網卡（GetAdaptersAddresses＋每張網卡一行 log）改在背景執行緒做，這裡只讀快照。
        // 這條是 VR 的控制執行緒，一輪的預算只有 4 ms（追蹤、LATCH、震動都在這裡），原本每秒有一輪被列舉佔掉。
        std::vector<std::array<uint8_t, 4>> addrs;
        if (vr_link_addr_snapshot(addrs) && (!ctl.linkAddrsSent || addrs != ctl.linkAddrs)) {
          ::vr::s2c_msg_t msg;
          msg.tlv = ::vr::multilink::format_addrs_tlv(addrs);
          msg.reliable = true;
          if (send_vr_s2c(session, msg)) {
            if (ctl.sendFailLogs++ < 5) {
              BOOST_LOG(warning) << "[VIPLE-VR-LINK] hot-add could not send LINK_ADDRS (" << addrs.size() << " addresses)";
            }
          } else {
            ctl.linkAddrs = addrs;
            ctl.linkAddrsSent = true;
            BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add server link addresses updated (" << addrs.size() << ")";
          }
        }
      }
    }

    // §VR-CTRL-DOWN-S2C：ENet 斷線期間留下來的可靠訊息先補送
    if (!ctl.heldReliable.empty() || ctl.downHaptics || ctl.downDropped) {
      BOOST_LOG(info) << "[VIPLE-VR-LINK] control connection back: " << ctl.downHaptics << " haptic event(s) went over the links meanwhile, "
                      << ctl.heldReliable.size() << " reliable message(s) held and sent now (" << ctl.heldDropped << " over the limit dropped), "
                      << ctl.downDropped << " real-time message(s) dropped";
      for (const auto &msg : ctl.heldReliable) {
        (void) send_vr_s2c(session, msg);
      }
      ctl.heldReliable.clear();
      ctl.heldDropped = ctl.downHaptics = ctl.downDropped = 0;
    }
    vr_refresh_tick(session, vr_state, now);  // §VR-RATE-HZ：等 driver 回報、每秒的狀態（排進下面的 outbox）
    for (const auto &msg : vr_state.drain_s2c()) {
      if (!msg.reliable && session->vrLinks && session->vrLinks->fault_ctrl_blocked()) {
        continue;  // 開發用故障注入（c: 規則）：ENet 上的即時訊息在這段期間送不到
      }
      if (!msg.tlv.empty() && msg.tlv[0] == VIPLE_VR_S2C_HAPTIC && vr_link_ctrl(session)) {
        session->vrLinks->send_s2c(std::string_view {(const char *) msg.tlv.data(), msg.tlv.size()});
      }
      // §REVIEW-1215 R022：msg.tlv 必非空——queue_s2c 擋空、其餘來源（make_tlv／delayed_haptics）皆至少 2 bytes，故回 -1 時 [0] 不會越界。
      if (send_vr_s2c(session, msg) && ctl.sendFailLogs < 5) {
        ++ctl.sendFailLogs;
        BOOST_LOG(warning) << "[VIPLE-VR-SESSION] failed to send VR_S2C subtype=" << (int) msg.tlv[0]
                           << (msg.reliable ? " (reliable)" : " (unsequenced)");
      }
    }

    if (now - ctl.lastLog >= 10s) {
      if (session->hotspot.watch.load()) {
        platf::vr_hotspot_keepalive();  // §VR-HOTSPOT-WATCHDOG：串流還在，熱點網卡繼續監看（C04：只替這一場 arm 的續命）
      }
      const auto cur = vr_state.stats();
      const auto &prev = ctl.lastLogStats;
      const double secs = std::chrono::duration<double>(now - ctl.lastLog).count();
      const auto rx = cur.pose_rx - prev.pose_rx;
      // §LOGDROP-1127：POSE-RX／UPLINK／CLK／TIMING 這四行降到 30 秒一次（視窗仍是 10 秒，欄位不變）。
      const bool slow_stats = now - ctl.lastSlowStatsLog >= 30s;
      if (slow_stats) {
        ctl.lastSlowStatsLog = now;
        BOOST_LOG(info) << "[VIPLE-VR-POSE-RX] 10s: rx=" << rx
                        << " (" << std::format("{:.1f}", secs > 0 ? rx / secs : 0.0) << "/s)"
                        << " ooo=" << cur.pose_ooo - prev.pose_ooo
                        << " gap=" << cur.pose_gap - prev.pose_gap
                        << " viaQuic=" << cur.pose_via_quic - prev.pose_via_quic
                        << " bad=" << cur.pose_bad - prev.pose_bad
                        << " lastId=" << cur.last_sample_id
                        << " | frames tagged=" << cur.frames_tagged - prev.frames_tagged
                        << " fallback=" << cur.frames_fallback - prev.frames_fallback
                        << " | c2s loss=" << cur.loss_rx - prev.loss_rx
                        << " waves=" << cur.refresh_waves - prev.refresh_waves
                        << " latch=" << cur.latch_rx - prev.latch_rx
                        << " timing=" << cur.timing_rx - prev.timing_rx
                        << " other=" << cur.other_c2s - prev.other_c2s;
      }
      // 2026-10-05：上行空窗（server 收到的時刻）與控制執行緒單輪耗時。tracking 樣本與其他 control 訊息共用這條
      // 執行緒、一輪只處理一個 ENet 事件，本體或某個 callback 卡住，樣本就會成串晚到（driver 端看到 > 2T 的空窗）
      {
        const auto arr = vr_state.take_arrival_stats();
        const auto loop = take_ctrl_loop_stats();
        if (slow_stats) {
          BOOST_LOG(info) << "[VIPLE-VR-UPLINK] 10s: arrivalMaxMs=" << std::format("{:.1f}", arr.max_us / 1000.0) << " gt2T=" << arr.gt2t
                          << " | ctrl loop bodyMaxUs=" << loop.body_max_us << " cbMaxUs=" << loop.cb_max_us
                          << " cbMaxType=0x" << std::format("{:04x}", loop.cb_max_type) << " slowCb=" << loop.slow_cb << " events=" << loop.events;
        }
      }
      // §VR-MULTILINK：每條連線的 10 秒統計（還沒有連線時不印）
      if (session->vrLinks) {
        // §LOGDROP-1127：每 10 秒只印短摘要；完整行每 60 秒一次（或 debug 等級）。ABR 解析仍用完整行。
        std::string link_summary;
        if (const auto line = session->vrLinks->take_stats_line(&link_summary); !line.empty()) {
          const bool full = now - ctl.lastLinkFullLog >= 60s || config::sunshine.min_log_level <= 1;
          if (full) {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] 10s full: " << line;
            ctl.lastLinkFullLog = now;
          } else {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] 10s: " << link_summary;
          }
          // §VR-PACE-AB（2026-11-13，對照測試用；vr_pace_ab_s，預設 0＝不切換）：同一場內每 N 秒在「照 vr_pace_spread_pct 攤開」
          // 與「一次送完」之間輪流。外出經 VPN 的線路幾分鐘內就會變（同一晚有一場碰上幾十秒的塌陷），分場對照比不出差別；
          // 同一場內輪流才比得出來。切換點緊接在這一行 10 秒統計之後，host 的每個 10 秒視窗都只屬於一種狀態；
          // 切換也印一行，分析腳本照它把 client 的統計分開
          if (config::vr.pace_ab_s > 0 && config::vr.pace_spread_pct > 0) {
            const auto nowAb = std::chrono::steady_clock::now();
            if (session->paceAbNext == std::chrono::steady_clock::time_point {}) {
              session->paceAbOn = true;
              session->paceAbNext = nowAb + std::chrono::seconds(config::vr.pace_ab_s);
              BOOST_LOG(info) << "[VIPLE-VR-LINK] pacing A/B: on (" << config::vr.pace_spread_pct << "%), switching every "
                              << config::vr.pace_ab_s << " s (vr_pace_ab_s)";
            } else if (nowAb + std::chrono::seconds(2) >= session->paceAbNext) {  // 2 s 餘裕：落在 N 秒附近的那一次統計就切
              session->paceAbOn = !session->paceAbOn;
              session->vrLinks->set_pace_spread_pct(session->paceAbOn ? config::vr.pace_spread_pct : 0);
              session->paceAbNext = nowAb + std::chrono::seconds(config::vr.pace_ab_s);
              BOOST_LOG(info) << "[VIPLE-VR-LINK] pacing A/B: " << (session->paceAbOn ? "on" : "off");
            }
          }
          if (session->video.vrAbrFast) {
            std::lock_guard<std::mutex> lk(session->video.abrMutex);
            size_t pos = 0;
            while ((pos = line.find("dropBlock=", pos)) != std::string::npos) {
              pos += 10;
              int db = 0;
              while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
                db = db * 10 + (line[pos] - '0');
                pos++;
              }
              if (db > 0) {
                session->video.vrAbrFast->on_drop_block(now);
              }
            }
            pos = 0;
            while ((pos = line.find("deliv=", pos)) != std::string::npos) {
              pos += 6;
              if (pos < line.size() && line[pos] != '-') {
                int pct = 0;
                while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
                  pct = pct * 10 + (line[pos] - '0');
                  pos++;
                }
                session->video.vrAbrFast->on_delivery((double) pct, now);
              }
            }
          }
        }
        if (const auto line = session->vrLinks->take_repair_line(&session->paceResendRequests); !line.empty()) {
          BOOST_LOG(info) << "[VIPLE-VR-REPAIR] 10s: " << line;
        }
      }
      // §VR-REPAIR-RTT（量測）：client 回報的 FEC status 這 10 秒的分類（有回報、或 FEC 高於基準時印）。fec＝目前的 FEC 百分比
      {
        ::vr::fecspread::status_stats_t fec_stat;
        int fec_pct = 0;
        std::string episode;  // FEC 高於基準時：這段升高期間到目前為止的實效（欄位同 [VIPLE-FEC] VR episode）
        {
          std::lock_guard<std::mutex> lk(session->video.abrMutex);
          fec_stat = std::exchange(session->video.vrFecStat, {});
          fec_pct = session->video.adaptiveFecPercentage.load();
          if (session->video.vrFecEpisode.active) {
            episode = " | episode " + session->video.vrFecEpisode.summary(now);
          }
        }
        // FEC 升高期間就算這 10 秒一份回報都沒有也印：停在高檔不動時沒有變動行，而「多送的 parity 完全沒用到」正是要看的。
        // elevatedUse／nearMiss 是這 10 秒的份數（定義見 vr_fec_spread.h 的 status_use_t），接在原有欄位後面
        if (fec_stat.any() || !episode.empty()) {
          BOOST_LOG(info) << "[VIPLE-VR-FECSTAT] 10s: " << fec_stat.line() << " | fec=" << (fec_pct != 0 ? fec_pct : config::stream.fec_percentage) << '%'
                          << " elevatedUse=" << fec_stat.elevated_use << " nearMiss=" << fec_stat.near_miss << episode;
        }
        // §VR-PACE-AUTO（vr_pace_spread_pct = auto）：攤開送由線路狀況自動開關（條件與依據見 vr_pace_auto.h）。
        // 開的條件：只有一條連線活著、補包沒有在用（每 10 秒不到 20 份請求）、救不回的 block（含整幀沒到）連續兩個視窗都 ≥ 4。
        // 開著時比例跟著幀週期走（自動半速切換時攤開的時間維持約 6.5 ms）。
        if (session->vrLinks && config::vr.pace_spread_pct < 0) {
          const bool single_link = session->vrLinks->alive_count() == 1;
          const int64_t period_us = session->vrLinks->video_max_age_us() / 2;
          const uint32_t failed = fec_stat.failed + fec_stat.gap;
          if (session->paceAuto.on_window(single_link, failed, session->paceResendRequests)) {
            const int pct = session->paceAuto.on ? ::vr::pace::pct_for_period(period_us) : 0;
            session->vrLinks->set_pace_spread_pct(pct);
            BOOST_LOG(info) << "[VIPLE-VR-LINK] pacing auto: " << (session->paceAuto.on ? "on" : "off") << " (" << session->paceAuto.reason
                            << ") spread=" << pct << "% of " << std::format("{:.1f}", period_us / 1000.0) << " ms, unrecovered blocks in the last 10 s="
                            << failed << " resend requests=" << session->paceResendRequests << " switches=" << session->paceAuto.switches;
          } else if (session->paceAuto.on) {
            if (const int pct = ::vr::pace::pct_for_period(period_us); pct != session->vrLinks->pace_spread_pct()) {
              session->vrLinks->set_pace_spread_pct(pct);  // 幀率變了：比例跟著調
            }
          }
        }
        session->paceResendRequests = 0;
      }
      // §M1b S1-12：時鐘對映 10 秒行（欄位順序見 clk::format_stats，F.10 分析腳本依賴）
      if (const auto cs = vr_state.clock_stats(true)) {
        // offset 是兩台機器各自「開機到現在」的時鐘差，差幾小時是常態，不代表對映有問題（原本超過 1 秒就印 WARN，
        // 每一場都會中）。對映好不好看這一行的 ready／steps／jitter95。
        if (slow_stats) {
          BOOST_LOG(info) << "[VIPLE-VR-CLK] 10s: " << ::vr::clk::format_stats(*cs);
        }
      }
      // M4a R3：LATCH 頻率鎖與 client 時序
      if (cur.latch_rx != prev.latch_rx) {
        const auto ls = vr_state.latch_snapshot();
        // 尾端加 err／integ／slips（累計）／dropped（累計）／mode=v2；前面的欄位順序不變
        // §VR-FENCE-LATE：最尾端再加 overloadHeld＝這 10 s 走 hold（沒有餵進控制器）的 LATCH 筆數（含在 rx 裡）。
        // 名稱沿用；§VR-CADENCE 之後「走 hold」看的是擷取端發布的 latch_hold，不一定是過載旗標（見 vr_handle_latch）。
        // §VR-CADENCE：再往後加 lockR／lockRmin／lockRmax／lockN＝LATCH 樣本的相位一致性（0＝均勻散開、1＝全部同相；
        // 這個視窗最後一次、最小、最大的值，樣本不到 20 筆印 n/a）與這個視窗收的樣本數。只是診斷（vr_latch_coherence.h）；
        // 被 hold 的樣本也算在裡面
        const auto coh = vr_state.take_latch_coherence();
        const auto lock_r = [](int permille) {
          return permille < 0 ? std::string {"n/a"} : std::format("{:.2f}", permille / 1000.0);
        };
        BOOST_LOG(info) << "[VIPLE-VR-LATCH] 10s: rx=" << cur.latch_rx - prev.latch_rx << " slackEma=" << std::format("{:.0f}", ls.slack_ema_us)
                        << "us target=" << std::format("{:.0f}", ls.target_us) << "us ppm=" << ls.ppm
                        << (pcvr ? "" : " (stub: log only)") << " haptics=" << vr_state.haptics_queued() << " resend=" << vr_state.haptics_resend_queued()
                        << " err=" << std::format("{:.0f}", ls.err_us) << "us integ=" << std::format("{:.1f}", ls.integral_ppm)
                        << " slips=" << ls.slips << " dropped=" << ls.dropped << " refills=" << ls.refills
                        << " mode=v2"
                        << " overloadHeld=" << cur.latch_held - prev.latch_held
                        << " lockR=" << lock_r(coh.r_last) << " lockRmin=" << lock_r(coh.r_min) << " lockRmax=" << lock_r(coh.r_max)
                        << " lockN=" << coh.samples
                        // §VR-LATCH-ONTIME：lateSkips＝累計沒有採用的 LATCH（影像沒趕上格線）、lockC＝只看採用的樣本的 lockR、
                        // host＝最近一則的判定（unknown＝沒有資料，照原本的做法）
                        << " lateSkips=" << ls.suspects << " lockC=" << lock_r(vr_state.take_latch_clean_coherence().r_last)
                        << " host=" << ::vr::latch::sample_name(ls.sample)
                        << " cohFrozen=" << ls.coh_frozen << " perJump=" << ls.period_jumps;
      }
      if (const auto t = vr_state.last_client_timing()) {
        // 2026-10-08：尾端加 newPer10s＝framesPresented 與上一行的差（client 這段時間顯示了幾張新影像；和 client 的
        // [VIPLE-VR-MTP10] frames new 對照）。第一行沒有上一行可比、或計數倒退（client 重建）時不印這一欄。
        std::string new_per_10s;
        if (ctl.havePresented && (int32_t) (t->framesPresented - ctl.lastPresented) >= 0) {
          new_per_10s = std::format(" newPer10s={}", t->framesPresented - ctl.lastPresented);
        }
        // §VR-BUFFER-REFILL：這 10 s 顯示「最新的前一張」／「最新那張」各幾次（client 沒開緩衝或是舊版時兩個累計值都是 0，不印）
        std::string buf_10s;
        if (ctl.havePresented && (t->bufLag1Total != 0 || t->bufLag0Total != 0) && t->bufLag1Total >= ctl.lastBufLag1 &&
            t->bufLag0Total >= ctl.lastBufLag0) {
          buf_10s = std::format(" buf lag1/lag0={}/{}", t->bufLag1Total - ctl.lastBufLag1, t->bufLag0Total - ctl.lastBufLag0);
        }
        ctl.lastBufLag1 = t->bufLag1Total;
        ctl.lastBufLag0 = t->bufLag0Total;
        ctl.lastPresented = t->framesPresented;
        ctl.havePresented = true;
        if (slow_stats) {
          BOOST_LOG(info) << "[VIPLE-VR-TIMING] 10s: presented=" << t->framesPresented << " xrMissed=" << t->xrMissed
                          << " metaMiss=" << t->metaMiss << " period=" << std::format("{:.2f}", t->displayPeriodNs / 1e6) << "ms"
                          << " decode p50/p95=" << t->decodeP50Us << '/' << t->decodeP95Us << "us"
                          << " render p50/p95=" << t->renderP50Us << '/' << t->renderP95Us << "us"
                          << " slack p50/p05=" << t->slackP50Us << '/' << t->slackP05Us << "us"
                          << " mtp p50/p95=" << std::format("{:.1f}", t->mtpP50_100us / 10.0) << '/' << std::format("{:.1f}", t->mtpP95_100us / 10.0) << "ms"
                          << new_per_10s << buf_10s;
        }
      }
      if (session->video.vrAbrFast) {
        std::lock_guard<std::mutex> lk(session->video.abrMutex);
        const auto &f = *session->video.vrAbrFast;
        const auto rt = f.trend().snapshot();
        const bool owd = f.owd_active(now);
        const auto ot = f.owd_trend().snapshot();
        // 同時兩場以上時全部是「不知道」（qp=- enc=-）：全域值分不出是哪一場的
        const auto sig = abr_signals::read(abr_running_sessions());
        const int qp = sig.avg_qp_x100;
        const int qp_raw = sig.avg_qp_raw_x100;
        const int qp_codec = sig.codec;
        // 行尾的 applied／enc：已套用的碼率與編碼器回報實際在用的碼率（- ＝編碼器不回報）。兩個對不上＝決定沒有進編碼器
        const int encKbps = sig.enc_kbps;
        BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] 10s: cuts=" << f.cuts()
                        << " ramps=" << f.ramps()
                        << " trims=" << f.trims()
                        << " target=" << session->video.targetBitrateKbps.load()
                        << " cap=" << f.effective_cap_kbps(now)
                        // §VR-LINKCAP：單連線上限的級數（multi＝兩條好連線、不另設）／算數的連線／有負載而且乾淨的秒數／放寬一級要幾秒
                        << " linkcap=" << (session->video.vrLinkCap.multi() ? std::string("multi") : std::format("L{}", session->video.vrLinkCap.level()))
                        << '/' << session->video.vrLinkCap.counted() << '/' << session->video.vrLinkCap.clean_s() << '/' << session->video.vrLinkCap.need_s() << 's'
                        << " floor=" << f.floor_kbps()
                        << " state=" << f.state_str()
                        // block=：擋著回升的原因（hitch-try＝§VR-ABR-WAN-CLIMB 往上試的途中，碼率固定）；沒有被擋但被放慢時是
                        // slow-feel／slow-hitch／slow-ceil／slow-guard（§VR-ABR-WAN-CEIL）／slow-over（§VR-ABR-WAN-CEIL2）
                        << " block=" << (std::strcmp(f.ramp_block_reason(now), "none") == 0 ? f.ramp_limit_reason(now) : f.ramp_block_reason(now))
                        << " qpGate=" << f.qp_saturated_x100(now) / 100 << '/' << f.qp_trim_x100(now) / 100 << (f.link_roomy(now) ? "(roomy)" : "")
                        << " randomLoss=" << f.random_losses()
                        << " lossRateCuts=" << f.loss_rate_cuts() << '/' << f.loss_rate_reverts()
                        << (f.loss_rate_disabled(now) ? "(off)" : "")
                        << " lastCong=" << f.last_congested_kbps() << '/' << f.effective_congested_kbps()
                        << (f.remote() ? std::format(" wan={}/{:.0f}ms/{}", f.remote_ref_kbps(), f.remote_queue_ms(now), f.remote_rebases()) : std::string {})  // §VR-ABR-WAN：塞車點／常駐佇列／改基準次數
                        // §VR-ABR-WAN-FEEL：最近 8 秒缺包佔送出封包的 %（＋判定成線路本來就有的 %）／往返時間中位數比這一場最低值高多少 ms／
                        // 為體感降過幾次／撤銷幾次。wan= 的佇列只看得到「長得快」的排隊（基準每秒往上放 1 ms），慢慢長出來的看這裡的 ms
                        << (f.remote() ? std::format(" feel={:.2f}%+{:.2f}/{:.0f}ms/{}/{}", f.feel_loss_pct(), f.feel_base_pct(), f.feel_rtt_excess_ms(),
                                                     f.feel_cuts(), f.feel_reverts()) :
                                         std::string {})
                        // §VR-ABR-WAN-HITCH：最近 8 秒每秒幾張幀要等補包或救不回（＋判定成線路本來就有的）
                        << (f.remote() ? std::format(" hitch={:.1f}+{:.1f}/s", f.hitch_rate(), f.hitch_base()) : std::string {})
                        // §VR-ABR-WAN-CEIL：hitchSlow＝放慢回升的門檻（每秒幾次，依幀率換算；後面的 *＝放慢中）@每秒實際送出幾幀；
                        // ceil＝這一場出過事的碼率（0＝還沒有）／從哪個碼率開始慢慢試探／現在每秒可以試探的 %／出過幾次事／
                        // 出事後多久才開始加快試探（秒；同一點附近再出事會加倍）
                        << (f.remote() ? std::format(" hitchSlow={:.2f}{}@{}fps ceil={}/{}/{:.2f}%/{}/{}s", f.hitch_slow_per_s(), f.hitch_slow() ? "*" : "",
                                                     f.stream_fps(), f.wan_trouble_kbps(), f.wan_trouble_kbps() > 0 ? f.wan_trouble_near_kbps() : 0,
                                                     f.wan_trouble_probe_pct(now), f.wan_troubles(), f.wan_trouble_quiet_s()) :
                                         std::string {})
                        // §VR-ABR-WAN-CEIL2：ceilOver＝上界以上現在每秒可以加的 %／最近撐住 60 秒以上的碼率（上界往下修不低於它，0＝沒有）／
                        // 同一個碼率帶累積兩次體感刀、記進上界的次數
                        << (f.remote() ? std::format(" ceilOver={:.2f}%/held{}/feel{}", f.wan_trouble_over_pct(now), f.wan_held(now), f.wan_feel_troubles()) :
                                         std::string {})
                        // §VR-ABR-WAN-CLIMB：climb＝次數擋著卻沒有在往上試的原因（block= 是 hitch 時看這裡，意思見 climb_idle_reason）／試過、次數
                        // 沒有變多的碼率（在它以下次數不擋回升）／記成線路本來就有的每秒次數／上次失敗的碼率@再試到它附近要隔幾秒／通過-失敗的次數
                        << (f.remote() ? std::format(" climb={}/ok{}/own{:.1f}/fail{}@{}s/{}-{}", f.climb_idle_reason(now), f.climb_ok_kbps(), f.climb_own(now),
                                                     f.climb_fail_kbps(), f.climb_wait_s(), f.climb_passes(), f.climb_fails()) :
                                         std::string {})
                        // §VR-ABR-WAN-LOSS：沒有排隊證據的降碼最低到哪裡（kbps；後面的 q＝現在有排隊的證據）／已經在保底以下而沒降的次數／
                        // 在保底把缺包記成線路本來就有的次數／確認過送得動的碼率／解碼負載回報因為同時有丟包而不採用的次數
                        << (f.remote() ? std::format(" lossFloor={}{}/{}/{}/proven{}/dec{}", f.wan_loss_floor_kbps(now), f.wan_queue_evidence(now) ? "q" : "",
                                                     f.wan_loss_floor_skips(), f.wan_floor_learns(), f.wan_proven_kbps(), f.wan_decode_skips()) :
                                         std::string {})
                        // §VR-ABR-LAN-LOSS：區網規則下沒有延遲證據的丟包刀最低到哪裡（kbps；還沒有確認過的碼率時是 10000）／
                        // 已經在保底以下而沒降的次數／在保底以下又排隊、保底往下修的次數／確認過送得動的碼率
                        << (!f.remote() ? std::format(" lanFloor={}/{}/{}/proven{}", f.lan_loss_floor_kbps(now), f.lan_loss_floor_skips(),
                                                      f.lan_floor_drops(), f.lan_proven_kbps(now)) :
                                          std::string {})
                        // §VR-ABR-UNDERUSE-1214：快爬用的確認值（kbps，確認時送出量也夠；0＝沒有）／快爬的步數／
                        // 快爬後 5 秒內就被延遲刀砍、確認值往下修的次數
                        << (!f.remote() ? std::format(" provenRamp={}/{}/{}", f.lan_ramp_proven_kbps(now), f.lan_proven_ramps(),
                                                      f.lan_proven_ramp_fails()) :
                                          std::string {})
                        << " owdStall=" << f.owd_stall_skips()
                        << " netSwitchSkips=" << f.net_switch_skips()
                        // §RATE-UNIFIED：rttSevere＝舊 RTT 絕對門檻交給控制器後「降了／判成只有上行塞而沒降」的累計次數；
                        // repair＝最近一輪的補包比例／這條線路平常的量（%），(hold)＝正在因此停止回升
                        << " rttSevere=" << f.rtt_severe_cuts() << '/' << f.rtt_severe_skips()
                        << std::format(" repair={:.1f}/{:.1f}{}", f.repair_pct(), f.repair_floor_pct(), f.repair_tight(now) ? "(hold)" : "")
                        << std::format(" rtt base/jit/p50={:.0f}/{:.0f}/{:.0f}ms trend={:.1f} gamma={:.1f} {}", rt.base_ms, rt.jitter_ms, rt.p50_ms,
                                       rt.trend_ms, rt.gamma_ms, ::vr::abr::trend_state_name(rt.state))
                        << (owd ? std::format(" owd jit={:.1f}ms trend={:.1f} gamma={:.1f} {}", ot.jitter_ms, ot.trend_ms, ot.gamma_ms,
                                              ::vr::abr::trend_state_name(ot.state)) :
                                  std::string(" owd=off"))
                        << " recv/send=" << f.recv_kbps() << '/' << f.send_kbps() << "kbps"
                        << vr_outage_diag(session->video.vrOutage, now)
                        << " qp=" << (qp >= 0 ? std::format("{:.1f}", qp / 100.0) : std::string("-"))
                        << (qp_codec == 2 && qp_raw >= 0 ? std::format(" raw={:.1f}", qp_raw / 100.0) : std::string())
                        << " fb=" << session->video.abrFeedbackRecs << '/' << session->video.abrFeedbackMiss
                        << " applied=" << f.applied_kbps()
                        << " enc=" << (encKbps >= 0 ? std::to_string(encKbps) : std::string("-"));
        session->video.abrFeedbackRecs = 0;
        session->video.abrFeedbackMiss = 0;
      }
      ctl.lastLog = now;
      ctl.lastLogStats = cur;
    }
  }

  // VipleStream §ABR-RAMP v1.5.218：三個 loss-feedback handler（0x0201
  // loss stats / ENet SS_FRAME_FEC / QUIC FEC）共用的 AIMD bitrate 調整。
  // 之前三份 copy-paste 造成修一處漏兩處。
  //
  // target / applied 分離：AIMD 每輪更新 target（無 hysteresis），只在
  // |target - applied| > 10% applied 時真正 reconfigure。舊版單一值 +
  // hysteresis 會讓 +5%max 的回升步伐在 current > 50%max 時永遠過不了
  // 10% 門檻且 streak 白白歸零 → bitrate 卡在半山腰永遠回不到滿速。
  //
  // 不在此 raise idr_events：降速時 NVENC reconfigure 內建 forceIDR
  // （video.cpp 依方向決定）；回升平滑過渡不需要 IDR。舊版的 raise 造成
  // 每次 bitrate 變更雙重 IDR（reconfigure 一個 + cooldown 後再一個）。
  //
  // §S11-ABR-LOCK-FIX (review batch 2)：呼叫者必須持有
  // session->video.abrMutex（bitrateZeroLossStreak 與 target/applied 的
  // check-then-act 非原子）。內部的 bitrateEvents->raise 自帶 event 鎖、
  // 不回呼任何會取 abrMutex 的程式碼，無鎖序問題。
  // §ABR-DELAY 2026-08-27：從 ENet peer 取樣 RTT 並維護兩段式視窗最小值。
  //
  // **只能從 controlBroadcastThread（ENet 執行緒）呼叫** —— session->control.peer
  // 由 ENet 管理，斷線後指標失效；從 picoquic ioLoop 讀會是 use-after-free。
  // 呼叫者需持有 video.abrMutex。
  // §ABR-RTT-STALE (ultrareview #7)：ENet peer 消失時作廢 RTT 樣本。abr_sample_rtt 只在
  // ENet ping 時取樣，peer 沒了之後 abrRttLastMs 凍結在斷線前（常是被壅塞撐大的值）→
  // QUIC-only failover 期間 run_abr_aimd 每輪都判壅塞、回升被擋或一路砍到底。作廢後不做
  // 延遲判斷；ENet 重連後第一個 ping 重新取樣。
  // §ABR-TAKEOVER-HOLD：takeover 為真是同一個 client 換了一條控制連線，壅塞沒有結束。
  // 只有舊樣本還新鮮、或還在原本的維持窗內，才記下接手維持（新連線的第一筆 RTT 之前、最長一個維持窗，等級不歸零）。
  // 樣本早就超過維持窗時等級已經歸零，再記會把窗重新打開。真的斷線不記，而且清掉先前的接手維持——
  // 否則斷線後沒有樣本的那幾秒還會被當成還在塞。
  // 回傳值只給接手那一行印 log：2D 且這次有記下時是維持窗的毫秒數（rtt_hold_window），其餘是 0。
  int abr_forget_enet_rtt(session_t *session, bool takeover) {
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    int holdLogMs = 0;
    const auto now = std::chrono::steady_clock::now();
    // 為什麼看新鮮與維持窗、不只看旗標：ENet 逾時前 abrRttSampled 還是 true，但 3～5 秒沒有新 ping 時等級已經歸 L0。
    // 這時再記接手維持，等於把已經結束的壅塞重新開窗。
    const bool sampleStillCounts =
      ::abr_cong::rtt_sample_fresh(session->video.abrRttSampled, session->video.abrRttSampleAt, now) ||
      ::abr_cong::rtt_sample_held(session->video.abrRttSampled, session->video.abrRttSampleAt, now, session->video.abrRttLastMs);
    if (takeover && sampleStillCounts) {
      session->video.abrRttTakeover = true;
      session->video.abrRttTakeoverAt = now;
      session->video.abrRttTakeoverLastMs = session->video.abrRttLastMs;
      // VR 不組 cong_in_t，旗標留著也沒人讀；log 只在 2D 印，避免把 VR 換路說成桌面的等級維持
      if (!session->vr) {
        holdLogMs = (int) ::abr_cong::rtt_hold_window(session->video.abrRttTakeoverLastMs).count();
      }
    } else if (!takeover) {
      // 真的斷線不保留：接手之後又斷線時，不能繼續沿用上一次的維持
      session->video.abrRttTakeover = false;
    }
    // takeover 但樣本已經不新鮮、也不在維持窗：不記。第二次換路、中間沒有新樣本時，上面的條件不成立
    // （旗標已清），沿用上一次記下的起算，不會因為一直換路把維持窗往後推。
    session->video.abrRttSampled = false;
    // §ABR-RTT-GUARD：新 peer 的 RTT 是重新量的，可以重新信任；舊的遲到 ACK 防護不要帶進新連線
    session->video.abrRttGuard.reset();
    session->video.abrRttGuardLogged = false;
    return holdLogMs;
  }

  void abr_sample_rtt(session_t *session) {
    using namespace std::chrono_literals;
    auto peer = session->control.peer;
    if (!peer) {
      return;  // QUIC-only 或尚未連上
    }
    // ENet 的 roundTripTime 是平滑後的 RTT，單位毫秒（整數）。
    //
    // 不可用 `rtt == 0` 當「尚無樣本」的哨兵：快速 LAN 上真實 RTT 就是
    // 次毫秒，ENet 會平滑成 0，舊寫法會 return 掉、基線永遠建不起來，
    // 整條 delay 偵測靜默失效（2026-08-27 實測踩到：LAN 延遲 2ms，
    // heartbeat 一筆都沒印）。0 是合法值，照收。
    // 尚未連上時 peer 為 null，前面已擋掉。
    uint32_t rtt = peer->roundTripTime;
    // §Q-DUP：影像在每條路各送一份，控制連線可能正走在慢或塞住的那條。改看最通暢那條的排隊時間（線路真的塞滿時
    // 每一條都會變大，照樣會降碼率）
#ifdef VIPLE_MPQUIC
    if (session->config.quicDup && quic_server::g_listener) {
      const auto quicSession = quic_session_for(session, peer_snapshot(session, socket_e::video).address());
      if (quicSession && quicSession->dupShedding()) {
        return;  // 減量正在處理這次塞車：這段時間的排隊不當成要降碼的樣本
      }
      const int64_t queueingUs = quicSession ? quicSession->dupQueueingUs() : -1;
      if (queueingUs >= 0) {
        rtt = (uint32_t) (queueingUs / 1000);
      }
    }
#endif
    session->video.abrRttLastMs = rtt;
    session->video.abrRttSampled = true;
    session->video.abrRttTakeover = false;  // §ABR-TAKEOVER-HOLD：新連線已有第一筆樣本，改看這筆，不再凍結接手前的等級
    auto now = std::chrono::steady_clock::now();
    session->video.abrRttSampleAt = now;  // §P2：樣本新鮮度（2D 的 run_abr_aimd 讀）
    if (!session->vr) {
      session->video.abrTrend.on_rtt(rtt == 0 ? 0.5 : (double) rtt, now);  // §ABR-ADAPT（2D）
    }

    if (session->video.abrRttWindowStart.time_since_epoch().count() == 0) {
      session->video.abrRttWindowStart = now;
      session->video.abrRttMinCurMs = rtt;
      return;
    }
    // 30s 輪換：cur → prev，cur 重新開始學。基線取 min(cur, prev)，
    // 因此永遠涵蓋至少 30 秒的歷史，又不會被持續壅塞永久污染。
    if (now - session->video.abrRttWindowStart >= 30s) {
      session->video.abrRttMinPrevMs = session->video.abrRttMinCurMs;
      session->video.abrRttMinCurMs = rtt;
      session->video.abrRttWindowStart = now;
      session->video.abrRttWindowRolled = true;
    } else if (rtt < session->video.abrRttMinCurMs) {
      session->video.abrRttMinCurMs = rtt;
    }
  }

  // §ABR-DELAY：回傳目前的 RTT 基線（兩段視窗的較小者）。
  // 0 是**合法**基線（快速 LAN 的次毫秒 RTT），可用性一律看 abrRttSampled，
  // 不可再用 0 當哨兵。prev 未滿一輪時只有 cur 有效。
  uint32_t abr_rtt_baseline(session_t *session) {
    if (!session->video.abrRttWindowRolled) {
      return session->video.abrRttMinCurMs;
    }
    return std::min(session->video.abrRttMinCurMs, session->video.abrRttMinPrevMs);
  }

  // §VR-ABR-RATIO（2026-10-02，Frame 實測）：VR 的封包率是桌面的數倍（150 Mbps ≈ 每秒 13,000 個），
  // 「每秒丟幾個」的絕對門檻（>3／>10／>30 個）是照 ~20 Mbps 桌面串流定的。Wi-Fi 上 0.05% 的零星丟包
  // 在 VR 就是每秒好幾個，被當成壅塞：FEC 20 s 內升到 50%、位元率一路砍半再慢慢爬（實測設定
  // 150 Mbps，實際在 13～80 Mbps 之間來回，清晰度差）。VR session 改看丟包「比例」：
  //   < 1%：當成沒有丟包（FEC 補得回來；不加 FEC、不降碼、不擋回升）
  //   1～3%：−10%；3～8%：−25%；> 8%：砍半
  // 分母用「這段時間照目前位元率大約送出的影像封包數」估（不含 FEC，偏保守）。真的壅塞時丟包比例
  // 很快越過門檻，RTT 膨脹（§ABR-DELAY）與 LOSS→intra refresh 也照常運作。桌面 session 完全不變。
  constexpr float kVrAbrIgnorePct = 1.0f;
  constexpr int kVrAbrMinExpected = 200;  // 估出來的封包數太少時比例沒有意義，退回絕對門檻
  // §VR-LINK-REPAIR（2026-10-07）：補包救回來的缺包不算進上面的丟包比例。會走到補包的是「一個 FEC block 掉的比
  // parity 還多」的成串掉包——Wi-Fi 的短暫空檔（頭盔的單一無線電在兩個網路之間切換、干擾），和位元率高低無關：
  // 降碼不會讓它少掉，只是白白犧牲清晰度（S0 實測：每 500 ms 斷 12 ms、補包全數救回、零掉幀，照丟包算卻一路砍到
  // 下限 17 Mbps）。真的送不動時補包也救不回來：補包額度用完回 GONE → client 放棄那一幀、報 LOSS 與 FEC status，
  // 走原本的降碼。補的量很大（≥ 3%）時不降碼、但也不回升——鏈路狀況不好，別再加碼。
  constexpr float kVrAbrRepairHoldPct = 3.0f;

  /// 這段時間內照目前（已套用的）位元率大約送出幾個影像封包（不含 FEC）；估不出來回 0
  static int abr_expected_packets(session_t *session, long long elapsedMs) {
    int applied = session->video.adaptiveBitrateKbps.load();
    if (applied <= 0) {
      applied = session->video.configuredBitrateKbps;
    }
    if (applied <= 0 || elapsedMs <= 0) {
      return 0;
    }
    const int pkt = std::max<int>(session->config.packetsize, 500);
    const double n = (double) applied * 125.0 / (double) pkt * (double) elapsedMs / 1000.0;
    return n >= 2.0e9 ? std::numeric_limits<int>::max() : (int) n;
  }

  /// VR session 的丟包比例（%）；不是 VR session 或樣本太少回 −1（呼叫端走原本的絕對門檻）
  static float vr_abr_loss_pct(session_t *session, int lossCount, long long elapsedMs) {
    if (!session->vr || lossCount <= 0) {
      return -1.0f;
    }
    const int expected = abr_expected_packets(session, elapsedMs);
    if (expected < kVrAbrMinExpected) {
      return -1.0f;
    }
    return 100.0f * (float) lossCount / (float) expected;
  }

  /// 2D 的碼率下限（§ABR-FLOOR-FIX／§ABR-FLOOR-DERP，說明在 run_abr_aimd 內）。run_abr_aimd 與 abr_on_idr_request 共用
  static int abr_floor_kbps_for(int maxBr) {
    return std::min(maxBr, std::max(config::stream.abr_floor_kbps, maxBr * 8 / 100));  // floor ≤ cap
  }

  /// §NVENC-FF-RAMP：每一個 raise bitrate_change 的地方，raise 之後都要呼叫（呼叫者持 abrMutex，或場次的執行緒還沒啟動）。
  /// 沒有真的 raise 就不要呼叫——run_abr_aimd 用這個時刻決定回升要不要再等（緊急降碼後 2 秒內不回升）
  static void abr_mark_bitrate_event(session_t *session, std::chrono::steady_clock::time_point now) {
    session->video.abrRateEventAt = now;
  }

  /// §P2：把目前壅塞等級對應的 IDR 最短間隔交給編碼迴圈（video.cpp 的 IDR 閘門）。只有 2D 呼叫；呼叫者持 abrMutex。
  /// 每輪都重寫（值裡帶寫入時刻），這一側停擺 2 秒提示就自動失效。
  /// 提示在行程內只有一份：同時超過一場 session（不論 2D 或 VR）時一律寫 0，每一場的閘門都回到原本的規則——
  /// 否則遠端那一場的 6 秒間隔會套到區網那一場，區網那一場寫的 0 又把遠端的提示蓋掉。
  static void abr_publish_idr_hint(session_t *session, std::chrono::steady_clock::time_point now) {
    ::abr_cong::idr_hint_store(::abr_cong::idr_hint_for_publish(session->video.abrCong.idr_gap_hint(), abr_running_sessions()), now);
  }

  /**
   * @brief §P2：client 要 IDR 時先經過這裡（ENet 的 IDX_REQUEST_IDR_FRAME 與 QUIC 的 IDR 標記），之後呼叫端照舊 raise idr_events。
   *
   * 壅塞等級已經在 L1 以上（延遲異常）又收到 IDR 請求（畫面已經壞掉）＝兩個獨立訊號同時成立：當場把碼率砍半，
   * 不等下一輪 ABR。3 秒內最多一次（client 的請求常成對出現，watchdog 每秒還會再要）。
   * 編碼迴圈先處理 IDR 事件、再處理碼率事件、之後才編碼，所以放行的那張 IDR 就是用降過的碼率編的。
   * L0（乾淨網路上掉一張）不降碼；VR session 與沒開自動碼率的 session 完全不走。
   * 執行緒不限（ENet＝controlBroadcastThread、QUIC＝picoquic ioLoop）；內部取 abrMutex，呼叫者不可持鎖。
   */
  static void abr_on_idr_request(session_t *session, const char *via) {
    if (session->vr) {
      return;
    }
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    const int maxBr = session->video.configuredBitrateKbps;
    if (maxBr <= 0 || !session->video.autoAdjustBitrate || session->video.relayRate.active()) {  // §RELAY-WS-RATE：由那邊決定
      return;
    }
    session->video.abrIdrReq++;
    auto &cong = session->video.abrCong;
    const auto now = std::chrono::steady_clock::now();
    if (!cong.idr_request_wants_cut(now)) {
      return;
    }
    int applied = session->video.adaptiveBitrateKbps.load();
    if (applied <= 0) {
      applied = maxBr;
    }
    int target = session->video.targetBitrateKbps.load();
    if (target <= 0) {
      target = applied;
    }
    const int minBr = abr_floor_kbps_for(maxBr);
    const int base = std::min(target, applied);
    const int cut = std::max(minBr, base * ::abr_cong::k_cut_emergency_pct / 100);
    const auto prevLevel = cong.level();
    // 已經在下限也照樣記帳：冷卻起算、等級進 L3（IDR 間隔拉長），只是碼率不動
    const bool pointSet = cong.commit_cut(::abr_cong::action_e::cut_emergency, applied, now, std::min(cut, applied));
    session->video.abrRttLastCutTime = now;
    session->video.bitrateZeroLossStreak = 0;
    if (cut < applied) {
      session->video.targetBitrateKbps.store(cut);
      session->video.adaptiveBitrateKbps.store(cut);
      session->mail->event<int>(mail::bitrate_change)->raise(cut);
      abr_mark_bitrate_event(session, now);
    }
    abr_publish_idr_hint(session, now);
    BOOST_LOG(info) << "[VIPLE-ABR] cong level L" << (int) prevLevel << "->L" << (int) cong.level()
                    << " rtt=" << session->video.abrRttLastMs << "ms base=" << abr_rtt_baseline(session)
                    << "ms action=emergency-cut (idr request via " << via << ") "
                    << applied << "->" << std::min(cut, applied) << " kbps"
                    << (cut < applied ? "" : " (already at the floor)")
                    << " idrGap=" << cong.idr_gap_hint() << "ms"
                    << (pointSet ? std::format(" congestedAt={}kbps", applied) : std::string {});
  }

  // §TS-RELAY-RATE（2026-12-05）：client 經 Tailscale 中繼連進來時把碼率壓到很低，讓控制連線活到打回直連（規則與
  // 原因見 tailscale_relay_rate.h）。at_open＝場次剛開始、這一場的監看還沒讀到狀態：憑最近一次看到的結果先壓，
  // 監看讀到其實是直連就還原。呼叫端持有 video.abrMutex。沒開自動碼率的場次也要做（run_abr_aimd 一進來就呼叫）。
  static void ts_relay_rate_locked(session_t *session, bool at_open) {
    const int cfg = session->video.configuredBitrateKbps;
    if (session->tsPathGen == 0 || cfg <= 0) {
      return;
    }
    auto &t = session->tsRelayRate;
    const bool autoAdjust = session->video.autoAdjustBitrate;
    const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto act = at_open ?
                       (tailscale_path::recently_on_relay(session->control.expected_peer_address) ? ts_relay_rate::action_e::lower : ts_relay_rate::action_e::none) :
                       t.step(tailscale_path::relay_entry_count(), tailscale_path::direct_upgrade_count(), tailscale_path::on_relay(session->tsPathGen), tailscale_path::on_direct(session->tsPathGen), autoAdjust, nowMs);
    if (act == ts_relay_rate::action_e::none) {
      return;
    }
    const bool isVr = (bool) session->vr;
    int applied = session->video.adaptiveBitrateKbps.load();
    if (applied <= 0) {
      applied = cfg;
    }
    int to = 0;
    if (act == ts_relay_rate::action_e::lower) {
      const int floor = (isVr && session->video.vrAbrFast) ? session->video.vrAbrFast->floor_kbps() : abr_floor_kbps_for(cfg);
      to = ts_relay_rate::start_kbps(isVr, cfg, floor);
      if (to <= 0 || to >= applied) {
        return;  // 已經比起始值低
      }
      if (at_open) {
        t.lowered_at_open(applied, nowMs);
      } else {
        t.lowered(applied, autoAdjust, nowMs);
      }
    } else {
      // VR 的外地路徑本來就不從設定值起步（k_wan_start_kbps）：還原時也不超過它
      to = std::min(t.held_from_kbps, cfg);
      if (isVr) {
        to = std::min(to, std::max(::vr::abr::k_wan_start_kbps, applied));
      }
      t.restored();
      if (to <= applied) {
        return;
      }
    }
    session->video.targetBitrateKbps.store(to);
    session->video.adaptiveBitrateKbps.store(to);
    auto ev = session->mail->event<int>(mail::bitrate_change);
    if (at_open) {
      session->video.vrStartBitrateEvent = ev;  // 編碼執行緒訂閱之前，沒人持有的事件會連同值一起消失
    }
    ev->raise(to);
    abr_mark_bitrate_event(session, std::chrono::steady_clock::now());
    if (session->video.vrAbrFast) {
      session->video.vrAbrFast->set_applied_kbps(to, std::chrono::steady_clock::now());
    }
    if (act == ts_relay_rate::action_e::lower) {
      BOOST_LOG(info) << "[VIPLE-TS-PATH] relay: bitrate " << applied << " -> " << to << " kbps ("
                      << (at_open ? "seen on the relay just before this session" : "the watcher sees the relay")
                      << (isVr ? std::format("; capped at {} kbps", ts_relay_rate::k_vr_cap_kbps) : std::string {})
                      << " until the path goes direct)";
    } else if (act == ts_relay_rate::action_e::expire) {
      BOOST_LOG(info) << "[VIPLE-TS-PATH] relay: bitrate " << applied << " -> " << to << " kbps (fixed bitrate: still on the relay after "
                      << ts_relay_rate::k_fixed_hold_ms / 1000 << " s, back to the requested bitrate)";
    } else {
      BOOST_LOG(info) << "[VIPLE-TS-PATH] direct: bitrate " << applied << " -> " << to << " kbps (the relay start is undone)";
    }
  }

  // §RELAY-WS-RATE：host 或 client 任一段經 relay 的 WebSocket 時，平面場次的碼率照實測調（規則與原因在 relay_tunnel_rate.h）。
  // 這裡只有接線：開始、每 20 ms 取樣、client 回報的缺包、套用與 log。
  static bool relay_ws_carrier(session_t *session) {
    const auto tun = session->get_tunnel();
    return tun && tun->carrier() == udp_tunnel::Carrier::WS_RELAY;
  }

  /// 把控制器決定的碼率交給編碼器。呼叫端持有 video.abrMutex
  static void relay_rate_apply_locked(session_t *session) {
    auto &v = session->video;
    const int kbps = v.relayRate.kbps();
    v.targetBitrateKbps.store(kbps);
    v.adaptiveBitrateKbps.store(kbps);
    auto ev = session->mail->event<int>(mail::bitrate_change);
    v.relayRateEvent = ev;
    ev->raise(kbps);
    abr_mark_bitrate_event(session, std::chrono::steady_clock::now());
  }

  // §BROWSER：瀏覽器閘道目前的那一場。start() 登記、join() 一開始撤掉；指標只在持有這把鎖時使用，
  // 所以拿得到就一定還沒被拆。同一個身分的新場次會取代舊的，撤掉時要比對是不是自己。
  // 上鎖順序：這把 → video.abrMutex。
  static std::mutex g_browserSessionMtx;
  static session_t *g_browserSession = nullptr;

  static bool is_browser_session(const session_t &session) {
    return !session.vr && session.client_cert_uuid == browser_policy::k_client_uuid;
  }

  static void browser_session_register(session_t &session) {
    if (is_browser_session(session)) {
      std::lock_guard<std::mutex> lg(g_browserSessionMtx);
      g_browserSession = &session;
    }
  }

  static void browser_session_unregister(session_t &session) {
    std::lock_guard<std::mutex> lg(g_browserSessionMtx);
    if (g_browserSession == &session) {
      g_browserSession = nullptr;
    }
  }

  static bool browser_session_exists() {
    std::lock_guard lg(g_browserSessionMtx);
    return g_browserSession != nullptr;
  }

  static bool browser_session_is(const session_t &session) {
    std::lock_guard lg(g_browserSessionMtx);
    return g_browserSession == &session;
  }

  // §CLIENT-CURSOR：清掉「影像裡不畫游標」旗標（只有擁有者那一場清得掉；任何執行緒、解構兜底都可以呼叫）。
  static void client_cursor_clear_suppress(void *owner) {
    if (owner && client_cursor_suppress_owner.load(std::memory_order_relaxed) == owner) {
      client_cursor_suppressed.store(false, std::memory_order_relaxed);
      client_cursor_suppress_owner.store(nullptr, std::memory_order_relaxed);
    }
  }

  /// 「影像裡不要畫」成立的全部條件（缺一不可）：協商成功、觀看端送了 0x5517 的 1、狀態 FREE、
  /// 這台只有這一場在跑、而且場次身分合乎 client_cursor::suppress_session_ok：
  /// 一般場次要沒有瀏覽器場次在跑（跟以前一樣）；瀏覽器場次要這一場自己就是登記中的那個瀏覽器場次。
  static bool client_cursor_suppress_wanted(session_t *session, client_cursor::state_e effective) {
    return session->config.clientCursor &&
           session->control.client_cursor_no_draw.load(std::memory_order_relaxed) &&
           effective == client_cursor::state_e::free &&
           client_cursor::suppress_session_ok(abr_running_sessions(), is_browser_session(*session),
                                               browser_session_is(*session), browser_session_exists());
  }

  /// 依現在的條件開關旗標。control 執行緒每圈呼叫（條件變化在一圈內生效），0x5517 handler 收到時也呼叫一次。
  static void client_cursor_refresh_suppress(session_t *session, client_cursor::state_e effective) {
    if (client_cursor_suppress_wanted(session, effective)) {
      session->client_cursor_guard.owner.store(session, std::memory_order_relaxed);
      client_cursor_suppress_owner.store(session, std::memory_order_relaxed);
      client_cursor_suppressed.store(true, std::memory_order_relaxed);
    } else if (client_cursor_suppress_owner.load(std::memory_order_relaxed) == session) {
      client_cursor_clear_suppress(session);
    }
  }

  /// 場次結束（stop／回滾／join 都會走到這裡，且只印一次 ended）：旗標一定清掉，不留殘留。
  static void client_cursor_session_end(session_t &session) {
    auto &ctl = session.control;
    client_cursor_clear_suppress(&session);
    if (ctl.client_cursor_started.exchange(false, std::memory_order_acq_rel) &&
        !ctl.client_cursor_end_logged.exchange(true, std::memory_order_acq_rel)) {
      BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] ended"sv;
    }
  }

  /// 控制連線斷掉（重新連上要從頭來）：送出計畫與快取清空、「影像裡不畫」的要求作廢（要觀看端重新送 0x5517）。
  static void client_cursor_on_disconnect(session_t *session) {
    auto &ctl = session->control;
    ctl.client_cursor_sender.reset();
    ctl.client_cursor_no_draw.store(false, std::memory_order_relaxed);
    ctl.client_cursor_effective.store(static_cast<int>(client_cursor::state_e::unknown), std::memory_order_relaxed);
    ctl.client_cursor_last_effective.reset();
    client_cursor_clear_suppress(session);
  }

  /**
   * @brief §CLIENT-CURSOR：這一圈該送的形狀段落與狀態（control 執行緒，RELIABLE，0x5516）。
   * @details 形狀每圈最多 kMaxChunksPerTick 段，送完才送引用它的狀態；狀態只有在 state／shapeId 改變時送，
   *          例外是位置重送：觀看端還沒自己畫、FREE、位置變了時最多每 100 ms 重送一次（不印 log、不算切換）。
   *          送失敗就停在原地，下一圈再試同一段／同一個狀態，不可漏；encode_control 只在這條執行緒呼叫。
   */
  static void client_cursor_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    auto &ctl = session->control;
    if (!session->config.clientCursor || !ctl.client_cursor_watch || !session->broadcast_ref || !ctl.peer) {
      return;
    }
    const auto snap = ctl.client_cursor_watch->snapshot();
    ctl.client_cursor_effective.store(static_cast<int>(snap.state), std::memory_order_relaxed);
    client_cursor_refresh_suppress(session, snap.state);

    // 切換 log：只以「有效狀態改變」為準（位置重送不算），每 10 秒最多一行並附累計次數，不記錄座標。
    if (!ctl.client_cursor_last_effective) {
      ctl.client_cursor_last_effective = snap.state;
    } else if (snap.state != *ctl.client_cursor_last_effective) {
      *ctl.client_cursor_last_effective = snap.state;
      ++ctl.client_cursor_switches;
      if (ctl.client_cursor_switches == 1 || now - ctl.client_cursor_switch_log_at >= 10s) {
        ctl.client_cursor_switch_log_at = now;
        BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] state "sv << client_cursor::state_name(snap.state)
                        << " (switch "sv << ctl.client_cursor_switches << ')';
      }
    }

    if (snap.has_shape) {
      ctl.client_cursor_sender.set_current_shape(snap.shape);
    }
    ctl.client_cursor_sender.set_client_no_draw(ctl.client_cursor_no_draw.load(std::memory_order_relaxed));

    bool send_failed = false;
    client_cursor::shape_chunk_t chunk;
    int sent_chunks = 0;
    while (sent_chunks < client_cursor::kMaxChunksPerTick && ctl.client_cursor_sender.next_chunk(chunk)) {
      std::array<std::uint8_t, sizeof(control_header_v2) + client_cursor::kShapeHeaderSize + client_cursor::kShapeChunkMax> plaintext {};
      auto *header = (control_header_v2 *) plaintext.data();
      header->type = client_cursor::kS2cPtype;
      header->payloadLength = static_cast<std::uint16_t>(client_cursor::kShapeHeaderSize + chunk.length);
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(control_header_v2) + client_cursor::kShapeHeaderSize + client_cursor::kShapeChunkMax) + crypto::cipher::tag_size>
        encrypted_payload;
      const std::size_t plaintext_size = sizeof(control_header_v2) + client_cursor::kShapeHeaderSize + chunk.length;
      if (!client_cursor::encode_shape_chunk(chunk.shape_id, chunk.width, chunk.height, chunk.hot_x, chunk.hot_y,
                                             chunk.offset, chunk.data, chunk.length,
                                             plaintext.data() + sizeof(control_header_v2))) {
        send_failed = true;
        break;
      }
      auto payload = encode_control(session, std::string_view {(const char *) plaintext.data(), plaintext_size}, encrypted_payload);
      if (payload.empty() || session->broadcast_ref->control_server.send(payload, ctl.peer)) {
        send_failed = true;  // 下一圈再送同一段
        break;
      }
      ctl.client_cursor_sender.chunk_sent(chunk.length);
      ++sent_chunks;
    }
    if (send_failed || ctl.client_cursor_sender.shape_chunk_due()) {
      return;  // 形狀還沒送完之前不送引用它的狀態
    }

    const auto desired_id = ctl.client_cursor_sender.current_id();
    client_cursor::state_msg_t msg;
    msg.state = snap.state;
    msg.shape_id = desired_id;
    bool have_position = false;
    if (snap.pos_valid) {
      if (const auto pos = input::host_point_to_stream_position(session->input, snap.x, snap.y)) {
        msg.x = pos->first;
        msg.y = pos->second;
        have_position = true;
      }
    }
    if (msg.state == client_cursor::state_e::free && (!have_position || desired_id == 0)) {
      return;  // 還不知道位置或形狀：觀看端會拿 0,0 去擺自己的指標（跳到左上角），等下一圈
    }
    msg.display_width = static_cast<std::uint16_t>(std::clamp(snap.screen_width, 0, 65535));
    msg.display_height = static_cast<std::uint16_t>(std::clamp(snap.screen_height, 0, 65535));
    const auto now_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
    if (!ctl.client_cursor_sender.state_due(msg.state, desired_id) &&
        !ctl.client_cursor_sender.position_resend_due(msg.state, desired_id, msg.x, msg.y, now_ms)) {
      return;
    }

    std::array<std::uint8_t, sizeof(control_header_v2) + client_cursor::kStateWireSize> plaintext {};
    auto *header = (control_header_v2 *) plaintext.data();
    header->type = client_cursor::kS2cPtype;
    header->payloadLength = static_cast<std::uint16_t>(client_cursor::kStateWireSize);
    if (!client_cursor::encode_state(msg, plaintext.data() + sizeof(control_header_v2))) {
      return;
    }
    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;
    auto payload = encode_control(session, util::view(plaintext), encrypted_payload);
    if (payload.empty() || session->broadcast_ref->control_server.send(payload, ctl.peer)) {
      return;  // 下一圈再送（位置重送的下一次機會也從送成功那一刻起算）
    }
    ctl.client_cursor_sender.state_sent(msg.state, desired_id, msg.x, msg.y, now_ms);
  }

  std::optional<browser_bitrate_t> set_browser_bitrate(int kbps, int fps) {
    std::lock_guard<std::mutex> lg(g_browserSessionMtx);
    session_t *session = g_browserSession;
    if (!session || session->state.load() == session::state_e::STOPPING) {
      return std::nullopt;
    }
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    auto &v = session->video;
    int cap = v.configuredBitrateKbps;
    if (config::video.max_bitrate > 0) {
      cap = std::min(cap, config::video.max_bitrate);  // host 自己設的上限；編碼器本來就不會超過它
    }
    if (cap <= 0) {
      return std::nullopt;
    }
    browser_bitrate_t out;
    out.max_kbps = cap;
    out.fps = v.browserFps > 0 ? v.browserFps : session->config.monitor.framerate;
    if (fps != out.fps && browser_policy::valid_fps(fps, session->config.monitor.framerate)) {
      // 跟 0x5504 同一條路，但不要關鍵幀：NVENC 就地改幀率，參考影格照用；要重建的編碼器自己會從關鍵幀開始
      v.browserFps = out.fps = fps;
      v.fps_events->raise(fps);
      v.flatPaceTx.fps.store(fps, std::memory_order_relaxed);  // §PACE-2D
    }
    const int adaptive = v.adaptiveBitrateKbps.load();
    const int applied = adaptive > 0 ? adaptive : cap;
    const int target = browser_policy::clamp_kbps(kbps, cap);
    out.kbps = applied;
    if (!browser_policy::worth_applying(applied, target, cap)) {
      return out;
    }
    // §NVENC-FF-RAMP：改碼率就會強制一張 IDR 的編碼器，回升要合併（跟自動碼率同一套規則）。壓住時不動 applied，
    // 閘道下一次再要求時重新判斷；調降永遠立刻送
    const auto now = std::chrono::steady_clock::now();
    const bool forces_idr = abr_signals::read(abr_running_sessions()).rate_change_forces_idr;
    if (::nvenc_ff_ramp::hold_ramp(forces_idr, false, applied, target, cap, ::nvenc_ff_ramp::since_ms(v.abrRateEventAt, now))) {
      return out;
    }
    v.targetBitrateKbps.store(target);
    v.adaptiveBitrateKbps.store(target);
    auto ev = session->mail->event<int>(mail::bitrate_change);
    v.browserRateEvent = ev;
    ev->raise(target);
    abr_mark_bitrate_event(session, now);
    out.kbps = target;
    BOOST_LOG(debug) << "[VIPLE-BROWSER] bitrate " << applied << " -> " << target << " kbps (max " << cap << ')';
    return out;
  }

  /// 開始（或載體中途變了重新開始）。呼叫端持有 video.abrMutex
  static void relay_rate_begin_locked(session_t *session, const relay_tunnel_rate::legs_t &legs, std::chrono::steady_clock::time_point now) {
    auto &v = session->video;
    int limit = v.configuredBitrateKbps;
    if (limit <= 0 || !legs.any()) {
      return;
    }
    if (config::video.max_bitrate > 0) {
      limit = std::min(limit, config::video.max_bitrate);  // host 自己設的上限
    }
    int start = legs.client_ws && session->config.relayStartKbps > 0 ? session->config.relayStartKbps : relay_tunnel_rate::k_start_kbps;
    if (const int applied = v.adaptiveBitrateKbps.load(); applied > 0) {
      start = std::min(start, applied);  // 中途換成 WebSocket：已經更低就從更低的開始
    }
    const bool pinned = ::video::bitrate_change_rebuilds_encoder(session->config.monitor.videoFormat);
    v.relayRate.begin(legs, {.ceiling_kbps = limit, .start_kbps = start, .fixed = !v.autoAdjustBitrate, .pinned = pinned, .fps = session->config.monitor.framerate}, now);
    v.relayFec.store((int) v.relayRate.fec(now), std::memory_order_relaxed);
    const auto tun = session->get_tunnel();
    v.relayLogAt = now;
    v.relayLogBytes = tun ? tun->tx_bytes() : 0;
    relay_rate_apply_locked(session);
    // 控制迴圈平常 150 ms 一輪，佇列從開始長到丟封包只有 250 ms：這種場次縮短取樣間隔
    session->control.loopTimeout.store(relay_tunnel_rate::k_tick);
    BOOST_LOG(info) << "[VIPLE-RELAY-RATE] start: host->relay " << (legs.host_ws ? "WebSocket" : "UDP") << ", relay->client "
                    << (legs.client_ws ? "WebSocket" : "UDP (or an older client)") << ", " << v.relayRate.kbps() << " kbps, limit "
                    << limit << " kbps ("
                    << (pinned              ? "this encoder has to be rebuilt to change the bitrate: staying at the start value" :
                        v.autoAdjustBitrate ? "adaptive" :
                                              "fixed bitrate: climbs faster, still drops on congestion")
                    << ')';
  }

  /// 控制器有動作就套用並記一行。呼叫端持有 video.abrMutex
  static void relay_rate_event_locked(session_t *session, relay_tunnel_rate::event_e ev, int before, int lost) {
    if (ev == relay_tunnel_rate::event_e::none) {
      return;
    }
    const auto &rc = session->video.relayRate;
    if (rc.kbps() != before) {
      relay_rate_apply_locked(session);
    }
    BOOST_LOG(info) << "[VIPLE-RELAY-RATE] " << relay_tunnel_rate::event_name(ev) << ' ' << before << " -> " << rc.kbps() << " kbps (rtt "
                    << rc.rtt_base_ms() << '+' << std::max(rc.delay_ms(), rc.pending_now_ms()) << " ms" << (lost > 0 ? std::format(", client lost {}", lost) : std::string {})
                    << ", congested at " << rc.point_kbps() << ", limit " << rc.ceiling_kbps() << ')';
  }

  /// client 回報的缺包交給控制器。回傳 true＝這一場的碼率由它決定，一般的 AIMD 不要再跑。呼叫端持有 video.abrMutex
  static bool relay_rate_feedback_locked(session_t *session, int lossCount, long long elapsedMs) {
    auto &rc = session->video.relayRate;
    if (!rc.active()) {
      return false;
    }
    if (elapsedMs > 0) {
      const int before = rc.kbps();
      const auto ev = rc.on_client_loss(lossCount, std::chrono::steady_clock::now());
      relay_rate_event_locked(session, ev, before, lossCount);
    }
    return true;
  }

  /// 控制迴圈每一輪呼叫（只在控制執行緒：讀 ENet peer）。不經 relay 的場次馬上返回。
  /// 隧道一場只建一次，載體只會從 UDP 退到 WebSocket、不會換回來（tunnel_session.cpp），所以沒有「停用」這條路
  static void relay_rate_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    if (session->vr || (config::stream.relay_url.empty() && !session->config.clientRelayWs)) {
      return;
    }
    const auto tun = session->get_tunnel();
    relay_tunnel_rate::legs_t legs;
    legs.host_ws = tun && tun->carrier() == udp_tunnel::Carrier::WS_RELAY;
    legs.client_ws = session->config.clientRelayWs;
    if (!legs.any()) {
      return;
    }
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    auto &v = session->video;
    auto &rc = v.relayRate;
    if (!(rc.legs() == legs)) {
      relay_rate_begin_locked(session, legs, now);  // 隧道比場次晚建好，或 host 的 UDP 送失敗退回 WebSocket
    }
    if (session->control.peer != v.relayPeer) {
      v.relayPeer = session->control.peer;
      rc.on_new_connection();
      if (v.relayPeer) {
        enet_peer_ping_interval(v.relayPeer, relay_tunnel_rate::k_ping_ms);
      }
    }
    // 控制迴圈收到封包就提早醒來（輸入多的時候每秒數百次），取樣間隔照 k_tick
    if (now - v.relayTickAt < relay_tunnel_rate::k_tick - std::chrono::milliseconds(5)) {
      return;
    }
    v.relayTickAt = now;

    relay_tunnel_rate::sample_t smp;
    std::size_t queued = 0;
    if (legs.host_ws) {
      const auto b = relay::tunnel_backlog();
      smp.queue_valid = true;
      smp.oldest_ms = (int) std::chrono::duration_cast<std::chrono::milliseconds>(b.oldest).count();
      smp.dropped = b.dropped;
      queued = b.bytes;
    }
    smp.tunnel_bytes = tun ? tun->tx_bytes() : 0;
    smp.video_bytes = v.relayVideoBytes.load(std::memory_order_relaxed);
    smp.picture_bytes = v.relayPictureBytes.load(std::memory_order_relaxed);
    smp.picture_frames = v.relayPictureFrames.load(std::memory_order_relaxed);
    if (v.relayPeer && v.relayPeer->lastReceiveTime != 0) {
      smp.rtt_valid = true;
      smp.rtt_ms = (int) v.relayPeer->roundTripTime;
      smp.rtt_ack = v.relayPeer->lastReceiveTime;
      smp.rtt_age_ms = (int) (enet_time_get() - v.relayPeer->lastReceiveTime);
    }
    const int before = rc.kbps();
    const auto ev = rc.tick(smp, now);
    v.relayFec.store((int) rc.fec(now), std::memory_order_relaxed);
    relay_rate_event_locked(session, ev, before, 0);

    if (const auto span = std::chrono::duration_cast<std::chrono::milliseconds>(now - v.relayLogAt).count(); span >= 10000) {
      const auto st = rc.take_stats();
      static constexpr const char *k_fec[] = {"as usual", "1 parity", "off"};
      BOOST_LOG(info) << "[VIPLE-RELAY-RATE] " << span / 1000 << "s: " << rc.kbps() << " kbps (limit " << rc.ceiling_kbps() << ", congested at "
                      << rc.point_kbps() << "), encoder used " << st.used_pct << "% ("
                      << (st.fill_pct > 0 ? std::format("{} new pictures/s at {}% of a frame's share", st.picture_fps, st.fill_pct) : std::string {"no new pictures, or the capture does not timestamp them"})
                      << ", " << st.light_rounds << " rounds too light to raise), tunnel sent " << (smp.tunnel_bytes - v.relayLogBytes) * 8 / (std::uint64_t) span << " kbps, queue max "
                      << st.oldest_max_ms << " ms (now " << queued / 1024 << " KB) dropped " << st.host_dropped << ", client lost " << st.client_lost
                      << ", rtt " << rc.rtt_base_ms() << "+max " << st.delay_max_ms << " ms, cuts " << st.cuts << " (" << st.deep_cuts
                      << " to the floor), fec " << k_fec[std::clamp((int) rc.fec(now), 0, 2)];
      v.relayLogAt = now;
      v.relayLogBytes = smp.tunnel_bytes;
    }
  }

  void run_abr_aimd(session_t *session, int lossCount, long long elapsedMs, const char *src) {
    ts_relay_rate_locked(session, false);  // §TS-RELAY-RATE
    if (relay_rate_feedback_locked(session, lossCount, elapsedMs)) {
      return;  // §RELAY-WS-RATE：固定碼率的場次也是（下面沒開自動碼率就返回）
    }
#ifdef VIPLE_MPQUIC
    // §Q-DUP：兩份放不下時先少送一份，這段時間（最多約 2.5 秒）不降碼，過程中的丟棄也不算進之後的判斷
    if (session->config.quicDup && quic_server::g_listener) {
      const auto quicSession = quic_session_for(session, peer_snapshot(session, socket_e::video).address());
      if (quicSession && quicSession->dupShedding()) {
        quicSession->consumeStaleDropsForAbr();
        return;
      }
    }
#endif
    int maxBr = session->video.configuredBitrateKbps;
    if (maxBr <= 0 || !session->video.autoAdjustBitrate) {
      return;
    }
    if (session->vr && relay_ws_carrier(session)) {
      maxBr = std::min(maxBr, relay_tunnel_rate::k_vr_cap_kbps);  // §RELAY-WS-RATE：VR 不走 relay，這裡只是防線
    }
    // §TS-RELAY-RATE：VR 在中繼期間的上限（平面與不在中繼上時原樣傳回）
    maxBr = ts_relay_rate::cap_kbps((bool) session->vr, tailscale_path::on_relay(session->tsPathGen), maxBr,
                                    session->video.vrAbrFast ? session->video.vrAbrFast->floor_kbps() : abr_floor_kbps_for(maxBr));
    if (session->vr) {
      // §VR-FEC-LOSS：configuredBitrateKbps 是照基準 FEC 算出的影像位元率；FEC 升高時把多佔的份額扣回來，
      // 線上總流量（影像＋FEC）維持不變。FEC 降回基準後上限恢復，靠零丟包回升爬回去。
      const int base = config::stream.fec_percentage;
      const int fec = session->video.adaptiveFecPercentage.load();
      if (fec > base) {
        maxBr = (int) ((long long) maxBr * (100 + base) / (100 + fec));
      }
    }

    // 還沒調整過（adaptive=0）時編碼器跑的是 configuredBitrateKbps。VR 的 maxBr 可能已被上面扣過 FEC 份額，
    // 這裡要用沒扣過的值，下面「偏離已套用值 >10%」才比得出來、才會真的把編碼器降下去。
    int applied = session->video.adaptiveBitrateKbps.load();
    if (applied <= 0) applied = session->video.configuredBitrateKbps;
    int target = session->video.targetBitrateKbps.load();
    if (target <= 0) target = applied;

    // §ABR-FLOOR-FIX (review): floor 不可超過 cap。使用者設定低碼率
    // （rtsp 扣 FEC/audio/overhead 後 maxBr < 2000，行動網路常見）時，
    // 舊式 max(2000, …) 會讓 floor > cap → clamp 後 target 恆等於 2000，
    // 反而把 encoder 拉到超過使用者上限且 AIMD 削減完全失效。
    // §ABR-FLOOR-DERP 2026-07-16：floor 從 2000/15% 下修為 abr_floor_kbps
    // （預設 1500）/8%。DERP/VPN 類窄路徑實測 goodput 僅 2-3Mbps，舊 floor
    // （~2596kbps @20Mbps 設定）加 FEC 與 audio 後的線上需求超過 goodput，
    // AIMD 降到 floor 仍持續丟包、§Q-STALE 照丟 → 永遠回不升。
    // 1500kbps + 1% FEC（§K.5-FEC-CLAMP-FIX 後）+ audio ≈ 1.85Mbps，
    // 落在窄路徑 goodput 內。
    int minBr = abr_floor_kbps_for(maxBr);  // floor ≤ cap
    // abrNow 供 fast ABR 與 outage 統一使用
    const auto abrNow = std::chrono::steady_clock::now();
    // §ABR-LOCAL：這一輪是不是送出端自己觸發的。VR 不會走這條（呼叫端只在 !vr 時傳這個 src），
    // 這裡再擋一次。lossCount／elapsedMs 都是 0：不能當成 client 回報，也不能拿去結算丟包。
    const bool localSatSrc = !session->vr && src != nullptr && std::strcmp(src, "local-sat") == 0;
    if (!session->vr && !localSatSrc) {
      session->video.abrClientFeedbackAt = abrNow;
      session->video.abrClientFeedbackSeen = true;
    }
    // §P2（審查 11-20）：RTT 樣本的新鮮度。樣本只在 ENet 的 ping 更新；ENet 那條路在壅塞中不通、ping 改走 QUIC 之後，
    // peer 逾時（abr_forget_enet_rtt）之前 abrRttLastMs 會凍結在最後一個膨脹的值，§P2 會拿它每 2～3 秒連砍到下限。
    // 2D 超過 3 秒沒有新樣本就當成沒有樣本（走既有的 NO-SAMPLE／QUIC-only 規則）；下一個 ping 一到自動恢復。
    // VR 不看新鮮度（行為不變）；abrRttSampled 本身不改（ENet ping 與 VR 的控制器還在用）。
    bool rttFresh = session->vr ? session->video.abrRttSampled :
                                  ::abr_cong::rtt_sample_fresh(session->video.abrRttSampled, session->video.abrRttSampleAt, abrNow);
    // §ABR-RTT-GUARD（2026-12-13）：沒有多連線的 2D 場次，路徑剛出問題（§BCAST-GUARD 的送出卡住，或大量丟包回報）時，
    // ENet 的平滑 RTT 可能只是出口佇列裡遲到的舊 ACK 撐大的——不是現在的壅塞。這種樣本不交給延遲判斷（當成沒有樣本），
    // 等零丟包回升。防護會一直擋到樣本回到正常或滿 k_rtt_guard_max，避免 ENet 的平滑值拖了幾十秒時又砍一次。
    // 只擋「膨脹到 4 倍基線且多 200 ms」的樣本；正常往返照用，真的壅塞時丟包回報仍會降碼。多連線／VR 行為不變。
    bool rttLateAck = false;
    if (!session->vr && !session->vrLinks) {
      if (lossCount >= ::flat_path::k_trouble_loss_packets) {
        session->video.abrPathTroubleAt = abrNow;  // 大量丟包也是路徑出問題的證據（黑線不一定會讓送出卡住）
      }
      if (session->video.abrRttSampled && rttFresh) {
        const bool trouble = ::flat_path::trouble_recent(session->video.abrPathTroubleAt, abrNow);
        rttLateAck = session->video.abrRttGuard.update(trouble, session->video.abrRttLastMs, abr_rtt_baseline(session), abrNow);
        if (rttLateAck) {
          rttFresh = false;
        }
      }
      if (session->video.abrRttGuardLogged != rttLateAck) {
        if (rttLateAck) {
          session->video.abrRttGuardLogged = true;
          const long long trouble_age_ms = session->video.abrPathTroubleAt != std::chrono::steady_clock::time_point{} &&
                                                   abrNow >= session->video.abrPathTroubleAt ?
                                             std::chrono::duration_cast<std::chrono::milliseconds>(abrNow - session->video.abrPathTroubleAt).count() :
                                             -1;
          BOOST_LOG(info) << "[VIPLE-ABR-RTT] action=IGNORE rtt=" << session->video.abrRttLastMs
                          << "ms baseline=" << abr_rtt_baseline(session) << "ms - looks like a late ACK left over from the path trouble "
                          << trouble_age_ms << " ms ago (delay-based cuts suppressed while the sample stays inflated, up to "
                          << ::flat_path::k_rtt_guard_max.count() << " ms; loss feedback still applies)";
        }
        else {
          session->video.abrRttGuardLogged = false;
          if (rttFresh) {
            BOOST_LOG(info) << "[VIPLE-ABR-RTT] action=RESUME using ENet RTT samples again (rtt=" << session->video.abrRttLastMs
                            << "ms baseline=" << abr_rtt_baseline(session) << "ms)";
          }
        }
      }
    }
    // §VR-LINK-REPAIR：這段時間補包救回來的缺包。不算丟包；比例高時暫停回升。
    // §RATE-UNIFIED 第 0 期（2026-11-20）：原本在下面才算，而且只接到舊 AIMD 的回升（VR 有控制器時那個回升本來就關著），
    // 控制器的 RAMP 完全看不到。搬到 tick() 之前、交給控制器（on_repair_load），這一輪的回升就會被擋。算式沒有改；
    // 2D 沒有 vrRepairAccum（repaired 恆為 0、repairPct = −1、repairHold = false），行為不變。
    // 第二輪審查 C02／C14：fast-loss（elapsedMs = 0）估不出封包數、量不出比例，不可以把累計值取走丟掉——
    // 留給下一個有正常視窗長度的呼叫（ping-tick／FEC status／loss-stats）一起算
    // 第三輪審查 C07／C08／C09：分母改成「上一次取走到這一次」的實際經過時間（repairWinMs），不用呼叫端的名目視窗
    // （ping-tick 固定 500 ms）；而且只在估得出封包數（≥ kVrAbrMinExpected）時才取走，估不出來就留給下一輪合起來算
    // ——以前碼率低於約 4.5 Mbps 時每一輪都取走後丟掉，控制器整段看不到補包量。
    // repairPct：有結算時就是比例（0 也是有效量測，沒有在補）；沒結算＝−1（不交樣本）
    int repaired = 0;
    long long repairWinMs = 0;
    float repairPct = -1.0f;
    if (session->vr) {
      const long long win = session->video.vrRepairWin.settle(abrNow, elapsedMs, kVrAbrMinExpected,
                                                               [session](long long ms) { return abr_expected_packets(session, ms); });
      if (win != 0) {
        repaired = session->video.vrRepairAccum.exchange(0);
      }
      if (win > 0) {
        repairWinMs = win;
        repairPct = 100.0f * (float) repaired / (float) abr_expected_packets(session, win);
      } else {
        repaired = 0;  // 沒結算（留著）或過時丟掉：這一輪當成沒有補包資料
      }
    }
    const bool repairHold = repairPct >= kVrAbrRepairHoldPct;
    bool fastBitrateChanged = false;
    if (session->vr && session->video.vrAbrFast) {
      // §VR-ABR-RESTORE-STEP：帶上這一輪的時刻。沒有分步時這個參數沒有作用
      session->video.vrAbrFast->set_applied_kbps(applied, abrNow);
      session->video.vrAbrFast->set_configured_kbps(session->video.configuredBitrateKbps);
      // 0 是有效的量測（沒有在補），要照實交進去，否則「平常的量」只會往上學、解除也只能靠逾時。
      // 這一輪沒結算（repairPct = −1）時才略過，累計值留到下一輪
      {
        auto &f = *session->video.vrAbrFast;
        const double repairLoad = (double) repairPct;
        f.on_repair_load(repairLoad, abrNow);
        // §VR-ABR-WAN-FEEL：這個視窗缺的封包佔送出封包的比例。client 回報的缺包含 parity，所以分母也把 FEC 算進去
        // （不然 FEC 一升降，同樣的線路量出來就差三成）。沒有缺包的視窗（0）也要交，平均才不會只看到壞的那幾段；
        // fast-loss（視窗長度 0）與估不出封包數的視窗不交。區網規則下控制器不理會
        if (elapsedMs > 0) {
          if (const int expected = abr_expected_packets(session, elapsedMs); expected >= kVrAbrMinExpected) {
            int fecPct = session->video.adaptiveFecPercentage.load();
            if (fecPct <= 0) {
              fecPct = config::stream.fec_percentage;
            }
            f.on_wan_loss(100.0 * (double) std::max(lossCount, 0) / ((double) expected * (100.0 + fecPct) / 100.0), elapsedMs, abrNow);
          }
          // §VR-ABR-WAN-HITCH：上一次取走到現在有幾張幀要等補包或救不回（0 也交）。視窗用實際經過的時間；
          // 不到 200 ms 的留給下一輪。區網規則下控制器不理會
          if (auto &v = session->video; v.vrHitchAt == std::chrono::steady_clock::time_point {}) {
            v.vrHitchAccum.exchange(0);
            v.vrHitchAt = abrNow;
          } else if (const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(abrNow - v.vrHitchAt).count(); ms >= 200) {
            f.on_wan_hitch(v.vrHitchAccum.exchange(0), ms, abrNow);
            v.vrHitchAt = abrNow;
          }
        }
        if (const int ev = f.take_repair_event(abrNow); ev != 0) {
          // C01／C13：判斷看的是 3 s 平均（mean=）；released＝擋了一段時間、碼率沒往上、補包量沒變少，判定跟碼率無關而放行
          const char *what = ev > 0                          ? "high: ramp held" :
                             f.repair_last_release_judged() ? "not bitrate-related: ramp released" :
                                                              "eased: ramp allowed again";
          // 審查 11-20 第三輪 D3：這一輪沒有量測（fast-loss、視窗太短）時不印「0 shards in 0 ms = 上一輪的比例」，
          // 明寫是最後一筆量測的值（解除的依據本來就是它）
          BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] repair load " << what
                          << (repairLoad >= 0.0 ? std::format(" (repaired={} shards in {} ms = ", repaired, repairWinMs) :
                                                  std::string(" (no measurement this round, last measured "))
                          << std::format("{:.1f}", f.repair_pct())
                          << "% of the video packets, mean3s=" << std::format("{:.1f}", f.repair_mean_pct())
                          << "%, usual=" << std::format("{:.1f}", f.repair_floor_pct()) << "%, at " << applied << " kbps"
                          << (ev > 0 ? std::format(", after ramp={}, judge in {} s", f.repair_related() ? 1 : 0, f.repair_judge_s()) : std::string {})
                          << ", src=" << src << ')';
        }
      }
      // 只剩一條連線（沒有適配器直連，只走家用 Wi-Fi）時先把上限壓在 75 Mbps：10-30 實測 149 Mbps（含 FEC 約 195 Mbps）
      // 塞家用 Wi-Fi，人一走動每 10 s 就有幾十張救不回。
      // §VR-LINK-DEDICATED（11-08 傍晚）：活著的只剩頭盔自己的轉接器熱點（專用 6 GHz）時不壓：實測「只用轉接器」被壓在 75 Mbps，
      // 同一場兩條都活著時跑到 95 Mbps 都沒事。
      // §VR-LINKCAP（2026-12-13）：原本只數「活著的條數」——有線單連線被誤壓在 75、有線＋很差的 Wi-Fi 被算成兩條而放到 179。
      // 改成只看實測品質（送達率、往返時間、缺包、補包、控制器降碼）：品質差的連線不算數；單連線要有負載而且乾淨一段時間才
      // 一級一級放寬，一出事立刻壓回 75。規則與門檻的理由在 vr/vr_link_cap_policy.h
      int linkCapKbps = maxBr;
      {
        auto &f = *session->video.vrAbrFast;
        ::vr::linkcap::session_in_t lin;
        lin.max_kbps = maxBr;
        lin.loss_pct = vr_abr_loss_pct(session, lossCount, elapsedMs);
        lin.repair_hold = repairHold;
        lin.controller_cut = f.cuts() != session->video.vrLinkCapCuts;
        session->video.vrLinkCapCuts = f.cuts();
        lin.frame_lost = f.random_losses() != session->video.vrLinkCapRandom;
        session->video.vrLinkCapRandom = f.random_losses();
        if (session->video.abrRttSampled) {
          lin.rtt_ms = (double) session->video.abrRttLastMs;
          lin.rtt_base_ms = (double) abr_rtt_baseline(session);
        }
        lin.send_kbps = f.send_kbps_fresh(abrNow);
        lin.has_links = (bool) session->vrLinks;
        lin.hold_allowed = session->vrLinks && session->vrLinks->quality_hold_allowed();  // §VR-LINKCAP-HOLD
        lin.radio_single = session->vrLinks && session->vrLinks->radio_one_link();  // §VR-LINKCAP-DUP-1214
        std::array<::vr::linkcap::link_in_t, ::vr::multilink::kMaxLinks> lq {};
        size_t nlq = 0;
        if (session->vrLinks) {
          const auto q = session->vrLinks->link_quality();
          for (int i = 0; i < q.count && nlq < lq.size(); ++i) {
            const auto &src_q = q.links[(size_t) i];
            auto &d = lq[nlq++];
            d.slot = i;
            d.id = src_q.id;
            d.alive = src_q.alive;
            d.sending = src_q.sending;
            d.dedicated = src_q.dedicated;
            d.deliv_pct = src_q.deliv_pct;
            d.rtt_ms10 = src_q.rtt_ms10;
            d.up_ms10 = src_q.up_ms10;  // §VR-UPLINK-DELAY
            d.held = src_q.held;
            d.tx_pkts = src_q.tx_pkts;
            d.rx_pkts = src_q.rx_pkts;
            d.shared_radio = src_q.shared_radio;  // §VR-ML-ADAPTER-1214
          }
        }
        auto res = session->video.vrLinkCap.update(abrNow, lin, std::span<const ::vr::linkcap::link_in_t>(lq.data(), nlq));
        linkCapKbps = res.cap_kbps > 0 ? res.cap_kbps : maxBr;
        // §VR-RADIO-BUDGET-1214：同一顆無線電上兩條都送（全複製）時，兩條合計的線上預算換成一份的編碼上限，跟 §VR-LINKCAP 取最小值。
        // 停送一條（HOLD）、hub 退回只走一條、轉接器不在時不設限，回到單條規則。輸入用 linkcap 同一份快照與 frame_lost，不重算
        if (session->vrLinks) {
          ::vr::radiobudget::input_t rb;
          rb.max_kbps = maxBr;
          rb.applied_kbps = applied;
          rb.send_kbps = lin.send_kbps;
          rb.fec_pct = session->video.adaptiveFecPercentage.load();
          if (rb.fec_pct <= 0) {
            rb.fec_pct = config::stream.fec_percentage;
          }
          rb.radio_single = lin.radio_single;
          rb.uplink_gap_ms = session->vrLinks->take_radio_uplink_gap_ms();
          rb.down_delay_ms = f.take_owd_peak_excess_ms(rb.down_frames);  // §VR-UPLINK-DELAY
          rb.frame_lost = lin.frame_lost;
          rb.loss_pct = lin.loss_pct;
          auto rr = session->video.vrRadioBudget.update(abrNow, rb, std::span<const ::vr::linkcap::link_in_t>(lq.data(), nlq));
          for (const auto &ev : rr.events) {
            BOOST_LOG(info) << "[VIPLE-VR-RADIO-BUDGET] " << ev << " (applied " << applied << " kbps, linkcap " << linkCapKbps << " kbps, src=" << src << ')';
          }
          if (!rr.line10s.empty()) {
            BOOST_LOG(info) << "[VIPLE-VR-RADIO-BUDGET] " << rr.line10s << " linkcap=" << linkCapKbps << " final=" << std::min(linkCapKbps, rr.cap_kbps);
          }
          if (rr.active && rr.cap_kbps > 0) {
            linkCapKbps = std::min(linkCapKbps, rr.cap_kbps);
          }
        }
        // §VR-LINKCAP-HOLD：照政策停送／恢復。政策的狀態和 hub 不一致（例如同 id 重綁時 hub 清掉了、或上一次被拒）時
        // 每拍補做一次（恢復一律走 immediate=false：回探測、由閘門決定）
        if (session->vrLinks) {
          for (const auto &c : res.holds) {
            if (!session->vrLinks->set_quality_hold(c.slot, c.hold, c.immediate)) {
              BOOST_LOG(warning) << "[VIPLE-VR-LINKCAP] " << (c.hold ? "mute" : "unmute") << " L" << c.id << " refused by the link hub (slot " << c.slot << ')';
            }
          }
          for (size_t i = 0; i < nlq; ++i) {
            const bool want = session->video.vrLinkCap.held(lq[i].slot);
            bool changed = false;
            for (const auto &c : res.holds) {
              changed = changed || c.slot == lq[i].slot;
            }
            if (!changed && want != lq[i].held) {
              session->vrLinks->set_quality_hold(lq[i].slot, want, false);
            }
          }
        }
        for (const auto &ev : res.events) {
          std::string links;
          for (size_t i = 0; i < nlq; ++i) {
            const auto &l = lq[i];
            links += std::format(" | L{}{}{}{} deliv={} rtt={}{}", l.id, l.alive ? "" : " dead", l.sending ? "" : " standby", l.held ? " held" : "",
                                 l.deliv_pct < 0 ? std::string("-") : std::format("{}%", l.deliv_pct),
                                 l.rtt_ms10 < 0 ? std::string("?") : std::format("{:.1f}ms", l.rtt_ms10 / 10.0),
                                 l.up_ms10 >= 100 ? std::format(" up+{:.0f}ms", l.up_ms10 / 10.0) : std::string());
          }
          BOOST_LOG(info) << "[VIPLE-VR-LINKCAP] " << ev << " -> cap " << linkCapKbps << " kbps (level " << session->video.vrLinkCap.level()
                          << ", counted " << session->video.vrLinkCap.counted() << ", applied " << applied << " kbps, send "
                          << lin.send_kbps << " kbps, src=" << src << ')' << links;
        }
      }
      // §VR-RATE-ENC（第二輪審查 C11）：半速時編碼器每秒最多只送得出「建立時的碼率 ÷ 分頻」（video.cpp apply_encoder_bitrate），
      // 控制器的上限跟著夾住，applied 就等於實際送出量：半速期間每一刀都真的降、塞車點記的是真的值；升回全速時 applied 就是
      // 半速時實際送出的量，線上流量不會一下翻倍，之後照 RAMP 往上爬。rate_div() 是編碼端已套用的分頻
      {
        auto &f = *session->video.vrAbrFast;
        // §VR-ABR-WAN：往返時間的基線決定用區網還是外地的規則；要在 tick 之前（第一輪決定起始碼率）
        if (session->video.abrRttSampled) {
          f.update_remote((int) abr_rtt_baseline(session), abrNow);
        }
        const int div = std::max(1, session->vr->rate_div());
        const int before = f.applied_kbps();
        // §VR-ABR-WAN-CEIL：每秒實際送出幾幀（更新率 ÷ 分頻）。放慢回升的門檻依它換算
        f.set_stream_fps(session->vr->live_hz() > 0 ? session->vr->live_hz() / div : 0);
        f.set_cap_kbps(std::min(maxBr, linkCapKbps));
        if (f.set_rate_div(div)) {
          BOOST_LOG(info) << "[VIPLE-VR-RATE] bitrate controller cap " << f.cap_kbps() << " kbps for 1/" << div << " rate"
                          << (div > 1 ? std::format(" (what the encoder can send: {} / {}), applied {} kbps", session->video.configuredBitrateKbps, div, before) :
                                        std::format(" (full rate again: ramping from {} kbps, not jumping)", before));
        }
      }
      // §ABR-ADAPT（第 3 期）：畫質飽和（編碼器平均 QP）——飽和時不再加碼，畫質多到用不完時小幅回收
      // 同時兩場以上：不知道（on_quality 忽略 -1，飽和判斷過了有效期就自己失效），不拿別場的值
      {
        const auto sig = abr_signals::read(abr_running_sessions());
        session->video.vrAbrFast->on_quality(sig.avg_qp_x100, sig.codec, abrNow);
      }
      // 這一場的對象走 Tailscale、而且剛從中繼轉成直連 -> 外地規則在舊路徑上學到的塞車點與上限作廢，重新探頂
      if (session->tsPathGen != 0) {
        if (const auto up = tailscale_path::direct_upgrade_count(); up != session->tsPathUpgradesSeen) {
          session->tsPathUpgradesSeen = up;
          session->video.vrAbrFast->on_path_upgraded(abrNow);
          // 區網規則不看那些值：log 不可以寫成已經清掉記憶
          if (session->video.vrAbrFast->remote()) {
            BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] path upgraded (relay -> direct): WAN congestion point cleared, probing up again from "
                            << session->video.vrAbrFast->applied_kbps() << " kbps";
          } else {
            BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] path upgraded (relay -> direct) at " << session->video.vrAbrFast->applied_kbps()
                            << " kbps (LAN bitrate rules: nothing to clear)";
          }
        }
      }
      const int revertsBefore = session->video.vrAbrFast->loss_rate_reverts();
      auto fastTarget = session->video.vrAbrFast->tick(abrNow);
      if (session->video.vrAbrFast->loss_rate_reverts() != revertsBefore) {
        // §ABR-LOSSRATE-VERIFY：降碼沒讓隨機丟包變少 -> 撤銷那一刀、規則停用 10 分鐘
        BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] loss-rate cut reverted: random loss per 10s before="
                        << std::format("{:.1f}", session->video.vrAbrFast->loss_rate_pre_per10s())
                        << " after=" << std::format("{:.1f}", session->video.vrAbrFast->loss_rate_post_per10s())
                        << " (not bitrate-related), restore=" << (fastTarget ? *fastTarget : 0)
                        << " kbps, rule off for 10 min";
      }
      if (const int ev = session->video.vrAbrFast->take_feel_event(); ev != 0) {
        // §VR-ABR-WAN-FEEL：為了體感降的那一刀判定完了。kept＝降了之後缺包／往返時間有少，上限留在降後的值；
        // reverted＝沒有少（跟碼率無關），撤銷。單位看 reason：loss-feel 是缺包佔影像封包的 %，rtt-feel 是往返時間多出的 ms
        const auto &f = *session->video.vrAbrFast;
        BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] feel trial " << (ev > 0 ? "kept" : "reverted (not bitrate-related)")
                        << std::format(": before={:.1f} after={:.1f}", f.feel_trial_pre(), f.feel_trial_post())
                        << ", now " << f.applied_kbps() << " kbps, cuts/reverts=" << f.feel_cuts() << '/' << f.feel_reverts()
                        << std::format(", line's own loss={:.2f}%", f.feel_base_pct())
                        // §VR-ABR-WAN-HITCH：每秒要等補包或救不回的幀，降前／降後（−1＝沒有量到）
                        << std::format(", hitches/s before={:.1f} after={:.1f} own={:.1f}", f.hitch_trial_pre(), f.hitch_trial_post(), f.hitch_base());
      }
      if (const auto climb = session->video.vrAbrFast->take_climb_event()) {
        // §VR-ABR-WAN-CLIMB：補包次數擋著回升時往上試的一步有了結果。passed＝次數沒有變多（接著下一步時另有一行 ramp reason=hitch-try）；
        // more＝次數變多（before 與 after 差不多時是補包量多了 3 個百分點）、lost＝有救不回的幀、queue＝排隊或塞車降碼、cut＝其他
        // 降碼，都會退回。score＜0＝次數看起來跟碼率無關
        BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] hitch try " << climb->result << ": " << climb->from_kbps << " -> " << climb->to_kbps
                        << std::format(" kbps, hitches/s before={:.1f} after={:.1f} score={:.1f}", climb->before, climb->after, climb->score)
                        << (climb->own ? " (the line's own)" : "")
                        << (climb->retry_s > 0 ? std::format(", next try near it in {} s", climb->retry_s) : std::string {});
      }
      if (fastTarget.has_value()) {
        target = *fastTarget;
        fastBitrateChanged = true;
      }
      minBr = std::min(session->video.vrAbrFast->floor_kbps(), maxBr);  // §REVIEW-1103（B039-2）：下限不可高過上限
    }

    // §ABR-QSTALE-FEEDBACK 2026-07-16：把 server 自己在 §Q-STALE 丟掉的
    // video datagram 量納入 AIMD 訊號。07-15 事故：DERP 窄路徑上 server
    // 端丟 ~85% video（整幀消失），client 整幀跳號只發 RFI 不發 FEC
    // status，AIMD 只看得到 <1% 丟失且 ping-tick 持續誤判零丟包回升 →
    // bitrate 釘死 max、video 實收 7fps。
    // 取 max 而非相加：§FRZ-GAP-FEC（client 端）上線後，同一批 server
    // 丟棄的幀 client 也會以 FEC status 回報，sum 會雙倍計算 lossPerSec。
    uint64_t staleDrops = 0;
    bool quicCongested = false;
    int quicDeliveredKbps = 0;  // §ABR-DELIVERED：QUIC 最近半秒實際送到的量；沒走 QUIC 或量不到是 0
    // §ABR-LOCAL：local-sat 的視窗長度是 0。取走 stale drop 會讓下一輪真的 client 回報少算，
    // 而且 effectiveLoss ÷ max(elapsed,1) 會變成「一整段丟棄 ÷ 1 ms」。isRecentlyCongested 的結果只餵給
    // cong.update 的 hold，這一輪不呼叫 update，所以連 getSession 都不做（不拿 _sessionMutex）。
    if (!localSatSrc) {
#ifdef VIPLE_MPQUIC
      if (config::stream.mpquic_enabled && quic_server::g_listener) {
        auto quicSession = quic_session_for(session,
            peer_snapshot(session, socket_e::video).address());
        if (quicSession) {
          staleDrops = quicSession->consumeStaleDropsForAbr();
          quicCongested = quicSession->isRecentlyCongested();
          quicDeliveredKbps = quicSession->deliveredKbps();
        }
      }
#endif
    }
    // §ABR-STALE-ONCE：上一輪已經因為主機自己丟的封包降過碼，client 晚到的同一批回報不再算一次（VR 有自己的控制器，不動）
    const int clientLoss = session->vr || localSatSrc ? std::max(lossCount, 0) :
                                                        session->video.abrStaleDedup.client_loss(lossCount, staleDrops, std::chrono::steady_clock::now());
    int effectiveLoss = (int) std::min<uint64_t>(
        std::max<uint64_t>((uint64_t) clientLoss, staleDrops),
        (uint64_t) std::numeric_limits<int>::max());
    if (localSatSrc) {
      // lossCount 與 elapsedMs 都是 0。丟包分支的 lossPerSec 用 max(elapsed,1) 不會除以零，
      // 但只要 effectiveLoss > 0 就會把這一輪當成有丟包。清成 0 之後走下面的 rttSevere：
      // 零丟包累積被清成 0，也不會被當成乾淨窗回升。FEC 的累計（fecLossAccum 等）這條路徑不碰。
      effectiveLoss = 0;
    }

    // §VR-ABR-RATIO：VR session 的丟包改看比例；< 1% 當成零丟包（見上方說明）。lossPct < 0 = 不適用
    const float lossPct = vr_abr_loss_pct(session, effectiveLoss, elapsedMs);
    if (lossPct >= 0.0f && lossPct < kVrAbrIgnorePct) {
      effectiveLoss = 0;
    }
    // （§VR-LINK-REPAIR 的 repaired／repairPct／repairHold 搬到上面、控制器的 tick() 之前算）
    // §VR-ABR-OUTAGE：丟包 ≥ 30% 的視窗是斷訊（只有 VR 才有 lossPct）——照常降碼，但記下降碼前的位元率，
    // 連線恢復後在下面的零丟包分支直接拉回
    // abrNow 供 fast ABR 與 outage 統一使用
    if (lossPct >= vr::abr::k_outage_loss_pct) {
      vr_abr_mark_outage_locked(session, applied, abrNow, src);
    }

    // §ABR-DELAY 2026-08-27：RTT 膨脹＝bufferbloat 訊號。
    //
    // 兩個門檻都要求「比例」與「絕對值」同時成立：
    //   比例擋住高 RTT 環境的正常抖動（120ms 基線波動到 180ms 不算壅塞）；
    //   絕對值擋住低 RTT 環境的假警報（LAN 上 2ms→5ms 是 2.5 倍，但那是
    //   量測雜訊，不是積壓）。缺任一個都會誤觸。
    //
    // gate（hold，只是暫停回升）門檻較鬆；cut（主動降碼）門檻嚴格得多，
    // 且要求連續 2 輪 + 5 秒冷卻——delay 訊號比 loss 早，但也更容易被
    // 對端瞬間忙碌之類的雜訊干擾，寧可晚一輪也不要誤降畫質。
    bool rttCongested = false;
    bool rttSevere = false;
    bool localCut = false;  // §ABR-LOCAL：這一輪的降碼是送出端飽和觸發的（VR 恆為 false）
    bool localSatHold = false;  // §ABR-LOCAL：最近 3 秒內有過飽和窗，暫停回升（VR 恆為 false）
    bool rttSevereNow = false;  // §P2：這一輪「≥ 4 倍且多 200 ms」成立（不含連 2 輪與冷卻）；2D 的壅塞等級用
    bool deskTrendOver = false;  // §ABR-ADAPT（2D）。local-sat 不讀趨勢估計器，維持 false
    std::string deskRttLog;  // C06：2D 的 [VIPLE-ABR-RTT] 那一行，等 cong.update 之後補上建議再印
    // §ABR-LOCAL：local-sat 沒有新的 RTT 樣本。下面整段會用凍結的 abrRttLastMs 推進 abrRttCongestedRounds、
    // 心跳時刻、deskRttLog，並讓後面的 cong.update 把同一筆樣本再算一次（L3、緊急刀、exit_rounds_ 都會被憑空推進）。
    // 趨勢估計器與基線的寫入在 abr_sample_rtt，不在這裡；這一輪連「拿凍結樣本去讀估計器、組 deskRttLog」都不做。
    if (!localSatSrc) {
    {
      using namespace std::chrono_literals;
      uint32_t rtt = session->video.abrRttLastMs;
      uint32_t baseline = abr_rtt_baseline(session);
      auto nowHb = std::chrono::steady_clock::now();
      if (!rttFresh) {
        // 還沒有任何樣本（peer 尚未連上／非 ENet 路徑），或 2D 的樣本超過 3 秒沒更新。這種情況也要能
        // 從 log 看出來，否則又會退化成「沒印＝不知道是正常還是沒跑到」。
        const bool stale = session->video.abrRttSampled;  // 只有 2D 會成立（VR 的 rttFresh 就是 abrRttSampled）
        if (stale) {
          session->video.abrRttCongestedRounds = 0;  // 舊樣本累積的輪數不帶到恢復後的第一個樣本
        }
        if (session->video.abrRttLastHeartbeat.time_since_epoch().count() == 0 ||
            nowHb - session->video.abrRttLastHeartbeat >= 60s) {
          session->video.abrRttLastHeartbeat = nowHb;
          if (stale) {
            BOOST_LOG(info) << "[VIPLE-ABR-RTT] action=NO-SAMPLE heartbeat (last ENet RTT sample " << rtt << " ms is "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(nowHb - session->video.abrRttSampleAt).count()
                            << " ms old - ignored until the next ping)";
          } else {
            BOOST_LOG(info) << "[VIPLE-ABR-RTT] action=NO-SAMPLE heartbeat "
                               "(peer 尚未連上或非 ENet 路徑，delay 偵測待命)";
          }
        }
      }
      else {
        // 基線 0 是合法的（次毫秒 LAN）。除法分母用 max(baseline,1) 保護，
        // 而膨脹判定本來就要求 excess 有絕對量，基線 0 時不會誤觸。
        uint32_t denom = (baseline > 0) ? baseline : 1;
        uint32_t excess = (rtt > baseline) ? (rtt - baseline) : 0;
        rttCongested = (rtt >= denom * 2) && (excess >= 50);
        bool severeNow = (rtt >= denom * 4) && (excess >= 200);
        rttSevereNow = severeNow;
        if (severeNow) {
          session->video.abrRttCongestedRounds++;
        } else {
          session->video.abrRttCongestedRounds = 0;
        }
        auto nowTp = nowHb;
        bool cooled = session->video.abrRttLastCutTime.time_since_epoch().count() == 0 ||
                      nowTp - session->video.abrRttLastCutTime >= 5s;
        rttSevere = severeNow && session->video.abrRttCongestedRounds >= 2 && cooled;

        if (rttCongested && !session->vr) {
          // 審查 11-20 第三輪 C06：2D 的降碼由下面的 abr_cong 決定（2 秒冷卻、趨勢刀、緊急刀），這裡的 5 秒規則已經不是
          // 實際動作。這一行等 cong.update 之後才印，動作欄位改成 cong=<建議>（不再印 action=CUT／HOLD）；
          // 實際有沒有降、降多少以 [VIPLE-ABR] cong cut 那一行為準
          deskRttLog = std::format("[VIPLE-ABR-RTT] rtt={}ms baseline={}ms inflation={:.6g}x rounds={}", rtt, baseline,
                                   (float) rtt / (float) denom, session->video.abrRttCongestedRounds);
          session->video.abrRttLastHeartbeat = nowTp;
        } else if (rttCongested) {
          BOOST_LOG(info) << "[VIPLE-ABR-RTT] rtt=" << rtt << "ms baseline=" << baseline
            << "ms inflation=" << ((float) rtt / (float) denom) << "x rounds="
            << session->video.abrRttCongestedRounds
            << (rttSevere ? " action=CUT" : " action=HOLD")
            << " (src=" << src << ")";
          session->video.abrRttLastHeartbeat = nowTp;
        }
        else if (session->video.abrRttLastHeartbeat.time_since_epoch().count() == 0 ||
                 nowTp - session->video.abrRttLastHeartbeat >= 60s) {
          // 安靜期存活確認：證明取樣與基線維護真的在跑，而不是這段
          // 程式碼從未被執行到。60 秒一次，對 log 量無影響。
          session->video.abrRttLastHeartbeat = nowTp;
          const auto ts = session->video.abrTrend.snapshot();
          BOOST_LOG(info) << "[VIPLE-ABR-RTT] rtt=" << rtt << "ms baseline=" << baseline
            << "ms inflation=" << ((float) rtt / (float) denom)
            << "x action=OK heartbeat"
            << (session->vr ? std::string {} :
                              std::format(" trend base/jit={:.0f}/{:.0f}ms trend={:.1f} gamma={:.1f} {} level=L{}", ts.base_ms, ts.jitter_ms,
                                          ts.trend_ms, ts.gamma_ms, ::vr::abr::trend_state_name(ts.state),
                                          (int) session->video.abrCong.level()));
        }
      }
    }
    // 註：inflation 用 denom 當分母（baseline 可能為 0），見上方註解。

    // §RATE-UNIFIED 第 0 期（2026-11-20）：VR 有控制器時，上面的「嚴重膨脹」不再由舊 AIMD 直接降（下面的 rttSevere 分支：
    // ×0.75、不經控制器——沒有冷卻、不記塞車點，控制器接著每秒 +8% 爬回去，5 秒後再被砍，呈鋸齒；而且單向延遲正常、
    // 只有上行塞的時候也照降）。改成把訊號交給控制器決定：塞的只是上行 → 不降；其餘照樣 ×0.75，但有冷卻、記塞車點，
    // 下一個 tick 套用（log 會是 by=fast reason=rtt-severe+delay）。2D 與沒開 vr_abr_fast 的 VR 不走這裡。
    if (rttSevere && session->vr && session->video.vrAbrFast) {
      rttSevere = false;
      auto &f = *session->video.vrAbrFast;
      const auto res = f.on_rtt_severe(abrNow);
      if (res != vr::abr::fast_controller_t::rtt_severe_e::held) {
        // 沿用舊規則的 5 秒間隔（不降的那一種也算，這一行才不會每輪印）；held＝控制器剛降過，下一輪再問
        session->video.abrRttLastCutTime = abrNow;
        const double ex = f.rtt_severe_owd_excess_ms();
        BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] rtt-severe: rtt=" << session->video.abrRttLastMs << "ms baseline="
                        << abr_rtt_baseline(session) << "ms owdExcess=" << (ex >= 0.0 ? std::format("{:.0f}ms", ex) : std::string("n/a"))
                        << (res == vr::abr::fast_controller_t::rtt_severe_e::cut ?
                              " -> cut queued in the controller (x0.75, cooldown and congestion point apply)" :
                              " -> no cut (one-way delay is normal: only the uplink is delayed)")
                        << " applied=" << applied << " kbps total cut/skipped=" << f.rtt_severe_cuts() << '/' << f.rtt_severe_skips();
      }
    }

    // §ABR-ADAPT（2D）：桌面 session 改用自適應延遲趨勢判斷壅塞。固定門檻（2 倍且 +50 ms）在行動網路這類 RTT 本來就跳
    // 20～30 ms 的路徑上會誤判、在 LAN 又太鈍；趨勢看的是「排隊延遲是否持續上升」，門檻依實測抖動自己調。
    // 舊的計算保留給 log 與心跳；VR 不受影響（VR 的控制器有自己的一份）。
    if (!session->vr && rttFresh) {
      using namespace std::chrono_literals;
      const auto &tr = session->video.abrTrend;
      deskTrendOver = tr.state() == ::vr::abr::trend_state_e::overuse || tr.overuse_recently(abrNow, 1500ms);
      // （§P2：降碼與冷卻的判斷搬到下面的 abr_cong::congestion_t，這裡只剩暫停回升的條件）
      // §LAT-2D（2026-11-05 限速 A/B）：趨勢只看「排隊延遲還在不在漲」。瓶頸佇列塞滿後延遲停在 300～400 ms 不再上升，
      // 趨勢回到 normal，結果在 RTT 是基線幾百倍時照樣回升、佇列永遠排不掉（實測限速 15 Mbps 時碼率在 10～14 Mbps 鋸齒、
      // RTT 整段 250～500 ms）。所以舊的絕對門檻（≥ 2 倍且多 50 ms 暫停回升；≥ 4 倍且多 200 ms 連 2 輪就降）也要算：
      // 趨勢抓變化、絕對門檻抓「一直很高」，任一成立就成立
      const bool legacyCongested = rttCongested;
      // 排空中（underuse）也不回升：等佇列清掉
      rttCongested = deskTrendOver || tr.state() == ::vr::abr::trend_state_e::underuse || legacyCongested;
    }
    }  // !localSatSrc：凍結的 RTT 樣本這一輪不推進輪數、心跳、趨勢讀取、deskRttLog

    // §P2（2026-11-20）：2D 把上面的判斷整理成四個等級（規則與數值在 abr_congestion.h）。和以前的差別：
    //   降幅分級——趨勢過載 ×0.85（不變）；「≥ 4 倍且多 200 ms 連 2 輪」×0.70、冷卻由 5 秒改 2 秒（原本也是 ×0.85，
    //   要 20 Mbps、瓶頸 5 Mbps 時要 9 刀約 18 秒才降得到）；高出基線 max(500 ms, 8 倍抖動) 連 2 輪＝深度壅塞，
    //   ×0.50、3 秒內最多一次。
    //   等級另外交給 IDR 閘門（L2 以上且 RTT 夠長時不走 §IDR-FAST 的 250 ms、L3 把間隔拉到最多 6 秒）與 abr_on_idr_request。
    //   審查 11-20：RTT 樣本超過 3 秒沒更新當成沒有樣本（rttFresh）；IDR 提示與 IDR 請求降碼要 RTT ≥ 150 ms（遲滯到 100 ms）。
    // 沒有 RTT 樣本時等級固定 L0、不建議任何動作；RTT 正常時三個條件都不成立，結果與以前相同。VR 不走。
    ::abr_cong::action_e congAction = ::abr_cong::action_e::none;
    if (!session->vr) {
      // §ABR-LOCAL：最近飽和過就暫停回升。有樣本時併進 in.hold（等級至少 L1）；沒有樣本時 in.hold 吃不到，
      // 下面回升分支另外看 localSatHold。沒有多連線送出端的場次不看。
      // §BCAST-GUARD：沒有多連線的場次 abrLocal 只會被 note_stall 動到（影像送出卡住），沒卡過時恆為 false，行為不變
      localSatHold = session->video.abrLocal.saturated_recently(abrNow);
      auto &cong = session->video.abrCong;
      if (localSatSrc) {
        // 不呼叫 update()：凍結的 RTT 不能再推進 deep_rounds_、exit_rounds_、warm_rounds_、below_、L3 鎖定。
        // 塞車點的 TTL 過期原本只在 update() 裡做。這一刀後面的 commit_cut 會刷新 point_seen_at_，
        // 過期的點要先清掉，否則會被救活。這個入口只動塞車點。
        if (const int expired = cong.expire_congestion_point(abrNow)) {
          BOOST_LOG(info) << "[VIPLE-ABR] cong point cleared: " << expired
                          << " kbps (no cut-level congestion for 30 s), fast ramp no longer capped";
        }
        if (session->video.abrLocalCutPending) {
          session->video.abrLocalCutPending = false;
          localCut = true;
          // 一律 ×0.70。凍結的 RTT 即使看起來該進 L3、該砍 ×0.50，這一輪也沒有新樣本，不升成 emergency。
          // 等級已是 L3 時 note_local_cut 保留 L3（不降級，也不在這裡新鎖進去）。這一刀仍是 severe：
          // commit_cut(cut_severe) 不改 deep_latched_、不起算緊急冷卻、不把凍結的 last_rtt 寫進排空基準。
          congAction = ::abr_cong::action_e::cut_severe;
          const auto prevLevel = cong.level();
          cong.note_local_cut(abrNow);
          rttSevere = true;
          const auto levelNow = cong.level();
          abr_publish_idr_hint(session, abrNow);  // L0 被補成 L2、而且先前的樣本已經夠慢時，IDR 提示才看得到
          if (levelNow != prevLevel) {
            BOOST_LOG(info) << "[VIPLE-ABR] cong level L" << (int) prevLevel << "->L" << (int) levelNow
                            << " action=" << ::abr_cong::action_name(congAction)
                            << " idrReq=" << session->video.abrIdrReq
                            << " idrGap=" << cong.idr_gap_hint() << "ms applied=" << applied
                            << "kbps (src=" << src << ", no new RTT sample)";
          }
          // 不清 abrIdrReq：這一輪沒有 client 回報，次數留給下一輪真的回報印出來再清
        } else {
          // tick 只有 cut 才會以 local-sat 進來，pending 在同一把 abrMutex 裡剛設上。
          // 沒有待處理的刀時，loss=0 不能被當成乾淨窗回升。
          localSatHold = true;
        }
      } else {
      ::abr_cong::cong_in_t in;
      in.sampled = rttFresh;  // 樣本太舊＝沒有樣本：等級歸 L0、不建議動作、IDR 提示歸 0
      // 審查 11-20 第二輪（D1／D3）：超過 3 秒、但還在 ENet 重傳可能擋住 ping 的範圍內（max(3 s, min(4×RTT, 4 s)+1 s)）時
      // 狀態維持、不做新動作；超過範圍才歸零。RTT 500 ms 以下時範圍就是 3 秒，行為不變
      // §ABR-TAKEOVER-HOLD：接手會把 abrRttSampled 清掉，rtt_sample_held 看的是「旗標還在、只是太舊」，不會成立。
      // 改看接手當下記下的旗標與作廢前的 RTT。rttFresh 在 2D 要求 abrRttSampled，所以這種情況 in.sampled 一定是 false，
      // held 才吃得到（congestion_t 只在 !sampled 時維持）。整段在 !session->vr 裡，VR 的 rttFresh 仍是 abrRttSampled，不走這裡。
      in.held = (!rttFresh && ::abr_cong::rtt_sample_held(session->video.abrRttSampled, session->video.abrRttSampleAt, abrNow,
                                                          session->video.abrRttLastMs)) ||
                (!session->video.abrRttSampled &&
                 ::abr_cong::rtt_takeover_held(session->video.abrRttTakeover, session->video.abrRttTakeoverAt, abrNow,
                                               session->video.abrRttTakeoverLastMs));
      if (in.sampled) {
        const auto &tr = session->video.abrTrend;
        in.rtt_ms = session->video.abrRttLastMs;
        in.base_ms = abr_rtt_baseline(session);
        in.jitter_ms = tr.jitter_ms();
        in.hold = rttCongested || quicCongested || localSatHold;
        in.trend_over = tr.state() == ::vr::abr::trend_state_e::overuse;
        in.severe = rttSevereNow && session->video.abrRttCongestedRounds >= 2;
      }
      const auto co = cong.update(in, abrNow);
      congAction = co.action;
      rttSevere = congAction != ::abr_cong::action_e::none;
      const auto levelNow = cong.level();
      abr_publish_idr_hint(session, abrNow);
      if (!deskRttLog.empty()) {
        // 這一行是這一輪 RTT 樣本自己的建議。真正降多少以下面的 cong cut 為準。local-sat 不組這一行
        BOOST_LOG(info) << deskRttLog << " cong=" << ::abr_cong::action_name(co.action) << " level=L" << (int) co.level
                        << " (src=" << src << ")";
      }
      if (levelNow != co.prev_level) {
        BOOST_LOG(info) << "[VIPLE-ABR] cong level L" << (int) co.prev_level << "->L" << (int) levelNow
                        << " rtt=" << in.rtt_ms << "ms base=" << in.base_ms << "ms jit=" << std::format("{:.0f}", in.jitter_ms)
                        << "ms calmJit=" << std::format("{:.0f}", cong.calm_jitter_ms()) << "ms deepAt=+"
                        << std::format("{:.0f}", ::abr_cong::deep_enter_threshold_ms(cong.calm_jitter_ms()))
                        << "ms trend=" << (in.sampled ? ::vr::abr::trend_state_name(session->video.abrTrend.state()) : "no-sample")
                        << " hold=" << in.hold << " severe=" << in.severe << " idrReq=" << session->video.abrIdrReq
                        << " action=" << ::abr_cong::action_name(congAction) << " idrGap=" << cong.idr_gap_hint()
                        << "ms applied=" << applied << "kbps (src=" << src << ")";
      }
      if (co.held != co.prev_held) {
        // 為什麼分兩句：接手維持的年齡要從作廢那一刻算。沿用 abrRttSampleAt 會印出「樣本已經超過維持窗卻還在維持」，
        // 跟上一行的 hold window 矛盾。樣本只是太舊、旗標還在的那種，文字維持原樣。
        const bool takeoverHold = co.held && !session->video.abrRttSampled &&
                                  ::abr_cong::rtt_takeover_held(session->video.abrRttTakeover, session->video.abrRttTakeoverAt, abrNow,
                                                                session->video.abrRttTakeoverLastMs);
        if (takeoverHold) {
          BOOST_LOG(info) << "[VIPLE-ABR] cong level held: control connection was taken over "
                          << std::chrono::duration_cast<std::chrono::milliseconds>(abrNow - session->video.abrRttTakeoverAt).count()
                          << " ms ago (last RTT " << session->video.abrRttTakeoverLastMs << " ms, hold window "
                          << ::abr_cong::rtt_hold_window(session->video.abrRttTakeoverLastMs).count()
                          << " ms) level=L" << (int) levelNow;
        } else {
          BOOST_LOG(info) << "[VIPLE-ABR] cong level " << (co.held ? "held" : "hold ended") << ": ENet RTT sample "
                          << std::chrono::duration_cast<std::chrono::milliseconds>(abrNow - session->video.abrRttSampleAt).count()
                          << " ms old (last " << session->video.abrRttLastMs << " ms, hold window "
                          << ::abr_cong::rtt_hold_window(session->video.abrRttLastMs).count() << " ms) level=L" << (int) levelNow
                          << " idrGap=" << cong.idr_gap_hint() << "ms"
                          << (co.held ? " - keeping the congestion state, no new cuts" :
                                        (in.sampled ? " - sample is back" : " - treated as no sample from now on"));
        }
      }
      if (co.point_expired) {
        BOOST_LOG(info) << "[VIPLE-ABR] cong point cleared: " << co.expired_kbps
                        << " kbps (no cut-level congestion for 30 s), fast ramp no longer capped";
      }
      session->video.abrIdrReq = 0;
      }  // 有新的 client 回報才走 update()
    }

    // §ABR-ADAPT：VR 的丟包分類——延遲沒有上升（不是塞車）的丟包是無線環境的隨機掉包，交給 FEC／補包，不降碼。
    // 丟到 8% 以上（斷訊級）照舊降；真的送不動但延遲沒漲（限速器直接丟）由控制器的 persistent 規則處理。
    // §ABR-ADAPT（審查）：VR 有控制器時舊 AIMD 的丟包降碼整個不走（> 8% 砍半會在無線空檔把碼率幾秒內打到底、和控制器的
    // RAMP 對砍）。塞車（延遲上升）或真的送不動由控制器自己降並進 HOLD；斷訊級（≥ 30%）仍照舊降，斷訊恢復邏輯靠它記下降碼前的值
    // §VR-ABR-WAN：外地線路連斷訊級也只由控制器降。舊 AIMD 直接砍半不經過它的等待時間，會和控制器剛降的那一刀疊在一起
    // §VR-ABR-OUTAGE-ONECUT（2026-12-06 晚，P15 B1）：剛降過碼（1 秒內）的斷訊級視窗多半是同一次斷訊的缺包晚一步結算
    // （ping-tick-residual 把 3 秒斷訊的缺包當成 500 ms 算，lossPct 500～586%），不再砍半；持續斷訊時每秒仍降一次
    const bool vrOutageCutAgain = !fastBitrateChanged && session->vr && session->video.vrAbrFast && effectiveLoss > 0 && !session->video.vrAbrFast->remote() &&
                                  lossPct >= vr::abr::k_outage_loss_pct && vr::abr::cut_recently(session->video.vrOutage, abrNow);
    if (vrOutageCutAgain) {
      BOOST_LOG(info) << "[VIPLE-ABR] VR outage-level window right after a cut (lossPct=" << std::format("{:.0f}", lossPct) << "%, src=" << src
                      << "): same outage, not cutting again (applied " << applied << " kbps)";
    }
    const bool vrRandomLoss = session->vr && session->video.vrAbrFast && effectiveLoss > 0 &&
                              (session->video.vrAbrFast->remote() || !(lossPct >= vr::abr::k_outage_loss_pct) || vrOutageCutAgain);

    // §VR-ABR-OUTAGE：斷訊後安靜 1 s、2 個乾淨視窗、影像確實在送達 → 直接拉回斷訊前的位元率（每次斷訊只拉一次）
    // §VR-ABR-RESTORE-STEP：塞車事件只拉一階時，把實際拉到的值回報回去，事件先不要結束
    // 呼叫時機：零丟包分支（控制器沒改碼率）與控制器往上加碼的那一輪（§VR-ABR-RESTORE-RAMP），都要是乾淨的視窗
    bool vrRestoredNow = false;
    // §VR-ABR-CUT-REASON（2026-12-06）：舊 AIMD 這一輪自己降碼的理由，給 [VIPLE-VR-ABR-FAST] 那一行的 reason= 用（nullptr＝這一輪沒有）
    const char *aimdReason = nullptr;
    const auto vrOutageClean = [&]() {
        int restored = vr::abr::on_clean(session->video.vrOutage, target, maxBr, abrNow);
        bool stepped = false;
        // §ABR-RESTORE-STABLE（11-08）：只拉回到斷訊前穩定撐住 10 秒的碼率；允許時一併清掉斷訊連刀觸發的防振盪上限
        if (restored > target && session->video.vrAbrFast) {
          const int wanted = restored;
          restored = session->video.vrAbrFast->on_outage_restored(wanted, abrNow, session->video.vrOutage.episode_start);
          if (session->video.vrAbrFast->restore_step_retried_this_call()) {
            // §VR-ABR-RESTORE-RETRY（2026-12-06 夜）：分步後被砍封住的事件，之後 15 秒沒有降碼，再試一次（下一行是 stepping／restoring）
            BOOST_LOG(info) << "[VIPLE-ABR] VR link clean again: retrying the restore toward " << wanted
                            << " kbps (no cut for 15 s since the step was cut, now " << target << "; last try this episode)";
          }
          // 只有「×2 這一階、還沒到控制器願意給的值」才回報部分拉回。穩定值或上限把一步拉回夾得比斷訊前低，
          // 仍是拉完：照 actual<want 回報會清掉 restored_at，兩個乾淨視窗後又要一次，沒有塞車的斷訊就不再是一步拉回。
          // 控制器拒絕（回 0）或一次給完：不呼叫 note_restore，on_clean 已經設好的 restored_at 留著，和以前一樣。
          if (restored > target && restored < wanted && session->video.vrAbrFast->restore_stepped_this_call()) {
            stepped = true;
            vr::abr::note_restore(session->video.vrOutage, restored, wanted);
            BOOST_LOG(info) << "[VIPLE-ABR] VR link clean again: stepping " << target << " -> " << restored
                            << " kbps toward " << wanted << " (congestion episode)";
          } else if (restored <= target) {
            // 分步後又降碼：每個事件只印一次，而且不要蓋掉下面那行舊的 not restoring（回歸在認那一行）
            if (session->video.vrAbrFast->restore_deferred_this_call()) {
              // §VR-ABR-RESTORE-DEFER（2026-12-06）：飽和降碼後的冷卻還沒過＝「還不行」。這次不算拉回過，冷卻過了下一個乾淨視窗再問；
              // 以前這裡就把事件的拉回用掉了（外地實測：深砍到兩三成之後 37～81 秒才回到 15 Mbps）。每個事件只印一次
              if (vr::abr::defer_restore(session->video.vrOutage)) {
                BOOST_LOG(info) << "[VIPLE-ABR] VR link clean again: not restoring " << wanted << " kbps yet (saturated cut "
                                << session->video.vrAbrFast->saturated_cooldown_left_ms(abrNow) << " ms of cooldown left, now " << target
                                << "; asking again after it)";
              }
            } else if (session->video.vrAbrFast->restore_step_blocked_this_call()) {
              // §VR-ABR-RESTORE-RETRY：區網規則下還可以再試一次時，這次事件的拉回留著（on_clean 已設的 restored_at 清掉），
              // 15 秒沒有降碼之後下一組乾淨視窗再問；外地或已經試過＝和以前一樣，這個事件不再拉、照舊 30 秒後結束
              const bool retryLater = session->video.vrAbrFast->restore_step_retry_possible();
              if (retryLater) {
                // 事件至少留到預計再試之後 5 秒：限速一直砍到解除時，再試會落在最後一個斷訊訊號 30 秒之後
                vr::abr::reopen_restore(session->video.vrOutage, session->video.vrAbrFast->restore_step_retry_at() + std::chrono::seconds(5));
              }
              if (session->video.vrAbrFast->take_restore_step_block_log()) {
                BOOST_LOG(info) << "[VIPLE-ABR] VR link clean again: not restoring " << wanted
                                << " kbps (a restore step in this congestion episode was followed by a cut)"
                                << (retryLater ? "; will retry once after 15 s without a cut" : "");
              }
            } else {
              // stable before outage＝這次判斷用的穩定值（§VR-ABR-RESTORE-STABLE：事件開始時的值；沒有時是目前的值）
              BOOST_LOG(info) << "[VIPLE-ABR] VR link clean again: not restoring " << wanted << " kbps (stable before outage="
                              << session->video.vrAbrFast->restore_ref_kbps() << " kbps, now " << target << ")";
            }
          }
        }
        if (restored > target) {
          if (!stepped) {
            // §VR-ABR-STARTUP-HELD：還沒有穩定值、靠「斷訊前撐住 3 秒」拉回的，行尾多標一句
            const bool held = session->video.vrAbrFast && std::strcmp(session->video.vrAbrFast->last_reason(), "outage-restore-held") == 0;
            BOOST_LOG(info) << "[VIPLE-ABR] VR link clean again: restoring " << target << " -> " << restored << " kbps (pre-outage bitrate)"
                            << (held ? " - no stable value yet, held before the outage" : "");
          }
          target = restored;
          vrRestoredNow = true;
          session->video.bitrateZeroLossStreak = 0;
        }
    };

    // §NVENC-FF-RAMP：這一場的回升是不是在合併（改碼率會強制 IDR 的編碼器、平面場次）。這一輪只讀一次，下面兩處共用
    const bool rampMerging = !session->vr && abr_signals::read(abr_running_sessions()).rate_change_forces_idr;

    // §REVIEW-1224 P5-1：平面場次很輕微的隨機掉包當成沒有丟包——不降，也不擋回升；延遲的規則照常生效
    const int deskExpected = abr_expected_packets(session, elapsedMs);
    bool deskLightLoss = !session->vr && effectiveLoss > 0 && rttFresh && staleDrops == 0 && !quicCongested && !deskTrendOver &&
                               ::abr_cong::desk_random_loss_light(effectiveLoss, deskExpected);

    // §PACE-2D：尾段遺失之後的碼率天花板。0＝沒有（分散送出沒開時一定是 0）
    int capBr = maxBr;
    if (const int ceiling = session->vr ? 0 : session->video.flatPace.ceiling_kbps(maxBr, abrNow); ceiling > 0) {
      capBr = std::max(minBr, ceiling);
    }

    // §DESK-LOSSRATE-TRIAL：2D 延遲沒升的重度掉包先降一步觀察，降後比例沒下來就還原（規則在 abr_congestion.h）。
    // 只有 2D、自動碼率、新鮮 RTT、沒有 server 丟包／QUIC 壅塞／趨勢過載／延遲降碼的輪次才進入；
    // 舊 client（沒有 RTT）、瀏覽器（auto_adjust=false）、中繼（run_abr_aimd 已在上面返回）、Tailscale 中繼、VR 都不受影響。
    ::abr_cong::desk_loss_trial_t::out_t deskLossOut;
    if (!session->vr) {
      const bool tsRelay = session->tsPathGen != 0 &&
                           (tailscale_path::on_relay(session->tsPathGen) ||
                            tailscale_path::recently_on_relay(session->control.expected_peer_address));
      ::abr_cong::desk_loss_context_t ctx;
      ctx.is_vr = (bool) session->vr;
      ctx.auto_adjust = session->video.autoAdjustBitrate;
      ctx.relay = session->video.relayRate.active();
      ctx.ts_relay = tsRelay;
      ctx.rtt_fresh = rttFresh;
      ctx.no_server_drops = staleDrops == 0;
      ctx.quic_congested = quicCongested;
      ctx.trend_over = deskTrendOver;
      ctx.delay_cut = congAction != ::abr_cong::action_e::none;
      ::abr_cong::desk_loss_trial_t::in_t dl;
      dl.context = ::abr_cong::desk_loss_context(ctx) && !localSatSrc && !localSatHold && elapsedMs > 0;
      dl.heavy = ::abr_cong::desk_random_loss_heavy(effectiveLoss, elapsedMs, deskExpected);
      dl.lost = effectiveLoss;
      dl.expected = deskExpected;
      dl.applied_kbps = applied;
      dl.target_kbps = target;
      dl.floor_kbps = minBr;
      dl.cap_kbps = capBr;
      dl.path_gen = ::abr_cong::desk_loss_path_gen(
        session->tsPathGen,
        session->tsPathGen != 0 ? tailscale_path::relay_entry_count() : 0,
        session->tsPathGen != 0 ? tailscale_path::direct_upgrade_count() : 0,
        session->video.abrDeskPathEvents.load(std::memory_order_relaxed),
        session->tsPathGen != 0 && tailscale_path::on_relay(session->tsPathGen),
        session->tsPathGen != 0 && tailscale_path::on_direct(session->tsPathGen));
      deskLossOut = session->video.abrDeskLoss.step(dl, abrNow);
      if (deskLossOut.confirmed) {
        if (session->video.abrDeskTailCutKbps > 0) {
          // 試驗自己造成的尾段降碼當時沒有記天花板；確認是塞車才補記一次（用降前碼率）
          session->video.flatPace.note_cut(session->video.abrDeskTailCutKbps, abrNow);
        }
        BOOST_LOG(info) << "[VIPLE-ABR] random loss trial: " << std::format("{:.2f}", deskLossOut.pre_pct) << "% -> "
                        << std::format("{:.2f}", deskLossOut.post_pct) << "% at " << applied
                        << " kbps, congestion confirmed (keeping the cut; src=" << src << ')';
      }
      if (deskLossOut.action == ::abr_cong::desk_loss_trial_t::action_e::ignore) {
        // 這條線自己的隨機掉包（延遲沒升、降了也沒少）：跟很輕微的掉包一樣，不降也不擋回升
        deskLightLoss = true;
        using namespace std::chrono_literals;
        if (dl.heavy && (session->video.abrDeskLossLogAt.time_since_epoch().count() == 0 || abrNow - session->video.abrDeskLossLogAt >= 10s)) {
          session->video.abrDeskLossLogAt = abrNow;
          const double pct = 100.0 * (double) effectiveLoss / (double) deskExpected;
          BOOST_LOG(info) << "[VIPLE-ABR] random loss " << std::format("{:.2f}", pct) << "% (" << effectiveLoss << '/' << deskExpected
                          << " in " << elapsedMs << " ms) at " << applied << " kbps: not cutting (the line's own loss, around "
                          << std::format("{:.2f}", session->video.abrDeskLoss.known_pct()) << "%; no latency rise, trial cut did not lower it)";
        }
      }
      if (!session->video.abrDeskLoss.observing()) {
        session->video.abrDeskTailCutKbps = 0;
      }
    }

    if (fastBitrateChanged) {
      // §VR-ABR-FAST：本輪由反應式快速降碼率控制器主導 target
      session->video.bitrateZeroLossStreak = 0;
      // §VR-ABR-RESTORE-RAMP（2026-12-06 晚，P15 C1／B1）：控制器往上加碼的那一輪也是乾淨視窗。區網回升每 0.5 秒加一次，
      // 以前這一輪一律跳過 on_clean：延後（defer_restore）之後 75 秒沒再問（C1）；斷訊一結束就回升時要等回升停下來（B1 約 21 秒）
      // 才問，那時穩定值已經是回升中途的值。條件和下面零丟包分支相同（沒有丟包、不是 LOSS 觸發的那一輪、沒有壅塞跡象）
      if (session->vr && effectiveLoss == 0 && std::strcmp(src, "fast-loss") != 0 && !rttSevere && !quicCongested && !rttCongested &&
          !repairHold && vr::abr::restore_clean_window(true, target > applied)) {
        vrOutageClean();
      }
    } else if (vrRandomLoss || (session->vr && std::strcmp(src, "fast-loss") == 0)) {
      // 不降、也不累積零丟包回升（VR 的回升由控制器的 RAMP 決定）。fast-loss（LOSS 回報觸發、lossCount 傳 0）也不能當成
      // 乾淨視窗：否則斷訊尾聲連著幾則「剛好 2 幀」的 LOSS 會被 on_clean 數成乾淨，提前拉回斷訊前的碼率（審查）
      session->video.bitrateZeroLossStreak = 0;
    } else if (!session->vr && deskLossOut.action == ::abr_cong::desk_loss_trial_t::action_e::restore) {
      // §DESK-LOSSRATE-TRIAL：試驗期滿、掉包比例沒有顯著下降＝不是塞車，還原降前碼率（不再繼續砍）
      const int before = applied;
      target = std::max(minBr, std::min(deskLossOut.target_kbps, capBr));
      session->video.bitrateZeroLossStreak = 0;
      BOOST_LOG(info) << "[VIPLE-ABR] random loss trial: " << std::format("{:.2f}", deskLossOut.pre_pct) << "% -> "
                      << std::format("{:.2f}", deskLossOut.post_pct) << "% at " << before
                      << " kbps, not bitrate-related; restoring to " << target << " kbps (src=" << src << ')';
    } else if (effectiveLoss > 0 && !deskLightLoss) {
      // 丟包：放棄回升累積（target 收斂回 applied），按嚴重度乘法削減
      float lossPerSec = effectiveLoss * 1000.0f / std::max<long long>(elapsedMs, 1);
      int base = std::min(target, applied);
      // §NVENC-FF-RAMP：丟包但不降的那幾種結果（零星的隨機掉包、每秒不到 3 個）原本把 target 收回 applied。沒有合併時回升每一步
      // 早就送出、進了 applied，收回的只是不到 10% 的尾巴；合併時 target 裡是累積了幾秒還沒送的回升，每一輪零星掉包都收回的話
      // 永遠湊不滿 1.5 倍或 5 秒，碼率會卡在降碼後的值。合併中就把還沒送的 target 留著（這一輪照樣不往上加）；
      // 要降的結果仍然從 base（＝applied）往下。沒有合併時 holdTarget 就是 base，和以前相同
      const int holdTarget = ::nvenc_ff_ramp::loss_hold_target(rampMerging, (bool) session->vr, applied, target);
      // VR 走到這裡＝斷訊級丟包（≥ k_outage_loss_pct；較輕的由 vrRandomLoss 擋掉）
      aimdReason = session->vr && lossPct >= vr::abr::k_outage_loss_pct ? "aimd-outage-loss" : "aimd-loss";
      // §ABR-ADAPT（2D）：丟包分類。延遲沒有上升、server 也沒有自己丟（staleDrops／QUIC 壅塞）＝無線環境的隨機掉包，
      // 降碼沒用（FEC 與 RFI 處理）：只有很重（> 30 個／秒而且 ≥ 1%，abr_cong::desk_random_loss_heavy）才小降一階，其餘維持。
      // 沒有 RTT 樣本（QUIC-only）時照舊
      const bool deskRandomLoss = !session->vr && rttFresh && staleDrops == 0 && !quicCongested && !deskTrendOver;
      if (deskRandomLoss) {
        const bool heavy = ::abr_cong::desk_random_loss_heavy(effectiveLoss, elapsedMs, deskExpected);
        // §PACE-2D：分散送出開著、這個視窗掉的主要是尾段時，一張小一點就放得下：只降一小階，並記住掉的時候的碼率，
        // 之後慢慢放寬。照平常降 15%、1.5 秒後又爬 15% 的話，幾秒就回到剛才掉的地方，一直循環
        const bool tailLoss = heavy && session->video.flatPace.window_burst();
        target = !heavy ? holdTarget : base * (tailLoss ? ::flat_pace::auto_t::k_cut_pct : 85) / 100;
        if (tailLoss) {
          if (::abr_cong::desk_loss_trial_cut_defers_pace(deskLossOut.action == ::abr_cong::desk_loss_trial_t::action_e::cut)) {
            // 試驗自己的降碼先不記天花板；確認是塞車後才用降前碼率補記一次
            if (session->video.abrDeskTailCutKbps == 0) {
              session->video.abrDeskTailCutKbps = applied;
            }
          } else if (!deskLossOut.confirmed) {
            const int ceiling = session->video.flatPace.note_cut(applied, abrNow);
            BOOST_LOG(info) << "[VIPLE-PACE-2D] tail lost at " << applied << " kbps (" << effectiveLoss << " packets in " << elapsedMs
                            << " ms): bitrate ceiling " << ceiling << " kbps, raised " << ::flat_pace::auto_t::k_climb_pct - 100 << "% every "
                            << ::flat_pace::auto_t::k_climb_every.count() << " s";
          }
        }
      } else if (lossPct >= 0.0f) {
        // §VR-ABR-RATIO：VR 依丟包比例（到這裡一定 ≥ 1%）
        if (lossPct > 8.0f) {
          target = base * 50 / 100;
        } else if (lossPct > 3.0f) {
          target = base * 75 / 100;
        } else {
          target = base * 90 / 100;
        }
      } else if (!session->vr && lossPerSec > 3 &&
                 (staleDrops > 0 || (quicDeliveredKbps > 0 && session->video.abrDeliveredCut.settling(abrNow)))) {
        // §ABR-DELIVERED：佇列塞住（或剛因此降過）時照線路實際送到的量降，不一路砍半
        target = session->video.abrDeliveredCut.target(base, staleDrops, deskExpected, quicDeliveredKbps, abrNow);
      } else if (lossPerSec > 30) {
        target = base * 50 / 100;  // heavy loss → halve
      } else if (lossPerSec > 10) {
        target = base * 70 / 100;  // moderate → -30%
      } else if (lossPerSec > 3) {
        target = base * 85 / 100;  // mild → -15%
      } else {
        target = holdTarget;  // 輕微（≤3/s）→ hold，不升不降
      }
      // §P2：2D 這一輪同時有延遲降碼的建議時取降得多的那一個。以前丟包分支會蓋掉延遲分支：佇列塞滿後趨勢回到
      // normal、丟包被分類成隨機丟包（不降），只要每輪都有幾個丟包，延遲規則就永遠輪不到
      // 審查 11-20：丟包分支降得一樣多或更多（例如丟包 ×0.50 對上 emergency ×0.50／severe ×0.70）時，以前不記帳——
      // 冷卻與塞車點都沒有起算，下一輪沒有丟包就再砍一次、回升時直接衝回剛才塞住的碼率。現在只要這一輪真的有降就記
      // （規則在 abr_cong::merge_loss_cut）；動作照 update() 建議的那一級記，不因為丟包降得深就升級成緊急降碼。
      if (!session->vr && congAction != ::abr_cong::action_e::none) {
        const int congTarget = base * ::abr_cong::action_pct(congAction) / 100;
        const auto merged = ::abr_cong::merge_loss_cut(target, congTarget, applied, minBr);
        target = merged.target;
        if (merged.commit) {
          const int congAfter = std::max(minBr, target);
          const bool pointSet = session->video.abrCong.commit_cut(congAction, applied, abrNow, congAfter);
          session->video.abrRttLastCutTime = abrNow;
          abr_publish_idr_hint(session, abrNow);
          // 已經在下限（這一刀沒有東西可降）就不記這一行：壅塞持續時每 1～2 秒會來一次
          if (congAfter < applied) BOOST_LOG(info) << "[VIPLE-ABR] cong cut action=" << ::abr_cong::action_name(congAction) << " x0."
                          << ::abr_cong::action_pct(congAction) << (merged.cong_wins ? " (with loss)" : " (loss cut at least as deep, accounted)")
                          << " base=" << base << " target=" << std::max(minBr, target)
                          << " kbps level=L" << (int) session->video.abrCong.level() << " rtt=" << session->video.abrRttLastMs
                          << "ms base=" << abr_rtt_baseline(session) << "ms"
                          << (pointSet ? std::format(" congestedAt={}kbps", applied) : std::string {});
        }
      }
      session->video.bitrateZeroLossStreak = 0;
    } else if (rttSevere) {
      // §ABR-DELAY：RTT 相對基線嚴重膨脹且持續 → 管線已深度積壓
      // （bufferbloat）。丟包還沒發生不代表沒事——等它丟包時已經晚了
      // 好幾秒。這裡主動 cut，讓佇列排空。
      // 用 ×75% 而不是 loss 路徑的 ×50%：delay 訊號比 loss 更早、
      // 也更可能誤判（例如對端瞬間忙碌），降幅保守、靠連續輪數收斂。
      // base 取 min(target, applied)，與 loss 路徑同語義：避免從一個
      // 還沒真正套用的樂觀 target 往下打折（否則實際降幅會不如預期）。
      int base = std::min(target, applied);
      aimdReason = "aimd-rtt";
      // §ABR-ADAPT（2D）：趨勢判定比舊的倍數門檻早、且每 2 s 可以再降，單次降幅改 ×85%（同 VR 的 delay-trend）
      // §P2：2D 的降幅依壅塞等級分級（趨勢 ×0.85、嚴重 ×0.70、深度 ×0.50）；VR 不變
      target = base * (session->vr ? 75 : ::abr_cong::action_pct(congAction)) / 100;
      session->video.bitrateZeroLossStreak = 0;
      session->video.abrRttLastCutTime = std::chrono::steady_clock::now();
      if (!session->vr) {
        const int congAfter = std::max(minBr, target);
        const bool pointSet = session->video.abrCong.commit_cut(congAction, applied, abrNow, congAfter);
        // 緊急降碼（cut_emergency）會把等級推到 L3。local-sat 的動作固定是 severe，不走那條；
        // L0 補到 L2 是 note_local_cut 做的，已在 L3 的留在 L3
        abr_publish_idr_hint(session, abrNow);
        // 已經在下限（這一刀沒有東西可降）就不記。local cut 與 cong cut 只印一行，避免同一刀出現兩次
        if (congAfter < applied) {
          if (localCut && session->video.abrLocalCutOut.stall_ms > 0) {
            // §BCAST-GUARD：這一刀來自影像執行緒的送出卡住（note_stall），不是逐條連線的丟棄比例
            const long long age = session->video.abrLocalFeedbackAgeMs;
            const std::string feedback = age < 0 ? std::string("never") : std::format("{} ms old", age);
            BOOST_LOG(info) << "[VIPLE-ABR] local cut: video send blocked " << session->video.abrLocalCutOut.stall_ms
                            << " ms (client feedback " << feedback << ") x0." << ::abr_cong::action_pct(congAction)
                            << " base=" << base << " target=" << std::max(minBr, target)
                            << " kbps level=L" << (int) session->video.abrCong.level();
          } else if (localCut) {
            const auto &w = session->video.abrLocalCutOut;
            const long long age = session->video.abrLocalFeedbackAgeMs;
            const std::string feedback = age < 0 ? std::string("never") : std::format("{} ms old", age);
            // drop／tx 是代表連線（這一窗丟棄比例最低的合格連線）的數字。link＝它的 id，links＝合格條數
            BOOST_LOG(info) << "[VIPLE-ABR] local cut: links cannot send (drop=" << w.win_drop << '/'
                            << (w.win_tx + w.win_drop) << " pkts " << std::format("{:.1f}", w.drop_permille / 10.0)
                            << "% in " << w.win_ms << " ms, link=" << w.link_id << ", links=" << w.links
                            << ", client feedback " << feedback << ") x0."
                            << ::abr_cong::action_pct(congAction) << " base=" << base << " target=" << std::max(minBr, target)
                            << " kbps level=L" << (int) session->video.abrCong.level();
          } else {
            BOOST_LOG(info) << "[VIPLE-ABR] cong cut action=" << ::abr_cong::action_name(congAction) << " x0."
                            << ::abr_cong::action_pct(congAction) << " base=" << base << " target=" << std::max(minBr, target)
                            << " kbps level=L" << (int) session->video.abrCong.level() << " rtt=" << session->video.abrRttLastMs
                            << "ms base=" << abr_rtt_baseline(session) << "ms"
                            << (pointSet ? std::format(" congestedAt={}kbps", applied) : std::string {});
          }
        }
      }
    } else if (quicCongested || rttCongested || repairHold || localSatHold) {
      // §ABR-LOCAL：localSatHold 在沒有 RTT 樣本時也要擋住回升（in.hold 只有有樣本才吃得到）。VR 的這個旗標恆為 false
      // §VR-LINK-REPAIR：補包量大（repairHold）也走這裡——不降碼、不回升
      if (repairHold) {
        using namespace std::chrono_literals;
        if (session->video.vrRepairHoldLog == std::chrono::steady_clock::time_point {} || abrNow - session->video.vrRepairHoldLog >= 5s) {
          session->video.vrRepairHoldLog = abrNow;
          BOOST_LOG(info) << "[VIPLE-ABR] ramp held: " << repaired << " shards repaired in " << repairWinMs << " ms ("
                          << std::format("{:.1f}", repairPct) << "% of the video packets; src=" << src << ')';
        }
      }
      // §ABR-RAMP-GATE 2026-07-16：QUIC 近 2s 內有 backpressure 或
      // §Q-STALE 丟棄 → 凍結零丟包回升（hold）。streak 保留不清零，
      // 壅塞解除後 1-2 輪即恢復爬升，不需重新累積。防止 ping-tick 在
      // 「server 丟棄但 client 無 missing」的窄路徑情境把 bitrate 推回 max。
      //
      // §ABR-DELAY 2026-08-27 擴充：RTT 膨脹也走同一道 gate。這是本次
      // 最重要的一項——事故中丟包只有 0.12%，AIMD 判定「零丟包」而
      // 持續 +5% 回升，等於在管線積壓 4 秒時繼續加碼。光是「壅塞時不
      // 回升」就消除了這個主動加害，而且不會誤降畫質（只是暫停爬升）。
    } else {
      if (!session->vr && session->video.abrDeskLoss.observing()) {
        // §DESK-LOSSRATE-TRIAL：觀察期間不做一般回升（零丟包累積也不算），前後比較才有意義；塞車降碼照常
        session->video.bitrateZeroLossStreak = 0;
      } else if (session->vr && session->video.vrAbrFast) {
        if (session->video.vrAbrFast->state() == vr::abr::fast_state_e::hold) {
          // 分步拉回會在這裡停約 1.5 秒。只是不要走舊 AIMD 的零丟包回升；下面的 on_clean 仍要累積，下一階才拉得到。
          session->video.bitrateZeroLossStreak = 0;
        } else {
          session->video.bitrateZeroLossStreak++;
        }
      } else {
        session->video.bitrateZeroLossStreak++;
      }
      // §VR-ABR-OUTAGE 拉回（內容在上面的 vrOutageClean）
      if (session->vr) {
        vrOutageClean();
      }
      // §LAT-2D（2026-11-05）：2D 延遲已經回到基線（多不到 20 ms）時加快回升：連 3 輪（1.5 s）就升，
      // 加幅取「上限 5%」與「目前 15%」較大者（乘法探頂）。限速 A/B 裡解除後要 33 s 才從 8 回到 37 Mbps；
      // 延遲門檻修好後升過頭會馬上被 RTT 或丟包抓到，敢升快一點。延遲沒回到基線時照舊 5 輪＋5%
      bool deskClean = false;
      if (!session->vr && rttFresh) {
        const uint32_t r = session->video.abrRttLastMs;
        const uint32_t b = abr_rtt_baseline(session);
        // 多不到 20 ms 才算回到基線（LAN 基線 1 ms 時 1.5 倍沒有意義，看絕對差就好）
        deskClean = r <= b + 20;
      }
      // §P2 塞車點記憶：上面的快回升假設「升過頭會馬上被抓到」，但延遲訊號要 1 秒以上才反應，1.5 秒 +15% 比訊號快，
      // 結果在瓶頸附近鋸齒（§LAT-2D 註解記的 10～14 Mbps 就是）。最近 30 秒內塞過車時，快回升只能加到塞車點的 9 成；
      // 到了之後改回 5 輪 +5% 上限的慢爬。沒有塞車點（rampCap = 0）時和以前完全一樣
      const int rampCap = deskClean ? session->video.abrCong.ramp_cap_kbps(abrNow) : 0;
      const bool fastRamp = deskClean && (rampCap <= 0 || target < rampCap);
      const int rampRounds = fastRamp ? 3 : 5;
      if (session->video.bitrateZeroLossStreak >= rampRounds) {
        // §VR-ABR-FAST 啟用時由 fast controller 控制回升（RAMP），不執行舊 AIMD +5%
        if (!session->vr || !session->video.vrAbrFast) {
          int step = fastRamp ? std::max(maxBr * 5 / 100, target * 15 / 100) : maxBr * 5 / 100;
          if (fastRamp && rampCap > 0 && target + step >= rampCap) {
            step = rampCap - target;  // fastRamp 成立時 target < rampCap，step 一定是正的
            BOOST_LOG(info) << "[VIPLE-ABR] cong ramp capped at " << rampCap << " kbps (90% of the congestion point "
                            << session->video.abrCong.congested_kbps() << " kbps), slow ramp from here";
          }
          target += step;  // additive increase: +5% of max（2D 延遲乾淨時改乘法 15%）
        }
        session->video.bitrateZeroLossStreak = 0;
      }
    }

    target = std::max(minBr, std::min(target, capBr));
    session->video.targetBitrateKbps.store(target);
    // §VR-ABR-OUTAGE：記下降碼前的值——被稀釋的視窗（< 30%）先砍、斷訊訊號 1 s 內才到時，事件用它當參考
    if (session->vr && target < applied) {
      vr::abr::note_cut(session->video.vrOutage, applied, abrNow);
    }

    // 只在偏離已套用值 >10% 時真正 reconfigure（防抖動）。
    // 回升累積在 target，數輪後必過門檻 → 能一路回到 max。
    // §VR-FEC-LOSS：VR 的上限會跟著 FEC 一階一階移動（每階 3～8%），都落在 10% 防抖動帶內。target 已頂到
    // 上限、或已套用值超過新的上限時直接套用，否則 FEC 升高時線上總流量會多出一截、FEC 回降後又永遠停在
    // 上限的九成多。VR 降碼不送 IDR（video.cpp），多幾次 reconfigure 沒有代價。桌面 session 不變。
    const bool vrCapMoved = session->vr && target != applied && (target >= maxBr || applied > maxBr);
    const bool fastTriggered = session->vr && session->video.vrAbrFast && fastBitrateChanged && target != applied;
    // §ABR-DESK-TOPOFF（2026-11-26）：桌面回升的最後一階常不到 10%（11-25 使用者 log：7892→8308 只差 416），
    // target 已頂到上限卻永遠套不上去，整場停在上限的 95%。頂到上限時直接套用；回升不送 IDR（video.cpp），沒有代價
    const bool deskTopOff = !session->vr && target > applied && target >= maxBr;
    // §NVENC-FF-RAMP：Linux 的 FFmpeg *_nvenc 每改一次碼率就是一張 IDR（video.cpp 的 apply_encoder_bitrate 有說明）。平面場次的
    // 回升在這裡合併：距上一次送出碼率事件不到 2 秒不送；target 到 applied 的 1.5 倍、或滿 5 秒才送（nvenc_ff_ramp_policy.h）。
    // 沒送的這一輪 applied 不動——它是「真的送出過的值」，降碼基準 min(target, applied) 與塞車點都照編碼器實際在用的值算；
    // target 已經存好，下一輪照原本的規則繼續累積。調降、頂到上限的最後一步（deskTopOff）不擋。
    // 旗標為假（Windows 原生 NVENC、其他編碼器、同時兩場以上）與 VR 場次時 hold_ramp 一律回 false，下面的條件和以前相同
    const long long sinceRateEventMs = ::nvenc_ff_ramp::since_ms(session->video.abrRateEventAt, abrNow);
    const bool rampHeld = !session->vr && target > applied &&
                          ::nvenc_ff_ramp::hold_ramp(rampMerging, (bool) session->vr,
                                                     applied, target, maxBr, sinceRateEventMs);
    const bool applyWanted = std::abs(target - applied) > applied / 10 || vrCapMoved || fastTriggered || deskTopOff;
    if (applyWanted && rampHeld) {
      // 壓住期間每一輪（約 0.5 秒）都會走到這裡：最多 5 秒一行
      if (::nvenc_ff_ramp::held_log_due(::nvenc_ff_ramp::since_ms(session->video.abrRampHeldLogAt, abrNow))) {
        session->video.abrRampHeldLogAt = abrNow;
        BOOST_LOG(info) << "[VIPLE-ABR] linux nvenc: ramp held at " << applied << " kbps (target " << target << ", last bitrate event "
                        << sinceRateEventMs << " ms ago; sent once the target reaches " << (long long) applied * ::nvenc_ff_ramp::k_big_step_num / ::nvenc_ff_ramp::k_big_step_den
                        << " kbps or " << ::nvenc_ff_ramp::k_settle_ms << " ms after the last event, src=" << src << ')';
      }
    }
    if (applyWanted && !rampHeld) {
      session->video.adaptiveBitrateKbps.store(target);

      auto bitrateEvents = session->mail->event<int>(mail::bitrate_change);
      bitrateEvents->raise(target);
      abr_mark_bitrate_event(session, abrNow);

      if (session->vr && session->video.vrAbrFast) {
        // 舊 AIMD 或上限把碼率降下來也要帶時刻，分步後 5 秒內的降碼才封鎖得準
        session->video.vrAbrFast->set_applied_kbps(target, abrNow);
        const char *act = (target < applied) ? "cut" : (target > applied ? "ramp" : "hold");
        // 每套用一步只印這一行：以前同一步另有 [VIPLE-ABR] Bitrate 與 NvEnc 各一行，回升時每分鐘多一兩百行。
        // 到 state= 為止的欄位照舊（分析腳本比對行首）；後面是原本 Bitrate 行的內容。by＝這一步誰決定的：
        // fast＝控制器；aimd＝舊 AIMD、斷訊拉回或上限移動
        // §VR-ABR-CUT-REASON（2026-12-06，2.0.444 C1b）：by=aimd 時 reason 以前照印控制器上一次的理由，斷訊級丟包的砍半被標成
        // `cut reason=ramp-clean`。現在：控制器或斷訊拉回（on_outage_restored 會設理由）照舊；舊 AIMD 自己降的印 aimd-outage-loss／
        // aimd-loss／aimd-rtt；只是上限移動印 cap；都不是才印 aimd
        const bool byFast = fastBitrateChanged && !vrRestoredNow;
        const char *why = (byFast || vrRestoredNow) ? session->video.vrAbrFast->last_reason() :
                          (aimdReason && target < applied) ? aimdReason :
                          vrCapMoved                       ? "cap" :
                                                             "aimd";
        BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] " << act
                        << " reason=" << why
                        << " from=" << applied << " to=" << target
                        << " state=" << session->video.vrAbrFast->state_str()
                        // 控制器回升的那一輪被斷訊拉回蓋過（§VR-ABR-RESTORE-RAMP）時照舊印 aimd：斷訊拉回一向是 by=aimd
                        << " by=" << (byFast ? "fast" : "aimd")
                        << " loss=" << lossCount << " staleDrops=" << staleDrops
                        << " in=" << elapsedMs << "ms src=" << src
                        // lossPct 的分母是照位元率估的影像封包數（不含 FEC），> 100 標成估計值（見下面 2D 那一行的說明）
                        << (lossPct >= 0.0f ? std::format(" lossPct={:.2f}{}", lossPct, lossPct > 100.0f ? "(est)" : "") : std::string {});
      } else {
        // 2D，以及 vr_abr_fast 關閉的 VR session
        BOOST_LOG(info) << "[VIPLE-ABR] Bitrate: " << applied << " -> " << target
          << " kbps (" << (target < applied ? "cut" : "ramp")
          << ", loss=" << lossCount << " staleDrops=" << staleDrops
          << " in " << elapsedMs << "ms, src=" << src
          // 分母是照位元率估的影像封包數（不含 FEC），斷訊時回報的缺包（含 FEC、前一段累積的）可能超過它：> 100 標成估計值
          << (lossPct >= 0.0f ? std::format(", vr lossPct={:.2f}{}", lossPct, lossPct > 100.0f ? "(est)" : "") : std::string {}) << ")";
      }
    }

    // §Q-ABR-FLOOR-ESCAPE 2026-07-02 (Fix C)：低檔困死偵測。持續 loss
    // 讓零丟包 streak 永遠湊不滿 5 輪、+5% 回升永不觸發——AIMD 對
    // 「壞路徑」無解，把訊號交給 MP-QUIC 層去換路徑。
    // 嚴格 target==floor 永不觸發（事故釘死點是 cut/hold 平衡不是
    // floor），用 35% low band；band 隨 maxBr 縮放，低碼率設定不誤觸。
    {
      using namespace std::chrono_literals;
      int lowBand = std::max(minBr, maxBr * 35 / 100);
      auto nowTp = std::chrono::steady_clock::now();
      if (target > lowBand) {
        session->video.abrLowSince = {};
        session->video.abrLowLossRounds = 0;
      } else {
        if (session->video.abrLowSince.time_since_epoch().count() == 0) {
          session->video.abrLowSince = nowTp;
          session->video.abrLowLossRounds = 0;
        }
        // §ABR-QSTALE-FEEDBACK：server 端丟棄也算持續 loss（floor-stuck
        // 偵測要涵蓋「client 無 missing 但 server 一直丟」的窄路徑情境）
        if (effectiveLoss > 0 && !deskLightLoss) {
          session->video.abrLowLossRounds++;
        }
        // AIMD ~500ms 一輪：30s 內 ≥20 輪有 loss = 確實是持續丟包，
        // 不是壅塞尾巴。每 30s 至多發一次（持續 stuck 會重複發）。
        if (nowTp - session->video.abrLowSince >= 30s &&
            session->video.abrLowLossRounds >= 20 &&
            (session->video.abrLastFloorSignal.time_since_epoch().count() == 0 ||
             nowTp - session->video.abrLastFloorSignal >= 30s)) {
          session->video.abrLastFloorSignal = nowTp;
          session->video.abrLowLossRounds = 0;
          auto lowSecs = std::chrono::duration_cast<std::chrono::seconds>(
              nowTp - session->video.abrLowSince).count();
          BOOST_LOG(warning) << "[VIPLE-ABR] floor-stuck: target=" << target
            << "kbps <= low-band " << lowBand << "kbps (floor=" << minBr
            << ") for " << lowSecs << "s with persistent loss (src=" << src
            << ") — requesting MP-QUIC path re-evaluation";
#ifdef VIPLE_MPQUIC
          if (config::stream.mpquic_enabled && quic_server::g_listener) {
            auto quicSession = quic_session_for(session,
                peer_snapshot(session, socket_e::video).address());
            if (quicSession) {
              quicSession->requestPathReevaluation();
            }
          }
#endif
        }
      }
    }
  }

  // §ABR-LOCAL：控制迴圈每輪叫一次（不靠 client 回報）。VR 或沒有多連線送出端的場次直接返回。
  // 自動碼率關著或上限還沒有時，這一場不會降：不取快照、不上鎖（這兩個值在場次生命週期內不變）。
  // 呼叫端已握 _sessions。要降時再握 abrMutex，接著呼叫 run_abr_aimd（它的呼叫者本來就要持這把鎖）。
  // 逐條連線的基準在 abr_local::local_signal_t 裡，和 abrMutex 一起更新。
  static void abr_local_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    if (session->vr) {
      return;
    }
#ifdef VIPLE_MPQUIC
    // §Q-SELF-IDR：QUIC 佇列塞住、主機自己開始丟影像 → 馬上補一張完整畫面（排進去時會清掉前面的舊影像）並重算碼率。
    // 以前等 client 收完佇列裡剩下的才發現斷了、再來要，線路突然變窄時要多停一兩秒（2026-12-25 限速實測）
    if (config::stream.mpquic_enabled && quic_server::g_listener) {
      const auto quicSession = quic_session_for(session, peer_snapshot(session, socket_e::video).address());
      if (quicSession && quicSession->takeVideoBroken()) {
        session->video.idr_events->raise(true);
        std::lock_guard<std::mutex> lk(session->video.abrMutex);
        run_abr_aimd(session, 0, 500, "queue-full");
      }
    }
#endif
    if (!session->video.autoAdjustBitrate || session->video.configuredBitrateKbps <= 0) {
      return;
    }

    // §BCAST-GUARD：影像執行緒卡在單一路徑的阻塞送出（正在卡＝看開始時刻；已經送完＝取走記下的長度）。
    // 所有 2D 場次都看（沒有多連線的也會卡在同一個 socket）；沒卡過的場次這兩個值恆為 0，行為不變
    long long stallMs = session->video.bcastStallMs.exchange(0, std::memory_order_relaxed);
    if (const long long since = session->video.bcastSendSinceUs.load(std::memory_order_relaxed); since > 0) {
      const long long nowUs = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
      if (nowUs > since) {
        const long long ongoingMs = (nowUs - since) / 1000;
        if (ongoingMs >= ::bcast_guard::k_stall.count()) {
          stallMs = std::max(stallMs, ongoingMs);
        }
      }
    }
    if (stallMs > 0) {
      std::lock_guard<std::mutex> lk(session->video.abrMutex);
      auto &v = session->video;
      v.abrPathTroubleAt = now;  // §ABR-RTT-GUARD：之後 10 秒內的 ENet RTT 可能還在消化遲到的舊 ACK
      const bool stale = v.abrClientFeedbackSeen && now >= v.abrClientFeedbackAt &&
                         now - v.abrClientFeedbackAt >= ::abr_local::k_feedback_stale;
      const auto out = v.abrLocal.note_stall(stallMs, stale, now);
      if (out.verdict == ::abr_local::verdict_e::cut) {
        v.abrLocalCutPending = true;
        v.abrLocalCutOut = out;
        if (!v.abrClientFeedbackSeen) {
          v.abrLocalFeedbackAgeMs = -1;
        } else if (now < v.abrClientFeedbackAt) {
          v.abrLocalFeedbackAgeMs = 0;
        } else {
          v.abrLocalFeedbackAgeMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - v.abrClientFeedbackAt).count();
        }
        run_abr_aimd(session, 0, 0, "local-sat");
      }
      // 這一輪已經記成飽和（cut 或冷卻中的 hold）。逐條連線的視窗下一輪再看：同一輪兩個來源不要各砍一刀
      return;
    }

    if (!session->vrLinks) {
      return;
    }
    const auto snap = session->vrLinks->video_tx_counters();

    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    auto &v = session->video;
    static_assert(::abr_local::k_max_links == ::vr::multilink::kMaxLinks,
                  "abr_local::k_max_links must match vr::multilink::kMaxLinks");
    std::array<::abr_local::link_in_t, ::abr_local::k_max_links> links {};
    const int n = std::min(snap.count, ::abr_local::k_max_links);
    for (int i = 0; i < n; ++i) {
      const auto &L = snap.links[(size_t) i];
      auto &dst = links[(size_t) i];
      dst.tx_pkts = L.tx_pkts;
      dst.drop_pkts = L.drop_pkts;
      dst.sending = L.sending;
      dst.id = L.id;
    }
    // 還沒收過任何 client 回報不算斷：開場本來就沒有回報，既有的 held 機制也不該在這時被本地訊號取代
    const bool stale = v.abrClientFeedbackSeen && now >= v.abrClientFeedbackAt &&
                       now - v.abrClientFeedbackAt >= ::abr_local::k_feedback_stale;
    const auto out = v.abrLocal.update(links, n, stale, now);
    if (out.verdict != ::abr_local::verdict_e::cut) {
      return;
    }
    v.abrLocalCutPending = true;
    v.abrLocalCutOut = out;
    if (!v.abrClientFeedbackSeen) {
      v.abrLocalFeedbackAgeMs = -1;
    } else if (now < v.abrClientFeedbackAt) {
      v.abrLocalFeedbackAgeMs = 0;
    } else {
      v.abrLocalFeedbackAgeMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - v.abrClientFeedbackAt).count();
    }
    run_abr_aimd(session, 0, 0, "local-sat");
  }

  /// §ML-PHANTOM-LOSS：2D 多連線場次裡，只是兩條連線到達順序不同造成的「缺包」不算丟包（規則在 vr_multilink_logic.h）。
  /// 回傳要採用的缺包數。VR 不走這裡：它看的是救不回的幀與比例，差的那條也會被停送。呼叫者持 abrMutex
  static int without_phantom_loss_locked(session_t *session, int lost, int sent, const char *src) {
    if (session->vr || !session->vrLinks) {
      return lost;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto q = session->vrLinks->link_quality();
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    int sending = 0;
    int best = -1;
    for (int i = 0; i < q.count; ++i) {
      const auto &l = q.links[(size_t) i];
      const int pct = session->video.phantomLocalDrop[(size_t) i].pct(l.id, l.deliv_pct, l.tx_pkts, l.drop_pkts, now_ns);
      if (l.alive && l.sending) {
        ++sending;
        best = std::max(best, pct);
      }
    }
    if (!session->video.phantomLoss.update(sending, best, lost, sent, now_ns)) {
      return lost;
    }
    if (session->video.phantomLossLog == std::chrono::steady_clock::time_point {} || now - session->video.phantomLossLog >= std::chrono::seconds(10)) {
      session->video.phantomLossLog = now;
      BOOST_LOG(info) << "[VIPLE-FEC] ignoring " << lost << " missing packets of " << sent << " (" << src
                      << "): the links deliver out of step, the best one of " << sending << " delivers " << best << '%';
    }
    return 0;
  }

  /// §PACE-2D：這一場的影像現在適不適合分散送：平面、單一 UDP、對方在區網。QUIC 與中繼通道自己節流，多連線靠補包，
  /// 外地線路維持原樣。呼叫者持 abrMutex
  static bool flat_pace_usable_locked(session_t *session) {
    return !session->vr && !session->vrLinks && session->video.flatPaceTx.single_udp.load(std::memory_order_relaxed) &&
           !peer_address_is_far(peer_snapshot(session, socket_e::video).address().to_string());
  }

  /// §PACE-2D：開關有變就通知送影像的執行緒並記一行。呼叫者持 abrMutex
  static void flat_pace_changed_locked(session_t *session, ::flat_pace::change_e change, std::chrono::steady_clock::time_point now) {
    using ::flat_pace::change_e;
    if (change == change_e::none) {
      return;
    }
    const auto &pace = session->video.flatPace;
    auto &tx = session->video.flatPaceTx;
    tx.on.store(pace.on(), std::memory_order_relaxed);
    if (change == change_e::on) {
      session->video.flatPaceLogAt = now;
      BOOST_LOG(info) << "[VIPLE-PACE-2D] on: the end of a frame was lost " << ::flat_pace::auto_t::k_on_events << " times within "
                      << ::flat_pace::auto_t::k_on_window.count() << " s (before: " << std::format("{:.1f}", pace.before_per_min())
                      << " frames/min, seen for " << pace.before_s() << " s) - spreading frames of more than " << ::flat_pace::k_free_packets
                      << " packets over up to "
                      << std::format("{:.1f}", (double) ::flat_pace::spread_us(1000, tx.fps_or(session->config.monitor.framerate)) / 1000.0)
                      << " ms, for at least " << pace.hold().count() << " s";
      return;
    }
    BOOST_LOG(info) << "[VIPLE-PACE-2D] off: "
                    << (change == change_e::off_clean ? std::format("at most one such loss in the last {} s", pace.hold().count()) :
                                                        std::string {"the video no longer goes over a single local UDP path"})
                    << " | on for " << pace.on_for_s(now) << " s, frames lost per min before=" << std::format("{:.1f}", pace.before_per_min())
                    << " on=" << std::format("{:.1f}", pace.after_per_min(now));
  }

  /// §PACE-2D：看一筆 FEC status 是不是尾段遺失。補回來的那些不算（後面的封包可能還在路上）。呼叫者持 abrMutex
  static void flat_pace_note_locked(session_t *session, const uint8_t *fec, std::chrono::steady_clock::time_point now) {
    using namespace std::chrono_literals;
    if (session->vr) {
      return;
    }
    const auto report = ::flat_pace::parse(fec);
    if (::flat_pace::classify(report) == ::flat_pace::loss_e::recovered) {
      return;
    }
    const bool congested = session->video.abrTrend.state() == ::vr::abr::trend_state_e::overuse || session->video.abrTrend.overuse_recently(now, 1500ms);
    flat_pace_changed_locked(session, session->video.flatPace.note(report, flat_pace_usable_locked(session), congested, now), now);
  }

  /// §PACE-2D：ping tick 每次叫（約 100 ms）。沒開就直接返回；開著時檢查要不要關，每 30 秒記一行。呼叫者持 abrMutex
  static void flat_pace_tick_locked(session_t *session, std::chrono::steady_clock::time_point now) {
    using namespace std::chrono_literals;
    auto &v = session->video;
    if (!v.flatPace.on()) {
      return;
    }
    const auto change = v.flatPace.tick(flat_pace_usable_locked(session), now);
    if (change != ::flat_pace::change_e::none || now - v.flatPaceLogAt >= 30s) {
      const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now - v.flatPaceLogAt).count();
      v.flatPaceLogAt = now;
      auto &tx = v.flatPaceTx;
      const auto frames = tx.frames.exchange(0, std::memory_order_relaxed);
      const auto paced = tx.paced.exchange(0, std::memory_order_relaxed);
      const auto yielded = tx.yielded.exchange(0, std::memory_order_relaxed);
      const auto sum_us = tx.sum_us.exchange(0, std::memory_order_relaxed);
      const auto max_us = tx.max_us.exchange(0, std::memory_order_relaxed);
      const auto lost = v.flatPace.take_counts();
      int applied = v.adaptiveBitrateKbps.load();
      if (applied <= 0) {
        applied = v.configuredBitrateKbps;
      }
      int fec = v.adaptiveFecPercentage.load();
      if (fec <= 0) {
        fec = config::stream.fec_percentage;
      }
      BOOST_LOG(info) << "[VIPLE-PACE-2D] " << secs << "s: frames=" << frames << " spread=" << paced << " yielded=" << yielded
                      << std::format(" send ms avg={:.1f} max={:.1f}", paced ? sum_us / 1000.0 / paced : 0.0, max_us / 1000.0)
                      << " | lost tail=" << lost.tail << " gap=" << lost.gap << " scattered=" << lost.scattered << " whole=" << lost.whole
                      << std::format(" | per min before={:.1f} on={:.1f}", v.flatPace.before_per_min(), v.flatPace.after_per_min(now))
                      << " | bitrate=" << applied << " ceiling=" << v.flatPace.ceiling_kbps(v.configuredBitrateKbps, now) << " kbps fec=" << fec << '%';
    }
    flat_pace_changed_locked(session, change, now);
  }

  // §A1-QUIC-TICK-FIX (review batch 2)：零丟包 AIMD tick 共用實作。
  // 原 §ABR-RAMP-TICK v1.5.218 只掛在 ENet 的 IDX_PERIODIC_PING——
  // QUIC-only（ENet 斷線）期間 client 的 periodic ping 改走 QUIC
  // stream #0（0x50，~100ms 一次；見 ControlStream.c lossStatsThreadFunc），
  // server 端收不到任何零丟包輪 → AIMD cut 後永不回升。抽成共用，
  // ENet / QUIC 兩個 ping 入口都呼叫。
  //
  // 執行緒不限（ENet=controlBroadcastThread、QUIC=picoquic ioLoop），
  // 內部以 video.abrMutex 序列化（§S11-ABR-LOCK-FIX）；呼叫者不可持鎖。
  void abr_zero_loss_tick(session_t *session) {
    using namespace std::chrono_literals;
    std::lock_guard<std::mutex> lk(session->video.abrMutex);
    auto now = std::chrono::steady_clock::now();
    flat_pace_tick_locked(session, now);  // §PACE-2D
    // 距上次 FEC status > 600ms = 上個窗口零 missing；自身節流 500ms
    // 一輪，與 FEC 路徑步調一致（+5% max / 2.5s）。丟包期間 FEC status
    // 持續刷新 lastFecStatusTime → tick 自動讓位，不與 cut 路徑打架。
    if (now - session->video.lastFecStatusTime > 600ms &&
        now - session->video.lastAbrPingTick >= 500ms) {
      session->video.lastAbrPingTick = now;
      // §FEC-WINDOW-RESET (ultrareview #7)：安靜期也要推進 FEC 窗起點。以前只有 FEC status
      // handler 會重設 fecAccumStart，安靜幾分鐘後第一個真的 loss burst 的 elapsed 橫跨整段
      // 安靜期 → lossPerSec 被稀釋到近 0（桌面 hold 不降、VR 判 <1% 忽略），反應晚一個窗。
      session->video.fecAccumStart = now;
      // 排掉丟包尾巴殘留的 accum（最後一批 status 進來時 elapsed<500ms
      // 沒觸發排空），避免滯留污染下次計算；通常為 0。
      int residual = session->video.fecLossAccum.exchange(0);
      session->video.fecFrameAccum.exchange(0);
      // §FRZ-GAP-CLAMP：residual 同樣以同期實發 shard 數為上限。
      // 只在 residual>0 時 exchange——零丟包的 ping-tick（常態）不切碎
      // clamp 的基準視窗，讓安靜期後第一個真實 loss burst 對上的是完整
      // 累積窗（review：無條件 exchange 會把剛好跨窗的 burst clamp 到
      // 近 0）。防溢位：counter 超過 1M（≈45 分鐘無 flush）強制排空。
      if (residual > 0) {
        int sentWindow = session->video.videoShardsSentAccum.exchange(0);
        if (residual > sentWindow) residual = sentWindow;
        residual = without_phantom_loss_locked(session, residual, sentWindow, "ping-tick-residual");  // §ML-PHANTOM-LOSS
      } else if (session->video.videoShardsSentAccum.load(std::memory_order_relaxed) > 1000000) {
        session->video.videoShardsSentAccum.exchange(0);
      }
      if (session->vr) {
        vr_fec_decay_locked(session, now);  // §VR-FEC-LOSS
      } else if (session->video.flatPace.settle(residual) > 0) {
        // 2D：丟包尾巴只延後回降；升不升由 FEC status 那條路徑的完整視窗決定。
        // §PACE-2D：分散送出開著時不算純尾段的缺包（FEC 補不回來）；沒開時 settle 原樣傳回 residual
        session->video.lastLossTime = now;
        session->video.zeroLossStreak = 0;
      } else {
        // 2D：client 沒有缺包時不送 FEC status，回降只能靠這裡的零缺包輪
        session->video.zeroLossStreak++;
        desktop_fec_decay_locked(session, now);
      }
      run_abr_aimd(session, residual, 500,
                   residual > 0 ? "ping-tick-residual" : "ping-tick");
    }
  }

  // §FEC-STATUS-ONE (ultrareview #7)：ENet SS_FRAME_FEC 與 QUIC 0x55 兩個 handler 共用的
  // 「累積 → 500 ms 排空 → §FRZ-GAP-CLAMP → 自適應 FEC → run_abr_aimd」。以前兩份各 ~60 行，
  // 已經漂移（QUIC 那份少了 FEC 降回的 log），每個修正都得改兩次。呼叫者需持有 video.abrMutex。
  // fec 指向 SS_FRAME_FEC_STATUS（大端），lost＝missingPacketsBeforeHighestReceived。
  void on_fec_status_locked(session_t *session, const uint8_t *fec, int lost, const char *src) {
    vr_note_fec_status_locked(session, fec);  // §VR-REPAIR-RTT（量測）：只記帳，下面的調整不看它
    session->video.fecLossAccum.fetch_add(lost);
    session->video.fecFrameAccum.fetch_add(1);

    auto now = std::chrono::steady_clock::now();
    session->video.lastFecStatusTime = now;  // §ABR-RAMP-TICK：ping tick 讓位依據
    flat_pace_note_locked(session, fec, now);  // §PACE-2D
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      now - session->video.fecAccumStart).count();

    // Run AIMD every ~500ms worth of accumulated frames
    if (elapsed >= 500) {
      int count = session->video.fecLossAccum.exchange(0);
      int frames = session->video.fecFrameAccum.exchange(0);
      int sentWindow = session->video.videoShardsSentAccum.exchange(0);
      session->video.fecAccumStart = now;

      (void)frames;  // available for future per-frame-loss-rate computation

      // §FRZ-GAP-CLAMP：client 回報的 missing 不可能超過同期實發量
      //（synthetic gap status 在 client 佇列重置後會虛報數萬）。
      if (count > sentWindow) {
        static int clampLogCount = 0;
        if (clampLogCount++ < 20) {
          BOOST_LOG(info) << "[VIPLE-FEC] §FRZ-GAP-CLAMP (" << src << "): reported missing "
            << count << " > shards sent " << sentWindow
            << " this window — clamped";
        }
        count = sentWindow;
      }
      count = without_phantom_loss_locked(session, count, sentWindow, src);  // §ML-PHANTOM-LOSS

      // Feed the same AIMD algorithm as IDX_LOSS_STATS handler
      auto currentFec = session->video.adaptiveFecPercentage.load();
      if (currentFec == 0) currentFec = config::stream.fec_percentage;

      // §VR-ABR-RATIO：VR session 丟包比例 < 1% 時不加 FEC（當成零丟包，讓 FEC 能降回基準）
      const float vrLossPct = vr_abr_loss_pct(session, count, elapsed);
      const bool lossSignificant = count > 0 && !(vrLossPct >= 0.0f && vrLossPct < kVrAbrIgnorePct);
      // §PACE-2D：分散送出開著時扣掉純尾段的缺包——保護封包排在最後、一起掉，加 FEC 只會讓這一張更長。沒開（與 VR）時就是 count
      const int fecLost = session->vr ? count : session->video.flatPace.settle(count);
      if (lossSignificant && session->vr) {
        vr_fec_hold_locked(session, now);  // §VR-FEC-LOSS：VR 的 FEC 只跟著 LOSS 升，這裡只延後回降
        if (vr_fec_wan_locked(session)) {
          vr_fec_decay_locked(session, now);  // §VR-FEC-WAN：外地線路不看缺包比例
        }
      } else if (lossSignificant && fecLost > 0) {
        int newFec = desktop_fec::raised(currentFec, config::stream.fec_percentage);
        if (newFec != currentFec) {
          session->video.adaptiveFecPercentage.store(newFec);
          BOOST_LOG(info) << "[VIPLE-FEC] FEC status (" << src << "): " << count << " lost in " << elapsed
            << "ms, FEC: " << currentFec << "% -> " << newFec << "%";
        }
        session->video.lastLossTime = now;
        session->video.zeroLossStreak = 0;
      } else if (session->vr) {
        session->video.zeroLossStreak++;
        vr_fec_decay_locked(session, now);  // §VR-FEC-LOSS：30 s 沒有救不回的幀才開始降
      } else {
        session->video.zeroLossStreak++;
        desktop_fec_decay_locked(session, now);  // 和 ping tick 共用同一條回降規則
      }

      // AIMD bitrate adjustment — 共用 §ABR-RAMP 邏輯
      run_abr_aimd(session, count, elapsed, src);
    }
    // §VR-ABR-WAN-DROP：外地線路剛看出容量掉了，馬上降，不等這 500 ms 滿（區網恆為 false）
    if (session->video.vrAbrFast && session->video.vrAbrFast->remote_cut_pending()) {
      run_abr_aimd(session, 0, 0, "fast-loss");
    }
  }

  /// §INPUT-GAP／§LAT-2D：每個 client 輸入封包到達時呼叫（control 執行緒）。加密與未加密兩條路都要呼叫——
  /// 2026-11-05 發現現在的 client 都走加密路徑、直接 input::passthrough，原本只放在 IDX_INPUT_DATA handler 的診斷從沒跑到
  static void note_input_arrival() {
    using clock = std::chrono::steady_clock;
    // §REVIEW-1215 H2：ENet 控制執行緒與 QUIC IO 執行緒（flow 0x04 的加密輸入）都會進來，兩邊沒有共同的鎖；
    // 下面的 static（含 vector）要自己保護，否則同時從兩條路送輸入會弄壞 heap。只是診斷統計，鎖很短。
    static std::mutex s_mu;
    std::lock_guard<std::mutex> s_lk(s_mu);
    static clock::time_point s_lastArrival {};
    static clock::time_point s_winStart {};
    static uint32_t s_winCount = 0, s_prevRate = 0;
    auto now = clock::now();
    if (s_lastArrival != clock::time_point {}) {
      auto gapMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - s_lastArrival).count();
      uint32_t before = std::max(s_prevRate, s_winCount);
      if (gapMs > 150 && before >= 30) {
        // §LOG-TRIM：使用者自己停手也會進來，密集時 10 秒最多一行；略過的次數與最大值寫在下一行
        static clock::time_point s_gapLogAt {};
        static uint32_t s_gapSkipped = 0;
        static long long s_gapSkippedMax = 0;
        if (s_gapLogAt == clock::time_point {} || now - s_gapLogAt >= std::chrono::seconds(10)) {
          BOOST_LOG(info) << "[VIPLE-INPUT-GAP] " << gapMs << " ms since last input packet (rate before gap "
                          << before << "/s) skipped=" << s_gapSkipped << " skippedMax=" << s_gapSkippedMax;
          s_gapLogAt = now;
          s_gapSkipped = 0;
          s_gapSkippedMax = 0;
        } else {
          ++s_gapSkipped;
          s_gapSkippedMax = std::max(s_gapSkippedMax, static_cast<long long>(gapMs));
        }
      }
    }
    if (s_winStart == clock::time_point {} || now - s_winStart >= std::chrono::seconds(1)) {
      s_prevRate = s_winCount;
      s_winCount = 0;
      s_winStart = now;
    }
    s_winCount++;
    // §LAT-2D（2026-11-05）：每 10 秒印一次輸入封包到達間隔的 p50／p95／max（client 帶 --input-test 時是固定 4 ms 節奏，
    // 間隔拉長＝輸入在路上被卡住；平常的真實輸入不規則，看 max 就好）
    {
      static std::vector<float> s_gaps;
      static clock::time_point s_gapWin {};
      if (s_lastArrival != clock::time_point {} && s_gaps.size() < 8192 && now - s_lastArrival < std::chrono::seconds(5)) {  // 超過 5 s＝換場或閒置，不算
        s_gaps.push_back(std::chrono::duration<float, std::milli>(now - s_lastArrival).count());
      }
      if (s_gapWin == clock::time_point {}) {
        s_gapWin = now;
      } else if (now - s_gapWin >= std::chrono::seconds(10)) {
        if (!s_gaps.empty()) {
          std::sort(s_gaps.begin(), s_gaps.end());
          const auto at = [&](double q) { return s_gaps[std::min(s_gaps.size() - 1, (std::size_t) (q * (double) (s_gaps.size() - 1) + 0.5))]; };
          const std::size_t over20 = (std::size_t) (s_gaps.end() - std::upper_bound(s_gaps.begin(), s_gaps.end(), 20.0f));
          BOOST_LOG(info) << "[VIPLE-INPUT10] packets=" << s_gaps.size() << " gap p50/p95/p99/max="
                          << std::format("{:.1f}/{:.1f}/{:.1f}/{:.1f}", at(0.5), at(0.95), at(0.99), s_gaps.back()) << " ms over20ms=" << over20;
        }
        s_gaps.clear();
        s_gapWin = now;
      }
    }
    s_lastArrival = now;
  }

  // §Q-DUP-INPUT：把一則已認證的輸入交給 input 佇列（跟原本 IDX_INPUT_DATA 分支同一件事：
  // 拿掉 4 bytes 內層標頭之後 passthrough 本體（含補零與佇列上限））
  static void dup_input_dispatch(session_t *session, std::uint16_t type, std::vector<std::uint8_t> plaintext, bool via_quic) {
    static std::atomic<bool> inputDecryptOkLogged {false};
    if (!inputDecryptOkLogged.exchange(true)) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-INPUT-DIAG: first input "
                      << "decrypt OK (type=0x"
                      << util::hex(type).to_string_view()
                      << ", plaintext_len=" << plaintext.size() << ")";
    }
    plaintext.erase(std::begin(plaintext), std::begin(plaintext) + 4);
    note_input_arrival();  // §LAT-2D
    input::passthrough(session->input, std::move(plaintext), via_quic);
  }

  // §Q-DUP-INPUT：控制迴圈每輪呼叫——逾時放行還在等的輸入、每 10 秒一行彙總。
  // 回傳 true 表示還有緩衝中的輸入（呼叫端把迴圈逾時縮短，才不會等一整個 150ms）。
  static bool dup_input_tick(session_t *session, std::chrono::steady_clock::time_point now) {
    if (!session->config.quicDupInput) {
      return false;
    }
    bool pending_after = false;
    {
      std::lock_guard<std::mutex> lk(session->control.dupInputMutex);
      if (!session->control.dupInputOnLogged) {
        session->control.dupInputOnLogged = true;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP-INPUT: on";
      }
      const auto now_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
      for (auto rel_seq : session->control.dupInputFilter.poll(now_us)) {
        auto it = session->control.dupInputPending.find(rel_seq);
        if (it == session->control.dupInputPending.end()) {
          continue;
        }
        auto item = std::move(it->second);
        session->control.dupInputPending.erase(it);
        dup_input_dispatch(session, static_cast<std::uint16_t>(packetTypes[IDX_INPUT_DATA]),
                           std::move(item.plaintext), item.via_quic);
      }
      pending_after = session->control.dupInputFilter.has_buffered();
      if (session->control.dupInputLogAt.time_since_epoch().count() == 0) {
        session->control.dupInputLogAt = now;
      } else if (now - session->control.dupInputLogAt >= std::chrono::seconds(10)) {
        session->control.dupInputLogAt = now;
        auto c = session->control.dupInputFilter.take_counters();
        if (c.quic_first + c.enet_first + c.dup_drop + c.timeout_release + c.stale_drop > 0) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP-INPUT 10s: quicFirst=" << c.quic_first
                          << " enetFirst=" << c.enet_first << " dupDrop=" << c.dup_drop
                          << " staleDrop=" << c.stale_drop << " timeoutRelease=" << c.timeout_release;
        }
      }
    }
    return pending_after;
  }

  // §STREAM-MENU：見 controlBroadcastThread 裡的 notify_graceful_termination_now
  static std::atomic<bool> g_graceful_notify_req {false};

  void request_graceful_termination_notice() {
    g_graceful_notify_req.store(true, std::memory_order_release);
  }

  /// §CTRL-BYE：處理從替代控制通道（QUIC 控制備援或 VR／平面多連線）收到的正常離開訊息（0x5513）。
  /// 呼叫端須傳入這條訊息是否已通過加密／認證；通過檢查且場次仍在 RUNNING 時立即收場。
  static void handle_client_bye_message(session_t *session, const std::string_view &payload, bool encrypted_and_auth, const char *via) {
    if (!::bcast_guard::is_client_bye_msg(encrypted_and_auth, payload.data(), payload.size())) {
      return;
    }
    if (session->state.load(std::memory_order_acquire) != session::state_e::RUNNING) {
      return;
    }
    BOOST_LOG(info) << "[VIPLE-CTRL-BYE] client ended the session - closing now (via "sv << via << ')';
    session::stop(*session);
  }

  void controlBroadcastThread(control_server_t *server) {
    server->map(packetTypes[IDX_PERIODIC_PING], [](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_PERIODIC_PING]"sv;

      // §ABR-RAMP-TICK v1.5.218：client 的 reportFinalFrameFecStatus 只在
      // frame 有 missing/丟棄/FEC 異常時才送 SS_FRAME_FEC status——零丟包
      // 期間 server 收不到任何 loss feedback，AIMD 的零丟包 streak 永不
      // 累積，bitrate 降速後結構上不可能回升（驗測實證：190 秒零丟包期
      // 零 FEC status；cut 到 2548 後 75 秒無 ramp）。
      //
      // 修法：借 client 每 100ms 的 periodic ping 當零丟包 tick。距上次
      // FEC 排空（fecAccumStart）> 600ms 代表上個窗口無 missing → 餵
      // count=0 給 AIMD。自身節流到 500ms 一輪，與 FEC 路徑步調一致
      // （+5% max / 2.5s）。丟包期間 FEC status 持續刷新 fecAccumStart
      // （間隔 ≤500ms），tick 自動讓位，不會與 cut 路徑打架。
      //
      // §A1-QUIC-TICK-FIX (review batch 2)：抽成共用函式，QUIC 0x50 ping
      // 入口也呼叫；邏輯不變，詳見 abr_zero_loss_tick。
      //
      // §ABR-DELAY 2026-08-27：RTT 取樣**只掛在這裡**。ENet peer 由本
      // 執行緒（controlBroadcastThread）管理，斷線後指標失效——QUIC 的
      // 0x50 ping 入口在 picoquic ioLoop 跑，不能碰 peer。這也是為什麼
      // 取樣與判定要分離：這裡存值，run_abr_aimd 只讀已存的數字。
      // §REVIEW-1207：QUIC flow 0x04 的後備路徑也會把解密後的 PERIODIC_PING 派到這裡，但那是在 picoquic 的
      // IO 執行緒上——不能碰 ENet peer（abr_sample_rtt 讀 control.peer）。那條路徑只做零丟包 tick。
      if (!t_ctrl_via_quic) {
        std::lock_guard<std::mutex> lk(session->video.abrMutex);
        abr_sample_rtt(session);
        // §M1b S1-12：VR session 的時鐘對映以 ENet 基線當 QUIC rtt_min 的後備（很小的值當 0，在
        // clk::select_rtt() 裡做）；還沒取樣過發布 -1。一般 session 沒有 vr，不受影響。
        if (session->vr) {
          session->vr->set_rtt_enet_ms(session->video.abrRttSampled ? (int64_t) abr_rtt_baseline(session) : -1);
        }
        if (session->video.vrAbrFast && session->video.abrRttSampled) {
          session->video.vrAbrFast->on_rtt((int) session->video.abrRttLastMs, std::chrono::steady_clock::now());
        }
      }
      if (t_ctrl_via_quic && session->config.quicDupInput) {
        session->control.dupPingPending.store(true, std::memory_order_release);
      }
      abr_zero_loss_tick(session);
    });

    server->map(packetTypes[IDX_START_A], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_A]"sv;
    });

    server->map(packetTypes[IDX_START_B], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_B]"sv;
    });

    // §CTRL-BYE：ENet 控制連線不可用時，client 改走 QUIC 控制備援（flow 0x04）送來的正常離開訊息。
    // 僅接受加密控制串流（controlProtocolType == 13 時 control_server_t::call 必先經 IDX_ENCRYPTED 解密驗證與防重放）。
    server->map(::bcast_guard::VIPLE_CTRL_BYE_PTYPE, [](session_t *session, const std::string_view &payload) {
      const bool encrypted_and_auth = (session->config.controlProtocolType == 13);
      handle_client_bye_message(session, payload, encrypted_and_auth, t_ctrl_via_quic ? "quic" : "enet");
    });

    server->map(packetTypes[IDX_LOSS_STATS], [&](session_t *session, const std::string_view &payload) {
      if (payload.size() < 4 * sizeof(int32_t)) {
        BOOST_LOG(warning) << "Invalid IDX_LOSS_STATS payload size: "sv << payload.size();
        return;
      }
      int32_t *stats = (int32_t *) payload.data();
      auto count = stats[0];
      std::chrono::milliseconds t {stats[1]};

      auto lastGoodFrame = stats[3];

      BOOST_LOG(verbose)
        << "type [IDX_LOSS_STATS]"sv << std::endl
        << "---begin stats---" << std::endl
        << "loss count since last report [" << count << ']' << std::endl
        << "time in milli since last report [" << t.count() << ']' << std::endl
        << "last good frame [" << lastGoodFrame << ']' << std::endl
        << "---end stats---";

      // §S11-ABR-LOCK-FIX (review batch 2)：FEC / AIMD 狀態統一上鎖
      //（與 QUIC recv handler 的 quic-fec 路徑、ping-tick 互斥）。
      std::lock_guard<std::mutex> lk(session->video.abrMutex);

      // VipleStream: Adaptive FEC — adjust based on loss reports
      auto now = std::chrono::steady_clock::now();
      int currentFec = session->video.adaptiveFecPercentage.load();
      if (currentFec == 0) currentFec = config::stream.fec_percentage;

      if (count > 0) {
        int newFec = std::min(currentFec + 10, 50);
        if (newFec != currentFec) {
          session->video.adaptiveFecPercentage.store(newFec);
          BOOST_LOG(info) << "[VIPLE-FEC] Loss detected (" << count
            << " packets), FEC: " << currentFec << "% -> " << newFec << "%";
        }
        session->video.lastLossTime = now;
        session->video.zeroLossStreak = 0;
      } else {
        session->video.zeroLossStreak++;
        auto sinceLastLoss = std::chrono::duration_cast<std::chrono::seconds>(now - session->video.lastLossTime).count();
        if (sinceLastLoss > 5 && session->video.zeroLossStreak >= 3) {
          int baseFec = config::stream.fec_percentage;
          int newFec = std::max(currentFec - 5, baseFec);
          if (newFec != currentFec) {
            session->video.adaptiveFecPercentage.store(newFec);
            BOOST_LOG(info) << "[VIPLE-FEC] No loss for " << sinceLastLoss
              << "s, FEC: " << currentFec << "% -> " << newFec << "%";
          }
        }
      }

      // VipleStream: Adaptive Bitrate (AIMD) — 共用 §ABR-RAMP 邏輯
      run_abr_aimd(session, count, t.count(), "loss-stats");
    });

    server->map(packetTypes[IDX_REQUEST_IDR_FRAME], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_REQUEST_IDR_FRAME]"sv;

      note_client_recovery_ask(session);
      abr_on_idr_request(session, "enet");  // §P2：壅塞中的 IDR 請求先降碼，下面那張 IDR 用降過的碼率編
      session->video.idr_events->raise(true);
    });

    // VipleStream: dynamic FPS change from client (FRUC toggle)
    server->map(packetTypes[IDX_FPS_CHANGE], [&](session_t *session, const std::string_view &payload) {
      if (payload.size() < sizeof(uint32_t)) {
        BOOST_LOG(warning) << "[VIPLE-FPS] Invalid FPS change payload size"sv;
        return;
      }

      auto newFps = util::endian::little(*(uint32_t *) payload.data());
      BOOST_LOG(info) << "[VIPLE-FPS] Client requested FPS change to " << newFps;

      if (newFps < 10 || newFps > 360) {
        BOOST_LOG(warning) << "[VIPLE-FPS] FPS value out of range, ignoring"sv;
        return;
      }

      // §FPS-CHANGE：用場次持有的 event，編碼執行緒還沒起來也留得住（最後一個值為準）
      session->video.fps_events->raise(static_cast<int>(newFps));
      const int fps_before = session->video.flatPaceTx.fps.exchange(static_cast<int>(newFps), std::memory_order_relaxed);  // §PACE-2D

      // Request IDR frame for clean transition at new framerate
      // 張數沒變就不送：桌面靜止時 client 收到的張數少，會重複要求同一個張數，每次都換來一張糊的完整畫面
      if (fps_before != static_cast<int>(newFps)) {
        session->video.idr_events->raise(true);
      }
    });

    // §VIEW-PHASE：client 每約 1 秒回報 pacer 等垂直同步的 p05／p50（0x5515，格式在
    // view_phase_policy.h）。只有協商成功的場次才收；解析失敗就丟掉，串流行為不變。
    // 舊 client 不送這一則；舊 host 的 map 沒有這型別，收到也只會略過。
    server->map(view_phase::kPtype, [&](session_t *session, const std::string_view &payload) {
      if (!session->config.viewPhase) {
        return;
      }
      view_phase::report_t report;
      if (!view_phase::parse_report((const std::uint8_t *) payload.data(), payload.size(), report)) {
        static std::atomic<int64_t> last_bad_log_ms {0};
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        auto last = last_bad_log_ms.load(std::memory_order_relaxed);
        if (now_ms - last >= 10000 && last_bad_log_ms.compare_exchange_strong(last, now_ms)) {
          BOOST_LOG(warning) << "[VIPLE-VIEW-PHASE] invalid report payload size=" << payload.size() << " (dropping; future bad reports suppressed for 10 s)";
        }
        return;
      }
      session->video.view_phase_events->raise(report);
    });

    // §CLIENT-CURSOR：觀看端告訴主機影像裡要不要畫游標（0x5517，格式在 client_cursor.h）。
    // 只有協商成功的場次才收；解析失敗丟掉。旗標本身是原子旗標，任何執行緒呼叫都安全（本 handler 可能在 QUIC IO 執行緒）；
    // 是否真的不畫還要看當下狀態與場次數，由 client_cursor_refresh_suppress 每圈再確認一次。
    server->map(client_cursor::kC2sPtype, [&](session_t *session, const std::string_view &payload) {
      if (!session->config.clientCursor) {
        return;
      }
      bool no_draw = false;
      if (!client_cursor::parse_draw((const std::uint8_t *) payload.data(), payload.size(), no_draw)) {
        static std::atomic<int64_t> last_bad_log_ms {0};
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        auto last = last_bad_log_ms.load(std::memory_order_relaxed);
        if (now_ms - last >= 10000 && last_bad_log_ms.compare_exchange_strong(last, now_ms)) {
          BOOST_LOG(warning) << "[VIPLE-CLIENT-CURSOR] invalid draw request payload size=" << payload.size() << " (dropping; future bad reports suppressed for 10 s)";
        }
        return;
      }
      session->control.client_cursor_no_draw.store(no_draw, std::memory_order_relaxed);
      client_cursor_refresh_suppress(session, static_cast<client_cursor::state_e>(session->control.client_cursor_effective.load(std::memory_order_relaxed)));
    });

    // VipleStream §ABR: handle per-frame FEC status from Sunshine-protocol clients.
    // The client sends these instead of legacy 0x0201 loss stats when usePeriodicPing
    // is true (always true for Sunshine). Accumulate loss counts and run AIMD
    // periodically rather than per-frame to avoid thrashing.
    server->map(SS_FRAME_FEC_PTYPE_VALUE, [&](session_t *session, const std::string_view &payload) {
      // SS_FRAME_FEC_STATUS layout (big-endian, 21 bytes):
      //  0: frameIndex (u32)
      //  4: highestReceivedSequenceNumber (u16)
      //  6: nextContiguousSequenceNumber (u16)
      //  8: missingPacketsBeforeHighestReceived (u16)
      // 10: totalDataPackets (u16)
      // 12: totalParityPackets (u16)
      // 14: receivedDataPackets (u16)
      // 16: receivedParityPackets (u16)
      // 18: fecPercentage (u8), multiFecBlockIndex (u8), multiFecBlockCount (u8)
      if (payload.size() < 18) return;

      auto *fec = reinterpret_cast<const uint8_t *>(payload.data());
      uint16_t missing = (uint16_t(fec[8]) << 8) | fec[9];

      // Use missingPacketsBeforeHighestReceived as loss signal.
      // Even when FEC repairs them, missing packets indicate congestion.
      int lost = missing;

      // §S11-ABR-LOCK-FIX (review batch 2)：FEC / AIMD 狀態統一上鎖
      //（lastFecStatusTime 寫入、500ms 排空、FEC 調整、run_abr_aimd
      // 全在鎖內，與 QUIC quic-fec 路徑、ping-tick 互斥）。
      std::lock_guard<std::mutex> lk(session->video.abrMutex);
      on_fec_status_locked(session, fec, lost, "enet-fec");  // §FEC-STATUS-ONE
    });

    // VipleStream 2.0 §VR（M1a）：0x5506 TRACKING。照 SS_FRAME_FEC_PTYPE 的方式直接用常數
    // 註冊，不進 packetTypes／IDX 表（不變式 3）。handler 也會在 picoquic IO 執行緒上被呼叫
    // （QUIC flow 0x04 → IDX_ENCRYPTED → reinject，此時持有 §F3 閘門 mtx）：只碰
    // session_state_t 自己的鎖與 atomic、以及 bridge 的 tracking writer mutex（M1b K26），
    // 絕不碰 quic_f3_mutex，也不碰 ENet peer（scout F §2.2）。
    server->map(VIPLE_VR_PTYPE_TRACKING, [](session_t *session, const std::string_view &payload) {
      // §M1b S1-12：到達時間一進來就取（任何解析與鎖之前），時基 = platf::vr_clock_ticks()（Windows = QPC）
      const int64_t arrival = platf::vr_clock_ticks();
      auto vr_state = session->vr;
      if (!vr_state) {
        vr_drop_non_vr(session, VIPLE_VR_PTYPE_TRACKING);
        return;
      }
      // §VR-MULTILINK：同一個樣本也可能已經從某條連線送到（那時這一份不是最新，只計數）
      if (vr_handle_tracking(*vr_state, payload, t_ctrl_via_quic, arrival) && session->vrLinks) {
        session->vrLinks->note_enet_tracking_first();
      }
    });

    // VipleStream 2.0 §VR（M1a）：0x5507 VR_C2S（TLV 容器：u8 subtype, u8 len, payload[len]）
    server->map(VIPLE_VR_PTYPE_C2S, [](session_t *session, const std::string_view &payload) {
      auto vr_state = session->vr;
      if (!vr_state) {
        // §HOTSPOT-FLAT：平面場次只認 HOTSPOT_INFO，其餘照舊丟掉
        const auto *fp = (const std::uint8_t *) payload.data();
        const std::size_t fsize = payload.size();
        bool handled = false;
        for (std::size_t foff = 0; foff + 2 <= fsize;) {
          const std::uint8_t ftype = fp[foff];
          const std::uint8_t flen = fp[foff + 1];
          if (foff + 2 + flen > fsize) {
            break;
          }
          if (ftype == VIPLE_VR_C2S_HOTSPOT_INFO && flen >= sizeof(VIPLE_VR_TLV_HOTSPOT_INFO)) {
            vr_hotspot_info_received(session, fp + foff + 2);
            handled = true;
          } else if (ftype == VIPLE_VR_C2S_HOTSPOT_STATE && flen >= sizeof(VIPLE_VR_TLV_HOTSPOT_STATE)) {
            vr_hotspot_state_received(session, fp + foff + 2);  // §HOTSPOT-ADAPT
            handled = true;
          } else if (ftype == VIPLE_VR_C2S_LINK_HELLO && session->flatMl && session->vrLinks) {
            // §FLAT-ML：和 VR 分支同一套處理（只在 control 執行緒；從 QUIC 轉進來的不理）
            handled = true;
            std::vector<::vr::multilink::hello_link_t> hello;
            if (!t_ctrl_via_quic && ::vr::multilink::parse_hello(fp + foff + 2, flen, hello)) {
              std::array<uint8_t, 4> primary {};
              if (const auto addr = peer_snapshot(session, socket_e::video).address(); addr.is_v4()) {
                primary = addr.to_v4().to_bytes();
              } else if (addr.is_v6() && addr.to_v6().is_v4_mapped()) {
                primary = boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, addr.to_v6()).to_bytes();
              }
              ::vr::s2c_msg_t msg;
              const auto ready = session->vrLinks->on_hello(hello, primary);
              msg.tlv = ::vr::multilink::format_ready_tlv(ready, session->vrLinks->features());
              msg.reliable = true;
              if (send_vr_s2c(session, msg)) {
                BOOST_LOG(warning) << "[VIPLE-VR-LINK] could not send LINK_READY"sv;
              }
            } else {
              BOOST_LOG(warning) << "[VIPLE-VR-LINK] malformed LINK_HELLO ignored (len=" << (int) flen << ")";
            }
          }
          foff += 2 + flen;
        }
        if (!handled) {
          vr_drop_non_vr(session, VIPLE_VR_PTYPE_C2S);
        }
        return;
      }

      const auto *p = (const std::uint8_t *) payload.data();
      const std::size_t size = payload.size();
      // 開發用故障注入（c: 規則）：ENet 上的即時訊息在這段期間收不到
      const bool enet_fault = !t_ctrl_via_quic && session->vrLinks && session->vrLinks->fault_ctrl_blocked();
      std::size_t off = 0;
      while (off + 2 <= size) {
        const std::uint8_t type = p[off];
        const std::uint8_t len = p[off + 1];
        if (off + 2 + len > size) {
          // len 超出剩餘長度：丟棄其餘部分
          vr_state->count_c2s_truncated();
          break;
        }

        const std::uint8_t *body = p + off + 2;
        if (enet_fault && (type == VIPLE_VR_C2S_LOSS || type == VIPLE_VR_C2S_LATCH)) {
          off += 2 + len;
          continue;
        }
        if (type == VIPLE_VR_C2S_LOSS) {
          if (len >= sizeof(VIPLE_VR_TLV_LOSS)) {
            VIPLE_VR_TLV_LOSS loss;
            std::memcpy(&loss, body, sizeof(loss));
            vr_handle_loss(session, *vr_state, loss);
          } else {
            vr_state->count_c2s(type);
          }
        } else if (type == VIPLE_VR_C2S_LINK_HELLO) {
          // §VR-MULTILINK：client 宣告它的連線（每張網卡一條）。只在 control 執行緒處理（要回 reliable 的 LINK_READY）；
          // 沒協商多連線、或訊息是從 QUIC 轉進來的，都忽略。
          vr_state->count_c2s(type);
          std::vector<::vr::multilink::hello_link_t> hello;
          if (session->vrLinks && !t_ctrl_via_quic && ::vr::multilink::parse_hello(body, len, hello)) {
            std::array<uint8_t, 4> primary {};
            if (const auto addr = peer_snapshot(session, socket_e::video).address(); addr.is_v4()) {
              primary = addr.to_v4().to_bytes();
            } else if (addr.is_v6() && addr.to_v6().is_v4_mapped()) {
              primary = boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, addr.to_v6()).to_bytes();
            }
            ::vr::s2c_msg_t msg;
            const auto ready = session->vrLinks->on_hello(hello, primary);  // 先處理 HELLO，功能位元才定得下來
            msg.tlv = ::vr::multilink::format_ready_tlv(ready, session->vrLinks->features());
            msg.reliable = true;
            if (send_vr_s2c(session, msg)) {
              BOOST_LOG(warning) << "[VIPLE-VR-LINK] could not send LINK_READY"sv;
            }
          } else if (session->vrLinks) {
            BOOST_LOG(warning) << "[VIPLE-VR-LINK] malformed LINK_HELLO ignored (len=" << (int) len << ")";
          }
        } else if (type == VIPLE_VR_C2S_LATCH && len >= VIPLE_VR_TLV_LATCH_MIN) {
          vr_state->count_c2s(type);
          VIPLE_VR_TLV_LATCH latch {};  // 舊 client 沒有 hostFrame：留 0
          std::memcpy(&latch, body, std::min<std::size_t>(len, sizeof(latch)));
          vr_handle_latch(session, *vr_state, latch);
        } else if (type == VIPLE_VR_C2S_FRAME_FEEDBACK) {
          vr_state->count_c2s(type);
          vr_handle_frame_feedback(session, body, len);
        } else if (type == VIPLE_VR_C2S_NET_SWITCH) {
          vr_state->count_c2s(type);
          vr_handle_net_switch(session, body, len);
        } else if (type == VIPLE_VR_C2S_CLIENT_TIMING) {
          // M4a R3：1 Hz client 時序（依 len 能讀多少算多少）
          vr_state->count_c2s(type);
          // §VR-BUFFER-REFILL：client 的緩衝一直空著時，latch 控制器在下一則 LATCH 發一次 burst（host 多送一張）
          if (const auto refill = vr_state->on_client_timing(body, len, vr_steady_ns())) {
            BOOST_LOG(info) << "[VIPLE-VR-BUFFER] client buffer empty " << ::vr::latch::refill_watch_t::kEmptyRun
                            << " s in a row (last 1 s: lag1=" << refill->lag1 << " lag0=" << refill->lag0 << "): refill #" << refill->number
                            << " requested";
          }
          // §VR-PREDICT：client 回報的姿態落後 → 調整 SteamVR 的姿態預測時間（36 B 以上的 CLIENT_TIMING 才有）。
          // 2026-10-29 起整個結構是 44 B（§VR-BUFFER-REFILL），舊 client 仍送 36 B：比的是姿態欄位的結尾，不是整個結構
          if (len >= offsetof(VIPLE_VR_TLV_CLIENT_TIMING, bufLag1Total)) {
            VIPLE_VR_TLV_CLIENT_TIMING ct {};
            std::memcpy(&ct, body, std::min<std::size_t>(len, sizeof(ct)));
            const auto now = std::chrono::steady_clock::now();
            // §ABR-ADAPT（第 3 期）：client 解碼吃緊時不再加碼，跟不上時降一點（不是網路問題）
            if (session->video.vrAbrFast && session->config.monitor.framerate > 0) {
              std::lock_guard<std::mutex> lk(session->video.abrMutex);
              // §VR-RATE-AUTO：半速時每張有兩個 host 週期可以解碼
              // §VR-RATE-HZ：場次中途換過更新率時，host 的週期是換過的那個值
              session->video.vrAbrFast->on_decode((int) ct.decodeP95Us, 1000000 / std::max(1, vr_state->live_hz()) * vr_state->rate_div(), now,
                                                  (int) ct.decodeP50Us);
            }
            const auto ms = [](int32_t us) {
              return std::format("{:.1f}", us / 1000.0);
            };
            // §VR-FENCE-LATE：host 擷取端過載時不採樣——那時量到的姿態落後含 GPU 排隊的時間，不是預測時間不夠。
            // （樣本數報 0 的視窗 on_pose_lag 本來就不用。）
            // 學到的值（下一場的起點）只在採用樣本時才會更新，所以過載期間量到的東西也不會被存給下一場。
            // §VR-CADENCE：看的是擷取端發布的 predict_hold。預設（vr_capture_overload = late）它就等於過載旗標；cadence 時
            // 是「過載旗標，或 Present 鎖不住虛擬 vsync」——和 LATCH 分開判：這裡要的是絕對延遲穩定，每一張都晚的時候
            // 送出時刻是差一格的雙峰，仍然不採樣。
            // 只有 `vr_capture_late = enabled` 時才會設，其他情況這一行的結果與之前相同。
            // §VR-RATE-HZ：場次中途換到別的更新率的那一段也不採樣——控制器學到的值是記在這一場協商的更新率名下的，
            // 這一段的提前量由 vr_refresh_applied() 照比例換算後直接送給 driver。
            // §VR-RT-PACE：runtime 的場次不必停——vr_refresh_applied() 已經把學到的值換到新的週期名下
            const bool predict_hold = ::vr::bridge::capture_health().predict_hold ||
                                      (vr_state->refresh().changed() && !vr::runtime_lead::active());
            const uint16_t pose_lag_count = predict_hold ? uint16_t {0} : ct.poseLagCount;
            if (vr::runtime_lead::active()) {
              // §DUAL-CTRL-LAG-1214：我們的 OpenXR runtime 路徑（Windows 雙卡、Linux 全部）沒有 SteamVR driver 可送 v2p
              // （之前每秒一行 driver not connected、手比畫面晚約 48 ms）。改調追蹤發布的時間提前量（src/vr/vr_runtime_lead.h）
              const uint16_t min_n = vr::predict::min_samples_for(1000000u / static_cast<uint32_t>(std::max(1, vr_state->live_hz())) * vr_state->rate_div());
              // §RT-LEAD-HALF-1214：帶目前的分頻（半速另外學一個值；樣本不夠的秒在 tracker 裡累積）
              if (auto u = vr::runtime_lead::tracker().on_pose_lag(ct.poseLagP50_100us, pose_lag_count, min_n, vr_state->rate_div())) {
                vr::runtime_lead::set_lead_us(u->to_us);
              }
              static std::chrono::steady_clock::time_point lead_sum_at {};
              if (now - lead_sum_at >= std::chrono::seconds(10)) {
                lead_sum_at = now;
                if (auto s = vr::runtime_lead::tracker().take_summary()) {
                  BOOST_LOG(info) << "[VIPLE-VR-PREDICT] runtime 10s: leadUs=" << s->now_us << " (min " << s->min_us << " max " << s->max_us
                                  << ") pose lag ema=" << ms(s->ema_us) << " ms last=" << ms(s->last_lag_us) << " ms updates=" << s->updates
                                  << " windows=" << s->windows << " pooled=" << s->pooled << " sparse=" << s->sparse << " div=" << s->div
                                  << " minN=" << min_n << " hold=" << (predict_hold ? 1 : 0) << " (§DUAL-CTRL-LAG-1214)";
                }
              }
            } else if (auto r = vr::predict::on_pose_lag(ct.poseLagP50_100us, pose_lag_count, now)) {
              switch (r->action) {
                case vr::predict::action_e::update:
                  if (!vr::bridge::send_set_v2p(r->to_us)) {
                    vr::predict::revert(*r);  // driver 沒連線：不算一次調整，免得探測誤判成「不採用」
                    BOOST_LOG(warning) << "[VIPLE-VR-PREDICT] driver not connected; vsync_to_photons_us stays " << r->from_us;
                  } else if (!r->quiet) {
                    BOOST_LOG(info) << "[VIPLE-VR-PREDICT] probe: vsync_to_photons_us " << r->from_us << " -> " << r->to_us
                                    << " (pose lag mean of 3 windows " << ms(r->lag_us) << " ms)";
                  }
                  break;
                case vr::predict::action_e::honored:
                  BOOST_LOG(info) << "[VIPLE-VR-PREDICT] SteamVR applies mid-session changes (pose lag " << ms(r->lag_us) << " -> "
                                  << ms(r->lag_after_us) << " ms after " << r->from_us << " -> " << r->to_us << " us); tracking";
                  break;
                case vr::predict::action_e::not_honored:
                  vr::bridge::send_set_v2p(r->to_us);
                  BOOST_LOG(info) << "[VIPLE-VR-PREDICT] SteamVR did not apply the mid-session change (pose lag " << ms(r->lag_us) << " -> "
                                  << ms(r->lag_after_us) << " ms); keeping " << r->to_us << " us, next session starts at "
                                  << r->next_session_us << " us"
                                  << (r->runtime_ignored ? "; second time in a row - later sessions only measure" : "; will probe again next session")
                                  // §VR-DEV-NOLEARN：開發用無人場次不寫回（上面的數字只是這一場量到的，下一場不會用）
                                  << (r->saved ? "" : " [VIPLE-VR-DEV-NOLEARN] not saved: dev session");
                  break;
                case vr::predict::action_e::inconclusive:
                  // 2026-10-05：探測後的視窗不穩（遊戲載入、掉拍）：退回起始值重量，不判成「不採用」
                  vr::bridge::send_set_v2p(r->to_us);
                  BOOST_LOG(info) << "[VIPLE-VR-PREDICT] probe inconclusive (pose lag windows spread " << ms(r->spread_us)
                                  << " ms); back to " << r->to_us << " us, measuring again";
                  break;
                case vr::predict::action_e::learned:
                  // runtime 已知不採用中途改值：只量（舊版借用 not_honored 的訊息，看起來像又探測了一次）
                  BOOST_LOG(info) << "[VIPLE-VR-PREDICT] measured pose lag " << ms(r->lag_us) << " ms at " << r->to_us
                                  << " us (no probe: SteamVR ignores mid-session changes); next session starts at " << r->next_session_us << " us"
                                  << (r->saved ? "" : " [VIPLE-VR-DEV-NOLEARN] not saved: dev session");
                  break;
              }
            }
            if (auto s = vr::predict::take_summary(now)) {
              BOOST_LOG(info) << "[VIPLE-VR-PREDICT] 10s: vsync_to_photons_us=" << s->now_us << " (min " << s->min_us << " max " << s->max_us
                              << ") pose lag ema=" << ms(s->ema_us) << " ms updates=" << s->updates << " windows=" << s->windows;
            }
          }
        } else if (type == VIPLE_VR_C2S_RATE && len >= sizeof(VIPLE_VR_TLV_RATE)) {
          // §VR-RATE-AUTO（2026-11-08）：頭盔要求串流中途改「每幾張送一張」。SteamVR／遊戲照協商的更新率跑，
          // 編碼執行緒在下一張新影像套用並回 S2C_RATE。送出週期變了，影像批次（與補包）的期限跟著放寬
          vr_state->count_c2s(type);
          VIPLE_VR_TLV_RATE req {};
          std::memcpy(&req, body, sizeof(req));
          // §VR-RATE-HZ：場次中途換過更新率時，分頻是對換過的那個值算的（72 Hz 再半速＝36 fps，低於下限，拒絕）
          const int fps = vr_state->negotiated().pcvr ? vr_state->live_hz() : session->config.monitor.framerate;
          const int div = req.div == 2 ? 2 : 1;
          const bool pcvr = vr_state->negotiated().pcvr;
          if (req.div < 1 || req.div > 2 || !pcvr || fps <= 0 || fps / div < 45) {
            BOOST_LOG(info) << "[VIPLE-VR-RATE] refused div=" << (int) req.div << " seq=" << req.seq << " (pcvr=" << pcvr << " fps=" << fps << ")";
            vr_state->refuse_rate(req.seq);
          } else {
            ::vr::rate_guard::auto_down_ctx_t guard_ctx;
            guard_ctx.pcvr = pcvr;
            guard_ctx.bench = vr_state->negotiated().bench;
            guard_ctx.orch_active = (::vr::orchestrator::state().state == ::vr::orchestrator::state_e::active);
            guard_ctx.relaunching = ::vr::orchestrator::relaunching();
            guard_ctx.capture = static_cast<::vr::rate_guard::capture_state_e>(::video::vr_capture_state.load(std::memory_order_relaxed));
            if (const char *ignore_why = ::vr::rate_guard::ignore_auto_down_reason(req.reason, div, guard_ctx); ignore_why != nullptr) {
              BOOST_LOG(info) << "[VIPLE-VR-RATE] ignored auto-down: " << ignore_why << " (seq=" << req.seq
                              << ", staying at div=" << vr_state->rate_div() << ")";
              vr_state->ack_rate_unchanged(req.seq);
            } else {
              const char *why = req.reason == VIPLE_VR_RATE_REASON_AUTO_DOWN ? "auto-down" :
                                req.reason == VIPLE_VR_RATE_REASON_AUTO_UP   ? "auto-up" :
                                                                               "manual";
              BOOST_LOG(info) << "[VIPLE-VR-RATE] request div=" << div << " seq=" << req.seq << " reason=" << why << " (was " << vr_state->rate_div() << ")";
              if (session->vrLinks) {
                const int64_t period_us = 1000000 / fps * div;
                session->vrLinks->set_video_max_age(std::chrono::microseconds {std::clamp<int64_t>(2 * period_us, 8000, 40000)});
              }
              vr_state->request_rate(div, req.seq, req.reason);
            }
          }
        } else if (type == VIPLE_VR_C2S_HZ && len >= sizeof(VIPLE_VR_TLV_HZ)) {
          // §VR-RATE-HZ（2026-12-05）：頭盔的面板更新率換了（144 → 90 Hz 之類），要 host 的 SteamVR 與串流跟上
          vr_state->count_c2s(type);
          vr_refresh_request(session, *vr_state, body);
        } else if (type == VIPLE_VR_C2S_MIC) {
          // §VR-MIC：頭盔麥克風（每 20 ms 一則），vr_mic 關掉時照樣丟掉
          vr_state->count_c2s(type);
          if (config::vr.mic) {
            vr_state->on_mic(body, len);
          }
        } else if (type == VIPLE_VR_C2S_HOTSPOT_INFO && len >= sizeof(VIPLE_VR_TLV_HOTSPOT_INFO)) {
          vr_state->count_c2s(type);
          vr_hotspot_info_received(session, body);
        } else if (type == VIPLE_VR_C2S_HOTSPOT_STATE && len >= sizeof(VIPLE_VR_TLV_HOTSPOT_STATE)) {
          vr_state->count_c2s(type);
          vr_hotspot_state_received(session, body);  // §HOTSPOT-ADAPT
        } else {
          // 不認得的 subtype 依 len 跳過
          vr_state->count_c2s(type);
        }

        off += 2 + len;
      }
    });

    server->map(packetTypes[IDX_INVALIDATE_REF_FRAMES], [&](session_t *session, const std::string_view &payload) {
      if (payload.size() < 2 * sizeof(std::int64_t)) {
        BOOST_LOG(warning) << "Invalid IDX_INVALIDATE_REF_FRAMES payload size: "sv << payload.size();
        return;
      }
      auto frames = (std::int64_t *) payload.data();
      auto firstFrame = frames[0];
      auto lastFrame = frames[1];

      BOOST_LOG(debug)
        << "type [IDX_INVALIDATE_REF_FRAMES]"sv << std::endl
        << "firstFrame [" << firstFrame << ']' << std::endl
        << "lastFrame [" << lastFrame << ']';

      // 審查 11-20 第三輪 C05：開了 RFI 的 client（HEVC／AV1 的硬體解碼，Windows 2D 的預設組合）掉包時只送這一則、不送
      // IDX_REQUEST_IDR_FRAME，一樣代表「畫面已經壞掉」。§P2 的壅塞中緊急降碼也要看到它；內部已經擋掉 VR、沒開自動碼率、
      // L0／L1、RTT 不夠長、排空中與 3 秒冷卻，乾淨網路上行為不變。（RFI 做不到退回的 IDR 仍不經 L3 的長間隔，那在 video.cpp）
      note_client_recovery_ask(session);
      abr_on_idr_request(session, "rfi");
      session->video.invalidate_ref_frames_events->raise(std::make_pair(firstFrame, lastFrame));
    });

    server->map(packetTypes[IDX_INPUT_DATA], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_INPUT_DATA]"sv;

      note_input_arrival();  // §INPUT-GAP／§LAT-2D

      if (payload.size() < sizeof(int32_t)) {
        BOOST_LOG(warning) << "Invalid IDX_INPUT_DATA payload size: "sv << payload.size();
        return;
      }

      auto tagged_cipher_length = util::endian::big(*(int32_t *) payload.data());
      if (tagged_cipher_length < 0 || (size_t) tagged_cipher_length > payload.size() - sizeof(int32_t)) {
        BOOST_LOG(warning) << "Corrupted IDX_INPUT_DATA cipher length: "sv << tagged_cipher_length;
        return;
      }
      std::string_view tagged_cipher {payload.data() + sizeof(tagged_cipher_length), (size_t) tagged_cipher_length};

      std::vector<uint8_t> plaintext;
      bool decryptFailed;
      {
        // §S11-DECRYPT-LOCK-FIX (review batch 2)：與 IDX_ENCRYPTED 共用
        // 同一把鎖（同一個 cipher EVP ctx）。legacy 路徑理論上不會與
        // QUIC fallback 重疊（fallback 只存在於 v2 加密 client），純防禦。
        std::lock_guard<std::mutex> lk(session->control.decryptMutex);
        auto &cipher = session->control.cipher;
        auto &iv = session->control.legacy_input_enc_iv;
        decryptFailed = cipher.decrypt(tagged_cipher, plaintext, &iv) != 0;
        if (!decryptFailed && tagged_cipher_length >= 16 + iv.size() && payload.size() >= 16) {
          // legacy 鏈式 IV 更新必須留在鎖內（順序敏感），且維持
          // 「解密成功才更新」語意。
          std::copy(payload.end() - 16, payload.end(), std::begin(iv));
        }
      }
      if (decryptFailed) {
        if (ctrl_addr_revert_on_bad_tag(session)) {
          return;
        }
        // §CTRL-BADTAG-BUDGET：IDX_INPUT_DATA 是鏈式 IV，一則失敗後後面每一則都會失敗，
        // 很快就到 10 則，行為等同照舊收掉；但單一損壞／偽造封包不會立刻斷線。
        ::ctrl_bad_tag::result_t bt;
        {
          std::lock_guard<std::mutex> lk(session->control.decryptMutex);
          bt = session->control.badTagBudget.record(std::chrono::steady_clock::now());
        }
        if (!bt.stop) {
          if (bt.log) {
            BOOST_LOG(warning) << "[VIPLE-CTRL] dropped a control message that failed verification ("sv
                               << bt.count << " in the last 10 s; the session ends at "sv
                               << ::ctrl_bad_tag::k_limit << ')';
          }
          return;
        }
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        session::stop(*session);
        return;
      }
      ctrl_addr_confirm(session);

      input::passthrough(session->input, std::move(plaintext));
    });

    server->map(packetTypes[IDX_ENCRYPTED], [server](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_ENCRYPTED]"sv;

      if (payload.size() < sizeof(control_encrypted_t) - sizeof(std::uint16_t)) {
        BOOST_LOG(warning) << "Control: Truncated encrypted header"sv;
        return;
      }

      auto header = (control_encrypted_p) (payload.data() - 2);

      auto length = util::endian::little(header->length);
      auto seq = util::endian::little(header->seq);

      if (length < (16 + 4 + 4)) {
        BOOST_LOG(warning) << "Control: Runt packet"sv;
        return;
      }

      auto tagged_cipher_length = length - 4;
      if (tagged_cipher_length > payload.size() - (sizeof(control_encrypted_t) - sizeof(std::uint16_t))) {
        BOOST_LOG(warning) << "Control: Encrypted payload length exceeds packet boundary"sv;
        return;
      }
      std::string_view tagged_cipher {(char *) header->payload(), (size_t) tagged_cipher_length};

      std::vector<uint8_t> plaintext;
      bool decryptFailed = false;
      // §CTRL-REPLAY（R022）：同一段密文再送一次 GCM 照樣驗得過，所以記住解密成功過的 seq，看過的與比視窗還舊的丟掉
      //（亂序照收：ENet 各 channel、QUIC 的輸入 flow、重傳都會晚到）。只對 V2 加密做：舊式加密只有 seq 的低 8 位元進 IV，
      // 高位元可以亂改，視窗會被推走。只丟這一則、不收場次——否則重放一則就能結束整場串流。
      const bool replayGuard = (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) != 0;
      auto replay = ::ctrl_replay::verdict_e::fresh;
      ::ctrl_replay::drop_report_t replayDrop;
      std::uint32_t replayNewest = 0;
      {
        // §S11-DECRYPT-LOCK-FIX (review batch 2)：序列化 ENet / QUIC 兩條
        // 路徑的 control 解密。GCM 的 IV 完全由 packet seq 決定（per-packet
        // 獨立），序列化即正確、無順序問題；鎖只包 IV 構造 + decrypt，
        // 後續 dispatch（input::passthrough / server->call）在鎖外。
        std::lock_guard<std::mutex> lk(session->control.decryptMutex);
        if (replayGuard) {
          replay = session->control.replayWindow.check(seq);
          if (replay != ::ctrl_replay::verdict_e::fresh) {
            replayDrop = session->control.replayLog.note(std::chrono::steady_clock::now());
            replayNewest = session->control.replayWindow.newest();
          }
        }
        auto &cipher = session->control.cipher;
        auto &iv = session->control.incoming_iv;
        if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
          // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
          // Section 8.2.1. The sequence number is our "invocation" field and the 'CC' in the
          // high bytes is the "fixed" field. Because each client provides their own unique
          // key, our values in the fixed field need only uniquely identify each independent
          // use of the client's key with AES-GCM in our code.
          //
          // The sequence number is 32 bits long which allows for 2^32 control stream messages
          // to be received from each client before the IV repeats.
          iv.resize(12);
          std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
          iv[10] = 'C';  // Client originated
          iv[11] = 'C';  // Control stream
        } else {
          // Nvidia's old style encryption uses a 16-byte IV
          iv.resize(16);

          iv[0] = (std::uint8_t) seq;
        }

        if (replay == ::ctrl_replay::verdict_e::fresh) {
          decryptFailed = cipher.decrypt(tagged_cipher, plaintext, &iv) != 0;
          if (replayGuard && !decryptFailed) {
            session->control.replayWindow.mark(seq);  // 驗過才記：沒有金鑰的人推不動視窗
          }
        }
      }
      if (replay != ::ctrl_replay::verdict_e::fresh) {
        if (replayDrop.log) {
          // §Q-DUP-INPUT 開著時每筆輸入本來就會到兩三次，擋掉副本是正常的，不當警告
          BOOST_LOG((session->config.quicDupInput ? info : warning)) << "[VIPLE-CTRL-REPLAY] dropped "sv << replayDrop.count
                             << " control packet(s) since the last line: "sv << ::ctrl_replay::name(replay)
                             << " seq="sv << seq << " newest="sv << replayNewest
                             << " via="sv << (t_ctrl_via_quic ? "quic"sv : "enet"sv)
                             << " total="sv << replayDrop.total
                             << " id="sv << (session->viple_stream_id.empty() ? "-" : session->viple_stream_id.c_str());
        }
        // §Q-DUP-INPUT：副本多半在這裡就被 §CTRL-REPLAY 擋下（連解密都沒做）。
        // 補一筆 dup 計數給 10 秒彙總；note_seen_drop 不改任何 seq 狀態，
        // 偽造的舊 seq 計到也只是數字，不會把真封包擠掉
        if (session->config.quicDupInput) {
          std::lock_guard<std::mutex> lk(session->control.dupInputMutex);
          session->control.dupInputFilter.note_seen_drop(seq);
        }
        return;
      }
      if (decryptFailed) {
        if (ctrl_addr_revert_on_bad_tag(session)) {
          return;
        }
        // §CTRL-BADTAG-BUDGET：10 秒內累計到第 10 則驗不過才收場，避免單一損壞／偽造封包殺掉整場
        ::ctrl_bad_tag::result_t bt;
        {
          std::lock_guard<std::mutex> lk(session->control.decryptMutex);
          bt = session->control.badTagBudget.record(std::chrono::steady_clock::now());
        }
        if (!bt.stop) {
          if (bt.log) {
            BOOST_LOG(warning) << "[VIPLE-CTRL] dropped a control message that failed verification ("sv
                               << bt.count << " in the last 10 s; the session ends at "sv
                               << ::ctrl_bad_tag::k_limit << ')';
          }
          return;
        }
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        // §Q-INPUT-DIAG v1.5.195 Fix N: 解密失敗時記錄額外診斷資訊
        BOOST_LOG(error) << "[VIPLE-MPQUIC] §Q-INPUT-DIAG: decrypt FAILED "
                         << "(seq=" << seq << ", tagged_cipher_len="
                         << tagged_cipher_length << ")";

        session::stop(*session);
        return;
      }

      ctrl_addr_confirm(session);

      if (plaintext.size() < sizeof(control_header_v2)) {
        BOOST_LOG(warning) << "Control: Decrypted plaintext too short for control header: "sv << plaintext.size();
        return;
      }

      auto type = *(std::uint16_t *) plaintext.data();
      std::string_view next_payload {(char *) plaintext.data() + 4, plaintext.size() - 4};

      if (type == packetTypes[IDX_ENCRYPTED]) {
        BOOST_LOG(error) << "Bad packet type [IDX_ENCRYPTED] found"sv;
        session::stop(*session);
        return;
      }

      // §Q-DUP-INPUT：協商了輸入去重時，解密成功後先經 filter（規則在 input_dup_filter.h）：
      // 同一個 seq 的第二份在這裡丟掉（非 V2 時 §CTRL-REPLAY 不啟用、副本是解密成功第二次才到這），
      // 有序事件缺號時短暫緩衝、逾時或補齊時依序放出。filter 只在認證成功後被餵（上方 decryptFailed
      // 已 return），偽造封包記不到 seq。非輸入訊息（other）照舊立即執行，只是順便讓 filter 知道
      // seq 已見（缺號可能是它們佔的）。未協商的場次走下面原本的路徑，行為不變。
      if (session->config.quicDupInput) {
        const auto dup_class = ::input_dup::classify(type == packetTypes[IDX_INPUT_DATA], plaintext.data(), plaintext.size());
        const auto dup_kind = dup_class.kind;
        const auto dup_via = t_ctrl_via_quic ? ::input_dup::via_e::quic : ::input_dup::via_e::enet;
        const auto dup_now_us = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        bool dispatch_current_other = false;
        bool wake_control_after_buffered = false;
        {
          std::lock_guard<std::mutex> lk(session->control.dupInputMutex);
          if (dup_kind != ::input_dup::kind_e::other) {
            session->control.dupInputPending[seq] = {plaintext, t_ctrl_via_quic};
          }
          auto outcome = session->control.dupInputFilter.admit(seq, dup_kind, dup_via, dup_now_us, dup_class.late, dup_class.source);
          for (auto rel_seq : outcome.release) {
            auto it = session->control.dupInputPending.find(rel_seq);
            if (it == session->control.dupInputPending.end()) {
              continue;
            }
            auto item = std::move(it->second);
            session->control.dupInputPending.erase(it);
            dup_input_dispatch(session, type, std::move(item.plaintext), item.via_quic);
          }
          if (outcome.decision == ::input_dup::decision_e::execute) {
            if (dup_kind == ::input_dup::kind_e::other) {
              dispatch_current_other = true;  // 鎖外再送（handler 的鎖序跟原本相同）
            } else if (dup_kind == ::input_dup::kind_e::state) {
              auto it = session->control.dupInputPending.find(seq);
              if (it != session->control.dupInputPending.end()) {
                auto item = std::move(it->second);
                session->control.dupInputPending.erase(it);
                dup_input_dispatch(session, type, std::move(item.plaintext), item.via_quic);
              }
            }
            // ordered 的 execute：本次 seq 已在 release 清單裡依序送出（放在 pending 才有這個保證）；
            // 逾時後才到的放開也走這條（filter 把它放進 release），送出後不會再被當按下補執行
          } else if (outcome.decision != ::input_dup::decision_e::buffered) {
            session->control.dupInputPending.erase(seq);  // drop：副本／過舊不可執行
          }
          // buffered：payload 留在 pending，等補齊缺號或逾時放行（dup_input_tick）
          wake_control_after_buffered = outcome.decision == ::input_dup::decision_e::buffered;
        }
        if (wake_control_after_buffered) {
          // §Q-DUP-INPUT：QUIC 執行緒先把輸入緩衝起來時，控制迴圈可能正等在
          // enet_host_service 裡（預設逾時 150 ms）。叫醒它回去跑 dup_input_tick，
          // 看到還有緩衝就把等待縮到 10 ms，逾時放行才不會多等一整輪迴圈。
          // 喚醒走 ctrl_wake 既有的本機權杖封包（ctrl_wake.h），ENet 執行緒
          // 被叫回只是空跑一輪，不碰這一則的順序；鎖已在上方放掉才呼叫。
          wake_control_loop();
        }
        if (dispatch_current_other) {
          server->call(type, session, next_payload, true);
        }
        return;
      }

      // IDX_INPUT_DATA callback will attempt to decrypt unencrypted data, therefore we need pass it directly
      if (type == packetTypes[IDX_INPUT_DATA]) {
        // §Q-INPUT-DIAG v1.5.195 Fix N: one-shot 確認 input 解密成功
        static std::atomic<bool> inputDecryptOkLogged {false};
        if (!inputDecryptOkLogged.exchange(true)) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-INPUT-DIAG: first input "
                          << "decrypt OK (type=0x"
                          << util::hex(type).to_string_view()
                          << ", plaintext_len=" << plaintext.size() << ")";
          inputDecryptOkLogged = true;
        }
        plaintext.erase(std::begin(plaintext), std::begin(plaintext) + 4);
        note_input_arrival();  // §LAT-2D
        input::passthrough(session->input, std::move(plaintext), t_ctrl_via_quic);
      } else {
        server->call(type, session, next_payload, true);
      }
    });

    // This thread handles latency-sensitive control messages
    platf::set_thread_name("stream::controlBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    // Check for both the full shutdown event and the shutdown event for this
    // broadcast to ensure we can inform connected clients of our graceful
    // termination when we shut down.
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    // 「正常結束」（0x80030023，graceful termination）的通知。App 結束、服務關閉、host 端主動中斷都送這一則，每一場只送一次。
    // 呼叫端持有 _sessions 的鎖，送完一批再 flush。
    auto send_termination = [&](session_t *session) {
      if (!session->control.peer || session->control.term_notified) {
        return;  // We may not have gotten far enough to have an ENet connection yet
      }
      control_terminate_t note;
      note.header.type = packetTypes[IDX_TERMINATION];
      note.header.payloadLength = sizeof(note.ec);
      note.ec = util::endian::big<uint32_t>(0x80030023);
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(note)) + crypto::cipher::tag_size> note_buf;
      auto payload = encode_control(session, util::view(note), note_buf);
      if (server->send(payload, session->control.peer)) {
        TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
        BOOST_LOG(warning) << "Couldn't send termination code to ["sv << addr << ':' << port << ']';
        return;
      }
      session->control.term_notified = true;
      session->control.term_notified_at = std::chrono::steady_clock::now();
    };
    // §STREAM-MENU：host 端主動「中斷串流、保留 App」時，先送一次正常結束的通知（和這個函式結尾送的是同一則）。
    // 不送的話 client 要等自己的逾時（實測約 38 秒）才以「連線已終止」的錯誤結束。只送通知，session 由呼叫端接著收掉。
    auto notify_graceful_termination_now = [&]() {
      auto lg = server->_sessions.lock();
      for (auto pos = std::begin(*server->_sessions); pos != std::end(*server->_sessions); ++pos) {
        send_termination(*pos);
      }
      server->flush();
    };

    std::chrono::steady_clock::time_point last_keep_awake {};
    // §REVIEW-1224 P3-2：回饋從排進佇列到交給 ENet 花多久（各場次合計，每 60 秒一行，沒有回饋就不印）
    ctrl_wake::latency_t fb_latency;
    auto fb_log_at = std::chrono::steady_clock::now();
    auto log_fb_latency = [&](std::chrono::steady_clock::time_point now) {
      const auto window_s = std::chrono::duration_cast<std::chrono::seconds>(now - fb_log_at).count();
      fb_log_at = now;
      const auto wakes = g_ctrl_wake.take_wakes();
      if (fb_latency.empty()) {
        return;
      }
      const auto s = fb_latency.take();
      BOOST_LOG(info) << "[VIPLE-CTRL-FB] "sv << window_s << "s: feedback batches="sv << s.n << " queued to sent ms p50="sv
                      << std::format("{:.2f} p95={:.2f} max={:.2f}", s.p50_us / 1000.0, s.p95_us / 1000.0, s.max_us / 1000.0)
                      << " wakes="sv << wakes;
    };
    std::uint64_t pass = 0;
    while (!::ctrl_app_exit::leave_loop(shutdown_event->peek(), broadcast_shutdown_event->peek())) {
      ++pass;
      bool has_running_session = false;
      if (g_graceful_notify_req.exchange(false, std::memory_order_acq_rel)) {
        notify_graceful_termination_now();
      }

      // §F4 2026-09-23：本輪 iterate 的逾時。控制迴圈由所有 session 共用，
      // 取存活 session 的 control.loopTimeout 最小值；起始值是預設 150 ms，
      // 所以 session 只能把它調短、不能拉長（迴圈同時負責 shutdown 偵測與
      // 其他 session 的 feedback/HDR 佇列）。沒有 session 或全部維持預設時
      // 就是 150 ms，與舊版寫死的 server->iterate(150ms) 相同。
      auto loop_timeout = kControlLoopTimeoutDefault;
      const auto body_t0 = std::chrono::steady_clock::now();  // [VIPLE-VR-UPLINK] 診斷：迴圈本體耗時
      // §REVIEW-1224 P3-2：要在抽佇列之前。之後才排進來的會再送一次喚醒，下一次等待馬上返回，不會漏
      const std::int64_t fb_queued_ns = g_ctrl_wake.begin_round();

      {
        auto lg = server->_sessions.lock();

        auto now = std::chrono::steady_clock::now();

        KITTY_WHILE_LOOP(auto pos = std::begin(*server->_sessions), pos != std::end(*server->_sessions), {
          // Don't perform additional session processing if we're shutting down
          if (shutdown_event->peek() || broadcast_shutdown_event->peek()) {
            break;
          }

          auto session = *pos;

          // §S11-PING-ATOMIC-FIX：比較點需顯式 load——time_point 的
          // operator> 是 template，不會對 atomic 做隱式轉換推導。
          // §VR-LINK-GRACE：ENet 的 ping 沒到，但 VR 多連線還活著 → 每次延 5 s（連線全部失效後就照常逾時）
          // §CTRL-PING-GRACE（2026-12-06）：連線不可用、但 client 的 PING 還在進來 → 每次延 1 s，總長最多 k_ctrl_ping_grace（bcast_guard.h）
          if (now > session->pingTimeout.load() && session->vrLinks) {
            const bool links_alive = session->vrLinks->any_alive();
            const bool pings = !links_alive && session->vrLinks->any_ping_within(::bcast_guard::k_ping_recent_ms);
            const bool was_started = session->ctrlLossGrace.started();
            const long long grace_ms = session->ctrlLossGrace.elapsed_ms(now);
            const auto keep = session->ctrlLossGrace.step(links_alive, pings, now);
            if (keep != ::bcast_guard::ctrl_keep_e::stop) {
              set_ctrl_gone(session, true);  // §CTRL-HOST-GONE：ping 逾時（peer 可能還掛著）：一樣請 client 重連，§CTRL-TAKEOVER 接手
            }
            if (keep == ::bcast_guard::ctrl_keep_e::links) {
              session->pingTimeout = now + std::chrono::seconds(5);
              BOOST_LOG(info) << "[VIPLE-VR-LINK] control ping timeout suppressed - a link is still alive, extending 5 s";
            }
            else if (keep == ::bcast_guard::ctrl_keep_e::pings) {
              session->pingTimeout = now + ::bcast_guard::k_ctrl_ping_grace_step;
              if (!was_started) {
                BOOST_LOG(info) << "[VIPLE-CTRL-GRACE] control ping timeout; links not usable but client PINGs still arriving - keeping the session up to "
                                << ::bcast_guard::k_ctrl_ping_grace.count() << " ms";
              }
            }
            else if (was_started) {
              BOOST_LOG(info) << "[VIPLE-CTRL-GRACE] ending the session after " << grace_ms << " ms: "
                              << (pings ? "control connection did not come back within the limit" : "client PINGs stopped");
            }
          }
          // §CTRL-FLAT-GRACE（2026-12-13）：沒有多連線、沒有 QUIC 的 2D 場次。控制連線的 ping 逾時，但 client 的影像／
          // 音訊 UDP PING 還在進來（只走上行）＝client 還活著、出口被掐住。每次延 1 秒，總長最多 flat_path::k_ctrl_grace；
          // PING 一停就照原規則收尾。開場還沒連上過（was_connected＝false）不適用，避免拖慢第一次連線失敗的收尾。
          if (now > session->pingTimeout.load() && !session->vrLinks && !session->vr && session->control.was_connected) {
            const bool pings = session->clientUdpPing &&
                               ::flat_path::ping_recent(session->clientUdpPing->load(std::memory_order_relaxed), now, ::flat_path::k_ping_recent);
            const bool was_started = session->flatCtrlGrace.started();
            const long long grace_ms = session->flatCtrlGrace.elapsed_ms(now);
            const auto keep = session->flatCtrlGrace.step(pings, now);
            if (keep == ::flat_path::ctrl_keep_e::keep) {
              if (!was_started) {
                abr_forget_enet_rtt(session);  // §ABR-RTT-GUARD：這個 peer 的 RTT 可能只是遲到 ACK 撐大的值
                BOOST_LOG(info) << "[VIPLE-CTRL-GRACE] control ping timeout; single path with client UDP PINGs still arriving "
                                   "- keeping the session up to "
                                << ::flat_path::k_ctrl_grace.count() << " ms";
              }
              session->pingTimeout = now + ::flat_path::k_ctrl_step;
            }
            else if (was_started) {
              BOOST_LOG(info) << "[VIPLE-CTRL-GRACE] ending the single-path session after " << grace_ms << " ms: "
                              << (pings ? "control connection did not come back within the limit" : "client UDP PINGs stopped");
            }
          }
          if (now > session->pingTimeout.load()) {
#ifdef VIPLE_MPQUIC
            // §Q-SERVER-GRACE: QUIC 仍活著時延長 ping timeout，不 teardown。
            // QUIC connection close 後 getSession() 回 nullptr → 下輪自然 teardown。
            if (config::stream.mpquic_enabled && quic_server::g_listener) {
              auto quicSession = quic_session_for(session,
                  peer_snapshot(session, socket_e::video).address());
              if (quicSession && quicSession->isReady()) {
                session->pingTimeout = now + std::chrono::seconds(5);
                BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SERVER-GRACE: ping timeout "
                    << "suppressed — QUIC session still alive, extending +5s";
                // 不 stop，continue 到下一個 session
              }
              else {
                auto address = session->control.peer ? platf::from_sockaddr((sockaddr *) &session->control.peer->address.address) : session->control.expected_peer_address;
                BOOST_LOG(info) << address << ": Ping Timeout (QUIC also dead)"sv;
                session::stop(*session);
              }
            }
            else
#endif
            {
              auto address = session->control.peer ? platf::from_sockaddr((sockaddr *) &session->control.peer->address.address) : session->control.expected_peer_address;
              BOOST_LOG(info) << address << ": Ping Timeout"sv;
              session::stop(*session);
            }
          }

          if (session->state.load(std::memory_order_acquire) == session::state_e::STOPPING) {
            // §REVIEW-1223 R5-1：剛送出「正常結束」的通知就拆連線的話，那一包掉了不會重送。等對方確認，最多 k_notice_linger
            if (auto *ctl_peer = session->control.peer;
                ctl_peer && ::ctrl_app_exit::hold_disconnect(session->control.term_notified, ctl_peer->state == ENET_PEER_STATE_CONNECTED, ctl_peer->reliableDataInTransit != 0, now - session->control.term_notified_at)) {
              loop_timeout = std::min(loop_timeout, std::chrono::milliseconds {10});  // 收到確認不算事件，要自己回來看
              ++pos;
              continue;
            }

            pos = server->_sessions->erase(pos);

            if (session->control.peer) {
              {
                auto ptslg = server->_peer_to_session.lock();
                server->_peer_to_session->erase(session->control.peer);
              }

              enet_peer_disconnect_now(session->control.peer, 0);
            }

            session->controlEnd.raise(true);
            continue;
          }

          if (session->state.load(std::memory_order_acquire) == session::state_e::RUNNING) {
            has_running_session = true;
          }

          session->control.seen_pass = pass;  // §REVIEW-1223 R5-1

          if (!session->control.peer) {
            session->control.cursor_sent.reset();  // §BROWSER-CURSOR：重新連上後從頭告訴一次
            client_cursor_on_disconnect(session);  // §CLIENT-CURSOR：重新連上後形狀從頭送、快取清空、「影像裡不畫」清掉
            // §VR-STATE-RESEND (ultrareview #5 of #7)：peer 斷開：重連後即使 ENet 重用同一個
            // peer 指標，也要重送 STATE。以前寫在下面 peer 非空的分支裡，永遠執行不到。
            if (session->vr) {
              session->vrCtrl.statePeer = nullptr;
              // §REVIEW-1111：ENet 斷線、多連線還活著時（家用 Wi-Fi 暫停的那十幾秒），S→C 改走連線送。
              // 這個呼叫原本只寫在下面「peer 非空」的分支裡，而它自己又要求 peer 是空的——等於永遠不會執行，
              // 斷線期間的震動與可靠訊息（RATE_APPLIED 等）全部堆著，等 ENet 回來才一次倒出。
              if (session->vrLinks && session->vrLinks->any_alive()) {
                vr_dev_haptic_tick(session, now);
                vr_drain_s2c_ctrl_down(session);  // §VR-CTRL-DOWN-S2C
              }
            }
          } else {
            auto &feedback_queue = session->control.feedback_queue;
            while (feedback_queue->peek()) {
              auto feedback_msg = feedback_queue->pop();

              send_feedback_msg(session, *feedback_msg);
            }

            auto &hdr_queue = session->control.hdr_queue;
            while (session->control.peer && hdr_queue->peek()) {
              auto hdr_info = hdr_queue->pop();

              send_hdr_mode(session, std::move(hdr_info));
            }

            auto &audio_status_queue = session->control.audio_status_queue;
            while (session->control.peer && audio_status_queue->peek()) {
              auto audio_status = audio_status_queue->pop();

              send_audio_status(session, *audio_status);
            }

            // §LOGFIX-1215 LD-038／LD-007：音訊心跳（0x5512），每 2 秒
            audio_heartbeat_tick(session, now);

            cursor_state_tick(session, now);  // §BROWSER-CURSOR
            client_cursor_tick(session, now);  // §CLIENT-CURSOR

            quic_stall_fallback_tick(session, now);  // §Q-STALL-FALLBACK

            // §SRV-LIMIT：平面場次才有（VR 走自己的統計）；event 只留最新一筆，送完就清
            auto &capture_status_event = session->control.capture_status_event;
            if (session->control.peer && capture_status_event->peek()) {
              if (auto cap_status = capture_status_event->pop()) {
                send_capture_status(session, *cap_status);
              }
            }

            // VipleStream 2.0 §VR：S→C 只能在這條執行緒送（STATE／STATS／REFRESH_START 等）
            if (session->vr) {
              vr_dev_haptic_tick(session, now);
            }
            if (session->vr && session->control.peer) {
              vr_control_tick(session, now);
              vr_hotspot_status_tick(session, now);  // §HOTSPOT-ADAPT
            } else if (session->vr && session->vrLinks && session->vrLinks->any_alive()) {
              vr_drain_s2c_ctrl_down(session);  // §VR-CTRL-DOWN-S2C
            } else if (!session->vr && session->control.peer) {
              // §HOTSPOT-FLAT：平面場次沒有 vr_control_tick，熱點網卡的看門狗在這裡續命。
              // C04：只有這一場自己送過熱點資訊、host 真的去連時才續命；間隔計時放在 session 裡，兩場平面場次不互相吃掉
              auto &hsk = session->hotspot;
              bool keep = false;
              {
                // §HOTSPOT-JOIN（2026-11-26）：keepalive_at 不是 atomic，讀寫都拿跟狀態回報同一把鎖。續命本身不拿鎖。
                std::lock_guard lk(hsk.mu);
                if (hsk.watch.load() && now - hsk.keepalive_at >= 10s) {
                  hsk.keepalive_at = now;
                  keep = true;
                }
              }
              if (keep) {
                platf::vr_hotspot_keepalive();
              }
              vr_hotspot_status_tick(session, now);  // §HOTSPOT-ADAPT
              flat_link_tick(session, now);  // §FLAT-ML
            }
          }

          // §Q-DUP-INPUT：逾時放行緩衝中的輸入（沒有新封包時不會有 admit 來觸發 poll），
          // 順便每 10 秒印一行彙總。還有緩衝時把本輪逾時縮到 10ms，不要等滿預設的 150ms；
          // 緩衝是 QUIC 執行緒先建立的時由 admit 那側 wake_control_loop() 叫醒（見上方）
          // ping 的 ENet 那份會被當副本丟掉，不補的話自動碼率整場拿不到 RTT 樣本、塞車時不會降
          if (session->control.dupPingPending.exchange(false, std::memory_order_acq_rel)) {
            std::lock_guard<std::mutex> lk(session->video.abrMutex);
            abr_sample_rtt(session);
          }
          if (dup_input_tick(session, now)) {
            loop_timeout = std::min(loop_timeout, std::chrono::milliseconds {10});
          }

          // §STREAM-ID：每 60 秒一行。平面、VR、多連線都在這條迴圈，同時多場各記各的。
          // 編號與開始時刻在 session 放進清單前就寫好；這裡只在 RUNNING 之後推進。
          if (session->state.load(std::memory_order_acquire) == session::state_e::RUNNING &&
              session->viple_stream_next_alive.time_since_epoch().count() != 0 &&
              now >= session->viple_stream_next_alive) {
            const auto sec = std::chrono::duration_cast<std::chrono::seconds>(now - session->viple_stream_started).count();
            const char *stream_id = session->viple_stream_id.empty() ? "-" : session->viple_stream_id.c_str();
            BOOST_LOG(info) << "[VIPLE-STREAM-ID] alive id="sv << stream_id << " t="sv << sec;
            auto next_alive = session->viple_stream_next_alive;
            while (next_alive <= now) {
              next_alive += std::chrono::seconds(60);
            }
            session->viple_stream_next_alive = next_alive;
          }

          // §ABR-LOCAL：2D 多連線的送出端降碼。peer 斷了也要跑（控制連線被掐住時正是要靠它降的時候）。
          // STOPPING 的場次已在上面 continue。逗號寫在函式呼叫的括號裡，KITTY_WHILE_LOOP 不會把它當成引數分隔。
          // §BCAST-GUARD：沒有多連線的 2D 場次也進來（只看影像執行緒的送出卡住；沒卡過就是兩個原子讀取後返回）
          if (!session->vr) {
            abr_local_tick(session, now);
            relay_rate_tick(session, now);  // §RELAY-WS-RATE
          }

          // §F4：只計入沒被移除的 session（STOPPING 的已在上面 continue）。
          loop_timeout = std::min(loop_timeout, session->control.loopTimeout.load(std::memory_order_relaxed));

          ++pos;
        })
      }

      if (fb_queued_ns != 0 && has_running_session) {
        fb_latency.add((ctrl_wake::now_ns() - fb_queued_ns) / 1000);  // 交給 ENet；iterate() 一進去就送出
      }
      if (body_t0 - fb_log_at >= std::chrono::seconds(60) || (!has_running_session && !fb_latency.empty())) {
        log_fb_latency(body_t0);
      }

      // §STREAM-AWAKE：任何串流場次（VR／平面）進行中每 60 秒續期一次，避免無鍵鼠輸入的場次被 Windows 閒置睡眠；
      // 場次全數結束後不再續期，到期自動放掉（只在狀態改變時由 media_share::keep_awake 印 log；Linux 走桌面的 D-Bus 抑制介面，見 platform/linux/keep_awake.cpp）。
      if (has_running_session &&
          (last_keep_awake.time_since_epoch().count() == 0 || body_t0 - last_keep_awake >= std::chrono::seconds(60))) {
        media_share::keep_awake(5);
        last_keep_awake = body_t0;
      }

      // §REVIEW-1223 R5-1：App 結束時停掉現有的場次，迴圈留著（ctrl_app_exit.h）。原本在這裡離開迴圈：控制執行緒比場次
      // 早開，App 若在場次放進清單之前就結束，那一場之後沒有人服務，收尾時等不到 controlEnd。
      // 控制連線還沒連上的場次先等它連上或逾時，client 才收得到通知。停止之後由上面的 STOPPING 分支移出清單、斷開連線。
      if (proc::proc.running() == 0) {
        auto lg = server->_sessions.lock();
        bool notified_any = false;
        for (auto pos = std::begin(*server->_sessions); pos != std::end(*server->_sessions); ++pos) {
          auto session = *pos;
          const auto act = ::ctrl_app_exit::step(false, session->control.seen_pass, pass, session->control.peer != nullptr, session->control.term_notified);
          if (act == ::ctrl_app_exit::action_e::keep) {
            continue;
          }
          if (act == ::ctrl_app_exit::action_e::notify_and_stop) {
            if (!notified_any) {
              BOOST_LOG(info) << "Process terminated"sv;
              notified_any = true;
            }
            send_termination(session);
          }
          // 還在 start() 裡的場次 stop() 沒有作用：留下要求，它標成 RUNNING 之後自己停（同 rtsp 的 clear()）
          session::request_stop(*session);
          session::stop(*session);
        }
        if (notified_any) {
          server->flush();
        }
      }

      note_max(g_ctrl_body_max_us, us_since(body_t0));

      // §F4：下限 1 ms——逾時 0 會讓 enet_host_service 變成不等待的忙迴圈，
      // 把這條 critical 優先權執行緒的 CPU 吃滿。
      server->iterate(std::max(loop_timeout, std::chrono::milliseconds {1}));
    }

    // Let all remaining connections know the server is shutting down
    auto lg = server->_sessions.lock();
    for (auto pos = std::begin(*server->_sessions); pos != std::end(*server->_sessions); ++pos) {
      auto session = *pos;

      send_termination(session);

      session->shutdown_event->raise(true);
      session->controlEnd.raise(true);
    }
    server->_loop_ended = true;  // §REVIEW-1223 R5-1：之後的場次在 start() 就回絕，不會放進沒有人看的清單

    server->flush();
  }

  void recvThread(broadcast_ctx_t &ctx) {
    std::map<av_session_id_t, message_queue_t> peer_to_video_session;
    std::map<av_session_id_t, message_queue_t> peer_to_audio_session;

    auto &video_sock = ctx.video_sock;
    auto &audio_sock = ctx.audio_sock;

    auto &message_queue_queue = ctx.message_queue_queue;
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

    auto &io = ctx.io_context;

    // §REVIEW-1215 R022：影像／音訊非同步接收各有自己的來源端點；共用一個物件會讓先完成的寫入覆蓋另一個。
    udp::endpoint peers[2];

    std::array<char, 2048> buf[2];
    std::function<void(const boost::system::error_code, size_t)> recv_func[2];

    platf::set_thread_name("stream::recv");

    auto populate_peer_to_session = [&]() {
      while (message_queue_queue->peek()) {
        auto message_queue_opt = message_queue_queue->pop();
        TUPLE_3D_REF(socket_type, session_id, message_queue, *message_queue_opt);

        switch (socket_type) {
          case socket_e::video:
            if (message_queue) {
              peer_to_video_session.emplace(session_id, message_queue);
            } else {
              peer_to_video_session.erase(session_id);
            }
            break;
          case socket_e::audio:
            if (message_queue) {
              peer_to_audio_session.emplace(session_id, message_queue);
            } else {
              peer_to_audio_session.erase(session_id);
            }
            break;
        }
      }
    };

    // §CTRL-FLAT-GRACE（2026-12-13）：client 的影像／音訊 UDP PING 每 500 ms 一個，只走上行。recv_ping 在第一個 PING
    // 之後就會把訊息佇列拆掉（後續 PING 不再有人收），但控制連線斷掉時需要知道它還在不在。這裡只對 PING 封包更新存活時刻
    // （約 2 個／秒），不碰每個影像封包。shared_ptr 由 session 與 ctx 各持一份，拆除時不會留下懸空指標。
    auto note_udp_ping = [&](const av_session_id_t &key) {
      udp_alive_t alive;
      {
        std::lock_guard<std::mutex> lk(ctx.udp_ping_mutex);
        auto it = ctx.udp_ping.find(key);
        if (it != ctx.udp_ping.end()) {
          alive = it->second;
        }
      }
      if (alive) {
        alive->store(::flat_path::stamp_ms(std::chrono::steady_clock::now()), std::memory_order_relaxed);
      }
    };

    auto recv_func_init = [&](udp::socket &sock, int buf_elem, std::map<av_session_id_t, message_queue_t> &peer_to_session) {
      recv_func[buf_elem] = [&, buf_elem](const boost::system::error_code &ec, size_t bytes) {
        auto &peer = peers[buf_elem];
        auto fg = util::fail_guard([&]() {
          sock.async_receive_from(asio::buffer(buf[buf_elem]), peers[buf_elem], 0, recv_func[buf_elem]);
        });

        auto type_str = buf_elem ? "AUDIO"sv : "VIDEO"sv;
        BOOST_LOG(verbose) << "Recv: "sv << peer.address().to_string() << ':' << peer.port() << " :: " << type_str;

        populate_peer_to_session();

        // No data, yet no error
        if (ec == boost::system::errc::connection_refused || ec == boost::system::errc::connection_reset) {
          return;
        }

        if (ec || !bytes) {
          BOOST_LOG(error) << "Couldn't receive data from udp socket: "sv << util::error_message_utf8(ec);
          return;
        }

        if (bytes == 4) {
          // For legacy PING packets, find the matching session by address.
          note_udp_ping(peer.address());
          auto it = peer_to_session.find(peer.address());
          if (it != std::end(peer_to_session)) {
            BOOST_LOG(debug) << "RAISE: "sv << peer.address().to_string() << ':' << peer.port() << " :: " << type_str;
            it->second->raise(peer, std::string {buf[buf_elem].data(), bytes});
          }
        } else if (bytes >= sizeof(SS_PING)) {
          auto ping = (PSS_PING) buf[buf_elem].data();
          note_udp_ping(std::string {ping->payload, sizeof(ping->payload)});

          // For new PING packets that include a client identifier, search by payload.
          auto it = peer_to_session.find(std::string {ping->payload, sizeof(ping->payload)});
          if (it != std::end(peer_to_session)) {
            BOOST_LOG(debug) << "RAISE: "sv << peer.address().to_string() << ':' << peer.port() << " :: " << type_str;
            it->second->raise(peer, std::string {buf[buf_elem].data(), bytes});
          }
        }
      };
    };

    recv_func_init(video_sock, 0, peer_to_video_session);
    recv_func_init(audio_sock, 1, peer_to_audio_session);

    video_sock.async_receive_from(asio::buffer(buf[0]), peers[0], 0, recv_func[0]);
    audio_sock.async_receive_from(asio::buffer(buf[1]), peers[1], 0, recv_func[1]);

    while (!broadcast_shutdown_event->peek()) {
      io.run();
    }
  }

#ifdef VIPLE_MPQUIC
  // ─────────────────────────────────────────────────────────────────
  // §F3 2026-09-23：QUIC recv handler 提早註冊
  //
  // 舊版要等 videoBroadcastThread 第一次用 QUIC 送 video 才註冊 handler，
  // 在那之前 client 經 QUIC 送來的東西（flow 0x04 control fallback、
  // stream #0 的 IDR request / FEC status / ping）全被丟掉。2.0 的 VR
  // tracking 在 ENet 失效時要改走 flow 0x04，這個空窗必須消除。
  //
  // 改成兩個提早的註冊點，互補、不論先後都不漏：
  //   A. session::start 結尾（session 已 RUNNING）：QUIC 連線若已存在
  //      （QUIC 比 session 先到、或沿用上一條 session 的 QUIC 連線）就註冊。
  //   B. QuicListener 的 session callback（IO 執行緒，callback_ready 把
  //      QuicSession 存進 map 之後）：QUIC 連線一建立（含同 IP 重連產生
  //      的新 QuicSession）就對上對應的 session 註冊。
  // A 是「quic_f3_mutex 內先入 registry、再查 QUIC map」，B 是「先入
  // QUIC map、再於 quic_f3_mutex 內掃 registry」——兩段臨界區必有先後，
  // 後到的一方一定看得到先到的一方，不會兩邊都錯過。
  // video 迴圈原本的逐幀註冊保留成安全網（owner 相同就直接跳過）。
  //
  // 拆除（session::join）：在 quic_f3_mutex 內移出 registry、只清「自己
  // 裝的」handler；再取得閘門 mtx 把 session 清成 nullptr，保證沒有
  // 執行中的 callback（見 quic_recv_gate_t）。
  //
  // 沒開 mpquic（或 listener 沒起來）的 session 不會進 registry，也不會
  // 裝任何 handler——行為與舊版相同。
  //
  // 鎖序：quic_f3_mutex → QuicListener::_sessionMutex / _recvHandlerMutex。
  // 閘門 mtx 只在 handler 本體與 join 拆除時取得；join 取閘門 mtx 時不持有
  // quic_f3_mutex，handler 本體也從不碰 quic_f3_mutex——不構成循環。
  // ─────────────────────────────────────────────────────────────────

  // 已 start、尚未 join 的 session 閘門（依 start 先後排列，宣告在 quic_session_for 前）。
  // 所有 handler 的安裝／清除都在 quic_f3_mutex 內進行，join 移出 registry 之後就不可能再被裝上。

  /**
   * @brief 建立 QUIC recv handler。
   *
   * 本體與原本 inline 在 video 迴圈的 lambda 相同（§Q-IDR-VIA-QUIC /
   * §Q-REMOTE Fix R.2 / §Q-INPUT-QUIC-FALLBACK），只把捕獲裸 session_t*
   * 改成經 §F3 閘門取得。
   */
  static quic_server::RecvHandler make_quic_recv_handler(std::shared_ptr<quic_recv_gate_t> gate) {
    return [gate = std::move(gate)](uint8_t flowType, const uint8_t *data, size_t len) {
      // §F3：整個本體都持有閘門 mtx——join 拆除時取得 mtx 即保證沒有
      // 執行中的 callback；session 已拆除就直接丟棄。
      std::lock_guard<std::mutex> gateLk(gate->mtx);
      session_t *session = gate->session;
      if (!session) {
        return;
      }
      // flowType 0x03 = FLOW_CONTROL (QUIC stream #0)
      // data[0] == 0x49 ('I') = IDR request marker
      if (flowType == 0x03 && len >= 1 && data[0] == 0x49) {
        BOOST_LOG(info)
            << "[VIPLE-MPQUIC] §Q-IDR-VIA-QUIC: received IDR "
            << "request from client via QUIC stream #0";
        note_client_recovery_ask(session);
        abr_on_idr_request(session, "quic");  // §P2（這裡握著 gate->mtx，鎖序 gate→abr 與下面的 FEC status 分支相同）
        session->video.idr_events->raise(true);
      }
      // §Q-REMOTE Fix R.2: FEC status via QUIC stream #0
      // Client 的 lossStatsThread 在 ENet 不通時改走 QUIC。
      // marker 0x55 ('U') + SS_FRAME_FEC_STATUS payload (18+ bytes)
      else if (flowType == 0x03 && len >= 19 && data[0] == 0x55) {
        auto *fec = data + 1; // skip marker byte
        size_t fecLen = len - 1;
        if (fecLen >= 18) {
          uint16_t missing = (uint16_t(fec[8]) << 8) | fec[9];
          // §S11-ABR-LOCK-FIX (review batch 2)：本 lambda 在
          // picoquic ioLoop 執行緒執行，與 controlBroadcastThread
          // 的 ENet FEC / loss-stats / ping-tick 共用 ABR 狀態。
          std::lock_guard<std::mutex> lk(session->video.abrMutex);
          static bool loggedOnce = false;
          if (!loggedOnce) {
            BOOST_LOG(info)
                << "[VIPLE-MPQUIC] §Q-REMOTE Fix R.2: first FEC "
                << "status received via QUIC (missing=" << missing
                << ", len=" << fecLen << ")";
            loggedOnce = true;
          }
          on_fec_status_locked(session, fec, missing, "quic-fec");  // §FEC-STATUS-ONE
        }
      }
      // §Q-REMOTE Fix R.2: periodic ping via QUIC stream #0
      // marker 0x50 ('P') — keeps session alive (extends pingTimeout)
      else if (flowType == 0x03 && len >= 1 && data[0] == 0x50) {
        session->pingTimeout = std::chrono::steady_clock::now()
            + config::stream.ping_timeout;
        // §A1-QUIC-TICK-FIX (review batch 2)：QUIC-only 模式的
        // 零丟包 AIMD tick。client 只在 ENet 不通時才送 QUIC
        // ping（ControlStream.c: enetReconnectPending || !peer），
        // 與 ENet IDX_PERIODIC_PING 的 tick 不會同時活躍；即使
        // 過渡期短暫重疊，也由 lastAbrPingTick 在 abrMutex 內
        // 節流到 500ms 一輪，不會雙倍計步。
        abr_zero_loss_tick(session);
        static bool loggedOnce = false;
        if (!loggedOnce) {
          BOOST_LOG(info)
              << "[VIPLE-MPQUIC] §Q-REMOTE Fix R.2: first periodic "
              << "ping received via QUIC stream #0";
          loggedOnce = true;
        }
      }
      // §Q-INPUT-QUIC-FALLBACK v1.5.189 Fix K: failover 期間
      // client 把加密 input packet 改走 QUIC datagram 送過來。
      // data 格式 = NVCTL_ENCRYPTED_PACKET_HEADER + ciphertext，
      // 與 ENet 收到的完全一致 → 餵給 control server 解密 + 處理。
      else if (flowType == 0x04 && len >= 4) {
        // §Q-INPUT-DIAG v1.5.195 Fix N: one-shot log 確認
        // server 有收到 QUIC input datagram 並進入 handler
        static bool loggedOnce = false;
        if (!loggedOnce) {
          BOOST_LOG(info)
              << "[VIPLE-MPQUIC] §Q-INPUT-DIAG: first QUIC "
              << "input datagram received (len=" << len
              << "), routing to control_server";
          loggedOnce = true;
        }
        auto type = *(std::uint16_t *)data;
        std::string_view payload{
            (char *)data + sizeof(type),
            len - sizeof(type)
        };
        // §VR：標記這次呼叫來自 QUIC（VR handler 計 viaQuic），離開時一定還原
        t_ctrl_via_quic = true;
        auto via_quic_guard = util::fail_guard([]() {
          t_ctrl_via_quic = false;
        });
        session->broadcast_ref->control_server.call(type, session, payload, false);
      }
    };
  }

  // 閘門是否仍在 registry（呼叫端須持有 quic_f3_mutex）。
  static bool quic_f3_gate_registered_locked(const void *owner) {
    for (auto &g : quic_f3_gates) {
      if (g.get() == owner) {
        return true;
      }
    }
    return false;
  }

  /**
   * @brief 把 gate 的 handler 裝到 qs 上。呼叫端須持有 quic_f3_mutex。
   * @return true = 這次新裝上；已是自己的、或被另一條仍在 RUNNING 的
   *         session 佔用時回 false（不重複註冊、不搶活著的 session）。
   */
  static bool quic_f3_install_locked(const std::shared_ptr<quic_recv_gate_t> &gate,
                                     const std::shared_ptr<quic_server::QuicSession> &qs) {
    if (!gate || !qs || !quic_f3_gate_registered_locked(gate.get())) {
      return false;  // 沒登記（mpquic 未啟用）或已 join
    }
    // 閘門在 registry 內 = session 尚未 join，gate->session 有效且不變。
    // STOPPING 的舊 session 不再註冊，避免與同 IP 的新 session 互搶。
    if (gate->session->state.load(std::memory_order_acquire) != session::state_e::RUNNING) {
      return false;
    }
    // §Q-DUP：三個註冊點（session start／QUIC 連線建立／video 迴圈安全網）都會經過這裡，
    // 在這裡把場次的協商結果設到 QuicSession 上。/resume 換了 client 設定（新場次、同一個 qs）時
    // 跟著更新或清掉（false 也要設，不然舊場次的複製模式會殘留）；已裝過 handler 時也要設，所以放在 owner 判斷之前。
    qs->setDupMode(gate->session->config.quicDup);
    qs->setPunchMode(gate->session->config.quicPunch);  // §Q-PUNCH：同上，false 也要設（/resume 換設定不能殘留）
    const void *cur = qs->recvHandlerOwner();
    if (cur == gate.get()) {
      return false;  // 已註冊，不重複
    }
    if (cur != nullptr) {
      // 被別的閘門佔用：對方仍在 registry 且 RUNNING → 讓給對方（同一
      // client 位址多條 session 時先到先得，與舊版行為一致）；否則是
      // STOPPING／已 join 的殘留 handler（閘門已拆除 → no-op），由本
      // session 接手。
      for (auto &g : quic_f3_gates) {
        if (g.get() == cur) {
          if (g->session->state.load(std::memory_order_acquire) == session::state_e::RUNNING) {
            return false;
          }
          break;
        }
      }
    }
    return qs->compareAndSetRecvHandler(cur, make_quic_recv_handler(gate), gate.get());
  }

  // §F3 log：每條 session 第一次提早註冊印一次；之後（QUIC 同 IP 重連
  // 產生新 QuicSession）改印 re-registered。呼叫端須持有 quic_f3_mutex。
  static void quic_f3_log_registered_locked(quic_recv_gate_t &gate, const char *via) {
    if (!gate.f3Logged) {
      gate.f3Logged = true;
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §F3 recv handler registered at session start"
                      << " (via=" << via << ", peer=" << gate.addr.to_string() << ")";
    } else {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §F3 recv handler re-registered on new QUIC session"
                      << " (via=" << via << ", peer=" << gate.addr.to_string() << ")";
    }
  }

  /**
   * @brief §F3 閘門建立。session::start 在啟動 video/audio 執行緒「之前」
   *        呼叫——thread 建立提供 happens-before，之後各執行緒讀
   *        session->quicRecvGate 不會有 data race。
   */
  static void quic_f3_prepare_gate(session_t &session, const asio::ip::address &addr) {
    auto gate = std::make_shared<quic_recv_gate_t>();
    gate->session = &session;
    gate->addr = addr;
    session.quicRecvGate = std::move(gate);
  }

  /**
   * @brief §F3 登記：session::start 在標成 RUNNING「之前」呼叫，只把閘門放進 registry。
   *
   * §REVIEW-1213 H10：原本登記與安裝都在 RUNNING 之後。標成 RUNNING 的那一刻清理端就可以 stop＋join，
   * join 的 quic_f3_on_session_end 找不到閘門（還沒登記）、把 gate->session 清成 nullptr；之後 start 才登記，
   * quic_f3_install_locked 對 nullptr 解參考，registry 也留下一個指向已釋放場次的閘門。
   * 先登記：清理端在 STOPPED 期間只會標記、不會 join（rtsp.cpp 的 clear_action），所以 join 一定看得到閘門。
   */
  static void quic_f3_register_gate(session_t &session) {
    auto &gate = session.quicRecvGate;
    if (!gate || !config::stream.mpquic_enabled || !quic_server::g_listener) {
      return;  // 沒開 mpquic：不登記、不註冊，行為與舊版相同
    }
    std::lock_guard<std::mutex> lk(quic_f3_mutex);
    quic_f3_gates.push_back(gate);
    // §Q-SESSION-TOKEN（R020）：跟閘門同時登記、同時撤銷（quic_f3_on_session_end）。這裡在 ANNOUNCE 回 200 之前，
    // client 要等 PLAY 之後才開 QUIC，連線到的時候一定看得到。鎖序 quic_f3_mutex → _sessionMutex 與既有一致
    if (session.config.quicSessionProof) {
      quic_server::g_listener->expectSessionProof(gate.get(), gate->addr, *session.config.quicSessionProof,
                                                  session.config.quicSessionProofCertBound);
    }
  }

  /**
   * @brief §F3 註冊點 A：session::start 結尾呼叫（session 已 RUNNING）。
   *
   * 這時可能已經被 join 收掉：quic_f3_install_locked 先確認閘門還在 registry（join 已撤除就直接返回），
   * 不會碰到已清空的 gate->session。
   */
  static void quic_f3_on_session_start(session_t &session) {
    auto &gate = session.quicRecvGate;
    if (!gate || !config::stream.mpquic_enabled || !quic_server::g_listener) {
      return;  // 沒開 mpquic：不登記、不註冊，行為與舊版相同
    }
    std::lock_guard<std::mutex> lk(quic_f3_mutex);
    auto qs = quic_session_for_locked(&session, gate->addr, quic_server::g_listener);  // §Q-SESSION-TOKEN
    if (qs && quic_f3_install_locked(gate, qs)) {
      quic_f3_log_registered_locked(*gate, "session-start");
    }
  }

  /**
   * @brief §F3 註冊點 B：QUIC 連線建立（picoquic IO 執行緒）。
   *
   * listener 由 callback 捕獲傳入，不讀 quic_server::g_listener——IO 執行緒
   * 啟動時 g_listener 可能還沒被 start_broadcast 指派。
   */
  static void quic_f3_on_quic_ready(quic_server::QuicListener *listener,
                                    const std::shared_ptr<quic_server::QuicSession> &qs) {
    if (!listener || !qs) {
      return;
    }
    std::lock_guard<std::mutex> lk(quic_f3_mutex);
    // 由新到舊：同一 client 位址若有多條 session，最後 start 的優先。
    for (auto it = quic_f3_gates.rbegin(); it != quic_f3_gates.rend(); ++it) {
      const auto &gate = *it;
      // §Q-SESSION-TOKEN：gate 還在 registry＝gate->session 還有效（拆除先移出 registry 才清 session）
      if (quic_session_for_locked(gate->session, gate->addr, listener) != qs) {
        continue;
      }
      if (quic_f3_install_locked(gate, qs)) {
        quic_f3_log_registered_locked(*gate, "quic-ready");
        break;
      }
    }
  }

  /**
   * @brief §F3 安全網：video 迴圈逐幀呼叫（原 §Q-IDR-VIA-QUIC 註冊點）。
   *
   * 常態下 owner 已是本 session，只付一次 _recvHandlerMutex（與舊版
   * hasRecvHandler() 相同成本），不碰 quic_f3_mutex。
   */
  static void quic_f3_ensure_from_video(session_t *session,
                                        const std::shared_ptr<quic_server::QuicSession> &qs) {
    const auto &gate = session->quicRecvGate;
    if (!gate || !qs || qs->recvHandlerOwner() == gate.get()) {
      return;
    }
    std::lock_guard<std::mutex> lk(quic_f3_mutex);
    if (quic_f3_install_locked(gate, qs)) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-IDR-VIA-QUIC: recv handler registered on QUIC "
                      << "session via video loop (§F3 safety net — early registration "
                      << "missed, peer=" << gate->addr.to_string() << ")";
    }
  }

  /**
   * @brief §F3 拆除：session::join 在 video/audio/control 執行緒都結束後呼叫。
   *
   * 取代 §Q-RECVHANDLER-CLEAR-FIX 的「setRecvHandler({})」：舊作法會把
   * 同一 client 位址上新 session 剛裝好的 handler 一併清掉，也擋不住
   * IO 執行緒上正在執行的那一次 callback。
   */
  static void quic_f3_on_session_end(session_t &session) {
    auto gate = session.quicRecvGate;
    if (!gate) {
      return;
    }
    {
      std::lock_guard<std::mutex> lk(quic_f3_mutex);
      auto it = std::find(quic_f3_gates.begin(), quic_f3_gates.end(), gate);
      if (it != quic_f3_gates.end()) {
        quic_f3_gates.erase(it);
      }
      // 只清自己裝的（RTSP 位址與 ping 後的 video peer 位址都試一次）。
      //
      // §M01-D A2 2026-09-23：被同一 client 的新 /resume、/launch 取代的
      // session（superseded），連它擁有的 QUIC 連線一起從 listener map
      // 退役。為什麼：map 只以 IP 當 key，有其他 client 讓 broadcast 繼續
      // 活著時（listener 不會跟著停），這條屬於已死 client 的 QuicSession
      // 會留在 map 裡，新 session 用 getSession(IP) 就會撿到它——§Q-REMOTE
      // Fix R.1 誤判而跳過 UDP audio ping、只走 UDP 的 client 被導進死連線。
      // 只有「handler 確實是本 session 裝的」（clearRecvHandlerIfOwner 回
      // true）才退役，不會動到別的 session 的連線。
      // 前提：A1 在 /resume、/launch 的 HTTP 處理階段就收掉殘留 session，
      // 此時新 client 的 QUIC 還沒連上（client 在 RTSP 之後才開 QUIC），
      // map 裡這個 IP 的連線只可能是舊的。
      // 鎖序：此處持有 quic_f3_mutex，retireSession 取 _sessionMutex——與
      // 既有的 quic_f3_mutex → _sessionMutex 一致；呼叫端 rtsp.cpp 持有
      // _session_slots（_session_slots → quic_f3_mutex → _sessionMutex）。
      if (quic_server::g_listener) {
        const bool superseded = session.superseded.load(std::memory_order_acquire);
        // §Q-SESSION-TOKEN（SV-R020）：協商了證明的場次綁在 proofOwner 上，先拆自己裝的 handler／退役，
        // 再撤銷證明與登記（dropSessionProof 會移除以這個 owner 為 key 的連線）
        auto bound = quic_server::g_listener->getSessionFor(gate.get());
        if (bound && bound->clearRecvHandlerIfOwner(gate.get()) && superseded) {
          quic_server::g_listener->retireSession(bound);
        }
        for (const auto &a : {gate->addr, peer_snapshot(&session, socket_e::video).address()}) {
          auto qs = quic_server::g_listener->getSession(a, quic_unproven_sessions_on_ip_locked(a));
          if (qs && qs->clearRecvHandlerIfOwner(gate.get()) && superseded) {
            quic_server::g_listener->retireSession(qs);
          }
        }
        quic_server::g_listener->dropSessionProof(gate.get());  // §Q-SESSION-TOKEN：場次結束，證明作廢
      }
    }
    // 取得閘門 mtx = 等 IO 執行緒上執行中的 callback 跑完；之後任何殘留
    // handler（例如裝在已被同 IP 重連擠出 map 的舊 QuicSession 上）都只會
    // 是 no-op。此處不可持有 quic_f3_mutex（見上方鎖序說明）。
    {
      std::lock_guard<std::mutex> lk(gate->mtx);
      gate->session = nullptr;
    }
  }
#endif  // VIPLE_MPQUIC

  /**
   * @brief VipleStream 2.0 §VR：組 24 B 的 0x81 VR frame header（docs/vr_protocol.md §4.4）。
   *
   * 前 6 B 的語意與 8 B short header 相同，但 lastPayloadLen 一律用實際的 header 長度 24
   * 計算（docs/vr_architecture.md §3.5）。VipleVr.h 的結構以 #pragma pack(1) 的原生版面
   * 上線，只在 little-endian 平台協商 VR。
   */
  static void fill_vr_frame_header(VIPLE_VR_FRAME_HEADER &h, video::packet_raw_t &packet, std::size_t payload_size, int packetsize, std::uint16_t latency) {
    static_assert(std::endian::native == std::endian::little, "VR frame header is sent in native (little-endian) layout");

    const auto &meta = packet.vr_meta;

    h.headerType = VIPLE_VR_FRAME_HEADER_TYPE;
    h.frameProcessingLatency = latency;
    // frameType 與 short header 相同的編號：IDR=2、intra refresh 的幀=4、RFI 之後=5、其他=1
    h.frameType = packet.is_idr()                     ? 2 :
                  meta.ref_invalidated                ? 5 :
                  meta.in_wave                        ? 4 :
                  packet.after_ref_frame_invalidation ? 5 :
                                                        1;

    const std::size_t max_payload = packetsize - sizeof(NV_VIDEO_PACKET);
    h.lastPayloadLen = (std::uint16_t) ((payload_size + sizeof(VIPLE_VR_FRAME_HEADER)) % max_payload);
    if (h.lastPayloadLen == 0) {
      h.lastPayloadLen = (std::uint16_t) max_payload;
    }

    std::uint8_t flags = meta.valid ? meta.flags : VIPLE_VR_FF_POSE_FALLBACK;
    if (meta.wave_done) {
      flags |= VIPLE_VR_FF_REFRESH_DONE;
    }
    if (meta.foveated) {
      flags |= VIPLE_VR_FF_FOVEATED;
    }
    h.vrFlags = flags;
    // M1b S1-08（§C.4）：layoutEpoch 取 display_vr_t 帶來的 driver descriptor 值；stub 與一般 session 維持 0
    h.layoutEpoch = meta.layout_epoch;
    h.echoSampleId = meta.valid ? meta.echoSampleId : 0;

    // 四元數先正規化（長度退化時用單位四元數），再以 smallest-three 48 bit 打包
    float q[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (meta.valid) {
      const float norm = std::sqrt(meta.rot[0] * meta.rot[0] + meta.rot[1] * meta.rot[1] + meta.rot[2] * meta.rot[2] + meta.rot[3] * meta.rot[3]);
      if (norm > 1e-6f && std::isfinite(norm)) {
        for (int i = 0; i < 4; ++i) {
          q[i] = meta.rot[i] / norm;
        }
      }
    }
    VipleVrPackQuat48(q, h.renderRot);

    // renderPos：0.1 mm，超出 ±VIPLE_VR_POS_MAX_M 就夾住（M1a 不做 POS_RELATIVE）
    for (int i = 0; i < 3; ++i) {
      float p = meta.valid && std::isfinite(meta.pos[i]) ? meta.pos[i] : 0.0f;
      p = std::clamp(p, -VIPLE_VR_POS_MAX_M, VIPLE_VR_POS_MAX_M);
      const long units = std::lround(p * VIPLE_VR_POS_UNITS_PER_M);
      h.renderPos[i] = (std::int16_t) std::clamp<long>(units, -32767, 32767);
    }
  }

  /**
   * @brief VipleStream 2.0 §VR：組 32 B 的 0x82 VR frame header（docs/vr_protocol.md §4.4）。
   */
  static void fill_vr_frame_header_gaze(VIPLE_VR_FRAME_HEADER_GAZE &h, video::packet_raw_t &packet, std::size_t payload_size, int packetsize, std::uint16_t latency) {
    static_assert(std::endian::native == std::endian::little, "VR frame header is sent in native (little-endian) layout");

    const auto &meta = packet.vr_meta;

    h.headerType = VIPLE_VR_FRAME_HEADER_TYPE_GAZE;
    h.frameProcessingLatency = latency;
    h.frameType = packet.is_idr()                     ? 2 :
                  meta.ref_invalidated                ? 5 :
                  meta.in_wave                        ? 4 :
                  packet.after_ref_frame_invalidation ? 5 :
                                                        1;

    const std::size_t max_payload = packetsize - sizeof(NV_VIDEO_PACKET);
    h.lastPayloadLen = (std::uint16_t) ((payload_size + sizeof(VIPLE_VR_FRAME_HEADER_GAZE)) % max_payload);
    if (h.lastPayloadLen == 0) {
      h.lastPayloadLen = (std::uint16_t) max_payload;
    }

    std::uint8_t flags = meta.valid ? meta.flags : VIPLE_VR_FF_POSE_FALLBACK;
    if (meta.wave_done) {
      flags |= VIPLE_VR_FF_REFRESH_DONE;
    }
    if (meta.foveated) {
      flags |= VIPLE_VR_FF_FOVEATED;
    }
    h.vrFlags = flags;
    h.layoutEpoch = meta.layout_epoch;
    h.echoSampleId = meta.valid ? meta.echoSampleId : 0;

    float q[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (meta.valid) {
      const float norm = std::sqrt(meta.rot[0] * meta.rot[0] + meta.rot[1] * meta.rot[1] + meta.rot[2] * meta.rot[2] + meta.rot[3] * meta.rot[3]);
      if (norm > 1e-6f && std::isfinite(norm)) {
        for (int i = 0; i < 4; ++i) {
          q[i] = meta.rot[i] / norm;
        }
      }
    }
    VipleVrPackQuat48(q, h.renderRot);

    for (int i = 0; i < 3; ++i) {
      float p = meta.valid && std::isfinite(meta.pos[i]) ? meta.pos[i] : 0.0f;
      p = std::clamp(p, -VIPLE_VR_POS_MAX_M, VIPLE_VR_POS_MAX_M);
      const long units = std::lround(p * VIPLE_VR_POS_UNITS_PER_M);
      h.renderPos[i] = (std::int16_t) std::clamp<long>(units, -32767, 32767);
    }

    auto to_u16 = [](float v) -> uint16_t {
      if (!std::isfinite(v)) {
        v = 0.5f;  // §REVIEW-1103（B039 可能-2）：NaN 的 lround 是未指定值；壞值退回畫面中心
      }
      float c = std::clamp(v, 0.0f, 1.0f);
      return (uint16_t) std::lround(c * 65535.0f);
    };
    h.foveaCxL = to_u16(meta.fovea_centre[0][0]);
    h.foveaCyL = to_u16(meta.fovea_centre[0][1]);
    h.foveaCxR = to_u16(meta.fovea_centre[1][0]);
    h.foveaCyR = to_u16(meta.fovea_centre[1][1]);
  }

  // §PALVR-LATE-MV 暫時關閉（11-30）：實測只救回個位數（大多數 pending 是根本沒有向量的 Present，已改由
  // REPEATED 旗標處理），而 2.0.350 起模擬頭盔場次結束時出現 Hang detected，懷疑與這條補送路徑有關。
  constexpr bool k_palvr_late_mv_enabled = false;

  // §PALVR-LATE-MV：晚到補送的 T_MV。ctx 是 hub；色幀那條路不呼叫這個。
  int palvr_late_send_mv(void *ctx, uint32_t frame, uint8_t step, uint16_t gain, const uint8_t *data, size_t len) {
    if (ctx == nullptr || data == nullptr || len == 0) {
      return 0;
    }
    auto *hub = static_cast<::vr::multilink::hub_t *>(ctx);
    return hub->send_mv(frame, step, gain, std::string_view {reinterpret_cast<const char *>(data), len});
  }

  // §VR-GAME-MV-LATE：遊戲 MV 工作逾時補送的回呼。ctx 都是 ticket.keep 住的 hub（存活到回呼後才放掉 keep）。
  // 送出本身和 palvr 補送同一條 send_mv：它任何執行緒都可呼叫（mv_mtx 保護序號／IV／加密器，各連線 sock_mtx 保護 socket）。
  void game_mv_late_on_sent(void *ctx) {
    if (ctx != nullptr) {
      static_cast<::vr::multilink::hub_t *>(ctx)->note_mv_late_sent();
    }
  }

  void game_mv_late_on_dropped(void *ctx, bool failed) {
    if (ctx != nullptr) {
      static_cast<::vr::multilink::hub_t *>(ctx)->note_mv_late_dropped(failed);
    }
  }

  // 補送執行緒的短睡：不用 std::this_thread::sleep_for（MinGW 上 1 ms 也會被拉到約 15 ms，見 platform/common.h
  // 的 short_sleep 說明）；platf::short_sleep 在 Windows 是原生 Sleep、串流期間約 1.1 ms，只接受 ms，往上進位。
  void game_mv_late_sleep(std::chrono::microseconds us) {
    auto ms = (us.count() + 999) / 1000;
    if (ms < 1) {
      ms = 1;
    }
    platf::short_sleep(std::chrono::milliseconds {ms});
  }

  // §REVIEW-1213 H9：廣播執行緒與 session::join 之間的閘門（說明在 bcast_session_gate.h）
  static bcast_gate::registry_t g_bcastGates;
  // §REVIEW-1215 R022：已知 閘門以 session 指標當 key，舊封包在位址重用後可能被當成新場次送出；不修的根因 封包只帶裸指標，
  // 加世代要改封包結構與 bcast_session_gate.h（超出本檔範圍），沿用該檔開頭已載明的已知限制。

  void videoBroadcastThread(udp::socket &sock) {
    auto shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    auto video_epoch = std::chrono::steady_clock::now();

    // Video traffic is sent on this thread
    platf::set_thread_name("stream::videoBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    logging::min_max_avg_periodic_logger<double> frame_processing_latency_logger(debug, "Frame processing latency", "ms");

    logging::time_delta_periodic_logger frame_send_batch_latency_logger(debug, "Network: each send_batch() latency");
    logging::time_delta_periodic_logger frame_fec_latency_logger(debug, "Network: each FEC block latency");
    logging::time_delta_periodic_logger frame_network_latency_logger(debug, "Network: frame's overall network latency");

    crypto::aes_t iv(12);

    auto timer = platf::create_high_precision_timer();
    if (!timer || !*timer) {
      BOOST_LOG(error) << "Failed to create timer, aborting video broadcast thread";
      return;
    }

    // §VR-GAME-MV-LATE：逾時的工作交給這條背景執行緒補送，廣播執行緒不等它。是這個函式的區域變數：
    // 廣播執行緒結束（end_broadcast join 它）時解構子會 stop 並 join 補送執行緒，不用 static 也不會等不到收尾。
    // 啟動失敗的話 enqueue 回 stopped，每張逾時的仍按舊行為計入 notReady（timeout）。
    ::vr::game_mv_late::sender_t game_mv_late_sender {&palvr_late_send_mv, &game_mv_late_on_sent, &game_mv_late_on_dropped, &game_mv_late_sleep};
    game_mv_late_sender.start();

    auto ratecontrol_next_frame_start = std::chrono::steady_clock::now();

    // [VIPLE-BCAST-RATE] count frames pulled from the encoder→broadcast queue
    // to verify whether the rate-control / FEC / send_batch pipeline below
    // sustains the encoder's actual output rate (HEVC 1440p120 sees 123
    // calls/sec at NVENC but client reports only 60fps received).
    static thread_local std::chrono::steady_clock::time_point s_BcastBucketStart{};
    static thread_local uint32_t s_BcastBucketCount = 0;
    static thread_local uint64_t s_BcastBucketBytes = 0;

    // [VIPLE-PERF] Reuse scratch buffer across frames for QUIC/tunnel
    // shard assembly — avoids repeated heap alloc/free per frame.
    std::vector<uint8_t> videoScratch;

    // [VIPLE-PERF] Reuse payload assembly buffer across frames.
    // concat_and_insert writes into this buffer; capacity persists so
    // subsequent frames of similar size avoid heap allocation entirely.
    std::vector<uint8_t> payloadAssemblyBuf;

    // §TLS-EXIT（2026-12-09）：FEC 的重複使用緩衝與 Reed-Solomon 快取。必須是這個函式的區域變數、不可改回
    // thread_local（MinGW 上 thread_local 的解構子在儲存區釋放後才跑，見 fec::encoder_t 的說明）。
    fec::encoder_t fecEncoder;

    // §BCAST-GUARD：編碼→廣播佇列整批清掉的次數，看到增加就要關鍵幀
    uint64_t bcastQueueClearedSeen = packets->cleared_count();

    while (auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }

      std::chrono::steady_clock::time_point bcastPopTp {};
      {
        auto _bcastNow = std::chrono::steady_clock::now();
        bcastPopTp = _bcastNow;
        if (s_BcastBucketStart.time_since_epoch().count() == 0) {
          s_BcastBucketStart = _bcastNow;
        }
        s_BcastBucketCount++;
        s_BcastBucketBytes += packet->data_size();
        auto bucketMs = std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(_bcastNow - s_BcastBucketStart).count();
        // §LOGDROP-1127：5 秒 → 30 秒（統計欄位不變；和 NVENC 統計一起降頻）
        if (bucketMs >= 30000.0) {
          double rate = s_BcastBucketCount * 1000.0 / bucketMs;
          double mbps = (s_BcastBucketBytes * 8.0 / 1e6) / (bucketMs / 1000.0);
          BOOST_LOG(info) << "[VIPLE-BCAST-RATE] popped " << s_BcastBucketCount
                          << " packets/" << bucketMs << "ms = " << rate << " fps,"
                          << " " << mbps << " Mbps";
          s_BcastBucketCount = 0;
          s_BcastBucketBytes = 0;
          s_BcastBucketStart = _bcastNow;
        }
      }

      frame_network_latency_logger.first_point_now();

      auto session = (session_t *) packet->channel_data;
      // §REVIEW-1213 H9：第一次碰 session 之前確認這一場還沒被 join；持有到這一包處理完（迴圈本體結束）
      const auto bcastHold = g_bcastGates.enter(session);
      if (!bcastHold) {
        continue;
      }
      auto *const hostStallLog = &session->video.hostStall;  // §HOST-STALL

      // §BCAST-GUARD（2026-12-06）：2D 場次。VR 有自己的刷新波與補包，不動
      if (!session->vr) {
        const auto popNow = std::chrono::steady_clock::now();
        // 編碼→廣播佇列滿了會整批清掉（thread_safe.h），client 少了一段：下一個送出的幀要關鍵幀
        if (const auto cleared = packets->cleared_count(); cleared != bcastQueueClearedSeen) {
          const auto delta = cleared - bcastQueueClearedSeen;
          bcastQueueClearedSeen = cleared;
          session->bcastKey.mark();
          hostStallLog->reset_chain();  // §HOST-STALL：佇列清掉過，下一個新影格不跟前面配對
          if (const auto r = session->bcastQueueLog.note((long long) delta, popNow); r.log) {
            BOOST_LOG(info) << "[VIPLE-BCAST-STALL] encoder->broadcast queue overflowed and was flushed " << r.count
                            << " time(s) since the last line; keyframe requested for the next frame sent";
          }
        }
        // 送出卡過之後，佇列裡等太久的幀直接丟（只在卡住結束後 1 秒內看年齡）
        if (packet->frame_timestamp && ::bcast_guard::drop_stale_frame(*packet->frame_timestamp, popNow, session->bcastStaleUntil)) {
          if (session->bcastStaleDropped++ == 0) {
            BOOST_LOG(info) << "[VIPLE-BCAST-STALL] dropping frames queued during the stall (frame "
                            << packet->frame_index() << " is "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(popNow - *packet->frame_timestamp).count()
                            << " ms old, limit " << ::bcast_guard::k_max_frame_age.count() << " ms); keyframe requested";
          }
          session->bcastKey.mark();
          hostStallLog->reset_chain();  // §HOST-STALL：這一幀被丟掉，不跟下一張新影格配對
          continue;
        }
      }

      auto lowseq = session->video.lowseq;

      std::string_view payload {(char *) packet->data(), packet->data_size()};
      std::vector<uint8_t> payload_with_replacements;

      // Apply replacements on the packet payload before performing any other operations.
      // We need to know the final frame size to calculate the last packet size, and we
      // must avoid matching replacements against the frame header or any other non-video
      // part of the payload.
      if (packet->is_idr() && packet->replacements) {
        for (auto &replacement : *packet->replacements) {
          auto frame_old = replacement.old;
          auto frame_new = replacement._new;

          payload_with_replacements = replace(payload, frame_old, frame_new);
          payload = {(char *) payload_with_replacements.data(), payload_with_replacements.size()};
        }
      }

      // §FLAT-FRUC-SRV（2026-12-01）：協商了 server 協力補幀的平面場次，影像位元流尾端接一個向量單位（H.264/HEVC 用 SEI NAL、
      // AV1 用 OBU_PADDING；client 解碼前剝掉）。只有協商成功才會有 flat_mv，舊 client 收到的位元組與以前完全相同。
      // 放在 replacements 之後、切片與 FEC 之前，所以向量跟影像一起受 FEC 保護、幀號天然對齊。
      std::vector<uint8_t> payload_with_flat_mv;
      const std::size_t payload_before_flat_mv = payload.size();  // §MV-PKT-1024：統計向量多切幾片用
      if (packet->flat_mv && !packet->flat_mv->empty() && !session->vr) {
        if (session->config.monitor.videoFormat == 2) {
          if (flat_mv_wire::append_av1_obu((const uint8_t *) payload.data(), payload.size(), *packet->flat_mv, payload_with_flat_mv)) {
            payload = {(char *) payload_with_flat_mv.data(), payload_with_flat_mv.size()};
          } else {
            static std::atomic<int> s_av1_append_warn {0};
            if (s_av1_append_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
              BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] malformed AV1 AU (len=" << payload.size() << "); omitting motion vector OBU for this frame";
            }
          }
        } else {
          payload_with_flat_mv.reserve(payload.size() + packet->flat_mv->size());
          payload_with_flat_mv.insert(payload_with_flat_mv.end(), payload.begin(), payload.end());
          payload_with_flat_mv.insert(payload_with_flat_mv.end(), packet->flat_mv->begin(), packet->flat_mv->end());
          payload = {(char *) payload_with_flat_mv.data(), payload_with_flat_mv.size()};
        }
      }
      // §MV-PKT-1024（2026-12-18）：協商了協力補幀的平面場次，每 30 秒一行送出統計（§LOGDROP-1127 的統計頻率）。向量接在 AU 尾端、
      // 跟影像一起切片，封包大小不影響送不送，只影響多切幾片：從這一行看得出封包 1024 的場次（VPN、公網）有沒有向量、每張多幾片
      if (!session->vr && session->config.monitor.flatFrucSrv) {
        auto &st = session->flatMvTx;
        const std::size_t per_packet = session->config.packetsize - sizeof(NV_VIDEO_PACKET);
        st.add(payload_before_flat_mv + sizeof(video_short_frame_header_t), payload.size() - payload_before_flat_mv, per_packet);
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (st.due(now_ms, 30000)) {
          BOOST_LOG(info) << "[VIPLE-FRUC-SRV] 30s tx: packetSize="sv << session->config.packetsize << " frames="sv << st.frames
                          << " withVectors="sv << st.with_mv << " avgVectorBytes="sv << std::format("{:.0f}", st.avg_mv_bytes())
                          << " avgDataPackets="sv << std::format("{:.2f}", st.avg_base_packets()) << " avgExtraPackets="sv
                          << std::format("{:.2f}", st.avg_extra_packets()) << " (per frame with vectors, before FEC)"sv;
          st.reset(now_ms);
        }
      }

      // Frame processing latency（1/10 ms；沒有 timestamp 的重複幀為 0）。8 B short header 與
      // §VR 的 24 B header 共用同一個算法。
      uint16_t frame_latency = 0;
      if (packet->frame_timestamp) {
        auto duration_to_latency = [](const std::chrono::steady_clock::duration &duration) {
          const auto duration_us = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
          return (uint16_t) std::clamp<decltype(duration_us)>((duration_us + 50) / 100, 0, std::numeric_limits<uint16_t>::max());
        };

        frame_latency = duration_to_latency(std::chrono::steady_clock::now() - *packet->frame_timestamp);
        frame_processing_latency_logger.collect_and_log(frame_latency / 10.);
      }

      if (session->vr) {
        // §VR-LATCH-ONTIME：這一張從不從格線上開始，等 client 的 LATCH 帶著幀號回來查（沒有資料的場次恆為 unknown）
        session->vr->note_host_frame((uint32_t) packet->frame_index(), packet->vr_meta.host_phase, (packet->vr_meta.flags & VIPLE_VR_FF_REPEATED) != 0, vr_steady_ns());
      }

      video_short_frame_header_t frame_header = {};
      VIPLE_VR_FRAME_HEADER vr_frame_header {};
      VIPLE_VR_FRAME_HEADER_GAZE vr_gaze_header {};
      std::string_view frame_header_bytes;
      if (!session->vr) {
        // 一般 session：上游的 8 B short header（行為不變）
        frame_header.headerType = 0x01;  // Short header type
        frame_header.frameType = packet->is_idr()                     ? 2 :
                                 packet->after_ref_frame_invalidation ? 5 :
                                                                        1;
        frame_header.lastPayloadLen = (payload.size() + sizeof(frame_header)) % (session->config.packetsize - sizeof(NV_VIDEO_PACKET));
        if (frame_header.lastPayloadLen == 0) {
          frame_header.lastPayloadLen = session->config.packetsize - sizeof(NV_VIDEO_PACKET);
        }
        frame_header.frame_processing_latency = frame_latency;
        frame_header_bytes = std::string_view {(char *) &frame_header, sizeof(frame_header)};
      } else if (packet->vr_meta.pose_none) {
        // §PALVR-DIRECT：這一幀還沒有姿態。0x81 的四元數是 smallest-three，全 0 會被解成單位四元數，
        // client 會拿去重投影。改送與平面相同的 8 B short header，不帶 render pose。
        // pose_none 預設 false，captureSource 0／1 不會進這裡。
        frame_header.headerType = 0x01;
        frame_header.frameType = packet->is_idr()                     ? 2 :
                                 packet->after_ref_frame_invalidation ? 5 :
                                                                        1;
        frame_header.lastPayloadLen = (payload.size() + sizeof(frame_header)) % (session->config.packetsize - sizeof(NV_VIDEO_PACKET));
        if (frame_header.lastPayloadLen == 0) {
          frame_header.lastPayloadLen = session->config.packetsize - sizeof(NV_VIDEO_PACKET);
        }
        frame_header.frame_processing_latency = frame_latency;
        frame_header_bytes = std::string_view {(char *) &frame_header, sizeof(frame_header)};
        if (packet->vr_meta.wave_start && packet->vr_meta.wave_reason == VIPLE_VR_REFRESH_IDR) {
          session->vr->queue_refresh_start({(uint32_t) packet->frame_index(), packet->vr_meta.wave_len, packet->vr_meta.wave_reason});
        }
      } else if (session->vr->negotiated().gaze_fovea || session->vr->negotiated().tiles()) {
        // §VR-GAZE-FOVEA：協商啟用 gaze fovea，每幀送 32 B 的 0x82 header。
        // §VR-FOVEA-TILES：分塊時不論有沒有眼動都送（那四欄放注視點那塊的左上角像素座標）
        fill_vr_frame_header_gaze(vr_gaze_header, *packet, payload.size(), session->config.packetsize, frame_latency);
        frame_header_bytes = std::string_view {(char *) &vr_gaze_header, sizeof(vr_gaze_header)};

        if (packet->vr_meta.wave_start && packet->vr_meta.wave_reason == VIPLE_VR_REFRESH_IDR) {
          session->vr->queue_refresh_start({(uint32_t) packet->frame_index(), packet->vr_meta.wave_len, packet->vr_meta.wave_reason});
        }
      } else {
        // VipleStream 2.0 §VR：24 B 的 0x81 header（echoSampleId＋render pose＋wave 旗標）
        fill_vr_frame_header(vr_frame_header, *packet, payload.size(), session->config.packetsize, frame_latency);
        frame_header_bytes = std::string_view {(char *) &vr_frame_header, sizeof(vr_frame_header)};

        // LOSS 觸發的 wave 已在 LOSS handler 當下回過 REFRESH_START；這裡只補 encoder 改送 IDR
        // 的那種（reason=IDR）。startFrame 用 packet 的 frame_index，與下面寫進
        // NV_VIDEO_PACKET.frameIndex 的是同一個值。
        if (packet->vr_meta.wave_start && packet->vr_meta.wave_reason == VIPLE_VR_REFRESH_IDR) {
          session->vr->queue_refresh_start({(uint32_t) packet->frame_index(), packet->vr_meta.wave_len, packet->vr_meta.wave_reason});
        }
      }

      // VipleStream: use adaptive FEC if active, otherwise config default
      auto fecPercentage = session->video.adaptiveFecPercentage.load();
      if (fecPercentage == 0) fecPercentage = config::stream.fec_percentage;
      // §RELAY-WS-RATE：WebSocket（TCP）那一段不會掉單一封包，parity 只是佔頻寬（低碼率時佔一半）。怎麼送由控制器決定
      int minFecPackets = session->config.minRequiredFecPackets;
      if (const int mode = session->video.relayFec.load(std::memory_order_relaxed); mode != (int) relay_tunnel_rate::fec_e::unchanged) {
        fecPercentage = mode == (int) relay_tunnel_rate::fec_e::off ? 0 : config::stream.fec_percentage;
        minFecPackets = std::min(minFecPackets, 1);
      }
      session->video.relayVideoBytes.fetch_add(payload.size(), std::memory_order_relaxed);
      if (packet->frame_timestamp) {  // 重複幀沒有時間戳（下面送出時才補上）
        session->video.relayPictureBytes.fetch_add(payload.size(), std::memory_order_relaxed);
        session->video.relayPictureFrames.fetch_add(1, std::memory_order_relaxed);
      }

      // VipleStream 2.0 §VR：M1a 的 VR 視訊強制走 RTP/UDP（docs/vr_architecture.md §3.5；
      // QUIC 只當 control／tracking 的 fallback）。下面的 QUIC FEC clamp 與 use_quic 都要
      // 排除 VR session；QUIC 連線本身照舊保留。
      const bool vr_force_rtp = session->vr != nullptr;

#ifdef VIPLE_MPQUIC
      // [VIPLE-PERF] QUIC session 查找從發送段（§K.5 區塊）hoist 到
      // packetize 之前——FEC clamp 與發送路徑共用同一次 per-frame 查找。
      std::shared_ptr<quic_server::QuicSession> quicVideoSession;
      // §PERF-1113（審查 05 第 10 項）：VR 影像一律走 RTP，查到的 QUIC session 只用在第一幀那行 [VIPLE-VR-TX] 的
      // present／absent。之後每幀再查只是白拿一次 _sessionMutex（QUIC IO 執行緒 drain 時整段握著它），所以 VR 只查第一幀。
      if (config::stream.mpquic_enabled && quic_server::g_listener && (!vr_force_rtp || !session->vrTxLogged)) {
        quicVideoSession = quic_session_for(session,
            peer_snapshot(session, socket_e::video).address());
      }
      const bool vr_quic_present = quicVideoSession != nullptr;
#else
      const bool vr_quic_present = false;
#endif
      // M1b S1-08（§C.4）：§8.3「Present→首封包」量測點。frame_timestamp 是 display_vr_t 以 driver 的
      // present_qpc 換算的 steady_clock（S1-01），此處在送出第一個 shard 之前取樣。
      if (vr_force_rtp && (session->config.monitor.captureSource == 1 || session->config.monitor.captureSource == 2) && packet->frame_timestamp) {
        const auto now = std::chrono::steady_clock::now();
        const double present_to_first_ms = std::chrono::duration<double, std::milli>(now - *packet->frame_timestamp).count();
        session->vrTxPresentToFirstPktMs.push_back(present_to_first_ms);
        if (packet->vr_meta.valid) {
          // §VR-GPU-PRIO-AUTO：擷取端據此決定行程的 GPU 優先權（只有 Windows 的 VR 擷取期間會收）。等待畫面與黑幀沒有姿態，不算
          auto &prio_box = ::vr::gpu_prio::inbox();
          prio_box.note(::vr::gpu_prio::lane_e::sent, present_to_first_ms - static_cast<double>(packet->vr_meta.present_to_ready_ns) / 1e6);
          if (packet->vr_meta.present_to_ready_ns > 0) {  // 自家 runtime 路徑在擷取端記（display_linux_vr.cpp 的 health_image）
            prio_box.note(::vr::gpu_prio::lane_e::game, static_cast<double>(packet->vr_meta.present_to_ready_ns) * session->config.monitor.framerate / 1e9);
          }
          if (packet->encode_start && packet->encode_end && !packet->is_idr()) {
            prio_box.note(::vr::gpu_prio::lane_e::encode, std::chrono::duration<double, std::milli>(*packet->encode_end - *packet->encode_start).count());
          }
        }
        ++session->vrTxFrames;
        if (session->vrTxLastLog == std::chrono::steady_clock::time_point {}) {
          session->vrTxLastLog = now;
        } else if (now - session->vrTxLastLog >= 10s) {
          auto &v = session->vrTxPresentToFirstPktMs;
          std::sort(v.begin(), v.end());
          const auto at = [&](double q) {
            return v.empty() ? 0.0 : v[std::min(v.size() - 1, (size_t) (q * (double) (v.size() - 1) + 0.5))];
          };
          BOOST_LOG(info) << "[VIPLE-VR-TX] 10s: frames=" << v.size() << " presentToFirstPkt p50=" << std::format("{:.2f}", at(0.5))
                          << "ms p95=" << std::format("{:.2f}", at(0.95)) << "ms transport=rtp"
                          << (session->vr ? std::format(" rateDiv={} skipped={}", session->vr->rate_div(), session->vr->rate_skipped()) : std::string());
          v.clear();
          session->vrTxLastLog = now;
        }
      }

      if (vr_force_rtp && !session->vrTxLogged) {
        session->vrTxLogged = true;
        BOOST_LOG(info) << "[VIPLE-VR-TX] transport=rtp (VR video forced to RTP/UDP; QUIC session "
                        << (vr_quic_present ? "present, kept for control fallback" : "absent") << ')';
      }

#ifdef VIPLE_MPQUIC
      // §K.5-FEC-CLAMP-FIX 2026-07-16：QUIC 傳輸時把 RTP FEC clamp 到
      // mpquic_fec_floor。原條件檢查 tunnel->carrier()==QUIC_DIRECT，但
      // 全 repo 從未 store 過 QUIC_DIRECT（§K.5 已改用「QuicSession 是否
      // 存在」判定 use_quic）→ 這個 clamp 一直是死碼：壅塞時 adaptive FEC
      // 升到 50% 全數打到線上，把 ABR floor 的線上需求推高 1.5 倍，
      // 窄路徑（DERP/VPN 2-3Mbps goodput）永遠餵不飽。QUIC datagram 層
      // 已有 §5b 4+2 FEC，RTP 層再疊 adaptive FEC 是重複開銷。
      if (quicVideoSession && !vr_force_rtp) {
        int fecFloor = config::stream.mpquic_fec_floor;
        if (fecFloor >= 0 && fecPercentage > fecFloor) {
          static bool fecClampLogged = false;
          if (!fecClampLogged) {
            BOOST_LOG(info) << "[VIPLE-FEC] §K.5-FEC-CLAMP-FIX: QUIC active, "
                            << "clamping RTP FEC " << fecPercentage << "% -> "
                            << fecFloor << "%";
            fecClampLogged = true;
          }
          fecPercentage = fecFloor;  // clamp DOWN to floor
        }
      }
#endif

      // Insert space for packet headers
      auto blocksize = session->config.packetsize + MAX_RTP_HEADER_SIZE;
      auto payload_blocksize = blocksize - sizeof(video_packet_raw_t);
      concat_and_insert(payloadAssemblyBuf, sizeof(video_packet_raw_t), payload_blocksize, frame_header_bytes, payload);

      payload = std::string_view {(char *) payloadAssemblyBuf.data(), payloadAssemblyBuf.size()};

      // There are 2 bits for FEC block count for a maximum of 4 FEC blocks
      constexpr auto MAX_FEC_BLOCKS = 4;

      // The max number of data shards per block is found by solving this system of equations for D:
      // D = 255 - P
      // P = D * F
      // which results in the solution:
      // D = 255 / (1 + F)
      // multiplied by 100 since F is the percentage as an integer:
      // D = (255 * 100) / (100 + F)
      auto max_data_shards_per_fec_block = (DATA_SHARDS_MAX * 100) / (100 + fecPercentage);

      // Compute the number of FEC blocks needed for this frame using the block size and max shards
      auto max_data_per_fec_block = max_data_shards_per_fec_block * blocksize;
      auto fec_blocks_needed = max_data_per_fec_block > 0 ? (payload.size() + (max_data_per_fec_block - 1)) / max_data_per_fec_block : 1;
      if (fec_blocks_needed == 0) {
        fec_blocks_needed = 1;
      }

      // If the number of FEC blocks needed exceeds the protocol limit, turn off FEC for this frame.
      // For normal FEC percentages, this should only happen for enormous frames (over 800 packets at 20%).
      if (fec_blocks_needed > MAX_FEC_BLOCKS) {
        BOOST_LOG(warning) << "Skipping FEC for abnormally large encoded frame (needed "sv << fec_blocks_needed << " FEC blocks)"sv;
        fecPercentage = 0;
        fec_blocks_needed = MAX_FEC_BLOCKS;
      }

      std::array<std::string_view, MAX_FEC_BLOCKS> fec_blocks;
      auto fec_blocks_begin = std::begin(fec_blocks);
      auto fec_blocks_end = std::begin(fec_blocks) + fec_blocks_needed;

      BOOST_LOG(verbose) << "Generating "sv << fec_blocks_needed << " FEC blocks"sv;

      // Align individual FEC blocks to blocksize
      auto unaligned_size = payload.size() / fec_blocks_needed;
      auto aligned_size = blocksize > 0 ? ((unaligned_size + (blocksize - 1)) / blocksize) * blocksize : unaligned_size;

      // If we exceed the 10-bit FEC packet index (which means our frame exceeded 4096 packets),
      // the frame will be unrecoverable. Log an error for this case.
      if (blocksize > 0 && aligned_size / blocksize >= 1024) {
        BOOST_LOG(error) << "Encoder produced a frame too large to send! Is the encoder broken? (needed "sv << (aligned_size / blocksize) << " packets)"sv;
      }

      // Split the data into aligned FEC blocks
      for (int x = 0; x < fec_blocks_needed; ++x) {
        if (x == fec_blocks_needed - 1) {
          // The last block must extend to the end of the payload
          fec_blocks[x] = payload.substr(x * aligned_size);
        } else {
          // Earlier blocks just extend to the next block offset
          fec_blocks[x] = payload.substr(x * aligned_size, aligned_size);
        }
      }

      try {
        // Use around 80% of 1Gbps          1Gbps            percent    ms     packet      byte
        size_t ratecontrol_packets_in_1ms = std::giga::num * 80 / 100 / 1000 / blocksize / 8;

        // [VIPLE-SMOOTH-PACING] Optional bitrate-shaped pacing.  The default
        // line-rate budget above sends a frame's full payload in 0.4-1.0 ms
        // bursts at near-1Gbps (~67 packets/ms × 1500 B = 800 Mbps).  For
        // codecs with bigger per-frame packet counts (HEVC 1440p120 = 27-30
        // packets/frame after FEC), this burst rate appears to overrun the
        // client RX path: client sees ~50% UDP drop on that exact session
        // even with SO_RCVBUF raised to 11 MB (verified).
        // Smooth pacing instead at the actual
        // stream bitrate × 1.25 (25% headroom for FEC + retransmits) so a
        // frame's packets get spread across the full inter-frame interval.
        // For 57 Mbps stream + 1500 B blocks: 57M × 1.25 / 8 / 1500 / 1000 =
        // ~6 packets/ms → 30 packets ≈ 5 ms send window vs 0.45 ms burst.
        // §F7 2026-09-23：開關改由 config `smooth_pacing` 決定（預設 false，
        // 與舊版未設環境變數時相同）。VIPLE_SMOOTH_PACING 環境變數降級為
        // dev-only 覆寫，已在 config::apply_config 啟動時解析並併入
        // config::stream.smooth_pacing（env > config，並印 [VIPLE-DEVENV]），
        // 這裡每幀只讀一個啟動後不再變動的 bool，不再 getenv。
        // 變更設定仍需重啟 service（Web UI 的「套用」會自動重啟）。
        if (config::stream.smooth_pacing) {
          // session->video.configuredBitrateKbps is the original client-requested
          // bitrate in kbps; adaptiveBitrateKbps may have lowered it on packet loss.
          int br_kbps = session->video.adaptiveBitrateKbps.load();
          if (br_kbps == 0) br_kbps = session->video.configuredBitrateKbps;
          uint64_t bitrate_bps = (uint64_t)br_kbps * 1000 * 5 / 4;  // ×1.25 headroom
          if (bitrate_bps > 0) {
            size_t smooth_pkts_per_ms = (size_t)(bitrate_bps / 1000 / blocksize / 8);
            if (smooth_pkts_per_ms < 1) smooth_pkts_per_ms = 1;
            // Only override if the bitrate-shaped target is *lower* (smoother)
            // than the current line-rate target.  At ≥1Gbps streams (rare) we
            // want to keep the line-rate cap.
            if (smooth_pkts_per_ms < ratecontrol_packets_in_1ms) {
              ratecontrol_packets_in_1ms = smooth_pkts_per_ms;
            }
          }
        }

        // §PERF-1113：每包實際大小是 blocksize 加上加密前綴（video_packet_enc_prefix_t）；整批上限 65535 位元組、最多 64 段。
        // 原本只拿 blocksize 算，加密時整批可能超過 65535，Windows USO 就只能整批跳過改逐包送。
        // （Windows 上超過 64K 的批次也會繞過 SO_SNDBUF；Linux GSO 同樣不超過 64 段。）
        const size_t extra_per_packet = session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0;
        size_t send_batch_size = ::vr::multilink::uso_batch_packets(blocksize, extra_per_packet);
        if (send_batch_size == 0) {
          send_batch_size = 1;  // 單包就超過上限：照舊一次送一包，讓系統回報錯誤
        }

        // Don't ignore the last ratecontrol group of the previous frame
        auto ratecontrol_frame_start = std::max(ratecontrol_next_frame_start, std::chrono::steady_clock::now());

        size_t ratecontrol_frame_packets_sent = 0;
        size_t ratecontrol_group_packets_sent = 0;

        // [VIPLE-PERF] Hoist transport-mode decision, QUIC session lookup,
        // port lookups, and scratch buffer outside the per-FEC-block / per-shard
        // loops.  These values are constant for the entire frame.
#ifdef VIPLE_MPQUIC
        // §K.5 fix: use_quic 由 QUIC session 實際存在與否決定，
        // 不再依賴 carrier type == QUIC_DIRECT。LAN 直連 (DIRECT)
        // 也可以走 QUIC datagram 路徑，只要 client 已建立 QUIC session。
        // 若 session 不存在則自動 fallback 到 tunnel 或直接 UDP。
        // §K.5-FEC-CLAMP-FIX：quicVideoSession 查找已 hoist 到 packetize
        // 段（FEC clamp 共用同一次查找），這裡只留狀態轉變 diag log。
        // §PERF-1113：VR session 第一幀之後不再查 QUIC session（見上），這裡的 FOUND／NULL 對它沒有意義，不印
        if (config::stream.mpquic_enabled && quic_server::g_listener && !vr_force_rtp) {
          // §Q-REMOTE Fix R.1 diag——§K.5-LOG-FIX (review)：此區塊在
          // per-frame 迴圈內（60-120/s），原本無節流會在整場串流洪水
          // 數百 MB log。改為僅在「session 找到/找不到」狀態轉變時印一次。
          // §K.5-PER-SESSION（2026-12-06）：狀態記在 session 裡（每場重設），規則仍是「第一次＋狀態轉變」
          const bool found = (quicVideoSession != nullptr);
          if (session->k5VideoLog.note(found)) {
              auto videoPeer = peer_snapshot(session, socket_e::video);
              auto peerAddr = videoPeer.address();
              BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.5 diag: video peer="
                              << peerAddr.to_string()
                              << " port=" << videoPeer.port()
                              << " id=" << (session->viple_stream_id.empty() ? "-" : session->viple_stream_id.c_str())
                              << " is_v4=" << peerAddr.is_v4()
                              << " is_v6=" << peerAddr.is_v6()
                              << " session=" << (found ? "FOUND" : "NULL")
                              << " listener=" << (quic_server::g_listener ? "OK" : "NULL");
          }
        }
        // §VR：VR session 一律 false（見上面 vr_force_rtp）
        const bool use_quic = (quicVideoSession != nullptr) && !vr_force_rtp && !session->flatMl;  // §FLAT-ML：平面多連線走 RTP
        if (use_quic) {
          static bool logged_once = false;
          if (!logged_once) {
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.5 video routing via QUIC datagram (peer="
                            << peer_snapshot(session, socket_e::video).address().to_string() << ")";
            logged_once = true;
          }
          // §Q-IDR-VIA-QUIC v1.5.177 (server 端)：QUIC stream #0 / flow 0x04
          // 的 recv handler（IDR request、FEC status、ping、input fallback）。
          // §F3 2026-09-23：主要註冊點已提前到 session::start 與 QUIC
          // 連線建立（見 quic_f3_on_session_start / quic_f3_on_quic_ready），
          // 這裡只剩逐幀安全網——owner 已是本 session 就不碰 quic_f3_mutex、
          // 不重複註冊；真的在這裡才裝上代表提早註冊漏接，會印警示 log。
          quic_f3_ensure_from_video(session, quicVideoSession);
          // §Q-FAILOVER-IDR-LOOP v1.5.177：PATH-SWITCH 後 10 秒內每
          // 500ms 強制送一次 IDR。不依賴 client 的 IDR request（ENet
          // 可能已死——根因 D）。單次 IDR 在 WiFi cwnd 冷啟動期幾乎
          // 一定送不完（根因 E，0.45 Mbps vs 200KB IDR），持續重送
          // 讓 cwnd slow start 有時間成長，後面的 IDR 成功率指數增加。
          //
          // 取代 v1.5.172-176 的 §Q-PATH-SWITCH-IDR 一次性觸發。
          {
            // §REVIEW-1215 SV-R022：不修——下面四個 static 是所有場次共用的（這條執行緒服務全部場次），兩個 client 同時以 QUIC
            // 串流時，一場的 PATH-SWITCH 會把重送的 IDR 分到另一場。搬進 session_t 會改到換路後 IDR 重送的節拍歸屬
            // （調校過的 10 s／2 s 視窗與 500 ms 間隔），要兩台 client 同時 QUIC 串流並實際觸發換路才驗得了；只有一場時行為正確。
            static auto failoverIdrLoopStart = std::chrono::steady_clock::time_point{};
            static auto lastFailoverIdr      = std::chrono::steady_clock::time_point{};
            static int  failoverIdrCount     = 0;
            // §Q-STICKY-ESCAPE 2026-07-02: IDR loop 視窗依 kind 決定——
            // full（真 failover）= 10s；light（escape 主動切往已驗證的
            // 更好路徑）= 2s（1 發立即 + 最多 3 發 500ms 補發）。escape
            // 的目標路徑低 RTT、零 loss、client 已驗證，不需要 10s 風暴；
            // 但 ENet 可能已死（IDR loop 存在的理由），純單發不保險。
            static auto idrLoopWindow        = std::chrono::milliseconds(10000);
            constexpr auto IDR_LOOP_INTERVAL = std::chrono::milliseconds(500);

            int idrKind = quicVideoSession->consumePathSwitchIdr();
            if (idrKind != 0) {
              // PATH-SWITCH 觸發 → 開始 IDR loop
              failoverIdrLoopStart = std::chrono::steady_clock::now();
              lastFailoverIdr = {};
              failoverIdrCount = 0;
              idrLoopWindow = (idrKind == 2) ? std::chrono::milliseconds(2000)
                                             : std::chrono::milliseconds(10000);
              session->video.idr_events->raise(true);
              BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-FAILOVER-IDR-LOOP: started "
                              << ((idrKind == 2)
                                      ? "(light, 2s window, 500ms interval)"
                                      : "(10s window, 500ms interval)");
            }

            // Loop 期間：每 500ms 再送一次 IDR
            auto loopNow = std::chrono::steady_clock::now();
            if (failoverIdrLoopStart.time_since_epoch().count() > 0 &&
                (loopNow - failoverIdrLoopStart) < idrLoopWindow) {
              if (lastFailoverIdr.time_since_epoch().count() == 0 ||
                  (loopNow - lastFailoverIdr) >= IDR_LOOP_INTERVAL) {
                lastFailoverIdr = loopNow;
                failoverIdrCount++;
                session->video.idr_events->raise(true);
                // 節流 log：前 5 次 + 之後每 4 次印一次
                if (failoverIdrCount <= 5 || (failoverIdrCount % 4) == 0) {
                  BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-FAILOVER-IDR-LOOP: "
                                  << "periodic IDR #" << failoverIdrCount;
                }
              }
            } else if (failoverIdrLoopStart.time_since_epoch().count() > 0 &&
                       (loopNow - failoverIdrLoopStart) >= idrLoopWindow) {
              // Loop 到期，清除
              BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-FAILOVER-IDR-LOOP: ended "
                              << "after " << failoverIdrCount << " IDRs";
              failoverIdrLoopStart = {};
              failoverIdrCount = 0;
            }
          }
        }
#else
        const bool use_quic = false;
#endif
        const auto tunnel_keep = session->get_tunnel();  // §REVIEW-1103：這一幀用同一份
        const bool use_tunnel =
          !use_quic &&
          tunnel_keep &&
          tunnel_keep->carrier() != udp_tunnel::Carrier::NONE &&
          tunnel_keep->carrier() != udp_tunnel::Carrier::DIRECT;

        // §VR-MULTILINK：有連線可用時，這一幀改由每條連線各送一份（複製進各自的佇列就返回，不會被任何一條
        // 鏈路卡住）；原本的單一路徑暫停。全部連線都不可用時自動退回下面的單一路徑。
        const auto vr_links_keep = session->vrLinks;  // 複製一份 shared_ptr：這一幀送完之前 hub 不會被釋放
        auto *const vr_links = (!use_quic && !use_tunnel) ? vr_links_keep.get() : nullptr;
        const bool use_links = vr_links && vr_links->active();

        // §BCAST-GUARD（2026-12-06）：平面多連線場次。多連線曾經可用、現在短暫不可用（本機出口被掐住時 PONG 晚到，
        // 2 s 就判不可用）時，不退回阻塞的單一 socket（P18：塞滿 1 MB 的送出緩衝後影像執行緒卡了約 146 秒），
        // 這一幀直接丟；多連線回來時要一次關鍵幀。超過寬限期（10 s）仍不可用才退回單一路徑。VR 場次行為不變
        if (vr_links && session->flatMl && !session->vr) {
          const auto holdNow = std::chrono::steady_clock::now();
          // 多連線不可用時才問 PING（只讀 atomic）：PING 還在進來＝PONG 送不出去（反壓）→ 長寬限；也沒進來＝真的斷 → 短寬限
          const bool pingsArriving = !use_links && vr_links->any_ping_within(::bcast_guard::k_ping_recent_ms);
          const auto hs = session->bcastHold.step(use_links, pingsArriving, holdNow);
          if (hs.hold_start) {
            BOOST_LOG(info) << "[VIPLE-BCAST-HOLD] multi-link not usable (no confirmed PING; client PINGs "
                            << (pingsArriving ? "still arriving" : "not arriving")
                            << "): dropping video frames instead of falling back to the blocking single path (up to "
                            << (pingsArriving ? ::bcast_guard::k_links_grace : ::bcast_guard::k_links_grace_silent).count() << " ms)";
          }
          if (hs.fallback_start) {
            BOOST_LOG(warning) << "[VIPLE-BCAST-HOLD] multi-link still not usable (client PINGs "
                               << (pingsArriving ? "still arriving" : "not arriving") << "): falling back to the single path";
          }
          if (hs.hold_end) {
            BOOST_LOG(info) << "[VIPLE-BCAST-HOLD] multi-link usable again after " << hs.inactive_ms << " ms, dropped "
                            << hs.dropped << " frame(s)" << (hs.want_keyframe ? ", keyframe requested" : "");
          }
          if (hs.want_keyframe) {
            session->bcastKey.mark();
          }
          if (hs.route == ::bcast_guard::route_e::drop) {
            hostStallLog->reset_chain();  // §HOST-STALL：多連線不可用而丟幀不是主機管線停頓
            continue;  // lowseq 不前進；client 看到幀號跳過，關鍵幀在多連線回來後的第一個送出幀要
          }
        }

        // §BCAST-GUARD：這一幀在單一路徑上的最長一次阻塞送出（≥ k_stall 才記；ms）
        long long frameStallMs = 0;
        // §VIDEO-SEND-DEADLINE（2026-12-06）：單一路徑送出有期限——這一幀等送出緩衝的總時間
        // 上限 max(100 ms, 約 2 個幀週期)（規則在 send_deadline.h）。用完就不送這一幀剩下的部分、之後要關鍵幀。
        // §VR-SEND-DEADLINE（R022）：VR 的退路也一樣有期限（原本不限期，出口塞住時卡住所有場次共用的這條執行緒、收場等不到它）。
        // VR 截斷之後的恢復主要靠 client 回報，主機只保底（bcast_guard.h 的 vr_cut_recovery_t）
        ::send_deadline::frame_budget_t sendBudget(::send_deadline::frame_budget(session->config.monitor.framerate));

        // §PACE-2D：這條路徑會掉尾巴時，把這一張分散到幾毫秒送（規則在 flat_pace.h）。沿用上面的節流，只是每 1 ms 少送一些，
        // 用同一個計時器等。這條執行緒所有場次共用：佇列裡已經有別的畫面在等就不分散，送到一半才來的在下一批之前讓開
        const std::size_t lineRate = ratecontrol_packets_in_1ms;
        const std::size_t lineBatch = send_batch_size;
        bool spreading = false;
        bool spreadingForFlat = false;
        const auto frameWaiting = [&packets]() {
          return packets->peek();
        };
        if (!session->vr) {
          auto &pace = session->video.flatPaceTx;
          const bool singleUdp = !use_quic && !use_tunnel && !use_links;
          pace.single_udp.store(singleUdp, std::memory_order_relaxed);
          const auto dataPackets = blocksize > 0 ? (payload.size() + blocksize - 1) / blocksize : 0;
          const auto framePackets = (int) (dataPackets + (dataPackets * fecPercentage + 99) / 100);
          const bool flatPaceOn = singleUdp && pace.on.load(std::memory_order_relaxed);
          std::size_t paceRate = lineRate;
          if (flatPaceOn) {
            pace.frames.fetch_add(1, std::memory_order_relaxed);
            const auto rate = ::flat_pace::packets_per_ms(framePackets, ::flat_pace::spread_us(framePackets, pace.fps_or(session->config.monitor.framerate)), lineRate);
            if (rate < lineRate) {
              if (frameWaiting()) {
                pace.yielded.fetch_add(1, std::memory_order_relaxed);
              } else {
                paceRate = rate;
                spreadingForFlat = true;
              }
            }
          }
          // §PACE-2D 開場：第一張在全新的遠端路徑（VPN／WAN）上分散到最多 60 ms 送完；區網與已有影像 ACK 的路徑不減速。
          // 與上面的 flat_pace 共用同一個節流與計時器，不另造一套送出迴圈。
          if (!flatPaceOn && session->video.openingFirstFrame && (use_quic || singleUdp)) {
#ifdef VIPLE_MPQUIC
            const bool pathKnown = use_quic && quicVideoSession && quicVideoSession->videoPathConfirmed();
#else
            const bool pathKnown = false;
#endif
            const bool remotePeer = peer_address_is_far(peer_snapshot(session, socket_e::video).address().to_string());
            if (::opening_pace::should_spread(session->video.openingFirstFrame, remotePeer, pathKnown, framePackets)) {
              const auto rate = ::opening_pace::packets_per_ms(framePackets, ::opening_pace::spread_us(framePackets), lineRate);
              if (rate < lineRate && !frameWaiting()) {
                paceRate = rate;
                BOOST_LOG(info) << "[VIPLE-PACE-2D] opening: first frame " << framePackets << " packets spread over up to "
                                << ::opening_pace::duration_ms(framePackets, rate) << " ms ("
                                << (use_quic ? "QUIC" : "UDP") << ", remote path, no video ACK yet)";
              }
            }
          }
          if (paceRate < lineRate) {
            spreading = true;
            ratecontrol_packets_in_1ms = paceRate;
            send_batch_size = std::min(send_batch_size, paceRate);
          }
        }

        // Pre-resolve tunnel ports (constant for this session)
        const uint16_t tunnel_video_server_port = use_tunnel ? net::map_port(VIDEO_STREAM_PORT) : 0;
        const uint16_t tunnel_video_peer_port   = use_tunnel ? peer_snapshot(session, socket_e::video).port() : 0;

        // Alias the pre-allocated scratch buffer (lives outside the
        // per-frame loop to reuse capacity across frames).
        auto &scratch = videoScratch;
        // §HOST-STALL：重複幀的時間戳會在下面送出時補上，先記下原本有沒有
        const bool hostPacketHadTimestamp = packet->frame_timestamp.has_value();

        // §VIPLE-VR-LAT10：取得各階段時間戳（server steady µs）
        int64_t present_us = 0;
        if (packet->frame_timestamp) {
          present_us = std::chrono::duration_cast<std::chrono::microseconds>(packet->frame_timestamp->time_since_epoch()).count();
        }
        int64_t enc_start_us = 0;
        if (packet->encode_start) {
          enc_start_us = std::chrono::duration_cast<std::chrono::microseconds>(packet->encode_start->time_since_epoch()).count();
        }
        int64_t enc_end_us = 0;
        if (packet->encode_end) {
          enc_end_us = std::chrono::duration_cast<std::chrono::microseconds>(packet->encode_end->time_since_epoch()).count();
        }
        int64_t first_send_us = 0;
        int64_t hostFirstSendNs = 0;  // §HOST-STALL

        auto blockIndex = 0;
        std::for_each(fec_blocks_begin, fec_blocks_end, [&](std::string_view &current_payload) {
          auto packets = (current_payload.size() + (blocksize - 1)) / blocksize;

          for (int x = 0; x < packets; ++x) {
            auto *inspect = (video_packet_raw_t *) &current_payload[x * blocksize];

            inspect->packet.frameIndex = (uint32_t) packet->frame_index();
            inspect->packet.streamPacketIndex = ((uint32_t) lowseq + x) << 8;

            // Match multiFecFlags with Moonlight
            inspect->packet.multiFecFlags = 0x10;
            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);

            inspect->packet.flags = FLAG_CONTAINS_PIC_DATA;
            if (x == 0) {
              inspect->packet.flags |= FLAG_SOF;
            }
            if (x == packets - 1) {
              inspect->packet.flags |= FLAG_EOF;
            }
          }

          frame_fec_latency_logger.first_point_now();
          // If video encryption is enabled, we allocate space for the encryption header before each shard
          // §PERF-R3（2026-11-26）：拿參考（本執行緒重複使用的緩衝），只在這一個 block 的送出期間使用，下一次 encode() 前就用完
          auto &shards = fec::encode(fecEncoder, current_payload, blocksize, fecPercentage, minFecPackets, session->video.cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          frame_fec_latency_logger.second_point_now_and_log();

          auto videoPeer = peer_snapshot(session, socket_e::video);
          auto peer_address = videoPeer.address();
          auto batch_info = platf::batched_send_info_t {
            shards.headers.data(),
            shards.prefixsize,
            shards.payload_buffers,
            shards.blocksize,
            0,
            0,
            (uintptr_t) sock.native_handle(),
            peer_address,
            videoPeer.port(),
            session->localAddress,
          };

          size_t next_shard_to_send = 0;

          // RTP video timestamps use a 90 KHz clock and the frame_timestamp from when the frame was captured
          // When a timestamp isn't available (duplicate frames), the timestamp from rate control is used instead.
          bool frame_is_dupe = false;
          if (!packet->frame_timestamp) {
            packet->frame_timestamp = ratecontrol_next_frame_start;
            frame_is_dupe = true;
          }
          using rtp_tick = std::chrono::duration<uint32_t, std::ratio<1, 90000>>;
          // §M1b S1-01：QPC 換算修正後 frame_timestamp 是真正的 present 時間，session 第一幀的
          // present 可能早於 video_epoch（仍在 1 s 防呆內），相減為負轉 uint32 會繞回 2^32 附近。
          // 夾到 epoch：舊版的值一定 ≥ epoch，所以桌面行為不變。
          const auto since_epoch = std::max(*packet->frame_timestamp, video_epoch) - video_epoch;
          // §RTP-MONO：平面場次的時間戳不倒退（重複送的那一張用送出排程的時刻，後面的真畫面可能更早）；VR 維持原樣
          const uint32_t timestamp = session->vr ? std::chrono::round<rtp_tick>(since_epoch).count() :
                                                   session->video.rtpClock.stamp(packet->frame_index(), since_epoch);

          // set FEC info now that we know for sure what our percentage will be for this frame
          for (auto x = 0; x < shards.size(); ++x) {
            auto *inspect = (video_packet_raw_t *) shards.data(x);

            inspect->packet.fecInfo =
              (uint32_t) (x << 12 |
                          shards.data_shards << 22 |
                          shards.percentage << 4);

            inspect->rtp.header = 0x80 | FLAG_EXTENSION;
            inspect->rtp.sequenceNumber = util::endian::big<uint16_t>(lowseq + x);
            inspect->rtp.timestamp = util::endian::big<uint32_t>(timestamp);

            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);
            inspect->packet.frameIndex = (uint32_t) packet->frame_index();

            // Encrypt this shard if video encryption is enabled
            if (session->video.cipher) {
              // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
              // Section 8.2.1. The sequence number is our "invocation" field and the 'V' in the
              // high bytes is the "fixed" field. Because each client provides their own unique
              // key, our values in the fixed field need only uniquely identify each independent
              // use of the client's key with AES-GCM in our code.
              //
              // The IV counter is 64 bits long which allows for 2^64 encrypted video packets
              // to be sent to each client before the IV repeats.
              std::copy_n((uint8_t *) &session->video.gcm_iv_counter, sizeof(session->video.gcm_iv_counter), std::begin(iv));
              iv[11] = 'V';  // Video stream
              session->video.gcm_iv_counter++;

              // Encrypt the target buffer in place
              auto *prefix = (video_packet_enc_prefix_t *) shards.prefix(x);
              prefix->frameNumber = (std::uint32_t) packet->frame_index();
              std::copy(std::begin(iv), std::end(iv), prefix->iv);
              session->video.cipher->encrypt(std::string_view {(char *) inspect, (size_t) blocksize}, prefix->tag, (uint8_t *) inspect, &iv);
            }

            if (x - next_shard_to_send + 1 >= send_batch_size ||
                x + 1 == shards.size()) {
              // §VIDEO-SEND-DEADLINE：這一幀已經到期限，剩下的批次不送（序號照樣往前，client 看到的是丟包）
              if (sendBudget.is_cut()) {
                next_shard_to_send = x + 1;
                continue;
              }

              // §PACE-2D：分散到一半，佇列裡有別的畫面（別場的、或自己的下一張）在等 → 剩下的照原本的速度送完，不讓它多等
              if (spreading && ratecontrol_frame_packets_sent != 0 && frameWaiting()) {
                spreading = false;
                if (spreadingForFlat) {
                  session->video.flatPaceTx.yielded.fetch_add(1, std::memory_order_relaxed);
                }
                spreadingForFlat = false;
                ratecontrol_packets_in_1ms = lineRate;
                send_batch_size = lineBatch;
                ratecontrol_frame_start = std::chrono::steady_clock::now();
                ratecontrol_frame_packets_sent = 0;
              }

              // Do pacing within the frame.
              // Also trigger pacing before the first send_batch() of the frame
              // to account for the last send_batch() of the previous frame.
              if (ratecontrol_group_packets_sent >= ratecontrol_packets_in_1ms ||
                  ratecontrol_frame_packets_sent == 0) {
                auto due = ratecontrol_frame_start +
                           std::chrono::duration_cast<std::chrono::nanoseconds>(1ms) *
                             ratecontrol_frame_packets_sent / ratecontrol_packets_in_1ms;

                auto now = std::chrono::steady_clock::now();
                if (now < due) {
                  timer->sleep_for(due - now);
                }

                ratecontrol_group_packets_sent = 0;
              }

              size_t current_batch_size = x - next_shard_to_send + 1;
              batch_info.block_offset = next_shard_to_send;
              batch_info.block_count = current_batch_size;

              frame_send_batch_latency_logger.first_point_now();
              // §VIPLE-VR-LAT10：在發送該幀第一個 shard 前記錄首包發送時間
              if (first_send_us == 0) {
                const auto firstSendTp = std::chrono::steady_clock::now();
                first_send_us = std::chrono::duration_cast<std::chrono::microseconds>(firstSendTp.time_since_epoch()).count();
                hostFirstSendNs = host_stall::to_ns(firstSendTp);  // §HOST-STALL
              }
              // VipleStream: when the session is carried by the relay
              // tunnel, every shard goes out per-packet with the tunnel
              // header + HMAC prepended. Batched sendmsg/WSASendTo can't
              // be used because each packet needs its own auth header.
              //
              // [VIPLE-PERF] use_quic, use_tunnel, quicVideoSession,
              // tunnel ports, and scratch are now hoisted before for_each.

#ifdef VIPLE_MPQUIC
              if (use_quic) {
                // §Q-REINJECT v1.5.172: IDR frame + PATH-SWITCH 2 秒
                // 視窗內走 reinject 模式（多路同送），確保 client 能拿
                // 到完整 IDR 重新同步。其他狀況沿用單路 datagram。
                // 偵測一次（per-frame），不必每個 shard 檢查。
                const bool use_reinject =
                    quicVideoSession &&
                    packet->is_idr() &&
                    quicVideoSession->isInReinjectionWindow();

                static int reinjectFrameLogged = 0;
                if (use_reinject && reinjectFrameLogged++ < 20) {
                  BOOST_LOG(info)
                      << "[VIPLE-MPQUIC] §Q-REINJECT: IDR frame, "
                      << "shards=" << current_batch_size
                      << ", path-switch active — sending on all paths";
                }

                // Send each shard as a QUIC DATAGRAM (flow type = video)
                for (auto y = 0; y < current_batch_size; y++) {
                  const auto idx = next_shard_to_send + y;
                  const size_t pre = shards.prefixsize;
                  const size_t dat = shards.blocksize;
                  scratch.resize(pre + dat);
                  std::memcpy(scratch.data(), shards.prefix(idx), pre);
                  std::memcpy(scratch.data() + pre, shards.data(idx), dat);

                  if (quicVideoSession) {
                    if (use_reinject) {
                      quicVideoSession->sendDatagramReinject(
                          0x01, scratch.data(), scratch.size());
                    } else {
                      quicVideoSession->sendDatagramScheduled(
                          0x01, scratch.data(), scratch.size(),
                          config::stream.mpquic_scheduler, packet->is_idr());
                    }
                  }
                }
                // §PERF-1113（審查 05 第 4 項）：這一批都入列了，叫醒 QUIC 的 IO 執行緒馬上送，不等它 select 的 1 ms 逾時
                if (quic_server::g_listener) {
                  quic_server::g_listener->wake();
                }
              } else
#endif
              if (use_tunnel) {
                for (auto y = 0; y < current_batch_size; y++) {
                  const auto idx = next_shard_to_send + y;
                  const size_t pre = shards.prefixsize;
                  const size_t dat = shards.blocksize;
                  scratch.resize(pre + dat);
                  std::memcpy(scratch.data(), shards.prefix(idx), pre);
                  std::memcpy(scratch.data() + pre, shards.data(idx), dat);
                  tunnel_keep->send(tunnel_video_server_port, tunnel_video_peer_port,
                                    scratch.data(), scratch.size());
                }
              } else if (use_links) {
                const size_t pre = shards.prefixsize;
                const size_t dat = shards.blocksize;
                scratch.resize(current_batch_size * (pre + dat));
                for (size_t y = 0; y < current_batch_size; y++) {
                  const auto idx = next_shard_to_send + y;
                  auto *dst = scratch.data() + y * (pre + dat);
                  std::memcpy(dst, shards.prefix(idx), pre);
                  std::memcpy(dst + pre, shards.data(idx), dat);
                }
                // §VR-LINK-REPAIR：告訴 hub 這一批是哪一幀、哪個 FEC block 的哪幾個 shard（它留一份，client 缺了就原樣補送）
                ::vr::multilink::video_meta_t meta;
                meta.frame = (uint32_t) packet->frame_index();
                meta.block = (uint8_t) blockIndex;
                meta.first_shard = (uint16_t) next_shard_to_send;
                meta.data_shards = (uint16_t) std::min<size_t>(shards.data_shards, UINT16_MAX);
                meta.total_shards = (uint16_t) std::min<size_t>(shards.size(), UINT16_MAX);
                // §PERF-1113（審查 05 第 8 項）：告訴 hub 這是不是這一幀的最後一批，送出執行緒送完時記下時刻（LAT10 用）
                const bool frame_end = (size_t) blockIndex + 1 == (size_t) fec_blocks_needed && (size_t) x + 1 == (size_t) shards.size();
                // §VR-PACE：整幀大約幾個封包（各 block 的 shard 數相同，最後一個 block 可能較少 → 略為高估，間隔略短，安全）
                const auto frame_pkts = (uint32_t) std::min<size_t>((size_t) fec_blocks_needed * shards.size(), UINT32_MAX);
                vr_links->send_video((const uint8_t *) scratch.data(), pre + dat, current_batch_size, &meta, frame_end, frame_pkts);
                if (session->flatMl && vr_links->take_link_lost()) {
                  session->bcastKey.mark();  // §ONE-LINK：斷線換線，中間的幀沒到；不等 client 的請求（它走的多半是斷掉的那條）
                }
              } else {
                // §BCAST-GUARD：單一路徑送出緩衝滿時要等。記下開始時刻（控制迴圈看得到「正在卡」），送完量耗時
                const auto sendT0 = std::chrono::steady_clock::now();
                session->video.bcastSendSinceUs.store(
                  std::max<long long>(1, std::chrono::duration_cast<std::chrono::microseconds>(sendT0.time_since_epoch()).count()),
                  std::memory_order_relaxed);
                // §VIDEO-SEND-DEADLINE：socket 是非阻塞的（start_broadcast），等多久由期限決定
                const auto sendDeadline = sendBudget.deadline(sendT0);
                auto sendResult = platf::send_batch_until(batch_info, sendDeadline);
                if (sendResult == platf::send_wait_e::failed) {
                  // Batched send is not available, so send each packet individually
                  BOOST_LOG(verbose) << "Falling back to unbatched send"sv;
                  sendResult = platf::send_wait_e::sent;
                  for (auto y = 0; y < current_batch_size; y++) {
                    auto send_info = platf::send_info_t {
                      shards.prefix(next_shard_to_send + y),
                      shards.prefixsize,
                      shards.data(next_shard_to_send + y),
                      shards.blocksize,
                      (uintptr_t) sock.native_handle(),
                      peer_address,
                      videoPeer.port(),
                      session->localAddress,
                    };

                    // 其他錯誤照舊：記 log（限頻）、繼續下一包；只有到期限才停
                    if (platf::send_until(send_info, sendDeadline) == platf::send_wait_e::timed_out) {
                      sendResult = platf::send_wait_e::timed_out;
                      break;
                    }
                  }
                }
                session->video.bcastSendSinceUs.store(0, std::memory_order_relaxed);
                const auto sendTook = std::chrono::steady_clock::now() - sendT0;
                sendBudget.note(sendTook);
                if (sendResult == platf::send_wait_e::timed_out) {
                  // 到期限：這一批（可能已送出一部分）與這一幀剩下的都不送。記成卡住（至少 k_stall，交給碼率控制與 STALL log）
                  sendBudget.cut();
                  frameStallMs = std::max<long long>(frameStallMs, std::max<long long>(sendBudget.used_ms(), ::bcast_guard::k_stall.count()));
                } else if (::bcast_guard::is_stall(sendTook)) {
                  frameStallMs = std::max<long long>(frameStallMs, std::chrono::duration_cast<std::chrono::milliseconds>(sendTook).count());
                }
              }
              frame_send_batch_latency_logger.second_point_now_and_log();

              // §VIDEO-SEND-DEADLINE：這一批到期限沒送完 → 不算實發、不推進節拍（下一幀不必為沒送的封包等）
              if (!sendBudget.is_cut()) {
                // §FRZ-GAP-CLAMP：記錄實發 shard 數（所有傳輸路徑共同點）
                session->video.videoShardsSentAccum.fetch_add(
                  current_batch_size, std::memory_order_relaxed);

                ratecontrol_group_packets_sent += current_batch_size;
                ratecontrol_frame_packets_sent += current_batch_size;
              }
              next_shard_to_send = x + 1;
            }
          }

          // remember this in case the next frame comes immediately
          ratecontrol_next_frame_start = ratecontrol_frame_start +
                                         std::chrono::duration_cast<std::chrono::nanoseconds>(1ms) *
                                           ratecontrol_frame_packets_sent / ratecontrol_packets_in_1ms;

          frame_network_latency_logger.second_point_now_and_log();

          BOOST_LOG(verbose) << "Sent Frame seq ["sv << packet->frame_index() << "] pts ["sv << timestamp
                             << "] shards ["sv << shards.size() << "/"sv << shards.percentage << "%]"sv
                             << (frame_is_dupe ? " Dupe" : "")
                             << (packet->is_idr() ? " Key" : "")
                             << (packet->after_ref_frame_invalidation ? " RFI" : "");

          // §ABR-ADAPT（第 2 期）：記下這一幀（目前送完的那個 block）的送出時間與位元組，最後一個 block 覆蓋成整幀送完的時間
          if (session->vr) {
            auto &slot = session->video.abrTx[packet->frame_index() & 2047];
            const auto send_complete_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            // 先作廢幀號再寫時間、最後發布新幀號：讀的一方不會拿到「舊幀號配新時間」
            slot.frame.store(0xFFFFFFFFu, std::memory_order_release);
            slot.us.store(send_complete_us, std::memory_order_relaxed);
            // §VIPLE-VR-LAT10：寫入各階段延遲時間戳
            slot.present_us.store(present_us, std::memory_order_relaxed);
            slot.enc_start_us.store(enc_start_us, std::memory_order_relaxed);
            slot.enc_end_us.store(enc_end_us, std::memory_order_relaxed);
            slot.first_send_us.store(first_send_us, std::memory_order_relaxed);
            slot.last_send_us.store(send_complete_us, std::memory_order_relaxed);
            slot.frame.store((uint32_t) packet->frame_index(), std::memory_order_release);
            session->video.abrTxBytes.fetch_add((uint64_t) shards.size() * shards.blocksize, std::memory_order_relaxed);  // 只算 payload（不含 RTP 標頭與加密前綴），和 client 的計法一致
          }

          ++blockIndex;
          lowseq += shards.size();
        });

        // §HOST-STALL：這一幀所有 FEC block 都交出去了（或到期限截斷）；記下時間點給相鄰影格判定
        const auto hostSendEndTp = std::chrono::steady_clock::now();
        const auto hostSendEndNs = host_stall::to_ns(hostSendEndTp);

        session->video.lowseq = lowseq;

        // §PACE-2D：分散的那段時間已經等過了，下一張（可能是別場的）不必再等這一張的節拍
        if (spreading) {
          const auto sentAt = std::chrono::steady_clock::now();
          if (spreadingForFlat) {
            session->video.flatPaceTx.note_paced(std::chrono::duration_cast<std::chrono::microseconds>(sentAt - ratecontrol_frame_start).count());
          }
          ratecontrol_next_frame_start = sentAt;
        }
        if (session->video.openingFirstFrame) {
          session->video.openingFirstFrame = false;  // §PACE-2D 開場：只分散第一張
        }

        // §BCAST-GUARD：這一幀在單一路徑上卡過 → 記 log（限頻）、交給碼率控制、之後要關鍵幀、接下來 1 秒丟掉佇列裡過舊的幀；
        // 平面多連線場次另外重新給一段丟幀寬限期（不要繼續塞那個 socket）。沒卡過的 2D 幀：有待處理的關鍵幀要求就在這裡送出
        {
          const auto doneNow = std::chrono::steady_clock::now();
          if (frameStallMs > 0) {
            // §VIDEO-SEND-DEADLINE：這一幀到期限、剩下的沒送 → client 少了東西，之後要關鍵幀
            if (sendBudget.is_cut()) {
              if (session->bcastCutFrames < UINT32_MAX) {
                ++session->bcastCutFrames;
              }
              if (session->vr) {
                session->bcastVrCut.note_cut(doneNow);
              } else {
                session->bcastKey.mark();
              }
            }
            if (const auto r = session->bcastStallLog.note(frameStallMs, doneNow); r.log) {
              BOOST_LOG(warning) << "[VIPLE-BCAST-STALL] video send on the single path blocked " << r.max_ms << " ms (" << r.count
                                 << " stall(s) >= " << ::bcast_guard::k_stall.count() << " ms since the last line; "
                                 << (session->vr ? "vr" : session->flatMl ? "flat multi-link fallback" : "flat")
                                 << "): local egress cannot drain"
                                 << (session->vr ? "" : ", reported to bitrate control, frames queued > 300 ms dropped for 1 s")
                                 << "; " << session->bcastCutFrames << " frame(s) cut at the send deadline ("
                                 << ::send_deadline::frame_budget(session->config.monitor.framerate).count() << " ms/frame)";
              session->bcastCutFrames = 0;
            }
            long long prev = session->video.bcastStallMs.load(std::memory_order_relaxed);
            while (prev < frameStallMs && !session->video.bcastStallMs.compare_exchange_weak(prev, frameStallMs, std::memory_order_relaxed)) {
            }
            if (!session->vr) {
              // 不在這裡要關鍵幀：期限內送完的卡頓，client 沒有少東西。真的丟了（上面到期限截斷的幀、下面 1 秒內的過舊幀、
              // 佇列整批清掉、多連線丟幀）才 mark。卡住本身就要 IDR 的話，host 走慢速 Wi-Fi 時「送 IDR 卡住→再要 IDR」會自我循環
              // 只有新的一段才重新起算「這段第一幀」：限速中每幀都卡到期限，原本每次卡住都清成 0，
              // 下一個過舊的幀又算第一幀 → 約每 100 ms 印一行（2.0.450 實測 4～5 秒 45 行）
              if (::bcast_guard::stale_episode_starts(doneNow, session->bcastStaleUntil)) {
                session->bcastStaleDropped = 0;
              }
              session->bcastStaleUntil = doneNow + ::bcast_guard::k_stale_window;
              if (session->flatMl) {
                session->bcastHold.restart_grace(doneNow);
              }
            }
          } else {
            // 卡住結束（這一幀順利送出）：上一行之後的累計還沒印、限頻窗也到了 → 印出來，不必等下一次卡住
            if (const auto r = session->bcastStallLog.flush(doneNow); r.log) {
              BOOST_LOG(info) << "[VIPLE-BCAST-STALL] send unblocked: " << r.count << " stall(s) >= " << ::bcast_guard::k_stall.count()
                              << " ms since the last line, longest " << r.max_ms << " ms ("
                              << (session->vr ? "vr" : session->flatMl ? "flat multi-link fallback" : "flat") << "); "
                              << session->bcastCutFrames << " frame(s) cut at the send deadline";
              session->bcastCutFrames = 0;
            }
            if (session->vr && session->bcastVrCut.pending()) {
              const auto asked_at = std::chrono::steady_clock::time_point {std::chrono::microseconds {session->clientRecoveryAskUs.load(std::memory_order_relaxed)}};
              if (session->bcastVrCut.on_frame_sent(packet->is_idr(), asked_at, doneNow)) {
                session->video.idr_events->raise(true);
                BOOST_LOG(info) << "[VIPLE-BCAST-STALL] vr: the client has not asked for a recovery within " << ::bcast_guard::k_vr_recovery_wait.count()
                                << " ms after frames were cut; keyframe requested (frame " << packet->frame_index() << ")";
              }
            }
            if (!session->vr && session->bcastKey.on_frame_sent(packet->is_idr(), doneNow)) {
              session->video.idr_events->raise(true);
              if (const auto r = session->bcastKeyLog.note(1, doneNow); r.log) {
                BOOST_LOG(info) << "[VIPLE-BCAST-STALL] recovered: keyframe requested (frame " << packet->frame_index() << ", " << r.count
                                << " request(s) since the last line)";
              }
            }
          }
        }

        // §VR-GAME-MV（M-MV2）：這一幀影像封包送完後，若附帶了遊戲內 MV 且 hub 協商了 F_GAME_MV，
        // 短等壓縮工作（完成且非空就切塊加密送出，ready 但 compressed 為空算失敗），
        // 這次實際等多久也記給 [VIPLE-VR-MV-TX] 10s 的 waitMaxUs。每 10 秒印一次該行。
        // §VR-GAME-MV-LATE：短等只給 300 µs（原本 Windows 2 ms 忙等、Linux 4 ms）。這條執行緒下一張還要送影像，
        // 等越短越好；實測工作只差一點點就好（逾時時 waitMaxUs 約 2.1～2.4 ms），逾時的改由背景補送執行緒
        // 在期限（一個串流幀）內送出，頭盔會等到該格非畫不可為止，所以晚幾毫秒到的向量照樣用得上。
        // 逾時當下不計 notReady：補送成功記 late=，最後放棄才經 note_mv_late_dropped() 計 notReady＋lateDrop=。
        if (vr_links && (vr_links->features() & VIPLE_VR_LINK_F_GAME_MV)) {
          if (packet->vr_meta.game_mv) {
            constexpr auto mv_wait_limit = 300us;
            const auto mv_wait_begin = std::chrono::steady_clock::now();
            const auto mv_state = packet->vr_meta.game_mv->wait_state(mv_wait_limit);
            const auto mv_wait_elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - mv_wait_begin).count();
            vr_links->note_mv_wait(static_cast<uint64_t>(mv_wait_elapsed > 0 ? mv_wait_elapsed : 0));
            // compressed 只有 state==ready 後才唯讀（完成端先寫 vector 再 release 設 state）：
            // 逾時（pending）時不可先讀它，否則會和完成端寫 vector 競態。短路保留原本的讀法。
            const bool mv_result_empty = mv_state == video::vr_game_mv_job_t::wait_state_t::ready && packet->vr_meta.game_mv->compressed.empty();
            const auto mv_disposition = ::vr::game_mv_late::disposition_of(mv_state, mv_result_empty);
            if (mv_disposition == ::vr::game_mv_late::wait_disposition_e::send_now) {
              const auto &comp = packet->vr_meta.game_mv->compressed;
              vr_links->send_mv(
                (uint32_t) packet->frame_index(),
                packet->vr_meta.game_mv_meta.k_step,
                packet->vr_meta.game_mv_meta.gain_q10,
                std::string_view {(const char *) comp.data(), comp.size()}
              );
            } else if (mv_disposition == ::vr::game_mv_late::wait_disposition_e::send_late) {
              int fps = session->config.monitor.framerate;
              int div = 1;
              if (session->vr) {
                const int d = session->vr->rate_div();
                if (d > 1) {
                  div = d;
                }
              }
              ::vr::game_mv_late::ticket_t ticket;
              ticket.frame = (uint32_t) packet->frame_index();
              ticket.k_step = packet->vr_meta.game_mv_meta.k_step;
              ticket.gain_q10 = packet->vr_meta.game_mv_meta.gain_q10;
              ticket.job = packet->vr_meta.game_mv;
              ticket.keep = vr_links_keep;
              ticket.deadline = std::chrono::steady_clock::now() + std::chrono::microseconds {::vr::game_mv_late::budget_us(fps, div)};
              const auto admitted = game_mv_late_sender.enqueue(std::move(ticket));
              if (admitted == ::vr::game_mv_late::admit_e::stopped || admitted == ::vr::game_mv_late::admit_e::invalid) {
                // 補送執行緒沒在跑（啟動失敗或廣播正在結束）：這一張不會送了，當逾時放棄計。
                // duplicate 是同一 hub 的同一幀已在佇列，那張會送，不計。
                vr_links->note_mv_late_dropped(false);
              }
            } else {
              // 失敗（state=failed 或 ready 但結果為空）分開記，不算逾時、也不進補送
              vr_links->note_mv_not_ready(true);
            }
          } else if (packet->vr_meta.game_mv_meta.repeat_marker) {
            // §VR-GAMEMV-HOLD：重送的舊遊戲幀，送 12 B codec 標頭標記（無資料）
            const auto marker = vr::mv_codec::make_repeat_marker();
            vr_links->send_mv(
              (uint32_t) packet->frame_index(),
              1,
              packet->vr_meta.game_mv_meta.gain_q10,
              std::string_view {reinterpret_cast<const char *>(marker.data()), marker.size()}
            );
          } else if (k_palvr_late_mv_enabled && packet->vr_meta.mv_seq_pending && packet->vr_meta.engine_frame_seq != 0 &&
                     session->config.monitor.captureSource == 2) {
            // §PALVR-LATE-MV：色幀已經送完。MV 晚到就補一包 T_MV，幀號用這一張。這裡不等。
            int fps = session->config.monitor.framerate;
            int div = 1;
            if (session->vr) {
              const int d = session->vr->rate_div();
              if (d > 1) {
                div = d;
              }
            }
            if (fps < 1) {
              fps = 72;
            }
            const int64_t budget_us = (2000000ll * static_cast<int64_t>(div)) / static_cast<int64_t>(fps);
            const uint16_t gain_q10 = packet->vr_meta.game_mv_meta.gain_q10 == 0 ? static_cast<uint16_t>(1024) : packet->vr_meta.game_mv_meta.gain_q10;
            ::vr::mv_late::enqueue(
              (uint32_t) packet->frame_index(),
              packet->vr_meta.engine_frame_seq,
              gain_q10,
              budget_us,
              vr_links_keep,
              &palvr_late_send_mv
            );
          }
          vr_links->maybe_log_mv_tx();
        }

        // §HOST-STALL：一張影格送完後記下這張與前一張的間隔；只有超過門檻才格式化一行
        {
          host_stall::frame_record_t cur {};
          cur.frame_index = packet->frame_index();
          cur.pop_ns = host_stall::to_ns(bcastPopTp);
          cur.first_send_ns = hostFirstSendNs;
          cur.send_end_ns = hostSendEndNs;
          cur.idr = packet->is_idr();
          cur.bitrate_kbps = session->video.adaptiveBitrateKbps.load(std::memory_order_relaxed);
          cur.rscale_epoch = hostStallLog->rscale_epoch();
          host_stall::recorder_t::encode_values_t enc {};
          if (hostStallLog->load_encode(cur.frame_index, enc)) {
            host_stall::apply_encode_values(cur, enc);
          } else {
            // 其他編碼器在 encode() 返回前就 raise 封包、或環狀紀錄已被較新影格覆寫時退回封包自帶時間點。
            // 封包也帶 ready／convert，真的缺的欄位才留 0（分類時才可能回 uncertain）。
            // 重複幀的時間戳在送出時已補成 ratecontrol_next_frame_start，要用補之前是否帶時間戳判斷新影像
            host_stall::packet_stage_t stage {};
            stage.had_timestamp = hostPacketHadTimestamp;
            stage.present_ns = host_stall::optional_to_ns(packet->frame_timestamp);
            stage.ready_ns = host_stall::optional_to_ns(packet->ready_timestamp);
            stage.convert_end_ns = host_stall::optional_to_ns(packet->convert_end_timestamp);
            stage.encode_start_ns = host_stall::optional_to_ns(packet->encode_start);
            stage.encode_end_ns = host_stall::optional_to_ns(packet->encode_end);
            const int div = session->vr ? std::max(1, session->vr->rate_div()) : 1;
            stage.period_ns = host_stall::frame_period_ns(session->config.monitor.framerate, session->config.monitor.framerateX100, div);
            stage.pose_fallback = session->vr && (packet->vr_meta.flags & VIPLE_VR_FF_POSE_FALLBACK) != 0;
            host_stall::apply_packet_stage(cur, stage);
          }
          const auto obs = hostStallLog->observe(cur);
          if (obs.stall && obs.print) {
            const auto ms = [](std::int64_t ns) {
              return static_cast<double>(ns) / 1e6;
            };
            const auto stage_text = [&]() -> std::string {
              if (!obs.uncertain) {
                return host_stall::stage_name(obs.stage);
              }
              return std::string("uncertain range=") + host_stall::stage_name(obs.stage_first) + ".." + host_stall::stage_name(obs.stage_last);
            };
            const auto span = [](std::int64_t a, std::int64_t b) -> std::int64_t {
              return (a > 0 && b > 0 && a >= b) ? a - b : 0;
            };
            const auto frame_line = [&](const host_stall::frame_record_t &r) {
              return std::format("f={} cap={:.1f} cv={:.1f} pre={:.1f} enc={:.1f} q={:.1f} pkt={:.1f} tx={:.1f} total={:.1f}",
                                 r.frame_index,
                                 ms(span(r.ready_ns, r.present_ns)),
                                 ms(span(r.convert_end_ns, r.ready_ns)),
                                 ms(span(r.encode_start_ns, r.convert_end_ns)),
                                 ms(span(r.encode_end_ns, r.encode_start_ns)),
                                 ms(span(r.pop_ns, r.encode_end_ns)),
                                 ms(span(r.first_send_ns, r.pop_ns)),
                                 ms(span(r.send_end_ns, r.first_send_ns)),
                                 ms(span(r.send_end_ns, r.present_ns)));
            };
            const auto &p = obs.prev;
            const auto &c = obs.cur;
            const bool idr = p.idr || c.idr;
            const bool bitrate = p.bitrate_changed || c.bitrate_changed || p.bitrate_kbps != c.bitrate_kbps;
            const bool rscale = p.rscale_epoch != c.rscale_epoch;
            const char *pose = !session->vr ? "n/a" : (c.pose_fallback ? "fallback" : "ok");
            BOOST_LOG(warning) << "[VIPLE-HOST-STALL] #" << obs.line_number
                               << " stage=" << stage_text()
                               << " gap=" << std::format("{:.1f}", ms(obs.gap_ns)) << "ms"
                               << " limit=" << std::format("{:.1f}", ms(obs.limit_ns)) << "ms"
                               << " period=" << std::format("{:.1f}", ms(c.period_ns)) << "ms"
                               << " | prev " << frame_line(p)
                               << " | cur " << frame_line(c)
                               << " | events idr=" << (idr ? 1 : 0)
                               << " bitrate=" << (bitrate ? 1 : 0)
                               << " rscale=" << (rscale ? 1 : 0)
                               << " pose=" << pose;
          }
        }
      } catch (const std::exception &e) {
        if (session) {
          session->video.hostStall.reset_chain();  // §HOST-STALL：例外中斷的廣播不跟前後影格配對
        }
        BOOST_LOG(error) << "Broadcast video failed "sv << utf_utils::acp_to_utf8(e.what());
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

  void audioBroadcastThread(udp::socket &sock) {
    auto shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);

    audio_packet_t audio_packet;
    fec::rs_t rs {reed_solomon_new(RTPA_DATA_SHARDS, RTPA_FEC_SHARDS)};
    crypto::aes_t iv(16);

    // For unknown reasons, the RS parity matrix computed by our RS implementation
    // doesn't match the one Nvidia uses for audio data. I'm not exactly sure why,
    // but we can simply replace it with the matrix generated by OpenFEC which
    // works correctly. This is possible because the data and FEC shard count is
    // constant and known in advance.
    const unsigned char parity[] = {0x77, 0x40, 0x38, 0x0e, 0xc7, 0xa7, 0x0d, 0x6c};
    memcpy(rs.get()->p, parity, sizeof(parity));

    audio_packet.rtp.header = 0x80;
    audio_packet.rtp.packetType = 97;
    audio_packet.rtp.ssrc = 0;

    // Audio traffic is sent on this thread
    platf::set_thread_name("stream::audioBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    // [VIPLE-PERF] Reuse scratch buffer across audio packets — avoids
    // repeated heap alloc/free (one per data packet + one per FEC shard).
    std::vector<uint8_t> audioScratch;

    // §Q.r1 diag: 確認 audioBroadcast 進入 pop 等待
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q.r1 audioBroadcast: waiting for packets"
                    << " queue=" << (packets ? "OK" : "NULL")
                    << " shutdown=" << (shutdown_event->peek() ? "YES" : "NO");

    while (auto packet = packets->pop()) {
      // §Q.r1 diag: 在 shutdown check 之前
      {
        static bool entered_once = false;
        if (!entered_once) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q.r1 audioBroadcast: FIRST PACKET"
                          << " mpquic_enabled=" << config::stream.mpquic_enabled
#ifdef VIPLE_MPQUIC
                          << " VIPLE_MPQUIC=ON"
                          << " g_listener=" << (quic_server::g_listener ? "OK" : "NULL")
#else
                          << " VIPLE_MPQUIC=OFF"
#endif
                          ;
          entered_once = true;
        }
      }

      if (shutdown_event->peek()) {
        break;
      }

      TUPLE_2D_REF(channel_data, packet_data, *packet);
      auto session = (session_t *) channel_data;
      // §REVIEW-1213 H9：同影像（第一次碰 session 之前確認這一場還沒被 join）
      const auto bcastHold = g_bcastGates.enter(session);
      if (!bcastHold) {
        continue;
      }

      // §AUDIO-FEC-DELAY：每場音訊只在第一個封包時印一次；沒協商成功不印
      if (session->config.audioFecDelay && !session->audio.fecDelayLogged) {
        session->audio.fecDelayLogged = true;
        const int duration = session->config.audio.packetDuration;
        BOOST_LOG(info) << "[VIPLE-AUDIO-FEC] parity delayed by "sv << audio_fec_delay_ms(0, duration)
                        << '/' << audio_fec_delay_ms(RTPA_FEC_SHARDS - 1, duration) << " ms"sv;
      }

      auto sequenceNumber = session->audio.sequenceNumber;
      auto timestamp = session->audio.timestamp;

      *(std::uint32_t *) iv.data() = util::endian::big<std::uint32_t>(session->audio.avRiKeyId + sequenceNumber);

      auto &shards_p = session->audio.shards_p;

      auto bytes = encode_audio(session->config.encryptionFlagsEnabled & SS_ENC_AUDIO, packet_data, shards_p[sequenceNumber % RTPA_DATA_SHARDS], iv, session->audio.cipher);
      if (bytes < 0) {
        BOOST_LOG(error) << "Couldn't encode audio packet"sv;
        break;
      }

      BOOST_LOG(verbose) << "Audio [seq "sv << sequenceNumber << ", pts "sv << timestamp << "] ::  send..."sv;

      audio_packet.rtp.sequenceNumber = util::endian::big(sequenceNumber);
      audio_packet.rtp.timestamp = util::endian::big(timestamp);

      session->audio.sequenceNumber++;
      session->audio.timestamp += session->config.audio.packetDuration;

      // §LOGFIX-1215 LD-038／LD-007：每個 datagram 的去向都記一筆（音訊心跳 0x5512 與下面的丟包 log 用）
      auto &audioTx = session->audio.tx;
      audioTx.lastSeq.store(sequenceNumber, std::memory_order_relaxed);
      [[maybe_unused]] const auto note_quic = [&audioTx](bool accepted) {
        audioTx.encoded.fetch_add(1, std::memory_order_relaxed);
        (accepted ? audioTx.toQuic : audioTx.quicRefused).fetch_add(1, std::memory_order_relaxed);
      };
      const auto note_udp = [&audioTx](bool sent) {
        audioTx.encoded.fetch_add(1, std::memory_order_relaxed);
        (sent ? audioTx.udp : audioTx.dropped).fetch_add(1, std::memory_order_relaxed);
      };

      auto audioPeer = peer_snapshot(session, socket_e::audio);
      auto peer_address = audioPeer.address();
      try {
#ifdef VIPLE_MPQUIC
        // §K.5 fix: 同 video 路徑 — 以 QUIC session 存在與否決定
        // §AUDIO-QUIC-CACHE：每 100 ms 才重新查一次
        std::shared_ptr<quic_server::QuicSession> quicAudioSession;
        if (config::stream.mpquic_enabled && quic_server::g_listener) {
          auto nowAq = std::chrono::steady_clock::now();
          if (nowAq - session->audio.quicCacheAt >= 100ms) {
            session->audio.quicCache = quic_session_for(session,
                audioPeer.address());
            session->audio.quicCacheAt = nowAq;
            // §LOGFIX-1215 LD-007：音訊與影像各用自己的 peer 位址查 QUIC 連線，而略過 UDP ping（§Q-REMOTE R.1）時
            // 音訊的位址不會更新。音訊這邊查不到、又不知道 client 的 UDP 連接埠時，封包原本只能丟掉；
            // 同一場只有一條 QUIC 連線，改用影像位址查到的那一條。只在「否則一定會丟」時才這樣做，VR 場次不動。
            bool viaVideoPeer = false;
            if (!session->audio.quicCache && !session->vr && !session->flatMl &&
                audioPeer.port() == 0 && session->audio.learnedPort.load() == 0) {
              session->audio.quicCache = quic_session_for(session, peer_snapshot(session, socket_e::video).address());
              viaVideoPeer = session->audio.quicCache != nullptr;
            }
            if (viaVideoPeer != session->audio.quicViaVideoPeer) {
              session->audio.quicViaVideoPeer = viaVideoPeer;
              if (viaVideoPeer) {
                BOOST_LOG(warning) << "[VIPLE-AUDIO-TX] no QUIC connection under the audio peer address and no UDP port known:"
                                      " sending audio on the QUIC connection found under the video peer address"sv;
              }
            }
          }
          quicAudioSession = session->audio.quicCache;
        }
        const bool use_quic_audio = (quicAudioSession != nullptr) && !session->flatMl;  // §FLAT-ML
        audioTx.viaQuic.store(use_quic_audio, std::memory_order_relaxed);
        {
          // §K.5-LOG-FIX (review)：此區塊在 per-packet 迴圈內（~200/s），
          // 原本無節流（註解誤寫「不用 static」）會在整場串流洪水百 MB
          // log + audio 熱路徑 heap 配置。改為僅在 session 狀態轉變時印。
          // §K.5-PER-SESSION（2026-12-06）：狀態記在 session 裡（每場重設），規則仍是「第一次＋狀態轉變」
          const bool found = (quicAudioSession != nullptr);
          if (session->audio.k5Log.note(found)) {
            auto audioAddr = audioPeer.address();
            const uint16_t audioPeerPort = audioPeer.port() != 0 ? audioPeer.port() : session->audio.learnedPort.load();
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.5 diag: audio peer="
                            << audioAddr.to_string()
                            << " port=" << audioPeerPort
                            << " id=" << (session->viple_stream_id.empty() ? "-" : session->viple_stream_id.c_str())
                            << " is_v4=" << audioAddr.is_v4()
                            << " is_v6=" << audioAddr.is_v6()
                            << " session=" << (found ? "FOUND" : "NULL")
                            << " listener=" << (quic_server::g_listener ? "OK" : "NULL");
          }
        }
        if (use_quic_audio) {
          static bool logged_once = false;
          if (!logged_once) {
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.5 audio routing via QUIC datagram (peer="
                            << audioPeer.address().to_string() << ")";
            logged_once = true;
          }
        }
#else
        const bool use_quic_audio = false;
#endif
        const auto tunnel_keep = session->get_tunnel();  // §REVIEW-1103
        const bool use_tunnel =
          !use_quic_audio &&
          tunnel_keep &&
          tunnel_keep->carrier() != udp_tunnel::Carrier::NONE &&
          tunnel_keep->carrier() != udp_tunnel::Carrier::DIRECT;
        const uint16_t server_audio_port = net::map_port(AUDIO_STREAM_PORT);
        // §AUDIO-PORT-LEARN：R.1 略過 ping 時 peer.port()==0，改用背景學到的 port；
        // 兩者都沒有就先不走 UDP／通道（送往 port 0 只是白丟）
        const uint16_t audio_port = audioPeer.port() != 0 ?
                                    audioPeer.port() : session->audio.learnedPort.load();
        // §VR-MULTILINK：有連線可用時，音訊在每條連線各送一份，原本的單一路徑暫停
        const auto vr_links_keep = session->vrLinks;
        auto *const vr_links = (!use_quic_audio && !use_tunnel) ? vr_links_keep.get() : nullptr;
        const bool use_links = vr_links && vr_links->active();

        // §AUDIO-HOLD（2026-12-06）：平面多連線場次，比照影像的 §BCAST-GUARD。多連線曾經可用、現在短暫不可用（本機出口被掐住時
        // PONG 晚到，2 s 就判不可用）時，不退回單一路徑（v443 實測：限速期間退回去，音訊執行緒卡在那個 socket 40 秒以上），
        // 改送「最近 1 秒收過 client PING」的連線（非阻塞，一條都沒有就不送）。超過寬限期（PING 還在進來 10 s、沒有 1 s）
        // 才退回單一路徑。VR 場次行為不變
        bool hold_links = false;
        if (vr_links && session->flatMl && !session->vr) {
          const auto holdNow = std::chrono::steady_clock::now();
          const bool pingsArriving = !use_links && vr_links->any_ping_within(::bcast_guard::k_ping_recent_ms);
          const auto hs = session->audio.linksHold.step(use_links, pingsArriving, holdNow);
          if (hs.hold_start) {
            BOOST_LOG(info) << "[VIPLE-AUDIO-HOLD] multi-link not usable (client PINGs "
                            << (pingsArriving ? "still arriving" : "not arriving")
                            << "): audio goes only to links with a recent PING instead of the single path (up to "
                            << (pingsArriving ? ::bcast_guard::k_links_grace : ::bcast_guard::k_links_grace_silent).count() << " ms)";
          }
          if (hs.fallback_start) {
            BOOST_LOG(warning) << "[VIPLE-AUDIO-HOLD] multi-link still not usable (client PINGs "
                               << (pingsArriving ? "still arriving" : "not arriving") << "): audio falls back to the single path";
          }
          if (hs.hold_end) {
            BOOST_LOG(info) << "[VIPLE-AUDIO-HOLD] multi-link usable again after " << hs.inactive_ms << " ms, "
                            << hs.dropped << " audio packet(s) were sent only to links with a recent PING";
          }
          hold_links = hs.route == ::bcast_guard::route_e::drop;
        }

        // §AUDIO-FEC-DELAY：把「送一個音訊 datagram」抽成一個 lambda，資料包、立刻送的同位包、
        // 延後送的同位包都共用同一組路徑與計數（QUIC、通道、多連線、單一 UDP；note_quic／note_udp 不變）。
        const auto send_audio_datagram = [&](const void *header, std::size_t header_size,
                                             const std::uint8_t *payload, std::size_t payload_size) {
#ifdef VIPLE_MPQUIC
          if (use_quic_audio) {
            audioScratch.resize(header_size + payload_size);
            std::memcpy(audioScratch.data(), header, header_size);
            std::memcpy(audioScratch.data() + header_size, payload, payload_size);
            note_quic(quicAudioSession && quicAudioSession->sendDatagramScheduled(
                                                0x02, audioScratch.data(), audioScratch.size(),
                                                config::stream.mpquic_scheduler));
            return;
          }
#endif
          if (use_tunnel) {
            audioScratch.resize(header_size + payload_size);
            std::memcpy(audioScratch.data(), header, header_size);
            std::memcpy(audioScratch.data() + header_size, payload, payload_size);
            if (audio_port != 0) {
              tunnel_keep->send(server_audio_port, audio_port,
                                audioScratch.data(), audioScratch.size());
            }
            note_udp(audio_port != 0);
            return;
          }
          if (use_links || hold_links) {
            vr_links->send_audio((const uint8_t *) header, header_size, payload, payload_size, hold_links);
            note_udp(true);
            return;
          }
          auto send_info = platf::send_info_t {
            (const char *) header,
            header_size,
            (const char *) payload,
            payload_size,
            (uintptr_t) sock.native_handle(),
            peer_address,
            audio_port,
            session->localAddress,
          };
          if (audio_port != 0) {
            // §AUDIO-NOWAIT（2026-12-06）：送出緩衝滿就丟這一包，不等（音訊是即時資料，等到的也是舊的）
            platf::send_nowait(send_info);
          }
          note_udp(audio_port != 0);
        };

        send_audio_datagram(&audio_packet, sizeof(audio_packet),
                            shards_p[sequenceNumber % RTPA_DATA_SHARDS], (std::size_t) bytes);

        // §AUDIO-FEC-DELAY：上一組的同位包跟在這一組指定的資料包後面送（資料包已先送出）
        if (session->config.audioFecDelay) {
          auto &fecDelay = session->audio.fecDelay;
          for (auto x = 0; x < RTPA_FEC_SHARDS; ++x) {
            if (fecDelay.pending[x] &&
                sequenceNumber % RTPA_DATA_SHARDS == audio_fec_delay_follow_index(x, session->config.audio.packetDuration)) {
              fecDelay.pending[x] = false;
              send_audio_datagram(&fecDelay.packet[x], sizeof(fecDelay.packet[x]), fecDelay.data[x].data(), fecDelay.bytes);
              BOOST_LOG(verbose) << "Audio FEC ["sv << fecDelay.baseSequenceNumber << ' ' << x << "] ::  send..."sv;
            }
          }
        }

        auto &fec_packet = session->audio.fec_packet;
        // initialize the FEC header at the beginning of the FEC block
        if (sequenceNumber % RTPA_DATA_SHARDS == 0) {
          fec_packet.fecHeader.baseSequenceNumber = util::endian::big(sequenceNumber);
          fec_packet.fecHeader.baseTimestamp = util::endian::big(timestamp);
        }

        // generate parity shards at the end of the FEC block
        if ((sequenceNumber + 1) % RTPA_DATA_SHARDS == 0) {
          reed_solomon_encode(rs.get(), shards_p.begin(), RTPA_TOTAL_SHARDS, bytes);

          for (auto x = 0; x < RTPA_FEC_SHARDS; ++x) {
            fec_packet.rtp.sequenceNumber = util::endian::big<std::uint16_t>(sequenceNumber + x + 1);
            fec_packet.fecHeader.fecShardIndex = x;

            // §AUDIO-FEC-DELAY：協商成功時先複製起來（shards_p／fec_packet 下一組就會被覆寫），
            // 等下一組的指定資料包送出之後再送；緩衝固定在 session 裡，不配置記憶體。
            if (session->config.audioFecDelay && audio_fec_delay_follow_index(x, session->config.audio.packetDuration) >= 0) {
              auto &fecDelay = session->audio.fecDelay;
              const auto shardBytes = (std::size_t) bytes;
              if (shardBytes <= fecDelay.data[x].size()) {
                fecDelay.packet[x] = fec_packet;
                std::memcpy(fecDelay.data[x].data(), shards_p[RTPA_DATA_SHARDS + x], shardBytes);
                fecDelay.baseSequenceNumber = (std::uint16_t) (sequenceNumber & ~(RTPA_DATA_SHARDS - 1));
                fecDelay.bytes = shardBytes;
                fecDelay.pending[x] = true;
                continue;
              }
            }

            send_audio_datagram(&fec_packet, sizeof(fec_packet),
                                shards_p[RTPA_DATA_SHARDS + x], (std::size_t) bytes);
            BOOST_LOG(verbose) << "Audio FEC ["sv << (sequenceNumber & ~(RTPA_DATA_SHARDS - 1)) << ' ' << x << "] ::  send..."sv;
          }
        }

        // §LOGFIX-1215 LD-007：送出端丟包以前不留痕跡。第一次馬上印，之後持續丟包時每 10 秒一行（帶累計數）
        {
          const std::uint64_t refusedTotal = audioTx.quicRefused.load(std::memory_order_relaxed);
          const std::uint64_t noPortTotal = audioTx.dropped.load(std::memory_order_relaxed);
          if (refusedTotal + noPortTotal != session->audio.dropLog.logged_total &&
              session->audio.dropLog.due(refusedTotal + noPortTotal, audio::capture_clock_ms())) {
            BOOST_LOG(warning) << "[VIPLE-AUDIO-TX] dropped audio datagrams: reason="sv
                               << (use_quic_audio ? "quic-not-ready"sv : "no-client-port"sv)
                               << " quicRefused="sv << refusedTotal << " noPort="sv << noPortTotal
                               << " encoded="sv << audioTx.encoded.load(std::memory_order_relaxed)
                               << " via="sv << (use_quic_audio ? "quic"sv : (use_tunnel ? "tunnel"sv : "udp"sv))
                               << " id="sv << (session->viple_stream_id.empty() ? "-" : session->viple_stream_id.c_str());
          }
        }
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Broadcast audio failed "sv << utf_utils::acp_to_utf8(e.what());
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

  int start_broadcast(broadcast_ctx_t &ctx) {
    auto address_family = net::get_effective_address_family(net::af_from_enum_string(config::sunshine.address_family));
    auto protocol = address_family == net::IPV4 ? udp::v4() : udp::v6();
    auto control_port = net::map_port(CONTROL_PORT);
    auto video_port = net::map_port(VIDEO_STREAM_PORT);
    auto audio_port = net::map_port(AUDIO_STREAM_PORT);

    if (ctx.control_server.bind(address_family, control_port)) {
      BOOST_LOG(error) << "Couldn't bind Control server to port ["sv << control_port << "], likely another process already bound to the port"sv;

      return -1;
    }

    boost::system::error_code ec;
    ctx.video_sock.open(protocol, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't open socket for Video server: "sv << util::error_message_utf8(ec);

      return -1;
    }

    // Set video socket send buffer size (SO_SENDBUF) to 1MB
    try {
      ctx.video_sock.set_option(boost::asio::socket_base::send_buffer_size(1024 * 1024));
    } catch (...) {
      BOOST_LOG(error) << "Failed to set video socket send buffer size (SO_SENDBUF)";
    }

    // §VIDEO-SEND-DEADLINE（2026-12-06）：影像的單一路徑送出要有期限（一幀最多等 max(100 ms, 約 2 個幀週期)）。
    // Windows 的 WSASendMsg 沒有逐次不等的旗標，socket 必須是非阻塞的；platf::send_batch_until／send_until 在緩衝滿時
    // 自己 poll 等到可寫或期限到。Linux／macOS 另用 MSG_DONTWAIT，設這個不影響行為。
    // 送出緩衝維持 1 MB（瞬間突發先由它吸收）。接收是 async_receive_from，不受非阻塞模式影響
    ctx.video_sock.non_blocking(true, ec);
    if (ec) {
      BOOST_LOG(warning) << "Couldn't make the Video socket non-blocking: "sv << util::error_message_utf8(ec);
      ec.clear();
    }

    auto bind_addr_str = net::get_bind_address(address_family);
    const auto bind_addr = boost::asio::ip::make_address(bind_addr_str, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Invalid bind address: "sv << bind_addr_str << " - " << util::error_message_utf8(ec);
      return -1;
    }

    ctx.video_sock.bind(udp::endpoint(bind_addr, video_port), ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't bind Video server to port ["sv << video_port << "]: "sv << util::error_message_utf8(ec);

      return -1;
    }

    ctx.audio_sock.open(protocol, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't open socket for Audio server: "sv << util::error_message_utf8(ec);

      return -1;
    }

    ctx.audio_sock.bind(udp::endpoint(bind_addr, audio_port), ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't bind Audio server to port ["sv << audio_port << "]: "sv << util::error_message_utf8(ec);

      return -1;
    }

    // §AUDIO-NOWAIT（2026-12-06）：音訊的單一路徑送出不可以阻塞。原本是阻塞 socket、系統預設送出緩衝：本機出口被掐住時
    // 音訊執行緒卡在一次送出裡 40 秒以上，限速解除後還在放舊封包（v443 實測）。改成非阻塞（Windows 的 WSASendMsg 靠這個；
    // Linux／macOS 另由 platf::send_nowait 不等 POLLOUT）＋小的送出緩衝（64 KB：立體聲約 0.5 秒），送不出去就丟。
    // 接收是 async_receive_from，不受非阻塞模式影響
    ctx.audio_sock.non_blocking(true, ec);
    if (ec) {
      BOOST_LOG(warning) << "Couldn't make the Audio socket non-blocking: "sv << util::error_message_utf8(ec);
      ec.clear();
    }
    ctx.audio_sock.set_option(boost::asio::socket_base::send_buffer_size(64 * 1024), ec);
    if (ec) {
      BOOST_LOG(warning) << "Failed to set Audio socket send buffer size (SO_SNDBUF): "sv << util::error_message_utf8(ec);
      ec.clear();
    }

    ctx.message_queue_queue = std::make_shared<message_queue_queue_t::element_type>(30);

#ifdef VIPLE_MPQUIC
    // Start QUIC listener if MP-QUIC is enabled
    if (config::stream.mpquic_enabled) {
      auto listener = new quic_server::QuicListener();
      // §F3 註冊點 B：QUIC 連線一建立（IO 執行緒 callback_ready）就對上
      // 對應的 session 註冊 recv handler。必須在 start() 之前設定——
      // _sessionCallback 由 IO 執行緒無鎖讀取，start 之後再設是 data race。
      listener->setSessionCallback(
          [listener](std::shared_ptr<quic_server::QuicSession> qs) {
            quic_f3_on_quic_ready(listener, qs);
          });
      if (listener->start(
              config::stream.mpquic_port,
              config::nvhttp.cert,
              config::nvhttp.pkey)) {
        quic_server::g_listener = listener;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] Listener started on port "
                        << config::stream.mpquic_port;
      } else {
        BOOST_LOG(error) << "[VIPLE-MPQUIC] Failed to start listener";
        delete listener;
      }
    }
#endif

    ctx.video_thread = std::thread {videoBroadcastThread, std::ref(ctx.video_sock)};
    ctx.audio_thread = std::thread {audioBroadcastThread, std::ref(ctx.audio_sock)};
    ctx.control_thread = std::thread {controlBroadcastThread, &ctx.control_server};

    ctx.recv_thread = std::thread {recvThread, std::ref(ctx)};

    return 0;
  }

  void end_broadcast(broadcast_ctx_t &ctx) {
#ifdef VIPLE_MPQUIC
    // Stop QUIC listener。§REVIEW-1207：這裡只 stop（IO 執行緒結束、session 清空，之後 getSession 回 nullptr、
    // wake 無作用，都還是安全的）；delete 要等下面影像／音訊／控制執行緒都 join 完——它們在收到
    // broadcast_shutdown 之前還可能正在 g_listener->getSession()／wake()，先 delete 就是 use-after-free。
    if (quic_server::g_listener) {
      quic_server::g_listener->stop();
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Listener stopped";
    }
#endif

    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

    broadcast_shutdown_event->raise(true);

    auto video_packets = mail::man->queue<video::packet_t>(mail::video_packets);
    auto audio_packets = mail::man->queue<audio::packet_t>(mail::audio_packets);

    // Minimize delay stopping video/audio threads
    video_packets->stop();
    audio_packets->stop();

    ctx.message_queue_queue->stop();
    ctx.io_context.stop();

    ctx.video_sock.close();
    ctx.audio_sock.close();

    video_packets.reset();
    audio_packets.reset();

    BOOST_LOG(debug) << "Waiting for main listening thread to end..."sv;
    ctx.recv_thread.join();
    BOOST_LOG(debug) << "Waiting for main video thread to end..."sv;
    ctx.video_thread.join();
    BOOST_LOG(debug) << "Waiting for main audio thread to end..."sv;
    ctx.audio_thread.join();
    BOOST_LOG(debug) << "Waiting for main control thread to end..."sv;
    ctx.control_thread.join();
#ifdef VIPLE_MPQUIC
    // §REVIEW-1207：用到 g_listener 的廣播執行緒都結束了才釋放
    if (quic_server::g_listener) {
      delete quic_server::g_listener;
      quic_server::g_listener = nullptr;
    }
#endif
    // §HOTSPOT-JOIN（2026-11-26）：控制執行緒已經結束，不會再拉起熱點背景執行緒。
    // 只有整個 server 在關才在這裡匯合。平常最後一場結束也會進來，那時去等 Wi-Fi 會拖住下一場。
    // 廣播早就拆掉、執行緒還在睡的情況，由 atexit 在靜態物件解構前匯合。
    if (auto shutdown_event = mail::man->event<bool>(mail::shutdown); shutdown_event->peek()) {
      hotspot_bg_join();
    }
    BOOST_LOG(debug) << "All broadcasting threads ended"sv;

    broadcast_shutdown_event->reset();
  }

  int recv_ping(session_t *session, decltype(broadcast)::ptr_t ref, socket_e type, std::string_view expected_payload, udp::endpoint &peer, std::chrono::milliseconds timeout) {
    auto messages = std::make_shared<message_queue_t::element_type>(30);
    av_session_id_t session_id = std::string {expected_payload};

    // Only allow matches on the peer address for legacy clients
    if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
      ref->message_queue_queue->raise(type, peer.address(), messages);
    }
    ref->message_queue_queue->raise(type, session_id, messages);

    // VipleStream: if/when a relay tunnel becomes active for this
    // session, route inbound tunnel datagrams for our local video /
    // audio port onto the same message queue. The synthetic
    // udp::endpoint carries the client's logical port in `src_port` so
    // the outbound send path can address the same peer over the tunnel.
    //
    // The tunnel is allocated asynchronously when the client's
    // `udp_tunnel_allocate` lands on the relay, so we re-check each
    // wait iteration and install the handler the moment it appears.
    const uint16_t local_port = (type == socket_e::video) ?
        net::map_port(VIDEO_STREAM_PORT) : net::map_port(AUDIO_STREAM_PORT);
    bool tunnel_handler_registered = false;
    std::shared_ptr<tunnel_session::TunnelSession> handler_owner;
    auto try_register_tunnel_handler = [&]() {
      if (tunnel_handler_registered) return;
      auto tun = session->get_tunnel();  // §REVIEW-1103
      if (!tun) return;
      auto c = tun->carrier();
      if (c == udp_tunnel::Carrier::NONE ||
          c == udp_tunnel::Carrier::DIRECT) return;
      tun->set_handler(local_port,
        [messages](const uint8_t *data, size_t len, uint16_t src_port) {
          udp::endpoint fake_peer(asio::ip::make_address("127.0.0.1"), src_port);
          messages->raise(fake_peer,
                          std::string{reinterpret_cast<const char *>(data), len});
        });
      handler_owner = tun;
      tunnel_handler_registered = true;
      BOOST_LOG(info) << "[TUNNEL] recv_ping tunnel handler attached for port "
                      << local_port;
    };
    try_register_tunnel_handler();

    auto fg = util::fail_guard([&]() {
      messages->stop();

      // remove message queue from session
      if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
        ref->message_queue_queue->raise(type, peer.address(), nullptr);
      }
      ref->message_queue_queue->raise(type, session_id, nullptr);

      if (tunnel_handler_registered && handler_owner) {
        // §REVIEW-1103：拆掉自己裝上的那一份（session->tunnel 可能已被 reset）
        handler_owner->set_handler(local_port, {});
      }
    });

    auto start_time = std::chrono::steady_clock::now();
    auto current_time = start_time;

    // Poll interval chosen short enough to pick up an asynchronously
    // created tunnel (notify handler → session::tunnel) within a few
    // hundred milliseconds of the client's `udp_tunnel_allocate`.
    constexpr auto TUNNEL_POLL = std::chrono::milliseconds(200);

    while (current_time - start_time < config::stream.ping_timeout) {
      // §M01-D H1 2026-09-23：session 已被 stop（例如同一 client 重開時被
      // §M01-D supersede、/cancel、takeover）就立刻放棄等待。舊版迴圈只看
      // 時間：client 在 ANNOUNCE 之後、第一個 UDP ping 之前被殺時，video／
      // audio 執行緒會一直卡到 ping_timeout 才結束，在 HTTP 執行緒上 join
      // 的 /resume 因此被拖慢最多 ping_timeout（預設 10 s）；ping_timeout
      // 設得比 10 s 長時更會觸發 join 的 Hang detector（debug_trap）。
      // 每個 200 ms slice 檢查一次，join 最多多等一個 slice。
      if (session->shutdown_event->peek()) {
        BOOST_LOG(info) << "[VIPLE-MULTI] §M01-D recv_ping aborted — session stopping before first "
                        << (type == socket_e::video ? "video"sv : "audio"sv) << " ping"sv;
        return -1;
      }

      try_register_tunnel_handler();

      auto delta_time = current_time - start_time;
      auto remaining = config::stream.ping_timeout - delta_time;
      auto slice = std::min<std::chrono::milliseconds>(
        std::chrono::duration_cast<std::chrono::milliseconds>(remaining),
        TUNNEL_POLL);

      auto msg_opt = messages->pop(slice);
      if (!msg_opt) {
        // Timeout on this slice. If we're still within the overall
        // budget, loop around so try_register_tunnel_handler runs
        // again; otherwise fall out below.
        current_time = std::chrono::steady_clock::now();
        continue;
      }

      TUPLE_2D_REF(recv_peer, msg, *msg_opt);
      if (msg.find(expected_payload) != std::string::npos) {
        // Match the new PING payload format
        BOOST_LOG(debug) << "Received ping [v2] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) && msg == "PING"sv) {
        // Match the legacy fixed PING payload only if the new type is not supported
        BOOST_LOG(debug) << "Received ping [v1] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else {
        BOOST_LOG(debug) << "Received non-ping from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
        current_time = std::chrono::steady_clock::now();
        continue;
      }

      // Update connection details.
      // §REVIEW-1215 R022：tunnel 進來的 PING 以 127.0.0.1:src_port 合成；只學 port、保留原本的 client 位址，
      // 免得 tunnel 消失退回直連或 QUIC getSession 讀到 loopback（舊碼連 fail_guard 清理 legacy 對照鍵都會擦錯）。
      if (recv_peer.address().is_loopback() && !peer.address().is_loopback()) {
        peer.port(recv_peer.port());
      } else {
        peer = recv_peer;
      }
      return 0;
    }

    BOOST_LOG(error) << "Initial Ping Timeout"sv;
    return -1;
  }

  void videoThread(session_t *session) {
    platf::set_thread_name("session::video");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    auto ref = broadcast.ref();
    udp::endpoint videoPeer = peer_snapshot(session, socket_e::video);
    auto error = recv_ping(session, ref, socket_e::video, session->video.ping_payload, videoPeer, config::stream.ping_timeout);
    if (error < 0) {
      return;
    }
    peer_publish(session, socket_e::video, videoPeer);

    // Enable local prioritization and QoS tagging on video traffic if requested by the client
    auto address = videoPeer.address();
    session->video.qos = platf::enable_socket_qos(ref->video_sock.native_handle(), address, videoPeer.port(), platf::qos_data_type_e::video, session->config.videoQosType != 0);

    // §REVIEW-1103：configuredBitrateKbps／autoAdjustBitrate／vrAbrFast 的初始化移到 session::start
    // （啟動執行緒、加入 control 迴圈的 session 清單之前），不再在這裡無鎖發布給 control 執行緒。

    BOOST_LOG(debug) << "Start capturing Video"sv;
#if defined(_WIN32) || defined(__linux__)
    // 沒補幀的場次只有設定顯示器時走到 begin()／begin_desktop() 的才會真的量（沒有目標就什麼都不做）
    // §FRUC-HOSTHZ：兩倍補幀的場次記下這個遊戲吃多少顯示卡，下一場決定主機螢幕要不要開到補完之後的更新率
    const auto &mon = session->config.monitor;
    const fruc_display_learn::watch_t load_watch {!session->vr && (mon.flatFrucSrv == 0 || fruc_display_rate::multiplier(mon.framerate, true, mon.flatFrucTriple, true) == 2)};
#endif
    video::capture(session->mail, session->config.monitor, session);
  }

  void audioThread(session_t *session) {
    platf::set_thread_name("session::audio");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    auto ref = broadcast.ref();
    udp::endpoint audioPeer = peer_snapshot(session, socket_e::audio);

#ifdef VIPLE_MPQUIC
    // §Q-REMOTE Fix R.1: QUIC 模式下跳過 UDP audio ping 等待。
    // 遠端 (Tailscale/WAN) 連線只有 QUIC port 打洞成功，UDP 48000 不通
    // → recv_ping() timeout → audioBroadcastThread 直接 return → 零音訊。
    // QUIC session 存在即可確認 client reachability，不需要 UDP ping。
    bool quicAudioBypass = false;
    if (config::stream.mpquic_enabled && quic_server::g_listener) {
      auto quicSess = quic_session_for(session,
          audioPeer.address());
      if (quicSess && quicSess->isReady()) {
        quicAudioBypass = true;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-REMOTE Fix R.1: QUIC audio session "
            << "active (peer=" << audioPeer.address().to_string()
            << ") — skipping UDP audio ping, entering capture directly";
      }
    }
    // §AUDIO-PORT-LEARN：略過 ping 時在背景繼續等 client 的 UDP audio ping，學到 port 就記下
    //（只寫 learnedPort，不碰 audio.peer——送出端同時在讀它）。session 結束時 recv_ping 會因
    // shutdown_event 返回 -1，下面 join。
    std::thread audioPortLearner;
    if (quicAudioBypass) {
      audioPortLearner = std::thread([session, ref]() {
        platf::set_thread_name("session::audio-port");
        udp::endpoint learned = peer_snapshot(session, socket_e::audio);
        while (!session->shutdown_event->peek()) {
          if (recv_ping(session, ref, socket_e::audio, session->audio.ping_payload, learned, config::stream.ping_timeout) == 0) {
            session->audio.learnedPort.store(learned.port());
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §AUDIO-PORT-LEARN: learned client audio port "
                            << learned.port() << " (UDP fallback ready)";
            return;
          }
        }
      });
    }
    auto audioPortLearnerJoin = util::fail_guard([&]() {
      if (audioPortLearner.joinable()) {
        // 先 stop（冪等）讓 shutdown_event 舉起，learner 才會從 recv_ping 返回；
        // 否則 audioThread 因別的原因提早返回時，這裡的 join 會等不到。
        session::stop(*session);
        audioPortLearner.join();
      }
    });
    if (!quicAudioBypass)
#endif
    {
      auto error = recv_ping(session, ref, socket_e::audio, session->audio.ping_payload, audioPeer, config::stream.ping_timeout);
      if (error < 0) {
        // §LOGFIX-1215 LD-007：等不到 client 的音訊 ping 就不會開始擷取，這一場沒有聲音。以前這裡沒有任何 log
        if (!session->shutdown_event->peek()) {
          BOOST_LOG(warning) << "[VIPLE-AUDIO-TX] no audio ping from the client, audio capture not started for this session"sv;
        }
        if (session->audio.captureStats) {
          session->audio.captureStats->state.store(audio_hb::capture_exited, std::memory_order_relaxed);
        }
        return;
      }
      peer_publish(session, socket_e::audio, audioPeer);
    }

    // Enable local prioritization and QoS tagging on audio traffic if requested by the client
    auto address = audioPeer.address();
    session->audio.qos = platf::enable_socket_qos(ref->audio_sock.native_handle(), address, audioPeer.port(), platf::qos_data_type_e::audio, session->config.audioQosType != 0);

    BOOST_LOG(debug) << "Start capturing Audio"sv;
    audio::capture(session->mail, session->config.audio, session, session->audio.captureStats);
  }

  namespace session {
    std::atomic_uint running_sessions;
    // §REVIEW-1111：「改 running_sessions」和「呼叫對應的平台回呼」要當成一個動作。原本第一條 session 還在
    // streaming_will_start（改 NVIDIA 設定檔、列舉 WLAN，可以到幾百毫秒）時，另一條執行緒做 terminate 會讓 join 看到計數歸零、
    // 同時呼叫 streaming_will_stop：兩邊同時用 WLAN handle，而且 start 的副作用可能在 stop 之後才做完——
    // 行程就留在高優先權、0.5 ms 計時器、WLAN 低延遲模式，沒有對應的還原。
    std::mutex running_sessions_mtx;

    // §T61：join 與 start() 回滾共用。呼叫者必須確認這一場真的加過 running_sessions（只減一次）。
    // 減到 0 時的平台回呼與 join 原本那段相同，不可在持 running_sessions_mtx 時另外再做一次。
    static void end_running_session() {
      std::lock_guard running_lk {running_sessions_mtx};
      if (--running_sessions == 0) {
        bool revert_display_config {config::video.dd.config_revert_on_disconnect};
        if (proc::proc.running()) {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_pausing(proc::proc.get_last_run_app_name());
#endif
        } else {
          // We have no app running and also no clients anymore.
          revert_display_config = true;
        }

        if (revert_display_config) {
          display_device::revert_configuration();
        }

        platf::streaming_will_stop();
      }
    }

    // 中繼 flow 通知的多場次分派：每場有自己的 gate 與宣告清單，依 flow.remote_uuid 對到正確的
    // session；有宣告的清單優先，沒宣告的舊場次才走 first-unclaimed。gate 以 shared_ptr 辨識，
    // 拆除只拿掉自己的那一筆。
    struct relay_tunnel_listener_t {
      std::shared_ptr<session_t::tunnel_notify_gate_t> gate;
      session_t *session = nullptr;
      udp_tunnel::Mode mode = udp_tunnel::Mode::DIRECT_ONLY;
      relay_peer_bind::peer_list_t decl;
    };
    std::mutex relay_notify_owner_mtx;
    std::vector<relay_tunnel_listener_t> relay_tunnel_listeners;

    static bool deliver_relay_flow(const relay_tunnel_listener_t &entry, const udp_tunnel::Flow &flow) {
      if (!entry.gate || !entry.session) {
        return false;
      }
      // 持 gate 鎖期間 session 不會被解構（拆除端也要先拿這把鎖把 alive 設 false）。
      std::lock_guard<std::mutex> gate_lk(entry.gate->m);
      if (!entry.gate->alive) {
        return false;
      }
      session_t *sess_ptr = entry.session;
      if (sess_ptr->get_tunnel()) {
        // 宣告過的 peer 重複通知：收下就好。沒宣告的舊場次已有隧道時，這則可能是別場的，留給別人。
        return entry.decl.declared;
      }
      if (!flow.valid()) {
        return true;
      }
      const auto route = relay_peer_bind::route_to_session(entry.decl, flow.remote_uuid);
      if (route == relay_peer_bind::flow_route_e::reject_invalid) {
        BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] malformed tunnel peer declaration on session; flow_id="
                           << flow.flow_id << " peer=" << relay_peer_bind::log_id(flow.remote_uuid) << " rejected";
        return false;
      }
      if (route == relay_peer_bind::flow_route_e::reject_mismatch) {
        return false;
      }

      auto ts = std::make_shared<tunnel_session::TunnelSession>();
      if (!ts->start(flow, entry.mode)) {
        BOOST_LOG(warning) << "[TUNNEL] TunnelSession start failed (flow_id=" << flow.flow_id
                           << ", peer=" << relay_peer_bind::log_id(flow.remote_uuid) << ")";
        return true;  // 收下這則壞通知，免得 relay 一直重送
      }
      ts->enable_local_bridge(net::map_port(CONTROL_PORT));
      const auto carrier = ts->carrier();
      {
        std::lock_guard<std::mutex> lk(sess_ptr->tunnel_mtx);
        sess_ptr->tunnel = std::move(ts);
      }
      if (route == relay_peer_bind::flow_route_e::accept_legacy) {
        BOOST_LOG(info) << "[VIPLE-RELAY-BIND] legacy session accepted flow without peer declaration (flow_id="
                        << flow.flow_id << ", peer=" << relay_peer_bind::log_id(flow.remote_uuid) << ")";
      } else {
        BOOST_LOG(info) << "[VIPLE-RELAY-BIND] flow matched the session's declared peer (flow_id="
                        << flow.flow_id << ", peer=" << relay_peer_bind::log_id(flow.remote_uuid) << ")";
      }
      BOOST_LOG(info) << "[TUNNEL] session tunnel active (carrier=" << udp_tunnel::carrier_name(carrier)
                      << ", flow_id=" << flow.flow_id << ", peer=" << relay_peer_bind::log_id(flow.remote_uuid) << ")";
      return true;
    }

    static bool dispatch_relay_flow(udp_tunnel::Flow flow) {
      std::vector<relay_tunnel_listener_t> listeners;
      {
        std::lock_guard<std::mutex> lk(relay_notify_owner_mtx);
        listeners = relay_tunnel_listeners;
      }
      if (listeners.empty()) {
        return false;
      }
      // 先找宣告清單裡有這個 peer 的場次；不合的清單不可先佔位，也不影響正牌那一條。
      for (const auto &entry : listeners) {
        if (!entry.decl.declared) {
          continue;
        }
        const auto route = relay_peer_bind::route_to_session(entry.decl, flow.remote_uuid);
        if (route != relay_peer_bind::flow_route_e::accept_declared) {
          if (route == relay_peer_bind::flow_route_e::reject_invalid) {
            BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] malformed declaration on an active session; flow_id="
                               << flow.flow_id << " peer=" << relay_peer_bind::log_id(flow.remote_uuid) << " skipped";
          }
          continue;
        }
        if (deliver_relay_flow(entry, flow)) {
          return true;
        }
      }
      // 別場宣告過的 peer：那一場還沒登記，留在暫存等它，不可給舊 client 的場次。
      if (relay::flow_peer_declared(flow.remote_uuid)) {
        return false;
      }
      // 舊 client 的場次最後才接（維持原本沒宣告時的行為）。
      for (auto it = listeners.rbegin(); it != listeners.rend(); ++it) {
        if (it->decl.declared) {
          continue;
        }
        if (deliver_relay_flow(*it, flow)) {
          return true;
        }
      }
      BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] flow_id=" << flow.flow_id
                         << " peer=" << relay_peer_bind::log_id(flow.remote_uuid)
                         << " did not match any session declaration; keeping it pending";
      return false;
    }

    static void register_relay_listener(session_t &session, udp_tunnel::Mode mode,
                                        const relay_peer_bind::peer_list_t &decl) {
      auto gate = std::make_shared<session_t::tunnel_notify_gate_t>();
      session.tunnel_notify_gate = gate;
      {
        std::lock_guard<std::mutex> lk(relay_notify_owner_mtx);
        relay_tunnel_listeners.push_back({std::move(gate), &session, mode, decl});
      }
      // 重送 relay 暫存的 flow；dispatcher 接不了的會留在 relay 的緩衝等下一場。
      relay::set_allocated_notify_handler(dispatch_relay_flow);
    }

    static void unregister_relay_listener(const std::shared_ptr<session_t::tunnel_notify_gate_t> &gate) {
      std::lock_guard<std::mutex> lk(relay_notify_owner_mtx);
      for (auto it = relay_tunnel_listeners.begin(); it != relay_tunnel_listeners.end();) {
        if (it->gate == gate) {
          it = relay_tunnel_listeners.erase(it);
        } else {
          ++it;
        }
      }
    }

    state_e state(session_t &session) {
      // 預設順序（seq_cst）：清理端「先標記、再讀狀態」和 start() 的「先標 RUNNING、再讀標記」要互相看得到至少一邊
      const auto st = session.state.load();
      return session.startRollback.load() ? state_e::STOPPED : st;
    }

    const std::string &client_cert_uuid(session_t &session) {
      return session.client_cert_uuid;
    }

    void mark_superseded(session_t &session) {
      session.superseded.store(true);  // seq_cst，理由見 state()
    }

    void request_stop(session_t &session) {
      session.stopRequested.store(true);  // seq_cst，理由見 state()
    }

    static void stop_pending_hotspot(session_t &session) {
      // 審查 11-21／11-22：沒送 CLOSED 就結束時，清掉這一場還沒執行的 hotspot_next。
      // pending_gen 是這一場最後一則 INFO 的世代，arm 之後仍留在 queued_gen（只有 CLOSED 或這裡清成 0）。
      // cancel_pending：還沒 arm 的標過期；已 arm 但從這次 arm 起沒連上過的，停掉重試與看門狗。
      // 已經連上過的跨場看門狗留著（不呼叫 vr_hotspot_stop）。
      std::uint32_t pending_gen = 0;
      {
        std::lock_guard hlk(hotspot_mtx);
        pending_gen = session.hotspot.queued_gen.exchange(0, std::memory_order_acq_rel);
        if (pending_gen != 0 && hotspot_next && hotspot_next->req_gen == pending_gen) {
          hotspot_req_wipe(*hotspot_next);  // §REVIEW-1215 SV-R022：同類——這裡原本也是不清零就 reset
          hotspot_next.reset();
        }
      }
#if VIPLE_HOTSPOT_JOIN
      if (pending_gen != 0) {
        platf::vr_hotspot_cancel_pending(pending_gen);
      }
#endif
    }

    static void stop_session_effects(session_t &session) {
      client_cursor_session_end(session);  // §CLIENT-CURSOR：場次結束不留「影像裡不畫」的殘留旗標
      session.shutdown_event->raise(true);
      tailscale_path::on_session_end(session.tsPathGen);  // §TS-PATH
      stop_pending_hotspot(session);
    }

    void stop(session_t &session) {
      while_starting_do_nothing(session.state);
      auto expected = state_e::RUNNING;
      auto already_stopping = !session.state.compare_exchange_strong(expected, state_e::STOPPING);
      if (already_stopping) {
        return;
      }

      stop_session_effects(session);
    }

    // §T61：start() 回滾用。回滾只發生在標成 RUNNING 之前（state 是 STOPPED），stop() 的 CAS 會直接返回，
    // 這裡直接送出停止訊號：shutdown_event 讓影像／音訊執行緒從 recv_ping 醒來。
    // 各段單獨吞例外：回滾本身不可再丟例外。
    static void stop_for_rollback(session_t &session) noexcept {
      try {
        client_cursor_session_end(session);  // §CLIENT-CURSOR：啟動失敗回滾同樣清旗標
      } catch (...) {
      }
      try {
        session.shutdown_event->raise(true);
      } catch (...) {
      }
      try {
        tailscale_path::on_session_end(session.tsPathGen);
      } catch (...) {
      }
      try {
        stop_pending_hotspot(session);
      } catch (...) {
      }
    }

    void join(session_t &session) {
      browser_session_unregister(session);  // §BROWSER：之後就拿不到這一場，HTTP 執行緒不會碰到正在拆的物件
      client_cursor_session_end(session);  // §CLIENT-CURSOR：join 時兜底（stop 的路徑通常已先清過，started 只會換一次）
      // Current Nvidia drivers have a bug where NVENC can deadlock the encoder thread with hardware-accelerated
      // GPU scheduling enabled. If this happens, we will terminate ourselves and the service can restart.
      // The alternative is that Sunshine can never start another session until it's manually restarted.
      auto task = []() {
        BOOST_LOG(fatal) << "Hang detected! Session failed to terminate in 10 seconds."sv;
        logging::log_flush();
        lifetime::debug_trap();
      };
      auto force_kill = task_pool.pushDelayed(task, 10s).task_id;
      auto fg = util::fail_guard([&force_kill]() {
        // Cancel the kill task if we manage to return from this function
        task_pool.cancel(force_kill);
      });

      BOOST_LOG(debug) << "Waiting for video to end..."sv;
      session.videoThread.join();
      BOOST_LOG(debug) << "Waiting for audio to end..."sv;
      session.audioThread.join();
      // §REVIEW-1213 H9：影像／音訊執行緒都結束，不會再有這一場的新封包；撤除廣播閘門並等廣播執行緒手上那一包做完。
      // 之後佇列裡剩下的這一場封包都會被丟掉，不再碰 session_t。等待有上限（整個 join 有 10 秒看門狗）。
      // §BCAST-KEEPALIVE（R022、R086）：單一路徑的送出都有期限（VR 也是），正常等不到 3 秒。真的逾時（卡在隧道、log 的磁碟…）
      // 照樣往下收，但場次物件改由閘門持有到那一包做完，不會一收完就釋放（重現順序在 bcast_session_gate.h）。
      const bool bcast_done = g_bcastGates.close(&session, 3s, session.weak_from_this().lock());
      if (!bcast_done) {
        BOOST_LOG(warning) << "[VIPLE-BCAST-GATE] a broadcast thread was still sending a packet of this session after 3 s; "
                              "continuing, the session object is kept until that packet is done"sv;
      }
      // §VR-MULTILINK：影像與音訊執行緒（唯一的送出來源）都結束之後，才停掉各連線的執行緒
      if (session.vrLinks) {
        session.vrLinks->stop();
      }
      BOOST_LOG(debug) << "Waiting for control to end..."sv;
      session.controlEnd.view();
      // §CTRL-FLAT-GRACE：影像／音訊都收了，不再有 UDP PING；把存活登記撤掉（shared_ptr 讓執行緒間不會懸空）
      if (session.broadcast_ref && session.clientUdpPingKey) {
        {
          std::lock_guard<std::mutex> ping_lk(session.broadcast_ref->udp_ping_mutex);
          session.broadcast_ref->udp_ping.erase(*session.clientUdpPingKey);
        }
        session.clientUdpPingKey.reset();
        session.clientUdpPing.reset();
      }
      // Reset input on session stop to avoid stuck repeated keys
      BOOST_LOG(debug) << "Resetting Input..."sv;
      input::reset(session.input);

      // §HOST-STALL：場次結束印一行總數（停頓行本身每場最多 20 行，這一行不計）
      BOOST_LOG(info) << "[VIPLE-HOST-STALL] session end total=" << session.video.hostStall.total_stalls()
                      << " printed=" << session.video.hostStall.printed_lines()
                      << " frames=" << session.video.hostStall.frames_observed();

      // VipleStream 2.0 §VR：video／audio／control 都已結束，印最終統計並撤下全域 active
      // （只撤自己的：同一 client 重開時新 session 可能已經 set_active）。
      if (session.vr) {
        const auto s = session.vr->stats();
        BOOST_LOG(info) << "[VIPLE-VR-POSE-RX] (final) rx=" << s.pose_rx
                        << " ooo=" << s.pose_ooo
                        << " gap=" << s.pose_gap
                        << " viaQuic=" << s.pose_via_quic
                        << " bad=" << s.pose_bad
                        << " resets=" << s.pose_resets
                        << " lastId=" << s.last_sample_id;
        // §VR-RATE-HZ：場次中途換過更新率就還給 driver 原本的值（driver 在 DISARM 時也會自己還原；這裡讓 bridge 的
        // pacing 基準一起回去），並把提前量送回換之前的值
        if (session.vr->refresh().changed()) {
          ::vr::bridge::send_set_refresh(0);
          if (vr_own_runtime(session.vr->negotiated())) {
            // 提前量是行程共用的：同一台頭盔馬上重連時，新的一場可能已經用自己的更新率開始了，那時不可以動
            if (::vr::runtime_lead::period_ns() == ::vr::refresh::period_ns(session.vr->refresh().live_hz_x10())) {
              (void) ::vr::runtime_lead::session_retune(::vr::refresh::period_ns(session.vr->refresh().session_hz_x10()));
            }
          } else if (session.vrCtrl.hzBaseV2pUs != 0) {
            ::vr::bridge::send_set_v2p(session.vrCtrl.hzBaseV2pUs);
          }
          BOOST_LOG(info) << "[VIPLE-VR-HZ] session ended at " << std::format("{:.1f}", session.vr->refresh().live_hz_x10() / 10.0)
                          << " Hz: " << (vr_own_runtime(session.vr->negotiated()) ? "runtime" : "driver") << " set back to " << std::format("{:.1f}", session.vr->refresh().session_hz_x10() / 10.0)
                          << " Hz (changes this session=" << session.vr->refresh().changes() << ")";
        }
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] (final) session=" << ::vr::log_guid(session.vr->negotiated().guid)
                        << " frames tagged=" << s.frames_tagged
                        << " fallback=" << s.frames_fallback
                        << " loss=" << s.loss_rx
                        << " waves=" << s.refresh_waves
                        << " latch=" << s.latch_rx
                        << " timing=" << s.timing_rx
                        << " haptics=" << session.vr->haptics_queued()
                        << " resend=" << session.vr->haptics_resend_queued()
                        << " otherC2S=" << s.other_c2s
                        << " truncatedC2S=" << s.c2s_truncated
                        << " s2cDropped=" << s.s2c_dropped;
        if (const auto cs = session.vr->clock_stats(true)) {
          BOOST_LOG(info) << "[VIPLE-VR-CLK] (final) " << ::vr::clk::format_stats(*cs);
        }
        // §VIPLE-VR-LAT10：session 結束時若有延遲統計資料則輸出最終統計
        {
          std::lock_guard<std::mutex> lk(session.video.abrMutex);
          vr_log_lat_summary(&session, true);
        }
        session.vr->set_padmode(nullptr);  // §VR-PADMODE：移除虛擬 Xbox 手把（解構時）
        session.vr_focus.reset();  // §VR-FOCUS
#if VIPLE_VR_BRIDGE_HAS_ABI
        if (session.vr->negotiated().pcvr) {
          ::vr::bridge::set_haptic_sink(nullptr);  // M4a R3：先摘 sink，再清 active
  #ifdef _WIN32
          ::vr::mv_bridge::stop();  // §VR-GAME-MV（M-MV1）：VR session 結束時關閉 MV pipe 並拆除 SHM
  #endif
        }
#endif
        ::vr::clear_active_if(session.vr.get());
#ifdef _WIN32
        // §PALVR-DIRECT：這一場若是直接提交，清掉武裝。不在這裡 stop()；條碼模式的 bridge 要留著。
        if (session.config.monitor.captureSource == 2) {
          ::vr::palvr::clear_session();
        }
#endif
        // M1b S1-09（§C.6 第 6 點）：VR launch 以 handoff_to_session() 接手探測狀態時，VR session 結束才還原
        // 桌面探測結果。沒有存過快照（stub、或 VR 探測沒有 handoff）時是 no-op。
        video::restore_desktop_probe_state();
      }

      // VipleStream: clear our relay-allocation listener before the
      // session_t goes out of scope. 每個場次的 gate 與宣告清單各自登記，拆除時只移除自己的那一筆；
      // 先經 gate 鎖讓正在跑的 callback 做完並標 alive=false，之後才能安全解構 session。
      if (session.tunnel_notify_gate) {
        {
          std::lock_guard<std::mutex> lk(session.tunnel_notify_gate->m);
          session.tunnel_notify_gate->alive = false;
        }
        unregister_relay_listener(session.tunnel_notify_gate);
      }

#ifdef VIPLE_MPQUIC
      // §Q-RECVHANDLER-CLEAR-FIX (review batch 2)：拆掉 QUIC recv
      // handler。client 的 QUIC cnx 可在 server 端 session 拆除後存活
      // （每 100ms 仍送 0x50 ping），不拆會對已解構的 session 上鎖
      // abrMutex / 寫 pingTimeout / 解參考 broadcast_ref（UAF）。
      // §F3：改成對稱拆除——移出 registry、只清本 session 裝的 handler，
      // 再經閘門等執行中的 callback 結束並使殘留 handler 失效（連舊版
      // 「正在執行中的單次 callback」殘餘競態一併消除）。下一條 session
      // 會在自己的 start / QUIC 連線建立時重新註冊。
      quic_f3_on_session_end(session);
#endif
      // Tear the tunnel down explicitly too so its WS binary handler
      // is unregistered before the relay thread tries to deliver to a
      // dead TunnelSession.
      {
        std::shared_ptr<tunnel_session::TunnelSession> dead;
        {
          std::lock_guard<std::mutex> lk(session.tunnel_mtx);  // §REVIEW-1103
          dead = std::move(session.tunnel);
        }
        dead.reset();  // 在鎖外解構（stop() 會碰 relay 的鎖）
      }

      if (!bcast_done && session.broadcast_ref) {
        // §BCAST-KEEPALIVE：這個場次物件之後可能在廣播執行緒上解構。broadcast 的參照不能留到那時候——它若是最後一個，
        // 就會在廣播執行緒上 end_broadcast()，等於自己 join 自己。在這裡放掉：還有別場就只是減計數；是最後一場就由這條
        // 執行緒等廣播執行緒結束。那段等待原本是呼叫端放掉最後一個參照時做的，不在上面的 10 秒看門狗之內，所以先解除——
        // 不然出口一直不通時（例如隧道的送出還沒有期限），會從慢慢收完變成整個服務被看門狗結束
        task_pool.cancel(force_kill);
        fg.disable();  // 工作是用位址認的，取消過的不可以再取消一次（位址可能已經給了別的延遲工作）
        session.broadcast_ref.release();
      }

      // If this is the last session, invoke the platform callbacks
      end_running_session();

      BOOST_LOG(debug) << "Session ended"sv;
      // §STREAM-ID：結束行要在 session-end 上傳讀檔之前寫進 log。只有印過 start 才印。
      if (session.viple_stream_logged.exchange(false, std::memory_order_acq_rel)) {
        const auto sec = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::steady_clock::now() - session.viple_stream_started)
                           .count();
        const char *stream_id = session.viple_stream_id.empty() ? "-" : session.viple_stream_id.c_str();
        BOOST_LOG(info) << "[VIPLE-STREAM-ID] end id="sv << stream_id << " dur="sv << sec;
      }
      // §LOGDROP：join 一場只會進來一次。延遲讀檔在 logdrop 裡，這裡不要等，鎖還握著。
      logdrop::auto_upload_async("session-end");
    }

    /**
     * VipleStream: register a listener that brings up a TunnelSession
     * when the Moonlight client allocates a relay flow targeted at us.
     *
     * Sunshine does NOT initiate the allocation itself — doing so while
     * `session::start` is the blocking handler for /launch would
     * deadlock the client, which doesn't open its own WS to the relay
     * until after /launch returns. Instead we install a handler and
     * return immediately; the tunnel comes up asynchronously when the
     * client's `udp_tunnel_allocate` lands on the relay and the relay
     * forwards us the role="b" notification.
     *
     * The streaming send paths (`videoBroadcastThread` /
     * `audioBroadcastThread`) re-check `session->tunnel` on every
     * packet so they transparently switch from direct-UDP fallback to
     * tunnel once it becomes live. `recv_ping` does the same lazily —
     * see its tunnel-handler registration below.
     */
    static void maybe_start_tunnel(session_t &session) {
      const auto mode = udp_tunnel::parse_mode(config::stream.udp_tunnel_mode);
      if (mode == udp_tunnel::Mode::DIRECT_ONLY) return;
      if (config::stream.relay_url.empty()) return;
      if (session.remote_uuid.empty()) {
        BOOST_LOG(warning) << "[TUNNEL] no remote_uuid on session — skipping";
        return;
      }

      // 通知裡的 remote_uuid 是 client 開中繼隧道時用的隨機 peer UUID（udptun-...），不是
      // /launch 的 uniqueid 佔位字串，所以靠 client 在開場宣告的 peer 清單對應到這一場；
      // 沒宣告的舊 client 維持 first-unclaimed。
      relay_peer_bind::peer_list_t decl;
      decl.declared = session.relay_peer_declared;
      decl.valid = session.relay_peer_valid;
      decl.peers = session.relay_peer_uuids;
      register_relay_listener(session, mode, decl);
      if (!decl.declared) {
        BOOST_LOG(info) << "[VIPLE-RELAY-BIND] session has no tunnel peer declaration (legacy client); "
                           "flows fall back to first-unclaimed";
      } else if (!decl.valid || decl.peers.empty()) {
        BOOST_LOG(warning) << "[VIPLE-RELAY-BIND] session's tunnel peer declaration is malformed; "
                              "incoming flows will be rejected";
      } else {
        std::string peers;
        for (const auto &p : decl.peers) {
          if (!peers.empty()) {
            peers += ',';
          }
          peers += relay_peer_bind::log_id(p);
        }
        BOOST_LOG(info) << "[VIPLE-RELAY-BIND] session expects " << decl.peers.size()
                        << " declared tunnel peer(s): " << peers;
      }
    }

    int start(session_t &session, const std::string &addr_string) {
      // §T61：start() 中途丟例外時，把自己建立過的副作用依相反順序收掉（成功時 dismiss）。
      // 廣播參照與 running_sessions 先登記，讓它們在最後才收，順序跟 join() 一樣：執行緒／閘門／全域狀態都收完才還原平台回呼。
      rollback_guard::guard_t rollback;
      bool runningCounted = false;
      const char *stage = "input";

      rollback.push([&session]() {
        if (session.vr) {
          video::restore_desktop_probe_state();  // 跟 join() 一樣；沒有存過快照時不做事
        }
        if (!session.broadcast_ref) {
          return;
        }
        try {
          session.broadcast_ref.release();
        } catch (...) {
          // release() 已把計數歸零後解構丟例外時，不可讓解構再減一次
          session.broadcast_ref.owner = nullptr;
        }
      });
      rollback.push([&runningCounted]() {
        if (!runningCounted) {
          return;
        }
        runningCounted = false;
        end_running_session();
      });

      auto log_rollback = [&stage]() noexcept {
        try {
          BOOST_LOG(error) << "[VIPLE-SESSION-START] rolled back after an exception: "sv << stage;
        } catch (...) {
        }
      };

      try {
        session.input = input::alloc(session.mail);
        rollback.push([&session]() {
          if (session.input) {
            input::reset(session.input);
          }
        });

#if VIPLE_VR_BRIDGE_HAS_ABI
      // §VR-PADMODE：PCVR session 依 SteamVR 的場景程式自動切換 Xbox 手把模式
      stage = "vr padmode";
      if (session.vr && session.vr->negotiated().pcvr && config::vr.padmode) {
        ::vr::padmode::hooks_t h;
        h.scene_pid = [
#ifdef _WIN32
          palvr_direct = (session.config.monitor.captureSource == 2)
#endif
        ]() -> uint32_t {
#ifdef _WIN32
          if (palvr_direct) {
            return ::vr::palvr::client_pid();
          }
#endif
          return ::vr::bridge::status().scene_pid;
        };
        h.resolve = ::vr::padmode::resolve_pid;
        // §VR-SHORTCUT：pad=vr／xbox 在讀商店之前就定案。空的 scene app id 才改用這一場啟動的 id，
        // 而且那個 id 只進覆寫、不進下面的商店查詢（回 nullopt 時 poll 仍用場景自己的 app id）。
        h.shortcut = [](const std::string &scene_appid) -> std::optional<bool> {
          std::string id = scene_appid;
          if (id.empty()) {
            id = ::vr::orchestrator::session_steam_app_id();
          }
          return ::vr::shortcuts::pad_for(config::vr.shortcuts, id);
        };
        // 商店說「不支援 VR 手把」時再看一眼：遊戲向 SteamVR 的 OpenXR 登記過 VR 手把的按鍵對應，就是用 VR 手把玩的
        // （Pixel Dungeon VR：商店沒有那個分類，實際上有 Touch／Index 的對應）
        h.tracked = [](const std::string &appid) -> std::optional<bool> {
          const auto t = ::vr::padmode::tracked_controller(appid);
          if (t && !*t && ::vr::platform::openxr_controller_bindings(appid)) {
            BOOST_LOG(info) << "[VIPLE-VR-PADMODE] " << appid
                            << ": the store has no tracked-controller category, but the game registered VR controller bindings with SteamVR's OpenXR -> treated as supported";
            return true;
          }
          return t;
        };
        h.get_override = ::vr::padmode::manual_override;
        h.set_override = ::vr::padmode::set_manual_override;
        h.pad_alloc = [in = session.input]() {
          return input::vr_pad_alloc(in);
        };
        h.pad_update = [](int id, const ::vr::padmode::xpad_t &x) {
          input::vr_pad_update(id, platf::gamepad_state_t {x.buttons, x.lt, x.rt, x.lx, x.ly, x.rx, x.ry});
        };
        h.pad_free = [](int id) {
          input::vr_pad_free(id);
        };
        // 控制器由 session.vr 持有、session 結束時先拆掉，raw pointer 不會懸空
        h.notice = [vs = session.vr.get()](::vr::padmode::notice_e c) {
          vs->queue_notice(static_cast<uint8_t>(c));
        };
        session.vr->set_padmode(std::make_shared<::vr::padmode::controller_t>(std::move(h)));
        rollback.push([&session]() {
          if (session.vr) {
            session.vr->set_padmode(nullptr);
          }
        });
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] enabled for this PCVR session";
      }
      // §VR-FOCUS：遊戲視窗不在前景時 Unreal 遊戲會靜音（GRIP 實測），有些還會降速
      stage = "vr focus";
      if (session.vr && session.vr->negotiated().pcvr) {
        // §VR-GAME-NOT-IN-VR：只對走 SteamVR 的場次啟用；palvr direct（captureSource == 2）與我們自己的 OpenXR runtime
        // （vr_own_runtime）不更新 SteamVR scene_pid 且各自已有等不到 runtime 的提示。
        // 用 weak_ptr 避免 start() 中途提早返回時依成員逆序解構，session.vr 先於 session.vr_focus 釋放而懸空。
        std::function<void()> on_not_in_vr;
        // §VR-LAUNCH-HOOK 的遊戲（例：靠 UEVR 注入才變成 VR）在設定的時機之前本來就是平面的視窗，每一場都會被當成
        // 「開著卻沒進 VR」；使用者照提示結束串流，就是把等著被注入的遊戲關掉。這類遊戲不提示
        bool has_launch_hook = false;
        const std::string launch_id = ::vr::orchestrator::session_steam_app_id();
        if (!launch_id.empty()) {
          for (const auto &hk : ::vr::shortcuts::parse_hooks(config::vr.launch_hooks, [](const std::string &) {})) {
            has_launch_hook = has_launch_hook || hk.app_id == launch_id;
          }
        }
        if (has_launch_hook) {
          BOOST_LOG(info) << "[VIPLE-VR-FOCUS] not-in-VR notice off: this game has a vr_launch_hooks entry";
        }
        if (session.config.monitor.captureSource != 2 && !vr_own_runtime(session.vr->negotiated()) && !has_launch_hook) {
          on_not_in_vr = [weak_vr = std::weak_ptr<::vr::session_state_t>(session.vr)]() {
            if (auto vs = weak_vr.lock()) {
              vs->queue_notice(VIPLE_VR_NOTICE_GAME_NOT_IN_VR, 0);
            }
          };
        }
        session.vr_focus = ::vr::scene_focus::start([
#ifdef _WIN32
          palvr_direct = (session.config.monitor.captureSource == 2)
#endif
        ]() -> uint32_t {
#ifdef _WIN32
          if (palvr_direct) {
            return ::vr::palvr::client_pid();
          }
#endif
          return ::vr::bridge::status().scene_pid;
        }, proc::proc.steam_game_pid_lister(), std::move(on_not_in_vr),
          // 同一款的上一次執行還在關的那十幾秒，場景程式是舊的那一個（路徑一樣在遊戲的安裝資料夾裡），不可以算成這一場進了 VR
          [launch_id]() {
            return proc::steam_game_closing(launch_id);
          });
        rollback.push([&session]() {
          session.vr_focus.reset();
        });
#ifdef _WIN32
        stage = "vr mv bridge";
        ::vr::mv_bridge::start();  // §VR-GAME-MV（M-MV1）：PCVR session 開始時啟動 MV pipe 接受外掛連線
        rollback.push([]() {
          ::vr::mv_bridge::stop();
        });
#endif
      }
#endif

      stage = "broadcast ref";
      session.broadcast_ref = broadcast.ref();
      if (!session.broadcast_ref) {
        rollback.run();
        log_rollback();
        return -1;
      }

      // Attempt to bring up a relay tunnel for this session before the
      // streaming threads start; if it fails we fall through to direct
      // UDP transparently.
      stage = "relay tunnel handler";
      rollback.push([&session]() {
        if (session.tunnel_notify_gate) {
          {
            std::lock_guard<std::mutex> gate_lk(session.tunnel_notify_gate->m);
            session.tunnel_notify_gate->alive = false;
          }
          unregister_relay_listener(session.tunnel_notify_gate);
        }
        std::shared_ptr<tunnel_session::TunnelSession> dead;
        {
          std::lock_guard<std::mutex> lk(session.tunnel_mtx);
          dead = std::move(session.tunnel);
        }
        dead.reset();
      });
      maybe_start_tunnel(session);

      stage = "address";
      session.control.expected_peer_address = addr_string;
      BOOST_LOG(debug) << "Expecting incoming session connections from "sv << addr_string;

      // §M01-D H2 2026-09-23：位址解析、video/audio peer、pingTimeout 與
      // §F3 閘門全部在「放進控制執行緒的 session 清單」之前初始化，由
      // _sessions 的 mutex 發布給 controlBroadcastThread。舊順序是先
      // push_back 再寫這些欄位：控制執行緒在這段空檔看到的 pingTimeout
      // 還是 epoch，會立刻走進 ping-timeout／§Q-SERVER-GRACE 分支，並與
      // 這裡對 video.peer 的寫入競態（make_address 若丟例外，清單裡還會
      // 留下一個懸空的 session 指標）。
      auto addr = boost::asio::ip::make_address(addr_string);
      udp::endpoint initialPeer(addr, 0);
      peer_publish(&session, socket_e::video, initialPeer);
      peer_publish(&session, socket_e::audio, initialPeer);

      session.pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      // §CTRL-FLAT-GRACE（2026-12-13）：登記這一場的影像／音訊 UDP PING 存活時刻。只走上行，host 出口阻塞時照樣進來，
      // 控制連線斷掉時用它分辨「出口被掐住、client 還活著」與「client 真的離開」。舊 client 用來源位址、新 client 用 ping payload。
      stage = "udp ping registry";
      session.clientUdpPing = std::make_shared<std::atomic<int64_t>>(0);
      if (session.broadcast_ref) {
        if (session.config.mlFeatureFlags & ML_FF_SESSION_ID_V1) {
          session.clientUdpPingKey = std::string {session.video.ping_payload};
        }
        else {
          session.clientUdpPingKey = addr;
        }
        rollback.push([&session]() {
          if (session.broadcast_ref && session.clientUdpPingKey) {
            {
              std::lock_guard<std::mutex> ping_lk(session.broadcast_ref->udp_ping_mutex);
              session.broadcast_ref->udp_ping.erase(*session.clientUdpPingKey);
            }
            session.clientUdpPingKey.reset();
            session.clientUdpPing.reset();
          }
        });
        std::lock_guard<std::mutex> ping_lk(session.broadcast_ref->udp_ping_mutex);
        session.broadcast_ref->udp_ping[*session.clientUdpPingKey] = session.clientUdpPing;
      }

#ifdef VIPLE_MPQUIC
      // §F3：閘門必須在 video/audio 執行緒啟動前建好（見 quic_f3_prepare_gate）。
      stage = "quic recv gate";
      quic_f3_prepare_gate(session, addr);
      rollback.push([&session]() {
        quic_f3_on_session_end(session);
      });
#endif

      // VipleStream 2.0 §VR：在 video 執行緒（encode 端靠 vr::active() 取樣本）啟動前發布，
      // 同時清掉 /launch 留下的 VR 預約。
      if (session.vr) {
        stage = "vr active";
        ::vr::set_active(session.vr);
        rollback.push([&session]() {
          if (session.vr) {
            ::vr::clear_active_if(session.vr.get());
          }
        });
        const auto &neg = session.vr->negotiated();
#if VIPLE_VR_BRIDGE_HAS_ABI
        // M4a R3：driver 推進 IPC 的 SteamVR haptic → 0x5508/01（unsequenced）。bridge 執行緒呼叫，
        // 只排入 active session 的 outbox，由 control 執行緒送出。
        if (neg.pcvr) {
          stage = "vr haptic sink";
          ::vr::bridge::set_haptic_sink([](const vripc_haptic_evt_t &e) {
            if (auto s = ::vr::active(); s && s->negotiated().pcvr) {
              s->queue_haptic((uint8_t) e.device, e.duration_us, e.frequency_hz, e.amplitude, vr_client_now_ns(*s));
              wake_control_loop();  // §REVIEW-1224 P3-2
            }
          });
          rollback.push([]() {
            ::vr::bridge::set_haptic_sink(nullptr);
          });
        }
#endif
        stage = "vr session log";
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] stream session start session=" << ::vr::log_guid(neg.guid)
                        << " mode=" << (neg.pcvr ? "pcvr" : "stub") << " codec=" << ::vr::codec_name(neg.codec)
                        << " recovery=" << (neg.recovery_intra ? "intra" : "idr")
                        << " loopTimeout=" << session.control.loopTimeout.load().count() << "ms";
      }

      // VipleStream: store configured bitrate for adaptive bitrate algorithm
      // §REVIEW-1103：原本在 videoThread 的 recv_ping 之後才寫，control 執行緒那時可能已在讀
      // （unique_ptr 從 null 變非 null 的無鎖發布）→ 移到這裡，session 加入清單、執行緒啟動之前。
      stage = "vr abr";
      // §REVIEW-1224：主機設的最大位元率以前只有 FFmpeg 的編碼器與 Linux 的 CUDA 直送會照做，Windows 原生 NVENC 開場與調碼率都不看。
      // 在這裡夾一次，之後不論用哪個編碼器、自動碼率怎麼調都不會超過。VR 有自己的上限（vr_abr_ceiling_kbps），不套
      if (const int limit = config::video.max_bitrate; limit > 0 && !session.vr) {
        auto &monitor = session.config.monitor;
        if (monitor.bitrate > limit) {
          BOOST_LOG(info) << "[VIPLE-ABR] host max_bitrate: " << monitor.bitrate << " -> " << limit << " kbps";
          monitor.bitrate = limit;
        }
        session.config.relayStartKbps = std::min(session.config.relayStartKbps, limit);
      }
      session.video.configuredBitrateKbps = session.config.monitor.bitrate;
      session.video.autoAdjustBitrate = session.config.autoAdjustBitrate;
      if (is_browser_session(session)) {
        // §BROWSER：這一場的「client」是同一台機器上的閘道，丟包與延遲都看不到瀏覽器那一段；碼率由閘道決定。
        // 不論閘道開場時怎麼宣告都關掉，兩邊才不會同時調
        session.video.autoAdjustBitrate = false;
        session.config.monitor.stillFps = browser_policy::k_still_fps;
      }
      // §VR-ABR-FAST 2026-10-30：VR 反應式快速降碼率控制器
      if (session.vr && config::vr.abr_fast) {
        // §ABR-ADAPT：上限＝邊際效應，不是 client 設定。編碼器用 vr_abr_ceiling_kbps 初始化（level／tier 夠用到這裡），
        // client 設定的碼率當起始值：先發一次 bitrate_change，編碼執行緒第一幀就降到起始值（VR 降碼不送 IDR）。
        // 改碼率要重建的編碼器（Intel、AMD）不照上限開，不然開場兩秒用上限送、再重建一次才降下來（startKbps → vr_open_kbps）。
        // 走自己的 runtime 的場次除外：那條一律用 CUDA 直送 NVENC，跟主機選到哪個編碼器無關。
        const int startKbps = session.config.monitor.bitrate;
        // 事件一律先持有：client 要求的碼率不低於上限時這裡不發起始值，但控制器開場的降碼（單連線上限的 cut reason=cap）
        // 會在編碼執行緒訂閱之前 raise——沒人持有的事件連同值一起消失，編碼器就照 client 的值跑到下一次調整（11-08 三場約 8 s）
        auto ev = session.mail->event<int>(mail::bitrate_change);
        session.video.vrStartBitrateEvent = ev;
        // 10 秒行的 enc=：先清掉上一場留下的值，這一場的編碼器建好時自己填（不回報的編碼器就維持「不知道」）
        abr_signals::enc_kbps.store(-1, std::memory_order_relaxed);
        if (config::vr.abr_ceiling_kbps > startKbps) {
          session.config.monitor.bitrate = config::vr.abr_ceiling_kbps;
          session.config.monitor.startKbps = session.vr->negotiated().win_runtime ? 0 : startKbps;
          session.video.configuredBitrateKbps = config::vr.abr_ceiling_kbps;
          session.video.adaptiveBitrateKbps.store(startKbps);
          session.video.targetBitrateKbps.store(startKbps);
          ev->raise(startKbps);
          abr_mark_bitrate_event(&session, std::chrono::steady_clock::now());
          BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] ceiling " << config::vr.abr_ceiling_kbps << " kbps, start " << startKbps
                          << " kbps (client setting)";
        }
        session.video.vrAbrFast = std::make_unique<::vr::abr::fast_controller_t>(session.video.configuredBitrateKbps);
        // §VR-ABR-WAN：對方位址可能在外地；真的是不是再看往返時間
        session.video.vrAbrFast->set_far_peer(peer_address_is_far(session.control.expected_peer_address));
        session.video.vrAbrFast->set_applied_kbps(session.video.adaptiveBitrateKbps.load() > 0 ? session.video.adaptiveBitrateKbps.load() : session.video.configuredBitrateKbps);
        // 2026-10-30 實測：頭盔這場沒開「自動調整位元率」，run_abr_aimd 一進去就 return，控制器降了 4 次都沒套用、
        // 149 Mbps 硬塞家用 Wi-Fi（每 10 s 救不回 68 張）。使用者要「體驗第一、寧可糊不要卡」→ VR 開了快速降碼就一律啟用
        if (!session.video.autoAdjustBitrate) {
          BOOST_LOG(info) << "[VIPLE-VR-ABR-FAST] client asked for a fixed bitrate; enabling adaptive bitrate for VR (vr_abr_fast)";
          session.video.autoAdjustBitrate = true;
        }
      }

      // §RELAY-WS-RATE：經 relay 的 WebSocket 就從低碼率起跑（隧道多半在上面的 maybe_start_tunnel 就建好了；晚到的由控制迴圈接手）。
      // 編碼器照起跑值還是照上限建立由 video.cpp 決定（startKbps 的說明）
      stage = "relay rate";
      if (!session.vr) {
        std::lock_guard<std::mutex> lk(session.video.abrMutex);
        relay_tunnel_rate::legs_t legs;
        legs.host_ws = relay_ws_carrier(&session);
        legs.client_ws = session.config.clientRelayWs;
        relay_rate_begin_locked(&session, legs, std::chrono::steady_clock::now());
        session.config.monitor.startKbps = session.video.relayRate.active() ? session.video.relayRate.kbps() : 0;
      }

      stage = "browser session";
      browser_session_register(session);
      rollback.push([&session]() {
        browser_session_unregister(session);
      });
      if (is_browser_session(session)) {
        try {
          session.control.cursor_watch = std::make_unique<cursor_visibility::watch_t>();
        } catch (const std::system_error &) {
          BOOST_LOG(warning) << "[VIPLE-BROWSER] could not watch the cursor; the page will not know when a game hides it"sv;
        }
      }

      // §CLIENT-CURSOR：協商成功的場次才開取樣執行緒；絕對座標觀察者接在輸入處理上（「被拉回去」偵測用）。
      if (session.config.clientCursor) {
        try {
          session.control.client_cursor_watch = std::make_unique<client_cursor::watch_t>(&wake_control_loop);
          auto sink = session.control.client_cursor_watch->absolute_sink();
          input::set_client_cursor_absolute_observer(session.input, [sink](int x, int y) {
            sink->store(x, y, cursor_visibility::clock_ms());
          });
          session.control.client_cursor_started.store(true, std::memory_order_relaxed);
          BOOST_LOG(info) << "[VIPLE-CLIENT-CURSOR] started"sv;
          rollback.push([&session]() {
            client_cursor_session_end(session);
          });
        } catch (const std::system_error &) {
          BOOST_LOG(warning) << "[VIPLE-CLIENT-CURSOR] could not watch the cursor; drawing it in the picture as before"sv;
          session.control.client_cursor_watch.reset();
          session.control.client_cursor_started.store(false, std::memory_order_relaxed);
        }
      }

      // §STREAM-ID：先寫開始時刻，再放進控制迴圈（mutex 發布給控制執行緒）。第一筆 alive 在 60 秒。
      stage = "stream id timing";
      session.viple_stream_started = std::chrono::steady_clock::now();
      session.viple_stream_next_alive = session.viple_stream_started + std::chrono::seconds(60);

      // Insert this session into the session list
      stage = "session list";
      {
        auto lg = session.broadcast_ref->control_server._sessions.lock();
        if (session.broadcast_ref->control_server._loop_ended) {
          // §REVIEW-1223 R5-1：服務正在關閉，控制迴圈已經離開。放進去的話收尾會等不到 controlEnd
          throw std::runtime_error("the control loop has ended");
        }
        session.broadcast_ref->control_server._sessions->push_back(&session);
      }
      rollback.push([&session]() {
        // 移出清單、斷開控制連線都由控制執行緒自己做（跟正常結束同一條路）：enet 只有那條執行緒可以碰。
        session.state.store(state_e::STOPPING);
        session.controlEnd.view();
      });

      // 外地場次的聲音碼率（audio::remote_bitrate）：只看對方位址，編碼器建立之後整場不變
      session.config.audio.flags[audio::config_t::REMOTE_LINK] = peer_address_is_far(session.control.expected_peer_address);
      // §REVIEW-1213 H9：影像／音訊執行緒（封包來源）建立之前登記廣播閘門
      stage = "broadcast gate";
      g_bcastGates.open(&session);
      rollback.push([&session]() {
        (void) g_bcastGates.close(&session, 3s, session.weak_from_this().lock());
        if (session.vrLinks) {
          session.vrLinks->stop();
        }
      });
      stage = "audio thread";
      session.audioThread = std::thread {audioThread, &session};
      rollback.push([&session]() {
        stop_for_rollback(session);
        if (session.audioThread.joinable()) {
          session.audioThread.join();
        }
      });
      stage = "video thread";
      session.videoThread = std::thread {videoThread, &session};
      rollback.push([&session]() {
        stop_for_rollback(session);
        if (session.videoThread.joinable()) {
          session.videoThread.join();
        }
      });

      // §TS-PATH：先記下監看代號，再以 release 標成 RUNNING。
      // stop() 的 CAS 看得到 RUNNING 時，也看得到這個代號（不是 Tailscale 就是 0）。
      stage = "tailscale path";
      const auto tsRelayEntries = tailscale_path::relay_entry_count();  // §TS-RELAY-RATE：要在開始監看之前讀
      session.tsPathGen = tailscale_path::on_session_start(session.control.expected_peer_address);
      rollback.push([&session]() {
        tailscale_path::on_session_end(session.tsPathGen);
      });
      session.tsPathUpgradesSeen = tailscale_path::direct_upgrade_count();
      stage = "tailscale relay rate";
      {
        // §TS-RELAY-RATE：開場檢查剛看到這個 client 在中繼上的話，第一幀就從低碼率起步
        std::lock_guard<std::mutex> lk(session.video.abrMutex);
        session.tsRelayRate.begin(tsRelayEntries, session.tsPathUpgradesSeen);
        ts_relay_rate_locked(&session, true);
      }
      // §REVIEW-1213 H10：標成 RUNNING 之後清理端就能 stop＋join（rtsp.cpp 只在 STOPPED 時「只標記不收」）。
      // 原本 QUIC 閘門登記與 running_sessions／平台回呼都在 RUNNING 之後：空檔裡被 join 的話，閘門在 join 撤除之後才登記
      // （install 對已清空的 gate->session 解參考），計數也變成先減後加（另一場還在跑時 streaming_will_stop 被誤呼叫）。
      // 改成這兩件事都在 RUNNING 之前做完；只有「安裝 QUIC handler」要等 RUNNING（quic_f3_install_locked 的條件），留在後面。
      // 代價：streaming_will_start（可到幾百毫秒）期間仍是 STOPPED，這段時間的 /cancel、接管只標記，由下面的 superseded／
      // stopRequested 檢查補停；控制執行緒裡看 RUNNING 的地方（接管、每 60 秒的 alive 行）晚一點生效，沒有安全上的影響。
#ifdef VIPLE_MPQUIC
      stage = "quic gate registration";
      quic_f3_register_gate(session);
#endif
      stage = "running sessions";
      {
        // If this is the first session, invoke the platform callbacks
        std::lock_guard running_lk {running_sessions_mtx};
        ++running_sessions;
        runningCounted = true;
        if (running_sessions == 1) {
          platf::streaming_will_start();
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_playing(proc::proc.get_last_run_app_name());
#endif
        }
      }

      // 標成 RUNNING 之後，別的執行緒（/cancel、接管）隨時可以 stop＋join 這一場，不能再由這裡回滾。
      // 後面的步驟丟例外時改成要它停下，照正常結束的流程收。
      rollback.dismiss();
      // seq_cst：和結尾讀 superseded／stopRequested 配成一組（見 state() 的說明）
      stage = "session state";
      session.state.store(state_e::RUNNING);
      try {
      // §STREAM-ID：連線已經在跑才印。broadcast_ref 失敗提前返回的場次不會到這裡，也不會印 end。
      stage = "stream id log";
      {
        const char *stream_id = session.viple_stream_id.empty() ? "-" : session.viple_stream_id.c_str();
        BOOST_LOG(info) << "[VIPLE-STREAM-ID] start id="sv << stream_id << " role=server"sv;
        session.viple_stream_logged.store(true, std::memory_order_release);
      }

#ifdef VIPLE_MPQUIC
      // §F3 註冊點 A：session 已 RUNNING，QUIC 連線若已存在就立刻註冊
      // recv handler；QUIC 之後才連上的由註冊點 B（quic_f3_on_quic_ready）接手。
      stage = "quic recv handler";
      quic_f3_on_session_start(session);
#endif

      // §REVIEW-1111：這條 session 還在 start() 裡的時候，同一個 client 已經又送了 /launch——清理那邊看到「還沒開始」
      // 只能標記、不能停。原本 start() 不看這個標記，照樣跑起來，新的 VR /launch 就一直被「還有 session」擋成 503，
      // 直到 ping 逾時（10 秒）。被取代的就在這裡停掉，交給 RTSP 的例行清理收。
      // 同一段空檔裡的 /cancel、接管也一樣：那時 stop() 沒有作用（狀態還不是 RUNNING）、清理端不能 join，只留下
      // stopRequested。這裡補停，否則這一場會一直跑到 ping 逾時。
      stage = "superseded check";
      const bool was_superseded = session.superseded.load();
      if (was_superseded || session.stopRequested.load()) {
        BOOST_LOG(info) << "[VIPLE-SESSION-STOP] "sv << (was_superseded ? "superseded"sv : "asked to stop"sv)
                        << " while it was starting; stopping it"sv;
        stop(session);
      }
      } catch (...) {
        try {
          BOOST_LOG(error) << "[VIPLE-SESSION-START] stopping the session after an exception: "sv << stage;
        } catch (...) {
        }
        stop(session);
      }
      return 0;
      } catch (...) {
        session.startRollback.store(true);
        try {
          session.shutdown_event->raise(true);
        } catch (...) {
        }
        rollback.run();
        log_rollback();
        throw;
      }
    }

    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session) {
      auto session = std::make_shared<session_t>();

      auto mail = std::make_shared<safe::mail_raw_t>();

      session->shutdown_event = mail->event<bool>(mail::shutdown);
      session->launch_session_id = launch_session.id;
      session->remote_uuid = launch_session.unique_id;
      session->client_cert_uuid = launch_session.client_cert_uuid;  // §M01-D
      session->viple_stream_id = launch_session.viple_stream_id;  // §STREAM-ID
      session->relay_peer_declared = launch_session.relay_peer_declared;
      session->relay_peer_valid = launch_session.relay_peer_valid;
      session->relay_peer_uuids = launch_session.relay_peer_uuids;

      session->config = config;
      session->config.quicDup = launch_session.quic_dup;  // §Q-DUP：協商結果帶進場次設定，quic_f3_install_locked 據此設 QuicSession
      session->config.quicDupInput = launch_session.quic_dup_input;  // §Q-DUP-INPUT：輸入去重的收端 filter 據此開關（IDX_ENCRYPTED handler 讀）
      session->config.quicPunch = launch_session.quic_punch;  // §Q-PUNCH：協商結果帶進場次設定，quic_f3_install_locked 據此設 QuicSession
      session->config.viewPhase = launch_session.view_phase;  // §VIEW-PHASE：協商結果帶進場次設定，0x5515 handler 據此收（沒協商到的場次直接丟棄）
      session->config.clientCursor = launch_session.client_cursor;  // §CLIENT-CURSOR：協商結果帶進場次設定，取樣與 0x5516／0x5517 據此開關（沒協商到的場次直接丟棄）

      session->control.connect_data = launch_session.control_connect_data;
      session->control.feedback_queue = mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
      session->control.feedback_queue->set_on_raise(&wake_control_loop);  // §REVIEW-1224 P3-2：各平台的手把後端只管排進佇列
      session->control.hdr_queue = mail->event<video::hdr_info_t>(mail::hdr);
      session->control.audio_status_queue = mail->queue<int>(mail::audio_status);
      session->control.capture_status_event = mail->event<cap_verdict::status_t>(mail::capture_status);
      session->control.legacy_input_enc_iv = launch_session.iv;
      session->control.cipher = crypto::cipher::gcm_t {
        launch_session.gcm_key,
        false
      };

      session->video.idr_events = mail->event<bool>(mail::idr);
      session->video.fps_events = mail->event<int>(mail::fps_change);  // §FPS-CHANGE
      session->video.view_phase_events = mail->event<view_phase::report_t>(mail::view_phase);  // §VIEW-PHASE
      session->video.invalidate_ref_frames_events = mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);
      session->video.lowseq = 0;
      session->video.ping_payload = launch_session.av_ping_payload;
      if (config.encryptionFlagsEnabled & SS_ENC_VIDEO) {
        BOOST_LOG(info) << "Video encryption enabled"sv;
        session->video.cipher = crypto::cipher::gcm_t {
          launch_session.gcm_key,
          false
        };
        session->video.gcm_iv_counter = 0;
      }

      constexpr auto max_block_size = crypto::cipher::round_to_pkcs7_padded(2048);

      util::buffer_t<char> shards {RTPA_TOTAL_SHARDS * max_block_size};
      util::buffer_t<uint8_t *> shards_p {RTPA_TOTAL_SHARDS};

      for (auto x = 0; x < RTPA_TOTAL_SHARDS; ++x) {
        shards_p[x] = (uint8_t *) &shards[x * max_block_size];
      }

      // Audio FEC spans multiple audio packets,
      // therefore its session specific
      session->audio.shards = std::move(shards);
      session->audio.shards_p = std::move(shards_p);

      session->audio.fec_packet.rtp.header = 0x80;
      session->audio.fec_packet.rtp.packetType = 127;
      session->audio.fec_packet.rtp.timestamp = 0;
      session->audio.fec_packet.rtp.ssrc = 0;

      session->audio.fec_packet.fecHeader.payloadType = 97;
      session->audio.fec_packet.fecHeader.ssrc = 0;

      session->audio.cipher = crypto::cipher::cbc_t {
        launch_session.gcm_key,
        true
      };

      session->audio.ping_payload = launch_session.av_ping_payload;
      session->audio.avRiKeyId = util::endian::big(*(std::uint32_t *) launch_session.iv.data());
      session->audio.sequenceNumber = 0;
      session->audio.timestamp = 0;

      session->control.peer = nullptr;
      session->state.store(state_e::STOPPED, std::memory_order_relaxed);

      // VipleStream 2.0 §VR：/launch 協商過 VR 的 session 建立共享狀態、LOSS→wave 的事件，
      // 控制迴圈逾時縮到 4 ms（§F4 的 per-session 機制），S→C 即時訊息與 LOSS 處理壓在一幀內。
      if (launch_session.vr) {
        // §M1b S1-12：給 vr_clock 頻率才會啟用時鐘對映（pcvr 的 tracking 目標時間與 STATS 的 clkOffset）
        session->vr = std::make_shared<::vr::session_state_t>(*launch_session.vr, session.get(), platf::vr_clock_frequency());
        {
          // §VR-LATCH-V2：模數用協商的 host 虛擬 vsync 週期（vrPeriodNs，缺席時 1e9/vrHz）
          const auto &p = launch_session.vr->params;
          const int64_t host_period = p.period_ns > 0 ? p.period_ns : (p.hz > 0 ? 1'000'000'000LL / p.hz : 0);
          const int target_pct = config::vr.latch_target_pct;
          const auto host_period_u32 = (uint32_t) std::clamp<int64_t>(host_period, 0, 50'000'000);
          // 定時 burst（vr_latch_acquire：開場的一次對準）與補緩衝（vr_buffer_refill）
          ::vr::latch::options_t latch_opt;
          latch_opt.acquire = config::vr.latch_acquire;
          latch_opt.step_ppm = config::vr.latch_acquire_ppm;
          latch_opt.refill = config::vr.buffer_refill;  // §VR-BUFFER-REFILL
          session->vr->configure_latch(target_pct, host_period_u32, latch_opt);
          // acquire 印的是這個 session 會不會用到開場的一次對準（設定開著）
          const bool acquire_used = latch_opt.acquire;
          BOOST_LOG(info) << "[VIPLE-VR-LATCH] controller mode=v2"
                          << " targetPct=" << target_pct << " hostPeriod=" << std::format("{:.2f}", host_period / 1e6) << "ms"
                          << " acquire=" << (acquire_used ? 1 : 0)
                          << " est=median";
        }
        // §VR-MULTILINK：/launch 協商成立才建立。連線由 client 的 LINK_HELLO 建立，在那之前（以及全部連線都
        // 不可用時）影像與音訊照舊走單一路徑。
        if (launch_session.vr->multilink && (config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2)) {
          ::vr::multilink::options_t opt;
          opt.video = config::vr.multilink == config::vr_t::multilink_e::primary   ? ::vr::multilink::options_t::video_e::primary :
                      config::vr.multilink == config::vr_t::multilink_e::automatic ? ::vr::multilink::options_t::video_e::automatic :
                      config::vr.multilink == config::vr_t::multilink_e::always    ? ::vr::multilink::options_t::video_e::always :
                                                                                     ::vr::multilink::options_t::video_e::all;
          const auto &p = launch_session.vr->params;
          const int64_t period_ns = p.period_ns > 0 ? p.period_ns : (p.hz > 0 ? 1'000'000'000LL / p.hz : 11'111'111LL);
          opt.video_max_age = std::chrono::microseconds {std::clamp<int64_t>(2 * period_ns / 1000, 8000, 40000)};  // 兩個幀週期：起播的 IDR 比一般幀大好幾倍，一個週期送不完
          opt.video_qos = config.videoQosType != 0;
          opt.audio_qos = config.audioQosType != 0;
          opt.ctrl = config::vr.multilink_ctrl;
          opt.repair = config::vr.multilink_repair && opt.ctrl;
          if (config::vr.multilink_repair && !opt.ctrl) {
            BOOST_LOG(warning) << "[VIPLE-VR-LINK] vr_multilink_repair needs vr_multilink_ctrl = enabled - repair stays off"sv;
          }
          // §VR-REPAIR-RTT：要補包本身也開著（client 也要支援才會真的啟用，見 negotiate_link_features）
          opt.repair_rtt = config::vr.multilink_repair_rtt && opt.repair;
          opt.repair_far = config::vr.multilink_repair_far && opt.repair;  // §VR-REPAIR-WAN：RTT 規則只用在遠端路徑（預設）
          // §VR-MULTILINK-HOTADD：串流中途插上適配器／主機後連熱點（client 也要支援才會啟用）
          opt.hotadd = config::vr.multilink_hotadd;
#ifdef _WIN32
          // §VR-GAME-MV／§VR-FRUC-SRV：任一啟用時，Windows 且設定未關閉則在 hubCaps 同意啟用 F_GAME_MV 通道
          opt.game_mv = (config::vr.game_mv != config::vr_t::game_mv_e::disabled) ||
                        (config::vr.fruc_srv != config::vr_t::fruc_srv_e::disabled);
#elif defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
          // §VR-FRUC-SRV（Linux）：Linux 沒有遊戲內 MV 來源，只有協力補幀向量會走 T_MV。
          // 協商同意送的場次才開（nvhttp 的 srv_fruc；單、雙顯卡都由 CUDA 編碼器估），其他場次沒有東西可送。
          opt.game_mv = config::vr.fruc_srv != config::vr_t::fruc_srv_e::disabled && launch_session.vr->srv_fruc;
#endif
          // §VR-MV-TRUNC（2026-12-05）：動態向量的資料報最多 VIPLE_VR_MV_DGRAM_MAX（1200 B）。2.0.423 以前的 client 影像接收緩衝只有
          // 「影像封包大小＋16（加密時＋32）」，外地連線把封包縮到 1024 時收不下，切掉的向量封包被當成影像（亂數幀號），整場被
          // LOSS／IDR 打爛、碼率一路砍到底。裝不下就不送向量，client 自己算光流補幀。
          // §MV-PKT-1024（2026-12-18）：2.0.424 起的 client 接收緩衝至少一個資料報，2.1.29 起在 vrCaps 宣告
          // VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX；有宣告就照送（規則在 mv_packet_room.h）
          if (opt.game_mv) {
            const bool video_enc = (config.encryptionFlagsEnabled & SS_ENC_VIDEO) != 0;
            const int mv_room = ::mv_packet_room::client_video_room(config.packetsize, video_enc);
            const auto gate = ::mv_packet_room::vr_gate(config.packetsize, video_enc,
                                                        (launch_session.vr->params.caps & VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX) != 0,
                                                        VIPLE_VR_MV_DGRAM_MAX);
            if (gate == ::mv_packet_room::vr_gate_e::too_small) {
              opt.game_mv = false;
              BOOST_LOG(warning) << "[VIPLE-VR-MV-TX] client video buffer holds "sv << mv_room << " B (packet size "sv << config.packetsize
                                 << "), motion vector packets need "sv << VIPLE_VR_MV_DGRAM_MAX << " B: not sending them this session"sv;
            } else if (gate == ::mv_packet_room::vr_gate_e::client_declared) {
              BOOST_LOG(info) << "[VIPLE-VR-MV-TX] packet size "sv << config.packetsize << " is below the "sv << VIPLE_VR_MV_DGRAM_MAX
                              << " B motion vector packets, but the client declares room for them (vrCaps 0x"sv
                              << std::format("{:x}", (unsigned) VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX) << "): sending them this session"sv;
            }
          }
          opt.video_uso = config::vr.multilink_uso;  // §PERF-1113
          opt.pace_spread_pct = std::max(config::vr.pace_spread_pct, 0);  // §VR-PACE：auto（−1）從「一次送完」開始，之後由 10 秒統計決定
          if (config::vr.pace_spread_pct < 0) {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] pacing: auto (vr_pace_spread_pct) - spreads each frame over about 6.5 ms while a single link keeps "
                               "losing frames and no resends are in use"sv;
          }
          if (opt.pace_spread_pct > 0) {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] pacing: each frame's packets are spread over " << opt.pace_spread_pct
                            << "% of the stream frame period (vr_pace_spread_pct)"sv;
          }
          if (!config::vr.multilink_fault.empty()) {
            if (auto f = ::vr::multilink::fault_t::parse(config::vr.multilink_fault)) {
              opt.fault = *f;
            } else {
              BOOST_LOG(warning) << "[VIPLE-VR-LINK] vr_multilink_fault could not be parsed - ignored"sv;
            }
          }
          session->vrLinks = std::make_shared<::vr::multilink::hub_t>(
            launch_session.gcm_key,
            opt,
            // session 的裸指標：hub 的執行緒在 session::join 裡（hub->stop()）就結束，早於 session 釋放；
            // 沒經過 join 的話，vrLinks 是 session_t 最後一個成員、第一個解構，同樣先停執行緒
            [s = session.get(), vr_state = session->vr](uint8_t, uint16_t ptype, std::string_view payload) {
              if (ptype == ::bcast_guard::VIPLE_CTRL_BYE_PTYPE) {
                handle_client_bye_message(s, payload, true, "multilink");  // hub 已做 AES-GCM 解密與防重放
                return false;
              }
              if (ptype == VIPLE_VR_PTYPE_TRACKING) {
                // 到達時間在這條執行緒取（和 control handler 一樣是「一進來就取」）
                return vr_handle_tracking(*vr_state, payload, false, platf::vr_clock_ticks());
              }
              if (ptype == VIPLE_VR_PTYPE_C2S) {
                vr_handle_c2s_from_link(s, *vr_state, payload);  // hub 只在協商了 §VR-LINK-CTRL 時才交過來
              }
              return false;
            }
          );
        }
        session->vrRefreshEvents = mail->event<int>(mail::vr_refresh);
        session->control.loopTimeout.store(std::chrono::milliseconds {4}, std::memory_order_relaxed);
      } else if (launch_session.flat_ml && (config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2)) {
        // §FLAT-ML：平面場次的多連線 hub。影像照 auto（第二條先量、夠快才送滿；主連線不通時每條還活著的都送）。
        // 熱加入開著（熱點、之後才插上的網卡）。
        // §FLAT-REPAIR（2026-11-20）：補包開著，但只給提了 VIPLE_VR_LINK_F_REPAIR_FLAT 的 client（opt.flat_repair）；連線上的
        // 控制訊息只為了 NACK／REPAIR_GONE 而開，LOSS／LATCH 等 VR 的訊息在 flat_handle_c2s_from_link 一律忽略。
        // 舊 client 不提那個位元，拿到的功能和以前一樣（只有 hotadd）。往返時間的補包規則（repair_rtt／repair_far）不用：
        // 平面多連線只在區網啟用，原本的規則就夠。沒有設定項——跟著 vr_multilink 的開關走（disabled 時根本不會有這個 hub）。
        ::vr::multilink::options_t opt;
        // §FLAT-ML-ONE：使用者選「一次走一條」時不在每條線各送一份（以前這個選項在區網沒有作用，流量跟著網卡數變成好幾倍）
        const bool one_link = config::vr.multilink == config::vr_t::multilink_e::primary || launch_session.flat_ml_one;
        BOOST_LOG(info) << "[VIPLE-VR-LINK] flat session: "sv << (one_link ? "one link at a time, the others stand by"sv : "every usable link carries the video"sv);
        opt.video = one_link                                                   ? ::vr::multilink::options_t::video_e::primary :
                    config::vr.multilink == config::vr_t::multilink_e::always  ? ::vr::multilink::options_t::video_e::always :
                    config::vr.multilink == config::vr_t::multilink_e::all     ? ::vr::multilink::options_t::video_e::all :
                                                                                 ::vr::multilink::options_t::video_e::automatic;
        const int fps = launch_session.fps > 0 ? launch_session.fps : 60;
        opt.video_max_age = std::chrono::microseconds {std::clamp<int64_t>(2 * 1'000'000LL / fps, 8000, 40000)};
        opt.video_qos = config.videoQosType != 0;
        opt.audio_qos = config.audioQosType != 0;
        opt.ctrl = true;
        opt.repair = true;
        opt.flat_repair = true;
        opt.repair_rtt = false;
        opt.repair_far = false;
        opt.hotadd = config::vr.multilink_hotadd;
        opt.video_uso = config::vr.multilink_uso;
        opt.pace_spread_pct = 0;
        if (!config::vr.multilink_fault.empty()) {
          if (auto f = ::vr::multilink::fault_t::parse(config::vr.multilink_fault)) {
            opt.fault = *f;
          }
        }
        session->vrLinks = std::make_shared<::vr::multilink::hub_t>(
          launch_session.gcm_key,
          opt,
          // session 的裸指標：和 VR 那個 hub 同樣的生命週期保證（hub 的執行緒在 session::join 的 hub->stop() 就結束；
          // 沒經過 join 時 vrLinks 是 session_t 最後一個成員、第一個解構）
          [s = session.get()](uint8_t, uint16_t ptype, std::string_view payload) {
            if (ptype == ::bcast_guard::VIPLE_CTRL_BYE_PTYPE) {
              handle_client_bye_message(s, payload, true, "multilink");  // hub 已做 AES-GCM 解密與防重放
              return false;
            }
            if (ptype == VIPLE_VR_PTYPE_C2S) {
              flat_handle_c2s_from_link(s, payload);  // §FLAT-REPAIR：hub 只在協商了連線上的控制訊息時才交過來
            }
            return false;  // 平面場次沒有追蹤
          }
        );
        session->flatMl = true;
        // §ABR-LOCAL：hub 剛建立，逐條基準從零起算（session 是新的；這行把預設狀態再清一次）
        session->video.abrLocal.reset();
        session->video.abrLocalCutPending = false;
        session->video.abrLocalCutOut = {};
        session->video.abrLocalFeedbackAgeMs = -1;
        session->video.abrClientFeedbackSeen = false;
        BOOST_LOG(info) << "[VIPLE-VR-LINK] flat (2D) session: multi-link negotiated (fps=" << fps
                        << ", loss repair offered - on only if the client asks for it)";
      }

      session->mail = std::move(mail);

      return session;
    }
  }  // namespace session
}  // namespace stream

namespace host_stall {
  recorder_t *for_channel(void *channel_data) {
    if (!channel_data) {
      return nullptr;
    }
    return &static_cast<stream::session_t *>(channel_data)->video.hostStall;
  }
}  // namespace host_stall
