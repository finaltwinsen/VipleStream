/**
 * @file tests/unit/test_audio_heartbeat.cpp
 * @brief §LOGFIX-1215 LD-038／LD-007：音訊心跳（0x5512）的線上格式與送出端丟包 log 的節流。
 */
#include "../tests_common.h"

#include <cstring>
#include <src/audio_heartbeat.h>

TEST(AudioHeartbeat, WireLayoutIsLittleEndianAndVersioned) {
  audio_hb::report_t r;
  r.flags = audio_hb::flag_quic | audio_hb::flag_continuous;
  r.capture_state = audio_hb::capture_running;
  r.tick_age_ms = 0x1234;
  r.last_rtp_seq = 0xBEEF;
  r.encoded = 0x01020304;
  r.to_quic = 0x11121314;
  r.quic_refused = 5;
  r.udp = 6;
  r.dropped = 7;
  r.quic_left = 0xA1A2A3A4;

  std::uint8_t out[audio_hb::wire_size + 4];
  std::memset(out, 0xEE, sizeof(out));
  audio_hb::encode(r, out);

  EXPECT_EQ(audio_hb::wire_size, 32u);
  EXPECT_EQ(out[0], 1);  // 版本
  EXPECT_EQ(out[1], 0x05);
  EXPECT_EQ(out[2], 1);
  EXPECT_EQ(out[3], 0);
  EXPECT_EQ(out[4], 0x34);
  EXPECT_EQ(out[5], 0x12);
  EXPECT_EQ(out[6], 0xEF);
  EXPECT_EQ(out[7], 0xBE);
  const std::uint8_t encoded[] = {0x04, 0x03, 0x02, 0x01};
  EXPECT_EQ(std::memcmp(out + 8, encoded, 4), 0);
  const std::uint8_t to_quic[] = {0x14, 0x13, 0x12, 0x11};
  EXPECT_EQ(std::memcmp(out + 12, to_quic, 4), 0);
  EXPECT_EQ(out[16], 5);
  EXPECT_EQ(out[20], 6);
  EXPECT_EQ(out[24], 7);
  const std::uint8_t left[] = {0xA4, 0xA3, 0xA2, 0xA1};
  EXPECT_EQ(std::memcmp(out + 28, left, 4), 0);
  // 不可以寫超過 wire_size
  EXPECT_EQ(out[audio_hb::wire_size], 0xEE);
}

TEST(AudioHeartbeat, ClampAge) {
  EXPECT_EQ(audio_hb::clamp_age_ms(-5), 0);
  EXPECT_EQ(audio_hb::clamp_age_ms(0), 0);
  EXPECT_EQ(audio_hb::clamp_age_ms(2999), 2999);
  EXPECT_EQ(audio_hb::clamp_age_ms(65535), 65535);
  EXPECT_EQ(audio_hb::clamp_age_ms(10000000), 65535);
}

TEST(AudioHeartbeat, LeftQueueNeverNegative) {
  EXPECT_EQ(audio_hb::left_queue(1000, 100, 50), 850u);
  EXPECT_EQ(audio_hb::left_queue(0, 0, 0), 0u);
  // 計數不是同一瞬間讀的，偶爾會「淘汰＋還在佇列」比入隊多：夾成 0，不可以繞回成天文數字
  EXPECT_EQ(audio_hb::left_queue(10, 8, 5), 0u);
}

TEST(AudioHeartbeat, DropLogFirstImmediatelyThenEveryTenSeconds) {
  audio_hb::drop_log_t d;
  EXPECT_FALSE(d.due(0, 1000));  // 沒丟包不印
  EXPECT_TRUE(d.due(1, 1000));  // 第一次馬上印
  EXPECT_FALSE(d.due(1, 2000));  // 數字沒變不印
  EXPECT_FALSE(d.due(500, 5000));  // 還在丟，但不到 10 秒
  EXPECT_TRUE(d.due(900, 11000));  // 滿 10 秒，帶累計數印一次
  EXPECT_EQ(d.logged_total, 900u);
  EXPECT_FALSE(d.due(900, 60000));  // 之後沒有再丟就不印
  EXPECT_TRUE(d.due(901, 60000));  // 隔很久又丟：馬上印
}
