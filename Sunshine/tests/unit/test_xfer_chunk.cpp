/**
 * @file tests/unit/test_xfer_chunk.cpp
 * @brief §XFER-CHUNK：分段上傳的純邏輯（src/xfer_chunk.h）。
 *
 * 段的連續性、斷線後續傳、收尾核對、閒置逾時、查詢參數解析。只依賴標頭，
 * 可獨立編譯：scripts/ut/ut_build.cmd test_xfer_chunk。
 */
#include "../tests_common.h"

#include <chrono>
#include <fstream>
#include <filesystem>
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

TEST(XferChunk, TokenCarriesAllRandomBytes) {
  // §REVIEW-1219：token 要有 128 位元的亂數，而且 16 B 每一個位元都要進到字串裡（不可以遮掉或截掉）
  EXPECT_GE(xc::k_token_random_bytes * 8, 128u);

  std::string raw;
  for (int i = 0; i < 16; ++i) {
    raw.push_back(static_cast<char>(i * 17));  // 00 11 22 … ff
  }
  EXPECT_EQ(xc::format_token(raw), "00112233-4455-6677-8899-AABBCCDDEEFF");

  // 全 0 與全 1：外觀固定 36 字元、連字號在 8／13／18／23
  const auto zeros = xc::format_token(std::string(16, '\0'));
  const auto ones = xc::format_token(std::string(16, '\xff'));
  EXPECT_EQ(zeros, "00000000-0000-0000-0000-000000000000");
  EXPECT_EQ(ones, "FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF");

  // 任何一個位元不同，字串就不同
  for (std::size_t byte = 0; byte < 16; ++byte) {
    for (int bit = 0; bit < 8; ++bit) {
      std::string flipped(16, '\0');
      flipped[byte] = static_cast<char>(1 << bit);
      EXPECT_NE(xc::format_token(flipped), zeros) << "byte=" << byte << " bit=" << bit;
    }
  }
}

TEST(XferChunk, TokenIsUrlSafeAndRejectsWrongLength) {
  // token 會放在 query string（?token=…），只能有十六進位與連字號
  std::string raw;
  for (int i = 0; i < 16; ++i) {
    raw.push_back(static_cast<char>(0xF0 - i * 13));
  }
  const auto token = xc::format_token(raw);
  ASSERT_EQ(token.size(), 36u);
  for (std::size_t i = 0; i < token.size(); ++i) {
    const char c = token[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      EXPECT_EQ(c, '-');
    } else {
      EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) << "pos=" << i;
    }
  }
  // 亂數取得失敗（crypto::rand 回空字串）或長度不對：回空字串，呼叫端當成失敗、不排傳輸
  EXPECT_TRUE(xc::format_token("").empty());
  EXPECT_TRUE(xc::format_token(std::string(15, 'a')).empty());
  EXPECT_TRUE(xc::format_token(std::string(17, 'a')).empty());
}

TEST(XferChunk, TempNameMatchesOnlyOurOwnFiles) {
  // §XFER-LEFTOVER：清殘留只認得完全符合格式的檔名，使用者自己的檔一個都不可以符合
  const std::string good = std::string(xc::k_temp_prefix) + std::string(xc::k_temp_random_len, 'a') + std::string(xc::k_temp_suffix);
  EXPECT_TRUE(xc::is_temp_name(good));
  EXPECT_TRUE(xc::is_temp_name(".viple-upload-0123456789abcdefghijklmn.part"));

  EXPECT_FALSE(xc::is_temp_name(""));
  EXPECT_FALSE(xc::is_temp_name("movie.mkv.part"));  // 別的程式的暫存檔
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-.part"));
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-0123456789abcdefghijklm.part"));  // 少一碼
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-0123456789abcdefghijklmno.part"));  // 多一碼
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-0123456789ABCDEFGHIJKLMN.part"));  // 大寫不是我們產生的
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-0123456789abcdefghijkl_n.part"));  // 不在字元表裡
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-0123456789abcdefghijkl/n.part"));
  EXPECT_FALSE(xc::is_temp_name("xviple-upload-0123456789abcdefghijklmn.part"));
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-0123456789abcdefghijklmn.parx"));
  EXPECT_FALSE(xc::is_temp_name(".viple-upload-0123456789abcdefghijklmn.part.txt"));
  EXPECT_FALSE(xc::is_temp_name("a.viple-upload-0123456789abcdefghijklmn.part"));
}

TEST(XferChunk, LeftoverExpiryIsConservative) {
  using namespace std::chrono_literals;
  // 活著的暫存檔最久不被寫入的時間（兩段之間的閒置上限＋HTTP 層 300 秒）要遠小於清除門檻
  EXPECT_GT(std::chrono::duration_cast<std::chrono::seconds>(xc::k_leftover_min_age), 10 * (xc::k_idle_timeout + 300s));

  EXPECT_FALSE(xc::leftover_expired(0s));
  EXPECT_FALSE(xc::leftover_expired(xc::k_idle_timeout + 300s));
  EXPECT_FALSE(xc::leftover_expired(std::chrono::duration_cast<std::chrono::seconds>(xc::k_leftover_min_age) - 1s));
  EXPECT_TRUE(xc::leftover_expired(std::chrono::duration_cast<std::chrono::seconds>(xc::k_leftover_min_age)));
  EXPECT_TRUE(xc::leftover_expired(std::chrono::hours {24 * 30}));
  EXPECT_FALSE(xc::leftover_expired(-1s));  // 時鐘被往回調：檔案時間在未來，不刪
  EXPECT_FALSE(xc::leftover_expired(std::chrono::seconds::min()));
}

