/**
 * @file src/platform/linux/vr_linux_pair.h
 * @brief §VR-DUAL-EYE：左右眼各一條擷取連線時，依 tick 把同一張遊戲畫面的兩隻眼配成一對。
 *
 * 只有資料處理，不碰 socket、不碰 GPU，給單元測試直接打。
 *
 * 前提（擷取端保證的）：
 *   - 同一條連線上的 tick 只會變大。
 *   - 同一張遊戲畫面的左右眼帶同一個 tick。
 *   - 兩條連線各自排隊，跨連線的先後不保證：可能先看到左眼的 5、6，才看到右眼的 5。
 *
 * 規則：
 *   - 只有 tick 相等才配對。眼別來自連線的 InitMsg，這裡不猜，所以不會左右眼配錯。
 *   - 某一眼的 tick T 到了，另一眼還沒配到、tick 比 T 小的都不會再有伴（它的伴早該在 T 之前到），退回。
 *   - 等超過 max_wait 還沒有伴的退回（另一條連線卡住或斷了），所以不會把擷取端的三個 slot 佔到死。
 *   - 同一眼的 tick 倒退（擷取端重來）時，兩邊等著的全部退回。
 *   - 每眼最多等 kMaxPending 個，再多就退回最舊的。
 * 「退回」＝交給呼叫端去 ack 那個 slot，不編碼。
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <vector>

namespace platf::linux_vr {

  struct EyeFrame {
    uint64_t tick = 0;
    uint32_t epoch = 0;
    uint32_t slot = 0;
    int64_t t_submit_ns = 0;
    int64_t t_ready_ns = 0;
    int64_t display_time_ns = 0;
    std::chrono::steady_clock::time_point arrived {};
  };

  class EyePairer {
  public:
    static inline constexpr size_t kMaxPending = 3;  // 一個環只有三個 slot

    struct Dropped {
      int eye = 0;  // 0 左、1 右
      EyeFrame frame;
    };

    struct Stats {
      uint64_t pairs = 0;
      uint64_t dropped_no_partner = 0;  // 伴不會來了（對方已經送到更後面的 tick）
      uint64_t dropped_timeout = 0;
      uint64_t dropped_reset = 0;  // 清空、tick 倒退、連線換了
      uint64_t dropped_overflow = 0;
    };

    /// 收到一隻眼的一幀。配成一對時回 true，left／right 填好；drops 收集要退回的（不清空，往後加）。
    bool on_frame(int eye, const EyeFrame &frame, EyeFrame &left, EyeFrame &right, std::vector<Dropped> &drops) {
      if (eye != 0 && eye != 1) {
        return false;
      }
      const int other = 1 - eye;
      if (seen_[eye] && frame.tick <= last_tick_[eye]) {
        // 擷取端重來了：舊的都不算數。
        drop_all(drops, stats_.dropped_reset);
        seen_[other] = false;
      }
      seen_[eye] = true;
      last_tick_[eye] = frame.tick;

      bool matched = false;
      auto &theirs = pending_[other];
      for (auto it = theirs.begin(); it != theirs.end();) {
        if (it->tick < frame.tick) {
          drops.push_back({other, *it});
          ++stats_.dropped_no_partner;
          it = theirs.erase(it);
        } else if (it->tick == frame.tick && !matched) {
          matched = true;
          (eye == 0 ? right : left) = *it;
          (eye == 0 ? left : right) = frame;
          it = theirs.erase(it);
        } else {
          ++it;
        }
      }
      if (matched) {
        // 這一眼自己還在等、比這一對舊的：它們的伴也不會來了。
        auto &mine = pending_[eye];
        for (auto it = mine.begin(); it != mine.end();) {
          if (it->tick < frame.tick) {
            drops.push_back({eye, *it});
            ++stats_.dropped_no_partner;
            it = mine.erase(it);
          } else {
            ++it;
          }
        }
        ++stats_.pairs;
        return true;
      }
      // 對方已經送到比這個 tick 更後面：這一幀不會有伴。
      if (seen_[other] && last_tick_[other] > frame.tick) {
        drops.push_back({eye, frame});
        ++stats_.dropped_no_partner;
        return false;
      }
      auto &mine = pending_[eye];
      mine.push_back(frame);
      while (mine.size() > kMaxPending) {
        drops.push_back({eye, mine.front()});
        ++stats_.dropped_overflow;
        mine.erase(mine.begin());
      }
      return false;
    }

    /// 等太久的退回。
    void expire(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::duration max_wait, std::vector<Dropped> &drops) {
      for (int eye = 0; eye < 2; ++eye) {
        auto &list = pending_[eye];
        for (auto it = list.begin(); it != list.end();) {
          if (now - it->arrived >= max_wait) {
            drops.push_back({eye, *it});
            ++stats_.dropped_timeout;
            it = list.erase(it);
          } else {
            ++it;
          }
        }
      }
    }

    /// 連線斷了、環換了：全部退回，tick 的記憶也清掉。
    void clear(std::vector<Dropped> &drops) {
      drop_all(drops, stats_.dropped_reset);
      seen_[0] = seen_[1] = false;
    }

    size_t pending(int eye) const {
      return (eye == 0 || eye == 1) ? pending_[eye].size() : 0;
    }

    const Stats &stats() const {
      return stats_;
    }

  private:
    void drop_all(std::vector<Dropped> &drops, uint64_t &counter) {
      for (int eye = 0; eye < 2; ++eye) {
        for (const EyeFrame &frame : pending_[eye]) {
          drops.push_back({eye, frame});
          ++counter;
        }
        pending_[eye].clear();
      }
    }

    std::vector<EyeFrame> pending_[2];
    uint64_t last_tick_[2] {};
    bool seen_[2] {};
    Stats stats_;
  };

}  // namespace platf::linux_vr
