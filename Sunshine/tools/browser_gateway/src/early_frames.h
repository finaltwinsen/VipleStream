/**
 * @file early_frames.h
 * @brief 主機在 stage streaming 之前就送到的影像：先留住從關鍵幀開始的連續片段，場次開始時照原順序送出。
 *
 * moonlight-common-c 在 LiStartConnection 內就開始收影像，最後還會 wiggle 滑鼠約 20 ms；
 * 這段時間的解碼回呼會比 events.stage("streaming") 先回到主執行緒。以前 on_video() 看到 state=starting
 * 就把第一張關鍵幀丟掉，之後還要重新要一張；這裡把它留住，等 attach_viewer() 設好碼率與閘門再接上。
 */
#pragma once

#include "backend.h"

#include <cstddef>
#include <deque>
#include <utility>

namespace gw {
  class early_frames_t {
  public:
    /// 還沒送到 stage streaming 前最多留這麼多張；超過就整段丟掉，等開始時重新要關鍵幀
    static constexpr size_t limit = 8;

    bool empty() const {
      return frames.empty();
    }

    void clear() {
      frames.clear();
    }

    /**
     * 收到一張還不能送的影像。只有關鍵幀會開始一段新的片段；後面的差分幀照序號接在後面。
     * 片段超過上限或下一個關鍵幀出現時，舊的片段直接丟掉，開始時重新要一張。
     */
    void offer(video_frame_t &&frame) {
      if (frame.key) {
        frames.clear();
        frames.push_back(std::move(frame));
        return;
      }
      if (frames.empty()) {
        return;
      }
      if (frames.size() >= limit) {
        frames.clear();
        return;
      }
      frames.push_back(std::move(frame));
    }

    /// 取走目前留下的片段並清空
    std::deque<video_frame_t> take() {
      std::deque<video_frame_t> out;
      out.swap(frames);
      return out;
    }

  private:
    std::deque<video_frame_t> frames;
  };
}  // namespace gw
