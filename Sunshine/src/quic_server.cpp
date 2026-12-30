/**
 * @file src/quic_server.cpp
 * @brief VipleStream MP-QUIC server implementation.
 */
#ifdef VIPLE_MPQUIC

#include "quic_server.h"
#include "quic_cert_pin.h"  // §REVIEW-1213 H4
#include "quic_last_resort.h"  // §Q-SEVERE-ESCAPE
#include "config.h"
#include "datagram_retry.h"  // §Q-DGRAM-RETRY
#include "logging.h"

#include <picoquic.h>
#include <picoquic_utils.h>
#include <algorithm>
#include <filesystem>
#include <random>  // §Q-PUNCH：STUN 交易編號在 RAND_bytes 失敗時的後備
#include <iomanip>
#include <string>

// OpenSSL for ECDSA cert generation
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
// Congestion algorithm symbols live in their own headers
#include <picoquic_bbr.h>
#include <picoquic_cubic.h>
#include <picoquic_newreno.h>
// picotls minicrypto for ECDSA P-256 signing bypass
// (picotls-openssl signing under MinGW/UCRT64 + OpenSSL 3.x silently
//  fails for ALL key types — the CertificateVerify never gets signed.
//  Workaround: create picoquic context with NULL cert/key, then manually
//  load cert via ptls_load_certificates and key via minicrypto.)
#include <picoquic_internal.h>
#include <picotls.h>
#include <picotls/minicrypto.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <mswsock.h>   // LPFN_WSARECVMSG, WSAID_WSARECVMSG
  #pragma comment(lib, "ws2_32.lib")
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #define SOCKET int
  #define INVALID_SOCKET (-1)
  #define closesocket(fd) (::close(fd))
  #include <cerrno>
  #include <fcntl.h>
  #include "quic_linux_sock.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <unordered_map>

// §K.4: 需要存取全域 dispose 函式指標，在載入 minicrypto 金鑰後
// 清除它，避免 OpenSSL dispose 對 minicrypto 結構做錯誤 cast。
#include <picoquic_crypto_provider_api.h>

extern "C" {
#include "rswrapper.h"
}

using namespace std::chrono_literals;

// §5b FEC constants for video datagrams
// §REVIEW-1224 P3-6：不修——每 4 個固定附 2 個冗餘（總流量 1.5 倍），不看有沒有丟包。沒丟包時改成附 1 個可以省六分之一流量，
// 但 MP-QUIC 預設關，會開的就是線路不穩的人：剛開始連掉兩包的那一組會救不回來；而且 client 判斷缺口湊不湊得齊時假設
// 冗餘有 2 個（quicFecGapStillCompletable），會多等到最長期限才跳過，那一刻反而更卡。不拿復原能力換乾淨時的流量。
static constexpr int FEC_DATA_SHARDS   = 4;
static constexpr int FEC_PARITY_SHARDS = 2;
static constexpr int FEC_TOTAL_SHARDS  = 6;
static constexpr int FEC_SHARD_MAX     = 1500;
static constexpr uint8_t FEC_PARITY_FLAG = 0x80;

// Datagram frame header (must match moonlight-common-c QuicTransport.h)
#pragma pack(push, 1)
struct QuicDgramHeader {
  uint8_t flowType;
  uint8_t reserved;
  uint16_t seq;   // big-endian
};
#pragma pack(pop)

static constexpr size_t DGRAM_HDR_SIZE = sizeof(QuicDgramHeader);

// Flow type constants (must match QuicTransport.h)
static constexpr uint8_t FLOW_VIDEO   = 0x01;
static constexpr uint8_t FLOW_AUDIO   = 0x02;
static constexpr uint8_t FLOW_CONTROL = 0x03;
static constexpr uint8_t FLOW_PUNCH   = 0x05;  // §Q-PUNCH：必須和 client QUIC_FLOW_PUNCH（QuicPunch.h）相同

// SignCertProxy 已移除 — §K.3 診斷完畢、§K.4 握手成功。

namespace quic_server {

  // §K.9-TS6（§PERF-1113）：peer 是不是 Tailscale 的 IPv6 位址（fd7a:115c:a1e0::/48）。
  // 這種路徑 MTU 固定 1280，超過的封包過不去，§K.8／§K.9 先假設 1500 的作法在這裡必定落空。
  // 只認 IPv6：IPv4 的 100.64.0.0/10（含 dual-stack socket 上的 ::ffff:100.x.y.z）大包會被 IP 分片
  // 送達、不是黑洞，boost 在那裡有效；把它也擋掉，區網尺寸（約 1392 B）的 client 換路到 Tailscale
  // 時影像會全部被 DATAGRAM_TOO_LONG 擋下。
  static bool isTailscaleUlaV6(const struct sockaddr_storage &addr) {
    if (addr.ss_family != AF_INET6) {
      return false;
    }
    static constexpr uint8_t kTailscaleUlaPrefix[6] = {0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0};
    const auto *v6 = reinterpret_cast<const struct sockaddr_in6 *>(&addr);
    return std::memcmp(v6->sin6_addr.s6_addr, kTailscaleUlaPrefix, sizeof(kTailscaleUlaPrefix)) == 0;
  }

