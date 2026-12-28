/**
 * @file fovea_scale_model.cpp
 * @brief §VR-FOVEA-RSCALE：注視點曲線與場次中降算圖比例的離線模型（不連 Qt／SDL／網路／編碼器）。
 *
 * 緣起：`docs/vr_architecture.md` §3.4.1「場次中自動降算圖比例時，注視點曲線跟著變」。Windows SteamVR 路徑在算圖是串流的
 * 1.1～<1.25 倍時用分段曲線；場次中自動降一階（例如 110% → 100%）只把新比例送給 driver（SET_RENDER_SCALE），
 * 曲線仍是協商當時的舊參數。遊戲若在同一個 SteamVR 場次裡自己重開，會以新比例算圖、driver 與 client 卻照舊曲線。
 *
 * 這個模型直接 include 產品的純函式（src/vr/vr_fovea_profile.h、src/vr/vr_render_scale_auto.h）算曲線參數與
 * 算圖尺寸，不重抄協商規則；幾何取樣與 8×8 DCT 量化只是離線近似。比較三種做法：
 *   A 現況：舊曲線、新算圖尺寸、QP26。
 *   B 曲線跟著 rscale 調整：新比例重新算曲線（100% 時不做注視點）、新算圖尺寸、QP26。
 *   C 維持尺寸只改 QP：舊曲線幾何不變，只掃 QP（含無損）看能不能追上 B。
 * 誤差是對同一連續合成場景在面板 2160×2160／眼 的參考圖；中心 20°＝±10° 方形、邊緣＝離中心超過 35° 的區域
 * （水平 FOV 90°）。編碼像素數：三種做法都是串流每眼 1440×1440（2,073,600 px）。
 *
 * 幾何：driver 端用 fovea_warp_inset，client 端用同一組 (a, u0) 的反解（xrvideo.cpp kFovHeader 的 inset 分支）。
 * 四點縮小取樣照 compositor_ps.hlsl；重建是 panel 像素反解回編碼座標後雙線性取樣。
 */
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <src/vr/vr_fovea_profile.h>
#include <src/vr/vr_render_scale_auto.h>

using namespace vr::fovea;

namespace {
  constexpr double kPi = 3.14159265358979323846;

  // 模型代表值：client 預設串流 1440×1440/眼、Steam Frame 面板原生 2160×2160/眼、預設 vrFov 90°（tan half＝1）、
  // vr_render_target_max 預設 2700、vrFovea 預設 200（小檔位 vr_fovea_tiles 預設 small）。
  constexpr int kEye = 1440;
  constexpr int kPanel = 2160;
  constexpr int kRenderTargetMax = 2700;
  constexpr int kFoveaReq = 200;
  constexpr int kTier = 1;
  constexpr float kHalfTan = 1.0f;
  constexpr int kBaseQp = 26;

  struct curve_t {
    bool on = false;
    float a = 1.0f;
    float u0 = 0.0f;
  };

  /// 用產品回傳的量化後 fovea_pct／u0_x10000（driver／client 實際拿到的值），不自己重算 u0。
  curve_t curve_from_inset(const inset_t &in) {
    curve_t c;
    c.on = in.on;
    if (in.on) {
      c.a = 100.0f / (float) in.fovea_pct;
      c.u0 = (float) in.u0_x10000 / 10000.0f;
    }
    return c;
  }

  inline float warp_fwd(float p, float c, float a, float u0) {
    const float ext = p < c ? c : 1.0f - c;
    const float e = (p - c) / ext;
    const float ae = std::fabs(e);
    const float k2 = (1.0f - a * u0) / (1.0f - u0);
    const float t = ae <= u0 ? a * ae : a * u0 + k2 * (ae - u0);
    return c + (e < 0.0f ? -t : t) * ext;
  }