// §XFER-LEFTOVER：清殘留本身。它會刪使用者資料夾裡的檔，所以用真的資料夾跑一次：只有「檔名符合、一般檔案、不在使用中、夠舊」
// 四個條件都成立的那一個會被刪，其餘（含使用者的檔、別的程式的 .part、同名格式的資料夾、中文檔名）都要原封不動。
TEST(XferChunk, SweepRemovesOnlyOurOwnStaleTemps) {
  namespace fs = std::filesystem;
  const auto dir = fs::temp_directory_path() / fs::path("viple-xfer-sweep-test");
  std::error_code ec;
  fs::remove_all(dir, ec);
  ASSERT_TRUE(fs::create_directories(dir));
  const auto temp_name = [](char fill) {
    return std::string(xc::k_temp_prefix) + std::string(xc::k_temp_random_len, fill) + std::string(xc::k_temp_suffix);
  };
  const auto touch = [&dir](const fs::path &name, std::chrono::hours age) {
    const auto p = dir / name;
    {
      std::ofstream f(p, std::ios::binary);
      f << "12345";
    }
    fs::last_write_time(p, fs::file_time_type::clock::now() - age);
  };
  touch(temp_name('a'), std::chrono::hours(48));  // 夠舊：刪
  touch(temp_name('b'), std::chrono::hours(1));  // 不夠舊：留
  touch(temp_name('c'), std::chrono::hours(48));  // 使用中：留
  touch(temp_name('d'), -std::chrono::hours(48));  // 時間在未來：留
  touch("movie.mp4.part", std::chrono::hours(48));  // 別的程式的暫存檔
  touch("report.pdf", std::chrono::hours(48));
  touch(fs::path(u8"\u5831\u544a.part"), std::chrono::hours(48));  // 非 ASCII 檔名
  ASSERT_TRUE(fs::create_directory(dir / temp_name('e')));  // 同名格式的資料夾

  const auto r = xc::sweep_leftover_temps(dir, {temp_name('c')});
  EXPECT_EQ(r.removed, 1u);
  EXPECT_EQ(r.kept, 3u);
  EXPECT_EQ(r.failed, 0u);
  EXPECT_EQ(r.bytes, 5u);
  EXPECT_FALSE(fs::exists(dir / temp_name('a')));
  for (const auto &keep : {temp_name('b'), temp_name('c'), temp_name('d'), temp_name('e'), std::string("movie.mp4.part"), std::string("report.pdf")}) {
    EXPECT_TRUE(fs::exists(dir / keep)) << keep;
  }
  EXPECT_TRUE(fs::exists(dir / fs::path(u8"\u5831\u544a.part")));

  // 資料夾不存在：不出錯、什麼都沒做
  const auto none = xc::sweep_leftover_temps(dir / "missing", {});
  EXPECT_EQ(none.removed + none.kept + none.failed, 0u);
  fs::remove_all(dir, ec);
}

TEST(XferChunk, CanTakeOverChecksIdleAndFlags) {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  xc::progress_t p;
  p.in_flight = true;

  EXPECT_FALSE(xc::can_take_over(p, t0, t0 + std::chrono::milliseconds(2900)));
  EXPECT_TRUE(xc::can_take_over(p, t0, t0 + xc::k_takeover_idle));
  EXPECT_TRUE(xc::can_take_over(p, t0, t0 + std::chrono::seconds(5)));

  // 寫磁碟中、收尾中、沒有請求在進行、已收尾都不可以接手
  p.writing = true;
  EXPECT_FALSE(xc::can_take_over(p, t0, t0 + std::chrono::seconds(10)));
  p.writing = false;
  p.finishing = true;
  EXPECT_FALSE(xc::can_take_over(p, t0, t0 + std::chrono::seconds(10)));
  p.finishing = false;
  p.in_flight = false;
  EXPECT_FALSE(xc::can_take_over(p, t0, t0 + std::chrono::seconds(10)));
  p.in_flight = true;
  p.finished = true;
  EXPECT_FALSE(xc::can_take_over(p, t0, t0 + std::chrono::seconds(10)));
}

TEST(XferChunk, TakeOverCommitsWrittenAndBumpsGen) {
  xc::progress_t p;
  p.next = 8 * MiB;
  p.segments = 1;
  p.gen = 0;
  p.in_flight = true;
  p.seg_written = 3 * MiB;

  xc::take_over(p);
  EXPECT_EQ(p.next, 11 * MiB);
  EXPECT_EQ(p.gen, 1u);
  EXPECT_FALSE(p.in_flight);
  EXPECT_EQ(p.seg_written, 0u);
  EXPECT_EQ(p.segments, 2u);

  // 這一段還沒寫出任何位元組就被接手：next 不變、世代仍加一
  p.in_flight = true;
  p.seg_written = 0;
  xc::take_over(p);
  EXPECT_EQ(p.next, 11 * MiB);
  EXPECT_EQ(p.gen, 2u);
  EXPECT_FALSE(p.in_flight);
  EXPECT_EQ(p.seg_written, 0u);
  EXPECT_EQ(p.segments, 3u);
}

TEST(XferChunk, CheckBeginAfterTakeOver) {
  xc::progress_t p;
  p.declared = 16 * MiB;
  p.next = 8 * MiB;
  p.segments = 1;
  p.in_flight = true;
  p.seg_written = 3 * MiB;

  EXPECT_EQ(xc::check_begin(p, 8 * MiB, 8 * MiB), xc::begin_result::busy);
  xc::take_over(p);
  EXPECT_EQ(xc::check_begin(p, 8 * MiB, 8 * MiB), xc::begin_result::offset_mismatch);
  EXPECT_EQ(xc::check_begin(p, 11 * MiB, 5 * MiB), xc::begin_result::ok);
}