  /// §Q-SEVERE-ESCAPE：對端是不是 Tailscale 的位址（IPv4 的 100.64.0.0/10，含 ::ffff: 寫法；或上面的 IPv6 段）
  static bool isTailscalePeer(const struct sockaddr_storage &addr) {
    uint32_t v4 = 0;
    if (addr.ss_family == AF_INET) {
      v4 = ntohl(reinterpret_cast<const struct sockaddr_in *>(&addr)->sin_addr.s_addr);
    } else if (addr.ss_family == AF_INET6) {
      const auto *v6 = reinterpret_cast<const struct sockaddr_in6 *>(&addr);
      if (!IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr)) {
        return isTailscaleUlaV6(addr);
      }
      std::memcpy(&v4, &v6->sin6_addr.s6_addr[12], sizeof(v4));
      v4 = ntohl(v4);
    }
    return (v4 & 0xFFC00000u) == 0x64400000u;
  }

  // §Q-PUNCH：IPv4 目的位址在雙棧監聽 socket 上要包成 IPv4-mapped IPv6 才能 sendto（和 ioLoop 送 QUIC 封包同一招）。
  // 回傳填好的 sockaddr 長度。
  static int punchMappedDest(std::uint32_t ipv4HostOrder, std::uint16_t portHostOrder,
                             struct sockaddr_storage &out) {
    std::memset(&out, 0, sizeof(out));
    auto *v6 = reinterpret_cast<struct sockaddr_in6 *>(&out);
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(portHostOrder);
    v6->sin6_addr.s6_addr[10] = 0xFF;
    v6->sin6_addr.s6_addr[11] = 0xFF;
    const std::uint32_t netIp = htonl(ipv4HostOrder);
    std::memcpy(&v6->sin6_addr.s6_addr[12], &netIp, sizeof(netIp));
    return static_cast<int>(sizeof(struct sockaddr_in6));
  }

  // ── QuicSession ──────────────────────────────────────────

  QuicSession::QuicSession(picoquic_cnx_t *cnx) : _cnx(cnx) {
    _fecRs = reed_solomon_new(FEC_DATA_SHARDS, FEC_PARITY_SHARDS);
  }

  QuicSession::~QuicSession() {
    if (_fecRs) {
      reed_solomon_release(_fecRs);
      _fecRs = nullptr;
    }
  }

  // §REVIEW-1215 R020：呼叫端已持 _pendingMutex。超過上限時優先丟最舊的 video datagram（串流可承受掉一格），
  // 沒有 video 才丟最舊的非 stream 項目，全部都 drop 不了就丟新進來的，保證佇列大小有界。
  void QuicSession::enqueuePendingLocked(PendingDgram &&item) {
    constexpr size_t kMaxPendingQueue = 8192;
    if (_pendingQueue.size() >= kMaxPendingQueue) {
      auto victim = std::find_if(_pendingQueue.begin(), _pendingQueue.end(),
                                 [](const PendingDgram &p) { return !p.isStream && p.flowType == FLOW_VIDEO; });
      if (victim == _pendingQueue.end()) {
        victim = std::find_if(_pendingQueue.begin(), _pendingQueue.end(),
                              [](const PendingDgram &p) { return !p.isStream; });
      }
      if (victim == _pendingQueue.end()) {
        _pendingDropped.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      _pendingQueue.erase(victim);
      _pendingDropped.fetch_add(1, std::memory_order_relaxed);
    }
    _pendingQueue.push_back(std::move(item));
  }

  bool QuicSession::isReady() const {
    // §Q-CNX-ATOMIC-FIX (review batch 2)：sender/stats 執行緒不碰 _cnx，
    // 只讀 IO 執行緒維護的 atomic（舊版讀 _cnx + picoquic_get_cnx_state
    // 與 callback_close 的 _cnx=nullptr / picoquic free 是 TOCTOU UAF）。
    return _ready.load(std::memory_order_acquire);
  }

  // Scheduler constants (must match QuicTransport.h)
  static constexpr int SCHED_AUTO      = 0;
  static constexpr int SCHED_MIN_RTT   = 1;
  static constexpr int SCHED_AGGREGATE = 2;
  static constexpr int SCHED_REDUNDANT = 3;
  static constexpr int SCHED_ECF       = 4;

  bool QuicSession::sendDatagram(uint8_t flowType,
                                  const uint8_t *data, size_t len) {
    if (!isReady())
      return false;

    // §K.4 執行緒安全修正：video/audio 執行緒只負責組裝封包並
    // 推入 _pendingQueue，IO 執行緒在 drainPendingToQuic() 中
    // 統一呼叫 picoquic_queue_datagram_frame()。
    std::vector<uint8_t> frame(DGRAM_HDR_SIZE + len);
    QuicDgramHeader hdr{};
    hdr.flowType = flowType;
    hdr.reserved = 0;
    hdr.seq = htons(_seqCounters[flowType]++);
    std::memcpy(frame.data(), &hdr, DGRAM_HDR_SIZE);
    std::memcpy(frame.data() + DGRAM_HDR_SIZE, data, len);

    {
      PendingDgram item {flowType, SCHED_AUTO, false, false, std::move(frame)};
      item.enqueuedUs = picoquic_current_time();  // §Q-DUP：逐路徑過期要用
      std::lock_guard<std::mutex> lock(_pendingMutex);
      enqueuePendingLocked(std::move(item));  // §REVIEW-1215 R020
    }
    return true;
  }

  // §Q-DUP（§Q-IDR-VIA-QUIC 同款三個註冊點會呼叫）：場次在 /launch 或 /resume 協商了複製就設 true，
  // 換設定時跟著更新或清掉。只在 false → true 那一刻印一行。
  void QuicSession::setDupMode(bool on) {
    const bool was = _dupMode.exchange(on, std::memory_order_acq_rel);
    if (on && !was) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP: on (client asked)";
    }
  }

  // §Q-PUNCH（同 setDupMode 的三個註冊點會呼叫）：只在 false → true 那一刻印一行。
  void QuicSession::setPunchMode(bool on) {
    const bool was = _punchMode.exchange(on, std::memory_order_acq_rel);
    if (on && !was) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PUNCH: on (client asked)";
    }
  }

  // §Q-KEYFRAME-FIRST：影像由同一條送出執行緒依序送，前一個不是完整畫面、這一個是，就是它的開頭
  void QuicSession::markKeyFrame(PendingDgram &dg, bool keyFrame) {
    dg.keyFrame = keyFrame;
    dg.keyFrameStart = keyFrame && !_producerInKeyFrame;
    _producerInKeyFrame = keyFrame;
  }

  bool QuicSession::sendDatagramScheduled(uint8_t flowType,
                                           const uint8_t *data, size_t len,
                                           int scheduler, bool keyFrame) {
    if (!isReady()) {
      // §REVIEW-1215 R020：video／audio 等多執行緒會同時呼叫，原本 static int 遞增是資料競爭，改成 atomic
      static std::atomic<int> notReadyCount{0};
      if (notReadyCount.fetch_add(1, std::memory_order_relaxed) < 5) {
        // §Q-CNX-ATOMIC-FIX：不得在 sender 執行緒讀 _cnx（cnxState 移除）
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §K.7 sendDatagramScheduled: NOT READY"
                           << " flow=" << (int)flowType << " len=" << len;
      }
      return false;
    }

    // §K.4 執行緒安全修正：解析 AUTO → 具體排程策略後，連同封包
    // 資料一起推入 _pendingQueue。路徑品質查詢與 path_status 設定
    // 都延遲到 IO 執行緒的 drainPendingToQuic() 中執行。
    if (scheduler == SCHED_AUTO) {
      switch (flowType) {
      case FLOW_VIDEO:   scheduler = SCHED_ECF; break;
      case FLOW_AUDIO:   scheduler = SCHED_REDUNDANT; break;
      case FLOW_CONTROL: scheduler = SCHED_MIN_RTT; break;
      default:           scheduler = SCHED_MIN_RTT; break;
      }
    }

    // §5b FEC: buffer video datagrams in groups of 4 and produce 2 parity shards
    if (flowType == FLOW_VIDEO && _fecRs) {
      auto &g = _fecGroup;
      int si = g.count;

      g.payloads[si].assign(data, data + len);
      uint16_t seq = _seqCounters[flowType]++;
      if (si == 0) g.baseSeq = seq;
      g.seqs[si] = seq;
      if (si == 0) g.dup = _dupMode.load(std::memory_order_relaxed);  // §Q-DUP：群組開始時記下，parity 跟資料一致

      std::vector<uint8_t> frame(DGRAM_HDR_SIZE + len);
      QuicDgramHeader hdr{};
      hdr.flowType = flowType;
      hdr.reserved = (uint8_t)(si + 1);   // fecInfo: data shard 1-4
      hdr.seq = htons(seq);
      std::memcpy(frame.data(), &hdr, DGRAM_HDR_SIZE);
      std::memcpy(frame.data() + DGRAM_HDR_SIZE, data, len);

      {
        PendingDgram item {flowType, scheduler, false, false, std::move(frame)};
        item.dup = _dupMode.load(std::memory_order_relaxed);  // §Q-DUP：影像在 dup 場次一律標記
        item.enqueuedUs = picoquic_current_time();
        markKeyFrame(item, keyFrame);
        std::lock_guard<std::mutex> lock(_pendingMutex);
        enqueuePendingLocked(std::move(item));  // §REVIEW-1215 R020
      }

      if (++g.count == FEC_DATA_SHARDS) {
        if (!_parityHeld.load(std::memory_order_relaxed)) {
          flushFecParity(scheduler);
        }
        static bool fec_once = false;
        if (!fec_once) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §5b FEC: first group encoded OK"
                          << " baseSeq=" << g.baseSeq
                          << " data=" << FEC_DATA_SHARDS
                          << " parity=" << FEC_PARITY_SHARDS;
          fec_once = true;
        }
        g.count = 0;
      }

      _dgramPushed++;
      return true;
    }

    // Non-video or FEC unavailable: original path
    std::vector<uint8_t> frame(DGRAM_HDR_SIZE + len);
    QuicDgramHeader hdr{};
    hdr.flowType = flowType;
    hdr.reserved = 0;
    hdr.seq = htons(_seqCounters[flowType]++);
    std::memcpy(frame.data(), &hdr, DGRAM_HDR_SIZE);
    std::memcpy(frame.data() + DGRAM_HDR_SIZE, data, len);

    {
      PendingDgram item {flowType, scheduler, false, false, std::move(frame)};
      item.dup = flowType == FLOW_AUDIO && _dupMode.load(std::memory_order_relaxed);  // §Q-DUP：聲音跟影像一起複製，控制 datagram 不複製
      item.enqueuedUs = picoquic_current_time();
      if (flowType == FLOW_VIDEO) {
        markKeyFrame(item, keyFrame);
      }
      std::lock_guard<std::mutex> lock(_pendingMutex);
      enqueuePendingLocked(std::move(item));  // §REVIEW-1215 R020
    }
    _dgramPushed++;
    return true;
  }

  bool QuicSession::sendStream(const uint8_t *data, size_t len) {
    if (!isReady())
      return false;

    // §K.4 執行緒安全：stream 寫入也推入 pending queue，由 IO 執行緒處理
    std::vector<uint8_t> buf(data, data + len);
    {
      std::lock_guard<std::mutex> lock(_pendingMutex);
      enqueuePendingLocked({FLOW_CONTROL, 0, true, false, std::move(buf)});  // §REVIEW-1215 R020
    }
    return true;
  }

  // §Q-REINJECT v1.5.172: 判定當前是否在 reinject 視窗內。
  // 僅在「真正的 failover 切換」開啟視窗（_lastVideoPath ≥ 0 → 新 path ≥ 0），
  // 初始 path 選定（-2 → -1 → 0）不開，否則 reinject 會把 IDR 推到
  // standby path 的 picoquic queue → 堆積塞爆。
  bool QuicSession::isInReinjectionWindow() const {
    uint64_t until = _reinjectWindowUntil.load(std::memory_order_acquire);
    if (until == 0) return false;
    return picoquic_current_time() < until;
  }

  // §Q-REINJECT v1.5.172: XLINK SIGCOMM 2021 reinjection 模式。
  // 把 datagram 推到所有 non-demoted path 的 per-path queue，client
  // 端 depacketizer 用 sequence number 去重，先到的勝出。
  //
  // 用途：PATH-SWITCH 後送 IDR frame——IDR 透過 datagram 在切換縫隙
  // 容易遺失，多路同送確保至少一條 path 送達。
  // §MP-PURGE／§MP-BACKUP-FLIP 共用：刪掉某條路徑 per-path queue 裡的 video
  // datagram，並把 approxVQ 扣回來（IO 執行緒專用）。回傳刪掉的數量。
  int QuicSession::purgeFlowFromPath(picoquic_path_t *p, uint8_t flow) {
    int purged = 0;
    picoquic_misc_frame_header_t *f = p->first_datagram;
    while (f != nullptr) {
      picoquic_misc_frame_header_t *next = f->next_misc_frame;
      if (picoquic_queued_datagram_flow(f) == flow) {
        picoquic_delete_misc_or_dg(&p->first_datagram, &p->last_datagram, f);
        purged++;
      }
      f = next;
    }
    return purged;
  }

  int QuicSession::purgeVideoFromPath(picoquic_path_t *p) {
    const int purged = purgeFlowFromPath(p, FLOW_VIDEO);
    _approxVideoQueueDepth = std::max<int64_t>(0, (int64_t) _approxVideoQueueDepth - purged);
    return purged;
  }

  // §Q-DUP：這條路徑佇列裡某個 flow 的複本數（實數，不用位元組估的）。深度上限由呼叫端在每一批 drain 開頭數一次，
  // 本批排入時遞增；深度有上限（約 150ms 份），走訪成本有界。
  int64_t QuicSession::countQueuedDupFlow(picoquic_path_t *p, uint8_t flow) const {
    int64_t n = 0;
    for (picoquic_misc_frame_header_t *f = p->first_datagram; f != nullptr; f = f->next_misc_frame) {
      if (picoquic_queued_datagram_flow(f) == flow) {
        n++;
      }
    }
    return n;
  }

  // §Q-GRACE-BOUND：連線層與各路徑佇列裡的影像實際有幾個（IO 執行緒專用；走訪整條佇列，不可每批都呼叫）
  int64_t QuicSession::countQueuedVideo() const {
    int64_t n = 0;
    const auto count = [&n](const picoquic_misc_frame_header_t *f) {
      for (; f != nullptr; f = f->next_misc_frame) {
        n += picoquic_queued_datagram_flow(f) == FLOW_VIDEO ? 1 : 0;
      }
    };
    count(_cnx->first_datagram);
    for (int i = 0; i < _cnx->nb_paths; i++) {
      if (_cnx->path[i] != nullptr) {
        count(_cnx->path[i]->first_datagram);
      }
    }
    return n;
  }

  // §Q-KEYFRAME-FIRST：從最舊的丟起，佇列裡的影像只留 keep 個；丟掉的算進 stale，自動碼率馬上看得到（IO 執行緒專用）
  int64_t QuicSession::trimQueuedVideo(int64_t keep) {
    int64_t excess = countQueuedVideo() - keep;
    int64_t evicted = 0;
    const auto trim = [&](picoquic_misc_frame_header_t **first, picoquic_misc_frame_header_t **last) {
      picoquic_misc_frame_header_t *f = *first;
      while (f != nullptr && excess > 0) {
        picoquic_misc_frame_header_t *next = f->next_misc_frame;
        if (picoquic_queued_datagram_flow(f) == FLOW_VIDEO) {
          picoquic_delete_misc_or_dg(first, last, f);
          excess--;
          evicted++;
        }
        f = next;
      }
    };
    trim(&_cnx->first_datagram, &_cnx->last_datagram);
    for (int i = 0; i < _cnx->nb_paths; i++) {
      if (_cnx->path[i] != nullptr) {
        trim(&_cnx->path[i]->first_datagram, &_cnx->path[i]->last_datagram);
      }
    }
    if (evicted > 0) {
      _dgramDroppedStale += evicted;
      _staleDropsForAbr += evicted;
      _lastStaleDropUs.store(picoquic_current_time(), std::memory_order_release);
    }
    _approxVideoQueueDepth = excess + keep;
    return evicted;
  }

  void QuicSession::feedControlStream(const uint8_t *data, size_t len) {
    // 訊息格式（client ControlStream.c）：'I'＝IDR 請求、'P'＝ping，各 1 byte；
    // 'U'＋SS_FRAME_FEC_STATUS（21 bytes）＝22 bytes。
    // §REVIEW-1215 R020：不修——不對 stream #0 限速或設每次呼叫上限：ENet 不通時 client 每個 FEC block 送一則 22 bytes 的
    // 狀態，高幀率下會超過任何保守的上限，而丟掉原始位元組會讓後面的訊息對不齊。只把同一段裡連續重複的 I／P 合併成一次。
    constexpr size_t FEC_MSG_LEN = 1 + 21;
    _ctrlStreamBuf.insert(_ctrlStreamBuf.end(), data, data + len);
    size_t off = 0;
    uint8_t lastSingle = 0;
    while (off < _ctrlStreamBuf.size()) {
      const uint8_t m = _ctrlStreamBuf[off];
      size_t need;
      if (m == 0x49 || m == 0x50) {
        need = 1;
      } else if (m == 0x55) {
        need = FEC_MSG_LEN;
      } else if (m == quic_session_proof::kMarker) {
        // §Q-SESSION-TOKEN：場次證明只在 stream 開頭有效、由 listener 先處理；之後又出現就照長度跳過，
        // 不走下面「不認得的標記」整段丟掉（那會把後面的 I／P／U 一起丟掉）
        need = quic_session_proof::kMsgLen;
      } else {
        // 不認得的標記：無法再對齊，整段丟掉（舊 client 只會送上面三種）
        static int unknownLogs = 0;
        if (unknownLogs++ < 10) {
          BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-CTRL-FRAMING: unknown stream #0 marker 0x"
                             << std::hex << (int) m << std::dec << " — dropping "
                             << (_ctrlStreamBuf.size() - off) << " byte(s)";
        }
        off = _ctrlStreamBuf.size();
        break;
      }
      if (_ctrlStreamBuf.size() - off < need) {
        break;  // 還沒到齊，等下一段
      }
      // 連續相同的 I／P 合併成一次（I 都是要 IDR、P 都是更新存活時間）；U 每次都處理
      const bool duplicateSingle = (m == 0x49 || m == 0x50) && lastSingle == m;
      if (m == quic_session_proof::kMarker) {
        lastSingle = 0;
      } else if (!duplicateSingle) {
        invokeRecvHandler(FLOW_CONTROL, _ctrlStreamBuf.data() + off, need);
        lastSingle = (m == 0x49 || m == 0x50) ? m : 0;
      }
      off += need;
    }
    _ctrlStreamBuf.erase(_ctrlStreamBuf.begin(), _ctrlStreamBuf.begin() + off);
  }

  bool QuicSession::sendDatagramReinject(uint8_t flowType,
                                         const uint8_t *data, size_t len) {
    if (!isReady())
      return false;

    // §Q-REINJECT-FECGAP-FIX (review batch 2)：reinject 遞增共用的
    // _seqCounters[FLOW_VIDEO] 但繞過 _fecGroup。若當下 group 已有
    // 1..3 個 data shard，burst 後續入組的 shard seq 會跳號——client
    // 以 baseSeq = seq - shardIndex 推回 group，跳號使同一 group 被拆
    // 成兩個 bucket：前半配上 parity 會以「已被 burst 占用的 seq」
    // 重建出錯位封包（靠 jitter buffer 去重吸收），後半永遠湊不滿 →
    // failover 後 2 秒（最需要 FEC 時）跨 burst 的 group 必定無法恢復。
    // 修法：先放棄未滿的 group（不發 parity；已送出的 data shard 照常
    // 交付、僅失去 FEC 保護），讓下一個 data shard 從 si=0、新 baseSeq
    // 重新開組，保證 group 內 4 個 data shard seq 連續。
    // 執行緒歸屬：sendDatagramReinject 與 sendDatagramScheduled(VIDEO)
    // 都只在 video broadcast 執行緒呼叫（stream.cpp 同一送出迴圈），
    // _fecGroup 為該執行緒所限，不需加鎖。
    if (flowType == FLOW_VIDEO) {
      _fecGroup.count = 0;
    }

    // 組好 frame（同 sendDatagram 的 header 格式）。Reinject 期間
    // 多份 datagram 共用同一個 sequence number，由 client 端去重。
    std::vector<uint8_t> frame(DGRAM_HDR_SIZE + len);
    QuicDgramHeader hdr{};
    hdr.flowType = flowType;
    hdr.reserved = 0;
    hdr.seq = htons(_seqCounters[flowType]++);
    std::memcpy(frame.data(), &hdr, DGRAM_HDR_SIZE);
    std::memcpy(frame.data() + DGRAM_HDR_SIZE, data, len);

    {
      // reinject=true → drain loop 看到此 flag 會 fan-out 到所有 active path
      PendingDgram item {flowType, SCHED_AUTO, false, true, std::move(frame)};
      item.dup = _dupMode.load(std::memory_order_relaxed);  // §Q-DUP：dup 場次裡 reinject 的 IDR 也走逐路徑複製（一條一份），不用同路三份
      item.enqueuedUs = picoquic_current_time();
      if (flowType == FLOW_VIDEO) {
        markKeyFrame(item, true);  // 只有完整畫面會走這裡
      }
      std::lock_guard<std::mutex> lock(_pendingMutex);
      enqueuePendingLocked(std::move(item));  // §REVIEW-1215 R020
    }
    _dgramPushed++;
    _dgramQueuedByFlow[flowType < 4 ? flowType : 0]++;
    return true;
  }

  void QuicSession::flushFecParity(int scheduler) {
    auto &g = _fecGroup;

    size_t maxLen = 0;
    for (int i = 0; i < FEC_DATA_SHARDS; i++) {
      if (g.payloads[i].size() > maxLen)
        maxLen = g.payloads[i].size();
    }
    if (maxLen == 0 || maxLen > FEC_SHARD_MAX)
      return;

    uint8_t shardBufs[FEC_TOTAL_SHARDS][FEC_SHARD_MAX];
    uint8_t *shards[FEC_TOTAL_SHARDS];
    std::memset(shardBufs, 0, sizeof(shardBufs));

    for (int i = 0; i < FEC_TOTAL_SHARDS; i++)
      shards[i] = shardBufs[i];
    for (int i = 0; i < FEC_DATA_SHARDS; i++)
      std::memcpy(shardBufs[i], g.payloads[i].data(), g.payloads[i].size());

    reed_solomon_encode(_fecRs, shards, FEC_TOTAL_SHARDS, (int)maxLen);

    // Parity payload: [len0:2 BE][len1:2 BE][len2:2 BE][len3:2 BE][parity: maxLen]
    static constexpr size_t META_SIZE = FEC_DATA_SHARDS * sizeof(uint16_t);

    for (int p = 0; p < FEC_PARITY_SHARDS; p++) {
      size_t payloadLen = META_SIZE + maxLen;
      std::vector<uint8_t> frame(DGRAM_HDR_SIZE + payloadLen);

      QuicDgramHeader hdr{};
      hdr.flowType = FLOW_VIDEO;
      hdr.reserved = FEC_PARITY_FLAG | (uint8_t)(p + 1);  // 0x81, 0x82
      hdr.seq = htons(g.baseSeq);
      std::memcpy(frame.data(), &hdr, DGRAM_HDR_SIZE);

      uint8_t *meta = frame.data() + DGRAM_HDR_SIZE;
      for (int i = 0; i < FEC_DATA_SHARDS; i++) {
        uint16_t pl = htons((uint16_t)g.payloads[i].size());
        std::memcpy(meta + i * 2, &pl, 2);
      }
      std::memcpy(meta + META_SIZE, shards[FEC_DATA_SHARDS + p], maxLen);

      {
        PendingDgram item {FLOW_VIDEO, scheduler, false, false, std::move(frame)};
        item.dup = g.dup;  // §Q-DUP：parity 也要複製，跟它那組資料同一份旗標
        item.enqueuedUs = picoquic_current_time();
        std::lock_guard<std::mutex> lock(_pendingMutex);
        enqueuePendingLocked(std::move(item));  // §REVIEW-1215 R020
      }
    }
  }

  // §Q-ACCT 2026-09-29：影像資料 shard 的逐序號狀態（診斷用，IO 執行緒）。
  // parity（reserved 最高位）共用 baseSeq，不列入。
  void QuicSession::acctMark(const uint8_t *dgram, size_t len, uint8_t state) {
    if (dgram == nullptr || len < DGRAM_HDR_SIZE) return;
    auto *h = reinterpret_cast<const QuicDgramHeader *>(dgram);
    if (h->flowType != FLOW_VIDEO || (h->reserved & 0x80)) return;
    uint16_t seq = ntohs(h->seq);
    uint8_t &cur = _acctSeqState[seq];
    switch (state) {
      case 1: if (cur == 0) cur = 1; break;
      case 2: cur = 2; _acctDgAcked++; break;
      case 3: if (cur != 2) cur = 3; _acctDgLost++; break;
      case 4: cur = (cur == 3) ? 4 : cur; _acctDgSpurious++; break;
      default: break;
    }
  }

  // §Q-RESEND：client 只有在複製模式才會等缺的封包，其他場次補了也用不到
  void QuicSession::noteVideoLost(const uint8_t *dgram, size_t len, uint64_t sentUs) {
    if (dgram == nullptr || len < DGRAM_HDR_SIZE || !_dupMode.load(std::memory_order_relaxed)) {
      return;
    }
    const auto *h = reinterpret_cast<const QuicDgramHeader *>(dgram);
    if (h->flowType != FLOW_VIDEO || (h->reserved & FEC_PARITY_FLAG)) {
      return;
    }
    _resendStats.lost++;
    switch (_resendPolicy.on_lost(ntohs(h->seq), sentUs, picoquic_current_time())) {
      case quic_loss_resend::verdict_e::resend:
        _resendQueue.emplace_back(dgram, dgram + len);
        break;
      case quic_loss_resend::verdict_e::acked: _resendStats.acked++; break;
      case quic_loss_resend::verdict_e::late: _resendStats.late++; break;
      case quic_loss_resend::verdict_e::repeated: _resendStats.repeated++; break;
      case quic_loss_resend::verdict_e::budget: _resendStats.budget++; break;
    }
  }

  void QuicSession::flushResends() {
    if (!_resendQueue.empty()) {
      std::vector<quic_loss_resend::path_t> paths;
      for (int i = 0; i < _cnx->nb_paths; i++) {
        const auto *p = _cnx->path[i];
        if (p == nullptr) {
          continue;
        }
        quic_dup_policy::path_t c;
        c.index = i;
        c.id = p->unique_path_id;
        c.verified = p->first_tuple != nullptr && p->first_tuple->challenge_verified;
        c.demoted = p->path_is_demoted;
        c.backup = p->path_is_backup;
        c.cwin = p->cwin;
        if (quic_dup_policy::eligible(c)) {
          paths.push_back({i, p->smoothed_rtt, p->bytes_in_transit < p->cwin,
                           std::find(_dupStandbyIds.begin(), _dupStandbyIds.end(), c.id) != _dupStandbyIds.end()});
        }
      }
      const int idx = quic_loss_resend::pick_path(paths);
      for (auto &dg : _resendQueue) {
        if (idx < 0 || picoquic_queue_datagram_frame_on_path(_cnx, idx, dg.size(), dg.data()) != 0) {
          _resendStats.noPath++;
          continue;
        }
        // 對方正在等這一份，排到還沒送的影像前面。同一批的先後不重要，client 照序號排
        auto *p = _cnx->path[idx];
        quic_video_backlog::move_last_before_first_video(p->first_datagram, p->last_datagram, [](const auto *f) {
          return picoquic_queued_datagram_flow(f) == FLOW_VIDEO;
        });
        _dupPaths[p->unique_path_id].depthVideo++;
        _approxVideoQueueDepth++;
        _resendStats.sent++;
      }
      _resendQueue.clear();
    }
    const uint64_t now = picoquic_current_time();
    if (_resendStats.lost != _resendLoggedLost && now - _resendLogUs >= 10000000) {
      _resendLogUs = now;
      _resendLoggedLost = _resendStats.lost;
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-RESEND: lost=" << _resendStats.lost << " resent=" << _resendStats.sent
                      << " otherPathDelivered=" << _resendStats.acked << " tooLate=" << _resendStats.late
                      << " gaveUp=" << _resendStats.repeated << " overBudget=" << _resendStats.budget
                      << " noPath=" << _resendStats.noPath << " (whole session)";
    }
  }

  void QuicSession::acctDump(bool closing) {
    // §LOG-TRIM：每次都掃 65536 格、印三行，大多跟上一次一樣。序號清單只在有新的遺失（或連線結束）時印；
    // 沒有新遺失時總數那一行 60 秒一次。
    const uint64_t now = picoquic_current_time();
    const bool newLoss = _acctDgLost != _acctDumpedLost || _acctDgSpurious != _acctDumpedSpurious;
    if (!closing && !newLoss && _acctPrintedUs != 0 && now - _acctPrintedUs < 60000000) {
      return;
    }
    _acctPrintedUs = now;
    _acctDumpedLost = _acctDgLost;
    _acctDumpedSpurious = _acctDgSpurious;
    uint64_t n[5] = {};
    std::string lost, pending;
    int nl = 0, np = 0;
    for (int s = 0; s < 65536; s++) {
      uint8_t st = _acctSeqState[s];
      if (st < 5) n[st]++;
      if (st == 3 && nl < 40) { lost += " " + std::to_string(s); nl++; }
      if (st == 1 && np < 40) { pending += " " + std::to_string(s); np++; }
    }
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-ACCT dgram: queued-only=" << n[1] << " acked=" << n[2]
                    << " lost=" << n[3] << " spurious=" << n[4]
                    << " (events acked=" << _acctDgAcked << " lost=" << _acctDgLost
                    << " spurious=" << _acctDgSpurious << ")";
    if (!closing && !newLoss) {
      return;
    }
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-ACCT lost seqs:" << lost;
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-ACCT queued-never-acked seqs:" << pending;
  }

  int QuicSession::pickLastResortPath(uint64_t nowUs) const {
    quic_last_resort::path_t cand[16];
    size_t n = 0;
    for (int i = 0; i < _cnx->nb_paths && n < std::size(cand); i++) {
      const auto *p = _cnx->path[i];
      if (p == nullptr || p->first_tuple == nullptr) continue;
      auto &c = cand[n++];
      c.index = i;
      c.current = i == _lastVideoPath;
      c.usable = (i == 0 || p->first_tuple->challenge_verified) && !p->path_is_demoted && p->nb_retransmit == 0;
      c.overlay = isTailscalePeer(p->first_tuple->peer_addr);
      c.rtt_us = p->smoothed_rtt;
      for (const auto &snap : _escSnaps) {
        if (snap.used && snap.pathId == p->unique_path_id) c.left_bad_us = snap.leftBadUs;
      }
    }
    return quic_last_resort::pick(std::span<const quic_last_resort::path_t>(cand, n), nowUs);
  }

  void QuicSession::drainPendingToQuic() {
    // §K.4：從 _pendingQueue 取出所有待發項目，在 IO 執行緒上
    // 統一呼叫 picoquic API（picoquic 是單執行緒設計，所有
    // API 呼叫必須在同一執行緒）。
    //
    // 先 swap 再處理——持鎖時間極短（一次 vector swap），不會
    // 阻塞 video/audio 的高頻 enqueue。
    std::vector<PendingDgram> batch;
    {
      std::lock_guard<std::mutex> lock(_pendingMutex);
      batch.swap(_pendingQueue);
    }
    {  // §Q-ACCT：每 10 秒在 IO 執行緒印一次逐序號累計（close 不一定經過 callback）
      // 時間記在每條連線自己身上：原本是執行緒共用的，同時有兩條連線時只有一條印得到
      uint64_t nowAcct = picoquic_current_time();
      if (nowAcct - _acctDumpUs > 10000000) {
        if (_acctDumpUs != 0) acctDump(false);
        _acctDumpUs = nowAcct;
      }
    }
    if (_cnx != nullptr) {  // §Q-ACCT：IO 執行緒上抄一份計數給統計執行緒
      // §Q-STALL-RXFRESH（12-18）：收包時間每次 drain 都抄（在下面「batch 空就 return」之前）。原本只在
      // updateStatsCache 抄，那裡每 500 次「非空」drain 才跑一次，靜止桌面約 8 秒一次，§Q-STALL-FALLBACK 的
      // 6 秒門檻因此誤判 client 沒回應、把正常的 QUIC 收掉（12-18 主機 pktmon：client 的 QUIC 封包每秒 67 個照常到）
      _latestRxUs.store(_cnx->latest_receive_time, std::memory_order_release);
      _acctPqSent.store(_cnx->nb_packets_sent, std::memory_order_relaxed);
      _acctPqRecv.store(_cnx->nb_packets_received, std::memory_order_relaxed);
      _acctRetx.store(_cnx->nb_retransmission_total, std::memory_order_relaxed);
      _acctSpurious.store(_cnx->nb_spurious, std::memory_order_relaxed);

      // §Q-PARITY-HOLD：線路窄到連最低碼率都塞住時，先不附補償封包
      const uint64_t lost = _cnx->nb_retransmission_total > _cnx->nb_spurious ? _cnx->nb_retransmission_total - _cnx->nb_spurious : 0;
      const bool hold = _parityHold.update(_lastStaleDropUs.load(std::memory_order_relaxed), _cnx->nb_packets_sent, lost, picoquic_current_time());
      if (_parityHeld.exchange(hold, std::memory_order_relaxed) != hold) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PARITY-HOLD: repair packets " << (hold ? "paused - the line is full, not lossy" : "back on")
                        << " (sent=" << _cnx->nb_packets_sent << " lost=" << lost << ')';
      }
    }

    if (_cnx != nullptr) {
      flushResends();  // §Q-RESEND
    }

    if (batch.empty())
      return;
    if (!_cnx) {
      // §Q-DGRAM-RETRY：連線已收掉時整批放棄也要計數，不能默默丟掉。
      for (const auto &dg : batch) {
        const uint8_t ft = dg.flowType < 4 ? dg.flowType : 0;
        if (!dg.isStream) {
          _dgramDroppedByFlow[ft].fetch_add(1, std::memory_order_relaxed);
        }
      }
      _pendingDropped.fetch_add(batch.size(), std::memory_order_relaxed);
      return;
    }

    // §K.13 UAF guard 2026-05-26 — 對齊 PC 端 moonlight-qt §K.13 fix。
    // drainPendingToQuic 在 server send-side thread 跑，跟 picoquic ioLoop
    // 是 cross-thread。如果 cnx 已進 disconnecting/disconnected（client
    // 突然斷線觸發 picoquic 內部 mass path-deletion），下面直接 access
    // _cnx->path[i]->... 跟 picoquic 內部 cleanup race，可能命中 transient
    // freed picoquic_path_t。client 端 v1.5.106 dmp 已實證在
    // sender.c:826 picoquic_predict_packet_header_length 命中此 NULL deref。
    // 在 drain 入口先 bail 一次，避免進入後續路徑 mutation 區。
    if (picoquic_get_cnx_state(_cnx) >= picoquic_state_disconnecting) {
      // §Q-CNX-ATOMIC-FIX (review batch 2)：舊版 isReady 直接讀 cnx state，
      // disconnecting 當下 sender 自然停止；改 atomic 後在此補回同等
      // 語意，避免 close callback 到達前 _pendingQueue 持續堆積。
      _ready.store(false, std::memory_order_release);
      // §Q-DGRAM-RETRY：連線正在關，這批不可能再送出去，計入最終丟棄。
      for (const auto &dg : batch) {
        const uint8_t ft = dg.flowType < 4 ? dg.flowType : 0;
        if (!dg.isStream) {
          _dgramDroppedByFlow[ft].fetch_add(1, std::memory_order_relaxed);
        }
      }
      _pendingDropped.fetch_add(batch.size(), std::memory_order_relaxed);
      return;
    }

    // §Q-STALE 2026-05-27: 用 bytes_sent delta 估算 picoquic 已送出多少
    // datagram，更新 approxVideoQueueDepth。server 編碼 120-156fps 但
    // picoquic 每秒只送 ~60fps → 差額堆積 → client 看到舊畫面 →
    // 滑鼠延遲。這裡減去已送出量，batch loop 裡會加回新入隊量。
    {
      uint64_t currentBytesSent = 0;
      uint64_t delivered = 0;
      std::vector<std::pair<uint64_t, uint64_t>> deliveredPerPath;
      const bool dupDelivered = _dupMode.load(std::memory_order_relaxed);
      for (int i = 0; i < _cnx->nb_paths; i++) {
        if (_cnx->path[i]) {
          currentBytesSent += _cnx->path[i]->bytes_sent;
          delivered += _cnx->path[i]->delivered;
          if (dupDelivered) {
            deliveredPerPath.emplace_back(_cnx->path[i]->unique_path_id, _cnx->path[i]->delivered);
          }
        }
      }
      // §Q-DUP：dup 時同一個 datagram 在每條路徑各送一份，delivered 相加會變兩倍、餵給 ABR 的值就高估一倍。
      // 改成每一小段只算送達最多的那條（見 delivered_total_t）。
      const uint64_t deliveredForRate = dupDelivered ? _dupDelivered.update(deliveredPerPath, picoquic_current_time()) : delivered;
      if (_deliveryRate.on_total(deliveredForRate, picoquic_current_time())) {
        _deliveredKbps.store(_deliveryRate.kbps(), std::memory_order_relaxed);
      }
      int64_t delta = (int64_t)(currentBytesSent - _lastTotalBytesSent);
      _lastTotalBytesSent = currentBytesSent;
      // 估算已發送的 datagram 數。§Q-STALE-DGLEN：用這一場影像 datagram 實際的線上大小換算，餘數留到下一次
      // （bytes_sent 也含 ACK 與音訊，所以是多扣不是少扣——偏向「佇列比實際淺」，真的堆積由 500-drain 的實數校正）
      if (delta > 0) {
        _sentBytesCarry += (uint64_t) delta;
        const uint64_t sent = _sentBytesCarry / _videoDgramWireLen;
        _sentBytesCarry -= sent * _videoDgramWireLen;
        _approxVideoQueueDepth -= (int64_t) sent;
      }
      if (_approxVideoQueueDepth < 0) _approxVideoQueueDepth = 0;
    }

    // bestVideoPath 在這裡預宣告（初始 -1），§K.11 diagnostic block
    // 需要引用它；實際值在下方 Pass 1/2/3 選擇後更新。
    int bestVideoPath = -1;

    // §Q-VIDEOPATH-ID：依 unique_path_id 把上一輪的影像路徑換算回目前的 index。
    // 找不到（那條被刪了）就設成 nb_paths——下游既有的「index 超界＝路徑不存在」
    // 判斷照常生效。
    if (_lastVideoPath >= 0 && _lastVideoPathId != UINT64_MAX) {
      int found = -1;
      for (int i = 0; i < _cnx->nb_paths; i++) {
        if (_cnx->path[i] != nullptr && _cnx->path[i]->unique_path_id == _lastVideoPathId) {
          found = i;
          break;
        }
      }
      int resolved = (found >= 0) ? found : _cnx->nb_paths;
      if (resolved != _lastVideoPath) {
        static int remapLogs = 0;
        if (remapLogs++ < 20) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-VIDEOPATH-ID: video path id=" << _lastVideoPathId
                          << " index " << _lastVideoPath << " -> "
                          << (found >= 0 ? std::to_string(found) : std::string("gone"));
        }
        _lastVideoPath = resolved;
      }
    }

    // §Q-DUP：這一輪的複製集（合格路徑）與逐路徑狀態。合格＝已驗證（challenge_verified，路徑 0 除外）、
    // 沒有 demoted、沒有 backup、cwin 不是 0（quic_dup_policy）。一條都沒有時 dupHandled 恆假，
    // 下面全部走原本的選路與備援路徑，行為跟沒協商時逐項相同。
    // 集合變動時：移出的路徑只清它自己的佇列（影像＋聲音複本），不像 §MP-PURGE 清舊影像路徑那樣整批退回；
    // 還在集裡的路徑（包括上一輪的最佳路徑）繼續載複本，所以最佳路徑中途換人不是 failover（見下方 !dupStillCarrying）。
    const bool dupMode = _dupMode.load(std::memory_order_relaxed);
    std::vector<int> dupEligibleIdx;
    std::vector<uint64_t> dupEligibleIds;
    bool dupStillCarrying = false;  // 上一輪與這一輪的複製集有交集＝同一份資料一直有路徑在送
    bool dupLightNow = false;       // §Q-DUP LIGHT：這一輪的狀態（狀態機在下面 dup 區塊裡更新）
    uint64_t dupPrimaryId = 0;      // §Q-DUP LIGHT：主載路徑 id（dupHasPrimary 為假時無意義）
    bool dupHasPrimary = false;
    bool dupCutNow = false;             // §Q-DUP-CUT：這一輪主路靜默，LIGHT 非關鍵幀同時送存活路徑
    uint64_t dupCutSurvivorId = 0;      // §Q-DUP-CUT 存活路徑 id（dupCutNow 為假時無意義）
    std::vector<char> dupStandbyByIdx;  // §CELL-BIND：path 陣列 index → 這條是不是 standby（latch 後）
    bool dupOnlyStandby = false;        // §CELL-BIND：合格路徑只剩 standby（接手全部影像）
    if (!dupMode) {
      _dupLight.reset();       // §Q-DUP LIGHT：dup 關掉就回 FULL，下次協商不帶舊狀態
      _dupGroupSnap = {};
    }
    if (!dupMode) {
      _dupPrevEligibleIds.clear();
      _dupPromotedIds.clear();
      _dupSeenAvailIds.clear();   // §CELL-BIND：latch 狀態不跨場次
      _dupStandbyIds.clear();
      _dupStatusSeq.clear();
    }
    if (dupMode) {
      std::vector<quic_dup_policy::path_t> pinfos;
      pinfos.reserve((size_t) std::max(0, _cnx->nb_paths));
      for (int i = 0; i < _cnx->nb_paths; i++) {
        auto *p = _cnx->path[i];
        if (p == nullptr) continue;
        quic_dup_policy::path_t candidate;
        candidate.index = i;
        candidate.id = p->unique_path_id;
        candidate.verified = p->first_tuple != nullptr && p->first_tuple->challenge_verified;
        candidate.demoted = p->path_is_demoted;
        // 新路徑一加入就會被設成備援（§MP-PRIMARY），而複製模式可能在那之後才開：第一次看到時改成可用，
        // 不然第二條永遠進不了複製集。只改一次，之後對方自己標備援就照對方的。
        // §CELL-BIND 例外：dup 場次裡對方把計量路徑標 backup 是有意的（只收關鍵幀與聲音，規則在
        // quic_dup_policy）。判別法：host 升回過 available 的路徑（_dupPromotedIds）或 drain 看過它
        // available（_dupSeenAvailIds）之後又被標 backup，只可能來自對方事後送的 PATH_BACKUP 訊框
        //（picoquic frames.c 解碼時直接翻 path_is_backup），latch 成 standby。latch 後 picoquic 端保持
        // available：backup 路徑不在 picoquic 排程器的 candidate 裡（paths.c picoquic_is_path_candidate），
        // 排進它佇列的關鍵幀／聲音送不出去；內容多寡改由下方 dup 路由控制。對方升回 available 時靠
        // status_sequence_to_receive_next 辨認（host 自己升回 available 不動這個序號），解 latch。
        {
          const uint64_t pid = p->unique_path_id;
          bool peerFrame = false;
          auto seqIt = std::find_if(_dupStatusSeq.begin(), _dupStatusSeq.end(),
                                    [pid](const std::pair<uint64_t, uint64_t> &kv) { return kv.first == pid; });
          if (seqIt == _dupStatusSeq.end()) {
            _dupStatusSeq.emplace_back(pid, p->status_sequence_to_receive_next);
          } else {
            peerFrame = p->status_sequence_to_receive_next != seqIt->second;
            seqIt->second = p->status_sequence_to_receive_next;
          }
          const bool usable = (i == 0 || candidate.verified) && !p->path_is_demoted;
          const bool latched = std::find(_dupStandbyIds.begin(), _dupStandbyIds.end(), pid) != _dupStandbyIds.end();
          if (usable && latched && peerFrame && !p->path_is_backup) {
            std::erase(_dupStandbyIds, pid);  // 對方明確升回 available（訊框序號有推進、旗標為 available）
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §CELL-BIND: path id=" << pid << " peer available again, standby latch cleared";
          }
          if (p->path_is_backup && usable) {
            const bool seenAvail = std::find(_dupSeenAvailIds.begin(), _dupSeenAvailIds.end(), pid) != _dupSeenAvailIds.end();
            const bool promoted = std::find(_dupPromotedIds.begin(), _dupPromotedIds.end(), pid) != _dupPromotedIds.end();
            // 序號動過＝對方已經送過狀態訊框，第一次看到就是備援也算對方有意（一般路徑隨後會送 available 解除）
            if (seenAvail || promoted || p->status_sequence_to_receive_next != 0) {
              if (!latched) {
                _dupStandbyIds.push_back(pid);
                BOOST_LOG(info) << "[VIPLE-MPQUIC] §CELL-BIND: path id=" << pid << " peer standby latched (key frames and audio only)";
              }
              picoquic_set_path_status(_cnx, pid, picoquic_path_status_available);
            } else {
              _dupPromotedIds.push_back(pid);
              picoquic_set_path_status(_cnx, pid, picoquic_path_status_available);
              BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP: path id=" << pid << " made available";
            }
          } else if (usable && !p->path_is_backup) {
            if (std::find(_dupSeenAvailIds.begin(), _dupSeenAvailIds.end(), pid) == _dupSeenAvailIds.end()) {
              _dupSeenAvailIds.push_back(pid);
            }
          }
          candidate.standby = std::find(_dupStandbyIds.begin(), _dupStandbyIds.end(), pid) != _dupStandbyIds.end();
        }
        candidate.backup = p->path_is_backup;
        candidate.cwin = p->cwin;
        pinfos.push_back(candidate);
      }
      // §CELL-BIND：路徑被 picoquic 刪掉後把 latch 相關紀錄一起收掉（id 不重用，不清會一直長）
      {
        const auto alive = [&](uint64_t pid) {
          return std::any_of(pinfos.begin(), pinfos.end(), [pid](const quic_dup_policy::path_t &c) { return c.id == pid; });
        };
        std::erase_if(_dupStatusSeq, [&](const std::pair<uint64_t, uint64_t> &kv) { return !alive(kv.first); });
        std::erase_if(_dupSeenAvailIds, [&](uint64_t pid) { return !alive(pid); });
        std::erase_if(_dupStandbyIds, [&](uint64_t pid) { return !alive(pid); });
        std::erase_if(_dupPromotedIds, [&](uint64_t pid) { return !alive(pid); });
      }
      dupStandbyByIdx.assign((size_t) std::max(0, _cnx->nb_paths), 0);
      for (const auto &candidate : pinfos) {
        if (candidate.standby && candidate.index >= 0 && candidate.index < (int) dupStandbyByIdx.size()) {
          dupStandbyByIdx[(size_t) candidate.index] = 1;
        }
      }
      dupOnlyStandby = quic_dup_policy::only_standby_left(pinfos);
      dupEligibleIdx = quic_dup_policy::eligible_indices(pinfos);
      dupEligibleIds.reserve(dupEligibleIdx.size());
      for (int idx : dupEligibleIdx) {
        dupEligibleIds.push_back(_cnx->path[idx]->unique_path_id);
      }
      const uint64_t dupNowUs = picoquic_current_time();
      if (_dupOpenedUs == 0 && !dupEligibleIds.empty()) {
        _dupOpenedUs = dupNowUs;
      }
      std::vector<quic_dup_policy::sample_t> dupSamples;
      dupSamples.reserve(dupEligibleIdx.size());
      for (int idx : dupEligibleIdx) {
        auto *p = _cnx->path[idx];
        quic_dup_policy::sample_t s;
        s.id = p->unique_path_id;
        s.queueing_us = p->smoothed_rtt > p->rtt_min ? (std::int64_t) (p->smoothed_rtt - p->rtt_min) : 0;
        s.smoothed_rtt_us = p->smoothed_rtt;
        s.rtt_min_us = p->rtt_min;  // §Q-DUP LIGHT：逐路徑門檻用（抖動不當塞車）
        s.bytes_in_transit = p->bytes_in_transit;  // §Q-DUP LIGHT：停住判定用（>0 才算有資料在途中）
        s.progress_bytes = p->delivered;
        s.standby = idx >= 0 && idx < (int) dupStandbyByIdx.size() && dupStandbyByIdx[(size_t) idx] != 0;  // §CELL-BIND
        dupSamples.push_back(s);
      }
      // §Q-DUP LIGHT：狀態機只吃上面抄來的樣本與 allDropped 累計；改變時印一行，救援回 FULL 時額外要一張 IDR（見下）。
      const auto dupTransition = _dupLight.update(dupNowUs, dupSamples, _dupAllDropped, _dupOpenedUs);
      dupOnlyStandby = dupOnlyStandby || _dupLight.standby_carry();  // §CELL-BIND：代班中 standby 也拿全部影像
      _dupShedding.store(_dupLight.shedding(dupNowUs), std::memory_order_relaxed);
      dupLightNow = _dupLight.in_light();
      dupHasPrimary = _dupLight.has_primary();
      dupPrimaryId = _dupLight.primary_id();
      dupCutNow = dupTransition.cut_active;              // §Q-DUP-CUT
      dupCutSurvivorId = dupTransition.cut_survivor_id;  // §Q-DUP-CUT
      // 給自動碼率的排隊時間：FULL 看最通暢那條（既有行為不變）；LIGHT 改看主載那條——LIGHT 後別條只載
      // 關鍵幀與聲音，排隊時間本來就低，看最小值會以為線路沒塞、碼率不會降。主載那條才是「一份放不放得下」
      // 的真相：先進 LIGHT 減掉一份複本，連一份都塞不下時再由自動碼率動作。
      _dupQueueingUs.store(dupLightNow && dupCutNow && dupTransition.cut_queueing_us >= 0
                               ? dupTransition.cut_queueing_us  // §Q-DUP-CUT：主路凍結的排隊時間是舊數字，改看存活路
                               : dupLightNow && dupTransition.primary_queueing_us >= 0
                                     ? dupTransition.primary_queueing_us
                                     : dupTransition.least_queueing_us,
                           std::memory_order_relaxed);
      if (dupTransition.cut_changed && (_dupCutLogUs == 0 || dupNowUs - _dupCutLogUs >= 1000000)) {  // 線路抖動時可能反覆開關，一秒最多一行
        _dupCutLogUs = dupNowUs;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP-CUT: " << (dupCutNow ? "on" : "off")
                        << " survivor=" << (dupCutNow ? std::to_string(dupCutSurvivorId) : std::string("-"))
                        << " primary=" << (dupHasPrimary ? std::to_string(dupPrimaryId) : std::string("-"));
      }
      if (dupTransition.ramp_stopped_at != 0) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP: probe stopped at " << dupTransition.ramp_stopped_at
                        << "/4 (primaryQueueingUs=" << dupTransition.primary_queueing_us
                        << " probeWaitUs=" << dupTransition.probe_wait_us << ")";
      }
      if (dupTransition.changed) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP: " << (dupLightNow ? "light" : "full")
                        << " (reason=" << quic_dup_policy::reason_name(dupTransition.reason)
                        << " leastQueueingUs=" << dupTransition.least_queueing_us
                        << " primaryQueueingUs=" << dupTransition.primary_queueing_us
                        << " primary=" << (dupTransition.has_primary ? std::to_string(dupTransition.primary_id) : std::string("-"))
                        << " allDropped=" << dupTransition.all_dropped
                        << " probeWaitUs=" << dupTransition.probe_wait_us << ")";
        if (!dupLightNow &&
            (dupTransition.reason == quic_dup_policy::reason_e::primary_gone ||
             dupTransition.reason == quic_dup_policy::reason_e::primary_stalled)) {
          // 救援：存活路徑在 LIGHT 時只收過關鍵幀，缺的非關鍵幀補不回來，要一張新的完整畫面才解得開，
          // 這是唯一的額外副作用——不進 failover cnx queue、不開 reinject 視窗、不清其他路徑的佇列。
          // IDR 路由（確認過）：狀態機在本輪 drain 開頭先更新成 FULL，stream 的 IDR loop 下一幀就編碼 IDR，
          // 經 sendDatagramScheduled 標 dup 入列；下一輪 drain 的 dupHandled 分支在 FULL 時把同一份排到
          // 這一輪全部合格路徑，存活路徑一定有一份——已離開複製集的死路根本不在名單（它佇列裡的舊複本
          // 也已在集合變動時 purge），停住但仍合格的死路那份只是多餘複本，per-path 佇列各自排程、
          // 不會擋住存活路徑那份；關鍵幀不吃過期、開頭會先清該路徑舊影像（depth 達 copyCap 時）。
          // 聲音在 LIGHT 與 FULL 都送每條合格路徑，救援不改聲音路由，purge 也只清離開那條自己的佇列。
          // 預期停頓：停住判定（300–700ms，primary_gone 為離開複製集當下）＋下一幀編碼（≤1 幀）＋
          // 存活路徑佇列（上限約 150ms 份、滿了完整畫面開頭先清舊影像）＋單程時間；
          // 第一張 IDR 若遺失，light loop 每 500ms 重送（2 秒窗內數次）。
          // §Q-DUP-CUT 在救援之前先接：主路靜默超過 max(3×RTT, 60ms) 就同時送存活路徑，
          // RTT 小時畫面在救援的 IDR 到達前已由存活路徑的非關鍵幀接上（缺口幀仍要等 IDR）。
          _pathSwitchIdrKind.store(2, std::memory_order_release);
        }
      }
      for (uint64_t prevId : _dupPrevEligibleIds) {
        if (std::find(dupEligibleIds.begin(), dupEligibleIds.end(), prevId) != dupEligibleIds.end()) {
          dupStillCarrying = true;
          break;
        }
      }
      for (uint64_t id : dupEligibleIds) {
        auto &st = _dupPaths[id];
        st.id = id;
      }
      if (dupEligibleIds != _dupPrevEligibleIds) {
        std::vector<uint64_t> known;
        known.reserve(_dupPaths.size());
        for (const auto &kv : _dupPaths) {
          known.push_back(kv.first);
        }
        for (uint64_t oldId : known) {
          if (std::find(dupEligibleIds.begin(), dupEligibleIds.end(), oldId) != dupEligibleIds.end()) {
            continue;
          }
          picoquic_path_t *op = nullptr;
          for (int i = 0; i < _cnx->nb_paths; i++) {
            if (_cnx->path[i] != nullptr && _cnx->path[i]->unique_path_id == oldId) {
              op = _cnx->path[i];
              break;
            }
          }
          if (op != nullptr) {
            // 路徑還在、只是離開複製集（被標 backup／demoted）：只清這條的複本，深度歸零；其他路徑照送
            purgeFlowFromPath(op, FLOW_VIDEO);
            purgeFlowFromPath(op, FLOW_AUDIO);
            auto &st = _dupPaths[oldId];
            st.depthVideo = 0;
            st.depthAudio = 0;
          } else {
            _dupPaths.erase(oldId);  // 路徑已經被 picoquic 刪了，狀態也跟著收掉
          }
        }
        std::string sig = "[";
        for (size_t i = 0; i < dupEligibleIds.size(); ++i) {
          if (i > 0) sig += " ";
          sig += std::to_string(dupEligibleIds[i]);
        }
        sig += "]";
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP: paths=" << sig;
        _dupPrevEligibleIds = dupEligibleIds;
      }
      // 有 dup 資料要排時，先把每條合格路徑的佇列深度實數一次（本批排入再遞增，見 countQueuedDupFlow）
      const bool batchHasDup = std::any_of(batch.begin(), batch.end(), [](const PendingDgram &dg) {
        return dg.dup && !dg.isStream && (dg.flowType == FLOW_VIDEO || dg.flowType == FLOW_AUDIO);
      });
      // 塞住時佇列有幾百個，每一輪都走訪很貴：幾毫秒數一次，中間靠排入時遞增（只會高估）
      const uint64_t nowCount = picoquic_current_time();
      if (batchHasDup && nowCount - _dupCountUs >= 3000) {
        _dupCountUs = nowCount;
        for (int idx : dupEligibleIdx) {
          auto *p = _cnx->path[idx];
          auto &st = _dupPaths[p->unique_path_id];
          st.depthVideo = countQueuedDupFlow(p, FLOW_VIDEO);
          st.depthAudio = countQueuedDupFlow(p, FLOW_AUDIO);
        }
      }
      // §Q-DUP 10s：逐路徑複本／上限丟／過期丟累計與 RTT；allDropped 是整場「所有合格路徑都丟了同一段」的累計
      const uint64_t nowDupLog = picoquic_current_time();
      if (_dupLogUs == 0) {
        _dupLogUs = nowDupLog;
      } else if (nowDupLog - _dupLogUs >= 10000000) {
        _dupLogUs = nowDupLog;
        std::vector<uint64_t> ids;
        ids.reserve(_dupPaths.size());
        for (const auto &kv : _dupPaths) {
          ids.push_back(kv.first);
        }
        std::sort(ids.begin(), ids.end());
        for (uint64_t id : ids) {
          const auto &st = _dupPaths[id];
          uint64_t rttMs = 0;
          for (int i = 0; i < _cnx->nb_paths; i++) {
            if (_cnx->path[i] != nullptr && _cnx->path[i]->unique_path_id == id) {
              rttMs = _cnx->path[i]->smoothed_rtt / 1000;
              break;
            }
          }
          const bool elig = std::find(dupEligibleIds.begin(), dupEligibleIds.end(), id) != dupEligibleIds.end();
          const bool standbyLog = std::find(_dupStandbyIds.begin(), _dupStandbyIds.end(), id) != _dupStandbyIds.end();  // §CELL-BIND
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-DUP 10s: path " << id
                          << " copies=" << st.copies
                          << " capDrop=" << st.capDrops
                          << " expired=" << st.expiredDrops
                          << " rtt=" << rttMs << "ms"
                          << " depth=" << st.depthVideo
                          << " eligible=" << (elig ? 1 : 0)
                          << " allDropped=" << _dupAllDropped
                          << " lightSkip=" << st.lightSkips
                          << " standby=" << (standbyLog ? 1 : 0) << " standbySkip=" << st.standbySkips
                          << " state=" << (dupLightNow ? "light" : "full")
                          << " primary=" << (dupHasPrimary ? std::to_string(dupPrimaryId) : "-");
        }
      }
    }

    // §K.11 DIAG: 監控 picoquic datagram queue 深度和 cwnd 狀態。
    // §K.11-PERF 2026-05-27: 修正效能死亡螺旋——v1.5.159 發現 queue
    // 長到 87K 時每次 drain 都遍歷 linked list 計算深度（O(87K)），
    // 加上 `queueDepth > 50` 讓 BOOST_LOG 每次 drain 都執行，
    // I/O overhead 拖慢 ioLoop → queue 繼續增長 → 正反饋螺旋。
    // 量化：87K nodes × ~100ns/cache-miss ≈ 8.7ms/次 × 180fps =
    // 1.57 秒 CPU/秒，單核飽和。修正後降到 ~0.3% CPU。
    // 修正：queue 深度遍歷 + log 全部移入 500-drain 頻率限制內。
    {
      static int diagCounter = 0;
      if (++diagCounter >= 500) {
        diagCounter = 0;
        int queueDepth = 0;
        // §AUD-Q-POISON-FIX 2026-07-17：approxVQ 的校正值只能算 video。
        // 舊版把整條佇列（含 audio）寫進 _approxVideoQueueDepth——07-17
        // 事故中 audio 積壓上千，把 video 的 stale 判定（門檻 60）永久
        // 打穿，所有 video datagram 被 §Q-STALE 整批丟棄（4101 個），
        // client「packets flowing but no decode unit」凍結 13.9s。
        int videoQueueDepth = 0;
        picoquic_misc_frame_header_t* dg = _cnx->first_datagram;
        while (dg != NULL) {
          queueDepth++;
          if (picoquic_queued_datagram_flow(dg) == FLOW_VIDEO) videoQueueDepth++;
          dg = dg->next_misc_frame;
        }
        // §5d: per-path queue 深度也計入
        for (int pi = 0; pi < _cnx->nb_paths; pi++) {
          if (_cnx->path[pi] != nullptr) {
            dg = _cnx->path[pi]->first_datagram;
            while (dg != NULL) {
              queueDepth++;
              if (picoquic_queued_datagram_flow(dg) == FLOW_VIDEO) videoQueueDepth++;
              dg = dg->next_misc_frame;
            }
          }
        }
        if (queueDepth > 0) {
          _dgramPendingPeak = std::max(_dgramPendingPeak.load(), (uint64_t)queueDepth);
        }
        // §Q-STALE: 用實際遍歷值校正估計量，防止 bytes_sent 估算偏移
        _approxVideoQueueDepth = videoQueueDepth;
        if (dupMode && !dupEligibleIdx.empty()) {
          // §Q-DUP：實數是所有路徑複本加總（dup 時同一個 datagram 有好幾份節點），直接用它判 §Q-STALE 會把
          // 慢路徑堆的深度算到快路徑頭上、整批丟掉。改用最通暢那條的逐路徑深度（上限在上面已實數）。
          std::int64_t depths[32] = {};
          std::size_t depthCount = 0;
          for (int idx : dupEligibleIdx) {
            // §CELL-BIND：standby 只載關鍵幀，深度本來就低，算進最小值會以為佇列空（和 LIGHT 只看主載同理）
            if (!dupOnlyStandby && idx >= 0 && idx < (int) dupStandbyByIdx.size() && dupStandbyByIdx[(size_t) idx] != 0) {
              continue;
            }
            if (idx < 0 || idx >= _cnx->nb_paths || _cnx->path[idx] == nullptr) {
              continue;
            }
            const auto it = _dupPaths.find(_cnx->path[idx]->unique_path_id);
            if (it != _dupPaths.end() && depthCount < 32) {
              depths[depthCount++] = it->second.depthVideo;
            }
          }
          _approxVideoQueueDepth = quic_dup_policy::min_depth(depths, depthCount);
          if (dupLightNow && dupHasPrimary) {
            // §Q-DUP LIGHT：別條只載關鍵幀，深度本來就低；看最小值會以為佇列空。整場影像的深度看主載那條。
            const auto primaryIt = _dupPaths.find(dupPrimaryId);
            if (primaryIt != _dupPaths.end()) {
              _approxVideoQueueDepth = primaryIt->second.depthVideo;
            }
          }
        }
        // 用 _lastVideoPath（上一次 drain cycle 的結果），因為此處
        // 新一輪的 bestVideoPath 還沒計算（Pass 1/2/3 在 §K.11 之後）。
        int diagPathIdx = (_lastVideoPath >= 0) ? _lastVideoPath : 0;
        uint64_t cwnd = 0, inFlight = 0;
        if (diagPathIdx < _cnx->nb_paths && _cnx->path[diagPathIdx] != nullptr) {
          cwnd = _cnx->path[diagPathIdx]->cwin;
          inFlight = _cnx->path[diagPathIdx]->bytes_in_transit;
        }
        uint64_t nbLosses = 0, nbRetransmit = 0, totalBytesLost = 0;
        if (diagPathIdx < _cnx->nb_paths && _cnx->path[diagPathIdx] != nullptr) {
          nbLosses = _cnx->path[diagPathIdx]->nb_losses_found;
          nbRetransmit = _cnx->path[diagPathIdx]->nb_retransmit;
          totalBytesLost = _cnx->path[diagPathIdx]->total_bytes_lost;
        }
        // §LOG-TRIM：佇列是空的而且沒有新遺失時 30 秒一行；有積壓或剛有遺失時最多 10 秒一行
        const uint64_t drainNowUs = picoquic_current_time();
        const bool drainNotable = queueDepth > 0 || nbLosses != _drainLogLosses || _failoverCnxQueue;
        if (_drainLogUs == 0 || drainNowUs - _drainLogUs >= (drainNotable ? 10000000u : 30000000u)) {
          _drainLogUs = drainNowUs;
          _drainLogLosses = nbLosses;
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.11 drain: pending=" << queueDepth
                          << " approxVQ=" << _approxVideoQueueDepth
                          << " batch=" << batch.size()
                          << " path=" << diagPathIdx
                          << " cwnd=" << cwnd
                          << " inFlight=" << inFlight
                          << " headroom=" << (int64_t)(cwnd - inFlight)
                          << " losses=" << nbLosses
                          << " retx=" << nbRetransmit
                          << " lostB=" << totalBytesLost
                          << " stale=" << _dgramDroppedStale.load()
                          << " staleAt=" << _videoBacklog.blocked() << '/' << _videoBacklog.starved()
                          << (_failoverCnxQueue ? " [FAILOVER-CNXQ]" : "");
        }
        // §K.16: cwnd 警戒。§LOGDROP-1127：門檻改成相對值（48×MTU 與 0.2×bw×rtt 取大者），
        // 且只在佇列裡真的有東西（pending>0）時警告、每 60 秒最多一行——原本寫死的 200 KB
        // 讓 2.2 Mbps 的連結永遠達不到，97% 的警告都是誤報。
        const uint64_t warn_mtu = (diagPathIdx < _cnx->nb_paths && _cnx->path[diagPathIdx] != nullptr)
                                    ? _cnx->path[diagPathIdx]->send_mtu
                                    : 1500;
        uint64_t cwnd_floor = 48 * warn_mtu;
        if (diagPathIdx < _cnx->nb_paths && _cnx->path[diagPathIdx] != nullptr) {
          const auto *pth = _cnx->path[diagPathIdx];
          // bandwidth_estimate 是 bytes/sec、smoothed_rtt 是 µs
          const double bw_rtt_bytes = 0.2 * static_cast<double>(pth->bandwidth_estimate) * (static_cast<double>(pth->smoothed_rtt) / 1'000'000.0);
          if (bw_rtt_bytes > static_cast<double>(cwnd_floor)) {
            cwnd_floor = static_cast<uint64_t>(bw_rtt_bytes);
          }
        }
        const bool cwnd_warn = (cwnd > 0 && cwnd < cwnd_floor && queueDepth > 0);
        if (cwnd_warn) {
          static auto lastCwndWarn = std::chrono::steady_clock::now() - std::chrono::seconds(60);
          auto now = std::chrono::steady_clock::now();
          if (now - lastCwndWarn >= std::chrono::seconds(60)) {
            lastCwndWarn = now;
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] §K.16 cwnd LOW: " << cwnd
                << " (floor=" << cwnd_floor << ", mtu=" << warn_mtu
                << ") pending=" << queueDepth;
          }
        }
        // §K.16-BBR-REVIVE 的觸發條件維持原本的絕對門檻（行為不變；只改上面那一行警告的門檻）
        const bool cwndAlert = (cwnd > 0 && cwnd < 200000);
        // §K.16-BBR-REVIVE 2026-07-17：cwnd/pacing 崩塌矯正。07-17 晚間
        // lag 事故：LAN RACK 假陽性把 BBR bw_lo 閂低 → BBRBoundBWForModel
        // 取 min(max_bw, bw_lo) → pacing 掐死輸出（inFlight≈0、cwnd 釘
        // 48×MTU floor）→ delivery rate 樣本永遠低 → max_bw filter 窗口
        // 老化後跟著沉底，自陷永不恢復（encoder 33-55fps 產出、client 只
        // 收 11fps）。§K.14 只在握手後清一次閂；這裡補 mid-session 版：
        // 「cwnd 低於警戒線 + video 佇列超標 + 送出端近乎閒置」連續兩次
        // 500-drain 取樣成立 → 清 bw_lo/inflight_lo + cwin 回初始。
        // 已知限制：picoquic_bbr_reset_after_handshake 只動 path[0]；
        // bestVideoPath≠0 時需 picoquic fork 加 per-path 版（後續）。
        if (cwndAlert && _approxVideoQueueDepth > MAX_VIDEO_QUEUE_DEPTH &&
            inFlight < cwnd / 4 &&
            _cnx->congestion_alg == picoquic_bbr_algorithm) {
          if (++_bbrCollapseSamples >= 2) {
            _bbrCollapseSamples = 0;
            uint64_t nowReviveUs = picoquic_current_time();
            if (nowReviveUs - _lastBbrReviveUs > 10000000) {
              _lastBbrReviveUs = nowReviveUs;
              picoquic_bbr_reset_after_handshake(_cnx);
              BOOST_LOG(warning) << "[VIPLE-MPQUIC] §K.16-BBR-REVIVE: cwnd=" << cwnd
                  << " inFlight=" << inFlight
                  << " videoQ=" << _approxVideoQueueDepth
                  << " — clearing BBR bw_lo/inflight_lo latch (path[0]), cwin restored";
            }
          }
        } else {
          _bbrCollapseSamples = 0;
        }
        // §Q-STATS-CACHE-FIX (review batch 2)：在 IO 執行緒更新 path
        // quality 快取。500 次 drain ≈ 0.5-1 秒一次，statsLoop 每 5 秒
        // 讀一次綽綽有餘；放限頻區塊內避免高頻 picoquic 走訪
        // （§K.11-PERF 教訓）。
        updateStatsCache();
      }
    }

    // §5d: 找 MIN_RTT 路徑，video datagram 路由到該 path 的 per-path queue。
    // 單路徑時 bestVideoPath=-1，fallback 到 cnx-level queue（向下相容）。
    // §5d.fix: 排除 backup/demoted 路徑 — backup path 上的 per-path queue
    //   不會被 picoquic 排程器發送，datagram 會堆積永遠送不出去。
    //
    // §Q-CWND-WARM 2026-05-27: cwnd-aware 兩階段選擇
    //   Pass 1: 在 cwin >= MIN_WARM_CWND 的「warm」path 中挑 min RTT
    //   Pass 2: 若都 cold，挑 cwin 最大的（最少受 BBR slow-start 限制）
    //
    // 動機：v1.5.143 死亡螺旋根因之一是新探到 / 剛 EMERGENCY-PROMOTE
    // 的 path cwin 從 ~15KB 起步，BBR pacing rate 也低。若立刻被選為
    // primary 灌入 30Mbps video，bytes_in_transit 撐爆 cwin → 大量丟包
    // → BBR 降速 → 死亡螺旋。MIN_WARM_CWND=64KB 大約是 4 個 IW 後的
    // 容量（slow-start 1-2 RTT 後達到，BBR 從 startup 進 ProbeBW 前的
    // 典型值）。
    constexpr uint64_t MIN_WARM_CWND = 64 * 1024;
    if (_cnx->nb_paths > 1) {
      // §Q-PATH-FRESH 2026-05-27：picoquic 的 path_is_demoted 在 client
      // 端 interface 死掉時不會立即更新（要等 server 端累積夠多 RTO 才
      // 標 demoted）。中間幾秒 cwin 仍顯示 healthy 但 nb_retransmit > 0，
      // bestVideoPath 還 stuck 在死 path 上 → 大量 video datagram 排進
      // 沒人收的 per-path queue。
      //
      // 加 `nb_retransmit == 0` 過濾：path 進 RTO 狀態（連續沒收到 ACK）
      // 時直接踢出 best 選擇，讓資料流向其他活路徑。nb_retransmit 收到
      // ACK 後會自動歸零，正常 transient loss 不會誤判。
      //
      // §MP-VERIFIED 2026-09-29：path 1+ 必須完成路徑驗證（PATH_CHALLENGE 收到回應）
      // 才能載視訊。Steam Frame 實測：client 從 wlanap 探出的路徑還沒驗證、初始 cwin
      // 69KB，而 path 0 剛被 §K.14 重置到 59KB（< MIN_WARM_CWND），Pass 1 反而選中
      // 新路徑；sticky 再把它黏住，3 秒丟 1680 包、ABR 連砍四次（17→3.5 Mbps）。
      // path 0 是握手路徑，雙向已證明，不受此限。
      auto pathVerified = [this](int i) {
        if (i == 0) return true;
        auto* t = _cnx->path[i]->first_tuple;
        return t != nullptr && t->challenge_verified;
      };
      // §MP-VERIFIED：第一次選路（還沒選過任何路徑）直接用健康的 path 0，
      // 不看 cwin——剛握手完的 path 0 本來就還沒暖。
      // §MP-REJOIN 2026-09-30：單路徑期間不選路（_lastVideoPath=-1，走 cnx-level），
      // 第二條路徑加入時也當成初次選路。Frame 實測（M9）：path 0 載了 30 秒，
      // 家用 Wi-Fi 子流重新加入的瞬間 path 0 正好 nb_retransmit>0，Pass 2 挑了
      // cwin 15 KB 的冷路徑，接著凍結 16 秒。path 0 沒被 demoted/backup 時優先
      // 留著；它暫時 RTO 時，只有其他路徑已暖（cwin ≥ MIN_WARM_CWND）才讓出。
      bool initialPick = false;
      if (_lastVideoPath < 0 && _cnx->path[0] != nullptr &&
          !_cnx->path[0]->path_is_demoted &&
          !_cnx->path[0]->path_is_backup) {
        bool otherWarm = false;
        for (int i = 1; i < _cnx->nb_paths; i++) {
          auto* q = _cnx->path[i];
          if (q != nullptr && !q->path_is_demoted && !q->path_is_backup &&
              q->nb_retransmit == 0 && q->cwin >= MIN_WARM_CWND && pathVerified(i)) {
            otherWarm = true;
            break;
          }
        }
        if (_cnx->path[0]->nb_retransmit == 0 || !otherWarm) {
          bestVideoPath = 0;
          initialPick = true;
        }
      }
      // Pass 1: warm paths, min RTT, no active retransmit
      uint64_t minRtt = UINT64_MAX;
      for (int i = 0; !initialPick && i < _cnx->nb_paths; i++) {
        if (_cnx->path[i] != nullptr &&
            !_cnx->path[i]->path_is_demoted &&
            !_cnx->path[i]->path_is_backup &&
            _cnx->path[i]->nb_retransmit == 0 &&
            _cnx->path[i]->cwin >= MIN_WARM_CWND &&
            pathVerified(i) &&
            _cnx->path[i]->smoothed_rtt < minRtt) {
          minRtt = _cnx->path[i]->smoothed_rtt;
          bestVideoPath = i;
        }
      }
      // §Q-FAILOVER-CNXQ 清除點已移到選路之後（2026-07-02 review 補強）：
      // 原本「Pass 1 找到任何 warm 路徑就清除」在 §Q-STICKY-ESCAPE 切到
      // 冷路徑後會被還 warm 的舊路徑立刻清掉，冷路徑落回有排程缺陷的
      // per-path queue。改為「目前載視訊的路徑本身 warm 且健康」才回歸。
      // Pass 2: fallback — no warm path; pick largest cwin among
      // ACK-fresh paths to ride out the cold-start phase.
      if (bestVideoPath < 0) {
        uint64_t maxCwin = 0;
        for (int i = 0; i < _cnx->nb_paths; i++) {
          if (_cnx->path[i] != nullptr &&
              !_cnx->path[i]->path_is_demoted &&
              !_cnx->path[i]->path_is_backup &&
              _cnx->path[i]->nb_retransmit == 0 &&
              pathVerified(i) &&
              _cnx->path[i]->cwin > maxCwin) {
            maxCwin = _cnx->path[i]->cwin;
            bestVideoPath = i;
          }
        }
        // 降速時打一次警告（throttled），方便診斷死亡螺旋前兆
        static uint64_t lastColdWarn = 0;
        uint64_t nowTime = picoquic_current_time();
        if (bestVideoPath >= 0 && nowTime - lastColdWarn > 5000000) {
          lastColdWarn = nowTime;
          BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-CWND-WARM: no warm path "
                             << "(all cwin < " << MIN_WARM_CWND
                             << ") — using path " << bestVideoPath
                             << " cwin=" << _cnx->path[bestVideoPath]->cwin
                             << " bytes_in_transit="
                             << _cnx->path[bestVideoPath]->bytes_in_transit;
        }
      }
      // §Q-FAILOVER-PROMOTE 2026-05-27：Pass 1/2 都找不到
      // 非 backup 且 ACK-fresh 的路徑 → 所有 active path 都在 RTO。
      // 緊急掃描 backup path，挑 RTT 最小的 promote 為 available，
      // 讓 video datagram 能繼續送出。不 promote 的話 picoquic 排程器
      // 不會對 backup path 送任何 datagram。
      if (bestVideoPath < 0) {
        uint64_t bestRtt = UINT64_MAX;
        int bestBackupIdx = -1;
        uint64_t bestBackupPathId = 0;
        for (int i = 0; i < _cnx->nb_paths; i++) {
          if (_cnx->path[i] != nullptr &&
              !_cnx->path[i]->path_is_demoted &&
              _cnx->path[i]->path_is_backup &&
              pathVerified(i) &&
              _cnx->path[i]->smoothed_rtt < bestRtt) {
            bestRtt = _cnx->path[i]->smoothed_rtt;
            bestBackupIdx = i;
            bestBackupPathId = _cnx->path[i]->unique_path_id;
          }
        }
        if (bestBackupIdx >= 0) {
          // §Q-PROMOTE-DEBOUNCE 2026-05-27 (v1.5.171 實測修正)：
          // picoquic_set_path_status 是 async（PATH_STATUS frame 傳給
          // client，client 回 ACK 後才生效）。期間 path 仍顯示 backup，
          // Pass 3 重複觸發 promote → 同一 path 在 20ms 內 promote 7 次
          // → 每次 _failoverCnxQueue = true → cnx-queue 模式切來切去
          // → datagram 路由錯誤。500ms debounce：promote 後在此期間
          // 不再嘗試對同一 path promote。
          uint64_t nowUs = picoquic_current_time();
          constexpr uint64_t PROMOTE_DEBOUNCE_US = 500000;  // 500ms
          bool inDebounce = (bestBackupPathId == _lastEmergencyPromotedId) &&
                            (nowUs - _lastEmergencyPromoteTime < PROMOTE_DEBOUNCE_US);

          if (!inDebounce) {
            picoquic_set_path_status(_cnx, bestBackupPathId,
                                     picoquic_path_status_available);
            _lastEmergencyPromotedId = bestBackupPathId;
            _lastEmergencyPromoteTime = nowUs;
            _failoverCnxQueue = true;  // §Q-FAILOVER-CNXQ: per-path queue 對剛升級路徑有排程缺陷
            BOOST_LOG(info)
                << "[VIPLE-MPQUIC] §Q-FAILOVER-PROMOTE: "
                << "no healthy non-backup path — promoting backup path "
                << bestBackupPathId << " (idx=" << bestBackupIdx
                << ", rtt=" << (bestRtt / 1000) << "ms) to available"
                << " [switching to cnx-level queue]";
          }
          // 不管 debounce 與否，bestVideoPath 都指向這個 backup，
          // 讓 video 持續往這條路徑送（即使 picoquic 內部還沒完全
          // 升級它，cnx-level queue 的排程器會盡力嘗試）
          bestVideoPath = bestBackupIdx;
        }
      }
    }

    // §Q-FAILOVER-CNXQ resume 2026-07-02（review 補強）：目前載視訊的
    // 路徑本身 warm 且健康 → 回歸 per-path queue。放在選路 Pass 之後、
    // escape override 之前：此時 _lastVideoPath 仍指向「上一輪實際載
    // 視訊」的路徑（escape/failover 本輪才會改寫它）。
    // §Q-CNXQ-WARMUP：另須過 3 秒時間下限——新 path 初始 cwin ~72KB
    // 本來就 ≥64KB，純 cwin 門檻會立即誤判 warm。
    if (_failoverCnxQueue && _lastVideoPath >= 0 &&
        picoquic_current_time() >= _cnxQueueMinUntil &&
        _lastVideoPath < _cnx->nb_paths && _cnx->path[_lastVideoPath] &&
        !_cnx->path[_lastVideoPath]->path_is_demoted &&
        !_cnx->path[_lastVideoPath]->path_is_backup &&
        _cnx->path[_lastVideoPath]->nb_retransmit == 0 &&
        _cnx->path[_lastVideoPath]->cwin >= MIN_WARM_CWND) {
      _failoverCnxQueue = false;
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-FAILOVER-CNXQ: current video path "
                      << _lastVideoPath << " warm — resuming per-path queue";
    }

    // §MP-BACKUP-FLIP 2026-09-29：per-path 模式下若目前載影像的路徑被 peer 的
    // PATH_BACKUP 翻回 backup，picoquic 不會再從它排程 datagram，per-path queue 會
    // 一直堆（Frame 實測：resume 後幾秒就卡住，§Q-STALE 每 ~6 s 觸發一次安全閥）。
    // 立刻退回 cnx-level queue，並清掉卡在該路徑上的舊影像（下一個 IDR 會補上）。
    // §Q-DUP：dup 時路徑被翻 backup 由複製集變動處理（上面只清那條），不整批退回 cnx-level queue
    if (!dupMode && !_failoverCnxQueue && _lastVideoPath >= 0 && _lastVideoPath < _cnx->nb_paths &&
        _cnx->path[_lastVideoPath] != nullptr && _cnx->path[_lastVideoPath]->path_is_backup) {
      auto *bp = _cnx->path[_lastVideoPath];
      int purged = purgeVideoFromPath(bp);
      _failoverCnxQueue = true;
      _cnxQueueMinUntil = picoquic_current_time() + 3000000;
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §MP-BACKUP-FLIP: video path id=" << bp->unique_path_id
                         << " flipped to backup by peer — back to cnx-level queue, purged "
                         << purged << " video datagrams";
    }

    // §Q-STICKY-ESCAPE 2026-07-02: sticky 選路的品質逃生門——評估段。
    // 2026-07-01 事故：failover 到 VPN 後乙太網路恢復，但 sticky
    // 「不死不換」+ Pass 1 warm-cwin 門檻（閒置 path 永遠冷）讓視訊
    // 留在持續 loss 的 VPN 上 86 分鐘，ABR 被壓死在 ~11Mbps。
    // 機制：每 500ms 對每條 path 取 nb_losses_found delta（含 FEC 已
    // 修復的 loss——正是「FEC 修掉但 ABR 持續看到 missing」的路徑品質
    // 訊號），以 unique_path_id 為 key 維護 6 視窗 lossy 位元圖。
    // 當前路徑近 6 視窗 ≥4 有 loss，且存在「6 視窗零 loss + RTT ≤ 當前
    // 一半且差 ≥1ms + 已驗證非 backup」的候選 → 連續 3 輪 + 距上次
    // PATH-SWITCH ≥10s + escape 冷卻 30s → 記下候選，sticky 之後顯式
    // override。Fix C（ABR floor-stuck）訊號放寬 streak/冷卻，但不放寬
    // 候選品質與 10s 駐留。
    int escapeCandidate = -1;
    bool escapeSevere = false;  // §Q-SEVERE-ESCAPE：候選是沒量過的備援，換過去時要一起改兩條的狀態
    if (_cnx->nb_paths > 1) {
      uint64_t nowEsc = picoquic_current_time();
      if (nowEsc - _lastEscapeEval >= 500000) {
        _lastEscapeEval = nowEsc;
        bool reeval = _pathReevalRequested.exchange(false, std::memory_order_acq_rel);

        // 1) 更新 per-path loss 視窗（unique_path_id 為 key，防 index 漂移）
        bool seen[16] = {};
        for (int i = 0; i < _cnx->nb_paths; i++) {
          auto* p = _cnx->path[i];
          if (p == nullptr) continue;
          int k = -1, freeK = -1;
          for (int s = 0; s < 16; s++) {
            if (_escSnaps[s].used && _escSnaps[s].pathId == p->unique_path_id) {
              k = s;
              break;
            }
            if (!_escSnaps[s].used && freeK < 0) freeK = s;
          }
          if (k < 0) {
            if (freeK < 0) continue;  // 槽滿（>16 條 path 不現實）
            _escSnaps[freeK] = EscSnap{};
            _escSnaps[freeK].used = true;
            _escSnaps[freeK].pathId = p->unique_path_id;
            _escSnaps[freeK].lossSnap = p->nb_losses_found;  // 首見只建 baseline
            _escSnaps[freeK].bytesSnap = p->bytes_sent;
            _escSnaps[freeK].spurSnap = p->nb_spurious;
            _escSnaps[freeK].lostBytesSnap = p->total_bytes_lost;
            seen[freeK] = true;
            continue;
          }
          seen[k] = true;
          // §MP-MEASURE：真實 loss = 新增 loss − 新增 spurious；封包數由 bytes_sent
          // 估（send_mtu）。樣本 < 30 包的視窗記為「未量測」，不算乾淨也不算 lossy；
          // loss ≥ 2% 才算 lossy（Wi-Fi 上零星亂序誤判不該觸發換路）。
          uint64_t delta = p->nb_losses_found - _escSnaps[k].lossSnap;
          uint64_t spur = p->nb_spurious - _escSnaps[k].spurSnap;
          uint64_t dBytes = p->bytes_sent - _escSnaps[k].bytesSnap;
          _escSnaps[k].lossSnap = p->nb_losses_found;
          _escSnaps[k].spurSnap = p->nb_spurious;
          _escSnaps[k].bytesSnap = p->bytes_sent;
          uint64_t realLoss = delta > spur ? delta - spur : 0;
          uint64_t mtu = p->send_mtu > 0 ? p->send_mtu : 1200;
          uint64_t pk = dBytes / mtu;
          bool measured = pk >= 30;
          bool lossy = measured && realLoss * 100 >= pk * 2;
          _escSnaps[k].lossyBits =
              (uint8_t)((_escSnaps[k].lossyBits << 1) | (lossy ? 1u : 0u));
          _escSnaps[k].measuredBits =
              (uint8_t)((_escSnaps[k].measuredBits << 1) | (measured ? 1u : 0u));
          _escSnaps[k].winPk[_escSnaps[k].winPos] = (uint32_t)std::min<uint64_t>(pk, UINT32_MAX);
          _escSnaps[k].winLoss[_escSnaps[k].winPos] = (uint32_t)std::min<uint64_t>(realLoss, UINT32_MAX);
          // total_bytes_lost 在確認是誤判時會扣回，可能變小
          _escSnaps[k].winBytes[_escSnaps[k].winPos] = dBytes;
          _escSnaps[k].winLostBytes[_escSnaps[k].winPos] =
              p->total_bytes_lost > _escSnaps[k].lostBytesSnap ? p->total_bytes_lost - _escSnaps[k].lostBytesSnap : 0;
          _escSnaps[k].lostBytesSnap = p->total_bytes_lost;
          _escSnaps[k].winPos = (uint8_t)((_escSnaps[k].winPos + 1) % 6);
          if (_escSnaps[k].samples < 0xFF) _escSnaps[k].samples++;
        }
        for (int s = 0; s < 16; s++) {
          if (_escSnaps[s].used && !seen[s]) _escSnaps[s] = EscSnap{};  // path 已消失
        }

        // 近 6 視窗的 lossy 視窗數；-1 = 無資料或觀測不足（不可信）
        auto lossyWin = [this](uint64_t pathId) -> int {
          for (int s = 0; s < 16; s++) {
            if (_escSnaps[s].used && _escSnaps[s].pathId == pathId) {
              if (_escSnaps[s].samples < 6) return -1;
              int c = 0;
              for (int b = 0; b < 6; b++) c += (_escSnaps[s].lossyBits >> b) & 1;
              return c;
            }
          }
          return -1;
        };

        // 近 6 視窗中樣本足夠的視窗數；-1 = 觀測不足
        auto measuredWin = [this](uint64_t pathId) -> int {
          for (int s = 0; s < 16; s++) {
            if (_escSnaps[s].used && _escSnaps[s].pathId == pathId) {
              if (_escSnaps[s].samples < 6) return -1;
              int c = 0;
              for (int b = 0; b < 6; b++) c += (_escSnaps[s].measuredBits >> b) & 1;
              return c;
            }
          }
          return -1;
        };
        // 近 6 視窗的 loss 比例（千分比）；無樣本回 -1
        auto lossPermille = [this](uint64_t pathId) -> int {
          for (int s = 0; s < 16; s++) {
            if (_escSnaps[s].used && _escSnaps[s].pathId == pathId) {
              uint64_t pk = 0, ls = 0;
              for (int w = 0; w < 6; w++) { pk += _escSnaps[s].winPk[w]; ls += _escSnaps[s].winLoss[w]; }
              if (pk == 0) return -1;
              return (int)std::min<uint64_t>(1000, ls * 1000 / pk);
            }
          }
          return -1;
        };

        // §MP-SINGLE-AVAIL 2026-09-30：server 端只讓影像路徑是 available。起因：
        // 兩條以上 available 時影像所在（非最低 RTT）路徑的 per-path queue 被餓死
        // （Frame M8／M12–M14、Windows 有線對照皆重現，client 16 s 無幀後斷線）。
        // 根因已在 picoquic fork 修掉（§MP-PERPATH-WAKE：per-path queue 有資料時
        // 不再長睡；§MP-PERPATH-DG：優先選有 per-path 資料的路徑），此守衛保留為
        // 保守設計。新路徑本來就設 backup，但 client 之後的 PATH_AVAILABLE 會蓋掉
        // （誰後寫誰贏），這裡設回去。
        // failover 期間（cnx-level queue）不動，交給既有的升級流程。
        // 寬限：client 的 §Q-LOSS-DEMOTE 會同時送「新路徑 AVAILABLE＋舊路徑 BACKUP」，
        // 兩個 frame 到達有先後（M16：先到的 AVAILABLE 被立刻設回 backup，client
        // 依連線狀態做的換路被擋掉）。所以非影像路徑要持續 available ≥ 0.5 s、
        // 期間影像路徑一直不是 backup，且距上次「非初次」換路 ≥ 3 s，才設回
        // backup（初次選路不算：開場 client 就把所有路徑設 available，等 3 s
        // 會餓死影像佇列約 2 s，M20 開場即觸發 §MP-SCHED-DIAG）。
        bool videoAvail = _lastVideoPath >= 0 && _lastVideoPath < _cnx->nb_paths &&
                          _cnx->path[_lastVideoPath] && !_cnx->path[_lastVideoPath]->path_is_backup;
        for (int s = 0; s < 16; s++) {
          if (!_escSnaps[s].used) continue;
          picoquic_path_t* sp = nullptr;
          for (int i = 0; i < _cnx->nb_paths; i++)
            if (_cnx->path[i] && _cnx->path[i]->unique_path_id == _escSnaps[s].pathId) { sp = _cnx->path[i]; break; }
          bool other = sp && !(_lastVideoPath >= 0 && _lastVideoPath < _cnx->nb_paths && _cnx->path[_lastVideoPath] == sp);
          if (other && !sp->path_is_backup && videoAvail) {
            if (_escSnaps[s].availSinceUs == 0) _escSnaps[s].availSinceUs = nowEsc;
          } else {
            _escSnaps[s].availSinceUs = 0;
          }
        }
        // §Q-DUP：dup 場次故意讓複製集裡每條路徑都 available（每條都要送），整個跳過這段，不把另一條設回 backup。
        // 量測（上面的視窗更新）照常跑，只是不做這個動作。
        if (!dupMode && videoAvail && !_failoverCnxQueue &&
            (_lastPathSwitchTime == 0 || _lastSwitchWasInitial ||
             nowEsc - _lastPathSwitchTime >= 3000000)) {
          for (int i = 0; i < _cnx->nb_paths; i++) {
            auto* p = _cnx->path[i];
            if (i == _lastVideoPath || p == nullptr || p->path_is_backup || p->path_is_demoted) continue;
            uint64_t since = 0;
            for (int s = 0; s < 16; s++)
              if (_escSnaps[s].used && _escSnaps[s].pathId == p->unique_path_id) { since = _escSnaps[s].availSinceUs; break; }
            if (since == 0 || nowEsc - since < 500000) continue;
            picoquic_set_path_status(_cnx, p->unique_path_id, picoquic_path_status_backup);
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §MP-SINGLE-AVAIL: path id=" << p->unique_path_id
                            << " became available while video is on path " << _lastVideoPath
                            << " — set back to backup";
          }
        }
        // §MP-SCHED-DIAG：只在「影像路徑佇列 > 500 且 inFlight=0」（上述餓死特徵）
        // 時印各路徑的排程計數增量，10 s 節流。
        if (_lastVideoPath >= 0 && _lastVideoPath < _cnx->nb_paths && _cnx->path[_lastVideoPath] &&
            _cnx->path[_lastVideoPath]->bytes_in_transit == 0 &&
            nowEsc - _schedDiagLastUs >= 10000000) {
          int vq = 0;
          for (auto* f = _cnx->path[_lastVideoPath]->first_datagram; f != nullptr && vq <= 500; f = f->next_misc_frame) vq++;
          if (vq > 500) {
            _schedDiagLastUs = nowEsc;
            std::string line;
            for (int i = 0; i < _cnx->nb_paths && i < 8; i++) {
              auto* p = _cnx->path[i];
              if (p == nullptr) continue;
              line += " | i" + std::to_string(i) + " id=" + std::to_string(p->unique_path_id)
                    + " bk=" + std::to_string((int) p->path_is_backup)
                    + " cwin=" + std::to_string(p->cwin)
                    + " inTr=" + std::to_string(p->bytes_in_transit)
                    + " poll=" + std::to_string(p->polled - _schedPrev[i][0])
                    + " paced=" + std::to_string(p->paced - _schedPrev[i][1])
                    + " cong=" + std::to_string(p->congested - _schedPrev[i][2])
                    + " sel=" + std::to_string(p->selected - _schedPrev[i][3]);
              _schedPrev[i][0] = p->polled; _schedPrev[i][1] = p->paced;
              _schedPrev[i][2] = p->congested; _schedPrev[i][3] = p->selected;
            }
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] §MP-SCHED-DIAG video path " << _lastVideoPath
                               << " queue>500 with nothing in flight" << line;
          }
        }

        // 2) 逃生評估
        picoquic_path_t* cur =
            (_lastVideoPath >= 0 && _lastVideoPath < _cnx->nb_paths)
                ? _cnx->path[_lastVideoPath] : nullptr;
        int curLossy = cur ? lossyWin(cur->unique_path_id) : -1;
        int curLossPm = cur ? lossPermille(cur->unique_path_id) : -1;
        // §Q-SEVERE-ESCAPE：位元組遺失率；換過去的備援若早就斷了，選路會自己回到壞的這條，下次改選別條、也不必再等滿 10 秒
        int curLostBytesPm = -1;
        if (cur) {
          for (const auto &snap : _escSnaps) {
            if (snap.used && snap.pathId == cur->unique_path_id) {
              curLostBytesPm = quic_last_resort::lost_permille(snap.winBytes, snap.winLostBytes);
            }
          }
          if (_severeAtUs != 0 && nowEsc - _severeAtUs >= quic_last_resort::k_avoid_us) {
            _severeAtUs = 0;
          } else if (_severeAtUs != 0 && cur->unique_path_id == _severeFromId && nowEsc - _severeAtUs >= 500000) {
            for (auto &snap : _escSnaps) {
              if (snap.used && snap.pathId == _severeToId) snap.leftBadUs = nowEsc;
            }
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SEVERE-ESCAPE: back on the bad path id=" << _severeFromId
                            << " - standby id=" << _severeToId << " did not hold, not picking it again for a minute";
            _severeAtUs = 0;
            _severeBouncedUs = nowEsc;
          }
        }
        // 一般模式：≥4/6 視窗有 loss；ABR floor-stuck 模式：≥1 即可
        bool distress = (cur != nullptr) && curLossy >= (reeval ? 1 : 4);
        if (distress) {
          int best = -1;
          uint64_t bestRtt = UINT64_MAX;
          for (int i = 0; i < _cnx->nb_paths; i++) {
            auto* p = _cnx->path[i];
            if (i == _lastVideoPath || p == nullptr) continue;
            // §MP-QUALITY 2026-09-29：RTT 條件為「不比當前差超過 1 ms」（原為
            // ≤ 當前一半）；震盪防護改靠量測式候選條件、連續 3 輪、10 s 駐留與
            // 30 s 冷卻。
            // §MP-MEASURE 2026-09-30：候選必須「量得到而且確實比較好」——6 視窗
            // 至少 4 個樣本足夠、無 lossy 視窗、loss 比例 ≤ 目前路徑的一半；
            // backup 路徑沒有樣本，不當候選（§MP-SINGLE-AVAIL 下目前等同停用，待 picoquic 多路徑排程修好後再開探測）。
            if (p->path_is_demoted) continue;
            if (!p->first_tuple || !p->first_tuple->challenge_verified) continue;
            if (p->path_is_backup) continue;
            if (p->nb_retransmit != 0) continue;
            if (lossyWin(p->unique_path_id) != 0) continue;
            if (measuredWin(p->unique_path_id) < 4) continue;
            {
              int pm = lossPermille(p->unique_path_id);
              if (pm < 0 || curLossPm < 0 || pm * 2 > curLossPm) continue;
            }
            if (p->smoothed_rtt > cur->smoothed_rtt + 1000) continue;
            // 故意不要求 warm cwin：閒置候選 cwin 永遠冷（雞生蛋——
            // 要 warm 才被選、要被選才會 warm）。切換後 LAN 亞秒級
            // slow-start + light IDR 吸收瞬間凹陷。
            if (p->smoothed_rtt < bestRtt) {
              bestRtt = p->smoothed_rtt;
              best = i;
            }
          }
          if (best >= 0) {
            uint64_t bestId = _cnx->path[best]->unique_path_id;
            if (bestId == _escLastCandidateId) {
              _escapeStreak++;
            } else {
              _escapeStreak = 1;
              _escLastCandidateId = bestId;
            }
            bool streakOk = _escapeStreak >= (reeval ? 1 : 3);
            bool dwellOk = (_lastPathSwitchTime == 0) ||
                           (nowEsc - _lastPathSwitchTime >= 10000000);
            bool coolOk = reeval || _lastEscapeSwitch == 0 ||
                          (nowEsc - _lastEscapeSwitch >= 30000000);
            if (streakOk && dwellOk && coolOk) {
              escapeCandidate = best;
              BOOST_LOG(info)
                  << "[VIPLE-MPQUIC] §Q-STICKY-ESCAPE: leaving path "
                  << _lastVideoPath << " (rtt=" << (cur->smoothed_rtt / 1000)
                  << "ms, lossy " << curLossy << "/6 win) -> path " << best
                  << " (rtt=" << (bestRtt / 1000)
                  << "ms, 0 lossy/6 win, loss " << lossPermille(_cnx->path[best]->unique_path_id)
                  << "‰ vs " << curLossPm << "‰) streak=" << _escapeStreak
                  << (reeval ? " [abr-distress]" : "");
            }
          } else if (int resort = -1; quic_last_resort::severe(curLossy, curLostBytesPm) &&
                                      (_lastPathSwitchTime == 0 || _lastSwitchWasInitial ||
                                       nowEsc - _lastPathSwitchTime >= (_severeBouncedUs != 0 && nowEsc - _severeBouncedUs < 10000000 ? 3000000u : 10000000u)) &&
                                      (resort = pickLastResortPath(nowEsc)) >= 0) {
            // §Q-SEVERE-ESCAPE：沒有量得到的好候選，但這條已經爛到不能用——改走備援（規則在 quic_last_resort.h）
            escapeCandidate = resort;
            escapeSevere = true;
            _severeFromId = cur->unique_path_id;
            _severeToId = _cnx->path[resort]->unique_path_id;
            _severeAtUs = nowEsc;
            for (int s = 0; s < 16; s++) {
              if (_escSnaps[s].used && _escSnaps[s].pathId == cur->unique_path_id) _escSnaps[s].leftBadUs = nowEsc;
            }
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SEVERE-ESCAPE: video path " << _lastVideoPath << " lost " << (curLostBytesPm / 10)
                               << "% over the last 3 s - moving to standby path " << resort
                               << " (rtt=" << (_cnx->path[resort]->smoothed_rtt / 1000) << "ms, not measured)";
          } else {
            _escapeStreak = 0;
            _escLastCandidateId = 0;
            if (reeval && nowEsc - _escNoCandWarn >= 30000000) {
              _escNoCandWarn = nowEsc;
              BOOST_LOG(info)
                  << "[VIPLE-MPQUIC] §Q-STICKY-ESCAPE: re-eval requested "
                  << "(ABR floor-stuck) but no better candidate path — "
                  << "staying on path " << _lastVideoPath;
            }
          }
        } else {
          _escapeStreak = 0;
          _escLastCandidateId = 0;
        }
      }
    }

    // §Q-PATH-SWITCH-STICKY 2026-05-27: bestVideoPath 一旦選定就不換，
    // 除非當前路徑不健康。v1.5.163 實測發現：原本的 3 秒 dwell 時間
    // 只是延遲震盪，dwell 過期後同樣的 RTT 比較再次觸發切換 → IDR
    // 風暴（33K frame drops / 86 秒後 QUIC 連線崩潰）。
    //
    // 新策略「sticky unless dead」：
    //   - 當前路徑健康 → 無條件維持，不管 Pass 1/2/3 選了什麼
    //   - 當前路徑不健康 → 放行 Pass 1/2/3 的結果（failover）
    //
    // §Q-STICKY-LOCK 2026-05-27 (v1.5.171 實測修正)：原版用
    // `nb_retransmit > 0` 判斷 path 死亡太敏感，剛從 backup 升級的
    // path 帶著累積的 retransmit 計數，sticky 立刻誤判「dead」放行
    // 切換 → bestVideoPath 25ms 內 0→1→2→1→0 振盪 → IDR storm →
    // encoder 還沒產出 IDR 就被下次切換覆蓋 → client 永遠收不到 IDR。
    //
    // 改：PATH-SWITCH 後 1.5 秒內無條件 stick，不檢查 nb_retransmit。
    // 期間若 path 真的死了，picoquic 會設 path_is_demoted（仍允許
    // 切換）。1.5 秒給新 path 足夠時間 ACK 累積 + cwnd warm-up +
    // encoder 產出 IDR。
    {
      uint64_t nowUs = picoquic_current_time();
      constexpr uint64_t STICKY_LOCK_US = 1500000;  // 1.5 秒

      if (bestVideoPath != _lastVideoPath && _lastVideoPath >= 0) {
        bool inStickyLock = (_lastPathSwitchTime > 0) &&
                            (nowUs - _lastPathSwitchTime < STICKY_LOCK_US);

        bool currentPathDead = false;
        if (_lastVideoPath < _cnx->nb_paths && _cnx->path[_lastVideoPath]) {
          auto* cur = _cnx->path[_lastVideoPath];
          if (inStickyLock) {
            // 鎖定期：只看 picoquic 明確標記的死亡（demoted）
            // 和 backup（user 手動切 backup）。不看 nb_retransmit 和
            // cwin（剛升級的 path 這兩個值都不穩）。
            currentPathDead = cur->path_is_demoted || cur->path_is_backup;
          } else {
            // 鎖定期過：完整健康檢查
            // §MP-RTO2 2026-09-30：單次 RTO 不算死（Wi-Fi 上常見，M20 因此在
            // 適配器健康時換路＋IDR）；連續 2 次才算。真的斷線由 client 的
            // §MP-FAST-STALL 約 1 s 偵測、PATH_BACKUP 觸發 §MP-BACKUP-FLIP。
            currentPathDead = cur->path_is_demoted ||
                              cur->nb_retransmit >= 2 ||
                              cur->cwin == 0 ||
                              cur->path_is_backup;
          }
        } else {
          currentPathDead = true;  // path 不存在
        }

        if (!currentPathDead) {
          // 當前路徑健康 → sticky，不切換
          bestVideoPath = _lastVideoPath;
        }
      }
    }

    // §Q-STICKY-ESCAPE：顯式 override。必須放在 sticky 之後——候選
    // path 的 cwin 是冷的（閒置不會 warm），Pass 1 的 warm 門檻選不到
    // 它、Pass 2 又偏好大 cwin 的當前路徑，sticky 也會把結果黏回去；
    // 唯一出路是評估通過後直接指定。
    // §Q-DUP：escape 的量測保留（上面照常累積），但動作停用——dup 時兩條都在送、換最佳路徑只是換統計口徑，
    // 不可以把舊路徑設 backup（§Q-SEVERE-ESCAPE 的備援動作）、不可進 _failoverCnxQueue。
    if (!dupMode && escapeCandidate >= 0 && escapeCandidate != bestVideoPath) {
      if (escapeSevere) {
        // 備援要先設成 available，picoquic 才會從它送；舊的同時設成 backup，否則下一輪選路會把影像帶回去
        picoquic_set_path_status(_cnx, _cnx->path[escapeCandidate]->unique_path_id, picoquic_path_status_available);
        if (_lastVideoPath >= 0 && _lastVideoPath < _cnx->nb_paths && _cnx->path[_lastVideoPath]) {
          picoquic_set_path_status(_cnx, _cnx->path[_lastVideoPath]->unique_path_id, picoquic_path_status_backup);
        }
      }
      bestVideoPath = escapeCandidate;
      _lastEscapeSwitch = picoquic_current_time();
      _escapeStreak = 0;
      _escLastCandidateId = 0;
      _escapeIdrLight = true;  // isRealFailover 區塊消費 → light IDR
      // 剛切上去的路徑 cwin 冷，per-path queue 對這種路徑有排程缺陷
      // （§Q-FAILOVER-CNXQ 教訓，該 path 剛被 client 從 backup 升回）
      // → 先走 cnx-level queue，Pass 1 偵測到 warm 後自動清除。
      _failoverCnxQueue = true;
    }

    // §MP-PURGE 2026-09-29：影像換路時清掉舊路徑 per-path queue 裡的 video datagram。
    // 舊路徑被 client 標成 backup（例：啟動初期誤判 INACTIVE）後 picoquic 不再從它的
    // per-path queue 送 datagram，裡面的幾千個 video 永遠卡住；approxVQ 的校正會把它們
    // 算進去而一直超過 §Q-STALE 門檻 → 新路徑上所有新 video 被當成過時丟掉，每 ~6 s
    // 凍結一次（Frame 雙路徑實測 46% 丟幀）。舊畫面本來就不該再送，換路後的 IDR 會補上。
    // §Q-DUP：舊的最佳路徑在 dup 時仍是複本載體，不清；只有路徑真的移出複製集時才清那條（上面的複製集變動）
    if (!dupMode && bestVideoPath != _lastVideoPath && _lastVideoPath >= 0 &&
        _lastVideoPath < _cnx->nb_paths && _cnx->path[_lastVideoPath] != nullptr) {
      auto *op = _cnx->path[_lastVideoPath];
      int purged = purgeVideoFromPath(op);
      if (purged > 0) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §MP-PURGE: dropped " << purged
                        << " stale video datagrams queued on old path id=" << op->unique_path_id;
      }
    }

    // §Q-PATH-SWITCH: 記錄 bestVideoPath 切換事件
    if (bestVideoPath != _lastVideoPath) {
      uint64_t prevPathId = (_lastVideoPath >= 0 && _lastVideoPath < _cnx->nb_paths
                             && _cnx->path[_lastVideoPath])
          ? _cnx->path[_lastVideoPath]->unique_path_id : UINT64_MAX;
      // §Q-REVIEW 2026-05-29：補 < nb_paths 上界檢查（對齊上面 _lastVideoPath
      // 的防禦寫法）。bestVideoPath 實務上由 i<nb_paths 迴圈選出必在界內，
      // 但這裡缺上界與隔壁不一致；補齊避免任何路徑刪除 race 下 OOB 讀。
      bool bestValid = (bestVideoPath >= 0 && bestVideoPath < _cnx->nb_paths
                        && _cnx->path[bestVideoPath]);
      uint64_t newPathId = bestValid ? _cnx->path[bestVideoPath]->unique_path_id : UINT64_MAX;
      uint64_t newRtt    = bestValid ? _cnx->path[bestVideoPath]->smoothed_rtt : 0;
      uint64_t newCwin   = bestValid ? _cnx->path[bestVideoPath]->cwin : 0;
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PATH-SWITCH: bestVideoPath "
                      << _lastVideoPath << "(id=" << prevPathId << ") -> "
                      << bestVideoPath << "(id=" << newPathId
                      << ", rtt=" << (newRtt / 1000) << "ms"
                      << ", cwin=" << newCwin << "B)";
      // §Q-PATH-SWITCH-IDR：路徑切換時自動要求 IDR，因為 client 端
      // 的 ENet 控制通道可能已死，無法自行請求 IDR。
      // §Q-IDR-INIT-FIX 2026-06-05：搬到下方 isRealFailover 區塊。
      // 原本在這裡無條件 store(true)，連線建立時的初始 path 選定
      // （-2 → -1 → 0）也會觸發 → §Q-FAILOVER-IDR-LOOP 在每次串流
      // 開頭跑滿 10 秒、每 500ms 一個 IDR → cooldown 過濾後每 1.5s
      // 一個多餘 IDR → 啟動期畫面以 1.5s 週期在模糊↔清晰間震盪
      // 6-7 遍。§Q-REINJECT-WINDOW 早就修過同一個誤觸發（v1.5.172），
      // 這顆 flag 漏掉了。

      // §Q-PATH-SWITCH-FLUSH 2026-05-27: 路徑切換時重設 approxVQ 和
      // 設定寬限期。failover 期間舊路徑死亡 → bytes_sent 不增長 →
      // approxVQ 只增不減 → 所有後續 video datagram（包含 IDR）都被
      // §Q-STALE 丟棄 → client 永遠收不到 IDR → 影像凍結。
      //
      // 寬限期（2000 次 drain ≈ 11-17 秒）確保 §Q-FAILOVER-IDR-LOOP
      // 的 10 秒 IDR 重送視窗內所有 IDR 不被 §Q-STALE 擋掉。
      // v1.5.177：從 500 提高到 2000，配合 IDR loop 10s 視窗。
      //
      // §Q-GRACE-FIX 2026-05-27（v1.5.172）：但只在「新的 failover
      // episode」才重設 grace。原版每次 PATH-SWITCH 都重設 → 振盪
      // 期間 grace 永不過期 → §Q-STALE 失效 → 死路徑 queue 堆積。
      // 改：若距離上次 episode 開始 ≥ 5 秒才算新 episode 才重設。
      uint64_t nowUsForEpisode = picoquic_current_time();
      constexpr uint64_t FAILOVER_EPISODE_GAP_US = 5000000;  // 5 秒
      bool newEpisode = (nowUsForEpisode - _failoverEpisodeStartTime) > FAILOVER_EPISODE_GAP_US;

      // §Q-REINJECT-WINDOW 2026-05-27 (v1.5.172 bug fix)：reinject 視窗
      // **只在真正的 failover 切換時開啟**（從一個有效 path 切到另一個
      // 有效 path）。初始連線時 _lastVideoPath = -2/-1，不該開 reinject，
      // 否則 IDR 會被推到 standby path 塞爆 picoquic queue。
      // §Q-RECOVERY-IDR-FIX (review batch 2)：補上「N → -1 → M」恢復
      // 轉換。整 IP 封鎖情境：所有 path 失效 → bestVideoPath=-1 →
      // _lastVideoPath 被寫成 -1；解除封鎖後恢復是 -1 → M，舊閘門判為
      // 非 failover → 不發 IDR、不開 reinject 視窗 → client decoder
      // 凍結（R.3 殭屍態）。_hadVideoPathBefore 在首次選到有效 path
      // 之前恆為 false，因此初始 -2 → -1 → 0 序列仍然不會觸發
      // （行為與 §Q-IDR-INIT-FIX 一致）。
      //
      // 駐留門檻（adversarial review 補強）：bestVideoPath==-1 不等於
      // 視訊停止——-1 是 cnx-level queue fallback，video 照常送出。
      // 瞬時抖動（lossy 鏈路上單輪 RTO spike 把唯一 path 踢出、或
      // client 關第二介面 nb_paths 縮到 1 再恢復）也會走 M→-1→M，
      // 若無門檻，每次都重啟 10s IDR loop → 不穩定鏈路上 IDR 風暴
      // 常駐。真正的 R.3 殭屍態（整 IP 封鎖）至少持續數秒，要求
      // -1 駐留 ≥1s 才視為「恢復」，亞秒級抖動不觸發。
      constexpr uint64_t RECOVERY_MIN_DOWN_US = 1000000;  // 1 秒
      bool recoveredFromTotalLoss =
          _lastVideoPath == -1 && _hadVideoPathBefore &&
          _videoPathLostTime != 0 &&
          (nowUsForEpisode - _videoPathLostTime) >= RECOVERY_MIN_DOWN_US;
      // §Q-DUP：還有另一條合格路徑在送（複製集與上一輪有交集）時，最佳路徑換人不是 failover：
      // 不進 _failoverCnxQueue、不開 reinject 視窗、不要求 IDR（下面的 isRealFailover 區塊全跳過）。
      // 最佳路徑照舊選出來給統計與非影像資料用；複製集真的空過（dupStillCarrying 為假）才照舊觸發。
      bool isRealFailover =
          (_lastVideoPath >= 0 || recoveredFromTotalLoss) &&
          bestVideoPath >= 0 && !dupStillCarrying;

      constexpr uint64_t GRACE_REARM_MAX_US = 20000000;  // §Q-GRACE-CAP：20 s
      const bool graceLocked = _pathSwitchGraceCycles > 0 && _graceActiveSinceUs != 0 &&
                               nowUsForEpisode - _graceActiveSinceUs > GRACE_REARM_MAX_US;
      if (graceLocked) {
        static int graceCapLogs = 0;
        if (graceCapLogs++ < 20) {
          BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-GRACE-CAP: grace active "
                             << (nowUsForEpisode - _graceActiveSinceUs) / 1000000
                             << " s continuously (path-switch oscillation) — not re-arming, remaining="
                             << _pathSwitchGraceCycles;
        }
      }
      if (newEpisode) {
        _failoverEpisodeStartTime = nowUsForEpisode;
        _approxVideoQueueDepth = 0;
        if (!graceLocked) {
          _pathSwitchGraceCycles = 2000;  // v1.5.177: 配合 §Q-FAILOVER-IDR-LOOP 10s 視窗
        }
        _dgramDroppedStale.store(0);  // 重置計數，方便診斷新 episode baseline
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-GRACE-FIX: new failover episode started — resetting grace + approxVQ";
      } else if (isRealFailover) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-GRACE-FIX: same episode (PATH-SWITCH oscillation) — keeping existing grace=" << _pathSwitchGraceCycles;
      }

      if (isRealFailover) {
        // §Q-IDR-INIT-FIX：只在真正的 failover 切換才要求 IDR loop。
        // 初始 path 選定（-2 → -1 → 0）不觸發（見上方註解）。
        // §Q-STICKY-ESCAPE：escape 主動切往「已驗證、低 RTT、零 loss」
        // 的更好路徑 → light kind（2s 短視窗），不需要完整 10s 風暴。
        _pathSwitchIdrKind.store(_escapeIdrLight ? 2 : 1,
                                 std::memory_order_release);

        // §Q-CNXQ-WARMUP 2026-07-02（round 4 IDR 風暴根因之一）：任何
        // real failover 切換後先走 cnx-level queue 至少 3 秒。切換目標
        // 常是「剛從 backup 升級」的路徑——per-path queue 對這種路徑有
        // 排程缺陷（§Q-FAILOVER-CNXQ 教訓：資料堆積不被發送），且新
        // path 初始 cwin ~72KB 會騙過 64KB warm 門檻讓清除條件立即成立
        // → 資料送不出去 → client 3s stall → 判死降 backup → 切回 →
        // 再升級 → 每 ~10s 一輪 PATH-SWITCH + 完整 IDR loop 的風暴。
        // cnx-level queue 由 picoquic 內部排程器路由（無此缺陷），3 秒
        // 足夠讓目標路徑真正開始收發。
        _failoverCnxQueue = true;
        _cnxQueueMinUntil = nowUsForEpisode + 3000000;  // 3s 下限

        // 開 2 秒 reinject 視窗（XLINK 模式）
        constexpr uint64_t REINJECT_WINDOW_US = 2000000;
        _reinjectWindowUntil.store(nowUsForEpisode + REINJECT_WINDOW_US,
                                   std::memory_order_release);
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-REINJECT-WINDOW: opened (2s) for failover switch";

        // §Q-RECOVERY-IDR-FIX (adversarial review 補強)：同 episode 內的
        // real failover（如 5 秒內的 -1→M 恢復）不會走 newEpisode 的
        // grace 重設——若前段 grace 已耗盡且 approxVQ 堆高 + cwnd 滿，
        // 這次要送的 IDR 會被 §Q-STALE 丟掉，修復的「恢復必發 IDR」
        // 保證失效。給一個最低 grace 下限確保 IDR 通過（300 次 drain
        // ≈ 2-3 秒，足夠 IDR loop 前幾發；不像 newEpisode 的 2000 那麼
        // 寬，避免振盪期間 §Q-STALE 失效的老問題）。
        if (_pathSwitchGraceCycles < 300 && !graceLocked) {
          _pathSwitchGraceCycles = 300;
        }
      }

      // §Q-RECOVERY-IDR-FIX：必須在 isRealFailover 判定之後才設旗標，
      // 初始 -1 → 0 轉換當下旗標仍為 false，不會誤觸發啟動期 IDR。
      if (bestVideoPath >= 0) {
        _hadVideoPathBefore = true;
        _videoPathLostTime = 0;  // 恢復 → 清除 -1 進入時刻
      }
      else if (_lastVideoPath >= 0) {
        // §Q-SINGLE-SURVIVOR (ultrareview #6)：載影像的路徑被刪、只剩一條健康路徑
        //（nb_paths==1 不選路 → -1＝cnx-level queue）時，影像其實照常在那條上送，
        // 不是全斷。以前一律記成全斷：切換當下不發 IDR，介面 1 s 後回來時
        // -1 → 0 又被當成「從全斷恢復」→ 完整 10 s IDR loop＋reinject，串流明明
        // 沒中斷。改成：倖存的不是原本那條 → 當成換路，發一次 light IDR；
        // 不記全斷起點。
        auto *survivor = (_cnx->nb_paths == 1) ? _cnx->path[0] : nullptr;
        if (survivor != nullptr && !survivor->path_is_demoted) {
          // §Q-DUP：倖存路徑若一直是複本載體（dupStillCarrying），影像沒中斷，不發 light IDR
          if (survivor->unique_path_id != _lastVideoPathId && !dupStillCarrying) {
            _pathSwitchIdrKind.store(2, std::memory_order_release);
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SINGLE-SURVIVOR: video path id=" << _lastVideoPathId
                            << " gone, continuing on path id=" << survivor->unique_path_id
                            << " (cnx-level) — light IDR, not counted as total loss";
          }
        }
        else {
          // M → -1：記錄全 path 失效的起點，供 -1 → M 恢復時計算駐留時間
          _videoPathLostTime = nowUsForEpisode;
        }
      }

      _lastSwitchWasInitial = (_lastVideoPath < 0);  // §MP-SINGLE-AVAIL：-2／-1 → M 不算換路
      _lastVideoPath = bestVideoPath;
      _lastVideoPathId = (bestVideoPath >= 0 && bestVideoPath < _cnx->nb_paths && _cnx->path[bestVideoPath])
                             ? _cnx->path[bestVideoPath]->unique_path_id : UINT64_MAX;
      _lastPathSwitchTime = nowUsForEpisode;
      _escapeIdrLight = false;  // §Q-STICKY-ESCAPE: kind 已消費，清除
    }

    // §Q-PATH-SWITCH-FLUSH: 每次 drain 遞減寬限計數
    // §Q-GRACE-CAP：記錄 grace 連續生效的起點（重設上限見 PATH-SWITCH 區塊）
    if (_pathSwitchGraceCycles > 0) {
      if (_graceActiveSinceUs == 0) {
        _graceActiveSinceUs = picoquic_current_time();
      }
      _pathSwitchGraceCycles--;
    } else {
      _graceActiveSinceUs = 0;
    }

    // §Q-STALE-HEADROOM-GATE v1.5.199：只在 picoquic 真的塞住（cwnd 滿）時
    // 才讓 §Q-STALE 丟 video。實測（8 Mbps/1080p30）§Q-STALE 在 cwnd 健康
    // （headroom ~250K）、pending=0 下仍誤判 _approxVideoQueueDepth 爆量而
    // 丟光 video → 死亡螺旋（丟 video → bytes_sent 只剩 audio → 估計值扣得
    // 極慢卡死）。真正的 backpressure 訊號是 cwin - bytes_in_transit <= 0。
    // O(1) 計算，不做昂貴的 datagram queue 遍歷（§K.11-PERF 教訓）。
    int64_t videoPathHeadroom = INT64_MAX; // 預設未知 → 視為有空間（不丟）
    {
      if (dupMode && !dupEligibleIdx.empty()) {
        // §Q-DUP：改看最通暢的那條——任一合格路徑還有 headroom 就不算 backpressured，
        // 不能因為慢路徑塞滿就把整份影像判過時丟掉（逐路徑上限在下面排複本時各自判）。
        videoPathHeadroom = INT64_MIN;
        for (int idx : dupEligibleIdx) {
          // §CELL-BIND：standby 只載關鍵幀，headroom 本來就大，算進最大值會以為主載沒塞（和 LIGHT 只看主載同理）
          if (!dupOnlyStandby && idx >= 0 && idx < (int) dupStandbyByIdx.size() && dupStandbyByIdx[(size_t) idx] != 0) {
            continue;
          }
          if (idx >= 0 && idx < _cnx->nb_paths && _cnx->path[idx] != nullptr) {
            const int64_t hr = (int64_t) _cnx->path[idx]->cwin
                             - (int64_t) _cnx->path[idx]->bytes_in_transit;
            videoPathHeadroom = std::max(videoPathHeadroom, hr);
          }
        }
        if (videoPathHeadroom == INT64_MIN) {
          videoPathHeadroom = INT64_MAX;
        }
        if (dupLightNow && dupHasPrimary) {
          // §Q-DUP LIGHT：backpressure 只看主載那條；別條閒置時 headroom 大，看最大值會以為沒塞住，
          // 自動碼率的回升閘門（§ABR-RAMP-GATE）就看不到主載的擁塞。
          for (int idx : dupEligibleIdx) {
            if (idx >= 0 && idx < _cnx->nb_paths && _cnx->path[idx] != nullptr &&
                _cnx->path[idx]->unique_path_id == dupPrimaryId) {
              videoPathHeadroom = (int64_t) _cnx->path[idx]->cwin - (int64_t) _cnx->path[idx]->bytes_in_transit;
              break;
            }
          }
        }
      } else {
        int hp = (bestVideoPath >= 0) ? bestVideoPath : 0;
        if (hp < _cnx->nb_paths && _cnx->path[hp] != nullptr) {
          videoPathHeadroom = (int64_t)_cnx->path[hp]->cwin
                            - (int64_t)_cnx->path[hp]->bytes_in_transit;
        }
      }
    }
    bool quicBackpressured = (videoPathHeadroom <= 0);
    // §ABR-RAMP-GATE 2026-07-16：backpressure 時戳供 ABR 凍結零丟包
    // 回升。§Q-STALE-SAFETY-VALVE 的 3s grace 期間丟棄會暫停，但
    // backpressure 持續刷新這個時戳，回升 gate 不會出現空窗。
    if (quicBackpressured) {
      _lastBackpressureUs.store(picoquic_current_time(), std::memory_order_release);
    }

    // §K.9 LAN MTU boost
    // §Q-PERF：提出 per-datagram 迴圈——舊位置對 batch 中每個 datagram
    // 都遍歷全部 path 重設（14 dgrams/frame × 60fps × nb_paths ≈ 每秒
    // 數千次冗餘寫入）。每次 drain 檢查一次就足夠。
    // §K.9-PMTUD-FIX 2026-07-16：無條件蓋 1500 會癱瘓 picoquic 的 MTU
    // 黑洞自癒——loss_recovery.c 在 full-size 包重複丟失後會
    // picoquic_reset_path_mtu() 降回基礎值重探，舊碼每次 drain 立即蓋回
    // 1500 → VPN/Tailscale(1280) 類路徑上 >MTU 的 coalesced 包永久黑洞
    // （07-15 事故：audio 2/3 系統性丟失）。改為驗證式：一旦觀測到該
    // path 有 MTU-loss 證據（nb_mtu_losses>0，含 PTO），將其
    // unique_path_id 列入黑名單、永久停止 boost，讓 PMTUD（required
    // 模式）收斂真實 MTU。真 1500 路徑上偶發 full-size 丟包會提早停
    // boost，但 callback_ready 的一次性 boost + PMTUD 探測已足夠維持
    // 1500；path 重生（新 path id）自然重新嘗試。
    // 註：不能直接用 nb_mtu_losses==0 當 boost 條件——它在 mtu-size 包
    // 被 ACK 時歸零，會形成 boost→黑洞→reset→ACK 歸零→boost 震盪。
    // 更正（§K.9-TS6，2026-11-13）：上面「Tailscale(1280) 類路徑黑洞」只對 IPv6（fd7a:）成立。
    // 這個 socket 沒有要求不分片，IPv4 的 100.64/10 大包由本機分片送達、假釋會通過，boost 照舊；
    // IPv6 的 Tailscale 路徑改成一開始就不 boost（見迴圈開頭），不必等 1.5 s 假釋到期。
    uint64_t paroleNowUs = picoquic_current_time();
    for (int i = 0; i < _cnx->nb_paths; i++) {
      auto *p = _cnx->path[i];
      if (p == nullptr) {
        continue;
      }
      uint64_t pid = p->unique_path_id;
      // §K.9-TS6（§PERF-1113）：Tailscale IPv6 路徑第一次見到就交給 PMTUD。原本照樣蓋 1500、
      // 等假釋 1.5 s 到期才撤銷，開場與每條新路徑的這段時間裡合併成 >1280 B 的封包（多半是
      // 音訊）全部過不去。只在列入黑名單的這一次 reset：每次 drain 都 reset 會讓 PMTUD 一直歸零。
      // reset 也涵蓋 path 位址從區網遷到 Tailscale、send_mtu 已經被蓋成 1500 的情況。
      if (!_mtuBoostBlocked.count(pid) && p->first_tuple != nullptr &&
          isTailscaleUlaV6(p->first_tuple->peer_addr)) {
        _mtuBoostBlocked.insert(pid);
        p->viple_mtu_pinned = 0;  // §Q-MTU-PIN：交還 PMTUD
        picoquic_reset_path_mtu(p);
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.9-TS6 no boost: path=" << i
                        << " id=" << pid
                        << " peer is Tailscale IPv6 (MTU 1280) — send_mtu reset to " << p->send_mtu
                        << ", PMTUD converges real MTU";
      }
      // §K.9-LATCH-THRESH 2026-07-17：門檻 >0 → >=10。LAN 握手期的 RACK
      // 假陽性會讓 nb_mtu_losses 到 1-2（07-17 LAN 迴歸實測：latch 誤觸發
      // → send_mtu 打回 1232 → PMTUD 重爬升窗口內 1420B video shard 被
      // DATAGRAM_TOO_LONG 拒絕、首張 IDR 陣亡）。session 開頭的真黑洞由
      // §K.9-PAROLE 在 1.5s 內收口。
      //
      // §K.9-LATCH-CONFIRMED-EXEMPT：已有 ≥1300B ACK 實證的路徑不 latch。
      // LAN 迴歸 r2 實測：quit teardown 的 PTO burst 讓 mtuLosses 衝到 13
      // 觸發 takeover——若同樣 burst 發生在串流中的短暫斷訊，路徑會被
      // 永久打回 1232 且 PMTUD 受 client TP 上限 1440 也救不回 1449B 的
      // video datagram → LAN video 永久死亡。大包通過過的路徑，PTO burst
      // 是壅塞/斷訊證據而非 MTU 黑洞證據。
      if (p->nb_mtu_losses >= 10 &&
          p->max_acked_packet_size < MTU_PAROLE_CONFIRM_LEN &&
          !_mtuBoostBlocked.count(pid)) {
        _mtuBoostBlocked.insert(pid);
        p->viple_mtu_pinned = 0;  // §Q-MTU-PIN：交還 PMTUD
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.9 PMTUD takeover: path=" << i
                        << " id=" << pid << " send_mtu=" << p->send_mtu
                        << " mtuLosses=" << p->nb_mtu_losses
                        << " — stop forcing 1500, PMTUD converges real MTU";
      }
      // §K.9-PAROLE 2026-07-17：boost 需要正向確認。nb_mtu_losses 的
      // 遞增條件在 RACK 支配的路徑上實質失聰（07-17 事故拖了 60s 才
      // takeover）；改為 boost 納管後 1.5s 內沒有任何 ≥1300B 封包被
      // ACK（該 path 的 max_acked_packet_size），即認定大包被黑洞：
      // 撤銷 boost + reset_path_mtu + 黑名單，讓 PMTUD（required，
      // §K.8 ready 時已設）收斂真實 MTU。一旦有大包 ACK 過，條件
      // 永久不成立（max 只增不減），boost 維持。
      if (!_mtuBoostBlocked.count(pid)) {
        auto it = _mtuBoostParoleStartUs.find(pid);
        if (it == _mtuBoostParoleStartUs.end()) {
          _mtuBoostParoleStartUs.emplace(pid, paroleNowUs);
        } else if (p->bytes_sent < MTU_PAROLE_MIN_SENT_BYTES) {
          // §K.9-PAROLE-IDLE 2026-07-17：路徑還沒實際送過量（standby /
          // 剛建立），缺少大包 ACK 不是黑洞證據——推遲假釋時鐘，等
          // 晉升載流後再驗（07-17 LAN 迴歸：閒置 path=1 被誤撤銷）。
          it->second = paroleNowUs;
        } else if (p->max_acked_packet_size < MTU_PAROLE_CONFIRM_LEN &&
                   paroleNowUs - it->second > MTU_PAROLE_TIMEOUT_US) {
          _mtuBoostBlocked.insert(pid);
          p->viple_mtu_pinned = 0;  // §Q-MTU-PIN：交還 PMTUD
          picoquic_reset_path_mtu(p);
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.9-PAROLE revoke: path=" << i
                          << " id=" << pid
                          << " no >=" << MTU_PAROLE_CONFIRM_LEN
                          << "B ACK within " << (MTU_PAROLE_TIMEOUT_US / 1000)
                          << "ms (maxAcked=" << p->max_acked_packet_size
                          << ") — send_mtu reset to " << p->send_mtu
                          << ", PMTUD converges real MTU";
          continue;
        }
      }
      if (!_mtuBoostBlocked.count(pid)) {
        if (p->send_mtu < 1500) {
          p->send_mtu = 1500;
        }
        // §Q-MTU-PIN 2026-09-29：boost 期間不讓 picoquic 因遺失（多為 PTO／RACK 誤判）
        // 把 send_mtu 打回 1232。打回到下次 drain 重新 boost 之間，佇列開頭 >1232B 的
        // video datagram 會在 picoquic_format_first_datagram_frame（§K.11）被直接刪除、
        // 不留任何計數：client 看到整段連號缺失。靜止桌面稀疏流量 PTO 多，最明顯。
        p->viple_mtu_pinned = 1;
      }
    }

    // §Q-STALE-RATE：丟棄門檻照影像的產出速率換算（兩個下限就是原本的固定值）
    _videoBacklog.on_batch(std::count_if(batch.begin(), batch.end(), [](const auto &dg) {
      return !dg.isStream && dg.flowType == FLOW_VIDEO;
    }), picoquic_current_time());
    const int64_t staleBlockedDepth = _videoBacklog.blocked();
    const int64_t staleStarvedDepth = _videoBacklog.starved();

    const int64_t graceCap = _videoBacklog.grace_cap();  // §Q-GRACE-BOUND

    bool audioQueuedThisBatch = false;
    std::vector<PendingDgram> retryAfterBatch;  // §Q-DGRAM-RETRY：這一輪失敗、下輪放回最前面
    for (auto &dg : batch) {
      if (dg.isStream) {
        picoquic_add_to_stream(_cnx, 0, dg.data.data(), dg.data.size(), 0);
        continue;
      }

      uint8_t ft = dg.flowType < 4 ? dg.flowType : 0;

      // §Q-DUP：這一筆由逐路徑複本分支處理（dup 場次入列的影像／聲音、且這一輪至少有一條合格路徑）。
      // 合格路徑為空時恆假，整筆走下面原本的路徑（備援切換、cnx-level 佇列、§Q-STALE 全局判斷）。
      const bool dupHandled = dupMode && dg.dup && !dupEligibleIdx.empty() &&
                              (ft == FLOW_VIDEO || ft == FLOW_AUDIO);

      // §Q-STALE-SAFETY-VALVE v1.5.181：如果 video 連續 3 秒處於
      // approxVQ > MAX 且 grace=0 的狀態（表示 §Q-STALE 持續丟棄所有
      // video），重設 approxVideoQueueDepth + 恢復短暫 grace。
      // 防止 WiFi 短暫 stall → §Q-STALE 死亡螺旋 → video 永久停止。
      // 因果鏈：所有 non-backup path 暫時無法送 → bestVideoPath=-1 →
      // 沒有 PATH-SWITCH → grace 不重設 → §Q-STALE 永不解除。
      // §Q-STALE-STARVE 2026-07-17：淘汰條件加 pacing 飢餓分支——
      // 佇列深過 staleStarvedDepth 時不看 backpressure 直接淘汰
      //（BBR bw_lo 自陷時 inFlight=0、cwnd 未滿，quicBackpressured 恆假，
      // 原條件漏接 → 佇列無界成長 → 秒級畫面延遲）。
      //
      // §Q-STALE: video datagram 佇列深度超限 → 丟棄，不入 picoquic queue。
      // picoquic 的 datagram linked list 是 FIFO，如果 server 編碼速率
      // 高於 picoquic 送出速率（180fps 編碼 vs ~60fps 送出），差額堆積
      // 導致 client 看到越來越舊的畫面。丟棄多餘 video 讓 client 始終
      // 看到最新 frame。Audio 和 control 不丟。
      // §Q-PATH-SWITCH-FLUSH: PATH-SWITCH 後寬限期內不丟（IDR 與一般 video
      // 同為 FLOW_VIDEO，丟了 client 就永遠收不到 IDR）。
      // §ABR-QSTALE-FEEDBACK 2026-07-16：server 自己丟掉的 video datagram
      // ＝下行壅塞最直接的證據，回饋 run_abr_aimd。
      // §Q-STALE-ONCE (ultrareview #6)：條件與丟棄帳本以前寫了兩份，合成一份。
      // §Q-KEYFRAME-FIRST：塞住的時候，完整畫面前面排著的影像都用不到了（後面的畫面只參考它），清掉讓它馬上送。
      // 以前塞滿時丟的是最新排進來的，完整畫面自己也被丟，client 一直重要、畫面停好幾秒（2026-12-25 限速實測）。
      if (dg.keyFrameStart) {
        _videoBroken.on_key_frame();
        const uint64_t nowKey = picoquic_current_time();
        // §Q-DUP：dupHandled 時不清佇列裡其他路徑的複本（trimQueuedVideo 會跨路徑刪），逐路徑上限／過期各自處理
        if (!dupHandled && (_approxVideoQueueDepth > staleBlockedDepth || nowKey - _lastStaleDropUs.load(std::memory_order_relaxed) < 1000000)) {
          const int64_t evicted = trimQueuedVideo(0);
          if (evicted > 0 && nowKey - _keyFrameLogUs > 2000000) {
            _keyFrameLogUs = nowKey;
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-KEYFRAME-FIRST: key frame while the queue is backed up - dropped " << evicted
                            << " older video datagrams";
          }
        }
      }
      // §Q-GRACE-BOUND：換路寬限期間（含開場）門檻放寬到 0.3 秒，但還是有上限；以前完全不限，窄線路上堆到十幾秒
      const bool inGrace = _pathSwitchGraceCycles > 0;
      // §Q-DUP：dupHandled 的影像不由全域 §Q-STALE 判（慢路徑塞住不可整份丟），逐路徑上限在排複本時各自判；
      // 只有所有合格路徑都丟了同一段才在那裡算真的丟（進 _staleDropsForAbr 與 _videoBroken）。
      bool staleDrop = ft == FLOW_VIDEO && !dg.keyFrame && !dupHandled &&
          (inGrace ? _approxVideoQueueDepth > graceCap :
                     (quicBackpressured && _approxVideoQueueDepth > staleBlockedDepth) ||
                       _approxVideoQueueDepth > staleStarvedDepth);
      // §Q-STALE-DGLEN：飢餓分支（沒有 backpressure、只憑估計值）在丟之前先實際數一次佇列。估計值是用位元組
      // 換算的，偏掉時會把空佇列當成塞滿。只在單一路徑（影像走連線層佇列，和 §K.11 的實數同一條）時查核，
      // 每 100 ms 最多一次；佇列真的很深時走訪成本才高，而那時本來就該丟。
      if (staleDrop && (inGrace || (!quicBackpressured && bestVideoPath < 0))) {
        const uint64_t nowVerify = picoquic_current_time();
        if (nowVerify - _lastStaleVerifyUs > 100000) {
          _lastStaleVerifyUs = nowVerify;
          const int64_t real = countQueuedVideo();
          if (real <= (inGrace ? graceCap : staleStarvedDepth)) {
            static int corrected = 0;
            if (corrected++ < 20) {
              BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-STALE-DGLEN: estimate " << _approxVideoQueueDepth << " but the queue really holds "
                              << real << " video datagram(s) - corrected, nothing dropped (dgram wire len " << _videoDgramWireLen << ")";
            }
            staleDrop = false;
          }
          _approxVideoQueueDepth = real;
        }
      }
      if (staleDrop) {
        uint64_t nowStale = picoquic_current_time();
        if (inGrace && nowStale - _graceCapLogUs > 2000000) {
          _graceCapLogUs = nowStale;
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-GRACE-BOUND: " << _approxVideoQueueDepth << " video datagrams queued during path-switch grace (cap "
                          << graceCap << ") - dropping new ones";
        }
        if (_staleStallStart != 0 && nowStale - _staleStallStart > 3000000) {  // 3 秒
          // §Q-GRACE-BOUND：佇列真的塞滿就清掉舊的；以前直接歸零再放行 500 輪，塞住的線路上會越堆越深
          const int64_t valveEvicted = trimQueuedVideo(0);
          _pathSwitchGraceCycles = 500;  // ~3 秒 grace
          _staleStallStart = 0;
          BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-STALE-SAFETY-VALVE: "
                             << "video stalled 3s — dropped " << valveEvicted << " old datagrams, " << _approxVideoQueueDepth
                             << " left (dgramDroppedStale=" << _dgramDroppedStale << ")";
          // 不 continue — 讓這個 datagram 通過（grace 剛恢復）
        } else {
          if (_staleStallStart == 0) {
            _staleStallStart = nowStale;
          }
          _dgramDroppedStale++;
          _staleDropsForAbr++;
          _lastStaleDropUs.store(nowStale, std::memory_order_release);
          // §Q-SELF-IDR：這一刻起後面的畫面 client 都解不出來。它要等佇列裡剩下的收完才會發現，主機先自己補
          if (_videoBroken.on_drop(nowStale)) {
            _videoBrokenFlag.store(true, std::memory_order_release);
          }
          continue;
        }
      } else if (ft == FLOW_VIDEO) {
        // §Q-STALE-VALVE-FIX (review)：只在「video flow 非 stale」時重置
        // 計時器。原本無條件 else 會被每個 audio datagram（~5-10ms 一個、
        // 不受 §Q-STALE 丟棄）清零 → stall 計時永遠累積不到 3 秒 → 安全閥
        // 在 audio 開啟的所有實際場景中是死的（與 R.3 殭屍態症狀相符）。
        _staleStallStart = 0;  // video 非 stale 狀態 → 重置計時器
      }

      int qret;

      // §Q-REINJECT v1.5.172 修正版（v1.5.176）: redundancy-on-best-path 模式。
      //
      // 原本 fan-out 到所有 path 的模式失敗：path_is_demoted 在 path 物理
      // 死亡後好幾秒才被 picoquic 設定。期間 datagram 被推到 dead path
      // queue 永遠送不出 → client jitter buffer timeout 丟整個 IDR frame。
      //
      // 改：把 IDR shard 推到 **當前 bestVideoPath** 3 份（同 shard 重複）。
      // bestVideoPath 是 Pass 1/2/3 剛剛選出的健康 path，picoquic 確認可用。
      // 3 份 redundancy 對應 IDR 可能在 path-switch 縫隙部分丟失。client
      // 用 sequence number 去重（jitter buffer 既有機制）。
      if (dupHandled) {
        // §Q-DUP：同一個 datagram（同一個外層 seq、同樣的 bytes）在每條合格路徑各排一份。
        // 每條路有自己的深度上限（約 150ms 份）與過期：超過只跳過這一條的複本，計數也不進
        // _staleDropsForAbr、不設 _videoBroken；只有所有有嘗試的路徑都丟了同一段才算真的丟。
        // 一份排進去就算成功，不可因為另一條排不進去就重排整份（§Q-DGRAM-RETRY，會重複送）；
        // 一份都沒排進且是 picoquic 拒收時才落到下面既有的重排（此時佇列裡沒有任何複本，重排不會重複）。
        // §Q-DUP LIGHT：非關鍵幀只排主載一條（見下方 routeIdx），其他路徑故意不送不算丟、也不進 capDrop；
        // 聲音與關鍵幀照舊每條都送；同一個 FEC 群組用群組開始時的決定（_dupGroupSnap，見下）。
        const bool isVid = ft == FLOW_VIDEO;
        const int64_t copyCap = isVid ? quic_dup_policy::cap_for_rate(_videoBacklog.per_second())
                                      : quic_dup_policy::AUDIO_CAP;
        int64_t clearestDepth = INT64_MAX;
        for (int idx : dupEligibleIdx) {
          // §CELL-BIND：standby 只載關鍵幀／聲音，深度本來就低，算進「最通暢」會讓載全量的路徑
          // 拿不到 starved 上限；只剩 standby 時照舊看全部。
          if (!dupOnlyStandby && idx >= 0 && idx < (int) dupStandbyByIdx.size() && dupStandbyByIdx[(size_t) idx] != 0) {
            continue;
          }
          if (idx < 0 || idx >= _cnx->nb_paths || _cnx->path[idx] == nullptr) {
            continue;
          }
          const auto &ps = _dupPaths[_cnx->path[idx]->unique_path_id];
          clearestDepth = std::min(clearestDepth, isVid ? ps.depthVideo : ps.depthAudio);
        }
        const uint64_t nowDup = picoquic_current_time();
        // §Q-DUP LIGHT 路由：這一筆實際要排的路徑。FULL、聲音、關鍵幀與「含關鍵幀的 FEC 群組」每條都送；
        // 其餘 LIGHT 非關鍵幀只排主載。FEC 群組用開始時快照（第一片 shard 才重記）：中途切換狀態或主載時，
        // 同一群組的資料與 parity 不會一半在這條、一半在那條而解不回來；parity 在快照之後若群組出現過
        // 關鍵幀也每條都送（資料已在別條收齊、parity 只在主載時會湊不齊）。
        // 加量試探：LIGHT 時每四個群組（沒有 FEC 就是每四段）有幾個照 FULL 多送一份
        const auto lightForNext = [&]() {
          return dupLightNow && _dupRampSeq++ % 4 >= _dupLight.ramp_quarters();
        };
        bool effLight = dupLightNow;
        bool effHasPrimary = dupHasPrimary;
        std::uint64_t effPrimaryId = dupPrimaryId;
        bool effCut = dupCutNow;  // §Q-DUP-CUT：非 FEC 群組看這一輪，FEC 群組看開始時的快照
        std::uint64_t effCutSurvivorId = dupCutSurvivorId;
        bool groupAnyKey = false;
        if (isVid && dg.data.size() >= DGRAM_HDR_SIZE) {
          const auto *hdr = reinterpret_cast<const QuicDgramHeader *>(dg.data.data());
          const bool fecParity = (hdr->reserved & FEC_PARITY_FLAG) != 0;
          const int fecShard = hdr->reserved & 0x7f;  // 資料 1..4、parity 1..2、非 FEC 群組 0
          if (fecShard >= 1 && fecShard <= FEC_TOTAL_SHARDS) {
            const uint16_t fecSeq = ntohs(hdr->seq);
            const uint16_t groupBase = fecParity ? fecSeq : (uint16_t) (fecSeq - (fecShard - 1));
            if ((!fecParity && fecShard == 1) || !_dupGroupSnap.valid || _dupGroupSnap.baseSeq != groupBase) {
              _dupGroupSnap = {true, groupBase, lightForNext(), dupPrimaryId, dupHasPrimary, dg.keyFrame,
                               dupCutNow, dupCutSurvivorId};
            } else if (!fecParity && dg.keyFrame) {
              _dupGroupSnap.anyKey = true;
            }
            effLight = _dupGroupSnap.light;
            effHasPrimary = _dupGroupSnap.hasPrimary;
            effPrimaryId = _dupGroupSnap.primaryId;
            effCut = _dupGroupSnap.cut;  // §Q-DUP-CUT：同一群組用開始時快照（同 LIGHT 的理由）
            effCutSurvivorId = _dupGroupSnap.cutSurvivorId;
            groupAnyKey = _dupGroupSnap.anyKey;
          } else {
            effLight = lightForNext();
          }
        }
        std::vector<int> routeIdx;
        std::uint64_t routePrimaryId = effPrimaryId;
        // §CELL-BIND：standby（計量）路徑只收關鍵幀與聲音。FULL 的非關鍵幀也不排給它
        //（standbySkip 不算丟，routeIdx 不含它就不計 attempted）；只剩 standby 時
        //（dupOnlyStandby，含接手救援後）照常全送。聲音、關鍵幀與含關鍵幀群組不受此限。
        // LIGHT 的主載由狀態機選，那邊保證不會選 standby（除非只剩 standby）。
        const auto isStandbyIdx = [&](int idx) {
          return idx >= 0 && idx < (int) dupStandbyByIdx.size() && dupStandbyByIdx[(size_t) idx] != 0;
        };
        if (!isVid || dg.keyFrame || groupAnyKey || dupOnlyStandby) {
          routeIdx = dupEligibleIdx;
        } else if (!effLight) {
          for (int idx : dupEligibleIdx) {
            if (isStandbyIdx(idx)) {
              if (idx >= 0 && idx < _cnx->nb_paths && _cnx->path[idx] != nullptr) {
                _dupPaths[_cnx->path[idx]->unique_path_id].standbySkips++;
              }
            } else {
              routeIdx.push_back(idx);
            }
          }
          if (routeIdx.empty()) {
            routeIdx = dupEligibleIdx;  // 保底：不可整段沒送（理論上已被 dupOnlyStandby 涵蓋）
          }
        } else {
          // 只排主載一條。快照的主載已不在複製集時（群組跨越主載消失的空窗）退回現在的主載，
          // 都找不到才全送——寧可多送一份，也不可整段因為找不到主載而沒送。
          const auto findRouteIdx = [&](std::uint64_t pid) {
            for (int idx : dupEligibleIdx) {
              if (idx >= 0 && idx < _cnx->nb_paths && _cnx->path[idx] != nullptr &&
                  _cnx->path[idx]->unique_path_id == pid) {
                return idx;
              }
            }
            return -1;
          };
          int found = effHasPrimary ? findRouteIdx(effPrimaryId) : -1;
          if (found < 0 && dupHasPrimary) {
            found = findRouteIdx(dupPrimaryId);
          }
          if (found >= 0) {
            routeIdx = {found};
            routePrimaryId = _cnx->path[found]->unique_path_id;
            // §Q-DUP-CUT：主路靜默超過門檻時同一份也排存活路徑（主載不動；主路恢復進步
            // cutaway 收掉就回到只送主載）。存活路徑不在複製集就不多送，照原本主載一條。
            if (effCut) {
              const int survIdx = findRouteIdx(effCutSurvivorId);
              if (survIdx >= 0 && survIdx != found) {
                routeIdx.push_back(survIdx);
              }
            }
            for (int idx : dupEligibleIdx) {
              if (std::find(routeIdx.begin(), routeIdx.end(), idx) == routeIdx.end() && idx >= 0 &&
                  idx < _cnx->nb_paths && _cnx->path[idx] != nullptr) {
                _dupPaths[_cnx->path[idx]->unique_path_id].lightSkips++;
              }
            }
          } else {
            routeIdx = dupEligibleIdx;
          }
        }
        if (routeIdx.size() == 1 && routeIdx[0] >= 0 && routeIdx[0] < _cnx->nb_paths &&
            _cnx->path[routeIdx[0]] != nullptr) {
          routePrimaryId = _cnx->path[routeIdx[0]]->unique_path_id;  // 唯一載體上限判定用（soleCarrier）
        }
        // §CELL-BIND：FULL 只剩一條非 standby（或只剩一條 standby 接手）時它也是唯一載體，照樣套 starved 上限
        const bool soleCarrier = isVid && routeIdx.size() == 1;
        // 沒排到的路徑太久沒封包就順便送這一份，讓對方知道它還通
        if (isVid && routeIdx.size() < dupEligibleIdx.size()) {
          for (int idx : dupEligibleIdx) {
            if (idx >= 0 && idx < _cnx->nb_paths && _cnx->path[idx] != nullptr &&
                std::find(routeIdx.begin(), routeIdx.end(), idx) == routeIdx.end() &&
                nowDup - _dupPaths[_cnx->path[idx]->unique_path_id].lastCopyUs >= quic_dup_policy::KEEP_WARM_US) {
              routeIdx.push_back(idx);
            }
          }
        }
        int queuedOk = 0;
        int queueErr = 0;
        qret = -1;
        for (int pidx : routeIdx) {
          if (pidx < 0 || pidx >= _cnx->nb_paths || _cnx->path[pidx] == nullptr) {
            continue;
          }
          auto *pp = _cnx->path[pidx];
          auto &st = _dupPaths[pp->unique_path_id];
          st.id = pp->unique_path_id;
          int64_t &depth = isVid ? st.depthVideo : st.depthAudio;
          // §Q-KEYFRAME-FIRST：這條已經塞到上限時，完整畫面前面排著的影像都用不到了，清掉讓它先走
          if (isVid && dg.keyFrameStart && depth >= copyCap) {
            purgeFlowFromPath(pp, FLOW_VIDEO);
            depth = 0;
          }
          // §Q-DUP LIGHT：只排主載一條時主載就是唯一載體（比照單一路徑套 starved 上限），不可因為別條閒置
          // 深度比較低就把主載當成「不是最通暢那條」用較緊的複本上限截斷。
          const int64_t dupCap = isVid ? quic_dup_policy::path_cap(copyCap, staleStarvedDepth,
                                                                    depth <= clearestDepth || (soleCarrier && pp->unique_path_id == routePrimaryId),
                                                                    dg.keyFrame,
                                                                    nowDup < _dupOpenedUs + quic_dup_policy::OPENING_US)
                                       : copyCap;
          if (quic_dup_policy::expired(nowDup, dg.enqueuedUs, dg.keyFrame)) {
            st.expiredDrops++;
            continue;
          }
          if (!quic_dup_policy::accept_at_depth(depth, dupCap)) {
            st.capDrops++;
            continue;
          }
          const int r = picoquic_queue_datagram_frame_on_path(
              _cnx, pidx, dg.data.size(), dg.data.data());
          if (r == 0) {
            queuedOk++;
            depth++;
            st.lastCopyUs = nowDup;
            st.copies++;
            if (!isVid) {
              // §Q-AUDIO-FIRST 在 per-path 佇列也要成立：聲音不可排在還沒送出的影像後面
              quic_video_backlog::move_last_before_first_video(pp->first_datagram, pp->last_datagram, [](const auto *f) {
                return picoquic_queued_datagram_flow(f) == FLOW_VIDEO;
              });
            }
            if (qret == -1) {
              qret = 0;
            }
          } else {
            if (queueErr == 0) {
              qret = r;
            }
            queueErr++;
          }
        }
        if (queuedOk > 0) {
          acctMark(dg.data.data(), dg.data.size(), 1);  // §Q-ACCT
          _dgramQueued++;
          _dgramQueuedByFlow[ft]++;
          _bytesByFlow[ft] += dg.data.size();
          if (isVid) {
            _resendPolicy.on_queued();  // §Q-RESEND：補送額度
            _approxVideoQueueDepth++;
            const uint32_t wire = (uint32_t) std::clamp<size_t>(dg.data.size() + 32, 200, 1500);
            if (wire != _videoDgramWireLen) {
              _videoDgramWireLen = wire;
            }
          }
          if (ft == FLOW_AUDIO) audioQueuedThisBatch = true;
          if (_dgramQueued == 1) {
            size_t curMtu = (_cnx->nb_paths > 0 && _cnx->path[0])
                              ? _cnx->path[0]->send_mtu : 0;
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.8 FIRST datagram queued OK!"
                            << " len=" << dg.data.size()
                            << " mtu=" << curMtu
                            << " flow=" << (int)dg.flowType;
          }
          continue;
        }
        if (queueErr == 0 && quic_dup_policy::all_dropped((int) routeIdx.size(), queuedOk)) {
          // 所有有嘗試的路徑都丟了同一段（上限／過期）→ 真的丟：只在這一刻才算進 ABR 的 stale 與自我 IDR 判斷。
          // LIGHT 只嘗試主載一條時，主載丟了就是真的丟（routeIdx 大小為 1）；故意不送的路徑不在 routeIdx 裡。
          _dupAllDropped++;
          _dgramDroppedByFlow[ft].fetch_add(1, std::memory_order_relaxed);
          if (isVid) {
            _dgramDroppedStale++;
            _staleDropsForAbr++;
            const uint64_t nowDrop = picoquic_current_time();
            _lastStaleDropUs.store(nowDrop, std::memory_order_release);
            if (_videoBroken.on_drop(nowDrop)) {
              _videoBrokenFlag.store(true, std::memory_order_release);
            }
          }
          continue;
        }
        // 一份都沒排進且是 picoquic 拒收：qret 已是第一個錯誤碼，不進上面的 continue，
        // 由下面共用的 §Q-DGRAM-RETRY 尾段決定重排或放棄（沒有任何複本入列，重排不會重複送）。
      } else if (dg.reinject) {
        qret = -1;
        int sentCount = 0;
        int targetPath = (bestVideoPath >= 0) ? bestVideoPath : -1;
        constexpr int REINJECT_COPIES = 3;
        // §Q-REINJECT-CNXQ (ultrareview #6)：reinject 視窗只在真 failover 時打開，
        // 而那時 _failoverCnxQueue 一定是 true（剛升級／仍是 backup 的路徑
        // per-path queue 不被排程）。照舊推 per-path 會讓 IDR 三份都卡住、
        // P-frame 卻走 cnx queue 送到 → client 有 P 沒 IDR。這段期間改推
        // cnx-level queue（同樣 3 份）。
        if (_failoverCnxQueue) {
          for (int rep = 0; rep < REINJECT_COPIES; rep++) {
            if (picoquic_queue_datagram_frame(_cnx, dg.data.size(), dg.data.data()) == 0) {
              sentCount++;
              qret = 0;
            }
          }
          targetPath = -1;
        }
        if (targetPath >= 0 && _cnx->path[targetPath] != nullptr) {
          for (int rep = 0; rep < REINJECT_COPIES; rep++) {
            int r = picoquic_queue_datagram_frame_on_path(
                _cnx, targetPath, dg.data.size(), dg.data.data());
            if (r == 0) {
              sentCount++;
              qret = 0;
            }
          }
        }
        // bestVideoPath 不可用 → fallback cnx-level queue（推 1 份就好）
        if (qret != 0) {
          qret = picoquic_queue_datagram_frame(_cnx, dg.data.size(), dg.data.data());
          if (qret == 0) sentCount = 1;
        }
        // §Q-REINJECT 診斷（節流避免 log flood）
        static int reinjectLogCount = 0;
        if (reinjectLogCount++ < 50) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-REINJECT: flow=" << (int)ft
                          << " len=" << dg.data.size()
                          << " copies=" << sentCount
                          << " path=" << targetPath
                          << (targetPath < 0 ? " [cnx-fallback]" : "");
        }
      } else if (ft == FLOW_VIDEO && bestVideoPath >= 0 && !_failoverCnxQueue) {
        // §5d: video → per-path queue (MIN_RTT path)；其餘 → cnx-level queue
        // §Q-FAILOVER-CNXQ: failover 期間改用 cnx-level queue，因為
        // picoquic per-path queue 對剛從 backup 升級的路徑有排程缺陷
        // （資料堆積在 path->first_datagram 但排程器不發送）。
        qret = picoquic_queue_datagram_frame_on_path(
            _cnx, bestVideoPath, dg.data.size(), dg.data.data());
      } else {
        qret = picoquic_queue_datagram_frame(_cnx, dg.data.size(), dg.data.data());
        if (qret == 0 && ft == FLOW_AUDIO) {
          // §Q-AUDIO-FIRST：不要排在還沒送出去的影像後面
          quic_video_backlog::move_last_before_first_video(_cnx->first_datagram, _cnx->last_datagram, [](const auto *f) {
            return picoquic_queued_datagram_flow(f) == FLOW_VIDEO;
          });
        }
      }
      if (qret != 0) {
        _dgramFailedByFlow[ft]++;
        const bool closing = picoquic_get_cnx_state(_cnx) >= picoquic_state_disconnecting;
        if (::datagram_retry::should_requeue(dg.isStream, dg.reinject, closing, dg.attempts)) {
          // §Q-DGRAM-RETRY：放回 pending 佇列最前面（保持這一輪的原始順序），下一個 IO 迴圈再排進 picoquic。
          dg.attempts++;
          _dgramRequeuedByFlow[ft].fetch_add(1, std::memory_order_relaxed);
          static int requeueLogs = 0;
          if (requeueLogs++ < 20) {
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-DGRAM-RETRY: requeue flow=" << (int)dg.flowType
                               << " len=" << dg.data.size() << " ret=" << qret
                               << " attempt=" << (int)dg.attempts;
          }
          retryAfterBatch.push_back(std::move(dg));
        } else {
          _dgramDroppedByFlow[ft].fetch_add(1, std::memory_order_relaxed);
          static int errCount = 0;
          if (errCount++ < 20) {
            size_t curMtu = (_cnx->nb_paths > 0 && _cnx->path[0])
                              ? _cnx->path[0]->send_mtu : 0;
            BOOST_LOG(error) << "[VIPLE-MPQUIC] §K.8 picoquic_queue_datagram_frame FAILED: ret="
                             << qret << " len=" << dg.data.size()
                             << " mtu=" << curMtu
                             << " headroom=" << (int64_t)(curMtu - dg.data.size() - 21 - 8)
                             << " flow=" << (int)dg.flowType
                             << " attempts=" << (int)dg.attempts
                             << " cnxState=" << (int)picoquic_get_cnx_state(_cnx)
                             << " (dropped)";
          }
        }
      } else {
        acctMark(dg.data.data(), dg.data.size(), 1);  // §Q-ACCT
        _dgramQueued++;
        _dgramQueuedByFlow[ft]++;
        _bytesByFlow[ft] += dg.data.size();
        // §Q-STALE: 追蹤 approximate queue depth
        if (ft == FLOW_VIDEO) {
          _approxVideoQueueDepth++;
          // §Q-STALE-DGLEN：記這一場影像 datagram 的線上大小（同一場的影像封包等長；32＝QUIC 短標頭＋frame 標頭＋AEAD tag 的概數）
          const uint32_t wire = (uint32_t) std::clamp<size_t>(dg.data.size() + 32, 200, 1500);
          if (wire != _videoDgramWireLen) {
            _videoDgramWireLen = wire;
          }
        }
        // §AUD-Q-TRIM: 本批有 audio 入隊 → 批尾修剪 audio 佇列
        if (ft == FLOW_AUDIO) audioQueuedThisBatch = true;
        // §K.8 diag: 首筆 datagram 成功送出時記錄一次
        if (_dgramQueued == 1) {
          size_t curMtu = (_cnx->nb_paths > 0 && _cnx->path[0])
                            ? _cnx->path[0]->send_mtu : 0;
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.8 FIRST datagram queued OK!"
                          << " len=" << dg.data.size()
                          << " mtu=" << curMtu
                          << " flow=" << (int)dg.flowType;
        }
      }
    }

    // §Q-DGRAM-RETRY：這一輪暫時送不進 picoquic 的 datagram 放回 pending 佇列最前面（保留順序）。
    // 佇列本身有上限；放不下就計入最終丟棄，不會默默消失。
    if (!retryAfterBatch.empty()) {
      std::lock_guard<std::mutex> lock(_pendingMutex);
      constexpr size_t kMaxPendingQueue = 8192;
      const size_t room = _pendingQueue.size() < kMaxPendingQueue ? kMaxPendingQueue - _pendingQueue.size() : 0;
      const size_t keep = std::min(room, retryAfterBatch.size());
      for (size_t i = keep; i < retryAfterBatch.size(); ++i) {
        const uint8_t ft2 = retryAfterBatch[i].flowType < 4 ? retryAfterBatch[i].flowType : 0;
        _dgramDroppedByFlow[ft2].fetch_add(1, std::memory_order_relaxed);
        _pendingDropped.fetch_add(1, std::memory_order_relaxed);
      }
      if (keep > 0) {
        _pendingQueue.insert(_pendingQueue.begin(),
                             std::make_move_iterator(retryAfterBatch.begin()),
                             std::make_move_iterator(retryAfterBatch.begin() + (std::ptrdiff_t) keep));
      }
    }

    // §AUD-Q-TRIM 2026-07-17：audio 佇列 stale 淘汰（從最舊端）。
    // audio 豁免 §Q-STALE，窄路徑壅塞時在 picoquic FIFO 積壓數秒再
    // 爆量排空（07-17 事故 93→715 dgram/s 吃滿 DERP、擠死 video）。
    // 即時媒體遲到 >250ms 沒有播放價值：每次有 audio 入隊就把 audio
    // 佇列修剪到最新 AUDIO_QUEUE_MAX_DEPTH 個。
    // §K.11-PERF 同型防護：trim 是 O(N) 佇列走訪，不能每批都跑
    //（v1.5.159 教訓：87K 節點 × 每 drain 走訪 = 正反饋螺旋）。1/8
    // 頻率下 staleness 上限 ≈ 250ms + 8×drain 間隔，仍遠低於危害線。
    static int audioTrimTick = 0;
    if (audioQueuedThisBatch && (++audioTrimTick & 7) == 0) {
      int evicted = picoquic_trim_datagram_flow(_cnx, FLOW_AUDIO, AUDIO_QUEUE_MAX_DEPTH);
      if (evicted > 0) {
        uint64_t total = (_dgramTrimmedStaleAudio += evicted);
        static int trimLogCount = 0;
        if (trimLogCount++ < 20 || total % 1000 < (uint64_t)evicted) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §AUD-Q-TRIM: evicted " << evicted
                          << " stale audio dgrams (total=" << total << ")";
        }
      }
    }

    // §AUDIO-QSTARVE 2026-12-06：音訊一直入隊、卻 5 秒沒有任何一個離開 picoquic 佇列 → 印 log（限頻）。
    // 每秒最多走訪一次連線層佇列數音訊（音訊只進連線層佇列；§AUD-Q-TRIM 把它壓在 75 個左右）。
    {
      const uint64_t nowStarve = picoquic_current_time();
      if (_audioStarve.due(nowStarve)) {
        uint64_t audioInQueue = 0;
        for (picoquic_misc_frame_header_t *q = _cnx->first_datagram; q != NULL; q = q->next_misc_frame) {
          if (picoquic_queued_datagram_flow(q) == FLOW_AUDIO) {
            audioInQueue++;
          }
        }
        if (dupMode) {
          // §Q-DUP：聲音複本在 per-path 佇列，只數連線層佇列會誤判飢餓（一直在送卻以為沒離開）
          for (int idx : dupEligibleIdx) {
            if (idx < 0 || idx >= _cnx->nb_paths || _cnx->path[idx] == nullptr) continue;
            audioInQueue += (uint64_t) countQueuedDupFlow(_cnx->path[idx], FLOW_AUDIO);
          }
        }
        const auto v = _audioStarve.sample(nowStarve, _dgramQueuedByFlow[FLOW_AUDIO].load(), _dgramTrimmedStaleAudio.load(), audioInQueue);
        // §LOGFIX-1215 LD-038：同一次取樣順便公開「已離開佇列」的累計與飢餓狀態，control 執行緒放進音訊心跳（0x5512）
        _audioLeftTotal.store(audio_hb::left_queue(_dgramQueuedByFlow[FLOW_AUDIO].load(), _dgramTrimmedStaleAudio.load(), audioInQueue),
                              std::memory_order_relaxed);
        _audioStarvingFlag.store(_audioStarve.starving(), std::memory_order_relaxed);
        if (v.kind == AudioStarveVerdict::STARVING) {
          uint64_t pathQueue = 0;
          if (bestVideoPath >= 0 && bestVideoPath < _cnx->nb_paths && _cnx->path[bestVideoPath] != nullptr) {
            for (picoquic_misc_frame_header_t *q = _cnx->path[bestVideoPath]->first_datagram; q != NULL && pathQueue < 100000; q = q->next_misc_frame) {
              pathQueue++;
            }
          }
          BOOST_LOG(warning) << "[VIPLE-AUDIO-QSTARVE] no audio datagram left the QUIC queue for " << (v.stalledUs / 1000)
                             << " ms: queued=" << v.queuedSince << " trimmed=" << v.trimmedSince << " inQueue=" << v.inQueue
                             << " nbPaths=" << _cnx->nb_paths << " videoPath=" << bestVideoPath
                             << " videoPathQueue=" << pathQueue << " failoverCnxQ=" << (_failoverCnxQueue ? 1 : 0);
        } else if (v.kind == AudioStarveVerdict::RECOVERED) {
          BOOST_LOG(info) << "[VIPLE-AUDIO-QSTARVE] audio datagrams leaving the queue again after " << (v.stalledUs / 1000)
                          << " ms (queued=" << v.queuedSince << " trimmed=" << v.trimmedSince << ")";
        }
      }
    }
  }

  void QuicSession::setRecvHandler(RecvHandler handler) {
    std::lock_guard<std::mutex> lk(_recvHandlerMutex);
    _recvHandler = std::move(handler);
    _recvHandlerOwner = nullptr;  // §F3：舊式設定一律是匿名 handler
  }

  bool QuicSession::hasRecvHandler() const {
    std::lock_guard<std::mutex> lk(_recvHandlerMutex);
    return (bool)_recvHandler;
  }

  // §F3：owner 只做指標比對，不解參考（見 quic_server.h 說明）。
  const void *QuicSession::recvHandlerOwner() const {
    std::lock_guard<std::mutex> lk(_recvHandlerMutex);
    return _recvHandler ? _recvHandlerOwner : nullptr;
  }

  bool QuicSession::compareAndSetRecvHandler(const void *expectedOwner,
                                             RecvHandler handler,
                                             const void *newOwner) {
    std::lock_guard<std::mutex> lk(_recvHandlerMutex);
    if (expectedOwner == nullptr) {
      if (_recvHandler)
        return false;  // 已有 handler（含匿名 handler）→ 不覆蓋
    } else if (!_recvHandler || _recvHandlerOwner != expectedOwner) {
      return false;
    }
    _recvHandler = std::move(handler);
    _recvHandlerOwner = _recvHandler ? newOwner : nullptr;
    return true;
  }

  bool QuicSession::clearRecvHandlerIfOwner(const void *owner) {
    std::lock_guard<std::mutex> lk(_recvHandlerMutex);
    if (!owner || !_recvHandler || _recvHandlerOwner != owner)
      return false;
    _recvHandler = nullptr;
    _recvHandlerOwner = nullptr;
    return true;
  }

  // §Q-RECVHANDLER-FIX：鎖內 copy handler、鎖外呼叫（避免持鎖時
  // 跑使用者 callback 造成鎖序問題，亦避免 std::function 撕裂讀）。
  void QuicSession::invokeRecvHandler(uint8_t flowType, const uint8_t *data, size_t len) {
    RecvHandler h;
    {
      std::lock_guard<std::mutex> lk(_recvHandlerMutex);
      h = _recvHandler;
    }
    if (h)
      h(flowType, data, len);
  }

  // §Q-STATS-CACHE-FIX (review batch 2)：僅限 IO 執行緒呼叫
  // （drainPendingToQuic §K.11 限頻區塊）。在 IO 執行緒上安全走訪
  // picoquic path 物件，結果入快取。
  void QuicSession::updateStatsCache() {
    if (!_cnx)
      return;

    std::vector<uint64_t> paths;
    {
      std::lock_guard<std::mutex> lock(_pathMutex);
      paths = _activePaths;
    }

    std::vector<SubflowStats> fresh;
    for (uint64_t pathId : paths) {
      picoquic_path_quality_t pq{};
      if (picoquic_get_path_quality(_cnx, pathId, &pq) != 0) {
        continue;
      }
      SubflowStats s{};
      s.pathId = (int)pathId;
      s.rttMs = (float)pq.rtt / 1000.0f;
      s.throughputMbps = (float)((double)pq.pacing_rate * 8.0 / 1e6);
      s.lossPercent = (pq.sent > 0)
          ? (float)((double)pq.lost / (double)pq.sent * 100.0)
          : 0.0f;
      s.active = true;
      s.bytesSent = pq.bytes_sent;
      s.bytesRecv = pq.bytes_received;
      // §ABR-SHADOW：觀測欄位（僅 log 用）
      s.rttMinMs = (float)pq.rtt_min / 1000.0f;
      s.receiveRateMbps = (float)((double)pq.receive_rate_estimate * 8.0 / 1e6);
      fresh.push_back(s);
    }

    std::lock_guard<std::mutex> lock(_statsCacheMutex);
    _statsCache.swap(fresh);
  }

  std::vector<SubflowStats> QuicSession::getStats() const {
    // §Q-STATS-CACHE-FIX：只讀 IO 執行緒維護的快取，不碰 picoquic API
    // （舊版在 statsLoop 執行緒呼叫 picoquic_get_path_quality，與 ioLoop
    // 並行走訪可能正被刪除的 path 物件——違反 picoquic 單執行緒約束）。
    std::lock_guard<std::mutex> lock(_statsCacheMutex);
    return _statsCache;
  }

  // ── §REVIEW-1213 H4：QUIC 憑證（產生＋指紋） ──────────────

  namespace {
    std::mutex g_ec_cert_mutex;  // QuicListener::start（串流執行緒）與 nvhttp（HTTP 執行緒）可能同時第一次產生
  }

  /**
   * 確保 QUIC 用的 ECDSA P-256 憑證與私鑰存在（不存在就產生），回傳兩個檔案的路徑。
   * 原本寫在 QuicListener::start() 裡；搬出來給 quic_cert_sha256_hex() 共用。
   */
  static bool ensure_ec_cert(const std::filesystem::path &configDir, std::string &ecCert, std::string &ecKey) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> lk(g_ec_cert_mutex);
    ecCert = (configDir / "quic_cert_ec.pem").string();
    ecKey = (configDir / "quic_key_ec.pem").string();

    if (!fs::exists(ecCert) || !fs::exists(ecKey)) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Generating ECDSA P-256 cert for QUIC...";

      EVP_PKEY *pkey = EVP_EC_gen("P-256");
      if (!pkey) {
        BOOST_LOG(error) << "[VIPLE-MPQUIC] EVP_EC_gen failed";
        return false;
      }

      // §REVIEW-1215 SV-R020：原本簽章與寫檔的結果都不看、一律回 true；第一次產生時磁碟滿或寫到一半，留下的殘檔
      // 讓之後每次啟動都因為「兩個檔都在」而不重建，QUIC 從此起不來。任何一步失敗就刪掉兩個檔並回 false（下次再產生）。
      X509 *x = X509_new();
      if (!x) {
        EVP_PKEY_free(pkey);
        BOOST_LOG(error) << "[VIPLE-MPQUIC] X509_new failed";
        return false;
      }
      X509_set_version(x, 2);
      ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
      X509_gmtime_adj(X509_get_notBefore(x), 0);
      X509_gmtime_adj(X509_get_notAfter(x), 20L * 365 * 24 * 3600);
      X509_set_pubkey(x, pkey);

      auto *name = X509_get_subject_name(x);
      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
          (const unsigned char *)"VipleStream QUIC", -1, -1, 0);
      X509_set_issuer_name(x, name);
      bool gen_ok = X509_sign(x, pkey, EVP_sha256()) > 0;

      // Write key
      FILE *fk = gen_ok ? fopen(ecKey.c_str(), "wb") : nullptr;
      if (!fk) {
        gen_ok = false;
      }
      if (fk) {
        gen_ok = PEM_write_PrivateKey(fk, pkey, NULL, NULL, 0, NULL, NULL) == 1;
        gen_ok = (fclose(fk) == 0) && gen_ok;
        // §Q-KEY-PERMS (ultrareview #6)：同 httpcommon.cpp 的 TLS 私鑰，只給擁有者讀寫
        std::error_code permErr;
        std::filesystem::permissions(ecKey, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace, permErr);
      }
      // Write cert
      FILE *fc = gen_ok ? fopen(ecCert.c_str(), "wb") : nullptr;
      if (!fc) {
        gen_ok = false;
      }
      if (fc) {
        gen_ok = PEM_write_X509(fc, x) == 1;
        gen_ok = (fclose(fc) == 0) && gen_ok;
      }

      X509_free(x);
      EVP_PKEY_free(pkey);
      if (!gen_ok) {
        std::error_code rmErr;
        fs::remove(ecKey, rmErr);
        fs::remove(ecCert, rmErr);
        BOOST_LOG(error) << "[VIPLE-MPQUIC] ECDSA cert generation failed (sign or write); removed the partial files";
        return false;
      }
      BOOST_LOG(info) << "[VIPLE-MPQUIC] ECDSA cert generated: " << ecCert;
    }

    return true;
  }

  std::string quic_cert_sha256_hex(const std::string &nvhttp_cert_path) {
    namespace fs = std::filesystem;
    std::string ecCert;
    std::string ecKey;
    if (!ensure_ec_cert(fs::path(nvhttp_cert_path).parent_path(), ecCert, ecKey)) {
      return {};
    }
    // listener 用 ptls_load_certificates 讀同一個檔，送出的葉憑證就是檔案裡的第一張
    FILE *fc = fopen(ecCert.c_str(), "rb");
    if (!fc) {
      return {};
    }
    X509 *x = PEM_read_X509(fc, nullptr, nullptr, nullptr);
    fclose(fc);
    if (!x) {
      BOOST_LOG(warning) << "[VIPLE-QUIC-PIN] cannot read " << ecCert << " - not sending a QUIC certificate fingerprint";
      return {};
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdLen = 0;
    const bool ok = X509_digest(x, EVP_sha256(), md, &mdLen) == 1 && mdLen == 32;
    X509_free(x);
    if (!ok) {
      return {};
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned int i = 0; i < mdLen; ++i) {
      out.push_back(kHex[md[i] >> 4]);
      out.push_back(kHex[md[i] & 0x0f]);
    }
    return out;
  }

  // ── QuicListener ─────────────────────────────────────────

  QuicListener::QuicListener() = default;

  QuicListener::~QuicListener() {
    stop();
  }

  bool QuicListener::start(uint16_t port,
                           const std::string &certPath,
                           const std::string &keyPath) {
    if (_running.load())
      return false;

    // picotls-openssl under MinGW/UCRT64 + OpenSSL 3.x silently fails
    // to sign CertificateVerify with Sunshine's RSA 2048 cert — the
    // server sends ACK-only Initial packets and the handshake stalls.
    // Work around: generate a dedicated ECDSA P-256 cert/key for QUIC.
    // This is only used for the QUIC transport layer; the HTTPS/RTSP
    // pairing system still uses the original RSA cert.
    // §REVIEW-1213 H4：產生憑證的部分抽成 ensure_ec_cert()，nvhttp 回 /launch 時也要算這張憑證的指紋
    // （listener 在第一場串流開始時才建，全新安裝的第一次 /launch 憑證檔還不存在）。
    namespace fs = std::filesystem;
    auto configDir = fs::path(certPath).parent_path();
    std::string ecCert;
    std::string ecKey;
    if (!ensure_ec_cert(configDir, ecCert, ecKey)) {
      return false;
    }

    BOOST_LOG(info) << "[VIPLE-MPQUIC] Using ECDSA cert=" << ecCert
                    << " key=" << ecKey
                    << " certExists=" << fs::exists(ecCert)
                    << " keyExists=" << fs::exists(ecKey);

    // §Q Phase 5 (5f): persistent ticket encryption key so 0-RTT tickets
    // issued to clients survive a Sunshine restart. Without this picoquic
    // generates a fresh random key per process, invalidating every
    // client's cached ticket the moment the server is restarted.
    static uint8_t s_ticketKey[64];
    static size_t s_ticketKeyLen = 0;
    {
      std::string ticketKeyFile = (configDir / "quic_ticket_key.bin").string();
      if (s_ticketKeyLen == 0) {
        FILE *fk = fopen(ticketKeyFile.c_str(), "rb");
        if (fk) {
          size_t n = fread(s_ticketKey, 1, sizeof(s_ticketKey), fk);
          fclose(fk);
          if (n == sizeof(s_ticketKey)) {
            s_ticketKeyLen = n;
            BOOST_LOG(info) << "[VIPLE-MPQUIC] Ticket key loaded: " << ticketKeyFile;
          } else {
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] Ticket key size mismatch ("
                               << n << " bytes); regenerating";
          }
        }
      }
      if (s_ticketKeyLen == 0) {
        if (RAND_bytes(s_ticketKey, sizeof(s_ticketKey)) == 1) {
          s_ticketKeyLen = sizeof(s_ticketKey);
          FILE *fw = fopen(ticketKeyFile.c_str(), "wb");
          if (fw) {
            fwrite(s_ticketKey, 1, sizeof(s_ticketKey), fw);
            fclose(fw);
            // §Q-KEY-PERMS：ticket 加密金鑰同樣只給擁有者讀寫
            std::error_code permErr;
            std::filesystem::permissions(ticketKeyFile, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                         std::filesystem::perm_options::replace, permErr);
            BOOST_LOG(info) << "[VIPLE-MPQUIC] Ticket key generated: " << ticketKeyFile;
          } else {
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] Failed to write " << ticketKeyFile
                               << " — 0-RTT will not survive restart";
          }
        } else {
          BOOST_LOG(warning) << "[VIPLE-MPQUIC] RAND_bytes failed; "
                             << "falling back to picoquic-internal random key";
        }
      }
    }

    uint64_t currentTime = picoquic_current_time();

    // CRITICAL: pass NULL cert/key to picoquic_create().
    // picotls-openssl's set_private_key_from_file (the global provider)
    // silently fails ALL signing under MinGW/UCRT64 + OpenSSL 3.x — both
    // RSA and ECDSA produce ACK-only Initial packets, handshake never
    // completes.  By passing NULL, we skip the broken provider path entirely.
    // Cert + key are loaded manually below via picotls core + minicrypto.
    _quic = picoquic_create(
        128,                       // max_nb_connections
        nullptr,                   // cert — loaded manually below
        nullptr,                   // key  — loaded manually below
        nullptr,                   // cert_root
        "viplestream",             // default ALPN
        QuicListener::picoquicCallback,
        this,
        nullptr, nullptr, nullptr, // cnx_id_cb, reset_seed
        currentTime,
        nullptr,                   // simulated_time
        nullptr,                   // ticket_file_name (server doesn't load)
        s_ticketKeyLen > 0 ? s_ticketKey : nullptr,
        s_ticketKeyLen);           // ticket_encryption_key (§5f persistent)

    if (!_quic) {
      BOOST_LOG(error) << "[VIPLE-MPQUIC] Failed to create QUIC server context";
      return false;
    }

    // ── Manually load cert + key via picotls core + minicrypto ──
    // This is the heart of the MinGW/OpenSSL 3.x signing workaround.
    // picoquic_create(NULL, NULL) created the ptls_context but left
    // certificates and sign_certificate empty. We populate them here
    // using APIs that bypass the broken picotls-openssl provider:
    //
    //   ptls_load_certificates()           — picotls core (PEM→DER, no provider)
    //   ptls_minicrypto_load_private_key() — minicrypto native ECDSA P-256 signing
    //
    // OpenSSL cipher suites + key exchange remain active for AES-GCM
    // performance — only the signing path is rerouted through minicrypto.
    {
      auto *tlsCtx = reinterpret_cast<ptls_context_t *>(_quic->tls_master_ctx);
      int certRet = ptls_load_certificates(tlsCtx, ecCert.c_str());
      if (certRet != 0) {
        BOOST_LOG(error) << "[VIPLE-MPQUIC] ptls_load_certificates failed: " << certRet;
        picoquic_free(_quic);
        _quic = nullptr;
        return false;
      }
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Loaded " << tlsCtx->certificates.count
                      << " cert(s) via picotls core";

      int keyRet = ptls_minicrypto_load_private_key(tlsCtx, ecKey.c_str());
      if (keyRet != 0) {
        BOOST_LOG(error) << "[VIPLE-MPQUIC] ptls_minicrypto_load_private_key failed: "
                         << keyRet << " (is the key ECDSA P-256 PEM?)";
        picoquic_free(_quic);
        _quic = nullptr;
        return false;
      }
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Private key loaded via minicrypto "
                      << "(bypasses broken picotls-openssl signing)";

      // 簡要確認 sign_certificate 已就位
      if (!tlsCtx->sign_certificate || !tlsCtx->sign_certificate->cb) {
        BOOST_LOG(error) << "[VIPLE-MPQUIC] sign_certificate is NULL after "
                         << "key load — handshake will fail!";
      }

      // §K.4 修正 EVP_PKEY_free crash：
      // picoquic 的 OpenSSL provider 在初始化時註冊了全域 dispose
      // 函式 (picoquic_openssl_dispose_sign_certificate)。該函式
      // 假設 sign_certificate 是 ptls_openssl_sign_certificate_t，
      // 會從特定 offset 取出 EVP_PKEY* 呼叫 EVP_PKEY_free。
      // 但我們用 minicrypto 載入金鑰，sign_certificate 結構完全
      // 不同 → cast 後取到垃圾指標 → ACCESS_VIOLATION。
      // 修正：清除全域 dispose 指標，讓 picoquic_master_tlscontext_free
      // 只做 free(ctx->sign_certificate) 而不呼叫 OpenSSL cleanup。
      // minicrypto 的 sign_certificate 沒有需要特別 dispose 的
      // 內部資源（picoquic_clear_minicrypto 是空函式）。
      picoquic_dispose_sign_certificate_fn = nullptr;
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Cleared OpenSSL dispose_sign_certificate_fn "
                      << "(minicrypto key doesn't need OpenSSL cleanup)";
    }

    // CRITICAL: picoquic_create(NULL, NULL) marks the context as client-only
    // (enforce_client_only=1) because "no cert = client".  Now that we've
    // manually loaded cert + key above, clear the flag so the server
    // accepts incoming Initial packets instead of replying SERVER_BUSY.
    picoquic_enforce_client_only(_quic, 0);

    // Enable DATAGRAM by advertising a non-zero max_datagram_frame_size
    // transport parameter (picoquic has no separate "enable datagram"
    // option — it's purely TP-driven). Multipath enabled globally.
    picoquic_set_default_tp_value(_quic,
        picoquic_tp_max_datagram_frame_size, 65535);
    picoquic_set_default_multipath_option(_quic, 1);
    // §HOTSPOT-FLAT：預設的 initial_max_path_id 是 2（client 最多開 3 個 path ID）。頭盔在家時 wlan0 一條、Tailscale 介面
    // 兩條就用完，熱點那條被擋（client 端 PATH_ID_BLOCKED）。提高到 4；下面的路徑統計陣列是 8 格。
    // 這個值和 client 的 QUIC_INITIAL_MAX_PATH_ID（QuicTransport.c，§Q-PATH-BUDGET）必須相同
    picoquic_set_default_tp_value(_quic, picoquic_tp_initial_max_path_id, 4);

    // §M.2 (2026-06-16) — 設定 QUIC idle timeout。未設定時 picoquic 預設
    // 無 idle timeout，client 異常斷線後 server 端 QUIC session 可存活
    // 30-120+ 秒（等 retx 全超時），配合 §Q-SERVER-GRACE 會無限延長 ping
    // timeout → session 不會被 stop → idle watchdog 永遠 refresh → server
    // 永遠 BUSY。30 秒對正常串流無影響（持續有 video datagram 流量），
    // 只有 client 完全消失時才觸發。
    picoquic_set_default_idle_timeout(_quic, 30000);  // 30s in ms

    // §Q-MP-FIX 2026-05-24: 必須啟用 path callbacks，否則
    // path_available / path_suspended / path_deleted 不會觸發。
    picoquic_enable_path_callbacks_default(_quic, 1);

    // §K.7 修正：開啟 PMTU 探測 (basic, opportunistic) 並提高 max MTU
    // 上限至 1500，讓 picoquic 在 LAN 環境下探測到完整 Ethernet MTU。
    // 注意：required policy 在某些情況會破壞 video thread 啟動時序，
    // 改用 basic + mtu_max 讓 picoquic 在正常流量下自動探測。
    picoquic_set_default_pmtud_policy(_quic, picoquic_pmtud_basic);
    picoquic_set_mtu_max(_quic, 1500);
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.7 PMTU policy=basic, mtu_max=1500";

    // Apply configured congestion control algorithm (BBR default)
    switch (config::stream.mpquic_congestion) {
      case 0:
        picoquic_set_default_congestion_algorithm(_quic, picoquic_newreno_algorithm);
        BOOST_LOG(info) << "[VIPLE-MPQUIC] Congestion: NewReno";
        break;
      case 2:
        picoquic_set_default_congestion_algorithm(_quic, picoquic_cubic_algorithm);
        BOOST_LOG(info) << "[VIPLE-MPQUIC] Congestion: Cubic";
        break;
      default:
        picoquic_set_default_congestion_algorithm(_quic, picoquic_bbr_algorithm);
        BOOST_LOG(info) << "[VIPLE-MPQUIC] Congestion: BBR";
        break;
    }

    // §Q-PUNCH：打洞查 host 對外位址用的 STUN 伺服器（現有設定，同 stun.cpp 的解析）。
    // 查 DNS 可能要好幾秒，也可能開機時還沒有網路：放背景查，沒查到就每 30 秒再試，服務啟動不等它。
    // 執行緒只碰自己那份共用狀態，停止時設旗標就好，不必等它。
    {
      std::string stunHost = config::stream.stun_server;
      std::uint16_t stunPort = 19302;
      if (stunHost.empty()) {
        stunHost = "stun.l.google.com";
      } else {
        const auto colon = stunHost.rfind(':');
        if (colon != std::string::npos) {
          try {
            const int parsedPort = std::stoi(stunHost.substr(colon + 1));
            if (parsedPort > 0 && parsedPort <= 65535) {
              stunPort = static_cast<std::uint16_t>(parsedPort);
              stunHost = stunHost.substr(0, colon);
            }
          } catch (...) {
          }
        }
      }
      _punchStun = std::make_shared<PunchStunServer>();
      std::thread([state = _punchStun, stunHost, port = std::to_string(stunPort)]() {
        while (!state->stop.load()) {
          struct addrinfo hints = {};
          hints.ai_family = AF_INET;
          hints.ai_socktype = SOCK_DGRAM;
          struct addrinfo *res = nullptr;
          if (getaddrinfo(stunHost.c_str(), port.c_str(), &hints, &res) == 0 && res != nullptr) {
            std::memcpy(&state->addr, res->ai_addr, sizeof(state->addr));
            state->valid.store(true, std::memory_order_release);
            freeaddrinfo(res);
            return;
          }
          for (int i = 0; i < 30 && !state->stop.load(); i++) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
          }
        }
      }).detach();
    }

    _port = port;
    _bindState.store(0);
    _running.store(true);
    _ioThread = std::thread(&QuicListener::ioLoop, this);

    // Start periodic stats logging (every 30s)
    _statsRunning.store(true);
    _statsThread = std::thread(&QuicListener::statsLoop, this);

    // §REVIEW-1103：等 IO 執行緒回報 socket／bind 結果（正常是毫秒等級；上限 5 秒）
    {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (_bindState.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      // §REVIEW-1215 R020：5 秒後仍為 0（IO 執行緒還沒 bind）也要當失敗，不能把沒 listener 的狀態當成功
      if (_bindState.load() != 1) {
        BOOST_LOG(error) << "[VIPLE-MPQUIC] Listener socket setup failed or timed out on port " << port
                         << " (bindState=" << _bindState.load() << ")";
        stop();
        return false;
      }
    }

    BOOST_LOG(info) << "[VIPLE-MPQUIC] Server listening on port " << port;
    return true;
  }

  void QuicListener::stop() {
    if (!_running.load())
      return;

    _running.store(false);
    if (_punchStun) {
      _punchStun->stop.store(true);
    }
    {
      std::lock_guard<std::mutex> lock(_statsMutex);
      _statsRunning.store(false);
    }
    _statsCv.notify_all();
    // §PERF-R3（2026-11-26）：IO 執行緒在沒有 session 時一次最多睡 50 ms，叫醒它馬上看到 _running＝false（關閉時間與原本相同）
    wake();

    if (_ioThread.joinable())
      _ioThread.join();
    if (_statsThread.joinable())
      _statsThread.join();

    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      // §Q-CNX-ATOMIC-FIX (review batch 2)：listener 停止時明確標記所有
      // session 不可用，外部仍持有 shared_ptr 的執行緒（stream.cpp 的
      // quicVideoSession 等）不再往 _pendingQueue 入隊。ioThread 已
      // join，此處等效於 IO 執行緒，可安全清 _cnx（picoquic_free 在
      // 後面才執行）。
      for (const auto &e : _sessions.entries()) {
        if (e.session) {
          e.session->_ready.store(false, std::memory_order_release);
          e.session->_cnx = nullptr;
        }
      }
      _sessions.clear();
      // §T55：getSession() 移出登記、還沒等到 IO 迴圈清 _cnx 的舊候選（join 後此處等效 IO 執行緒）
      for (const auto &session : _evictedSessions) {
        if (session) {
          session->_ready.store(false, std::memory_order_release);
          session->_cnx = nullptr;
        }
      }
      _evictedSessions.clear();
      // §Q-SESSION-TOKEN：待驗證的連線同樣不再使用（cnx 隨 picoquic_free 一起釋放）
      for (auto &[cnx, p] : _pendingProof) {
        if (p.session) {
          p.session->_ready.store(false, std::memory_order_release);
          p.session->_cnx = nullptr;
        }
      }
      _pendingProof.clear();
    }

    if (_quic) {
      picoquic_free(_quic);
      _quic = nullptr;
    }

    BOOST_LOG(info) << "[VIPLE-MPQUIC] Server stopped";
  }

  // §K.5 helper: 正規化地址字串 — 去掉 IPv6-mapped-IPv4 前綴
  // 讓 "::ffff:192.168.1.5" 和 "192.168.1.5" 可以比對
  static std::string normalizeAddrStr(const std::string &addr) {
    static const std::string v4mapped = "::ffff:";
    if (addr.size() > v4mapped.size() &&
        addr.compare(0, v4mapped.size(), v4mapped) == 0) {
      return addr.substr(v4mapped.size());
    }
    return addr;
  }

  // §Q-SESSION-TOKEN：連線對端 IP 的字串（raw）與 _sessions 用的 key；拿不到對端位址時兩個都是空字串
  static void cnxPeerKey(picoquic_cnx_t *cnx, std::string &key, std::string &raw) {
    key.clear();
    raw.clear();
    // picoquic_get_peer_addr writes a sockaddr* through the out-pointer — it does NOT memcpy into a storage buffer.
    struct sockaddr *peerAddrPtr = nullptr;
    picoquic_get_peer_addr(cnx, &peerAddrPtr);
    if (!peerAddrPtr) {
      return;
    }
    char addrStr[INET6_ADDRSTRLEN] = {};
    if (peerAddrPtr->sa_family == AF_INET) {
      inet_ntop(AF_INET,
                &reinterpret_cast<struct sockaddr_in *>(peerAddrPtr)->sin_addr,
                addrStr, sizeof(addrStr));
    } else if (peerAddrPtr->sa_family == AF_INET6) {
      inet_ntop(AF_INET6,
                &reinterpret_cast<struct sockaddr_in6 *>(peerAddrPtr)->sin6_addr,
                addrStr, sizeof(addrStr));
    } else {
      return;
    }
    raw = addrStr;
    key = normalizeAddrStr(raw);
  }

  void QuicListener::expectSessionProof(const void *owner,
                                        const boost::asio::ip::address &rtspAddr,
                                        const quic_session_proof::proof_t &proof,
                                        bool cert_bound) {
    const auto key = normalizeAddrStr(rtspAddr.to_string());
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      _proofExpect.push_back({owner, key, proof, cert_bound});
    }
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: session negotiated a QUIC session proof (peer=" << key
                    << (cert_bound ? ", certificate-bound" : "")
                    << "); QUIC connections from this address must present it";
  }

  void QuicListener::dropSessionProof(const void *owner) {
    std::vector<decltype(_sessions)::entry_t> removed;
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      _proofExpect.erase(std::remove_if(_proofExpect.begin(), _proofExpect.end(),
                                        [owner](const ProofExpect &e) { return e.owner == owner; }),
                         _proofExpect.end());
      // §Q-SESSION-TOKEN（SV-R020）：owner 是 stream.cpp 的閘門指標，場次結束後不可留下以它為 key 的登記
      removed = _sessions.remove_proof_owner(owner);
      for (const auto &e : removed) {
        if (e.session) {
          e.session->_ready.store(false, std::memory_order_release);
        }
      }
    }
    for (const auto &e : removed) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: removed the proof-bound QUIC connection of the ended session (peer="
                      << e.ip << ")";
    }
  }

  void QuicListener::storeLegacySessionLocked(const std::string &key, const std::string &raw,
                                              const std::shared_ptr<QuicSession> &session) {
    // §Q-CNX-ATOMIC-FIX (review batch 2)：IO 執行緒標記 ready；sender 執行緒（video/audio/stats）由此判定，不再
    // dereference _cnx。§Q-SESSION-TOKEN：要求證明的連線到驗證通過這一刻才標記（之前沒有人送得出去）
    session->_readySinceUs.store(picoquic_current_time(), std::memory_order_release);
    session->_ready.store(true, std::memory_order_release);
    BOOST_LOG(info) << "[VIPLE-MPQUIC] Session stored: key=\""
                    << key << "\" (raw=\"" << raw << "\")";
    // §Q-SESSION-TOKEN（SV-R020／§T55）：同一 IP 不再互相覆蓋——兩條都留著，查詢時才依場次數決定：
    // 同一 IP 有兩個以上沒有協商證明的串流場次才不猜（退回 UDP）；零或一個時選最後登記（最新）的這條。
    // 已驗證的連線走 storeProofSessionLocked，以場次識別當 key。
    const std::size_t candidates = key.empty() ? 0 : _sessions.count_legacy_ip(key);
    _sessions.add_legacy(session->_cnx, key, session);
    if (candidates > 0) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: peer=" << key << " now has " << (candidates + 1)
                      << " legacy (unverified) QUIC connections - newest is used unless 2+ unproven sessions share "
                         "the address";
    }
  }

  void QuicListener::storeProofSessionLocked(const void *owner, const std::string &key, const std::string &raw,
                                             const std::shared_ptr<QuicSession> &session) {
    if (!owner) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: verified connection has no matching session (peer="
                         << key << ")";
      session->_readySinceUs.store(picoquic_current_time(), std::memory_order_release);
      session->_ready.store(true, std::memory_order_release);
      return;
    }
    session->_readySinceUs.store(picoquic_current_time(), std::memory_order_release);
    session->_ready.store(true, std::memory_order_release);
    // §Q-SESSION-TOKEN（SV-R020）：以證明認出的場次當 key。同一場次重連（新 cnx）才取代舊的，
    // 取代前先標記舊 session 不可用（IO 執行緒上安全），避免 callback_close 找不到它而殘留 ready。
    auto replaced = _sessions.bind_proof(session->_cnx, owner, key, session);
    for (auto &old : replaced) {
      if (old && old != session) {
        old->_ready.store(false, std::memory_order_release);
        old->_cnx = nullptr;
      }
    }
    BOOST_LOG(info) << "[VIPLE-MPQUIC] Session stored: proof-bound peer=\""
                    << key << "\" (raw=\"" << raw << "\")";
  }

  void QuicListener::onControlStream(picoquic_cnx_t *cnx, const uint8_t *bytes, size_t length) {
    namespace qsp = quic_session_proof;
    std::shared_ptr<QuicSession> promoted;  // 驗證通過、要通知 stream.cpp 的連線
    std::shared_ptr<QuicSession> retryNotify;  // §T55：移出舊 client 候選後，提醒同 IP 剩下的候選再試一次
    std::shared_ptr<QuicSession> feedTarget;  // 剩下的位元組交給 feedControlStream
    std::vector<uint8_t> rest;
    bool closeCnx = false;
    bool certBoundLog = false;
    const char *outcome = nullptr;
    std::string key;
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      std::shared_ptr<QuicSession> session;
      auto pit = _pendingProof.find(cnx);
      const bool pending = pit != _pendingProof.end();
      if (pending) {
        session = pit->second.session;
        key = pit->second.key;
      } else {
        for (const auto &e : _sessions.entries()) {
          if (e.session && e.session->_cnx == cnx) {
            session = e.session;
            key = e.ip;
            break;
          }
        }
      }
      if (!session) {
        return;
      }
      if (session->_proofDone) {
        feedTarget = session;
        rest.assign(bytes, bytes + length);
      } else {
        auto &buf = session->_proofBuf;
        buf.insert(buf.end(), bytes, bytes + length);
        const auto r = qsp::parse_prefix(buf.data(), buf.size());
        if (r.kind == qsp::prefix_e::need_more) {
          return;  // stream 被切段：等下一段
        }
        session->_proofDone = true;
        if (r.kind == qsp::prefix_e::no_proof) {
          if (pending) {
            // 這個 IP 有要求證明的場次，連線卻沒送：不是那個場次的 client（或是同 IP 的舊 client）
            outcome = "missing";
            closeCnx = true;
            _pendingProof.erase(pit);
          } else {
            feedTarget = session;  // 舊 client：原樣交給控制訊息解析
            rest = std::move(buf);
          }
        } else {
          std::vector<qsp::proof_t> expected;
          expected.reserve(_proofExpect.size());
          for (const auto &e : _proofExpect) {
            expected.push_back(e.proof);
          }
          const auto match = qsp::verify_match(r.proof, expected);
          if (match.verdict == qsp::verdict_e::verified) {
            // §Q-SESSION-TOKEN（SV-R020）：綁到證明認出的那個場次（owner），不再靠來源 IP
            const auto &expect = _proofExpect[match.index];
            const void *owner = expect.owner;
            certBoundLog = expect.cert_bound;
            outcome = pending ? "verified" : "verified-late";
            session->_proofVerified.store(true, std::memory_order_release);
            feedTarget = session;
            rest.assign(buf.begin() + (std::ptrdiff_t) r.consumed, buf.end());
            if (pending) {
              const std::string raw = pit->second.raw;
              _pendingProof.erase(pit);
              storeProofSessionLocked(owner, key, raw, session);
            } else {
              // 已照舊登記的連線補送了相符證明：從 IP 候選改成綁場次
              auto replaced = _sessions.bind_proof(cnx, owner, key, session);
              for (auto &old : replaced) {
                if (old && old != session) {
                  old->_ready.store(false, std::memory_order_release);
                  old->_cnx = nullptr;
                }
              }
            }
            // 照舊登記過的（verified-late）也再通知一次：要求證明的場次在驗證前查不到它（quic_session_for），
            // 現在才裝得上 recv handler（重複通知是 no-op）
            promoted = session;
          } else {
            outcome = "mismatch";
            closeCnx = true;
            if (pending) {
              _pendingProof.erase(pit);
            } else {
              // 已照舊登記的連線（QUIC 來源跟 RTSP 位址不同）送了對不上的證明：撤下來、關掉
              auto removed = _sessions.remove_session(session);
              if (!removed.empty() && !removed.front().proof_bound && !removed.front().ip.empty()) {
                // §T55：少了一條同 IP 候選，提醒剩下最新的候選再查一次（stream.cpp 依場次數決定要不要接）
                _sessions.latest_legacy(removed.front().ip, retryNotify);
              }
              session->_ready.store(false, std::memory_order_release);
              session->_cnx = nullptr;
            }
          }
        }
        buf.clear();
        buf.shrink_to_fit();
      }
    }

    // 不印證明本身
    if (outcome != nullptr) {
      if (std::strcmp(outcome, "verified") == 0) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: verified (peer=" << key
                        << (certBoundLog ? ", certificate-bound" : "")
                        << "); QUIC connection bound to its RTSP session";
      } else if (std::strcmp(outcome, "verified-late") == 0) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: verified (peer=" << key
                        << (certBoundLog ? ", certificate-bound" : "")
                        << ", QUIC address differs from the RTSP address; bound to its RTSP session)";
      } else if (std::strcmp(outcome, "missing") == 0) {
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: no session proof from peer=" << key
                           << " although a session on this address negotiated one - closing the QUIC connection";
      } else {
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: session proof mismatch from peer=" << key
                           << " - closing the QUIC connection";
      }
    }
    if (closeCnx) {
      picoquic_close(cnx, qsp::kCloseErrorCode);
      if (retryNotify && _sessionCallback) {
        _sessionCallback(retryNotify);
      }
      return;
    }
    // 先讓 stream.cpp 裝好 recv handler，再交出後面的控制訊息
    if (promoted && _sessionCallback) {
      _sessionCallback(promoted);
    }
    if (feedTarget && !rest.empty()) {
      feedTarget->feedControlStream(rest.data(), rest.size());
    }
  }

  void QuicListener::expirePendingProofs(uint64_t nowUs) {
    std::vector<std::pair<picoquic_cnx_t *, std::string>> expired;
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      for (auto it = _pendingProof.begin(); it != _pendingProof.end();) {
        if (quic_session_proof::pending_expired(nowUs, it->second.readyUs)) {
          expired.emplace_back(it->first, it->second.key);
          it = _pendingProof.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto &[cnx, key] : expired) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: no session proof from peer=" << key << " within "
                         << (quic_session_proof::kPendingTimeoutUs / 1000000)
                         << " s (client did not send one) - closing the QUIC connection";
      picoquic_close(cnx, quic_session_proof::kCloseErrorCode);
    }
  }

  // ── §Q-PUNCH ──────────────────────────────────────────────
  // 全部只在 IO 執行緒執行：REQ 在 picoquic callback 裡進來，只做判斷與入列（不等待、不做 DNS）；
  // STUN 查詢的等待／重送、探測封包的節拍都在 ioLoop 每輪的 servicePunchJobs 裡推進。

  bool QuicListener::sendPunchRsp(const PunchJob &job) {
    if (!job.session) {
      return false;
    }
    std::array<std::uint8_t, quic_punch_policy::kMsgLen> buf{};
    const int len = quic_punch_policy::encode_msg(quic_punch_policy::kMsgRsp, job.nonce,
                                                  _punchExtIpHost, _punchExtPortHost, buf);
    if (len < 0) {
      return false;
    }
    return job.session->sendDatagram(FLOW_PUNCH, buf.data(), static_cast<std::size_t>(len));
  }

  bool QuicListener::startPunchStunQuery(std::uint64_t nowUs, std::intptr_t sock) {
    if (sock < 0 || !(_punchStun && _punchStun->valid.load(std::memory_order_acquire))) {
      return false;
    }
    if (RAND_bytes(_punchStunTxn.data(), static_cast<int>(_punchStunTxn.size())) != 1) {
      std::random_device rd;
      for (auto &b : _punchStunTxn) {
        b = static_cast<std::uint8_t>(rd());
      }
    }
    std::array<std::uint8_t, 20> req{};
    const int reqLen = quic_punch_policy::build_stun_request(_punchStunTxn, req);
    if (reqLen < 0) {
      return false;
    }
    struct sockaddr_storage dest{};
    const int destLen = punchMappedDest(ntohl(_punchStun->addr.sin_addr.s_addr),
                                        ntohs(_punchStun->addr.sin_port), dest);
    const int sent = ::sendto(static_cast<SOCKET>(sock), reinterpret_cast<const char *>(req.data()),
                              reqLen, 0, reinterpret_cast<struct sockaddr *>(&dest), destLen);
    if (sent < 0) {
      return false;
    }
    _punchStunPending = true;
    _punchStunSentUs = nowUs;
    _punchStunResends = 0;
    return true;
  }

  void QuicListener::completePunchJobsWithExt(std::uint64_t nowUs) {
    for (auto &job : _punchJobs) {
      if (!job.active || !job.waitingExt) {
        continue;
      }
      if (!job.session || !job.session->isReady()) {
        job.active = false;
        continue;
      }
      if (sendPunchRsp(job)) {
        job.waitingExt = false;
        job.rspSent = true;
        job.nextProbeUs = nowUs;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PUNCH: response sent"
                        << " (elapsed="
                        << (nowUs >= job.startedUs ? (nowUs - job.startedUs) / 1000 : 0)
                        << " ms)";
      } else {
        job.active = false;
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: failed (rsp_send_failed)";
      }
    }
  }

  void QuicListener::failWaitingPunchJobs(const char *reason, std::uint64_t /*nowUs*/) {
    int failed = 0;
    for (auto &job : _punchJobs) {
      if (job.active && job.waitingExt) {
        job.active = false;
        failed++;
      }
    }
    if (failed > 0) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: failed (" << reason << ")";
    }
  }

  // 在收包迴圈攔 STUN 回應：前兩個 bit 是 00 且 cookie 正確才進來（QUIC 封包 fixed bit 是 1，不會混淆），
  // 交易編號還要跟送出的查詢比對（比對不上就丟掉，不丟給 picoquic）。
  bool QuicListener::handlePunchStunPacket(const std::uint8_t *data, std::size_t len,
                                           std::uint64_t nowUs, std::intptr_t /*sock*/) {
    const std::span<const std::uint8_t> packet(data, len);
    if (!quic_punch_policy::stun_candidate(packet)) {
      return false;
    }
    if (len < 20 || !_punchStunPending ||
        std::memcmp(data + 8, _punchStunTxn.data(), _punchStunTxn.size()) != 0) {
      return true;  // 不是我們這次查詢的回應：吞掉，不進 picoquic
    }
    quic_punch_policy::mapped_t mapped;
    const auto status = quic_punch_policy::parse_stun_response(packet, _punchStunTxn, mapped);
    _punchStunPending = false;
    if (status != quic_punch_policy::stun_status_e::ok) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: failed (stun_parse_failed)";
      failWaitingPunchJobs("stun_parse_failed", nowUs);
      return true;
    }
    _punchExtIpHost = mapped.ipv4HostOrder;
    _punchExtPortHost = mapped.portHostOrder;
    _punchExtAtUs = nowUs;
    _punchExtValid = true;
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PUNCH: host mapped address learned";
    completePunchJobsWithExt(nowUs);
    return true;
  }

  // client 的打洞探測封包（原始 UDP、格式不像 QUIC）：找到對應的工作就回一包帶 nonce 的 ACK。
  // 探測的工作之後仍照表送滿（client 收到探測或 ACK 都算通，ACK 丟了還有探測）。
  bool QuicListener::handlePunchProbePacket(const std::uint8_t *data, std::size_t len,
                                            const struct sockaddr_storage &peer, std::intptr_t sock) {
    quic_punch_policy::probe_t probe;
    if (!quic_punch_policy::decode_probe(std::span<const std::uint8_t>(data, len), probe)) {
      return true;  // 外形像探測就吞掉，不丟給 picoquic
    }
    if (probe.kind != quic_punch_policy::kProbeClient || sock < 0) {
      return true;
    }
    PunchJob *job = nullptr;
    for (auto &candidate : _punchJobs) {
      if (candidate.active && candidate.nonce == probe.nonce) {
        job = &candidate;
        break;
      }
    }
    if (job == nullptr) {
      return true;
    }
    std::array<std::uint8_t, quic_punch_policy::kProbeLen> ack{};
    const int ackLen = quic_punch_policy::encode_probe(quic_punch_policy::kProbeAck, probe.nonce,
                                                       probe.seq, ack);
    if (ackLen >= 0) {
      const int destLen = peer.ss_family == AF_INET6 ? static_cast<int>(sizeof(struct sockaddr_in6))
                          : peer.ss_family == AF_INET ? static_cast<int>(sizeof(struct sockaddr_in))
                                                      : 0;
      if (destLen > 0) {
        ::sendto(static_cast<SOCKET>(sock), reinterpret_cast<const char *>(ack.data()), ackLen, 0,
                 reinterpret_cast<const struct sockaddr *>(&peer), destLen);
      }
    }
    if (!job->ackLogged) {
      job->ackLogged = true;
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PUNCH: client probe seen, ack sent";
    }
    return true;
  }

  // 每輪 ioLoop 推進一次：STUN 查詢逾時重送一次、探測封包每 100ms 一個共 20 個。都不等待。
  void QuicListener::servicePunchJobs(std::uint64_t nowUs, std::intptr_t sock) {
    if (sock < 0) {
      return;
    }
    namespace qpp = quic_punch_policy;
    if (_punchStunPending && nowUs >= _punchStunSentUs &&
        nowUs - _punchStunSentUs >= static_cast<std::uint64_t>(qpp::kStunWaitMs) * 1000ULL) {
      if (_punchStunResends < 1 && _punchStun && _punchStun->valid.load(std::memory_order_acquire)) {
        std::array<std::uint8_t, 20> req{};
        const int reqLen = qpp::build_stun_request(_punchStunTxn, req);
        struct sockaddr_storage dest{};
        const int destLen = punchMappedDest(ntohl(_punchStun->addr.sin_addr.s_addr),
                                            ntohs(_punchStun->addr.sin_port), dest);
        if (reqLen >= 0) {
          (void) ::sendto(static_cast<SOCKET>(sock), reinterpret_cast<const char *>(req.data()), reqLen, 0,
                          reinterpret_cast<struct sockaddr *>(&dest), destLen);
        }
        _punchStunResends++;  // 這一次重送機會用掉（送失敗也一樣，下一個節拍就逾時收尾）
        _punchStunSentUs = nowUs;
      } else {
        _punchStunPending = false;
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: failed (stun_timeout)";
        failWaitingPunchJobs("stun_timeout", nowUs);
      }
    }
    for (auto &job : _punchJobs) {
      if (!job.active || job.waitingExt) {
        continue;
      }
      if (!job.session || !job.session->isReady()) {
        job.active = false;
        continue;
      }
      if (job.probesSent >= qpp::kHostProbeCount) {
        job.active = false;
        continue;
      }
      if (nowUs < job.nextProbeUs) {
        continue;
      }
      std::array<std::uint8_t, qpp::kProbeLen> probe{};
      const int probeLen = qpp::encode_probe(qpp::kProbeHost, job.nonce,
                                             static_cast<std::uint16_t>(job.probesSent), probe);
      if (probeLen >= 0) {
        struct sockaddr_storage dest{};
        const int destLen = punchMappedDest(job.clientIpv4Host, job.clientPortHost, dest);
        ::sendto(static_cast<SOCKET>(sock), reinterpret_cast<const char *>(probe.data()), probeLen, 0,
                 reinterpret_cast<struct sockaddr *>(&dest), destLen);
      }
      job.probesSent++;
      job.nextProbeUs = nowUs + qpp::kProbeIntervalUs;
      if (job.probesSent >= qpp::kHostProbeCount) {
        job.active = false;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PUNCH: host probes sent"
                        << " (elapsed="
                        << (nowUs >= job.startedUs ? (nowUs - job.startedUs) / 1000 : 0)
                        << " ms)";
      }
    }
  }

  bool QuicListener::punchWorkPending() const {
    if (_punchStunPending) {
      return true;
    }
    for (const auto &job : _punchJobs) {
      if (job.active) {
        return true;
      }
    }
    return false;
  }

  // 收到 PUNCH_REQ：只接受場次登記表裡、已驗證且協商了打洞的連線；目的位址要公網單播；
  // 每場限流（重送同一次不佔額度）。不印任何位址。回應與探測都由 IO 執行緒的節拍送出。
  void QuicListener::handlePunchReq(picoquic_cnx_t *cnx, const std::uint8_t *payload, std::size_t len) {
    namespace qpp = quic_punch_policy;
    qpp::msg_t msg;
    if (!qpp::decode_msg(std::span<const std::uint8_t>(payload, len), msg) ||
        msg.type != qpp::kMsgReq) {
      return;
    }
    const std::uint64_t nowUs = picoquic_current_time();
    if (!qpp::is_public_unicast_ipv4(msg.ipv4HostOrder)) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: rejected request to a non-public address";
      return;
    }
    std::shared_ptr<QuicSession> session;
    bool inSessions = false;
    bool proofBound = false;
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      for (const auto &entry : _sessions.entries()) {
        if (entry.cnx == cnx) {
          inSessions = true;
          proofBound = entry.proof_bound;
          session = entry.session;
          break;
        }
      }
    }
    if (!qpp::host_may_serve(inSessions, proofBound,
                             session && session->proofVerified(),
                             session && session->punchMode(),
                             session && session->isReady())) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: rejected request from an unverified "
                            "or non-punch session";
      return;
    }
    const auto admitted = session->_punchLimiter.admit(nowUs, msg.nonce, msg.ipv4HostOrder,
                                                       msg.portHostOrder);
    if (admitted == qpp::admit_e::reject_window || admitted == qpp::admit_e::reject_total) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: rejected request (rate limited)";
      return;
    }
    // 同一次交換的重送：等位址中就繼續等；已回過就重回一次（第一次的 RSP 可能掉了）
    for (auto &job : _punchJobs) {
      if (job.active && job.session == session && job.nonce == msg.nonce &&
          job.clientIpv4Host == msg.ipv4HostOrder && job.clientPortHost == msg.portHostOrder) {
        if (job.rspSent) {
          (void) sendPunchRsp(job);
        }
        return;
      }
    }
    if (admitted == qpp::admit_e::retry) {
      return;  // 那一次已經做完：重送不可以再開一輪，否則不佔額度就能一直送探測
    }
    PunchJob *job = nullptr;
    for (auto &candidate : _punchJobs) {
      if (!candidate.active) {
        job = &candidate;
        break;
      }
    }
    if (job == nullptr) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: rejected request (busy)";
      return;
    }
    *job = PunchJob{};
    job->active = true;
    job->session = session;
    job->nonce = msg.nonce;
    job->clientIpv4Host = msg.ipv4HostOrder;
    job->clientPortHost = msg.portHostOrder;
    job->startedUs = nowUs;
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PUNCH: request accepted";
    if (qpp::ext_cache_fresh(_punchExtAtUs, nowUs, _punchExtValid)) {
      if (sendPunchRsp(*job)) {
        job->rspSent = true;
        job->nextProbeUs = nowUs;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-PUNCH: response sent (elapsed=0 ms)";
      } else {
        job->active = false;
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-PUNCH: failed (rsp_send_failed)";
      }
      return;
    }
    job->waitingExt = true;
    if (!_punchStunPending &&
        !startPunchStunQuery(nowUs, _listenSockForPunch)) {
      failWaitingPunchJobs("stun_unavailable", nowUs);
    }
  }

  std::shared_ptr<QuicSession> QuicListener::getSession(
      const boost::asio::ip::address &clientAddr,
      std::size_t unprovenSessionsOnIp) {
    const auto key = normalizeAddrStr(clientAddr.to_string());
    std::shared_ptr<QuicSession> result;
    std::vector<decltype(_sessions)::entry_t> evicted;
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      // §Q-SESSION-TOKEN（SV-R020／§T55）：舊 client 才依 IP 查；同一 IP 有兩個以上「沒有協商證明」的
      // 串流場次才不猜（記 log、退回 UDP）；零或一個時選最後登記（最新）的那條。
      const auto lookup = _sessions.lookup_legacy(key, unprovenSessionsOnIp);
      if (lookup.kind == decltype(_sessions)::legacy_lookup_e::ambiguous) {
        static std::atomic<uint64_t> lastAmbiguousLogUs {0};
        const uint64_t nowUs = picoquic_current_time();
        uint64_t prev = lastAmbiguousLogUs.load(std::memory_order_relaxed);
        if (prev == 0 || (nowUs >= prev && nowUs - prev >= 5'000'000)) {
          if (lastAmbiguousLogUs.compare_exchange_strong(prev, nowUs, std::memory_order_relaxed)) {
            BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: peer=" << key << " has " << lookup.candidates
                               << " legacy (unverified) QUIC connections and " << unprovenSessionsOnIp
                               << " unproven session(s) - not guessing; sessions fall back to UDP";
          }
        }
        return nullptr;
      }
      if (!lookup.found())
        return nullptr;
      // §Q-SESSION-TOKEN（R020）：這個 IP 上有要求證明的場次時，不交出沒驗證過的連線（例如在場次開始前就從同一個 IP
      // 連上、照舊登記的那條）。場次自己協商了證明、但用別的位址查的情況由 stream.cpp 的 quic_session_for 再擋一次
      bool keyHasExpectation = false;
      for (const auto &e : _proofExpect) {
        if (e.key == key) {
          keyHasExpectation = true;
          break;
        }
      }
      if (!quic_session_proof::lookup_visible(false, keyHasExpectation, lookup.session && lookup.session->proofVerified()))
        return nullptr;
      result = lookup.session;
      // §T55：選了最新那條，較舊的候選標成不可用並移出登記（跟 T52 之前覆蓋的做法相同）。
      // _ready 可以在這裡清；_cnx 只能由 IO 執行緒清，排進 _evictedSessions 等 IO 迴圈處理。
      evicted = _sessions.evict_older_legacy(key, lookup.id);
      for (const auto &e : evicted) {
        if (e.session) {
          e.session->_ready.store(false, std::memory_order_release);
          _evictedSessions.push_back(e.session);
        }
      }
    }
    if (!evicted.empty()) {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: peer=" << key
                      << " selected the newest legacy (unverified) QUIC connection and retired " << evicted.size()
                      << " older candidate(s)";
      wake();
    }
    return result;
  }

  std::shared_ptr<QuicSession> QuicListener::getSessionFor(const void *proofOwner) {
    if (!proofOwner) {
      return nullptr;
    }
    std::lock_guard<std::mutex> lock(_sessionMutex);
    std::shared_ptr<QuicSession> session;
    if (!_sessions.find_bound(proofOwner, session) || !session || !session->proofVerified()) {
      return nullptr;
    }
    return session;
  }

  bool QuicListener::retireSession(const std::shared_ptr<QuicSession> &qs) {
    if (!qs) {
      return false;
    }
    std::string key;
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      auto removed = _sessions.remove_session(qs);
      if (!removed.empty()) {
        key = removed.front().ip;
        // 先清 ready：sender 執行緒只讀 _ready，store 之後不再入隊。
        // _cnx 不動（僅限 IO 執行緒），交給 picoquic idle timeout 回收。
        qs->_ready.store(false, std::memory_order_release);
        found = true;
      }
    }
    if (!found) {
      return false;
    }
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §M01-D retired QUIC connection of superseded session (peer="
                    << key << ")";
    return true;
  }

  void QuicListener::setSessionCallback(SessionCallback cb) {
    _sessionCallback = std::move(cb);
  }

  void QuicListener::wake() {
    // §PERF-1113（審查 05 第 4 項）：對喚醒 socket 送一個位元組，IO 執行緒的 select 立刻返回。非阻塞：
    // 它的接收緩衝滿了（已經有一堆喚醒還沒被讀）就送不進去，那也無妨
    std::lock_guard<std::mutex> lock(_wakeMutex);
    if (_wakeSock < 0) {
      return;
    }
    const char one = 1;
    ::send((SOCKET) _wakeSock, &one, 1, 0);
  }

  void QuicListener::ioLoop() {
    uint8_t recvBuf[2048];
    uint8_t sendBuf[2048];

    // Bind dual-stack UDP socket
    struct sockaddr_in6 listenAddr{};
    listenAddr.sin6_family = AF_INET6;
    listenAddr.sin6_port = htons(_port);
    listenAddr.sin6_addr = in6addr_any;

    SOCKET sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
      BOOST_LOG(error) << "[VIPLE-MPQUIC] Failed to create server socket";
      _bindState.store(-1);  // §REVIEW-1103
      return;
    }
