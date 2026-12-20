// SPDX-License-Identifier: GPL-3.0-only
// §XR-QUAD（2026-12-20）：OpenXR 平面層（XrCompositionLayerQuad）。runtime 與異色瞳 layer 共用：純邏輯，加上同一個行程裡兩邊的介面。
//
// 單卡：runtime 自己擷取，平面層由 runtime 疊上去（viple_xr_capture.h）。
// 一卡一眼：擷取在兩張卡各自的 layer 手上，而且時間點早於 xrEndFrame（兩眼都複製進 XR swapchain 的那一筆提交），那時還不知道這一幀
//   有哪些平面層。所以遊戲有在交平面層時，layer 照常送出眼睛的複製，只把「交給 server」這一步留著；runtime 在 xrEndFrame 把清單交給
//   layer（viple_dualgpu_xr_quads），layer 在兩張卡各補一筆把自己那一眼的平面層畫進同一格擷取影像，再交給 server。
// 這個檔不用 Vulkan／OpenXR 標頭，單元測試直接編（tests/unit/test_vr_xr_quads.cpp）。
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace viple_xr_quads {

  // ── 順序與混色 ───────────────────────────────────────────────

  /// 平面層和投影層的前後。OpenXR 的 layers[] 依序由後往前疊
  enum class Place : uint32_t {
    Over,  ///< 投影層之後：疊在上面
    Under,  ///< 投影層之前、投影層有 alpha：從它透明的地方露出來
    Hidden,  ///< 投影層之前、投影層不透明：整個被蓋住
    Unsupported,  ///< 投影層之前、投影層是未預乘的 alpha：固定管線算不出來，不畫（計數）
  };

  inline Place place_of(bool before_projection, bool proj_blends, bool proj_unpremultiplied) {
    if (!before_projection) return Place::Over;
    if (!proj_blends) return Place::Hidden;
    return proj_unpremultiplied ? Place::Unsupported : Place::Under;
  }

  /// 這個平面層自己的混色：0 不透明、1 預乘 alpha、2 未預乘 alpha
  inline uint32_t blend_of(bool uses_alpha, bool unpremultiplied) {
    return !uses_alpha ? 0u : unpremultiplied ? 2u : 1u;
  }

  /// pipeline：0～2＝疊在上面（不透明／預乘／未預乘）、3～5＝墊在下面（同順序）
  inline constexpr uint32_t kPipes = 6;

  inline uint32_t pipe_of(Place p, uint32_t blend) {
    return (p == Place::Under ? 3u : 0u) + (blend > 2 ? 0u : blend);
  }

  /// 混色係數（同 VkBlendFactor 的值：0 ZERO、1 ONE、6 SRC_ALPHA、7 ONE_MINUS_SRC_ALPHA、9 ONE_MINUS_DST_ALPHA）
  /// 與 quad.frag 的 specialization constant（0 照原樣、1 alpha 當成 1、2 先乘上 alpha）
  struct PipeBlend {
    bool enable;
    uint32_t src, dst, src_a, dst_a;
    int32_t frag_alpha;
  };

  inline PipeBlend pipe_blend(uint32_t pipe) {
    switch (pipe) {
      case 1: return {true, 1, 7, 1, 7, 0};
      case 2: return {true, 6, 7, 1, 7, 0};
      // 墊在下面：結果＝眼圖＋(1－眼圖 alpha)×平面層。要先畫離眼圖最近的，alpha 才會一層一層累積
      case 3: return {true, 9, 1, 9, 1, 1};
      case 4: return {true, 9, 1, 9, 1, 0};
      case 5: return {true, 9, 1, 9, 1, 2};
      default: return {false, 1, 0, 1, 0, 0};
    }
  }

  /// 用同一支頂點著色器把整張影像原樣畫滿目標：位置剛好鋪滿、uv 上下不顛倒（quad.vert 的 v 是從下往上）
  inline constexpr float kFullMvp[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  inline constexpr float kFullUv[4] = {0, 1, 1, -1};

  // ── 同一個行程裡 runtime → layer 的介面 ─────────────────────────────

  inline constexpr uint32_t kVersion = 1;
  inline constexpr uint32_t kMaxQuads = 16;  ///< 同 runtime 回報的 maxLayerCount

  struct Quad {
    uint64_t image;  ///< VkImage（應用程式那張卡的）
    uint64_t content;  ///< 內容版本：同一個 source 每交回一張影像就加一
    uint64_t source;  ///< 哪一個 XR swapchain（整個行程裡不重複，重開場次也不可以重用）
    float mvp[2][16];  ///< 每眼一份，row-major；已含大小、姿態、眼睛的 view 與投影
    float uv[4];  ///< 起點 xy、範圍 zw（0～1）
    uint32_t array_index;
    uint32_t layout;  ///< VkImageLayout：影像平常所在的 layout，用完要回到這裡
    uint32_t pipe;  ///< pipe_of()
    uint32_t eyes;  ///< bit0 左眼、bit1 右眼
  };

  struct Frame {
    uint32_t struct_size;  ///< sizeof(Frame)
    uint32_t version;  ///< kVersion
    uint32_t quad_size;  ///< sizeof(Quad)
    uint32_t count;  ///< 0＝這一幀沒有平面層（layer 只把留著的交出去）
    uint64_t device;  ///< VkDevice（應用程式的）
    uint64_t queue;  ///< runtime 現在可以用的 VkQueue；0＝這個裝置的佇列全部鎖住了（DXVK 的送出鎖）
    uint64_t tick;  ///< 同 eye_state 的 frame_tick
    uint64_t reserved;
    Quad quads[kMaxQuads];  ///< 已照要畫的順序排好
  };

  static_assert(sizeof(Quad) == 184 && sizeof(Frame) == 48 + 184 * kMaxQuads, "runtime 與 layer 的介面：改版面要加 kVersion");

  inline bool frame_ok(const Frame *f) {
    return f && f->struct_size == sizeof(Frame) && f->version == kVersion && f->quad_size == sizeof(Quad) && f->count <= kMaxQuads && f->device;
  }

  enum class Status : uint32_t {
    Inactive,  ///< 這個裝置沒有在分眼擷取（還沒開始、不是這個裝置）
    Off,  ///< 設定關掉
    BadArg,  ///< 兩邊版本不合
    Released,  ///< 這一幀沒有平面層：留著的已經交出去
    Missed,  ///< 這一幀已經交出去了，或還沒有這一幀的擷取
    Drawn,  ///< 兩眼都畫了
    Partial,  ///< 有的畫不了（兩眼都略過那一個）
    NotDrawn,  ///< 這一幀兩眼都沒有畫平面層
    Backoff,  ///< 連續太多幀接不上：先停一陣子
  };

  inline const char *status_name(uint32_t s) {
    static const char *const n[] = {"inactive", "off", "interface version mismatch", "no quads", "missed", "drawn", "partly drawn", "not drawn", "backing off"};
    return s < 9 ? n[s] : "unknown";
  }

  /// layer 匯出的函式名稱與型別（回 Status）
  inline constexpr const char *kExportName = "viple_dualgpu_xr_quads";
  using ExportFn = uint32_t (*)(const Frame *);

  /// runtime 這邊：這一幀要不要叫 layer。有平面層時每幀都叫；沒有了之後再叫一陣子（layer 可能還留著擷取等這一通）
  struct CallGate {
    static constexpr uint32_t kTail = 100;  ///< 要比 HoldGate::kArm 多
    uint32_t tail = 0;
    int64_t retry_at = 0;

    bool want(uint32_t count, int64_t now) {
      if (count) tail = kTail;
      else if (tail) tail--;
      else return false;
      return now >= retry_at;
    }
    void result(Status s, int64_t now) {
      if (s == Status::Inactive) retry_at = now + 1000000000ll;
      else if (s == Status::Off || s == Status::BadArg) retry_at = now + 30000000000ll;
      else if (s == Status::Backoff) retry_at = now + 10000000000ll;
    }
  };

  /// layer 這邊：擷取的複製送出之後，要不要留著等 xrEndFrame 的清單
  struct HoldGate {
    static constexpr uint32_t kArm = 90;  ///< 最近這麼多幀裡有過平面層才留（之前完全走原本的路，延遲不變）
    static constexpr uint32_t kMissMax = 240;

    uint32_t armed = 0, no_end = 0, miss_run = 0;
    uint64_t end_tick = ~0ull;

    /// 送出了 tick 這一幀的複製。回 true＝先留著
    bool hold(uint64_t tick) {
      if (armed && ++no_end > 3) armed = 0;  // runtime 不再交幀（場次結束、退回自己擷取）：不可以一直等
      return armed && tick != end_tick;  // 清單已經來過＝這一幀來晚了，不等
    }
    void end(uint64_t tick, uint32_t count) {
      end_tick = tick;
      no_end = 0;
      if (count) armed = kArm;
      else if (armed) armed--;
    }
    /// 有平面層的幀：有沒有接到留著的擷取。回 true＝連續太多幀都沒接到，先停
    bool matched(bool hit) {
      miss_run = hit ? 0 : miss_run + 1;
      if (miss_run < kMissMax) return false;
      miss_run = 0;
      armed = 0;
      return true;
    }
  };

  // ── 第二張卡上的內容可不可以直接用 ────────────────────────────────

  struct Mirror {
    bool exists;  ///< 第二張卡上有這張影像（而且配了記憶體）
    bool lazy;  ///< 延後配置，還沒配
    bool stale;  ///< 最近一次寫入只在第一張卡做
    bool external;  ///< 從別的裝置匯入
    bool one_eye;  ///< 認成某一眼專用，或只有一部分內容是對的
    uint32_t layers, depth, samples;
    bool sampled;  ///< usage 有 SAMPLED
    bool right_only;  ///< 只有第二張卡畫過：第一張卡那一份是舊的
  };

  enum class Source : uint32_t {
    Both,  ///< 兩張卡各用自己的影像
    Copy,  ///< 從第一張卡複製一份，兩張卡都用那一份（同一個版本）
    None,  ///< 畫不了
  };

  inline Source source_of(const Mirror &m, const char **why) {
    *why = "";
    if (!m.sampled) return *why = "not sampleable", Source::None;
    if (m.samples != 1 || m.depth != 1) return *why = "multisampled or 3D", Source::None;
    if (m.right_only) return *why = "drawn on the second GPU only", Source::None;
    if (m.external) return *why = "imported from another device", Source::Copy;
    if (m.one_eye) return *why = "drawn per eye", Source::Copy;
    if (m.layers != 1) return *why = "array image", Source::Copy;  // 陣列影像每層各屬一眼，b_old 不追蹤
    if (m.lazy || !m.exists) return *why = "not allocated on the second GPU", Source::Copy;
    if (m.stale) return *why = "second GPU has old content", Source::Copy;
    return Source::Both;
  }

  // ── 計數（HS0）──────────────────────────────────────────────

  struct FrameCounts {
    uint32_t over = 0, under = 0, hidden = 0, unsupported = 0;
    uint32_t no_projection = 0;  ///< 這一幀沒有投影層：整幀不擷取
    uint32_t unusable = 0;  ///< 沒有 swapchain／還沒交過影像／深度／沒有空間
    uint32_t extra_projection = 0, cylinder = 0, cube = 0, equirect = 0, other = 0;
    uint32_t eye_both = 0, eye_left = 0, eye_right = 0;
    uint32_t sp_view = 0, sp_local = 0, sp_stage = 0, sp_other = 0;
    uint32_t blend[3] {};
    float w_m = 0, h_m = 0;  ///< 最大的那一個（公尺）
    uint32_t w_px = 0, h_px = 0;

    uint32_t quads() const { return over + under + hidden + unsupported + no_projection + unusable; }
    uint32_t others() const { return extra_projection + cylinder + cube + equirect + other; }
    void size(float w, float h, uint32_t pw, uint32_t ph) {
      if (w * h >= w_m * h_m) w_m = w, h_m = h, w_px = pw, h_px = ph;
    }
    /// 「同一種組合」：只看各類的個數，不看大小（大小會隨動畫變）
    uint64_t signature() const {
      uint64_t s = 14695981039346656037ull;
      for (const uint32_t v : {over, under, hidden, unsupported, no_projection, unusable, extra_projection, cylinder, cube, equirect, other, eye_left, eye_right, sp_view}) s = (s ^ v) * 1099511628211ull;
      return s;
    }
  };

  /// 什麼時候印、印什麼。組合變了就印（兩行至少隔 5 秒、一場最多 20 行），另外每 60 秒一行；從來沒有平面層就完全不印
  class Log {
  public:
    /// 每個 xrEndFrame 叫一次。回空字串＝不印
    std::string frame(const FrameCounts &c, const char *drawn_by, int64_t now) {
      frames_++;
      const uint32_t q = c.quads();
      if (q) with_++;
      quads_ += q;
      most_ = std::max(most_, q);
      const bool any = q || c.others();
      seen_ = seen_ || any;
      if (!seen_) return {};
      last_by_ = drawn_by;
      const uint64_t sig = c.signature();
      const char *why = nullptr;
      if (!any) {  // 這一幀沒有：不改變「目前的組合」，免得閃爍的介面一直印
      } else if (!sig_ || (sig != sig_ && now - at_ >= 5000000000ll && changes_ < 20)) {
        why = sig_ ? "changed" : "first";
        changes_ += sig_ ? 1 : 0;
        sig_ = sig;
        shown_ = c;
      }
      if (!why && now - at_ >= 60000000000ll && with_ + others_ != 0) why = "60s";
      if (any) shown_ = c;
      others_ += c.others();
      if (!why) return {};
      at_ = now;
      return line(why);
    }
    /// 場次結束
    std::string finish() {
      return seen_ ? line("end") : std::string();
    }

  private:
    std::string line(const char *why) {
      const FrameCounts &c = shown_;
      char b[700];
      snprintf(b, sizeof b,
        "[VIPLE-XR-QUAD] %s: frames=%llu with-quads=%llu quads=%llu max/frame=%u drawn-by=%s | last: over=%u under=%u hidden=%u unsupported=%u no-projection=%u unusable=%u "
        "eyes(both/left/right)=%u/%u/%u space(view/local/stage/other)=%u/%u/%u/%u blend(opaque/premult/alpha)=%u/%u/%u largest=%.2fx%.2f m %ux%u px | "
        "other layers: projection=%u cylinder=%u cube=%u equirect=%u other=%u",
        why, (unsigned long long) frames_, (unsigned long long) with_, (unsigned long long) quads_, most_, last_by_, c.over, c.under, c.hidden, c.unsupported, c.no_projection, c.unusable, c.eye_both,
        c.eye_left, c.eye_right, c.sp_view, c.sp_local, c.sp_stage, c.sp_other, c.blend[0], c.blend[1], c.blend[2], (double) c.w_m, (double) c.h_m, c.w_px, c.h_px, c.extra_projection, c.cylinder,
        c.cube, c.equirect, c.other);
      frames_ = with_ = quads_ = others_ = 0;
      most_ = 0;
      return b;
    }

    uint64_t frames_ = 0, with_ = 0, quads_ = 0, others_ = 0;  // 上一行之後
    uint32_t most_ = 0, changes_ = 0;
    uint64_t sig_ = 0;
    int64_t at_ = 0;
    bool seen_ = false;
    const char *last_by_ = "";
    FrameCounts shown_;
  };

}  // namespace viple_xr_quads
