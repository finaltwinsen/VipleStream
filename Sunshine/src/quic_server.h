/**
 * @file src/quic_server.h
 * @brief VipleStream MP-QUIC server: QUIC listener + multipath subflow
 *        management for streaming sessions.
 *
 * When MP-QUIC is negotiated, the server opens a QUIC listener on
 * config::stream.mpquic_port. Each streaming session gets a dedicated
 * picoquic connection. Video and audio are sent as QUIC DATAGRAMs
 * (RFC 9221); control uses a reliable QUIC stream (#0).
 *
 * The server drives multipath from its side by probing paths that the
 * client advertises through QUIC path validation (RFC 9443 §5).
 */
#pragma once

#ifdef VIPLE_MPQUIC

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/asio.hpp>

// picoquic uses anonymous-enum typedefs and tag-name typedefs that
// can't be forward-declared cleanly. Just include the full header.
#include <picoquic.h>

#include "audio_heartbeat.h"
#include "quic_audio_starve.h"
#include "quic_session_proof.h"
#include "quic_session_registry.h"
#include "quic_dup_policy.h"  // §Q-DUP
#include "quic_loss_resend.h"  // §Q-RESEND
#include "quic_punch_policy.h"  // §Q-PUNCH
#include "quic_video_backlog.h"  // §Q-STALE-RATE

struct _reed_solomon;

namespace quic_server {

  struct SubflowStats {
    int pathId;
    float rttMs;
    float throughputMbps;
    float lossPercent;
    bool active;
    uint64_t bytesSent;
    uint64_t bytesRecv;
    // §ABR-SHADOW 2026-07-16：delay/throughput 觀測欄位（僅 log，不進
    // 控制迴路）。為下一輪 delay-based ABR 訊號設計累積實測數據——
    // rtt 對 rttMin 的膨脹量是壅塞指標，receiveRate 是對端實收估計。
    float rttMinMs;
    float receiveRateMbps;
  };

  using RecvHandler = std::function<void(uint8_t flowType,
                                         const uint8_t *data, size_t len)>;

  class QuicSession {
  public:
    QuicSession(picoquic_cnx_t *cnx);
    ~QuicSession();

    QuicSession(const QuicSession &) = delete;
    QuicSession &operator=(const QuicSession &) = delete;

    bool sendDatagram(uint8_t flowType, const uint8_t *data, size_t len);

    // §LOGFIX-1215 LD-038：音訊在 QUIC 佇列的進出（給音訊心跳 0x5512 用；任何執行緒都可以讀）。
    // left 與 starving 由 IO 執行緒在 §AUDIO-QSTARVE 取樣時更新（每秒最多一次）。
    struct AudioQueueStats {
      uint64_t queued = 0;  ///< 進了 picoquic 佇列的音訊 datagram 累計
      uint64_t trimmed = 0;  ///< 被 §AUD-Q-TRIM 淘汰的累計
      uint64_t left = 0;  ///< 已離開佇列（交給 picoquic 送出）的累計
      bool starving = false;  ///< §AUDIO-QSTARVE 判定中
    };
    AudioQueueStats audioQueueStats() const {
      AudioQueueStats st;
      st.queued = _dgramQueuedByFlow[2].load(std::memory_order_relaxed);
      st.trimmed = _dgramTrimmedStaleAudio.load(std::memory_order_relaxed);
      st.left = _audioLeftTotal.load(std::memory_order_relaxed);
      st.starving = _audioStarvingFlag.load(std::memory_order_relaxed);
      return st;
    }

    // Scheduler-aware datagram send (picks best path based on strategy)
    // keyFrame：這一個屬於完整畫面（IDR），佇列塞住時不丟（§Q-KEYFRAME-FIRST）
    bool sendDatagramScheduled(uint8_t flowType, const uint8_t *data,
                               size_t len, int scheduler, bool keyFrame = false);

    // §Q-DUP：這場協商了「每條可用路徑各送一份」時設 true（由 stream.cpp 的場次設定帶進來，/resume 換設定時跟著更新或清掉）。
    // 任何執行緒可呼叫，只寫 atomic；true 的那一刻印一次 on。
    void setDupMode(bool on);
    /// §Q-DUP：最通暢那條路徑的排隊時間（微秒）；沒開或沒有合格路徑是 -1
    bool dupShedding() const {
      return _dupMode.load(std::memory_order_acquire) && _dupShedding.load(std::memory_order_relaxed);
    }

    int64_t dupQueueingUs() const {
      return _dupMode.load(std::memory_order_acquire) ? _dupQueueingUs.load(std::memory_order_relaxed) : -1;
    }
    bool dupMode() const {
      return _dupMode.load(std::memory_order_acquire);
    }

    // §Q-PUNCH：這場協商了「加開路徑打洞」時設 true（由 stream.cpp 的場次設定帶進來，/resume 換設定時跟著更新或清掉）。
    // 任何執行緒可呼叫，只寫 atomic；true 的那一刻印一次 on。
    void setPunchMode(bool on);
    bool punchMode() const {
      return _punchMode.load(std::memory_order_acquire);
    }

    // §Q-REINJECT v1.5.172: 對所有 active path 同送同一個 datagram
    // （XLINK SIGCOMM 2021 reinjection 模式）。用於 PATH-SWITCH 後
    // 送 IDR frame，確保至少一條 path 送達。client depacketizer 用
    // sequence number 去重，先到的勝出。
    bool sendDatagramReinject(uint8_t flowType, const uint8_t *data,
                              size_t len);

    // §Q-REINJECT v1.5.172: 判定當前是否在 PATH-SWITCH 後 2 秒
    // reinjection 視窗內。stream.cpp 偵測 IDR frame 時，若此函式回
    // true 就用 sendDatagramReinject 送 IDR shards。
    bool isInReinjectionWindow() const;

    bool sendStream(const uint8_t *data, size_t len);

    // 無 owner 的舊式設定（owner 一律清成 nullptr）。§F3 起 stream.cpp
    // 改走下面帶 owner 的 CAS / 條件清除，這個保留給相容用途。
    void setRecvHandler(RecvHandler handler);

    // §Q-RECVHANDLER-FIX (review)：handler 是否已註冊。stream.cpp 原本
    // 用 process 級 static 旗標守註冊，導致第二條 session 起的新
    // QuicSession 永遠拿不到 handler（QUIC failover/IDR/FEC/ping 全
    // 靜默失效）。改由各 session 自身狀態回報，呼叫端每幀檢查重註冊。
    bool hasRecvHandler() const;

    // §F3 2026-09-23：帶 owner 標記的 handler 管理。owner 是呼叫端
    // （stream.cpp 的 per-session 閘門）的不透明指標，這裡只拿來比對、
    // 絕不解參考。目的：
    //   1. 不重複註冊——呼叫端先比 owner，已是自己就不再裝。
    //   2. teardown 對稱——session 結束只拆「自己裝的」handler，
    //      不會誤拆同一個 client 位址上新 session 剛裝好的 handler。
    // 目前 handler 的 owner；沒有 handler 時回 nullptr。
    const void *recvHandlerOwner() const;

