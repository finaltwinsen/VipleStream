/**
 * @file src/thread_scratch.h
 * @brief §TLS-EXIT（2026-12-09）：每條執行緒一份、可重複使用的物件，取代「帶解構子的 static thread_local」。
 *
 * MinGW（emutls＋winpthreads＋mingw-w64 CRT）上，帶解構子的 thread_local 物件在執行緒結束時會 use-after-free：
 * winpthreads 的執行緒外殼在執行緒函式回傳後先跑 pthread key 的解構子，其中 libgcc 的 emutls_destroy 把這條執行緒
 * 所有 thread_local 的儲存區 free 掉；之後 _endthreadex → LdrShutdownThread → CRT 的 TLS callback（tls_atexit.c）
 * 才拿原本的位址呼叫解構子。2.0.545 在場次結束時因此 AV 在 stream::fec::fec_t::~fec_t（位移 0x21a8728）。
 *
 * 這裡的物件用 new 配置，指標存在 pthread key（winpthreads 自己的表，不經 emutls），執行緒結束時由 key 的解構子
 * delete——物件從來不在 emutls 的儲存區裡，跟 emutls_destroy 誰先誰後都安全。Linux／macOS 上行為相同（執行緒結束時
 * 解構）。不是 pthread 建立的執行緒（CreateThread）在 winpthreads 的 DLL_THREAD_DETACH callback 清掉。
 *
 * 規則：Windows 會編到的程式碼不要再新增帶非平凡解構子的 thread_local（平凡型別如 int、指標、std::array<uint8_t> 沒問題）；
 * 要每執行緒重複使用的緩衝改用 util::thread_scratch<T, Tag>()，或由執行緒函式的區域變數持有。
 */
#pragma once

#include <cstdlib>
#ifdef _MSC_VER
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#else
  #include <pthread.h>
#endif

namespace util {
  /**
   * @brief 回傳本執行緒的 T 實例（第一次呼叫時以 T() 建立）；執行緒結束時解構。
   * @tparam Tag 區分同型別的不同用途（例如兩個不同函式各要一份 std::vector<uint8_t>）。
   */
  template<class T, class Tag = void>
  T &thread_scratch() {
#ifdef _MSC_VER
    // MSVC 的 unit test 獨立編譯腳本（scripts/ut/ut_build.cmd）沒有 pthread.h，改用 Windows 原生 FLS（一樣在 heap 上配置、執行緒結束時釋放）
    struct fls_dtor {
      static VOID WINAPI run(PVOID p) {
        delete static_cast<T *>(p);
      }
    };
    static const DWORD key = [] {
      DWORD k = FlsAlloc(&fls_dtor::run);
      if (k == FLS_OUT_OF_INDEXES) {
        std::abort();
      }
      return k;
    }();
    auto *p = static_cast<T *>(FlsGetValue(key));
    if (!p) {
      p = new T();
      if (!FlsSetValue(key, p)) {
        delete p;
        std::abort();
      }
    }
    return *p;
#else
    static const pthread_key_t key = [] {
      pthread_key_t k;
      if (pthread_key_create(&k, [](void *p) {
            delete static_cast<T *>(p);
          }) != 0) {
        std::abort();
      }
      return k;
    }();
    auto *p = static_cast<T *>(pthread_getspecific(key));
    if (!p) {
      p = new T();
      if (pthread_setspecific(key, p) != 0) {
        std::abort();
      }
    }
    return *p;
#endif
  }
}  // namespace util
