/**
 * @file tests/unit/test_xfer_chunk.cpp
 * @brief §XFER-CHUNK：分段上傳的純邏輯（src/xfer_chunk.h）。
 *
 * 段的連續性、斷線後續傳、收尾核對、閒置逾時、查詢參數解析。只依賴標頭，
 * 可獨立編譯：scripts/ut/ut_build.cmd test_xfer_chunk。
 */
#include "../tests_common.h"

#include <src/xfer_chunk.h>

#include <cstdint>
#include <string>

namespace xc = xfer_chunk;

namespace {
  constexpr std::uint64_t MiB = 1024 * 1024;

  /// 模擬 manager 一段的流程：檢查、佔住、寫 written 位元組、結束
  xc::begin_result send(xc::progress_t &p, std::uint64_t offset, std::uint64_t len, std::uint64_t written) {
    const auto r = xc::check_begin(p, offset, len);
    if (r == xc::begin_result::ok) {
      p.in_flight = true;
      xc::commit(p, written);
    }
    return r;
  }
}  // namespace

TEST(XferChunk, SequentialSegmentsThenFinish) {
  xc::progress_t p;
  p.declared = 20 * MiB;
  EXPECT_EQ(send(p, 0, 8 * MiB, 8 * MiB), xc::begin_result::ok);
  EXPECT_EQ(send(p, 8 * MiB, 8 * MiB, 8 * MiB), xc::begin_result::ok);
  EXPECT_EQ(send(p, 16 * MiB, 4 * MiB, 4 * MiB), xc::begin_result::ok);
  EXPECT_EQ(p.next, 20 * MiB);
  EXPECT_EQ(p.segments, 3u);
  EXPECT_EQ(xc::check_finish(p, 20 * MiB), xc::finish_result::ok);
}

TEST(XferChunk, OffsetMustBeContiguous) {
  xc::progress_t p;
  p.declared = 24 * MiB;
  EXPECT_EQ(send(p, 0, 8 * MiB, 8 * MiB), xc::begin_result::ok);
  // 跳段、重送已收過的段、從中間開始都不行；client 要從 next 接著送
  EXPECT_EQ(xc::check_begin(p, 16 * MiB, 8 * MiB), xc::begin_result::offset_mismatch);
  EXPECT_EQ(xc::check_begin(p, 0, 8 * MiB), xc::begin_result::offset_mismatch);
  EXPECT_EQ(xc::check_begin(p, 8 * MiB - 1, 8 * MiB), xc::begin_result::offset_mismatch);
  EXPECT_EQ(p.next, 8 * MiB);
}

TEST(XferChunk, DisconnectMidSegmentResumesFromWrittenBytes) {
  xc::progress_t p;
  p.declared = 16 * MiB;
  EXPECT_EQ(send(p, 0, 8 * MiB, 8 * MiB), xc::begin_result::ok);
  // 第二段只寫了 3 MiB 連線就斷了：已寫入的照算
  EXPECT_EQ(send(p, 8 * MiB, 8 * MiB, 3 * MiB), xc::begin_result::ok);
  EXPECT_EQ(p.next, 11 * MiB);
  // client 重送整段（以為 server 什麼都沒收到）→ 位移對不上，回 next
  EXPECT_EQ(xc::check_begin(p, 8 * MiB, 8 * MiB), xc::begin_result::offset_mismatch);
  // 從 next 補後面 5 MiB
  EXPECT_EQ(send(p, 11 * MiB, 5 * MiB, 5 * MiB), xc::begin_result::ok);
  EXPECT_EQ(xc::check_finish(p, 16 * MiB), xc::finish_result::ok);
}

TEST(XferChunk, OneRequestAtATime) {
  xc::progress_t p;
  p.in_flight = true;
  EXPECT_EQ(xc::check_begin(p, 0, MiB), xc::begin_result::busy);
  EXPECT_EQ(xc::check_finish(p, 0), xc::finish_result::busy);
}

TEST(XferChunk, SizeLimits) {
  xc::progress_t p;
  // 單段上限
  EXPECT_EQ(xc::check_begin(p, 0, xc::k_max_segment_bytes), xc::begin_result::ok);
  EXPECT_EQ(xc::check_begin(p, 0, xc::k_max_segment_bytes + 1), xc::begin_result::too_large);
  // 宣告的段大小一定在上限內
  EXPECT_LE(xc::k_segment_bytes, xc::k_max_segment_bytes);
  // 有宣告大小：不可超過
  p.declared = 10 * MiB;
  EXPECT_EQ(xc::check_begin(p, 0, 10 * MiB), xc::begin_result::ok);
  EXPECT_EQ(xc::check_begin(p, 0, 10 * MiB + 1), xc::begin_result::too_large);
  // 沒宣告大小：用剩餘空間推出來的上限
  xc::progress_t q;
  q.cap = 5 * MiB;
  EXPECT_EQ(xc::check_begin(q, 0, 5 * MiB), xc::begin_result::ok);
  EXPECT_EQ(xc::check_begin(q, 0, 5 * MiB + 1), xc::begin_result::too_large);
  // 有宣告大小時不看 cap
  xc::progress_t r;
  r.declared = 9 * MiB;
  r.cap = MiB;
  EXPECT_EQ(xc::check_begin(r, 0, 8 * MiB), xc::begin_result::ok);
}