  inline float warp_slope(float p, float c, float a, float u0) {
    const float ext = p < c ? c : 1.0f - c;
    const float e = std::fabs((p - c) / ext);
    return e <= u0 ? a : (1.0f - a * u0) / (1.0f - u0);
  }

  inline float warp_inv(float x, float c, float a, float u0) {
    if (u0 <= 0.0f) {
      return x;
    }
    const float ext = x < c ? c : 1.0f - c;
    const float t = (x - c) / ext;
    const float at = std::fabs(t);
    const float t0 = a * u0;
    const float k2 = (1.0f - t0) / (1.0f - u0);
    const float ae = at <= t0 ? at / a : u0 + (at - t0) / k2;
    const float ec = std::clamp(ae, 0.0f, 1.0f);
    return c + (t < 0.0f ? -ec : ec) * ext;
  }

  inline float sample_bilinear(const std::vector<float> &img, int w, int h, float u, float v) {
    float x = u * w - 0.5f;
    float y = v * h - 0.5f;
    x = std::clamp(x, 0.0f, (float) (w - 1));
    y = std::clamp(y, 0.0f, (float) (h - 1));
    const int x0 = (int) std::floor(x), y0 = (int) std::floor(y);
    const int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    const float fx = x - x0, fy = y - y0;
    const float a = img[(size_t) y0 * w + x0] * (1 - fx) + img[(size_t) y0 * w + x1] * fx;
    const float b = img[(size_t) y1 * w + x0] * (1 - fx) + img[(size_t) y1 * w + x1] * fx;
    return a * (1 - fy) + b * fy;
  }

  // ── 合成圖（連續場景，2×2 超取樣當成抗鋸齒）─────────────────────────────────────────────────
  struct glyph_t {
    char ch;
    const char *rows[7];
  };
  const glyph_t kGlyphs[] = {
    {'V', {"10001", "10001", "10001", "10001", "01010", "01010", "00100"}},
    {'I', {"11111", "00100", "00100", "00100", "00100", "00100", "11111"}},
    {'P', {"11110", "10001", "10001", "11110", "10000", "10000", "10000"}},
    {'L', {"10000", "10000", "10000", "10000", "10000", "10000", "11111"}},
    {'E', {"11111", "10000", "10000", "11110", "10000", "10000", "11111"}},
    {'S', {"01111", "10000", "10000", "01110", "00001", "00001", "11110"}},
    {'T', {"11111", "00100", "00100", "00100", "00100", "00100", "00100"}},
    {'R', {"11110", "10001", "10001", "11110", "10100", "10010", "10001"}},
    {'A', {"01110", "10001", "10001", "11111", "10001", "10001", "10001"}},
    {'M', {"10001", "11011", "10101", "10101", "10001", "10001", "10001"}},
    {'0', {"01110", "10001", "10011", "10101", "11001", "10001", "01110"}},
    {'1', {"00100", "01100", "00100", "00100", "00100", "00100", "01110"}},
    {'2', {"01110", "10001", "00001", "00010", "00100", "01000", "11111"}},
    {'3', {"11110", "00001", "00001", "01110", "00001", "00001", "11110"}},
    {'4', {"00010", "00110", "01010", "10010", "11111", "00010", "00010"}},
    {'5', {"11111", "10000", "11110", "00001", "00001", "10001", "01110"}},
    {'6', {"00110", "01000", "10000", "11110", "10001", "10001", "01110"}},
    {'7', {"11111", "00001", "00010", "00100", "01000", "01000", "01000"}},
    {'8', {"01110", "10001", "10001", "01110", "10001", "10001", "01110"}},
    {'9', {"01110", "10001", "10001", "01111", "00001", "00010", "01100"}},
  };
  const char *const kText = "VIPLE STREAM 0123456789";

  inline float hashf(int x, int y, uint32_t seed) {
    uint32_t h = (uint32_t) x * 374761393u + (uint32_t) y * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return (float) (h & 0xffffffu) / (float) 0x1000000u;
  }

