// §NVOF-TIMELINE 單元測試（nvof_timeline.h）：模擬繪圖佇列、光流佇列與一個 timeline semaphore，注入 nvOFExecuteVk 失敗、
// marker 送出後提早返回、worker 沒接單，檢查 (1) 被等待的值都會到（不會永久卡住）；(2) timeline 只往上走。
#include "check.h"
#include "nvof_timeline.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace NvOfTimeline;

namespace {

// ---------------------------------------------------------------- 單執行緒、決定性的 GPU 模型
struct Op {
    uint64_t wait = 0;    // 0＝不等
    uint64_t signal = 0;  // 0＝不 signal
    int fence = -1;
};

struct Gpu {
    uint64_t value = 0;
    bool wentBackwards = false;
    std::deque<Op> gfx, of;
    std::vector<bool> fences;

    void signal(uint64_t v)
    {
        if (v <= value) {
            wentBackwards = true;  // 規格：signal 的值一定要比目前大
        }
        value = v;
    }
    bool step(std::deque<Op>& q)
    {
        if (q.empty() || value < q.front().wait) {
            return false;
        }
        const Op op = q.front();
        q.pop_front();
        if (op.signal) {
            signal(op.signal);
        }
        if (op.fence >= 0) {
            fences[(size_t)op.fence] = true;
        }
        return true;
    }
    // 兩條佇列跑到都不能前進為止
    void run()
    {
        while (step(gfx) || step(of)) {
        }
    }
    int submitGfx(uint64_t wait, uint64_t sig, bool fence)
    {
        Op op;
        op.wait = wait;
        op.signal = sig;
        if (fence) {
            fences.push_back(false);
            op.fence = (int)fences.size() - 1;
        }
        gfx.push_back(op);
        return op.fence;
    }
};

enum class Sdk { Ok, Fail, FailButSubmitted };
enum class Frame { Kick, ReturnAfterMarker, WorkerBusy, NoNvof };

struct HostOps {
    Gpu& gpu;
    bool stop = false;
    uint64_t waitedNs = 0;
    Wait waitValue(uint64_t v, uint64_t timeoutNs)
    {
        gpu.run();
        if (gpu.value >= v) {
            return Wait::Reached;
        }
        waitedNs += timeoutNs;
        return Wait::TimedOut;
    }
    bool signalValue(uint64_t v)
    {
        gpu.signal(v);
        return true;
    }
    bool stopRequested() const { return stop; }
};

// 一幀：主 submit（需要時等光流）→ marker → 交給 worker。回傳主 submit 的 fence。
int renderFrame(Gpu& gpu, Ledger& ledger, Frame frame, Sdk sdk, bool workerReleases)
{
    const int fence = gpu.submitGfx(ledger.waitValue(), 0, true);
    if (frame == Frame::NoNvof) {
        return fence;
    }
    const Ticket t = ledger.next();
    gpu.submitGfx(0, t.in, false);
    ledger.markerSubmitted(t);
    if (frame == Frame::ReturnAfterMarker || frame == Frame::WorkerBusy) {
        return fence;  // 沒有人會 signal t.out
    }
    ledger.handedOff(t);
    if (sdk != Sdk::Fail) {
        Op op;
        op.wait = t.in;
        op.signal = t.out;
        gpu.of.push_back(op);
    }
    if (sdk != Sdk::Ok && workerReleases) {
        HostOps ops{gpu};
        const Release r = releaseAfterFailure(ops, t);
        CHECK(r == (sdk == Sdk::Fail ? Release::Signaled : Release::SdkSignaled));
    }
    return fence;
}

void testLedger()
{
    Ledger l;
    CHECK(!l.everHandedOff());
    CHECK(l.waitValue() == 0);
    Ticket a = l.next();
    CHECK(a.in == 1 && a.out == 2);
    l.markerSubmitted(a);
    CHECK(l.waitValue() == 0);  // 還沒有人負責 signal out，不可以等
    l.handedOff(a);
    CHECK(l.waitValue() == 2 && l.everHandedOff());
    // marker 送出後提早返回（async 路徑的 cmpCmd／partC 送出失敗）：in 已用掉，下一張從更大的值開始
    Ticket b = l.next();
    CHECK(b.in == 3 && b.out == 4);
    l.markerSubmitted(b);
    CHECK(l.waitValue() == 2);
    Ticket c = l.next();
    CHECK(c.in == 4 && c.out == 5);
    // marker 沒被接受：沒有人會 signal，帳本不變，下次用同一組值
    Ticket d = l.next();
    CHECK(d.in == c.in && d.out == c.out);
    l.reset();
    CHECK(l.next().in == 1 && !l.everHandedOff());
}

// 修正前的行為（失敗時沒有人補 signal）：下一幀的 fence 永遠不會 signal
void testOldBehaviourHangs()
{
    Gpu gpu;
    Ledger ledger;
    std::vector<int> f;
    f.push_back(renderFrame(gpu, ledger, Frame::Kick, Sdk::Ok, false));
    f.push_back(renderFrame(gpu, ledger, Frame::Kick, Sdk::Fail, false));
    f.push_back(renderFrame(gpu, ledger, Frame::NoNvof, Sdk::Ok, false));
    gpu.run();
    CHECK(gpu.fences[(size_t)f[0]]);
    CHECK(gpu.fences[(size_t)f[1]]);
    CHECK(!gpu.fences[(size_t)f[2]]);  // 這就是畫面凍結的那一幀
}

// 同樣的順序，worker 補 signal：全部走得完，而且 timeline 沒有往回走
void testFailureReleases()
{
    const Sdk failures[] = {Sdk::Fail, Sdk::FailButSubmitted};
    for (Sdk bad : failures) {
        Gpu gpu;
        Ledger ledger;
        renderFrame(gpu, ledger, Frame::Kick, Sdk::Ok, true);
        renderFrame(gpu, ledger, Frame::Kick, bad, true);
        renderFrame(gpu, ledger, Frame::NoNvof, Sdk::Ok, true);
        renderFrame(gpu, ledger, Frame::Kick, Sdk::Ok, true);
        renderFrame(gpu, ledger, Frame::NoNvof, Sdk::Ok, true);
        gpu.run();
        for (bool done : gpu.fences) {
            CHECK(done);
        }
        CHECK(!gpu.wentBackwards);
        CHECK(gpu.value == ledger.waitValue());
    }
}

// 繪圖佇列還在忙：marker 沒到之前不可以先把值推到 out
void testWaitsForMarkerFirst()
{
    struct SlowMarker {
        uint64_t value = 0;
        int markerAfterPolls = 3;
        int polls = 0;
        bool signaledBeforeMarker = false;
        Wait waitValue(uint64_t v, uint64_t)
        {
            if (value < 1 && ++polls >= markerAfterPolls) {
                value = 1;
            }
            return value >= v ? Wait::Reached : Wait::TimedOut;
        }
        bool signalValue(uint64_t v)
        {
            signaledBeforeMarker = value < 1;
            value = v;
            return true;
        }
        bool stopRequested() const { return false; }
    } ops;
    const Release r = releaseAfterFailure(ops, Ticket{1, 2});
    CHECK(r == Release::Signaled);
    CHECK(!ops.signaledBeforeMarker);
    CHECK(ops.value == 2);
}

void testErrorPaths()
{
    struct Lost {
        Wait waitValue(uint64_t, uint64_t) { return Wait::Error; }
        bool signalValue(uint64_t) { CHECK(false); return false; }
        bool stopRequested() const { return false; }
    } lost;
    CHECK(releaseAfterFailure(lost, Ticket{1, 2}) == Release::Failed);

    struct Stopping {
        int polls = 0;
        Wait waitValue(uint64_t, uint64_t) { polls++; return Wait::TimedOut; }
        bool signalValue(uint64_t) { CHECK(false); return false; }
        bool stopRequested() const { return true; }
    } stopping;
    CHECK(releaseAfterFailure(stopping, Ticket{1, 2}) == Release::Stopped);
    CHECK(stopping.polls == 1);  // 只多等一輪就結束，teardown 不會卡住

    struct SignalFails {
        Wait waitValue(uint64_t v, uint64_t) { return v == 1 ? Wait::Reached : Wait::TimedOut; }
        bool signalValue(uint64_t) { return false; }
        bool stopRequested() const { return false; }
    } sf;
    CHECK(releaseAfterFailure(sf, Ticket{1, 2}) == Release::Failed);
}

// 亂數組合：不管失敗、提早返回、沒接單怎麼穿插，每個 fence 都會到、timeline 只往上走
void testRandomSequences()
{
    std::mt19937 rng(20261217);
    for (int round = 0; round < 300; ++round) {
        Gpu gpu;
        Ledger ledger;
        const int frames = 60;
        for (int i = 0; i < frames; ++i) {
            const uint32_t r = rng() % 100;
            const Frame fr = r < 55 ? Frame::Kick : r < 65 ? Frame::ReturnAfterMarker : r < 70 ? Frame::WorkerBusy : Frame::NoNvof;
            const uint32_t s = rng() % 10;
            const Sdk sdk = s < 6 ? Sdk::Ok : s < 9 ? Sdk::Fail : Sdk::FailButSubmitted;
            renderFrame(gpu, ledger, fr, sdk, true);
            if (rng() % 3 == 0) {
                gpu.run();
            }
        }
        gpu.run();
        bool all = true;
        for (bool done : gpu.fences) {
            all = all && done;
        }
        CHECK(all);
        CHECK(!gpu.wentBackwards);
    }
}

// ---------------------------------------------------------------- 真的兩條執行緒：跟 vkfruc.cpp 同樣的交接（in-flight 旗標＋佇列）
struct SharedTimeline {
    std::mutex m;
    std::condition_variable cv;
    uint64_t value = 0;
    bool wentBackwards = false;
    void signal(uint64_t v)
    {
        std::lock_guard<std::mutex> lk(m);
        if (v <= value) {
            wentBackwards = true;
        }
        value = v;
        cv.notify_all();
    }
    bool wait(uint64_t v, uint64_t ns)
    {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::nanoseconds(ns), [&] { return value >= v; });
    }
};

