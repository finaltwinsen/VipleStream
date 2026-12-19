/**
 * @file src/platform/linux/flat_mv_gpu_hint.h
 * @brief §FLAT-MV-GPU-ALIGN：擷取端與編碼端把自己開的 DRM 節點記在這裡，平面向量的 Vulkan 裝置選卡時拿來對齊。
 *
 * header-only（inline 變數），所以沒有編 Vulkan 的建置（flat_fruc_mv_vk.cpp 不在）也能照樣呼叫，不必加 #ifdef。
 * 只記裝置號碼（st_rdev 原值），不留 fd。這個標頭刻意不引入 <sys/sysmacros.h>：那裡的 major()／minor() 是巨集，
 * 帶進擷取與編碼的原始檔會改到它們後面的標頭；拆成 major:minor 只在 flat_fruc_mv_vk.cpp 做。
 *
 * §FLAT-MV-HINT-SESSION：場次的選卡不看這裡的全域值，看編碼裝置自己帶的 encode_device_t::capture_drm_rdev／
 * encoder_drm_rdev（建立時寫入）。全域值是整個行程共用的，另一個 client 的 /launch 觸發編碼器探測時會被改寫，
 * 進行中的場次之後重建編碼器就會照別人的卡搬運算裝置。note_*() 因此回傳節點，呼叫端存進自己的編碼裝置。
 *
 * 全域值只剩一個用途：還沒有任何場次時（available() 第一次被問），運算裝置先開在最近一次擷取／編碼用的那張卡上，
 * 第一場多半不必再搬。platf::display() 每次建立擷取時先呼叫 reset_for_new_display() 清掉兩個值，不留更早那一次的。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <sys/stat.h>

namespace platf::flat_mv_hint {
  /// 0＝沒有提示（DRM 字元裝置的 st_rdev 不會是 0；encode_device_t 的兩個欄位同值）
  constexpr std::uint64_t k_none = 0;

  inline std::atomic<std::uint64_t> g_capture_rdev {k_none};
  inline std::atomic<std::uint64_t> g_encoder_rdev {k_none};

  inline std::uint64_t rdev_of_stat(const struct stat &st) {
    if (!S_ISCHR(st.st_mode)) {
      return k_none;
    }
    return static_cast<std::uint64_t>(st.st_rdev);
  }

  inline std::uint64_t rdev_of_fd(int fd) {
    struct stat st {};
    if (fd < 0 || fstat(fd, &st) != 0) {
      return k_none;
    }
    return rdev_of_stat(st);
  }

  inline std::uint64_t rdev_of_path(const char *path) {
    struct stat st {};
    if (!path || stat(path, &st) != 0) {
      return k_none;
    }
    return rdev_of_stat(st);
  }

  /// platf::display() 每次建立擷取之前呼叫：上一次（探測或上一場）留下的提示不帶到這一次
  inline void reset_for_new_display() {
    g_capture_rdev.store(k_none, std::memory_order_relaxed);
    g_encoder_rdev.store(k_none, std::memory_order_relaxed);
  }

  /// KMS 擷取選定螢幕所在的 card 時呼叫。回傳那個節點（k_none＝查不到）
  inline std::uint64_t note_capture_fd(int fd) {
    const auto rdev = rdev_of_fd(fd);
    if (rdev != k_none) {
      g_capture_rdev.store(rdev, std::memory_order_relaxed);
    }
    return rdev;
  }

  /// 編碼裝置（VAAPI、GL→CUDA）開好自己的 DRM fd 時呼叫。回傳那個節點（k_none＝查不到）
  inline std::uint64_t note_encoder_fd(int fd) {
    const auto rdev = rdev_of_fd(fd);
    if (rdev != k_none) {
      g_encoder_rdev.store(rdev, std::memory_order_relaxed);
    }
    return rdev;
  }

  /// Vulkan 編碼器照 render node 路徑選到裝置時呼叫。回傳那個節點（k_none＝查不到）
  inline std::uint64_t note_encoder_path(const char *path) {
    const auto rdev = rdev_of_path(path);
    if (rdev != k_none) {
      g_encoder_rdev.store(rdev, std::memory_order_relaxed);
    }
    return rdev;
  }
}  // namespace platf::flat_mv_hint
