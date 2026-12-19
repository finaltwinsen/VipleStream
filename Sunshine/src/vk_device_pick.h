/**
 * @file src/vk_device_pick.h
 * @brief §FLAT-MV-GPU-ALIGN：多張同級顯示卡時，Vulkan 運算裝置對齊擷取／編碼所在的那張（純邏輯，不含 vulkan.h，給單元測試用）。
 *
 * 原本的挑法是「類型分數最高的第一張」（獨顯 3、內顯 2、其他 1）。主機有兩張獨顯時，Vulkan 列舉順序的第一張
 * 不一定是擷取或編碼用的那張：擷取的 dmabuf 匯入不了（改走每幀 CPU 上傳，或這一場沒有向量），向量運算也可能落在
 * 另一張卡上。這裡只在「類型分數並列最高」的裝置之間用 DRM 節點對齊——優先擷取（dmabuf 是那張卡匯出的，同卡才能
 * 零複製匯入），其次編碼器；都對不上就照原本的第一張。獨顯對內顯的取捨不變（提示指到內顯時仍選獨顯），
 * 不看廠牌、不看型號。
 *
 * §REVIEW-1219：不修——一獨一內（擷取與編碼在內顯、運算在獨顯）仍然跨卡，刻意維持原行為：內顯算向量幾乎必定
 * 超出每幀預算（§FLAT-FRUC-SRV-IGPU）。要不要讓內顯也能被對齊，等有那種機器量過 gpu_ms 與 path= 再決定。
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace vk_device_pick {
  /// 0＝沒有這個節點／沒有提示
  constexpr std::uint64_t k_no_node = 0;

  /// DRM 節點（/dev/dri/cardN 或 renderDN）的裝置號碼打包成一個值；最高位固定為 1，所以不會等於 k_no_node
  constexpr std::uint64_t node_key(std::uint64_t dev_major, std::uint64_t dev_minor) {
    return 0x8000000000000000ull | ((dev_major & 0x7FFFFFFFull) << 32) | (dev_minor & 0xFFFFFFFFull);
  }

  constexpr std::uint32_t key_major(std::uint64_t key) {
    return static_cast<std::uint32_t>((key >> 32) & 0x7FFFFFFFull);
  }

  constexpr std::uint32_t key_minor(std::uint64_t key) {
    return static_cast<std::uint32_t>(key & 0xFFFFFFFFull);
  }

  /// 一張可用的 Vulkan 裝置（呼叫端已濾掉格式／佇列不合的）
  struct cand_t {
    int type_score = 0;  ///< 獨顯 3、內顯 2、其他 1
    std::uint64_t primary = k_no_node;  ///< VK_EXT_physical_device_drm 的 primary 節點；沒有就 k_no_node
    std::uint64_t render = k_no_node;  ///< 同上，render 節點
  };

  enum class why_e {
    none,  ///< 沒有可用裝置
    capture_node,  ///< 對到擷取所在的卡
    encoder_node,  ///< 對到編碼器所在的卡
    first_of_type,  ///< 沒有提示或對不上：類型分數最高的第一張（原本的規則）
    previous,  ///< 對齊後的裝置建不起來，退回先前那張
  };

  constexpr const char *why_name(why_e why) {
    switch (why) {
      case why_e::capture_node:
        return "capture-drm-node";
      case why_e::encoder_node:
        return "encoder-drm-node";
      case why_e::first_of_type:
        return "first-of-type";
      case why_e::previous:
        return "previous-device";
      default:
        return "none";
    }
  }

  struct pick_t {
    int index = -1;
    why_e why = why_e::none;
    int same_type = 0;  ///< 類型分數並列最高的有幾張（>1 才有選錯卡的問題）
    bool hint_other_type = false;  ///< 有提示指到類型分數較低的裝置（照舊選最高分的，只記下來給 log）
    bool hint_unmatched = false;  ///< 有提示但沒有任何裝置對得上（驅動沒有 VK_EXT_physical_device_drm 等）
  };

  inline bool on_node(const cand_t &c, std::uint64_t key) {
    return key != k_no_node && (c.primary == key || c.render == key);
  }

  /**
   * @param cands 可用裝置，順序＝Vulkan 列舉順序
   * @param capture_node 擷取所在卡的 DRM 節點（k_no_node＝不知道）
   * @param encoder_node 編碼器所在卡的 DRM 節點（k_no_node＝不知道）
   */
  inline pick_t pick(const cand_t *cands, std::size_t count, std::uint64_t capture_node, std::uint64_t encoder_node) {
    pick_t out;
    int best = -1;
    for (std::size_t i = 0; i < count; ++i) {
      if (cands[i].type_score > best) {  // 同分取前面的，跟原本一樣
        best = cands[i].type_score;
        out.index = static_cast<int>(i);
        out.same_type = 1;
      } else if (cands[i].type_score == best) {
        ++out.same_type;
      }
    }
    if (out.index < 0) {
      return out;
    }
    out.why = why_e::first_of_type;
    const std::uint64_t hints[2] = {capture_node, encoder_node};
    const why_e whys[2] = {why_e::capture_node, why_e::encoder_node};
    bool chosen = false;
    for (int h = 0; h < 2; ++h) {
      if (hints[h] == k_no_node) {
        continue;
      }
      bool any = false;
      for (std::size_t i = 0; i < count; ++i) {
        if (!on_node(cands[i], hints[h])) {
          continue;
        }
        any = true;
        if (cands[i].type_score != best) {
          out.hint_other_type = true;
          continue;
        }
        if (!chosen) {
          chosen = true;
          out.index = static_cast<int>(i);
          out.why = whys[h];
        }
        break;
      }
      if (!any) {
        out.hint_unmatched = true;
      }
    }
    return out;
  }
}  // namespace vk_device_pick
