/**
 * @file test_rtc_video.cpp
 * @brief 相容頁影像走 DataChannel：拆包／驗包、流水號繞回、最近 0.5 秒的重送緩衝、路線與協商。
 */
#include "check.h"
#include "rtc_video.h"

#include <algorithm>

using namespace gw;

namespace {
  bytes_t frame_bytes(size_t total, uint8_t seed = 0) {
    bytes_t b(total);
    for (size_t i = 0; i < total; ++i) {
      b[i] = static_cast<uint8_t>(seed + i * 31);
    }
    return b;
  }

  bytes_t joined(const std::vector<bytes_t> &pieces) {
    bytes_t out;
    for (const auto &p : pieces) {
      out.insert(out.end(), p.begin() + static_cast<std::ptrdiff_t>(video_dc_header_size), p.end());
    }
    return out;
  }

  void test_split_and_parse() {
    const auto src = frame_bytes(16 + 3000, 5);
    uint16_t seq = 65534;  // 從流水號快繞回的地方開始拆
    const auto pieces = split_video_dc(src, 42, true, seq);
    CHECK(pieces.size() == 3u);
    CHECK(seq == 1u);  // 65534, 65535, 0, 1：繞回不跳號也不停
    video_dc_piece_t info;
    for (size_t i = 0; i < pieces.size(); ++i) {
      CHECK(pieces[i].size() <= video_dc_packet_max);
      CHECK(parse_video_dc_piece(pieces[i], info));
      CHECK(info.seq == static_cast<uint16_t>(65534 + i));
      CHECK(info.frame == 42u && info.key && info.count == 3u && info.index == i && info.total == src.size());
    }
    CHECK(joined(pieces) == src);  // 組回去就是 WebSocket 原來送的那一份
    CHECK(split_video_dc({}, 1, false, seq).empty());
    CHECK(split_video_dc(frame_bytes(video_dc_header_size), 1, false, seq).empty());  // 只有標頭的不是影像幀
  }

  void test_bad_packets() {
    const auto src = frame_bytes(16 + 2000, 9);
    uint16_t seq = 7;
    auto pieces = split_video_dc(src, 3, false, seq);
    CHECK(pieces.size() == 2u);
    video_dc_piece_t info;
    auto bad = pieces[0];
    bad[0] = 0x11;  // magic 不對
    CHECK(!parse_video_dc_piece(bad, info));
    bad = pieces[0];
    bad[1] |= 0x80;  // 未定義的旗標
    CHECK(!parse_video_dc_piece(bad, info));
    bad = pieces[0];
    bad[6] = 9;  // 片數跟總長對不起來
    CHECK(!parse_video_dc_piece(bad, info));
    bad = pieces[0];
    bad.pop_back();  // 內容少一截
    CHECK(!parse_video_dc_piece(bad, info));
    bad = pieces[0];
    bad.insert(bad.end(), 64, 0);  // 超過單包上限
    CHECK(!parse_video_dc_piece(bad, info));
    CHECK(!parse_video_dc_piece({}, info));
    CHECK(!parse_video_dc_piece(frame_bytes(video_dc_header_size + 1), info));  // 標頭隨便湊的也拒絕
    // 幀號與片號本身不能越界：片號 >= 片數
    bad = pieces[0];
    bad[4] = 2;
    bad[5] = 0;
    CHECK(!parse_video_dc_piece(bad, info));
  }

  void test_history() {
    const auto src = frame_bytes(16 + 2500, 3);
    uint16_t seq = 100;
    const auto pieces = split_video_dc(src, 10, false, seq);
    video_dc_history_t history;
    for (const auto &p : pieces) {
      CHECK(history.add(p, 1000));
    }
    CHECK(history.size() == pieces.size());
    CHECK(!history.add(frame_bytes(20), 1000));  // 壞封包不進緩衝
    uint64_t missing = 99;
    // 重複要同一片只送一次；要到的內容跟原來那片一模一樣（流水號不變）
    const std::vector<std::pair<uint32_t, uint16_t>> want {{10, 1}, {10, 1}, {10, 2}};
    const auto resent = history.take(want, 1200, missing);
    CHECK(resent.size() == 2u && missing == 0u);
    CHECK(resent[0] == pieces[1] && resent[1] == pieces[2]);
    // 超過約 0.5 秒：片已經丟了，要不到就記 missing，不亂送別的
    const std::vector<std::pair<uint32_t, uint16_t>> want_old {{10, 0}};
    const auto gone = history.take(want_old, 1000 + video_dc_history_ms + 1, missing);
    CHECK(gone.empty() && missing == 1u);
    CHECK(history.size() == 0u);
  }

  void test_history_cap() {
    video_dc_history_t history;
    uint16_t seq = 0;
    // 連續塞很多幀：總量不能超過上限，最舊的先被丟掉
    for (uint32_t frame = 0; frame < 40; ++frame) {
      const auto pieces = split_video_dc(frame_bytes(16 + 300000, static_cast<uint8_t>(frame)), frame, false, seq);
      for (const auto &p : pieces) {
        history.add(p, 5000);
      }
    }
    CHECK(history.total_bytes() <= video_dc_history_max_bytes);
    uint64_t missing = 0;
    const std::vector<std::pair<uint32_t, uint16_t>> newest {{39, 0}};
    CHECK(history.take(newest, 5000, missing).size() == 1u && missing == 0u);  // 最新的一幀還在
    const std::vector<std::pair<uint32_t, uint16_t>> oldest {{0, 0}};
    CHECK(history.take(oldest, 5000, missing).empty() && missing == 1u);  // 最舊的已經被上限擠掉
  }

  void test_negotiation_and_buffer() {
    // 舊頁面（不帶 videoDc）照舊；新頁面沒帶 audioOnly、或影像談成時都不進影像 DataChannel
    CHECK(!rtc_answer_video_dc(false, true, false));
    CHECK(!rtc_answer_video_dc(true, false, false));
    CHECK(!rtc_answer_video_dc(true, true, true));
    CHECK(rtc_answer_video_dc(true, true, false));
    CHECK(video_dc_can_send(video_dc_buffer_limit));
    CHECK(!video_dc_can_send(video_dc_buffer_limit + 1));
  }

  void test_route() {
    video_dc_route_t r;
    CHECK(!r.active() && r.ws() && !r.dc() && !r.dead());
    CHECK(!r.confirm_dc());
    CHECK(r.begin());  // 切換期兩邊都送
    CHECK(r.active() && r.ws() && r.dc() && r.route() == video_route_e::ws_and_dc);
    CHECK(r.confirm_dc());  // 連續收齊 1 秒後才停 WebSocket 影像
    CHECK(r.active() && !r.ws() && r.dc() && r.route() == video_route_e::dc);
    CHECK(!r.confirm_dc());
    CHECK(r.fallback_ws());  // 退回後這一場不再試
    CHECK(!r.active() && r.ws() && !r.dc() && r.dead());
    CHECK(!r.confirm_dc() && !r.begin());
    r.reset();
    CHECK(!r.dead() && r.begin());
  }
}  // namespace

int main() {
  test_split_and_parse();
  test_bad_packets();
  test_history();
  test_history_cap();
  test_negotiation_and_buffer();
  test_route();
  return report("rtc_video");
}