  inline float vnoise(float u, float v, int n, uint32_t seed) {
    const float x = u * n, y = v * n;
    const int xi = (int) std::floor(x), yi = (int) std::floor(y);
    float fx = x - xi, fy = y - yi;
    fx = fx * fx * fx * (fx * (fx * 6 - 15) + 10);
    fy = fy * fy * fy * (fy * (fy * 6 - 15) + 10);
    const float a = hashf(xi, yi, seed), b = hashf(xi + 1, yi, seed);
    const float c = hashf(xi, yi + 1, seed), d = hashf(xi + 1, yi + 1, seed);
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy;
  }

  float noise_pattern(float u, float v) {
    static const int ns[] = {5, 11, 23, 47, 97, 191, 383};
    static const float ws[] = {0.32f, 0.24f, 0.17f, 0.12f, 0.08f, 0.05f, 0.02f};
    float s = 0.0f;
    for (int i = 0; i < 7; ++i) {
      s += ws[i] * (vnoise(u, v, ns[i], 17u + i * 31u) - 0.5f);
    }
    return std::clamp(0.5f + 0.9f * s, 0.0f, 1.0f);
  }

  inline float line_peak(float phase, float sharp) {
    const float c = 0.5f + 0.5f * std::cos(phase);
    return std::pow(std::max(c, 0.0f), sharp);
  }

  std::vector<float> make_scene(int w, int h, int pattern) {
    std::vector<float> img((size_t) w * h);
    const int cells_u = 150, cells_v = 152;  // 25 字 × 6 格寬、19 行 × 8 格高
    const int tlen = (int) std::strlen(kText);
    const int nglyphs = (int) (sizeof(kGlyphs) / sizeof(kGlyphs[0]));
    for (int j = 0; j < h; ++j) {
      for (int i = 0; i < w; ++i) {
        double acc = 0.0;
        for (int sy = 0; sy < 2; ++sy) {
          for (int sx = 0; sx < 2; ++sx) {
            const float u = (float) ((i + 0.25 + 0.5 * sx) / w);
            const float v = (float) ((j + 0.25 + 0.5 * sy) / h);
            float val = 0.0f;
            if (pattern == 0) {  // 細線
              const float l1 = line_peak((float) (2 * kPi * 72 * u), 14.0f);
              const float l2 = line_peak((float) (2 * kPi * 55 * v + 0.7), 12.0f);
              const float l3 = line_peak((float) (2 * kPi * 42 * (u + v) + 1.3), 10.0f);
              val = 0.06f + 0.72f * l1 + 0.62f * l2 + 0.55f * l3 + 0.10f * v;
            } else if (pattern == 1) {  // 文字（5×7 字形）
              const int cx = (int) std::floor(u * cells_u);
              const int cy = (int) std::floor(v * cells_v);
              const int ch = cx / 6, lx = cx % 6;
              const int ly = cy % 8, line = cy / 8;
              const char c = kText[(line * 7 + ch * 3) % tlen];
              bool on = false;
              if (lx < 5 && ly < 7 && c != ' ') {
                for (int k = 0; k < nglyphs; ++k) {
                  if (kGlyphs[k].ch == c) {
                    on = kGlyphs[k].rows[ly][lx] == '1';
                    break;
                  }
                }
              }
              val = on ? 0.92f : 0.07f;
            } else if (pattern == 2) {  // 棋盤（粗細混合）
              const float fine = 0.5f + 0.5f * std::tanh(9.0f * std::sin((float) (2 * kPi * 90 * u)) * std::sin((float) (2 * kPi * 90 * v)));
              const float coarse = 0.5f + 0.5f * std::tanh(7.0f * std::sin((float) (2 * kPi * 18 * u)) * std::sin((float) (2 * kPi * 18 * v)));
              const float mixv = 0.5f + 0.5f * std::sin((float) (2 * kPi * 1.0 * u + 0.4));
              val = 0.25f + 0.75f * (mixv * fine + (1 - mixv) * coarse);
            } else {  // 自然雜訊（多尺度 value noise）
              val = noise_pattern(u, v);
            }
            acc += val;
          }
        }
        img[(size_t) j * w + i] = (float) std::clamp(acc * 0.25, 0.0, 1.0);
      }
    }
    return img;
  }

