/**
 * @file tests/unit/test_media_range_send.cpp
 * @brief §MEDIA-RANGE-STREAM：主機分享影片邊讀邊送的固定緩衝流程（src/media_range_send.h）。
 */
#include <gtest/gtest.h>

#include <src/media_range_send.h>

#include <cstdint>
#include <string>
#include <vector>

using namespace media_range_send;

namespace {

struct harness_t {
  std::uint64_t total = 0;
  std::uint64_t offset = 0;
  std::uint64_t read_calls = 0;
  std::uint64_t start_calls = 0;
  std::uint64_t send_calls = 0;
  std::uint64_t fail_read_at = 0;     // 第幾個 read（從 1 起）回 false；0＝不失敗
  std::uint64_t short_read_at = 0;    // 第幾個 read 只回 want-1；0＝不短讀
  std::uint64_t fail_send_at = 0;     // 第幾個 send 回 false
  std::uint64_t cancel_after_read = 0;  // 讀完這麼多塊後 cancelled() 回 true
  std::string received;
  std::size_t start_length = 0;

  static char value_at(std::uint64_t at) {
    return static_cast<char>((at * 31u + 7u) & 0xffu);
  }
};

result_t run(harness_t &h, std::uint64_t length, std::size_t buffer_size = k_buffer_bytes) {
  std::vector<char> buffer(buffer_size, 0);
  auto read = [&](std::uint64_t at, char *dst, std::size_t want, std::size_t *got) {
    h.read_calls++;
    if (h.fail_read_at != 0 && h.read_calls == h.fail_read_at) {
      *got = 0;
      return false;
    }
    std::size_t n = want;
    if (h.short_read_at != 0 && h.read_calls == h.short_read_at) {
      n = want > 0 ? want - 1 : 0;
    }
    if (at + n > h.total) {
      n = at >= h.total ? 0 : static_cast<std::size_t>(h.total - at);
    }
    for (std::size_t i = 0; i < n; i++) {
      dst[i] = harness_t::value_at(at + i);
    }
    *got = n;
    return true;
  };
  auto start = [&](std::uint64_t total) {
    h.start_calls++;
    h.start_length = static_cast<std::size_t>(total);
    return true;
  };
  auto send = [&](const char *data, std::size_t n) {
    h.send_calls++;
    if (h.fail_send_at != 0 && h.send_calls == h.fail_send_at) {
      return false;
    }
    h.received.append(data, n);
    return true;
  };
  auto cancelled = [&]() {
    return h.cancel_after_read != 0 && h.send_calls >= h.cancel_after_read;
  };
  return stream(h.offset, length, buffer.data(), buffer.size(), read, start, send, cancelled);
}

void check_received(const harness_t &h, std::uint64_t offset, std::uint64_t length) {
  ASSERT_EQ(h.received.size(), static_cast<std::size_t>(length));
  for (std::uint64_t i = 0; i < length; i++) {
    if (h.received[static_cast<std::size_t>(i)] != harness_t::value_at(offset + i)) {
      FAIL() << "byte mismatch at " << i;
    }
  }
}

}  // namespace

TEST(MediaRangeSendTest, ConstantsAreFixedBufferAndDeclaredCap) {
  EXPECT_EQ(k_max_range_bytes, 64ull * 1024 * 1024);
  EXPECT_EQ(k_buffer_bytes, 256u * 1024u);
}

TEST(MediaRangeSendTest, CompleteAtBufferBoundaries) {
  const std::uint64_t lengths[] = {1, 1024, k_buffer_bytes - 1, k_buffer_bytes, k_buffer_bytes + 1, 2 * k_buffer_bytes + 123};
  for (const auto length : lengths) {
    harness_t h;
    h.total = length + 4096;
    h.offset = 4096;
    const result_t r = run(h, length);
    ASSERT_TRUE(r.ok()) << "length " << length;
    EXPECT_EQ(r.status, status_e::complete);
    EXPECT_TRUE(r.headers_started);
    EXPECT_EQ(r.bytes_read, length);
    EXPECT_EQ(r.bytes_sent, length);
    EXPECT_EQ(h.start_calls, 1u);
    EXPECT_EQ(h.start_length, static_cast<std::size_t>(length));
    EXPECT_EQ(h.read_calls, (length + k_buffer_bytes - 1) / k_buffer_bytes);
    EXPECT_EQ(h.send_calls, h.read_calls);
    EXPECT_GE(r.read_ms, 0);
    EXPECT_GE(r.send_ms, 0);
    check_received(h, h.offset, length);
  }
}

TEST(MediaRangeSendTest, ShortFirstReadFailsBeforeHeaders) {
  harness_t h;
  h.total = 8 * 1024 * 1024;
  h.short_read_at = 1;
  const result_t r = run(h, 1024 * 1024);
  EXPECT_EQ(r.status, status_e::short_read);
  EXPECT_FALSE(r.headers_started);
  EXPECT_EQ(h.start_calls, 0u);
  EXPECT_EQ(h.send_calls, 0u);
  EXPECT_EQ(r.bytes_sent, 0u);
  EXPECT_EQ(r.bytes_read, k_buffer_bytes - 1);
}

TEST(MediaRangeSendTest, ReadErrorBeforeHeaders) {
  harness_t h;
  h.total = 1024 * 1024;
  h.fail_read_at = 1;
  const result_t r = run(h, 512 * 1024);
  EXPECT_EQ(r.status, status_e::read_error);
  EXPECT_FALSE(r.headers_started);
  EXPECT_EQ(h.start_calls, 0u);
  EXPECT_EQ(h.send_calls, 0u);
}

