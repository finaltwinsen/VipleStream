/**
 * @file src/vr/vr_multilink.cpp
 * @brief VipleStream 2.0 §VR-MULTILINK：多連線的 socket、執行緒與加密。說明見 vr_multilink.h。
 */
// standard includes
#include <algorithm>
#include <format>
#include <future>
#include <utility>

#if defined(__linux__)
  #include <cerrno>
  #include <cstring>
  #include <fstream>

  #include <arpa/inet.h>
  #include <ifaddrs.h>
  #include <net/if.h>
  #include <netinet/in.h>
  #include <sys/socket.h>
#endif

// lib includes
#include <boost/asio.hpp>

// local includes
#include "src/audio_tx_guard.h"
#include "src/logging.h"
#include "src/utf_utils.h"
#include "src/platform/common.h"
#include "vr_link_bind.h"
#include "vr_multilink.h"

using namespace std::literals;

namespace asio = boost::asio;
using asio::ip::udp;

namespace vr::multilink {
  namespace {
    using clock = std::chrono::steady_clock;

    constexpr int64_t kAliveNs = 2'000'000'000;  // 最近 2 s 內收過 CONFIRMED 的 PING 才算可用
    constexpr size_t kQueueMaxBytes = 1 << 20;  // 每條連線的影像佇列上限（200 Mbps 時約 3～4 幀），超過丟最舊的
    constexpr int kSockSndBuf = 256 * 1024;  // 小一點：鏈路送不動時要儘快在 send 看到 would_block
    // §AUDIO-TX-GUARD（2026-12-06）：音訊 socket 另用小的送出緩衝。音訊是即時資料，晚到幾百 ms 就沒用了；256 KB 在出口被掐住時
    // 會塞進好幾秒的舊封包（實測限速解除後舊封包 35 秒才放出）。64 KB＝立體聲約 0.5 秒、7.1 高音質約 0.15 秒
    constexpr int kAudioSockSndBuf = 64 * 1024;
    // §AUDIO-HOLD：寬限期內音訊改送「最近這麼久內收過 PING」的連線（和 bcast_guard::k_ping_recent_ms 同一個窗；PING 每 250 ms 一個）
    constexpr int64_t kAudioHoldPingNs = 1'000'000'000;
    constexpr auto kBlockRetry = 300us;
    constexpr auto kAutoHoldMax = 8000ms;  // automatic：退回探測後的最短探測時間（2 s 起加倍）封頂在這裡
    constexpr int kUsableDelivPct = 80;  // 另一條連線的實際送達率到這個程度，才算「有別條可用」
    constexpr int64_t kFreshNs = 700'000'000;  // 最近這麼久內收過 PING 才算「現在還通」（PING 每 250 ms 一個）
    constexpr int kMuchBetterPct = 30;  // 或者：另一條的送達率比自己實際送得出去的比例高出這麼多
    constexpr int64_t kProbeIntervalNs = 1'000'000'000;  // 探測中的連線每秒送一批
    constexpr int64_t kProbeFastIntervalNs = 300'000'000;  // 一條連線剛開始探測時的前幾批送快一點，約 1 s 內就能決定（之後每秒一批）
    constexpr uint32_t kProbeFastCount = 4;
    constexpr uint32_t kProbeMinPkts = 32;  // 太小的批次量不準，不拿來探測
    constexpr auto kRepairMaxAge = 8ms;  // 補包排進佇列後這麼久還送不出去就丟：補了也來不及
    constexpr int64_t kProbeSpanNs = 6'000'000;  // 一次探測送這段時間內的所有批次（約一整幀）：只送一批的話，
                                                 // 64 KB 在快的鏈路上是一個 Wi-Fi 聚合框，頭盔端量不出速率

    int64_t to_ns(clock::time_point t) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    }

    asio::ip::address_v4 to_v4(const std::array<uint8_t, 4> &a) {
      return asio::ip::address_v4 {asio::ip::address_v4::bytes_type {a[0], a[1], a[2], a[3]}};
    }

    struct batch_t {
      std::vector<uint8_t> data;
      uint32_t pkt_size = 0;
      uint32_t count = 0;
      clock::time_point enq;
      // §PERF-1113：這一批是哪一幀的（has_frame）、是不是那一幀的最後一批（frame_end）。送出執行緒送完幀尾時記下時刻
      uint32_t frame = 0;
      bool has_frame = false;
      bool frame_end = false;
      uint32_t pace_gap_ns = 0;  // §VR-PACE：這一幀的封包之間隔多久送（0＝不攤開，一次送完）
    };

    // §VR-PACE：封包間隔的上下限。上限 1 ms——client 的補包規則把「同一個 block 3 ms 沒有新封包」當成缺包
    // （RTPV_NACK_IDLE_US），間隔加上計時器睡過頭（約 0.5 ms）與線路抖動不可以接近它（低碼率時一幀只有三四個封包，
    // 照比例攤會隔 3～4 ms）；下限 20 µs——再短等於一次送完，不必排
    constexpr int64_t kPaceGapMaxNs = 1'000'000;
    constexpr int64_t kPaceGapMinNs = 20'000;
    // §PERF-1113：每條連線記最近這麼多幀的「幀尾送完」時刻。原本 256（144 fps 約 1.8 s）：線路塞到單向延遲超過 1.8 s 時，
    // 收包報告回來那一幀的紀錄已經被下一圈蓋掉，§VR-PACE 的單向延遲整段配不到（複核 client-1）。改成和 stream.cpp 的
    // abrTx 一樣 2048（144 fps 約 14 s）
    constexpr uint32_t kSentRing = 2048;

#if defined(__linux__)
    /// §ML-LINUX：本機所有已啟用、非 loopback 介面的 IPv4 位址與遮罩（主機位元組序）。給 pick_bind_device 用，
    /// 不濾 docker 之類的虛擬介面：判斷的是「這個位址屬於哪張卡、有沒有別張卡同網段」，不是要宣告給 client
    std::vector<iface_v4_t> local_ifaces_v4() {
      std::vector<iface_v4_t> out;
      ifaddrs *list = nullptr;
      if (getifaddrs(&list) != 0) {
        return out;
      }
      for (auto *p = list; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !p->ifa_name || !(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) {
          continue;
        }
        iface_v4_t i;
        i.name = p->ifa_name;
        i.addr = ntohl(reinterpret_cast<const sockaddr_in *>(p->ifa_addr)->sin_addr.s_addr);
        i.mask = p->ifa_netmask ? ntohl(reinterpret_cast<const sockaddr_in *>(p->ifa_netmask)->sin_addr.s_addr) : 0xFFFFFFFFu;
        out.push_back(std::move(i));
      }
      freeifaddrs(list);
      return out;
    }

    /// /proc/sys/net/ipv4/conf/<dev>/<key>；讀不到回 -1
    int ipv4_conf(const std::string &dev, const char *key) {
      std::ifstream f {"/proc/sys/net/ipv4/conf/" + dev + "/" + key};
      int v = -1;
      if (!(f >> v)) {
        return -1;
      }
      return v;
    }

    /// SO_BINDTODEVICE；失敗回 errno（0＝成功）。kernel 5.7 起一般使用者可以設（socket 還沒綁過介面時）
    int bind_to_device(int fd, const std::string &dev) {
      if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev.c_str(), (socklen_t) dev.size()) != 0) {
        return errno;
      }
      return 0;
    }