  // ── 8×8 DCT 量化（只看亮度；量誤差與非零係數比例當位元數代理）──────────────────────────────
  float g_dct[8][8];

  void init_dct() {
    for (int i = 0; i < 8; ++i) {
      for (int j = 0; j < 8; ++j) {
        const double c = (i == 0) ? std::sqrt(1.0 / 8.0) : std::sqrt(2.0 / 8.0);
        g_dct[i][j] = (float) (c * std::cos(kPi * (2 * j + 1) * i / 16.0));
      }
    }
  }

  void dct8(const float in[8][8], float out[8][8]) {
    float tmp[8][8];
    for (int y = 0; y < 8; ++y) {
      for (int u = 0; u < 8; ++u) {
        float s = 0;
        for (int x = 0; x < 8; ++x) {
          s += in[y][x] * g_dct[u][x];
        }
        tmp[y][u] = s;
      }
    }
    for (int v = 0; v < 8; ++v) {
      for (int u = 0; u < 8; ++u) {
        float s = 0;
        for (int y = 0; y < 8; ++y) {
          s += tmp[y][u] * g_dct[v][y];
        }
        out[v][u] = s;
      }
    }
  }

  void idct8(const float in[8][8], float out[8][8]) {
    float tmp[8][8];
    for (int y = 0; y < 8; ++y) {
      for (int u = 0; u < 8; ++u) {
        float s = 0;
        for (int v = 0; v < 8; ++v) {
          s += in[v][u] * g_dct[v][y];
        }
        tmp[y][u] = s;
      }
    }
    for (int y = 0; y < 8; ++y) {
      for (int x = 0; x < 8; ++x) {
        float s = 0;
        for (int u = 0; u < 8; ++u) {
          s += tmp[y][u] * g_dct[u][x];
        }
        out[y][x] = s;
      }
    }
  }

  void quantize(std::vector<float> &img, int w, int h, int qp, double *nnz_frac) {
    if (qp <= 0) {
      if (nnz_frac) {
        *nnz_frac = 1.0;
      }
      return;
    }
    const double qstep = 0.625 * std::pow(2.0, qp / 6.0) / 255.0;
    uint64_t nz = 0, total = 0;
    for (int by = 0; by + 8 <= h; by += 8) {
      for (int bx = 0; bx + 8 <= w; bx += 8) {
        float blk[8][8], coef[8][8], dq[8][8], rec[8][8];
        for (int y = 0; y < 8; ++y) {
          for (int x = 0; x < 8; ++x) {
            blk[y][x] = img[(size_t) (by + y) * w + bx + x] - 0.5f;
          }
        }
        dct8(blk, coef);
        for (int y = 0; y < 8; ++y) {
          for (int x = 0; x < 8; ++x) {
            const float q = std::round(coef[y][x] / (float) qstep);
            if (q != 0.0f) {
              ++nz;
            }
            ++total;
            dq[y][x] = q * (float) qstep;
          }
        }
        idct8(dq, rec);
        for (int y = 0; y < 8; ++y) {
          for (int x = 0; x < 8; ++x) {
            img[(size_t) (by + y) * w + bx + x] = std::clamp(rec[y][x] + 0.5f, 0.0f, 1.0f);
          }
        }
      }
    }
    if (nnz_frac) {
      *nnz_frac = total ? (double) nz / total : 0.0;
    }
  }

  // ── pipeline ───────────────────────────────────────────────────────────────────────────────
  struct result_t {
    double center_rmse = 0, edge_rmse = 0;
    double center_psnr = 0, edge_psnr = 0;
    double nnz = 0;
  };

