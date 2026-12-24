// 主機動作估計的離線基準：低對比紋理背景＋淡色細線，量向量正確率、斷裂比例與成本。
// 建置：export PATH=/c/msys64/ucrt64/bin:$PATH
//       g++ -O2 -std=c++17 Sunshine/tools/vr_mv_line_bench/bench.cpp -o bench.exe
#include "../../src/platform/linux/vr_mv_est_core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static constexpr int W = 2304, H = 2304;
static constexpr int L3W = W / 8, L3H = H / 8;
static constexpr int L4W = W / 16, L4H = H / 16;

struct rng_t {
  uint64_t s;
  explicit rng_t(uint64_t seed) : s(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
  uint64_t next() {
    uint64_t x = s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    s = x;
    return x * 2685821657736338717ULL;
  }
  double uni() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
  double gauss() {
    double u1 = uni(); if (u1 < 1e-12) u1 = 1e-12;
    double u2 = uni();
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
  }
};

struct scene_t {
  double bg_dx = 16.0, bg_dy = 16.0;
  double line_dx = 16.0, line_dy = 8.0;   // 畫面內容每格的像素位移
  double slope_deg = 0.0;
  double line_y0 = 900.0;
  double line_w = 1.5;
  double line_amp = 0.15;
  double bg_amp = 0.20;
  double bg_base = 0.45;
  int noise = 1;
  uint64_t seed = 12345;
  int kind = 0;  // 0=細線，1=文字，2=草地，3=柵欄
};

static float hash2(int x, int y) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + 1013904223u;
  h = (h ^ (h >> 13)) * 1274126177u;
  h ^= h >> 16;
  return ((h & 0xffffffu) / 8388607.5f) - 1.0f;
}

static double vnoise(double x, double y) {
  int ix = (int)std::floor(x), iy = (int)std::floor(y);
  double fx = x - ix, fy = y - iy;
  fx = fx * fx * (3.0 - 2.0 * fx);
  fy = fy * fy * (3.0 - 2.0 * fy);
  double a = hash2(ix, iy), b = hash2(ix + 1, iy), c = hash2(ix, iy + 1), d = hash2(ix + 1, iy + 1);
  return (a + (b - a) * fx) * (1.0 - fy) + (c + (d - c) * fx) * fy;
}

static double bg_tex(double u, double v) {
  double n1 = vnoise(u / 83.0, v / 79.0);
  double n2 = vnoise(u / 137.0 + 17.3, v / 151.0 - 9.1);
  double n3 = vnoise(u / 229.0 - 4.7, v / 211.0 + 23.9);
  return (0.38 * n1 + 0.36 * n2 + 0.30 * n3) / 0.30;
}

// 合成畫面：文字（5x7 筆畫字模，水平與垂直細筆畫密集）
static double text_tex(double u, double v) {
  const double cell_w = 26.0, cell_h = 32.0;
  double colf = std::floor(u / cell_w), rowf = std::floor(v / cell_h);
  double lx = u - colf * cell_w, ly = v - rowf * cell_h;
  if (lx < 1.0 || lx > 25.0 || ly < 3.0 || ly > 29.0) return -0.5;
  int gx = (int)std::floor((lx - 1.0) / 4.8);
  int gy = (int)std::floor((ly - 3.0) / 3.7142857);
  if (gx < 0 || gx >= 5 || gy < 0 || gy >= 7) return -0.5;
  double sx = (lx - 1.0) - gx * 4.8, sy = (ly - 3.0) - gy * 3.7142857;
  uint32_t h = (uint32_t)(int)rowf * 2654435761u ^ (uint32_t)(int)colf * 2246822519u ^ 0x9e3779b9u;
  h ^= h >> 15; h *= 0x85ebca6bu; h ^= h >> 13;
  bool hstroke = sy < 2.2 && (((h >> gy) & 1u) != 0u);
  bool vstroke = sx < 2.2 && (((h >> (7 + gx)) & 1u) != 0u);
  return (hstroke || vstroke) ? 1.0 : -0.5;
}

// 合成畫面：草地（細碎垂直葉片與高低頻紋理）
static double grass_tex(double u, double v) {
  double n1 = vnoise(u / 4.5, v / 27.0);
  double n2 = vnoise(u / 9.0 + 13.7, v / 71.0 - 4.2);
  double n3 = vnoise(u / 2.8 - 7.1, v / 9.0 + 31.0);
  double n4 = vnoise(u / 37.0 + 2.3, v / 19.0 - 8.8);
  double n5 = vnoise(u / 24.0 + 5.1, v / 2.6 - 1.7);
  return 0.40 * n1 + 0.30 * n2 + 0.20 * n3 + 0.25 * n4 + 0.45 * n5;
}

// 合成畫面：柵欄（密集水平橫桿與垂直木條）
static double fence_tex(double u, double v) {
  double ym = std::fmod(v + 9600.0, 24.0);
  double xm = std::fmod(u + 9600.0, 28.0);
  bool rail = ym < 9.0;
  bool picket = xm < 15.0;
  if (rail) return 0.9;
  if (picket) return 0.35;
  return -0.7;
}