#ifndef _WIN32
    // §REVIEW-1215 R020：Linux／macOS 的 FD_SET 是固定 FD_SETSIZE(1024) bits，sock 超過會越界寫入堆疊
    if (sock >= FD_SETSIZE) {
      BOOST_LOG(error) << "[VIPLE-MPQUIC] Server socket fd " << sock << " >= FD_SETSIZE (" << FD_SETSIZE
                       << "); select() cannot be used";
      closesocket(sock);
      _bindState.store(-1);
      return;
    }
#endif

    int v6only = 0;
    setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY,
               (const char *)&v6only, sizeof(v6only));

    // §Q-MP-PKTINFO: 啟用 PKTINFO 讓 WSARecvMsg 回報封包到達的
    // 實際本地地址。沒有這個，addr_to 永遠是 in6addr_any，
    // picoquic 無法區分不同本地介面的 PATH_CHALLENGE，multipath
    // 的 path validation 會完全失敗。
#ifdef __linux__
    if (!quic_linux_sock::enable_pktinfo(sock)) {
      BOOST_LOG(warning) << "[VIPLE-MPQUIC] cannot tell which local address packets arrive on (errno " << errno << "); extra paths will fail";
    }
#else
    {
      int yes = 1;
      setsockopt(sock, IPPROTO_IPV6, IPV6_PKTINFO,
                 (const char *)&yes, sizeof(yes));
      setsockopt(sock, IPPROTO_IP, IP_PKTINFO,
                 (const char *)&yes, sizeof(yes));
    }
