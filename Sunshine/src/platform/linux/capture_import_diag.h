/**
 * @file src/platform/linux/capture_import_diag.h
 * @brief §CAP-IMPORT-DIAG：編碼裝置把擷取到的 DMA-BUF 匯入自己的 EGL 時，成功／失敗的累計張數與診斷用的純函式。
 *
 * header-only（inline 變數），和 flat_mv_gpu_hint.h 同樣的理由：cuda.cpp、vaapi.cpp、vulkan_encode.cpp 在沒有編 KWin 虛擬螢幕的建置也照樣呼叫，
 * 不必加 #ifdef。只用標準函式庫，tests/unit 在每個平台都能編。
 *
 * 用途：
 *  1. kwin_vdisplay 退回一般擷取期間看這兩個計數：一張都匯入不了就提早結束退回（§LINUX-VDISP-FALLBACK）。
 *  2. 匯入失敗時印一行帶 fourcc、modifier、擷取與編碼各自的 DRM 節點的 log，分辨「不同顯示卡」與「格式不支援」。
 *  3. 同一場連續匯入失敗時重建擷取（§CAP-HEAL，capture_heal_policy.h）。
 *
 * 編碼器探測用的假影像（sequence 0）不經過匯入，不會動到這裡的計數。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace platf::import_diag {

  inline std::atomic<std::uint64_t> g_ok {0};  ///< 匯入成功的張數（行程啟動後累計）
  inline std::atomic<std::uint64_t> g_fail {0};  ///< 匯入失敗的張數（行程啟動後累計）

  inline void note_ok() {
    g_ok.fetch_add(1, std::memory_order_relaxed);
  }

  /// 回傳這是第幾次失敗（1 起算）
  inline std::uint64_t note_fail() {
    return g_fail.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  inline std::uint64_t ok_count() {
    return g_ok.load(std::memory_order_relaxed);
  }

  inline std::uint64_t fail_count() {
    return g_fail.load(std::memory_order_relaxed);
  }

  /// 失敗的診斷 log 限量：第 1、2、4、8、16 … 次才印（匯入每一張都失敗時編碼器約每 0.5 秒重建一次，不限量會洗版）
  inline bool should_log_failure(std::uint64_t nth) {
    return nth != 0 && (nth & (nth - 1)) == 0;
  }

  /// DRM fourcc 轉成四個字元（例如 0x34325241 → "AR24"）；不可列印的位元組印成 '?'
  inline std::string fourcc_text(std::uint32_t fourcc) {
    std::string s(4, '?');
    for (int i = 0; i < 4; ++i) {
      const auto c = static_cast<unsigned char>((fourcc >> (8 * i)) & 0xff);
      if (c >= 0x20 && c < 0x7f) {
        s[static_cast<std::size_t>(i)] = static_cast<char>(c);
      }
    }
    return s;
  }

  // Linux 的 dev_t 編碼（同 glibc 的 gnu_dev_major／gnu_dev_minor）。這裡自己拆，不引入 <sys/sysmacros.h>：
  // 那裡的 major()／minor() 是巨集，帶進擷取與編碼的原始檔會改到後面的標頭（見 flat_mv_gpu_hint.h 的說明）。
  inline unsigned dev_major(std::uint64_t rdev) {
    return static_cast<unsigned>(((rdev >> 8) & 0xfffu) | ((rdev >> 32) & ~std::uint64_t {0xfff}));
  }

  inline unsigned dev_minor(std::uint64_t rdev) {
    return static_cast<unsigned>((rdev & 0xffu) | ((rdev >> 12) & ~std::uint64_t {0xff}));
  }

  /// "226:1" 這種寫法；0（沒有記錄）印成 "none"
  inline std::string dev_text(std::uint64_t rdev) {
    if (rdev == 0) {
      return "none";
    }
    return std::to_string(dev_major(rdev)) + ':' + std::to_string(dev_minor(rdev));
  }

  enum class same_e {
    unknown,  ///< 有一邊沒有記錄，或兩邊節點種類不同（一邊是 card、一邊是 render node）比不出來
    same,
    different,
  };

  /**
   * @brief 擷取與編碼開的是不是同一個 DRM 裝置。
   * 兩邊都是 primary node（card*，minor 0–63）或都是 render node（renderD*，minor 128 起）才比；混著的回 unknown
   *（card 與 render node 的對應要查 sysfs，這裡不做）。
   */
  inline same_e same_drm_device(std::uint64_t capture_rdev, std::uint64_t encoder_rdev) {
    if (capture_rdev == 0 || encoder_rdev == 0) {
      return same_e::unknown;
    }
    if (dev_major(capture_rdev) != dev_major(encoder_rdev)) {
      return same_e::unknown;
    }
    const bool cap_render = dev_minor(capture_rdev) >= 128;
    const bool enc_render = dev_minor(encoder_rdev) >= 128;
    if (cap_render != enc_render) {
      return same_e::unknown;
    }
    return capture_rdev == encoder_rdev ? same_e::same : same_e::different;
  }

  inline const char *to_string(same_e s) {
    switch (s) {
      case same_e::same:
        return "yes";
      case same_e::different:
        return "no";
      case same_e::unknown:
        break;
    }
    return "unknown";
  }

}  // namespace platf::import_diag
