/**
 * @file src/platform/linux/vr_mv_est_core.h
 * @brief §VR-DUAL-MV（HS4）：雙顯卡的主機協力向量——「一隻眼」的區塊比對，每個函式算一格。
 *
 * vr_bgra_to_nv12.cu（clang -x cuda，device 端）與 tests/unit/test_vr_mv_dual.cpp（一般 C++，CPU 端）共用同一份，
 * 單元測試驗的就是 PTX 裡算的那一份。-nocudainc 建 PTX，所以 device 端不可 include 任何標頭。
 *
 * 演算法與門檻照 SteamVR 那條路的 vr_mv_cs.hlsl（D3D11），差別只有：
 * - 輸入是剛轉好的 NV12 Y（BT.709；limited 先換回 0..1），不是擷取的 RGB。
 * - 座標是這一隻眼自己的像素；輸出換成整張左右並排影像的 UV（x 要再乘 0.5），所以合併時只要把兩眼的格子左右排好。
 * - 來源沒有注視點變形（分塊只讀上半的全視野），斜率固定是 1。
 * - 1/8 亮度直接取 8×8 平均（那邊是 1/4 再 2×2，結果相同）。
 */
#pragma once

#if defined(__CUDA__)
  // always_inline：留著函式呼叫的話 9 點樣本會落到 local memory，慢很多
  #define VIPLE_MV_FN __attribute__((device, always_inline)) static inline
  #define VIPLE_MV_UNROLL _Pragma("clang loop unroll(full)")
#else
  #include <math.h>
  #define VIPLE_MV_FN static inline
  #define VIPLE_MV_UNROLL
#endif

/// 兩端共用的參數（全部 4 bytes，cuLaunchKernel 以值傳遞）
struct viple_mv_params_t {
  int l3_w, l3_h;  ///< 1/8 亮度（這一隻眼）
  int l4_w, l4_h;  ///< 1/16 亮度
  int out_w, out_h;  ///< 輸出格數（＝l3 或 l4）
  int full_range;  ///< NV12 Y 是 0..255（1）或 16..235（0）
  int have_prev;  ///< 0＝沒有上一張可比，輸出全 0
  float cx, cy;  ///< 正前方在這隻眼影像裡的位置（0..1）
  float tan_w, tan_h;  ///< 這隻眼左右、上下視野的 tan 總和
  float wx, wy, wz;  ///< 2·(q_prev⁻¹·q_cur).xyz
  float mx, my, mz;  ///< §VR-MV-PARALLAX：這隻眼從上一張到這一張移動了多少（公尺，上一張的頭部座標）；全 0＝不知道或沒動
};

struct viple_mv_flow_t {
  float x, y;  ///< 已扣頭部轉動的位移（這一層的像素，上一張 − 這一張）
  float c_zero;  ///< 只扣頭部轉動時的差（9 點絕對差總和）
  float best;
};

/// 一格的輸出：8 bytes
struct viple_mv_cell_t {
  short qx, qy;  ///< 並排 UV × 4096
  unsigned short resid_q8;  ///< 殘差 0..1 × 256
  unsigned short speed_q8;  ///< 位移長度（1/16 像素）× 256，上限 32
};

// host 與 PTX 兩邊的配置要一樣（參數以值傳進 kernel、結果整塊複製回來）
static_assert(sizeof(viple_mv_params_t) == 72 && sizeof(viple_mv_flow_t) == 16 && sizeof(viple_mv_cell_t) == 8, "host and device layouts must match");

VIPLE_MV_FN float viple_mv_min(float a, float b) {
  return a < b ? a : b;
}

VIPLE_MV_FN float viple_mv_max(float a, float b) {
  return a > b ? a : b;
}

