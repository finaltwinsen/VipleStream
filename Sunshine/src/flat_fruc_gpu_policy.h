/**
 * @file src/flat_fruc_gpu_policy.h
 * @brief §FLAT-FRUC-SRV-IGPU：主機顯示卡是內顯還是獨顯、要不要先縮一半再估，以及向量格子的選擇規則。
 *
 * 只有純計算，不碰 DXGI／D3D11／Vulkan。內顯判定由 Windows 端把 DXGI_ADAPTER_DESC1 的 VendorId 與
 * DedicatedVideoMemory 餵進來，Linux 直接看 Vulkan 的裝置類型；縮一半與格子的規則兩邊共用。單元測試：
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
   * §FLAT-MV-HALF（2026-12-23）：估計器先把畫面縮一半再找運動。
   *
   * 內顯一律縮：1080p 每張由約 4 ms 降到約 1.5 ms，遊戲吃滿內顯時少掉的幀率由約兩成降到約 6%。獨顯只有畫面比 2560×1440 大才縮
   * （成本與向量流量跟著面積走；4K 縮了之後估計器吃的就是 1080p）；其餘維持原尺寸，細線比較清楚。
   */
  constexpr bool half_input(bool integrated, int src_w, int src_h) {
    return integrated || static_cast<std::int64_t>(src_w) * src_h > 2560LL * 1440;
  }

  /**
   * §FLAT-MV-WIDE（2026-12-29）：最粗那一層水平找多遠，單位是那一層的格（16 個估計器像素）。垂直固定 8 格。
   *
   * 原本水平也是 8 格＝每張 128 像素。30 fps 時快速轉視角一張就超過，那之後的向量全部是錯的，而且看不出來沒把握，
   * client 每隔一張就畫出一張位置亂掉的畫面。32 格＝512 像素。內顯維持 8 格：它一律先縮一半，本來就找得到兩倍遠，
   * 而且多出來的比對它負擔不起。
   */
  constexpr std::uint32_t search_columns(bool integrated) {
    return integrated ? 8 : 32;
  }

  /**
   * 估計器內部的尺寸。half 時各層都從縮過的畫面算起，輸出格數、標頭的格子大小與向量單位（原始畫面的像素）完全不變，
   * client 看不出差別：ceil(ceil(a／2)／(c／2)) ＝ ceil(a／c)。
   */
  struct est_plan_t {
    int w = 0, h = 0;  ///< 估計器吃的亮度圖（縮一半時四捨五入到大的那邊）
    int g8w = 0, g8h = 0;  ///< 細化用的 1/8 網格
    int g16w = 0, g16h = 0;  ///< 窮舉用的 1/16 網格
    int gw = 0, gh = 0;  ///< 輸出網格
    int pack_k = 1;  ///< 一個輸出格＝幾乘幾個 1/8 格
    float step = 1.0f;  ///< 量化步距（估計器的像素）＝原始畫面的 1 像素
  };

  constexpr est_plan_t plan_estimate(bool half, int src_w, int src_h, int cell_log2) {
    est_plan_t p;
    p.w = half ? (src_w + 1) / 2 : src_w;
    p.h = half ? (src_h + 1) / 2 : src_h;
    const int cell_est_log2 = half ? cell_log2 - 1 : cell_log2;
    const int cell = 1 << cell_est_log2;
    p.g8w = (p.w + 7) / 8;
    p.g8h = (p.h + 7) / 8;
    p.g16w = (p.w + 15) / 16;
    p.g16h = (p.h + 15) / 16;
    p.gw = (p.w + cell - 1) / cell;
    p.gh = (p.h + cell - 1) / cell;
    p.pack_k = cell_est_log2 > 3 ? 1 << (cell_est_log2 - 3) : 1;
    p.step = half ? 0.5f : 1.0f;
    return p;
  }

  /**
   * 這一場的初始向量格子（log2）。
   *
   * 縮一半的場次一律 32 px（實測每一段都比原尺寸配 64 px 好，流量也夠小）；沒縮的照原本規則：
   * 低碼率（< 15 Mbps）32 px，否則 16 px。
   */
  inline int initial_cell_log2(bool half, int bitrate_kbps) {
    if (half) {
      return coarse_cell_log2;
    }
    return (bitrate_kbps > 0 && bitrate_kbps < 15000) ? coarse_cell_log2 : default_cell_log2;
  }

  /// 估計器量到實際畫面尺寸之後決定縮一半時，格子至少要 32 px（開編碼器時只知道螢幕的尺寸，可能不同）
  constexpr int cell_for_input(bool half, int cell_log2) {
    return half && cell_log2 < coarse_cell_log2 ? coarse_cell_log2 : cell_log2;
  }

  /** 成本超支時還能不能再粗一級（只有內顯、且還沒到 64 px）。 */
  inline bool can_coarsen(bool integrated, int cell_log2) {
    return integrated && cell_log2 < max_cell_log2;
  }

  inline int coarser(int cell_log2) {
    return std::min(cell_log2 + 1, max_cell_log2);
  }

}  // namespace flat_fruc_gpu
