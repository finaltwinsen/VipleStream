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
//      很少出現的節點（每隔幾秒才畫一次）用「多少幀沒有新讀者」判斷看清楚了沒有，不用出現次數：不然它永遠學不滿，
//      它讀到的東西就永遠當成兩眼都要。太久沒再發生的讀取關係會忘掉（載入畫面留下來的不可以綁住整場）。
//      這兩個放寬都只影響猜，猜錯由下面的核對抓。
//   2. 核對（決定對不對）：每張影像記「現在的內容在哪張卡是對的」（valid）。節點只在一張卡畫，它的輸出就只有那張卡是對的；
//      節點讀到只在一張卡對的東西，自己的輸出也跟著只剩那張卡對；真正需要某張卡內容的人（那一眼的眼睛貼圖、
//      複製進 XR swapchain、桌面視窗、CPU 讀回、看不懂的用途）讀到那張卡不對的影像＝猜錯了。
//      猜錯：這一幀與下一幀回報「不要送」、造成它的節點永遠改回兩張卡都畫、整個機制先停一幀讓兩張卡都重畫一次。
//      猜錯太多次就整場停用。
//
// 量測式切斷（cut，另一個開關）：第一筆 draw 蓋滿整張的層，保留的舊內容不算讀。先量滿 kCovTrust 次才相信；相信之後每一次照樣量，
// 結果不對（cut_result）那一層就不再切、走同一套補救，may_send() 擋下已經錄好還沒送的；短時間內錯太多次才整場不切。條件與理由見 viple_layer_inter_cut.h。
//
// compute 節點（dispatch，另一個開關）：只寫 storage image 的 dispatch 也當成上面同樣的節點——它的輸出被哪一眼讀到，
// 就只需要它讀進來的東西在那張卡上是對的；讀到上一幀寫的內容（跨幀保留）就整筆退回兩張卡都做。條件見 viple_layer_inter_cs.h，
// 接線在 viple_layer_inter.inc。形狀與往回推（needs）完全沿用這裡的圖，猜錯走同一套停送與補救。
//
// 呼叫順序必須等於執行順序（D3D 轉譯層用一條執行緒依序錄製就是這樣）；做不到的呼叫端要呼叫 disable()。
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "viple_layer_inter_cs.h"
#include "viple_layer_inter_cut.h"
#include "viple_layer_inter_diag.h"

namespace viple_dual_inter {

  inline constexpr uint32_t kLearn = 30;  ///< 一個節點連續這麼多幀沒有新的讀者，才相信它的讀者都看過了
  inline constexpr int kMaxReaders = 16;  ///< 一個節點最多記幾個讀者；超過就當成兩眼都要
  inline constexpr int kMaxOut = 12;  ///< 一個繪圖層最多幾個輸出（8 color＋深度＋resolve）；超過的呼叫端要當成不可追蹤
  inline constexpr size_t kMaxKeys = 2048;  ///< 節點表的上限；超過就全部重學
  inline constexpr size_t kMaxImgs = 4096;  ///< 追蹤的影像上限；超過就停用
  inline constexpr uint32_t kMaxFrameNodes = 4096;  ///< 一幀最多幾個節點；超過多半是「沒有在交幀」（載入畫面），全部重學
  inline constexpr uint32_t kPruneFrames = 900;  ///< 這麼多幀沒出現的節點丟掉；讀者還在、這麼多幀沒再讀的關係也忘掉
  inline constexpr uint32_t kResolveEvery = 128;  ///< 沒有變動也每隔這麼多幀重推一次（忘掉舊關係靠這個）
  inline constexpr uint32_t kMaxMiss = 16;  ///< 最多連續猜錯幾次（隔 kPruneFrames 幀以上的不算連續）
  inline constexpr int kHealFrames = 2;  ///< 猜錯之後（含那一幀）幾幀不分
  inline constexpr uint32_t kCovTrust = 16;  ///< 第一筆 draw 連續量到這麼多次蓋滿，才把保留的舊內容當成沒人看得到

