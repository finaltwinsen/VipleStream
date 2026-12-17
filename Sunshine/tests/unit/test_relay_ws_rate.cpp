/**
 * @file tests/unit/test_relay_ws_rate.cpp
 * @brief §RELAY-WS-RATE：經 relay 的 WebSocket 時照實測調碼率（src/relay_tunnel_rate.h）。
 *
 * 前半是單項規則。後半用塞車模型重演整條路（host 的送出佇列用真的 relay_txq::queue_t），跟原本「固定 1.5 Mbps」比停格、
 * 延遲與丟棄；三種容量（8 Mbps、3 Mbps、先 8 後 2 再 8 Mbps）的時間曲線會印出來，改參數時直接看得到差別。
 */
#include "../tests_common.h"

#include <src/desktop_fec.h>
#include <src/relay_tunnel_rate.h>
#include <src/relay_tx_queue.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {
  namespace rt = relay_tunnel_rate;
  using relay_txq::clock;
  using std::chrono::milliseconds;

  const auto k_t0 = clock::time_point {} + std::chrono::hours(1);

  /// ENet 收到一個 ack 時更新平滑值的算法（protocol.c）
  int enet_smooth(int smoothed, int raw) {
    return raw >= smoothed ? smoothed + (raw - smoothed + 7) / 8 : smoothed - (smoothed - raw + 7) / 8;
  }

  // ── 單項規則 ────────────────────────────────────────────────────────────────

  /// 每 20 ms 取樣一次；往返時間每 100 ms 一筆（ping 間隔＋往返）；編碼器照設定的碼率產出
  struct rig_t {
    rt::controller_t c;
    rt::sample_t s;
    int ms = 0;
    int raw = 40;  ///< 現在的往返時間
    int smoothed = 40;
    bool acks = true;
    double activity = 1.0;  ///< 每張新畫面用掉那份預算的幾成
    int picture_every = 1;  ///< 每幾張有一張是新畫面，其餘是重複幀（取樣一次當一張）
    bool stamps = true;  ///< 擷取端有沒有給時間戳
    std::vector<rt::event_e> events;

    rig_t(rt::legs_t legs, int limit, bool fixed = false, bool pinned = false) {
      s.queue_valid = legs.host_ws;
      s.rtt_valid = true;
      s.rtt_ms = raw;
      s.rtt_ack = 1;
      c.begin(legs, {.ceiling_kbps = limit, .fixed = fixed, .pinned = pinned, .fps = 50}, k_t0);
    }

    clock::time_point now() const {
      return k_t0 + milliseconds(ms);
    }

    rt::event_e step() {
      ms += 20;
      const bool picture = ms / 20 % picture_every == 0;
      const double bytes = picture ? c.kbps() * activity * 20 / 8 : 60;
      s.video_bytes += (std::uint64_t) bytes;
      if (picture && stamps) {
        s.picture_bytes += (std::uint64_t) bytes;
        ++s.picture_frames;
      }
      s.tunnel_bytes += (std::uint64_t) (bytes * 1.2);
      if (acks && ms % 100 == 0) {
        smoothed = s.rtt_valid ? enet_smooth(smoothed, raw) : raw;
        s.rtt_valid = true;
        s.rtt_ms = smoothed;
        s.rtt_ack = (std::uint32_t) ms;
      }
      s.rtt_age_ms = ms - (int) s.rtt_ack;
      const auto ev = c.tick(s, now());
      if (ev != rt::event_e::none) {
        events.push_back(ev);
      }
      return ev;
    }

    void run(int duration_ms) {
      for (const int end = ms + duration_ms; ms < end;) {
        step();
      }
    }

    int count(rt::event_e e) const {
      return (int) std::count(events.begin(), events.end(), e);
    }
  };

  constexpr rt::legs_t k_host_ws {true, false};
  constexpr rt::legs_t k_client_ws {false, true};
  constexpr rt::legs_t k_both_ws {true, true};

  TEST(RelayWsRate, RawRttUndoesEnetSmoothing) {
    for (const int prev : {5, 20, 57, 130, 400}) {
      for (const int raw : {3, 20, 60, 90, 300, 900}) {
        EXPECT_NEAR(rt::raw_rtt_ms(prev, enet_smooth(prev, raw)), raw, 4) << prev << " <- " << raw;
      }
    }
    EXPECT_EQ(rt::raw_rtt_ms(400, 60), 60);  // 一個 ack 降不了這麼多：換了一條控制連線
  }

  TEST(RelayWsRate, DoesNothingWithoutAWebSocketLeg) {
    rt::controller_t c;
    EXPECT_FALSE(c.active());
    EXPECT_EQ(c.tick({}, k_t0), rt::event_e::none);
    EXPECT_EQ(c.on_client_loss(100, k_t0), rt::event_e::none);
    EXPECT_EQ(c.fec(k_t0), rt::fec_e::unchanged);
  }

  TEST(RelayWsRate, ClimbsRoundByRoundToTheUsersBitrate) {
    rig_t a(k_host_ws, 10000);
    EXPECT_EQ(a.c.kbps(), 1500);
    a.run(1000);
    EXPECT_EQ(a.c.kbps(), 1500);  // 第一輪還沒滿
    a.run(100);
    EXPECT_EQ(a.c.kbps(), 1875);  // ＋25%
    a.run(20000);
    EXPECT_EQ(a.c.kbps(), 10000);
    EXPECT_EQ(a.count(rt::event_e::climb), (int) a.events.size());  // 乾淨的線路一次都不降

    // 固定碼率：一輪 0.5 秒
    rig_t f(k_host_ws, 10000, true);
    f.run(6000);
    EXPECT_EQ(f.c.kbps(), 10000);

    // 使用者設定的碼率本來就低於起跑值、低於下限
    rig_t low(k_host_ws, 400);
    EXPECT_EQ(low.c.kbps(), 400);
    low.run(5000);
    EXPECT_EQ(low.c.kbps(), 400);
  }

  TEST(RelayWsRate, StaticPictureDoesNotClimb) {
    rig_t r(k_host_ws, 20000);
    r.activity = 0.1;
    r.run(20000);
    EXPECT_EQ(r.c.kbps(), 1500);  // 沒有真的送過的量不算數
    r.activity = 1.0;
    r.run(5000);
    EXPECT_GT(r.c.kbps(), 3000);
  }

  // 60 fps 的遊戲放在 120 fps 的串流裡：整輪只有設定值的一半，但每張新畫面都把預算用滿了
  TEST(RelayWsRate, DuplicateFramesDoNotHoldTheRateDown) {
    for (const bool fixed : {false, true}) {
      rig_t r(k_host_ws, 10000, fixed);
      r.picture_every = 2;
      r.run(20000);
      EXPECT_EQ(r.c.kbps(), 10000);
      // log 看得出實際用了多少
      r.c.take_stats();
      r.run(10000);
      const auto st = r.c.take_stats();
      EXPECT_NEAR(st.used_pct, 50, 3);
      EXPECT_NEAR(st.picture_fps, 25, 1);  // 每 20 ms 一張，一半是新的
      EXPECT_NEAR(st.fill_pct, 100, 2);
      EXPECT_EQ(st.light_rounds, 0);
    }
  }

  // 編碼器在正常全速時只用到設定值的 66～89%；擷取端分不出重複幀時看到的更低。一直都這樣＝它平常就是這樣
  TEST(RelayWsRate, EncoderThatAlwaysUndershootsStillClimbs) {
    rig_t usual(k_host_ws, 10000);
    usual.activity = 0.66;
    usual.run(20000);
    EXPECT_EQ(usual.c.kbps(), 10000);
    for (const bool stamps : {true, false}) {
      for (const double activity : {0.35, 0.5}) {
        rig_t r(k_host_ws, 10000);
        r.activity = activity;
        r.stamps = stamps;
        r.run(9000);
        EXPECT_EQ(r.c.kbps(), 1500) << activity;  // 還不知道是平常就這樣，還是畫面正好靜下來
        EXPECT_GE(r.c.take_stats().light_rounds, 8);
        r.run(30000);
        EXPECT_EQ(r.c.kbps(), 10000) << activity;
      }
    }
  }

  // 已知的界線：30 fps 的內容在 120 fps 的串流裡，擷取端又分不出重複幀——跟靜態畫面分不開，不加碼，但 log 看得出原因
  TEST(RelayWsRate, VeryLowOutputWithoutTimestampsStaysPut) {
    rig_t r(k_host_ws, 10000);
    r.picture_every = 4;
    r.stamps = false;
    r.run(40000);
    EXPECT_EQ(r.c.kbps(), 1500);
    const auto st = r.c.take_stats();
    EXPECT_GT(st.light_rounds, 30);
    EXPECT_GT(st.used_pct, 20);
    EXPECT_EQ(st.fill_pct, 0);
  }

  // 靜態桌面偶爾有一張滿載的新畫面（換投影片）：這條線等於沒有試過
  TEST(RelayWsRate, AFewFullPicturesAreNotAProof) {
    rig_t r(k_host_ws, 20000);
    r.picture_every = 25;
    r.run(40000);
    EXPECT_EQ(r.c.kbps(), 1500);
    EXPECT_NEAR(r.c.take_stats().fill_pct, 100, 2);
  }

  // 忽高忽低的內容：低的那幾輪不加碼，不管是畫面變簡單，還是新畫面變少
  TEST(RelayWsRate, QuietStretchesDoNotClimb) {
    for (const bool fewer_pictures : {false, true}) {
      rig_t r(k_host_ws, 20000);
      r.run(5000);
      const int busy = r.c.kbps();
      ASSERT_GT(busy, 3000);
      (fewer_pictures ? r.picture_every = 2 : r.activity = 0.5);
      r.run(5000);
      EXPECT_LE(r.c.kbps(), busy * 5 / 4) << fewer_pictures;  // 切換的那一輪可能還算數
    }
  }

  // 塞過之後，設定值超過塞車點、實際送的卻只有一半：不能證明容量變大，不可以改回快爬
  TEST(RelayWsRate, HalfUsedRateDoesNotProveTheCapacity) {
    const auto after = [](int every) {
      rig_t r(k_host_ws, 20000);
      r.run(8000);
      r.s.oldest_ms = 60;
      r.step();
      r.s.oldest_ms = 0;
      r.picture_every = every;
      r.run(30000);
      return r.c.kbps();
    };
    EXPECT_EQ(after(1), 20000);
    EXPECT_LT(after(2), 14000);  // 每 5 秒才探一次、一次最多兩步 6%；改回快爬的話 30 秒內早就到 20000
    EXPECT_GT(after(2), 5000);  // 還是慢慢往上試
  }

  TEST(RelayWsRate, NoClimbBeforeTheControlConnectionIsMeasured) {
    rig_t r(k_client_ws, 20000);
    r.acks = r.s.rtt_valid = false;
    r.run(10000);
    EXPECT_EQ(r.c.kbps(), 1500);  // 看不到 relay 那一段的佇列，沒有往返時間就不知道塞不塞
    EXPECT_TRUE(r.events.empty());
  }

  TEST(RelayWsRate, BlockedSenderDrainsThenComesBack) {
    rig_t r(k_host_ws, 20000);
    r.run(8000);
    const int peak = r.c.kbps();
    ASSERT_GT(peak, 5000);
    r.s.oldest_ms = 30;
    EXPECT_EQ(r.step(), rt::event_e::none);  // 一次可能只是排程晚了一點
    r.s.oldest_ms = 50;
    EXPECT_EQ(r.step(), rt::event_e::cut_queue);
    EXPECT_EQ(r.c.kbps(), rt::k_floor_kbps);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::off);  // 排空期間不送 parity
    r.s.oldest_ms = 0;
    r.run(1000);
    EXPECT_EQ(r.count(rt::event_e::resume), 1);
    EXPECT_GE(r.c.kbps(), peak / 2);
    EXPECT_LE(r.c.kbps(), peak);
  }

  TEST(RelayWsRate, OwnDropsAreNotBlamedOnTheOtherLeg) {
    rig_t r(k_host_ws, 20000);
    r.run(6000);
    r.s.dropped += 40;
    EXPECT_EQ(r.step(), rt::event_e::cut_drop);
    r.run(400);
    // client 晚一輪才回報同一批：已經處理過，也不是另一段的隨機丟包
    const int kbps = r.c.kbps();
    EXPECT_EQ(r.c.on_client_loss(40, r.now()), rt::event_e::none);
    EXPECT_EQ(r.c.kbps(), kbps);
    r.run(1000);
    EXPECT_GT(r.c.kbps(), rt::k_floor_kbps);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::light);
    const auto st = r.c.take_stats();
    EXPECT_EQ(st.client_lost, 0);
    EXPECT_EQ(st.host_dropped, 40u);
    EXPECT_EQ(st.deep_cuts, 1);
  }

  TEST(RelayWsRate, LossOverTwoTcpLegsMeansTheRelayDropped) {
    rig_t r(k_both_ws, 20000);
    r.run(6000);
    EXPECT_EQ(r.c.on_client_loss(20, r.now()), rt::event_e::cut_loss);
    EXPECT_EQ(r.c.kbps(), rt::k_floor_kbps);
    // 剛降完的下一份回報多半是降之前丟的
    r.run(400);
    EXPECT_EQ(r.c.on_client_loss(20, r.now()), rt::event_e::none);
  }

  TEST(RelayWsRate, RandomLossOnTheUdpLegKeepsTheRate) {
    rig_t r(k_host_ws, 4000);  // 500 ms 約 210 個封包
    r.run(8000);
    ASSERT_EQ(r.c.kbps(), 4000);
    EXPECT_EQ(r.c.on_client_loss(0, r.now()), rt::event_e::none);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::light);
    for (int i = 0; i < 4; ++i) {
      r.run(500);
      EXPECT_EQ(r.c.on_client_loss(3, r.now()), rt::event_e::none);
    }
    EXPECT_EQ(r.c.kbps(), 4000);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::unchanged);  // 真的會掉單一封包：FEC 照平常
    r.run(61000);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::light);
    // 沒有排隊卻連續丟一成以上（線路上有限速器）：降一點，不降到底
    EXPECT_EQ(r.c.on_client_loss(0, r.now()), rt::event_e::none);
    r.run(500);
    EXPECT_EQ(r.c.on_client_loss(60, r.now()), rt::event_e::none);
    r.run(500);
    EXPECT_EQ(r.c.on_client_loss(60, r.now()), rt::event_e::cut_loss);
    EXPECT_GE(r.c.kbps(), 2800);
    EXPECT_LT(r.c.kbps(), 4000);
  }

  TEST(RelayWsRate, FecOffWhenBothLegsAreTcp) {
    rig_t r(k_both_ws, 20000);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::off);
    rig_t m(k_client_ws, 20000);
    EXPECT_EQ(m.c.fec(m.now()), rt::fec_e::light);
  }

  // QuickSync：改碼率要重建編碼器。碼率一步都不動（一個碼率事件都不能發），塞住時只停送 parity
  TEST(RelayWsRate, PinnedEncoderOnlyGetsTheFecRule) {
    rig_t r(k_host_ws, 20000, false, true);
    r.run(10000);
    EXPECT_EQ(r.c.kbps(), 1500);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::light);
    r.s.oldest_ms = 60;
    r.s.dropped += 10;
    r.run(200);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::off);
    r.s.oldest_ms = 0;
    r.run(1000);
    EXPECT_EQ(r.c.fec(r.now()), rt::fec_e::light);
    EXPECT_EQ(r.c.kbps(), 1500);
    EXPECT_TRUE(r.events.empty());
  }

  TEST(RelayWsRate, UnansweredPingCutsWithoutWaitingForIt) {
    rig_t r(k_client_ws, 20000);
    r.run(5000);
    r.acks = false;
    while (r.count(rt::event_e::cut_delay) == 0 && r.s.rtt_age_ms < 2000) {
      r.step();
    }
    EXPECT_EQ(r.c.kbps(), rt::k_floor_kbps);
    EXPECT_LT(r.s.rtt_age_ms, 200);  // 平常 100 ms 就有一筆回音
  }

  TEST(RelayWsRate, LongerRouteIsNotAQueue) {
    rig_t r(k_client_ws, 20000);
    r.run(8000);
    const int before = r.c.kbps();
    r.raw = 140;  // 換路：永久多 100 ms
    r.run(8000);
    EXPECT_EQ(r.count(rt::event_e::rebase), 1);
    EXPECT_NEAR(r.c.rtt_base_ms(), 140, 8);
    r.run(12000);
    EXPECT_GT(r.c.kbps(), before / 2);
  }

  TEST(RelayWsRate, NewControlConnectionIsMeasuredFromScratch) {
    rig_t r(k_client_ws, 20000);
    r.run(6000);
    const int before = r.c.kbps();
    r.c.on_new_connection();
    r.s.rtt_valid = false;  // 新的 peer 還沒收到第一個 ack
    r.raw = 160;
    r.run(2000);
    EXPECT_GE(r.c.kbps(), before);
    EXPECT_EQ(r.count(rt::event_e::cut_delay), 0);
  }

  // ── 塞車模型（1 ms 一步）────────────────────────────────────────────────────
  //
  //   編碼器＋FEC＋聲音＋ping → 送出佇列（relay_txq::queue_t）→ 核心緩衝 → 瓶頸 A → relay 的寫入緩衝 → 瓶頸 B → client
  //
  // 走 WebSocket 的那一段先進先出、不掉封包，滿了就往前卡；走 UDP 的那一段不排隊、可以隨機丟。relay 的寫入緩衝超過
  // 128 KB 時照 relay_server.py 逐個丟。client 缺任何一片（parity 補不回來）那一幀就作廢，之後的畫面停住，直到恢復幀到：
  // 掉的幀還在參考幀範圍內時，下一幀改參考更早的幀就好；太晚知道就要關鍵幀（有最短間隔）。

  struct scenario_t {
    std::string name;
    double seconds = 60;
    std::function<double(double)> cap_a = [](double) {
      return 1e6;
    };  ///< host→relay 的容量（kbps，線上的量）
    std::function<double(double)> cap_b = [](double) {
      return 1e6;
    };  ///< relay→client 的容量
    bool host_ws = true;
    bool client_ws = false;
    bool old_client = false;  ///< 舊 client：不說自己走 WebSocket，碼率自己壓在 1.5 Mbps
    int kbuf_a = 128 * 1024;  ///< 核心送出緩衝＋瓶頸前的網路緩衝，滿了 send 才卡住
    int kbuf_b = 128 * 1024;  ///< relay 那一端的，滿了才進 relay 的寫入緩衝
    int owd_a = 10;
    int owd_b = 10;
    int jitter_ms = 0;  ///< 每個 ack 隨機多 0～jitter_ms
    double loss = 0;  ///< 走 UDP 那一段的隨機丟包
    double overshoot = 1.0;  ///< 編碼器實際產出是設定值的幾倍
    std::function<double(double)> fill;  ///< 這一刻的畫面用掉那份預算的幾成（沒給＝1）
    std::function<double(double)> content_fps;  ///< 這一刻每秒幾張新畫面，其餘是重複幀（沒給＝每張都是新的）
    bool stamps = true;  ///< 擷取端有沒有給新畫面時間戳（Linux 的 NvFBC 沒有）
    bool pinned = false;  ///< 編碼器改碼率要重建（QuickSync）
    int fps = 60;
    int user_kbps = 20000;
    std::uint32_t seed = 1;
  };

  enum class mode_e {
    now,  ///< 原本的做法：固定 1.5 Mbps
    adaptive,
    fixed_bitrate,  ///< 使用者關掉自動碼率
  };

  struct row_t {  // 一秒
    double cap = 0;
    int kbps = 0;
    int wait_ms = 0;  ///< 排最久多少：host 的送出佇列，或 relay 的緩衝
    std::uint64_t dropped = 0;  ///< 兩處合計
    int late_ms = 0;  ///< 這一秒顯示的畫面，從編完到收齊最久多少（含核心緩衝）
  };

  struct result_t {
    std::vector<row_t> rows;
    int freezes = 0;  ///< 相鄰兩張可顯示的畫面隔 150 ms 以上
    double frozen_ms = 0;
    std::uint64_t host_drop = 0;
    std::uint64_t relay_drop = 0;
    double avg_kbps = 0;
    int late_p95 = 0;
  };

  constexpr int k_freeze_ms = 150;
  constexpr std::uint32_t k_reference_frames = 5;

  /// 使用者的碼率 → 編碼器的碼率（rtsp.cpp：扣掉 FEC 10%、立體聲、其他流量）
  int video_share_kbps(int user_kbps) {
    int k = user_kbps * 9 / 10;
    k -= std::min(192, k / 5);
    k -= std::min(500, k / 10);
    return k;
  }

  struct pkt_t {
    std::uint8_t kind = 0;  // 0＝影像、1＝聲音、2＝ping
    std::uint8_t recovery = 0;
    std::uint16_t data = 0;
    std::uint16_t total = 0;
    std::uint32_t frame = 0;
    std::uint32_t len = 0;
    int at = 0;  ///< 產生的時刻

    int wire() const {
      return (int) ((len + 8) * 1.04);  // WebSocket 標頭＋TLS／TCP／IP
    }
  };

  /// 走 TCP 的一段：先進先出、照容量流出
  struct tcp_leg_t {
    std::deque<pkt_t> q;
    std::int64_t bytes = 0;
    double credit = 0;

    void push(const pkt_t &p) {
      q.push_back(p);
      bytes += p.wire();
    }

    template<class F>
    void flow(double cap_kbps, F &&out) {
      credit += cap_kbps / 8.0;
      if (q.empty()) {
        credit = std::min(credit, 3000.0);
      }
      while (!q.empty() && credit >= q.front().wire()) {
        credit -= q.front().wire();
        bytes -= q.front().wire();
        out(q.front());
        q.pop_front();
      }
    }
  };

  class sim_t {
  public:
    sim_t(const scenario_t &scenario, mode_e how):
        sc(scenario),
        mode(how),
        rng(scenario.seed * 2654435761u + 12345u),
        rtt(2 * (scenario.owd_a + scenario.owd_b)),
        rttvar(rtt / 2) {
      const int limit = video_share_kbps(sc.client_ws && sc.old_client ? 1500 : sc.user_kbps);
      const int start = std::min(limit, sc.client_ws ? video_share_kbps(1500) : rt::k_start_kbps);
      kbps = start;
      if (mode != mode_e::now) {
        ctl.begin({sc.host_ws, sc.client_ws && !sc.old_client}, {.ceiling_kbps = limit, .start_kbps = start, .fixed = mode == mode_e::fixed_bitrate, .pinned = sc.pinned, .fps = sc.fps}, k_t0);
        kbps = ctl.kbps();
      }
    }

    result_t run() {
      const int total = (int) (sc.seconds * 1000);
      double kbps_sum = 0;
      for (ms = 0; ms < total; ++ms) {
        host_receive();
        if (ms == 0 || ms * sc.fps / 1000 != (ms - 1) * sc.fps / 1000) {
          encode_frame();
        }
        send_audio_and_ping();
        host_send();
        relay();
        client();
        control();
        kbps_sum += kbps;
        if (ms % 1000 == 999) {
          end_second();
        }
      }
      show(total, false);  // 最後還停著的那一段也算
      out.host_drop = txq.backlog(now()).dropped;
      out.avg_kbps = kbps_sum / total;
      std::sort(late.begin(), late.end());
      out.late_p95 = late.empty() ? 0 : late[late.size() * 95 / 100];
      return out;
    }

  private:
    clock::time_point now() const {
      return k_t0 + milliseconds(ms);
    }

    double random() {
      rng = rng * 1664525u + 1013904223u;
      return (double) (rng >> 8) / (double) (1u << 24);
    }

    void push(const pkt_t &p) {
      tunnel_bytes += p.len;
      if (sc.host_ws) {
        std::uint8_t buf[2048] = {};
        std::memcpy(buf, &p, sizeof(p));
        txq.push(buf, p.len, now());
      } else if (random() >= sc.loss) {
        to_relay.emplace_back(ms + sc.owd_a, p);
      }
    }

    void host_receive() {
      for (; !loss_reports.empty() && loss_reports.front().first <= ms; loss_reports.pop_front()) {
        lost += loss_reports.front().second;
      }
      for (; !recovery_requests.empty() && recovery_requests.front().first <= ms; recovery_requests.pop_front()) {
        (frame - recovery_requests.front().second < k_reference_frames ? want_older_reference : want_keyframe) = true;
      }
      for (; !acks.empty() && acks.front().first <= ms; acks.pop_front()) {
        const int raw = std::max(1, acks.front().first - acks.front().second);
        rttvar += (std::abs(raw - rtt) + 3) / 4 - (rttvar + 3) / 4;
        rtt = enet_smooth(rtt, raw);
        last_ack = ms;
        ping_out = false;
      }
    }

    void encode_frame() {
      ++frame;
      const double base = kbps * 1000.0 / 8.0 / sc.fps;
      const double sec = ms / 1000.0;
      content += sc.content_fps ? std::min(1.0, sc.content_fps(sec) / sc.fps) : 1.0;
      const bool picture = content >= 1.0;
      content -= picture ? 1.0 : 0.0;
      double bytes = std::max(60.0, base * sc.overshoot * (picture ? (sc.fill ? sc.fill(sec) : 1.0) : 0.02) * (0.85 + 0.3 * random()));
      pkt_t p;
      p.frame = frame;
      p.at = ms;
      p.len = 1408 + 24;
      if (want_older_reference) {
        p.recovery = 1;
        want_older_reference = false;
      } else if (want_keyframe) {
        // video.cpp 的 §IDR-FAST：最近 10 秒不到 3 張時最短隔 250 ms，否則 1500 ms
        while (!keyframes.empty() && ms - keyframes.front() > 10000) {
          keyframes.pop_front();
        }
        if (keyframes.empty() || ms - keyframes.back() >= (keyframes.size() < 3 ? 250 : 1500)) {
          p.recovery = 1;
          bytes = std::max(bytes, base) * 1.5;
          keyframes.push_back(ms);
          want_keyframe = false;
        }
      }
      video_bytes += (std::uint64_t) bytes;
      if (picture && sc.stamps) {
        picture_bytes += (std::uint64_t) bytes;
        ++picture_frames;
      }
      // FEC 照 stream.cpp：平常是自適應百分比、每幀至少 2 個；控制器可以改成 1 個或不送
      int fec_pct = fec;
      int least = 2;
      if (const auto m = ctl.fec(now()); m != rt::fec_e::unchanged) {
        fec_pct = m == rt::fec_e::off ? 0 : 10;
        least = 1;
      }
      const int data = (int) std::ceil((bytes + 8) / 1376.0);
      p.data = (std::uint16_t) data;
      p.total = (std::uint16_t) (data + (fec_pct == 0 ? 0 : std::max(least, (data * fec_pct + 99) / 100)));
      for (int i = 0; i < p.total; ++i) {
        push(p);
      }
    }

    void send_audio_and_ping() {
      if (ms % 5 == 0) {  // 5 ms 一個，每 4 個帶 2 個 FEC
        pkt_t p;
        p.kind = 1;
        p.len = 24 + 12 + 120;
        const int copies = ++audio % 4 == 0 ? 3 : 1;
        for (int i = 0; i < copies; ++i) {
          push(p);
        }
      }
      if (ping_out ? ms >= ping_deadline : ms - last_ack >= rt::k_ping_ms) {
        pkt_t p;
        p.kind = 2;
        p.len = 24 + 60;
        p.at = ms;
        push(p);
        ping_deadline = ms + (ping_out ? 2 : 1) * (rtt + std::min(rtt, 4 * std::max(1, rttvar)));
        ping_out = true;
      }
    }

    /// 送出執行緒：取一批、寫進核心緩衝，滿了就卡在 send 裡
    void host_send() {
      if (!sc.host_ws) {
        return;
      }
      while (!batch.empty() || !txq.empty()) {
        if (batch.empty()) {
          batch_at = 0;
          if (txq.take(now(), batch) == 0) {
            break;
          }
        }
        for (; batch_at < batch.size() && leg_a.bytes < sc.kbuf_a; ++batch_at) {
          pkt_t p;
          std::memcpy(&p, batch[batch_at].data.data(), sizeof(p));
          leg_a.push(p);
        }
        if (batch_at < batch.size()) {
          break;
        }
        txq.recycle(batch);
      }
      leg_a.flow(sc.cap_a(ms / 1000.0), [&](const pkt_t &p) {
        to_relay.emplace_back(ms + sc.owd_a, p);
      });
    }

    void relay() {
      for (; !to_relay.empty() && to_relay.front().first <= ms; to_relay.pop_front()) {
        const auto &p = to_relay.front().second;
        if (!sc.client_ws) {
          if (random() >= sc.loss) {
            to_client.emplace_back(ms + sc.owd_b, p);
          }
        } else if (leg_b.bytes - sc.kbuf_b > rt::k_relay_drop_bytes) {
          ++out.relay_drop;
        } else {
          leg_b.push(p);
        }
      }
      if (sc.client_ws) {
        leg_b.flow(sc.cap_b(ms / 1000.0), [&](const pkt_t &p) {
          to_client.emplace_back(ms + sc.owd_b, p);
        });
      }
    }

    void client() {
      const int up = sc.owd_a + sc.owd_b;  // 上行不塞
      for (; !to_client.empty() && to_client.front().first <= ms; to_client.pop_front()) {
        const auto &p = to_client.front().second;
        if (p.kind == 2) {
          const int at = ms + up + (int) (random() * sc.jitter_ms);
          acks.emplace_back(acks.empty() ? at : std::max(at, acks.back().first), p.at);
        }
        if (p.kind != 0) {
          continue;
        }
        if (p.frame > newest) {
          // 後面的幀已經到了：前面還沒收齊的就是缺
          for (std::uint32_t f = std::max(1u, newest); f < p.frame; ++f) {
            const auto it = frames.find(f);
            const int missing = it == frames.end() ? p.total : it->second.total - it->second.got;
            if (missing > 0) {
              loss_reports.emplace_back(ms + up, missing);
            }
            if (it == frames.end() || !it->second.complete) {
              decodable = false;
              recovery_requests.emplace_back(ms + up, f);
            }
          }
          newest = p.frame;
          frames.erase(frames.begin(), frames.lower_bound(p.frame));
        }
        auto &f = frames[p.frame];
        f.total = p.total;
        if (++f.got >= p.data && !f.complete) {
          f.complete = true;
          decodable = decodable || p.recovery != 0;
          if (decodable) {
            show(ms, true);
            late.push_back(ms - p.at);
            row.late_ms = std::max(row.late_ms, late.back());
          }
        }
      }
    }

    void show(int at, bool shown) {
      if (last_shown >= 0 && at - last_shown >= k_freeze_ms) {
        ++out.freezes;
        out.frozen_ms += at - last_shown;
      }
      if (shown) {
        last_shown = at;
      }
    }

    void control() {
      const auto b = txq.backlog(now());
      const int oldest = (int) (b.oldest / milliseconds(1));
      const double cap = std::max(1.0, sc.cap_b(ms / 1000.0));
      row.wait_ms = std::max({row.wait_ms, oldest, (int) (leg_b.bytes * 8 / cap)});
      if (mode != mode_e::now && ms % rt::k_tick.count() == 0) {
        rt::sample_t s;
        s.queue_valid = sc.host_ws;
        s.oldest_ms = oldest;
        s.dropped = b.dropped;
        s.tunnel_bytes = tunnel_bytes;
        s.video_bytes = video_bytes;
        s.picture_bytes = picture_bytes;
        s.picture_frames = picture_frames;
        s.rtt_valid = last_ack > 0;
        s.rtt_ms = rtt;
        s.rtt_ack = (std::uint32_t) last_ack;
        s.rtt_age_ms = ms - last_ack;
        ctl.tick(s, now());
        kbps = ctl.kbps();
      }
      if (ms % 500 == 499) {
        // 平常的 FEC 升降（stream.cpp 用同一組函式）
        if (lost > 0) {
          fec = desktop_fec::raised(fec, 10);
          last_loss = ms;
          clean_rounds = 0;
        } else {
          const int lower = desktop_fec::decayed(fec, 10, milliseconds(ms - last_loss), ++clean_rounds, milliseconds(ms - last_decay));
          if (lower != fec) {
            fec = lower;
            last_decay = ms;
          }
        }
        if (mode != mode_e::now) {
          ctl.on_client_loss(lost, now());
          kbps = ctl.kbps();
        }
        lost = 0;
      }
    }

    void end_second() {
      const double sec = ms / 1000.0;
      row.cap = std::min(sc.cap_a(sec), sc.cap_b(sec));
      row.kbps = kbps;
      const auto dropped = txq.backlog(now()).dropped + out.relay_drop;
      row.dropped = dropped - dropped_before;
      dropped_before = dropped;
      out.rows.push_back(row);
      row = {};
    }

    struct rx_frame_t {
      int got = 0;
      int total = 0;
      bool complete = false;
    };

    const scenario_t &sc;
    const mode_e mode;
    std::uint32_t rng;
    int ms = 0;
    result_t out;
    row_t row;
    std::uint64_t dropped_before = 0;

    // host
    rt::controller_t ctl;
    int kbps = 0;
    std::uint32_t frame = 0;
    std::uint64_t video_bytes = 0;
    std::uint64_t picture_bytes = 0;
    std::uint64_t picture_frames = 0;
    double content = 0;  ///< 累積到 1 就有一張新畫面
    std::uint64_t tunnel_bytes = 0;
    bool want_older_reference = false;
    bool want_keyframe = false;
    std::deque<int> keyframes;
    int audio = 0;
    int fec = 10;
    int lost = 0;
    int last_loss = -100000;
    int last_decay = 0;
    int clean_rounds = 0;
    int rtt;
    int rttvar;
    int last_ack = 0;
    bool ping_out = false;
    int ping_deadline = 0;
    relay_txq::queue_t txq;
    std::vector<relay_txq::item_t> batch;
    std::size_t batch_at = 0;

    // 路上
    tcp_leg_t leg_a;
    tcp_leg_t leg_b;
    std::deque<std::pair<int, pkt_t>> to_relay;
    std::deque<std::pair<int, pkt_t>> to_client;
    std::deque<std::pair<int, int>> loss_reports;  // 到 host 的時刻、缺幾個
    std::deque<std::pair<int, std::uint32_t>> recovery_requests;  // 到 host 的時刻、哪一幀
    std::deque<std::pair<int, int>> acks;  // 到 host 的時刻、ping 送出的時刻

    // client
    std::map<std::uint32_t, rx_frame_t> frames;
    std::uint32_t newest = 0;
    bool decodable = true;
    int last_shown = -1;
    std::vector<int> late;
  };

  result_t run(const scenario_t &sc, mode_e mode) {
    return sim_t(sc, mode).run();
  }

  // ── 重演 ────────────────────────────────────────────────────────────────────

  struct outcome_t {
    result_t now;
    result_t adaptive;
    result_t fixed;
  };

  outcome_t run_all(const scenario_t &sc) {
    return {run(sc, mode_e::now), run(sc, mode_e::adaptive), run(sc, mode_e::fixed_bitrate)};
  }

  /// 5 秒一列：碼率取平均，等待與延遲取最大，丟棄取合計
  void print_curves(const scenario_t &sc, const outcome_t &o) {
    std::printf("\n%s\n", sc.name.c_str());
    std::printf("             |      fixed 1.5 Mbps       |         adaptive          |     auto bitrate off\n");
    std::printf("  t     link |  kbps  wait  drop   late  |  kbps  wait  drop   late  |  kbps  wait  drop   late\n");
    const result_t *all[] = {&o.now, &o.adaptive, &o.fixed};
    for (std::size_t i = 0; i + 5 <= o.now.rows.size(); i += 5) {
      std::printf("%3d  %7.0f", (int) i + 5, o.now.rows[i + 4].cap);
      for (const auto *r : all) {
        int kbps = 0;
        row_t w;
        for (std::size_t k = i; k < i + 5; ++k) {
          const auto &x = r->rows[k];
          kbps += x.kbps;
          w.wait_ms = std::max(w.wait_ms, x.wait_ms);
          w.dropped += x.dropped;
          w.late_ms = std::max(w.late_ms, x.late_ms);
        }
        std::printf(" | %5d %5d %5d %6d ", kbps / 5, w.wait_ms, (int) w.dropped, w.late_ms);
      }
      std::printf("\n");
    }
    const char *names[] = {"fixed 1.5 Mbps", "adaptive", "auto bitrate off"};
    for (int k = 0; k < 3; ++k) {
      const auto &r = *all[k];
      std::printf("  %-16s avg %5.0f kbps, freezes %2d (%6.0f ms), dropped host %4d relay %4d, latency p95 %3d ms\n", names[k], r.avg_kbps, r.freezes, r.frozen_ms, (int) r.host_drop,
                  (int) r.relay_drop, r.late_p95);
    }
  }

  struct sum_t {
    int runs = 0;
    int freezes = 0;
    double seconds = 0;
    double kbps = 0;
    double seconds_where_now_is_clean = 0;  ///< 原本完全不停的那些線路上停了多久

    void add(const result_t &r, bool now_is_clean = false) {
      ++runs;
      freezes += r.freezes;
      seconds += r.frozen_ms / 1000;
      kbps += r.avg_kbps;
      seconds_where_now_is_clean += now_is_clean ? r.frozen_ms / 1000 : 0;
    }
  };

  std::function<double(double)> constant(double kbps) {
    return [kbps](double) {
      return kbps;
    };
  }

  int last_seconds_kbps(const result_t &r, std::size_t n) {
    int sum = 0;
    for (std::size_t i = r.rows.size() - n; i < r.rows.size(); ++i) {
      sum += r.rows[i].kbps;
    }
    return sum / (int) n;
  }

  /// 驗收：三種容量 × 四種「哪一段走 WebSocket、瓶頸在哪一段」，都不會比固定 1.5 Mbps 更常停格。
  /// 容量會變的情境跑 8 組相位（畫面大小、ping 與容量變化的相對時刻都不同；不變的 2 組），曲線只印第一組
  TEST(RelayWsRateModel, AcceptanceCurves) {
    struct {
      const char *name;
      bool host_ws;
      bool client_ws;
      bool bottleneck_a;
    } const legs[] = {
      {"host->relay WebSocket (bottleneck), relay->client UDP", true, false, true},
      {"both WebSocket, bottleneck host->relay", true, true, true},
      {"both WebSocket, bottleneck relay->client", true, true, false},
      {"host->relay UDP, relay->client WebSocket (bottleneck)", false, true, false},
    };
    const auto dip = [](double t) {
      return t >= 30 && t < 50 ? 2000.0 : 8000.0;
    };
    for (const auto &l : legs) {
      for (const int cap : {8000, 3000, 0}) {
        scenario_t sc;
        sc.name = std::string(cap == 8000 ? "8 Mbps" : cap == 3000 ? "3 Mbps" : "8 -> 2 -> 8 Mbps") + ", " + l.name;
        sc.seconds = cap ? 60 : 90;
        sc.host_ws = l.host_ws;
        sc.client_ws = l.client_ws;
        auto &link = l.bottleneck_a ? sc.cap_a : sc.cap_b;
        if (cap) {
          link = constant(cap);
        } else {
          link = dip;
        }
        SCOPED_TRACE(sc.name);
        sum_t now, adaptive, fixed;
        const std::uint32_t phases = cap ? 2 : 8;
        for (sc.seed = 1; sc.seed <= phases; ++sc.seed) {
          const auto o = run_all(sc);
          if (sc.seed == 1) {
            print_curves(sc, o);
          }
          now.add(o.now);
          adaptive.add(o.adaptive);
          fixed.add(o.fixed);
          for (const auto *r : {&o.adaptive, &o.fixed}) {
            EXPECT_LE(r->freezes, o.now.freezes);
            EXPECT_LE(r->frozen_ms, o.now.frozen_ms);
            EXPECT_LE(r->host_drop + r->relay_drop, o.now.host_drop + o.now.relay_drop);
            EXPECT_LT(r->late_p95, 120);
            EXPECT_GT(last_seconds_kbps(*r, 10), cap == 3000 ? 1000 : 4000);  // 用得到那條線；掉到 2 Mbps 之後也回得來
          }
          if (cap) {
            // 容量不變的線：完全不停，也不觸發任何一處的丟棄
            EXPECT_EQ(o.adaptive.freezes + o.fixed.freezes, 0);
            EXPECT_EQ(o.adaptive.host_drop + o.adaptive.relay_drop + o.fixed.host_drop + o.fixed.relay_drop, 0u);
          }
        }
        std::printf("  %d phases: freezes %d (%.1f s) -> adaptive %d (%.1f s), auto bitrate off %d (%.1f s)\n", now.runs, now.freezes, now.seconds, adaptive.freezes, adaptive.seconds,
                    fixed.freezes, fixed.seconds);
        // 容量突然掉到四分之一：偶爾還是會停一下，但遠少於原本
        EXPECT_LE(adaptive.freezes, 4);
        EXPECT_LE(fixed.freezes, 4);
      }
    }
  }

  /// 使用者關掉自動碼率、線路也撐得住：幾秒內就到他設定的值，之後不動
  TEST(RelayWsRateModel, FixedBitrateReachesTheSettingAndStays) {
    for (const bool client_ws : {false, true}) {
      scenario_t sc;
      sc.host_ws = !client_ws;
      sc.client_ws = client_ws;
      sc.user_kbps = 10000;
      sc.seconds = 30;
      (client_ws ? sc.cap_b : sc.cap_a) = constant(25000);
      const auto r = run(sc, mode_e::fixed_bitrate);
      EXPECT_EQ(r.freezes, 0);
      for (std::size_t i = 8; i < r.rows.size(); ++i) {
        EXPECT_EQ(r.rows[i].kbps, video_share_kbps(sc.user_kbps)) << "client_ws " << client_ws << " t " << i + 1;
      }
    }
  }

  /// 舊 client（自己壓在 1.5 Mbps、也不說它走 WebSocket）配新 host：上限跟以前一樣，塞車時多了往下調
  TEST(RelayWsRateModel, OldClientIsNoWorse) {
    for (const double cap : {1500.0, 2000.0, 3000.0, 8000.0}) {
      scenario_t sc;
      sc.client_ws = true;
      sc.old_client = true;
      sc.cap_a = constant(cap);
      SCOPED_TRACE(cap);
      const auto now = run(sc, mode_e::now);
      const auto r = run(sc, mode_e::adaptive);
      EXPECT_LE(r.freezes, now.freezes);
      EXPECT_LE(r.frozen_ms, now.frozen_ms);
      EXPECT_LE(r.avg_kbps, video_share_kbps(1500) + 1);
    }
  }

  /// QuickSync 的主機：碼率停在原本的 1.5 Mbps，光靠 FEC 的規則也不會比原本停更久。
  /// 線路連這個量都塞不下時原本是整段都在停，比次數沒有意義
  TEST(RelayWsRateModel, PinnedEncoderIsNoWorse) {
    for (const double cap : {1500.0, 2000.0, 3000.0, 8000.0}) {
      for (const bool client_ws : {false, true}) {
        scenario_t sc;
        sc.pinned = true;
        sc.host_ws = !client_ws;
        sc.client_ws = client_ws;
        (client_ws ? sc.cap_b : sc.cap_a) = constant(cap);
        SCOPED_TRACE(std::to_string(cap) + (client_ws ? " client" : " host"));
        const auto now = run(sc, mode_e::now);
        const auto r = run(sc, mode_e::adaptive);
        EXPECT_LE(r.frozen_ms, now.frozen_ms);
        EXPECT_LE(r.host_drop + r.relay_drop, now.host_drop + now.relay_drop);
        EXPECT_EQ(r.avg_kbps, now.avg_kbps);
      }
    }
  }

  /// 編碼器常常多送一兩成：容量固定的線不可以一直重複塞
  TEST(RelayWsRateModel, OvershootingEncoderSettles) {
    for (const double over : {1.2, 1.4}) {
      scenario_t sc;
      sc.client_ws = true;
      sc.cap_b = constant(12000);
      sc.kbuf_b = 32 * 1024;
      sc.owd_a = sc.owd_b = 27;
      sc.fps = 30;
      sc.overshoot = over;
      const auto r = run(sc, mode_e::adaptive);
      EXPECT_LE(r.freezes, 1) << over;
      EXPECT_GT(last_seconds_kbps(r, 20) * over, 6000) << over;
    }
  }

  /// a 維持 ta 秒、b 維持 tb 秒，一直輪流
  std::function<double(double)> alternating(double a, double ta, double b, double tb) {
    return [=](double t) {
      return std::fmod(t, ta + tb) < ta ? a : b;
    };
  }

  /// 編碼器實際產出只有設定值的一半左右（重複幀、正常的少用、擷取端不給時間戳）：照樣爬得上去，也不停格
  TEST(RelayWsRateModel, LowOutputStillClimbs) {
    struct {
      const char *name;
      int fps;
      double content_fps;
      double fill;
      bool stamps;
    } const contents[] = {
      {"every frame at 50%", 60, 60, 0.50, true},
      {"every frame at 55%", 60, 60, 0.55, true},
      {"every frame at 65%", 60, 60, 0.65, true},
      {"every frame at 50%, no timestamps", 60, 60, 0.50, false},
      {"30 in 60", 60, 30, 1.0, true},
      {"30 in 60 at 75%", 60, 30, 0.75, true},
      {"40 in 60 at 75%", 60, 40, 0.75, true},
      {"30 in 60, no timestamps", 60, 30, 1.0, false},
      {"60 in 120", 120, 60, 1.0, true},
      {"60 in 120 at 75%", 120, 60, 0.75, true},
      {"30 in 120", 120, 30, 1.0, true},
    };
    std::printf("\nencoder output around half of the setting, average setting of the last 20 s (adaptive / auto bitrate off)\n");
    for (const auto &c : contents) {
      for (const bool client_ws : {false, true}) {
        for (const int cap : {8000, 3000}) {
          if (c.fps == 120 && cap == 3000 && !client_ws) {
            continue;  // 120 fps 時光是每幀至少一個資料封包加一個 parity 就 2.7 Mbps 了
          }
          scenario_t sc;
          sc.seconds = 90;
          sc.client_ws = client_ws;
          sc.fps = c.fps;
          sc.content_fps = constant(c.content_fps);
          sc.fill = constant(c.fill);
          sc.stamps = c.stamps;
          (client_ws ? sc.cap_b : sc.cap_a) = constant(cap);
          SCOPED_TRACE(std::string(c.name) + (client_ws ? ", both WebSocket, " : ", host WebSocket, ") + std::to_string(cap));
          const auto o = run_all(sc);
          std::printf("  %-34s %-15s %4d kbps: %5d / %5d\n", c.name, client_ws ? "both WebSocket" : "host WebSocket", cap, last_seconds_kbps(o.adaptive, 20), last_seconds_kbps(o.fixed, 20));
          for (const auto *r : {&o.adaptive, &o.fixed}) {
            EXPECT_GT(last_seconds_kbps(*r, 20), cap == 8000 ? 6000 : 1600);
            EXPECT_EQ(r->freezes, 0);
            EXPECT_EQ(r->host_drop + r->relay_drop, 0u);
          }
        }
      }
    }
  }

  /// 半靜半動的畫面：靜的那一段沒有送滿，動起來那一刻線上的量會跳上去。容量固定的線上不可以因此變得常停
  TEST(RelayWsRateModel, ChangingContentIsNoWorse) {
    struct {
      const char *name;
      double low;
      double low_s;
      double high_s;
      bool pictures;  ///< 低的那一段是新畫面變少，不是每張變小
      bool slow;  ///< 低的那一段久到控制器會當成「平常就這樣」
    } const contents[] = {
      {"40% for 4 s, 100% for 2 s", 0.40, 4, 2, false, false},
      {"50% for 4 s, 100% for 2 s", 0.50, 4, 2, false, false},
      {"65% for 4 s, 100% for 2 s", 0.65, 4, 2, false, false},
      {"15% for 5 s, 100% for 5 s", 0.15, 5, 5, false, false},
      {"48 of 120 fps for 4 s, 120 for 2 s", 0.40, 4, 2, true, false},
      {"60 of 120 fps for 4 s, 120 for 2 s", 0.50, 4, 2, true, false},
      {"50% for 30 s, 100% for 10 s", 0.50, 30, 10, false, true},
      {"60 of 120 fps for 15 s, 120 for 15 s", 0.50, 15, 15, true, true},
      {"30 of 120 fps for 15 s, 120 for 15 s", 0.25, 15, 15, true, true},
    };
    std::printf("\nchanging content, 4 x 90 s each: freezes at fixed 1.5 Mbps -> adaptive / auto bitrate off\n");
    for (const auto &c : contents) {
      for (const bool client_ws : {false, true}) {
        for (const int cap : {8000, 3000}) {
          scenario_t sc;
          sc.seconds = 90;
          sc.client_ws = client_ws;
          sc.fps = c.pictures ? 120 : 60;
          (c.pictures ? sc.content_fps : sc.fill) = alternating(c.low * (c.pictures ? sc.fps : 1), c.low_s, c.pictures ? sc.fps : 1, c.high_s);
          (client_ws ? sc.cap_b : sc.cap_a) = constant(cap);
          SCOPED_TRACE(std::string(c.name) + (client_ws ? ", both WebSocket, " : ", host WebSocket, ") + std::to_string(cap));
          sum_t now, adaptive, fixed;
          for (sc.seed = 1; sc.seed <= 4; ++sc.seed) {
            const auto o = run_all(sc);
            now.add(o.now);
            adaptive.add(o.adaptive);
            fixed.add(o.fixed);
            if (cap == 8000) {
              EXPECT_GT(last_seconds_kbps(o.adaptive, 20), 3000);
              EXPECT_GT(last_seconds_kbps(o.fixed, 20), 3000);
            }
          }
          std::printf("  %-37s %-15s %4d kbps: %3d (%5.1f s) -> %d (%.1f s) / %d (%.1f s)\n", c.name, client_ws ? "both WebSocket" : "host WebSocket", cap, now.freezes, now.seconds,
                      adaptive.freezes, adaptive.seconds, fixed.freezes, fixed.seconds);
          // 低的那一段很久時，動起來的第一次還是可能停一下（6 分鐘內最多 3 次、合計 1.5 秒），之後記得塞車點
          EXPECT_LE(adaptive.freezes, now.freezes + (c.slow ? 3 : 0));
          EXPECT_LE(fixed.freezes, now.freezes + (c.slow ? 3 : 0));
          EXPECT_LE(adaptive.seconds, now.seconds + (c.slow ? 1.5 : 0));
          EXPECT_LE(fixed.seconds, now.seconds + (c.slow ? 1.5 : 0));
        }
      }
    }
  }

  /// 隨機的線路（容量 1.5～30 Mbps：固定、階梯、短暫停住、起伏；緩衝、往返時間、抖動、隨機丟包、幀率、使用者碼率都不同）。
  /// mixed_content：畫面也各不相同（輪流：4 秒簡單 2 秒滿載、一半是重複幀、產出只有一半、新畫面 10 秒多 10 秒少、5 秒靜 5 秒動）
  void random_links(bool mixed_content) {
    std::uint32_t rng = 20250607;
    const auto next = [&rng] {
      rng = rng * 1664525u + 1013904223u;
      return (double) (rng >> 8) / (double) (1u << 24);
    };
    const auto log_uniform = [&](double lo, double hi) {
      return lo * std::pow(hi / lo, next());
    };
    const auto pick = [&](std::initializer_list<double> v) {
      return v.begin()[(std::size_t) (next() * (double) v.size())];
    };
    constexpr int k_links = 60;
    sum_t now, adaptive, fixed;
    int clean_links = 0;
    for (int i = 0; i < k_links; ++i) {
      scenario_t sc;
      sc.seed = (std::uint32_t) i + 1;
      const int leg = (int) (next() * 4);
      sc.host_ws = leg != 3;
      sc.client_ws = leg != 0;
      sc.kbuf_a = (int) pick({32, 64, 128, 256, 512}) * 1024;
      sc.kbuf_b = (int) pick({32, 64, 128, 256, 512}) * 1024;
      sc.owd_a = (int) log_uniform(3, 60);
      sc.owd_b = (int) log_uniform(3, 60);
      sc.loss = pick({0, 0, 0, 0.0005, 0.002, 0.01});
      sc.jitter_ms = (int) pick({0, 0, 5, 15, 40});
      sc.fps = (int) pick({30, 60, 60, 60, 120});
      sc.user_kbps = (int) pick({5000, 10000, 20000, 50000});
      auto &cap = leg <= 1 ? sc.cap_a : sc.cap_b;
      const int shape = (int) (next() * 4);
      if (shape == 0) {
        cap = constant(log_uniform(1500, 30000));
      } else if (shape == 1) {
        std::vector<double> level(10);
        for (auto &l : level) {
          l = log_uniform(1500, 30000);
        }
        const double len = 6 + 14 * next();
        cap = [level, len](double t) {
          return level[(std::size_t) (t / len) % level.size()];
        };
      } else if (shape == 2) {
        const double k = log_uniform(2500, 30000);
        const double every = 3 + 9 * next();
        const double hold = 0.05 + 0.25 * next();
        cap = [=](double t) {
          return t > 1 && std::fmod(t, every) < hold ? 0.0 : k;
        };
      } else {
        const double k = log_uniform(2500, 20000);
        const double depth = 0.2 + 0.5 * next();
        const double period = 4 + 20 * next();
        cap = [=](double t) {
          return k * (1.0 - depth * (0.5 - 0.5 * std::cos(2 * 3.14159265 * t / period)));
        };
      }
      if (mixed_content) {
        switch (i % 5) {
          case 0:
            sc.fill = alternating(0.4, 4, 1, 2);
            break;
          case 1:
            sc.content_fps = constant(sc.fps / 2.0);
            break;
          case 2:
            sc.fill = constant(0.5);
            sc.stamps = false;
            break;
          case 3:
            sc.content_fps = alternating(sc.fps / 2.0, 10, sc.fps, 10);
            break;
          default:
            sc.fill = alternating(0.15, 5, 1, 5);
            break;
        }
      }
      const auto o = run_all(sc);
      const bool clean = o.now.freezes == 0;
      clean_links += clean;
      now.add(o.now, clean);
      adaptive.add(o.adaptive, clean);
      fixed.add(o.fixed, clean);
    }
    const auto print = [&](const char *name, const sum_t &s) {
      std::printf("  %-16s freezes %4d (%6.1f s), average %4.0f kbps; on the links that never froze at 1.5 Mbps: %.1f s\n", name, s.freezes, s.seconds, s.kbps / s.runs, s.seconds_where_now_is_clean);
    };
    std::printf("\n%d random links, 60 s each, %s (%d of them never froze at 1.5 Mbps)\n", k_links, mixed_content ? "mixed content" : "busy content", clean_links);
    print("fixed 1.5 Mbps", now);
    print("adaptive", adaptive);
    print("auto bitrate off", fixed);
    for (const auto *s : {&adaptive, &fixed}) {
      EXPECT_LT(s->freezes, now.freezes * 6 / 10);
      EXPECT_LT(s->seconds, now.seconds / 5);
      EXPECT_GT(s->kbps, now.kbps * 2);
      // 原本不停的線路：往上爬的代價要很小（不到時間的 0.5%）
      EXPECT_LT(s->seconds_where_now_is_clean, clean_links * 60 * 0.005);
    }
  }

  TEST(RelayWsRateModel, RandomLinksFreezeFarLess) {
    random_links(false);
  }

  TEST(RelayWsRateModel, RandomLinksWithMixedContentFreezeFarLess) {
    random_links(true);
  }
}  // namespace