    // CAS 語意：目前 owner 等於 expectedOwner 才換上 (handler, newOwner)。
    // expectedOwner == nullptr 表示「目前必須沒有任何 handler」——用舊式
    // setRecvHandler 裝的匿名 handler 不會被覆蓋。回傳是否換成功。
    bool compareAndSetRecvHandler(const void *expectedOwner,
                                  RecvHandler handler,
                                  const void *newOwner);

    // owner 相符才清除 handler；回傳是否有清掉。
    bool clearRecvHandlerIfOwner(const void *owner);

    // §Q-RECVHANDLER-FIX：IO thread 在 callback 內呼叫 handler，與
    // broadcast thread 的 setRecvHandler 賦值跨執行緒——透過此函式
    // 在鎖內取一份 copy 再於鎖外呼叫，避免 std::function 撕裂讀。
    void invokeRecvHandler(uint8_t flowType, const uint8_t *data, size_t len);

    // §Q-CTRL-FRAMING (ultrareview #6)：stream #0 是位元組流，picoquic 可能把
    // client 連續寫入的多則訊息合成一次 callback、或把一則切成兩段。依標記
    // 切成一則一則再交給 handler（IO 執行緒專用）。
    void feedControlStream(const uint8_t *data, size_t len);

    std::vector<SubflowStats> getStats() const;

    bool isReady() const;

    /// §Q-SESSION-TOKEN（R020）：這條連線出示過相符的場次證明（任何執行緒可讀）
    bool proofVerified() const {
      return _proofVerified.load(std::memory_order_acquire);
    }

    /// §PACE-2D 開場：這條連線已確認過至少一個影像 datagram（picoquic 回報 ACK），
    /// 代表路徑收得到影像，不必再對開場第一張分散送。IO 執行緒寫，送影像執行緒讀。
    bool videoPathConfirmed() const {
      return _videoPathConfirmed.load(std::memory_order_acquire);
    }

    /// §Q-STALL-FALLBACK：最後一次收到 client 任何 QUIC 封包距今多久、ready 了多久（µs；IO 執行緒每次 drain 更新，
    /// 0＝還不知道）。給控制執行緒判斷「QUIC 停了、ENet 還通」
    uint64_t rxAgeUs() const {
      const uint64_t t = _latestRxUs.load(std::memory_order_acquire);
      const uint64_t now = picoquic_current_time();
      return t == 0 || now <= t ? 0 : now - t;
    }
    uint64_t readyAgeUs() const {
      const uint64_t t = _readySinceUs.load(std::memory_order_acquire);
      const uint64_t now = picoquic_current_time();
      return t == 0 || now <= t ? 0 : now - t;
    }

    // Drain all pending datagrams into picoquic — MUST be called from
    // the IO thread only (picoquic is single-threaded).
    void drainPendingToQuic();

  private:
    friend class QuicListener;

    // §Q-CNX-ATOMIC-FIX (review batch 2)：_cnx 僅限 IO 執行緒存取
    // （drainPendingToQuic / picoquicCallback / stop() join 之後）。
    // sender / stats 執行緒一律改讀 _ready——IO 執行緒在 callback_close
    // 寫 nullptr 後 picoquic 隨即 free cnx，跨執行緒讀是 TOCTOU UAF。
    picoquic_cnx_t *_cnx;

    // §Q-CNX-ATOMIC-FIX：連線是否 ready。IO 執行緒在 session 建立時
    // 設 true、偵測到 disconnecting / callback_close / stop() 設 false；
    // 其他執行緒只讀此 atomic，不得 dereference _cnx。
    std::atomic<bool> _ready{false};
    std::atomic<uint64_t> _latestRxUs{0};    // §Q-STALL-FALLBACK：_cnx->latest_receive_time 的快照（IO 執行緒寫）
    std::atomic<uint64_t> _readySinceUs{0};  // §Q-STALL-FALLBACK

    RecvHandler _recvHandler;
    std::vector<uint8_t> _ctrlStreamBuf;  // §Q-CTRL-FRAMING：還沒湊滿的那一則（IO 執行緒專用）
    // §Q-SESSION-TOKEN（R020）：stream #0 開頭的場次證明是否已經判定過（有／沒有都算），以及判定前累積的位元組。
    // 由 listener 在 _sessionMutex 內讀寫（IO 執行緒）
    bool _proofDone = false;
    std::vector<uint8_t> _proofBuf;
    std::atomic<bool> _proofVerified{false};
    std::atomic<bool> _videoPathConfirmed{false};  // §PACE-2D 開場：影像 datagram 已被 ACK
    int purgeVideoFromPath(picoquic_path_t *p);  // §MP-PURGE／§MP-BACKUP-FLIP 共用（IO 執行緒專用）
    int purgeFlowFromPath(picoquic_path_t *p, uint8_t flow);  // §Q-DUP：路徑移出複製集時只清那條（IO 執行緒專用）
    int64_t countQueuedDupFlow(picoquic_path_t *p, uint8_t flow) const;  // §Q-DUP：逐路徑佇列深度實數（IO 執行緒專用）
    int64_t countQueuedVideo() const;  // §Q-GRACE-BOUND（IO 執行緒專用）
    int64_t trimQueuedVideo(int64_t keep);  // §Q-GRACE-BOUND（IO 執行緒專用）
    uint64_t _graceCapLogUs = 0;
    uint64_t _keyFrameLogUs = 0;
    bool _producerInKeyFrame = false;  // 只有影像送出執行緒會碰：上一個送出的影像屬於完整畫面
    const void *_recvHandlerOwner = nullptr; // §F3：_recvHandler 的 owner 標記（僅比對用）
    mutable std::mutex _recvHandlerMutex; // §Q-RECVHANDLER-FIX：保護 _recvHandler / _recvHandlerOwner 跨執行緒讀寫

    // §K.4 fix: video/audio threads enqueue into _pendingQueue;
    // the IO thread drains it via drainPendingToQuic().
    // All picoquic_queue_datagram_frame calls happen on the IO thread.
    struct PendingDgram {
      uint8_t flowType;
      int scheduler;
      bool isStream;          // true → reliable stream #0; false → datagram
      bool reinject;          // §Q-REINJECT v1.5.172: true → 對所有 active path
                              //   同送 datagram（XLINK reinjection 模式，用於
                              //   PATH-SWITCH 後送 IDR 提高送達率）
      std::vector<uint8_t> data;
      unsigned char attempts = 0;  // §Q-DGRAM-RETRY：picoquic 拒收後已重排幾次
      bool keyFrame = false;  // §Q-KEYFRAME-FIRST：屬於完整畫面
      bool keyFrameStart = false;  // §Q-KEYFRAME-FIRST：完整畫面的第一個，前面排著的影像都用不到了
      bool dup = false;          // §Q-DUP：入列當下場次是 dup 模式（影像／聲音），drain 對每條合格路徑各排一份
      uint64_t enqueuedUs = 0;   // §Q-DUP：進 pending 佇列的時刻（µs），逐路徑過期用；0＝不知道
    };
    std::mutex _pendingMutex;
    std::vector<PendingDgram> _pendingQueue;
    void markKeyFrame(PendingDgram &dg, bool keyFrame);  // §Q-KEYFRAME-FIRST（影像送出執行緒專用）
    // §REVIEW-1215 R020：_pendingQueue 有上限，滿了優先丟最舊的 video datagram，避免 producer 無界堆積
    void enqueuePendingLocked(PendingDgram &&item);
    std::atomic<uint64_t> _pendingDropped{0};

