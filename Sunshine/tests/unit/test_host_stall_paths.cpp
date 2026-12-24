/**
 * @file tests/unit/test_host_stall_paths.cpp
 * @brief §HOST-STALL：各編碼路徑的填值規則（src/host_stall.h，純函式）。
 */
#include <gtest/gtest.h>

#include <optional>

#include "src/host_stall.h"

namespace {
  namespace hs = host_stall;
  constexpr std::int64_t k_ms = 1'000'000;
  constexpr std::int64_t k_period = hs::frame_period_ns(144, 0, 1);

  hs::frame_record_t make_frame(std::int64_t idx, std::int64_t present_ns) {
    hs::frame_record_t r;
    r.frame_index = idx;
    r.new_image = true;
    r.period_ns = k_period;
    r.present_ns = present_ns;
    r.ready_ns = present_ns + 1 * k_ms;
    r.convert_end_ns = r.ready_ns + 500 * 1000;
    r.encode_start_ns = r.convert_end_ns + 100 * 1000;
    r.encode_end_ns = r.encode_start_ns + 4 * k_ms;
    r.pop_ns = r.encode_end_ns + 200 * 1000;
    r.first_send_ns = r.pop_ns + 800 * 1000;
    r.send_end_ns = r.first_send_ns + 1500 * 1000;
    return r;
  }

  void delay_from(hs::frame_record_t &r, hs::stage_e stage, std::int64_t delay_ns) {
    switch (stage) {
      case hs::stage_e::capture:
        r.ready_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::convert:
        r.convert_end_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::pre_encode:
        r.encode_start_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::encode:
        r.encode_end_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::queue:
        r.pop_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::packetize:
        r.first_send_ns += delay_ns;
        [[fallthrough]];
      case hs::stage_e::send:
        r.send_end_ns += delay_ns;
        break;
      default:
        break;
    }
  }

  struct fake_packet_t {
    std::optional<hs::clock::time_point> ready_timestamp;
    std::optional<hs::clock::time_point> convert_end_timestamp;
  };

  hs::packet_stage_t stage_from_frame(const hs::frame_record_t &r, bool had_timestamp = true) {
    hs::packet_stage_t p;
    p.had_timestamp = had_timestamp;
    p.pose_fallback = r.pose_fallback;
    p.present_ns = r.present_ns;
    p.ready_ns = r.ready_ns;
    p.convert_end_ns = r.convert_end_ns;
    p.encode_start_ns = r.encode_start_ns;
    p.encode_end_ns = r.encode_end_ns;
    p.period_ns = r.period_ns;
    return p;
  }
}  // namespace

// 新影像才帶 present／ready／convert；重複幀、重送、補關鍵幀沿用上一張時三個時間點一律歸零
TEST(HostStallPaths, CaptureStageOnlyForNewImage) {
  const auto stage = hs::capture_stage(true, 10, 20, 30);
  EXPECT_EQ(stage.present_ns, 10);
  EXPECT_EQ(stage.ready_ns, 20);
  EXPECT_EQ(stage.convert_end_ns, 30);

  const auto dup = hs::capture_stage(false, 10, 20, 30);
  EXPECT_EQ(dup.present_ns, 0);
  EXPECT_EQ(dup.ready_ns, 0);
  EXPECT_EQ(dup.convert_end_ns, 0);
}

// make_encode_pending：事件旗標與時間點一起決定；沒有新影像時不能把上一張的時間值帶進來
TEST(HostStallPaths, MakePendingResetsTimesWithoutNewImage) {
  hs::recorder_t rec;
  const auto p = hs::make_encode_pending(&rec, true, 11, 22, 33, 44, 900, true, true);
  EXPECT_EQ(p.log, &rec);
  EXPECT_EQ(p.present_ns, 11);
  EXPECT_EQ(p.ready_ns, 22);
  EXPECT_EQ(p.convert_end_ns, 33);
  EXPECT_EQ(p.period_ns, 44);
  EXPECT_EQ(p.applied_kbps, 900);
  EXPECT_EQ(p.flags, hs::k_flag_new_image | hs::k_flag_bitrate_changed | hs::k_flag_pose_fallback);
  EXPECT_FALSE(p.published);

  const auto dup = hs::make_encode_pending(&rec, false, 11, 22, 33, 44, 900, false, false);
  EXPECT_EQ(dup.present_ns, 0);
  EXPECT_EQ(dup.ready_ns, 0);
  EXPECT_EQ(dup.convert_end_ns, 0);
  EXPECT_EQ(dup.period_ns, 44);
  EXPECT_EQ(dup.flags, 0u);
}

