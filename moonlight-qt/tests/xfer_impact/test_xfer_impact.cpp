#include "xfer_impact.h"

#include <cassert>
#include <cmath>
#include <string>

int main()
{
    using namespace xferimpact;

    // 前 30 秒歷史、傳輸中 5 秒、結束後 30 秒才收尾；RTT 只平均有效樣本。
    {
        Tracker t;
        for (uint64_t s = 0; s <= 40; ++s) {
            Result r;
            // 每秒一個樣本；t=0 的 RTT 無效（-1）不算進平均
            const double rtt = s == 0 ? -1.0 : (10.0 + static_cast<double>(s % 5));
            const double mbps = 20.0;
            assert(!t.onSample(s * 1000ull, rtt, mbps, &r));
        }
        // 歷史保留最近 31 秒：s=10..40 都在，t=40 開始傳輸
        t.onTransferStart(45000ull);
        for (uint64_t s = 46; s <= 50; ++s) {
            Result r;
            assert(!t.onSample(s * 1000ull, 30.0, 15.0, &r));
        }
        t.onTransferFinish(50500ull);
        Result done;
        bool ready = false;
        for (uint64_t s = 51; s <= 81; ++s) {
            ready = t.onSample(s * 1000ull, 12.0, 19.0, &done);
            if (s < 81) {
                assert(!ready);
            }
        }
        assert(ready);
        assert(t.finished());
        // before 是 t=15..40 共 26 個樣本（t=10..14 已超過 30 秒）
        assert(done.before.samples == 26);
        assert(done.before.rttSamples == 26);
        assert(std::fabs(done.before.avgRttMs - 310.0 / 26.0) < 0.001);
        assert(std::fabs(done.before.avgBitrateMbps - 20.0) < 0.001);
        assert(done.during.samples == 5);
        assert(std::fabs(done.during.avgRttMs - 30.0) < 0.001);
        assert(std::fabs(done.during.avgBitrateMbps - 15.0) < 0.001);
        assert(done.after.samples == 30);
        assert(std::fabs(done.after.avgRttMs - 12.0) < 0.001);
        assert(done.duringMs == 5500);
        const std::string line = formatLine(done);
        assert(line.find("[VIPLE-XFER-IMPACT] before[n=26 rttMs=11.9 mbps=20.00]") != std::string::npos);
        assert(line.find("during[n=5 rttMs=30.0 mbps=15.00 ms=5500]") != std::string::npos);
        assert(line.find("after[n=30 rttMs=12.0 mbps=19.00]") != std::string::npos);
        // 再一筆也不會重開或重印
        Result extra;
        assert(!t.onSample(81000ull, 50.0, 1.0, &extra));
        assert(!t.flush(90000ull, &extra));
    }

    // 沒有有效 RTT、沒有樣本的視窗印 n/a；flush 在串流提前結束時收尾一次。
    {
        Tracker t;
        t.onTransferStart(10000ull);
        Result r;
        assert(!t.onSample(11000ull, -1.0, -1.0, &r));
        t.onTransferFinish(12000ull);
        assert(!t.onSample(13000ull, -1.0, 18.5, &r));
        Result out;
        assert(t.flush(20000ull, &out));
        assert(out.before.samples == 0);
        assert(out.before.rttSamples == 0);
        assert(out.during.samples == 1);
        assert(out.after.samples == 1);
        const std::string line = formatLine(out);
        assert(line.find("before[n=0 rttMs=n/a mbps=n/a]") != std::string::npos);
        assert(line.find("during[n=1 rttMs=n/a mbps=n/a ms=2000]") != std::string::npos);
        assert(line.find("after[n=1 rttMs=n/a mbps=18.50]") != std::string::npos);
        Result extra;
        assert(!t.flush(30000ull, &extra));
    }

    // 沒傳檔的場次 flush 不會印；第二次傳檔被忽略。
    {
        Tracker t;
        Result r;
        for (int s = 0; s < 5; ++s) {
            assert(!t.onSample(static_cast<uint64_t>(s) * 1000ull, 10.0, 20.0, &r));
        }
        assert(!t.flush(6000ull, &r));
        t.onTransferStart(7000ull);
        t.onTransferFinish(8000ull);
        t.onTransferStart(9000ull);  // 已在 After，忽略
        assert(t.flush(10000ull, &r));
        assert(r.during.samples == 0);
        assert(r.after.samples == 0);
    }

    return 0;
}