    uint16_t _seqCounters[8] = {};  // §Q-PUNCH：flow 5 也要一格（上限留到 8，其他 flow 編號不可直接當索引）

    // Picoquic does not expose a public "get number of paths" API, so we
    // track active path ids ourselves via picoquic_callback_path_available
    // / _suspended / _deleted. Path 0 is always present (the initial cnx
    // path), so we start at 1.
    mutable std::mutex _pathMutex;
    std::vector<uint64_t> _activePaths{0};

    // §Q-STATS-CACHE-FIX (review batch 2)：path quality 快取。
    // picoquic_get_path_quality 只能在 IO 執行緒呼叫（picoquic 單執行緒
    // 約束）；statsLoop 原本直接呼叫會與 ioLoop 並行走訪可能正被刪除
    // 的 path 物件。改由 IO 執行緒在 drainPendingToQuic 的 §K.11 限頻
    // 區塊內更新快取，getStats() 只讀快取。
    mutable std::mutex _statsCacheMutex;
    std::vector<SubflowStats> _statsCache;
    void updateStatsCache();  // 僅限 IO 執行緒呼叫

    // RR cursor for REDUNDANT scheduler (rotates the preferred path so
    // picoquic spreads load across subflows over consecutive frames).
    int _redundantRR = 0;

    // §Q-PATH-SWITCH 2026-05-27: track bestVideoPath transitions for
    // mid-stream diagnostic logging. -2 = uninitialized, -1 = fallback
    // to cnx-level queue (single path), 0+ = picoquic path index.
    int _lastVideoPath = -2;
    // §Q-VIDEOPATH-ID (ultrareview #6)：_lastVideoPath 是 picoquic path 陣列的
    // index，picoquic 刪掉較前面的 path 時會壓縮陣列 → index 指到別條或超界。
    // 另存 unique_path_id，每次 drain 開頭重新換算 index。
    uint64_t _lastVideoPathId = UINT64_MAX;

    // §Q-PATH-SWITCH-STICKY 2026-05-27: bestVideoPath 一旦選定就 sticky，
    // 只在當前路徑不健康時才允許切換。v1.5.163 實測：dwell 時間策略
    // 只延遲震盪不防止震盪 → 改為無條件 sticky。
    // _lastPathSwitchTime 僅用於 diagnostic log。
    uint64_t _lastPathSwitchTime = 0;  // picoquic_current_time() µs
    bool _lastSwitchWasInitial = false;  // §MP-SINGLE-AVAIL：上次切換是 -2／-1 → M

    // §Q-RECOVERY-IDR-FIX (review batch 2)：是否曾經選定過有效 video
    // path（bestVideoPath ≥ 0）。用於區分「初始 path 選定的 -1 → 0」
    // （不可觸發 IDR——見 §Q-IDR-INIT-FIX 啟動期 IDR 風暴教訓）與
    // 「全 path 失效後恢復的 -1 → M」（必須觸發 IDR + reinject 視窗，
    // 否則 client decoder 凍結，R.3 殭屍態）。僅 IO 執行緒
    // （drainPendingToQuic）讀寫，不需同步。
    bool _hadVideoPathBefore = false;

    // §Q-RECOVERY-IDR-FIX：M → -1 轉換的時刻（µs）。-1 → M 恢復時
    // 要求 -1 駐留 ≥1s 才觸發 IDR loop——亞秒級的全 path 抖動（單輪
    // RTO spike、nb_paths 縮放）期間 video 仍經 cnx-level queue 正常
    // 送出，不需要 IDR。僅 IO 執行緒讀寫。
    uint64_t _videoPathLostTime = 0;

    // §Q-PATH-SWITCH-IDR 2026-05-27: bestVideoPath 切換時自動要求 IDR。
    // drainPendingToQuic() 設 flag → stream.cpp video 送出迴圈消費。
    // §Q-STICKY-ESCAPE 2026-07-02: bool 改為 kind——
    //   0 = 無、1 = full（真 failover，10s IDR loop）、
    //   2 = light（escape 主動切往已驗證的更好路徑，2s 短視窗）。
    std::atomic<int> _pathSwitchIdrKind{0};

    // §Q-FAILOVER-CNXQ 2026-05-27: failover 期間改用 cnx-level datagram
    // queue（不用 per-path queue）。picoquic 對剛從 backup 升級的路徑
    // 有 scheduler 排程缺陷——per-path queue 的資料堆積但不被排程發送。
    // 改用 cnx-level queue 讓 picoquic 內部排程器自行路由到可用路徑。
    // Pass 3 / EMERGENCY-PROMOTE / 任何 real failover 切換設 true；
    // 現載流路徑 warm 且過 §Q-CNXQ-WARMUP 時間下限後清除。
    bool _failoverCnxQueue = false;
    // §Q-CNXQ-WARMUP 2026-07-02: cnx-level queue 的最短持續時刻。新
    // path 初始 cwin ~72KB 會騙過 64KB warm 門檻，需要時間下限。
    uint64_t _cnxQueueMinUntil = 0;

