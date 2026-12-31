/**
 * @file src/rtsp.h
 * @brief Declarations for RTSP streaming.
 */
#pragma once

// standard includes
#include <atomic>
#include <optional>
#include <string>
#include <vector>

// local includes
#include "crypto.h"
#include "quic_session_proof.h"
#include "thread_safe.h"

namespace vr {
  struct negotiated_t;
}  // namespace vr

namespace rtsp_stream {
  constexpr auto RTSP_SETUP_PORT = 21;

  struct launch_session_t {
    uint32_t id;

    crypto::aes_t gcm_key;
    crypto::aes_t iv;

    std::string av_ping_payload;
    uint32_t control_connect_data;

    bool host_audio;
    std::string unique_id;
    int width;
    int height;
    int fps;
    int gcmap;
    int appid;
    int surround_info;
    std::string surround_params;
    bool continuous_audio;
    bool enable_hdr;
    bool enable_sops;

    std::optional<crypto::cipher::gcm_t> rtsp_cipher;
    std::string rtsp_url_scheme;
    uint32_t rtsp_iv_counter;

    // §M01-D 2026-09-23：發出 /launch 或 /resume 的 client 身分（TLS
    // client 憑證 UUID，nvhttp 的 caller_uuid_for()）。空字串 = 未知
    // （relay localhost 的 HTTP 路徑沒有 client 憑證）。不能用 unique_id：
    // moonlight-common-c 一律送 0123456789ABCDEF，分不出是哪個 client。
    // 用途：同一 client 被強制關閉後立刻重開時，收掉它自己殘留的
    // stream session 與還沒被消化的 pending launch（見 rtsp.cpp）。
    std::string client_cert_uuid;

    // 發出 /launch 或 /resume 的那一端的位址（正規化過）。空字串＝沒記到。RTSP 連進來時要對得上（launch_origin.h）
    std::string opener_address;

    // VipleStream 2.0 §VR：/launch 或 /resume 帶 vr=1 且協商成功時的結果（nvhttp 建立，
    // 之後唯讀）；nullptr = 一般 session。cmd_announce 據此設 vrProfile，session::alloc
    // 據此建立 vr::session_state_t。
    std::shared_ptr<const ::vr::negotiated_t> vr;

    // §FLAT-ML：平面場次協商了多連線（/launch 或 /resume 帶 flatMl=1、不是 VR、vr_multilink 沒關）
    bool flat_ml = false;
    // §FLAT-ML-ONE：client 選了「一次走一條」（flatMlOne=1）：影像只走 session 本身那條，其餘待命，斷了才換
    bool flat_ml_one = false;

    // §Q-DUP：這場協商了 MPQUIC 內複製（/launch 或 /resume 帶 quicDup=1、這場有 MPQUIC、不是 VR、不是平面多連線）。
    // host 回 <VipleStreamQuicDup>1</...> 才算成立；沒協商時行為跟以前逐項相同。
    bool quic_dup = false;

    // §Q-DUP-INPUT：這場的輸入也協商了「ENet 加每條可用 QUIC 路徑各一份、host 去重」。
    // client 帶 quicDupInput=1（代表它看得懂 <VipleStreamQuicDupInput>）且 quic_dup 成立，
    // host 才在回應另放 <VipleStreamQuicDupInput>1</...> 並開收端 filter。
    // 不把值裝進 <VipleStreamQuicDup>（改成 2）：2.1.256～2.1.259 的 client 只認精確的 "1"，
    // 改成 2 會讓它們連影音 dup 一起失去（見 session.cpp 的解析）。舊 client 不帶 quicDupInput，
    // host 不放這個元素、收端 filter 不開，行為跟以前逐項相同。
    bool quic_dup_input = false;

    // §Q-PUNCH：這場協商了「加開的路徑可用主連線交換對外位址打洞」（/launch 或 /resume 帶 quicPunch=1、
    // 這場有 MPQUIC、不是 VR、不是平面多連線）。host 回 <VipleStreamQuicPunch>1</...> 才算成立；
    // 不要求 quicDup；沒協商時整場行為跟以前逐項相同。
    bool quic_punch = false;

    // §VIEW-PHASE：這場協商了「觀看端回報等待、主機微調擷取節拍」（/launch 或 /resume 帶 viewPhase=1、
    // 不是 VR）。host 回 <VipleStreamViewPhase>1</...> 才算成立；沒協商時整場行為跟以前逐項相同。
    bool view_phase = false;
    /// §VIEW-PHASE：觀看端在開場就確定每個更新週期顯示一張（開畫面同步與節拍、沒補幀、更新率等於張數）→ 主機螢幕可以開兩倍
    bool view_phase_locked = false;