static double kind_tex(int kind, double u, double v) {
  if (kind == 1) return text_tex(u, v);
  if (kind == 2) return grass_tex(u, v);
  if (kind == 3) return fence_tex(u, v);
  return bg_tex(u, v);
}

static void render(const scene_t &sc, double t, std::vector<unsigned char> &out) {
  out.resize((size_t)W * H);
  const double tau = 6.283185307179586;
  const double slope = std::tan(sc.slope_deg * tau / 360.0);
  const double inv_cos = 1.0 / std::sqrt(1.0 + slope * slope);
  const double ldx = sc.line_dx * t, ldy = sc.line_dy * t;
  const double bdx = sc.bg_dx * t, bdy = sc.bg_dy * t;
  rng_t rng(sc.seed ^ (t == 0.0 ? 0x11111111ULL : 0x77777777ULL));
  std::vector<float> n8((size_t)L3W * L3H, 0.0f), n16((size_t)L4W * L4H, 0.0f);
  double sp = 0.0, s8 = 0.0, s16 = 0.0;
  if (sc.noise == 1) { sp = 0.004; s8 = 0.003; s16 = 0.0015; }
  else if (sc.noise == 2) { sp = 0.008; s8 = 0.006; s16 = 0.003; }
  else if (sc.noise == 3) { sp = 0.012; s8 = 0.009; s16 = 0.005; }
  if (s8 > 0) for (auto &v : n8) v = (float)(rng.gauss() * s8);
  if (s16 > 0) for (auto &v : n16) v = (float)(rng.gauss() * s16);
  for (int y = 0; y < H; ++y) {
    double py = y + 0.5;
    for (int x = 0; x < W; ++x) {
      double px = x + 0.5;
      double u = px - bdx, v = py - bdy;
      double val;
      if (sc.kind == 0) {
        val = sc.bg_base + sc.bg_amp * bg_tex(u, v);
        double lx = px - ldx, ly = py - ldy;
        double yc = sc.line_y0 + slope * (lx - W * 0.5);
        double dist = std::fabs(ly - yc) * inv_cos;
        double cov = sc.line_w * 0.5 + 0.5 - dist;
        if (cov > 0) {
          if (cov > 1.0) cov = 1.0;
          val += sc.line_amp * cov;
        }
      } else {
        val = sc.bg_base + sc.bg_amp * kind_tex(sc.kind, u, v);
      }
      if (sp > 0) val += rng.gauss() * sp;
      val += n8[(size_t)(y / 8) * L3W + (x / 8)] + n16[(size_t)(y / 16) * L4W + (x / 16)];
      if (val < 0) val = 0; else if (val > 1) val = 1;
      out[(size_t)y * W + x] = (unsigned char)std::lround(val * 255.0);
    }
  }
}

struct frame_l3_t { std::vector<float> l3, l4; };

static void build_l3(const std::vector<unsigned char> &img, frame_l3_t &f) {
  f.l3.resize((size_t)L3W * L3H);
  f.l4.resize((size_t)L4W * L4H);
  for (int y = 0; y < L3H; ++y)
    for (int x = 0; x < L3W; ++x)
      f.l3[(size_t)y * L3W + x] = viple_mv_luma8(img.data(), W, x, y, 1);
  for (int y = 0; y < L4H; ++y)
    for (int x = 0; x < L4W; ++x)
      f.l4[(size_t)y * L4W + x] = viple_mv_down2(f.l3.data(), L3W, x, y);
}

enum vmode_t { BASE = 0, A_NOISE = 1, B_QUARTER = 2, C_GRAD = 3 };

struct ctx_t {
  const frame_l3_t *prev, *cur;
  viple_mv_params_t p;
  long long cost_calls = 0;
  // 可調門檻與係數
  float early_l3 = 0.125f;
  float accept_slope = 0.40f;
  float accept_off = 0.08f;
  float accept_floor = 0.08f;
  float early_l4 = 0.125f;
  float accept_slope_l4 = 0.40f;
  float accept_off_l4 = 0.08f;
  float accept_floor_l4 = 0.08f;
  bool count_only = false;
  float pad_noise_k = 2.0f;
};

