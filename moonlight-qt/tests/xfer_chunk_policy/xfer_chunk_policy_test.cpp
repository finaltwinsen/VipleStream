// §XFER-CHUNK：chunkuploadplan.h 的單元測試（不連 Qt）
// 編譯：g++ -std=c++17 -Wall -Wextra -I../../app xfer_chunk_policy_test.cpp -o xfer_chunk_policy_test && ./xfer_chunk_policy_test
#include "streaming/transfer/chunkuploadplan.h"

#include <cmath>
#include <cstdio>
#include <limits>

static int g_fail = 0;
#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_fail;                                                    \
        }                                                                \
    } while (0)

using namespace ChunkUpload;

static constexpr std::uint64_t MiB = 1024 * 1024;

int main()
{
    // 能力協商：server 沒帶 chunk_size（舊 server）→ 0＝走舊的整檔上傳
    CHECK(segmentSizeFromCommand(0) == 0);
    CHECK(segmentSizeFromCommand(-1) == 0);
    CHECK(segmentSizeFromCommand(std::nan("")) == 0);
    CHECK(segmentSizeFromCommand(8.0 * MiB) == 8 * MiB);
    // 太小、太大的宣告夾在範圍內（server 的單段上限是 16 MiB）
    CHECK(segmentSizeFromCommand(10) == kMinSegment);
    CHECK(segmentSizeFromCommand(1e12) == kMaxSegment);
    CHECK(segmentSizeFromCommand(std::numeric_limits<double>::infinity()) == kMaxSegment);

    // 正常：20 MiB 切 8＋8＋4
    {
        Plan p(20 * MiB, 8 * MiB);
        CHECK(p.start().action == Action::SendNext);
        CHECK(p.offset() == 0 && p.nextLength() == 8 * MiB);
        CHECK(p.onAccepted(8 * MiB, 8 * MiB).action == Action::SendNext);
        CHECK(p.nextLength() == 8 * MiB);
        CHECK(p.onAccepted(16 * MiB, 8 * MiB).action == Action::SendNext);
        CHECK(p.nextLength() == 4 * MiB);
        CHECK(p.onAccepted(20 * MiB, 4 * MiB).action == Action::Finish);
        CHECK(p.segmentsSent() == 3);
    }

    // 零位元組的檔：先送一個空段（server 才決定檔名），再收尾
    {
        Plan p(0, 8 * MiB);
        CHECK(p.start().action == Action::SendNext);
        CHECK(p.nextLength() == 0);
        CHECK(p.onAccepted(0, 0).action == Action::Finish);
    }

    // 200 的 next 不是 offset＋長度＝兩邊不同步，放棄
    {
        Plan p(16 * MiB, 8 * MiB);
        Step s = p.onAccepted(4 * MiB, 8 * MiB);
        CHECK(s.action == Action::Fail);
        Plan q(16 * MiB, 8 * MiB);
        CHECK(q.onAccepted(24 * MiB, 24 * MiB).action == Action::Fail);  // 超過總長
    }

    // 斷線：重試這一段；server 已經寫了一部分 → 409 offset_mismatch，從 next 接著送
    {
        Plan p(16 * MiB, 8 * MiB);
        CHECK(p.onAccepted(8 * MiB, 8 * MiB).action == Action::SendNext);
        Step r = p.onTransientError();
        CHECK(r.action == Action::RetryAfter && r.delayMs == 1000);
        CHECK(p.offset() == 8 * MiB);  // 重試同一段
        Step m = p.onOffsetMismatch(11 * MiB);
        CHECK(m.action == Action::SendNext);
        CHECK(p.offset() == 11 * MiB && p.nextLength() == 5 * MiB);
        CHECK(p.onAccepted(16 * MiB, 5 * MiB).action == Action::Finish);
        CHECK(p.retries() == 1 && p.resyncs() == 1);
    }

    // 上一段的回應掉了、server 其實全收了：409 的 next＝總長 → 直接收尾
    {
        Plan p(8 * MiB, 8 * MiB);
        CHECK(p.onTransientError().action == Action::RetryAfter);
        CHECK(p.onOffsetMismatch(8 * MiB).action == Action::Finish);
    }

    // 409 的 next 超過總長＝不同步
    {
        Plan p(8 * MiB, 8 * MiB);
        CHECK(p.onOffsetMismatch(9 * MiB).action == Action::Fail);
    }

    // 退避 1、2、4、8、8、8 秒，連續第 7 次放棄；成功一段就歸零
    {
        Plan p(64 * MiB, 8 * MiB);
        const int expect[] = {1000, 2000, 4000, 8000, 8000, 8000};
        for (int d : expect) {
            Step s = p.onTransientError();
            CHECK(s.action == Action::RetryAfter && s.delayMs == d);
        }
        CHECK(p.onTransientError().action == Action::Fail);

        Plan q(64 * MiB, 8 * MiB);
        for (int i = 0; i < 5; ++i) {
            CHECK(q.onTransientError().action == Action::RetryAfter);
        }
        CHECK(q.onAccepted(8 * MiB, 8 * MiB).action == Action::SendNext);
        Step s = q.onTransientError();
        CHECK(s.action == Action::RetryAfter && s.delayMs == 1000);  // 重新從 1 秒開始
    }

    // 一直對不上位移：不無限循環
    {
        Plan p(64 * MiB, 8 * MiB);
        bool failed = false;
        for (int i = 0; i < kMaxResyncs + 2 && !failed; ++i) {
            failed = p.onOffsetMismatch(0).action == Action::Fail;
        }
        CHECK(failed);
    }

    // 合計重試等待要在 server 的閒置上限（120 秒）內，斷線後還接得回去
    {
        Plan p(64 * MiB, 8 * MiB);
        int total = 0;
        for (;;) {
            Step s = p.onTransientError();
            if (s.action != Action::RetryAfter) {
                break;
            }
            total += s.delayMs;
        }
        CHECK(total < 120000);
    }

    // HTTP 回應歸類
    CHECK(classify(200, false, false) == Reply::Accepted);
    CHECK(classify(0, false, false) == Reply::Transient);
    CHECK(classify(409, true, false) == Reply::OffsetMismatch);
    CHECK(classify(409, false, true) == Reply::Transient);
    CHECK(classify(409, false, false) == Reply::Fatal);  // wrong_mode
    CHECK(classify(410, false, false) == Reply::Fatal);  // 已取消
    CHECK(classify(413, false, false) == Reply::Fatal);
    CHECK(classify(500, false, false) == Reply::Fatal);  // server 已經收掉
    CHECK(classify(507, false, false) == Reply::Fatal);  // 磁碟空間不足

    if (g_fail == 0) {
        std::printf("xfer_chunk_policy: all checks passed\n");
    }
    return g_fail == 0 ? 0 : 1;
}