#endif
  }  // namespace

  struct hub_t::link_t {
    explicit link_t(asio::io_context &io):
        video_sock {io},
        audio_sock {io} {
    }

    // §VR-MULTILINK-HOTADD：rebuild_link（控制執行緒）與接收／送出執行緒會並行讀寫，改成 atomic（讀端一次 load 到 local）
    std::atomic<uint8_t> id {0};
    hello_link_t desc;
    std::atomic<bool> primary {false};  // §REVIEW-1103（B040-3）：控制執行緒寫、影像執行緒讀
    udp::endpoint client_video;
    udp::endpoint client_audio;
    udp::socket video_sock;
    udp::socket audio_sock;
    /// §VR-MULTILINK-HOTADD：單條連線的停止旗標。tx_loop 只看 hub 全域的 stop 時，rebind 無法安全地換掉
    /// 同一條連線的 socket（舊 tx 還會送舊 socket）。重綁前先 retire，join 之後才碰 socket。
    std::atomic<bool> retire {false};
    /// 接收鏈世代：每次重綁 socket 先加一，讓已在佇列裡的舊 completion 全部作廢（避免兩條鏈共用 rx_buf）。
    std::atomic<uint32_t> rx_gen {0};
    /// 最後接受的 LINK_HELLO epoch（只在 control 執行緒、握 hello_mtx 存取）
    uint8_t epoch = 0;
    /// 這條 slot 被就地重建過幾次（10 秒統計；只在 control 執行緒寫）
    uint32_t rebinds = 0;
    // 影像 socket 有三個送出者（tx 執行緒送影像、接收執行緒回 PONG、任何執行緒的 send_s2c）：每次 send_to 都先拿這把鎖。
    // 只包住單一次非阻塞的 send_to，不會把別人擋在 would_block 的重試後面
    std::mutex sock_mtx;
    uint16_t server_video_port = 0;
    uint16_t server_audio_port = 0;

    // 接收（只在 io 執行緒存取）
    udp::endpoint rx_peer_v;
    udp::endpoint rx_peer_a;
    std::array<uint8_t, 2048> rx_buf_v {};
    std::array<uint8_t, 256> rx_buf_a {};

    std::atomic<int64_t> last_confirmed_ns {0};
    std::atomic<int64_t> last_ping_ns {0};  // 最近一個（來源正確的）PING
    /// §VR-LINK-DEDICATED：client 說這條走頭盔自己的轉接器熱點（LINK_HELLO 的 VIPLE_VR_LINK_F_DEDICATED；hello 時寫、任何執行緒讀）
    std::atomic<bool> dedicated {false};
    /// §VR-LINK-RADIO：client 在 LINK_HELLO 報的 Wi-Fi 無線電編號（0＝不知道；hello 時寫、任何執行緒讀）
    std::atomic<uint8_t> radio {0};
    /// §VR-LINK-RADIO-PICK：上一次選路時的累計值（只在 io 執行緒存取）
    uint64_t pick_prev_data = 0, pick_prev_dup = 0;
    std::atomic<int64_t> muted_until_ns {0};
    // automatic：探測中的連線不送影像，每秒一批當探測；量到夠快才轉成送影像
    std::atomic<bool> probing {false};
    /// §VR-LINKCAP-HOLD（2026-12-13）：碼率政策判定這條品質差而停送（stream.cpp 設、任何執行緒讀）。停送＝退回探測（probing），
    /// 設著的期間 hub 自己的放行（探測閘門、批次太小直接送、同一顆無線電選路）都不會讓它回來送影像；
    /// 只有「除了它以外沒有送達率夠好的連線在送」時該批照送（保底），或政策解除
    std::atomic<bool> qhold {false};
    std::atomic<bool> gate_reset {false};  // 送出執行緒要求接收執行緒把恢復閘門歸零
    std::atomic<bool> sat_reset {false};  // 接收／影像執行緒要求送出執行緒重新開始飽和統計（剛從探測轉為送影像）
    std::atomic<int64_t> last_probe_ns {0};
    std::atomic<int64_t> probe_until_ns {0};  // 這次探測送到什麼時候（只在影像執行緒存取，atomic 只是方便）
    std::atomic<int64_t> small_since_ns {0};  // 探測到期卻只有太小的批次：從什麼時候開始
    delivery_t deliv;  // 只在 io 執行緒存取
    std::atomic<int> deliv_pct {-1};
    uplink_delay_t updelay;  ///< §VR-UPLINK-DELAY：只在接收執行緒碰
    std::atomic<int> up_excess_ms10 {0};  ///< 上行比平常慢多少（0.1 ms）
    std::atomic<int> down_rtt_ms10 {-1};  ///< 往返時間扣掉上行多出來的部分（0.1 ms；−1＝不知道）
    std::unique_ptr<platf::deinit_t> qos_v;
    std::unique_ptr<platf::deinit_t> qos_a;
    std::atomic<int> fast_probes {(int) kProbeFastCount};  // 還剩幾批用較短的間隔送（剛建立、或剛退回探測時重設）
    probe_gate_t gate;  // 只在 io 執行緒存取
    std::atomic<int64_t> promoted_ns {0};  // 最近一次從探測轉為送影像的時刻
    std::atomic<int> strikes {0};  // 連續幾次「剛放行就又送不動」（見 probe_need_good）
    clock::time_point fault_next_free {};  // 故障注入的限速（只在 tx 執行緒存取）
    // §VR-PACE（前三個只在 tx 執行緒存取）：下一個封包最早什麼時候送、目前在排的是哪一幀
    clock::time_point pace_next {};
    uint32_t pace_frame = 0;
    bool pace_have_frame = false;
    std::atomic<uint32_t> pace_frames {0};  ///< 這 10 秒攤開送完的幀數（幀尾那一批有攤開而且整批送完）
    std::atomic<uint32_t> pace_gap_us {0}, pace_late {0};  // 給 10 秒那一行：最近用的間隔、晚 1 ms 以上才送出的封包數

    // 影像佇列
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<batch_t> q;
    size_t q_bytes = 0;
    // §VR-LINK-REPAIR：補包佇列（握 mtx）。tx 執行緒一有空就先送它，送影像批次的途中也會插隊
    std::deque<batch_t> rq;
    std::atomic<bool> rq_pending {false};
    // 故障注入的成串掉包（只在 tx 執行緒存取）
    int64_t burst_next_ns = 0;
    uint32_t burst_left = 0;
    std::vector<std::vector<uint8_t>> pool;
    std::thread tx;
    saturation_t sat;  // 只在 tx 執行緒存取
    std::unique_ptr<platf::high_precision_timer> hp;  // 短暫睡眠用（tx 執行緒建立、只有它用）
    // §PERF-1113（審查 05 第 8 項）：幀尾那一批整批送完的時刻（tx 執行緒寫、任何執行緒讀）。寫法和 stream.cpp 的 abrTx 相同：
    // 先作廢幀號、寫時間、最後發布幀號，讀的一方不會拿到「舊幀號配新時間」
    struct sent_slot_t {
      std::atomic<uint32_t> frame {0xFFFFFFFFu};
      std::atomic<int64_t> us {0};
      std::atomic<bool> paced {false};  ///< §VR-PACE：這一幀的幀尾那一批是攤開送的
    };
    std::array<sent_slot_t, kSentRing> sent_ring;
    // §PERF-1113（審查 05 第 1 項）：這條連線的 USO 整批送出失敗過、而逐包送得出去 → 之後都逐包（只在 tx 執行緒存取）
    bool uso_off = false;

    // 累計統計
    std::atomic<uint64_t> tx_pkts {0}, tx_bytes {0}, drop_age {0}, drop_block {0}, drop_full {0}, drop_muted {0}, drop_policy {0}, drop_fault {0}, tx_err {0};
    // §PERF-1113：USO 整批成功／退回逐包的批次數（累計；10 秒行印差值）
    std::atomic<uint64_t> uso_tx {0}, uso_fallback {0};
    std::atomic<uint64_t> audio_pkts {0}, audio_drop {0};
    // §AUDIO-TX-GUARD（2026-12-06）：音訊送出失敗的追蹤（只在音訊執行緒存取）與只重建音訊 socket 的自救
    audio_tx_guard::link_fail_t audio_fail;
    std::atomic<bool> audio_rebuilding {false};  ///< 重建已排進 io 執行緒、還沒做完（音訊執行緒設、io 執行緒清）
    std::atomic<uint32_t> audio_gen {0};  ///< 音訊接收鏈的世代：只重建音訊 socket 時加一（共用的 rx_gen 不動，影像接收鏈不受影響）
    udp::endpoint audio_local;  ///< 音訊 socket 綁的本機端點（建立時在公開前寫、重綁時在 io 執行緒寫；之後只有 io 執行緒讀）
    std::atomic<uint32_t> audio_rebuilds {0};  ///< 音訊 socket 重建成功幾次（整場累計）
    /// §ML-LINUX：這條連線的 socket 綁到的介面（SO_BINDTODEVICE；空＝沒綁、照路由走）。和 audio_local 同樣的寫入時機，
    /// 只重建音訊 socket 時照它重綁
    std::string bound_dev;
    std::atomic<uint64_t> rx_ping {0}, rx_data {0}, rx_dup {0}, rx_bad {0}, trk_first {0};
    std::atomic<uint64_t> rx_ctl {0}, s2c_tx {0}, s2c_drop {0};  // §VR-LINK-CTRL：收到的 0x5507、送出／送不出去的 T_S2C
    std::atomic<uint64_t> mv_tx {0}, mv_drop {0};  // §VR-GAME-MV：這條連線送出／送不出去的 T_MV 分片
    std::atomic<uint64_t> repair_tx {0}, repair_drop {0};  // §VR-LINK-REPAIR：這條連線送出／來不及送的補包
    uint64_t repair_tx_prev = 0, repair_drop_prev = 0;  // 上一次統計時的值（只在 control 執行緒存取）
    std::atomic<uint32_t> repair_wait_max_us {0};  // 補包從排進佇列到開始送出，最久等了多久（10 s 統計）
    uint32_t repair_logs = 0;  // 逐筆 log 的節流（只在 tx 執行緒存取）
    std::atomic<uint32_t> block_max_us {0}, mutes {0}, probes {0}, promotions {0};
    std::atomic<uint64_t> forced {0};  // 保底送出的封包數（沒有任何連線在送影像時）
    std::atomic<uint16_t> cl_burst_mbps {0};
    // client 在 PING 回報的（它那端的累計值）
    std::atomic<uint32_t> cl_rx_pkts {0}, cl_rx_used {0};
    std::atomic<uint16_t> cl_rtt_ms10 {VIPLE_VR_LINK_RTT_UNKNOWN}, cl_gap_max_ms {0};

    struct prev_t {
      uint64_t tx_pkts = 0, tx_bytes = 0, drop_age = 0, drop_block = 0, drop_full = 0, drop_muted = 0, drop_policy = 0, drop_fault = 0, tx_err = 0;
      uint64_t uso_tx = 0, uso_fallback = 0;
      uint64_t audio_pkts = 0, audio_drop = 0, rx_ping = 0, rx_data = 0, rx_dup = 0, rx_bad = 0, trk_first = 0;
      uint64_t rx_ctl = 0, s2c_tx = 0, s2c_drop = 0, mv_tx = 0, mv_drop = 0;
      uint32_t cl_rx_pkts = 0, cl_rx_used = 0;
    } prev;
  };

  struct hub_t::impl_t {
    impl_t(const crypto::aes_t &key, options_t o, c2s_cb_t cb):
        opt {std::move(o)},
        on_c2s {std::move(cb)},
        cipher {key, false},
        s2c_cipher {key, false},
        mv_cipher {key, false} {
      iv.resize(12);
      s2c_iv.resize(12);
      mv_iv.resize(12);
    }

    options_t opt;
    c2s_cb_t on_c2s;
    // §VR-RATE-AUTO：影像批次的期限（opt.video_max_age 是起始值）。半速時送出週期變兩倍，期限跟著放寬（set_video_max_age）
    std::atomic<int64_t> max_age_us {opt.video_max_age.count()};
    // §VR-PACE：每一幀的封包攤開在幀週期的百分之幾（0＝一次送完）。幀週期取 max_age_us 的一半（它一直跟著串流幀率走）
    std::atomic<int> pace_pct {std::clamp(opt.pace_spread_pct, 0, 95)};

    // 解密與去重（只在 io 執行緒存取）
    crypto::cipher::gcm_t cipher;
    crypto::aes_t iv;
    std::vector<uint8_t> plaintext;
    replay_window_t replay;

    // §VR-LINK-CTRL：S→C 的加密與序號（任何執行緒，握 s2c_mtx）。和 C→S 用同一把 key，IV 尾端不同（'H','L'）
    std::mutex s2c_mtx;
    crypto::cipher::gcm_t s2c_cipher;
    crypto::aes_t s2c_iv;
    uint32_t s2c_seq = 0;
    std::atomic<uint8_t> features {0};  // 協商出來的 VIPLE_VR_LINK_F_*
    std::atomic<bool> ctrl_gone {false};  // §CTRL-HOST-GONE：控制執行緒寫、接收執行緒回 PONG 時讀
    /// §VR-LINK-RADIO：client 說主連線和另一條走同一顆 Wi-Fi 無線電 → 影像只走其中一條（on_hello 寫、任何執行緒讀）
    std::atomic<bool> radio_shared {false};
    std::atomic<uint8_t> radio_group {0};  ///< 共用的那顆無線電的編號
    /// §VR-LINK-RADIO-PICK：現在送影像的那一條（on_hello 開始共用時設成主連線；之後由 io 執行緒依實測狀態換）
    std::atomic<uint8_t> radio_pick_id {0};
    // §ONE-LINK：設定 primary（或 client 選「一次走一條」）時影像走的那條；0＝還沒選，照主連線。只有影像執行緒寫
    std::atomic<uint8_t> one_pick_id {0};
    one_link_t one_link;  // 只在影像執行緒存取
    bool one_link_lost = false;  // 因斷線而換線、還沒告訴呼叫端（只在影像執行緒存取）
    radio_pick_t radio_pick;  ///< 只在 io 執行緒存取
    int64_t radio_eval_ns = 0;  ///< 只在 io 執行緒存取
    /// §VR-ML-ADAPTER-1214：同一顆無線電上有一條是頭盔串流轉接器的熱點 → 影像預設兩條都送（on_hello 寫、任何執行緒讀）
    std::atomic<bool> radio_adapter {false};
    /// §VR-ML-ADAPTER-1214：實測顯示兩條都送拖垮上行或兩條的送達率，暫時退回只走一條（io 執行緒寫、任何執行緒讀）
    std::atomic<bool> radio_single {false};
    /// §VR-ML-ADAPTER-1214：on_hello 要 io 執行緒重設 radio_dual 並把這顆無線電上探測中的連線轉成送影像（gate 只能在 io 執行緒碰）
    std::atomic<bool> radio_dual_start {false};
    radio_dual_t radio_dual;  ///< 只在 io 執行緒存取
    /// §VR-ML-ADAPTER-1214：上行（追蹤／控制）不重複資料的到達空檔（只在 io 執行緒存取）
    int64_t up_last_ns = 0, up_gap_max_ns = 0;
    /// §VR-RADIO-BUDGET-1214：每秒的上行最長空檔（ms），累計成「上次取走以來的最大值」（io 執行緒寫、ABR tick 取走；−1＝沒有量測）。
    /// up_gap_max_ns 每秒被 maybe_pick_radio 歸零、take_arrival_stats 給 10 秒 log 用，兩者都不能再多一個讀者
    std::atomic<int> radio_gap_pub_ms {-1};

    // §VR-GAME-MV：S→C 遊戲內動態向量分片（T_MV）的加密、序號與統計（握 mv_mtx；IV 尾端 'H','M'，與 T_S2C 的 'H','L' 分開）
    std::mutex mv_mtx;
    crypto::cipher::gcm_t mv_cipher;
    crypto::aes_t mv_iv;
    uint32_t mv_seq = 0;
    std::atomic<uint64_t> mv_tx_frames {0};
    std::atomic<uint64_t> mv_tx_chunks {0};
    std::atomic<uint64_t> mv_tx_bytes {0};
    std::atomic<uint64_t> mv_not_ready {0};
    std::atomic<uint64_t> mv_not_ready_timeout {0};  ///< 等待逾時（期限內 state 仍 pending）
    std::atomic<uint64_t> mv_not_ready_failed {0};  ///< 失敗（state=failed，或 ready 但 compressed 為空）
    std::atomic<uint64_t> mv_wait_max_us {0};  ///< 上次印 10s 行以來實際等待的最大值（µs）；印完 exchange(0)
    std::atomic<uint64_t> mv_too_big {0};
    std::atomic<uint64_t> mv_sock_err {0};
    std::atomic<uint64_t> mv_late_sent {0};   ///< §VR-GAME-MV-LATE：逾時後補送成功的張數
    std::atomic<uint64_t> mv_late_drop {0};   ///< §VR-GAME-MV-LATE：補送放棄的張數（同時計入 mv_not_ready）
    clock::time_point mv_log_prev {};
    uint64_t mv_tx_frames_prev = 0;
    uint64_t mv_tx_chunks_prev = 0;
    uint64_t mv_tx_bytes_prev = 0;
    uint64_t mv_not_ready_prev = 0;
    uint64_t mv_not_ready_timeout_prev = 0;
    uint64_t mv_not_ready_failed_prev = 0;
    uint64_t mv_too_big_prev = 0;
    uint64_t mv_sock_err_prev = 0;
    uint64_t mv_late_sent_prev = 0;
    uint64_t mv_late_drop_prev = 0;

    // §VR-LINK-REPAIR：封包倉（影像執行緒寫、接收執行緒讀）與額度（都握 store_mtx）
    mutable std::mutex store_mtx;
    packet_store_t store;
    repair_budget_t budget;
    std::atomic<uint32_t> pkt_bytes {0};  // 影像封包的大小（算封包率用）
    struct repair_stats_t {
      uint64_t nack = 0, rounds = 0, pkts = 0, gone_expired = 0, gone_budget = 0, gone_unknown = 0, nothing = 0, exhausted = 0;
      uint64_t rtt = 0;  // §VR-REPAIR-RTT：其中帶旗標（照 RTT 規則送）的份數
      uint64_t refused = 0;  // §FLAT-REPAIR：呼叫端因為壅塞要求不補的份數（已含在 gone_budget 裡）
    };
    repair_stats_t rstats;  // 握 store_mtx
    int64_t nack_age_max_ns = 0;  // §VR-REPAIR-RTT：這 10 秒收到的回報裡，block 年齡最大的一份（握 store_mtx；印的時候歸零）
    uint32_t nack_logs = 0;  // 逐筆 log 的節流（握 store_mtx）
    uint32_t gone_logs = 0;  // 回 GONE 的 log 另外節流（少數事件，要看得到；握 store_mtx）
    repair_stats_t rstats_prev;  // 只在 control 執行緒（take_repair_line）

    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> work {io.get_executor()};
    std::thread rx;

    // 連線只增不減（session 結束才整批釋放）：count 之前的元素建好之後不再變動，讀取端不必加鎖
    std::array<std::unique_ptr<link_t>, kMaxLinks> links;
    std::atomic<int> count {0};
    std::mutex hello_mtx;
    std::atomic<bool> stop {false};
    clock::time_point stats_prev {};

    // 目前的影像位元率（send_video 每 500 ms 更新；automatic 的恢復門檻用）
    std::atomic<uint32_t> video_mbps {0};
    std::atomic<uint32_t> video_peak_mbps {0};  // 近 30 秒的峰值（恢復門檻用）
    peak_rate_t rate_peak;  // 只在影像執行緒存取
    uint64_t rate_bytes = 0;  // 只在影像執行緒存取
    // §FLAT-REPAIR：同一個 500 ms 視窗量到的影像封包率（個／秒）。只有平面場次的補包額度讀它
    std::atomic<uint32_t> video_pps {0};
    uint64_t rate_pkts = 0;  // 只在影像執行緒存取
    clock::time_point rate_since {};

    bool alive(const link_t &L, int64_t now_ns) const {
      const int64_t t = L.last_confirmed_ns.load(std::memory_order_relaxed);
      return t != 0 && now_ns - t < kAliveNs;
    }

    /// 這條連線「現在」還通：最近 kFreshNs 內收過 PING。alive() 的 2 s 太長，鏈路剛斷的頭兩秒不能把它當成可靠。
    bool fresh(const link_t &L, int64_t now_ns) const {
      const int64_t t = L.last_ping_ns.load(std::memory_order_relaxed);
      return alive(L, now_ns) && t != 0 && now_ns - t < kFreshNs;
    }

    /// 正在送影像、現在還通的連線
    // §REVIEW-1215 R027：不修——carrying() 不排除 qhold、同一顆無線電時也不限選到的那條；改了會讓停送中的連線落不到
    // 探測分支（§VR-LINKCAP-HOLD 靠每秒一批探測量恢復），保底判斷也跟著變，要真頭盔雙連線實測才能動。
    bool carrying(const link_t &L, int64_t now_ns) const {
      return fresh(L, now_ns) && !L.probing.load(std::memory_order_relaxed) && now_ns >= L.muted_until_ns.load(std::memory_order_relaxed);
    }

    /// primary 模式下主連線（session 本身那條）還能送影像：這時其餘連線都待命，影像與補包都不走它們。
    /// §VR-LINK-RADIO：其他模式下，client 說主連線和別條走同一顆無線電時也照這個規則（主連線不能用時其餘連線照原本的模式接手）
    bool primary_usable(int64_t now_ns) const {
      if (opt.video != options_t::video_e::primary && !radio_mode()) {
        return false;
      }
      const int n = count.load(std::memory_order_acquire);
      for (int i = 0; i < n; ++i) {
        if (chosen(*links[i]) && alive(*links[i], now_ns) && now_ns >= links[i]->muted_until_ns.load(std::memory_order_relaxed)) {
          return true;
        }
      }
      return false;
    }

    /// 影像（與補包）現在走不走這條連線。primary_ok＝primary_usable() 的結果（呼叫端每一批只算一次）
    bool video_carrier(const link_t &L, int64_t now_ns, bool primary_ok) const {
      if (primary_ok && (radio_mode() || opt.video == options_t::video_e::primary)) {
        // §VR-LINK-RADIO-PICK：選到的那條不看探測狀態（換過去時已經轉成送影像，見 maybe_pick_radio）
        return chosen(L) && fresh(L, now_ns) && now_ns >= L.muted_until_ns.load(std::memory_order_relaxed);
      }
      return carrying(L, now_ns) && !(primary_ok && !chosen(L));
    }

    /// §VR-LINK-RADIO：同一顆無線電、而且設定不是 primary（primary 本來就只走主連線）時只走一條。
    /// §VR-ML-ADAPTER-1214：同一顆無線電上有轉接器那條時改成兩條都送（照 vr_multilink 的模式），只有 radio_dual_t 依實測退回時才只走一條
    bool radio_mode() const {
      return opt.video != options_t::video_e::primary && radio_shared.load(std::memory_order_relaxed) &&
             (!radio_adapter.load(std::memory_order_relaxed) || radio_single.load(std::memory_order_relaxed));
    }

    /// §VR-ML-ADAPTER-1214：這條在主連線那顆無線電上（同一顆無線電、client 說得出編號）
    bool in_radio_group(const link_t &L) const {
      const uint8_t g = radio_group.load(std::memory_order_relaxed);
      return radio_shared.load(std::memory_order_relaxed) && g != 0 && L.radio.load(std::memory_order_relaxed) == g;
    }

    /// §VR-ML-ADAPTER-1214（io 執行緒）：把這顆無線電上探測中、沒被政策停送的連線直接轉成送影像（只在 only 不是 0 時只轉那一條）
    void promote_radio_links(int64_t now_ns, uint8_t only = 0) {
      const int n = count.load(std::memory_order_acquire);
      for (int i = 0; i < n; ++i) {
        auto &L = *links[i];
        if (!in_radio_group(L) || (only != 0 && L.id.load(std::memory_order_relaxed) != only) || !L.probing.load(std::memory_order_relaxed) ||
            L.qhold.load(std::memory_order_relaxed)) {
          continue;
        }
        L.probing.store(false, std::memory_order_relaxed);
        L.muted_until_ns.store(0, std::memory_order_relaxed);
        L.sat_reset.store(true, std::memory_order_relaxed);
        L.gate.reset();
        L.promoted_ns.store(now_ns, std::memory_order_relaxed);
        L.promotions.fetch_add(1, std::memory_order_relaxed);
        BOOST_LOG(info) << "[VIPLE-VR-LINK] shared radio with the adapter: video starts on link " << (int) L.id;
      }
    }

    /// primary 規則下「送影像的那一條」：設定 primary 時是主連線；同一顆無線電時是依實測選的那條
    bool chosen(const link_t &L) const {
      if (opt.video == options_t::video_e::primary) {
        const uint8_t one = one_pick_id.load(std::memory_order_relaxed);
        return one != 0 ? L.id.load(std::memory_order_relaxed) == one : L.primary.load(std::memory_order_relaxed);
      }
      return radio_mode() ? L.id.load(std::memory_order_relaxed) == radio_pick_id.load(std::memory_order_relaxed) : L.primary.load(std::memory_order_relaxed);
    }

    /// §ONE-LINK（影像執行緒，每批一次）：決定影像走哪一條，規則在 one_link_t
    void pick_one_link(int64_t now_ns) {
      std::array<one_link_t::cand_t, kMaxLinks> c;
      const int n = std::min<int>(count.load(std::memory_order_acquire), kMaxLinks);
      for (int i = 0; i < n; ++i) {
        const auto &L = *links[i];
        c[(size_t) i] = {L.id.load(std::memory_order_relaxed), L.primary.load(std::memory_order_relaxed), alive(L, now_ns),
                         now_ns < L.muted_until_ns.load(std::memory_order_relaxed), now_ns - L.last_ping_ns.load(std::memory_order_relaxed),
                         L.cl_rtt_ms10.load(std::memory_order_relaxed)};
      }
      const uint8_t from = one_pick_id.load(std::memory_order_relaxed);
      const uint8_t to = one_link.update(c.data(), n, now_ns);
      if (to != from) {
        one_pick_id.store(to, std::memory_order_relaxed);
        one_link_lost = one_link_lost || one_link.lost;
        BOOST_LOG(info) << "[VIPLE-VR-LINK] one link at a time: video moves from link " << (int) from << " to link " << (int) to;
      }
    }

    /**
     * §VR-ML-ADAPTER-1214（io 執行緒，maybe_pick_radio 每秒一次）：同一顆無線電上有轉接器那條時，依實測決定兩條都送或暫時只走一條
     * （radio_dual_t）。退回只走一條時選這一秒送達率最高的那條（一樣時往返時間短的），之後照 §VR-LINK-RADIO-PICK 選路。
     */
    void eval_radio_dual(int64_t now_ns, int up_gap_ms) {
      const int n = count.load(std::memory_order_acquire);
      const bool single = radio_single.load(std::memory_order_relaxed);
      const uint8_t pick = radio_pick_id.load(std::memory_order_relaxed);
      radio_dual_window_t w;
      w.uplink_gap_ms = up_gap_ms;
      int sending = 0;
      for (int i = 0; i < n; ++i) {
        const auto &L = *links[i];
        if (!in_radio_group(L)) {
          continue;
        }
        const bool carries = single ? (L.id.load(std::memory_order_relaxed) == pick && fresh(L, now_ns)) : carrying(L, now_ns);
        if (!carries) {
          continue;
        }
        ++sending;
        w.best_deliv = std::max(w.best_deliv, L.deliv_pct.load(std::memory_order_relaxed));
      }
      w.both_sending = sending >= 2;
      const auto res = radio_dual.update(w, now_ns);
      if (!res.changed) {
        return;
      }
      std::string detail;
      for (int i = 0; i < n; ++i) {
        const auto &L = *links[i];
        if (!in_radio_group(L)) {
          continue;
        }
        const int d = L.deliv_pct.load(std::memory_order_relaxed);
        const uint16_t rtt = L.cl_rtt_ms10.load(std::memory_order_relaxed);
        detail += std::format(" | L{}{}{} deliv={} rtt={}", (int) L.id, L.dedicated.load(std::memory_order_relaxed) ? "(adapter)" : "",
                              carrying(L, now_ns) ? "" : " standby", d < 0 ? "-"s : std::format("{}%", d),
                              rtt == VIPLE_VR_LINK_RTT_UNKNOWN ? "?"s : std::format("{:.1f}ms", rtt / 10.0));
      }
      if (!res.dual) {
        // 只走一條：選這一秒送達率最高、能用的那條（一樣時往返時間短的）
        const link_t *best = nullptr;
        for (int i = 0; i < n; ++i) {
          const auto &L = *links[i];
          // §REVIEW-1215 R027：不修——候選不排除飽和暫停或探測中的連線；排除後兩條都暫停時會選不到、退回兩條都送，
          // 選路結果會變，要同一顆無線電的實機場次才驗得了。
          if (!in_radio_group(L) || !fresh(L, now_ns) || L.qhold.load(std::memory_order_relaxed)) {
            continue;
          }
          if (best == nullptr) {
            best = &L;
            continue;
          }
          const int d = L.deliv_pct.load(std::memory_order_relaxed), bd = best->deliv_pct.load(std::memory_order_relaxed);
          const uint16_t r = L.cl_rtt_ms10.load(std::memory_order_relaxed), br = best->cl_rtt_ms10.load(std::memory_order_relaxed);
          if (d > bd || (d == bd && r < br)) {
            best = &L;
          }
        }
        if (best == nullptr) {
          radio_dual.reset(now_ns);  // 沒有能用的：維持兩條都送（hub 既有的保底規則處理）
          return;
        }
        const uint8_t best_id = best->id.load(std::memory_order_relaxed);
        radio_pick_id.store(best_id, std::memory_order_relaxed);  // 先設選到的那條，再公開「只走一條」
        radio_pick.reset(best_id);
        radio_single.store(true, std::memory_order_relaxed);
        promote_radio_links(now_ns, best_id);
        BOOST_LOG(info) << "[VIPLE-VR-LINK] shared radio fallback: video on link " << (int) best_id << " only (" << res.reason << ')' << detail;
      } else {
        radio_single.store(false, std::memory_order_relaxed);
        promote_radio_links(now_ns);
        BOOST_LOG(info) << "[VIPLE-VR-LINK] shared radio: video on both links again (" << res.reason << ')' << detail;
      }
    }

    /**
     * §VR-LINK-RADIO-PICK（2026-12-07，io 執行緒，收到 PING 時呼叫）：同一顆無線電上每秒看一次各條的實測狀態——上行收到的比例
     * （丟包）、client 量的往返時間、誰先送到——由 radio_pick_t 決定影像走哪一條（明顯較好且連續 3 秒才換；目前那條不能用就立刻換）。
     */
    void maybe_pick_radio(int64_t now_ns) {
      // §VR-ML-ADAPTER-1214：有轉接器那條時兩條都送也要每秒評估（radio_dual_t），所以條件從 radio_mode() 放寬成「同一顆無線電」
      if (opt.video == options_t::video_e::primary || !radio_shared.load(std::memory_order_relaxed)) {
        radio_eval_ns = 0;
        return;
      }
      if (radio_dual_start.exchange(false, std::memory_order_relaxed)) {
        radio_dual.reset(now_ns);
        radio_single.store(false, std::memory_order_relaxed);
        promote_radio_links(now_ns);
      }
      if (radio_eval_ns != 0 && now_ns - radio_eval_ns < 1'000'000'000) {
        return;
      }
      const bool first = radio_eval_ns == 0;
      radio_eval_ns = now_ns;
      // §VR-ML-ADAPTER-1214：這一秒上行最長的空檔（含到現在還沒來的那一段）
      int64_t up_gap_ns = up_gap_max_ns;
      if (up_last_ns != 0) {
        up_gap_ns = std::max<int64_t>(up_gap_ns, now_ns - up_last_ns);
      }
      up_gap_max_ns = 0;
      const uint8_t group = radio_group.load(std::memory_order_relaxed);
      const int n = count.load(std::memory_order_acquire);
      std::array<uint64_t, kMaxLinks> d_data {}, d_dup {};
      uint64_t uniq = 0;
      for (int i = 0; i < n; ++i) {
        auto &L = *links[i];
        const uint64_t data = L.rx_data.load(std::memory_order_relaxed), dup = L.rx_dup.load(std::memory_order_relaxed);
        d_data[(size_t) i] = data - L.pick_prev_data;
        d_dup[(size_t) i] = dup - L.pick_prev_dup;
        L.pick_prev_data = data;
        L.pick_prev_dup = dup;
        uniq += d_data[(size_t) i];  // 每一份不重複的資料只在最先送到的那條算進 rx_data
      }
      if (first) {
        return;  // 第一次只記起點
      }
      if (uniq >= 20) {
        // §VR-RADIO-BUDGET-1214：交給合計預算（取最大值；資料太少的一秒不交，同 radio_dual_t 的判斷）
        const int g = (int) std::min<int64_t>(up_gap_ns / 1'000'000, 60'000);
        int cur = radio_gap_pub_ms.load(std::memory_order_relaxed);
        while (g > cur && !radio_gap_pub_ms.compare_exchange_weak(cur, g, std::memory_order_relaxed)) {
        }
      }
      if (radio_adapter.load(std::memory_order_relaxed)) {
        eval_radio_dual(now_ns, uniq >= 20 ? (int) (up_gap_ns / 1'000'000) : -1);
      }
      if (!radio_mode()) {
        return;  // §VR-ML-ADAPTER-1214：兩條都送，不必選路
      }
      std::vector<radio_link_stat_t> st;
      for (int i = 0; i < n; ++i) {
        const auto &L = *links[i];
        if (group == 0 || L.radio.load(std::memory_order_relaxed) != group) {
          continue;
        }
        radio_link_stat_t s;
        s.id = L.id.load(std::memory_order_relaxed);
        s.usable = fresh(L, now_ns) && now_ns >= L.muted_until_ns.load(std::memory_order_relaxed);
        if (uniq >= 20) {
          s.uplink_pct = (int) std::min<uint64_t>(100, (d_data[(size_t) i] + d_dup[(size_t) i]) * 100 / uniq);
          s.first_pct = (int) (d_data[(size_t) i] * 100 / uniq);
        }
        s.rtt_ms10 = L.cl_rtt_ms10.load(std::memory_order_relaxed);
        st.push_back(s);
      }
      const uint8_t ext = radio_pick_id.load(std::memory_order_relaxed);
      if (radio_pick.current != ext) {
        radio_pick.reset(ext);  // on_hello 剛設了起點（主連線）
      }
      const uint8_t from = radio_pick.current;
      const auto res = radio_pick.update(st, now_ns);
      if (!res.changed || res.pick == 0) {
        return;
      }
      radio_pick_id.store(res.pick, std::memory_order_relaxed);
      std::string detail;
      for (const auto &s : st) {
        detail += std::format(" | link {}{}: uplink {}% first {}% rtt {}", (int) s.id, s.usable ? "" : " (not usable)", s.uplink_pct, s.first_pct,
                              s.rtt_ms10 == VIPLE_VR_LINK_RTT_UNKNOWN ? "?"s : std::format("{:.1f}ms", s.rtt_ms10 / 10.0));
      }
      for (int i = 0; i < n; ++i) {
        auto &L = *links[i];
        if (L.id.load(std::memory_order_relaxed) == res.pick && L.probing.load(std::memory_order_relaxed)) {
          // 自動模式下這條原本在探測：直接轉成送影像（同一顆無線電只會有它在送）
          // §VR-LINKCAP-HOLD：同一顆無線電時政策不停送（只有一條在送）；選路選到它就解除，免得兩邊對不上
          L.qhold.store(false, std::memory_order_relaxed);
          L.probing.store(false, std::memory_order_relaxed);
          L.sat_reset.store(true, std::memory_order_relaxed);
          L.gate.reset();
          L.promoted_ns.store(now_ns, std::memory_order_relaxed);
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-LINK] shared radio: video moves from link " << (int) from << " to link " << (int) res.pick << " ("
                      << res.reason << ")" << detail;
    }

    /**
     * 除了 self 以外，有沒有「真的比 self 好」的連線在送影像（沒有就不暫停 self）。
     * 要有實際送達率的證據：送達率 ≥ 80%，或比 self 這一秒實際送得出去的比例高出一截（self 幾乎送不動、對方有六七成
     * 也算）。剛恢復、PING 已經停了、或頭盔端其實收不到的連線都不算。2026-10-07 頭盔實測：家用 Wi-Fi 漫遊的那幾秒，
     * 正在卡住的適配器被判成「送不動」而暫停，只剩一條不通的。
     * primary 模式的待命連線不送影像、沒有送達率可看，只要求現在還通。
     */
    bool other_usable(const link_t &self, int64_t now_ns, int self_ok_pct) const {
      const int n = count.load(std::memory_order_acquire);
      for (int i = 0; i < n; ++i) {
        const auto &L = *links[i];
        if (&L == &self) {
          continue;
        }
        if (opt.video == options_t::video_e::primary) {
          if (fresh(L, now_ns) && now_ns >= L.muted_until_ns.load(std::memory_order_relaxed)) {
            return true;
          }
          continue;
        }
        const int d = L.deliv_pct.load(std::memory_order_relaxed);
        if (carrying(L, now_ns) && (d >= kUsableDelivPct || (d >= 0 && d >= self_ok_pct + kMuchBetterPct))) {
          return true;
        }
      }
      return false;
    }

    /// 除了 self 以外，有沒有送達率夠好（或剛開始送、還不知道）的連線在送影像。沒有的話，探測中的 self 量到夠快
    /// 就可以提前回來，不必等最短探測時間。
    bool good_carrier_besides(const link_t &self, int64_t now_ns) const {
      const int n = count.load(std::memory_order_acquire);
      for (int i = 0; i < n; ++i) {
        const auto &L = *links[i];
        const int d = L.deliv_pct.load(std::memory_order_relaxed);
        if (&L != &self && carrying(L, now_ns) && (d < 0 || d >= kUsableDelivPct)) {
          return true;
        }
      }
      return false;
    }

    int64_t fault_ms() const {
      return to_ns(clock::now()) / 1'000'000;
    }

    // §REVIEW-1111：每一條接收鏈（＝一個世代）用自己的緩衝區與來源端點。原本直接收進 link_t 的 rx_buf_v／rx_peer_v：
    // 重綁時舊 socket 的那一次接收還沒完成（cancel／close 只是把完成排進佇列），新 socket 就對同一塊記憶體再收一次，
    // 兩個未完成的接收寫同一塊緩衝區與同一個端點。現在各收各的，世代對了才複製進 link_t（都在 io 執行緒上）。
    template<size_t N>
    struct rx_ctx_t {
      std::array<uint8_t, N> buf {};
      udp::endpoint peer;
    };

    void arm_video(link_t &L, uint32_t gen, std::shared_ptr<rx_ctx_t<2048>> ctx = nullptr) {
      if (!ctx) {
        ctx = std::make_shared<rx_ctx_t<2048>>();
      }
      auto &c = *ctx;
      L.video_sock.async_receive_from(asio::buffer(c.buf), c.peer, [this, &L, gen, ctx = std::move(ctx)](const boost::system::error_code &ec, size_t n) mutable {
        // §VR-MULTILINK-HOTADD：先比對世代再碰 socket／緩衝區。重綁之後舊 socket 的 completion 一律作廢，
        // 否則它會重新 arm 舊 socket。
        if (L.rx_gen.load(std::memory_order_relaxed) != gen) {
          return;
        }
        if (stop.load(std::memory_order_relaxed) || ec == asio::error::operation_aborted) {
          return;
        }
        if (!ec) {
          n = std::min(n, L.rx_buf_v.size());
          std::memcpy(L.rx_buf_v.data(), ctx->buf.data(), n);
          L.rx_peer_v = ctx->peer;
          on_video_rx(L, n);
        }
        arm_video(L, gen, std::move(ctx));
      });
    }

    /// @param agen §AUDIO-TX-GUARD：音訊接收鏈的世代（L.audio_gen）。只重建音訊 socket 時用它作廢舊鏈，不必動共用的 rx_gen
    void arm_audio(link_t &L, uint32_t gen, uint32_t agen, std::shared_ptr<rx_ctx_t<256>> ctx = nullptr) {
      // 音訊 socket 只會收到 PING（讓 client 端的防火牆狀態維持住），內容不用看
      if (!ctx) {
        ctx = std::make_shared<rx_ctx_t<256>>();
      }
      auto &c = *ctx;
      L.audio_sock.async_receive_from(asio::buffer(c.buf), c.peer, [this, &L, gen, agen, ctx = std::move(ctx)](const boost::system::error_code &ec, size_t) mutable {
        if (L.rx_gen.load(std::memory_order_relaxed) != gen || L.audio_gen.load(std::memory_order_relaxed) != agen) {
          return;
        }
        if (stop.load(std::memory_order_relaxed) || ec == asio::error::operation_aborted) {
          return;
        }
        arm_audio(L, gen, agen, std::move(ctx));
      });
    }

    /**
     * §ML-LINUX（2026-12-06）：Linux 主機把非主連線的兩顆 socket 綁到擁有 server 位址的介面（判斷見 vr_link_bind.h）。
     * 呼叫端已 open＋bind 好兩顆 socket、握著 sock_mtx（或連線還沒公開）。設定失敗只記一行，照舊靠路由。
     * 其他平台什麼都不做（Windows 是 strong host 加上自己的選路，行為不變）。
     */
    void bind_link_device(link_t &L, const asio::ip::address_v4 &local, bool primary) {
      L.bound_dev.clear();
#if defined(__linux__)
      const auto d = pick_bind_device(local_ifaces_v4(), local.to_uint(), primary);
      if (d.reason != bind_reason_e::bind) {
        return;  // 主連線、單一網段、VPN：照路由走就對（不記，避免每條連線一行）
      }
      const int rp = sysctl_effective_max(ipv4_conf("all", "rp_filter"), ipv4_conf(d.ifname, "rp_filter"));
      const int arp_ign = sysctl_effective_max(ipv4_conf("all", "arp_ignore"), ipv4_conf(d.ifname, "arp_ignore"));
      const int arp_flt_all = ipv4_conf("all", "arp_filter");
      const int arp_flt_dev = ipv4_conf(d.ifname, "arp_filter");
      if (rp_filter_strict(rp)) {
        BOOST_LOG(warning) << "[VIPLE-ML-BIND] link " << (int) L.id << " on " << d.ifname << ": rp_filter=1 (strict) - the kernel may drop "
                           << "this link's PINGs because the route back to the client uses another card; the link then never confirms "
                           << "and the session stays on the other links (set net.ipv4.conf." << d.ifname << ".rp_filter=2 to allow it)";
      }
      if (!arp_allows_bind(arp_ign, arp_flt_all, arp_flt_dev)) {
        BOOST_LOG(info) << "[VIPLE-ML-BIND] link " << (int) L.id << " server " << local.to_string() << " (" << d.ifname
                        << "): not bound - arp_ignore=" << arp_ign << " arp_filter=" << arp_flt_all << "/" << arp_flt_dev
                        << ", another card may answer ARP for this address so packets can arrive elsewhere; sending follows the route table";
        return;
      }
      for (auto *s : {&L.video_sock, &L.audio_sock}) {
        if (const int err = bind_to_device(s->native_handle(), d.ifname); err != 0) {
          BOOST_LOG(warning) << "[VIPLE-ML-BIND] link " << (int) L.id << " SO_BINDTODEVICE " << d.ifname << " failed: " << std::strerror(err)
                             << " - sending follows the route table (it may leave through another card)";
          // 影像那顆綁好、音訊那顆失敗時把影像那顆解開，兩顆一致（長度 0＝解除）
          setsockopt(L.video_sock.native_handle(), SOL_SOCKET, SO_BINDTODEVICE, "", 0);
          return;
        }
      }
      L.bound_dev = d.ifname;
      BOOST_LOG(info) << "[VIPLE-ML-BIND] link " << (int) L.id << " bound to " << d.ifname << " (server " << local.to_string()
                      << "; rp_filter=" << rp << " arp_ignore=" << arp_ign << ")";
#else
      (void) local;
      (void) primary;
#endif
    }

    /**
     * §AUDIO-TX-GUARD（2026-12-06）：在 io 執行緒上只重建一條連線的音訊 socket（同一個本機位址與埠，client 不必重新 HELLO）。
     * 關掉舊的（連同 kernel 裡排著的舊封包）→ 同端點重開 → 非阻塞、小送出緩衝、重掛 QoS → 以新的 audio_gen 重新 arm。
     * 影像 socket、共用的 rx_gen、連線狀態都不動。gen＝排進來時的 rx_gen：中間被熱加入重綁過（整條換新）就不做。
     * 同埠重 bind 失敗（極少見：埠在這一瞬間被別的程式拿走）時這條連線的音訊停在關閉狀態，之後的送出照舊失敗、計數，
     * 音訊執行緒依退避再要求重建。
     */
    void rebuild_audio_sock(link_t &L, uint32_t gen) {
      struct clear_t {
        link_t &L;
        ~clear_t() {
          L.audio_rebuilding.store(false, std::memory_order_release);
        }
      } clear {L};
      if (stop.load(std::memory_order_relaxed) || L.rx_gen.load(std::memory_order_relaxed) != gen) {
        return;
      }
      const auto begin = clock::now();
      const udp::endpoint local = L.audio_local;
      if (local.port() == 0) {
        return;
      }
      boost::system::error_code ec;
      bool ok = false;
      {
        std::lock_guard sk {L.sock_mtx};  // 音訊執行緒的 send_to 也拿這把鎖
        L.qos_a.reset();  // QoS flow 綁在舊的 native handle 上，先釋放再關
        boost::system::error_code ign;
        L.audio_sock.cancel(ign);
        L.audio_sock.close(ign);
        L.audio_sock.open(local.protocol(), ec);
        if (!ec) {
          L.audio_sock.bind(local, ec);
        }
#if defined(__linux__)
        // §ML-LINUX：原本綁了介面就照樣綁（失敗只記一行，音訊照路由走）
        if (!ec && !L.bound_dev.empty()) {
          if (const int err = bind_to_device(L.audio_sock.native_handle(), L.bound_dev); err != 0) {
            BOOST_LOG(warning) << "[VIPLE-ML-BIND] link " << (int) L.id << " audio rebuild: SO_BINDTODEVICE " << L.bound_dev
                               << " failed: " << std::strerror(err);
          }
        }
#endif
        if (!ec) {
          L.audio_sock.non_blocking(true, ec);
        }
        if (!ec) {
          L.audio_sock.set_option(asio::socket_base::send_buffer_size {kAudioSockSndBuf}, ign);
          if (opt.audio_qos) {
            boost::asio::ip::address a = L.client_audio.address();
            L.qos_a = platf::enable_socket_qos((uintptr_t) L.audio_sock.native_handle(), a, L.client_audio.port(), platf::qos_data_type_e::audio, true);
          }
          ok = true;
        } else {
          L.audio_sock.close(ign);
        }
      }
      if (!ok) {
        BOOST_LOG(warning) << "[VIPLE-AUDIO-TX] link " << (int) L.id << " audio socket rebuild failed on " << local.address().to_string() << ":"
                           << local.port() << ": " << utf_utils::errmsg(ec) << " (audio on this link stays down until the next attempt)";
        return;
      }
      const uint32_t agen = L.audio_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
      arm_audio(L, gen, agen);
      L.audio_rebuilds.fetch_add(1, std::memory_order_relaxed);
      BOOST_LOG(info) << "[VIPLE-AUDIO-TX] link " << (int) L.id << " audio socket rebuilt on " << local.address().to_string() << ":" << local.port()
                      << " rebuildMs=" << std::format("{:.1f}", std::chrono::duration<double, std::milli>(clock::now() - begin).count());
    }

    /**
     * §VR-MULTILINK-HOTADD：在 io 執行緒上把一條連線的 socket 與接收鏈整個換掉（呼叫端已停掉 tx）。
     * 順序：先 ++rx_gen（讓已在佇列裡的舊 completion 全部作廢）→ 關舊 socket → 開新 socket →
     * 換端點與埠 → 重設狀態 → 重新 arm。回 false＝bind 失敗（舊 socket 已關，這條連線死亡）。
     */
    bool reset_link_sockets(link_t &L, const hello_link_t &h) {
      const uint32_t gen = L.rx_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
      try {
        std::lock_guard sk {L.sock_mtx};
        // QoS flow 綁在舊的 native handle 上，先釋放再關
        L.qos_v.reset();
        L.qos_a.reset();
        boost::system::error_code ec;
        L.video_sock.cancel(ec);
        L.video_sock.close(ec);
        L.audio_sock.cancel(ec);
        L.audio_sock.close(ec);

        // 綁在 client 配對到的 server 位址：不是本機位址就會 bind 失敗（拒絕這條連線）
        const auto local = to_v4(h.server_addr);
        for (auto *s : {&L.video_sock, &L.audio_sock}) {
          s->open(udp::v4());
          s->bind(udp::endpoint {local, 0});
          s->non_blocking(true);
          boost::system::error_code sec;
          s->set_option(asio::socket_base::send_buffer_size {s == &L.audio_sock ? kAudioSockSndBuf : kSockSndBuf}, sec);
        }
        bind_link_device(L, local, L.primary.load(std::memory_order_relaxed));  // §ML-LINUX（其他平台不做事）
        L.audio_local = L.audio_sock.local_endpoint();
        L.client_video = udp::endpoint {to_v4(h.client_addr), h.client_video_port};
        L.client_audio = udp::endpoint {to_v4(h.client_addr), h.client_audio_port};
        L.rx_peer_v = {};
        L.rx_peer_a = {};
        L.server_video_port = L.video_sock.local_endpoint().port();
        L.server_audio_port = L.audio_sock.local_endpoint().port();

        // 和單一路徑一致：新的 socket 也要加入 QoS flow
        if (opt.video_qos) {
          boost::asio::ip::address a = L.client_video.address();
          L.qos_v = platf::enable_socket_qos((uintptr_t) L.video_sock.native_handle(), a, L.client_video.port(), platf::qos_data_type_e::video, true);
        }
        if (opt.audio_qos) {
          boost::asio::ip::address a = L.client_audio.address();
          L.qos_a = platf::enable_socket_qos((uintptr_t) L.audio_sock.native_handle(), a, L.client_audio.port(), platf::qos_data_type_e::audio, true);
        }
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINK] hot-add link " << (int) L.id << " socket rebuild failed: " << utf_utils::acp_to_utf8(e.what());
        return false;
      }

      // §REVIEW-1215 R027：id／desc／dedicated 都在 io 執行緒、arm 之前就改好，不讓接收鏈與其他執行緒在重綁途中讀到舊值；
      // 原本由控制執行緒在 reset_link_sockets 返回後才寫，和已 arm 的接收鏈構成 data race。
      L.id.store(h.id, std::memory_order_relaxed);
      L.desc = h;
      L.dedicated.store((h.flags & VIPLE_VR_LINK_F_DEDICATED) != 0, std::memory_order_relaxed);
      // 重設這條連線的狀態：舊的確認、佇列與統計都不能帶到新的路徑上
      L.last_confirmed_ns.store(0, std::memory_order_relaxed);
      L.last_ping_ns.store(0, std::memory_order_relaxed);
      L.muted_until_ns.store(0, std::memory_order_relaxed);
      L.qhold.store(false, std::memory_order_relaxed);  // §VR-LINKCAP-HOLD：新的路徑重新判斷
      L.probing.store(opt.video == options_t::video_e::automatic && !L.primary, std::memory_order_relaxed);
      L.gate_reset.store(true, std::memory_order_relaxed);
      L.sat_reset.store(true, std::memory_order_relaxed);
      L.fast_probes.store((int) kProbeFastCount, std::memory_order_relaxed);
      L.strikes.store(0, std::memory_order_relaxed);
      L.promoted_ns.store(0, std::memory_order_relaxed);
      L.last_probe_ns.store(0, std::memory_order_relaxed);
      L.probe_until_ns.store(0, std::memory_order_relaxed);
      L.small_since_ns.store(0, std::memory_order_relaxed);
      L.deliv = {};
      L.updelay = {};
      L.up_excess_ms10.store(0, std::memory_order_relaxed);
      L.down_rtt_ms10.store(-1, std::memory_order_relaxed);
      L.deliv_pct.store(-1, std::memory_order_relaxed);
      L.gate.reset();
      L.sat.restart();  // tx 已停：這不是 tx 執行緒的資料競爭
      {
        std::lock_guard lk {L.mtx};
        L.q.clear();
        L.rq.clear();
        L.q_bytes = 0;
        L.rq_pending.store(false, std::memory_order_relaxed);
      }
      arm_video(L, gen);
      arm_audio(L, gen, L.audio_gen.load(std::memory_order_relaxed));
      return true;
    }

    /**
     * §VR-MULTILINK-HOTADD：停掉舊 tx，在 io 執行緒就地換 socket，再起新的 tx（沿用同一個 link_t 物件位址）。
     * 呼叫端（control 執行緒，握 hello_mtx）已決定要重綁／回收哪個 slot。
     */
    // §REVIEW-1111：HELLO 帶來的兩個位址只收一般的單播位址。0.0.0.0 當本機位址會 bind 成功（＝所有介面），
    // 「不是本機位址就 bind 失敗」那道檢查擋不住它；對方位址是廣播／多播時，影像會整路送到那裡。
    static bool link_addrs_ok(const hello_link_t &h) {
      const auto local = to_v4(h.server_addr);
      const auto peer = to_v4(h.client_addr);
      return !local.is_unspecified() && !local.is_multicast() && local != asio::ip::address_v4::broadcast() &&
             !peer.is_unspecified() && !peer.is_multicast() && peer != asio::ip::address_v4::broadcast();
    }

    bool rebuild_link(link_t &L, const hello_link_t &h, uint8_t old_id) {
      const auto begin = clock::now();
      if (!link_addrs_ok(h)) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINK] hot-add link " << (int) old_id << " refused: not a unicast address";
        return false;
      }
      L.retire.store(true, std::memory_order_relaxed);
      L.cv.notify_all();
      if (L.tx.joinable()) {
        L.tx.join();
      }
      L.retire.store(false, std::memory_order_relaxed);

      // §REVIEW-1111：原本等 500 ms 沒等到就當失敗、把埠清成 0 返回，但排進 io 執行緒的重綁之後照樣會做完：
      // socket 換了、接收也開了，卻沒有人把送出執行緒拉回來——連線變成「收得到、沒有人送」，而且兩條執行緒同時寫埠。
      // 現在這件事只有一個結果：0＝還沒開始、1＝io 執行緒已經開始做、2＝這邊放棄了（io 執行緒看到就不做）。
      auto claim = std::make_shared<std::atomic<int>>(0);
      auto done = std::make_shared<std::promise<bool>>();
      auto future = done->get_future();
      asio::post(io, [this, &L, h, done, claim] {
        int expect = 0;
        if (!claim->compare_exchange_strong(expect, 1)) {
          done->set_value(false);
          return;
        }
        bool ok = false;
        try {
          ok = reset_link_sockets(L, h);
        } catch (...) {
        }
        done->set_value(ok);
      });

      bool ok = false;
      if (future.wait_for(500ms) == std::future_status::ready) {
        ok = future.get();
      } else {
        int expect = 0;
        if (claim->compare_exchange_strong(expect, 2)) {
          // 還沒開始就放棄：socket 沒有動過，用原來的把送出執行緒接回去（這條連線本來就是死的才會來重綁，
          // client 下一則 HELLO 會再試一次）
          BOOST_LOG(warning) << "[VIPLE-VR-LINK] hot-add link " << (int) old_id << " socket rebuild timed out (io thread busy); keeping the old sockets";
          L.tx = std::thread {[this, &L] {
            tx_loop(L);
          }};
          return false;
        }
        ok = future.get();  // io 執行緒已經在做了：等它做完（只是關開 socket，很快）
      }
      if (!ok) {
        L.server_video_port = 0;
        L.server_audio_port = 0;
        return false;
      }

      L.epoch = h.epoch;
      ++L.rebinds;
      L.tx = std::thread {[this, &L] {
        tx_loop(L);
      }};
      BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add " << (old_id == h.id ? "rebind" : "slot reclaim") << " link " << (int) h.id
                      << " epoch=" << (int) h.epoch << " server " << to_v4(h.server_addr).to_string() << " video:" << L.server_video_port
                      << " audio:" << L.server_audio_port << " <-> client " << to_v4(h.client_addr).to_string() << " video:"
                      << h.client_video_port << " audio:" << h.client_audio_port
                      << " rebindMs=" << std::format("{:.1f}", std::chrono::duration<double, std::milli>(clock::now() - begin).count());
      return true;
    }

    void on_video_rx(link_t &L, size_t n) {
      VIPLE_VR_LINK_HDR hdr;
      if (n < sizeof(hdr)) {
        L.rx_bad.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      std::memcpy(&hdr, L.rx_buf_v.data(), sizeof(hdr));
      // 來源必須是 LINK_HELLO（走加密控制通道）宣告的那個端點
      if (hdr.magic[0] != VIPLE_VR_LINK_MAGIC0 || hdr.magic[1] != VIPLE_VR_LINK_MAGIC1 || L.rx_peer_v != L.client_video) {
        L.rx_bad.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      if (opt.fault.blocked(L.id, fault_ms())) {
        return;
      }

      const int64_t now_ns = to_ns(clock::now());
      if (hdr.type == VIPLE_VR_LINK_T_PING) {
        // §REVIEW-1215 R027：不修——PING 是明文、沒有 MAC（只檢查來源端點與 magic）；加驗證要改 PING 版面與旗標位元，
        // 是跨 server／Qt／Android 的協定改動，舊 client 會被拒。
        L.rx_ping.fetch_add(1, std::memory_order_relaxed);
        L.last_ping_ns.store(now_ns, std::memory_order_relaxed);
        if (n >= sizeof(hdr) + sizeof(VIPLE_VR_LINK_PING)) {
          VIPLE_VR_LINK_PING ping;
          std::memcpy(&ping, L.rx_buf_v.data() + sizeof(hdr), sizeof(ping));
          L.cl_rx_pkts.store(ping.rxPkts, std::memory_order_relaxed);
          L.cl_rx_used.store(ping.rxUsed, std::memory_order_relaxed);
          L.cl_rtt_ms10.store(ping.rttMs10, std::memory_order_relaxed);
          L.cl_burst_mbps.store(ping.burstMbps, std::memory_order_relaxed);
          L.deliv.on_ping(L.tx_pkts.load(std::memory_order_relaxed), ping.rxPkts, now_ns, hdr.arg);
          L.updelay.on_ping(hdr.arg, now_ns);
          L.up_excess_ms10.store((int) std::min(L.updelay.excess_ms() * 10.0, 60'000.0), std::memory_order_relaxed);
          L.down_rtt_ms10.store(L.updelay.down_rtt_ms10(ping.rttMs10 == VIPLE_VR_LINK_RTT_UNKNOWN ? -1 : (int) ping.rttMs10), std::memory_order_relaxed);
          L.deliv_pct.store(L.deliv.pct, std::memory_order_relaxed);
          if (L.probing.load(std::memory_order_relaxed)) {
            const uint32_t tx_now = (uint32_t) L.tx_pkts.load(std::memory_order_relaxed);
            if (L.gate_reset.exchange(false, std::memory_order_relaxed)) {
              L.gate.reset(ping.burstSeq, tx_now, ping.rxPkts);
            }
            // 門檻用近 30 秒的位元率峰值算：斷訊當下 ABR 把位元率砍得很低，照那個值算等於沒有門檻
            const uint32_t need = probe_need_mbps(std::max(video_mbps.load(std::memory_order_relaxed), video_peak_mbps.load(std::memory_order_relaxed)));
            const int need_good = probe_need_good(L.strikes.load(std::memory_order_relaxed));
            // 量到夠快之後，還要過了最短探測時間才回來——除非現在沒有任何一條送達率夠好的連線在送，那就不等了。
            // burstMbps 65535＝整個探測幀同一瞬間到（一個聚合框就送完），頭盔量不出數字但確定夠快，照樣算一次合格的量測
            // §VR-LINKCAP-HOLD：政策停送中不放行（閘門照樣量；G6 的差 Wi-Fi 往返 600 ms 時也回報過 65535）
            if (L.gate.on_report(ping.burstSeq, ping.burstMbps, need, L.probes.load(std::memory_order_relaxed), need_good, tx_now, ping.rxPkts) &&
                !L.qhold.load(std::memory_order_relaxed) &&
                (now_ns >= L.muted_until_ns.load(std::memory_order_relaxed) || !good_carrier_besides(L, now_ns))) {
              L.promoted_ns.store(now_ns, std::memory_order_relaxed);
              L.muted_until_ns.store(0, std::memory_order_relaxed);
              L.sat_reset.store(true, std::memory_order_relaxed);
              L.probing.store(false, std::memory_order_relaxed);
              L.gate.reset();
              L.promotions.fetch_add(1, std::memory_order_relaxed);
              if (ping.burstMbps == 65535) {
                BOOST_LOG(info) << "[VIPLE-VR-LINK] link " << (int) L.id << " measured faster than measurable (need " << need
                                << " Mbps) - video starts on it (strikes " << L.strikes.load(std::memory_order_relaxed) << ')';
              } else {
                BOOST_LOG(info) << "[VIPLE-VR-LINK] link " << (int) L.id << " measured " << ping.burstMbps << " Mbps (need " << need
                                << ") - video starts on it (strikes " << L.strikes.load(std::memory_order_relaxed) << ')';  // §VR-RADIO-BUDGET-EVIDENCE-1214
              }
            }
          }
          if (ping.maxGapMs > L.cl_gap_max_ms.load(std::memory_order_relaxed)) {
            L.cl_gap_max_ms.store(ping.maxGapMs, std::memory_order_relaxed);
          }
          if (ping.flags & VIPLE_VR_LINK_PING_F_CONFIRMED) {
            if (L.last_confirmed_ns.exchange(now_ns, std::memory_order_relaxed) == 0) {
              BOOST_LOG(info) << "[VIPLE-VR-LINK] link " << (int) L.id << " confirmed (both directions pass)";
            }
          }
        }
        maybe_pick_radio(now_ns);  // §VR-LINK-RADIO-PICK
        // §CTRL-HOST-GONE：控制連線在這端已經不在時，PONG 後面附 4 B 本體帶旗標（16 B）；平常照舊只回 12 B 標頭
        std::array<uint8_t, kPongMaxLen> pong_buf_v;
        const size_t pong_len = build_pong(hdr, ctrl_gone.load(std::memory_order_relaxed), pong_buf_v);
        if (const int delay_ms = opt.fault.delay(L.id); delay_ms > 0) {
          // 故障注入的延遲：PONG 也晚「來回各一趟」才回，client 量到的往返時間才和影像／補包的延遲對得上
          auto timer = std::make_shared<asio::steady_timer>(io, std::chrono::milliseconds {2 * delay_ms});
          timer->async_wait([this, &L, pong = pong_buf_v, pong_len, timer](const boost::system::error_code &tec) {
            if (tec || stop.load(std::memory_order_relaxed)) {
              return;
            }
            boost::system::error_code ec;
            std::lock_guard sk {L.sock_mtx};
            L.video_sock.send_to(asio::buffer(pong.data(), pong_len), L.client_video, 0, ec);
          });
          return;
        }
        boost::system::error_code ec;
        std::lock_guard sk {L.sock_mtx};
        L.video_sock.send_to(asio::buffer(pong_buf_v.data(), pong_len), L.client_video, 0, ec);  // 非阻塞；送不出去就算了
        return;
      }

      if (hdr.type == VIPLE_VR_LINK_T_DATA) {
        if (n < sizeof(hdr) + crypto::cipher::tag_size + 2) {
          L.rx_bad.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        if (!replay.fresh(hdr.seq)) {
          L.rx_dup.fetch_add(1, std::memory_order_relaxed);  // 另一條連線已經送到
          return;
        }
        std::fill(iv.begin(), iv.end(), (uint8_t) 0);
        std::memcpy(iv.data(), &hdr.seq, sizeof(hdr.seq));
        iv[10] = 'C';  // Client originated
        iv[11] = 'L';  // Link datagram（控制通道是 'C'、影像是 'V'）
        const std::string_view tagged {(const char *) L.rx_buf_v.data() + sizeof(hdr), n - sizeof(hdr)};
        if (cipher.decrypt(tagged, plaintext, &iv) != 0 || plaintext.size() < 2) {
          L.rx_bad.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        replay.mark(hdr.seq);
        L.rx_data.fetch_add(1, std::memory_order_relaxed);
        // §VR-ML-ADAPTER-1214：上行不重複資料的到達空檔（radio_dual_t 看兩條都送有沒有拖垮手把姿態上行）
        if (up_last_ns != 0 && now_ns > up_last_ns) {
          up_gap_max_ns = std::max<int64_t>(up_gap_max_ns, now_ns - up_last_ns);
        }
        up_last_ns = now_ns;
        const uint16_t ptype = (uint16_t) (plaintext[0] | (plaintext[1] << 8));
        if (ptype == VIPLE_VR_PTYPE_C2S) {
          // §VR-LINK-CTRL：沒協商這個功能就不收（舊行為：只認 0x5506）
          if (!(features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_CTRL)) {
            return;
          }
          L.rx_ctl.fetch_add(1, std::memory_order_relaxed);
          if (const int delay_ms = opt.fault.delay(L.id); delay_ms > 0 && on_c2s) {
            // 故障注入的延遲（開發用）：這條連線收到的 0x5507（NACK／LOSS／LATCH）也晚這麼久才處理（上行那一趟）。
            // PONG 已經晚「來回各一趟」；回報若是立刻處理，補包只晚下行那一趟，實際的「回報→補包到齊」比 client 量到的
            // 往返時間短，用這條規則驗 §VR-REPAIR-RTT 會高估補包趕得上的機率
            auto payload = std::make_shared<std::string>((const char *) plaintext.data() + 2, plaintext.size() - 2);
            auto timer = std::make_shared<asio::steady_timer>(io, std::chrono::milliseconds {delay_ms});
            timer->async_wait([this, id = L.id.load(std::memory_order_relaxed), payload, timer](const boost::system::error_code &tec) {
              if (tec || stop.load(std::memory_order_relaxed)) {
                return;
              }
              on_c2s(id, VIPLE_VR_PTYPE_C2S, std::string_view {*payload});
            });
            return;
          }
        }
        if (on_c2s && on_c2s(L.id.load(std::memory_order_relaxed), ptype, std::string_view {(const char *) plaintext.data() + 2, plaintext.size() - 2})) {
          L.trk_first.fetch_add(1, std::memory_order_relaxed);
        }
        return;
      }

      L.rx_bad.fetch_add(1, std::memory_order_relaxed);
    }

    /**
     * 短暫睡眠（tx 執行緒）。不能用 std::this_thread::sleep_for：Windows 11 上沒有可見視窗的行程（我們是 service）
     * 拿不到調高的系統計時解析度，要求睡 0.3 ms 實際會睡到下一個 15.6 ms 的 tick（2026-10-07 實測：要求 4 ms，
     * 睡了 7～15.6 ms）。would_block 之後「稍等再試」因此變成每次等十幾毫秒，一批的期限（兩個幀週期）內只試得了
     * 一兩次——鏈路只是短暫塞住也會被當成送不動。高解析度的 waitable timer（影像執行緒的節拍也用它）不受影響。
     */
    void precise_sleep(link_t &L, std::chrono::nanoseconds d) {
      if (d.count() <= 0) {
        return;
      }
      if (L.hp && *L.hp) {
        L.hp->sleep_for(d);
      } else {
        std::this_thread::sleep_for(d);
      }
    }

    /// 故障注入的限速：依速率上限逐封包排隊。回 false＝排到期限之後了（等同 would_block 到期限）
    bool fault_pace(link_t &L, uint32_t pkt_size, clock::time_point deadline) {
      const int cap_mbps = opt.fault.rate_cap(L.id);
      if (cap_mbps <= 0) {
        return true;
      }
      const auto due = std::max(L.fault_next_free, clock::now());
      if (due > deadline) {
        return false;
      }
      while (clock::now() < due) {
        std::this_thread::yield();
      }
      L.fault_next_free = due + std::chrono::nanoseconds {(int64_t) pkt_size * 8 * 1000 / cap_mbps};
      return true;
    }

    /// 非阻塞送一個封包，would_block 就重試到期限。回傳 1＝送出、0＝跳過（其他錯誤，例如網卡剛斷線）、-1＝期限到了
    int send_one(link_t &L, const uint8_t *data, uint32_t size, clock::time_point deadline) {
      const auto buf = asio::buffer(data, size);
      for (;;) {
        boost::system::error_code ec;
        {
          std::lock_guard sk {L.sock_mtx};
          L.video_sock.send_to(buf, L.client_video, 0, ec);
        }
        if (!ec) {
          return 1;
        }
        if (ec == asio::error::would_block || ec == asio::error::try_again) {
          if (clock::now() >= deadline || stop.load(std::memory_order_relaxed) || L.retire.load(std::memory_order_relaxed)) {
            return -1;
          }
          precise_sleep(L, kBlockRetry);
          continue;
        }
        L.tx_err.fetch_add(1, std::memory_order_relaxed);
        return 0;
      }
    }

#ifdef _WIN32
    /**
     * §PERF-1113（審查 05 第 1 項）：批次裡從 first 開始的 count 個封包用一次 WSASendMsg＋UDP_SEND_MSG_SIZE 交給系統
     * （封包本來就連續、等長；系統照 pkt_size 切回一個個資料報，線上的位元組和逐包送完全相同）。socket 仍是非阻塞：
     * would_block 時這一段都沒送，和 send_one 一樣重試到期限。sock_mtx 只包住那一次系統呼叫。
     * 回傳 1＝這一段整批送出、-1＝期限到了（這一段一個都沒送；呼叫端保留前面已送出的段）、0＝其他錯誤（這一段一個都沒送；呼叫端從 first 退回逐包）
     */
    int send_batch_uso(link_t &L, const batch_t &b, uint32_t first, uint32_t count, clock::time_point deadline, int &err) {
      const char *const data = (const char *) b.data.data() + (size_t) first * b.pkt_size;
      for (;;) {
        int r;
        {
          std::lock_guard sk {L.sock_mtx};
          const boost::asio::ip::address target = L.client_video.address();
          r = platf::send_uso_nonblocking((uintptr_t) L.video_sock.native_handle(), target, L.client_video.port(),
                                          data, b.pkt_size, count, &err);
        }
        if (r > 0) {
          return 1;
        }
        if (r < 0) {
          return 0;
        }
        if (clock::now() >= deadline || stop.load(std::memory_order_relaxed) || L.retire.load(std::memory_order_relaxed)) {
          return -1;
        }
        precise_sleep(L, kBlockRetry);
      }
    }
#endif

    /// §VR-LINK-REPAIR：送一批補包（tx 執行緒）。期限很短（補了來不及就沒有意義）；不進飽和統計，也不受成串掉包的
    /// 注入影響（那條規則只算第一次送出的封包）。鏈路空檔的注入照樣適用：那段時間送什麼都到不了。
    void send_repair(link_t &L, batch_t &b) {
      const std::chrono::milliseconds fault_delay {opt.fault.delay(L.id)};
      if (fault_delay.count() > 0) {
        precise_sleep(L, b.enq + fault_delay - clock::now());
      }
      const auto deadline = b.enq + fault_delay + kRepairMaxAge;
      const auto begin = clock::now();
      const auto wait_us = (uint32_t) std::clamp<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(begin - b.enq).count(), 0, UINT32_MAX);
      if (wait_us > L.repair_wait_max_us.load(std::memory_order_relaxed)) {
        L.repair_wait_max_us.store(wait_us, std::memory_order_relaxed);
      }
      uint32_t sent = 0;
      if (opt.fault.blocked(L.id, to_ns(b.enq) / 1'000'000)) {
        L.drop_fault.fetch_add(b.count, std::memory_order_relaxed);
      } else if (begin > deadline) {
        // 在佇列裡等過頭了（tx 執行緒卡在某個影像封包的 would_block 重試，那一段不看補包佇列）：整批不送，
        // 算進 late。socket 剛恢復可寫就先塞一批來不及的補包，只會讓後面的新影像更晚
      } else {
        for (uint32_t k = 0; k < b.count; ++k) {
          // send_one 送得出去時不看期限：送到一半才過期的也在這裡停
          if (k != 0 && clock::now() > deadline) {
            break;
          }
          if (!fault_pace(L, b.pkt_size, deadline)) {
            break;
          }
          const int r = send_one(L, b.data.data() + (size_t) k * b.pkt_size, b.pkt_size, deadline);
          if (r < 0) {
            break;
          }
          sent += r > 0 ? 1 : 0;
        }
      }
      L.tx_pkts.fetch_add(sent, std::memory_order_relaxed);  // 補包也算這條連線送出的封包：頭盔端的收包數同樣會算到它
      L.tx_bytes.fetch_add(sent * (uint64_t) b.pkt_size, std::memory_order_relaxed);
      L.repair_tx.fetch_add(sent, std::memory_order_relaxed);
      L.repair_drop.fetch_add(b.count - sent, std::memory_order_relaxed);
      if (L.repair_logs++ < 12 || L.repair_logs % 50 == 0) {  // 每場每條連線前 12 筆照印，之後每 50 筆一筆
        BOOST_LOG(info) << "[VIPLE-VR-REPAIR] link " << (int) L.id << " sent " << sent << '/' << b.count << " repair pkts, queued "
                        << std::format("{:.1f}", wait_us / 1000.0) << " ms, sending took "
                        << std::format("{:.1f}", std::chrono::duration<double, std::milli>(clock::now() - begin).count()) << " ms";
      }
    }

    /// §VR-LINK-PUNCH：Linux 主機的狀態防火牆（ufw／firewalld／nftables 的 ct state established）會丟掉
    /// 沒有連線狀態的入站 UDP。多連線的埠是臨時綁的（bind 0），不在一般放行的串流埠裡，client 的 PING 到不了，
    /// 於是永遠沒有 PONG、連線不確認，影像退回主通道、補包與 T_MV（協力補幀向量）無路可送。
    /// 2026-12-03 CachyOS 實測（ufw 預設 DROP、只放行 47998-48000/48002/48010）：kernel log 的 [UFW BLOCK]
    /// 正好是 client → 這幾顆臨時埠，link 的 rx ping=0。先從同一顆 socket 朝 client 的影像端點送一個短封包，
    /// conntrack 就會把 client 回來的 PING 當成已建立的流量。封包只有 4 個 0：比連線標頭短，
    /// client（含已發佈版）的 onVideoCtrl 直接丟掉。不要打音訊 socket：那邊收到的資料報會直接交去解碼。
    /// 只在 Linux 做：Windows 的安裝程式是對執行檔開防火牆例外，臨時埠本來就收得到。
    void punch_return_path(link_t &L) {
#if defined(__linux__)
      static constexpr uint8_t kPunch[4] = {0, 0, 0, 0};
      boost::system::error_code ec;
      std::lock_guard sk {L.sock_mtx};
      L.video_sock.send_to(asio::buffer(kPunch), L.client_video, 0, ec);
#else
      (void) L;
#endif
    }

    /// 補包佇列裡有東西就全部送掉（tx 執行緒）
    void flush_repairs(link_t &L) {
      for (;;) {
        if (L.retire.load(std::memory_order_relaxed)) {
          return;
        }
        batch_t r;
        {
          std::lock_guard lk {L.mtx};
          if (L.rq.empty()) {
            L.rq_pending.store(false, std::memory_order_relaxed);
            return;
          }
          r = std::move(L.rq.front());
          L.rq.pop_front();
        }
        send_repair(L, r);
        std::lock_guard lk {L.mtx};
        if (L.pool.size() < 16) {
          L.pool.push_back(std::move(r.data));
        }
      }
    }

    void tx_loop(link_t &L) {
      platf::set_thread_name("vr::link" + std::to_string((int) L.id));
      // §REVIEW-1111：和一般的影像送出執行緒相同的優先權。原本這幾條停在一般優先權，host 的 CPU 被遊戲吃滿時，
      // 多連線這條路的影像與補包會排在後面。
      platf::adjust_thread_priority(platf::thread_priority_e::high);
      L.hp = platf::create_high_precision_timer();
#if defined(__linux__)
      const int64_t punch_start_ns = to_ns(clock::now());
      int64_t last_punch_ns = 0;
      bool punch_confirmed_logged = false;
      bool punch_warned = false;
#endif
      while (!stop.load(std::memory_order_relaxed) && !L.retire.load(std::memory_order_relaxed)) {
#if defined(__linux__)
        // §VR-LINK-PUNCH：還沒確認（或確認已過期）就每 200 ms 打一次。client 每 250 ms 送 PING，洞一開下一發就進得來。
        // 確認之後 PING 持續進來，conntrack 的狀態一直是新的，不必再打。
        {
          const int64_t now_ns = to_ns(clock::now());
          if (!alive(L, now_ns)) {
            if (now_ns - last_punch_ns >= 200'000'000) {
              punch_return_path(L);
              last_punch_ns = now_ns;
            }
            // 打了 5 秒還一個 PING 都沒收到＝這條路不通（打洞擋不住的防火牆、或 client 端擋了）。
            // 場次照常：影像走主通道，這條連線的補包與 T_MV 不會有；client 收不到 T_MV 會自己退回本機補幀。
            if (!punch_warned && L.last_ping_ns.load(std::memory_order_relaxed) == 0 && now_ns - punch_start_ns >= 5'000'000'000) {
              punch_warned = true;
              BOOST_LOG(warning) << "[VIPLE-VR-LINK] link " << (int) L.id << " no client ping after 5 s on UDP port " << L.server_video_port
                                 << "; the host firewall probably drops it. This link stays down: video uses the main channel,"
                                 << " no repair or server-assisted vectors on it. Allow inbound UDP from the client to this process to fix it";
            }
          } else if (!punch_confirmed_logged) {
            punch_confirmed_logged = true;
            BOOST_LOG(info) << "[VIPLE-VR-LINK] link " << (int) L.id << " confirmed "
                            << (now_ns - punch_start_ns) / 1'000'000 << " ms after start (return-path punch on)";
          }
        }
#endif
        batch_t b;
        {
          std::unique_lock lk {L.mtx};
          L.cv.wait_for(lk, 100ms, [&] {
            return stop.load(std::memory_order_relaxed) || L.retire.load(std::memory_order_relaxed) || !L.q.empty() || !L.rq.empty();
          });
          if (stop.load(std::memory_order_relaxed) || L.retire.load(std::memory_order_relaxed)) {
            break;
          }
          if (!L.rq.empty()) {
            lk.unlock();
            flush_repairs(L);  // 補包優先：它的期限只有幾毫秒
            continue;
          }
          if (L.q.empty()) {
            continue;
          }
          b = std::move(L.q.front());
          L.q.pop_front();
          L.q_bytes -= b.data.size();
        }

        // 故障注入：這條連線的每一批都晚這麼久才送（模擬落後的鏈路）
        const std::chrono::milliseconds fault_delay {opt.fault.delay(L.id)};
        if (fault_delay.count() > 0) {
          precise_sleep(L, b.enq + fault_delay - clock::now());
        }

        const auto begin = clock::now();
        // §VR-LINK-FRESH（2026-10-08）：always 模式下，另有一條送達率正常的連線在送時，這條的批次只留四分之一的期限
        // （約半個幀週期）。送不動的鏈路照原本的期限排隊，送出去的都是晚兩個幀週期的舊資料——頭盔收到時那一幀
        // 早就由另一條湊齊了，白佔空中時間，還讓頭盔以為這條平常就落後幾十毫秒而延後回報缺包（10-07 晚實測：
        // 落後 30～50 ms、被採用的封包接近 0）。期限縮短後，它送出去的一定是當下這一幀的資料。
        const bool fresh_only = opt.video == options_t::video_e::always && good_carrier_besides(L, to_ns(begin));
        const std::chrono::microseconds max_age {max_age_us.load(std::memory_order_relaxed)};
        const auto deadline = b.enq + fault_delay + (fresh_only ? max_age / 4 : max_age);
        // §VR-PACE：這一批要不要攤開送。兩種情況照舊一次送完——
        //  - fresh_only：期限只剩半個幀週期，攤開到接近一個幀週期的話後半段全部過期（兩條都在送時會兩條都丟後半幀）；
        //    這時另一條本來就各送一份，短暫空檔由它補。
        //  - 探測中：頭盔是從「整批封包多快到齊」量這條鏈路的速度，攤開了量到的就是我們自己的送出節奏。
        const uint32_t pace_gap_ns = (fresh_only || L.probing.load(std::memory_order_relaxed)) ? 0 : b.pace_gap_ns;
        size_t sent = 0;
        bool faulted = false;
        if (opt.fault.blocked(L.id, to_ns(b.enq) / 1'000'000)) {  // 以入列時刻判斷：每條連線的同一批入列時刻相同，互補的規則不會把同一批在兩條都丟掉
          faulted = true;
          L.drop_fault.fetch_add(b.count, std::memory_order_relaxed);
        } else if (begin > deadline) {
          L.drop_age.fetch_add(b.count, std::memory_order_relaxed);
        } else {
          const auto burst = opt.fault.burst_rule(L.id);
          uint32_t k_begin = 0;
#ifdef _WIN32
          // §PERF-1113（審查 05 第 1 項）：opt.video_uso 開著時整批一次系統呼叫送出（預設關＝走下面原本的逐包迴圈）。
          // 故障注入的成串掉包與限速是逐包的規則，開著時維持逐包。補包插隊改成在整批之前檢查一次（一批不到 0.1 ms）。
          // 整批失敗（不是 would_block）就退回逐包把這一批送完；逐包送得出去才認定是這條連線不支援，之後不再試
          bool uso_failed = false;
          bool uso_sent_all = false;
          uint32_t fallback_from = 0;
          int uso_err = 0;
          if (opt.video_uso && !L.uso_off && b.count > 1 && burst.pkts <= 0 && opt.fault.rate_cap(L.id) <= 0 &&
              pace_gap_ns == 0) {  // §VR-PACE：要攤開送的幀不可以整批交給系統
            const size_t per_call = ::vr::multilink::uso_batch_packets(b.pkt_size, 0);
            if (per_call == 0) {
              // 單包就超過系統上限：這一整批只能逐包送
              L.uso_fallback.fetch_add(1, std::memory_order_relaxed);
            } else {
              if (L.rq_pending.load(std::memory_order_relaxed) && fault_delay.count() == 0) {
                flush_repairs(L);
              }
              uint32_t done = 0;
              bool stopped = false;
              while (done < b.count) {
                const uint32_t n = (uint32_t) std::min<size_t>(per_call, b.count - done);
                const int r = send_batch_uso(L, b, done, n, deadline, uso_err);
                if (r > 0) {
                  done += n;
                  continue;
                }
                if (r < 0) {
                  // 期限到了：前面的段已送出，這一段和剩下的不送（不重送已送出的）
                  sent = done;
                  k_begin = b.count;
                  stopped = true;
                  break;
                }
                // 非 would_block 錯誤：這一段一個都沒送；前面的段照算，從這裡退回逐包
                uso_failed = true;
                fallback_from = done;
                sent = done;
                k_begin = done;
                stopped = true;
                break;
              }
              if (!stopped) {
                sent = b.count;
                k_begin = b.count;
                uso_sent_all = true;
              }
            }
          }
#endif
          for (uint32_t k = k_begin; k < b.count; ++k) {
            // §VR-LINK-REPAIR：補包插隊（送影像批次的途中也先送）。有延遲注入時不插，維持「晚到」的順序
            if (L.rq_pending.load(std::memory_order_relaxed) && fault_delay.count() == 0) {
              flush_repairs(L);
            }
            if (burst.pkts > 0) {
              // 故障注入：每隔一段時間連續掉幾個封包。算「送出了」（鏈路上掉的）：頭盔收不到，送達率會反映出來
              const int64_t t = to_ns(clock::now());
              const int64_t period = (int64_t) burst.period_ms * 1'000'000;
              if (L.burst_next_ns == 0) {
                L.burst_next_ns = t + period;
              } else if (t >= L.burst_next_ns) {
                L.burst_left = (uint32_t) burst.pkts;
                L.burst_next_ns += period;
                if (L.burst_next_ns <= t) {
                  L.burst_next_ns = t + period;
                }
              }
              if (L.burst_left > 0) {
                --L.burst_left;
                ++sent;
                L.drop_fault.fetch_add(1, std::memory_order_relaxed);
                continue;
              }
            }
            // §VR-PACE：這一幀的封包照固定間隔送。排程是絕對時刻，而且以「這一幀自己入列的時刻」為起點（第 k 個封包
            // 排在入列＋k 個間隔）：睡過頭、或上一幀還沒送完而晚開始時，已經到時刻的封包立刻連續送出追上進度，整幀仍在
            // 入列後的預定時間內送完——延遲不會一幀一幀往後累積（起點若接在上一幀排到的時刻之後，連續幾幀擠在一起到時
            // 會越排越晚，最後排到期限外被丟掉）。補包不排（上面的 flush_repairs 照樣插隊）。
            if (pace_gap_ns > 0) {
              const auto now = clock::now();
              if (!L.pace_have_frame || L.pace_frame != b.frame) {
                L.pace_have_frame = true;
                L.pace_frame = b.frame;
                L.pace_next = b.enq + fault_delay;
                L.pace_gap_us.store(pace_gap_ns / 1000, std::memory_order_relaxed);
              }
              if (L.pace_next > deadline) {
                break;  // 保險：排程起點是入列時刻、最多攤開 95% 的幀週期，正常不會排到期限（兩個幀週期）之後
              }
              if (L.pace_next > now) {
                precise_sleep(L, L.pace_next - now);
              } else if (now - L.pace_next > 1ms) {
                L.pace_late.fetch_add(1, std::memory_order_relaxed);
              }
              L.pace_next += std::chrono::nanoseconds {pace_gap_ns};
            }
            // 故障注入：模擬慢鏈路。每個封包依速率上限排隊，排到期限之後的就送不出去（等同 would_block 到期限）
            if (!fault_pace(L, b.pkt_size, deadline)) {
              break;
            }
            const int r = send_one(L, b.data.data() + (size_t) k * b.pkt_size, b.pkt_size, deadline);
            if (r < 0) {
              break;
            }
            sent += r > 0 ? 1 : 0;
          }
#ifdef _WIN32
          if (uso_sent_all) {
            L.uso_tx.fetch_add(1, std::memory_order_relaxed);
          }
          if (uso_failed) {
            L.uso_fallback.fetch_add(1, std::memory_order_relaxed);
            if (sent > fallback_from) {
              L.uso_off = true;
              BOOST_LOG(warning) << "[VIPLE-VR-LINK] link " << (int) L.id << " batched (USO) send failed (err=" << uso_err
                                 << ") while per-packet sends work - per-packet from now on";
            }
          }
#endif
          if (sent < b.count) {
            L.drop_block.fetch_add(b.count - sent, std::memory_order_relaxed);
          }
          L.tx_pkts.fetch_add(sent, std::memory_order_relaxed);
          L.tx_bytes.fetch_add(sent * (uint64_t) b.pkt_size, std::memory_order_relaxed);
        }

        const auto end = clock::now();
        const auto spent_us = (uint32_t) std::min<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count(), UINT32_MAX);
        if (spent_us > L.block_max_us.load(std::memory_order_relaxed)) {
          L.block_max_us.store(spent_us, std::memory_order_relaxed);
        }
        // §PERF-1113（審查 05 第 8 項）：幀尾那一批整批送完（最後一次送出呼叫已返回）→ 記下時刻，[VIPLE-VR-LAT10] 的送出段
        // 用它取代「入列完成」。沒送完（過期、送不動、故障注入丟掉）的不記，查的人會退回入列時刻
        if (b.frame_end && b.has_frame && !faulted && sent == b.count) {
          auto &slot = L.sent_ring[b.frame % kSentRing];
          slot.frame.store(0xFFFFFFFFu, std::memory_order_release);
          slot.us.store(std::chrono::duration_cast<std::chrono::microseconds>(end.time_since_epoch()).count(), std::memory_order_relaxed);
          slot.paced.store(pace_gap_ns > 0, std::memory_order_relaxed);
          slot.frame.store(b.frame, std::memory_order_release);
          if (pace_gap_ns > 0) {
            L.pace_frames.fetch_add(1, std::memory_order_relaxed);  // 這 10 秒實際攤開送完的幀數（統計行）
          }
        }

        // 飽和偵測：故障注入丟掉的不算（那是模擬鏈路空檔，不是送不動）
        if (L.sat_reset.exchange(false, std::memory_order_relaxed)) {
          L.sat.restart();  // 剛從探測轉為送影像：只統計真正在送影像的期間
        }
        // 探測中的批次也不算：一次探測是一整幀，會湊滿視窗，把還在探測的連線再判一次「送不動」（退避加倍、
        // 重新快速探測），或把探測期算成健康期而提早把退避歸零
        // always：照樣統計（last_ok_pct 給別條參考），但不暫停
        if (!faulted && !L.probing.load(std::memory_order_relaxed) && L.sat.report(sent == b.count, end) && opt.video != options_t::video_e::always) {
          const int64_t now_ns = to_ns(end);
          if (other_usable(L, now_ns, L.sat.last_ok_pct)) {
            // all：時間到就再試，所以連續發生時要加倍退避；automatic：恢復由量測決定，只留一個很短的下限
            // 量測可能高估（時間取在讀取時刻）：連續被判送不動時要退避，免得每隔一兩秒就把另一條拖下去一次
            const auto hold = opt.video == options_t::video_e::automatic ? std::min<std::chrono::milliseconds>(L.sat.next_hold(), kAutoHoldMax) : L.sat.next_hold();
            L.muted_until_ns.store(now_ns + std::chrono::duration_cast<std::chrono::nanoseconds>(hold).count(), std::memory_order_relaxed);
            L.mutes.fetch_add(1, std::memory_order_relaxed);
            if (opt.video == options_t::video_e::automatic) {
              // automatic：不是時間到就重試，而是退回探測——量到夠快才再送影像
              // 剛放行不久就又送不動：下一次要更多次合格的量測才放行；撐得夠久才歸零
              // §VR-RADIO-BUDGET-EVIDENCE-1214：撐 10～60 s 又失敗不再歸零（見 probe_strikes_after_fail）
              const int64_t promoted = L.promoted_ns.load(std::memory_order_relaxed);
              L.strikes.store(probe_strikes_after_fail(L.strikes.load(std::memory_order_relaxed), promoted != 0 ? now_ns - promoted : -1),
                              std::memory_order_relaxed);
              L.gate_reset.store(true, std::memory_order_relaxed);
              L.fast_probes.store((int) kProbeFastCount, std::memory_order_relaxed);
              L.probing.store(true, std::memory_order_relaxed);
            }
            BOOST_LOG(info) << "[VIPLE-VR-LINK] link " << (int) L.id << " cannot keep up - video paused on it for "
                            << (opt.video == options_t::video_e::automatic ? "at least " : "")
                            << std::format("{:.0f}", hold.count() / 1000.0) << " s (tracking, audio and pings stay)"
                            << (opt.video == options_t::video_e::automatic ? std::format(" (strikes {})", L.strikes.load(std::memory_order_relaxed)) : std::string());  // §VR-RADIO-BUDGET-EVIDENCE-1214
            // 佇列裡剩下的也不送了
            std::lock_guard lk {L.mtx};
            for (auto &old : L.q) {
              L.drop_muted.fetch_add(old.count, std::memory_order_relaxed);
              if (L.pool.size() < 16) {
                L.pool.push_back(std::move(old.data));
              }
            }
            L.q.clear();
            L.q_bytes = 0;
          }
        }

        std::lock_guard lk {L.mtx};
        if (L.pool.size() < 16) {
          L.pool.push_back(std::move(b.data));
        }
      }
    }
  };

  hub_t::hub_t(const crypto::aes_t &key, options_t opt, c2s_cb_t on_c2s):
      impl_ {std::make_unique<impl_t>(key, std::move(opt), std::move(on_c2s))} {
    impl_->rx = std::thread {[p = impl_.get()] {
      platf::set_thread_name("vr::link-rx");
      // §REVIEW-1111：這條收的是姿勢、NACK、LATCH（和控制執行緒同一類），用同樣的優先權
      platf::adjust_thread_priority(platf::thread_priority_e::critical);
      p->io.run();
    }};
    BOOST_LOG(info) << "[VIPLE-VR-LINK] multi-link ready: video="
                    << (impl_->opt.video == options_t::video_e::all ? "all" : impl_->opt.video == options_t::video_e::always ? "always" : impl_->opt.video == options_t::video_e::primary ? "primary" : "auto")
                    << " maxAgeMs=" << std::format("{:.1f}", impl_->opt.video_max_age.count() / 1000.0)
                    << (impl_->opt.fault.any() ? " FAULT INJECTION ON (dev)" : "");
  }

  hub_t::~hub_t() {
    stop();
  }

  void hub_t::stop() {
    auto &m = *impl_;
    {
      // on_hello 整段都握著這把鎖：拿到鎖並設好 stop 之後，不會再有新的連線（與它的執行緒）出現
      std::lock_guard lk {m.hello_mtx};
      if (m.stop.exchange(true)) {
        return;
      }
    }
    const int n = m.count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
      m.links[i]->cv.notify_all();
    }
    m.work.reset();
    m.io.stop();
    if (m.rx.joinable()) {
      m.rx.join();
    }
    for (int i = 0; i < n; ++i) {
      auto &L = *m.links[i];
      if (L.tx.joinable()) {
        L.tx.join();
      }
      // socket 留到 hub 解構才關：音訊的廣播執行緒可能還在送最後幾個封包，這裡關會和它的 send_to 搶同一個物件
    }
  }

  std::vector<ready_link_t> hub_t::on_hello(const std::vector<hello_link_t> &links, const std::array<uint8_t, 4> &primary_client_addr) {
    auto &m = *impl_;
    std::vector<ready_link_t> out;
    std::lock_guard lk {m.hello_mtx};
    if (m.stop.load(std::memory_order_relaxed)) {
      return out;
    }
    const int64_t now_ns = to_ns(clock::now());

    // §VR-LINK-CTRL／§VR-MULTILINK-HOTADD：client 在每條連線的 flags 填它支援的功能；server 的開關也開才啟用
    if (!links.empty()) {
      uint8_t offered = 0xFF;
      for (const auto &h : links) {
        offered &= h.flags;
      }
      const uint8_t feat = negotiate_link_features(offered, m.opt.ctrl, m.opt.repair, m.opt.repair_rtt, m.opt.hotadd, m.opt.repair_far, m.opt.flat_repair, m.opt.game_mv);
      if (m.features.exchange(feat, std::memory_order_relaxed) != feat || m.count.load(std::memory_order_relaxed) == 0) {
        BOOST_LOG(info) << "[VIPLE-VR-LINK] link features: ctrl=" << ((feat & VIPLE_VR_LINK_F_CTRL) ? "on" : "off")
                        << " repair=" << ((feat & VIPLE_VR_LINK_F_REPAIR) ? "on" : "off")
                        << " repairRtt=" << (!(feat & VIPLE_VR_LINK_F_REPAIR_RTT) ? "off" : (feat & VIPLE_VR_LINK_F_REPAIR_FAR) ? "far" : "on")
                        << " hotadd=" << ((feat & VIPLE_VR_LINK_F_HOTADD) ? "on" : "off")
                        << " gameMv=" << ((feat & VIPLE_VR_LINK_F_GAME_MV) ? "on" : "off")
                        << " (client offered 0x" << std::format("{:02x}", (unsigned) offered)
                        << ", server ctrl=" << (m.opt.ctrl ? "enabled" : "disabled") << " repair=" << (m.opt.repair ? "enabled" : "disabled")
                        << " repairRtt=" << (m.opt.repair_rtt ? "enabled" : "disabled") << " repairFar=" << (m.opt.repair_far ? "enabled" : "disabled")
                        << " hotadd=" << (m.opt.hotadd ? "enabled" : "disabled")
                        << " gameMv=" << (m.opt.game_mv ? "enabled" : "disabled") << ')'
                        << (m.opt.flat_repair ? ((feat & VIPLE_VR_LINK_F_REPAIR_FLAT) ? " [flat session: loss repair on]" : " [flat session: loss repair off - the client did not offer it]") : "");
      }
    }

    for (const auto &h : links) {
      ready_link_t r;
      r.id = h.id;

      link_t *existing = nullptr;
      const int n = m.count.load(std::memory_order_acquire);
      for (int i = 0; i < n; ++i) {
        if (m.links[i]->id.load(std::memory_order_relaxed) == h.id) {
          existing = m.links[i].get();
        }
      }

      // 同一個 linkId 已經存在：描述相同就回原來的埠；描述不同只在 §VR-MULTILINK-HOTADD 開啟時才可能重綁。
      if (existing) {
        if (existing->desc == h) {
          // epoch 不影響「描述相同」；只把防重放的值往前推，重播舊 HELLO 不會讓它倒退
          // §REVIEW-1111：epoch 是 8 bit、client 過了 255 會回到 1，用序號比較（往前不到半圈才算新）
          if (h.epoch != existing->epoch && (uint8_t) (h.epoch - existing->epoch) < 128) {
            existing->epoch = h.epoch;
          }
          // §REVIEW-1103（B040-2）：rebuild_link 等 io 執行緒逾時後，已 post 的重建工作稍後仍可能完成、把埠設回非 0，
          // 但 tx 執行緒沒建 → 回 OK 的話這條連線有佇列沒人送。tx 沒在跑就走下面的就地重建。
          if (existing->server_video_port != 0 && existing->tx.joinable()) {
            r.status = VIPLE_VR_LINK_READY_OK;
            r.server_video_port = existing->server_video_port;
            r.server_audio_port = existing->server_audio_port;
            out.push_back(r);
            continue;
          }
          // 上一次重建失敗（socket 已關、埠清成 0）：同一份描述再送來時就地重建
        } else {
          if (!m.opt.hotadd) {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add rebind refused: link " << (int) h.id << " description changed but hot-add is disabled";
            out.push_back(r);
            continue;
          }
          // §REVIEW-1111：同上。原本用大小比較，同一條連線重綁滿 255 次之後回到 1 的 epoch 會被永遠拒絕
          if (h.epoch == existing->epoch || (uint8_t) (h.epoch - existing->epoch) >= 128) {
            // 重播或亂序：不讓舊的 HELLO 把 endpoint 拉回上一個位址
            BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add rebind refused: link " << (int) h.id << " epoch " << (int) h.epoch
                            << " <= last accepted " << (int) existing->epoch;
            out.push_back(r);
            continue;
          }
          if (!hotadd_rebind_allowed(now_ns, existing->last_confirmed_ns.load(std::memory_order_relaxed),
                                     existing->last_ping_ns.load(std::memory_order_relaxed))) {
            BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add rebind refused: link " << (int) h.id
                            << " still confirmed or pinged within 2 s (dead only "
                            << std::format("{:.1f}", (now_ns - hotadd_last_activity_ns(existing->last_confirmed_ns.load(std::memory_order_relaxed),
                                                                                         existing->last_ping_ns.load(std::memory_order_relaxed))) / 1e9 * 1000.0)
                            << " ms)";
            out.push_back(r);
            continue;
          }
          BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add rebind link " << (int) h.id << " epoch " << (int) existing->epoch << " -> " << (int) h.epoch;
        }

        // 就地重綁：沿用同一個 link_t 物件與同一個 linkId（client 的索引＝linkIdx）
        bool prim = h.client_addr == primary_client_addr;
        for (int i = 0; i < n; ++i) {
          if (m.links[i].get() != existing && m.links[i]->primary) {
            prim = false;
          }
        }
        existing->primary = prim;
        if (!m.rebuild_link(*existing, h, existing->id.load(std::memory_order_relaxed))) {
          out.push_back(r);
          continue;
        }
        r.status = VIPLE_VR_LINK_READY_OK;
        r.server_video_port = existing->server_video_port;
        r.server_audio_port = existing->server_audio_port;
        out.push_back(r);
        continue;
      }

      // 新 linkId、slot 已滿：§VR-MULTILINK-HOTADD 開啟時只回收「死亡 ≥ 10 s」的 slot（就地在同一個索引重建）
      if (n >= kMaxLinks) {
        link_t *victim = nullptr;
        if (m.opt.hotadd) {
          for (int i = 0; i < n; ++i) {
            auto &L = *m.links[i];
            if (!L.primary && hotadd_reclaim_allowed(now_ns, L.last_confirmed_ns.load(std::memory_order_relaxed), L.last_ping_ns.load(std::memory_order_relaxed))) {
              victim = &L;
              break;
            }
          }
        }
        if (!victim) {
          BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add refused: link " << (int) h.id << " needs a slot but all " << n
                          << " are in use and none has been dead for 10 s";
          out.push_back(r);
          continue;
        }
        const uint8_t old_id = victim->id.load(std::memory_order_relaxed);
        bool prim = h.client_addr == primary_client_addr;
        for (int i = 0; i < n; ++i) {
          if (m.links[i].get() != victim && m.links[i]->primary) {
            prim = false;
          }
        }
        victim->primary = prim;
        BOOST_LOG(info) << "[VIPLE-VR-LINK] hot-add slot reclaim: slot id " << (int) old_id << " is dead for "
                        << std::format("{:.1f}", (now_ns - hotadd_last_activity_ns(victim->last_confirmed_ns.load(std::memory_order_relaxed),
                                                                                    victim->last_ping_ns.load(std::memory_order_relaxed))) / 1e9)
                        << " s - reusing it for link " << (int) h.id;
        if (!m.rebuild_link(*victim, h, old_id)) {
          out.push_back(r);
          continue;
        }
        r.status = VIPLE_VR_LINK_READY_OK;
        r.server_video_port = victim->server_video_port;
        r.server_audio_port = victim->server_audio_port;
        out.push_back(r);
        continue;
      }

      try {
        auto L = std::make_unique<link_t>(m.io);
        L->id.store(h.id, std::memory_order_relaxed);
        L->desc = h;
        L->dedicated.store((h.flags & VIPLE_VR_LINK_F_DEDICATED) != 0, std::memory_order_relaxed);
        L->epoch = h.epoch;
        L->primary = h.client_addr == primary_client_addr;
        for (int i = 0; i < n; ++i) {
          L->primary = L->primary && !m.links[i]->primary;  // 主連線只有一條（同位址有好幾條時取最早的，例如 selftest）
        }
        // automatic：session 本身那條先送影像，其餘先探測
        L->probing.store(m.opt.video == options_t::video_e::automatic && !L->primary, std::memory_order_relaxed);
        if (!impl_t::link_addrs_ok(h)) {
          throw std::runtime_error("not a unicast address");
        }
        L->client_video = udp::endpoint {to_v4(h.client_addr), h.client_video_port};
        L->client_audio = udp::endpoint {to_v4(h.client_addr), h.client_audio_port};
        // 綁在 client 配對到的 server 位址：不是本機位址就會 bind 失敗（拒絕這條連線）
        const auto local = to_v4(h.server_addr);
        for (auto *s : {&L->video_sock, &L->audio_sock}) {
          s->open(udp::v4());
          s->bind(udp::endpoint {local, 0});
          s->non_blocking(true);
          boost::system::error_code ec;
          s->set_option(asio::socket_base::send_buffer_size {s == &L->audio_sock ? kAudioSockSndBuf : kSockSndBuf}, ec);
        }
        m.bind_link_device(*L, local, L->primary.load(std::memory_order_relaxed));  // §ML-LINUX（其他平台不做事）
        L->server_video_port = L->video_sock.local_endpoint().port();
        L->server_audio_port = L->audio_sock.local_endpoint().port();
        L->audio_local = L->audio_sock.local_endpoint();

        r.status = VIPLE_VR_LINK_READY_OK;
        r.server_video_port = L->server_video_port;
        r.server_audio_port = L->server_audio_port;

        // 和單一路徑一致：client 要求 QoS 時，連線的 socket 也加入 qWAVE flow（Wi-Fi 上走影音的優先權佇列）
        if (m.opt.video_qos) {
          boost::asio::ip::address a = L->client_video.address();
          L->qos_v = platf::enable_socket_qos((uintptr_t) L->video_sock.native_handle(), a, L->client_video.port(), platf::qos_data_type_e::video, true);
        }
        if (m.opt.audio_qos) {
          boost::asio::ip::address a = L->client_audio.address();
          L->qos_a = platf::enable_socket_qos((uintptr_t) L->audio_sock.native_handle(), a, L->client_audio.port(), platf::qos_data_type_e::audio, true);
        }

        // 順序：先起送出執行緒（失敗就整條丟掉，還沒有人看得到它），再公開、最後才開始接收
        auto *p = L.get();
        p->tx = std::thread {[&m, p] {
          m.tx_loop(*p);
        }};
        m.links[n] = std::move(L);
        m.count.store(n + 1, std::memory_order_release);
        const uint32_t gen = p->rx_gen.load(std::memory_order_relaxed);
        asio::post(m.io, [&m, p, gen] {
          m.arm_video(*p, gen);
          m.arm_audio(*p, gen, p->audio_gen.load(std::memory_order_relaxed));
        });

        BOOST_LOG(info) << "[VIPLE-VR-LINK] link " << (int) h.id << " created: server " << local.to_string() << " video:" << p->server_video_port
                        << " audio:" << p->server_audio_port << " <-> client " << p->client_video.address().to_string() << " video:"
                        << h.client_video_port << " audio:" << h.client_audio_port << (p->primary ? " (session address)" : "")
                        << " epoch=" << (int) h.epoch;
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINK] link " << (int) h.id << " refused: " << utf_utils::acp_to_utf8(e.what());
        r = ready_link_t {};
        r.id = h.id;
      }
      out.push_back(r);
    }

    // §VR-LINK-RADIO（2026-12-07）：每一則 HELLO 都帶 client 全部的連線，照這一份重新判斷。只在影像本來就會走多條的模式下才有作用；
    // 哪一條送影像從主連線開始，之後由 maybe_pick_radio 依實測狀態換（§VR-LINK-RADIO-PICK）
    {
      const int n = m.count.load(std::memory_order_acquire);
      for (const auto &h : links) {
        for (int i = 0; i < n; ++i) {
          if (m.links[i]->id.load(std::memory_order_relaxed) == h.id) {
            m.links[i]->radio.store(h.radio, std::memory_order_relaxed);
          }
        }
      }
      uint8_t other = 0, prim_id = 0, prim_radio = 0;
      const bool shared = primary_shares_radio(links, primary_client_addr, &other);
      for (const auto &h : links) {
        if (h.client_addr == primary_client_addr) {
          prim_id = h.id;
          prim_radio = h.radio;
          break;
        }
      }
      if (shared) {
        m.radio_group.store(prim_radio, std::memory_order_relaxed);
      }
      const bool was = m.radio_shared.load(std::memory_order_relaxed);
      if (shared && !was) {
        m.radio_pick_id.store(prim_id, std::memory_order_relaxed);  // 先設起點再公開「共用」：讀到 true 的一定看得到起點
      }
      // §VR-ML-ADAPTER-1214：同一顆無線電上有轉接器那條 → 兩條都送（先設 radio_adapter 再公開「共用」：不會有一瞬間只走一條）
      const bool adapter = shared && radio_group_has_adapter(links, primary_client_addr);
      const bool was_adapter = m.radio_adapter.load(std::memory_order_relaxed);
      if (adapter && (!was || !was_adapter)) {
        m.radio_single.store(false, std::memory_order_relaxed);
        m.radio_dual_start.store(true, std::memory_order_relaxed);
      }
      m.radio_adapter.store(adapter, std::memory_order_relaxed);
      m.radio_shared.store(shared, std::memory_order_relaxed);
      if (shared && adapter && (!was || !was_adapter) && m.opt.video != options_t::video_e::primary) {
        BOOST_LOG(info) << "[VIPLE-VR-LINK] client links " << (int) prim_id << " and " << (int) other
                        << " share one Wi-Fi radio and one of them is the headset streaming adapter - video on both links (VR-ML-ADAPTER-1214); "
                           "a link measured poor is muted by the quality policy, and video falls back to one link only if sending on both "
                           "stalls the uplink (>= " << kRadioDualStallMs << " ms) or drops the best delivery below " << kRadioDualBadDelivPct
                        << "% in " << kRadioDualTrip << " of " << kRadioDualWindows << " s";
      } else if (shared && was && was_adapter && !adapter && m.opt.video != options_t::video_e::primary) {
        BOOST_LOG(info) << "[VIPLE-VR-LINK] the streaming adapter link left the shared radio - video and repairs on one link only (session link "
                        << (int) m.radio_pick_id.load(std::memory_order_relaxed) << " or the measured better one)";
      } else if (was != shared && m.opt.video != options_t::video_e::primary) {
        if (shared) {
          BOOST_LOG(info) << "[VIPLE-VR-LINK] client links " << (int) prim_id << " and " << (int) other
                          << " share one Wi-Fi radio - video and repairs on one of them only, starting with the session link (" << (int) prim_id
                          << "); the other carries tracking, control and audio. The video link follows measured uplink loss, round trip and "
                             "first delivery (clearly better for 3 s to switch; switches at once if it stops working)";
        } else {
          BOOST_LOG(info) << "[VIPLE-VR-LINK] client links no longer share a Wi-Fi radio - video back to vr_multilink rules";
        }
      }
    }
    return out;
  }

  bool hub_t::active() const {
    const auto &m = *impl_;
    if (m.stop.load(std::memory_order_relaxed)) {
      return false;
    }
    const int64_t now_ns = to_ns(clock::now());
    const int n = m.count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
      if (m.alive(*m.links[i], now_ns)) {
        return true;
      }
    }
    return false;
  }

  uint8_t hub_t::features() const {
    return impl_->features.load(std::memory_order_relaxed);
  }

  bool hub_t::fault_ctrl_blocked() const {
    return impl_->opt.fault.ctrl_blocked(impl_->fault_ms());
  }

  int hub_t::send_s2c(std::string_view tlv) {
    auto &m = *impl_;
    constexpr size_t kOverhead = sizeof(VIPLE_VR_LINK_HDR) + crypto::cipher::tag_size + 2;
    if (m.stop.load(std::memory_order_relaxed) || !(m.features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_CTRL) ||
        tlv.empty() || kOverhead + tlv.size() >= VIPLE_VR_LINK_CTRL_MAX_LEN) {
      return 0;
    }

    // 資料報＝hdr＋tag＋密文（明文＝u16 ptype＋TLV）。同一則訊息在每條連線的 seq 相同，client 以它去重
    std::array<uint8_t, VIPLE_VR_LINK_CTRL_MAX_LEN> pkt {};
    std::array<uint8_t, VIPLE_VR_LINK_CTRL_MAX_LEN> plain {};
    plain[0] = (uint8_t) (VIPLE_VR_PTYPE_S2C & 0xFF);
    plain[1] = (uint8_t) (VIPLE_VR_PTYPE_S2C >> 8);
    std::memcpy(plain.data() + 2, tlv.data(), tlv.size());
    const size_t plain_len = 2 + tlv.size();

    VIPLE_VR_LINK_HDR hdr {};
    hdr.magic[0] = VIPLE_VR_LINK_MAGIC0;
    hdr.magic[1] = VIPLE_VR_LINK_MAGIC1;
    hdr.type = VIPLE_VR_LINK_T_S2C;
    {
      std::lock_guard lk {m.s2c_mtx};
      hdr.seq = ++m.s2c_seq;  // 整場遞增、不歸零：同一把 key 之下 IV 不會重複
      std::fill(m.s2c_iv.begin(), m.s2c_iv.end(), (uint8_t) 0);
      std::memcpy(m.s2c_iv.data(), &hdr.seq, sizeof(hdr.seq));
      m.s2c_iv[10] = 'H';  // Host originated
      m.s2c_iv[11] = 'L';  // Link datagram
      if (m.s2c_cipher.encrypt(std::string_view {(const char *) plain.data(), plain_len}, pkt.data() + sizeof(hdr),
                               pkt.data() + sizeof(hdr) + crypto::cipher::tag_size, &m.s2c_iv) != (int) plain_len) {
        return 0;
      }
    }
    const size_t total = sizeof(hdr) + crypto::cipher::tag_size + plain_len;

    const int64_t now_ns = to_ns(clock::now());
    const int n = m.count.load(std::memory_order_acquire);
    int sent = 0;
    for (int i = 0; i < n; ++i) {
      auto &L = *m.links[i];
      if (!m.alive(L, now_ns) || m.opt.fault.blocked(L.id, now_ns / 1'000'000)) {
        continue;
      }
      hdr.linkId = L.id.load(std::memory_order_relaxed);
      std::memcpy(pkt.data(), &hdr, sizeof(hdr));
      boost::system::error_code ec;
      {
        std::lock_guard sk {L.sock_mtx};
        L.video_sock.send_to(asio::buffer(pkt.data(), total), L.client_video, 0, ec);
      }
      if (ec) {
        L.s2c_drop.fetch_add(1, std::memory_order_relaxed);
      } else {
        L.s2c_tx.fetch_add(1, std::memory_order_relaxed);
        ++sent;
      }
    }
    return sent;
  }

  int hub_t::send_mv(uint32_t videoFrameIndex, uint8_t frameStep, uint16_t gainQ10, std::string_view stream) {
    auto &m = *impl_;
    if (m.stop.load(std::memory_order_relaxed) || !(m.features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_GAME_MV) ||
        stream.empty()) {
      return 0;
    }

    const size_t total_len = stream.size();
    const size_t chunk_total = (total_len + VIPLE_VR_MV_CHUNK_MAX - 1) / VIPLE_VR_MV_CHUNK_MAX;
    if (chunk_total > VIPLE_VR_MV_MAX_CHUNKS) {
      m.mv_too_big.fetch_add(1, std::memory_order_relaxed);
      return 0;
    }

    // 連線篩選與 send_s2c 一致：先取出目前活著且未被故障注入擋住的連線；一條都沒有就不必浪費加密與序號
    const int64_t now_ns = to_ns(clock::now());
    const int n = m.count.load(std::memory_order_acquire);
    std::array<link_t *, kMaxLinks> active_links {};
    int active_count = 0;
    for (int i = 0; i < n; ++i) {
      auto &L = *m.links[i];
      if (!m.alive(L, now_ns) || m.opt.fault.blocked(L.id, now_ns / 1'000'000)) {
        continue;
      }
      active_links[active_count++] = &L;
    }
    if (active_count == 0) {
      return 0;
    }

    const uint8_t stream_flags = total_len >= 2 ? (uint8_t) stream[1] : 0;
    std::array<uint8_t, VIPLE_VR_MV_DGRAM_MAX> pkt {};
    std::array<uint8_t, sizeof(VIPLE_VR_MV_CHUNK_HDR) + VIPLE_VR_MV_CHUNK_MAX> plain {};
    int sent_dgrams = 0;
    size_t chunks_ok = 0;
    size_t bytes_ok = 0;

    for (size_t c = 0; c < chunk_total; ++c) {
      const size_t off = c * VIPLE_VR_MV_CHUNK_MAX;
      const size_t chunk_len = std::min<size_t>(VIPLE_VR_MV_CHUNK_MAX, total_len - off);

      VIPLE_VR_MV_CHUNK_HDR chdr {};
      chdr.videoFrameIndex = videoFrameIndex;
      chdr.totalLen = (uint32_t) total_len;
      chdr.chunkIdx = (uint8_t) c;
      chdr.chunkTotal = (uint8_t) chunk_total;
      chdr.frameStep = frameStep;
      chdr.flags = stream_flags;
      chdr.chunkLen = (uint16_t) chunk_len;
      chdr.gainQ10 = gainQ10;

      std::memcpy(plain.data(), &chdr, sizeof(chdr));
      std::memcpy(plain.data() + sizeof(chdr), stream.data() + off, chunk_len);
      const size_t plain_len = sizeof(chdr) + chunk_len;

      VIPLE_VR_LINK_HDR hdr {};
      hdr.magic[0] = VIPLE_VR_LINK_MAGIC0;
      hdr.magic[1] = VIPLE_VR_LINK_MAGIC1;
      hdr.type = VIPLE_VR_LINK_T_MV;
      hdr.arg = videoFrameIndex;
      {
        std::lock_guard lk {m.mv_mtx};
        hdr.seq = ++m.mv_seq;  // 整場遞增、不歸零：同一把 key 之下 IV 不會重複
        std::fill(m.mv_iv.begin(), m.mv_iv.end(), (uint8_t) 0);
        std::memcpy(m.mv_iv.data(), &hdr.seq, sizeof(hdr.seq));
        m.mv_iv[10] = 'H';  // Host originated
        m.mv_iv[11] = 'M';  // Motion vector datagram
        if (m.mv_cipher.encrypt(std::string_view {(const char *) plain.data(), plain_len}, pkt.data() + sizeof(hdr),
                                pkt.data() + sizeof(hdr) + crypto::cipher::tag_size, &m.mv_iv) != (int) plain_len) {
          continue;
        }
      }
      const size_t total = sizeof(hdr) + crypto::cipher::tag_size + plain_len;

      bool chunk_sent_any = false;
      for (int i = 0; i < active_count; ++i) {
        auto &L = *active_links[i];
        hdr.linkId = L.id.load(std::memory_order_relaxed);
        std::memcpy(pkt.data(), &hdr, sizeof(hdr));
        boost::system::error_code ec;
        {
          std::lock_guard sk {L.sock_mtx};
          L.video_sock.send_to(asio::buffer(pkt.data(), total), L.client_video, 0, ec);
        }
        if (ec) {
          L.mv_drop.fetch_add(1, std::memory_order_relaxed);
          m.mv_sock_err.fetch_add(1, std::memory_order_relaxed);
        } else {
          L.mv_tx.fetch_add(1, std::memory_order_relaxed);
          ++sent_dgrams;
          chunk_sent_any = true;
        }
      }
      if (chunk_sent_any) {
        ++chunks_ok;
        bytes_ok += chunk_len;
      }
    }

    if (chunks_ok > 0) {
      m.mv_tx_frames.fetch_add(1, std::memory_order_relaxed);
      m.mv_tx_chunks.fetch_add(chunks_ok, std::memory_order_relaxed);
      m.mv_tx_bytes.fetch_add(bytes_ok, std::memory_order_relaxed);
    }
    return sent_dgrams;
  }

  void hub_t::note_mv_not_ready(bool failed) {
    if (impl_) {
      impl_->mv_not_ready.fetch_add(1, std::memory_order_relaxed);
      if (failed) {
        impl_->mv_not_ready_failed.fetch_add(1, std::memory_order_relaxed);
      } else {
        impl_->mv_not_ready_timeout.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  void hub_t::note_mv_late_sent() {
    if (impl_) {
      impl_->mv_late_sent.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void hub_t::note_mv_late_dropped(bool failed) {
    if (impl_) {
      impl_->mv_late_drop.fetch_add(1, std::memory_order_relaxed);
    }
    // 放棄補送的這一張最後仍然沒送：同一次計入 notReady（逾時或失敗照這次的分類）
    note_mv_not_ready(failed);
  }

  void hub_t::note_mv_wait(uint64_t wait_us) {
    if (!impl_) {
      return;
    }
    // 只留最大值：CAS 更新，和同一時刻 maybe_log_mv_tx() 的 exchange(0) 不會把值蓋掉或漏記
    auto &max_us = impl_->mv_wait_max_us;
    uint64_t cur = max_us.load(std::memory_order_relaxed);
    while (wait_us > cur && !max_us.compare_exchange_weak(cur, wait_us, std::memory_order_relaxed)) {
    }
  }

  void hub_t::maybe_log_mv_tx() {
    if (!impl_) {
      return;
    }
    auto &m = *impl_;
    if (!(m.features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_GAME_MV)) {
      return;
    }
    const auto now = clock::now();
    if (m.mv_log_prev == clock::time_point {}) {
      m.mv_log_prev = now;
      return;
    }
    if (now - m.mv_log_prev < 10s) {
      return;
    }
    m.mv_log_prev = now;

    const uint64_t frames = m.mv_tx_frames.load(std::memory_order_relaxed);
    const uint64_t chunks = m.mv_tx_chunks.load(std::memory_order_relaxed);
    const uint64_t bytes = m.mv_tx_bytes.load(std::memory_order_relaxed);
    const uint64_t not_ready = m.mv_not_ready.load(std::memory_order_relaxed);
    const uint64_t not_ready_timeout = m.mv_not_ready_timeout.load(std::memory_order_relaxed);
    const uint64_t not_ready_failed = m.mv_not_ready_failed.load(std::memory_order_relaxed);
    const uint64_t wait_max_us = m.mv_wait_max_us.exchange(0, std::memory_order_relaxed);
    const uint64_t too_big = m.mv_too_big.load(std::memory_order_relaxed);
    const uint64_t sock_err = m.mv_sock_err.load(std::memory_order_relaxed);
    const uint64_t late_sent = m.mv_late_sent.load(std::memory_order_relaxed);
    const uint64_t late_drop = m.mv_late_drop.load(std::memory_order_relaxed);

    BOOST_LOG(info) << "[VIPLE-VR-MV-TX] 10s: frames=" << (frames - m.mv_tx_frames_prev)
                    << " chunks=" << (chunks - m.mv_tx_chunks_prev)
                    << " bytes=" << (bytes - m.mv_tx_bytes_prev)
                    << " notReady=" << (not_ready - m.mv_not_ready_prev)
                    << " (timeout=" << (not_ready_timeout - m.mv_not_ready_timeout_prev)
                    << " failed=" << (not_ready_failed - m.mv_not_ready_failed_prev) << ")"
                    << " waitMaxUs=" << wait_max_us
                    << " tooBig=" << (too_big - m.mv_too_big_prev)
                    << " sockErr=" << (sock_err - m.mv_sock_err_prev)
                    << " late=" << (late_sent - m.mv_late_sent_prev)
                    << " lateDrop=" << (late_drop - m.mv_late_drop_prev);

    m.mv_tx_frames_prev = frames;
    m.mv_tx_chunks_prev = chunks;
    m.mv_tx_bytes_prev = bytes;
    m.mv_not_ready_prev = not_ready;
    m.mv_not_ready_timeout_prev = not_ready_timeout;
    m.mv_not_ready_failed_prev = not_ready_failed;
    m.mv_too_big_prev = too_big;
    m.mv_sock_err_prev = sock_err;
    m.mv_late_sent_prev = late_sent;
    m.mv_late_drop_prev = late_drop;
  }

  int64_t hub_t::frame_sent_us(uint32_t frame, bool *paced) const {
    if (paced) {
      *paced = false;
    }
    if (!impl_) {
      return 0;
    }
    const auto &m = *impl_;
    const int n = m.count.load(std::memory_order_acquire);
    int64_t best = 0;
    for (int i = 0; i < n; ++i) {
      const auto &slot = m.links[i]->sent_ring[frame % kSentRing];
      if (slot.frame.load(std::memory_order_acquire) != frame) {
        continue;
      }
      const int64_t us = slot.us.load(std::memory_order_relaxed);
      // 讀時間的途中被下一圈的幀蓋掉：這一筆不算
      const bool slot_paced = slot.paced.load(std::memory_order_relaxed);
      if (slot.frame.load(std::memory_order_acquire) != frame || us <= 0) {
        continue;
      }
      if (best == 0 || us < best) {
        best = us;
        if (paced) {
          *paced = slot_paced;
        }
      }
    }
    return best;
  }

  bool hub_t::take_link_lost() {
    return std::exchange(impl_->one_link_lost, false);
  }

  void hub_t::send_video(const uint8_t *pkts, size_t pkt_size, size_t count, const video_meta_t *meta, bool frame_end, uint32_t frame_pkts) {
    auto &m = *impl_;
    if (m.stop.load(std::memory_order_relaxed) || count == 0 || pkt_size == 0) {
      return;
    }
    const auto now = clock::now();
    const int64_t now_ns = to_ns(now);
    const int n = m.count.load(std::memory_order_acquire);

    // §VR-LINK-REPAIR：先留一份（已加密的位元組），client 之後回報缺哪些就原樣補送
    if (meta && (m.features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_REPAIR)) {
      m.pkt_bytes.store((uint32_t) pkt_size, std::memory_order_relaxed);
      std::lock_guard lk {m.store_mtx};
      m.store.put(*meta, pkts, pkt_size, count, now_ns);
    }

    if (m.opt.video == options_t::video_e::primary) {
      m.pick_one_link(now_ns);
    }
    const bool primary_alive = m.primary_usable(now_ns);

    const size_t bytes = pkt_size * count;

    // §VR-PACE：這一幀的封包之間要隔多久。同一幀的每一批算出來的值相同（frame_pkts 是整幀的估計值），每條連線各自照它排
    uint32_t pace_gap_ns = 0;
    if (meta && frame_pkts >= 3) {
      const int pct = m.pace_pct.load(std::memory_order_relaxed);
      if (pct > 0) {
        const int64_t period_ns = m.max_age_us.load(std::memory_order_relaxed) * 1000 / 2;
        const int64_t gap = std::min<int64_t>(period_ns * pct / 100 / frame_pkts, kPaceGapMaxNs);
        if (gap >= kPaceGapMinNs) {
          pace_gap_ns = (uint32_t) gap;
        }
      }
    }

    // 影像位元率（automatic 的恢復門檻用）
    m.rate_bytes += bytes;
    m.rate_pkts += count;
    if (m.rate_since == clock::time_point {}) {
      m.rate_since = now;
    } else if (now - m.rate_since >= 500ms) {
      const double secs = std::chrono::duration<double>(now - m.rate_since).count();
      const uint32_t mbps_now = (uint32_t) (m.rate_bytes * 8 / secs / 1e6);
      m.video_mbps.store(mbps_now, std::memory_order_relaxed);
      m.video_peak_mbps.store(m.rate_peak.update(mbps_now, to_ns(now)), std::memory_order_relaxed);
      m.video_pps.store((uint32_t) std::min((double) m.rate_pkts / secs + 0.5, 4.0e9), std::memory_order_relaxed);
      m.rate_bytes = 0;
      m.rate_pkts = 0;
      m.rate_since = now;
    }

    // 保底：至少要有一條連線在送影像。可用的連線全都在探測或暫停時（例如正在送的那條剛斷、剩下的還沒量完），
    // 這一批就在每條可用的連線都送——原本的單一路徑這時是停的，不送就沒有畫面。
    bool any_carrier = false;
    for (int i = 0; i < n && !any_carrier; ++i) {
      const auto &L = *m.links[i];
      // 用 fresh（最近 0.7 s 有 PING）而不是 alive（2 s）：唯一在送的那條一沒聲音就立刻保底，不白等兩秒
      any_carrier = m.video_carrier(L, now_ns, primary_alive);
    }

    for (int i = 0; i < n; ++i) {
      auto &L = *m.links[i];
      if (!m.alive(L, now_ns)) {
        continue;
      }
      if (!any_carrier) {
        L.forced.fetch_add(count, std::memory_order_relaxed);
      } else if (primary_alive && !m.chosen(L)) {
        L.drop_policy.fetch_add(count, std::memory_order_relaxed);
        continue;
      } else if (L.qhold.load(std::memory_order_relaxed) && !m.good_carrier_besides(L, now_ns)) {
        // §VR-LINKCAP-HOLD 的保底：政策停送中，但除了它以外已經沒有送達率夠好（≥ 80% 或還不知道）、現在還通的連線在送 ->
        // 這一批照送，不等政策下一拍（約 0.5 s）正式恢復。正式恢復由政策做（印 unmute 的 log）
        L.forced.fetch_add(count, std::memory_order_relaxed);
      } else if (L.probing.load(std::memory_order_relaxed)) {
        // 探測中：每秒只送一批（夠大的批次才量得準），其餘不送
        const int64_t interval = L.fast_probes.load(std::memory_order_relaxed) > 0 ? kProbeFastIntervalNs : kProbeIntervalNs;
        if (now_ns < L.probe_until_ns.load(std::memory_order_relaxed)) {
          // 這次探測還在進行：同一幀後面的批次也送
        } else if (count >= kProbeMinPkts && now_ns - L.last_probe_ns.load(std::memory_order_relaxed) >= interval) {
          L.probe_until_ns.store(now_ns + kProbeSpanNs, std::memory_order_relaxed);
          L.last_probe_ns.store(now_ns, std::memory_order_relaxed);
          L.small_since_ns.store(0, std::memory_order_relaxed);
          L.probes.fetch_add(1, std::memory_order_relaxed);
          if (L.fast_probes.load(std::memory_order_relaxed) > 0) {
            L.fast_probes.fetch_sub(1, std::memory_order_relaxed);
          }
        } else {
          // 位元率很低時（每幀不到 32 個封包）永遠等不到夠大的批次，client 也就量不出速率。這種流量很小，
          // 等了一段時間還是沒有就直接開始送；真的送不動，飽和偵測會再把它退回來。
          // §VR-RADIO-BUDGET-STICKY-1214：等待時間隨「剛放行就又送不動」的次數拉長（別條可用時 2 → 8 → 32 s，見 probe_blind_wait_ns）
          bool start_now = false;
          if (count < kProbeMinPkts && now_ns - L.last_probe_ns.load(std::memory_order_relaxed) >= interval &&
              now_ns >= L.muted_until_ns.load(std::memory_order_relaxed) && !L.qhold.load(std::memory_order_relaxed)) {
            const int64_t since = L.small_since_ns.load(std::memory_order_relaxed);
            if (since == 0) {
              L.small_since_ns.store(now_ns, std::memory_order_relaxed);
            } else if (now_ns - since >= probe_blind_wait_ns(L.strikes.load(std::memory_order_relaxed), m.good_carrier_besides(L, now_ns))) {
              start_now = true;
            }
          }
          if (!start_now) {
            L.drop_policy.fetch_add(count, std::memory_order_relaxed);
            continue;
          }
          L.small_since_ns.store(0, std::memory_order_relaxed);
          L.sat_reset.store(true, std::memory_order_relaxed);
          // §VR-RADIO-BUDGET-STICKY-1214：盲目放行也記放行時刻，放行後 kProbeQuickFailNs 內又送不動才會累加 strikes（原本不記，永遠不退避）
          L.promoted_ns.store(now_ns, std::memory_order_relaxed);
          L.probing.store(false, std::memory_order_relaxed);
          L.promotions.fetch_add(1, std::memory_order_relaxed);
          BOOST_LOG(info) << "[VIPLE-VR-LINK] link " << (int) L.id << " could not be measured (video batches too small) - video starts on it (strikes "
                          << L.strikes.load(std::memory_order_relaxed) << ')';
        }
      } else if (now_ns < L.muted_until_ns.load(std::memory_order_relaxed)) {
        L.drop_muted.fetch_add(count, std::memory_order_relaxed);
        continue;
      }

      batch_t b;
      {
        std::lock_guard lk {L.mtx};
        while (!L.q.empty() && L.q_bytes + bytes > kQueueMaxBytes) {
          auto &old = L.q.front();
          L.drop_full.fetch_add(old.count, std::memory_order_relaxed);
          L.q_bytes -= old.data.size();
          if (L.pool.size() < 16) {
            L.pool.push_back(std::move(old.data));
          }
          L.q.pop_front();
        }
        if (!L.pool.empty()) {
          b.data = std::move(L.pool.back());
          L.pool.pop_back();
        }
      }
      b.data.assign(pkts, pkts + bytes);
      b.pkt_size = (uint32_t) pkt_size;
      b.count = (uint32_t) count;
      b.enq = now;
      b.frame = meta ? meta->frame : 0;
      b.has_frame = meta != nullptr;
      b.frame_end = frame_end && meta != nullptr;
      b.pace_gap_ns = pace_gap_ns;
      {
        std::lock_guard lk {L.mtx};
        L.q_bytes += b.data.size();
        L.q.push_back(std::move(b));
      }
      L.cv.notify_one();
    }
  }

  hub_t::nack_result_t hub_t::on_nack(const uint8_t *body, size_t len, bool refuse) {
    auto &m = *impl_;
    nack_result_t res;
    nack_t nack;
    if (m.stop.load(std::memory_order_relaxed) || !(m.features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_REPAIR) ||
        !parse_nack(body, len, nack)) {
      return res;
    }
    const auto now = clock::now();
    const int64_t now_ns = to_ns(now);

    // 補包和影像走同樣的連線（primary 模式下待命的連線不送）
    const bool primary_ok = m.primary_usable(now_ns);

    // 上一輪補的封包多久之內算「還在路上」：正在送影像的連線裡最短的往返時間（client 在 PING 回報的）＋3 ms
    int64_t gap_ns = kRepairGapMaxNs;
    {
      const int n = m.count.load(std::memory_order_acquire);
      for (int i = 0; i < n; ++i) {
        const auto &L = *m.links[i];
        const uint16_t rtt = L.cl_rtt_ms10.load(std::memory_order_relaxed);
        if (rtt != VIPLE_VR_LINK_RTT_UNKNOWN && m.video_carrier(L, now_ns, primary_ok)) {
          gap_ns = std::min<int64_t>(gap_ns, (int64_t) rtt * 100'000 + 3'000'000);
        }
      }
      gap_ns = std::clamp(gap_ns, kRepairGapMinNs, kRepairGapMaxNs);
    }
    // §VR-REPAIR-RTT：協商過、而且這一份帶了旗標（client 這一刻照往返時間決定來不來得及）→ 年齡上限與「還在路上」的
    // 視窗改用放寬的（規則在 vr_multilink_logic.h，有單元測試）。沒帶旗標的照原本的
    const bool rtt_mode = nack_rtt_mode(m.features.load(std::memory_order_relaxed), nack.flags);
    const unsigned eta_ms = nack_eta_ms(nack.flags);
    gap_ns = repair_in_flight_gap_ns(rtt_mode, eta_ms, gap_ns);
    const int64_t max_age_ns = repair_max_age_ns(rtt_mode, m.max_age_us.load(std::memory_order_relaxed) * 1000);

    batch_t rb;
    bool log_it = false;
    std::string log_detail;
    {
      std::lock_guard lk {m.store_mtx};
      ++m.rstats.nack;
      m.rstats.rtt += rtt_mode ? 1 : 0;
      log_it = m.nack_logs++ < 12 || m.nack_logs % 50 == 0;  // 每場前 12 筆照印，之後每 50 筆一筆
      auto *b = m.store.find(nack.frame, nack.block);
      if (b) {
        m.nack_age_max_ns = std::max(m.nack_age_max_ns, now_ns - b->first_ns);
      }
      if (log_it && b) {
        unsigned have = 0;
        for (unsigned i = 0; i < b->total && nack.total == b->total; ++i) {
          have += bit_get(nack.have, i) ? 1 : 0;
        }
        log_detail = std::format("age={:.1f}ms have={}/{} (data {}) attempt={} round={}", (now_ns - b->first_ns) / 1e6, have, (unsigned) b->total,
                                 (unsigned) b->data, (unsigned) nack.attempt, (unsigned) b->rounds + 1);
      }
      if (refuse) {
        // §FLAT-REPAIR：呼叫端說鏈路正在壅塞——補包只會更擠。回 GONE 讓 client 立刻照原本的方式放棄（要 IDR），不白等
        res.gone = VIPLE_VR_GONE_BUDGET;
        ++m.rstats.gone_budget;
        ++m.rstats.refused;
        if (log_it || m.gone_logs++ < 30 || m.gone_logs % 20 == 0) {  // 和「太舊」「額度用完」共用同一個節流
          log_it = true;
          log_detail = std::format("attempt={} refused (link congested)", (unsigned) nack.attempt);
        }
      } else if (!b) {
        res.gone = VIPLE_VR_GONE_UNKNOWN;
        ++m.rstats.gone_unknown;
      } else if (now_ns - b->first_ns > max_age_ns) {
        // 三個幀週期以前的 block（video_max_age 是兩個）：補了也來不及。client 的等待上限是「後面的封包到了之後一個
        // 幀週期」，不是從這個 block 送出起算——鏈路斷一小段、連續兩幀整個沒到時，它要等第三幀的封包到了才知道缺，
        // 這時第一幀已經超過兩個幀週期，但它還願意再等一個週期，補得回來（2026-10-07 S0：12 ms 的空檔剛好吞掉
        // 兩整幀的相位，上限是兩個週期時這兩幀都救不回）。空檔再長（三幀以上）就不補了，交給 refresh。
        // §VR-REPAIR-RTT：帶旗標的回報改用 kRepairRttMaxAgeNs（100 ms）——等多久由 client 照往返時間決定，這裡只留保險
        res.gone = VIPLE_VR_GONE_EXPIRED;
        ++m.rstats.gone_expired;
        if (!log_it && (m.gone_logs++ < 30 || m.gone_logs % 20 == 0)) {  // 每場前 30 筆照印，之後每 20 筆一筆
          log_it = true;
          log_detail = std::format("age={:.1f}ms attempt={} rounds={}", (now_ns - b->first_ns) / 1e6, (unsigned) nack.attempt, (unsigned) b->rounds);
        }
      } else {
        // 上一輪補的還在路上：那些 shard 當成 client 會收到（這份回報是它等不及提早報的，位元圖還沒反映）
        const bool in_flight = b->last_round_ns != 0 && now_ns - b->last_round_ns < gap_ns;
        unsigned needed = 0;
        const auto plan = plan_repair(nack, b->data, b->total, b->stored, in_flight ? &b->resent : nullptr, &needed);
        if (plan.empty()) {
          ++m.rstats.nothing;  // client 其實已經夠還原（回報過期）、它缺的還沒送出，或缺的都剛補過還在路上
        } else if (b->rounds >= kRepairMaxRounds) {
          // 補滿輪數還缺：不再補，但也不回 GONE——前幾輪補的可能還在路上，client 自己有回報次數與等待時間的上限
          ++m.rstats.exhausted;
        } else {
          const uint32_t mbps = m.video_mbps.load(std::memory_order_relaxed);
          // §FLAT-REPAIR（2026-11-20 審查）：平面場次改用實際量到的封包率（不到 1 Mbps 時整數 Mbps＝0，
          // 會退回 15000 pps 的保底值、15% 的上限形同沒有）。VR 場次維持原本的算式，一個位元都不變
          const double pps = m.opt.flat_repair ? flat_repair_video_pps(m.video_pps.load(std::memory_order_relaxed)) :
                             mbps > 0          ? (double) mbps * 1e6 / 8.0 / (double) b->pkt_size :
                                                 15000.0;
          if (!m.budget.take((unsigned) plan.size(), pps, now_ns)) {
            res.gone = VIPLE_VR_GONE_BUDGET;
            ++m.rstats.gone_budget;
            if (!log_it && (m.gone_logs++ < 30 || m.gone_logs % 20 == 0)) {  // 和「太舊」共用同一個節流
              log_it = true;
              log_detail = std::format("age={:.1f}ms attempt={} rounds={} wanted={} pkts, budget left {:.0f}", (now_ns - b->first_ns) / 1e6,
                                       (unsigned) nack.attempt, (unsigned) b->rounds, plan.size(), m.budget.tokens);
            }
          } else {
            ++b->rounds;
            if (!in_flight) {
              b->resent.fill(0);  // 上一輪補的早該到了卻還缺：那些是真的又掉了，這一輪重新算
            }
            for (const uint8_t shard : plan) {
              bit_set(b->resent, shard);
            }
            b->last_round_ns = now_ns;
            rb.pkt_size = b->pkt_size;
            rb.count = (uint32_t) plan.size();
            rb.enq = now;
            rb.data.resize((size_t) rb.count * rb.pkt_size);
            for (size_t i = 0; i < plan.size(); ++i) {
              std::memcpy(rb.data.data() + i * rb.pkt_size, b->pkt(plan[i]), rb.pkt_size);
            }
            ++m.rstats.rounds;
            m.rstats.pkts += plan.size();
            res.resent = rb.count;
            res.needed = std::min<unsigned>(needed, rb.count);
          }
        }
      }
    }

    if (log_it) {
      // §VR-REPAIR-RTT：帶旗標的回報多印 client 的 eta（毫秒）
      BOOST_LOG(info) << "[VIPLE-VR-REPAIR] nack frame=" << nack.frame << " block=" << (int) nack.block << ' ' << (log_detail.empty() ? "(not in store)" : log_detail)
                      << (rtt_mode ? std::format(" eta={}", eta_ms) : std::string {})
                      << " -> " << (res.gone ? std::format("GONE reason={}", (int) res.gone) : res.resent ? std::format("resend {} pkts", res.resent) : std::string {"nothing to send"});
    }
    if (res.gone != 0) {
      // 補不了：告訴 client 不必再等（它會照原本的方式放棄這一幀並回報 LOSS）
      VIPLE_VR_TLV_REPAIR_GONE g {};
      g.frame = nack.frame;
      g.block = nack.block;
      g.reason = res.gone;
      std::array<uint8_t, 2 + sizeof(g)> tlv;
      tlv[0] = VIPLE_VR_S2C_REPAIR_GONE;
      tlv[1] = (uint8_t) sizeof(g);
      std::memcpy(tlv.data() + 2, &g, sizeof(g));
      send_s2c(std::string_view {(const char *) tlv.data(), tlv.size()});
      return res;
    }
    if (res.resent == 0) {
      return res;
    }

    // 走正在送影像的連線（NACK 從哪條先到不代表那條的下行好）；沒有任何一條在送時（保底中）就每條可用的都送，
    // 和 send_video 的保底一致
    const int n = m.count.load(std::memory_order_acquire);
    bool any_carrying = false;
    for (int i = 0; i < n; ++i) {
      any_carrying = any_carrying || m.video_carrier(*m.links[i], now_ns, primary_ok);
    }
    for (int i = 0; i < n; ++i) {
      auto &L = *m.links[i];
      if (any_carrying ? !m.video_carrier(L, now_ns, primary_ok) : !m.alive(L, now_ns)) {
        continue;
      }
      batch_t copy;
      copy.pkt_size = rb.pkt_size;
      copy.count = rb.count;
      copy.enq = rb.enq;
      {
        std::lock_guard lk {L.mtx};
        while (L.rq.size() >= 32) {
          auto old = std::move(L.rq.front());
          L.rq.pop_front();
          L.repair_drop.fetch_add(old.count, std::memory_order_relaxed);
          if (L.pool.size() < 16) {
            L.pool.push_back(std::move(old.data));
          }
        }
      }
      {
        std::lock_guard lk {L.mtx};
        if (!L.pool.empty()) {
          copy.data = std::move(L.pool.back());
          L.pool.pop_back();
        }
      }
      copy.data.assign(rb.data.begin(), rb.data.end());
      {
        std::lock_guard lk {L.mtx};
        L.rq.push_back(std::move(copy));
        L.rq_pending.store(true, std::memory_order_relaxed);
      }
      L.cv.notify_one();
    }
    return res;
  }

  std::string hub_t::take_repair_line(uint32_t *requests) {
    auto &m = *impl_;
    if (requests) {
      *requests = 0;
    }
    if (!(m.features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_REPAIR)) {
      return {};
    }
    impl_t::repair_stats_t c;
    int64_t age_max_ns = 0;
    {
      std::lock_guard lk {m.store_mtx};
      c = m.rstats;
      age_max_ns = std::exchange(m.nack_age_max_ns, 0);
    }
    const auto &p = m.rstats_prev;
    std::string s;
    if (requests) {
      *requests = (uint32_t) (c.nack - p.nack);
    }
    if (c.nack != p.nack) {
      s = std::format("nack={} rounds={} pkts={} gone={} (expired={} budget={} unknown={}) nothingToSend={} exhausted={}",
                      c.nack - p.nack, c.rounds - p.rounds, c.pkts - p.pkts,
                      (c.gone_expired - p.gone_expired) + (c.gone_budget - p.gone_budget) + (c.gone_unknown - p.gone_unknown),
                      c.gone_expired - p.gone_expired, c.gone_budget - p.gone_budget, c.gone_unknown - p.gone_unknown,
                      c.nothing - p.nothing, c.exhausted - p.exhausted);
      const int n = m.count.load(std::memory_order_acquire);
      for (int i = 0; i < n; ++i) {
        auto &L = *m.links[i];
        const uint64_t tx = L.repair_tx.load(std::memory_order_relaxed);
        const uint64_t drop = L.repair_drop.load(std::memory_order_relaxed);
        s += std::format(" | L{} tx={} late={} queuedMaxMs={:.1f}", (int) L.id, tx - L.repair_tx_prev, drop - L.repair_drop_prev,
                         L.repair_wait_max_us.exchange(0, std::memory_order_relaxed) / 1000.0);
        L.repair_tx_prev = tx;
        L.repair_drop_prev = drop;
      }
      if (m.features.load(std::memory_order_relaxed) & VIPLE_VR_LINK_F_REPAIR_RTT) {
        // §VR-REPAIR-RTT：帶旗標的回報份數、這 10 秒裡年齡最大的一份回報（block 第一批送出到收到回報；新欄位加在行尾）
        s += std::format(" | rtt={} ageMaxMs={:.1f}", c.rtt - p.rtt, age_max_ns / 1e6);
      }
      if (m.opt.flat_repair) {
        // §FLAT-REPAIR：平面場次才有的欄位（加在行尾；VR 的行不變）。congested＝因為壅塞沒補的份數（已含在 budget 裡）
        s += std::format(" | congested={} ageMaxMs={:.1f}", c.refused - p.refused, age_max_ns / 1e6);
      }
    }
    m.rstats_prev = c;
    return s;
  }

  void hub_t::send_audio(const uint8_t *hdr, size_t hdr_len, const uint8_t *payload, size_t payload_len, bool recent_ping_only) {
    auto &m = *impl_;
    if (m.stop.load(std::memory_order_relaxed)) {
      return;
    }
    const auto now = clock::now();
    const int64_t now_ns = to_ns(now);
    const int n = m.count.load(std::memory_order_acquire);
    const std::array<asio::const_buffer, 2> bufs {asio::buffer(hdr, hdr_len), asio::buffer(payload, payload_len)};
    for (int i = 0; i < n; ++i) {
      auto &L = *m.links[i];
      if (recent_ping_only) {
        // §AUDIO-HOLD：寬限期內不看 alive（PONG 卡在出口時 CONFIRMED 會晚到），只要 client 的 PING 最近還從這條進來
        const int64_t t = L.last_ping_ns.load(std::memory_order_relaxed);
        if (t == 0 || now_ns - t >= kAudioHoldPingNs) {
          continue;
        }
      } else if (!m.alive(L, now_ns)) {
        continue;
      }
      if (m.opt.fault.blocked(L.id, now_ns / 1'000'000)) {
        continue;
      }
      boost::system::error_code ec;
      {
        std::lock_guard sk {L.sock_mtx};  // §VR-MULTILINK-HOTADD：rebind 會 close／重開同一個 socket 物件
        L.audio_sock.send_to(bufs, L.client_audio, 0, ec);
      }
      (ec ? L.audio_drop : L.audio_pkts).fetch_add(1, std::memory_order_relaxed);

      // §AUDIO-TX-GUARD（2026-12-06）：記錯誤碼；音訊 socket 一直送不出去、同一條連線的影像卻送得出去時，只重建音訊 socket
      if (!ec) {
        if (L.audio_fail.failing()) {
          const auto r = L.audio_fail.on_ok(now);
          BOOST_LOG(info) << "[VIPLE-AUDIO-TX] link " << (int) L.id << " audio sending again after " << r.fail_ms << " ms: " << r.fails
                          << " packet(s) dropped (wouldBlock=" << r.would_block << "), socket rebuilds=" << r.rebuilds;
        }
        continue;
      }
      const bool wb = ec == asio::error::would_block || ec == asio::error::try_again;
      const auto r = L.audio_fail.on_fail(wb, L.tx_pkts.load(std::memory_order_relaxed), now);
      if (r.log_first) {
        BOOST_LOG(warning) << "[VIPLE-AUDIO-TX] link " << (int) L.id << " audio send failing: ec=" << ec.value() << " (" << utf_utils::errmsg(ec) << ")";
      } else if (r.log_still) {
        BOOST_LOG(warning) << "[VIPLE-AUDIO-TX] link " << (int) L.id << " audio send still failing for " << r.fail_ms << " ms: " << r.fails
                           << " packet(s) (wouldBlock=" << r.would_block << ") last ec=" << ec.value() << " (" << utf_utils::errmsg(ec)
                           << "), socket rebuilds=" << r.rebuilds;
      }
      if (r.want_rebuild) {
        bool expect = false;
        if (L.audio_rebuilding.compare_exchange_strong(expect, true, std::memory_order_acq_rel)) {
          const uint32_t gen = L.rx_gen.load(std::memory_order_acquire);
          BOOST_LOG(info) << "[VIPLE-AUDIO-TX] link " << (int) L.id << " audio send failing for " << r.fail_ms
                          << " ms while video on this link is still going out: rebuilding the audio socket (same port, attempt " << r.rebuilds << ")";
          asio::post(m.io, [&m, &L, gen] {
            m.rebuild_audio_sock(L, gen);
          });
        }
      }
    }
  }

  void hub_t::set_video_max_age(std::chrono::microseconds age) {
    if (impl_ && age.count() > 0) {
      impl_->max_age_us.store(age.count(), std::memory_order_relaxed);
    }
  }

  int64_t hub_t::video_max_age_us() const {
    return impl_ ? impl_->max_age_us.load(std::memory_order_relaxed) : 0;
  }

  void hub_t::set_pace_spread_pct(int pct) {
    if (impl_) {
      impl_->pace_pct.store(std::clamp(pct, 0, 95), std::memory_order_relaxed);
    }
  }

  int hub_t::pace_spread_pct() const {
    return impl_ ? impl_->pace_pct.load(std::memory_order_relaxed) : 0;
  }

  bool hub_t::any_alive() const {
    if (!impl_) {
      return false;
    }
    const int64_t now_ns = to_ns(clock::now());
    const int n = impl_->count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
      if (impl_->alive(*impl_->links[i], now_ns)) {
        return true;
      }
    }
    return false;
  }

  void hub_t::set_ctrl_gone(bool gone) {
    if (impl_) {
      impl_->ctrl_gone.store(gone, std::memory_order_relaxed);
    }
  }

  bool hub_t::ctrl_gone() const {
    return impl_ && impl_->ctrl_gone.load(std::memory_order_relaxed);
  }

  bool hub_t::any_ping_within(int window_ms) const {
    if (!impl_ || window_ms <= 0) {
      return false;
    }
    const int64_t now_ns = to_ns(clock::now());
    const int64_t window_ns = (int64_t) window_ms * 1'000'000;
    const int n = std::min(impl_->count.load(std::memory_order_acquire), kMaxLinks);
    for (int i = 0; i < n; ++i) {
      const int64_t t = impl_->links[i]->last_ping_ns.load(std::memory_order_relaxed);
      if (t != 0 && now_ns - t < window_ns) {
        return true;
      }
    }
    return false;
  }

  int hub_t::alive_count() const {
    if (!impl_) {
      return 0;
    }
    const int64_t now_ns = to_ns(clock::now());
    const int n = impl_->count.load(std::memory_order_acquire);
    int alive = 0;
    for (int i = 0; i < n; ++i) {
      if (impl_->alive(*impl_->links[i], now_ns)) {
        ++alive;
      }
    }
    return alive;
  }

  // §ABR-LOCAL：給 2D 降碼看的唯讀快照。和 alive_count 同一種發布規則（count 用 acquire，
  // slot 在發布前就穩定），不拿 hello_mtx、不改送出路徑。沒在送的連線也帶計數，呼叫端才知道它這一窗中途退出。
  // 「正在送」對齊 send_video：先看有沒有任何 carrier；一條都沒有時，alive 的連線會被保底強制送出。
  // tx_err 不從 drop 扣。它把影像送出錯誤和補包送出錯誤算在同一顆計數器，補包錯誤不在 drop_age／drop_block／drop_full 裡，
  // 扣了會少算。單條網卡錯誤不會拖累另一條送得出去的連線（代表值取丟棄比例最低的那一條）。
  hub_t::video_tx_counters_t hub_t::video_tx_counters() const {
    video_tx_counters_t out;
    if (!impl_) {
      return out;
    }
    const int64_t now_ns = to_ns(clock::now());
    const int n = std::min(impl_->count.load(std::memory_order_acquire), kMaxLinks);
    out.count = n;
    const bool primary_ok = impl_->primary_usable(now_ns);
    bool any_carrier = false;
    for (int i = 0; i < n && !any_carrier; ++i) {
      any_carrier = impl_->video_carrier(*impl_->links[i], now_ns, primary_ok);
    }
    for (int i = 0; i < n; ++i) {
      const auto &L = *impl_->links[i];
      auto &s = out.links[(size_t) i];
      // 有 carrier 時只算 video_carrier。一條都沒有時，send_video 對每條 alive 保底強制送出，那些連線的 drop 也要看得到
      s.sending = any_carrier ? impl_->video_carrier(L, now_ns, primary_ok) : impl_->alive(L, now_ns);
      s.id = (int) L.id;  // 發布前就寫好。熱加入就地重綁的那一瞬間可能讀到新舊任一值，只影響 log
      s.tx_pkts = L.tx_pkts.load(std::memory_order_relaxed);
      s.drop_pkts = L.drop_age.load(std::memory_order_relaxed) + L.drop_block.load(std::memory_order_relaxed) +
                    L.drop_full.load(std::memory_order_relaxed);
    }
    return out;
  }

  // §VR-LINKCAP：和 video_tx_counters 同一種發布規則與「正在送」的定義，只讀 atomic
  hub_t::link_quality_set_t hub_t::link_quality() const {
    link_quality_set_t out;
    if (!impl_) {
      return out;
    }
    const int64_t now_ns = to_ns(clock::now());
    const int n = std::min(impl_->count.load(std::memory_order_acquire), kMaxLinks);
    out.count = n;
    const bool primary_ok = impl_->primary_usable(now_ns);
    bool any_carrier = false;
    for (int i = 0; i < n && !any_carrier; ++i) {
      any_carrier = impl_->video_carrier(*impl_->links[i], now_ns, primary_ok);
    }
    for (int i = 0; i < n; ++i) {
      const auto &L = *impl_->links[i];
      auto &q = out.links[(size_t) i];
      q.id = (int) L.id;
      q.alive = impl_->alive(L, now_ns);
      q.sending = any_carrier ? impl_->video_carrier(L, now_ns, primary_ok) : q.alive;
      q.dedicated = L.dedicated.load(std::memory_order_relaxed);
      q.deliv_pct = L.deliv_pct.load(std::memory_order_relaxed);
      q.held = L.qhold.load(std::memory_order_relaxed);
      q.shared_radio = impl_->in_radio_group(L);  // §VR-ML-ADAPTER-1214
      q.tx_pkts = L.tx_pkts.load(std::memory_order_relaxed);
      q.drop_pkts = L.drop_age.load(std::memory_order_relaxed) + L.drop_block.load(std::memory_order_relaxed) +
                    L.drop_full.load(std::memory_order_relaxed);
      q.rx_pkts = L.cl_rx_pkts.load(std::memory_order_relaxed);
      q.rtt_ms10 = L.down_rtt_ms10.load(std::memory_order_relaxed);
      q.up_ms10 = L.up_excess_ms10.load(std::memory_order_relaxed);
    }
    return out;
  }

  bool hub_t::quality_hold_allowed() const {
    return impl_ && impl_->opt.video == options_t::video_e::automatic && !impl_->radio_mode();
  }

  bool hub_t::radio_one_link() const {
    return impl_ && impl_->radio_mode();
  }

  int hub_t::take_radio_uplink_gap_ms() {
    return impl_ ? impl_->radio_gap_pub_ms.exchange(-1, std::memory_order_relaxed) : -1;
  }

  bool hub_t::set_quality_hold(int slot, bool hold, bool immediate) {
    if (!impl_ || slot < 0) {
      return false;
    }
    auto &m = *impl_;
    if (slot >= std::min(m.count.load(std::memory_order_acquire), kMaxLinks)) {
      return false;
    }
    auto &L = *m.links[(size_t) slot];
    if (hold) {
      if (!quality_hold_allowed()) {
        return false;
      }
      // 停送＝退回 auto 原本的探測（同飽和偵測退回探測的那幾步；gate 本體只能在 io 執行緒碰，用 gate_reset 交給它）
      // §REVIEW-1215 R027：不修——qhold 與 probing 分開寫，和放行那一邊交錯時可能短暫 qhold=true／probing=false；
      // 改成 CAS 會動到放行、盲目放行與停送三處的狀態機，政策下一拍（約 0.5 秒）會再寫一次，要實機驗才能動。
      L.qhold.store(true, std::memory_order_relaxed);
      L.gate_reset.store(true, std::memory_order_relaxed);
      L.fast_probes.store((int) kProbeFastCount, std::memory_order_relaxed);
      L.probing.store(true, std::memory_order_relaxed);
      L.mutes.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    L.qhold.store(false, std::memory_order_relaxed);
    if (immediate && L.probing.load(std::memory_order_relaxed)) {
      // 另一條出事：立刻轉回送影像，不等探測閘門
      L.muted_until_ns.store(0, std::memory_order_relaxed);
      L.sat_reset.store(true, std::memory_order_relaxed);
      L.gate_reset.store(true, std::memory_order_relaxed);
      L.promoted_ns.store(to_ns(clock::now()), std::memory_order_relaxed);
      L.probing.store(false, std::memory_order_relaxed);
      L.promotions.fetch_add(1, std::memory_order_relaxed);
    }
    // 乾淨恢復：留在探測，由既有的閘門量到夠快才送影像
    return true;
  }

  int hub_t::alive_dedicated_count() const {
    if (!impl_) {
      return 0;
    }
    const int64_t now_ns = to_ns(clock::now());
    const int n = impl_->count.load(std::memory_order_acquire);
    int alive = 0;
    for (int i = 0; i < n; ++i) {
      const auto &L = *impl_->links[i];
      if (L.dedicated.load(std::memory_order_relaxed) && impl_->alive(L, now_ns)) {
        ++alive;
      }
    }
    return alive;
  }

  std::string hub_t::take_stats_line(std::string *summary) {
    auto &m = *impl_;
    if (summary) {
      summary->clear();
    }
    const int n = m.count.load(std::memory_order_acquire);
    if (n == 0) {
      return {};
    }
    const auto now = clock::now();
    const int64_t now_ns = to_ns(now);
    const double secs = m.stats_prev == clock::time_point {} ? 10.0 : std::max(0.001, std::chrono::duration<double>(now - m.stats_prev).count());
    m.stats_prev = now;

    const uint64_t enet = enet_trk_first_.load(std::memory_order_relaxed);
    std::string s = std::format("trkFirst enet={}", enet - enet_trk_first_prev_);
    enet_trk_first_prev_ = enet;

    for (int i = 0; i < n; ++i) {
      auto &L = *m.links[i];
      link_t::prev_t c;
      c.tx_pkts = L.tx_pkts.load();
      c.tx_bytes = L.tx_bytes.load();
      c.drop_age = L.drop_age.load();
      c.drop_block = L.drop_block.load();
      c.drop_full = L.drop_full.load();
      c.drop_muted = L.drop_muted.load();
      c.drop_policy = L.drop_policy.load();
      c.drop_fault = L.drop_fault.load();
      c.tx_err = L.tx_err.load();
      c.uso_tx = L.uso_tx.load(std::memory_order_relaxed);
      c.uso_fallback = L.uso_fallback.load(std::memory_order_relaxed);
      c.audio_pkts = L.audio_pkts.load();
      c.audio_drop = L.audio_drop.load();
      c.rx_ping = L.rx_ping.load();
      c.rx_data = L.rx_data.load();
      c.rx_dup = L.rx_dup.load();
      c.rx_bad = L.rx_bad.load();
      c.trk_first = L.trk_first.load();
      c.rx_ctl = L.rx_ctl.load();
      c.s2c_tx = L.s2c_tx.load();
      c.s2c_drop = L.s2c_drop.load();
      c.cl_rx_pkts = L.cl_rx_pkts.load();
      c.cl_rx_used = L.cl_rx_used.load();
      const auto &p = L.prev;
      const uint16_t rtt = L.cl_rtt_ms10.load();
      const int64_t muted_ns = L.muted_until_ns.load() - now_ns;
      s += std::format(
        " | L{} {}{}{}{} tx={} ({:.1f} Mbps) dropAge={} dropBlock={} dropFull={} paused={} standby={} fault={} err={} sendMaxMs={:.1f} audio={}/{} mutes={}"
        " probes={} starts={} forced={} deliv={} rx ping={} trk={} dup={} bad={} trkFirst={} ctl={} s2c={}/{} client rx={} used={} rttMs={} gapMaxMs={} burstMbps={} epoch={} rebinds={} paceGapUs={} paceLate={} paceFrames={} usoTx={} usoFallback={}",
        (int) L.id,
        m.alive(L, now_ns) ? "up" : "down",
        L.probing.load() ? (L.qhold.load() ? "(held)" : "(probing)") : "",
        muted_ns > 0 ? std::format("(paused {:.0f}s)", muted_ns / 1e9) : "",
        L.dedicated.load() ? "(adapter)" : "",
        c.tx_pkts - p.tx_pkts,
        (c.tx_bytes - p.tx_bytes) * 8 / secs / 1e6,
        c.drop_age - p.drop_age,
        c.drop_block - p.drop_block,
        c.drop_full - p.drop_full,
        c.drop_muted - p.drop_muted,
        c.drop_policy - p.drop_policy,
        c.drop_fault - p.drop_fault,
        c.tx_err - p.tx_err,
        L.block_max_us.exchange(0) / 1000.0,
        c.audio_pkts - p.audio_pkts,
        c.audio_drop - p.audio_drop,
        L.mutes.load(),
        L.probes.load(),
        L.promotions.load(),
        L.forced.load(),
        L.deliv_pct.load() < 0 ? std::string {"-"} : std::format("{}%", L.deliv_pct.load()),
        c.rx_ping - p.rx_ping,
        c.rx_data - p.rx_data,
        c.rx_dup - p.rx_dup,
        c.rx_bad - p.rx_bad,
        c.trk_first - p.trk_first,
        c.rx_ctl - p.rx_ctl,
        c.s2c_tx - p.s2c_tx,
        c.s2c_drop - p.s2c_drop,
        (uint32_t) (c.cl_rx_pkts - p.cl_rx_pkts),
        (uint32_t) (c.cl_rx_used - p.cl_rx_used),
        rtt == VIPLE_VR_LINK_RTT_UNKNOWN ? std::string {"-"} : std::format("{:.1f}", rtt / 10.0),
        L.cl_gap_max_ms.exchange(0),
        L.cl_burst_mbps.load(),
        (unsigned) L.epoch,
        L.rebinds,
        L.pace_gap_us.exchange(0),
        L.pace_late.exchange(0),
        L.pace_frames.exchange(0),
        c.uso_tx - p.uso_tx,
        c.uso_fallback - p.uso_fallback
      );
      // §LOGDROP-1127：短摘要（預設每 10 秒印這一行；完整行每 60 秒才印一次）
      if (summary) {
        if (!summary->empty()) {
          *summary += " | ";
        }
        *summary += std::format(
          "L{} {}{}{} {:.1f}Mbps deliv={} rtt={}ms usoTx={} usoFallback={}",
          (int) L.id,
          m.alive(L, now_ns) ? "up" : "down",
          L.dedicated.load() ? "(adapter)" : "",
          // §VR-ML-ADAPTER-1214：同一顆無線電上的連線：radio:both＝兩條都送；radio:video／radio:standby＝只走一條時送／不送
          !m.in_radio_group(L) ? "" : !m.radio_mode() ? "(radio:both)" : m.chosen(L) ? "(radio:video)" : "(radio:standby)",
          (c.tx_bytes - p.tx_bytes) * 8 / secs / 1e6,
          L.deliv_pct.load() < 0 ? std::string {"-"} : std::format("{}%", L.deliv_pct.load()),
          rtt == VIPLE_VR_LINK_RTT_UNKNOWN ? std::string {"-"} : std::format("{:.1f}", rtt / 10.0),
          c.uso_tx - p.uso_tx,
          c.uso_fallback - p.uso_fallback
        );
      }
      L.prev = c;
    }
    return s;
  }
}  // namespace vr::multilink