static inline float cost3(ctx_t &c, const float *prev, int w, int h, const float patch[9], int x, int y, float ox, float oy) {
  ++c.cost_calls;
  return viple_mv_cost(prev, w, h, patch, x, y, ox, oy);
}
static inline void try_shift(ctx_t &c, const float *prev, int w, int h, const float patch[9], int x, int y, float gx, float gy, float dx, float dy, viple_mv_flow_t &f) {
  float v = cost3(c, prev, w, h, patch, x, y, gx + dx, gy + dy) + 0.0038f * viple_mv_len(dx, dy);
  if (v < f.best) { f.best = v; f.x = dx; f.y = dy; }
}
static void accept_shift(ctx_t &c, const float *prev, int w, int h, const float patch[9], int x, int y, float gx, float gy, viple_mv_flow_t &f, float hstep) {
  if (!(f.c_zero - f.best > viple_mv_max(c.accept_slope * f.c_zero + c.accept_off, c.accept_floor))) {
    f.x = f.y = 0.f;
    f.best = f.c_zero;
    return;
  }
  const float bx = gx + f.x, by = gy + f.y;
  // 兩側取樣距 hstep 的拋物線細化，修正量夾在 ±hstep/2
  const float cxm = cost3(c, prev, w, h, patch, x, y, bx - hstep, by);
  const float cxp = cost3(c, prev, w, h, patch, x, y, bx + hstep, by);
  const float cym = cost3(c, prev, w, h, patch, x, y, bx, by - hstep);
  const float cyp = cost3(c, prev, w, h, patch, x, y, bx, by + hstep);
  const float bc = cost3(c, prev, w, h, patch, x, y, bx, by);
  const float denx = cxm - 2.f * bc + cxp;
  const float deny = cym - 2.f * bc + cyp;
  if (denx > 1e-5f) f.x += viple_mv_clamp(0.5f * (cxm - cxp) / denx, -0.5f, 0.5f) * hstep;
  if (deny > 1e-5f) f.y += viple_mv_clamp(0.5f * (cym - cyp) / deny, -0.5f, 0.5f) * hstep;
}

static void refine_base_custom(ctx_t &c, const float *prev, int w, int h, const float *cur, const viple_mv_flow_t *flow4, int x, int y, viple_mv_flow_t &f) {
  float patch[9];
  viple_mv_patch(cur, w, h, x, y, patch);
  float gx, gy;
  viple_mv_head_rot(c.p, w, h, x, y, gx, gy);
  f.c_zero = f.best = cost3(c, prev, w, h, patch, x, y, gx, gy);
  if (!(f.c_zero > c.early_l3) || viple_mv_ref_outside(w, h, x, y, gx, gy)) return;
  if (gx * gx + gy * gy > 1.f) {
    const float still = cost3(c, prev, w, h, patch, x, y, 0.f, 0.f);
    if (still < 0.025f && still * 2.f < f.c_zero) return;
  }
  const float px = viple_mv_clamp(((float) x + 0.5f) * 0.5f - 0.5f, 0.f, (float) (c.p.l4_w - 1));
  const float py = viple_mv_clamp(((float) y + 0.5f) * 0.5f - 0.5f, 0.f, (float) (c.p.l4_h - 1));
  const int x0 = (int) px, y0 = (int) py;
  const int x1 = x0 + 1 < c.p.l4_w ? x0 + 1 : x0;
  const int y1 = y0 + 1 < c.p.l4_h ? y0 + 1 : y0;
  const float fx = px - x0, fy = py - y0;
  const float w00 = (1.f - fx) * (1.f - fy), w10 = fx * (1.f - fy), w01 = (1.f - fx) * fy, w11 = fx * fy;
  const viple_mv_flow_t *r0 = flow4 + y0 * c.p.l4_w;
  const viple_mv_flow_t *r1 = flow4 + y1 * c.p.l4_w;
  const float ix = 2.f * (r0[x0].x * w00 + r0[x1].x * w10 + r1[x0].x * w01 + r1[x1].x * w11);
  const float iy = 2.f * (r0[x0].y * w00 + r0[x1].y * w10 + r1[x0].y * w01 + r1[x1].y * w11);
  const int rad = ix * ix + iy * iy > 0.01f ? 2 : 3;
  for (int dy = -rad; dy <= rad; ++dy)
    for (int dx = -rad; dx <= rad; ++dx)
      try_shift(c, prev, w, h, patch, x, y, gx, gy, ix + (float) dx, iy + (float) dy, f);
  accept_shift(c, prev, w, h, patch, x, y, gx, gy, f, 1.f);
}

// 自訂 search4（和現行基線相同，另可換 L4 門檻）
static viple_mv_flow_t search4_custom(ctx_t &c, int x, int y) {
  viple_mv_flow_t f {0.f, 0.f, 0.f, 0.f};
  if (!c.p.have_prev) return f;
  const int w = c.p.l4_w, h = c.p.l4_h;
  float patch[9];
  viple_mv_patch(c.cur->l4.data(), w, h, x, y, patch);
  float gx, gy;
  viple_mv_head_rot(c.p, w, h, x, y, gx, gy);
  f.c_zero = f.best = cost3(c, c.prev->l4.data(), w, h, patch, x, y, gx, gy);
  if (!(f.c_zero > c.early_l4) || viple_mv_ref_outside(w, h, x, y, gx, gy)) return f;
  if (gx * gx + gy * gy > 0.25f) {
    const float still = cost3(c, c.prev->l4.data(), w, h, patch, x, y, 0.f, 0.f);
    if (still < 0.025f && still * 2.f < f.c_zero) return f;
  }
  for (int dy = -6; dy <= 6; dy += 2)
    for (int dx = -6; dx <= 6; dx += 2)
      if (dx != 0 || dy != 0) try_shift(c, c.prev->l4.data(), w, h, patch, x, y, gx, gy, (float) dx, (float) dy, f);
  const float bx = f.x, by = f.y;
  for (int dy = -1; dy <= 1; ++dy)
    for (int dx = -1; dx <= 1; ++dx)
      try_shift(c, c.prev->l4.data(), w, h, patch, x, y, gx, gy, bx + (float) dx, by + (float) dy, f);
  for (int dy = -3; dy <= 3; ++dy)
    for (int dx = -3; dx <= 3; ++dx)
      if (dx != 0 || dy != 0) try_shift(c, c.prev->l4.data(), w, h, patch, x, y, gx, gy, (float) dx, (float) dy, f);
  float save = c.accept_slope, off = c.accept_off, flr = c.accept_floor;
  c.accept_slope = c.accept_slope_l4; c.accept_off = c.accept_off_l4; c.accept_floor = c.accept_floor_l4;
  accept_shift(c, c.prev->l4.data(), w, h, patch, x, y, gx, gy, f, 1.f);
  c.accept_slope = save; c.accept_off = off; c.accept_floor = flr;
  return f;
}