    // §CLIENT-CURSOR：這場協商了「游標由觀看端顯示」（/launch 或 /resume 帶 clientCursor=1、不是 VR、主機是 Windows）。
    // host 回 <VipleStreamClientCursor>1</...> 才算成立；沒協商時整場行為跟以前逐項相同。
    bool client_cursor = false;

    // §FLAT-FRUC-SRV（2026-12-01）：平面場次協商了 server 協力補幀（/launch 或 /resume 帶 flatFrucSrv=1、不是 VR、
    // flat_fruc_srv 沒關、Windows）。server 在每張 H.264／HEVC（SEI）或 AV1（OBU_PADDING）影像尾端附向量（見 src/flat_mv_wire.h）
    bool flat_fruc_srv = false;
    // 若 client 要求 flatFrucSrv=1 但這場不提供，記下簡短原因給可選欄位 <VipleStreamFlatFrucSrvReason>
    std::string flat_fruc_srv_reason;
    /// §FRUC-3X-HOSTFPS：client 開場要的是三倍（flatFrucSrvRatio=3，2.1.142 起）；中途可能改要 1/2，選顯示器更新率時要留餘地
    bool flat_fruc_triple = false;
    /// §FRUC-HOSTHZ：這個項目就是一個遊戲。Desktop、Big Picture 裡會換不同的遊戲，不能拿上一場的顯示卡用量當準
    bool single_game = false;
    /// §FRUC-HOSTHZ：接回還在跑的遊戲（/resume），不是新開的
    bool resumed = false;

    // §STREAM-ID：client 在 /launch 或 /resume 帶來的編號。空字串＝沒帶，或格式不合格。
    // 不含身分、不寫進磁碟。server 沒有配對的另一端時不自己產生。
    std::string viple_stream_id;

    // 這一場宣告會用來開中繼隧道的 peer UUID 清單（TCP／UDP 隧道共用）。declared＝query 有
    // viplerelay_tunnels 參數（即使格式壞掉也算有宣告，隧道一律拒絕）；舊 client 沒帶＝declared false。
    bool relay_peer_declared = false;
    bool relay_peer_valid = true;
    std::vector<std::string> relay_peer_uuids;

    // §Q-SESSION-TOKEN（R020）：這次 RTSP DESCRIBE 發給 client 的 nonce（a=x-viple-quic-proof）。沒有＝沒發
    // （MP-QUIC 沒開）。只在 RTSP 執行緒讀寫；ANNOUNCE 用它和 gcm_key（rikey）算這場 QUIC 連線要出示的證明
    std::optional<quic_session_proof::nonce_t> quic_proof_nonce;
    // §Q-SESSION-TOKEN v2：DESCRIBE 廣告 v2 能力時記下自己的 QUIC 葉憑證 SHA-256，ANNOUNCE 的 v2 證明要納入
    std::optional<quic_session_proof::cert_sha256_t> quic_proof_cert_sha256;
  };

  void launch_session_raise(std::shared_ptr<launch_session_t> launch_session);

  /**
   * @brief Clear state for the specified launch session.
   * @param launch_session_id The ID of the session to clear.
   */
  void launch_session_clear(uint32_t launch_session_id);

  /**
   * @brief Get the number of active sessions.
   * @return Count of active sessions.
   */
  int session_count();

  /**
   * @brief Terminates all running streaming sessions.
   */
  void terminate_sessions();

  /**
   * @brief §M01-D：終止指定 client（TLS 憑證 UUID）自己殘留的 stream session。
   *
   * 同一個 client 被強制關閉（沒送 /cancel、沒斷 ENet）後立刻重開時，
   * 舊 session 仍在 host 上編碼；MP-QUIC 只以 IP 當 key，新 client 的
   * QUIC 連線一連上，舊 session 的畫面就會灌進新連線（-101 事故）。
   * nvhttp 的 /resume、/launch 在擁有權判斷通過之後、檢查
   * session_count() 之前呼叫，讓流程走「斷線後 resume」的正規路徑。
   *
   * @param uuid 呼叫者的 TLS 憑證 UUID；空字串（身分未知）時不做任何事。
   * @param via  呼叫端（"/resume" 或 "/launch"），只用於 log。
   * @param include_unknown 連身分不明的場次（例如經中繼連進來的，沒有憑證）一起終止；停用裝置時用。
   * @return 被終止的 session 數。
   */
  int terminate_sessions_for_client(const std::string &uuid, const char *via, bool include_unknown = false);

  /**
   * @brief Runs the RTSP server loop.
   */
  void start();
}  // namespace rtsp_stream