    // §Q-STICKY-ESCAPE 2026-07-02: sticky 選路品質逃生門的狀態。
    // 2026-07-01 事故：failover 到 VPN 後乙太恢復，sticky「不死不換」+
    // Pass 1 warm-cwin 門檻（閒置 path 永遠冷）讓視訊留在持續 loss 的
    // VPN 上 86 分鐘。每 500ms 對每條 path 取 nb_losses_found delta，
    // 以 unique_path_id 為 key（防 path 增刪 index 漂移）維護 6 視窗
    // lossy 位元圖。僅 IO 執行緒讀寫。
    struct EscSnap {
      bool used = false;
      uint64_t pathId = 0;
      uint64_t lossSnap = 0;
      uint8_t lossyBits = 0;   // bit0 = 最近視窗是否有 loss
      uint8_t samples = 0;     // 已觀測視窗數（新 path 需滿 6 才可信）
      // §MP-MEASURE 2026-09-30：比例式量測。閒置路徑沒有樣本不等於乾淨
      // （M7：閒置的家用 Wi-Fi「6 視窗零 loss」被選中，接手後立刻崩）。
      uint64_t bytesSnap = 0;
      uint64_t spurSnap = 0;
      uint8_t measuredBits = 0;  // bit0 = 最近視窗樣本數足夠
      uint32_t winPk[6] = {};    // 近 6 視窗送出封包數（估）
      uint32_t winLoss[6] = {};  // 近 6 視窗真實 loss（扣 spurious）
      // §Q-SEVERE-ESCAPE：同一段的位元組版本。winPk 是「位元組 ÷ MTU」估的，小封包（音訊）多時會少算，
      // 只適合拿兩條路徑互比；絕對門檻要用這組
      uint64_t lostBytesSnap = 0;
      uint64_t winBytes[6] = {};
      uint64_t winLostBytes[6] = {};
      uint8_t winPos = 0;
      uint64_t availSinceUs = 0;  // §MP-SINGLE-AVAIL 寬限起點
      uint64_t leftBadUs = 0;  // §Q-SEVERE-ESCAPE：上次因為太糟而離開它的時刻
    };
    /// §Q-SEVERE-ESCAPE：影像路徑爛掉時的備援（索引；−1＝沒有）。IO 執行緒、持 picoquic 鎖
    int pickLastResortPath(uint64_t nowUs) const;
    EscSnap _escSnaps[16] {};
    uint64_t _severeFromId = 0;  // §Q-SEVERE-ESCAPE：上次從哪條換到哪條（path id）、什麼時候（0＝沒有要追蹤的）
    uint64_t _severeToId = 0;
    uint64_t _severeAtUs = 0;
    uint64_t _severeBouncedUs = 0;  // 換過去的那條其實已經斷了、又被帶回壞的那條的時刻
    uint64_t _lastEscapeEval = 0;      // 上次評估時刻（500ms 節流）
    int _escapeStreak = 0;             // 連續滿足逃生條件的輪數
    uint64_t _escLastCandidateId = 0;  // streak 綁定的候選 path id
    uint64_t _lastEscapeSwitch = 0;    // escape 專屬 30s 冷卻
    uint64_t _escNoCandWarn = 0;       // 「無候選」log 節流
    uint64_t _schedDiagLastUs = 0;      // §MP-SCHED-DIAG 節流
    int _schedPrev[8][4] = {};
    bool _escapeIdrLight = false;      // 本輪切換使用 light IDR

    // §Q-ABR-FLOOR-ESCAPE (Fix C): stream.cpp ABR 執行緒設，IO 執行緒
    // 的 escape 評估消費。true = 放寬 hysteresis（streak 1、免 30s 冷
    // 卻；候選品質與 10s 駐留不放寬）。
    std::atomic<bool> _pathReevalRequested{false};
  public:
    // stream.cpp 調用：若 bestVideoPath 切換過則回非 0 並清除 flag。
    // 回傳值 = IDR kind（1=full 10s loop、2=light 2s 視窗）。
    int consumePathSwitchIdr() {
      return _pathSwitchIdrKind.exchange(0, std::memory_order_acq_rel);
    }

    // §Q-ABR-FLOOR-ESCAPE (Fix C): ABR 在 floor-stuck（低檔 + 持續
    // loss ≥30s）時呼叫，請求 MP-QUIC 層重評估視訊路徑。
    void requestPathReevaluation() {
      _pathReevalRequested.store(true, std::memory_order_release);
    }

    // §ABR-QSTALE-FEEDBACK 2026-07-16：把 §Q-STALE 在 server 端丟棄的
    // video datagram 量回饋給 ABR。07-15 事故：DERP 窄路徑（2-3Mbps）
    // 上 §Q-STALE 以「整幀」為單位丟掉 ~85% video，client 的整幀跳號
    // 只發 RFI 不發 FEC status → run_abr_aimd 看不到 99% 丟失，
    // bitrate 釘死 max。server 自己丟的量是下行壅塞最直接的證據。
    // ABR 執行緒（持 abrMutex）每輪 consume；exchange 語意讓視窗自動
    // 對齊「上次 AIMD 輪至今」。
    uint64_t consumeStaleDropsForAbr() {
      return _staleDropsForAbr.exchange(0, std::memory_order_acq_rel);
    }

    // §ABR-DELIVERED：對方最近約半秒實際收到多少（kbps，含補償、標頭與音訊）；還沒量到是 0
    int deliveredKbps() const {
      return _deliveredKbps.load(std::memory_order_relaxed);
    }

    // §Q-SELF-IDR：佇列塞住、開始丟影像了，還沒排進新的完整畫面。取走後回 false，直到下一次斷掉（最多每秒一次）
    bool takeVideoBroken() {
      return _videoBrokenFlag.exchange(false, std::memory_order_acq_rel);
    }

    // §ABR-RAMP-GATE 2026-07-16：近 windowUs 內是否觀測過 QUIC 壅塞
    // （cwin 滿的 backpressure 或 §Q-STALE 丟棄）。ABR 用來凍結零丟包
    // 回升——§Q-STALE-SAFETY-VALVE 的 3s grace 期間丟棄暫停，但
    // backpressure 持續刷新，不會出現誤回升空窗。recency 設計只寫
    // 不清，時間窗自動過期，session 收尾不會把回升凍死。
    bool isRecentlyCongested(uint64_t windowUs = 2000000) const {
      uint64_t now = picoquic_current_time();
      uint64_t bp = _lastBackpressureUs.load(std::memory_order_acquire);
      uint64_t sd = _lastStaleDropUs.load(std::memory_order_acquire);
      return (bp != 0 && now - bp < windowUs) ||
             (sd != 0 && now - sd < windowUs);
    }
  private:

    // §K.7 diag: datagram queue/send 計數器
    std::atomic<uint64_t> _dgramQueued{0};
    std::atomic<uint64_t> _dgramPushed{0};
    std::atomic<uint64_t> _dgramDroppedStale{0};
    std::atomic<uint64_t> _dgramPendingPeak{0};
    // §Q-ACCT：picoquic 連線層級計數的快照（IO 執行緒寫、統計執行緒讀）
    std::atomic<uint64_t> _acctPqSent{0}, _acctPqRecv{0}, _acctRetx{0}, _acctSpurious{0};
    // §Q-ACCT：影像資料 shard 逐序號的最終狀態（0 未見、1 已排入、2 已確認、3 判遺失、
    // 4 誤判遺失）。只在 IO 執行緒存取；session 關閉時列出 3 與 1 的序號，和 client 的
    // `§Q-ACCT skip seq=` 對帳。
    std::vector<uint8_t> _acctSeqState = std::vector<uint8_t>(65536, 0);
    uint64_t _acctDgAcked = 0, _acctDgLost = 0, _acctDgSpurious = 0;
    void acctMark(const uint8_t *dgram, size_t len, uint8_t state);
    void acctDump(bool closing);
    // 統計行的節流（只在 IO 執行緒存取）
    uint64_t _acctDumpUs = 0, _acctPrintedUs = 0, _acctDumpedLost = 0, _acctDumpedSpurious = 0;
    uint64_t _drainLogUs = 0, _drainLogLosses = 0;

    // §ABR-QSTALE-FEEDBACK：ABR 專用 consume 計數器。不重用
    // _dgramDroppedStale——它是累積診斷值且會在 §Q-GRACE-FIX 新
    // episode 時歸零，delta 會失真。IO 執行緒 ++，ABR 執行緒 exchange。
    std::atomic<uint64_t> _staleDropsForAbr{0};
    std::atomic<uint64_t> _lastBackpressureUs{0};  // IO 執行緒 drain 判定 backpressure 時刷新
    std::atomic<uint64_t> _lastStaleDropUs{0};     // IO 執行緒 §Q-STALE 丟棄時刷新

