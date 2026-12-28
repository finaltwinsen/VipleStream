/**
 * @file rate_control.h
 * @brief 碼率與丟幀規則（docs/specs/browser_streaming.md §6）。純邏輯：時間由呼叫端給，不碰網路，可單元測試。
 */
#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gw {
  /**
   * @brief 這條路沒有塞的時候要多久：最近 30 秒裡最好的一秒。
   *
   * 平常「一秒」用那一秒的最小值代表。行動網路的延遲本來就會跳，30 秒裡運氣最好的那一筆比平常低很多，拿它當基準的話，
   * 每一筆都像在排隊；所以抖動大時（tolerance＞0）改用那一秒裡偏低的那一筆（三分之一處），最多比最小值高 tolerance。
   */
  class delay_base_t {
  public:
    static constexpr uint64_t window_ms = 30000;
    static constexpr size_t bucket_samples = 4;  ///< 一格至少這麼多筆：WebRTC 畫面靜止時一秒只有一份報告
    static constexpr size_t learned = 4;  ///< 滿幾格之後才不看最小值

    void add(uint64_t now, int64_t value);
    std::optional<int64_t> get(uint64_t now, int64_t tolerance = 0);
    void reset();

  private:
    struct bucket_t {
      uint64_t start;
      int64_t lowest;
      int64_t typical;
    };

    std::deque<bucket_t> buckets;
    std::vector<int64_t> open;  ///< 正在收的這一格，由小到大
    uint64_t open_at {};
  };

  /**
   * @brief 送出時刻表：把瀏覽器送回的 `at`（最後收到那一幀的 sendMs）換成排隊延遲。
   *
   * 畫面靜止時 server 送得很疏，`現在 − at` 會把「本來就沒有新的一幀」算成延遲。所以只在「at 之後很快就又送了一幀」
   * 時採樣：那表示下一幀還在路上，差值才是傳輸時間。at 就是最後送出的那一幀＝在途是空的。
   */
  class send_clock_t {
  public:
    static constexpr uint64_t flow_gap_ms = 150;  ///< 相鄰兩幀隔不到這麼久＝畫面有在動。主機在畫面不動時是 200 ms 以上才送一張

    void on_sent(uint32_t send_ms, uint64_t now, size_t bytes = 0);

    struct ack_t {
      bool known {};  ///< at 對得上最近送過的某一幀
      bool drained {};  ///< 送出去的都收到了
      bool advanced {};  ///< 比上次回報多收到了東西；沒有就是線路整個停住（TCP 在等重傳），不是頻寬不夠
      bool flowing {};  ///< advanced，而且新收到的那一幀跟它的前一幀靠得很近（flow_gap_ms）：畫面在動，不是靜止時偶爾一張
      std::optional<int64_t> delay_ms;  ///< 可以當成傳輸時間的樣本
      /// 最近約一秒送到的與同一段時間送出的量。資料不夠（剛開始、太久沒回報）時不給。
      std::optional<int> delivered_kbps;
      int offered_kbps {};
    };

    ack_t acknowledge(uint32_t at, uint64_t now);
    void reset();

  private:
    struct entry_t {
      uint32_t send_ms;
      uint64_t now;
      uint64_t total;  ///< 到這一幀為止送出的總量
    };

    struct point_t {
      uint64_t now;
      uint64_t received;
      uint64_t sent;
    };

    std::deque<entry_t> sent;
    std::deque<point_t> points;
    std::optional<uint32_t> last_at;
    uint64_t total_bytes {};
  };

  /**
   * @brief 用 RTCP 接收報告算丟包率。
   *
   * 要累積夠多封包才算：畫面靜止時一秒只有幾十個封包，掉一個就超過 3%，直接拿來判斷會把好好的線路一路降到底。
   * 報告裡的累計值已經扣掉重傳補回來的，補得回來的零星丟包不會算進來。
   */
  class loss_meter_t {
  public:
    static constexpr int min_packets = 200;
    static constexpr int min_lost = 5;
    static constexpr uint64_t max_window_ms = 3000;

    /// 湊滿一段時回千分比（只回一次），還沒湊滿回 0
    int on_report(uint64_t now, uint16_t highest_seq, int32_t cumulative_lost);
    void reset();

  private:
    struct mark_t {
      uint64_t now;
      uint16_t seq;
      int32_t lost;
    };

    std::optional<mark_t> begin;
  };

  /**
   * @brief 決定現在可以送出多少位元組，讓關鍵幀不要一次整批送出。
   *
   * 關鍵幀是平常一張的好幾倍。一次送出時，路上任何一個緩衝只有 64 KB 的轉送點都會掉一段；補送要等一個來回，畫面會頓，
   * 掉的那幾包還會讓碼率規則以為線路塞住。平常的畫面在 `burst` 以內，照舊立刻送完。
   */
  class burst_limit_t {
  public:
    static constexpr double burst = 32 * 1024;
    static constexpr double min_kbps = 20000;
    static constexpr double max_kbps = 200000;
    static constexpr double max_wait_ms = 60;  ///< 不管多大，最後一個位元組最多晚這麼久

    void set_rate(int stream_kbps);
    /// 又有多少位元組在排隊（含這次的）：太多時加快，不超過 max_wait_ms
    void on_queued(size_t waiting);
    /// 現在可以送嗎；可以時記下用掉的量。`now_us` 要是單調時鐘
    bool take(uint64_t now_us, size_t bytes);

  private:
    double base {min_kbps};
    double rate {min_kbps};
    double tokens {burst};
    std::optional<uint64_t> at;
  };

  /**
   * @brief WebRTC 用著用著沒有畫面時，分辨是線路斷了還是瀏覽器解不出來。
   *
   * 兩種情形看起來都是「沒有解出畫面」。差別在封包有沒有到：接收報告還在更新、序號還在前進，才是解碼的問題（重試也沒用）；
   * 其他一律當成斷線，過一陣子要再試——車子過個隧道就整趟改走 TCP 是最不該發生的。
   */
  class rtc_health_t {
  public:
    static constexpr uint64_t decode_timeout_ms = 2500;
    static constexpr uint64_t progress_ms = 2000;  ///< Chrome 平常 0.2 秒一份接收報告，剛開始與流量小時會到 1.5 秒
    static constexpr uint64_t silence_ms = 4000;
    static constexpr int min_stalled = 6;

    enum class verdict_e {
      ok,
      lost,  ///< 線路斷了
      undecodable  ///< 封包都有到卻解不出來
    };

    void start(uint64_t now, uint64_t sent_frames);
    void on_report(uint64_t now, uint16_t highest_seq, bool heavy_loss);
    /// decoded＝這次回報期間解出幾張；sent_frames＝這條路送出的總張數
    /// hidden＝分頁在背景，瀏覽器本來就不解
    void on_feedback(uint64_t now, int decoded, uint64_t sent_frames, bool hidden = false);
    verdict_e check(uint64_t now) const;

  private:
    uint64_t report_at {};
    uint64_t progress_at {};
    uint64_t lossy_at {};  ///< 上一次掉很多包的時間；掉包時解不出來是線路的問題
    uint64_t decoded_at {};
    uint64_t frames_at_decode {};
    int stalled {};  ///< 連續幾次回報說沒有解出東西。沒收到回報（WebSocket 自己塞住）不算
    std::optional<uint16_t> seq;
  };

  /**
   * @brief WebRTC 沒接上或斷掉之後，隔多久再試。
   *
   * 兩端都在 NAT 後面時打洞時中時不中：實車 8 次成功 3 次，成功的都不到 1 秒，前一次失敗、下一次就通。所以沒接上的前兩次馬上
   * 重來；還是不行的話多半不是馬上會好的原因，照 15、30、60、120 秒…最長 10 分鐘，一直試只會多做白工，瀏覽器每次都要佔用解碼的時間。
   */
  class rtc_retry_t {
  public:
    static constexpr int quick_tries = 2;
    static constexpr uint64_t quick_ms = 1000;
    static constexpr uint64_t first_ms = 15000;
    static constexpr uint64_t longest_ms = 600000;
    /// 直連撐過這麼久，才又有馬上重來的額度。接上又斷的線路不可以每次都馬上重來：每切換一次都要一張關鍵幀
    static constexpr uint64_t settled_ms = 60000;

    void on_active(uint64_t now);
    /// 收掉的那一刻呼叫，回傳再等多久。never_connected＝還沒有接通，畫面一直是另一條路在送，再試不影響它
    uint64_t on_dropped(uint64_t now, bool never_connected);

  private:
    std::optional<uint64_t> active_at;
    int quick {};
    int failures {};
  };

  /**
   * @brief 碼率長時間撐不起選的張數時每兩張送一張，頻寬回來再恢復。
   *
   * 看每個像素分到幾個位元。同樣的碼率，張數減半後每一張的份量是兩倍：三款遊戲的錄影用 NVENC HEVC 編成 1080p 3 Mbps，
   * 單張的 VMAF 60 張時是 78、80、58，30 張時是 87、86、71；6 Mbps 時 60 張就有 88、89、75。
   * 兩個門檻差一截，又要維持一陣子才換：來回換比哪一邊都難看。
   */
  class frame_rule_t {
  public:
    static constexpr int min_fps = 30;
    static constexpr double lower_bits = 0.027;  ///< 1080p60 約 3.4 Mbps
    static constexpr double raise_bits = 0.045;  ///< 恢復之後每個像素還有這麼多才恢復：1080p60 約 5.6 Mbps
    static constexpr uint64_t lower_after_ms = 5000;  ///< 換基地台那種幾秒就過去的不算
    static constexpr uint64_t raise_after_ms = 10000;
    static constexpr uint64_t dwell_ms = 20000;  ///< 換過之後至少維持這麼久
    static constexpr uint64_t settle_ms = 10000;  ///< 碼率剛從比較低的地方起跑：還沒走到線路撐得住的地方，不算

    /// scale＝這種編碼要的位元是 HEVC 的幾倍
    void start(uint64_t now, int width, int height, int fps, double scale);
    /// 碼率重新起跑（重新連上）
    void settle(uint64_t now);
    /// 主機不能中途改：之後 update() 一直回傳開場的張數
    void disable();
    /// 碼率不是自動的時候用：回到開場的張數，之後重新判斷
    int reset();
    /// 固定一段時間叫一次，回傳現在該送幾張。limit_kbps＝碼率最高能到多少：到頂了還不夠恢復的門檻時，頂就是門檻。
    /// climbing＝碼率還在往上走（rate_controller_t::climbing）：高更新率時要走半分鐘，線路很好也會先低於門檻，不算撐不起
    int update(uint64_t now, int kbps, int limit_kbps, bool climbing = false);

  private:
    double pixels {};
    int full {};
    int current {};
    bool enabled {};
    uint64_t settled_at {};
    std::optional<uint64_t> changed_at;
    std::optional<uint64_t> low_since;
    std::optional<uint64_t> high_since;
  };

  /// 一段時間內的接收報告（給 log 用）：掉包、來回時間、抖動
  class report_summary_t {
  public:
    /// cumulative_lost 已經扣掉補回來的；jitter 的單位是 RTP 時鐘（90 kHz）
    void on_report(uint16_t highest_seq, int32_t cumulative_lost, uint32_t jitter, std::optional<int> rtt_ms);

    struct summary_t {
      int loss_permille {};
      int rtt_ms {-1};  ///< 平均；-1＝沒有
      int jitter_ms {-1};
    };

    /// 上次叫它之後的這一段
    summary_t take();

  private:
    struct mark_t {
      uint16_t seq;
      int32_t lost;
    };

    std::optional<mark_t> begin;
    mark_t last {};
    uint32_t packets {};  ///< 這一段走過多少序號
    int64_t jitter_sum {};
    int reports {};
    int64_t rtt_sum {};
    int rtts {};
  };

  struct feedback_t {
    uint64_t now {};
    std::optional<int64_t> delay_ms {};  ///< 單程（含回報）延遲；沒有樣本時不給
    int loss_permille {};
    std::optional<int> delivered_kbps {};  ///< 實際送到的量；只有塞得嚴重時才用
    int offered_kbps {};  ///< 同一段時間送出的量
    bool advanced {true};  ///< 這三個見 send_clock_t::ack_t
    bool flowing {true};
    bool drained {};
  };

  /**
   * @brief 要編碼器剛好出 video_kbps 時，該跟 server 說多少。
   *
   * server 從 client 要的碼率依序扣掉 20% 修復資料、聲音（192，最多兩成）、封包標頭（500，最多一成），見它的 rtsp.cpp。
   * 那些資料只走 loopback，不會上使用者的網路，所以要加回來；不加的話編碼器的上限比這裡以為的低，塞車時的第一次降碼等於沒降。
   */
  int stream_kbps_for(int video_kbps);

  class rate_controller_t {
  public:
    static constexpr int floor_kbps = 800;
    static constexpr int64_t queue_limit_ms = 150;
    static constexpr int64_t severe_queue_ms = 300;  ///< 超過這裡就不再慢慢降，直接降到送得到的量
    static constexpr int loss_limit_permille = 30;
    static constexpr uint64_t recover_wait_ms = 5000;  ///< 塞過之後先觀察這麼久才開始往上調
    static constexpr uint64_t raise_every_ms = 2500;
    static constexpr uint64_t ceiling_memory_ms = 60000;  ///< 上次塞住的碼率記多久
    static constexpr uint64_t ceiling_memory_max_ms = 480000;
    static constexpr uint64_t ceiling_hold_min_ms = 15000;  ///< 塞住之後最少停在那底下這麼久
    static constexpr uint64_t proven_ms = 600000;  ///< 這條路順順送過的碼率記多久
    static constexpr double ceiling_passed = 1.1;  ///< 比上次塞住的地方高出這麼多還順，那個紀錄就過期了
    /**
     * 只掉封包、沒有排隊，而且一下子就過去：換基地台，跟送多少無關。照降（那時本來就送不到），但不再掉之後看著排隊
     * 每秒一步走回原本的碼率。走回去之後馬上又掉，就是真的跟碼率有關，不再這樣做
     */
    static constexpr uint64_t loss_burst_ms = 5000;  ///< 掉了比這更久的不算
    static constexpr uint64_t loss_gap_ms = 3000;  ///< 隔這麼久沒有掉，下一次就是另一陣
    static constexpr uint64_t loss_blame_ms = 5000;
    static constexpr uint64_t raise_blame_ms = 20000;  ///< 往上調之後過了這麼久才掉封包：不是調太高造成的
    static constexpr uint64_t retry_ms = 1000;  ///< host 沒有照做時多久再要求一次
    static constexpr uint64_t retry_max_ms = 30000;  ///< §REVIEW-1223 R2 L2：連續失敗時每次加倍，最長這麼久
    /// 塞住要持續這麼久、至少兩個樣本才降：TCP 掉一個封包、基地台換手都會停個幾百毫秒，那不是頻寬不夠
    static constexpr uint64_t confirm_ms = 400;
    /// 一直消不掉的排隊：最近一秒連最好的那個樣本都超過這裡，就是送得比線路快一點點。這時候先小退一步；
    /// 等到 queue_limit_ms 才退的話，每次試探上限都要先卡兩三百毫秒
    static constexpr int64_t standing_limit_ms = 45;
    static constexpr int64_t standing_hold_ms = 25;  ///< 超過這裡就先不往上調
    static constexpr uint64_t standing_window_ms = 1000;
    /**
     * §REVIEW-1223 R2 M1：分辨「路徑本身變長」（換基地台、換路由）與排隊：排隊的資料在降碼之後一定會變少，路徑變長不會。
     * 降碼的前後延遲都停在同一個高度、也沒有掉封包，就把它當成新的基準。抖動大的線路要看久一點。
     */
    static constexpr uint64_t moved_ms = 1600;
    static constexpr uint64_t moved_effect_ms = 700;  ///< 降碼之後這麼久才看得出效果
    static constexpr int64_t moved_tolerance_ms = 25;
    static constexpr uint64_t moved_slow_ms = 8000;  ///< 只比平常高一點、沒有因此降碼：也可能是剛好打平的線路，看久一點
    static constexpr int64_t moved_slow_tolerance_ms = 20;
    static constexpr size_t moved_samples = 6;
    static constexpr uint64_t moved_gap_ms = 1500;  ///< 兩筆樣本隔超過這麼久＝中間停住過，前後不能連起來看（WebRTC 畫面靜止時一秒才一份）
    static constexpr double calm_wobble_ms = 8;  ///< 抖動在這以下照原本的門檻
    static constexpr uint64_t moved_again_ms = 20000;  ///< 這段時間內又判斷一次就只換基準，不把碼率一次加回去
    static constexpr double probe_step = 1.3;  ///< §REVIEW-1223 R2 M3：記得上次的線路能力時，開場往那裡走的步伐
    static constexpr uint64_t probe_every_ms = 1000;
    /// §REVIEW-1224 P10-2：這麼久沒有「線路載得動」的證據就不往上調。畫面不動時一秒只送幾張，什麼線路都載得動，
    /// 照時間往上爬的話，一有動作就是用一個沒驗過的碼率送出去
    static constexpr uint64_t evidence_ms = 1500;
    /**
     * 畫面有在動、但用不到目標碼率時（桌面、選單），沒有排隊只說明線路載得動「現在送的量」。所以碼率最多到實際用量的
     * used_room 倍；不到 free_kbps 時照舊，那點份量不會塞很久。實際紀錄：桌面只送 3 Mbps 卻爬到上限 33，一開始玩就排隊 0.4 秒
     */
    static constexpr double free_kbps = 8000;
    static constexpr double used_room = 2.0;
    static constexpr uint64_t used_ms = 5000;  ///< 用量看最近這麼久裡最多的
    static constexpr uint64_t idle_ms = 8000;  ///< 用不到這麼久，已經爬上去的也退回來
    static constexpr uint64_t carried_calm_ms = 60000;  ///< 這麼久沒塞過，才相信真的送到過的量現在還送得到
    /// 行動網路的寬度一直在變：最近塞住時實際送到多少記這麼久，到了那附近只小步往上試，不要十幾秒就衝過頭一次
    static constexpr uint64_t jam_ms = 60000;
    static constexpr double jam_near = 0.9;
    static constexpr double jam_step = 0.05;
    static constexpr double jam_passed = 1.05;  ///< 比最近塞住時送到的都高出這麼多還順：線路變寬了，忘掉
    /**
     * 平常夠寬、每二三十秒就有一兩秒只剩一半的線路：變窄之前完全看不出來，碼率停在高處的話每次都多等三四百毫秒，聲音也斷。
     * dip_ms 內在比線路高 dip_over 倍以上的地方塞住兩次，就先待在塞住時送得到的量，過 stay_ms 再往上試；試了又塞就待久一倍
     */
    static constexpr uint64_t dip_ms = 120000;
    static constexpr double dip_over = 1.1;
    static constexpr uint64_t dip_settle_ms = 3000;
    static constexpr uint64_t stay_ms = 60000;
    static constexpr uint64_t stay_max_ms = 240000;
    static constexpr double stay_least = 0.4;  ///< 塞住時只剩平常的幾成以下：進了弱訊號的地方，出來之後要很快回去，不用待

    /// limit_kbps＝使用者要的上限；adaptive 為 false 時固定在上限
    /// from_kbps＝上次這條線路撐得住的碼率，0＝不知道
    void start(int limit_kbps, bool adaptive, uint64_t now, int from_kbps = 0);
    void on_feedback(const feedback_t &fb);
    /// 換了傳輸方式：延遲的基準不同，重新收集
    void on_transport_change(uint64_t now);
    /// 換了路徑，上限不同：直連撐得住的比經過入口多。只改上限，目前的碼率照規則慢慢爬
    void set_limit(int limit_kbps);
    /**
     * 換到的這條路上次撐得住多少：看著排隊幾秒內走回去（同 start 的 from_kbps）。0＝不知道，也不再往原本那條路的目標走。
     * 在 on_transport_change()、set_limit() 之後呼叫
     */
    void recall(int from_kbps);
    /**
     * 值得記到下次的碼率；0＝沒有。降過或調升過才算知道這條線路的能力；一直沒有動靜的話維持原本記得的，
     * 不然整場畫面都不動時，會把起點（記得的 85%）記回去，一場比一場低。固定碼率一律是 0
     */
    int worth_keeping() const;
    /// host 回報實際套用的碼率與它允許的上限；applied_kbps 是負數＝這次的要求沒有成功
    void on_host_rate(int applied_kbps, int max_kbps);

    int limit_kbps() const {
      return limit;
    }

    /// 從起點往上走，還沒塞過也還沒到頂，或是畫面用不到所以沒有往上走：現在的碼率不是線路撐得住多少
    bool climbing() const;

    /// 剛剛那一次回報是不是因為塞住（或掉封包）降的；畫面用不到而退回來的不算
    bool backed_off_at(uint64_t now) const {
      return ever_down && last_down == now;
    }

    int current_kbps() const {
      return static_cast<int>(current + 0.5);
    }

    int64_t queue_delay_ms() const {
      return queue_delay;
    }

    /// 和上次套用的差到 5% 以上才回傳新的值，並視為已套用
    std::optional<int> take_update(uint64_t now);

  private:
    double limit {5000};
    double host_limit {0};  ///< host 自己設的上限；0＝沒說
    double lowest {floor_kbps};
    double current {3000};
    double applied {0};
    bool adaptive {true};
    double requested {0};
    uint64_t requested_at {0};
    uint64_t retry_wait {retry_ms};
    int64_t queue_delay {0};
    std::optional<uint64_t> over_since;  ///< 從什麼時候起每個樣本都是塞住
    uint64_t trend_at {0};
    int64_t trend_queue {0};
    bool shrinking {false};  ///< 正在消化：停頓之後補送、或已經降過碼，再降只會白白變糊
    uint64_t last_down {0};
    uint64_t last_raise {0};
    uint64_t good_since {0};
    uint64_t raise_wait {recover_wait_ms};
    int raises {0};  ///< 連續往上調了幾次；越多次步伐越大
    double ceiling {0};  ///< 上次塞住時的碼率；0＝沒有
    uint64_t ceiling_ms {ceiling_memory_ms};  ///< 這次的 ceiling 記多久；一直在同一個地方塞住就記久一點
    struct sample_t {
      uint64_t now;
      int64_t queue;
    };
    std::deque<sample_t> recent;  ///< 最近一秒的排隊延遲
    int64_t standing(uint64_t now) const;
    bool standing_known(uint64_t now) const;
    void back_off(uint64_t now, double factor);
    bool ever_down {false};
    delay_base_t base;

    /// 每一筆樣本，用來看延遲是不是停在同一個高度
    struct level_t {
      uint64_t now;
      int64_t delay;
    };
    std::deque<level_t> levels;
    double wobble {0};  ///< 延遲平常跳動的幅度（約等於標準差），跟長期的變化無關
    uint64_t lossy_at {0};  ///< 上一次掉很多包

    /// 這一陣掉包
    struct burst_t {
      uint64_t at;
      double from;  ///< 開始掉的時候是多少
      bool innocent;  ///< 到目前為止只有掉封包，看不出跟碼率有關
    };

    double proven {0};  ///< 這條路順順送過的最高碼率（或上次記得的）；比它低很多的地方塞住＝暫時訊號差，不是線路就這麼寬
    uint64_t proven_at {0};

    burst_t burst {};
    uint64_t probed_at {0};  ///< 上一次大步走回去
    /// 這一波降碼之前的樣子：最後發現只是路徑變長時還原回去
    struct before_t {
      double current;
      double ceiling;
      uint64_t ceiling_ms;
      uint64_t last_down;
      bool ever_down;
      double remembered;
      bool learned;
    };
    std::optional<before_t> before;
    int64_t worst_delay {0};  ///< 這一波裡最久的延遲
    std::optional<uint64_t> moved_at;
    double probe_to {0};  ///< 開場要走回去的碼率；0＝沒有，照一般的規則
    double remembered {0};  ///< 帶進來的線路能力；降過碼就作廢
    bool learned {false};  ///< 這條路上調升或降過
    uint64_t evidence_at {0};  ///< 上一次有證據說線路載得動
    double used {0};  ///< 最近實際送出的量，看 used_ms 裡最多的；0＝還不知道
    uint64_t used_at {0};
    double used_next {0};  ///< 下一段的
    std::optional<uint64_t> spare_since;  ///< 從什麼時候起碼率比用量高出太多
    double carried {0};  ///< 上次塞住之後，這條路順順送到過的最大量
    uint64_t carried_at {0};
    bool ramp {false};  ///< 停在用量決定的地方、最近也沒塞過：動起來時走快一點

    struct jam_t {
      uint64_t now;
      double kbps;
    };
    std::deque<jam_t> jams;  ///< 最近塞住時實際送到多少
    void note_used(const feedback_t &fb);
    double used_cap(uint64_t now) const;  ///< 照現在的用量，碼率最多到多少
    void note_jam(const feedback_t &fb);
    double jam_cap() const;  ///< 到這裡以上只小步往上；沒有塞過就是上限
    std::deque<jam_t> dips;  ///< 碼率比線路高很多時塞住的那幾次
    uint64_t stay_until {0};
    uint64_t stay_for {0};
    void note_dip(const feedback_t &fb);
    double stay_cap(uint64_t now) const;  ///< 反覆塞住之後先待在哪裡；不用待的時候就是上限
    void note_sample(const feedback_t &fb);
    double noise() const;  ///< 抖動超過平常畫面大小不一造成的部分
    int64_t slack() const;  ///< 抖動大時各個門檻放寬多少
    std::optional<int64_t> new_level(uint64_t now) const;  ///< now 要是最後一筆樣本的時間
    bool accept_new_path(uint64_t now);
  };

  /**
   * @brief §REVIEW-1224 P10-6：直連撐得住多少，接上直連時從哪裡走回去（交給 rate_controller_t::recall）。
   *
   * 直連在一場裡會斷線再接上好幾次，頁面重新連上時帶來的又是開場那個舊數字。所以頁面記的只在還沒有自己的經驗時用；
   * 直連降過碼或斷過，就只信實際撐住一陣子的值；換了網路則全部忘掉。走入口時降的不算（接上之前、斷線退回之後都是）：
   * 多半是入口自己比較窄，算進來的話，入口窄的人每次斷線都要從頭爬。真的變窄時，接上之後會塞一次就作廢。
   * 回傳 0＝不知道，照一般的步伐慢慢爬。
   */
  class direct_memory_t {
  public:
    static constexpr uint64_t settled_ms = 5000;  ///< 撐這麼久才算數
    static constexpr uint64_t recent_ms = 600000;  ///< 同一個人這麼久內回來，自己的經驗優先於頁面記的

    /// 觀看者接上。network＝對方的網路（client_source），不知道時是空的
    void attach(uint64_t now, std::string_view device, std::string_view network, int from_kbps);
    /// 還在看：每秒叫一次
    void seen(uint64_t now);
    void on_enter(uint64_t now);  ///< 影像改走直連
    void on_leave(uint64_t now, int kbps);  ///< 離開直連；kbps＝那時的 worth_keeping()
    void on_lowered(uint64_t now);  ///< 碼率被降了，不管走哪條路；走直連時的才算

    int kbps() const {
      return value;
    }

  private:
    std::string device;
    std::string network;
    int value {};
    bool own {};  ///< value 是這段時間自己量到的
    bool entered {};  ///< 現在走直連
    uint64_t seen_at {};
    uint64_t unsettled_at {};  ///< 最後一次降碼或接上直連
  };

  /**
   * @brief WebRTC 補包緩衝的大小（封包數）。見 rtc_peer.cpp 的 RtcpNackResponder。
   *
   * 補包緩衝在封包編號產生時就存（送出節拍器還沒真正送出的也算），大變動時 60 fps
   * 三百 KB 的畫面約 16k 封包/秒，來回 80 ms 加上節拍佇列就會超過 1024。太晚到的
   * NACK 找不到原封包，只能等關鍵幀。4096 個約 5 MB，涵蓋 250 ms 左右。
   */
  inline constexpr size_t rtc_nack_history_packets = 4096;

  /// 系統送出緩衝裡最多先排多少影像位元組的下限。低延遲、低碼率時仍要留得下至少一兩張畫面，不讓影格一進來就卡住
  inline constexpr size_t ws_video_window_floor = 32 * 1024;
  /// 還不知道來回時間時用的大小：先給寬一點，來回時間長的線路開場才不會卡住
  inline constexpr size_t ws_video_window_unknown = 256 * 1024;
  inline constexpr size_t ws_video_window_max = 1024 * 1024;

  /**
   * @brief WebSocket（同一條 TCP）上系統送出緩衝可以放多少影像位元組。
   *
   * 聲音與輸入回應是同一條 TCP 上後寫進去的，前面塞滿影像就得等它們送完（Windows 的送出緩衝 256 KB，5 Mbps 時聲音要排過 0.4 秒）。
   * 取兩個來回的量：太小會讓來回時間長的線路送不滿。
   * @param kbps 現在的影像碼率（不含聲音與修復資料），<=0 時回 ws_video_window_unknown
   * @param min_rtt_ms 這一場量到最小的來回時間；0＝還不知道。要用最小值：塞住時量到的來回時間含排隊，
   *                   拿它來算，緩衝會越放越大、排隊跟著越長
   */
  size_t ws_video_window_bytes(int kbps, int min_rtt_ms);

  /**
   * @brief WSS 的丟幀閘門：在途超過 400 ms 就丟後面的影像，直到下一個關鍵幀。
   *
   * TCP 上丟一幀不會省下已經排進去的資料，所以只能從「還沒送的」開始丟；丟過之後的差分幀解不出來，一定要等關鍵幀。
   */
  class ws_video_gate_t {
  public:
    static constexpr int64_t limit_ms = 400;
    static constexpr int64_t resume_ms = 200;  ///< 降到這裡才要關鍵幀，不然新的關鍵幀又排在塞住的隊伍後面
    static constexpr uint64_t idr_interval_ms = 1000;

    struct verdict_t {
      bool send {};
      bool request_idr {};
    };

    /// backlog_ms＝本機佇列裡最舊一筆的年紀與回報算出的排隊延遲取大的那個
    verdict_t on_frame(uint64_t now, bool key, int64_t backlog_ms);
    void require_key();
    /// 換到已經從關鍵幀開始送的那條路：接著送，不用再等一個
    void open();

    bool dropping() const {
      return waiting_key;
    }

  private:
    bool waiting_key {true};  ///< 一開始就要從關鍵幀起
    bool congested {false};
    std::optional<uint64_t> last_idr;
  };
}  // namespace gw