#endif

    if (bind(sock, (struct sockaddr *)&listenAddr,
             sizeof(listenAddr)) != 0) {
      BOOST_LOG(error) << "[VIPLE-MPQUIC] Failed to bind server socket on port "
                       << _port;
      closesocket(sock);
      _bindState.store(-1);  // §REVIEW-1103
      return;
    }
    _bindState.store(1);  // §REVIEW-1103
    _listenSockForPunch = static_cast<std::intptr_t>(sock);  // §Q-PUNCH：打洞查詢／探測與 QUIC 共用這條 socket

    // §Q-SOCK-NONBLOCK (ultrareview #6)：所有路徑共用這一個 socket 與一條 IO
    // 執行緒。阻塞的 sendto 碰上卡住的 Wi-Fi 介面（實測一次可卡 10 s，見
    // vr_multilink_logic.h）會讓收、drain、其他健康路徑的送出全部停擺 →
    // client 看到所有路徑同時停滯、failover 失效。改非阻塞：送不出去就丟這
    // 一包（picoquic 會當遺失重傳），不讓一條壞路徑拖住整個 IO 迴圈。
    // 收的那邊本來就先 select 再讀，不受影響。
#ifdef _WIN32
    {
      u_long nonBlocking = 1;
      ioctlsocket(sock, FIONBIO, &nonBlocking);
    }
