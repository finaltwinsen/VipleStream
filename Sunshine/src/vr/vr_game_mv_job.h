/**
 * @file src/vr/vr_game_mv_job.h
 * @brief §VR-GAME-MV（M-MV1）：一張編碼影像配到的遊戲 MV 的非同步壓縮工作。
 *
 * 擷取執行緒只把 SHM 的 payload 複製出來（seqlock 驗證需要），量化＋Planar＋LZ4 交給背景執行緒：
 * 360×180 一幀在 host 上約 0.4 ms（變化大的畫面約 1.1 ms），放在擷取執行緒會直接加在延遲上；
 * 而 MV 要到影像編碼完、送網路時（M-MV2）才用得到，那時壓縮早就做完。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

namespace video {

  struct vr_game_mv_job_t {
    enum : uint8_t {
      pending = 0,
      ready = 1,
      failed = 2,
    };

    /// wait_state() 的結果。逾時和失敗要分得出來：前者是這張等不到（之後會好），後者是工作本身失敗或結果為空。
    enum class wait_state_t : uint8_t {
      ready = 0,
      failed = 1,
      timeout = 2,
    };

    std::atomic<uint8_t> state {pending};  ///< 背景執行緒寫完 compressed 之後才以 release 設成 ready／failed
    std::vector<uint8_t> compressed;  ///< vr::mv_codec 的壓縮流（含 12 B 標頭）；state == ready 之後唯讀
    double encode_us = 0.0;  ///< 背景執行緒的量化＋壓縮耗時

    /**
     * @brief 等到不是 pending（最多 timeout），回傳 ready／failed／timeout。
     *        只給送出端（M-MV2）與傾印用，擷取執行緒不可呼叫。
     *
     * §VR-GAME-MV-WAKE：Linux 上背景壓縮工作在另一條執行緒，廣播執行緒若一路 yield()，
     * 會佔著同一顆 CPU 把剛被叫醒的編碼執行緒擠到排不到，直到期限（實測每 10 秒 0～5 次），那一張就沒有向量。
     * 所以頭約 100 µs 先 yield() 讓出（工作本身很快，能不睡就不睡），之後改成每次真的睡 50 µs 左右把 CPU 讓出去
     * （Linux 的 timer slack 會讓實際時間落在 50～100 µs）。
     * Windows 的 sleep 粒度會讓短等待膨脹成 1～15 ms、反而吃掉整幀預算，所以維持原本的 yield()。
     */
    wait_state_t wait_state(std::chrono::microseconds timeout) const noexcept {
      const auto start = std::chrono::steady_clock::now();
      const auto deadline = start + timeout;
#ifndef _WIN32
      const auto yield_until = start + std::chrono::microseconds(100);
#endif
      for (;;) {
        const uint8_t s = state.load(std::memory_order_acquire);
        if (s != pending) {
          return s == ready ? wait_state_t::ready : wait_state_t::failed;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          return wait_state_t::timeout;
        }
#ifndef _WIN32
        if (now < yield_until) {
          std::this_thread::yield();
        } else {
          std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
#else
        std::this_thread::yield();
#endif
      }
    }

    /// 保留給既有呼叫端：ready 才算等到（failed 與 timeout 都是 false）；要分辨兩者用 wait_state()。
    bool wait_ready(std::chrono::microseconds timeout) const noexcept {
      return wait_state(timeout) == wait_state_t::ready;
    }
  };

}  // namespace video