// 封包後備欄位：有值才放進封包，沒有新影像時清空（不可以留著上一張的舊值）
TEST(HostStallPaths, PacketStageTimesSetAndClear) {
  fake_packet_t packet;
  packet.ready_timestamp = hs::clock::time_point {std::chrono::seconds {99}};
  packet.convert_end_timestamp = hs::clock::time_point {std::chrono::seconds {98}};

  const auto fresh = hs::make_encode_pending(nullptr, true, 5, 12345, 67890, k_period, 0, false, false);
  hs::fill_packet_stage_times(packet, fresh);
  ASSERT_TRUE(packet.ready_timestamp.has_value());
  ASSERT_TRUE(packet.convert_end_timestamp.has_value());
  EXPECT_EQ(hs::to_ns(*packet.ready_timestamp), 12345);
  EXPECT_EQ(hs::to_ns(*packet.convert_end_timestamp), 67890);

  const auto dup = hs::make_encode_pending(nullptr, false, 5, 12345, 67890, k_period, 0, false, false);
  hs::fill_packet_stage_times(packet, dup);
  EXPECT_FALSE(packet.ready_timestamp.has_value());
  EXPECT_FALSE(packet.convert_end_timestamp.has_value());
}

// 一卡一眼的管線工作執行緒拿到的是呼叫端當下那張的複本：published 重新起算，之後主執行緒換值也不影響
TEST(HostStallPaths, CopyPendingForWorkerIsIndependentSnapshot) {
  auto src = hs::make_encode_pending(nullptr, true, 1, 2, 3, 4, 500, true, false);
  src.published = true;
  const auto copy = hs::copy_pending_for_worker(src);
  EXPECT_FALSE(copy.published);
  EXPECT_EQ(copy.present_ns, 1);
  EXPECT_EQ(copy.ready_ns, 2);
  EXPECT_EQ(copy.convert_end_ns, 3);
  EXPECT_EQ(copy.period_ns, 4);
  EXPECT_EQ(copy.applied_kbps, 500);
  EXPECT_EQ(copy.flags, hs::k_flag_new_image | hs::k_flag_bitrate_changed);

  src.ready_ns = 999;
  src.flags = 0;
  src.present_ns = 888;
  EXPECT_EQ(copy.ready_ns, 2);
  EXPECT_EQ(copy.present_ns, 1);
  EXPECT_EQ(copy.flags, hs::k_flag_new_image | hs::k_flag_bitrate_changed);
}

// publish_encode 會標 published（即使沒有記錄器），有記錄器時欄位完整寫進環狀緩衝
TEST(HostStallPaths, PublishMarksPublishedAndWritesRing) {
  hs::recorder_t rec;
  auto pending = hs::make_encode_pending(&rec, true, 10, 20, 30, 40, 750, false, true);
  hs::publish_encode(pending, 7, 55, 66);
  EXPECT_TRUE(pending.published);
  hs::recorder_t::encode_values_t v {};
  ASSERT_TRUE(rec.load_encode(7, v));
  EXPECT_EQ(v.present_ns, 10);
  EXPECT_EQ(v.ready_ns, 20);
  EXPECT_EQ(v.convert_end_ns, 30);
  EXPECT_EQ(v.encode_start_ns, 55);
  EXPECT_EQ(v.encode_end_ns, 66);
  EXPECT_EQ(v.period_ns, 40);
  EXPECT_EQ(v.applied_kbps, 750);
  EXPECT_EQ(v.flags, hs::k_flag_new_image | hs::k_flag_pose_fallback);

  auto no_log = hs::make_encode_pending(nullptr, true, 1, 2, 3, 4, 5, false, false);
  hs::publish_encode(no_log, 9, 10, 11);
  EXPECT_TRUE(no_log.published);
}