static inline float hp_at(const std::vector<float> &l3, int x, int y) {
  x = viple_mv_clampi(x, 0, L3W - 1); y = viple_mv_clampi(y, 0, L3H - 1);
  float u = l3[(size_t)viple_mv_clampi(y - 1, 0, L3H - 1) * L3W + x];
  float d = l3[(size_t)viple_mv_clampi(y + 1, 0, L3H - 1) * L3W + x];
  float l = l3[(size_t)y * L3W + viple_mv_clampi(x - 1, 0, L3W - 1)];
  float r = l3[(size_t)y * L3W + viple_mv_clampi(x + 1, 0, L3W - 1)];
  return l3[(size_t)y * L3W + x] - 0.25f * (u + d + l + r);
}

static float local_noise_clean(const std::vector<float> &l3, int x, int y) {
  // 上下各 2 格的 |高通|（高通半徑 1 格，碰不到只有 1 格高的細線）
  float sum = 0.f;
  for (int dx = -2; dx <= 2; dx += 2) {
    sum += std::fabs(hp_at(l3, x + dx, y - 2));
    sum += std::fabs(hp_at(l3, x + dx, y + 2));
  }
  return sum * (1.f / 6.f);
}

static float median8_abs_hp(const std::vector<float> &l3, int x, int y) {
  float v[8]; int n = 0;
  for (int dy = -1; dy <= 1; ++dy)
    for (int dx = -1; dx <= 1; ++dx)
      if (dx || dy) v[n++] = std::fabs(hp_at(l3, x + dx, y + dy));
  std::sort(v, v + n);
  return 0.5f * (v[3] + v[4]);
}

static float ridge3(const std::vector<float> &l3, int x, int y) {
  float s = 0.f;
  for (int i = -2; i <= 2; ++i) {
    int xx = viple_mv_clampi(x + i, 0, L3W - 1);
    int ym = viple_mv_clampi(y - 1, 0, L3H - 1);
    int yp = viple_mv_clampi(y + 1, 0, L3H - 1);
    s += l3[(size_t)y * L3W + xx] - 0.5f * (l3[(size_t)ym * L3W + xx] + l3[(size_t)yp * L3W + xx]);
  }
  return s / 5.f;
}

static bool is_line_candidate(const std::vector<float> &l3, int x, int y, float *normal_x, float *normal_y, float ridge_th, float noise_k) {
  float r = ridge3(l3, x, y);
  if (!(r > ridge_th)) return false;
  float ln = local_noise_clean(l3, x, y);
  if (ln > 0.02f) return false;  // dense texture noise cap, matches the host estimator
  if (r < noise_k * ln) return false;
  if (normal_x && normal_y) {
    // 局部梯度結構張量（5x5）的最大梯度方向＝細線法向量
    float sxx = 0.f, syy = 0.f, sxy = 0.f;
    auto at = [&](int xx, int yy) { return l3[(size_t)viple_mv_clampi(yy, 0, L3H - 1) * L3W + viple_mv_clampi(xx, 0, L3W - 1)]; };
    for (int j = -2; j <= 2; ++j) {
      for (int i = -2; i <= 2; ++i) {
        float gx = 0.5f * (at(x + i + 1, y + j) - at(x + i - 1, y + j));
        float gy = 0.5f * (at(x + i, y + j + 1) - at(x + i, y + j - 1));
        sxx += gx * gx;
        syy += gy * gy;
        sxy += gx * gy;
      }
    }
    float tr = sxx + syy, dif = sxx - syy;
    float disc = std::sqrt(dif * dif + 4.f * sxy * sxy);
    float l1 = 0.5f * (tr + disc);
    float nx = sxy, ny = l1 - sxx;
    if (nx * nx + ny * ny < 1e-12f) { nx = 0.f; ny = 1.f; }
    float nl = std::sqrt(nx * nx + ny * ny);
    nx /= nl; ny /= nl;
    if (ny < 0) { nx = -nx; ny = -ny; }
    *normal_x = nx; *normal_y = ny;
  }
  return true;
}

struct run_out_t {
  std::vector<viple_mv_flow_t> flow4, flow3;
  std::vector<viple_mv_cell_t> cells;
  double ms = 0;
  long long cost_calls = 0;
  double cand_frac = 0;
};