TEST(XferChunk, OffsetOverflowIsRejected) {
  xc::progress_t p;
  p.next = UINT64_MAX - 10;
  EXPECT_EQ(xc::check_begin(p, UINT64_MAX - 10, 100), xc::begin_result::too_large);
}

TEST(XferChunk, EmptyFirstSegmentForZeroByteFile) {
  xc::progress_t p;
  EXPECT_EQ(send(p, 0, 0, 0), xc::begin_result::ok);
  EXPECT_EQ(p.next, 0u);
  EXPECT_EQ(xc::check_finish(p, 0), xc::finish_result::ok);
}

TEST(XferChunk, FinishChecksLength) {
  xc::progress_t p;
  p.declared = 16 * MiB;
  EXPECT_EQ(send(p, 0, 8 * MiB, 8 * MiB), xc::begin_result::ok);
  EXPECT_EQ(xc::check_finish(p, 16 * MiB), xc::finish_result::length_mismatch);
  EXPECT_EQ(xc::check_finish(p, 8 * MiB), xc::finish_result::short_of_declared);
  // 沒宣告大小：只要 client 說的總長等於收到的
  xc::progress_t u;
  EXPECT_EQ(send(u, 0, 3 * MiB, 3 * MiB), xc::begin_result::ok);
  EXPECT_EQ(xc::check_finish(u, 3 * MiB), xc::finish_result::ok);
  EXPECT_EQ(xc::check_finish(u, 4 * MiB), xc::finish_result::length_mismatch);
}

TEST(XferChunk, NothingAfterFinish) {
  xc::progress_t p;
  p.finished = true;
  EXPECT_EQ(xc::check_begin(p, 0, 0), xc::begin_result::finished);
  EXPECT_EQ(xc::check_finish(p, 0), xc::finish_result::finished);
}

TEST(XferChunk, IdleTimeout) {
  using clock = std::chrono::steady_clock;
  xc::progress_t p;
  const auto t0 = clock::now();
  EXPECT_FALSE(xc::idle_expired(p, t0, t0 + std::chrono::seconds(119)));
  EXPECT_TRUE(xc::idle_expired(p, t0, t0 + std::chrono::seconds(121)));
  // 有請求在寫時不算閒置（那一段由 HTTP 層的逾時管）
  p.in_flight = true;
  EXPECT_FALSE(xc::idle_expired(p, t0, t0 + std::chrono::hours(1)));
  // 已收尾的不收
  p.in_flight = false;
  p.finished = true;
  EXPECT_FALSE(xc::idle_expired(p, t0, t0 + std::chrono::hours(1)));
}

TEST(XferChunk, ParseU64) {
  std::uint64_t v = 7;
  EXPECT_TRUE(xc::parse_u64("0", v));
  EXPECT_EQ(v, 0u);
  EXPECT_TRUE(xc::parse_u64("8388608", v));
  EXPECT_EQ(v, 8388608u);
  EXPECT_TRUE(xc::parse_u64("18446744073709551615", v));
  EXPECT_EQ(v, UINT64_MAX);
  v = 7;
  EXPECT_FALSE(xc::parse_u64("18446744073709551616", v));  // 溢位
  EXPECT_FALSE(xc::parse_u64("", v));
  EXPECT_FALSE(xc::parse_u64("-1", v));
  EXPECT_FALSE(xc::parse_u64("+1", v));
  EXPECT_FALSE(xc::parse_u64("1 ", v));
  EXPECT_FALSE(xc::parse_u64("0x10", v));
  EXPECT_FALSE(xc::parse_u64("000000000000000000001", v));  // 超過 20 位
  EXPECT_EQ(v, 7u);  // 失敗時不改
}

TEST(XferChunk, TempNameIsUnguessable) {
  // 36^24 ≈ 2^124：至少要有 96 位元的亂數，別人才猜不到暫存檔名、搶不了先建同名檔或連結
  double bits = 0;
  for (std::size_t i = 0; i < xc::k_temp_random_len; ++i) {
    bits += 5.16;  // log2(36)
  }
  EXPECT_GE(bits, 96.0);
  EXPECT_EQ(xc::k_temp_alphabet.size(), 36u);
}
