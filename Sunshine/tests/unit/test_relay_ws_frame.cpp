/**
 * @file tests/unit/test_relay_ws_frame.cpp
 * @brief §REVIEW-1213 H22：relay WebSocket 訊框讀取（src/relay_ws_frame.h）——讀到一半逾時不可以錯位。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_relay_ws_frame（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/relay_ws_frame.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <string>

using namespace std::chrono_literals;

namespace {
  // 假的 transport：照腳本一段一段吐資料；kTimeout 代表這次 recv 逾時、kClose 代表對方關閉
  struct fake_t {
    static constexpr int kTimeout = -1;
    static constexpr int kClose = 0;
    struct step_t {
      int kind;  // 1＝資料
      std::string data;
    };
    std::deque<step_t> steps;
    std::chrono::steady_clock::time_point clock {};
    std::chrono::milliseconds per_timeout {100};

    void data(const std::string &d) {
      steps.push_back({1, d});
    }
    void timeout(int n = 1) {
      for (int i = 0; i < n; ++i) {
        steps.push_back({kTimeout, {}});
      }
    }
    void close() {
      steps.push_back({kClose, {}});
    }

    int recv(void *buf, int len) {
      if (steps.empty()) {
        clock += per_timeout;
        return -1;
      }
      auto &s = steps.front();
      if (s.kind == kTimeout) {
        steps.pop_front();
        clock += per_timeout;
        return -1;
      }
      if (s.kind == kClose) {
        return 0;
      }
      const int n = std::min<int>(len, static_cast<int>(s.data.size()));
      std::memcpy(buf, s.data.data(), n);
      s.data.erase(0, n);
      if (s.data.empty()) {
        steps.pop_front();
      }
      return n;
    }
  };

  relay_ws::frame_t read(fake_t &f, std::uint64_t max = 1024 * 1024) {
    return relay_ws::read_frame(
      [&f](void *b, int l) {
        return f.recv(b, l);
      },
      [](int) {
        return true;
      },
      [&f] {
        return f.clock;
      },
      max,
      5s
    );
  }

  std::string text_frame(const std::string &payload) {
    std::string out;
    out.push_back(static_cast<char>(0x81));
    if (payload.size() < 126) {
      out.push_back(static_cast<char>(payload.size()));
    } else {
      out.push_back(static_cast<char>(126));
      out.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
      out.push_back(static_cast<char>(payload.size() & 0xFF));
    }
    return out + payload;
  }

  std::string as_string(const relay_ws::frame_t &f) {
    return std::string(f.payload.begin(), f.payload.end());
  }
}  // namespace

TEST(RelayWsFrame, TimeoutBeforeAnyByteIsTimeout) {
  fake_t f;
  f.timeout();
  EXPECT_EQ(read(f).opcode, relay_ws::k_timeout);
}

TEST(RelayWsFrame, WholeFrame) {
  fake_t f;
  f.data(text_frame("hello"));
  const auto fr = read(f);
  EXPECT_EQ(fr.opcode, 0x1);
  EXPECT_EQ(as_string(fr), "hello");
}

// 原本的錯位：標頭第 1 個位元組讀到、第 2 個位元組前逾時 → 下一次從中段解析。現在要續讀、拿到完整訊框，
// 而且下一個訊框照常解析
TEST(RelayWsFrame, SplitHeaderAcrossTimeoutsStaysInSync) {
  fake_t f;
  const auto a = text_frame(std::string(300, 'a'));  // 用 126 的延伸長度
  f.data(a.substr(0, 1));
  f.timeout(3);
  f.data(a.substr(1, 2));
  f.timeout(2);
  f.data(a.substr(3));
  f.data(text_frame("next"));
  const auto first = read(f);
  EXPECT_EQ(first.opcode, 0x1);
  EXPECT_EQ(as_string(first), std::string(300, 'a'));
  const auto second = read(f);
  EXPECT_EQ(second.opcode, 0x1);
  EXPECT_EQ(as_string(second), "next");
}

TEST(RelayWsFrame, SplitPayloadAcrossTimeouts) {
  fake_t f;
  const auto a = text_frame("0123456789");
  f.data(a.substr(0, 5));
  f.timeout(4);
  f.data(a.substr(5));
  const auto fr = read(f);
  EXPECT_EQ(fr.opcode, 0x1);
  EXPECT_EQ(as_string(fr), "0123456789");
}

// 讀到一半一直等不到 → 超過期限就當成連線斷了（已經錯位，不能回「沒資料」）
TEST(RelayWsFrame, MidFrameStallBeyondDeadlineIsClosed) {
  fake_t f;
  const auto a = text_frame("0123456789");
  f.data(a.substr(0, 4));
  f.timeout(100);  // 100 × 100 ms＝10 s，超過 5 s 期限
  f.data(a.substr(4));
  EXPECT_EQ(read(f).opcode, relay_ws::k_closed);
}

TEST(RelayWsFrame, CloseMidFrameIsClosed) {
  fake_t f;
  f.data(text_frame("0123456789").substr(0, 4));
  f.close();
  EXPECT_EQ(read(f).opcode, relay_ws::k_closed);
}

TEST(RelayWsFrame, OversizeIsClosed) {
  fake_t f;
  f.data(text_frame(std::string(200, 'x')));
  EXPECT_EQ(read(f, 100).opcode, relay_ws::k_closed);
}

TEST(RelayWsFrame, CloseOpcode) {
  fake_t f;
  f.data(std::string("\x88\x00", 2));
  EXPECT_EQ(read(f).opcode, relay_ws::k_closed);
}

TEST(RelayWsFrame, MaskedPayloadIsUnmasked) {
  fake_t f;
  const std::string payload = "abcd1";
  const unsigned char mask[4] = {1, 2, 3, 4};
  std::string fr;
  fr.push_back(static_cast<char>(0x82));
  fr.push_back(static_cast<char>(0x80 | payload.size()));
  fr.append(reinterpret_cast<const char *>(mask), 4);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    fr.push_back(static_cast<char>(payload[i] ^ mask[i & 3]));
  }
  f.data(fr);
  const auto r = read(f);
  EXPECT_EQ(r.opcode, 0x2);
  EXPECT_EQ(as_string(r), payload);
}