// 環狀紀錄套進本幀：欄位與事件旗標一起覆蓋，bitrate 缺值時用套用碼率補
TEST(HostStallPaths, ApplyEncodeValuesCopiesFieldsAndFlags) {
  hs::recorder_t::encode_values_t enc {};
  enc.present_ns = 100;
  enc.ready_ns = 200;
  enc.convert_end_ns = 300;
  enc.encode_start_ns = 400;
  enc.encode_end_ns = 500;
  enc.period_ns = 600;
  enc.applied_kbps = 777;
  enc.flags = hs::k_flag_new_image | hs::k_flag_bitrate_changed | hs::k_flag_pose_fallback;

  hs::frame_record_t cur {};
  hs::apply_encode_values(cur, enc);
  EXPECT_EQ(cur.present_ns, 100);
  EXPECT_EQ(cur.ready_ns, 200);
  EXPECT_EQ(cur.convert_end_ns, 300);
  EXPECT_EQ(cur.encode_start_ns, 400);
  EXPECT_EQ(cur.encode_end_ns, 500);
  EXPECT_EQ(cur.period_ns, 600);
  EXPECT_EQ(cur.bitrate_kbps, 777);
  EXPECT_TRUE(cur.new_image);
  EXPECT_TRUE(cur.bitrate_changed);
  EXPECT_TRUE(cur.pose_fallback);

  hs::frame_record_t with_bitrate {};
  with_bitrate.bitrate_kbps = 1234;
  hs::apply_encode_values(with_bitrate, enc);
  EXPECT_EQ(with_bitrate.bitrate_kbps, 1234);

  // 重複幀的紀錄（各時間點 0、沒有 new_image）要覆蓋掉本幀先前帶進來的值
  enc.flags = 0;
  enc.present_ns = enc.ready_ns = enc.convert_end_ns = 0;
  enc.encode_start_ns = enc.encode_end_ns = 0;
  hs::apply_encode_values(cur, enc);
  EXPECT_FALSE(cur.new_image);
  EXPECT_FALSE(cur.bitrate_changed);
  EXPECT_FALSE(cur.pose_fallback);
  EXPECT_EQ(cur.ready_ns, 0);
  EXPECT_EQ(cur.convert_end_ns, 0);
}

