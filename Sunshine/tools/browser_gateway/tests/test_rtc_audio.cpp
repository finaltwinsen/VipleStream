/**
 * @file test_rtc_audio.cpp
 * @brief §BROWSER-COMPAT 沒有 H.264 WebRTC 時的 audioOnly 協商、DataChannel 聲音路線與退避。
 */
#include "audio_pack.h"
#include "check.h"
#include "rate_control.h"
#include "rtc_audio.h"

using namespace gw;

namespace {
  bytes_t packet(uint16_t seq) {
    bytes_t b(audio_header_size + 8 + 480, static_cast<uint8_t>(seq));
    b[0] = 4;
    b[1] = audio_clock_flag;
    b[2] = static_cast<uint8_t>(seq);
    b[3] = static_cast<uint8_t>(seq >> 8);
    b[4] = static_cast<uint8_t>(seq * 10);
    b[5] = static_cast<uint8_t>(seq * 10 >> 8);
    return b;
  }

  void test_negotiation() {
    // 舊頁面：不帶 audioOnly，影像有 H.264 才收
    CHECK(rtc_answer_accepted(false, true));
    CHECK(!rtc_answer_audio_only(false, true));
    CHECK(!rtc_answer_accepted(false, false));
    CHECK(!rtc_answer_audio_only(false, false));
    // 新頁面：沒有 H.264 時帶 audioOnly:true，留著只有 DataChannel 的連線
    CHECK(rtc_answer_accepted(true, false));
    CHECK(rtc_answer_audio_only(true, false));
    // 兩邊都談成影像時仍走原本的直連，不進 audioOnly
    CHECK(rtc_answer_accepted(true, true));
    CHECK(!rtc_answer_audio_only(true, true));
  }

  void test_route() {
    audio_only_route_t r;
    CHECK(!r.active() && r.ws() && !r.dc());
    r.begin();  // 切換期：WebSocket 與 DataChannel 兩邊都送，頁面照序號去重
    CHECK(r.active() && r.ws() && r.dc() && r.route() == audio_route_e::ws_and_dc);
    CHECK(r.confirm_dc());  // 通道開了而且真的收到聲音才停 WebSocket 的聲音
    CHECK(r.active() && !r.ws() && r.dc() && r.route() == audio_route_e::dc);
    CHECK(!r.confirm_dc());
    // 通道斷掉或 500 ms 沒收到：退回 WebSocket，不能自己再切回 DataChannel
    CHECK(r.fallback_ws());
    CHECK(!r.active() && r.ws() && !r.dc() && r.route() == audio_route_e::ws);
    CHECK(!r.confirm_dc());
    CHECK(!r.fallback_ws());
    r.begin();  // 重新連線（退避後的新 PeerConnection）
    CHECK(r.active() && r.ws() && r.dc());
    r.stop();
    CHECK(!r.active() && r.ws() && !r.dc());
  }

  void test_dc_redundancy() {
    audio_pack_t pack;
    audio_spare_t spare;
    const uint64_t now = 1000;
    CHECK(spare.count(now, 15000) == 1u);  // 沒有 RTP 報告時也至少帶一包
    bytes_t b;
    for (uint16_t seq = 1; seq <= 5; ++seq) {
      b = pack.pack(packet(seq), spare.count(now, 15000), now + seq * 10);
    }
    // 第 5 包帶第 2 包（往前 3 包）：DataChannel 不重傳，掉一包靠後面的封包補回來
    CHECK((b[1] >> 4) == 1u);
    const size_t at = audio_header_size + 4;
    CHECK((b[audio_header_size] | (b[audio_header_size + 1] << 8)) == 488u);
    CHECK(b[audio_header_size + 2] == 3u);
    CHECK((b[0] == 4) && ((b[1] & 0x0F) == audio_clock_flag));
    CHECK(b.size() > at + 480);
  }

  void test_backoff() {
    // 只有 audioOnly 失敗時 never_connected 傳 false：15、30、60、120 秒退避，不來回一直切
    rtc_retry_t retry;
    CHECK(retry.on_dropped(1000, false) == 15000);
    CHECK(retry.on_dropped(16000, false) == 30000);
    CHECK(retry.on_dropped(46000, false) == 60000);
    CHECK(retry.on_dropped(106000, false) == 120000);
  }

  // 主機安靜一陣子：先改回兩邊都送，再收到就再證實一次
  void test_recheck() {
    audio_only_route_t r;
    r.recheck();
    CHECK(!r.dc());
    r.begin();
    CHECK(r.confirm_dc());
    r.recheck();
    CHECK(r.ws() && r.dc());
    CHECK(r.confirm_dc());
    CHECK(!r.ws() && r.dc());
    CHECK(r.fallback_ws());
    r.recheck();
    CHECK(r.ws() && !r.dc());
  }
}  // namespace

int main() {
  test_negotiation();
  test_route();
  test_recheck();
  test_dc_redundancy();
  test_backoff();
  return report("rtc_audio");
}