#else
    {
      int fl = fcntl(sock, F_GETFL, 0);
      if (fl >= 0) {
        fcntl(sock, F_SETFL, fl | O_NONBLOCK);
      }
    }
#endif
    // §Q-SOCK-SNDBUF（2026-11-12，頭盔 2D 串流實測）：改成非阻塞之後沒有把送出緩衝加大，Windows 預設只有 64 KB，
    // 一張大一點的畫面（1440p 的 IDR 約 74 KB，加上 FEC）一口氣送就滿 → 整串封包被丟 → client 等 IDR、畫面停 1 秒以上
    // （四分鐘 16 次）。緩衝加到 4 MB；滿的時候先等一下再丟（見下面送出迴圈）。
    {
      int want = 4 * 1024 * 1024;
      setsockopt(sock, SOL_SOCKET, SO_SNDBUF, (const char *) &want, sizeof(want));
      int got = 0;
      socklen_t gotLen = sizeof(got);
      getsockopt(sock, SOL_SOCKET, SO_SNDBUF, (char *) &got, &gotLen);
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SOCK-SNDBUF: send buffer " << got << " bytes (asked for " << want << ")";
    }
    // §Q-SOCK-RCVBUF（2026-11-20）：接收緩衝原本沒設（Windows 預設 64 KB、Linux 約 208 KB）。這個 socket 收的是所有 client、
    // 所有路徑的 ACK、輸入與回報；IO 執行緒忙著送一張大畫面時收不及，緩衝一滿 ACK 就被 OS 丟掉，picoquic 會當成對方沒收到
    // 而重傳、壓低壅塞視窗。要 2 MB（與 client 的 QuicTransport.c 相同）。
    // 2026-11-20 第三輪審查：Linux 的 getsockopt 回的是核心加倍後的值（實際採用 min(要求值, net.core.rmem_max)，回報它的兩倍），
    // 直接比大小時 rmem_max 介於 1～2 MB 被夾住也看不出來，夠大時又印成要求值的兩倍。所以 Linux 先除以 2 換回實際採用的值
    // 再比與印（另附核心回報的原值）；Windows 與 macOS 回的就是設定的值，照原樣比。
    {
      int want = 2 * 1024 * 1024;
      const int rc = setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char *) &want, sizeof(want));
      int got = 0;
      socklen_t gotLen = sizeof(got);
      const int grc = getsockopt(sock, SOL_SOCKET, SO_RCVBUF, (char *) &got, &gotLen);
