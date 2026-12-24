// SPDX-License-Identifier: GPL-3.0-only
// 雙顯卡 layer 等待成本的離線微基準（純測試程式，不連產品路徑、不 include layer 任何標頭）。
//
// 量兩種情況的延遲與 CPU：
//   1. 條件 20 µs 以內就到（忙等有利的短等待）
//   2. 條件 0.1～1 ms 才到（等待時間長到足以攤掉事件喚醒成本）
// 方法：
//   spin      YieldProcessor() 忙等（Windows 與 Linux 都吃滿一個核心）
//   usleep20  現在 layer 的寫法：usleep(20) 輪詢。Windows 的 MinGW usleep(20) 是 Sleep(0)，實際是忙等；
//             Linux 會真的睡約 20 µs（受排程與計時器鬆弛影響，這裡不模擬 Linux 結果）
//   wake      Windows：WaitOnAddress／WakeByAddressSingle；Linux：FUTEX_WAIT_PRIVATE／FUTEX_WAKE_PRIVATE
//   event     Windows：手動重設 Event＋WaitForSingleObject／SetEvent（Linux 不跑）
// 每個樣本量：從等待開始到看到條件（total）、從生產端信號到消費者回來（wake）；CPU 是消費者執行緒
// 在整批（約 300 ms）的 CPU 時間 ÷ 牆鐘時間，Windows 用 GetThreadTimes、Linux 用 CLOCK_THREAD_CPUTIME_ID。
//
// 編譯（Windows Git Bash／MSYS2 ucrt64）：
//   g++ -O2 -std=c++17 Sunshine/tests/linux_vr/wait_wake_bench.cpp -o wait_wake_bench.exe -lsynchronization -pthread
// 編譯（Linux）：
//   g++ -O2 -std=c++17 -pthread Sunshine/tests/linux_vr/wait_wake_bench.cpp -o wait_wake_bench

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  #include <synchapi.h>
  #include <time.h>
  #include <unistd.h>
#else
  #include <ctime>
  #include <linux/futex.h>
  #include <sys/syscall.h>
  #include <unistd.h>
#endif

namespace {

  inline uint64_t now_ns() {
#ifdef _WIN32
    static const int64_t freq = [] {
      LARGE_INTEGER f;
      QueryPerformanceFrequency(&f);
      return (int64_t) f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const int64_t s = c.QuadPart / freq, r = c.QuadPart % freq;
    return (uint64_t) s * 1000000000ull + (uint64_t) (((__int128) r * 1000000000ll) / freq);
#else
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
#endif
  }

#ifdef _WIN32
  HANDLE g_self_thread = nullptr;
  inline uint64_t thread_cpu_ns() {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(g_self_thread ? g_self_thread : GetCurrentThread(), &c, &e, &k, &u)) return 0;
    ULARGE_INTEGER kk, uu;
    kk.LowPart = k.dwLowDateTime;
    kk.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime;
    uu.HighPart = u.dwHighDateTime;
    return ((uint64_t) kk.QuadPart + (uint64_t) uu.QuadPart) * 100ull;
  }
#else
  inline uint64_t thread_cpu_ns() {
    timespec ts {};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
  }
#endif

  enum Method { kSpin = 0, kPoll20, kWake, kEvent, kMethodsWin, kMethodsPosix = 3 };

  std::atomic<int> g_ready {0};
  std::atomic<int> g_iter_consumer {0};
  std::atomic<int> g_iter_producer {0};
  std::atomic<uint64_t> g_t0 {0};
  std::atomic<uint64_t> g_t_signal {0};
  int g_method = kSpin;
#ifdef _WIN32
  HANDLE g_event = nullptr;
#endif

