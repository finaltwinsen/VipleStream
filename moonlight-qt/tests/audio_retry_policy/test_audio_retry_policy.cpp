// §LOGFIX-1212：音訊裝置開不起來時的退避規則（audioretrypolicy.h）。
// 對應 TODO C 節「匿名 log 兩批修正」：串流中拔掉或停用音訊裝置，重開要有 1→5→30 秒退避。
#include "streaming/audio/audioretrypolicy.h"

#include <cstdio>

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

void testDelayTable() {
  using namespace AudioRetryPolicy;
  CHECK(kFirstDelayMs == 1000);
  CHECK(kSecondDelayMs == 5000);
  CHECK(kMaxDelayMs == 30000);
  // 第 0 次（還沒失敗）依規則也回第一次的 1 秒，避免呼叫端誤用時拿到 0。
  CHECK(delayForAttempt(0) == 1000);
  CHECK(delayForAttempt(1) == 1000);
  CHECK(delayForAttempt(2) == 5000);
  CHECK(delayForAttempt(3) == 30000);
  CHECK(delayForAttempt(4) == 30000);
  CHECK(delayForAttempt(1000000) == 30000);
}

void testBackoffSequence() {
  AudioRetryPolicy::Backoff b;
  CHECK(b.attempts() == 0);
  CHECK(!b.failureLogged());

  // 第一次失敗：排 1 秒後重試，且完整原因只印這一次。
  CHECK(b.noteFailure() == 1000);
  CHECK(b.attempts() == 1);
  CHECK(b.shouldLogReason());
  CHECK(b.failureLogged());
  CHECK(!b.shouldLogReason());
  CHECK(!b.shouldLogReason());

  // 第二次失敗：5 秒；第三次以後固定 30 秒，不可再無限每秒重試。
  CHECK(b.noteFailure() == 5000);
  CHECK(b.attempts() == 2);
  CHECK(!b.shouldLogReason());
  CHECK(b.noteFailure() == 30000);
  CHECK(b.attempts() == 3);
  CHECK(b.noteFailure() == 30000);
  CHECK(b.attempts() == 4);

  // 模擬中斷一整個小時失敗：總等待有上限地累加，每次 after 3 都是 30 秒。
  for (int i = 0; i < 120; ++i) {
    CHECK(b.noteFailure() == 30000);
  }
  CHECK(b.attempts() == 124);
}

void testResetOnSuccess() {
  AudioRetryPolicy::Backoff b;
  CHECK(b.noteFailure() == 1000);
  CHECK(b.shouldLogReason());
  CHECK(b.noteFailure() == 5000);
  CHECK(b.noteFailure() == 30000);
  CHECK(b.attempts() == 3);

  // 裝置開成功：下次又拔掉時要重新從 1 秒開始，並再印一次失敗原因。
  b.reset();
  CHECK(b.attempts() == 0);
  CHECK(!b.failureLogged());
  CHECK(b.noteFailure() == 1000);
  CHECK(b.attempts() == 1);
  CHECK(!b.failureLogged());
  CHECK(b.shouldLogReason());
  CHECK(b.failureLogged());
  CHECK(b.noteFailure() == 5000);
}

void testIndependentInstances() {
  AudioRetryPolicy::Backoff a;
  AudioRetryPolicy::Backoff b;
  CHECK(a.noteFailure() == 1000);
  CHECK(a.shouldLogReason());
  CHECK(b.attempts() == 0);
  CHECK(!b.failureLogged());
  CHECK(b.noteFailure() == 1000);
  CHECK(b.shouldLogReason());
  CHECK(a.noteFailure() == 5000);
  CHECK(b.noteFailure() == 5000);
}
}  // namespace

int main() {
  testDelayTable();
  testBackoffSequence();
  testResetOnSuccess();
  testIndependentInstances();
  if (g_failed == 0) {
    std::printf("audio_retry_policy: %d checks PASS\n", g_checks);
    return 0;
  }
  std::printf("audio_retry_policy: %d/%d checks FAILED\n", g_failed, g_checks);
  return 1;
}