    // §Q-STALE 2026-05-27: approximate picoquic video queue depth tracking.
    // 防止 picoquic datagram queue 無限堆積。server 以 120-156fps 編碼
    // 但 picoquic 只能送 ~60fps → 差額 FIFO 堆積 → 200K+ datagrams →
    // client 看到 2 分鐘前的畫面 → 滑鼠「慢半拍、越來越差」。
    // approxVideoQueueDepth 用 bytes_sent delta 估算 picoquic 已送量，
    // 超過 MAX 就丟棄多餘 video datagram 不入 picoquic queue。
    int64_t _approxVideoQueueDepth = 0;
    uint64_t _lastTotalBytesSent = 0;
    // §Q-STALE-DGLEN（2026-11-18）：估計值的換算單位＝這一場影像 datagram 實際的線上大小（payload＋約 32 B 封包開銷）。
    // 原本寫死 1420：經 VPN 的場次 client 把影像封包縮成 1024（線上約 1076 B），每送 4 個只扣 3 個，估計值每秒
    // 虛增數百；再加上整數除法每次 drain 丟掉餘數。grace 期間沒有人看這個值，grace 一結束就超過
    // 飢餓門檻，佇列明明是空的卻把影像整批丟掉 3 秒（到 SAFETY-VALVE 才停），然後 grace 500 個
    // drain、再來一次：11-18 遠端 2D 實測每 14 秒停格一次、碼率被 ABR 壓到 1.5 Mbps 再爬回去（糊→清→糊）。
    uint32_t _videoDgramWireLen = 1420;
    uint64_t _sentBytesCarry = 0;      // 還沒換算成 datagram 個數的已送位元組
    uint64_t _lastStaleVerifyUs = 0;   // 上次實際數佇列（飢餓分支丟棄前的查核）的時間
    // §Q-STALE-RATE：實際的丟棄門檻照產出速率換算（quic_video_backlog.h）；這個固定值只剩 §K.16-BBR-REVIVE 在用
    static constexpr int64_t MAX_VIDEO_QUEUE_DEPTH = quic_video_backlog::BLOCKED_FLOOR;
    quic_video_backlog::delivery_rate_t _deliveryRate;  // 只有 IO 執行緒會碰
    std::atomic<int> _deliveredKbps{0};
    std::atomic<bool> _videoBrokenFlag{false};  // §Q-SELF-IDR
    std::atomic<bool> _parityHeld{false};  // §Q-PARITY-HOLD：IO 執行緒寫、送出執行緒讀
    quic_video_backlog::parity_hold_t _parityHold;  // 只有 IO 執行緒會碰
    quic_video_backlog::broken_t _videoBroken;  // §Q-SELF-IDR（只有 IO 執行緒會碰）
    quic_video_backlog::limits_t _videoBacklog;  // 只有 IO 執行緒會碰

    // §Q-STALE-STARVE 2026-07-17：pacing 飢餓型無條件淘汰門檻。
    // 07-17 晚間 lag 事故：BBR bw_lo 自陷讓 pacing 掐死輸出，
    // inFlight=0、cwnd 未滿 → quicBackpressured 恆假 → §Q-STALE
    // 不觸發，video 佇列 20 秒 1471→8652 無界成長（秒級畫面延遲）。
    // 佇列深過 quic_video_backlog 的 starved()（下限 240 個）就不看
    // backpressure 直接淘汰。

    // §K.16-BBR-REVIVE 2026-07-17：BBR 崩塌偵測狀態（連續兩次
    // 500-drain 取樣成立才觸發 reset；10 秒限頻）。
    int _bbrCollapseSamples = 0;
    uint64_t _lastBbrReviveUs = 0;

    // §Q-PATH-SWITCH-FLUSH 2026-05-27: PATH-SWITCH 後寬限期計數器。
    // 非零期間 §Q-STALE 不丟 video datagram，確保 IDR 通過。
    int _pathSwitchGraceCycles = 0;
    // §Q-GRACE-CAP (ultrareview #6)：grace 連續生效的起點。換路週期介於 5 s 與
    // grace 長度之間時，每次都開新 episode 重設 grace → §Q-STALE 永遠停用。
    // grace 已連續生效超過 GRACE_REARM_MAX_US 時不准再重設，讓它自然倒數到 0
    //（不強制結束：靜態畫面時 drain 少，單次 grace 本來就可能撐超過 20 s）。
    uint64_t _graceActiveSinceUs = 0;

    // §Q-STALE-SAFETY-VALVE v1.5.181: video stall 偵測計時器。
    // 當 §Q-STALE 持續丟棄 video 超過 3 秒，表示陷入死亡螺旋
    // （沒有 PATH-SWITCH → grace 不重設 → 永遠丟棄）。
    // 安全閥重設 approxVQ + 恢復 grace 來打破循環。
    uint64_t _staleStallStart = 0;

    // §K.9-PMTUD-FIX 2026-07-16：MTU boost 黑名單（unique_path_id）。
    // 某 path 一旦觀測到 nb_mtu_losses>0，永久停止對它強制 send_mtu=1500，
    // 讓 picoquic 的 reset_path_mtu + PMTUD（required）收斂真實 MTU。
    // 僅 IO 執行緒（drainPendingToQuic）存取，無鎖需求。
    std::unordered_set<uint64_t> _mtuBoostBlocked;

    // §K.9-PAROLE 2026-07-17：boost 假釋制。07-17 事故證實 nb_mtu_losses
    // 的遞增條件在 RACK 支配的路徑上實質聾了 60 秒（只計「丟失包長度
    // 精確 ==send_mtu」或 PTO；coalesced 1281-1499B 黑洞包一律不計，
    // 而 boost 鎖 1500=mtu_max 又讓 PMTUD probe 永不發送）。改為正向
    // 確認：path 首次被 boost 納管時記錄時刻，1.5 秒內沒觀測到任何
    // ≥1300B 封包被 ACK（picoquic path->max_acked_packet_size），就
    // 撤銷 boost + reset_path_mtu + 黑名單，交還 PMTUD（required）。
    // 真 1500 路徑上 video 大包毫秒級就會被 ACK，不受影響；誤撤銷的
    // 代價只是 PMTUD 花幾個 RTT 探回 1500。僅 IO 執行緒存取。
    std::unordered_map<uint64_t, uint64_t> _mtuBoostParoleStartUs;
    static constexpr uint64_t MTU_PAROLE_TIMEOUT_US = 1500000;   // 1.5s（遠端 RTT 300ms ≈ 5 RTT）
    static constexpr size_t MTU_PAROLE_CONFIRM_LEN = 1300;       // > Tailscale/DERP 1280
    // §K.9-PAROLE-IDLE：路徑累計送量低於此值（約一張 IDR）視為閒置，
    // 假釋時鐘不啟動——standby 路徑沒送過大包，不能當黑洞證據。
    static constexpr uint64_t MTU_PAROLE_MIN_SENT_BYTES = 65536;