void testTwoThreads()
{
    SharedTimeline tl;
    std::mutex qm;
    std::condition_variable qcv;
    std::deque<std::pair<Ticket, bool>> queue;  // second＝注入失敗
    std::atomic<int> inFlight{0};
    std::atomic<bool> stop{false};
    std::atomic<int> released{0};

    struct Ops {
        SharedTimeline& tl;
        std::atomic<bool>& stop;
        Wait waitValue(uint64_t v, uint64_t ns)
        {
            // 測試裡把寬限縮短，跑得快；順序與正式程式相同
            return tl.wait(v, ns > 5000000 ? 5000000 : ns) ? Wait::Reached : Wait::TimedOut;
        }
        bool signalValue(uint64_t v) { tl.signal(v); return true; }
        bool stopRequested() const { return stop.load(); }
    };

    std::thread worker([&] {
        for (;;) {
            std::pair<Ticket, bool> req;
            {
                std::unique_lock<std::mutex> lk(qm);
                qcv.wait(lk, [&] { return stop.load() || !queue.empty(); });
                if (queue.empty()) {
                    return;
                }
                req = queue.front();
                queue.pop_front();
            }
            if (!req.second) {
                tl.wait(req.first.in, UINT64_C(5000000000));  // SDK：等輸入寫完，再 signal 輸出
                tl.signal(req.first.out);
            }
            else {
                Ops ops{tl, stop};
                if (releaseAfterFailure(ops, req.first) == Release::Signaled) {
                    released++;
                }
            }
            inFlight.store(0, std::memory_order_release);
        }
    });

    std::mt19937 rng(7);
    Ledger ledger;
    bool allReached = true;
    int kicks = 0, injected = 0;
    for (int i = 0; i < 600; ++i) {
        // 主 submit 在 GPU 上等的值：一定會到
        if (ledger.waitValue() != 0 && !tl.wait(ledger.waitValue(), UINT64_C(2000000000))) {
            allReached = false;
            break;
        }
        if (inFlight.load(std::memory_order_acquire) != 0) {
            continue;
        }
        const Ticket t = ledger.next();
        tl.signal(t.in);  // marker
        ledger.markerSubmitted(t);
        if (rng() % 20 == 0) {
            continue;  // 提早返回
        }
        const bool fail = rng() % 8 == 0;
        injected += fail ? 1 : 0;
        kicks++;
        {
            std::lock_guard<std::mutex> lk(qm);
            queue.push_back({t, fail});
            inFlight.store(1, std::memory_order_release);
        }
        qcv.notify_one();
        ledger.handedOff(t);
    }
    {
        std::lock_guard<std::mutex> lk(qm);
        stop.store(true);
    }
    qcv.notify_all();
    worker.join();
    CHECK(allReached);
    CHECK(!tl.wentBackwards);
    CHECK(kicks > 100);
    CHECK(injected > 5);
    CHECK(released.load() == injected);
}

} // namespace

int main()
{
    testLedger();
    testOldBehaviourHangs();
    testFailureReleases();
    testWaitsForMarkerFirst();
    testErrorPaths();
    testRandomSequences();
    testTwoThreads();
    return report("nvof_timeline");
}