// 模式 C：只沿法向量搜尋
static viple_mv_flow_t refine_normal(ctx_t &c, const float *prev, const float *cur, const viple_mv_flow_t *flow4,
                                     int x, int y, float nx, float ny) {
  viple_mv_flow_t f {0.f, 0.f, 0.f, 0.f};
  if (!c.p.have_prev) return f;
  const int w = c.p.l3_w, h = c.p.l3_h;
  float patch[9];
  viple_mv_patch(cur, w, h, x, y, patch);
  float gx, gy;
  viple_mv_head_rot(c.p, w, h, x, y, gx, gy);
  f.c_zero = f.best = cost3(c, prev, w, h, patch, x, y, gx, gy);
  if (!(f.c_zero > c.early_l3) || viple_mv_ref_outside(w, h, x, y, gx, gy)) return f;
  if (gx * gx + gy * gy > 1.f) {
    const float still = cost3(c, prev, w, h, patch, x, y, 0.f, 0.f);
    if (still < 0.025f && still * 2.f < f.c_zero) return f;
  }
  // 沿線分量先用 L4 粗層結果
  const float px = viple_mv_clamp(((float) x + 0.5f) * 0.5f - 0.5f, 0.f, (float) (c.p.l4_w - 1));
  const float py = viple_mv_clamp(((float) y + 0.5f) * 0.5f - 0.5f, 0.f, (float) (c.p.l4_h - 1));
  int x0 = (int) px, y0 = (int) py;
  int x1 = x0 + 1 < c.p.l4_w ? x0 + 1 : x0, y1 = y0 + 1 < c.p.l4_h ? y0 + 1 : y0;
  float fx = px - x0, fy = py - y0;
  float w00 = (1.f - fx) * (1.f - fy), w10 = fx * (1.f - fy), w01 = (1.f - fx) * fy, w11 = fx * fy;
  const viple_mv_flow_t *r0 = flow4 + y0 * c.p.l4_w, *r1 = flow4 + y1 * c.p.l4_w;
  float ix = 2.f * (r0[x0].x * w00 + r0[x1].x * w10 + r1[x0].x * w01 + r1[x1].x * w11);
  float iy = 2.f * (r0[x0].y * w00 + r0[x1].y * w10 + r1[x0].y * w01 + r1[x1].y * w11);
  float tx = -ny, ty = nx;
  float tang = ix * tx + iy * ty;
  // 沿法向量 t（L3 格），範圍 ±3、步長 0.25
  float best_t = 0.f;
  for (int i = -12; i <= 12; ++i) {
    float t = 0.25f * (float) i;
    if (i == 0) continue;
    float dx = tang * tx + t * nx, dy = tang * ty + t * ny;
    float v = cost3(c, prev, w, h, patch, x, y, gx + dx, gy + dy) + 0.0038f * viple_mv_len(dx, dy);
    if (v < f.best) { f.best = v; best_t = t; }
  }
  if (!(f.c_zero - f.best > viple_mv_max(c.accept_slope * f.c_zero + c.accept_off, 0.08f))) {
    f.x = f.y = 0.f; f.best = f.c_zero; return f;
  }
  // 沿法向量做次像素細化，取樣距 0.25 格
  const float hstep = 0.25f;
  float cm = cost3(c, prev, w, h, patch, x, y, gx + tang * tx + (best_t - hstep) * nx, gy + tang * ty + (best_t - hstep) * ny);
  float cp = cost3(c, prev, w, h, patch, x, y, gx + tang * tx + (best_t + hstep) * nx, gy + tang * ty + (best_t + hstep) * ny);
  float bc = cost3(c, prev, w, h, patch, x, y, gx + tang * tx + best_t * nx, gy + tang * ty + best_t * ny);
  float den = cm - 2.f * bc + cp;
  float dt = 0.f;
  if (den > 1e-5f) dt = viple_mv_clamp(0.5f * (cm - cp) / den, -0.5f, 0.5f) * hstep;
  float tf = best_t + dt;
  f.x = tf * nx; f.y = tf * ny;
  return f;
}

