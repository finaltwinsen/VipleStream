// §VR-CAP-WAIT（2026-12-24）：顯示卡吃滿時，xrWaitFrame 等第 k−2 幀的擷取 fence 再放行。
//
// 背景：遊戲吃滿顯示卡時，擷取複製排在遊戲佇列後面，從畫好到送出約多排 2 幀，畫面多晚一格。
// 在 xrWaitFrame 等兩幀前的擷取 fence 完成，才讓遊戲開始下一幀，佇列就不會再往下堆。
//
// 這裡只有決策與統計，不碰 Vulkan／平台／時鐘：呼叫端餵「哪一幀送出、有幾個 fence、哪眼完成」，
// 再問「這一幀要不要等、等哪一幀」，時間與期限由呼叫端以奈秒傳入。單元測試
// tests/unit/test_vr_xr_capture_wait.cpp；runtime 的接線在 viple_openxr.cpp／viple_xr_capture.h。
//
// 規則：
//   - 等第 k−2 幀；這幀被丟掉（沒有 fence）或根本沒有紀錄就不等，也不拿別的幀頂替。
//   - 單卡：一個 fence；「複製中＋等送出」剩一份以下就不必等（等完最多只剩一份）。
//   - 兩張卡：兩個 fence（左、右各一）；兩張卡都要完成，只到一張不算完成。只有一個 fence 的殘幀當成被丟掉。
//   - 期限是一個週期（不超過一格）。連續逾時 3 次就停用這一場的等待；成功一次把連續逾時歸零。
//   - 重設（新場次）才重新啟用；取消（重建、離場、錯誤）不算逾時，只讓等待立刻結束。
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace viple_xr {

  inline constexpr int kCaptureWaitLookback = 2;
  inline constexpr int kCaptureWaitMaxTimeouts = 3;
  inline constexpr size_t kCaptureWaitRecords = 8;

  enum class CaptureWaitMode : uint8_t {
    Off = 0,
    Single = 1,  // 單卡：runtime 自己擷取，一次複製一個 fence
    Dual = 2,    // 兩張卡：一卡一眼，每幀兩個 fence
  };

  enum class CaptureWaitResult : uint8_t {
    Done,       // 期限內等完
    Timeout,    // 到期限還沒完成（連續累計）
    Cancelled,  // 場次結束、重建、錯誤……不是逾時
  };

  struct CaptureWaitDecision {
    bool wait = false;
    uint64_t frame = 0;
    uint8_t fences = 0;
    int64_t deadline_ns = 0;
  };

  struct CaptureWaitWindow {
    uint64_t waited = 0;    // 這個統計視窗真的等過幾次（含逾時）
    uint64_t timeouts = 0;  // 其中逾時幾次
    uint64_t p50_ns = 0;
    uint64_t p95_ns = 0;
    bool disabled = false;  // 這一場是否已自動停用
  };

  /// §VR-CAP-WAIT：runtime 的 xrWaitFrame 序號與一卡一眼 layer 的 tick 怎麼對齊。
  /// layer 的 tick 是 eye_state.frame_tick：xrBeginFrame 沒被丟棄時 +1（見 runtime/viple_openxr.cpp）。
  /// 正常一幀一次 xrWaitFrame→xrBeginFrame→xrEndFrame，所以在第 k 次 xrWaitFrame 時，上一格 BeginFrame 的
  /// frame_seq 一定等於 k−1；只有成立時第 k−2 幀的 layer tick 才剛好是 k−2 並回傳。被丟掉的 BeginFrame、
  /// 跳過的 WaitFrame／BeginFrame 或開場前後對不上（frame_seq + 1 != frame_k）一律不等。
  inline bool layer_capture_wait_target(uint64_t frame_k, uint64_t frame_seq, uint64_t *tick) {
    if (frame_k <= static_cast<uint64_t>(kCaptureWaitLookback) || frame_seq == std::numeric_limits<uint64_t>::max() || frame_seq + 1 != frame_k) {
      return false;
    }
    if (tick) *tick = frame_k - static_cast<uint64_t>(kCaptureWaitLookback);
    return true;
  }

  /// §VR-RSCALE-RT：server 用 FrameMsg 的 t_ready_ns − t_submit_ns 當這一幀的顯示卡時間。
  /// 等待發生在 xrWaitFrame、不在複製裡，但佇列變淺會讓這個差變短，自動算圖比例會誤以為顯示卡變閒而升階。
  /// 回報前把這一幀的等待時間從 t_submit 往前扣掉（等待時間仍然分開記在 CaptureWaitWindow），server 看到的
  /// 成本就是「等待＋複製」。
  inline int64_t capture_wait_adjusted_submit_ns(int64_t submit_ns, int64_t wait_ns) {
    if (submit_ns <= 0 || wait_ns <= 0) {
      return submit_ns;
    }
    return std::max<int64_t>(1, submit_ns - wait_ns);
  }

  class CaptureWaitPolicy {
  public:
    void reset() {
      recs_.fill(Rec {});
      durations_.clear();
      waited_ = 0;
      timeouts_ = 0;
      consecutive_timeouts_ = 0;
      disabled_ = false;
    }

    void disable_session() {
      disabled_ = true;
    }

    bool session_disabled() const {
      return disabled_;
    }

    int consecutive_timeouts() const {
      return consecutive_timeouts_;
    }

    /// 這一幀有送出擷取（fences＝1 單卡、2 雙卡）。0 等於被丟掉。
    void note_submitted(uint64_t frame, uint8_t fences) {
      if (frame == 0) {
        return;
      }
      Rec &r = slot(frame);
      r = Rec {frame, fences, 0, fences == 0};
    }

    /// 這一幀被丟掉、沒有 fence（尺寸不對、沒有空 slot、斷線、失敗……）。
    void note_dropped(uint64_t frame) {
      if (frame == 0) {
        return;
      }
      Rec &r = slot(frame);
      r = Rec {frame, 0, 0, true};
    }

    /// 某一張卡的 fence 完成（mask：bit0 左、bit1 右；單卡用 bit0）。全部完成才算這一幀完成。
    void note_fence_done(uint64_t frame, uint8_t mask) {
      Rec *r = find(frame);
      if (!r || r->dropped || r->fences == 0) {
        return;
      }
      r->done |= static_cast<uint8_t>(mask & need_mask(*r));
    }

    /// 重建、離場、錯誤：還在等的都不要等了（不是逾時）。
    void cancel_all_pending() {
      for (Rec &r : recs_) {
        if (r.frame != 0 && !r.dropped && r.fences != 0 && !complete(r)) {
          r.dropped = true;
        }
      }
    }

    bool frame_done(uint64_t frame) const {
      const Rec *r = find(frame);
      return r && complete(*r);
    }

    bool frame_waitable(uint64_t frame) const {
      const Rec *r = find(frame);
      return r && !r->dropped && r->fences != 0 && !complete(*r);
    }

    /// frame_k＝這一次 xrWaitFrame 的幀序號（1 起）；period_ns＝這一格的週期。
    CaptureWaitDecision decide(uint64_t frame_k, CaptureWaitMode mode, int64_t now_ns, int64_t period_ns) const {
      CaptureWaitDecision d;
      if (mode == CaptureWaitMode::Off || disabled_ || period_ns <= 0 || frame_k <= static_cast<uint64_t>(kCaptureWaitLookback)) {
        return d;
      }
      const uint64_t target = frame_k - static_cast<uint64_t>(kCaptureWaitLookback);
      const Rec *r = find(target);
      if (!r || r->dropped || r->fences == 0 || complete(*r)) {
        return d;
      }
      if (mode == CaptureWaitMode::Single) {
        if (r->fences != 1) {
          return d;
        }
        // 「複製中＋等送出」＝已送出但 fence 還沒完成的幀。剩一份以下就沒東西可排，不必等。
        int pending = 0;
        for (const Rec &x : recs_) {
          if (x.frame != 0 && !x.dropped && x.fences != 0 && !complete(x)) {
            pending++;
          }
        }
        if (pending <= 1) {
          return d;
        }
      } else {
        // 兩張卡：要兩個 fence 都在、都完成；只有一眼的殘幀當成被丟掉。
        if (r->fences != 2) {
          return d;
        }
      }
      d.wait = true;
      d.frame = target;
      d.fences = r->fences;
      d.deadline_ns = period_ns > std::numeric_limits<int64_t>::max() - now_ns ? std::numeric_limits<int64_t>::max() : now_ns + period_ns;
      return d;
    }

    /// 記一次等待的結果。Done／Timeout 進統計；Cancelled 只把連續逾時清掉。
    void note_result(uint64_t frame, CaptureWaitResult result, int64_t waited_ns) {
      if (result == CaptureWaitResult::Cancelled) {
        consecutive_timeouts_ = 0;
        return;
      }
      const int64_t w = std::max<int64_t>(0, waited_ns);
      durations_.push_back(w);
      waited_++;
      if (result == CaptureWaitResult::Done) {
        consecutive_timeouts_ = 0;
        if (Rec *r = find(frame); r && r->fences != 0) {
          r->done = need_mask(*r);
        }
        return;
      }
      timeouts_++;
      if (++consecutive_timeouts_ >= kCaptureWaitMaxTimeouts) {
        disabled_ = true;
      }
    }

    /// 取走這個統計視窗（呼叫端印完就清空），停用狀態與連續逾時留著。
    CaptureWaitWindow take_window() {
      CaptureWaitWindow w;
      w.waited = waited_;
      w.timeouts = timeouts_;
      w.disabled = disabled_;
      if (!durations_.empty()) {
        std::sort(durations_.begin(), durations_.end());
        w.p50_ns = static_cast<uint64_t>(durations_[rank(500)]);
        w.p95_ns = static_cast<uint64_t>(durations_[rank(950)]);
      }
      durations_.clear();
      waited_ = 0;
      timeouts_ = 0;
      return w;
    }

  private:
    struct Rec {
      uint64_t frame = 0;
      uint8_t fences = 0;
      uint8_t done = 0;
      bool dropped = true;
    };

    static uint8_t need_mask(const Rec &r) {
      return r.fences >= 8 ? static_cast<uint8_t>(0xFF) : static_cast<uint8_t>((1u << r.fences) - 1u);
    }

    static bool complete(const Rec &r) {
      const uint8_t need = need_mask(r);
      return !r.dropped && need != 0 && (r.done & need) == need;
    }

    Rec &slot(uint64_t frame) {
      return recs_[static_cast<size_t>(frame % kCaptureWaitRecords)];
    }

    const Rec *find(uint64_t frame) const {
      if (frame == 0) {
        return nullptr;
      }
      const Rec &r = recs_[static_cast<size_t>(frame % kCaptureWaitRecords)];
      return r.frame == frame ? &r : nullptr;
    }

    Rec *find(uint64_t frame) {
      if (frame == 0) {
        return nullptr;
      }
      Rec &r = recs_[static_cast<size_t>(frame % kCaptureWaitRecords)];
      return r.frame == frame ? &r : nullptr;
    }

    /// 最近排序值（最近秩，ceil(p/1000×n)−1）
    size_t rank(uint32_t permille) const {
      const size_t n = durations_.size();
      const size_t idx = (n * permille + 999) / 1000;
      return idx == 0 ? 0 : std::min(idx - 1, n - 1);
    }

    std::array<Rec, kCaptureWaitRecords> recs_ {};
    std::vector<int64_t> durations_;
    uint64_t waited_ = 0;
    uint64_t timeouts_ = 0;
    int consecutive_timeouts_ = 0;
    bool disabled_ = false;
  };

}  // namespace viple_xr
