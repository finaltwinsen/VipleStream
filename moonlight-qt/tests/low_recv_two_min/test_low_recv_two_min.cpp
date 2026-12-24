// TODO C 節「內容更新慢不再當成主機供幀不足」：靜止桌面連 Linux 主機兩分鐘，
// 主機每 10 秒回報 ContentSlow，分類必須是 CONTENT_SLOW 而不是 SERVER_LIMITED。
#include "streaming/video/lowrecvcause.h"

#include <cstdio>
#include <cstring>

namespace {
int g_failed = 0;
int g_checks = 0;

#define CHECK(cond)                                                   \
  do {                                                                \
    ++g_checks;                                                       \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failed;                                                     \
    }                                                                 \
  } while (0)

using namespace LowRecv;

// 照 ffmpeg.cpp 的做法：每秒推到 60 秒的環形視窗。
struct Window {
  HostSays ring[60] = {};
  uint64_t lowBits = 0;
  int next = 0;

  void push(bool low, HostSays says) {
    ring[next] = says;
    next = (next + 1) % 60;
    lowBits = ((lowBits << 1) | (low ? 1u : 0u)) & ((1ULL << 60) - 1);
  }

  Tally tally() const {
    return LowRecv::tally(lowBits, ring, next);
  }
};

void testTwoMinuteStaticDesktop() {
  Window w;
  // 前 10 秒主機還沒有判定（開場或心跳尚未到），之後每秒都說 ContentSlow（靜止桌面每秒都低收）。
  for (int sec = 0; sec < 120; ++sec) {
    const HostSays says = sec < 10 ? HostSays::None : HostSays::ContentSlow;
    w.push(true, says);
    if (sec == 59) {
      // 第一分鐘滿 60 秒：50 秒 ContentSlow、10 秒還沒有判定。
      const Tally t = w.tally();
      CHECK(t.low == 60);
      CHECK(t.contentSlow == 50);
      CHECK(t.hostSlow == 0);
      CHECK(classify(600, 0, t) == Cause::ContentSlow);
      CHECK(std::strcmp(causeName(classify(600, 0, t)), "CONTENT_SLOW") == 0);
    }
  }
  // 第二分鐘滿：整個視窗都是 ContentSlow，仍應判成內容慢。
  const Tally t = w.tally();
  CHECK(t.low == 60);
  CHECK(t.contentSlow == 60);
  CHECK(classify(600, 0, t) == Cause::ContentSlow);
  // 同一段時間只要真的有 0.5% 以上網路丟包，照舊判成網路問題。
  CHECK(classify(600, 4, t) == Cause::Network);
  CHECK(classify(600, 999, t) == Cause::Network);
}

void testContentSlowMajorityBoundary() {
  // 60 秒低收中，31 秒 ContentSlow、29 秒還不知道：剛過半就算內容慢（實作是 >=，不是 >）。
  Window w;
  for (int i = 0; i < 29; ++i) {
    w.push(true, HostSays::None);
  }
  for (int i = 0; i < 31; ++i) {
    w.push(true, HostSays::ContentSlow);
  }
  const Tally t = w.tally();
  CHECK(t.low == 60);
  CHECK(t.contentSlow == 31);
  CHECK(classify(600, 0, t) == Cause::ContentSlow);

  // 一半一半（30 秒內容慢、30 秒主機真的慢）不算內容慢，維持主機供幀不足。
  Window even;
  for (int i = 0; i < 30; ++i) {
    even.push(true, HostSays::HostSlow);
  }
  for (int i = 0; i < 30; ++i) {
    even.push(true, HostSays::ContentSlow);
  }
  CHECK(classify(600, 0, even.tally()) == Cause::ServerLimited);

  // 一半的秒數是 ContentSlow、另一半還沒有判定：>= 半數仍算內容慢。
  Window half;
  for (int i = 0; i < 30; ++i) {
    half.push(true, HostSays::None);
  }
  for (int i = 0; i < 30; ++i) {
    half.push(true, HostSays::ContentSlow);
  }
  CHECK(classify(600, 0, half.tally()) == Cause::ContentSlow);

  // 內容慢不到半數（29/60）：維持 SERVER_LIMITED。
  Window low;
  for (int i = 0; i < 31; ++i) {
    low.push(true, HostSays::None);
  }
  for (int i = 0; i < 29; ++i) {
    low.push(true, HostSays::ContentSlow);
  }
  CHECK(classify(600, 0, low.tally()) == Cause::ServerLimited);
}

void testVerdictAgeAndNetworkBoundary() {
  // 心跳超過 30 秒就當成沒收到（舊主機、掉包或主機停住）。
  CHECK(fromVerdict(3, 29999) == HostSays::ContentSlow);
  CHECK(fromVerdict(3, 30000) == HostSays::ContentSlow);
  CHECK(fromVerdict(3, 30001) == HostSays::None);
  CHECK(fromVerdict(2, 100) == HostSays::ContentSlow);
  CHECK(fromVerdict(4, 100) == HostSays::HostSlow);
  CHECK(fromVerdict(5, 100) == HostSays::HostSlow);
  CHECK(fromVerdict(1, 100) == HostSays::Healthy);
  CHECK(fromVerdict(-1, 0) == HostSays::None);
  CHECK(fromVerdict(0, 0) == HostSays::None);
  CHECK(fromVerdict(99, 0) == HostSays::None);

  // classify 的網路門檻：0.5% 以上才算網路（600/3 不到、600/4 超過）。
  Window w;
  for (int i = 0; i < 60; ++i) {
    w.push(true, HostSays::ContentSlow);
  }
  const Tally t = w.tally();
  CHECK(classify(600, 3, t) == Cause::ContentSlow);
  CHECK(classify(600, 4, t) == Cause::Network);
  CHECK(classify(0, 0, t) == Cause::Network);
}
}  // namespace

int main() {
  testTwoMinuteStaticDesktop();
  testContentSlowMajorityBoundary();
  testVerdictAgeAndNetworkBoundary();
  if (g_failed == 0) {
    std::printf("low_recv_two_min: %d checks PASS\n", g_checks);
    return 0;
  }
  std::printf("low_recv_two_min: %d/%d checks FAILED\n", g_failed, g_checks);
  return 1;
}