  std::vector<float> forward_warp(const std::vector<float> &game, int render_w, int stream_w, const curve_t &c) {
    std::vector<float> enc((size_t) stream_w * stream_w);
    for (int j = 0; j < stream_w; ++j) {
      const float py = (j + 0.5f) / stream_w;
      const float qy = c.on ? warp_fwd(py, 0.5f, c.a, c.u0) : py;
      const float sy = c.on ? warp_slope(py, 0.5f, c.a, c.u0) : 1.0f;
      for (int i = 0; i < stream_w; ++i) {
        const float px = (i + 0.5f) / stream_w;
        const float qx = c.on ? warp_fwd(px, 0.5f, c.a, c.u0) : px;
        const float sx = c.on ? warp_slope(px, 0.5f, c.a, c.u0) : 1.0f;
        const float dxu = sx / stream_w;
        const float dyv = sy / stream_w;
        const float fp = std::max(sx * (float) render_w / stream_w, sy * (float) render_w / stream_w);
        const float k = 0.25f * std::clamp(fp - 1.0f, 0.0f, 1.0f);
        float val;
        if (k > 0.0f) {
          const float a = sample_bilinear(game, render_w, render_w, qx - k * dxu, qy - k * dyv);
          const float b = sample_bilinear(game, render_w, render_w, qx + k * dxu, qy - k * dyv);
          const float c2 = sample_bilinear(game, render_w, render_w, qx - k * dxu, qy + k * dyv);
          const float d = sample_bilinear(game, render_w, render_w, qx + k * dxu, qy + k * dyv);
          val = 0.25f * (a + b + c2 + d);
        } else {
          val = sample_bilinear(game, render_w, render_w, qx, qy);
        }
        enc[(size_t) j * stream_w + i] = val;
      }
    }
    return enc;
  }

  std::vector<float> reconstruct(const std::vector<float> &enc, int stream_w, int panel_w, const curve_t &inv) {
    std::vector<float> out((size_t) panel_w * panel_w);
    for (int j = 0; j < panel_w; ++j) {
      const float v = (j + 0.5f) / panel_w;
      const float qv = inv.on ? warp_inv(v, 0.5f, inv.a, inv.u0) : v;
      for (int i = 0; i < panel_w; ++i) {
        const float u = (i + 0.5f) / panel_w;
        const float qu = inv.on ? warp_inv(u, 0.5f, inv.a, inv.u0) : u;
        out[(size_t) j * panel_w + i] = sample_bilinear(enc, stream_w, stream_w, qu, qv);
      }
    }
    return out;
  }

  result_t compare(const std::vector<float> &ref, const std::vector<float> &rec, int panel_w) {
    result_t r;
    const float x_center = std::tan(10.0f * (float) kPi / 180.0f) / kHalfTan;
    const float x_edge = std::tan(35.0f * (float) kPi / 180.0f) / kHalfTan;
    double se_c = 0, se_e = 0;
    uint64_t n_c = 0, n_e = 0;
    for (int j = 0; j < panel_w; ++j) {
      const float y = ((j + 0.5f) / panel_w - 0.5f) * 2.0f;
      for (int i = 0; i < panel_w; ++i) {
        const float x = ((i + 0.5f) / panel_w - 0.5f) * 2.0f;
        const double d = (double) ref[(size_t) j * panel_w + i] - (double) rec[(size_t) j * panel_w + i];
        const double d2 = d * d;
        const float ax = std::fabs(x), ay = std::fabs(y);
        if (ax <= x_center && ay <= x_center) {
          se_c += d2;
          ++n_c;
        }
        if (std::max(ax, ay) >= x_edge) {
          se_e += d2;
          ++n_e;
        }
      }
    }
    r.center_rmse = std::sqrt(se_c / std::max<uint64_t>(1, n_c)) * 255.0;
    r.edge_rmse = std::sqrt(se_e / std::max<uint64_t>(1, n_e)) * 255.0;
    r.center_psnr = r.center_rmse > 0 ? 20.0 * std::log10(255.0 / r.center_rmse) : 99.0;
    r.edge_psnr = r.edge_rmse > 0 ? 20.0 * std::log10(255.0 / r.edge_rmse) : 99.0;
    return r;
  }

