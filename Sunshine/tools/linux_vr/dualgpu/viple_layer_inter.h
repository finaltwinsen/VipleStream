// SPDX-License-Identifier: GPL-3.0-only
// §EYE-INTER（2.1.187 起）：「這張中間貼圖這一次只給哪一眼用」的純邏輯（不依賴 Vulkan，單元測試直接引入）。
// 接到 Vulkan 的部分在 viple_layer_inter.inc。
//
// 要解的事：有些遊戲先把一眼畫進中間貼圖，做完後處理，最後才用一兩筆 draw 貼到眼睛貼圖。眼別只在最後那一步看得到，
// 前面全部的繪圖層都「不知道是哪一眼」，兩張卡都畫，等於沒有分工。這裡從最後那一步往回推。
//
// 兩件事分開做：
//   1. 猜（只影響省多少）：把一次繪圖層或一次複製叫做「節點」，記下誰讀了誰的輸出，連續看很多幀都一樣，才推論
//      「這個節點只有左眼用得到」。節點的鍵＝附件影像與載入方式＋這一幀已經畫到哪一眼＋同樣的東西第幾次出現，
//      所以左右眼輪流用同一張貼圖也分得開。
//   2. 核對（決定對不對）：每張影像記「現在的內容在哪張卡是對的」（valid）。節點只在一張卡畫，它的輸出就只有那張卡是對的；
//      節點讀到只在一張卡對的東西，自己的輸出也跟著只剩那張卡對；真正需要某張卡內容的人（那一眼的眼睛貼圖、
//      複製進 XR swapchain、桌面視窗、CPU 讀回、看不懂的用途）讀到那張卡不對的影像＝猜錯了。
//      猜錯：這一幀與下一幀回報「不要送」、造成它的節點永遠改回兩張卡都畫、整個機制先停一幀讓兩張卡都重畫一次。
//      猜錯太多次就整場停用。
//
// 呼叫順序必須等於執行順序（D3D 轉譯層用一條執行緒依序錄製就是這樣）；做不到的呼叫端要呼叫 disable()。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "viple_layer_inter_diag.h"

namespace viple_dual_inter {

  inline constexpr uint32_t kLearn = 30;  ///< 一個節點連續這麼多幀沒有新的讀者，才相信它的讀者都看過了
  inline constexpr int kMaxReaders = 16;  ///< 一個節點最多記幾個讀者；超過就當成兩眼都要
  inline constexpr int kMaxOut = 12;  ///< 一個繪圖層最多幾個輸出（8 color＋深度＋resolve）；超過的呼叫端要當成不可追蹤
  inline constexpr size_t kMaxKeys = 2048;  ///< 節點表的上限；超過就全部重學
  inline constexpr size_t kMaxImgs = 4096;  ///< 追蹤的影像上限；超過就停用
  inline constexpr uint32_t kMaxFrameNodes = 4096;  ///< 一幀最多幾個節點；超過多半是「沒有在交幀」（載入畫面），全部重學
  inline constexpr uint32_t kPruneFrames = 900;  ///< 這麼多幀沒出現的節點丟掉
  inline constexpr uint32_t kMaxMiss = 16;  ///< 整場最多猜錯幾次
  inline constexpr int kHealFrames = 2;  ///< 猜錯之後（含那一幀）幾幀不分

  enum class Mode : uint8_t { Off, Probe, Split };  ///< Probe：照樣學、照樣統計，但不分

  /// 為什麼一個節點兩眼都要（log 用；一個節點可能有好幾個）
  enum Cause : uint16_t {
    kByEyes = 1,  ///< 兩眼的眼睛貼圖都讀到（例：陰影圖）
    kByDesktop = 2,  ///< 桌面視窗讀到（只要求第一張卡）
    kByCompute = 4,  ///< compute 讀寫到
    kByCpu = 8,  ///< 拷到 buffer（CPU 讀回）
    kByOpaque = 16,  ///< 被輸出不能追蹤的繪圖層或複製讀到（陣列、mipmap、別的 XR swapchain…）
    kByUnknown = 32,  ///< 看不懂的命令用到
    kByStorage = 64,  ///< 這一層自己會寫 buffer／storage image 或 transform feedback
    kByMany = 128,  ///< 讀者太多
  };