// 封包自帶完整時間點（含 ready／convert）時，後備分類也能確定歸段，不會變成 uncertain
TEST(HostStallPaths, PacketFallbackWithStageTimesIsCertain) {
  const auto prev = make_frame(10, 1'000 * k_ms);
  auto cur = make_frame(11, prev.present_ns + k_period);
  delay_from(cur, hs::stage_e::encode, 50 * k_ms);

  hs::frame_record_t rec_prev {};
  hs::frame_record_t rec_cur {};
  rec_prev.frame_index = prev.frame_index;
  rec_cur.frame_index = cur.frame_index;
  rec_prev.pop_ns = prev.pop_ns;
  rec_prev.first_send_ns = prev.first_send_ns;
  rec_prev.send_end_ns = prev.send_end_ns;
  rec_cur.pop_ns = cur.pop_ns;
  rec_cur.first_send_ns = cur.first_send_ns;
  rec_cur.send_end_ns = cur.send_end_ns;
  hs::apply_packet_stage(rec_prev, stage_from_frame(prev));
  hs::apply_packet_stage(rec_cur, stage_from_frame(cur));

  const auto v = hs::classify(rec_prev, rec_cur);
  ASSERT_TRUE(v.stall);
  EXPECT_FALSE(v.uncertain);
  EXPECT_EQ(v.stage, hs::stage_e::encode);
}

// 真的沒有 ready／convert 資料（封包沒帶）才回 uncertain，而且範圍到第一個超標邊界
TEST(HostStallPaths, PacketFallbackOnlyUncertainWhenStageDataMissing) {
  const auto prev = make_frame(20, 2'000 * k_ms);
  auto cur = make_frame(21, prev.present_ns + k_period);
  delay_from(cur, hs::stage_e::encode, 50 * k_ms);

  auto missing_early = [](const hs::frame_record_t &src, const hs::frame_record_t &base) {
    hs::frame_record_t out {};
    out.frame_index = src.frame_index;
    out.pop_ns = base.pop_ns;
    out.first_send_ns = base.first_send_ns;
    out.send_end_ns = base.send_end_ns;
    auto stage = stage_from_frame(src);
    stage.ready_ns = 0;
    stage.convert_end_ns = 0;
    hs::apply_packet_stage(out, stage);
    return out;
  };
  const auto rec_prev = missing_early(prev, prev);
  const auto rec_cur = missing_early(cur, cur);
  const auto v = hs::classify(rec_prev, rec_cur);
  ASSERT_TRUE(v.stall);
  EXPECT_TRUE(v.uncertain);
  EXPECT_EQ(v.stage, hs::stage_e::none);
  EXPECT_EQ(v.stage_first, hs::stage_e::capture);
  EXPECT_EQ(v.stage_last, hs::stage_e::encode);

  // stream.cpp 印的是 observe() 的結果：不確定與範圍要一起帶出來
  hs::recorder_t log;
  EXPECT_FALSE(log.observe(rec_prev).stall);
  const auto obs = log.observe(rec_cur);
  ASSERT_TRUE(obs.stall);
  EXPECT_TRUE(obs.uncertain);
  EXPECT_EQ(obs.stage_first, hs::stage_e::capture);
  EXPECT_EQ(obs.stage_last, hs::stage_e::encode);

  // 真的沒有 encode 時間點，範圍延伸到 queue
  auto no_encode = stage_from_frame(cur);
  no_encode.encode_start_ns = 0;
  no_encode.encode_end_ns = 0;
  hs::frame_record_t rec_no_enc {};
  rec_no_enc.frame_index = cur.frame_index;
  rec_no_enc.pop_ns = cur.pop_ns;
  rec_no_enc.first_send_ns = cur.first_send_ns;
  rec_no_enc.send_end_ns = cur.send_end_ns;
  hs::apply_packet_stage(rec_no_enc, no_encode);
  hs::frame_record_t rec_prev2 {};
  rec_prev2.frame_index = prev.frame_index;
  rec_prev2.pop_ns = prev.pop_ns;
  rec_prev2.first_send_ns = prev.first_send_ns;
  rec_prev2.send_end_ns = prev.send_end_ns;
  hs::apply_packet_stage(rec_prev2, stage_from_frame(prev));
  const auto v2 = hs::classify(rec_prev2, rec_no_enc);
  ASSERT_TRUE(v2.stall);
  EXPECT_TRUE(v2.uncertain);
  EXPECT_EQ(v2.stage_first, hs::stage_e::pre_encode);
  EXPECT_EQ(v2.stage_last, hs::stage_e::queue);
}

// 重複幀（送出前沒有時間戳）就算封包欄位有值也不能被當成新影像
TEST(HostStallPaths, DuplicatePacketNeverNewImage) {
  hs::frame_record_t prev {};
  hs::frame_record_t cur {};
  prev.frame_index = 30;
  cur.frame_index = 31;
  prev.pop_ns = 1;
  prev.first_send_ns = 2;
  prev.send_end_ns = 3;
  cur.pop_ns = 4;
  cur.first_send_ns = 5;
  cur.send_end_ns = 6;
  const auto prev_frame = make_frame(30, 3'000 * k_ms);
  auto cur_frame = make_frame(31, prev_frame.present_ns + k_period);
  delay_from(cur_frame, hs::stage_e::encode, 50 * k_ms);
  hs::apply_packet_stage(prev, stage_from_frame(prev_frame, true));
  hs::apply_packet_stage(cur, stage_from_frame(cur_frame, false));
  EXPECT_FALSE(cur.new_image);
  EXPECT_FALSE(hs::classify(prev, cur).stall);
}

// 封包時間點套用時會清掉上一張留下的欄位（bitrate_changed／pose／時間點）
TEST(HostStallPaths, ApplyPacketStageResetsOldFields) {
  hs::frame_record_t cur {};
  cur.new_image = true;
  cur.bitrate_changed = true;
  cur.pose_fallback = true;
  cur.present_ns = cur.ready_ns = cur.convert_end_ns = 999;
  cur.encode_start_ns = cur.encode_end_ns = 999;
  hs::packet_stage_t p {};
  p.had_timestamp = true;
  hs::apply_packet_stage(cur, p);
  EXPECT_TRUE(cur.new_image);
  EXPECT_FALSE(cur.bitrate_changed);
  EXPECT_FALSE(cur.pose_fallback);
  EXPECT_EQ(cur.present_ns, 0);
  EXPECT_EQ(cur.ready_ns, 0);
  EXPECT_EQ(cur.convert_end_ns, 0);
  EXPECT_EQ(cur.encode_start_ns, 0);
  EXPECT_EQ(cur.encode_end_ns, 0);
}

// 可選時間點換算：空的回 0，有值的四捨五入一致（同 to_ns）
TEST(HostStallPaths, OptionalTimePointHelpers) {
  EXPECT_EQ(hs::optional_to_ns(std::nullopt), 0);
  const auto tp = hs::clock::time_point {std::chrono::nanoseconds {123456}};
  EXPECT_EQ(hs::optional_to_ns(std::optional<hs::clock::time_point> {tp}), 123456);
  EXPECT_FALSE(hs::optional_time_point(0).has_value());
  EXPECT_FALSE(hs::optional_time_point(-5).has_value());
  const auto back = hs::optional_time_point(123456);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(hs::to_ns(*back), 123456);
}