  // ── 每度像素表（用產品函式決定模式與尺寸）──────────────────────────────────────────────────
  double px_deg_center(int w) {
    return w * kPi / (360.0 * kHalfTan);
  }
  double px_deg_edge(int w) {
    return w * kPi / (180.0 * kHalfTan);
  }

  void print_table() {
    printf("== px/deg per eye (stream %dx%d, panel %dx%d, FOV 90 deg, vr_render_target_max=%d, vrFovea=%d, tier small) ==\n",
           kEye, kEye, kPanel, kPanel, kRenderTargetMax, kFoveaReq);
    printf("rscale  mode         game_c game_e  enc_c  enc_e  panel_c panel_e  mode-detail\n");
    for (const int pct : vr::rscale::k_ladder) {
      const int rw = render_width(kEye, pct, kRenderTargetMax);
      const auto tiles = compute_tiles(kEye, kEye, rw, rw, kTier);
      const auto in = compute_inset(kEye, rw, kFoveaReq);
      const int sane = sane_curve_pct(kEye, rw, kFoveaReq);
      const double gc = px_deg_center(rw), ge = px_deg_edge(rw);
      const char *mode = "uniform";
      double ec = px_deg_center(kEye), ee = px_deg_edge(kEye);
      char detail[96] = "";
      if (tiles.on) {
        mode = "tiles-small";
        // 注視點那塊是算圖原生裁切 -> 中央密度等於算圖；邊緣是全視野那塊（tile_w 對整個視野）
        ec = px_deg_center(rw);
        ee = px_deg_edge(tiles.tile_w);
        std::snprintf(detail, sizeof detail, "tile=%dx%d packed=%dx%d", tiles.tile_w, tiles.tile_h, tiles.tile_w * 2, tiles.tile_h * 2);
      } else if (sane > 100 && in.on) {
        mode = "curve-inset";
        const double a = 100.0 / in.fovea_pct;
        const double u0 = in.u0_x10000 / 10000.0;
        const double k2 = (1.0 - a * u0) / (1.0 - u0);
        ec = px_deg_center(kEye) / a;
        ee = px_deg_edge(kEye) / k2;
        std::snprintf(detail, sizeof detail, "fovea=%d%% u0=%.4f k2=%.4f", in.fovea_pct, u0, k2);
      } else {
        std::snprintf(detail, sizeof detail, "no foveation");
      }
      printf("%3d%%    %-12s %6.2f %6.2f  %5.2f  %5.2f  %7.2f %7.2f  %s\n", pct, mode, gc, ge, ec, ee,
             px_deg_center(kPanel), px_deg_edge(kPanel), detail);
    }
  }

  int g_fail = 0;
  void check(bool ok, const char *msg) {
    if (!ok) {
      printf("FAIL: %s\n", msg);
      ++g_fail;
    }
  }
}  // namespace