    // §AUD-Q-TRIM 2026-07-17：audio datagram 佇列 stale 淘汰上限。
    // audio 豁免 §Q-STALE（丟 video 的邏輯），但在窄路徑壅塞時會在
    // picoquic cnx FIFO 無上限積壓數秒、再以 2.4× 實時排空吃滿頻寬
    //（07-17 事故：93→715 dgram/s、2.03Mbps，把 video 擠到餓死）。
    // 每次 drain 完把 audio 佇列修剪到最新 75 個（HQ 5ms + 4+2 parity
    // ≈ 300 dgram/s → 約 250ms），從最舊端淘汰——遲到 250ms 的 audio
    // 本來就沒有播放價值。
    static constexpr size_t AUDIO_QUEUE_MAX_DEPTH = 75;
    std::atomic<uint64_t> _dgramTrimmedStaleAudio{0};
    // §AUDIO-QSTARVE 2026-12-06：音訊入隊卻送不出去的偵測（只在 IO 執行緒 drain 內使用）
    AudioStarveDetector _audioStarve;
    // §LOGFIX-1215 LD-038：上面那個偵測的取樣結果，公開給其他執行緒讀（audioQueueStats）
    std::atomic<uint64_t> _audioLeftTotal{0};
    std::atomic<bool> _audioStarvingFlag{false};

    // §Q-GRACE-FIX 2026-05-27 (v1.5.172): per-failover-episode grace
    // 重設邏輯。原版每次 PATH-SWITCH 都重設 grace → 振盪期間 grace
    // 永不過期 → §Q-STALE 失效。改為「同 episode 內振盪不續命」。
    uint64_t _failoverEpisodeStartTime = 0;

    // §Q-REINJECT-WINDOW 2026-05-27 (v1.5.172 bug fix)：reinject 視窗
    // 只在「真正的 failover 切換」開（_lastVideoPath ≥ 0 → 新 path ≥ 0）。
    // 不能用 _lastPathSwitchTime，因為連線剛建立時的初始 path 選定
    // （-2 → -1 → 0）也會觸發 PATH-SWITCH 邏輯，誤把 reinject 開了
    // → IDR 推到所有 standby path 的 picoquic queue → 堆積塞爆。
    // §Q-PERF：atomic——IO 執行緒在 drain 內寫入，video 執行緒經
    // isInReinjectionWindow()（stream.cpp 每 frame）讀取，裸 uint64_t
    // 是跨執行緒 data race（與 _pathSwitchIdrNeeded 同型問題）。
    std::atomic<uint64_t> _reinjectWindowUntil{0};

    // §Q-PROMOTE-DEBOUNCE 2026-05-27: 防止 Pass 3 emergency-promote
    // 對同一 path 在短時間內重複呼叫。picoquic_set_path_status 是
    // async，期間 path 仍顯示 backup，會觸發 Pass 3 連續多次 promote。
    uint64_t _lastEmergencyPromoteTime = 0;
    uint64_t _lastEmergencyPromotedId = UINT64_MAX;

    // §K.10 diag: per-flow 計數器 (index = flowType: 0=unused, 1=video, 2=audio, 3=control；
    // §Q-PUNCH 的 5 也放得下，陣列開到 8；logStats 只印 1..3 不變）
    std::atomic<uint64_t> _dgramQueuedByFlow[8]{};
    std::atomic<uint64_t> _dgramFailedByFlow[8]{};
    std::atomic<uint64_t> _dgramRequeuedByFlow[8]{};  // §Q-DGRAM-RETRY：失敗後放回 pending 佇列
    std::atomic<uint64_t> _dgramDroppedByFlow[8]{};   // §Q-DGRAM-RETRY：重排上限用完／不可重排的最終丟棄
    std::atomic<uint64_t> _bytesByFlow[8]{};
    // 上次 stats snapshot（用於計算 delta 速率）
    uint64_t _prevBytesByFlow[8] = {};
    std::chrono::steady_clock::time_point _prevStatsTime = std::chrono::steady_clock::now();
    // §LOGDROP-1127：§K.10 paths 行只印有變化的路徑；這裡記上一次每條 path 的摘要（0.0Mbps 的路徑
    // 只要狀態沒變就不再印）。索引＝stats[i].pathId 對應的位置。
    std::vector<std::string> _prevPathSig;

    // §Q-DUP：逐路徑複本的深度與累計（只有 IO 執行緒會碰，key 都是 unique_path_id，
    // picoquic 刪路徑壓縮陣列時 index 會漂移、id 不會）。counter 是整場累計，給 10 秒彙總行用。
    std::atomic<bool> _dupMode{false};
    std::atomic<bool> _punchMode{false};  // §Q-PUNCH
    quic_punch_policy::host_limiter_t _punchLimiter;  // §Q-PUNCH：限流狀態，只有 IO 執行緒會碰
    std::atomic<bool> _dupShedding{false};  // 塞車正由減量處理，自動碼率先不降
    std::atomic<int64_t> _dupQueueingUs{-1};  // 最通暢那條的排隊時間（給自動碼率），沒有合格路徑是 -1
    uint64_t _dupCutLogUs = 0;  // §Q-DUP-CUT：上次印開關的時刻（只有 IO 執行緒會碰）
    uint64_t _dupOpenedUs = 0;                 // 複製集第一次有路徑的時刻
    struct DupPathState {
      uint64_t id = 0;
      int64_t depthVideo = 0;   // 這條路徑佇列裡的影像複本（drain 開頭實數，本批排入時遞增）
      int64_t depthAudio = 0;
      uint64_t copies = 0;      // 成功排進這條路徑的複本累計
      uint64_t capDrops = 0;    // 這條路徑深度到上限、跳過的複本累計
      uint64_t expiredDrops = 0;  // 這條路徑因過期跳過的複本累計
      uint64_t lastCopyUs = 0;    // 上次排進這條的時刻（KEEP_WARM 用）
      uint64_t lightSkips = 0;    // §Q-DUP LIGHT：非關鍵幀在這條（非主載）故意不送的累計（不是丟，log 用）
      uint64_t standbySkips = 0;  // §CELL-BIND：非關鍵幀在這條 standby（計量）路徑故意不送的累計（不是丟，log 用）
    };
    std::unordered_map<uint64_t, DupPathState> _dupPaths;
    // §Q-RESEND：被判遺失的影像 datagram。callback 只收下來，下一輪 drain 才排進 picoquic
    // （callback 是在 picoquic 組封包的途中呼叫的）。只有 IO 執行緒會碰。
    quic_loss_resend::policy_t _resendPolicy;
    std::vector<std::vector<uint8_t>> _resendQueue;
    struct {
      uint64_t lost = 0, sent = 0, acked = 0, late = 0, repeated = 0, budget = 0, noPath = 0;
    } _resendStats;
    uint64_t _resendLogUs = 0;
    uint64_t _resendLoggedLost = 0;
    void noteVideoLost(const uint8_t *dgram, size_t len, uint64_t sentUs);
    void flushResends();
    std::vector<uint64_t> _dupPrevEligibleIds;  // 上一輪 drain 的複製集（判「還有另一條在送」與集合變動）
    uint64_t _dupAllDropped = 0;                 // 所有合格路徑都丟了的同一段（真的丟）累計
    uint64_t _dupLogUs = 0;                      // §Q-DUP 10s 行的節流
    uint64_t _dupCountUs = 0;                    // 上次實數逐路徑佇列的時刻
    std::vector<uint64_t> _dupPromotedIds;       // 已經從備援改成可用的路徑：每條只改一次，之後對方標備援就照對方的
    std::vector<uint64_t> _dupSeenAvailIds;      // §CELL-BIND：drain 看過 available 的路徑（之後又被標 backup = 對方有意，latch 用）
    std::vector<uint64_t> _dupStandbyIds;        // §CELL-BIND：對方標 backup 的計量路徑（latch 後 picoquic 端保持 available，只收關鍵幀與聲音）
    std::vector<std::pair<uint64_t, uint64_t>> _dupStatusSeq;  // §CELL-BIND：每條路徑上次看到的 status_sequence_to_receive_next（分辨對方訊框與 host 自己升回 available）
    quic_dup_policy::delivered_total_t _dupDelivered;
    quic_dup_policy::light_mode_t _dupLight;  // §Q-DUP LIGHT 狀態機（只有 IO 執行緒會碰；dup 關著時在 drain 裡 reset）
    // §Q-DUP LIGHT：FEC 群組開始時的決定快照（LIGHT 與否、主載是誰、群組裡是否出現過關鍵幀）。
    // 同一群組的資料與 parity 用同一份，中途切換狀態或主載時不會一半在這條一半在那條解不回來。
    // §Q-DUP-CUT：cutaway 與存活路徑也進快照，同群組的 shard/parity 不會一半有存活路複本、一半沒有。
    struct DupGroupSnap {
      bool valid = false;
      uint16_t baseSeq = 0;
      bool light = false;
      uint64_t primaryId = 0;
      bool hasPrimary = false;
      bool anyKey = false;
      bool cut = false;                 // §Q-DUP-CUT：這組開始時主路靜默、要同時送存活路徑
      uint64_t cutSurvivorId = 0;       // §Q-DUP-CUT 存活路徑 id
    };
    DupGroupSnap _dupGroupSnap;
    unsigned _dupRampSeq = 0;  // 加量試探：每四個群組挑幾個多送一份（見 light_mode_t::ramp_quarters）