static run_out_t run_est(vmode_t mode, const frame_l3_t &prev, const frame_l3_t &cur, float ridge_th = 0.008f, float noise_ref = 0.015f, float noise_k = 2.0f) {
  run_out_t o;
  ctx_t c;
  c.prev = &prev; c.cur = &cur;
  c.pad_noise_k = noise_k;
  c.p = viple_mv_params_t {L3W, L3H, L4W, L4H, L3W, L3H, 1, 1, 0.5f, 0.5f, 2.4f, 2.4f, 0.f, 0.f, 0.f};
  auto t0 = std::chrono::steady_clock::now();
  o.flow4.resize((size_t)L4W * L4H);
  for (int y = 0; y < L4H; ++y)
    for (int x = 0; x < L4W; ++x)
      o.flow4[(size_t)y * L4W + x] = search4_custom(c, x, y);
  o.flow3.resize((size_t)L3W * L3H);
  std::vector<uint8_t> cand((size_t)L3W * L3H, 0);
  std::vector<float> cand_nx((size_t)L3W * L3H, 0.f), cand_ny((size_t)L3W * L3H, 1.f);
  long long cand_n = 0;
  for (int y = 0; y < L3H; ++y) {
    for (int x = 0; x < L3W; ++x) {
      size_t idx = (size_t)y * L3W + x;
      viple_mv_flow_t f {0.f, 0.f, 0.f, 0.f};
      if (mode == B_QUARTER || mode == C_GRAD) {
        float nx = 0.f, ny = 1.f;
        if (is_line_candidate(cur.l3, x, y, &nx, &ny, ridge_th, c.pad_noise_k)) {
          cand[idx] = 1; cand_nx[idx] = nx; cand_ny[idx] = ny; ++cand_n;
        }
      }
      if (mode == B_QUARTER && cand[idx]) {
        viple_mv_flow_t fb {0.f, 0.f, 0.f, 0.f};
        refine_base_custom(c, prev.l3.data(), L3W, L3H, cur.l3.data(), o.flow4.data(), x, y, fb);
        // 模式 B：先 0.5 格掃 ±2 格，再在最佳點附近 ±0.25 格微調
        float patch[9];
        viple_mv_patch(cur.l3.data(), L3W, L3H, x, y, patch);
        float gx = 0.f, gy = 0.f; // 這個場景沒有轉頭
        f.c_zero = f.best = cost3(c, prev.l3.data(), L3W, L3H, patch, x, y, gx, gy);
        if (f.c_zero > c.early_l3 && !viple_mv_ref_outside(L3W, L3H, x, y, gx, gy)) {
          // 起點同基線，取 L4 位移場的雙線性 × 2
          const float px = viple_mv_clamp(((float) x + 0.5f) * 0.5f - 0.5f, 0.f, (float) (L4W - 1));
          const float py = viple_mv_clamp(((float) y + 0.5f) * 0.5f - 0.5f, 0.f, (float) (L4H - 1));
          int x0 = (int) px, y0 = (int) py;
          int x1 = x0 + 1 < L4W ? x0 + 1 : x0, y1 = y0 + 1 < L4H ? y0 + 1 : y0;
          float fx = px - x0, fy = py - y0;
          float w00 = (1.f - fx) * (1.f - fy), w10 = fx * (1.f - fy), w01 = (1.f - fx) * fy, w11 = fx * fy;
          const viple_mv_flow_t *r0 = o.flow4.data() + y0 * L4W, *r1 = o.flow4.data() + y1 * L4W;
          float ix = 2.f * (r0[x0].x * w00 + r0[x1].x * w10 + r1[x0].x * w01 + r1[x1].x * w11);
          float iy = 2.f * (r0[x0].y * w00 + r0[x1].y * w10 + r1[x0].y * w01 + r1[x1].y * w11);
          // 第一段：0.5 格網格 ±2 格
          float bsx = 0.f, bsy = 0.f;
          bool any = false;
          for (int j = -4; j <= 4; ++j)
            for (int i = -4; i <= 4; ++i) {
              float dx = ix + 0.5f * i, dy = iy + 0.5f * j;
              float v = cost3(c, prev.l3.data(), L3W, L3H, patch, x, y, gx + dx, gy + dy) + 0.0038f * viple_mv_len(dx, dy);
              if (v < f.best) { f.best = v; bsx = dx; bsy = dy; any = true; }
            }
          if (any) {
            float bs2x = bsx, bs2y = bsy; float best2 = f.best;
            for (int j = -1; j <= 1; ++j)
              for (int i = -1; i <= 1; ++i) {
                if (!i && !j) continue;
                float dx = bsx + 0.25f * i, dy = bsy + 0.25f * j;
                float v = cost3(c, prev.l3.data(), L3W, L3H, patch, x, y, gx + dx, gy + dy) + 0.0038f * viple_mv_len(dx, dy);
                if (v < best2) { best2 = v; bs2x = dx; bs2y = dy; }
              }
            f.best = best2; f.x = bs2x; f.y = bs2y;
          }
          accept_shift(c, prev.l3.data(), L3W, L3H, patch, x, y, gx, gy, f, 0.25f);
        }
        if (fb.best <= f.best + 1e-6f) f = fb;
      } else if (mode == C_GRAD && cand[idx]) {
        f = refine_normal(c, prev.l3.data(), cur.l3.data(), o.flow4.data(), x, y, cand_nx[idx], cand_ny[idx]);
      } else if (mode == A_NOISE) {
        // 模式 A：依局部雜訊調整對比門檻（低雜訊區降低門檻與早退值）
        float noise = local_noise_clean(cur.l3, x, y);
        float scale = viple_mv_clamp(noise / noise_ref, 0.25f, 2.0f);
        c.early_l3 = 0.125f * scale;
        c.accept_off = 0.08f * scale;
        c.accept_floor = 0.08f * scale;
        refine_base_custom(c, prev.l3.data(), L3W, L3H, cur.l3.data(), o.flow4.data(), x, y, f);
        c.early_l3 = 0.125f; c.accept_off = 0.08f; c.accept_floor = 0.08f;
      } else {
        refine_base_custom(c, prev.l3.data(), L3W, L3H, cur.l3.data(), o.flow4.data(), x, y, f);
      }
      o.flow3[idx] = f;
    }
  }
  if (mode == C_GRAD) {
    // 模式 C：沿線分量改取非候選鄰格的平均投影
    std::vector<viple_mv_flow_t> fill = o.flow3;
    for (int y = 0; y < L3H; ++y)
      for (int x = 0; x < L3W; ++x) {
        size_t idx = (size_t)y * L3W + x;
        if (!cand[idx]) continue;
        if (o.flow3[idx].x == 0.f && o.flow3[idx].y == 0.f) continue;
        float nx = cand_nx[idx], ny = cand_ny[idx];
        float tx = -ny, ty = nx; // 切線方向
        float num = 0.f, den = 0.f;
        for (int dy = -1; dy <= 1; ++dy)
          for (int dx = -1; dx <= 1; ++dx) {
            if (!dx && !dy) continue;
            int xx = x + dx, yy = y + dy;
            if (xx < 0 || xx >= L3W || yy < 0 || yy >= L3H) continue;
            size_t ni = (size_t)yy * L3W + xx;
            if (cand[ni]) continue;
            float wgt = (dx == 0 || dy == 0) ? 1.f : 0.7071f;
            num += wgt * (o.flow3[ni].x * tx + o.flow3[ni].y * ty);
            den += wgt;
          }
        if (den > 0.f) {
          float tang = num / den;
          fill[idx].x += tang * tx;
          fill[idx].y += tang * ty;
        }
      }
    o.flow3.swap(fill);
  }
  o.cells.resize((size_t)L3W * L3H);
  for (int y = 0; y < L3H; ++y)
    for (int x = 0; x < L3W; ++x)
      o.cells[(size_t)y * L3W + x] = viple_mv_pack3(c.p, o.flow3.data(), x, y);
  auto t1 = std::chrono::steady_clock::now();
  o.ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  o.cost_calls = c.cost_calls;
  o.cand_frac = (double)cand_n / (double)((size_t)L3W * L3H);
  return o;
}

