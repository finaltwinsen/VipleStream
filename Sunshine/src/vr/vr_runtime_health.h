/**
 * @file src/vr/vr_runtime_health.h
 * @brief §VR-RUNTIME-HEALTH（2026-12-20）：走我們自己 OpenXR runtime／Vulkan layer 的 VR 場次（一卡一眼、Linux 全部、
 *        Windows 的 runtime 單卡）的擷取健康判定。
 *
 * 純邏輯：只用標準函式庫與 vr_capture_health.h／vr_capture_publish.h，不印 log、不讀時鐘（時間由呼叫端以奈秒傳入），
 * 單元測試 tests/unit/test_vr_runtime_health.cpp。只給擷取執行緒用。
 *
 * 背景：§VR-FENCE-LATE 的快照（LATCH、§VR-PREDICT 要不要採樣）只有 SteamVR 的擷取（display_vr_t）會發布。runtime 路徑的
 * 擷取（display_linux_vr.cpp，Windows 與 Linux 共用）從來沒有發布過，Linux 的 bridge stub 連存都不存，所以遊戲卡頓的那幾秒
 * 照樣拿姿態落後去調追蹤的提前量（vr_runtime_lead.h）。
 *
 * 量什麼：擷取端每張影像的「送出擷取複製 → GPU 做完」（FrameMsg 的 t_submit_ns、t_ready_ns）。複製排在遊戲這一幀的 GPU 工作
 * 後面，所以它就是 SteamVR 路徑「等 driver 的 fence」的那一段。
 *
 * 兩眼合併：兩隻眼都到齊才編得了，所以一對影像取較慢（較差）的那一眼；快的那張卡自己抖動、但沒有比慢的那張晚，不影響任何東西。
 * 等不到另一隻眼而退回的那一張算放棄（abandoned），比任何「晚到」都差。
 *
 * 「晚到」和 SteamVR 路徑的定義不同：那邊是超過固定的第一段等待（120 Hz 是 5 ms）。這條路徑照抄會整場誤判——2026-12-12 的
 * 六場逐幀紀錄（一卡一眼、Eleven Table Tennis）裡這一段的中位數是 5.3～6.9 ms，固定門檻會讓旗標 98% 的時間設著、提前量整場
 * 學不到。穩定的排隊時間本來就是提前量要補的，不穩定才不能採樣；所以這裡看的是「比這一場最近的常態（約 2 秒的指數平均）
 * 晚了超過一段第一段等待」。換到新的穩定水準時常態會跟上，旗標在幾秒內自己清掉。
 *
 * 其餘（最近 1 s ≥ 30% 設、< 5% 持續 2 s 清、每秒發布一次、變了立刻發布）原樣用 health_t／publisher_t。health_t 的卡死／餓死
 * 判定這裡不用：擷取端斷線、換環、第二張卡沒有幀各有自己的處理，這條路徑沒有「要求 driver 拆線」這回事。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstdint>

// local includes
#include "vr_capture_health.h"
#include "vr_capture_publish.h"

namespace vr::runtime_health {

  namespace cap = ::vr::capture;

  constexpr int64_t k_wait_max_ns = 250 * cap::k_ns_per_ms;  ///< 單張計入常態與統計的上限（載入時可以到好幾秒；時間戳也不可信）
  constexpr int64_t k_base_tau_ns = 2 * cap::k_ns_per_s;  ///< 常態的時間常數
  constexpr int64_t k_base_gap_max_ns = 100 * cap::k_ns_per_ms;  ///< 一張最多代表這麼久（停了很久之後的第一張不會直接變成常態）
  constexpr int64_t k_idle_every_ns = 100 * cap::k_ns_per_ms;  ///< 沒有影像時多久推進一次視窗

  /// 和 display_vr.cpp 的 fence_wait_ms() 同一條式子：週期的 70%，整數毫秒、夾在 2～6 ms
  constexpr int64_t first_wait_ns(int fps) {
    return (fps <= 0 ? int64_t {2} : std::clamp<int64_t>(700 / fps, 2, 6)) * cap::k_ns_per_ms;
  }

  /// 一隻眼的「送出擷取複製 → GPU 做完」。-1＝這一筆沒有這個量：沒填，或兩個時刻相同／倒過來
  /// （layer 沒有記送出時刻的模式會把兩個欄位填成同一個值）
  constexpr int64_t eye_wait_ns(int64_t submit_ns, int64_t ready_ns) {
    if (submit_ns <= 0 || ready_ns <= submit_ns) {
      return -1;
    }
    return std::min(ready_ns - submit_ns, k_wait_max_ns);
  }

  struct worst_t {
    int eye = -1;  ///< 較慢的那一眼（0 左、1 右；相同時算左眼）；-1＝兩眼都沒有量
    int64_t wait_ns = -1;
  };

  /// 兩眼取較差的一眼。單一影像（一個編碼器、並排、兩眼共用一張）右眼給 -1
  constexpr worst_t worst_eye(int64_t left_wait_ns, int64_t right_wait_ns) {
    if (left_wait_ns < 0 && right_wait_ns < 0) {
      return {};
    }
    return right_wait_ns > left_wait_ns ? worst_t {1, right_wait_ns} : worst_t {0, left_wait_ns};
  }

  /// 這一場最近的常態（指數平均）
  class baseline_t {
  public:
    void reset() {
      *this = baseline_t {};
    }

    int64_t value_ns() const {
      return static_cast<int64_t>(ema_);
    }

    /// 判這一張晚不晚，再把它算進常態。第一張沒有東西可比，不算晚
    bool late(int64_t wait_ns, int64_t now_ns, int64_t margin_ns) {
      if (!have_) {
        have_ = true;
        last_ns_ = now_ns;
        ema_ = static_cast<double>(wait_ns);
        return false;
      }
      const bool is_late = static_cast<double>(wait_ns) > ema_ + static_cast<double>(margin_ns);
      const int64_t dt = std::min(cap::detail::elapsed(now_ns, last_ns_), k_base_gap_max_ns);
      last_ns_ = std::max(last_ns_, now_ns);
      ema_ += (static_cast<double>(wait_ns) - ema_) * static_cast<double>(dt) / static_cast<double>(k_base_tau_ns);
      return is_late;
    }

  private:
    bool have_ = false;
    int64_t last_ns_ = 0;
    double ema_ = 0.0;
  };

  class monitor_t {
  public:
    /// 呼叫端要做的事：action.publish 時寫快照，其餘照 action 印 log
    struct step_t {
      cap::publisher_t::action_t action;
      cap::snapshot_t snap;
    };

    /// 10 秒一行用的累計（取走就歸零）
    struct summary_t {
      uint64_t images = 0;  ///< 交給編碼端的影像（一對算一張）
      uint64_t late = 0;
      uint64_t lost = 0;  ///< 等不到另一隻眼而退回的
      uint64_t no_time = 0;  ///< images 裡沒有 GPU 時間可量的（當成準時）
      uint64_t worst[2] = {0, 0};  ///< 較慢的是左眼／右眼的張數
      int64_t wait_avg_ns = 0;
      int64_t wait_max_ns = 0;
    };

    /// capture() 開始時呼叫一次。on＝config `vr_capture_late`（false＝只記數，三個旗標恆為 false）；mode＝`vr_capture_overload`
    /// （這條路徑沒有 driver 的 Present 節拍，`cadence` 時也一律照晚到的旗標）
    void configure(bool on, int fps, cap::overload_mode_e mode, int64_t now_ns) {
      margin_ns_ = first_wait_ns(fps);
      health_.configure(on, fps > 0 ? cap::k_ns_per_s / fps : 0, k_wait_max_ns, mode);
      pub_.configure(mode, cap::k_ns_per_s);
      start(now_ns);
    }

    /// 來源換了、斷了、或離開 capture()：判定重來，回到預設快照
    step_t reset(int64_t now_ns) {
      start(now_ns);
      return {pub_.clear(), {}};
    }

    /// 一張（一對）影像交給編碼端。兩個等待時間見 eye_wait_ns()，只有一張影像時右眼給 -1
    step_t on_image(int64_t left_wait_ns, int64_t right_wait_ns, uint64_t tick, int64_t now_ns) {
      const worst_t worst = worst_eye(left_wait_ns, right_wait_ns);
      cap::outcome_e outcome = cap::outcome_e::on_time;
      ++sum_.images;
      if (worst.eye < 0) {
        ++sum_.no_time;
      } else {
        ++sum_.worst[worst.eye];
        sum_wait_ns_ += worst.wait_ns;
        sum_.wait_max_ns = std::max(sum_.wait_max_ns, worst.wait_ns);
        if (base_.late(worst.wait_ns, now_ns, margin_ns_)) {
          outcome = cap::outcome_e::late;
          ++sum_.late;
        }
      }
      feed(outcome, std::max<int64_t>(worst.wait_ns, 0), tick, now_ns);
      return publish(now_ns);
    }

    /// 等不到另一隻眼而退回了 count 張（來源更換時清掉的不算）
    step_t on_lost(uint64_t count, uint64_t tick, int64_t now_ns) {
      if (count == 0) {
        return {};
      }
      sum_.lost += count;
      for (uint64_t i = 0; i < std::min<uint64_t>(count, 8); ++i) {
        feed(cap::outcome_e::abandoned, 0, tick, now_ns);
      }
      return publish(now_ns);
    }

    /// 擷取迴圈每圈呼叫：每 100 ms 推進一次視窗，沒有影像時旗標才清得掉
    step_t on_idle(int64_t now_ns) {
      if (cap::detail::elapsed(now_ns, last_step_ns_) < k_idle_every_ns) {
        return {};
      }
      last_step_ns_ = now_ns;
      health_.on_idle(now_ns);
      if (!fed_) {
        return {};  // 還沒有影像：維持預設快照，不必發布
      }
      return publish(now_ns);
    }

    summary_t take_summary() {
      summary_t s = sum_;
      const uint64_t timed = s.images - s.no_time;
      s.wait_avg_ns = timed > 0 ? sum_wait_ns_ / static_cast<int64_t>(timed) : 0;
      sum_ = {};
      sum_wait_ns_ = 0;
      return s;
    }

    cap::snapshot_t snapshot() const {
      return health_.snapshot();
    }

    int64_t base_ns() const {
      return base_.value_ns();
    }

    int64_t margin_ns() const {
      return margin_ns_;
    }

    int64_t window_wait_max_ns() const {
      return health_.window_wait_max_ns();
    }

  private:
    void start(int64_t now_ns) {
      health_.begin_generation(now_ns);
      base_.reset();
      fed_ = false;
      last_step_ns_ = now_ns;
    }

    void feed(cap::outcome_e outcome, int64_t wait_ns, uint64_t tick, int64_t now_ns) {
      cap::frame_t f;
      f.outcome = outcome;
      f.now_ns = now_ns;
      f.wait_ns = wait_ns;
      f.present_ns = now_ns;
      f.frame_id = tick;
      f.observed = cap::k_fence_lost;  // 沒有完成值可看
      (void) health_.on_frame(f);  // 卡死／餓死的判定不用（見檔頭）
      fed_ = true;
      last_step_ns_ = now_ns;
    }

    step_t publish(int64_t now_ns) {
      step_t s;
      s.snap = health_.snapshot();
      s.action = pub_.on_snapshot(s.snap, now_ns);
      return s;
    }

    cap::health_t health_;
    cap::publisher_t pub_;
    baseline_t base_;
    int64_t margin_ns_ = first_wait_ns(0);
    bool fed_ = false;
    int64_t last_step_ns_ = 0;
    summary_t sum_;
    int64_t sum_wait_ns_ = 0;
  };

}  // namespace vr::runtime_health
