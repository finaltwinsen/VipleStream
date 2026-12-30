/**
 * @file src/stream.h
 * @brief Declarations for the streaming protocols.
 */
#pragma once

// standard includes
#include <optional>
#include <utility>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "audio.h"
#include "crypto.h"
#include "quic_session_proof.h"
#include "video.h"

namespace stream {
  constexpr auto VIDEO_STREAM_PORT = 9;
  constexpr auto CONTROL_PORT = 10;
  constexpr auto AUDIO_STREAM_PORT = 11;

  struct session_t;

  struct config_t {
    audio::config_t audio;
    video::config_t monitor;

    int packetsize;
    int minRequiredFecPackets;
    int mlFeatureFlags;
    int controlProtocolType;
    int audioQosType;
    int videoQosType;

    uint32_t encryptionFlagsEnabled;

    bool autoAdjustBitrate = true;
    // §AUDIO-FEC-DELAY：client 在 SDP 宣告 x-viple-audio-fec-delay:1，本場真的延後送同位包
    bool audioFecDelay = false;

    // §RELAY-WS-RATE：client 說它到 relay 的那一段走 WebSocket。這時 monitor.bitrate 是使用者真正要的碼率（上限），
    // relayStartKbps 是起跑值（都已經扣掉 FEC、聲音與其他流量）
    bool clientRelayWs = false;
    int relayStartKbps = 0;

    std::optional<int> gcmap;

    // §Q-SESSION-TOKEN（R020）：RTSP 協商了 MP-QUIC 場次證明時的期望值（rtsp.cpp 的 cmd_announce 算好）；
    // 沒有＝舊 client 或 server 沒給 nonce，這場的 QUIC 照舊不驗證
    std::optional<quic_session_proof::proof_t> quicSessionProof;
    // §Q-SESSION-TOKEN v2：client 宣告 v2＝證明內含 QUIC 憑證指紋（舊 client 走 v1、此值為 false）
    bool quicSessionProofCertBound = false;

    // §Q-DUP：這場協商了 MPQUIC 內「每條可用路徑各送一份」（由 launch_session 複製）；quic_f3_install_locked 據此設 QuicSession 的 dup 模式
    bool quicDup = false;
    // §Q-DUP-INPUT：輸入也協商了「ENet 加每條可用 QUIC 路徑各一份、host 以加密 seq 去重並重排」。
    // true 時 IDX_ENCRYPTED handler 在認證成功後經 input_dup_filter 分派；false 時行為與以前相同
    bool quicDupInput = false;
    // §Q-PUNCH：這場協商了「加開路徑打洞」（由 launch_session 複製）；quic_f3_install_locked 據此設 QuicSession
    bool quicPunch = false;
    // §VIEW-PHASE：這場協商了「觀看端回報 pacer 等待、主機微調擷取節拍」（由 launch_session 複製）；
    // true 時 0x5515 handler 才收並轉交擷取端，false 時行為與以前相同
    bool viewPhase = false;
    // §CLIENT-CURSOR：這場協商了「游標由觀看端顯示」（由 launch_session 複製，只在 Windows 主機成立）；
    // true 時才取樣游標與送 0x5516、才收 0x5517，false 時行為與以前相同
    bool clientCursor = false;
  };

  /// §STREAM-MENU：請控制迴圈對所有已連線的 client 送一次「正常結束」通知（不收 session；約一個迴圈週期內送出）。
  void request_graceful_termination_notice();

  /// 對方位址是公網或 VPN（100.64.0.0/10）＝可能在外地。解析不了的當成區網。
  /// 外地場次的聲音碼率（audio_remote_rate.h）與 ANNOUNCE 扣聲音頻寬（rtsp.cpp）要用同一個判斷。
  bool peer_address_is_far(const std::string &address);

  struct browser_bitrate_t {
    int kbps = 0;  ///< 編碼器現在的目標碼率（變動太小或正在合併回升時，會和要求的不同）
    int max_kbps = 0;  ///< 這一場的上限
    int fps = 0;  ///< 現在每秒送幾張
  };

  /**
   * @brief §BROWSER：改瀏覽器閘道那一場的編碼碼率（夾在 500 與場次上限之間）。
   *
   * 閘道那一場走 loopback，server 自己量不到瀏覽器那一段的網路，所以自動碼率關掉，由閘道依 WebRTC 的回報決定。
   * 其他場次（一般 client、VR）碰不到。可以在任何執行緒呼叫，不會等編碼器。
   * @param fps 每秒送幾張（browser_policy::valid_fps 才照做）；0＝不改
   * @return 沒有閘道的場次時是空的
   */
  std::optional<browser_bitrate_t> set_browser_bitrate(int kbps, int fps = 0);

  namespace session {
    enum class state_e : int {
      STOPPED,  ///< The session is stopped
      STOPPING,  ///< The session is stopping
      STARTING,  ///< The session is starting
      RUNNING,  ///< The session is running
    };

    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session);
    int start(session_t &session, const std::string &addr_string);
    void stop(session_t &session);
    void join(session_t &session);
    state_e state(session_t &session);

    // §M01-D：rtsp.cpp 看不到 session_t 的內部，經 accessor 取得／標記。
    // 建立這條 session 的 client 身分（TLS 憑證 UUID，空 = 未知）。
    const std::string &client_cert_uuid(session_t &session);
    // 標記「被同一 client 的新 /resume、/launch 取代」。必須在 stop 之前
    // 呼叫；join 拆除時據此把它的 QUIC 連線一併從 listener map 退役。
    void mark_superseded(session_t &session);
    // 留下「要結束」的要求。場次還在 start() 裡（state 仍是 STOPPED）時 stop() 沒有作用，也不可 join；
    // 呼叫端先呼叫這個、再讀 state()：仍是 STOPPED 就不要 stop／join，start() 標成 RUNNING 之後會自己停，
    // 由 RTSP 的例行清理收掉。已經 RUNNING 的照舊 stop → join。
    void request_stop(session_t &session);
  }  // namespace session
}  // namespace stream