TEST(MediaRangeSendTest, FileShrinksMidwayStopsWithoutPadding) {
  // 宣稱 3 塊長，但第三塊讀不滿（檔案在讀取中變短）：前兩塊照送，第三塊不送、不補零、不再往後讀。
  harness_t h;
  h.total = 2 * k_buffer_bytes + 100;
  h.short_read_at = 3;
  const result_t r = run(h, 3 * k_buffer_bytes);
  EXPECT_EQ(r.status, status_e::short_read);
  EXPECT_TRUE(r.headers_started);
  EXPECT_EQ(h.start_calls, 1u);
  EXPECT_EQ(h.send_calls, 2u);
  EXPECT_EQ(r.bytes_sent, 2u * k_buffer_bytes);
  EXPECT_EQ(r.bytes_read, 2u * k_buffer_bytes + 100);
  EXPECT_EQ(h.read_calls, 3u);
  ASSERT_EQ(h.received.size(), 2u * k_buffer_bytes);
}

TEST(MediaRangeSendTest, ReadErrorMidwayStops) {
  harness_t h;
  h.total = 4 * k_buffer_bytes;
  h.fail_read_at = 2;
  const result_t r = run(h, 4 * k_buffer_bytes);
  EXPECT_EQ(r.status, status_e::read_error);
  EXPECT_TRUE(r.headers_started);
  EXPECT_EQ(h.send_calls, 1u);
  EXPECT_EQ(r.bytes_sent, k_buffer_bytes);
  EXPECT_EQ(h.read_calls, 2u);
}

TEST(MediaRangeSendTest, SendFailureStopsReadingImmediately) {
  // client 離開／送出失敗：只讀到失敗那一塊，之後不再讀（不會在背後把整段讀完）。
  harness_t h;
  h.total = 16 * k_buffer_bytes;
  h.fail_send_at = 2;
  const result_t r = run(h, 16 * k_buffer_bytes);
  EXPECT_EQ(r.status, status_e::send_error);
  EXPECT_TRUE(r.headers_started);
  EXPECT_EQ(h.read_calls, 2u);
  EXPECT_EQ(h.send_calls, 2u);
  EXPECT_EQ(r.bytes_sent, k_buffer_bytes);
}

TEST(MediaRangeSendTest, CancelBeforeFirstReadHasNoHeaders) {
  harness_t h;
  h.total = 8 * k_buffer_bytes;
  h.cancel_after_read = 0;
  // 直接給 always-true 的取消：連第一次讀都不做
  std::vector<char> buffer(k_buffer_bytes, 0);
  auto read = [&](std::uint64_t, char *, std::size_t, std::size_t *got) {
    h.read_calls++;
    *got = 0;
    return true;
  };
  auto start = [&](std::uint64_t) {
    h.start_calls++;
    return true;
  };
  auto send = [&](const char *, std::size_t) {
    h.send_calls++;
    return true;
  };
  const result_t r = stream(0, 8 * k_buffer_bytes, buffer.data(), buffer.size(), read, start, send, []() { return true; });
  EXPECT_EQ(r.status, status_e::cancelled);
  EXPECT_FALSE(r.headers_started);
  EXPECT_EQ(h.read_calls, 0u);
  EXPECT_EQ(h.start_calls, 0u);
  EXPECT_EQ(h.send_calls, 0u);
}

TEST(MediaRangeSendTest, CancelStopsBeforeNextChunk) {
  harness_t h;
  h.total = 8 * k_buffer_bytes;
  h.cancel_after_read = 1;
  // 自訂取消：讀完第一塊後（送出第一塊前）就取消；依 stream 的檢查點，送出前取消便不再送下一塊
  std::vector<char> buffer(k_buffer_bytes, 0);
  std::uint64_t read_calls = 0, send_calls = 0, start_calls = 0;
  auto read = [&](std::uint64_t, char *dst, std::size_t want, std::size_t *got) {
    read_calls++;
    for (std::size_t i = 0; i < want; i++) {
      dst[i] = harness_t::value_at(i);
    }
    *got = want;
    return true;
  };
  auto start = [&](std::uint64_t) {
    start_calls++;
    return true;
  };
  auto send = [&](const char *, std::size_t) {
    send_calls++;
    return true;
  };
  auto cancelled = [&]() {
    return send_calls >= 1;  // 第一塊送完後取消：不再讀第二塊
  };
  const result_t r = stream(0, 8 * k_buffer_bytes, buffer.data(), buffer.size(), read, start, send, cancelled);
  EXPECT_EQ(r.status, status_e::cancelled);
  EXPECT_TRUE(r.headers_started);
  EXPECT_EQ(start_calls, 1u);
  EXPECT_EQ(read_calls, 1u);
  EXPECT_EQ(send_calls, 1u);
  EXPECT_EQ(r.bytes_sent, k_buffer_bytes);
}

TEST(MediaRangeSendTest, EightMbOldClientRangeStillWorks) {
  // 舊 client 明確要 8 MB：新主機照樣只回這 8 MB（stream 的 length 由 parse_range 決定；這裡驗長度與內容）
  harness_t h;
  h.total = 100 * 1024 * 1024;
  const std::uint64_t old_len = 8ull * 1024 * 1024;
  const result_t r = run(h, old_len);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.bytes_sent, old_len);
  EXPECT_EQ(h.start_length, static_cast<std::size_t>(old_len));
  check_received(h, 0, old_len);
}
