/**
 * @file tests/unit/test_mv_packet_room.cpp
 * @brief §MV-PKT-1024：小影像封包場次的向量送出判斷與平面向量多佔片數的統計（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/mv_packet_room.h>

using namespace mv_packet_room;

namespace {
  constexpr int kDgramMax = 1200;  // VIPLE_VR_MV_DGRAM_MAX
  constexpr std::size_t kNvVideoPacket = 16;  // sizeof(NV_VIDEO_PACKET)
}  // namespace

TEST(MvPacketRoom, ClientVideoRoomMatchesCommonC) {
  EXPECT_EQ(client_video_room(1024, false), 1040);
  EXPECT_EQ(client_video_room(1024, true), 1072);
  EXPECT_EQ(client_video_room(1184, false), 1200);
  EXPECT_EQ(client_video_room(1392, true), 1440);
}

TEST(MvPacketRoom, LargePacketsFitWithoutDeclaration) {
  // 區網 1392、Tailscale 1184：跟以前一樣照送，不看 client 宣告
  EXPECT_EQ(vr_gate(1392, false, false, kDgramMax), vr_gate_e::fits);
  EXPECT_EQ(vr_gate(1184, false, false, kDgramMax), vr_gate_e::fits);
  EXPECT_EQ(vr_gate(1184, true, false, kDgramMax), vr_gate_e::fits);
  EXPECT_EQ(vr_gate(1184, false, true, kDgramMax), vr_gate_e::fits);
}

TEST(MvPacketRoom, SmallPacketsOldClientStillOff) {
  // 舊 client（沒宣告）：維持 §VR-MV-TRUNC 的行為，整場不送
  EXPECT_EQ(vr_gate(1024, false, false, kDgramMax), vr_gate_e::too_small);
  EXPECT_EQ(vr_gate(1024, true, false, kDgramMax), vr_gate_e::too_small);
  EXPECT_FALSE(vr_gate_sends(vr_gate(1024, true, false, kDgramMax)));
  // 1183 + 16 = 1199：差一個位元組也不行
  EXPECT_EQ(vr_gate(1183, false, false, kDgramMax), vr_gate_e::too_small);
}

TEST(MvPacketRoom, SmallPacketsDeclaredClientSends) {
  EXPECT_EQ(vr_gate(1024, false, true, kDgramMax), vr_gate_e::client_declared);
  EXPECT_EQ(vr_gate(1024, true, true, kDgramMax), vr_gate_e::client_declared);
  EXPECT_TRUE(vr_gate_sends(vr_gate(1024, true, true, kDgramMax)));
  // rtsp.cpp 允許的下限 128 也一樣
  EXPECT_TRUE(vr_gate_sends(vr_gate(128, false, true, kDgramMax)));
}

TEST(MvPacketRoom, DataPacketsAndExtra) {
  const std::size_t per = 1024 - kNvVideoPacket;  // 1008
  EXPECT_EQ(data_packets(0, per), 0u);
  EXPECT_EQ(data_packets(1, per), 1u);
  EXPECT_EQ(data_packets(per, per), 1u);
  EXPECT_EQ(data_packets(per + 1, per), 2u);
  EXPECT_EQ(data_packets(100, 0), 0u);
  // 剛好塞滿的那一張再接 1 B 就多一片；最後一片還有空間時接上去不多片
  EXPECT_EQ(extra_packets(per, 1, per), 1u);
  EXPECT_EQ(extra_packets(per + 1, per - 1, per), 0u);
  // 3 KB 的向量在 1024 封包大約多 3 片、在 1392 約多 2～3 片
  EXPECT_EQ(extra_packets(20000, 3000, per), data_packets(23000, per) - data_packets(20000, per));
  EXPECT_EQ(extra_packets(20000, 3000, per), 3u);
  EXPECT_EQ(extra_packets(20000, 0, per), 0u);
}

TEST(MvPacketRoom, FlatStatsAverages) {
  flat_tx_stats_t s;
  const std::size_t per = 1008;
  EXPECT_DOUBLE_EQ(s.avg_mv_bytes(), 0.0);
  EXPECT_DOUBLE_EQ(s.avg_extra_packets(), 0.0);
  s.add(20000, 3000, per);  // 20 片 → 23 片（多 3）
  s.add(per, 1, per);  // 1 片 → 2 片（多 1）
  s.add(5000, 0, per);  // 沒有向量：只算張數
  EXPECT_EQ(s.frames, 3u);
  EXPECT_EQ(s.with_mv, 2u);
  EXPECT_EQ(s.mv_bytes, 3001u);
  EXPECT_EQ(s.base_packets, 21u);
  EXPECT_EQ(s.extra_packets, 4u);
  EXPECT_DOUBLE_EQ(s.avg_mv_bytes(), 1500.5);
  EXPECT_DOUBLE_EQ(s.avg_base_packets(), 10.5);
  EXPECT_DOUBLE_EQ(s.avg_extra_packets(), 2.0);
}

TEST(MvPacketRoom, FlatStatsWindow) {
  flat_tx_stats_t s;
  EXPECT_FALSE(s.due(1000, 30000));  // 第一次只記起點
  EXPECT_FALSE(s.due(30999, 30000));
  EXPECT_TRUE(s.due(31000, 30000));
  s.add(100, 50, 1008);
  s.reset(31000);
  EXPECT_EQ(s.frames, 0u);
  EXPECT_EQ(s.with_mv, 0u);
  EXPECT_FALSE(s.due(60999, 30000));
  EXPECT_TRUE(s.due(61000, 30000));
}
