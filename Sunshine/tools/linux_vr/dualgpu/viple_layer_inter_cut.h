// SPDX-License-Identifier: GPL-3.0-only
// §EYE-INTER 的「量測式切斷」（VIPLE_MIRROR_INTER=2，預設關）：不依賴 Vulkan 的部分，單元測試直接引入。
//
// 一層用 LOAD 開始（保留另一眼的內容）、第一筆 draw 卻把整張蓋掉時，舊內容沒有人看得到。蓋不蓋得滿要跑 vertex shader 才知道
//（頂點在 vertex buffer、矩陣在常數裡），錄製的當下證明不了；但畫完可以用 occlusion query 證明：通過的樣本數＝整張的樣本數。
// 所以先當成蓋滿、每一次都量、送出那一對之前全部核對；沒過就不送，那一層不再切（連續錯太多次才整場不切）。
//   - 一個三角形不會自己重疊，樣本數剛好就是蓋滿。兩個三角形（4 或 6 個頂點）理論上可以「重疊的剛好等於漏掉的」，那種網格會
//     在單卡上也露出前一眼的畫面，不會是正常的滿版四邊形；所以只收 3、4、6 個頂點。
//   - 量不出來的在錄製當下就擋掉：混合或只寫部分通道、discard（可能在計數之後才丟）、沒寫到每一張附件、開著深度模板測試。
//   - viewport、scissor 蓋不滿的也先擋掉：query 一樣抓得到，但那要賠掉一對畫面。
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace viple_dual_inter {

  /// 第一筆 draw 為什麼不能切（照檢查的順序）
  enum CutNo : uint8_t { kCutOk, kCutAttachments, kCutDraw, kCutBlend, kCutDepth, kCutShader, kCutDiscard, kCutOutputs, kCutView, kCutQuery, kCutNos };
  inline const char *cut_no_name(uint8_t n) {
    static const char *const k[] = {"ok", "attachments", "draw", "blend", "depth", "shader", "discard", "outputs", "viewport", "query"};
    return n < kCutNos ? k[n] : "?";
  }

  /// viewport 與 scissor 都蓋住整張 w×h。高度可以是負的（上下翻轉）
  inline bool full_view(float vx, float vy, float vw, float vh, int32_t sx, int32_t sy, uint32_t sw, uint32_t sh, uint32_t w, uint32_t h) {
    const float y0 = vh < 0 ? vy + vh : vy, y1 = vh < 0 ? vy : vy + vh;
    return vx <= 0 && vx + vw >= (float) w && y0 <= 0 && y1 >= (float) h && sx <= 0 && sy <= 0 && (int64_t) sx + sw >= w && (int64_t) sy + sh >= h;
  }

  /// 量測用的 query 格，每張卡一個池。
  /// 格子重用之前一定要等那一筆送出做完：重設是 GPU 做的，早一步讀會讀到上一次的結果（而上一次多半是「蓋滿」）
  class CutSlots {
   public:
    static constexpr int kN = 1024;
    static constexpr uint64_t kUnsent = 120;  ///< 這麼多幀還沒送出去的 command buffer 當成丟掉了
    struct Slot {
      uint64_t id = 0;  ///< 0＝沒人用
      uint64_t key = 0, sig = 0, want = 0;
      uint64_t frame = 0;  ///< 錄製時是哪一幀
      uint64_t seq = 0;  ///< 哪一筆送出（0＝還沒送）
      bool claim = false;  ///< 已經當成蓋滿了；false＝還在學，只是量
    };
    struct Ref {
      uint64_t id = 0;
      int16_t i = -1;
      bool b = false;
    };

    Ref take(bool b, uint64_t key, uint64_t frame) {
      for (int k = 0; k < kN; k++) {
        const int i = (next_[b] + k) % kN;
        if (s_[b][i].id) continue;
        next_[b] = i + 1;
        s_[b][i] = {++id_, key, 0, 0, frame, 0, false};
        live_.push_back({id_, (int16_t) i, b});
        return live_.back();
      }
      return {};
    }
    void measure(const Ref &r, uint64_t sig, uint64_t want, bool claim) {
      if (Slot *s = at(r)) s->sig = sig, s->want = want, s->claim = claim;
    }
    /// 那一層沒有可以量的 draw
    void drop(const Ref &r) {
      if (Slot *s = at(r)) s->id = 0;
    }
    /// command buffer 送出去了。ran：那張卡真的收到。回 false＝有一筆已經當成蓋滿的永遠核對不到
    bool sent(const Ref &r, uint64_t seq, bool ran) {
      Slot *s = at(r);
      if (!s) return false;  // 放太久被收走了
      if (ran) return s->seq = seq, true;
      const bool claim = s->claim;
      s->id = 0;
      return !claim;
    }
    /// 已經送出的 seq 其實沒有在那張卡上執行。回傳有沒有已經當成蓋滿的
    bool lost(uint64_t seq, bool b) {
      bool bad = false;
      for (const Ref &r : live_)
        if (Slot *s = r.b == b ? at(r) : nullptr; s && s->seq == seq) bad = bad || s->claim, s->id = 0;
      return bad;
    }
    /// 讀做完的。done(b, seq)：那一筆在那張卡做完了沒；read(b, i, &got)：讀結果，沒有結果回 false；sink(slot, b, got)：沒有結果時 got＝0
    template <class Done, class Read, class Sink>
    void poll(uint64_t frame, Done done, Read read, Sink sink) {
      size_t n = 0;
      for (size_t k = 0; k < live_.size(); k++) {
        const Ref r = live_[k];
        Slot *s = at(r);
        if (!s) continue;
        if (s->seq ? done(r.b, s->seq) : frame > s->frame + kUnsent) {
          const Slot o = *s;
          s->id = 0;
          uint64_t got = 0;
          if (o.seq) sink(o, r.b, read(r.b, r.i, &got) ? got : 0);
          continue;
        }
        live_[n++] = r;
      }
      live_.resize(n);
    }
    /// 到第 seq 筆送出為止，有沒有已經當成蓋滿、還沒核對完的
    bool pending(uint64_t seq) const {
      for (const Ref &r : live_)
        if (const Slot &s = s_[r.b][r.i]; s.id == r.id && s.claim && s.seq && s.seq <= seq) return true;
      return false;
    }
    size_t live() const { return live_.size(); }
    /// 全部丟掉。編號繼續往下：command buffer 上還記著的舊編號不可以對到新的
    void clear() {
      for (const Ref &r : live_) drop(r);
      live_.clear();
    }

   private:
    Slot *at(const Ref &r) { return r.id && s_[r.b][r.i].id == r.id ? &s_[r.b][r.i] : nullptr; }
    std::vector<Slot> s_[2] {std::vector<Slot>(kN), std::vector<Slot>(kN)};
    std::vector<Ref> live_;
    int next_[2] {};
    uint64_t id_ = 0;
  };
}  // namespace viple_dual_inter