#ifdef __linux__
      const int effective = got / 2;
      const std::string raw = " (kernel reports " + std::to_string(got) + ")";
#else
      const int effective = got;
      const std::string raw;
#endif
      if (rc != 0 || grc != 0 || effective < want) {
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SOCK-RCVBUF: receive buffer " << effective << " bytes" << raw << ", asked for " << want
#ifndef _WIN32
                           << " (limited by net.core.rmem_max?)"
#endif
                           << "; ACKs may be dropped while the IO thread is busy";
      } else {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SOCK-RCVBUF: receive buffer " << effective << " bytes" << raw << " (asked for " << want << ")";
      }
    }

    // §PERF-1113（審查 05 第 4 項）：喚醒用的 socket。影像執行緒把 datagram 推進 _pendingQueue 之後，IO 執行緒原本要等
    // 下面 select 的 1 ms 逾時（或剛好有 ACK 進來）才會 drain，每一批平均多等約 0.5 ms。這裡開一個綁在 127.0.0.1、
    // 自己連自己的 UDP socket 一起放進 select；wake() 對它送一個位元組就能把 select 叫醒。建不起來就不用（退回 1 ms 輪詢）。
    SOCKET wakeSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (wakeSock != INVALID_SOCKET) {
      struct sockaddr_in wakeAddr{};
      wakeAddr.sin_family = AF_INET;
      wakeAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      wakeAddr.sin_port = 0;
      socklen_t wakeAddrLen = sizeof(wakeAddr);
      bool wakeOk = bind(wakeSock, (struct sockaddr *) &wakeAddr, sizeof(wakeAddr)) == 0 &&
                    getsockname(wakeSock, (struct sockaddr *) &wakeAddr, &wakeAddrLen) == 0 &&
                    connect(wakeSock, (struct sockaddr *) &wakeAddr, sizeof(wakeAddr)) == 0;
#ifdef _WIN32
      {
        u_long wakeNonBlocking = 1;
        wakeOk = wakeOk && ioctlsocket(wakeSock, FIONBIO, &wakeNonBlocking) == 0;
      }
#else
      {
        int wakeFl = fcntl(wakeSock, F_GETFL, 0);
        wakeOk = wakeOk && wakeFl >= 0 && fcntl(wakeSock, F_SETFL, wakeFl | O_NONBLOCK) == 0;
      }
      // select 的 fd_set 放不下太大的描述元（Linux 的 FD_SETSIZE 是 1024）：放不下就不用
      wakeOk = wakeOk && wakeSock < FD_SETSIZE;
#endif
      if (!wakeOk) {
        closesocket(wakeSock);
        wakeSock = INVALID_SOCKET;
      }
    }
    {
      std::lock_guard<std::mutex> wakeLock(_wakeMutex);
      _wakeSock = wakeSock == INVALID_SOCKET ? (std::intptr_t) -1 : (std::intptr_t) wakeSock;
    }
    BOOST_LOG(info) << "[VIPLE-MPQUIC] §PERF-1113 io wake socket: " << (wakeSock == INVALID_SOCKET ? "unavailable (1 ms polling only)" : "ready");

