/**
 * @file src/vr/vr_dual_tiles.h
 * @brief 注視點分塊（§VR-FOVEA-TILES）由我們自己的 CUDA 編碼器裁切時的純邏輯，可離線測試：
 *        §VR-DUAL-TILES（2026-12-07）一卡一眼（§VR-DUAL-EYE）時每張卡編自己那一眼；
 *        §VR-SINGLE-TILES（2026-12-17）單卡時一個編碼器編整張。
 *
 * 12-06 雙卡桌球場次：雙影像在協商時把注視點整個關掉，每眼只有 1440 全畫面；host 單卡同一款遊戲是算圖 2160、
 * 全視野縮 1440＋注視點原生 1440 裁切，視線中心的像素密度差約 1.5 倍。使用者 12-07：「做，一卡一眼加上注視點分塊」。
 *
 * 版面：單卡分塊的 packed 是 (2·tile_w)×(2·tile_h)，上排兩眼的全視野、下排兩眼的注視點。一卡一眼時每張卡編「自己那一眼的那一欄」：
 *   每眼一段位元流 tile_w×(2·tile_h)，上半＝全視野（整張算圖縮到 tile_w×tile_h），下半＝注視點（算圖影像裡 tile_w×tile_h 的原生裁切）。
 * client 把左眼那段畫在左半、右眼那段畫在右半，拼起來剛好就是單卡分塊的 packed 版面，之後照分塊的方式顯示。
 * 注視點那塊的左上角（算圖像素）照舊放在 0x82 幀標頭（兩眼各一組）。
 *
 * §VR-SINGLE-TILES：單卡（沒有一卡一眼）時同一個編碼器編整張 packed，四塊都直接從擷取環的並排影像轉（packed_blits）。
 * 以前這條路只會把整張並排影像縮放到編碼尺寸，所以協商時把注視點整個關掉；Windows 單卡由 driver 排的版面一模一樣，client 不用改。
 *
 * 平台：由我們自己的 CUDA 編碼器擷取與編碼的場次（display_linux_vr.cpp）：Linux 的單卡與一卡一眼、Windows runtime 路徑的一卡一眼。
 * 這條路只會分塊、不做變形曲線：分塊不成立（client 不懂、算圖不夠大）就整個不做注視點，編整張。
 * Windows 走 SteamVR 的場次照舊由 driver 做，一卡一眼（開發用的 vr_dual_eye）不做注視點。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

// local includes
#include <moonlight-common-c/src/VipleVr.h>

namespace vr::dual_tiles {

  /// client 宣告懂「一卡一眼＋分塊」：要同時懂分塊與這個版面
  inline bool client_ok(uint32_t caps) {
    return (caps & VIPLE_VR_CLIENT_CAP_FOVEA_TILES) != 0 && (caps & VIPLE_VR_CLIENT_CAP_DUAL_TILES) != 0;
  }

  /// client 畫得出這一場的分塊嗎：單卡懂分塊就行（跟 Windows 單卡同一個版面）；一卡一眼另外要懂「每眼一段」的排法
  inline bool client_shows(bool dual, uint32_t caps) {
    return dual ? client_ok(caps) : (caps & VIPLE_VR_CLIENT_CAP_FOVEA_TILES) != 0;
  }

  /// 協商時注視點能做到哪裡（nvhttp.cpp 的 vr_negotiate 照這個走）
  struct plan_t {
    bool fovea_allowed = true;  ///< false：fovea 改成 100、gaze_fovea 關（不變形、不分塊）
    bool tiles_allowed = true;  ///< false：不算分塊
    bool tiles_only = false;  ///< true：只能分塊（分塊不成立就整個關掉注視點，不退回變形曲線）
    bool client_cannot_show = false;  ///< §VR-HUD：fovea_allowed 是 false 的原因是 client 畫不出這一場的分塊排法（頭盔要說「請更新」，不是主機不支援）
    const char *why = "";
  };

  /**
   * @param cuda_host 這一場由我們自己的 CUDA 編碼器擷取與編碼：Linux 主機、Windows 的 runtime 路徑（nvhttp.cpp 的 cuda_capture_host）
   * @param single_tiles 單卡（一個編碼器編整張）也分塊，§VR-SINGLE-TILES。Linux 傳 true。Windows 的 runtime 路徑跑的是同一份
   *        程式，但單卡分塊還沒在 Windows 實機驗過，先傳 false＝照舊編整張
   */
  inline plan_t plan(bool cuda_host, bool dual, uint32_t caps, bool single_tiles) {
    plan_t p;
    if (!cuda_host) {
      if (dual) {
        // Windows 的一卡一眼只在開發時用（vr_dual_eye），driver 照舊合成整張再切兩半，不做注視點
        p.fovea_allowed = p.tiles_allowed = false;
        p.why = "two pictures per frame on Windows have no foveation";
      }
      return p;
    }
    p.tiles_only = true;
    if (!dual && !single_tiles) {
      p.fovea_allowed = p.tiles_allowed = false;
      p.why = "the single encoder of this path sends whole pictures";
      return p;
    }
    if (!client_shows(dual, caps)) {
      p.fovea_allowed = p.tiles_allowed = false;
      p.client_cannot_show = true;
      p.why = dual ? "the client cannot show foveation tiles with two pictures per frame" : "the client cannot show foveation tiles";
      return p;
    }
    p.why = dual ? "each GPU encodes its eye's full view and gaze tile" : "one encoder packs both eyes' full views and gaze tiles";
    return p;
  }

  /// 一隻眼在編碼影像裡的兩塊：全視野縮在 (0,0)、注視點在 (0,tile_h)，都是 tile_w×tile_h
  struct eye_layout_t {
    int enc_w = 0;  ///< 這隻眼那段位元流的寬（＝tile_w）
    int enc_h = 0;  ///< 高（＝2·tile_h）
  };

  inline eye_layout_t eye_layout(int tile_w, int tile_h) {
    eye_layout_t l;
    if (tile_w > 0 && tile_h > 0) {
      l.enc_w = tile_w;
      l.enc_h = tile_h * 2;
    }
    return l;
  }

  /// 單卡分塊的 packed（2·tile_w × 2·tile_h）每眼切一欄就是這隻眼的那段：寬度剛好一半、高度一樣
  inline bool packed_splits_into_eyes(int packed_w, int packed_h, int tile_w, int tile_h) {
    return tile_w > 0 && tile_h > 0 && packed_w == 2 * tile_w && packed_h == 2 * tile_h;
  }

  struct crop_t {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
  };

  /**
   * @brief 注視點那塊在實際來源影像（擷取到的這隻眼）裡的範圍。
   * org 是協商的算圖座標（0x82 上線的值，client 也照它擺），來源實際大小和協商的算圖尺寸不同時（遊戲自己再乘了算圖倍率）
   * 照比例換算：裁切範圍在畫面上的位置和 client 擺的一致，只是密度不再剛好 1:1。夾在來源影像內，寬高至少 2。
   */
  inline crop_t source_crop(int org_x, int org_y, int tile_w, int tile_h, int render_w, int render_h, int src_w, int src_h) {
    crop_t c;
    // §REVIEW-1215 R026：來源邊長至少 2，避免縮放分支 std::clamp 下限大於上限
    if (tile_w <= 0 || tile_h <= 0 || render_w <= 0 || render_h <= 0 || src_w < 2 || src_h < 2) {
      return c;
    }
    if (src_w == render_w && src_h == render_h) {
      c.w = std::min(tile_w, src_w);
      c.h = std::min(tile_h, src_h);
      c.x = std::clamp(org_x, 0, src_w - c.w);
      c.y = std::clamp(org_y, 0, src_h - c.h);
      return c;
    }
    const double sx = static_cast<double>(src_w) / render_w;
    const double sy = static_cast<double>(src_h) / render_h;
    // §REVIEW-1215 R026：先在 double 夾在合法範圍再四捨五入轉 int，避免 lround 結果超出 int 範圍
    c.w = static_cast<int>(std::lround(std::clamp(tile_w * sx, 2.0, static_cast<double>(src_w))));
    c.h = static_cast<int>(std::lround(std::clamp(tile_h * sy, 2.0, static_cast<double>(src_h))));
    c.x = static_cast<int>(std::lround(std::clamp(org_x * sx, 0.0, static_cast<double>(src_w - c.w))));
    c.y = static_cast<int>(std::lround(std::clamp(org_y * sy, 0.0, static_cast<double>(src_h - c.h))));
    return c;
  }

  /// 0x82 幀標頭放注視點那塊左上角的值：算圖像素 ÷ 65535。stream.cpp 乘 65535 四捨五入成 u16，線上就是原本的像素座標
  inline float header_coord(int px) {
    return static_cast<float>(px) / 65535.0f;
  }

  // ── §VR-SINGLE-TILES：單卡一個編碼器編整張分塊 ─────────────────────────────────────────────────

  /// 一隻眼在擷取影像裡的橫向範圍（高度是整張）
  struct eye_span_t {
    int x = 0;
    int w = 0;
  };

  struct eye_spans_t {
    eye_span_t eye[2];  ///< 0 左、1 右
  };

  /**
   * @brief 擷取環的切眼（vr_linux_capture.h 的 EyeSplit）→ 兩眼各自的來源範圍。stereo＝左右眼都在這張影像裡。
   * 環裡只有一隻眼（一卡一眼的 layer 還在分眼、串流卻改成單卡）時兩眼都取整張：沒有立體，但每眼的全視野與注視點都在對的位置
   * （同一卡一眼的 Mono）。直接對半切的話，兩眼會各看到同一隻眼的半張。
   */
  inline eye_spans_t eye_spans(bool stereo, int left_x, int left_w, int right_x, int right_w, int src_w) {
    eye_spans_t s;
    if (stereo && left_w > 0 && right_w > 0) {
      s.eye[0] = {left_x, left_w};
      s.eye[1] = {right_x, right_w};
    } else {
      s.eye[0] = s.eye[1] = {0, src_w};
    }
    return s;
  }

  /// 單卡分塊的一塊：來源影像裡的 src 鋪滿編碼影像裡的 dst
  struct blit_t {
    crop_t src;
    crop_t dst;
  };

  struct packed_blits_t {
    bool ok = false;
    blit_t full[2];  ///< 每眼的全視野（上排）：這隻眼整張縮到一塊
    blit_t gaze[2];  ///< 每眼的注視點（下排）：原生裁切
  };

  /**
   * @brief 單卡分塊要做的四塊（packed＝2·tile_w × 2·tile_h）。NvencCuda::convert_slot_packed_tiles 照這裡的結果轉。
   * org 同 source_crop：兩眼注視點那塊的左上角，協商的算圖座標。
   *  - NV12 的 UV 一格管 2×2 個像素，目的矩形的起點與大小都要是偶數：tile_w 或 tile_h 是奇數就不做（協商出來的是 32 的倍數）。
   *  - 來源矩形一定落在自己那一眼的範圍內（視線貼邊、來源寬是奇數時也一樣），不會裁到另一眼。
   */
  inline packed_blits_t packed_blits(const eye_spans_t &spans, int src_h, int tile_w, int tile_h, int render_w, int render_h, const int org[2][2]) {
    packed_blits_t b;
    if (tile_w <= 0 || tile_h <= 0 || (tile_w % 2) != 0 || (tile_h % 2) != 0) {
      return b;
    }
    for (int e = 0; e < 2; ++e) {
      const eye_span_t &s = spans.eye[e];
      const crop_t c = source_crop(org[e][0], org[e][1], tile_w, tile_h, render_w, render_h, s.w, src_h);
      if (c.w <= 0 || c.h <= 0) {
        return b;
      }
      b.full[e].src = {s.x, 0, s.w, src_h};
      b.full[e].dst = {e * tile_w, 0, tile_w, tile_h};
      b.gaze[e].src = {s.x + c.x, c.y, c.w, c.h};
      b.gaze[e].dst = {e * tile_w, tile_h, tile_w, tile_h};
    }
    b.ok = true;
    return b;
  }

  struct origin_t {
    int x = 0;
    int y = 0;
    bool clamped = false;  ///< 視線落在可裁切範圍外，夾回邊上
  };

  /**
   * @brief 視線方向（tan，tx 向右為正、ty 向上為正）→ 注視點那塊的左上角（算圖像素）。和 Windows driver 的
   * direct_mode_t::tile_origin_locked 同一條式子。fov＝{tan(left) 負, tan(right) 正, tan(up) 正, tan(down) 負}（OpenXR 慣例）。
   */
  inline origin_t gaze_origin(float tx, float ty, const float fov[4], int render_w, int render_h, int tile_w, int tile_h) {
    origin_t o;
    const float ew = fov[1] - fov[0];
    const float eh = fov[2] - fov[3];
    const float cx = ew > 1e-6f && std::isfinite(tx) ? (tx - fov[0]) / ew : 0.5f;
    const float cy = eh > 1e-6f && std::isfinite(ty) ? (fov[2] - ty) / eh : 0.5f;
    const long max_x = std::max(0L, static_cast<long>(render_w) - tile_w);
    const long max_y = std::max(0L, static_cast<long>(render_h) - tile_h);
    long ox = std::lround(cx * static_cast<float>(render_w) - 0.5f * static_cast<float>(tile_w));
    long oy = std::lround(cy * static_cast<float>(render_h) - 0.5f * static_cast<float>(tile_h));
    if (ox < 0 || ox > max_x || oy < 0 || oy > max_y) {
      o.clamped = true;
      ox = std::clamp(ox, 0L, max_x);
      oy = std::clamp(oy, 0L, max_y);
    }
    o.x = static_cast<int>(ox);
    o.y = static_cast<int>(oy);
    return o;
  }

  /// IEEE 754 binary16 → float（0x5506 的視線角度是 f16）。NaN／Inf 原樣變成 NaN／Inf，由 gaze_usable 擋掉
  inline float half_to_float(uint16_t h) {
    const int sign = (h & 0x8000) ? -1 : 1;
    const int exp = (h >> 10) & 0x1f;
    const int mant = h & 0x3ff;
    if (exp == 0) {
      return sign * std::ldexp(static_cast<float>(mant), -24);
    }
    if (exp == 31) {
      return mant != 0 ? std::numeric_limits<float>::quiet_NaN() : sign * std::numeric_limits<float>::infinity();
    }
    return sign * std::ldexp(static_cast<float>(mant | 0x400), exp - 25);
  }

  /// 視線樣本算有效：頭盔有送、信心 > 0、樣本不舊（同 Windows driver 的 250 ms）、角度有限且不超過 ±85°（tan 爆掉）
  inline bool gaze_usable(bool present, uint8_t conf, uint32_t age_ms, float yaw, float pitch) {
    return present && conf > 0 && age_ms < 250 && std::isfinite(yaw) && std::isfinite(pitch) && std::fabs(yaw) <= 1.48f && std::fabs(pitch) <= 1.48f;
  }

  /**
   * @brief 注視點那塊跟著視線移（Windows driver 的 tile_origin_locked 同一套規則）：
   *  - 視線有效：和「已採用的」方向差超過死區才採用，一次移到位（不限速）。
   *  - 視線中斷不到 0.5 秒（眨眼）：留在原位；更久回正前方。
   *  - 沒有協商眼動：固定正前方。
   */
  class gaze_follow_t {
  public:
    explicit gaze_follow_t(int deadband_mdeg = 2000):
        deadband_mdeg_(deadband_mdeg) {
    }

    /// 回傳這一幀要用的方向（tan）。now_ns 單調遞增
    void update(bool valid, float tx, float ty, int64_t now_ns, float *out_tx, float *out_ty) {
      if (valid) {
        last_valid_ns_ = now_ns;
        const float ax = tx_, ay = ty_;
        const float dot = (ax * tx + ay * ty + 1.0f) / std::sqrt((ax * ax + ay * ay + 1.0f) * (tx * tx + ty * ty + 1.0f));
        const float deg = std::acos(std::clamp(dot, -1.0f, 1.0f)) * (180.0f / 3.14159265358979323846f);
        if (!init_ || deg * 1000.0f >= static_cast<float>(deadband_mdeg_)) {
          if (init_) {
            ++moves_;
          }
          tx_ = tx;
          ty_ = ty;
          init_ = true;
        }
      } else if (init_ && (last_valid_ns_ == 0 || now_ns - last_valid_ns_ > 500'000'000LL)) {
        tx_ = ty_ = 0.0f;
        init_ = false;
      }
      *out_tx = tx_;
      *out_ty = ty_;
    }

    uint64_t take_moves() {
      const uint64_t m = moves_;
      moves_ = 0;
      return m;
    }

  private:
    int deadband_mdeg_;
    float tx_ = 0.0f;
    float ty_ = 0.0f;
    bool init_ = false;
    int64_t last_valid_ns_ = 0;
    uint64_t moves_ = 0;
  };

}  // namespace vr::dual_tiles
