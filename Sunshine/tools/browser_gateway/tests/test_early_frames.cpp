// stage streaming 之前主機送來的影像：只留從關鍵幀開始的連續片段，超過上限就全部丟掉等開始時再要。
#include "check.h"
#include "early_frames.h"

#include <memory>

using namespace gw;

namespace {
  video_frame_t frame(uint32_t number, bool key) {
    video_frame_t f;
    f.packet = std::make_shared<bytes_t>(video_header_size);
    f.number = number;
    f.key = key;
    return f;
  }
}

int main() {
  {
    early_frames_t q;
    CHECK(q.empty());
    q.offer(frame(1, false));  // 還沒有關鍵幀：差分幀不能解
    auto out = q.take();
    CHECK(out.empty());
    CHECK(q.empty());
  }
  {
    early_frames_t q;
    q.offer(frame(10, true));
    q.offer(frame(11, false));
    q.offer(frame(12, false));
    CHECK(!q.empty());
    auto out = q.take();
    CHECK(out.size() == 3);
    CHECK(out[0].number == 10 && out[0].key);
    CHECK(out[1].number == 11 && !out[1].key);
    CHECK(out[2].number == 12 && !out[2].key);
    CHECK(q.empty());
  }
  {
    early_frames_t q;
    q.offer(frame(1, true));
    q.offer(frame(2, false));
    q.offer(frame(3, true));  // 新的關鍵幀取代前面那一段
    q.offer(frame(4, false));
    auto out = q.take();
    CHECK(out.size() == 2);
    CHECK(out[0].number == 3 && out[0].key);
    CHECK(out[1].number == 4 && !out[1].key);
  }
  {
    early_frames_t q;
    q.offer(frame(1, true));
    for (size_t i = 1; i < early_frames_t::limit; ++i) {
      q.offer(frame(static_cast<uint32_t>(1 + i), false));
    }
    CHECK(!q.empty());
    q.offer(frame(99, false));  // 超過上限：整段丟掉，不留下解不完整的片段
    CHECK(q.empty());
    q.offer(frame(100, false));
    CHECK(q.empty());
    q.offer(frame(101, true));  // 下一段重新從關鍵幀開始
    auto out = q.take();
    CHECK(out.size() == 1 && out[0].number == 101 && out[0].key);
  }
  {
    early_frames_t q;
    q.offer(frame(1, true));
    q.offer(frame(2, false));
    q.clear();
    CHECK(q.empty());
    auto out = q.take();
    CHECK(out.empty());
  }
  return report("early_frames");
}