#ifdef _WIN32
    // §Q-MP-PKTINFO: 動態載入 WSARecvMsg（Windows 要求透過
    // WSAIoctl 取得函式指標，無法直接呼叫）。
    LPFN_WSARECVMSG WSARecvMsgFn = nullptr;
    {
      GUID wsaRecvMsgGuid = WSAID_WSARECVMSG;
      DWORD dwBytesReturned = 0;
      WSAIoctl(sock, SIO_GET_EXTENSION_FUNCTION_POINTER,
               &wsaRecvMsgGuid, sizeof(wsaRecvMsgGuid),
               &WSARecvMsgFn, sizeof(WSARecvMsgFn),
               &dwBytesReturned, nullptr, nullptr);
      if (!WSARecvMsgFn) {
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] WSARecvMsg not available; "
                           << "multipath PATH_CHALLENGE will use fallback addr_to";
      }
    }
#endif

    uint64_t totalRecv = 0, totalSent = 0;
    uint64_t loopIter = 0;
    // §REVIEW-1215 R020：未驗證封包 parse 失敗改計數後每 5 秒彙總一次，不在 IO 迴圈逐包同步寫 log
    uint64_t invalidPktCount = 0;
    uint64_t lastInvalidPktLogTime = 0;
    auto loopStart = std::chrono::steady_clock::now();
    BOOST_LOG(info) << "[VIPLE-MPQUIC] ioLoop started, _running=" << _running.load();

    while (_running.load()) {
      loopIter++;
      struct sockaddr_storage peerAddr{};
      socklen_t peerLen = sizeof(peerAddr);
      uint64_t currentTime = picoquic_current_time();

      // Poll for incoming packets (1ms timeout)
      fd_set readSet;
      struct timeval tv{};
      tv.tv_usec = 1000;
      // §PERF-R3（2026-11-26）：還沒有任何 session（client 沒走 QUIC、或連線還在握手）時沒有人會往 _pendingQueue 推資料，
      // 1 ms 輪詢只是空轉（串流期間每秒約 1000 次喚醒）。這時改睡到 picoquic 自己的下一個計時器（握手重傳、閒置逾時等），
      // 最長 50 ms；收到封包 select 本來就立刻返回，stop() 也會 wake()。picoquic 要求的延遲不到 1 ms 時維持原本的 1 ms，
      // 不會比原本更頻繁。有 session 時完全照舊（送出的時序不變）。只在喚醒 socket 可用時才這樣做（stop() 靠它叫醒）。
      if (wakeSock != INVALID_SOCKET) {
        bool noSessions;
        {
          std::lock_guard<std::mutex> lock(_sessionMutex);
          noSessions = _sessions.empty();
        }
        if (noSessions && !punchWorkPending()) {  // §Q-PUNCH：還有打洞工作時照 1ms 節拍推進（探測每 100ms 要準時）
          const int64_t delayUs = picoquic_get_next_wake_delay(_quic, currentTime, 50000);
          if (delayUs > 1000) {
            tv.tv_sec = 0;
            tv.tv_usec = (decltype(tv.tv_usec)) std::min<int64_t>(delayUs, 50000);
          }
        }
      }
      FD_ZERO(&readSet);
      FD_SET(sock, &readSet);
      // §PERF-1113：喚醒 socket 一起等（Windows 的 select 不看第一個參數；其他平台要給最大的描述元＋1）
      int selNfds = (int) (sock + 1);
      if (wakeSock != INVALID_SOCKET) {
        FD_SET(wakeSock, &readSet);
#ifndef _WIN32
        selNfds = (int) (std::max(sock, wakeSock) + 1);
#endif
      }

      int selRet = select(selNfds, &readSet, nullptr, nullptr, &tv);
      if (selRet > 0 && wakeSock != INVALID_SOCKET && FD_ISSET(wakeSock, &readSet)) {
        // 把累積的喚醒位元組讀光（非阻塞；沒讀光的話下一輪 select 會立刻返回、變成空轉）。一次最多讀 64 個，
        // 讀不完下一輪再讀：送的一方不會被這裡卡住，這裡也不會被連續的喚醒拖住
        char wakeBuf[16];
        for (int i = 0; i < 64 && recv(wakeSock, wakeBuf, sizeof(wakeBuf), 0) > 0; ++i) {
        }
      }
      if (selRet > 0 && FD_ISSET(sock, &readSet)) {
        // §Q-MP-PKTINFO: 用 WSARecvMsg 取得封包到達的實際本地
        // 地址，讓 picoquic 正確辨識 multipath PATH_CHALLENGE。
        int recvLen = 0;
        struct sockaddr_storage localDest{};
        int recvIfIndex = 0;

#ifdef _WIN32
        if (WSARecvMsgFn) {
          WSABUF dataBuf;
          dataBuf.buf = (char *)recvBuf;
          dataBuf.len = sizeof(recvBuf);

          char controlBuf[256];
          WSAMSG wsaMsg{};
          wsaMsg.name = (LPSOCKADDR)&peerAddr;
          wsaMsg.namelen = (INT)sizeof(peerAddr);
          wsaMsg.lpBuffers = &dataBuf;
          wsaMsg.dwBufferCount = 1;
          wsaMsg.Control.buf = controlBuf;
          wsaMsg.Control.len = sizeof(controlBuf);
          wsaMsg.dwFlags = 0;

          DWORD bytesRecv = 0;
          int wsaRet = WSARecvMsgFn(sock, &wsaMsg, &bytesRecv,
                                     nullptr, nullptr);
          if (wsaRet == 0 && bytesRecv > 0) {
            recvLen = (int)bytesRecv;
            peerLen = wsaMsg.namelen;

            // 從 control message 提取到達地址
            for (WSACMSGHDR *cmsg = WSA_CMSG_FIRSTHDR(&wsaMsg);
                 cmsg != nullptr;
                 cmsg = WSA_CMSG_NXTHDR(&wsaMsg, cmsg)) {
              if (cmsg->cmsg_level == IPPROTO_IPV6 &&
                  cmsg->cmsg_type == IPV6_PKTINFO) {
                auto *info = (struct in6_pktinfo *)WSA_CMSG_DATA(cmsg);
                auto *sa6 = (struct sockaddr_in6 *)&localDest;
                sa6->sin6_family = AF_INET6;
                sa6->sin6_addr = info->ipi6_addr;
                sa6->sin6_port = htons(_port);
                recvIfIndex = (int)info->ipi6_ifindex;
                break;
              }
              if (cmsg->cmsg_level == IPPROTO_IP &&
                  cmsg->cmsg_type == IP_PKTINFO) {
                auto *info = (struct in_pktinfo *)WSA_CMSG_DATA(cmsg);
                // 收到 IPv4 封包 → 轉成 IPv4-mapped IPv6 以匹配
                // 我們的 AF_INET6 dual-stack 語意
                auto *sa6 = (struct sockaddr_in6 *)&localDest;
                memset(sa6, 0, sizeof(*sa6));
                sa6->sin6_family = AF_INET6;
                sa6->sin6_port = htons(_port);
                // ::ffff:a.b.c.d
                sa6->sin6_addr.s6_addr[10] = 0xFF;
                sa6->sin6_addr.s6_addr[11] = 0xFF;
                memcpy(&sa6->sin6_addr.s6_addr[12],
                       &info->ipi_addr, 4);
                recvIfIndex = (int)info->ipi_ifindex;
                break;
              }
            }
          }
        } else
#endif
        {
          // fallback: WSARecvMsg 不可用時用 recvfrom（addr_to
          // 退回 listenAddr，multipath 會失敗但單路正常）
          // §MPQUIC-LINUX：Linux 用 recvmsg 拿寄達的位址；macOS 還是 recvfrom
          memcpy(&localDest, &listenAddr, sizeof(listenAddr));
#ifdef __linux__
          recvLen = (int) quic_linux_sock::recv_from(sock, recvBuf, sizeof(recvBuf), peerAddr, peerLen, localDest, htons(_port), recvIfIndex);
#else
          recvLen = recvfrom(sock, (char *)recvBuf, sizeof(recvBuf), 0,
                             (struct sockaddr *)&peerAddr, &peerLen);
#endif
        }

        // §QUIC-MAXPKT（對應上游 picoquic 06c9eebe／132ba611）：picoquic 能處理的封包上限是 PICOQUIC_MAX_PACKET_SIZE，
        // 更大的 datagram 不交給它（直接丟掉、不記 log）。
        if (recvLen > (int) PICOQUIC_MAX_PACKET_SIZE) {
          recvLen = 0;
        }

        if (recvLen > 0) {
          totalRecv++;

          // §REVIEW-1127 net N1：currentTime 是 select 之前取的，select 等掉的時間（有 session 最多 1 ms、
          // 握手期最多 50 ms）會讓接收時間偏早、RTT 樣本系統性偏低（BBR min_rtt 剛好挑到偏最多的）。收到後重取。
          currentTime = picoquic_current_time();
          // §Q-PUNCH：先在收包迴圈攔截共用這條 socket 的非 QUIC 封包。STUN 回應（前兩 bit 00＋cookie＋交易編號）
          // 與打洞探測封包（格式不可像 QUIC）攔下處理，不丟給 picoquic；其餘照舊。
          bool punchConsumed = handlePunchStunPacket(recvBuf, (size_t) recvLen, currentTime,
                                                     static_cast<std::intptr_t>(sock));
          if (!punchConsumed &&
              quic_punch_policy::looks_like_probe(
                  std::span<const std::uint8_t>(recvBuf, static_cast<std::size_t>(recvLen)))) {
            punchConsumed = handlePunchProbePacket(recvBuf, (size_t) recvLen, peerAddr,
                                                   static_cast<std::intptr_t>(sock));
          }
          if (!punchConsumed) {
            int pktRet = picoquic_incoming_packet(
                _quic, recvBuf, (size_t)recvLen,
                (struct sockaddr *)&peerAddr,
                (struct sockaddr *)&localDest,
                recvIfIndex, 0, currentTime);
            if (pktRet != 0) {
              // §REVIEW-1215 R020：節流，每 5 秒最多印一次並帶累計筆數
              invalidPktCount++;
              if (lastInvalidPktLogTime == 0 || currentTime - lastInvalidPktLogTime >= 5000000) {
                BOOST_LOG(warning) << "[VIPLE-MPQUIC] picoquic_incoming_packet failed: "
                                   << pktRet << " (" << invalidPktCount
                                   << " invalid packet(s) since last report)";
                invalidPktCount = 0;
                lastInvalidPktLogTime = currentTime;
              }
            }
            // 簡短 log 前幾封封包（不存取 picoquic 內部欄位）
            if (totalRecv <= 5) {
              BOOST_LOG(info) << "[VIPLE-MPQUIC] Recv #" << totalRecv
                              << " len=" << recvLen;
            }
          }
        }
      }

      // §K.4：在 prepare_next_packet 之前，把各 session 的
      // pending datagram/stream 資料 drain 進 picoquic 的內部佇列。
      // 這確保所有 picoquic API 呼叫都在 IO 執行緒上。
      {
        std::lock_guard<std::mutex> lock(_sessionMutex);
        // §T55：在 IO 執行緒清掉 getSession() 移出的舊候選的 _cnx（其他執行緒不可碰）
        for (const auto &session : _evictedSessions) {
          if (session) {
            session->_cnx = nullptr;
          }
        }
        _evictedSessions.clear();
        for (const auto &e : _sessions.entries()) {
          if (e.session && e.session->isReady()) {
            e.session->drainPendingToQuic();
          }
        }
      }
      expirePendingProofs(picoquic_current_time());  // §Q-SESSION-TOKEN
      servicePunchJobs(picoquic_current_time(), static_cast<std::intptr_t>(sock));  // §Q-PUNCH：STUN 重送與探測節拍

      // Process outgoing packets.
      // picoquic_prepare_next_packet takes the QUIC context (not a cnx)
      // and walks the wake queue internally, returning the cnx it sent
      // for via p_last_cnx.
      int pktsSentThisCycle = 0;
      int64_t wouldBlockWaitUs = 0;  // §Q-SOCK-SNDBUF：這一輪為了等送出緩衝花掉的時間
      static uint64_t wouldBlockRetries = 0;
      while (true) {
        struct sockaddr_storage destAddr{};
        struct sockaddr_storage fromAddr{};
        int ifIndex = 0;
        size_t sendLen = 0;
        picoquic_connection_id_t logCid{};
        picoquic_cnx_t *lastCnx = nullptr;

        int ret = picoquic_prepare_next_packet(
            _quic, picoquic_current_time(),
            sendBuf, sizeof(sendBuf), &sendLen,
            &destAddr, &fromAddr,
            &ifIndex, &logCid, &lastCnx);

        if (ret != 0) {
          BOOST_LOG(error) << "[VIPLE-MPQUIC] picoquic_prepare_next_packet failed: ret=" << ret;
          break;
        }
        if (sendLen == 0)
          break;

        // The listen socket is AF_INET6 (dual-stack).  If picoquic hands
        // back an AF_INET dest (it can, depending on how it stored the
        // peer addr), we must wrap it in an IPv4-mapped IPv6 address so
        // sendto() on the v6 socket succeeds.
        struct sockaddr_storage actualDest{};
        socklen_t destLen;
        if (destAddr.ss_family == AF_INET) {
          auto *v4 = (struct sockaddr_in *)&destAddr;
          auto *v6 = (struct sockaddr_in6 *)&actualDest;
          memset(v6, 0, sizeof(*v6));
          v6->sin6_family = AF_INET6;
          v6->sin6_port = v4->sin_port;
          // Build ::ffff:x.x.x.x mapped address
          memset(&v6->sin6_addr.s6_addr[10], 0xff, 2);
          memcpy(&v6->sin6_addr.s6_addr[12], &v4->sin_addr, 4);
          destLen = sizeof(sockaddr_in6);
        } else {
          memcpy(&actualDest, &destAddr, sizeof(destAddr));
          destLen = sizeof(sockaddr_in6);
        }
        const auto sendPacket = [&]() -> int {
#ifdef __linux__
          return (int) quic_linux_sock::send_to(sock, sendBuf, sendLen, actualDest, destLen, fromAddr, ifIndex);
#else
          return (int) sendto(sock, (const char *) sendBuf, (int) sendLen, 0, (struct sockaddr *) &actualDest, destLen);
#endif
        };
        int sendResult = sendPacket();
        // §Q-SOCK-SNDBUF：緩衝滿的時候等它消化再送一次，每包最多等 2 ms、這一輪合計最多 8 ms
        // （卡住的網卡不會讓整個 IO 迴圈停擺；短暫的突發不必丟包）。
        for (int retry = 0; sendResult <= 0 && retry < 2 && wouldBlockWaitUs < 8000; retry++) {
#ifdef _WIN32
          if (WSAGetLastError() != WSAEWOULDBLOCK) {
            break;
          }
#else
          if (errno != EWOULDBLOCK && errno != EAGAIN) {
            break;
          }
#endif
          fd_set wfds;
          FD_ZERO(&wfds);
          FD_SET(sock, &wfds);
          struct timeval tv {0, 1000};
          const auto w0 = std::chrono::steady_clock::now();
          select((int) sock + 1, nullptr, &wfds, nullptr, &tv);
          wouldBlockWaitUs += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - w0).count();
          wouldBlockRetries++;
          sendResult = sendPacket();
        }
        if (sendResult > 0) {
          totalSent++;
          pktsSentThisCycle++;
          if (totalSent <= 3) {
            BOOST_LOG(info) << "[VIPLE-MPQUIC] Sent pkt #" << totalSent
                            << " len=" << sendLen;
          }
        } else {
#ifdef _WIN32
          int err = WSAGetLastError();
          const bool wouldBlock = (err == WSAEWOULDBLOCK);
#else
          int err = errno;
          const bool wouldBlock = (err == EWOULDBLOCK || err == EAGAIN);
#endif
          if (wouldBlock) {
            // §Q-SOCK-NONBLOCK：送出緩衝滿（多半是某張網卡卡住）——丟這一包
            static uint64_t wouldBlockDrops = 0;
            ++wouldBlockDrops;
            if ((wouldBlockDrops & (wouldBlockDrops - 1)) == 0) {  // 1,2,4,8… 次才印
              BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SOCK-NONBLOCK: sendto would block — dropped "
                                 << wouldBlockDrops << " packet(s) so far (waited for the buffer " << wouldBlockRetries << " times)";
            }
            continue;
          }
          BOOST_LOG(error) << "[VIPLE-MPQUIC] sendto failed pkt #"
                           << (totalSent + 1) << " len=" << sendLen
                           << " err=" << err
                           << " destFamily=" << destAddr.ss_family;
        }
      }
    }

    // §K.7 diag: 在 IO loop 結束時印出各 session 的 datagram 統計
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      for (const auto &e : _sessions.entries()) {
        if (e.session) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.7 session=" << e.ip
                          << " dgramPushed=" << e.session->_dgramPushed.load()
                          << " dgramQueued=" << e.session->_dgramQueued.load()
                          << " pendingPeak=" << e.session->_dgramPendingPeak.load()
                          << " ready=" << e.session->isReady();
        }
      }
    }

    auto loopEnd = std::chrono::steady_clock::now();
    auto loopMs = std::chrono::duration_cast<std::chrono::milliseconds>(loopEnd - loopStart).count();
    BOOST_LOG(info) << "[VIPLE-MPQUIC] ioLoop exit: recv=" << totalRecv
                    << " sent=" << totalSent
                    << " iterations=" << loopIter
                    << " durationMs=" << loopMs
                    << " _running=" << _running.load();

    // §PERF-1113：先讓 wake() 看不到它，再關
    {
      std::lock_guard<std::mutex> wakeLock(_wakeMutex);
      _wakeSock = -1;
    }
    if (wakeSock != INVALID_SOCKET) {
      closesocket(wakeSock);
    }
    _listenSockForPunch = -1;  // §Q-PUNCH：socket 即將關，先讓要求處理看不到它
    closesocket(sock);
  }

  int QuicListener::picoquicCallback(picoquic_cnx_t *cnx,
      uint64_t stream_id, uint8_t *bytes, size_t length,
      picoquic_call_back_event_t fin_or_event,
      void *callback_ctx, void *stream_ctx) {
    auto *listener = static_cast<QuicListener *>(callback_ctx);
    (void)stream_ctx;

    auto event = fin_or_event;

    // Helper: look up the session bound to this cnx.
    auto findSession = [&](picoquic_cnx_t *c) -> std::shared_ptr<QuicSession> {
      std::lock_guard<std::mutex> lock(listener->_sessionMutex);
      std::shared_ptr<QuicSession> sess;
      if (listener->_sessions.find_by_cnx(c, sess)) return sess;
      // §Q-SESSION-TOKEN：等證明的連線也要追蹤路徑事件（驗證前就可能有新路徑通過驗證，漏記 _activePaths 多路徑會壞）；
      // 它還沒有 recv handler，datagram 交給它是 no-op
      auto pit = listener->_pendingProof.find(c);
      if (pit != listener->_pendingProof.end()) return pit->second.session;
      return nullptr;
    };

    // §Q-SESSION-TOKEN（SV-R020）：沒有場次證明的舊 client 一直用握手時的 IP 登記，換路徑也不改。stream.cpp 是用開場時的
    // UDP 對端位址來查的，那個位址不跟著 QUIC 換路徑；改了 key 就查不到還活著的連線，斷線接續整個失效。
    switch (event) {
    case picoquic_callback_ready: {
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Client connection ready";
      // §REVIEW-1215 R020 → §Q-SESSION-TOKEN：連線綁場次改成要先驗場次證明（RTSP 協商、stream #0 第一則送出，
      // 見 quic_session_proof.h 與下面的 admit）。沒協商的舊 client 仍照舊只看來源 IP、log 標明 unverified；
      // 這種連線綁不到別的 IP 的場次，但仍會佔 picoquic 的連線名額（要擋就得放棄舊 client 的 QUIC）。

      // §K.8 修正：handshake 完成後立即提升 path send_mtu 到 1500。
      // 根因：picoquic_queue_datagram_frame() 在 frames.c:5329 檢查
      //   length + 21 + cnxid_length > send_mtu
      // 初始 MTU = 1252 (IPv4)，但 video datagram ~1428 bytes →
      //   1428 + 21 + 8 = 1457 > 1252 → DATAGRAM_TOO_LONG (error 1083)
      // PMTUD basic 模式需要時間探測到 1500，但 video 在 handshake
      // 後立即開始發送。LAN Ethernet MTU = 1500，安全直設。
      if (cnx->nb_paths > 0 && cnx->path[0] != nullptr) {
        size_t oldMtu = cnx->path[0]->send_mtu;
        // §K.9-TS6（§PERF-1113）：Tailscale IPv6 的 peer 不蓋 1500（MTU 固定 1280，蓋了只會讓
        // 開場的大包過不去）；drainPendingToQuic 第一次見到這條路徑時會把它列入不 boost 的名單。
        if (cnx->path[0]->first_tuple != nullptr &&
            isTailscaleUlaV6(cnx->path[0]->first_tuple->peer_addr)) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.8 path[0] send_mtu not boosted (Tailscale IPv6 peer): stays "
                          << oldMtu;
        } else {
          cnx->path[0]->send_mtu = 1500;
          cnx->path[0]->viple_mtu_pinned = 1;  // §Q-MTU-PIN
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.8 path[0] send_mtu boosted: "
                          << oldMtu << " → 1500";
        }

        // §K.9-PMTUD-FIX 2026-07-16：立即積極 PMTUD。boost 假設路徑
        // MTU=1500，但 VPN/Tailscale(1280)/PPPoE 路徑更小——07-15 事故
        // 中 audio 多個 datagram coalesce 成 ~1455B UDP 包在 Tailscale
        // 上整包黑洞（video 單 datagram ~1080B 倖存），造成音訊 2/3
        // 系統性丟失（92% FEC block 呈「前 2 到、後 4 滅」指紋）。
        // required 模式讓 PMTUD 儘早收斂真實 MTU，縮短誠實化窗口。
        picoquic_cnx_set_pmtud_policy(cnx, picoquic_pmtud_required);

        // VipleStream §K.14: 重設 BBR cwnd 和 lower bounds。
        // 握手期間 CRYPTO frame 遺失（LAN 上常見 RACK 假陽性）
        // 會使 BBR 的 cwnd 從初始 15360 崩塌到 ~5891。
        // 第一個 video IDR frame 需要 ~50KB (36 datagrams)，
        // cwnd 不足會造成大部分 datagram 無法送出。
        // 在此重設讓 BBR slow-start 從乾淨狀態重新爬升。
        uint64_t oldCwnd = cnx->path[0]->cwin;
        if (cnx->congestion_alg == picoquic_bbr_algorithm) {
          picoquic_bbr_reset_after_handshake(cnx);
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.14 BBR reset after handshake: cwnd "
                          << oldCwnd << " → " << cnx->path[0]->cwin
                          << " (inflight_lo/bw_lo → UINT64_MAX)";
        }
      }

      auto session = std::make_shared<QuicSession>(cnx);
      picoquic_set_callback(cnx, QuicListener::picoquicCallback, listener);

      // §K.6: 我們使用 push 模型 (picoquic_queue_datagram_frame)
      // 不需要 pull 模型 (prepare_datagram callback)。
      // 移除 picoquic_mark_datagram_ready(cnx, 1) — 之前的設定
      // 導致 picoquic 每次 prepare_next_packet 都觸發
      // prepare_datagram callback (event=16)，每秒數百次，
      // 全部落入 default: 分支寫 info log，拖累 IO 迴圈效能。

      // §Q-SESSION-TOKEN（R020）：原本握手一完成就以來源 IP 登記成場次連線（任何能完成 TLS 握手的人都能搶走同 IP
      // 正在串流的場次）。現在這個 IP 上有場次在 RTSP 協商了場次證明時，連線先放進 _pendingProof：不登記、不送影像、
      // 不擠掉同 IP 已在串流的連線，要等 stream #0 開頭的證明對上（onControlStream）才登記；沒送或對不上就關掉，
      // 等太久也關（expirePendingProofs）。沒有協商的 IP（舊 client，或 QUIC 來源跟 RTSP 位址不同）照舊直接登記，
      // log 標明未驗證；這種連線之後若送了證明仍會驗，對不上一樣關。
      std::string peerKey, peerRaw;
      cnxPeerKey(cnx, peerKey, peerRaw);
      quic_session_proof::admit_e admit;
      {
        std::lock_guard<std::mutex> lock(listener->_sessionMutex);
        std::size_t proofSessionsOnIp = 0;
        if (!peerKey.empty()) {
          for (const auto &e : listener->_proofExpect) {
            if (e.key == peerKey) {
              proofSessionsOnIp++;
            }
          }
        }
        admit = quic_session_proof::admit_on_ready(proofSessionsOnIp, listener->_pendingProof.size());
        if (admit == quic_session_proof::admit_e::wait_for_proof) {
          listener->_pendingProof[cnx] = {session, peerKey, peerRaw, picoquic_current_time()};
        } else if (admit == quic_session_proof::admit_e::legacy_unverified) {
          listener->storeLegacySessionLocked(peerKey, peerRaw, session);
        }
      }

      if (admit == quic_session_proof::admit_e::wait_for_proof) {
        BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: waiting for the session proof (peer=" << peerKey
                        << "); not bound to any session until it matches";
        break;
      }
      if (admit == quic_session_proof::admit_e::reject_full) {
        BOOST_LOG(warning) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: too many connections waiting for a session proof - closing "
                           << "the new one (peer=" << peerKey << ")";
        picoquic_close(cnx, quic_session_proof::kCloseErrorCode);
        break;
      }
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SESSION-TOKEN: unverified (peer=" << peerKey
                      << "): no session on this address negotiated a session proof (old client, or QUIC from another "
                      << "address than RTSP)";

      if (listener->_sessionCallback)
        listener->_sessionCallback(session);
      break;
    }

    case picoquic_callback_path_available: {
      // §MP-PRIMARY 2026-05-24: 新路徑驗證通過後追蹤但維持 backup。
      // 只有 handshake 路徑（path 0）是 available。non-primary 路徑
      // 不參與 datagram 排程，僅供 failover 使用。如果不設 backup，
      // picoquic 預設把驗證通過的路徑視為 available，scheduler 會
      // 把 video datagram 分散到多條 RTT 不同的路徑，depacketizer
      // 因時序差異而組裝失敗 → 畫面靜止。
      auto session = findSession(cnx);
      if (session) {
        std::lock_guard<std::mutex> lock(session->_pathMutex);
        if (std::find(session->_activePaths.begin(),
                      session->_activePaths.end(), stream_id)
            == session->_activePaths.end()) {
          session->_activePaths.push_back(stream_id);
        }
      }
      // §Q-DUP：每條都要送的場次不設備援（drain 會把它收進複製集）
      const bool dupPath = session && session->dupMode();
      picoquic_set_path_status(cnx, stream_id, dupPath ? picoquic_path_status_available : picoquic_path_status_backup);
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Path available: id=" << stream_id
                      << (dupPath ? " (sends its own copy)" : " (set to backup, failover-ready)");

      // §Q-SERVER-PATH-DIAG v1.5.196 Fix O：path event 快照
      if (cnx) {
        for (int pi = 0; pi < cnx->nb_paths; pi++) {
          if (cnx->path[pi] != nullptr) {
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SERVER-PATH-DIAG: "
                            << "path[" << pi << "] id="
                            << cnx->path[pi]->unique_path_id
                            << " backup=" << cnx->path[pi]->path_is_backup
                            << " demoted=" << cnx->path[pi]->path_is_demoted
                            << " rtt=" << (cnx->path[pi]->smoothed_rtt / 1000)
                            << "ms";
          }
        }
      }
      break;
    }

    case picoquic_callback_path_suspended:
    case picoquic_callback_path_deleted: {
      auto session = findSession(cnx);
      if (session) {
        std::lock_guard<std::mutex> lock(session->_pathMutex);
        auto &v = session->_activePaths;
        v.erase(std::remove(v.begin(), v.end(), stream_id), v.end());
      }
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Path "
                      << (event == picoquic_callback_path_deleted ? "deleted" : "suspended")
                      << ": id=" << stream_id;

      // §Q-SERVER-PATH-DIAG v1.5.196 Fix O：path event 時印出 server
      // 端所有存活路徑的狀態快照，幫助診斷 failover 期間 server 的
      // 排程行為（例如：server 是否把 WiFi 設為 available？）
      if (cnx) {
        for (int pi = 0; pi < cnx->nb_paths; pi++) {
          if (cnx->path[pi] != nullptr) {
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-SERVER-PATH-DIAG: "
                            << "path[" << pi << "] id="
                            << cnx->path[pi]->unique_path_id
                            << " backup=" << cnx->path[pi]->path_is_backup
                            << " demoted=" << cnx->path[pi]->path_is_demoted
                            << " rtt=" << (cnx->path[pi]->smoothed_rtt / 1000)
                            << "ms";
          }
        }
      }

      // §Q-MP-EMERGENCY-PROMOTE 2026-05-27（server 對稱版）：
      // server 預設把所有新探到的路徑設成 backup（§MP-PRIMARY 規則，
      // 避免 video datagram 跨 path 排程造成 depacketizer 組裝失敗）。
      // 當原 primary（通常是 path 0 / Ethernet）被 picoquic 刪除後，
      // bestVideoPath 掃描會跳過所有 backup path → 回傳 -1 → video
      // 退到 cnx-level queue。client 端雖然透過 PATH_AVAILABLE 框架
      // 通報它認為某路徑現在 available，但 server 本地的 path_is_backup
      // 旗標不會自動翻轉，picoquic 內建排程器照樣不選那條路。
      //
      // 修正：path 被刪後掃描剩餘路徑，若所有 surviving path 都 backup，
      // 挑 smoothed_rtt 最小的那條 promote 成 available。維持單一 primary
      // 的設計，但補上失效時的 failover。
      if (cnx && cnx->nb_paths > 0) {
        bool anyNonBackup = false;
        for (int i = 0; i < cnx->nb_paths; i++) {
          if (cnx->path[i] != nullptr &&
              !cnx->path[i]->path_is_demoted &&
              !cnx->path[i]->path_is_backup) {
            anyNonBackup = true;
            break;
          }
        }
        if (!anyNonBackup) {
          int bestIdx = -1;
          uint64_t bestRtt = UINT64_MAX;
          uint64_t bestPathId = 0;
          for (int i = 0; i < cnx->nb_paths; i++) {
            if (cnx->path[i] != nullptr &&
                !cnx->path[i]->path_is_demoted &&
                cnx->path[i]->path_is_backup &&
                cnx->path[i]->smoothed_rtt < bestRtt) {
              bestRtt = cnx->path[i]->smoothed_rtt;
              bestIdx = i;
              bestPathId = cnx->path[i]->unique_path_id;
            }
          }
          if (bestIdx >= 0) {
            picoquic_set_path_status(cnx, bestPathId,
                                     picoquic_path_status_available);
            // §Q-FAILOVER-CNXQ: 同 Pass 3，升級路徑需用 cnx-level queue
            if (session) {
              session->_failoverCnxQueue = true;
            }
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-MP-EMERGENCY-PROMOTE: "
                            << "primary path " << stream_id
                            << " killed, no other non-backup paths — "
                            << "promoting backup path " << bestPathId
                            << " (idx=" << bestIdx
                            << ", rtt=" << (bestRtt / 1000) << "ms) "
                            << "to available";
          }
        }
      }
      break;
    }

    case picoquic_callback_datagram: {
      if (length < DGRAM_HDR_SIZE)
        break;
      auto *hdr = reinterpret_cast<const QuicDgramHeader *>(bytes);
      // §Q-PUNCH：打洞交換走專用 flow，在分派給場次 handler 之前處理（沒協商的場次不會送這種 flow；
      // 送了也會在 handlePunchReq 裡被已驗證／協商檢查擋下）。
      if (hdr->flowType == FLOW_PUNCH) {
        listener->handlePunchReq(cnx, bytes + DGRAM_HDR_SIZE, length - DGRAM_HDR_SIZE);
        break;
      }
      auto session = findSession(cnx);
      if (session) {
        // §Q-INPUT-DIAG v1.5.195 Fix N: server 端 QUIC input 接收計數
        if (hdr->flowType == 0x04) {
          static std::atomic<int> inputReceived{0};
          static auto lastDiag = std::chrono::steady_clock::now();
          int count = ++inputReceived;
          auto now = std::chrono::steady_clock::now();
          if (now - lastDiag > std::chrono::seconds(5) && count > 0) {
            BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-INPUT-DIAG: server "
                            << "received " << count
                            << " QUIC input datagrams (last 5s)";
            inputReceived = 0;
            lastDiag = now;
          }
        }
        // §Q-RECVHANDLER-FIX：經 invokeRecvHandler 鎖內 copy + 鎖外呼叫
        session->invokeRecvHandler(
            hdr->flowType,
            bytes + DGRAM_HDR_SIZE,
            length - DGRAM_HDR_SIZE);
      }
      break;
    }

    // §Q-ACCT：picoquic 對每個帶 datagram frame 的封包回報確認／判遺失／誤判
    case picoquic_callback_datagram_acked:
    case picoquic_callback_datagram_lost:
    case picoquic_callback_datagram_spurious: {
      auto session = findSession(cnx);
      if (session) {
        uint8_t st = (fin_or_event == picoquic_callback_datagram_acked) ? 2
                   : (fin_or_event == picoquic_callback_datagram_lost)  ? 3 : 4;
        session->acctMark(bytes, length, st);
        if (st == 2 && bytes != nullptr && length >= DGRAM_HDR_SIZE) {
          const auto *hdr = reinterpret_cast<const QuicDgramHeader *>(bytes);
          if (hdr->flowType == FLOW_VIDEO) {
            session->_videoPathConfirmed.store(true, std::memory_order_release);  // §PACE-2D 開場
            if (!(hdr->reserved & FEC_PARITY_FLAG)) {
              session->_resendPolicy.on_acked(ntohs(hdr->seq), picoquic_current_time());  // §Q-RESEND
            }
          }
        } else if (st == 3) {
          session->noteVideoLost(bytes, length, stream_id);  // §Q-RESEND：這個事件的 stream_id 是送出時刻
        }
      }
      break;
    }

    case picoquic_callback_stream_data:
    case picoquic_callback_stream_fin: {
      if (stream_id != 0)
        break;
      // §Q-CTRL-FRAMING＋§Q-SESSION-TOKEN：開頭的場次證明先處理，其餘交給 feedControlStream
      listener->onControlStream(cnx, bytes, length);
      break;
    }

    case picoquic_callback_close:
    case picoquic_callback_application_close: {
      // Log detailed close reason for debugging TLS / handshake failures
      auto state = picoquic_get_cnx_state(cnx);
      uint64_t localErr = picoquic_get_local_error(cnx);
      uint64_t remoteErr = picoquic_get_remote_error(cnx);
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Client connection closed"
                      << " state=" << (int)state
                      << " localErr=0x" << std::hex << localErr
                      << " remoteErr=0x" << remoteErr << std::dec;

      std::shared_ptr<QuicSession> retryNotify;
      {
        std::lock_guard<std::mutex> lock(listener->_sessionMutex);
        // §Q-SESSION-TOKEN：還在等證明就斷了的連線
        {
          auto pit = listener->_pendingProof.find(cnx);
          if (pit != listener->_pendingProof.end()) {
            if (pit->second.session) {
              pit->second.session->_cnx = nullptr;
            }
            listener->_pendingProof.erase(pit);
          }
        }
        auto removed = listener->_sessions.remove_cnx(cnx);
        for (const auto &e : removed) {
          if (!e.session) {
            continue;
          }
          e.session->acctDump(true);  // §Q-ACCT
          // §Q-CNX-ATOMIC-FIX：先清 ready 再清 _cnx——sender 執行緒只讀
          // _ready，store 之後不會再進入任何 send 路徑。
          e.session->_ready.store(false, std::memory_order_release);
          e.session->_cnx = nullptr;
          // §T55：舊 client 候選斷線，同 IP 還有候選就補通知一次（stream.cpp 依場次數決定；
          // 重複通知是 no-op），避免不明確解除後剩下的場次停在 UDP
          if (!e.proof_bound && !e.ip.empty()) {
            listener->_sessions.latest_legacy(e.ip, retryNotify);
          }
        }
      }
      if (retryNotify && listener->_sessionCallback) {
        listener->_sessionCallback(retryNotify);
      }
      break;
    }

    case picoquic_callback_almost_ready:
      BOOST_LOG(info) << "[VIPLE-MPQUIC] Callback: almost_ready (TLS handshake complete)";
      break;

    // §K.6: 正確處理 datagram 相關 callback，不落入 default log。
    // 我們使用 push 模型 (queue_datagram_frame)，pull 模型的
    // prepare_datagram 只需回傳 0（無資料）。
    case picoquic_callback_prepare_datagram:
      // picoquic polling 要不要送 datagram — 我們用 push 模型，
      // 不提供資料。回傳 0 讓 picoquic 停止 polling。
      // 注意：picoquic 收到 length=0 會自動清除 datagram_ready flag。
      break;

    // datagram_acked／lost／spurious 由上方 §Q-ACCT 處理（不重傳，只記帳）。

    default: {
      // §K.6: 降級為 debug，避免未知 event 灌爆 log。
      // 只在首次出現時印一次 info 提醒有未處理的 event。
      static std::unordered_map<int, bool> logged_events;
      auto evt_id = (int)event;
      if (logged_events.find(evt_id) == logged_events.end()) {
        logged_events[evt_id] = true;
        BOOST_LOG(info) << "[VIPLE-MPQUIC] Unhandled callback event="
                        << evt_id << " stream=" << stream_id
                        << " len=" << length
                        << " (further occurrences suppressed)";
      }
      break;
    }
    }

    return 0;
  }

  void QuicListener::logStats() {
    // §Q-STATS-LOCK-FIX (review batch 2)：鎖內只 snapshot session 清單，
    // 組字串 + BOOST_LOG I/O 移到鎖外。原本整段持 _sessionMutex，
    // ioLoop 的 callback（findSession 等）要拿同一把鎖，stats 期間會
    // 阻塞 IO 執行緒。shared_ptr 保證 session 在鎖外仍存活。
    std::vector<std::pair<std::string, std::shared_ptr<QuicSession>>> snapshot;
    {
      std::lock_guard<std::mutex> lock(_sessionMutex);
      if (_sessions.empty())
        return;
      snapshot.reserve(_sessions.size());
      for (const auto &e : _sessions.entries()) {
        snapshot.emplace_back(e.ip, e.session);
      }
    }

    static const char *flowNames[] = {"?", "VIDEO", "AUDIO", "CTRL"};

    for (auto &[addr, session] : snapshot) {
      if (!session || !session->isReady())
        continue;

      // §K.10 per-flow 累計 + delta 速率
      auto now = std::chrono::steady_clock::now();
      double dtSec = std::chrono::duration<double>(now - session->_prevStatsTime).count();
      // §LOGDROP-1127：§K.10 從 5 秒改成 30 秒一次（statsLoop 仍每 5 秒跑，§K.16 矯正邏輯不受影響）。
      // 速率用同一段視窗算，所以數字仍是「這段期間的平均」。
      if (dtSec < 30.0) {
        continue;
      }
      if (dtSec < 0.1) dtSec = 0.1; // 防除零

      std::string flowLine;
      for (int f = 1; f <= 3; f++) {
        uint64_t queued = session->_dgramQueuedByFlow[f].load();
        uint64_t failed = session->_dgramFailedByFlow[f].load();
        uint64_t requeued = session->_dgramRequeuedByFlow[f].load();
        uint64_t dropped = session->_dgramDroppedByFlow[f].load();
        uint64_t bytes  = session->_bytesByFlow[f].load();
        uint64_t prevBytes = session->_prevBytesByFlow[f];
        double rateMbps = (double)(bytes - prevBytes) * 8.0 / dtSec / 1e6;

        if (f > 1) flowLine += " | ";
        flowLine += flowNames[f];
        flowLine += ": q=" + std::to_string(queued);
        if (failed > 0) flowLine += " FAIL=" + std::to_string(failed);
        if (requeued > 0) flowLine += " REQ=" + std::to_string(requeued);
        if (dropped > 0) flowLine += " DROP=" + std::to_string(dropped);
        flowLine += " " + std::to_string((int)(rateMbps * 10) / 10.0).substr(0,5) + "Mbps";

        session->_prevBytesByFlow[f] = bytes;
      }
      session->_prevStatsTime = now;

      uint64_t peak = session->_dgramPendingPeak.load();
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.10 " << addr << " | " << flowLine
                      << " | pendingPeak=" << peak;

      // Per-path 品質明細
      auto stats = session->getStats();
      if (!stats.empty()) {
        // §LOGDROP-1127：沒有吞吐量（0.0Mbps）的路徑只在狀態（RTT／loss）變化時才印，其餘省略。
        std::string pathLine;
        std::vector<std::string> pathSigs;
        pathSigs.reserve(stats.size());
        bool firstPath = true;
        for (size_t i = 0; i < stats.size(); i++) {
          const std::string sig = std::to_string((int) stats[i].rttMs) + "ms/" +
                                  std::to_string((int) stats[i].rttMinMs) + "ms/loss" +
                                  std::to_string((int) (stats[i].lossPercent * 10) / 10.0);
          const bool idle = (int) stats[i].throughputMbps == 0 && (int) stats[i].receiveRateMbps == 0;
          const bool changed = i >= session->_prevPathSig.size() || session->_prevPathSig[i] != sig;
          pathSigs.push_back(sig);
          if (idle && !changed) {
            continue;
          }
          if (!firstPath) pathLine += " | ";
          firstPath = false;
          pathLine += "p" + std::to_string(stats[i].pathId)
                    + " RTT=" + std::to_string((int)stats[i].rttMs) + "ms"
                    + " rttMin=" + std::to_string((int)stats[i].rttMinMs) + "ms"
                    + " " + std::to_string((int)stats[i].throughputMbps) + "Mbps"
                    + " recvEst=" + std::to_string((int)stats[i].receiveRateMbps) + "Mbps"
                    + " loss=" + std::to_string((int)(stats[i].lossPercent * 10) / 10.0).substr(0,4) + "%"
                    + " tx=" + std::to_string(stats[i].bytesSent / 1024) + "KB"
                    + " rx=" + std::to_string(stats[i].bytesRecv / 1024) + "KB";
        }
        session->_prevPathSig = std::move(pathSigs);
        if (!pathLine.empty()) {
          BOOST_LOG(info) << "[VIPLE-MPQUIC] §K.10 " << addr << " paths: " << pathLine;
        }
      }
      // §Q-ACCT 2026-09-29：和 client 的 rxPkts／pqRecv 對帳（見 client §Q-ACCT）
      BOOST_LOG(info) << "[VIPLE-MPQUIC] §Q-ACCT server " << addr
                      << ": pqSent=" << session->_acctPqSent.load()
                      << " pqRecv=" << session->_acctPqRecv.load()
                      << " retx=" << session->_acctRetx.load()
                      << " spurious=" << session->_acctSpurious.load();
    }
  }

  void QuicListener::statsLoop() {
    // §LOGDROP-1127：§K.10 輸出是 30 秒一次；這裡維持每 5 秒看一次（§K.16 的 cwnd 矯正要看即時值）。
    // 直接在條件變數上等 5 秒，停止時由 stop() 叫醒；原本每 100 ms 醒一次只為了輪詢停止旗標。
    std::unique_lock<std::mutex> lk(_statsMutex);
    while (_statsRunning.load()) {
      if (_statsCv.wait_for(lk, std::chrono::seconds(5), [this] {
            return !_statsRunning.load();
          })) {
        return;
      }
      lk.unlock();
      logStats();
      lk.lock();
    }
  }

}  // namespace quic_server

#endif  // VIPLE_MPQUIC
