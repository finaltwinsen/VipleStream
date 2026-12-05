/**
 * @file src/vr/viple_build_id.h
 * @brief §VRDUAL-7A：編譯期 build id（最後一個動到 driver 來源的提交前 12 hex，那些路徑有追蹤變更則標 dirty）。
 *
 * 範圍是 src/vr、src/platform/windows/steamvr_driver、third-party/openvr（driver 的全部來源），不是整個 repo 的 HEAD：
 * server 與 driver 各自在建置的不同時刻取值，取 HEAD 的話中間有任何提交就對不上（2026-12-05）。
 * 每次升版號都會變的 driver_version.h 不算在內（版號在握手時另外交換）。
 * 規則在 cmake/prep/write_viple_build_id.cmake 與 steamvr_driver/Get-VipleBuildId.ps1，兩份要一致
 * （scripts/test_viple_build_id.py 會比）。
 *
 * 放在既有的 hello.reserved[0]／welcome.reserved[0]（uint64_t）。0＝對方這欄沒填（舊版）。
 * 不改結構大小、不改 ABI 表的鍵、不加巨集到 vr_ipc_abi.h。不一致只記 log，握手不中止。
 *
 * 編碼：bit 63＝有填、bit 62＝dirty、bits 0–47＝該提交前 12 個十六進位數字。
 * 產生檔 viple_build_id_gen.h 由 cmake 或 Build-SteamVRDriver.ps1 寫入建置目錄。
 * 沒有產生檔（或 git 失敗）時本標頭自己定義 present＋hash 0，兩邊都這樣就視為相同。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

#if defined(__has_include)
#  if __has_include("viple_build_id_gen.h")
#    include "viple_build_id_gen.h"
#  endif
#endif

#ifndef VIPLE_BUILD_ID_PACKED
#  define VIPLE_BUILD_ID_PACKED 0x8000000000000000ull
#  define VIPLE_BUILD_ID_TEXT "unknown"
#endif

namespace viple_build_id {
  inline constexpr std::uint64_t k_packed = VIPLE_BUILD_ID_PACKED;
  inline constexpr std::uint64_t k_present_bit = 1ull << 63;
  inline constexpr std::uint64_t k_dirty_bit = 1ull << 62;
  inline constexpr std::uint64_t k_hash_mask = 0x0000FFFFFFFFFFFFull;

  /// 讓連結器留住字串（driver 有 /OPT:REF）。握手路徑會呼叫。
#if defined(_MSC_VER)
  __declspec(noinline)
#else
  __attribute__((noinline))
#endif
  inline const char *
  embedded_tag() {
    return "VIPLE_BID:" VIPLE_BUILD_ID_TEXT;
  }

  inline bool reported(std::uint64_t v) {
    return (v & k_present_bit) != 0;
  }

  /// 兩邊都是 0（舊版沒填）不算不一致。一邊有填、一邊是 0 才算。git 失敗的 unknown 對 unknown 算相同。
  inline bool same(std::uint64_t a, std::uint64_t b) {
    if (a == 0 && b == 0) {
      return true;
    }
    if (!reported(a) || !reported(b)) {
      return false;
    }
    // dirty 位元不參與比較（2026-11-28）：v2.0.318 正式版的 server 帶 -dirty、driver 不帶（兩個目標各自在不同時間點
    // 產生這個標頭，建置腳本同步版號檔的前後工作樹狀態不同），外部使用者每一場 VR 都看到「mismatch … restart SteamVR」的誤報。
    // 只比 commit：同一個 commit 的乾淨與 dirty 建置本來就分不出內容差異，留著只會誤報。文字仍照實印出 -dirty。
    const std::uint64_t mask = k_present_bit | k_hash_mask;
    return (a & mask) == (b & mask);
  }

  /// unreported、或 12 hex、或 12 hex 接 -dirty。hash 0 且有填印 000000000000（git 讀不到）。
  inline void format(std::uint64_t v, char *out, std::size_t n) {
    if (out == nullptr || n == 0) {
      return;
    }
    if (!reported(v)) {
      std::snprintf(out, n, "unreported");
      return;
    }
    const unsigned long long hash = static_cast<unsigned long long>(v & k_hash_mask);
    std::snprintf(out, n, "%012llx%s", hash, (v & k_dirty_bit) != 0 ? "-dirty" : "");
  }
}  // namespace viple_build_id
