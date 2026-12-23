/**
 * @file tests/unit/test_busy_slot.cpp
 * @brief Test src/busy_slot.h（§SHUTDOWN-BUSY：強制結束時印出每條伺服器執行緒正在處理的請求）。
 */
#include "../tests_common.h"

#include <src/busy_slot.h>

using namespace busy_slot;

TEST(BusySlot, IdleIsEmpty) {
  const slot_t slot {"test"};
  EXPECT_EQ(describe(slot, 1000), "");
  EXPECT_EQ(describe_all(1000), "none");
}

TEST(BusySlot, ScopeSetsAndRestores) {
  slot_t slot {"test"};
  {
    const scope_t outer {slot, "^/launch$", 1000};
    EXPECT_EQ(describe(slot, 4500), "test ^/launch$ 3500ms");
    {
      const scope_t inner {slot, "nested", 5000};
      EXPECT_EQ(describe(slot, 5010), "test nested 10ms");
    }
    // 巢狀結束後還原成外層，時間照外層算
    EXPECT_EQ(describe(slot, 6000), "test ^/launch$ 5000ms");
    EXPECT_EQ(outer.elapsed_ms(6000), 5000);
  }
  EXPECT_EQ(describe(slot, 7000), "");
}

TEST(BusySlot, DescribeAllListsBusyServers) {
  const scope_t web {confighttp, "^/api/covers/upload$", 100};
  EXPECT_EQ(describe_all(200), "confighttp ^/api/covers/upload$ 100ms");
  const scope_t cmd {rtsp, "ANNOUNCE", 150};
  EXPECT_EQ(describe_all(200), "confighttp ^/api/covers/upload$ 100ms; rtsp ANNOUNCE 50ms");
}