    // §5b FEC: video datagram RS encoding (4 data + 2 parity)
    struct FecGroupState {
      std::vector<uint8_t> payloads[4];
      uint16_t seqs[4] = {};
      int count = 0;
      uint16_t baseSeq = 0;
      bool dup = false;  // §Q-DUP：這組開始時場次是不是 dup 模式，parity 要跟資料用同一份
    };
    FecGroupState _fecGroup;
    ::_reed_solomon *_fecRs = nullptr;
    void flushFecParity(int scheduler);
  };

  class QuicListener {
  public:
    QuicListener();
    ~QuicListener();

    QuicListener(const QuicListener &) = delete;
    QuicListener &operator=(const QuicListener &) = delete;

    /**
     * Start the QUIC listener.
     * @param port       UDP port to bind
     * @param certPath   PEM certificate path
     * @param keyPath    PEM private key path
     * @return true on success
     */
    bool start(uint16_t port,
               const std::string &certPath,
               const std::string &keyPath);

    void stop();

    bool isRunning() const { return _running.load(); }

    /**
     * Get the active session for a given client address, or nullptr.
     * §T55：unprovenSessionsOnIp 是這個 IP（正規化後）上「沒有協商場次證明」的串流場次數，
     * 由 stream.cpp 在拿 _sessionMutex 之前算好傳入（鎖序 quic_f3_mutex → _sessionMutex）。
     * 兩個以上才不猜（回 nullptr）；零或一個時選最後登記的舊 client 連線，較舊的移出登記。
     * Thread-safe.
     */
    std::shared_ptr<QuicSession> getSession(
        const boost::asio::ip::address &clientAddr,
        std::size_t unprovenSessionsOnIp);

    /**
     * §Q-SESSION-TOKEN（SV-R020）：場次用「自己的證明識別（stream.cpp 的閘門指標）」查 QUIC 連線。
     * 協商了場次證明的場次走這條，不再靠來源 IP；同一 NAT 後面的兩台 client 各自對到自己的場次。
     * Thread-safe（取 _sessionMutex）。
     */
    std::shared_ptr<QuicSession> getSessionFor(const void *proofOwner);

    /**
     * §M01-D A2 2026-09-23：把 qs 從 session map 退役（以 value 比對，
     * 找到就 erase 並設 _ready=false）。Thread-safe（取 _sessionMutex）。
     *
     * 用途：被同一 client 的新 /resume、/launch 取代的 stream session，
     * 它的 QUIC 連線屬於已死的 client；map 只以 IP 當 key，留著會被
     * 同 IP 的新 session 用 getSession() 撿走。
     *
     * 刻意不 close、不碰 _cnx（_cnx 僅限 IO 執行緒，§Q-CNX-ATOMIC-FIX）：
     * cnx 交給 picoquic 的 idle timeout 回收；之後的 callback 以 _cnx 走訪
     * map 找不到它，自然變成 no-op（與同 IP 重連被擠出的舊連線相同）。
     * IO 執行緒只在 _sessionMutex 內 drain map 裡的 session，erase 之後
     * 不會再碰它。
     * @return 是否在 map 中找到並移除。
     */
    bool retireSession(const std::shared_ptr<QuicSession> &qs);

    /**
     * Called when a new QUIC session is accepted (after handshake).
     */
    using SessionCallback = std::function<void(std::shared_ptr<QuicSession>)>;
    void setSessionCallback(SessionCallback cb);

    /**
     * §Q-SESSION-TOKEN（R020）：登記一個要求場次證明的 RTSP 場次（owner＝stream.cpp 的閘門指標，只拿來比對）。
     * 之後從 rtspAddr 這個 IP 來的 QUIC 連線要先在 stream #0 送出相符的證明才登記成場次連線、才送影像。
     * 證明在場次期間一直有效（client 整場只連一次 QUIC，但 server 不假設），場次結束時 dropSessionProof 撤銷。
     * Thread-safe（取 _sessionMutex）。
     */
    void expectSessionProof(const void *owner,
                            const boost::asio::ip::address &rtspAddr,
                            const quic_session_proof::proof_t &proof,
                            bool cert_bound = false);
    void dropSessionProof(const void *owner);

    // Log aggregate stats for all sessions (called periodically)
    void logStats();

    /**
     * §PERF-1113（審查 05 第 4 項）：叫醒 IO 執行緒，讓它馬上把各 session 的 _pendingQueue 送進 picoquic，不必等
     * select 的 1 ms 逾時或下一個入站封包。任何執行緒；送出端把一批 datagram 入列完之後呼叫一次（不要每個 datagram
     * 都叫）。喚醒用的 socket 沒建成時是 no-op，行為退回原本的 1 ms 輪詢。
     */
    void wake();

