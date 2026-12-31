/**
 * @file src/vr/vr_multilink.h
 * @brief VipleStream 2.0 §VR-MULTILINK：VR session 的多連線（每張 client 網卡一條）。
 *
 * 每條連線有自己的影像／音訊 UDP socket（綁在 client 配對到的 server 位址、埠由系統配）、自己的影像送出
 * 佇列與執行緒；所有連線共用一條接收執行緒（PING／PONG、加密的追蹤資料報）。
 *
 *   - 影像：stream.cpp 的影像執行緒把每一批封包複製進每條可用連線的佇列就返回，不會被任何一條鏈路
 *     卡住。送出執行緒用非阻塞送出；批次超過期限（預設兩個幀週期）還沒送完就丟，並回報飽和偵測。
 *   - 音訊：音訊執行緒直接在每條連線的音訊 socket 非阻塞送出（量很小，不排隊）。
 *   - 追蹤：client 把 0x5506 加密後在每條連線各送一份；這裡以 seq 去重後交給 stream.cpp 的處理函式
 *     （它再以 sampleId 與 ENet 那一份去重）。
 *   - 存活：client 每 250 ms 在每條連線送 PING，server 回 PONG；client 收得到 PONG 的連線才會在 PING 裡
 *     帶 CONFIRMED。最近 2 s 內收過 CONFIRMED 的連線才算可用（兩個方向都通）。
 *
 * 只要有一條連線可用，stream.cpp 就不再走原本的單一路徑送影像與音訊；全部連線都不可用時自動退回。
 * 沒有協商多連線的 session 不會建立這個物件（不變式 5）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include "src/crypto.h"
#include "vr_multilink_logic.h"

namespace vr::multilink {
  /// §PERF-1113：Windows USO 整批送出的系統上限（位元組與最多段數）。
  constexpr std::size_t k_uso_max_bytes = 65535;
  constexpr std::size_t k_uso_max_segments = 64;

  /**
   * @brief §PERF-1113：每批最多幾個等長封包（不依賴 Qt／SDL／網路，單元測試直接 include）。
   * @param payload_bytes 每包酬載位元組
   * @param extra_bytes 每包在酬載之外多出的位元組（連線前綴、加密標頭等；沒有就 0）
   * @param max_bytes 整批位元組上限
   * @param max_segments 整批最多段數
   * @return 每批包數（≥ 1）；封包大小為 0、單包就超過上限或相加溢位時回 0（不能用 USO 整批送）
   */
  constexpr std::size_t uso_batch_packets(std::size_t payload_bytes, std::size_t extra_bytes,
                                          std::size_t max_bytes = k_uso_max_bytes,
                                          std::size_t max_segments = k_uso_max_segments) {
    if (payload_bytes == 0 || max_bytes == 0 || max_segments == 0) {
      return 0;
    }
    if (extra_bytes > max_bytes || payload_bytes > max_bytes - extra_bytes) {
      return 0;
    }
    const auto packet_bytes = payload_bytes + extra_bytes;
    return std::min(max_segments, max_bytes / packet_bytes);
  }

  struct options_t {
    /// all＝每條可用的連線都送影像（送不動的暫停一段時間後直接再試）；
    /// primary＝只有 session 本身那條送影像，其餘待命（追蹤、音訊、ping 照送）；
    /// automatic＝session 本身那條先送，其餘每秒只送一批當探測，量到的速率夠快才開始送影像；
    ///            送不動的退回探測（不盲目重試，免得一再把另一條拖下去）
    enum class video_e {
      all,
      primary,
      automatic,
      /// always＝每條可用的連線都一直送影像；送不完的批次過期就丟（dropAge／dropBlock），不暫停任何一條。
      /// 2026-10-07 配戴對照：Steam 在收訊差的位置照樣兩條全送，差的那條送到多少算多少，好的那條瞬間掉包時
      /// 另一條手上已經有同一幀的一部分；我們暫停差的那條之後只剩一條，它一掉就整段卡
      always,
    };

    video_e video = video_e::all;
    bool video_qos = false;  ///< client 要求了影像 QoS：連線的影像 socket 也要標記（和單一路徑一致）
    bool audio_qos = false;
    std::chrono::microseconds video_max_age {22222};  ///< 影像批次在佇列＋送出的期限（兩個幀週期）
    bool ctrl = false;  ///< §VR-LINK-CTRL（vr_multilink_ctrl）：client 也支援時，LOSS／LATCH／REFRESH_START 走連線
    bool repair = false;  ///< §VR-LINK-REPAIR（vr_multilink_repair）：補包；要 ctrl 也開
    /// §VR-REPAIR-RTT（vr_multilink_repair_rtt）：client 也支援時，補包的時間預算由它照量到的往返時間決定，
    /// server 對帶旗標的回報放寬年齡上限與「還在路上」的視窗；要 repair 也開
    bool repair_rtt = false;
    /// §VR-REPAIR-WAN（vr_multilink_repair_far）：repair_rtt 關著時，認得 VIPLE_VR_LINK_F_REPAIR_FAR 的 client 仍可用 RTT 規則，
    /// 但只用在原本規則不補的路徑上（遠端）
    bool repair_far = false;
    /// §FLAT-REPAIR：這個 hub 屬於平面（2D）場次。ctrl 與 repair 只為補包而開，而且只給提了 VIPLE_VR_LINK_F_REPAIR_FLAT 的
    /// client（三個位元一起成立或都不成立）；repair_rtt／repair_far 不看。VR 場次恆為 false
    bool flat_repair = false;
    /// §VR-MULTILINK-HOTADD（vr_multilink_hotadd）：client 也支援時，允許同 id 重綁與死亡 slot 回收
    bool hotadd = false;
    /// §VR-GAME-MV（vr_game_mv）：Windows 或 Linux Vulkan 建置、且 vr_game_mv／vr_fruc_srv 未設為 disabled 時，client 也提出 F_GAME_MV 就協商啟用 S→C T_MV 分片傳送
    bool game_mv = false;
    /// §PERF-1113（審查 05 第 1 項）：影像批次改成一次 WSASendMsg＋UDP_SEND_MSG_SIZE（USO）交給系統，不再逐包 send_to。
    /// 預設 false＝行為和之前完全一樣（逐包）；線上的封包位元組不變。只有 Windows 有這條路，其他平台忽略這個旗標。
    /// 設定項是 vr_multilink_uso（主機預設 enabled；這裡的 false 只是沒帶設定時的值，例如單元測試）。
    bool video_uso = false;
    /// §VR-PACE（vr_pace_spread_pct，2026-11-13）：把每一幀的封包平均攤開在「串流幀週期 × 這個百分比」的時間內送，
    /// 不再一次送完。0＝不攤開（預設，行為和之前相同）。外出逐封包量測（經 VPN，線路每秒數次、每次幾毫秒的全斷）：
    /// 一次送完的整幀常整個落在中斷裡；攤開之後每次中斷只損失一小部分，FEC 補得回來（72 fps／12 Mbps：每 10 秒
    /// 救不回 27 次 → 攤開 13 ms 時 3 次）。代價是幀尾晚這麼久才到齊；144 fps 的幀週期太短，攤開幫助不大。
    /// 排程以每一幀自己入列的時刻為起點（晚開始就連續送出追上，不往後累積）；封包間隔最多 1 ms、不到 20 µs 就不排。
    /// 不攤開的批次：探測中的連線（頭盔靠整批到齊的速度量鏈路）、always 模式下只留四分之一期限的連線、補包。
    int pace_spread_pct = 0;
    fault_t fault;
  };

  /**
   * @brief 收到一則解密並去重後的 C→S 訊息。在 hub 的接收執行緒上呼叫。
   * @return true＝這一份被採用（例如追蹤樣本是最新的）；false＝重複或被忽略。只用於統計。
   */
  using c2s_cb_t = std::function<bool(uint8_t link_id, uint16_t ptype, std::string_view payload)>;

  class hub_t {
  public:
    hub_t(const crypto::aes_t &key, options_t opt, c2s_cb_t on_c2s);
    ~hub_t();

    hub_t(const hub_t &) = delete;
    hub_t &operator=(const hub_t &) = delete;

    /// 停掉所有執行緒（可重複呼叫）。session 拆除時先呼叫，之後的 send_* 都是 no-op。
    void stop();

    /**
     * @brief 處理 LINK_HELLO（control 執行緒）。新連線建立 socket 與執行緒；已存在且描述相同的連線回原來的埠。
     * @param primary_client_addr session 本身連線的 client 位址（video=primary 用來認哪一條是主連線）。
     */
    std::vector<ready_link_t> on_hello(const std::vector<hello_link_t> &links, const std::array<uint8_t, 4> &primary_client_addr);

    /// 有連線可用（影像執行緒每幀問一次）
    bool active() const;

    /// 和 client 協商出來的連線層功能（VIPLE_VR_LINK_F_*；LINK_HELLO 之前是 0）。任何執行緒。
    uint8_t features() const;

    /**
     * @brief §VR-LINK-CTRL：把一則 0x5508 TLV 加密後在每條可用的連線各送一份（T_S2C）。任何執行緒；非阻塞。
     *        只給時間敏感、掉了也無妨的小訊息（整個資料報要 < VIPLE_VR_LINK_CTRL_MAX_LEN）；要可靠送達的仍走 ENet。
     * @return 送出的份數（0＝沒協商這個功能、沒有可用連線，或訊息太長）
     */
    int send_s2c(std::string_view tlv);

    /**
     * @brief §VR-GAME-MV：將一幀已壓縮的遊戲內動態向量與深度流切塊（每塊 <= VIPLE_VR_MV_CHUNK_MAX）、
     *        每塊以 AES-GCM（金鑰同 T_S2C，IV 尾端 'H','M'，獨立 mv_seq 計數器整場遞增）加密，
     *        非阻塞送到每條可用連線的影像 socket（連線篩選同 send_s2c）。超過 64 塊整幀不送。
     * @return 成功送出的資料報總數（所有連線合計；0＝未協商 F_GAME_MV、超過 64 塊或無可用連線）
     * @note 任何執行緒（§VR-GAME-MV-LATE 補送執行緒與廣播執行緒可能同時呼叫）：mv_seq／IV／加密器握 mv_mtx，
     *       每條連線的 socket 握該連線的 sock_mtx；stop 後回 0。
     */
    int send_mv(uint32_t videoFrameIndex, uint8_t frameStep, uint16_t gainQ10, std::string_view stream);

    /// §VR-GAME-MV：記錄一次影像廣播執行緒等待 MV 壓縮工作沒拿到結果（notReady 總數）；
    /// failed＝失敗（state=failed，或 ready 但 compressed 為空），false＝逾時。實際等待時間用 note_mv_wait() 另記。
    void note_mv_not_ready(bool failed = false);

    /// §VR-GAME-MV-LATE：補送執行緒送出一張逾時的工作（[VIPLE-VR-MV-TX] 的 late=）。任何執行緒。
    void note_mv_late_sent();

    /// §VR-GAME-MV-LATE：補送放棄一張（[VIPLE-VR-MV-TX] 的 lateDrop=）；同一次也計入 notReady（最後真的沒送的才計）。
    /// failed 的分類同 note_mv_not_ready()。任何執行緒。
    void note_mv_late_dropped(bool failed = false);

    /// §VR-GAME-MV：記錄一次等待 MV 壓縮工作的實際耗時（µs；成功、逾時、失敗都算），給 [VIPLE-VR-MV-TX] 10s 的 waitMaxUs。
    void note_mv_wait(uint64_t wait_us);

    /// §VR-GAME-MV：每 10 秒輸出一行 [VIPLE-VR-MV-TX] 統計（由 videoBroadcastThread 呼叫）
    void maybe_log_mv_tx();

    /// 開發用故障注入的 c: 規則現在是不是在「丟掉 ENet 上的 VR 即時訊息」的期間。任何執行緒。
    bool fault_ctrl_blocked() const;

    /// §ONE-LINK：影像剛因為原本那條斷掉而換線（讀了就清）。中間的封包沒到，client 要關鍵幀的請求多半也走斷掉的那條，
    /// 所以呼叫端要自己補一張關鍵幀。只在影像執行緒呼叫（和 send_video 同一條）
    bool take_link_lost();

    /**
     * @brief 影像執行緒：一批大小相同、連續存放的封包。複製進每條可用連線的佇列後立刻返回。
     * @param meta 這一批屬於哪一幀、哪個 FEC block 的哪幾個 shard（§VR-LINK-REPAIR 的封包倉用；nullptr＝不存）
     * @param frame_pkts §VR-PACE：這一幀總共大約幾個封包（data＋parity，所有 FEC block 合計；0＝不知道，不攤開）
     * @param frame_end §PERF-1113：這一批是這一幀的最後一批（要有 meta 才有幀號）。送出執行緒把它整批送完的時刻記下來，
     *        給 frame_sent_us() 查
     */
    void send_video(const uint8_t *pkts, size_t pkt_size, size_t count, const video_meta_t *meta = nullptr, bool frame_end = false, uint32_t frame_pkts = 0);

    /**
     * @brief §PERF-1113（審查 05 第 8 項）：這一幀的最後一批「真正交給系統送出」的時刻（steady_clock 的 µs；多條連線取最早
     *        送完的那一條）。send_video 返回時封包只是進了佇列，[VIPLE-VR-LAT10] 的送出段要用這個才含佇列與逐包送出的時間。
     *        任何執行緒。
     * @return 0＝查不到（最後一批沒有整批送完、每條連線都沒送這一幀，或已被後面的幀蓋掉——每條連線只留最近 256 幀）
     */
    int64_t frame_sent_us(uint32_t frame, bool *paced = nullptr) const;

    /// on_nack() 的結果（呼叫端拿去記 ABR 的帳）
    struct nack_result_t {
      unsigned resent = 0;  ///< 這一份回報補送了幾個封包（每條連線各送一份只算一次）
      unsigned needed = 0;  ///< 其中「補之前還差幾個才夠還原」的部分（≤ resent；其餘是餘裕）——這才是 client 實際缺的
      uint8_t gone = 0;  ///< 非 0＝補不了，已經回 REPAIR_GONE（VIPLE_VR_GONE_*）
    };

    /**
     * @brief §VR-LINK-REPAIR：處理一則 NACK（0x5507/0B 的 TLV 本體；hub 的接收執行緒）。從封包倉挑出 client 缺的
     *        shard，原樣排進正在送影像的連線的補包佇列（插在影像前面）；補不了就回 REPAIR_GONE。
     * @param refuse §FLAT-REPAIR：true＝呼叫端判斷現在不該補（鏈路壅塞）。不補、不動額度，直接回
     *        REPAIR_GONE（VIPLE_VR_GONE_BUDGET），client 收到就不再等這個 block。
     */
    nack_result_t on_nack(const uint8_t *body, size_t len, bool refuse = false);

    /// §VR-LINK-REPAIR 的 10 秒統計（control 執行緒；沒協商補包或這 10 秒沒有任何動靜時回空字串）
    /// @param requests 不是 nullptr 時填這段期間收到的補包請求份數（§VR-PACE-AUTO 用；沒有就是 0）
    std::string take_repair_line(uint32_t *requests = nullptr);

    /// 音訊執行緒：在每條可用連線送一份
    /// @param recent_ping_only §AUDIO-HOLD（2026-12-06）：true＝多連線暫時不可用的寬限期內，改送「最近 1 秒收過 client PING」
    ///        的連線（不看 alive；一條都沒有就不送）。只在音訊執行緒呼叫。送出一律非阻塞；持續失敗時見 §AUDIO-TX-GUARD
    void send_audio(const uint8_t *hdr, size_t hdr_len, const uint8_t *payload, size_t payload_len, bool recent_ping_only = false);

    /// ENet 那一份追蹤先到（統計用；可在任何執行緒呼叫）
    void note_enet_tracking_first() {
      enet_trk_first_.fetch_add(1, std::memory_order_relaxed);
    }

    /// 10 秒統計行（control 執行緒；回傳空字串＝還沒有連線）
    /// @param summary 不是 nullptr 時填「短摘要」（每條連線的 up/down、Mbps、deliv、rtt；約 30 字／條）。
    ///        §LOGDROP-1127：預設只印摘要，完整行每 60 秒一次；完整行的欄位與順序不變。
    std::string take_stats_line(std::string *summary = nullptr);

    /// §VR-LINK-GRACE：有沒有任何一條連線還活著（最近 2 s 內收過帶 CONFIRMED 的 PING）。任何執行緒
    bool any_alive() const;
    /// §BCAST-GUARD：最近 window_ms 內任何一條連線收過 client 的 PING（不論有沒有 CONFIRMED）。任何執行緒；只讀 atomic。
    /// 「PING 還在進來、只是沒有 CONFIRMED」＝ client→server 通、server→client 的 PONG 送不出去或遲到（例如本機出口反壓）
    bool any_ping_within(int window_ms) const;
    /// §CTRL-HOST-GONE（2026-12-06）：這個場次的控制連線（ENet）在這端已經不在（peer 已清掉，或 ping 逾時被連線撐著）。
    /// 設著的期間每個 PONG 附 VIPLE_VR_LINK_PONG_F_CTRL_GONE，client 據此重連控制連線。控制執行緒寫；任何執行緒讀
    void set_ctrl_gone(bool gone);
    bool ctrl_gone() const;
    /// §VR-RATE-AUTO：影像批次的期限（補包期限跟著它走）。串流中途改送出週期時呼叫；任何執行緒
    void set_video_max_age(std::chrono::microseconds age);
    /// 目前的影像批次期限（µs；兩個串流幀週期）。任何執行緒
    int64_t video_max_age_us() const;
    /// §VR-PACE：改攤開的比例（0～95；0＝一次送完）。任何執行緒；下一幀起生效
    void set_pace_spread_pct(int pct);
    /// §VR-PACE：目前攤開的比例（0＝沒開）。任何執行緒
    int pace_spread_pct() const;

    /// §VR-ABR-FAST（2026-10-30）：現在活著的連線數（定義同 any_alive）。任何執行緒
    int alive_count() const;

    /// §ABR-LOCAL：一條連線此刻的影像送出累計（唯讀快照）。
    /// sending＝這一刻 send_video 會把影像排進這條連線：有任何 carrier 時就是 video_carrier；
    /// 一條 carrier 都沒有時，保底強制送出的 alive 連線也算（和 send_video 的 !any_carrier 同一條路）
    struct video_tx_link_t {
      bool sending = false;
      int id = 0;  ///< 協定上的 link id，只給 log。判斷用的是 slot 順序
      uint64_t tx_pkts = 0;  ///< 累計送出（含補包；與既有的 tx_pkts 同一顆計數器）
      uint64_t drop_pkts = 0;  ///< dropAge + dropBlock + dropFull。不含 drop_fault、drop_muted、drop_policy、也不扣 tx_err
    };

    /// §ABR-LOCAL：各 slot 的累計。count 之後的元素不要看。任何執行緒；只讀 atomic，不拿鎖
    struct video_tx_counters_t {
      int count = 0;
      std::array<video_tx_link_t, kMaxLinks> links {};
    };

    video_tx_counters_t video_tx_counters() const;

    /// §VR-LINKCAP（2026-12-13）：一條連線此刻的實測品質（唯讀快照；給單連線碼率上限的判斷）
    struct link_quality_t {
      int id = 0;
      bool alive = false;
      bool sending = false;  ///< 定義同 video_tx_link_t::sending
      bool dedicated = false;
      int deliv_pct = -1;  ///< 最近約 1 秒的實際送達率（−1＝不知道）
      int rtt_ms10 = -1;  ///< client 量的往返時間，扣掉上行比平常慢的部分（§VR-UPLINK-DELAY；0.1 ms；−1＝不知道）
      int up_ms10 = 0;  ///< §VR-UPLINK-DELAY：上行比平常慢多少（0.1 ms），只給 log
      bool held = false;  ///< §VR-LINKCAP-HOLD：政策停送中
      uint64_t tx_pkts = 0;  ///< 累計送出的影像封包（含探測、補包）
      uint64_t drop_pkts = 0;  ///< 主機自己沒送出去就丟掉的（定義同 video_tx_link_t::drop_pkts）；deliv_pct 看不到這些
      uint32_t rx_pkts = 0;  ///< client 在 PING 回報的累計收到數（低 32 bit）
      bool shared_radio = false;  ///< §VR-ML-ADAPTER-1214：這條在主連線那顆 Wi-Fi 無線電上（和別條互搶空中時間）
    };

    struct link_quality_set_t {
      int count = 0;
      std::array<link_quality_t, kMaxLinks> links {};
    };

    /// §VR-LINKCAP：各 slot 的品質快照。count 之後的元素不要看。任何執行緒；只讀 atomic，不拿鎖
    link_quality_set_t link_quality() const;
    /// §VR-LINKCAP-HOLD（2026-12-13）：現在可以停送品質差的連線（vr_multilink = auto、而且不是同一顆無線電只走一條；
    /// §VR-ML-ADAPTER-1214：同一顆無線電上有轉接器那條、兩條都送時可以）。任何執行緒
    bool quality_hold_allowed() const;
    /// §VR-LINKCAP-DUP-1214：現在是「同一顆無線電只走一條」（沒有轉接器、或有轉接器但 radio_dual_t 退回只走一條）。任何執行緒
    bool radio_one_link() const;
    /// §VR-RADIO-BUDGET-1214：同一顆無線電上，上一次呼叫以來每秒上行最長空檔的最大值（ms；−1＝沒有量測）。取走即歸零，
    /// 只給 ABR tick（stream.cpp，握 abrMutex）一個讀者
    int take_radio_uplink_gap_ms();
    /// §VR-LINKCAP-HOLD：停送／恢復一條連線（slot 順序）。停送＝退回探測、hub 自己的放行都擋住；恢復時 immediate＝立刻送影像
    /// （另一條出事），否則留在探測由既有閘門決定。只寫 atomic，任何執行緒（stream.cpp 在 abrMutex 底下呼叫）
    /// @return false＝slot 不存在或現在不允許停送
    bool set_quality_hold(int slot, bool hold, bool immediate);
    /// §VR-LINK-DEDICATED（11-08）：活著的連線裡走頭盔轉接器熱點（專用 6 GHz）的有幾條。任何執行緒
    int alive_dedicated_count() const;

  private:
    struct link_t;
    struct impl_t;

    std::unique_ptr<impl_t> impl_;
    std::atomic<uint64_t> enet_trk_first_ {0};
    uint64_t enet_trk_first_prev_ = 0;
  };
}  // namespace vr::multilink