  void wait_ready() {
    if (g_method == kSpin) {
      while (!g_ready.load(std::memory_order_acquire)) {
#ifdef _WIN32
        YieldProcessor();
#else
        __builtin_ia32_pause();
#endif
      }
    } else if (g_method == kPoll20) {
      while (!g_ready.load(std::memory_order_acquire)) usleep(20);
    } else if (g_method == kWake) {
#ifdef _WIN32
      int v = 0;
      while (g_ready.load(std::memory_order_acquire) == 0)
        WaitOnAddress((volatile void *) &g_ready, &v, sizeof(int), 100);
#else
      static_assert(sizeof(g_ready) == sizeof(int), "futex word");
      int *word = reinterpret_cast<int *>(&g_ready);
      while (g_ready.load(std::memory_order_acquire) == 0) {
        timespec ts {0, 100000000};
        syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, 0, &ts, nullptr, 0);
      }
#endif
    } else {
#ifdef _WIN32
      WaitForSingleObject(g_event, 1000);
#else
      abort();
#endif
    }
  }

  void signal_ready() {
    g_ready.store(1, std::memory_order_release);
    if (g_method == kWake) {
#ifdef _WIN32
      WakeByAddressSingle((PVOID) &g_ready);
#else
      syscall(SYS_futex, reinterpret_cast<int *>(&g_ready), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#endif
    } else if (g_method == kEvent) {
#ifdef _WIN32
      SetEvent(g_event);
#endif
    }
  }

  struct Stats {
    double p50_total_us = 0, p95_total_us = 0, max_total_us = 0;
    double p50_wake_us = 0, p95_wake_us = 0;
    double cpu_pct = 0;
  };

  double percentile(std::vector<double> &v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const std::size_t i = std::min(v.size() - 1, (std::size_t) (p * (v.size() - 1) + 0.5));
    return v[i];
  }

  Stats run_case(uint64_t delay_us, int method) {
    g_method = method;
    const int iters = std::max(300, (int) (300000ull / delay_us));
    std::vector<double> total, wake;
    total.reserve((size_t) iters);
    wake.reserve((size_t) iters);
    g_iter_consumer.store(0);
    g_iter_producer.store(0);
    g_ready.store(0, std::memory_order_relaxed);

    std::thread producer([&] {
      for (int i = 0; i < iters; ++i) {
        while (g_iter_consumer.load(std::memory_order_acquire) != i + 1) {
#ifdef _WIN32
          YieldProcessor();
#else
          __builtin_ia32_pause();
#endif
        }
        const uint64_t t0 = g_t0.load(std::memory_order_acquire);
        while (now_ns() < t0 + delay_us * 1000ull) {
#ifdef _WIN32
          YieldProcessor();
#else
          __builtin_ia32_pause();
#endif
        }
        const uint64_t ts = now_ns();
        g_t_signal.store(ts, std::memory_order_relaxed);
        signal_ready();
        g_iter_producer.store(i + 1, std::memory_order_release);
      }
    });

    const uint64_t wall0 = now_ns();
    const uint64_t cpu0 = thread_cpu_ns();
    for (int i = 0; i < iters; ++i) {
      g_ready.store(0, std::memory_order_relaxed);
#ifdef _WIN32
      if (method == kEvent) ResetEvent(g_event);
#endif
      const uint64_t t0 = now_ns();
      g_t0.store(t0, std::memory_order_relaxed);
      g_iter_consumer.store(i + 1, std::memory_order_release);
      wait_ready();
      const uint64_t t1 = now_ns();
      const uint64_t ts = g_t_signal.load(std::memory_order_relaxed);
      while (g_iter_producer.load(std::memory_order_acquire) != i + 1) {
#ifdef _WIN32
        YieldProcessor();
#else
        __builtin_ia32_pause();
#endif
      }
      total.push_back((double) (t1 - t0) / 1000.0);
      wake.push_back(ts <= t1 ? (double) (t1 - ts) / 1000.0 : 0.0);
    }
    const uint64_t wall1 = now_ns();
    const uint64_t cpu1 = thread_cpu_ns();
    producer.join();

    Stats s;
    s.p50_total_us = percentile(total, 0.50);
    s.p95_total_us = percentile(total, 0.95);
    s.max_total_us = percentile(total, 1.0);
    s.p50_wake_us = percentile(wake, 0.50);
    s.p95_wake_us = percentile(wake, 0.95);
    s.cpu_pct = wall1 > wall0 ? 100.0 * (double) (cpu1 - cpu0) / (double) (wall1 - wall0) : 0.0;
    return s;
  }

}  // namespace

int main() {
#ifdef _WIN32
  g_self_thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
  g_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
  const int methods = kMethodsWin;
#else
  const int methods = kMethodsPosix;
#endif
  static const char *const kNames[] = {"spin", "usleep20", "wake", "event"};
  printf("delay_us method    p50_total  p95_total  max_total  wake_p50  wake_p95  cpu_pct\n");
  const uint64_t delays[] = {10, 20, 50, 100, 250, 500, 1000};
  for (uint64_t d : delays) {
    for (int m = 0; m < methods; ++m) {
      const Stats s = run_case(d, m);
      printf("%-8llu %-9s %9.1f %10.1f %10.1f %9.1f %9.1f %8.1f\n", (unsigned long long) d, kNames[m], s.p50_total_us, s.p95_total_us, s.max_total_us, s.p50_wake_us,
             s.p95_wake_us, s.cpu_pct);
    }
  }
#ifdef _WIN32
  if (g_event) CloseHandle(g_event);
  if (g_self_thread) CloseHandle(g_self_thread);
#endif
  return 0;
}
