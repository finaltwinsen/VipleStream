// §CM-TASK-GATE：backend/taskgate.h 的單元測試（只用標準函式庫；run.sh 以 ThreadSanitizer 與 AddressSanitizer 各跑一次）
#include "backend/taskgate.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

static int g_Failures = 0;
static int g_Checks = 0;

static void check(bool ok, const char* what)
{
    g_Checks++;
    if (!ok) {
        g_Failures++;
        std::printf("FAIL %s\n", what);
    }
}

static long long msSince(Clock::time_point t0)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
}

static void basics()
{
    auto gate = std::make_shared<TaskGate>();
    check(!gate->closed(), "a new gate is open");
    {
        const TaskGate::Scope outer(gate);
        const TaskGate::Scope inner(gate);
        check(outer && inner, "scopes can be entered while the gate is open, also twice at the same time");
    }
    {
        TaskGate::Scope scope(gate);
        scope.leave();
        check(!scope, "a scope is no longer valid after leaving early");
        scope.leave();  // 再離開一次不可以多扣
        const auto t0 = Clock::now();
        gate->close();
        check(msSince(t0) < 100, "close() does not wait for a scope that already left");
    }
    check(gate->closed(), "closed() after close()");
    const TaskGate::Scope late(gate);
    check(!late, "nobody gets in after close()");
    gate->close();
    check(true, "closing twice returns");
}

static void closeWaitsForTheInside()
{
    auto gate = std::make_shared<TaskGate>();
    std::atomic<bool> inside {false};
    int written = 0;  // 刻意不是 atomic：close() 返回之後一定看得到，ThreadSanitizer 會檢查
    std::thread worker([&] {
        const TaskGate::Scope scope(gate);
        inside = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        written = 42;
    });
    while (!inside) {
        std::this_thread::yield();
    }
    gate->close();
    check(written == 42, "close() returns only after the work inside the gate is done");
    worker.join();
}

static void closeDoesNotWaitForTheOutside()
{
    // 門外的長工作（等 PIN、STUN）不可以拖住擁有者的解構
    auto gate = std::make_shared<TaskGate>();
    std::atomic<bool> outside {false};
    std::atomic<bool> dropped {false};
    std::thread worker([&] {
        {
            const TaskGate::Scope scope(gate);
            check(static_cast<bool>(scope), "the task starts while the gate is open");
        }
        outside = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        const TaskGate::Scope again(gate);
        dropped = !again;
    });
    while (!outside) {
        std::this_thread::yield();
    }
    const auto t0 = Clock::now();
    gate->close();
    check(msSince(t0) < 300, "close() does not wait for a task that is outside the gate");
    worker.join();
    check(dropped, "the task finds the gate closed when it comes back");
}

// 很多條執行緒一直進出，同時擁有者被刪掉：碰到已釋放的記憶體時 sanitizer 會叫
static void ownerGoesAwayUnderLoad()
{
    struct Owner {
        std::shared_ptr<TaskGate> gate = std::make_shared<TaskGate>();
        std::atomic<long> touched {0};
        ~Owner()
        {
            gate->close();
            touched = -1;
        }
    };
    long total = 0;
    for (int round = 0; round < 200; round++) {
        auto* owner = new Owner;
        std::vector<std::thread> workers;
        std::atomic<long> seen {0};
        for (int i = 0; i < 6; i++) {
            workers.emplace_back([owner, gate = owner->gate, &seen] {
                for (;;) {
                    const TaskGate::Scope scope(gate);
                    if (!scope) {
                        return;
                    }
                    if (owner->touched.fetch_add(1) < 0) {
                        std::printf("FAIL touched a destroyed owner\n");
                        std::_Exit(1);
                    }
                    seen++;
                }
            });
        }
        std::this_thread::sleep_for(std::chrono::microseconds(50 * (round % 20)));
        delete owner;
        for (std::thread& t : workers) {
            t.join();
        }
        total += seen;
    }
    check(total > 0, "the workers did touch the owner while it was alive");
}

int main()
{
    basics();
    closeWaitsForTheInside();
    closeDoesNotWaitForTheOutside();
    ownerGoesAwayUnderLoad();
    std::printf("task_gate_test: %d checks, %d failure(s)\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
