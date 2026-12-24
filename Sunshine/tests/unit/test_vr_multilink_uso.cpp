/**
 * @file tests/unit/test_vr_multilink_uso.cpp
 * @brief §PERF-1113：VR 多連線（Windows USO）每批包數的純邏輯（src/vr/vr_multilink.h）。
 *
 * 受測函式只依賴標準函式庫；這個檔案只 include gtest 與受測標頭，可以單獨編譯執行。
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <utility>

#include <src/vr/vr_multilink.h>

namespace ml = vr::multilink;

TEST(VrMultilinkUso, BatchSizeAccountsForPrefixAndSegmentLimit) {
  // 1400 位元組的封包：65535 / 1400 = 46 包，且不超過 64 段
  EXPECT_EQ(ml::uso_batch_packets(1400, 0), 46u);
  // 加上 32 位元組的加密標頭後每包 1432：46 包會是 65872（超過 65535），只能 45 包
  EXPECT_EQ(ml::uso_batch_packets(1400, 32), 45u);
  // 1024 位元組：剛好 64 包會是 65536，比上限多 1 位元組，只能 63 包
  EXPECT_EQ(ml::uso_batch_packets(1024, 0), 63u);
  // 小封包受最多 64 段的上限
  EXPECT_EQ(ml::uso_batch_packets(100, 0), 64u);
  EXPECT_EQ(ml::uso_batch_packets(1, 0), 64u);
}

TEST(VrMultilinkUso, ExactlyAtByteLimitFits) {
  // 單包剛好等於預設上限 65535
  EXPECT_EQ(ml::uso_batch_packets(65535, 0), 1u);
  EXPECT_EQ(ml::uso_batch_packets(65530, 5), 1u);
  // 兩包剛好 2000 位元組（自訂上限）
  EXPECT_EQ(ml::uso_batch_packets(900, 100, 2000, 64), 2u);
  // 四段 64 位元組剛好等於 256，且段數也剛好等於上限
  EXPECT_EQ(ml::uso_batch_packets(60, 4, 256, 4), 4u);
}

TEST(VrMultilinkUso, OneByteOverLimitDoesNotFit) {
  // 單包就是 65536：超過一位元組，回 0
  EXPECT_EQ(ml::uso_batch_packets(65536, 0), 0u);
  // 酬載加額外位元組剛好超過一位元組
  EXPECT_EQ(ml::uso_batch_packets(65530, 6), 0u);
  EXPECT_EQ(ml::uso_batch_packets(65535, 1), 0u);
  // 2000 / 1001 = 1：兩包（2002）超過 2 位元組，只能一包
  EXPECT_EQ(ml::uso_batch_packets(900, 101, 2000, 64), 1u);
  // 256 位元組的封包在 4 段上限下只能 1 包（第二包會超過位元組上限）
  EXPECT_EQ(ml::uso_batch_packets(250, 6, 256, 4), 1u);
}

TEST(VrMultilinkUso, ZeroInputsReturnZero) {
  EXPECT_EQ(ml::uso_batch_packets(0, 0), 0u);
  EXPECT_EQ(ml::uso_batch_packets(0, 16), 0u);
  EXPECT_EQ(ml::uso_batch_packets(1000, 0, 0, 64), 0u);   // 位元組上限 0
  EXPECT_EQ(ml::uso_batch_packets(1000, 0, 65535, 0), 0u);  // 最多段數 0
  EXPECT_EQ(ml::uso_batch_packets(0, 0, 0, 0), 0u);
}

TEST(VrMultilinkUso, ExtremeValuesDoNotOverflow) {
  constexpr auto max = std::numeric_limits<std::size_t>::max();
  // 預設上限下，極大的封包大小放不進去就回 0，不會做溢位的相加或除法
  EXPECT_EQ(ml::uso_batch_packets(max, 0), 0u);
  EXPECT_EQ(ml::uso_batch_packets(max, 1), 0u);
  EXPECT_EQ(ml::uso_batch_packets(max - 1, 1), 0u);
  EXPECT_EQ(ml::uso_batch_packets(1, max), 0u);
  // 把上限放到最大：相加剛好等於 SIZE_MAX 可以一包，超過就不行
  EXPECT_EQ(ml::uso_batch_packets(max, 0, max, max), 1u);
  EXPECT_EQ(ml::uso_batch_packets(max - 1, 1, max, max), 1u);
  EXPECT_EQ(ml::uso_batch_packets(max, 1, max, max), 0u);
  // 上限都最大時，段數上限決定結果（不會因乘法溢位而亂掉）
  EXPECT_EQ(ml::uso_batch_packets(1, 0, max, max), max);
  EXPECT_EQ(ml::uso_batch_packets(1, 0, max, 3), 3u);
  EXPECT_EQ(ml::uso_batch_packets(1, 0, max, 64), 64u);
}

TEST(VrMultilinkUso, LastChunkCanBeShorterAndEveryChunkFits) {
  // 一次幀的 100 個封包（每包 1400 + 32）照每批 45 個切：45、45、10，最後一批較短
  constexpr std::size_t payload = 1400, extra = 32, total = 100;
  const auto per = ml::uso_batch_packets(payload, extra);
  ASSERT_EQ(per, 45u);
  std::size_t done = 0, chunks = 0;
  std::size_t last = 0;
  while (done < total) {
    const auto n = std::min(per, total - done);
    EXPECT_LE(n * (payload + extra), ml::k_uso_max_bytes);
    EXPECT_LE(n, ml::k_uso_max_segments);
    done += n;
    last = n;
    ++chunks;
  }
  EXPECT_EQ(done, total);
  EXPECT_EQ(chunks, 3u);
  EXPECT_EQ(last, 10u);

  // 混合不同幀大小（每幀自己的等長封包）都各自重新算，沒有一批超過位元組或段數上限
  for (const auto &[pkt, pre] : {std::pair<std::size_t, std::size_t> {1400, 32}, {1024, 0}, {800, 32}, {1200, 0}, {60, 0}}) {
    const auto n = ml::uso_batch_packets(pkt, pre);
    EXPECT_GE(n, 1u) << pkt << '+' << pre;
    EXPECT_LE(n * (pkt + pre), ml::k_uso_max_bytes) << pkt << '+' << pre;
    EXPECT_LE(n, ml::k_uso_max_segments) << pkt << '+' << pre;
  }
}
