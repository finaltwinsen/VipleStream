/**
 * @file src/view_phase_policy.h
 * @brief §VIEW-PHASE：觀看端回報「畫面到垂直同步的等待」之後，主機擷取節拍要往後（或往前）微調多少的純邏輯。
 *
 * 為什麼需要：觀看端螢幕 60 Hz、串流 60 張時，解完一張後平均還要等約 9.9 ms 才到垂直同步；
 * 主機與螢幕的時脈不同，這個等待會慢慢漂。觀看端每約 1 秒回報等待的 p05／p50，主機就把擷取
 * 時間一點一點往後移，讓畫面剛好在垂直同步前一點點到（p05 留約 2.5 ms 餘裕，抖動才不會
 * 把它推過垂直同步、晚一整格才顯示）。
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
  /// 每張最多移動多少（套用在 sleep 目標上）：已套用的微調每張最多往目標走這麼多，
  /// 60 fps 時每秒最多 6 ms，任何一張的週期都不會忽長忽短。
  constexpr std::int64_t kMaxStepUsPerFrame = 100;
  /// 回報延遲約 1～2 秒（觀看端彙總 1 秒、網路再送一段），控制器用小增益積分追，
  /// 不依賴「現在的相位」，才不會過度修正來回振盪。
  constexpr double kGainPerReport = 0.20;
  /// 死區：誤差在這麼小以內就不動（p05 本身有採樣噪聲，不追噪聲）。
  constexpr std::int64_t kDeadbandUs = 250;
  /// 一則回報最多把目標改多少，避免起始相位差太大時第一步就衝過頭。
  constexpr std::int64_t kMaxDesiredStepUs = 2500;
  /// 超過這麼久沒收到回報就慢慢把微調收回 0（不跳格：靠每張 100 µs 的斜率收）。
  constexpr std::int64_t kStaleMs = 5000;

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

  enum class state_e : int {
    idle,   ///< 還沒協商到、或微調已經收回 0（值＝0，之後行為跟以前相同）
    track,  ///< 正在依回報調整
    fade,   ///< 條件消失（停用／停報／換幀率換螢幕／多人／抖動大）：目標改回 0，慢慢收
  };

  inline const char *state_name(state_e s) {
    switch (s) {
      case state_e::track:
        return "track";
      case state_e::fade:
        return "fade";
      default:
        return "idle";
    }
  }

  /**
   * @brief 一個畫面來源的微調狀態機。
   * @details 目標（desired）是「要把擷取時間移多少」；已套用（applied）每張最多往目標走
   *          100 µs，所以 desired 一次跳再多，節拍也只會慢慢斜過去（不增加重複張或漏張：
   *          每張的間隔只被改動 ±100 µs，遠小於一格）。
   *
   *          回報的等待反映的是過去 1 秒的平均、又在網路上拖了約 1.5 秒才到，用積分型
   *          小步進避免過度修正；兩邊時脈差幾十 ppm 時，誤差每秒只漂幾十 µs，
   *          積分追得上（穩態誤差＝漂移率／增益，約兩百 µs 等級）。
   *
   *          多人同時看：兩個來源交替回報時誰都不接（fade 到 0、維持不套用），
   *          只剩一個來源連續回報 5 秒才重新接。換幀率／換螢幕週期、抖動太大（p50−p05）、
   *          停用、停報超過 5 秒也一樣先收回 0 再重新談，絕不突然跳一格。
   */
  class controller_t {
  public:
    /// 收到一則（已通過 parse_report 的）回報。source_id 區分同時在看的人（場次身分）。
    /// now_ms 是單調毫秒鐘。回 true＝這則被採納（至少刷新了存活時間）。
    bool on_report(const report_t &r, std::uint64_t source_id, std::int64_t now_ms) {
      ever_ = true;
      if (r.enabled && r.samples == 0) {
        return false;
      }

      // 停用那則：只認得現在的來源；別人送停用不該弄掉另一個人的調整。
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
        if (state_ == state_e::track) {
          state_ = state_e::fade;
        }
        return true;
      }

      // 多人同時看（已判定）：誰都不接，只看「同一個來源連續回報」累積了多久。
      // 判定多人後微調收回 0 也不重新接，免得下一個回報的人又把調整打開、兩邊互鬥。
      if (multi_) {
        note_single(source_id, now_ms);
        last_any_ms_ = now_ms;
        if (now_ms - single_since_ms_ >= kStaleMs) {
          multi_ = false;
          clear_acquisition();
          if (applied_us_ == 0) {
            return acquire(r, source_id, now_ms);
          }
          if (state_ == state_e::idle) {
            state_ = state_e::fade;
          }
        } else if (state_ == state_e::track) {
          state_ = state_e::fade;
        }
        return true;
      }

      // 協商後第一則、或微調已經收回 0：重新接（見 acquire）。
      if (state_ == state_e::idle) {
        return acquire(r, source_id, now_ms);
      }

      // 調整中／收尾中來了別人的回報。
      if (have_source_ && source_id != source_id_) {
        if (multi_ || now_ms - last_report_ms_ <= kStaleMs) {
          // 兩個人同時在看：不套用任何一邊的相位（兩邊要的相位不一樣，硬調只會互鬥）。
          multi_ = true;
          note_single(source_id, now_ms);
          last_any_ms_ = now_ms;
          if (state_ == state_e::track) {
            state_ = state_e::fade;
          }
          return true;
        }
        // 現在這個來源已經沉默超過 5 秒，換這一個接手：先收回 0 再談，不直接跳過去。
        begin_fade();
        clear_acquisition();
        last_any_ms_ = now_ms;
        return true;
      }

      if (!seq_acceptable(r, source_id, now_ms)) {
        return false;
      }

      // 收尾中：只刷新存活時間，不更新目標（還沒收回 0 之前談新目標沒有意義）。
      if (state_ == state_e::fade) {
        accept_seq(r);
        last_report_ms_ = now_ms;
        last_any_ms_ = now_ms;
        wait_p05_us_ = r.wait_p05_us;
        wait_p50_us_ = r.wait_p50_us;
        return true;
      }

      // 換了幀率或螢幕週期：舊目標作廢，先收回 0 再重新談。
      if (r.screen_period_us != period_us_ || r.stream_fps_x100 != fps_x100_) {
        accept_seq(r);
        last_report_ms_ = now_ms;
        last_any_ms_ = now_ms;
        wait_p05_us_ = r.wait_p05_us;
        wait_p50_us_ = r.wait_p50_us;
        begin_fade();
        return true;
      }

      accept_seq(r);
      last_report_ms_ = now_ms;
      last_any_ms_ = now_ms;
      apply_tracking(r, now_ms);
      return true;
    }

    /// 擷取端每張呼叫一次，回傳要加在這張 sleep 目標上的微調（µs，正＝往後移）。
    /// 順便處理停報：超過 5 秒沒回報就改成收回 0（靠每張的斜率慢慢收，不跳格）。
    std::int64_t advance_frame(std::int64_t now_ms) {
      if (state_ == state_e::track && last_report_ms_ >= 0 && now_ms - last_report_ms_ > kStaleMs) {
        begin_fade();
      }
      const std::int64_t target = state_ == state_e::track ? desired_us_ : 0;
      if (applied_us_ < target) {
        applied_us_ = std::min(target, applied_us_ + kMaxStepUsPerFrame);
      } else if (applied_us_ > target) {
        applied_us_ = std::max(target, applied_us_ - kMaxStepUsPerFrame);
      }
      // 記下這段「追目標」的時間區間：它量到的等待窗口之後會被回報送回來，
      // 那幾則的 p05/p50 反映的是中途相位，apply_tracking 要跳過它們。
      const std::int64_t lag = target > applied_us_ ? target - applied_us_ : applied_us_ - target;
      if (lag > 500) {
        if (!slewing_) {
          slew_start_ms_ = now_ms;
        }
        slew_end_ms_ = now_ms;
        slewing_ = true;
      } else {
        slewing_ = false;
      }
      if (state_ == state_e::fade && applied_us_ == 0) {
        state_ = state_e::idle;
        desired_us_ = 0;
        clear_acquisition();
      }
      return applied_us_;
    }

    state_e state() const {
      return state_;
    }
    bool ever_reported() const {
      return ever_;
    }
    std::int64_t applied_us() const {
      return applied_us_;
    }
    std::int64_t desired_us() const {
      return desired_us_;
    }
    std::uint32_t last_wait_p05_us() const {
      return wait_p05_us_;
    }
    std::uint32_t last_wait_p50_us() const {
      return wait_p50_us_;
    }

  private:
    void begin_fade() {
      if (state_ == state_e::track) {
        state_ = state_e::fade;
      }
    }

    /// 忘掉上一個來源的序號與參數（微調已歸零或來源已沉默），下一則重新接。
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

    /// 從零開始接一個來源：目標先放著，用這一則的誤差走第一步積分（邏輯與追蹤時相同，
    /// 所以直接落進 track 後把這一則當追蹤回報處理）。
    bool acquire(const report_t &r, std::uint64_t source_id, std::int64_t now_ms) {
      source_id_ = source_id;
      have_source_ = true;
      // 新接手：序號從這一則起算（舊來源的序號不拿來擋新的）。
      last_seq_ = r.seq;
      have_seq_ = true;
      period_us_ = r.screen_period_us;
      fps_x100_ = r.stream_fps_x100;
      desired_us_ = 0;
      multi_ = false;
      note_single(source_id, now_ms);
      last_report_ms_ = now_ms;
      last_any_ms_ = now_ms;
      state_ = state_e::track;
      // 這一則的誤差直接算第一步（與追蹤時同一段邏輯）。
      apply_tracking(r, now_ms);
      return true;
    }

    /// 追蹤中用一則回報更新目標：抖動太大就停，否則積分一步。
    /// 注意呼叫前 seq 與存活時間要先記好、period_us_ 要是這一則的週期。
    void apply_tracking(const report_t &r, std::int64_t now_ms) {
      wait_p05_us_ = r.wait_p05_us;
      wait_p50_us_ = r.wait_p50_us;
      // 已套用還在追目標的途中（包含繞回半格時要走一整格的大移動）：這段時間量到的
      // 等待反映的是中途的相位，不是目標相位，拿它積分或判抖動只會誤判、來回亂跳。
      // 先不動目標也不停下來，等每張 100 µs 追上再說（seq 與存活時間已在呼叫前記好）。
      const std::int64_t lag = desired_us_ > applied_us_ ? desired_us_ - applied_us_ : applied_us_ - desired_us_;
      if (lag > 500) {
        return;
      }
      // 這則的量測窗口（送達前約 1.5 秒的網路延遲＋它彙總的那 1 秒）若曾經在追目標
      // 的途中，同樣不可信：例如繞回半格的追趕結束後剛好量到的是旋轉中的相位，
      // p50−p05 會很大，看起來像網路抖動、其實是自己在移動。
      if (slew_start_ms_ >= 0 && now_ms > slew_start_ms_ + 1500 && now_ms < slew_end_ms_ + 2500) {
        return;
      }
      // 網路抖動大：p50−p05 太寬時 p05 不代表節拍相位，停下來比較安全。
      // 但要先繞回短邊：相位剛好跨過垂直同步邊界時，等到的值會一半接近 0、一半接近一整格，
      // 線性 spread 看起來巨大，其實是同一附近的相位（修正途中一定會經過那裡，不可以誤判停下）。
      std::int64_t spread = static_cast<std::int64_t>(r.wait_p50_us) - r.wait_p05_us;
      if (spread > static_cast<std::int64_t>(period_us_) / 2) {
        spread = static_cast<std::int64_t>(period_us_) - spread;
      }
      const std::int64_t spread_max = std::max<std::int64_t>(3000, static_cast<std::int64_t>(period_us_) / 4);
      if (spread > spread_max) {
        begin_fade();
        return;
      }
      // 積分追蹤：等待太長就把擷取往後移（wait 變短），等待太短（接近 0 或繞回接近一整格）
      // 就往前移。誤差先繞回短邊，方向才對。
      const std::int64_t period = period_us_;
      const std::int64_t err = wrap_half_us(static_cast<std::int64_t>(r.wait_p05_us) - target_wait_us(period), period);
      if (err > kDeadbandUs || err < -kDeadbandUs) {
        std::int64_t step = static_cast<std::int64_t>(std::llround(kGainPerReport * static_cast<double>(err)));
        step = std::clamp(step, -kMaxDesiredStepUs, kMaxDesiredStepUs);
        // 目標是圓形的：時脈漂移會讓需要的微調一直往同一個方向走，走到半格邊界
        // 要繞回另一側（+半格與−半格是同一個相位），不可以夾在邊界上停住。
        // 繞回時已套用的值會照每張 100 µs 的斜率慢慢走過去，不會跳格。
        desired_us_ = wrap_half_us(desired_us_ + step, period);
      }
    }

    state_e state_ = state_e::idle;
    bool ever_ = false;
    bool multi_ = false;

    std::int64_t desired_us_ = 0;  ///< 目標微調（正＝把擷取往後移）
    std::int64_t applied_us_ = 0;  ///< 已套用（每張最多往目標走 kMaxStepUsPerFrame）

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
    bool slewing_ = false;              ///< 上一張是否還在追目標（lag > 500 µs）
    std::int64_t slew_start_ms_ = -1;   ///< 最近一次追趕的起訖（判量測窗口是否被污染）
    std::int64_t slew_end_ms_ = -1;
    std::uint64_t single_source_ = 0;
    std::int64_t single_since_ms_ = -1;
  };
}  // namespace view_phase
