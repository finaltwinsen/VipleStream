// 動態向量跟影像走 RTP 的規則：宣告、三種格式原封不動或切尾端、DataChannel pending 上限。
#include "check.h"
#include "codec_info.h"
#include "util.h"

#include <algorithm>
#include <cstdint>
#include <vector>

using namespace gw;

namespace {
  bytes_t picture() {
    return {0, 0, 0, 1, 0x26, 1, 9, 9, 9};
  }

  const std::vector<uint8_t> uuid {0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46, 0x4d, 0x56, 0x9e, 0x31, 0x42, 0xd8, 0x0b, 0x6e};

  bytes_t joined(bytes_t p, std::vector<uint8_t> head) {
    p.insert(p.end(), head.begin(), head.end());
    p.insert(p.end(), uuid.begin(), uuid.end());
    p.insert(p.end(), 16, 1);
    return p;
  }

  bytes_t h264_frame() {
    return joined(picture(), {0, 0, 1, 0x06, 5, 32});
  }

  bytes_t hevc_frame() {
    return joined(picture(), {0, 0, 1, 0x50, 1, 5, 32});
  }

  bytes_t av1_frame() {
    const bytes_t av1 {0x12, 0x00, 0x0A, 0x06, 0x00, 0x00, 0x00, 0x42, 0x00, 0x00};
    return joined(av1, {0x7a, 32});
  }

  void test_route() {
    motion_route_t route;
    CHECK(!route.in_video(true));  // 還沒收到 answer：舊頁面，走 DataChannel
    CHECK(!route.in_video(false));
    route.on_answer(true, true);
    CHECK(route.in_video(true));
    CHECK(!route.in_video(false));  // 沒要補幀就不送
    route.on_answer(true, false);  // 有欄位但是 false／不是布林
    CHECK(!route.in_video(true));
    route.on_answer(true, true);
    route.reset();  // 重連、換設定、直連重試、觀看者換手都是新連線
    CHECK(!route.in_video(true));
    route.on_answer(false, true);
    CHECK(!route.in_video(false));
  }

  void test_formats() {
    const auto check = [](codec_e codec, const bytes_t &full) {
      const size_t tail = motion_offset(codec, full);
      CHECK(tail < full.size());
      const auto intact = rtp_video_payload(codec, full, true, true);
      CHECK(intact.size() == full.size());
      CHECK(std::equal(intact.begin(), intact.end(), full.begin(), full.end()));
      const auto trimmed = rtp_video_payload(codec, full, true, false);
      CHECK(trimmed.size() == tail);
      CHECK(std::equal(trimmed.begin(), trimmed.end(), full.begin()));
      // 沒要求補幀時，即使尾端剛好有東西也只送原樣
      const auto plain = rtp_video_payload(codec, full, false, false);
      CHECK(plain.size() == full.size());
      CHECK(std::equal(plain.begin(), plain.end(), full.begin(), full.end()));
      // 沒有向量時兩種都原封不動
      bytes_t no_tail {0, 0, 0, 1, 0x26, 1, 2, 3};
      const auto a = rtp_video_payload(codec, no_tail, true, true);
      const auto b = rtp_video_payload(codec, no_tail, true, false);
      CHECK(a.size() == no_tail.size() && b.size() == no_tail.size());
      CHECK(std::equal(b.begin(), b.end(), no_tail.begin(), no_tail.end()));
    };
    check(codec_e::h264, h264_frame());
    check(codec_e::hevc, hevc_frame());
    check(codec_e::av1, av1_frame());
  }

  void test_dc_buffer() {
    // 聲音還在 DataChannel：只要有任何東西在等就丟，聲音才不會排在向量後面
    CHECK(motion_dc_buffer_limit(false) == 0);
    CHECK(!(1 <= motion_dc_buffer_limit(false)));
    // 聲音已經走 RTP：容許約一張（<16 KB），但不可以大到累積好幾張
    const auto limit = motion_dc_buffer_limit(true);
    CHECK(limit < 16 * 1024);
    CHECK(limit >= 12 * 1024);
    CHECK(limit == 16 * 1024 - 1);
    CHECK(!(16 * 1024 <= limit));
  }
}  // namespace

int main() {
  test_route();
  test_formats();
  test_dc_buffer();
  return report("motion");
}