  private:
    void ioLoop();

    static int picoquicCallback(picoquic_cnx_t *cnx,
        uint64_t stream_id, uint8_t *bytes, size_t length,
        picoquic_call_back_event_t fin_or_event,
        void *callback_ctx, void *stream_ctx);

    // §Q-SESSION-TOKEN：舊 client（沒證明）依 IP 登記；驗證過的依場次識別登記（呼叫端持有 _sessionMutex；IO 執行緒）
    void storeLegacySessionLocked(const std::string &key, const std::string &raw,
                                  const std::shared_ptr<QuicSession> &session);
    void storeProofSessionLocked(const void *owner, const std::string &key, const std::string &raw,
                                 const std::shared_ptr<QuicSession> &session);
    // §Q-SESSION-TOKEN：stream #0 的資料（先處理開頭的場次證明，其餘交給 feedControlStream；IO 執行緒）
    void onControlStream(picoquic_cnx_t *cnx, const uint8_t *bytes, size_t length);
    // §Q-SESSION-TOKEN：關掉等太久還沒送證明的連線（IO 執行緒）
    void expirePendingProofs(uint64_t nowUs);

    // §Q-PUNCH：打洞要求與背景工作，全部只在 IO 執行緒呼叫（callback 與 ioLoop 同一條執行緒，
    // 不需要另外的鎖；等待與重送都在 ioLoop 的節拍裡做，不在 callback 裡睡）。
    struct PunchJob {
      bool active = false;
      bool waitingExt = false;   // 等 host 對外位址（STUN）查到
      bool rspSent = false;
      bool ackLogged = false;
      std::shared_ptr<QuicSession> session;
      std::array<std::uint8_t, quic_punch_policy::kNonceLen> nonce{};
      std::uint32_t clientIpv4Host = 0;
      std::uint16_t clientPortHost = 0;
      std::uint64_t startedUs = 0;
      std::uint64_t nextProbeUs = 0;
      int probesSent = 0;
    };
    void handlePunchReq(picoquic_cnx_t *cnx, const std::uint8_t *payload, size_t len);
    bool sendPunchRsp(const PunchJob &job);
    bool startPunchStunQuery(std::uint64_t nowUs, std::intptr_t sock);
    void completePunchJobsWithExt(std::uint64_t nowUs);
    void failWaitingPunchJobs(const char *reason, std::uint64_t nowUs);
    void servicePunchJobs(std::uint64_t nowUs, std::intptr_t sock);
    bool handlePunchStunPacket(const std::uint8_t *data, size_t len, std::uint64_t nowUs, std::intptr_t sock);
    bool handlePunchProbePacket(const std::uint8_t *data, size_t len,
                                const struct sockaddr_storage &peer, std::intptr_t sock);
    [[nodiscard]] bool punchWorkPending() const;

    picoquic_quic_t *_quic = nullptr;
    std::thread _ioThread;
    std::atomic<bool> _running{false};
    // §REVIEW-1103：IO 執行緒建 socket／bind 的結果（0＝還沒做完、1＝成功、-1＝失敗），
    // start() 等它，bind 失敗就回 false，不再把一個 IO 執行緒已經退出的 listener 當成執行中。
    std::atomic<int> _bindState{0};

    std::mutex _sessionMutex;
    // §Q-SESSION-TOKEN（SV-R020）：已驗證的連線以證明的場次識別（owner）為 key；舊 client 才依 IP 查，
    // 同一 IP 多筆候選不互蓋，查詢時依場次數決定要不要猜。cnx 也對得到（for 回呼）。
    quic_session_registry::registry_t<std::shared_ptr<QuicSession>, picoquic_cnx_t *, const void *> _sessions;
    // §T55：getSession() 可能在其他執行緒挑最新候選、把較舊的移出登記；_cnx 只能在 IO 執行緒清，
    // 被移出的先放這裡，等 IO 迴圈（或 stop join 後）清掉 _cnx（_sessionMutex 保護）
    std::vector<std::shared_ptr<QuicSession>> _evictedSessions;

    // §Q-SESSION-TOKEN（R020）：要求證明的場次（_sessionMutex 保護）
    struct ProofExpect {
      const void *owner;
      std::string key;  // RTSP 對端 IP（normalizeAddrStr 之後，跟舊 client 的 _sessions key 同格式）
      quic_session_proof::proof_t proof;
      bool cert_bound = false;  // v2：證明綁了 QUIC 憑證指紋，僅供 log／診斷
    };
    std::vector<ProofExpect> _proofExpect;

    // §Q-SESSION-TOKEN：握手完成、還在等證明的連線（_sessionMutex 保護；cnx 只在 IO 執行緒使用）。
    // 這些連線不在 _sessions：getSession 找不到、不送影像，也不會擠掉同 IP 已在串流的連線
    struct PendingProof {
      std::shared_ptr<QuicSession> session;
      std::string key;
      std::string raw;
      uint64_t readyUs;
    };
    std::unordered_map<picoquic_cnx_t *, PendingProof> _pendingProof;

    // §Q-PUNCH（全部只在 IO 執行緒讀寫；_punchStun 在 start() 建立，位址由背景查 DNS 的執行緒填）：
    // host 對外位址用 QUIC 監聽 socket 本身查（同一條 socket 才有同一個 NAT 映射），結果快取 20 秒。
    PunchJob _punchJobs[8];
    bool _punchExtValid = false;
    std::uint32_t _punchExtIpHost = 0;
    std::uint16_t _punchExtPortHost = 0;
    std::uint64_t _punchExtAtUs = 0;
    bool _punchStunPending = false;
    std::array<std::uint8_t, 12> _punchStunTxn{};
    std::uint64_t _punchStunSentUs = 0;
    int _punchStunResends = 0;
    struct PunchStunServer {
      std::atomic<bool> stop{false};
      std::atomic<bool> valid{false};  // true 之後 addr 不再改
      struct sockaddr_in addr{};
    };
    std::shared_ptr<PunchStunServer> _punchStun;
    std::intptr_t _listenSockForPunch = -1;  // ioLoop 綁好監聽 socket 後寫、結束前清；只有 IO 執行緒碰

    // §PERF-1113：喚醒用的 loopback UDP socket（自己連自己；IO 執行緒建立與關閉、把它放進 select 的讀取集合）。
    // -1＝沒有。_wakeMutex 包住 wake() 的 send 與 IO 執行緒的關閉，關掉之後不會有人還對舊的 handle 送
    std::mutex _wakeMutex;
    std::intptr_t _wakeSock = -1;

    SessionCallback _sessionCallback;
    uint16_t _port = 0;

    // Periodic stats logging
    std::thread _statsThread;
    std::atomic<bool> _statsRunning{false};
    std::mutex _statsMutex;
    std::condition_variable _statsCv;
    void statsLoop();
  };

  // Global listener instance (created by stream.cpp when MP-QUIC is active)
  inline QuicListener *g_listener = nullptr;

}  // namespace quic_server

#endif  // VIPLE_MPQUIC