struct metrics_t {
  double line_correct=0, line_norm_ok=0, line_zero=0, line_bgpull=0, line_break=0;
  double bg_correct=0, bg_nonzero=0, bg_bad=0;
  int line_n=0, bg_n=0;
};

static metrics_t eval(const scene_t &sc, const run_out_t &o) {
  metrics_t m;
  double slope = std::tan(sc.slope_deg * 3.141592653589793 / 180.0);
  double inv_cos = 1.0 / std::sqrt(1.0 + slope * slope);
  double tvx = -sc.line_dx / 8.0, tvy = -sc.line_dy / 8.0;
  double bvx = -sc.bg_dx / 8.0, bvy = -sc.bg_dy / 8.0;
  double nx = -slope * inv_cos, ny = inv_cos;
  for (int y = 8; y < L3H - 8; ++y) {
    for (int x = 8; x < L3W - 8; ++x) {
      double px = (x + 0.5) * 8.0;
      const auto &cl = o.cells[(size_t)y * L3W + x];
      double vx = (double)cl.qx * 2.0 * L3W / 4096.0;
      double vy = (double)cl.qy * L3H / 4096.0;
      if (sc.kind != 0) {
        ++m.bg_n;
        double ex = vx - bvx, ey = vy - bvy;
        if (ex*ex + ey*ey <= 0.75*0.75) ++m.bg_correct;
        else ++m.bg_bad;
        if (cl.qx != 0 || cl.qy != 0) ++m.bg_nonzero;
        continue;
      }
      double yline = sc.line_y0 + slope * (px - sc.line_dx - W * 0.5) + sc.line_dy;
      int lrow = (int)std::floor(yline / 8.0);
      if (y == lrow) {
        ++m.line_n;
        double ex = vx - tvx, ey = vy - tvy;
        double e2 = ex*ex + ey*ey;
        if (e2 <= 0.75*0.75) ++m.line_correct;
        if (std::fabs(ex*nx + ey*ny) <= 0.5) ++m.line_norm_ok;
        else ++m.line_break;
        if (cl.qx == 0 && cl.qy == 0) ++m.line_zero;
        double dbg = (vx-bvx)*(vx-bvx) + (vy-bvy)*(vy-bvy);
        if (e2 > 0.75*0.75 && dbg < e2) ++m.line_bgpull;
      } else if (std::abs(y - lrow) > 1) {
        ++m.bg_n;
        double ex = vx - bvx, ey = vy - bvy;
        if (ex*ex + ey*ey <= 0.75*0.75) ++m.bg_correct;
        else ++m.bg_bad;
        if (cl.qx != 0 || cl.qy != 0) ++m.bg_nonzero;
      }
    }
  }
  return m;
}

