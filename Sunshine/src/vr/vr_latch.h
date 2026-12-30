/**
 * @file src/vr/vr_latch.h
 * @brief VipleStream 2.0 §VR（M4a R3）：LATCH 相位回授的頻率鎖控制器（純函式，可單元測試）。
 *
 * client 每 100 ms 送一則 0x5507/08 LATCH（`slackUs`：串流幀比 XR latch 早到多少，正值＝早到）。
 * slack 太大代表幀在 client 端白等（多了延遲），太小或負值代表幀常趕不上 latch（會重用舊幀）。
 * 控制器把 slack 拉向目標值：slack 偏大就讓 server 的虛擬 vsync 稍微放慢（ppm > 0，週期變長，
 * 之後的幀漸漸晚到），偏小就加快。比例項的 ppm 夾在 ±VR_LATCH_PPM_MAX，輸出總和（含積分）夾在
 * ±VR_LATCH_PPM_TOTAL_MAX，由 server 換成 pacing.period_q32 交給 driver；driver 端對週期本身不再
 * slew，所以上限只由這裡保證。
 *
 * 這是頻率回授：兩台機器的時鐘差（通常數十 ppm）由積分項吸收，比例項處理相位誤差。
 *
 * §VR-LATCH-V2（2026-10-05，Frame 實測）：client 量到的 slack 其實是「取模一個週期」的相位——晚到 δ 的幀
 * 會被下一個 latch 接走，量成 T−δ，不會是負值。legacy 把它當線性量（夾在 ±T、對 slack 做 EMA、輸出飽和時
 * 照樣積分），結果 ppm 長時間頂在 +200、每 35～60 s 整格滑移一次（每次 MTP 與姿態落後跳一個週期），
 * 鎖住時 T/4 的目標餘裕也讓約每秒一張幀趕不上。v2：誤差在上側折返（e ≥ T/2 時減 T，負值夾在 −T/2，
 * 協定「負值＝晚到」的語意不變）、EMA 作用在誤差上、離群值與重複 frameId 丟棄、更新率改變時重來、
 * 條件式 anti-windup、目標改成週期的 40%（25～50% 可設，2026-12-20 起改 55%、25～65%，見下）、增益提高（阻尼比約 0.4→0.67）。
 *
 * §VR-LATCH-V2 的相位估計改成環狀中位數（2026-12-20，真頭盔 144 Hz 半速補幀 7 場）：上面「每一筆各自折返再做 EMA」，樣本落在 latch
 * 邊緣兩側時平均值沒有意義——約兩成影像剛好錯過 latch，量成 T−δ、被當成「早到約 3 ms」，和主群的「晚到」抵銷，平均值剛好等於目標，
 * 控制器停在假的平衡點，每 10 秒錯過約 100 張。v2 改成最近 kMedianN 筆相位（取模 0～T）的環狀中位數、到目標的最短路徑（±T/2）、
 * 再過方向鎖存；同樣條件晚到的比例從約 20% 降到 6～10%，MTP p95 少 2～4 ms。沒有折返點之後目標不再受 50% 的限制，
 * 預設改 55%（25～65%；2026-12-21 同場切換 50 對 55：四場裡三場 55 晚到較少，延遲多不到 1 ms）。積分條件、開場的一次對準、補緩衝、過場重置、suspect、更新率確認都沒動；slackEma＝目標＋這個誤差。
 *
 * 2026-12-30：legacy 與 v3 已刪，只剩 v2（12-30 真頭盔 144 Hz 同場交替比較：v3 與 v2 打平，平均誤差
 * 280／331 µs、都沒有重複顯示，v3 多跳格）。建構子預設就是 v2 的行為，不呼叫 configure() 也一樣；
 * 目標百分比由 configure() 的 target_pct 給（25～65%）。開場的一次對準（§VR-LATCH-V2-ACQ）與補緩衝
 * （§VR-BUFFER-REFILL）原本就共用 v3 的定時 burst，刪掉 v3 之後這兩條路徑不變。
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace vr::latch {

  constexpr int32_t VR_LATCH_PPM_MAX = 200;
  /// 輸出（積分＋比例）的上限。±200 只夾比例項：以前夾的是兩者的和，積分已經用掉 120 ppm 時
  /// （時鐘差大、或追抖動追出來的），同一個方向只剩 80 ppm 能追相位。＝200＋積分上限 150。單元測試：時鐘差 130 ppm、
  /// 平移 2.5 ms 時追回來的時間 25.7 秒 → 18 秒以內
  constexpr int32_t VR_LATCH_PPM_TOTAL_MAX = 350;

  // result_t::step_why 的值（0＝這一筆沒有 burst）
  constexpr uint8_t kStepAcq = 1;  ///< §VR-LATCH-V2-ACQ：開場誤差超過進入門檻，一次對準
  constexpr uint8_t kStepRefill = 4;  ///< §VR-BUFFER-REFILL：client 的緩衝一直空著，相位提前一整個串流週期（host 多送一張）

  inline const char *step_why_name(uint8_t why) {
    switch (why) {
      case kStepAcq:
        return "acq";
      case kStepRefill:
        return "refill";
    }
    return "none";
  }

  /// configure() 的選配項（reset() 保留）；開場的一次對準只在開場作用（見 vr_latch.cpp）
  struct options_t {
    bool acquire = false;  ///< vr_latch_acquire：誤差大時用定時 burst 把相位一次移到位
    bool refill = false;  ///< §VR-BUFFER-REFILL：vr_buffer_refill。request_refill() 才會被接受
    int step_ppm = 4000;  ///< vr_latch_acquire_ppm：burst 相對基準的週期修正量（夾在 kStepPpmMin～kStepPpmMax）
  };

  /// §VR-LATCH-ONTIME（2026-12-20）：這一則 LATCH 量的那張影像，相位能不能代表 host 的虛擬 vsync（判定在 vr_host_phase.h）
  enum class sample_e : uint8_t {
    unknown,  ///< 沒有資料（SteamVR 的場次、舊 runtime）：照原本的做法
    clean,  ///< 影像從格線上開始
    suspect,  ///< 遊戲沒趕上格線：相位是任意的，不進比例項、積分與一次對準
  };

  inline const char *sample_name(sample_e s) {
    return s == sample_e::clean ? "ontime" : s == sample_e::suspect ? "late" : "unknown";
  }

  struct result_t {
    bool update = false;  ///< 要不要更新 pacing（ppm 變化夠大、或距上次送出 ≥ 1 s）
    int32_t ppm = 0;  ///< 建議的週期修正（正值＝週期變長）
    double slack_ema_us = 0;  ///< 目標＋誤差（誤差＝環狀中位數到目標的最短路徑，不再是 EMA）
    double target_us = 0;  ///< 目前的目標 slack
    double err_us = 0;  ///< 平滑後的誤差（正值＝幀太早到；環狀中位數到目標的最短路徑）
    double integral_ppm = 0;  ///< 積分項（ppm）
    uint64_t slips = 0;  ///< 相位滑移次數（相鄰兩筆新量測跳超過 kSlipPeriods 個週期）
    uint64_t dropped = 0;  ///< 丟掉的樣本（重複 frameId、離群值）

    // 定時 burst：burst_us > 0 時，呼叫端先寫 burst_ppm、burst_us 之後改回 ppm（＝基準）；center_us 只在開場對準的 burst 有值
    int32_t burst_ppm = 0;
    uint32_t burst_us = 0;
    uint8_t step_why = 0;  ///< kStep*
    double step_err_us = 0;  ///< 決定這一步時的誤差（最短路徑）
    double center_us = 0;  ///< 這一步之前的相位估計（環狀中位數，0～T；只有開場對準的 burst 填）

    uint32_t refills = 0;  ///< §VR-BUFFER-REFILL：累計的補緩衝次數（step_why＝kStepRefill 的 burst）
    /// §VR-LATCH-V2-ACQ：這一筆把開場的一次對準關掉了（每個開場最多一次；acq_open_s＝開場到關掉幾秒）
    bool acq_closed = false;
    bool acq_noisy = false;  ///< acq_closed 的原因是 kAcqMaxReversals（到達抖動），不是穩定下來
    double acq_open_s = 0;
    uint64_t suspects = 0;  ///< §VR-LATCH-ONTIME：累計沒有採用的 LATCH（影像沒趕上格線）
    sample_e sample = sample_e::unknown;  ///< 最近一則 LATCH 的判定
    uint64_t coh_frozen = 0;  ///< 累計因相位一致性不足（integral_trusted() 為 false 且未飽和）而擋下積分的筆數
    uint64_t period_jumps = 0;  ///< 累計因未確認的顯示週期跳動而被忽略的筆數
    bool intro_reset = false;  ///< 連續 ≥ 2 s 的 unknown 過場首度轉為 clean／suspect 而重置（僅 v2）
    double intro_reset_prev_integ = 0;  ///< 過場重置前的 integral_（ppm）
    bool period_reset = false;  ///< 這一筆確認換更新率並重置
    uint32_t period_reset_old_ns = 0;  ///< 換更新率前的顯示週期（ns）
    uint32_t period_reset_new_ns = 0;  ///< 換更新率後的新顯示週期（ns）
    double period_reset_prev_integ = 0;  ///< 換更新率重置前的 integral_（ppm）
  };

  /// circ_median() 的結果
  struct circ_stat_t {
    double center_us = 0;  ///< 環狀中位數（0～period）
    double mad_us = 0;  ///< 各樣本到中位數的環狀距離的中位數（分散程度）
  };

  /**
   * @brief 取模一個週期的相位樣本的環狀中位數。
   *
   * 參考點取「到其他樣本的環狀距離總和最小」的那一筆，其餘樣本換成相對它的最短路徑偏移（±period/2）再取中位數。
   * 樣本落在 0／period 邊緣兩側、或混進一兩筆晚到被下一個 latch 接走的樣本，結果都不會被拉走。n == 0 回 {0, 0}。
   */
  circ_stat_t circ_median(const double *xs, std::size_t n, double period_us);

  class controller_t {
  public:
    /**
     * @brief session 開始時設定（config：vr_latch_target_pct）。不呼叫＝用預設目標 55%（建構預設就是 v2 行為）。
     * @param host_period_ns 協商的 host 虛擬 vsync 週期（0＝不知道）；模數取它與顯示週期的較小值
     */
    void configure(int target_pct, uint32_t host_period_ns, const options_t &options = {});

    /// §VR-RATE-AUTO：串流中途改了「每幾張送一張」。補一張（refill）用的串流週期跟著變；
    /// 相位的模數不變（送出的幀仍落在 host 虛擬 vsync 上）。frameId 的去重紀錄清掉重收
    void set_stream_div(int div);

    /**
     * @brief 處理一則 LATCH。
     * @param slack_us LATCH.slackUs
     * @param display_period_ns LATCH.displayPeriodNs（0 或不合理時沿用上次，預設 11.1 ms）
     * @param now_ns 單調時鐘（ns）
     * @param frame_id LATCH.frameId（v2：與上一筆相同＝client 沒有新幀、重送舊值，不當新量測）
     * @param sample §VR-LATCH-ONTIME：unknown 時和沒有這個參數完全相同。suspect 的樣本不採用：
     *        短暫的（kSuspectHoldNs 內）維持現在的輸出；更久就只留積分（on_hold）——遊戲每一格都趕不上時修週期移不動影像，
     *        能保住的是學到的時鐘差，趕回來之後相位才不會跑掉。趕不上滿 kSuspectReopenNs 之後，開場的一次對準重新開放
     *        （場景變了，host 的管線長度多半也變了）。
     */
    result_t on_latch(int32_t slack_us, uint32_t display_period_ns, int64_t now_ns, uint32_t frame_id = 0, sample_e sample = sample_e::unknown);

    /**
     * @brief 沒有新 LATCH 時定期呼叫（例如 control 迴圈的 1 s tick）：超過 2 s 沒有 LATCH 就讓 ppm 衰減回 0，
     *        避免 client 暫停送 LATCH（XR 失焦、斷線）時 server 一直維持舊的修正。
     */
    result_t on_idle(int64_t now_ns);

    /**
     * @brief §VR-FENCE-LATE：收到一則 LATCH，但這一筆不能當相位量測（host 的擷取端回報過載：遊戲把 GPU 壓滿，
     *        影像晚到是因為 GPU 排隊，不是節拍）。呼叫端在那段期間以它取代 on_latch()。
     *
     * 光是「不呼叫 on_latch」不夠：on_idle() 會把它當成 LATCH 停了——停 2 s 就每秒把輸出與積分減半
     * （過載可以持續整場）。這裡把「最近一則 LATCH」的時刻與 frameId 照常記下（過載期間量的那一張被
     * client 重送時仍然當重複丟掉；恢復後第一筆樣本的積分 dt 是距上一則 LATCH 多久，不會被算成整段暫停），
     * 其餘：**輸出只留積分（學到的時鐘差），比例項拿掉，積分不動**。
     *   - 比例項不留的理由：過載旗標設起來之前已經有幾筆過載的樣本進了控制器，本控制器的增益下 3 筆就把輸出推到上限、
     *     積分只動 2 ppm 上下。把那個輸出原樣凍結，相位會以最多 200 ppm（每秒 0.2 ms）一路漂到過載結束，
     *     恢復時要從任意的相位重新鎖；只留積分的話虛擬 vsync 照學到的時鐘差走，相位留在原地附近。
     *   - 誤差的平滑值作廢，恢復後從第一筆新樣本重新開始。
     * 和平常一樣約每秒寫一次 pacing（例行重送）。
     * 顯示週期不在這裡更新。過載期間換了更新率：恢復後第一則 on_latch 照常偵測到並重來；平滑值本來就已經作廢，
     * 積分（時鐘差，和更新率無關）留著。
     * @param frame_id LATCH.frameId
     */
    result_t on_hold(int64_t now_ns, uint32_t frame_id = 0);

    int32_t last_sent_ppm() const {
      return sent_ppm_;
    }

    uint64_t latch_count() const {
      return count_;
    }

    void reset();

    // 參數（公開給單元測試）
    static constexpr double kIntegralMax = 150.0;  ///< 積分項上限（ppm）
    static constexpr int32_t kMinDelta = 2;  ///< ppm 變化 ≥ 這個值才更新
    static constexpr int64_t kRefreshNs = 1'000'000'000;  ///< 即使沒變化也每 1 s 更新一次
    static constexpr int64_t kStaleNs = 2'000'000'000;  ///< 超過這麼久沒 LATCH 就衰減

    // §VR-LATCH-ONTIME 參數
    static constexpr int64_t kSuspectHoldNs = 500'000'000;  ///< 連續這麼久沒有可用的樣本：比例項拿掉
    static constexpr int64_t kSuspectReopenNs = 10'000'000'000;  ///< 這麼久沒有可用的樣本：恢復後重新開放一次對準
    static constexpr int64_t kUnknownIntroNs = 2'000'000'000;  ///< 連續 unknown 滿這麼久後第一次變 clean／suspect 就重置
    static constexpr int kPeriodChangeConfirm = 5;  ///< 顯示週期偏離 > 2% 且彼此差 ≤ 2% 連續這麼多筆（不含重複 frameId）才確認換更新率
    /// 樣本的相位一致性（同 log 的 lockR，這裡看最近 kCohN 筆）低於這個值時積分不動：相位散得很開時，誤差的平均值反映的是
    /// 頭盔端的忙碌期把到達時刻往哪邊推，不是時鐘差。時鐘差 130 ppm 在 2 秒裡只移 0.26 ms，一致性仍接近 1，不會被擋。
    /// 只在有 host 判定的場次作用（sample_e::clean）
    static constexpr double kCohMin = 0.7;
    static constexpr std::size_t kCohN = 20;

    // §VR-LATCH-V2 參數
    static constexpr double kKpV2 = 0.12;  ///< ppm／µs
    static constexpr double kKiV2 = 0.008;  ///< ppm／(µs·s)
    static constexpr double kOutlierPeriods = 1.5;  ///< |slack| 超過 1.5 個週期的樣本丟掉
    static constexpr double kSlipPeriods = 0.6;  ///< 相鄰兩筆新量測跳超過 0.6 個週期＝一次相位滑移
    static constexpr double kPeriodChange = 0.02;  ///< 顯示週期變化超過 2%（換更新率）就重來
    static constexpr int kTargetPctMin = 25;
    /// 2026-12-20：改用環狀中位數之後沒有折返點的限制，上限放寬到 65（25～65）；預設 40 → 55
    static constexpr int kTargetPctMax = 65;
    static constexpr int kTargetPctDefault = 55;

    // 相位估計與開場對準參數（增益沿用 kKpV2／kKiV2；目標上限同 kTargetPctMax）
    static constexpr std::size_t kMedianN = 7;  ///< 追蹤時取最近幾筆的環狀中位數
    static constexpr std::size_t kAcqN = 5;  ///< 開場對準先收幾筆才算出相位
    static constexpr std::size_t kBufMax = 16;  ///< 最多留幾筆樣本
    static constexpr double kDirLatchFrac = 0.35;  ///< |誤差| 超過這個比例的週期：鎖住方向（靠近反相點時不來回翻）
    static constexpr double kDirReleaseFrac = 0.15;  ///< |誤差| 回到這個比例內：放開方向

    // 開場一次對準的定時 burst（options_t::acquire）
    static constexpr int kStepPpmMin = 1000;
    static constexpr int kStepPpmMax = 5000;
    static constexpr double kStepEnterFrac = 0.15;  ///< 進入門檻：|誤差| 超過這個比例的週期才步進（120 Hz＝1250 µs）
    static constexpr int64_t kStepMaxUs = 1'500'000;  ///< 單次 burst 最長多久
    static constexpr int64_t kSettleNs = 250'000'000;  ///< burst 結束後再等多久才取樣本（管線裡還有舊節拍的幀）
    static constexpr int64_t kStepGapNs = 1'500'000'000;  ///< 距上一次 burst 結束至少這麼久才能再步進
    static constexpr std::size_t kStepsPerMin = 8;  ///< 任何 60 s 內最多幾步
    static constexpr int64_t kStepWindowNs = 60'000'000'000;
    static constexpr double kMadMaxFrac = 1.0 / 6.0;  ///< 樣本的分散程度（MAD）超過這個比例的週期：相位還不可信，再量

    /// 模數（µs）：host 虛擬 vsync 週期與顯示週期的較小值
    double modulus_us() const;

    /// 目標 slack（µs）：模數 × 目標百分比
    double target_v2_us() const;

    /**
     * @brief §VR-BUFFER-REFILL（2026-10-29）：client 的 §VR-BUFFER 一直空著（顯示的幾乎都是最新那張）。且
     *        options_t::refill 時排定一次補緩衝：下一則新幀的 LATCH 回傳一次 burst（step_why＝kStepRefill），把 host 的相位
     *        提前一整個串流週期——host 多送一張、client 在同一個 latch 收到兩張，緩衝補回一張（不重複也不跳張）。
     *        burst 期間與之後 kRefillSettleNs 不取樣本、不寫 pacing（盲區）；誤差的平滑值與積分照舊（提前一整格之後，
     *        取模一個週期的相位不變）。
     *
     * 緩衝會空，是因為延遲往上跳一階時它把那一下吸收掉了（設計如此）；要補回來得 host 多送一張，而 v2 只看最新那張的
     * slack、看不到緩衝的深度，不靠這個就只有延遲碰巧往下跳時才會補回來（2026-10-29 頭盔 7 場有 5 場整段空著）。
     * @return 有沒有排進去（沒開、還沒收到過樣本、已經排了、或盲區內：false）
     */
    bool request_refill(int64_t now_ns);

    // §VR-BUFFER-REFILL 參數
    static constexpr int kRefillPpm = 4500;  ///< burst 相對基準的週期修正量；基準在 ±200 以內，加起來不超過 bridge 的 ±5000
    /// bridge 的 burst 上限（2 s）。4500 ppm 下 144 Hz 一整格 1.54 s、120 Hz 1.85 s；90 Hz 要 2.47 s，夾住之後移 9 ms，
    /// 仍超過「串流週期 − 目標 slack」（6.7 ms），跨得過 latch，剩下的交給 PI
    static constexpr int64_t kRefillMaxUs = 2'000'000;
    static constexpr int64_t kRefillSettleNs = 500'000'000;  ///< burst 結束後再等多久才取樣本（管線裡還有舊節拍的幀）

  private:
    result_t decide(int64_t now_ns, int32_t ppm);
    result_t on_latch_v2(int32_t slack_us, int64_t now_ns, uint32_t frame_id);
    result_t on_suspect(int64_t now_ns, uint32_t frame_id);  ///< §VR-LATCH-ONTIME
    void end_suspect(int64_t now_ns);  ///< 又有可用的樣本了
    bool integral_trusted(double err_us, double period_us);  ///< 記下這一筆誤差；回傳積分可不可以跟著它動
    void reopen_acquire();  ///< 開場的一次對準重新開放（v2）
    void fill_observability(result_t &r) const;
    void count_slip(double slack_us, double period_us);

    result_t hold() const;  ///< 不更新：ppm＝最後送出的值
    bool can_step(int64_t now_ns) const;
    int64_t stream_period_ns() const;  ///< 串流的幀週期：協商的 host 虛擬 vsync 週期（半速串流時是顯示週期的兩倍），不知道就用顯示週期
    void push_phase(double phase_us);  ///< 把一筆相位樣本（0～T）放進 buf_
    circ_stat_t phase_center(std::size_t last_n) const;  ///< 最近 last_n 筆樣本的環狀中位數
    /// 最近 last_n 筆樣本相對 center_us 的最短路徑偏移，最大減最小（µs）；v2 開場對準判斷「分散不大」用
    double phase_spread_us(std::size_t last_n, double center_us, double period_us) const;
    /// 清掉相位樣本與方向鎖存。所有把 have_ema_ 設成 false 的地方都要一起呼叫：移動過相位或隔了很久的舊樣本不可以和新的一起取中位數
    void clear_phase_samples();

    /// 追蹤誤差：最近 kMedianN 筆的環狀中位數、到目標的最短路徑（raw_us）、再過方向鎖存（err_us，會更新 dir_）
    struct track_t {
      double center_us = 0;
      double raw_us = 0;  ///< 方向鎖存之前的誤差
      double err_us = 0;
    };

    track_t track_error(double target_us, double period_us);

    // 設定（reset() 保留）
    int target_pct_ = kTargetPctDefault;
    uint32_t host_period_ns_ = 0;
    options_t options_ {};
    int stream_div_ = 1;  ///< §VR-RATE-AUTO：host 每幾張送一張（串流週期＝host 週期 × 這個值）

    bool have_ema_ = false;
    double ema_ = 0;  ///< 誤差（環狀中位數到目標的最短路徑，方向鎖存之後）
    double integral_ = 0;
    uint32_t period_ns_ = 11'111'111;
    int64_t last_latch_ns_ = 0;
    int64_t last_sent_ns_ = 0;
    int32_t sent_ppm_ = 0;
    bool sent_once_ = false;
    uint64_t count_ = 0;

    bool have_prev_slack_ = false;
    double prev_slack_us_ = 0;
    uint64_t slips_ = 0;
    uint64_t dropped_ = 0;
    uint64_t suspects_ = 0;  ///< §VR-LATCH-ONTIME
    uint64_t coh_frozen_ = 0;
    uint64_t period_jumps_ = 0;
    bool have_period_ = false;  ///< 是否已收到過合法 display_period_ns
    uint32_t pending_period_min_ns_ = 0;
    uint32_t pending_period_max_ns_ = 0;
    int pending_period_n_ = 0;
    bool have_unknown_since_ = false;
    int64_t unknown_since_ns_ = 0;
    int64_t suspect_since_ns_ = 0;  ///< 上一筆可用的樣本之後，第一筆不可用的時刻（0＝最近一筆可用）
    sample_e sample_ = sample_e::unknown;
    std::array<std::array<float, 2>, kCohN> coh_ {};  ///< 環狀：最近幾筆誤差的單位向量
    std::size_t coh_n_ = 0;
    std::size_t coh_head_ = 0;
    bool have_frame_ = false;
    uint32_t last_frame_id_ = 0;

    std::array<double, kBufMax> buf_ {};  ///< 環狀：最近的相位樣本（slack 取模到 0～T）
    std::size_t buf_n_ = 0;
    std::size_t buf_head_ = 0;
    int dir_ = 0;  ///< 方向鎖存：0＝沒鎖，±1＝誤差維持這個符號

    // 開場對準的步數上限（can_step 用；refill 不算在內）
    uint32_t steps_ = 0;
    std::array<int64_t, kStepsPerMin> step_times_ {};  ///< 環狀：最近幾次步進的時刻（60 s 內的步數上限）

    // §VR-LATCH-V2-ACQ（options_t::acquire）：buf_ 最近 kAcqN 筆的環狀中位數（分散不大時）超過進入門檻，就用定時
    // burst 一次移到位。盲區共用 refill_blind_until_ns_；步數上限用 can_step()
    result_t start_acquire_v2(double err_us, int64_t now_ns);
    int64_t acq_no_until_ns_ = 0;  ///< 上一次 burst 的盲區結束後再隔 kStepGapNs 才能再步進
    // 只在開場作用（2026-10-31 配戴：穩態也一直觸發，144 Hz 的正常抖動被當成偏離）：開場滿 kAcqMinOpenNs、
    // 而且平滑誤差連續 kAcqSettledNs 都在進入門檻內，就關掉，直到換更新率（新的開場）
    static constexpr int64_t kAcqMinOpenNs = 30'000'000'000;
    static constexpr int64_t kAcqSettledNs = 10'000'000'000;
    /// 開場滿 kAcqMinOpenNs 之後，一次對準的方向又反過來這麼多次＝在追到達時間的抖動，不是還沒收斂：關掉、交給 PI。
    /// 沒有這一條時，抖動大的連線永遠等不到「穩定」，整場每幾秒被自己移動 1～3 ms（2026-12-20 Linux 主機走家用 Wi-Fi）
    static constexpr int kAcqMaxReversals = 3;
    int64_t acq_open_ns_ = 0;  ///< 這個開場第一筆樣本的時刻（0＝還沒開始）
    int64_t acq_ok_since_ns_ = 0;  ///< 平滑誤差回到門檻內的時刻（0＝目前不在門檻內）
    bool acq_done_ = false;  ///< 這個開場的一次對準已經關掉
    int acq_last_sgn_ = 0;  ///< 上一次對準的方向（0＝還沒有）
    int acq_reversals_ = 0;  ///< 開場滿 kAcqMinOpenNs 之後方向反過來的次數

    // §VR-BUFFER-REFILL
    result_t start_refill(int64_t now_ns);
    bool refill_pending_ = false;  ///< 排定了，等下一則新幀的 LATCH 發出
    int64_t refill_blind_until_ns_ = 0;  ///< 盲區：在這之前不取樣本、不寫 pacing
    uint32_t refills_ = 0;
  };

  /**
   * @brief §VR-BUFFER-REFILL：從 client 每秒一則的 CLIENT_TIMING（緩衝的累計挑選結果）判斷緩衝是不是一直空著。
   *        純邏輯，可單元測試；呼叫端（session_state_t）在 on_report() 回傳 true 時去問控制器，被接受了再呼叫 on_requested()。
   *
   * 判斷用相鄰兩則的差（這一秒）：顯示的新幀少於 kMinShown（影像停住、暖機、沒開緩衝＝兩個都是 0）不判；至少一半是
   * 「最新的前一張」＝緩衝在（退避回到最短）；九成以上是「最新那張」＝空著，連續 kEmptyRun 秒就該補；介於兩者之間是在
   * 吸收抖動，不算。補過之後 kBackoffMinNs 內不再補，沒補回來就每次加倍，最長 kBackoffMaxNs；緩衝回來過一次，退避就回到
   * 最短（已經排到更後面的下一次也拉回「上一次補之後 kBackoffMinNs」）。
   */
  class refill_watch_t {
  public:
    /// 一則 CLIENT_TIMING 的兩個累計值。回傳 true＝該補了
    bool on_report(uint32_t lag1_total, uint32_t lag0_total, int64_t now_ns);

    /// 控制器接受了這次補緩衝
    void on_requested(int64_t now_ns);

    uint32_t requests() const {
      return requests_;
    }

    uint32_t last_lag1() const {
      return d1_;
    }

    uint32_t last_lag0() const {
      return d0_;
    }

    static constexpr uint32_t kMinShown = 30;
    static constexpr int kEmptyRun = 2;
    static constexpr int64_t kBackoffMinNs = 5'000'000'000;
    static constexpr int64_t kBackoffMaxNs = 60'000'000'000;

  private:
    bool have_ = false;
    uint32_t lag1_ = 0;  ///< 上一則的累計值
    uint32_t lag0_ = 0;
    uint32_t d1_ = 0;  ///< 最近一秒的差
    uint32_t d0_ = 0;
    int empty_run_ = 0;
    int64_t next_ok_ns_ = 0;
    int64_t last_req_ns_ = 0;
    int64_t backoff_ns_ = kBackoffMinNs;
    uint32_t requests_ = 0;
  };

}  // namespace vr::latch
