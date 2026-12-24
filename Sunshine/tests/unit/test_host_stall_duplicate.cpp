/**
 * @file tests/unit/test_host_stall_duplicate.cpp
 * @brief §HOST-STALL：廣播端送出前補時間戳的重複幀不可以被當成新影像（src/host_stall.h）。
 */
#include <gtest/gtest.h>

#include "src/host_stall.h"

TEST(HostStallDuplicate, FilledDuplicateTimestampIsNotNewImage) {
  // 真的新影像：送出前 frame_timestamp 就在
  EXPECT_TRUE(host_stall::new_image_from_packet_timestamp(true));
  // 重複幀：送出前沒有時間戳，下面才補 ratecontrol_next_frame_start
  bool had_timestamp = false;
  had_timestamp = had_timestamp || false;  // 補時間戳不會改變先前記下的結果
  EXPECT_FALSE(host_stall::new_image_from_packet_timestamp(had_timestamp));
}