  inline constexpr uint32_t kMaxCutWrong = 8;  ///< 切斷最多連續錯幾次（同一次補救裡的算一次，隔 kPruneFrames 幀以上的不算連續）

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
    uint64_t key = 0;
    uint64_t by[2] {};  ///< 哪張卡不對時，是哪個節點造成的（要怪對人：被怪的永遠兩張都畫）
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
    uint64_t cuts = 0, cut_ok = 0, cut_fail = 0, cut_broken = 0;  ///< 切斷：幾次、核對過幾次、不符幾次、幾個節點錄製當下就不再符合
    uint64_t cs_seen = 0, cs_split = 0;  ///< compute 節點：看過幾筆、幾筆（Probe 是「會」）只給一張卡
    uint64_t cs_fail[kCsWhys] {};       ///< compute 節點沒省下來的原因（照 CsWhy；kCsOk 那格不用）
  };
  struct Summary {  // 目前這張表的樣子
    uint32_t keys = 0, left = 0, right = 0, both = 0, unread = 0, learning = 0, bad = 0;
    uint32_t by[8] {};  ///< 兩眼都要的節點各是什麼原因（照 Cause 的位元順序；自己直接碰到的才算，往上傳的不算）
    uint32_t cut = 0, cut_learn = 0, cut_never = 0;  ///< 切斷：相信會蓋滿的、還在量的、不會再切的節點
  };
  /// 「如果多會一種判斷」的估計：節點數（最近兩幀出現過的）與每幀平均的 draw 數（next_window() 以來）。
  /// 遊戲常常隔幀輪流用兩組貼圖，同一件工作是兩個節點，所以 draw 一定要照幀平均，直接加起來會多算一倍
  struct WhatIf {
    uint32_t left = 0, right = 0, both = 0;
    uint64_t dleft = 0, dright = 0, dboth = 0;
  };
  /// 一個節點直接要某張卡的理由，也是往回推的起點
  enum Root : uint8_t { kRootEyeL, kRootEyeR, kRootDesktop, kRootCompute, kRootCpu, kRootOpaque, kRootUnknown, kRootStorage, kRootMany, kRoots, kRootLearning = kRoots, kRootBad, kRootNone };
  /// 兩張卡都要畫的那些節點，各張卡是被誰要去的（起點相同的合成一組）
  struct Why {
    uint64_t draws = 0;  ///< 每幀平均
    uint32_t nodes = 0;
    uint64_t img = 0;  ///< 這一組裡 draw 最多的那一層的第一張輸出
    struct Side {
      uint8_t root = kRootNone;
      uint32_t steps = 0;  ///< 從那一層走到起點經過幾次讀取
      uint64_t img = 0;  ///< 起點那個節點的第一張輸出
      uint8_t phase = 0, how = 0;  ///< 起點那個節點的階段、最後一步是哪一種讀取（ReadKind 的位元）
      uint32_t times = 0;  ///< 起點那個節點一共出現過幾次
      uint64_t ago = 0;  ///< 起點那個節點幾幀前出現過
    } side[2];  ///< 0 第一張卡、1 第二張卡
  };
  struct MissInfo {
    uint64_t img = 0, key = 0;
    uint8_t need = 0, valid = 0;
  };

  class Tracker {
   public:
    explicit Tracker(Mode m = Mode::Off, bool cut = false, bool inter_cs = false): mode_(m), cut_(cut && m == Mode::Split), cs_(inter_cs) {}

    Mode mode() const { return mode_; }
    bool on() const { return mode_ != Mode::Off && !(off_ && heal_ == 0); }
    bool off() const { return off_; }
    /// 這一幀不可以送（猜錯的那一幀與補救中的幀）
    bool healing() const { return heal_ > 0; }
    bool cutting() const { return cut_; }
    uint64_t frame() const { return frame_; }  ///< 正在錄的是第幾幀
    /// 第 fr 幀可不可以送。切斷猜錯是畫完才知道的，那時後面幾幀可能已經錄好了；到補救結束為止都不送
    bool may_send(uint64_t fr) const { return fr > hold_; }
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
          if (mode_ == Mode::Split) x.exec = k->needs, x.valid = x.exec, x.by[k->needs == 1] = x.key;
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

    /// 這一層的一筆 draw。depth：這筆會讀或寫深度／模板（不確定就給 true）。
    /// sig：這筆符合切斷的條件而且正在量，值是「同一種 draw」的識別；0＝不符合。
    /// 回 true＝已經當成蓋滿整張，這次的結果一定要交給 cut_result()
    bool draw(Ctx &x, bool depth, uint64_t sig = 0) {
      if (!x.npend) return false;
      Key *k = cut_ && x.kind == Ctx::Node && keeps_color(x) ? find(x.key) : nullptr;
      if (k && trusted(*k) && sig && sig == k->cov_sig) {
        st_.cuts++;
        int n = 0;
        for (int i = 0; i < x.npend; i++) {
          if (x.pend[i].depth) {
            x.pend[n++] = x.pend[i];
            continue;
          }
          still_keeps(x, x.pend[i].img);
          write(x, x.pend[i].img);
        }
        x.npend = (uint8_t) n;
        if (depth) settle(x, [](const Ctx::Pend &) { return true; });
        return true;
      }
      if (k && trusted(*k)) distrust(x, *k);
      else if (k && k->cov_sig != sig) k->cov_sig = sig, k->cov_ok = 0;
      settle(x, [&](const Ctx::Pend &p) { return !p.depth || depth; });
      return false;
    }

    /// vkCmdClearAttachments。whole：整張、所有 aspect 都清掉
    void clear_att(Ctx &x, uint64_t img, bool whole) {
      for (int i = 0; i < x.npend; i++) {
        if (x.pend[i].img != img) continue;
        if (!whole || x.pend[i].ro) {
          if (Key *k = cut_ && !x.pend[i].depth && x.kind == Ctx::Node ? find(x.key) : nullptr; k && trusted(*k)) distrust(x, *k);
          return settle(x, [&](const Ctx::Pend &p) { return p.img == img; });
        }
        x.pend[i] = x.pend[--x.npend];
        return write(x, img);  // 舊內容沒有人看得到了
      }
    }

    /// 一層結束。draws：這一層幾筆 draw（估計用）。還沒算讀的附件沒有被碰過：它的內容與「誰寫的」都照舊
    void end(Ctx &x, uint32_t draws = 0) {
      if (x.kind == Ctx::Node)
        if (Key *k = find(x.key)) k->wdraw += draws;
      x = {};
    }

    /// 要不要量這一層的第一筆 draw 有沒有蓋滿。只有接著畫在另一眼內容上的節點值得量；切斷每一次都要量，只是統計就抽樣
    bool want_cover(const Ctx &x) {
      if ((!diag_ && !cut_) || x.kind != Ctx::Node || !keeps_color(x)) return false;
      Key *k = find(x.key);
      if (!k || !k->keepx) return false;
      if (cut_) return !k->cov_part;
      if (k->cov_try && k->cov_try + (k->cov_n < 4 ? 2 : 120) > frame_) return false;
      k->cov_try = frame_;
      return true;
    }
    /// 統計：第一筆 draw（在 draw() 之前呼叫）能不能切（CutNo）。只要有一次不行就記著
    void note_cut(const Ctx &x, uint8_t no) {
      if (Key *k = no && x.kind == Ctx::Node && keeps_color(x) ? find(x.key) : nullptr) k->cov_no = no;
    }
    uint8_t cut_no_of(uint64_t key) {
      const Key *k = find(key);
      return k ? k->cov_no : (uint8_t) kCutOk;
    }
    /// 量到的結果：got／want 是通過的樣本數。sig：量的是哪一種 draw
    void cover(uint64_t key, uint64_t got, uint64_t want, uint64_t sig = 0) {
      Key *k = find(key);
      if (!k || !want || (cut_ && sig != k->cov_sig)) return;
      k->cov_n++;
      if (got != want) k->cov_part = true;
      else if (++k->cov_ok == kCovTrust) dirty_ = true;
      const uint32_t pm = got >= want ? 1000 : (uint32_t) (got * 1000 / want);
      if (k->cov_n == 1 || pm < k->cov_pm) k->cov_pm = (uint16_t) pm;
    }
    /// draw() 回 true 的那一次量完了。回 false＝沒有蓋滿：畫面露出了那張卡上不對的舊內容。那個節點不再切，其他照舊；
    /// 載入畫面、旁觀視窗這種跟兩眼無關的層錯一次，不該賠掉整場。連續錯太多次＝這款遊戲的畫法不適合，整場不再切
    bool cut_result(uint64_t key, uint64_t got, uint64_t want) {
      if (got == want && want) return st_.cut_ok++, true;
      st_.cut_fail++;
      if (!cut_) return false;
      if (Key *k = find(key)) k->cov_part = true;
      if (frame_ > hold_) {  // 還在上一次的補救裡：同一件事，不重複算
        wrong_ = wrong_at_ && frame_ - wrong_at_ <= kPruneFrames ? wrong_ + 1 : 1;
        wrong_at_ = frame_;
      }
      if (wrong_ >= kMaxCutWrong) cut_stop();
      else cut_heal();
      return false;
    }
    /// 不再切斷（量不到、或量到沒蓋滿）。已經切過的內容要等兩張卡都重畫，補救期照走
    void cut_stop() {
      if (!cut_) return;
      cut_ = false;
      cut_heal();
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
          if (how != kReal && !cross && s.f == frame_) how = kKeepOwn;
          w->add_reader(x.key, how, *this);
        }
        if (x.effect) need(img, s, 3);
        const uint8_t lost = x.valid & ~s.valid;
        if (!lost) return;
        x.valid &= s.valid;
        for (int c = 0; c < 2; c++)
          if (lost & (1 << c)) x.by[c] = s.by[c];
        for (int i = 0; i < x.nout; i++)
          if (auto o = imgs_.find(x.out[i]); o != imgs_.end() && o->second.w == x.key) mark(o->second, x);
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
      for (int c = 0; c < 2; c++)
        if (!(x.valid & (1 << c))) miss(0, x.by[c], 3, x.valid);
    }

    /// 一筆只寫影像的 compute dispatch（能不能當節點由呼叫端用 cs_classify 先判斷；why≠0 就這一筆兩張卡都做）。
    /// pipe：pipeline 的識別（參加節點鍵）；out／shape：寫出的影像與形狀；keeps：這一張蓋不滿、舊內容還算讀到；
    /// in：讀到的影像。回傳哪張卡要畫（1 第一張、2 第二張、3 兩張；Probe 也回 3，但會省的記在 cs_split）。
    /// 讀到上一幀寫的影像（跨幀保留）在這裡定性：往回推的圖處理跨幀迴圈本來就會建議兩張卡都畫，
    /// 但任務書把 compute 的這一種直接退回，所以先在 dispatch 當下就退，不等圖推完才發現。
    /// 開關關著只做舊行為（讀到的影像記成兩張卡都要；不建節點）。
    uint8_t dispatch(uint64_t pipe, const uint64_t *out, const uint64_t *shape, int nout, const uint64_t *in, int nin, const bool *keeps, uint8_t why, bool may_split) {
      if (!cs_ || !on()) {
        if (on())
          for (int i = 0; i < nin; i++) {
            Ctx none;
            read(none, in[i], kByCompute);
          }
        return 3;
      }
      bool stale = false;
      for (int i = 0; i < nin && !stale; i++) {
        const auto it = imgs_.find(in[i]);
        stale = it != imgs_.end() && it->second.f && it->second.f < frame_;
      }
      uint64_t h = mix(0xcbf29ce484222325ull ^ 0x6373206e6f6465ull, pipe);  // "cs node"
      for (int i = 0; i < nout; i++) h = mix(mix(h, out[i] ^ (keeps && keeps[i] ? 1ull << 63 : 0)), shape ? shape[i] : 0);
      Ctx x;
      Key *k = node(h, x);
      if (!k) {
        cs_fail(why ? why : (uint8_t) kCsUnknown);
        for (int i = 0; i < nin; i++) {
          Ctx none;
          read(none, in[i], kByCompute);
        }
        return 3;
      }
      for (int i = 0; i < nout; i++) k->add_img(out[i]);
      if (why == kCsOk && stale) why = kCsCrossFrame;
      if (why == kCsOk && !may_split) why = kCsNotReady;
      const bool can = why == kCsOk && assignable(*k);
      if (why == kCsOk && !can)
        why = k->streak < kLearn ? (uint8_t) kCsLearning : (cause_of(*k) & kByCpu) ? (uint8_t) kCsCpuReadback : (uint8_t) kCsBothEyes;
      st_.cs_seen++;
      if (can) {
        st_.cs_split++;
        if (mode_ == Mode::Split) x.exec = k->needs, x.valid = x.exec, x.by[k->needs == 1] = x.key;
      } else if (why)
        st_.cs_fail[why]++;
      for (int i = 0; i < nout; i++)
        if (keeps && keeps[i]) read(x, out[i], kByOpaque, kKeep);
      for (int i = 0; i < nin; i++) read(x, in[i], kByCompute);
      for (int i = 0; i < nout; i++) write(x, out[i]);
      const uint8_t exec = x.exec;  // end() 會把 x 清掉，要先記下來
      end(x, 1);
      return exec;
    }

    /// compute 節點沒建起來時（分類已定性、但不建節點的那幾種）只記原因
    void cs_fail(uint8_t why) {
      if (cs_ && on() && why && why < kCsWhys) st_.cs_seen++, st_.cs_fail[why]++;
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
        const uint8_t fl = flags_of(k);
        const uint16_t ca = cause_of(k);
        if (k.keepx && (cut_ || st_.cuts)) (trusted(k) ? s.cut : cut_ && !k.cov_part ? s.cut_learn : s.cut_never)++;
        if (k.bad) s.bad++;
        else if (fresh(k)) s.learning++;
        else if (k.needs == 1) s.left++;
        else if (k.needs == 2) s.right++;
        else if (k.needs == 0) s.unread++;
        else {
          s.both++;
          for (int i = 0; i < 8; i++)
            if ((ca & (1u << i)) && ((1u << i) != kByEyes || fl == 3)) s.by[i]++;
        }
      }
      return s;
    }

    /// 現在分得到多少（level 0），以及多會一種判斷的話分得到多少：
    /// 1＝第一筆 draw 可以切、量到都蓋滿的節點不算讀到舊內容；2＝接著畫在另一眼或上一幀內容上的一律不算（理論上限，不保證畫面對）
    WhatIf what_if(int level) const {
      std::vector<const Key *> v;
      for (auto &kv : keys_) v.push_back(&kv.second);
      const auto nd = infer(level);
      WhatIf o;
      for (size_t i = 0; i < v.size(); i++) {
        const Key &k = *v[i];
        const bool now = k.seen + 2 >= frame_;
        if (nd[i] == 1) o.left += now, o.dleft += k.wdraw;
        else if (nd[i] == 2) o.right += now, o.dright += k.wdraw;
        else if (nd[i] == 3) o.both += now, o.dboth += k.wdraw;
      }
      for (uint64_t *d : {&o.dleft, &o.dright, &o.dboth}) *d = per_frame(*d);
      return o;
    }

    /// what_if(level) 還是兩張卡都要的那些 draw，各張卡是被誰要去的。draw 多的在前
    std::vector<Why> why(int level) const {
      std::vector<const Key *> v;
      for (auto &kv : keys_) v.push_back(&kv.second);
      std::vector<From> from;
      const auto nd = infer(level, &from);
      struct Acc {
        Why w;
        uint64_t best = 0;
      };
      std::unordered_map<uint64_t, Acc> g;
      for (size_t i = 0; i < v.size(); i++) {
        if (nd[i] != 3 || !v[i]->wdraw) continue;
        Why::Side sd[2];
        uint64_t id = 7;
        for (int c = 0; c < 2; c++) {
          size_t at = i;
          for (; from[at].r[c] >= 0 && sd[c].steps < v.size(); at = (size_t) from[at].r[c]) sd[c].steps++, sd[c].how = from[at].how[c];
          const Key &k = *v[at];
          sd[c].root = root_of(k, (uint8_t) (1 << c));
          sd[c].img = k.img[0], sd[c].phase = k.phase, sd[c].times = k.times, sd[c].ago = frame_ - k.seen;
          id = mix(mix(id, at), sd[c].root);
        }
        Acc &a = g[id];
        a.w.nodes++;
        a.w.draws += v[i]->wdraw;
        if (v[i]->wdraw >= a.best) a.best = v[i]->wdraw, a.w.img = v[i]->img[0], a.w.side[0] = sd[0], a.w.side[1] = sd[1];
      }
      std::vector<Why> o;
      for (auto &kv : g) o.push_back(kv.second.w), o.back().draws = per_frame(o.back().draws);
      std::sort(o.begin(), o.end(), [](const Why &a, const Why &b) { return a.draws != b.draws ? a.draws > b.draws : a.img < b.img; });
      return o;
    }

    /// 每幀平均（what_if、why）從這裡重新算起
    void next_window() {
      for (auto &kv : keys_) kv.second.wdraw = 0;
      win_ = st_.frames;
      if (diag_) diag_->next_window();
    }

    /// 被判成兩眼都要的影像，連同它的節點自己直接碰到的原因（0＝自己沒事，是後面用到它的那幾層要兩眼）
    std::unordered_map<uint64_t, uint16_t> both_images() const {
      std::unordered_map<uint64_t, uint16_t> o;
      for (auto &kv : keys_) {
        const Key &k = kv.second;
        if (k.seen + 2 < frame_ || (k.needs != 3 && !k.bad) || fresh(k)) continue;
        const uint16_t c = flags_of(k) == 3 ? cause_of(k) : (uint16_t) (cause_of(k) & ~kByEyes);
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
    /// 取樣或複製、接著畫在舊的顏色上、接著用舊的深度、接著畫在同一眼這一幀剛畫的東西上（顏色或深度；這種一定要）
    enum ReadKind : uint8_t { kReal = 1, kKeep = 2, kKeepDepth = 4, kKeepOwn = 8 };

   private:
    void cut_heal() {
      dirty_ = true;
      heal_ = kHealFrames;
      hold_ = frame_ + kHealFrames - 1;
      for (auto &kv : imgs_) kv.second.by[0] = kv.second.by[1] = 0;  // 只剩一張卡對的內容是照切斷的前提分的，不是那些節點猜錯
    }
    static constexpr int kKinds = 4;  ///< ReadKind 有幾種
    struct Key {
      uint8_t needs = 3;  ///< 推論出來要哪張卡（0＝沒有人讀）
      uint8_t phase = 0;
      bool bad = false;
      bool slow = false;  ///< 隔超過 kHealFrames 幀才又出現：補救的那兩幀重畫不到它，猜錯就補不回來，所以讀過它的關係不忘
      uint32_t streak = 0;  ///< 連續幾次出現都沒有新讀者（要不要分給一張卡看這個）
      uint32_t times = 0;  ///< 一共出現過幾次
      uint64_t seen = 0, changed = 0;  ///< 最近一次出現、最近一次有新讀者的幀（從 1 起；剛建的節點算有）
      uint32_t root[kRoots] {};  ///< 直接的根：最近一次發生在哪一幀（0＝沒有過）
      int nrd = 0, nimg = 0;
      uint64_t rd[kMaxReaders] {};
      uint32_t rt[kMaxReaders][kKinds] {};  ///< 每個讀者每一種 ReadKind 最近一次發生在哪一幀（0＝沒有過）
      bool keepx = false;  ///< 接著畫在另一眼寫的顏色上
      bool cov_part = false;  ///< 量過第一筆 draw 沒蓋滿
      uint16_t cov_pm = 0;
      uint8_t cov_no = kCutOk;  ///< 統計：不能切的原因
      uint32_t cov_n = 0;
      uint32_t cov_ok = 0;  ///< cov_sig 這種 draw 連續幾次蓋滿
      uint64_t cov_sig = 0;
      uint64_t cov_try = 0;
      uint64_t wdraw = 0;  ///< next_window() 以來的 draw 數
      uint64_t img[kMaxOut + 1] {};
      void add_img(uint64_t i) {
        for (int k = 0; k < nimg; k++)
          if (img[k] == i) return;
        if (nimg < kMaxOut + 1) img[nimg++] = i;
      }
      void touch(Tracker &t) { changed = t.frame_, streak = 0, t.dirty_ = true; }
      void add_flags(uint8_t f, uint16_t why, Tracker &t) {
        const uint8_t old = flags_of(*this);
        if (why & kByEyes) {
          if (f & 1) root[kRootEyeL] = (uint32_t) t.frame_;
          if (f & 2) root[kRootEyeR] = (uint32_t) t.frame_;
        }
        for (int i = 1; i < 8; i++)
          if (why & (1u << i)) root[kRootDesktop + i - 1] = (uint32_t) t.frame_;
        if (flags_of(*this) != old) touch(t);
      }
      void add_reader(uint64_t k, uint8_t how, Tracker &t) {
        const Key *q = t.find(k);
        const uint64_t last = q ? q->seen : t.frame_;
        int at = -1;
        for (int i = 0; i < nrd && at < 0; i++)
          if (rd[i] == k) at = i;
        if (at < 0) {
          if (nrd >= kMaxReaders) return add_flags(3, kByMany, t);
          at = nrd++;
          rd[at] = k;
          for (uint32_t &x : rt[at]) x = 0;
        }
        bool grew = false;
        for (int i = 0; i < kKinds; i++)
          if (how & (1 << i)) grew = grew || !live(rt[at][i], last, slow), rt[at][i] = (uint32_t) t.frame_;
        if (grew) touch(t);
      }
    };
    /// 上一次發生在 at 幀的關係，到 last 幀還算不算數
    static bool live(uint32_t at, uint64_t last, bool slow) { return at && (slow || at + (uint64_t) kPruneFrames >= last); }
    static uint8_t kinds_of(const Key &w, int i, const Key &q) {  ///< 讀者 q（w 的第 i 個）還算數的讀取種類
      uint8_t m = 0;
      for (int j = 0; j < kKinds; j++)
        if (live(w.rt[i][j], q.seen, w.slow)) m |= (uint8_t) (1 << j);
      return m;
    }
    static uint8_t root_mask(int r) { return r == kRootEyeL || r == kRootDesktop ? 1 : r == kRootEyeR ? 2 : 3; }
    static uint8_t flags_of(const Key &k) {  ///< 直接的根要哪張卡
      uint8_t f = 0;
      for (int r = 0; r < kRoots; r++)
        if (live(k.root[r], k.seen, k.slow)) f |= root_mask(r);
      return f;
    }
    static uint16_t cause_of(const Key &k) {
      uint16_t c = live(k.root[kRootEyeL], k.seen, k.slow) || live(k.root[kRootEyeR], k.seen, k.slow) ? (uint16_t) kByEyes : (uint16_t) 0;
      for (int r = kRootDesktop; r < kRoots; r++)
        if (live(k.root[r], k.seen, k.slow)) c |= (uint16_t) (1u << (r - kRootDesktop + 1));
      return c;
    }
    uint8_t root_of(const Key &k, uint8_t card) const {
      if (k.bad) return kRootBad;
      if (fresh(k)) return kRootLearning;
      for (int r = 0; r < kRoots; r++)
        if ((root_mask(r) & card) && live(k.root[r], k.seen, k.slow)) return (uint8_t) r;
      return kRootNone;
    }
    /// 第一筆 draw 一定會蓋滿：保留的舊內容不算讀
    bool trusted(const Key &k) const { return cut_ && !k.cov_part && k.cov_ok >= kCovTrust; }
    static bool keeps_color(const Ctx &x) {
      for (int i = 0; i < x.npend; i++)
        if (!x.pend[i].depth) return true;
      return false;
    }
    /// 切斷的那一次沒有讀，但「它用 LOAD 開始」這件事要記著：之後不能切了，誰要它才推得出來，不會等到畫錯才發現
    void still_keeps(const Ctx &x, uint64_t img) {
      const auto it = imgs_.find(img);
      Key *w = it == imgs_.end() ? nullptr : find(it->second.w);
      if (w && it->second.w != x.key) w->add_reader(x.key, w->phase == phase_ && it->second.f == frame_ ? kKeepOwn : kKeep, *this);
    }
    /// 相信它會蓋滿，錄製當下卻發現這次不符合（頂點數、viewport、混合…）：不再相信它，這一次老實算讀到。
    /// 讀到的內容不對時不是「寫的那個節點」的錯，所以直接補救，不讓它背（bad 是永遠的）
    void distrust(Ctx &x, Key &k) {
      k.cov_part = true;
      dirty_ = true;
      st_.cut_broken++;
      for (int i = 0; i < x.npend; i++) {
        const auto it = x.pend[i].depth ? imgs_.end() : imgs_.find(x.pend[i].img);
        if (it == imgs_.end() || !(x.valid & ~it->second.valid)) continue;
        miss(x.pend[i].img, 0, x.valid, it->second.valid);
        for (int c = 0; c < 2; c++) x.by[c] = it->second.by[c] = 0;
      }
    }
    /// 還不知道誰會讀它。看過了幾「幀」，不看出現幾次：每隔幾秒才出現一次的節點，它的讀者在那一幀就看完了
    bool fresh(const Key &k) const { return frame_ - k.changed < kLearn; }
    struct ImgSt {
      uint64_t w = 0;  ///< 目前內容是哪個節點寫的（0＝不是節點）
      uint64_t by[2] {};  ///< 哪張卡不對時，是哪個節點造成的
      uint8_t valid = 3;
      uint64_t f = 0;  ///< 哪一幀寫的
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
      if (!k.seen) k.touch(*this);
      if (const bool slow = k.seen && frame_ - k.seen > kHealFrames; slow != k.slow) k.slow = slow, dirty_ = true;
      k.seen = frame_;
      k.times++;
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
      s.f = frame_;
      mark(s, x);
      if (x.nout < kMaxOut) x.out[x.nout++] = img;
    }

    static void mark(ImgSt &s, const Ctx &x) {
      s.valid = x.valid;
      for (int c = 0; c < 2; c++) s.by[c] = x.valid & (1 << c) ? 0 : x.by[c];
    }

    void need(uint64_t img, const ImgSt &s, uint8_t d) {
      for (int c = 0; c < 2; c++)
        if (d & ~s.valid & (1 << c)) miss(img, s.by[c], d, s.valid);
    }

    void miss(uint64_t img, uint64_t by, uint8_t d, uint8_t valid) {
      if (Key *k = find(by); k && !k->bad) k->bad = true, dirty_ = true;
      if (heal_ > 0) return;  // 補救中：這幾幀本來就不送
      heal_ = kHealFrames;
      st_.miss++;
      miss_ = {img, by, d, valid};
      recent_ = miss_at_ && frame_ - miss_at_ <= kPruneFrames ? recent_ + 1 : 1;
      miss_at_ = frame_;
      if (recent_ >= kMaxMiss) off_ = true;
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
        if (frame_ - k.changed == kLearn) dirty_ = true;
        ++it;
      }
      if (dirty_ || frame_ % kResolveEvery == 0) solve();
      if (heal_ > 0 && --heal_ == 0)
        // 補救的那一幀兩張卡都整張重畫過了。只剩「前一幀的畫面混進來」的（TAA 歷史）會慢慢淡掉，不再算不對；
        // 不這樣的話它每一幀都從上一幀繼承，永遠回不來
        for (auto &kv : imgs_) kv.second.valid = 3, kv.second.by[0] = kv.second.by[1] = 0;
      frame_++;
      frame_nodes_ = 0;
      phase_ = 0;
      occ_.clear();
    }

    struct From {
      int r[2] {-1, -1};  ///< 這張卡是從哪個讀者來的（keys_ 走訪順序的編號；-1＝自己就是根）
      uint8_t how[2] {};
    };
    /// 往回推：一個節點要哪張卡＝直接的根＋所有讀者要的。有迴圈（TAA 讀上一幀），所以求最小不動點。
    /// 回傳的順序＝keys_ 走訪的順序。level 見 what_if。from：記下每一位元最先從哪裡來（一層一層往回，所以是最短的那條）
    std::vector<uint8_t> infer(int level, std::vector<From> *from = nullptr) const {
      std::vector<const Key *> v;
      std::unordered_map<uint64_t, uint32_t> at;
      v.reserve(keys_.size());
      at.reserve(keys_.size());
      for (auto &kv : keys_) at[kv.first] = (uint32_t) v.size(), v.push_back(&kv.second);
      std::vector<uint8_t> nd(v.size());
      std::vector<std::vector<std::pair<uint32_t, uint8_t>>> rd(v.size());
      if (from) from->assign(v.size(), {});
      for (size_t i = 0; i < v.size(); i++) {
        const Key &k = *v[i];
        nd[i] = k.bad || fresh(k) ? 3 : flags_of(k);  // 還沒看清楚的讀者：當成兩眼都要
        for (int j = 0; j < k.nrd; j++) {
          const auto r = at.find(k.rd[j]);
          if (r == at.end()) continue;
          const Key &q = *v[r->second];
          uint8_t m = kinds_of(k, j, q);
          // 隔很多幀才重畫的內容不切：切錯時補救的那兩幀重畫不到它，另一張卡會一直留著舊的
          if ((trusted(q) && !k.slow) || (level >= 1 && q.cov_n && !q.cov_part && !q.cov_no)) m &= (uint8_t) ~kKeep;
          if (level >= 2) m &= kReal | kKeepOwn;
          if (m) rd[i].push_back({r->second, m});
        }
      }
      for (bool ch = true; ch;) {  // 只會變大，一定停
        ch = false;
        const auto was = nd;  // 一輪只走一步：from 記到的才會是最短的
        for (size_t i = 0; i < v.size(); i++)
          for (const auto &[r, m] : rd[i]) {
            const uint8_t add = was[r] & (uint8_t) ~nd[i];
            if (!add) continue;
            nd[i] |= add, ch = true;
            for (int c = 0; from && c < 2; c++)
              if (add & (1 << c)) (*from)[i].r[c] = (int) r, (*from)[i].how[c] = m;
          }
      }
      return nd;
    }

    void solve() {
      dirty_ = false;
      for (auto &kv : keys_) {  // 丟掉已經不存在的讀者與太久沒再發生的關係
        Key &k = kv.second;
        int n = 0;
        for (int j = 0; j < k.nrd; j++) {
          const auto q = keys_.find(k.rd[j]);
          if (q == keys_.end() || !kinds_of(k, j, q->second)) continue;
          k.rd[n] = k.rd[j];
          std::copy(std::begin(k.rt[j]), std::end(k.rt[j]), std::begin(k.rt[n]));
          n++;
        }
        k.nrd = n;
      }
      const auto nd = infer(0);
      size_t i = 0;
      for (auto &kv : keys_) kv.second.needs = nd[i++];
    }

    uint64_t per_frame(uint64_t sum) const {
      const uint64_t n = st_.frames > win_ ? st_.frames - win_ : 1;
      return (sum + n / 2) / n;
    }

    Mode mode_;
    bool cut_ = false, cs_ = false, off_ = false, dirty_ = false;
    int heal_ = 0;
    uint64_t hold_ = 0;  ///< 到這一幀為止都不送
    uint8_t phase_ = 0, sc_mask_ = 0;
    uint64_t frame_ = 1;
    uint64_t win_ = 0;  ///< next_window() 時的 st_.frames
    uint32_t frame_nodes_ = 0;
    std::unordered_map<uint64_t, Key> keys_;
    std::unordered_map<uint64_t, uint32_t> occ_;
    std::unordered_map<uint64_t, ImgSt> imgs_;
    Stats st_;
    uint32_t recent_ = 0;  ///< 連續猜錯幾次（離上一次超過 kPruneFrames 幀就重算）
    uint64_t miss_at_ = 0;  ///< 上一次猜錯在哪一幀
    uint32_t wrong_ = 0;  ///< 切斷連續錯幾次
    uint64_t wrong_at_ = 0;
    MissInfo miss_;
    std::unique_ptr<Diag> diag_;
  };
}  // namespace viple_dual_inter
