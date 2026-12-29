/**
 * @file src/view_phase_policy.h
 * @brief §VIEW-PHASE：觀看端回報「畫面到垂直同步的等待」之後，主機擷取節拍要往後（或往前）微調多少的純邏輯。
 *
 * 為什麼需要：觀看端螢幕 60 Hz、串流 60 張時，解完一張後平均還要等約 9.9 ms 才到垂直同步；
 * 主機與螢幕的時脈不同，這個等待會慢慢漂。觀看端每約 1 秒回報等待的 p05／p50，主機就把擷取
 * 時間一點一點往後移，讓畫面剛好在垂直同步前一點點到（p05 留約 2.5 ms 餘裕，抖動才不會
 * 把它推過垂直同步、晚一整格才顯示）。
 *
 * §VIEW-PHASE 第二輪：只在主機螢幕更新率 ≥ 串流張數的 1.8 倍時才調（host_ratio_allows）——
 * 兩率相同時晚擷取只是讓同一張內容在主機多等，總延遲不變，還會關掉有用的 capture_phase_lock。
 * 控制器不再輸出「離 0 的絕對微調」，只輸出「這一張把節拍原點移多少」（±100 µs 內）；
 * 累計偏移不設上下限、沒有半格繞回，停用時就停在現在的相位。
 *
 * 純邏輯、無相依，單元測試直接 include（tests/unit/test_view_phase_policy.cpp）。
 * 執行緒：on_report() 在編碼執行緒呼叫、advance_frame() 在擷取執行緒呼叫，呼叫端自己上鎖
 * （platform/common.h 的 display_t 包了一層）。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace view_phase {
  /// client→server 控制訊息型別。0x5510～0x5514 已用（見 stream.cpp），0x5515 是這一則。
  constexpr std::uint16_t kPtype = 0x5515;

  constexpr std::uint8_t kWireVersion = 1;
  /// 固定長度。版面：version u8、state u8、保留 u16、序號 u32、等待 p05 u32（µs）、
  /// 等待 p50 u32（µs）、螢幕週期 u32（µs）、串流幀率 ×100 u32、樣本數 u16、保留 u16，全部小端。
  constexpr std::size_t kWireSize = 28;

  constexpr std::uint8_t kStateDisabled = 0;  ///< 觀看端條件不成立，只送一次就停
  constexpr std::uint8_t kStateEnabled = 1;   ///< 觀看端正在回報等待

  /// p05 等待的目標：離垂直同步 2.5 ms，留給抖動（解碼與網路的到達抖動）才不會錯過那一格。
  constexpr std::int64_t kTargetWaitUs = 2500;
  /// 每張最多把節拍原點移多少（控制器只輸出這個 delta，不輸出絕對微調）：
  /// 60 fps 時每秒最多 6 ms，任何一張的週期都不會忽長忽短。
  constexpr std::int64_t kMaxStepUsPerFrame = 100;
  /// 回報延遲約 1～2 秒（觀看端彙總 1 秒、網路再送一段），控制器用小增益積分追，
  /// 不依賴「現在的相位」，才不會過度修正來回振盪。
  constexpr double kGainPerReport = 0.20;
  /// 死區：誤差在這麼小以內就不動（p05 本身有採樣噪聲，不追噪聲）。
  constexpr std::int64_t kDeadbandUs = 250;
  /// 一則回報最多把「還沒移完的量」加多少，避免起始相位差太大時第一步就衝過頭。
  constexpr std::int64_t kMaxStepPerReportUs = 2500;
  /// 超過這麼久沒收到回報就停住（停在目前相位，不收回 0）。
  constexpr std::int64_t kStaleMs = 5000;
  /// 樣本少於這麼多就不積分（靜態桌面）：維持相位不動，也不算抖動、不停用。
  constexpr std::uint16_t kMinSamplesToTrack = 10;

  // 解析範圍（與觀看端 common-c 的 ViewPhase.h 對齊；超出就整則丟棄，串流行為不變）
  constexpr std::uint32_t kMinPeriodUs = 1000;    ///< 螢幕最快 1000 Hz
  constexpr std::uint32_t kMaxPeriodUs = 100000;  ///< 螢幕最慢 10 Hz
  constexpr std::uint32_t kMinFpsX100 = 1000;     ///< 串流最慢 10 fps
  constexpr std::uint32_t kMaxFpsX100 = 100000;   ///< 串流最快 1000 fps
  constexpr std::uint32_t kMaxSamples = 4096;

  struct report_t {
    bool enabled = false;
    std::uint32_t seq = 0;              ///< 觀看端每送一則 +1（停用那則也算）
    std::uint32_t wait_p05_us = 0;      ///< 「可以顯示 → 實際顯示的垂直同步」等待的 p05
    std::uint32_t wait_p50_us = 0;      ///< 同上的 p50
    std::uint32_t screen_period_us = 0; ///< 觀看端螢幕週期
    std::uint32_t stream_fps_x100 = 0;  ///< 串流幀率 ×100
    std::uint16_t samples = 0;          ///< 這一則的統計用了幾張
  };

  inline void put_u16(std::uint8_t *p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
  }

  inline void put_u32(std::uint8_t *p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
  }

  inline std::uint16_t get_u16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
  }

  inline std::uint32_t get_u32(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
  }

  /// 編成線上格式（little-endian）。out 至少 kWireSize 位元組。
  inline void encode_report(const report_t &r, std::uint8_t *out) {
    out[0] = kWireVersion;
    out[1] = r.enabled ? kStateEnabled : kStateDisabled;
    put_u16(out + 2, 0);
    put_u32(out + 4, r.seq);
    put_u32(out + 8, r.wait_p05_us);
    put_u32(out + 12, r.wait_p50_us);
    put_u32(out + 16, r.screen_period_us);
    put_u32(out + 20, r.stream_fps_x100);
    put_u16(out + 24, r.samples);
    put_u16(out + 26, 0);
  }

  /**
   * @brief 解析一則線格式。成功填 out 回 true。
   * @details 長度不對、版本不對、狀態不對、數值超出範圍（週期／幀率／樣本數、p50 小於 p05、
   *          等待超過兩格）一律回 false，呼叫端丟掉就好，不可拿半套數字去調節拍。
   */
  inline bool parse_report(const std::uint8_t *data, std::size_t size, report_t &out) {
    if (data == nullptr || size != kWireSize) {
      return false;
    }
    if (data[0] != kWireVersion || data[1] > kStateEnabled) {
      return false;
    }
    report_t r;
    r.enabled = data[1] == kStateEnabled;
    r.seq = get_u32(data + 4);
    r.wait_p05_us = get_u32(data + 8);
    r.wait_p50_us = get_u32(data + 12);
    r.screen_period_us = get_u32(data + 16);
    r.stream_fps_x100 = get_u32(data + 20);
    r.samples = get_u16(data + 24);

    if (r.screen_period_us != 0 &&
        (r.screen_period_us < kMinPeriodUs || r.screen_period_us > kMaxPeriodUs)) {
      return false;
    }
    if (r.stream_fps_x100 != 0 &&
        (r.stream_fps_x100 < kMinFpsX100 || r.stream_fps_x100 > kMaxFpsX100)) {
      return false;
    }
    if (r.samples > kMaxSamples) {
      return false;
    }
    if (r.enabled) {
      // 啟用的回報一定要有週期、幀率與樣本，否則沒有東西可調。
      if (r.screen_period_us == 0 || r.stream_fps_x100 == 0 || r.samples == 0) {
        return false;
      }
      if (r.wait_p50_us < r.wait_p05_us) {
        return false;
      }
      // 等待可以超過一格（觀看端排隊的時候），但超過兩格多半是壞掉的數字，不是相位。
      if (static_cast<std::uint64_t>(r.wait_p50_us) > 2ull * r.screen_period_us) {
        return false;
      }
    }
    out = r;
    return true;
  }

  /// 把誤差繞回 [-period/2, period/2)：等待接近一整格＝剛好錯過垂直同步，
  /// 這時候要往前挪一點點（等於往後挪快一整格），走短邊才不會多等一格。
  inline std::int64_t wrap_half_us(std::int64_t err_us, std::int64_t period_us) {
    if (period_us <= 0) {
      return err_us;
    }
    std::int64_t r = err_us % period_us;
    if (r > period_us / 2) {
      r -= period_us;
    } else if (r < -(period_us / 2)) {
      r += period_us;
    }
    return r;
  }

  /// 目標等待：週期夠長時 2.5 ms；螢幕很快（240 Hz 一格才 4.17 ms）時改成四分之一格，
  /// 否則目標本身就超過半格，繞回的方向會跟直覺相反。
  inline std::int64_t target_wait_us(std::int64_t period_us) {
    return period_us >= 10000 ? kTargetWaitUs : period_us / 4;
  }

  /// 主機螢幕更新率至少是串流張數的 1.8 倍才調（整數運算，避免浮點邊界）。
  /// host_refresh_x100 與 stream_fps_x100 都是「×100」單位（Hz×100、fps×100）；
  /// 拿不到主機更新率（0）或串流幀率不合法時回 false。
  inline bool host_ratio_allows(std::uint32_t host_refresh_x100, std::uint32_t stream_fps_x100) {
    if (host_refresh_x100 == 0 || stream_fps_x100 == 0) {
      return false;
    }
    return static_cast<std::uint64_t>(host_refresh_x100) * 10 >= static_cast<std::uint64_t>(stream_fps_x100) * 18;
  }

  /// 重新定錨用：舊格子上離 now_us 最近的一點。格子是 origin_us + k×(1 秒×fps_den/fps_num)，用分數算，
  /// 原點很久沒換也不會累積捨入誤差。取最近而不是「下一個」：呼叫端從錨點再加一張才是下次取張，
  /// 錨點若落在未來，每次重新定錨都會多等最多一整張。參數不合法時回 now_us。
  inline std::int64_t nearest_grid_point_us(std::int64_t origin_us, std::uint32_t fps_num, std::uint32_t fps_den, std::int64_t now_us) {
    if (fps_num == 0 || fps_den == 0) {
      return now_us;
    }
    const double interval_us = 1e6 * fps_den / fps_num;
    const double k = std::round(static_cast<double>(now_us - origin_us) / interval_us);
    return origin_us + static_cast<std::int64_t>(std::llround(k * interval_us));
  }

  enum class inactive_e : int {
    none,                  ///< 正在追蹤（track）
    never_reported,        ///< 還沒收到任何回報
    disabled,              ///< 觀看端送了停用（條件不成立）
    stale,                 ///< 超過 kStaleMs 沒收到回報
    multi_viewer,          ///< 多人同時回報，不套用任何一邊
    host_refresh_unknown,  ///< 拿不到主機螢幕更新率
    host_refresh_low,      ///< 主機更新率不到串流張數的 1.8 倍
    param_changed,         ///< 換幀率或觀看端螢幕週期，下一則重新接
    insufficient_samples,  ///< 樣本不足，還沒接上（接上後樣本不足只是這一則不積分）
  };

  inline const char *inactive_name(inactive_e r) {
    switch (r) {
      case inactive_e::disabled:
        return "disabled";
      case inactive_e::stale:
        return "stale";
      case inactive_e::multi_viewer:
        return "multi_viewer";
      case inactive_e::host_refresh_unknown:
        return "host_refresh_unknown";
      case inactive_e::host_refresh_low:
        return "host_refresh_low";
      case inactive_e::param_changed:
        return "param_changed";
      case inactive_e::insufficient_samples:
        return "insufficient_samples";
      case inactive_e::never_reported:
        return "never_reported";
      default:
        return "none";
    }
  }

  enum class state_e : int {
    idle,   ///< 不調（值恆為 0，相位停在原地）
    track,  ///< 正在依回報調整
  };

  inline const char *state_name(state_e s) {
    switch (s) {
      case state_e::track:
        return "track";
      default:
        return "idle";
    }
  }

  /**
   * @brief 一個畫面來源的節拍原點控制狀態機。
   * @details 只輸出增量：advance_frame() 每張回傳「把節拍原點移多少」（−100～+100 µs），
   *          呼叫端直接把原點（Windows 的 frame_pacing_group_start、Linux 的 next_frame）
   *          往那個方向移。控制器內只剩「已決定但還沒移完的量」pending_us_；
   *          真正的累計偏移在呼叫端的原點上、不設上下限、沒有半格繞回——時脈差 50 ppm
   *          就是每張穩定移一點點（約 0.8 µs／張），累計量自然成長，永遠不會有「整圈
   *          轉回來」要走一整格的那幾秒。停用、停報、換參數、多人、主機更新率不夠時
   *          一律停住（pending 丟棄、不再移動），相位就停在現在的位置，不收回任何原點。
   *
   *          回報的等待反映的是過去 1 秒的平均、又在網路上拖了約 1.5 秒才到，用積分型
   *          小步進避免過度修正；誤差先繞回短邊（等待接近一整格＝剛錯過，方向才對）。
   *
   *          樣本不足（靜態桌面）或等待值散開時只跳過這一則、不積分：不算抖動、不停用，
   *          維持相位不動，避免反覆進出。只有適用的回報才把積分步加進 pending_us_。
   *
   *          多人同時看：兩個來源交替回報時誰都不接（idle、維持不移），只剩一個來源
   *          連續回報 5 秒才重新接。換幀率／換螢幕週期：pending 丟棄、idle，那一則不積分，
   *          下一則重新接。reset() 供換幀率（set_client_frame_rate）與擷取重開時呼叫。
   */
  class controller_t {
  public:
    /// 主機螢幕更新率（×100，0＝不知道）。由 display_t 在擷取執行緒每張餵進來；
    /// on_report() 用的是上一張的值（至多舊一張），advance_frame() 用的是這一張的。
    void set_host_refresh_x100(std::uint32_t v) {
      host_refresh_x100_ = v;
    }
    std::uint32_t host_refresh_x100() const {
      return host_refresh_x100_;
    }

    /// 乾淨重來：pending 丟棄、忘掉來源／序號／參數與存活時間，下一則重新接。
    /// 不動「已經移到哪」的相位（那在呼叫端的原點上）；ever_ 保留，讓 30 秒 log 繼續印。
    void reset() {
      state_ = state_e::idle;
      inactive_reason_ = inactive_e::never_reported;
      pending_us_ = 0;
      last_step_us_ = 0;
      multi_ = false;
      slewing_ = false;
      slew_start_ms_ = -1;
      slew_end_ms_ = -1;
      clear_acquisition();
      last_report_ms_ = -1;
      last_any_ms_ = -1;
      single_source_ = 0;
      single_since_ms_ = -1;
      wait_p05_us_ = 0;
      wait_p50_us_ = 0;
    }

    /// 收到一則（已通過 parse_report 的）回報。source_id 區分同時在看的人（場次身分）。
    /// now_ms 是單調毫秒鐘。回 true＝這則被採納（至少刷新了存活時間）。
    bool on_report(const report_t &r, std::uint64_t source_id, std::int64_t now_ms) {
      ever_ = true;
      if (r.enabled && r.samples == 0) {
        return false;
      }

      // 停用那則：只認得現在的來源；別人送停用不該弄掉另一個人的調整。
      // 相位停在原地（pending 丟棄），不收回 0。
      if (!r.enabled) {
        if (have_source_ && source_id != source_id_) {
          return false;
        }
        if (!seq_acceptable(r, source_id, now_ms)) {
          return false;
        }
        accept_seq(r);
        source_id_ = source_id;
        have_source_ = true;
        last_report_ms_ = now_ms;
        note_single(source_id, now_ms);
        enter_idle(inactive_e::disabled);
        return true;
      }

      // 多人同時看（已判定）：誰都不接，只看「同一個來源連續回報」累積了多久。
      // 判定多人後維持不移也不重新接，免得下一個回報的人又把調整打開、兩邊互鬥。
      if (multi_) {
        note_single(source_id, now_ms);
        last_any_ms_ = now_ms;
        if (now_ms - single_since_ms_ >= kStaleMs) {
          multi_ = false;
          clear_acquisition();
          return acquire(r, source_id, now_ms);
        }
        return true;
      }

      // 還沒接上：試著接（樣本與主機更新率的閘在 acquire 裡）；序號重送／倒退一樣擋，
      // 但觀看端重建（序號從頭來）且沉默超過 3 秒時 seq_acceptable 會放行。
      if (state_ == state_e::idle) {
        if (have_seq_ && have_source_ && source_id == source_id_ && !seq_acceptable(r, source_id, now_ms)) {
          return false;
        }
        return acquire(r, source_id, now_ms);
      }

      // 調整中來了別人的回報。
      if (have_source_ && source_id != source_id_) {
        if (now_ms - last_report_ms_ <= kStaleMs) {
          // 兩個人同時在看：不套用任何一邊的相位（兩邊要的相位不一樣，硬調只會互鬥）。
          multi_ = true;
          note_single(source_id, now_ms);
          last_any_ms_ = now_ms;
          enter_idle(inactive_e::multi_viewer);
          return true;
        }
        // 現在這個來源已經沉默超過 5 秒，乾淨交接：pending 丟棄、忘掉舊來源，下一則接新的。
        clear_acquisition();
        last_any_ms_ = now_ms;
        enter_idle(inactive_e::stale);
        return true;
      }

      if (!seq_acceptable(r, source_id, now_ms)) {
        return false;
      }

      // 換了幀率或螢幕週期：舊的積分作廢，pending 丟棄、idle；這一則的量測窗口多半還在
      // 舊參數下，不積分，下一則重新接。
      if (r.screen_period_us != period_us_ || r.stream_fps_x100 != fps_x100_) {
        accept_seq(r);
        last_report_ms_ = now_ms;
        last_any_ms_ = now_ms;
        wait_p05_us_ = r.wait_p05_us;
        wait_p50_us_ = r.wait_p50_us;
        enter_idle(inactive_e::param_changed);
        return true;
      }

      accept_seq(r);
      last_report_ms_ = now_ms;
      last_any_ms_ = now_ms;
      apply_tracking(r, now_ms);
      return true;
    }

    /// 擷取端每張呼叫一次，回傳「這一張要把節拍原點移多少」（µs，正＝往後移，
    /// 絕對值 ≤ kMaxStepUsPerFrame）。順便處理停報與主機更新率閘：條件不成立就停住，
    /// 不再移動（相位停在原地），之後的呼叫恆回 0。
    std::int64_t advance_frame(std::int64_t now_ms) {
      last_step_us_ = 0;
      if (state_ == state_e::track) {
        if (last_report_ms_ >= 0 && now_ms - last_report_ms_ > kStaleMs) {
          enter_idle(inactive_e::stale);
        } else if (!host_ratio_allows(host_refresh_x100_, fps_x100_)) {
          enter_idle(host_refresh_x100_ == 0 ? inactive_e::host_refresh_unknown : inactive_e::host_refresh_low);
        }
      }
      if (state_ != state_e::track) {
        return 0;
      }
      const std::int64_t step = std::clamp(pending_us_, -kMaxStepUsPerFrame, kMaxStepUsPerFrame);
      pending_us_ -= step;
      last_step_us_ = step;
      // 記下這段「還要移很多」的時間區間：它量到的等待窗口之後會被回報送回來，
      // 那幾則的 p05/p50 反映的是中途相位，apply_tracking 要跳過它們。
      if (pending_us_ > 500 || pending_us_ < -500) {
        if (!slewing_) {
          slew_start_ms_ = now_ms;
        }
        slew_end_ms_ = now_ms;
        slewing_ = true;
      } else {
        slewing_ = false;
      }
      return step;
    }

    state_e state() const {
      return state_;
    }
    inactive_e inactive_reason() const {
      return inactive_reason_;
    }
    bool ever_reported() const {
      return ever_;
    }
    /// 已決定但還沒移完的量（µs，正＝還要往後移這麼多；呼叫端每張最多移其中 100 µs）。
    std::int64_t pending_us() const {
      return pending_us_;
    }
    std::int64_t last_step_us() const {
      return last_step_us_;
    }
    std::uint32_t last_wait_p05_us() const {
      return wait_p05_us_;
    }
    std::uint32_t last_wait_p50_us() const {
      return wait_p50_us_;
    }

  private:
    static std::int64_t abs_us(std::int64_t v) {
      return v < 0 ? -v : v;
    }

    /// 停住：pending 丟棄、狀態 idle，相位停在呼叫端原點現在的位置（不收回任何原點）。
    /// 來源／序號／參數保留下來，讓停用與序號檢查還認得人；下一則進 acquire 時覆寫。
    void enter_idle(inactive_e reason) {
      state_ = state_e::idle;
      inactive_reason_ = reason;
      pending_us_ = 0;
      slewing_ = false;
      slew_start_ms_ = -1;
      slew_end_ms_ = -1;
    }

    /// 忘掉上一個來源的序號與參數，下一則重新接。
    void clear_acquisition() {
      have_source_ = false;
      have_seq_ = false;
      period_us_ = 0;
      fps_x100_ = 0;
    }

    void accept_seq(const report_t &r) {
      last_seq_ = r.seq;
      have_seq_ = true;
    }

    /// 同一來源：序號要往前；重複或倒退就丟（QUIC 副本、重送都靠這個擋）。
    /// 例外是觀看端重建（序號從頭來）且已經沉默一陣子，那時當新的一場接。
    bool seq_acceptable(const report_t &r, std::uint64_t source_id, std::int64_t now_ms) {
      if (!have_seq_ || !have_source_ || source_id != source_id_) {
        return true;
      }
      const auto diff = static_cast<std::int32_t>(r.seq - last_seq_);
      if (diff > 0) {
        return true;
      }
      return last_report_ms_ >= 0 && now_ms - last_report_ms_ > 3000;
    }

    /// 記「同一個來源連續回報」是從何時起算（多人判斷：只剩一個連續 5 秒才重新接）。
    void note_single(std::uint64_t source_id, std::int64_t now_ms) {
      if (single_source_ != source_id) {
        single_source_ = source_id;
        single_since_ms_ = now_ms;
      }
    }

    /// 接一個來源（或在本來沒接上的狀態下再試）：先記下身分與存活時間，
    /// 樣本不夠或主機更新率不到 1.8 倍就維持 idle（reason 寫原因），夠了才進 track
    /// 並把這一則當追蹤回報處理（積分第一步）。
    bool acquire(const report_t &r, std::uint64_t source_id, std::int64_t now_ms) {
      source_id_ = source_id;
      have_source_ = true;
      // 新接手：序號從這一則起算（舊來源的序號不拿來擋新的）。
      last_seq_ = r.seq;
      have_seq_ = true;
      period_us_ = r.screen_period_us;
      fps_x100_ = r.stream_fps_x100;
      pending_us_ = 0;
      slewing_ = false;
      slew_start_ms_ = -1;
      slew_end_ms_ = -1;
      note_single(source_id, now_ms);
      last_report_ms_ = now_ms;
      last_any_ms_ = now_ms;
      if (r.samples < kMinSamplesToTrack) {
        enter_idle(inactive_e::insufficient_samples);
        return true;
      }
      if (!host_ratio_allows(host_refresh_x100_, r.stream_fps_x100)) {
        enter_idle(host_refresh_x100_ == 0 ? inactive_e::host_refresh_unknown : inactive_e::host_refresh_low);
        return true;
      }
      state_ = state_e::track;
      inactive_reason_ = inactive_e::none;
      // 這一則的誤差直接算第一步（與追蹤時同一段邏輯）。
      apply_tracking(r, now_ms);
      return true;
    }

    /// 追蹤中用一則回報更新 pending：樣本不足、還在移很多、量測窗口被移動污染、
    /// 等待值散開時都只跳過這一則（不積分、不停用）。注意呼叫前 seq 與存活時間要先記好、
    /// period_us_ 要是這一則的週期。
    void apply_tracking(const report_t &r, std::int64_t now_ms) {
      wait_p05_us_ = r.wait_p05_us;
      wait_p50_us_ = r.wait_p50_us;
      // 靜態桌面：樣本不足就維持相位不動，不算抖動、不停用（不反覆進出）。
      if (r.samples < kMinSamplesToTrack) {
        return;
      }
      // 還有很多量沒移完：這段時間量到的等待反映的是中途相位，不是目標相位，
      // 拿它積分只會來回亂跳。先不積分，等每張 100 µs 移完再說（seq 與存活時間已記好）。
      if (abs_us(pending_us_) > 500) {
        return;
      }
      // 這則的量測窗口（送達前約 1.5 秒的網路延遲＋它彙總的那 1 秒）若曾經在「移很多」的
      // 途中，同樣不可信：那段時間的相位在動，散開不是網路抖動、積分也會偏。
      if (slew_start_ms_ >= 0 && now_ms > slew_start_ms_ + 1500 && now_ms < slew_end_ms_ + 2500) {
        return;
      }
      // 等待值散開（p50−p05 太寬）：這一則的 p05 不代表相位，跳過積分、維持相位，
      // 不停用。先繞回短邊：相位剛跨過垂直同步邊界時，等到的值會一半接近 0、一半接近
      // 一整格，線性 spread 看起來巨大，其實是同一附近的相位。
      std::int64_t spread = static_cast<std::int64_t>(r.wait_p50_us) - r.wait_p05_us;
      if (spread > static_cast<std::int64_t>(period_us_) / 2) {
        spread = static_cast<std::int64_t>(period_us_) - spread;
      }
      const std::int64_t spread_max = std::max<std::int64_t>(3000, static_cast<std::int64_t>(period_us_) / 4);
      if (spread > spread_max) {
        return;
      }
      // 積分追蹤：等待太長就把原點往後移（wait 變短），等待太短（接近 0 或繞回接近一整格）
      // 就往前移。步子加進還沒移完的量，之後每張最多移 100 µs；累計不夾限、不繞回。
      const std::int64_t period = period_us_;
      const std::int64_t err = wrap_half_us(static_cast<std::int64_t>(r.wait_p05_us) - target_wait_us(period), period);
      if (err > kDeadbandUs || err < -kDeadbandUs) {
        std::int64_t step = static_cast<std::int64_t>(std::llround(kGainPerReport * static_cast<double>(err)));
        step = std::clamp(step, -kMaxStepPerReportUs, kMaxStepPerReportUs);
        pending_us_ += step;
      }
    }

    state_e state_ = state_e::idle;
    inactive_e inactive_reason_ = inactive_e::never_reported;
    bool ever_ = false;
    bool multi_ = false;

    std::uint32_t host_refresh_x100_ = 0;  ///< 主機更新率 ×100（0＝不知道，由擷取執行緒餵）
    std::int64_t pending_us_ = 0;          ///< 已決定但還沒移完的量（正＝還要往後移）
    std::int64_t last_step_us_ = 0;        ///< 上一張回傳的增量（log 用）

    bool have_source_ = false;
    std::uint64_t source_id_ = 0;
    bool have_seq_ = false;
    std::uint32_t last_seq_ = 0;
    std::uint32_t period_us_ = 0;
    std::uint32_t fps_x100_ = 0;
    std::uint32_t wait_p05_us_ = 0;
    std::uint32_t wait_p50_us_ = 0;

    std::int64_t last_report_ms_ = -1;  ///< 現在來源上一則被採納的時刻
    std::int64_t last_any_ms_ = -1;     ///< 任何來源上一則的時刻（log 與判斷用）
    bool slewing_ = false;              ///< 上一張是否還有很多沒移完（|pending| > 500 µs）
    std::int64_t slew_start_ms_ = -1;   ///< 最近一次「移很多」的起訖（判量測窗口是否被污染）
    std::int64_t slew_end_ms_ = -1;
    std::uint64_t single_source_ = 0;
    std::int64_t single_since_ms_ = -1;
  };
}  // namespace view_phase
