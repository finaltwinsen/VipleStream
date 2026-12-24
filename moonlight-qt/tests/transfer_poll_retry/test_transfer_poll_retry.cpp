// §LOGFIX-1212：client 對舊主機（沒有 /transfer/poll）的停止規則（pollretrypolicy.h）。
// 對應 C 節 client 的檔案傳輸輪詢：舊 host 會回 404，或 200＋status_code="404" 的 XML；
// 連續三次不支援就停止輪詢，正常回應要把次數歸零，避免每 2 秒一行洗爆 log。
// 只用標頭，不連 Qt／網路。用法：bash build.sh
#include "../../app/streaming/transfer/pollretrypolicy.h"

#include <cstdio>
#include <string>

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
}  // namespace

int main() {
  using namespace TransferPollPolicy;
  CHECK(kStopAfterConsecutiveUnsupported == 3);

  // 舊 host 的兩種 404 寫法都算同一個不支援訊號
  CHECK(isUnsupportedResponse(404, ""));
  CHECK(isUnsupportedResponse(404, "<root/>"));
  CHECK(isUnsupportedResponse(200, "<root status_code=\"404\" status_message=\"Not Found\"/>"));
  CHECK(isUnsupportedResponse(200, "prefix status_code=\"404\" suffix"));
  // 正常 204／200 JSON、其他錯誤與 body 裡文字提到不算
  CHECK(!isUnsupportedResponse(204, ""));
  CHECK(!isUnsupportedResponse(200, "{\"status_code\":200}"));
  CHECK(!isUnsupportedResponse(200, "<root status_code=\"4040\"/>"));
  CHECK(!isUnsupportedResponse(200, "status_code='404'"));
  CHECK(!isUnsupportedResponse(500, "status_code=\"404\""));
  CHECK(!isUnsupportedResponse(0, ""));
  CHECK(!isUnsupportedResponse(304, ""));

  // 連續三次才停；第二次之間有有效回應就重新算
  {
    UnsupportedGuard g;
    CHECK(g.count() == 0 && !g.stopped());
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
    CHECK(g.count() == 1 && !g.stopped());
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
    CHECK(g.count() == 2 && !g.stopped());
    g.noteValidResponse();
    CHECK(g.count() == 0 && !g.stopped());
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Stop);
    CHECK(g.stopped() && g.count() == 3);
    // 停了以後再收到什麼都回 Continue（呼叫端已經停止輪詢，不重複警告）
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
    g.noteValidResponse();
    CHECK(g.stopped());
    CHECK(g.count() == 0);
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
  }
  // 有效回應交錯不會累積
  {
    UnsupportedGuard g;
    for (int i = 0; i < 10; ++i) {
      CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
      g.noteValidResponse();
    }
    CHECK(!g.stopped() && g.count() == 0);
  }
  // 剛好第三次回 Stop，不是更早也不是更晚
  {
    UnsupportedGuard g;
    for (int i = 0; i < kStopAfterConsecutiveUnsupported - 1; ++i) {
      CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Continue);
      CHECK(!g.stopped());
    }
    CHECK(g.noteUnsupported() == UnsupportedGuard::Note::Stop);
    CHECK(g.stopped());
  }

  std::printf("transfer_poll_retry: %d checks, %d failure(s)\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