int main() {
  init_dct();
  using namespace vr::fovea;

  // 先確認模型用的門檻符合目前的協商規則（產品函式改了這裡會紅）
  const int r_old = render_width(kEye, 110, kRenderTargetMax);
  const int r_new = render_width(kEye, 100, kRenderTargetMax);
  const auto in_old = compute_inset(kEye, r_old, kFoveaReq);
  const auto in_new = compute_inset(kEye, r_new, kFoveaReq);
  const auto tiles_125 = compute_tiles(kEye, kEye, render_width(kEye, 125, kRenderTargetMax), render_width(kEye, 125, kRenderTargetMax), kTier);
  const auto in_125 = compute_inset(kEye, render_width(kEye, 125, kRenderTargetMax), kFoveaReq);
  check(in_old.on && in_old.fovea_pct == 110, "110% at stream 1440 must negotiate the inset curve");
  check(!in_new.on, "100% at stream 1440 must turn foveation off");
  check(tiles_125.on, "125% at stream 1440 must use small tiles");
  check(in_125.on, "curve parameters still exist at 125% for clients without tiles");
  check(!compute_inset(1152, render_width(1152, 110, kRenderTargetMax), kFoveaReq).on,
        "stream 1152/110% rounds below the 1.1 floor and stays uniform");

  print_table();

  const int S = kEye, Rnew = r_new, P = kPanel;
  const curve_t oldc = curve_from_inset(in_old);
  const curve_t newc = curve_from_inset(in_new);
  printf("\n== model: launch at 110%% (curve fovea=%d%% u0=%.4f) then auto-lowers to 100%%, game restarts in the same SteamVR session ==\n",
         in_old.fovea_pct, oldc.u0);
  printf("encoded pixels per eye: current=%d curve-follows=%d qp-only=%d (all %dx%d)\n", S * S, S * S, S * S, S, S);

  const char *const pnames[4] = {"lines", "text", "checker", "noise"};
  const int qps[] = {14, 20, 26, 32};
  result_t acc_cur{}, acc_new{}, acc_cur_floor{}, acc_new_floor{}, acc_cur_q14{}, acc_new_q14{};
  for (int pat = 0; pat < 4; ++pat) {
    const auto game = make_scene(Rnew, Rnew, pat);
    const auto ref = make_scene(P, P, pat);
    const auto enc_old = forward_warp(game, Rnew, S, oldc);
    const auto enc_new = forward_warp(game, Rnew, S, newc);

    printf("\n== %s ==\n", pnames[pat]);
    result_t cur26{}, new26{}, cur_loss{}, new_loss{}, cur14{}, new14{};
    for (int qp : qps) {
      auto a = enc_old;
      double nnz_old = 0;
      quantize(a, S, S, qp, &nnz_old);
      const auto ra = compare(ref, reconstruct(a, S, P, oldc), P);
      auto b = enc_new;
      double nnz_new = 0;
      quantize(b, S, S, qp, &nnz_new);
      const auto rb = compare(ref, reconstruct(b, S, P, newc), P);
      printf("QP%2d  current: center %6.3f (%5.2f dB) edge %6.3f (%5.2f dB) coeff %5.1f%% | "
             "curve-follows: center %6.3f (%5.2f dB) edge %6.3f (%5.2f dB) coeff %5.1f%%\n",
             qp, ra.center_rmse, ra.center_psnr, ra.edge_rmse, ra.edge_psnr, nnz_old * 100,
             rb.center_rmse, rb.center_psnr, rb.edge_rmse, rb.edge_psnr, nnz_new * 100);
      if (qp == kBaseQp) {
        cur26 = ra;
        new26 = rb;
      }
      if (qp == 14) {
        cur14 = ra;
        new14 = rb;
      }
    }
    {
      const auto ra = compare(ref, reconstruct(enc_old, S, P, oldc), P);
      const auto rb = compare(ref, reconstruct(enc_new, S, P, newc), P);
      cur_loss = ra;
      new_loss = rb;
      printf("lossless current: center %6.3f (%5.2f dB) edge %6.3f (%5.2f dB) | "
             "curve-follows: center %6.3f (%5.2f dB) edge %6.3f (%5.2f dB)\n",
             ra.center_rmse, ra.center_psnr, ra.edge_rmse, ra.edge_psnr,
             rb.center_rmse, rb.center_psnr, rb.edge_rmse, rb.edge_psnr);
    }
    printf("QP-only floor (old-curve lossless) center %.3f edge %.3f vs curve-follows QP26 center %.3f edge %.3f\n",
           cur_loss.center_rmse, cur_loss.edge_rmse, new26.center_rmse, new26.edge_rmse);

    // 模型輸出的決策檢查：若產品曲線參數或合成場景跑掉，這裡會失敗
    if (pat == 0) {  // lines
      check(new26.edge_rmse < cur26.edge_rmse * 0.75, "lines: curve-follows must cut edge RMSE by at least 25%");
      check(cur_loss.edge_rmse > new26.edge_rmse, "lines: QP-only cannot reach curve-follows at QP26 even lossless");
    } else if (pat == 1) {  // text
      check(new26.center_rmse < cur26.center_rmse * 0.97, "text: curve-follows must cut centre RMSE");
      check(cur_loss.center_rmse > new26.center_rmse, "text: QP-only cannot reach curve-follows at QP26 even lossless");
    } else if (pat == 2) {  // checker
      check(new26.center_rmse < cur26.center_rmse * 0.80, "checker: curve-follows must cut centre RMSE by at least 20%");
      check(new26.edge_rmse < cur26.edge_rmse * 0.70, "checker: curve-follows must cut edge RMSE by at least 30%");
      check(cur_loss.edge_rmse > new26.edge_rmse, "checker: QP-only cannot reach curve-follows at QP26 even lossless");
    } else {  // noise
      check(std::fabs(new26.center_rmse - cur26.center_rmse) / cur26.center_rmse < 0.06, "noise: same-QP centre RMSE stays close");
      check(std::fabs(new26.edge_rmse - cur26.edge_rmse) / cur26.edge_rmse < 0.06, "noise: same-QP edge RMSE stays close");
    }
    acc_cur.center_rmse += cur26.center_rmse; acc_cur.edge_rmse += cur26.edge_rmse;
    acc_new.center_rmse += new26.center_rmse; acc_new.edge_rmse += new26.edge_rmse;
    acc_cur_floor.center_rmse += cur_loss.center_rmse; acc_cur_floor.edge_rmse += cur_loss.edge_rmse;
    acc_new_floor.center_rmse += new_loss.center_rmse; acc_new_floor.edge_rmse += new_loss.edge_rmse;
    acc_cur_q14.center_rmse += cur14.center_rmse; acc_cur_q14.edge_rmse += cur14.edge_rmse;
    acc_new_q14.center_rmse += new14.center_rmse; acc_new_q14.edge_rmse += new14.edge_rmse;
  }
  for (result_t *r : {&acc_cur, &acc_new, &acc_cur_floor, &acc_new_floor, &acc_cur_q14, &acc_new_q14}) {
    r->center_rmse /= 4.0;
    r->edge_rmse /= 4.0;
  }
  printf("\n== mean RMSE over 4 patterns ==\n");
  printf("current QP26: center %.3f edge %.3f | curve-follows QP26: center %.3f edge %.3f\n",
         acc_cur.center_rmse, acc_cur.edge_rmse, acc_new.center_rmse, acc_new.edge_rmse);
  printf("current QP14: center %.3f edge %.3f | curve-follows lossless: center %.3f edge %.3f | current lossless: center %.3f edge %.3f\n",
         acc_cur_q14.center_rmse, acc_cur_q14.edge_rmse, acc_new_floor.center_rmse, acc_new_floor.edge_rmse,
         acc_cur_floor.center_rmse, acc_cur_floor.edge_rmse);
  check(acc_new.center_rmse < acc_cur.center_rmse, "mean centre RMSE must fall with curve-follows");
  check(acc_new.edge_rmse < acc_cur.edge_rmse, "mean edge RMSE must fall with curve-follows");

  if (g_fail == 0) {
    printf("\nRESULT PASS\n");
    return 0;
  }
  printf("\nRESULT FAIL: %d check(s)\n", g_fail);
  return 1;
}
