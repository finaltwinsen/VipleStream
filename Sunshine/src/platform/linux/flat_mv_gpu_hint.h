/**
 * @file src/platform/linux/flat_mv_gpu_hint.h
 * @brief §FLAT-MV-GPU-ALIGN：擷取端與編碼端把自己開的 DRM 節點記在這裡，平面向量的 Vulkan 裝置選卡時拿來對齊。
 *
 * header-only（inline 變數），所以沒有編 Vulkan 的建置（flat_fruc_mv_vk.cpp 不在）也能照樣呼叫，不必加 #ifdef。
 * 只記裝置號碼（st_rdev 原值），不留 fd。這個標頭刻意不引入 <sys/sysmacros.h>：那裡的 major()／minor() 是巨集，
 * 帶進擷取與編碼的原始檔會改到它們後面的標頭；拆成 major:minor 只在 flat_fruc_mv_vk.cpp 做。
 *
 * 提示只在「這一次建立的擷取＋編碼裝置」之間有效：platf::display() 每次建立擷取時先呼叫 reset_for_new_display()
 * 清掉兩個提示，之後由實際建起來的擷取（KMS）與編碼裝置各自寫入。不清的話，啟動探測用 KMS、場次改用其他擷取
 *（KWin 虛擬螢幕、portal）時，舊的擷取提示會壓過這一場編碼器的提示。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <sys/stat.h>

namespace platf::flat_mv_hint {
  /// 0＝沒有提示（DRM 字元裝置的 st_rdev 不會是 0）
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

  /// KMS 擷取選定螢幕所在的 card 時呼叫
  inline void note_capture_fd(int fd) {
    if (const auto rdev = rdev_of_fd(fd); rdev != k_none) {
      g_capture_rdev.store(rdev, std::memory_order_relaxed);
    }
  }

  /// 編碼裝置（VAAPI、GL→CUDA）開好自己的 DRM fd 時呼叫
  inline void note_encoder_fd(int fd) {
    if (const auto rdev = rdev_of_fd(fd); rdev != k_none) {
      g_encoder_rdev.store(rdev, std::memory_order_relaxed);
    }
  }

  /// Vulkan 編碼器照 render node 路徑選到裝置時呼叫
  inline void note_encoder_path(const char *path) {
    if (const auto rdev = rdev_of_path(path); rdev != k_none) {
      g_encoder_rdev.store(rdev, std::memory_order_relaxed);
    }
  }
}  // namespace platf::flat_mv_hint
