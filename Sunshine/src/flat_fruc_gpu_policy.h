/**
 * @file src/flat_fruc_gpu_policy.h
 * @brief §FLAT-FRUC-SRV-IGPU：主機顯示卡是內顯還是獨顯，以及向量格子的選擇規則。
 *
 * 只有純計算，不碰 DXGI／D3D11，Windows 端把 DXGI_ADAPTER_DESC1 的 VendorId 與
 * DedicatedVideoMemory 餵進來，Linux／macOS 不呼叫（維持原本行為）。單元測試：
 * tests/unit/test_flat_fruc_gpu_policy.cpp。
 */
#pragma once

#include <algorithm>
#include <cstdint>

namespace flat_fruc_gpu {

  enum class kind_e {
    unknown,
    integrated,
    discrete,
  };

  // DXGI_ADAPTER_DESC1::VendorId
  constexpr unsigned vendor_intel = 0x8086;
  constexpr unsigned vendor_amd = 0x1002;
  constexpr unsigned vendor_nvidia = 0x10de;
  constexpr unsigned vendor_microsoft = 0x1414;  // Microsoft Basic Render Driver

  constexpr int min_cell_log2 = 3;       // 8 px（Linux 端接受的範圍下限）
  constexpr int default_cell_log2 = 4;   // 16 px：獨顯的預設
  constexpr int coarse_cell_log2 = 5;    // 32 px：低碼率或內顯加粗一級
  constexpr int max_cell_log2 = 6;       // 64 px：內顯最粗

  /**
   * 內顯判定。
   *
   * Intel／AMD 的內顯與 APU 專用記憶體很小（UMA 只切幾百 MB，甚至顯示 0）；
   * 同一家的獨顯至少 2 GB 以上。NVIDIA 在 Windows 上沒有內顯，一律當獨顯。
   * 判定不了（未知廠商）就回 unknown，呼叫端沿用原本的 16／32 px 規則。
   *
   * @param dedicated_video_memory DXGI_ADAPTER_DESC1::DedicatedVideoMemory（bytes）
   * @param software_adapter       DXGI_ADAPTER_FLAG_SOFTWARE（Microsoft Basic Render 等）
   * @param uma                    D3D11_FEATURE_DATA_D3D11_OPTIONS2::UnifiedMemoryArchitecture：
   *                               1＝跟 CPU 共用記憶體（內顯／APU）、0＝獨立顯示記憶體、-1＝查不到。
   *                               查得到時以它為準：AMD APU（例如 780M）在 BIOS 可以分到 2～4 GB 以上的
   *                               「專用」記憶體，只看 DedicatedVideoMemory 會被誤判成獨顯。
   */
  inline kind_e classify(unsigned vendor_id, unsigned long long dedicated_video_memory, bool software_adapter = false, int uma = -1) {
    if (software_adapter || vendor_id == vendor_microsoft) {
      return kind_e::integrated;
    }
    if (uma == 1) {
      return kind_e::integrated;
    }
    if (uma == 0 && (vendor_id == vendor_intel || vendor_id == vendor_amd || vendor_id == vendor_nvidia)) {
      return kind_e::discrete;
    }
    switch (vendor_id) {
      case vendor_intel:
      case vendor_amd:
        // 1 GiB 以下視為共用主記憶體的內顯／APU。
        return dedicated_video_memory < (1ull << 30) ? kind_e::integrated : kind_e::discrete;
      case vendor_nvidia:
        return kind_e::discrete;
      default:
        return kind_e::unknown;
    }
  }

  inline bool is_integrated(kind_e kind) {
    return kind == kind_e::integrated;
  }

  /**
   * 這一場的初始向量格子（log2）。
   *
   * 獨顯維持原本規則：低碼率（< 15 Mbps）32 px，否則 16 px。內顯直接加粗一級
   * （16→32、32→64），先降低向量成本，避免一開場就超支而被自動停用。
   */
  inline int initial_cell_log2(bool integrated, int bitrate_kbps) {
    const int base = (bitrate_kbps > 0 && bitrate_kbps < 15000) ? coarse_cell_log2 : default_cell_log2;
    return integrated ? std::min(base + 1, max_cell_log2) : base;
  }

  /** 成本超支時還能不能再粗一級（只有內顯、且還沒到 64 px）。 */
  inline bool can_coarsen(bool integrated, int cell_log2) {
    return integrated && cell_log2 < max_cell_log2;
  }

  inline int coarser(int cell_log2) {
    return std::min(cell_log2 + 1, max_cell_log2);
  }

}  // namespace flat_fruc_gpu