VIPLE_MV_FN float viple_mv_clamp(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

VIPLE_MV_FN int viple_mv_clampi(int v, int lo, int hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

VIPLE_MV_FN float viple_mv_abs(float v) {
  return v < 0.f ? -v : v;
}

VIPLE_MV_FN float viple_mv_sqrt(float v) {
#if defined(__CUDA__)
  return __nvvm_sqrt_rn_f(v);
#else
  return sqrtf(v);
#endif
}

VIPLE_MV_FN float viple_mv_len(float x, float y) {
  return viple_mv_sqrt(x * x + y * y);
}

/// 四捨五入到偶數（同 GLSL 的 roundEven、HLSL 的 round）。|v| 要在 int 範圍內
VIPLE_MV_FN int viple_mv_round(float v) {
  int i = (int) v;
  if ((float) i > v) {
    --i;  // floor
  }
  const float frac = v - (float) i;
  if (frac > 0.5f || (frac == 0.5f && (i & 1) != 0)) {
    ++i;
  }
  return i;
}

/// 1/8 亮度：NV12 Y 的 8×8 平均，換成 0..1。x、y 是 l3 的格；來源一定有 8·l3_w × 8·l3_h（見 vr_mv_dual.h 的 eye_grid）
VIPLE_MV_FN float viple_mv_luma8(const unsigned char *y_plane, int pitch, int x, int y, int full_range) {
  int sum = 0;
  for (int j = 0; j < 8; ++j) {
    const unsigned char *row = y_plane + (unsigned long long) (y * 8 + j) * (unsigned long long) pitch + x * 8;
    for (int i = 0; i < 8; ++i) {
      sum += (int) row[i];
    }
  }
  const float mean = (float) sum * (1.f / 64.f);
  const float v = full_range ? mean * (1.f / 255.f) : (mean - 16.f) * (1.f / 219.f);
  return viple_mv_clamp(v, 0.f, 1.f);
}

VIPLE_MV_FN float viple_mv_down2(const float *l3, int l3_w, int x, int y) {
  const float *a = l3 + (y * 2) * l3_w + x * 2;
  const float *b = a + l3_w;
  return (a[0] + a[1] + b[0] + b[1]) * 0.25f;
}

/// 雙線性，座標是像素中心（第 0 格＝0.0），夾在影像內
VIPLE_MV_FN float viple_mv_sample(const float *img, int w, int h, float x, float y) {
  x = viple_mv_clamp(x, 0.f, (float) (w - 1));
  y = viple_mv_clamp(y, 0.f, (float) (h - 1));
  const int x0 = (int) x;
  const int y0 = (int) y;
  const int x1 = x0 + 1 < w ? x0 + 1 : x0;
  const int y1 = y0 + 1 < h ? y0 + 1 : y0;
  const float fx = x - (float) x0;
  const float fy = y - (float) y0;
  const float *r0 = img + y0 * w;
  const float *r1 = img + y1 * w;
  const float a = r0[x0] + (r0[x1] - r0[x0]) * fx;
  const float b = r1[x0] + (r1[x1] - r1[x0]) * fx;
  return a + (b - a) * fy;
}

/// 頭部轉動造成的位移（這一層的像素，上一張 − 這一張）。x、y 是格。
/// 照四元數精確地轉，不用小角度近似：一張轉 3 度時近似在畫面邊緣會差將近半格，跟要量的視差一樣大
VIPLE_MV_FN void viple_mv_head_rot(const viple_mv_params_t &p, int w, int h, float x, float y, float &gx, float &gy) {
  const float vx = ((x + 0.5f) / (float) w - p.cx) * p.tan_w;
  const float vy = -((y + 0.5f) / (float) h - p.cy) * p.tan_h;
  const float ax = 0.5f * p.wx, ay = 0.5f * p.wy, az = 0.5f * p.wz;
  const float aw = viple_mv_sqrt(1.f - viple_mv_min(ax * ax + ay * ay + az * az, 1.f));
  // v' = v + 2w(a×v) + 2a×(a×v)，v＝(vx, vy, -1)
  const float tx = 2.f * (-ay - az * vy);
  const float ty = 2.f * (az * vx + ax);
  const float tz = 2.f * (ax * vy - ay * vx);
  const float rx = vx + aw * tx + ay * tz - az * ty;
  const float ry = vy + aw * ty + az * tx - ax * tz;
  const float rz = -1.f + aw * tz + ax * ty - ay * tx;
  const float k = 1.f / viple_mv_max(-rz, 0.1f);
  gx = (rx * k - vx) / p.tan_w * (float) w;
  gy = -(ry * k - vy) / p.tan_h * (float) h;
}

/// §VR-SYNTH-EDGE：扣掉頭部轉動之後落在上一張外面的格不估（上一張沒有那塊內容）
VIPLE_MV_FN bool viple_mv_ref_outside(int w, int h, int x, int y, float gx, float gy) {
  const float mx = viple_mv_min(viple_mv_abs(gx), 1.5f);
  const float my = viple_mv_min(viple_mv_abs(gy), 1.5f);
  const float rx = (float) x + 0.5f + gx;
  const float ry = (float) y + 0.5f + gy;
  return rx < mx || rx > (float) w - mx || ry < my || ry > (float) h - my;
}

VIPLE_MV_FN float viple_mv_cost(const float *prev, int w, int h, const float patch[9], int x, int y, float ox, float oy) {
  float c = 0.f;
  VIPLE_MV_UNROLL
  for (int j = -1; j <= 1; ++j) {
    VIPLE_MV_UNROLL
    for (int i = -1; i <= 1; ++i) {
      c += viple_mv_abs(patch[(j + 1) * 3 + i + 1] -
                        viple_mv_sample(prev, w, h, (float) x + 1.5f * (float) i + ox, (float) y + 1.5f * (float) j + oy));
    }
  }
  return c;
}

VIPLE_MV_FN void viple_mv_patch(const float *cur, int w, int h, int x, int y, float patch[9]) {
  VIPLE_MV_UNROLL
  for (int j = -1; j <= 1; ++j) {
    VIPLE_MV_UNROLL
    for (int i = -1; i <= 1; ++i) {
      patch[(j + 1) * 3 + i + 1] = viple_mv_sample(cur, w, h, (float) x + 1.5f * (float) i, (float) y + 1.5f * (float) j);
    }
  }
}

/// 通過信心門檻就做次像素（hstep 是兩側取樣的格距），否則歸零
VIPLE_MV_FN void viple_mv_accept_step(const float *prev, int w, int h, const float patch[9], int x, int y, float gx, float gy, viple_mv_flow_t &f, float hstep) {
  if (!(f.c_zero - f.best > viple_mv_max(0.40f * f.c_zero + 0.08f, 0.08f))) {
    f.x = f.y = 0.f;
    f.best = f.c_zero;
    return;
  }
  const float bx = gx + f.x;
  const float by = gy + f.y;
  const float cxm = viple_mv_cost(prev, w, h, patch, x, y, bx - hstep, by);
  const float cxp = viple_mv_cost(prev, w, h, patch, x, y, bx + hstep, by);
  const float cym = viple_mv_cost(prev, w, h, patch, x, y, bx, by - hstep);
  const float cyp = viple_mv_cost(prev, w, h, patch, x, y, bx, by + hstep);
  const float bc = viple_mv_cost(prev, w, h, patch, x, y, bx, by);
  const float denx = cxm - 2.f * bc + cxp;
  const float deny = cym - 2.f * bc + cyp;
  if (denx > 1e-5f) {
    f.x += viple_mv_clamp(0.5f * (cxm - cxp) / denx, -0.5f, 0.5f) * hstep;
  }
  if (deny > 1e-5f) {
    f.y += viple_mv_clamp(0.5f * (cym - cyp) / deny, -0.5f, 0.5f) * hstep;
  }
}

VIPLE_MV_FN void viple_mv_accept(const float *prev, int w, int h, const float patch[9], int x, int y, float gx, float gy, viple_mv_flow_t &f) {
  viple_mv_accept_step(prev, w, h, patch, x, y, gx, gy, f, 1.f);
}

VIPLE_MV_FN float viple_mv_l3_at(const float *l3, int w, int h, int x, int y) {
  return l3[viple_mv_clampi(y, 0, h - 1) * w + viple_mv_clampi(x, 0, w - 1)];
}

VIPLE_MV_FN float viple_mv_hp_at(const float *l3, int w, int h, int x, int y) {
  x = viple_mv_clampi(x, 0, w - 1);
  y = viple_mv_clampi(y, 0, h - 1);
  return viple_mv_l3_at(l3, w, h, x, y) -
         0.25f * (viple_mv_l3_at(l3, w, h, x, y - 1) + viple_mv_l3_at(l3, w, h, x, y + 1) +
                  viple_mv_l3_at(l3, w, h, x - 1, y) + viple_mv_l3_at(l3, w, h, x + 1, y));
}

/// 細線候選格的脊線響應：沿著近乎水平的方向（±2 格）平均垂直方向的亮脊。
/// 單一格的對比在 1/8 亮度裡很淡，橫向平均 5 格壓低背景紋理與雜訊，斜率 0～10 度仍留在同一列。
VIPLE_MV_FN float viple_mv_line_ridge(const float *l3, int w, int h, int x, int y) {
  float s = 0.f;
  for (int i = -2; i <= 2; ++i) {
    const int xx = viple_mv_clampi(x + i, 0, w - 1);
    s += viple_mv_l3_at(l3, w, h, xx, y) -
         0.5f * (viple_mv_l3_at(l3, w, h, xx, y - 1) + viple_mv_l3_at(l3, w, h, xx, y + 1));
  }
  return s / 5.f;
}

/// 局部背景粗糙度：取上下各 2 格的 |高通|（高通半徑 1 格，碰不到只有 1 格的細線）
VIPLE_MV_FN float viple_mv_local_noise(const float *l3, int w, int h, int x, int y) {
  float s = 0.f;
  for (int dx = -2; dx <= 2; dx += 2) {
    s += viple_mv_abs(viple_mv_hp_at(l3, w, h, x + dx, y - 2));
    s += viple_mv_abs(viple_mv_hp_at(l3, w, h, x + dx, y + 2));
  }
  return s * (1.f / 6.f);
}

/// 只在細線候選格（脊線響應高於固定門檻、也高於局部雜訊的 2 倍）才做 1/4 格細搜；
/// 局部雜訊超過 0.02 的密集紋理格不做，避免文字、草地、柵欄類畫面大量細搜。
VIPLE_MV_FN bool viple_mv_line_candidate(const float *l3, int w, int h, int x, int y) {
  const float r = viple_mv_line_ridge(l3, w, h, x, y);
  if (!(r > 0.008f)) {
    return false;
  }
  const float n = viple_mv_local_noise(l3, w, h, x, y);
  return n <= 0.02f && r >= 2.f * n;
}

VIPLE_MV_FN void viple_mv_try(const float *prev, int w, int h, const float patch[9], int x, int y, float gx, float gy, float dx, float dy, viple_mv_flow_t &f) {
  const float c = viple_mv_cost(prev, w, h, patch, x, y, gx + dx, gy + dy) + 0.0038f * viple_mv_len(dx, dy);
  if (c < f.best) {
    f.best = c;
    f.x = dx;
    f.y = dy;
  }
}

/// 1/16 層的搜尋：±6 步 2 → 最佳點 ±1 → 原點 ±3
VIPLE_MV_FN viple_mv_flow_t viple_mv_search4(const viple_mv_params_t &p, const float *cur, const float *prev, int x, int y) {
  viple_mv_flow_t f = {0.f, 0.f, 0.f, 0.f};
  if (!p.have_prev) {
    return f;
  }
  const int w = p.l4_w;
  const int h = p.l4_h;
  float patch[9];
  viple_mv_patch(cur, w, h, x, y, patch);
  float gx, gy;
  viple_mv_head_rot(p, w, h, (float) x, (float) y, gx, gy);
  f.c_zero = f.best = viple_mv_cost(prev, w, h, patch, x, y, gx, gy);
  if (!(f.c_zero > 0.125f) || viple_mv_ref_outside(w, h, x, y, gx, gy)) {
    return f;
  }
  if (gx * gx + gy * gy > 0.25f) {
    const float still = viple_mv_cost(prev, w, h, patch, x, y, 0.f, 0.f);
    if (still < 0.025f && still * 2.f < f.c_zero) {
      return f;  // 黏在頭上的介面
    }
  }
  for (int dy = -6; dy <= 6; dy += 2) {
    for (int dx = -6; dx <= 6; dx += 2) {
      if (dx != 0 || dy != 0) {
        viple_mv_try(prev, w, h, patch, x, y, gx, gy, (float) dx, (float) dy, f);
      }
    }
  }
  const float bx = f.x;
  const float by = f.y;
  for (int dy = -1; dy <= 1; ++dy) {
    for (int dx = -1; dx <= 1; ++dx) {
      viple_mv_try(prev, w, h, patch, x, y, gx, gy, bx + (float) dx, by + (float) dy, f);
    }
  }
  for (int dy = -3; dy <= 3; ++dy) {
    for (int dx = -3; dx <= 3; ++dx) {
      if (dx != 0 || dy != 0) {
        viple_mv_try(prev, w, h, patch, x, y, gx, gy, (float) dx, (float) dy, f);
      }
    }
  }
  viple_mv_accept(prev, w, h, patch, x, y, gx, gy, f);
  return f;
}

/// 1/8 層的細修：用 1/16 的位移當起點。細線候選格除了原本的整格搜尋，
/// 再用 1/4 格網格（先 0.5 格掃 ±2 格、再 ±0.25 格微調）重算一次，兩者取成本較低者。
VIPLE_MV_FN viple_mv_flow_t viple_mv_refine3(const viple_mv_params_t &p, const float *cur, const float *prev, const viple_mv_flow_t *flow4, int x, int y) {
  viple_mv_flow_t f = {0.f, 0.f, 0.f, 0.f};
  if (!p.have_prev) {
    return f;
  }
  const int w = p.l3_w;
  const int h = p.l3_h;
  float patch[9];
  viple_mv_patch(cur, w, h, x, y, patch);
  float gx, gy;
  viple_mv_head_rot(p, w, h, (float) x, (float) y, gx, gy);
  f.c_zero = f.best = viple_mv_cost(prev, w, h, patch, x, y, gx, gy);
  if (!(f.c_zero > 0.125f) || viple_mv_ref_outside(w, h, x, y, gx, gy)) {
    return f;
  }
  if (gx * gx + gy * gy > 1.f) {
    const float still = viple_mv_cost(prev, w, h, patch, x, y, 0.f, 0.f);
    if (still < 0.025f && still * 2.f < f.c_zero) {
      return f;
    }
  }
  // 起點：1/16 位移場的雙線性 × 2
  const float px = viple_mv_clamp(((float) x + 0.5f) * 0.5f - 0.5f, 0.f, (float) (p.l4_w - 1));
  const float py = viple_mv_clamp(((float) y + 0.5f) * 0.5f - 0.5f, 0.f, (float) (p.l4_h - 1));
  const int x0 = (int) px;
  const int y0 = (int) py;
  const int x1 = x0 + 1 < p.l4_w ? x0 + 1 : x0;
  const int y1 = y0 + 1 < p.l4_h ? y0 + 1 : y0;
  const float fx = px - (float) x0;
  const float fy = py - (float) y0;
  const float w00 = (1.f - fx) * (1.f - fy);
  const float w10 = fx * (1.f - fy);
  const float w01 = (1.f - fx) * fy;
  const float w11 = fx * fy;
  const viple_mv_flow_t *r0 = flow4 + y0 * p.l4_w;
  const viple_mv_flow_t *r1 = flow4 + y1 * p.l4_w;
  const float ix = 2.f * (r0[x0].x * w00 + r0[x1].x * w10 + r1[x0].x * w01 + r1[x1].x * w11);
  const float iy = 2.f * (r0[x0].y * w00 + r0[x1].y * w10 + r1[x0].y * w01 + r1[x1].y * w11);
  const int rad = ix * ix + iy * iy > 0.01f ? 2 : 3;
  if (!viple_mv_line_candidate(cur, w, h, x, y)) {
    for (int dy = -rad; dy <= rad; ++dy) {
      for (int dx = -rad; dx <= rad; ++dx) {
        viple_mv_try(prev, w, h, patch, x, y, gx, gy, ix + (float) dx, iy + (float) dy, f);
      }
    }
    viple_mv_accept(prev, w, h, patch, x, y, gx, gy, f);
    return f;
  }
  viple_mv_flow_t base = {0.f, 0.f, f.c_zero, f.c_zero};
  for (int dy = -rad; dy <= rad; ++dy) {
    for (int dx = -rad; dx <= rad; ++dx) {
      viple_mv_try(prev, w, h, patch, x, y, gx, gy, ix + (float) dx, iy + (float) dy, base);
    }
  }
  viple_mv_accept(prev, w, h, patch, x, y, gx, gy, base);

  viple_mv_flow_t fine = {0.f, 0.f, f.c_zero, f.c_zero};
  for (int j = -4; j <= 4; ++j) {
    for (int i = -4; i <= 4; ++i) {
      viple_mv_try(prev, w, h, patch, x, y, gx, gy, ix + 0.5f * (float) i, iy + 0.5f * (float) j, fine);
    }
  }
  if (fine.best < fine.c_zero) {
    const float bx = fine.x;
    const float by = fine.y;
    for (int j = -1; j <= 1; ++j) {
      for (int i = -1; i <= 1; ++i) {
        if (i != 0 || j != 0) {
          viple_mv_try(prev, w, h, patch, x, y, gx, gy, bx + 0.25f * (float) i, by + 0.25f * (float) j, fine);
        }
      }
    }
  }
  viple_mv_accept_step(prev, w, h, patch, x, y, gx, gy, fine, 0.25f);
  return base.best <= fine.best + 1e-6f ? base : fine;
}

/**
 * §VR-MV-PARALLAX（2026-12-26）：不到一格的位移。
 *
 * 上面的搜尋要差很多才算有動（門檻擋雜訊），每張移動 8 個解碼像素以下幾乎都被當成 0。頭一移動，整個房間的視差每張就是
 * 1～8 像素：補幀不推它，世界就一格停、一格跳。這裡用影像梯度直接解：
 *   1. parallax：靜止的場景往哪個方向移是已知的（頭移了多少、往哪移），只解一個未知數（1／距離）。直線、磚牆這類
 *      只看得出一個方向的紋理也解得準。說得通（差不比 free 大多少）就用它。
 *   2. free：會動的東西。從搜尋的結果（或 0）出發，解兩個方向的位移。
 * 離線（真的 VR 畫面，快速擺頭＋左右 15 cm）：每張 4～8 像素的背景，補出來的誤差 16.2 → 3.3 角分；靜止的東西不動。
 */
struct viple_mv_warp_t {
  float gx, gy;  ///< 這一格的轉動
  float ax, ay, bx, by;  ///< 轉動往右、往下一格的變化
};

VIPLE_MV_FN viple_mv_warp_t viple_mv_warp(const viple_mv_params_t &p, int w, int h, int x, int y) {
  viple_mv_warp_t g;
  viple_mv_head_rot(p, w, h, (float) x, (float) y, g.gx, g.gy);
  viple_mv_head_rot(p, w, h, (float) x + 1.f, (float) y, g.ax, g.ay);
  viple_mv_head_rot(p, w, h, (float) x, (float) y + 1.f, g.bx, g.by);
  g.ax -= g.gx;
  g.ay -= g.gy;
  g.bx -= g.gx;
  g.by -= g.gy;
  return g;
}

/// 7×7（中間重）窗內的加總：r＝這一張 − 照 (dx, dy) 對回去的上一張
struct viple_mv_sums_t {
  float xx, xy, yy;  ///< 梯度的平方與交叉項
  float xr, yr;  ///< 梯度 × r
  float rr;  ///< r²（加權平均）
};

VIPLE_MV_FN viple_mv_sums_t viple_mv_window(const float *cur, const float *prev, int w, int h, int x, int y, const viple_mv_warp_t &g, float dx, float dy) {
  viple_mv_sums_t s = {0.f, 0.f, 0.f, 0.f, 0.f, 0.f};
  float sw = 0.f;
  for (int j = -3; j <= 3; ++j) {
    for (int i = -3; i <= 3; ++i) {
      const int cx = x + i;
      const int cy = y + j;
      if (cx < 0 || cy < 0 || cx >= w || cy >= h) {
        continue;
      }
      const float px = (float) cx + g.gx + (float) i * g.ax + (float) j * g.bx + dx;
      const float py = (float) cy + g.gy + (float) i * g.ay + (float) j * g.by + dy;
      if (px < 0.f || py < 0.f || px > (float) (w - 1) || py > (float) (h - 1)) {
        continue;  // 上一張沒拍到的地方不能比
      }
      const float wt = (float) (4 - (i < 0 ? -i : i)) * (float) (4 - (j < 0 ? -j : j));
      const float ix = 0.5f * (viple_mv_l3_at(cur, w, h, cx + 1, cy) - viple_mv_l3_at(cur, w, h, cx - 1, cy));
      const float iy = 0.5f * (viple_mv_l3_at(cur, w, h, cx, cy + 1) - viple_mv_l3_at(cur, w, h, cx, cy - 1));
      const float r = cur[cy * w + cx] - viple_mv_sample(prev, w, h, px, py);
      s.xx += wt * ix * ix;
      s.xy += wt * ix * iy;
      s.yy += wt * iy * iy;
      s.xr += wt * ix * r;
      s.yr += wt * iy * r;
      s.rr += wt * r * r;
      sw += wt;
    }
  }
  s.rr = sw >= 64.f ? s.rr / sw : 9.f;  // 看得到的不到四分之一：不算
  return s;
}

VIPLE_MV_FN viple_mv_flow_t viple_mv_subcell(const viple_mv_params_t &p, const float *cur, const float *prev, viple_mv_flow_t f, int x, int y) {
  const float damp = 6e-4f;  // 沒有紋理的地方不亂跑
  const float quiet = 1e-6f;  // 差這麼小（均方，約 0.25/255）＝已經對上了
  if (!p.have_prev) {
    return f;
  }
  const int w = p.l3_w;
  const int h = p.l3_h;
  const viple_mv_warp_t g = viple_mv_warp(p, w, h, x, y);
  if (viple_mv_ref_outside(w, h, x, y, g.gx, g.gy)) {
    return f;
  }
  const viple_mv_sums_t zero = viple_mv_window(cur, prev, w, h, x, y, g, 0.f, 0.f);
  const bool found = f.x != 0.f || f.y != 0.f;
  // 內插本身就有誤差，跟紋理的強度成正比；差得比「移動 0.07 格」還小就不解
  if (!found && zero.rr <= quiet + 0.005f * (zero.xx + zero.yy) / 256.f) {
    f.best = viple_mv_min(9.f * 0.8f * viple_mv_sqrt(zero.rr), 9.f);
    return f;
  }

  // 1. parallax：上一張的位置＝投影(R·v + rho·m)，rho＝1／距離
  viple_mv_sums_t s = zero;
  float sx = 0.f, sy = 0.f;  // 靜止場景的解
  float still_rr = 9.f;
  if (p.mx * p.mx + p.my * p.my + p.mz * p.mz > 1e-7f) {
    const float px = (((float) x + g.gx + 0.5f) / (float) w - p.cx) * p.tan_w;
    const float py = -(((float) y + g.gy + 0.5f) / (float) h - p.cy) * p.tan_h;
    const float jx = (p.mx + px * p.mz) / p.tan_w * (float) w;
    const float jy = -(p.my + py * p.mz) / p.tan_h * (float) h;
    float rho = 0.f;
    still_rr = zero.rr;
    for (int it = 0; it < 3; ++it) {
      const float a = jx * jx * (s.xx + 0.05f * damp) + 2.f * jx * jy * s.xy + jy * jy * (s.yy + 0.05f * damp) + 1e-9f;
      rho = viple_mv_clamp(rho + (jx * s.xr + jy * s.yr) / a, 0.f, 5.f);  // 最近 20 cm
      const float k = rho / viple_mv_max(1.f - rho * p.mz, 0.2f);
      s = viple_mv_window(cur, prev, w, h, x, y, g, k * jx, k * jy);
      if (!(s.rr < still_rr)) {
        break;
      }
      const bool done = s.rr > 0.9f * still_rr;
      still_rr = s.rr;
      sx = k * jx;
      sy = k * jy;
      if (done) {
        break;
      }
    }
  }

  // 2. free：靜止場景說不通（或頭沒動）才解。差到這麼小時 free 再好也不會改用它，不必算
  float fx = sx, fy = sy, out_rr = still_rr;
  if (still_rr > 4e-6f) {
    s = found ? viple_mv_window(cur, prev, w, h, x, y, g, f.x, f.y) : zero;
    float free_rr = s.rr;
    float dx = f.x, dy = f.y, vx = f.x, vy = f.y;
    for (int it = 0; it < 3; ++it) {
      // 只看得出一個方向的紋理：看不出來的那個方向不要亂跑
      const float edge = damp + 0.03f * (s.xx + s.yy);
      const float a = s.xx + edge;
      const float c = s.yy + edge;
      const float det = a * c - s.xy * s.xy;
      dx += (c * s.xr - s.xy * s.yr) / det;
      dy += (a * s.yr - s.xy * s.xr) / det;
      if (!((dx - f.x) * (dx - f.x) + (dy - f.y) * (dy - f.y) <= 9.f)) {
        break;
      }
      s = viple_mv_window(cur, prev, w, h, x, y, g, dx, dy);
      if (!(s.rr < free_rr)) {
        break;
      }
      const bool done = s.rr > 0.9f * free_rr;
      free_rr = s.rr;
      vx = dx;
      vy = dy;
      if (done) {
        break;
      }
    }
    if (!found && !(free_rr < 0.81f * zero.rr)) {
      vx = vy = 0.f;
      free_rr = zero.rr;
    }
    if (still_rr > 1.25f * free_rr + 4e-6f) {
      fx = vx;
      fy = vy;
      out_rr = free_rr;
    }
  }
  f.x = fx;
  f.y = fy;
  f.best = viple_mv_min(9.f * 0.8f * viple_mv_sqrt(out_rr), 9.f);  // 殘差（九點絕對差總和的尺度）：整張可不可信看它
  return f;
}

/// v 是 1/8 層的像素；resid 是 9 點絕對差總和
VIPLE_MV_FN viple_mv_cell_t viple_mv_quantize(const viple_mv_params_t &p, float vx, float vy, float resid) {
  float ux = vx / (2.f * (float) p.l3_w);  // 這一隻眼的像素 → 並排影像的 UV：寬是兩倍
  float uy = vy / (float) p.l3_h;
  if (!(ux * ux + uy * uy <= 0.0625f)) {
    ux = uy = 0.f;
  }
  int qx = viple_mv_round(ux * 4096.f);
  int qy = viple_mv_round(uy * 4096.f);
  if (qx >= -1 && qx <= 1) {
    qx = 0;
  }
  if (qy >= -1 && qy <= 1) {
    qy = 0;
  }
  viple_mv_cell_t out;
  out.qx = (short) qx;
  out.qy = (short) qy;
  out.resid_q8 = (unsigned short) viple_mv_round(viple_mv_clamp(resid * (1.f / 9.f), 0.f, 1.f) * 256.f);
  out.speed_q8 = (unsigned short) viple_mv_round(viple_mv_clamp(viple_mv_len(vx, vy) * 0.5f, 0.f, 32.f) * 256.f);
  return out;
}

/// 輸出 1/8 格：單獨一格跟周圍都不一樣、但差得不大＝算錯的，改用周圍的（3×3 的向量中位數；周圍沒動就是 0）。
/// 差超過 1.5 格的留著：球就是那樣的一格
VIPLE_MV_FN viple_mv_cell_t viple_mv_pack3(const viple_mv_params_t &p, const viple_mv_flow_t *flow3, int x, int y) {
  const viple_mv_flow_t f = flow3[y * p.l3_w + x];
  float vx = f.x;
  float vy = f.y;
  float nx[9], ny[9];
  int alike = 0;
  for (int k = 0; k < 9; ++k) {
    const viple_mv_flow_t &n = flow3[viple_mv_clampi(y + k / 3 - 1, 0, p.l3_h - 1) * p.l3_w + viple_mv_clampi(x + k % 3 - 1, 0, p.l3_w - 1)];
    nx[k] = n.x;
    ny[k] = n.y;
    const float d2 = (n.x - vx) * (n.x - vx) + (n.y - vy) * (n.y - vy);
    if (k != 4 && d2 <= 0.04f + 0.02f * (vx * vx + vy * vy)) {
      ++alike;
    }
  }
  if (alike < 2) {
    int best = 4;
    float best_sum = 1e9f;
    for (int k = 0; k < 9; ++k) {
      float sum = 0.f;
      for (int m = 0; m < 9; ++m) {
        sum += viple_mv_len(nx[k] - nx[m], ny[k] - ny[m]);
      }
      if (sum < best_sum) {
        best_sum = sum;
        best = k;
      }
    }
    if ((nx[best] - vx) * (nx[best] - vx) + (ny[best] - vy) * (ny[best] - vy) < 2.25f) {
      vx = nx[best];
      vy = ny[best];
    }
  }
  return viple_mv_quantize(p, vx, vy, f.best);
}

/// 輸出 1/16 格（1/8 超過格數上限時的退路）
VIPLE_MV_FN viple_mv_cell_t viple_mv_pack4(const viple_mv_params_t &p, const viple_mv_flow_t *flow3, const viple_mv_flow_t *flow4, int x, int y) {
  float sx = 0.f, sy = 0.f, mx = 0.f, my = 0.f, max_d2 = 0.f, min_best = 9.9f;
  int active = 0;
  for (int j = 0; j < 2; ++j) {
    for (int i = 0; i < 2; ++i) {
      const viple_mv_flow_t &f = flow3[(y * 2 + j) * p.l3_w + x * 2 + i];
      const float d2 = f.x * f.x + f.y * f.y;
      if (d2 > 0.04f) {
        sx += f.x;
        sy += f.y;
        ++active;
        if (d2 > max_d2) {
          max_d2 = d2;
          mx = f.x;
          my = f.y;
        }
      }
      min_best = viple_mv_min(min_best, f.best);
    }
  }
  float vx = 0.f, vy = 0.f;
  if (active >= 2) {
    vx = sx / (float) active;
    vy = sy / (float) active;
  } else if (active == 1 && max_d2 > 0.5f) {
    vx = mx;
    vy = my;
  }
  const bool empty = vx * vx + vy * vy <= 0.04f;
  if (empty || (active == 1 && max_d2 < 1.2f)) {
    float nx = 0.f, ny = 0.f;
    int big = 0, small = 0;
    for (int dy = -1; dy <= 1; ++dy) {
      for (int dx = -1; dx <= 1; ++dx) {
        if (dx == 0 && dy == 0) {
          continue;
        }
        const viple_mv_flow_t &n = flow4[viple_mv_clampi(y + dy, 0, p.l4_h - 1) * p.l4_w + viple_mv_clampi(x + dx, 0, p.l4_w - 1)];
        const float d2 = n.x * n.x + n.y * n.y;
        if (d2 * 4.f > 0.25f) {
          nx += n.x * 2.f;
          ny += n.y * 2.f;
          ++big;
        }
        if (d2 > 0.04f) {
          ++small;
        }
      }
    }
    if (empty) {
      if (big >= 4) {
        vx = nx / (float) big;
        vy = ny / (float) big;
      }
    } else if (small == 0) {
      vx = vy = 0.f;
    }
  }
  return viple_mv_quantize(p, vx, vy, min_best);
}

#undef VIPLE_MV_UNROLL
#undef VIPLE_MV_FN