int main(int argc, char **argv) {
  scene_t sc;
  if (argc > 1) sc.slope_deg = std::atof(argv[1]);
  if (argc > 2) sc.noise = std::atoi(argv[2]);
  if (argc > 3) sc.line_amp = std::atof(argv[3]);
  if (argc > 4) sc.bg_amp = std::atof(argv[4]);
  if (argc > 5) sc.bg_dx = std::atof(argv[5]);
  if (argc > 6) sc.bg_dy = std::atof(argv[6]);
  if (argc > 7) sc.line_dx = std::atof(argv[7]);
  if (argc > 8) sc.line_dy = std::atof(argv[8]);
  int runs = argc > 9 ? std::atoi(argv[9]) : 1;
  float ridge_th = argc > 10 ? (float)std::atof(argv[10]) : 0.008f;
  float noise_ref = argc > 11 ? (float)std::atof(argv[11]) : 0.015f;
  float noise_k = argc > 12 ? (float)std::atof(argv[12]) : 2.0f;
  if (argc > 13) {
    std::string kind = argv[13];
    if (kind == "text") sc.kind = 1;
    else if (kind == "grass") sc.kind = 2;
    else if (kind == "fence") sc.kind = 3;
  }
  std::vector<unsigned char> ip, ic;
  render(sc, 0.0, ip); render(sc, 1.0, ic);
  frame_l3_t prev, cur; build_l3(ip, prev); build_l3(ic, cur);
  // 核對工具裡的 B_quarter 和正式估計核心（vr_mv_est_core.h）逐格輸出相同
  {
    viple_mv_params_t p {L3W, L3H, L4W, L4H, L3W, L3H, 1, 1, 0.5f, 0.5f, 2.4f, 2.4f, 0.f, 0.f, 0.f};
    std::vector<viple_mv_flow_t> f4((size_t)L4W * L4H), f3((size_t)L3W * L3H);
    for (int y = 0; y < L4H; ++y) for (int x = 0; x < L4W; ++x) f4[(size_t)y * L4W + x] = viple_mv_search4(p, cur.l4.data(), prev.l4.data(), x, y);
    for (int y = 0; y < L3H; ++y) for (int x = 0; x < L3W; ++x) f3[(size_t)y * L3W + x] = viple_mv_refine3(p, cur.l3.data(), prev.l3.data(), f4.data(), x, y);
    auto ref = run_est(B_QUARTER, prev, cur, 0.008f, 0.015f, 2.0f);
    int mismatch = 0;
    for (int y = 0; y < L3H; ++y) for (int x = 0; x < L3W; ++x) {
      auto a = viple_mv_pack3(p, f3.data(), x, y), b = ref.cells[(size_t)y * L3W + x];
      if (a.qx != b.qx || a.qy != b.qy || a.resid_q8 != b.resid_q8) ++mismatch;
    }
    if (mismatch) std::fprintf(stderr, "警告：正式核心與工具 B_quarter 有 %d 格不同\n", mismatch);
  }
  const char *names[4] = {"base", "A_noise", "B_quarter", "C_grad"};
  static const char *kind_names[4] = {"line", "text", "grass", "fence"};
  if (sc.kind == 0) {
    std::printf("scene slope=%.1f noise=%d line_amp=%.3f bg_amp=%.3f bg=(%.0f,%.0f) line=(%.0f,%.0f)\n",
      sc.slope_deg, sc.noise, sc.line_amp, sc.bg_amp, sc.bg_dx, sc.bg_dy, sc.line_dx, sc.line_dy);
  } else {
    std::printf("scene=%s slope=%.1f noise=%d line_amp=%.3f bg_amp=%.3f bg=(%.0f,%.0f) line=(%.0f,%.0f)\n",
      kind_names[sc.kind < 0 || sc.kind > 3 ? 0 : sc.kind],
      sc.slope_deg, sc.noise, sc.line_amp, sc.bg_amp, sc.bg_dx, sc.bg_dy, sc.line_dx, sc.line_dy);
  }
  std::printf("%-10s %7s %6s %6s %6s %6s %6s %6s %6s %7s %9s\n",
    "variant", "lineOK%", "lineBr%", "lineZ%", "lineBG%", "bgOK%", "bgBad%", "bgNZ%", "msCPU", "costCalls", "cand%");
  for (int md = 0; md < 4; ++md) {
    run_est((vmode_t)md, prev, cur, ridge_th, noise_ref, noise_k); // 暖機
    double ms = 0; long long calls = 0; double cand = 0; metrics_t m;
    for (int r = 0; r < runs; ++r) {
      auto o = run_est((vmode_t)md, prev, cur, ridge_th, noise_ref, noise_k);
      ms += o.ms; calls += o.cost_calls; cand = o.cand_frac; m = eval(sc, o);
    }
    ms /= runs; calls /= runs;
    std::printf("%-10s %7.1f %6.1f %6.1f %6.1f %6.1f %6.1f %6.1f %7.1f %9lld %8.2f%%\n",
      names[md], 100.0*m.line_correct/m.line_n, 100.0*m.line_break/m.line_n, 100.0*m.line_zero/m.line_n,
      100.0*m.line_bgpull/m.line_n, 100.0*m.bg_correct/m.bg_n, 100.0*m.bg_bad/m.bg_n, 100.0*m.bg_nonzero/m.bg_n,
      ms, calls, 100.0*cand);
  }
  return 0;
}
