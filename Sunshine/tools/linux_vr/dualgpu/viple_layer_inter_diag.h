// SPDX-License-Identifier: GPL-3.0-only
// §EYE-INTER 的診斷紀錄：只有 VIPLE_MIRROR_INTER=probe 才建（不依賴 Vulkan，單元測試直接引入）。
// 每張中間貼圖記：各眼畫了幾層、第二眼第一次碰它時是怎麼開始的、有沒有接著畫在另一眼（或上一幀）的內容上。
// 由 viple_layer_inter.h 的 Tracker 填；印成 log 的部分在 viple_layer_inter.inc。
#pragma once

#include <cstdint>
#include <unordered_map>

namespace viple_dual_inter {

  /// 第二眼（左眼的眼睛貼圖畫完之後）這一幀第一次碰到一張左眼也畫過的貼圖
  struct Touch {
    enum How : uint8_t { None, Pass, Copy, CopyPart, Clear, Read };
    enum Clr : uint8_t { NoClear, ClearPart, ClearWhole };
    uint8_t how = None;
    uint8_t clr = NoClear;  ///< 開始畫之前有沒有 vkCmdClearAttachments（與它蓋不蓋得滿）
    bool drawn = false;  ///< 這一層有 draw（下面的 draw* 是第一筆）
    bool keeps = false;  ///< 要用到之前的內容（LOAD 或沒有滿版）
    uint8_t load = 0;  ///< VkAttachmentLoadOp 的低位元（呼叫端原樣給、原樣印）
    uint32_t layout = 0;
    uint32_t cw = 0, ch = 0;  ///< 清除的範圍
    uint32_t vtx = 0, inst = 0;  ///< 第一筆 draw 的頂點數（間接繪製＝0）
    uint8_t blend = 0;  ///< 第一筆 draw：0 不知道、1 不混合而且寫全部通道、2 有混合或只寫部分通道
    uint64_t key = 0;  ///< 是哪個節點
  };

  struct ImgDiag {
    uint32_t w[3] {};  ///< 各階段幾層（0 左眼、1 右眼、2 右眼之後）
    uint32_t keep_this = 0, keep_prev = 0;  ///< 顏色：接著畫在這一幀另一眼的內容上／上一幀留下來的內容上
    uint32_t dkeep_this = 0, dkeep_prev = 0;  ///< 同上，深度
    uint32_t read_other = 0;  ///< 取樣到另一眼這一幀畫的內容
    uint64_t left_frame = 0, second_frame = 0;
    Touch second;
  };

  class Diag {
   public:
    static constexpr size_t kMax = 1024;

    ImgDiag *at(uint64_t img) {
      auto it = m_.find(img);
      if (it != m_.end()) return &it->second;
      return m_.size() < kMax ? &m_[img] : nullptr;
    }
    const ImgDiag *find(uint64_t img) const {
      auto it = m_.find(img);
      return it == m_.end() ? nullptr : &it->second;
    }
    void wrote(uint64_t img, int phase, uint64_t frame) {
      ImgDiag *d = at(img);
      if (!d) return;
      d->w[phase]++;
      if (phase == 0) d->left_frame = frame;
    }
    /// 第二眼這一幀第一次碰它：回傳可以填的紀錄；不是第一次就 nullptr
    Touch *first(uint64_t img, int phase, uint64_t frame) {
      if (phase != 1) return nullptr;
      auto it = m_.find(img);
      if (it == m_.end() || it->second.left_frame != frame || it->second.second_frame == frame) return nullptr;
      it->second.second_frame = frame;
      it->second.second = {};
      return &it->second.second;
    }
    void gone(uint64_t img) { m_.erase(img); }
    /// 計數歸零，第二眼的紀錄留著
    void next_window() {
      for (auto &kv : m_) {
        ImgDiag &d = kv.second;
        d.w[0] = d.w[1] = d.w[2] = d.keep_this = d.keep_prev = d.dkeep_this = d.dkeep_prev = d.read_other = 0;
      }
    }

   private:
    std::unordered_map<uint64_t, ImgDiag> m_;
  };
}  // namespace viple_dual_inter