  inline uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0x100000001b3ull;
  }

  struct Att {  ///< 繪圖層的一個輸出（同一張影像只列一次）
    uint64_t img = 0;
    bool keeps = false;  ///< 保留了之前的內容（LOAD、沒有滿版、只寫其中一部分）＝也讀了它
    bool tracked = false;  ///< 單層、單 mip、不是任何 XR swapchain、不是桌面視窗、不是別的裝置來的
    uint64_t shape = 0;  ///< 尺寸與格式（影像的 handle 會被重用）
    bool depth = false;  ///< 深度／模板：沒有開測試的 draw 碰不到它
    bool ro = false;  ///< 唯讀的深度：只讀不寫
    uint8_t load = 0;  ///< 診斷用，原樣印
    uint32_t layout = 0;  ///< 診斷用，原樣印
    bool now = false;  ///< 不等 draw：load op 已經改了內容，或這一層結束時會 resolve
  };

  struct Ctx {  ///< 一條 command buffer 目前這一層的狀態
    enum Kind : uint8_t { None, Node, Eye, Desktop, Opaque };
    Kind kind = None;
    uint8_t demand = 3;  ///< 不是 Node 時：哪張卡的內容一定要對（bit0 第一張、bit1 第二張）
    uint8_t want = 3;  ///< Node：推論要哪張卡畫（Probe 也算）
    uint8_t exec = 3;  ///< Node：實際哪張卡畫
    uint8_t valid = 3;  ///< Node：到目前為止輸出在哪張卡是對的
    bool effect = false;  ///< Node：這一層還會寫到追蹤不到的地方
    uint8_t nout = 0;
    uint8_t npend = 0;
    uint64_t key = 0, by = 0;
    uint64_t out[kMaxOut] {};
    struct Pend {  ///< 保留舊內容的附件：到真的有 draw 用到之前，都還不算讀、也不算寫
      uint64_t img = 0;
      bool depth = false, ro = false;
    };
    Pend pend[kMaxOut];
    uint32_t noted = 0;  ///< 診斷：這一層是第二眼第一次碰到的附件（最多記 4 張）
    uint64_t note[4] {};
  };

  struct Stats {  // 累計
    uint64_t frames = 0, nodes = 0, split_a = 0, split_b = 0, miss = 0, keep_cross = 0;
  };
  struct Summary {  // 目前這張表的樣子
    uint32_t keys = 0, left = 0, right = 0, both = 0, unread = 0, learning = 0, bad = 0;
    uint32_t by[8] {};  ///< 兩眼都要的節點各是什麼原因（照 Cause 的位元順序；自己直接碰到的才算，往上傳的不算）
  };
  /// 「如果多會一種判斷」的估計：節點數與 draw 數（只算最近兩幀出現過的節點）
  struct WhatIf {
    uint32_t left = 0, right = 0, both = 0;
    uint64_t dleft = 0, dright = 0, dboth = 0;
  };
  struct MissInfo {
    uint64_t img = 0, key = 0;
    uint8_t need = 0, valid = 0;
  };

  class Tracker {
   public:
    explicit Tracker(Mode m = Mode::Off): mode_(m) {}

    Mode mode() const { return mode_; }
    bool on() const { return mode_ != Mode::Off && !(off_ && heal_ == 0); }
    bool off() const { return off_; }
    /// 這一幀不可以送（猜錯的那一幀與補救中的幀）
    bool healing() const { return heal_ > 0; }
    const Stats &stats() const { return st_; }
    const MissInfo &last_miss() const { return miss_; }
    Diag *diag() { return diag_.get(); }
    void enable_diag() { diag_ = std::make_unique<Diag>(); }

    /// 整場不再分。已經只在一張卡的內容要等兩張卡都重畫過，所以補救期照走
    void disable() {
      if (off_) return;
      off_ = true;
      if (mode_ == Mode::Split && any_one_sided()) heal_ = heal_ ? heal_ : kHealFrames;
    }

    /// 繪圖層開始。eye：1 左、2 右（輸出是那一眼的眼睛貼圖）、0 不知道。desktop：畫進桌面視窗。
    /// may_split：這一層現在可不可以只給一張卡畫。回傳哪張卡要畫（1 第一張、2 第二張、3 兩張）
    /// defer：保留的內容等到第一筆 draw（draw()）才算讀到。呼叫端看得到這一層的每一筆 draw 與 clear 才可以給 true
    uint8_t begin(Ctx &x, const Att *a, int n, int eye, bool desktop, uint64_t area, bool may_split, bool defer = false) {
      x = {};
      if (!on()) return 3;
      bool tracked = n > 0 && n <= kMaxOut;
      for (int i = 0; i < n; i++) tracked = tracked && a[i].tracked;
      Key *k = nullptr;
      if (eye == 1 || eye == 2) {
        x.kind = Ctx::Eye;
        x.demand = (uint8_t) eye;
        phase_ = (uint8_t) eye;
      } else if (desktop) {
        x.kind = Ctx::Desktop;
        x.demand = 1;
      } else if (tracked) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (int i = 0; i < n; i++) h = mix(mix(h, a[i].img ^ (a[i].keeps ? 1ull << 63 : 0)), a[i].shape);
        k = node(mix(h, area), x);
        if (!k) return 3;  // 表滿了重學：這一層當成沒看到
        for (int i = 0; i < n; i++) k->add_img(a[i].img);
        if (may_split && assignable(*k)) {
          (k->needs == 1 ? st_.split_a : st_.split_b)++;
          x.want = k->needs;
          if (mode_ == Mode::Split) x.exec = k->needs, x.valid = x.exec, x.by = x.key;
        }
      } else {
        x.kind = Ctx::Opaque;
        x.demand = 3;
      }
      if (diag_) note_begin(x, a, n);
      // 先讀（保留的內容），再寫。能延後的延到第一筆 draw：這一層開始之後才整張清掉、或從頭到尾沒有 draw 碰到的，就沒有讀到
      const bool all = defer && n <= kMaxOut;
      const auto later = [&](const Att &t) { return all && !t.now; };
      for (int i = 0; i < n; i++)
        if (a[i].keeps) {
          if (later(a[i])) x.pend[x.npend++] = {a[i].img, a[i].depth, a[i].ro};
          else read(x, a[i].img, kByOpaque, a[i].depth ? kKeepDepth : kKeep);
        }
      for (int i = 0; i < n; i++)
        if (!a[i].keeps || (!later(a[i]) && !a[i].ro)) write(x, a[i].img);
      return x.exec;
    }

    /// 這一層的一筆 draw。depth：這筆會讀或寫深度／模板（不確定就給 true）
    void draw(Ctx &x, bool depth) {
      if (!x.npend) return;
      settle(x, [&](const Ctx::Pend &p) { return !p.depth || depth; });
    }

    /// vkCmdClearAttachments。whole：整張、所有 aspect 都清掉
    void clear_att(Ctx &x, uint64_t img, bool whole) {
      for (int i = 0; i < x.npend; i++) {
        if (x.pend[i].img != img) continue;
        if (!whole || x.pend[i].ro) return settle(x, [&](const Ctx::Pend &p) { return p.img == img; });
        x.pend[i] = x.pend[--x.npend];
        return write(x, img);  // 舊內容沒有人看得到了
      }
    }

    /// 一層結束。draws：這一層幾筆 draw（估計用）。還沒算讀的附件沒有被碰過：它的內容與「誰寫的」都照舊
    void end(Ctx &x, uint32_t draws = 0) {
      if (x.kind == Ctx::Node)
        if (Key *k = find(x.key)) k->draws = draws;
      x = {};
    }

    /// 要不要量這一層的第一筆 draw 有沒有蓋滿（只有接著畫在另一眼內容上的節點值得量；抽樣）
    bool want_cover(const Ctx &x) {
      if (!diag_ || x.kind != Ctx::Node || !x.npend) return false;
      Key *k = find(x.key);
      if (!k || !k->keepx || (k->cov_try && k->cov_try + (k->cov_n < 4 ? 2 : 120) > frame_)) return false;
      k->cov_try = frame_;
      return true;
    }
    /// 量到的結果：got／want 是通過的樣本數
    void cover(uint64_t key, uint64_t got, uint64_t want) {
      Key *k = find(key);
      if (!k || !want) return;
      k->cov_n++;
      if (got != want) k->cov_part = true;
      const uint32_t pm = got >= want ? 1000 : (uint32_t) (got * 1000 / want);
      if (k->cov_n == 1 || pm < k->cov_pm) k->cov_pm = (uint16_t) pm;
    }
    /// 這個節點第一筆 draw 蓋住的千分比（量到的最小值；-1＝沒量過）
    int cover_of(uint64_t key) {
      const Key *k = find(key);
      return k && k->cov_n ? (k->cov_part && k->cov_pm == 1000 ? 999 : k->cov_pm) : -1;
    }

    /// 診斷：這一層的第一筆 draw／清除
    void note_draw(Ctx &x, uint32_t vtx, uint32_t inst, uint8_t blend) {
      each_note(x, [&](Touch &t) {
        if (!t.drawn) t.drawn = true, t.vtx = vtx, t.inst = inst, t.blend = blend;
      });
    }
    void note_clear(Ctx &x, uint64_t img, uint32_t w, uint32_t h, bool whole) {
      for (uint32_t i = 0; diag_ && i < x.noted; i++)
        if (x.note[i] == img)
          if (ImgDiag *d = diag_->at(img); d && !d->second.drawn && d->second.clr != Touch::ClearWhole) d->second.clr = whole ? Touch::ClearWhole : Touch::ClearPart, d->second.cw = w, d->second.ch = h;
    }

    /// 目前這一層（或 render pass 外，x.kind＝None）讀到一張影像。cause：不是 Node 時記在寫的那個節點上的原因
    void read(Ctx &x, uint64_t img, uint16_t cause = kByUnknown, uint8_t how = kReal) {
      if (imgs_.empty()) return;
      auto it = imgs_.find(img);
      if (it == imgs_.end()) return;
      ImgSt &s = it->second;
      Key *w = find(s.w);
      if (x.kind == Ctx::Node) {
        if (w && s.w != x.key) {
          const bool cross = w->phase != phase_;
          if (how != kReal && cross) st_.keep_cross++;
          if (how == kKeep && cross)
            if (Key *k = find(x.key)) k->keepx = true;
          if (diag_) note_read(img, s, how, cross);
          w->add_reader(x.key, how, *this);
        }
        if (x.effect) need(img, s, 3);
        const uint8_t nv = x.valid & s.valid;
        if (nv == x.valid) return;
        x.valid = nv;
        if (s.by) x.by = s.by;
        for (int i = 0; i < x.nout; i++)
          if (auto o = imgs_.find(x.out[i]); o != imgs_.end() && o->second.w == x.key) o->second.valid = nv, o->second.by = x.by;
        return;
      }
      const uint8_t d = x.kind == Ctx::None ? 3 : x.demand;
      if (w) w->add_flags(d, x.kind == Ctx::Eye ? (uint16_t) kByEyes : x.kind == Ctx::Desktop ? (uint16_t) kByDesktop : cause, *this);
      need(img, s, d);
    }

    /// 這一層還會寫到追蹤不到的地方（storage、transform feedback）：兩張卡都要畫、而且讀到的內容都要對
    void effect(Ctx &x) {
      if (x.kind != Ctx::Node || x.effect) return;
      x.effect = true;
      Key *k = find(x.key);
      if (k) k->add_flags(3, kByStorage, *this);
      if (x.valid != 3) miss(0, x.by, 3, x.valid);
    }

    /// image→image 的複製（兩張卡都照做）。eyes：目的是哪一眼的眼睛貼圖或 XR swapchain（位元；0 不是）。
    /// whole：蓋掉目的整張。dst.tracked＝false 而且不是眼睛或桌面：當成看不懂的讀者
    void copy(uint64_t src, const Att &dst, uint8_t eyes, bool desktop, bool whole, uint64_t shape) {
      if (!on() || src == dst.img) return;
      Ctx x;
      if (eyes || desktop || !dst.tracked) {
        x.kind = eyes ? Ctx::Eye : desktop ? Ctx::Desktop : Ctx::Opaque;
        x.demand = eyes ? eyes : desktop ? 1 : 3;
        read(x, src, kByOpaque);
        if (!whole) read(x, dst.img, kByOpaque);
        write(x, dst.img);
        return;
      }
      Att a = dst;
      a.keeps = !whole;
      a.load = kCopyLoad;
      begin(x, &a, 1, 0, false, mix(mix(shape, src), 0x636f7079ull), false);
      if (x.kind != Ctx::Node) return;
      if (Key *k = find(x.key)) k->add_img(src);
      read(x, src);
    }

    /// 整張清掉：兩張卡都是同樣的內容
    void cleared(uint64_t img) {
      if (diag_)
        if (Touch *t = diag_->first(img, phase_, frame_)) t->how = Touch::Clear;
      imgs_.erase(img);
    }

    /// 影像銷毀：handle 會被重用，含它的節點不能留
    void gone(uint64_t img) {
      if (diag_) diag_->gone(img);
      if (!imgs_.erase(img)) return;
      for (auto it = keys_.begin(); it != keys_.end();) {
        bool has = false;
        for (int i = 0; i < it->second.nimg; i++) has = has || it->second.img[i] == img;
        if (has) it = keys_.erase(it), dirty_ = true;
        else ++it;
      }
    }

    /// 遊戲把 eyes 這幾眼交給 XR swapchain（複製）。兩眼都到齊＝一幀結束，回 true
    bool submit_eyes(uint8_t eyes) {
      if (!on()) return false;
      sc_mask_ |= eyes & 3;
      if (sc_mask_ != 3) return false;
      sc_mask_ = 0;
      frame_end();
      return true;
    }

    Summary summary() const {
      Summary s;
      for (auto &kv : keys_) {
        const Key &k = kv.second;
        s.keys++;
        if (k.bad) s.bad++;
        else if (k.streak < kLearn) s.learning++;
        else if (k.needs == 1) s.left++;
        else if (k.needs == 2) s.right++;
        else if (k.needs == 0) s.unread++;
        else {
          s.both++;
          for (int i = 0; i < 8; i++)
            if ((k.cause & (1u << i)) && ((1u << i) != kByEyes || k.flags == 3)) s.by[i]++;
        }
      }
      return s;
    }

    /// 現在分得到多少（level 0），以及多會一種判斷的話分得到多少：
    /// 1＝第一筆 draw 量到都蓋滿的節點不算讀到舊內容；2＝跨眼的「接著畫」一律不算（理論上限，不保證畫面對）
    WhatIf what_if(int level) const {
      std::vector<const Key *> v;
      for (auto &kv : keys_) v.push_back(&kv.second);
      const auto nd = infer(level);
      WhatIf o;
      for (size_t i = 0; i < v.size(); i++) {
        const Key &k = *v[i];
        if (k.seen + 2 < frame_) continue;
        if (nd[i] == 1) o.left++, o.dleft += k.draws;
        else if (nd[i] == 2) o.right++, o.dright += k.draws;
        else if (nd[i] == 3) o.both++, o.dboth += k.draws;
      }
      return o;
    }

    /// 被判成兩眼都要的影像，連同它的節點自己直接碰到的原因（0＝自己沒事，是後面用到它的那幾層要兩眼）
    std::unordered_map<uint64_t, uint16_t> both_images() const {
      std::unordered_map<uint64_t, uint16_t> o;
      for (auto &kv : keys_) {
        const Key &k = kv.second;
        if (k.seen + 2 < frame_ || (k.needs != 3 && !k.bad) || k.streak < kLearn) continue;
        const uint16_t c = k.flags == 3 ? k.cause : (uint16_t) (k.cause & ~kByEyes);
        for (int i = 0; i < k.nimg; i++) o[k.img[i]] |= c;
      }
      return o;
    }

    // 單元測試用
    uint8_t valid_of(uint64_t img) const {
      auto it = imgs_.find(img);
      return it == imgs_.end() ? 3 : it->second.valid;
    }

    static constexpr uint8_t kCopyLoad = 0xff;  ///< Att::load：這個輸出是複製寫的（診斷用）
    enum ReadKind : uint8_t { kReal = 1, kKeep = 2, kKeepDepth = 4 };  ///< 取樣或複製、接著畫在舊的顏色上、接著用舊的深度

   private:
    struct Key {
      uint8_t flags = 0;  ///< 直接的根要哪張卡
      uint8_t needs = 3;  ///< 推論出來要哪張卡（0＝沒有人讀）
      uint8_t phase = 0;
      bool bad = false;
      uint16_t cause = 0;
      uint32_t streak = 0;
      uint64_t seen = 0, changed = 0;  ///< 最近一次出現、最近一次有新讀者的幀（從 1 起）
      int nrd = 0, nimg = 0;
      uint64_t rd[kMaxReaders] {};
      uint8_t rk[kMaxReaders] {};  ///< 每個讀者用過哪幾種 ReadKind
      bool keepx = false;  ///< 接著畫在另一眼寫的顏色上
      bool cov_part = false;  ///< 量過第一筆 draw 沒蓋滿
      uint16_t cov_pm = 0;
      uint32_t cov_n = 0, draws = 0;
      uint64_t cov_try = 0;
      uint64_t img[kMaxOut + 1] {};
      void add_img(uint64_t i) {
        for (int k = 0; k < nimg; k++)
          if (img[k] == i) return;
        if (nimg < kMaxOut + 1) img[nimg++] = i;
      }
      void touch(Tracker &t) { changed = t.frame_, streak = 0, t.dirty_ = true; }
      void add_flags(uint8_t f, uint16_t why, Tracker &t) {
        cause |= why;
        if ((flags | f) == flags) return;
        flags |= f;
        touch(t);
      }
      void add_reader(uint64_t k, uint8_t how, Tracker &t) {
        for (int i = 0; i < nrd; i++)
          if (rd[i] == k) return (void) (rk[i] |= how);
        if (nrd >= kMaxReaders) return add_flags(3, kByMany, t);
        rk[nrd] = how;
        rd[nrd++] = k;
        touch(t);
      }
    };
    struct ImgSt {
      uint64_t w = 0;  ///< 目前內容是哪個節點寫的（0＝不是節點）
      uint64_t by = 0;  ///< 只剩一張卡對，是哪個節點造成的
      uint8_t valid = 3;
      uint64_t f = 0;  ///< 哪一幀寫的（診斷用）
    };

    template <class F>
    void settle(Ctx &x, F want) {
      Ctx::Pend go[kMaxOut];
      int n = 0, left = 0;
      for (int i = 0; i < x.npend; i++) {
        if (want(x.pend[i])) go[n++] = x.pend[i];
        else x.pend[left++] = x.pend[i];
      }
      x.npend = (uint8_t) left;
      for (int i = 0; i < n; i++) read(x, go[i].img, kByOpaque, go[i].depth ? kKeepDepth : kKeep);
      for (int i = 0; i < n; i++)
        if (!go[i].ro) write(x, go[i].img);
    }

    // ---- 診斷（diag_ 有建才會進來）
    void note_begin(Ctx &x, const Att *a, int n) {
      for (int i = 0; i < n; i++) {
        if (Touch *t = diag_->first(a[i].img, phase_, frame_)) {
          t->how = a[i].load == kCopyLoad ? (a[i].keeps ? Touch::CopyPart : Touch::Copy) : Touch::Pass;
          t->keeps = a[i].keeps;
          t->load = a[i].load;
          t->layout = a[i].layout;
          t->key = x.key;
          if (x.noted < 4) x.note[x.noted++] = a[i].img;
        }
        diag_->wrote(a[i].img, phase_, frame_);
      }
    }
    template <class F>
    void each_note(Ctx &x, F f) {
      for (uint32_t i = 0; diag_ && i < x.noted; i++)
        if (ImgDiag *d = diag_->at(x.note[i])) f(d->second);
    }
    void note_read(uint64_t img, const ImgSt &s, uint8_t how, bool cross) {
      const bool same = s.f == frame_;
      if (how == kReal) {
        if (Touch *t = diag_->first(img, phase_, frame_)) t->how = Touch::Read;
        if (cross && same)
          if (ImgDiag *d = diag_->at(img)) d->read_other++;
        return;
      }
      if (same && !cross) return;
      if (ImgDiag *d = diag_->at(img)) (how == kKeep ? (same ? d->keep_this : d->keep_prev) : (same ? d->dkeep_this : d->dkeep_prev))++;
    }

    Key *find(uint64_t k) {
      if (!k) return nullptr;
      auto it = keys_.find(k);
      return it == keys_.end() ? nullptr : &it->second;
    }

    bool assignable(const Key &k) const {
      return !off_ && heal_ == 0 && !k.bad && k.streak >= kLearn && k.changed != frame_ && (k.needs == 1 || k.needs == 2);
    }

    Key *node(uint64_t h, Ctx &x) {
      h = mix(h, phase_);
      if (++frame_nodes_ > kMaxFrameNodes || keys_.size() >= kMaxKeys) {
        relearn();
        return nullptr;
      }
      const uint64_t id = mix(h, 0x51ed270b27ull + occ_[h]++);
      x.kind = Ctx::Node;
      x.key = id ? id : 1;
      Key &k = keys_[x.key];
      if (!k.seen) dirty_ = true;
      k.seen = frame_;
      k.phase = phase_;
      st_.nodes++;
      return &k;
    }

    void write(Ctx &x, uint64_t img) {
      if (x.kind != Ctx::Node) {
        imgs_.erase(img);  // 不是節點寫的：不追蹤（眼睛貼圖本來就只有那張卡對，不是這裡造成的）
        return;
      }
      if (imgs_.size() >= kMaxImgs && !imgs_.count(img)) return disable();
      ImgSt &s = imgs_[img];
      s.w = x.key;
      s.valid = x.valid;
      s.by = x.valid == 3 ? 0 : x.by;
      s.f = frame_;
      if (x.nout < kMaxOut) x.out[x.nout++] = img;
    }

    void need(uint64_t img, const ImgSt &s, uint8_t d) {
      if (d & ~s.valid & 3) miss(img, s.by, d, s.valid);
    }

    void miss(uint64_t img, uint64_t by, uint8_t d, uint8_t valid) {
      if (Key *k = find(by); k && !k->bad) k->bad = true, dirty_ = true;
      if (heal_ > 0) return;  // 補救中：這幾幀本來就不送
      heal_ = kHealFrames;
      st_.miss++;
      miss_ = {img, by, d, valid};
      if (st_.miss >= kMaxMiss) off_ = true;
    }

    bool any_one_sided() const {
      for (auto &kv : imgs_)
        if (kv.second.valid != 3) return true;
      return false;
    }

    void relearn() {
      keys_.clear();
      occ_.clear();
      frame_nodes_ = 0;
      dirty_ = true;
      for (auto &kv : imgs_) kv.second.w = 0;  // valid 留著：B／A 上的內容還是舊的，讀到照樣算猜錯
    }

    void frame_end() {
      st_.frames++;
      for (auto it = keys_.begin(); it != keys_.end();) {
        Key &k = it->second;
        if (k.seen == frame_ && k.changed != frame_) {
          if (k.streak < kLearn && ++k.streak == kLearn) dirty_ = true;
        } else if (frame_ - k.seen > kPruneFrames) {
          it = keys_.erase(it);
          dirty_ = true;
          continue;
        }
        ++it;
      }
      if (dirty_) solve();
      if (heal_ > 0 && --heal_ == 0)
        // 補救的那一幀兩張卡都整張重畫過了。只剩「前一幀的畫面混進來」的（TAA 歷史）會慢慢淡掉，不再算不對；
        // 不這樣的話它每一幀都從上一幀繼承，永遠回不來
        for (auto &kv : imgs_) kv.second.valid = 3, kv.second.by = 0;
      frame_++;
      frame_nodes_ = 0;
      phase_ = 0;
      occ_.clear();
    }

    /// 往回推：一個節點要哪張卡＝直接的根＋所有讀者要的。有迴圈（TAA 讀上一幀），所以求最小不動點。
    /// 回傳的順序＝keys_ 走訪的順序。level 見 what_if
    std::vector<uint8_t> infer(int level) const {
      std::vector<const Key *> v;
      std::unordered_map<uint64_t, uint32_t> at;
      v.reserve(keys_.size());
      at.reserve(keys_.size());
      for (auto &kv : keys_) at[kv.first] = (uint32_t) v.size(), v.push_back(&kv.second);
      std::vector<uint8_t> nd(v.size());
      std::vector<std::vector<uint32_t>> rd(v.size());
      for (size_t i = 0; i < v.size(); i++) {
        const Key &k = *v[i];
        nd[i] = k.bad || k.streak < kLearn ? 3 : k.flags;  // 還沒學滿的讀者：當成兩眼都要
        for (int j = 0; j < k.nrd; j++) {
          const auto r = at.find(k.rd[j]);
          if (r == at.end()) continue;
          const Key &q = *v[r->second];
          if (level >= 1 && k.rk[j] == kKeep && q.cov_n && !q.cov_part) continue;
          if (level >= 2 && !(k.rk[j] & kReal) && q.phase != k.phase) continue;
          rd[i].push_back(r->second);
        }
      }
      for (bool ch = true; ch;) {  // 只會變大，一定停
        ch = false;
        for (size_t i = 0; i < v.size(); i++)
          for (uint32_t r : rd[i])
            if ((nd[i] | nd[r]) != nd[i]) nd[i] |= nd[r], ch = true;
      }
      return nd;
    }

    void solve() {
      dirty_ = false;
      for (auto &kv : keys_) {  // 丟掉已經不存在的讀者
        Key &k = kv.second;
        int n = 0;
        for (int j = 0; j < k.nrd; j++)
          if (keys_.count(k.rd[j])) k.rk[n] = k.rk[j], k.rd[n++] = k.rd[j];
        k.nrd = n;
      }
      const auto nd = infer(0);
      size_t i = 0;
      for (auto &kv : keys_) kv.second.needs = nd[i++];
    }

    Mode mode_;
    bool off_ = false, dirty_ = false;
    int heal_ = 0;
    uint8_t phase_ = 0, sc_mask_ = 0;
    uint64_t frame_ = 1;
    uint32_t frame_nodes_ = 0;
    std::unordered_map<uint64_t, Key> keys_;
    std::unordered_map<uint64_t, uint32_t> occ_;
    std::unordered_map<uint64_t, ImgSt> imgs_;
    Stats st_;
    MissInfo miss_;
    std::unique_ptr<Diag> diag_;
  };
}  // namespace viple_dual_inter
