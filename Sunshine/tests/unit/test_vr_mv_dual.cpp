/**
 * @file tests/unit/test_vr_mv_dual.cpp
 * @brief §VR-DUAL-MV（HS4）單元測試：雙顯卡協力向量的協商、格子、合併、配對、預算，以及 PTX 共用的估計核心（CPU 上跑同一份）。
 */
#include "../tests_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include <src/platform/linux/vr_mv_est_core.h>
#include <src/vr/vr_mv_codec.h>
#include <src/vr/vr_mv_dual.h>

namespace {
  using namespace vr::mv_dual;

  constexpr int kMaxW = 640;
  constexpr int kMaxH = 360;

  negotiate_in_t all_on(bool dual) {
    negotiate_in_t in;
    in.wanted = in.enabled = in.pcvr = in.multilink = in.client_dual_mv = in.cuda_runtime = in.single_path = true;
    in.dual = dual;
    return in;
  }

  // 一隻眼的合成場景：平滑但到處有紋理（以「方向」當座標，才能驗頭部轉動）
  float scene(double tx, double ty) {
    const double v = 0.5 + 0.17 * std::sin(tx * 9.1 + 1.3 * std::sin(ty * 5.3)) + 0.15 * std::sin(ty * 11.7 + 0.9 * std::sin(tx * 6.1)) +
                     0.12 * std::sin((tx + ty) * 17.0) ;
    return static_cast<float>(std::min(1.0, std::max(0.0, v)));
  }

  struct eye_t {
    int w = 0, h = 0, pitch = 0;
    std::vector<unsigned char> y;

    template<class F>
    void fill(int width, int height, bool full, F &&at) {
      w = width;
      h = height;
      pitch = width + 64;  // NVENC 的 pitch 比寬大
      y.assign(static_cast<size_t>(pitch) * h, 0xFF);
      for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) {
          const double v = at(i + 0.5, j + 0.5);
          y[static_cast<size_t>(j) * pitch + i] = static_cast<unsigned char>(std::lround(full ? v * 255.0 : 16.0 + v * 219.0));
        }
      }
    }
  };

  struct out_t {
    eye_grid_t g;
    std::vector<viple_mv_cell_t> cells;

    // 中間那一塊（避開邊緣）的中位數
    void median(double &qx, double &qy) const {
      std::vector<int> a, b;
      for (int y = g.out_h / 4; y < g.out_h * 3 / 4; ++y) {
        for (int x = g.out_w / 4; x < g.out_w * 3 / 4; ++x) {
          a.push_back(cells[y * g.out_w + x].qx);
          b.push_back(cells[y * g.out_w + x].qy);
        }
      }
      std::sort(a.begin(), a.end());
      std::sort(b.begin(), b.end());
      qx = a[a.size() / 2];
      qy = b[b.size() / 2];
    }

    int nonzero() const {
      int n = 0;
      for (const auto &c : cells) {
        n += c.qx != 0 || c.qy != 0;
      }
      return n;
    }
  };

  // 照 nvenc_cuda.cpp 的 motion_launch 同樣的順序跑一張（每個 kernel 換成迴圈）
  out_t run(const eye_t &prev, const eye_t &cur, bool full, const float wvec[3], float cx = 0.5f, float cy = 0.5f, float tan_w = 2.4f, float tan_h = 2.4f, int max_w = kMaxW, const float *move = nullptr) {
    out_t o;
    o.g = eye_grid(cur.w, cur.h, max_w, kMaxH);
    EXPECT_TRUE(o.g.ok);
    viple_mv_params_t p {o.g.l3_w, o.g.l3_h, o.g.l4_w, o.g.l4_h, o.g.out_w, o.g.out_h, full ? 1 : 0, 1, cx, cy, tan_w, tan_h, wvec[0], wvec[1], wvec[2], move ? move[0] : 0.0f, move ? move[1] : 0.0f, move ? move[2] : 0.0f};
    std::vector<float> l3[2], l4[2];
    const eye_t *src[2] = {&prev, &cur};
    for (int k = 0; k < 2; ++k) {
      for (int y = 0; y < p.l3_h; ++y) {
        for (int x = 0; x < p.l3_w; ++x) {
          l3[k].push_back(viple_mv_luma8(src[k]->y.data(), src[k]->pitch, x, y, p.full_range));
        }
      }
      for (int y = 0; y < p.l4_h; ++y) {
        for (int x = 0; x < p.l4_w; ++x) {
          l4[k].push_back(viple_mv_down2(l3[k].data(), p.l3_w, x, y));
        }
      }
    }
    std::vector<viple_mv_flow_t> f4, f3;
    for (int y = 0; y < p.l4_h; ++y) {
      for (int x = 0; x < p.l4_w; ++x) {
        f4.push_back(viple_mv_search4(p, l4[1].data(), l4[0].data(), x, y));
      }
    }
    for (int y = 0; y < p.l3_h; ++y) {
      for (int x = 0; x < p.l3_w; ++x) {
        f3.push_back(viple_mv_subcell(p, l3[1].data(), l3[0].data(), viple_mv_refine3(p, l3[1].data(), l3[0].data(), f4.data(), x, y), x, y));
      }
    }
    for (int y = 0; y < p.out_h; ++y) {
      for (int x = 0; x < p.out_w; ++x) {
        o.cells.push_back(p.out_w == p.l3_w ? viple_mv_pack3(p, f3.data(), x, y) : viple_mv_pack4(p, f3.data(), f4.data(), x, y));
      }
    }
    return o;
  }

  constexpr int kW = 640;
  constexpr int kH = 480;
  constexpr float kNoTurn[3] = {0.0f, 0.0f, 0.0f};

  eye_t panned(double dx, double dy, bool full = true, int w = kW, int h = kH) {
    eye_t e;
    e.fill(w, h, full, [&](double x, double y) {
      return scene((x - dx) / 200.0, (y - dy) / 200.0);
    });
    return e;
  }
}  // namespace

TEST(VrMvDual, NegotiateMatrix) {
  // 單顯卡：和原本的條件相同，新的能力位元與 CUDA 那條路都不影響。Windows 的 runtime 路徑（§VR-SINGLE-MV）也是這一格：
  // 線上格式沒變，沒有 DUAL_MV 的舊 client 照樣給
  auto in = all_on(false);
  in.client_dual_mv = in.cuda_runtime = false;
  EXPECT_TRUE(negotiate(in));
  in = all_on(false);
  in.single_path = false;
  EXPECT_FALSE(negotiate(in));
  // 雙顯卡：新 client＋CUDA 那條路才給；不看單顯卡的估計器
  in = all_on(true);
  in.single_path = false;
  EXPECT_TRUE(negotiate(in));
  in.client_dual_mv = false;  // 舊 client
  in.single_path = true;
  EXPECT_FALSE(negotiate(in));
  in = all_on(true);
  in.cuda_runtime = false;
  EXPECT_FALSE(negotiate(in));
  for (const bool dual : {false, true}) {
    for (bool negotiate_in_t::*field : {&negotiate_in_t::wanted, &negotiate_in_t::enabled, &negotiate_in_t::pcvr, &negotiate_in_t::multilink}) {
      in = all_on(dual);
      in.*field = false;
      EXPECT_FALSE(negotiate(in));
    }
    in = all_on(dual);
    in.pyrowave = true;
    EXPECT_FALSE(negotiate(in));
  }
}

TEST(VrMvDual, EyeGrid) {
  // 每眼 2160：1/8 是 270×270，並排 540×270 在上限內
  auto g = eye_grid(2160, 2160, kMaxW, kMaxH);
  EXPECT_TRUE(g.ok);
  EXPECT_EQ(g.out_w, 270);
  EXPECT_EQ(g.out_h, 270);
  EXPECT_EQ(g.l4_w, 135);
  // 上限看「合併後」的寬：2560 剛好 640，2576 就退 1/16
  EXPECT_EQ(eye_grid(2560, 2560, kMaxW, kMaxH).out_w, 320);
  EXPECT_EQ(eye_grid(2576, 2560, kMaxW, kMaxH).out_w, 161);
  // 高度超過（2912/8=364）也退
  EXPECT_EQ(eye_grid(2160, 2912, kMaxW, kMaxH).out_h, 182);
  EXPECT_FALSE(eye_grid(32, 2160, kMaxW, kMaxH).ok);
  EXPECT_FALSE(eye_grid(2160, 8000, kMaxW, kMaxH).ok);
  // 不是 16 的倍數：kernel 讀的範圍不可以超出影像
  for (int w = 64; w < 2700; w += 2) {
    const auto e = eye_grid(w, w, kMaxW, kMaxH);
    ASSERT_TRUE(e.ok);
    ASSERT_LE(e.l3_w * 8, w);
    ASSERT_EQ(e.l4_w * 2, e.l3_w);
  }
}

TEST(VrMvSingle, ViewRect) {
  // 雙顯卡：一個編碼器一隻眼，整張（分塊時只有上半）
  auto r = view_rect(2160, 2160, 0, -1);
  EXPECT_TRUE(r.ok);
  EXPECT_EQ(r.x, 0);
  EXPECT_EQ(r.w, 2160);
  EXPECT_EQ(r.h, 2160);
  EXPECT_EQ(view_rect(1056, 2112, 1056, -1).h, 1056);
  // 單顯卡並排：左右各半；分塊時是上排那兩塊
  for (const auto &[w, h, tile_h, want_h] : {std::array {4320, 2160, 0, 2160}, std::array {2112, 2112, 1056, 1056}}) {
    const auto left = view_rect(w, h, tile_h, 0);
    const auto right = view_rect(w, h, tile_h, 1);
    ASSERT_TRUE(left.ok && right.ok);
    EXPECT_EQ(left.x, 0);
    EXPECT_EQ(right.x, left.w);  // 兩眼不重疊、剛好鋪滿
    EXPECT_EQ(right.x + right.w, w);
    EXPECT_EQ(left.h, want_h);
    EXPECT_EQ(right.h, want_h);
    // 和同一隻眼自己一個編碼器（雙顯卡）的格子一樣
    const auto g = eye_grid(left.w, left.h, kMaxW, kMaxH);
    const auto d = eye_grid(view_rect(w / 2, h, tile_h, -1).w, want_h, kMaxW, kMaxH);
    EXPECT_TRUE(g.ok);
    EXPECT_EQ(g.out_w, d.out_w);
    EXPECT_EQ(g.out_h, d.out_h);
  }
  EXPECT_FALSE(view_rect(0, 2160, 0, 0).ok);
  EXPECT_FALSE(view_rect(2161, 2160, 0, 1).ok);  // 分不成兩半
  EXPECT_FALSE(view_rect(2112, 1000, 1056, 0).ok);  // 塊比影像高
  EXPECT_FALSE(view_rect(2160, 2160, 0, 2).ok);
}

TEST(VrMvSingle, RightEyeReadsOnlyItsHalf) {
  // 單顯卡的做法：兩眼在同一張 NV12，右眼把 Y 的起點往右移、用整張的 pitch 讀。左右眼放不同的位移、下排放會動的假注視點塊，
  // 兩眼各自要跟「這隻眼自己一張影像」逐格相同
  const eye_t l0 = panned(0, 0), l1 = panned(16, -8), r0 = panned(5, 9), r1 = panned(-19, 33);
  const auto pack = [](const eye_t &l, const eye_t &r, unsigned char gaze) {
    eye_t e;
    e.w = l.w * 2;
    e.h = l.h * 2;
    e.pitch = e.w + 64;
    e.y.assign(static_cast<size_t>(e.pitch) * e.h, gaze);
    for (int y = 0; y < l.h; ++y) {
      std::copy_n(l.y.data() + static_cast<size_t>(y) * l.pitch, l.w, e.y.data() + static_cast<size_t>(y) * e.pitch);
      std::copy_n(r.y.data() + static_cast<size_t>(y) * r.pitch, r.w, e.y.data() + static_cast<size_t>(y) * e.pitch + l.w);
    }
    return e;
  };
  const eye_t prev = pack(l0, r0, 30), cur = pack(l1, r1, 220);
  const auto view = [&](const eye_t &e, int side) {
    const auto rect = view_rect(e.w, e.h, kH, side);
    eye_t v;
    v.w = rect.w;
    v.h = rect.h;
    v.pitch = e.pitch;
    v.y.assign(e.y.begin() + rect.x, e.y.end());
    return v;
  };
  for (int side = 0; side < 2; ++side) {
    const auto got = run(view(prev, side), view(cur, side), true, kNoTurn);
    const auto want = run(side == 0 ? l0 : r0, side == 0 ? l1 : r1, true, kNoTurn);
    ASSERT_EQ(got.cells.size(), want.cells.size());
    int diff = 0;
    for (size_t i = 0; i < got.cells.size(); ++i) {
      diff += got.cells[i].qx != want.cells[i].qx || got.cells[i].qy != want.cells[i].qy || got.cells[i].resid_q8 != want.cells[i].resid_q8;
    }
    EXPECT_EQ(diff, 0) << "side=" << side;
    EXPECT_GT(got.nonzero(), 0);
  }
}

TEST(VrMvDual, MergeKeepsEyesApart) {
  constexpr int w = 6, h = 3;
  std::vector<viple_mv_cell_t> left(w * h, viple_mv_cell_t {100, -7, 10, 256});
  std::vector<viple_mv_cell_t> right(w * h, viple_mv_cell_t {-200, 9, 64, 512});
  left[0] = viple_mv_cell_t {0, 0, 200, 0};  // 沒有位移的格不進統計
  std::vector<int16_t> vx(w * 2 * h, 1), vy(w * 2 * h, 1);
  stats_t st;
  merge_eye(left.data(), 0, w, h, vx.data(), vy.data(), st);
  merge_eye(right.data(), 1, w, h, vx.data(), vy.data(), st);
  for (int y = 0; y < h; ++y) {
    EXPECT_EQ(vx[y * 12 + w - 1], 100);
    EXPECT_EQ(vy[y * 12 + w - 1], -7);
    EXPECT_EQ(vx[y * 12 + w], -200);
    EXPECT_EQ(vy[y * 12 + w], 9);
    EXPECT_EQ(vx[y * 12 + 11], -200);
  }
  EXPECT_EQ(vx[0], 0);
  EXPECT_EQ(st.active, 35u);
  EXPECT_EQ(st.low_conf, 18u);
  EXPECT_EQ(st.resid_q8, 17u * 10 + 18u * 64);
}

TEST(VrMvDual, LowConfidence) {
  stats_t s;
  EXPECT_FALSE(low_confidence(540 * 270, s));
  s.active = 1000;
  s.resid_q8 = 1000 * 5;
  s.speed_q8 = 1000 * 256;
  EXPECT_FALSE(low_confidence(540 * 270, s));
  s.low_conf = 350;
  EXPECT_TRUE(low_confidence(540 * 270, s));
  s.low_conf = 0;
  s.resid_q8 = 1000 * 20;
  s.speed_q8 = 1000 * 256 * 4;
  EXPECT_TRUE(low_confidence(540 * 270, s));
  s.active = 100;  // 太少格：不判
  EXPECT_FALSE(low_confidence(540 * 270, s));
}

TEST(VrMvDual, TranslationSignAndScale) {
  // 內容移 (dx, dy) 像素：輸出是 uv_prev − uv_cur，所以是負的；x 以並排影像（兩倍寬）為單位。
  // 整數格（8 像素的倍數）要準；不到一格的是拋物線內插，容許四分之一格（2 像素）——和單顯卡同一個算法、同樣的誤差
  for (const bool full : {true, false}) {
    const auto prev = panned(0, 0, full);
    for (const auto &[dx, dy, tol] : {std::array {16.0, -8.0, 0.8}, std::array {-24.0, 40.0, 0.8}, std::array {13.0, -6.0, 2.0}, std::array {-5.0, 19.0, 2.0}}) {
      const auto o = run(prev, panned(dx, dy, full), full, kNoTurn);
      double qx, qy;
      o.median(qx, qy);
      EXPECT_NEAR(qx / 4096.0 * 2.0 * kW, -dx, tol) << "full=" << full;
      EXPECT_NEAR(qy / 4096.0 * kH, -dy, tol) << "full=" << full;
      EXPECT_GT(o.nonzero(), o.g.out_w * o.g.out_h / 2);
    }
  }
}

TEST(VrMvDual, TranslationCoarseGrid) {
  // 1/16 輸出（退路）：同一個位移，數值相同
  const auto o = run(panned(0, 0), panned(16, -8), true, kNoTurn, 0.5f, 0.5f, 2.4f, 2.4f, 100);
  EXPECT_EQ(o.g.out_w, 40);
  double qx, qy;
  o.median(qx, qy);
  EXPECT_NEAR(qx / 4096.0 * 2.0 * kW, -16.0, 0.4);
  EXPECT_NEAR(qy / 4096.0 * kH, 8.0, 0.4);
}

TEST(VrMvDual, StillSceneIsZero) {
  const auto a = panned(3, 4);
  EXPECT_EQ(run(a, a, true, kNoTurn).nonzero(), 0);
}

TEST(VrMvDual, HeadTurnIsSubtracted) {
  // 靜止的場景＋真的轉頭（約 3 度，三軸都有、正前方偏一邊）：用完整的旋轉把方向投影到兩張影像，扣完應該是零
  const float cx = 0.42f, cy = 0.55f, tan_w = 2.3f, tan_h = 2.2f;
  const float q_prev[4] = {0.10f, -0.20f, 0.05f, std::sqrt(1.0f - 0.01f - 0.04f - 0.0025f)};
  // q_cur＝q_prev·delta（delta 是機體座標的小旋轉）
  const double ax = 0.010, ay = 0.022, az = -0.008;
  const double aw = std::sqrt(1.0 - ax * ax - ay * ay - az * az);
  const double p0 = q_prev[0], p1 = q_prev[1], p2 = q_prev[2], p3 = q_prev[3];
  const float q_cur[4] = {
    static_cast<float>(p3 * ax + p0 * aw + p1 * az - p2 * ay),
    static_cast<float>(p3 * ay - p0 * az + p1 * aw + p2 * ax),
    static_cast<float>(p3 * az + p0 * ay - p1 * ax + p2 * aw),
    static_cast<float>(p3 * aw - p0 * ax - p1 * ay - p2 * az),
  };
  ref_t ref;
  ref.set(true, q_prev);
  const auto pr = ref.pair(true, q_cur);
  ASSERT_TRUE(pr.ok);
  EXPECT_NEAR(pr.wvec[0], 2 * ax, 1e-5);
  EXPECT_NEAR(pr.wvec[1], 2 * ay, 1e-5);
  EXPECT_NEAR(pr.wvec[2], 2 * az, 1e-5);
  const auto dir = [&](double x, double y, double d[3]) {
    d[0] = (x / kW - cx) * tan_w;
    d[1] = -(y / kH - cy) * tan_h;
    d[2] = -1.0;
  };
  eye_t prev, cur;
  prev.fill(kW, kH, true, [&](double x, double y) {
    double d[3];
    dir(x, y, d);
    return scene(d[0] * 1.6, d[1] * 1.6);
  });
  cur.fill(kW, kH, true, [&](double x, double y) {
    double v[3];
    dir(x, y, v);
    // v' = delta · v（這一張的方向換到上一張的座標）
    const double tx = 2 * (ay * v[2] - az * v[1]);
    const double ty = 2 * (az * v[0] - ax * v[2]);
    const double tz = 2 * (ax * v[1] - ay * v[0]);
    const double r0 = v[0] + aw * tx + (ay * tz - az * ty);
    const double r1 = v[1] + aw * ty + (az * tx - ax * tz);
    const double r2 = v[2] + aw * tz + (ax * ty - ay * tx);
    return scene(r0 / -r2 * 1.6, r1 / -r2 * 1.6);
  });
  const auto with = run(prev, cur, true, pr.wvec, cx, cy, tan_w, tan_h);
  const auto without = run(prev, cur, true, kNoTurn, cx, cy, tan_w, tan_h);
  const int cells = with.g.out_w * with.g.out_h;
  EXPECT_GT(without.nonzero(), cells / 2);  // 沒扣就整張都在動
  // 內插的誤差會留下一點點（不到 1.5 像素）；真的動起來的不可以多
  int moving = 0;
  for (const auto &c : with.cells) {
    moving += std::abs(c.qx) > 5 || std::abs(c.qy) > 5;
  }
  EXPECT_LT(moving, cells / 25);
}

TEST(VrMvDual, HeadTurnPlusObjectMotion) {
  // 影像平移恰好等於「頭轉動」的部分加上物體自己的部分時，只剩物體自己的（中間那一格附近）
  const float w[3] = {0.0f, 0.02f, 0.0f};  // 向左轉：畫面往右移 gx = 0.02/2.4*640 ≈ 5.3 px
  const double rot_px = 0.02 / 2.4 * kW;
  const auto o = run(panned(0, 0), panned(rot_px + 10.0, 0), true, w);
  const auto &c = o.cells[(o.g.out_h / 2) * o.g.out_w + o.g.out_w / 2];
  EXPECT_NEAR(c.qx, -10.0 / (2.0 * kW) * 4096.0, 3.0);
}

TEST(VrMvDual, SmallMotionIsNotDropped) {
  // §VR-MV-PARALLAX：每張 2～6 像素（不到 1/8 層的一格）以前一律當成 0，補幀時世界一格停一格跳
  for (const double d : {2.0, 4.0, 6.0}) {
    const auto o = run(panned(0, 0), panned(d, -d / 2), true, kNoTurn);
    double qx = 0, qy = 0;
    o.median(qx, qy);
    EXPECT_NEAR(qx, -d / (2.0 * kW) * 4096.0, 1.5) << d;
    EXPECT_NEAR(qy, d / 2 / kH * 4096.0, 2.0) << d;
  }
}

TEST(VrMvDual, LoneCellFollowsItsNeighboursUnlessItIsABall) {
  viple_mv_params_t p {};
  p.l3_w = p.out_w = 9;
  p.l3_h = p.out_h = 9;
  std::vector<viple_mv_flow_t> f(81);
  for (auto &c : f) {
    c.x = 0.5f;
  }
  const auto at = [&](int x) {
    return viple_mv_pack3(p, f.data(), x, 4).qx;
  };
  const int around = at(1);
  f[4 * 9 + 4].x = -0.6f;  // 差 1.1 格：算錯的
  EXPECT_EQ(at(4), around);
  f[4 * 9 + 4].x = 4.0f;  // 差 3.5 格：球
  EXPECT_NEAR(at(4), 8 * around, 4);
  for (int x = 3; x < 6; ++x) {
    f[4 * 9 + x].x = -0.6f;  // 一格高的細線：留著
  }
  EXPECT_LT(at(4), 0);
}

TEST(VrMvDual, StillPictureStaysStill) {
  // 沒動的畫面加上編碼前的微小雜訊（±1）：一格都不可以動，頭在移動時也一樣
  const float move[3] = {0.003f, 0.0f, 0.0f};
  eye_t a = panned(0, 0), b = panned(0, 0);
  unsigned seed = 1;
  for (auto &v : b.y) {
    seed = seed * 1103515245u + 12345u;
    v = static_cast<unsigned char>(std::clamp(static_cast<int>(v) + static_cast<int>((seed >> 16) % 3) - 1, 0, 255));
  }
  for (const float *m : {static_cast<const float *>(nullptr), move}) {
    const auto o = run(a, b, true, kNoTurn, 0.5f, 0.5f, 2.4f, 2.4f, kMaxW, m);
    EXPECT_LT(o.nonzero(), static_cast<int>(o.cells.size()) / 100);
  }
}

TEST(VrMvDual, HeadMoveGivesParallax) {
  // 正前方 1.5 m 的牆，頭往右 1 cm：牆往左移 0.01/1.5/2.4*640 ≈ 1.78 px。只有直條紋（只看得出水平方向）也要對
  const float q[4] = {0, 0, 0, 1};
  const float p0[3] = {0.1f, 1.6f, 0.2f}, p1[3] = {0.11f, 1.6f, 0.2f};
  ref_t ref;
  ref.set(true, q, p0);
  const auto pr = ref.pair(true, q, p1);
  ASSERT_TRUE(pr.ok && pr.moved_ok);
  float move[3];
  pr.eye_move(-0.0315f, move);
  EXPECT_NEAR(move[0], 0.01f, 1e-5f);
  const double px = 0.01 / 1.5 / 2.4 * kW;
  eye_t prev, cur;
  prev.fill(kW, kH, true, [](double x, double) {
    return 0.5 + 0.3 * std::sin(x / 9.0);
  });
  cur.fill(kW, kH, true, [&](double x, double) {
    return 0.5 + 0.3 * std::sin((x + px) / 9.0);
  });
  const auto o = run(prev, cur, true, pr.wvec, 0.5f, 0.5f, 2.4f, 2.4f, kMaxW, move);
  double qx = 0, qy = 0;
  o.median(qx, qy);
  EXPECT_NEAR(qx, px / (2.0 * kW) * 4096.0, 1.5);
  EXPECT_NEAR(qy, 0.0, 0.5);
}

TEST(VrMvDual, EyeMovesWhenHeadTurns) {
  // 頭往左轉 5 度、位置不動：右眼（右邊 3 cm）繞著頭中心往後移；轉過的頭要換回上一張的座標
  const float half = 2.5f * 3.14159265f / 180.0f;
  const float q0[4] = {0, 0, 0, 1}, q1[4] = {0, std::sin(half), 0, std::cos(half)};
  const float at[3] = {0, 1.6f, 0};
  ref_t ref;
  ref.set(true, q0, at);
  float m[3];
  ref.pair(true, q1, at).eye_move(0.03f, m);
  EXPECT_NEAR(m[0], 0.03f * (std::cos(2 * half) - 1), 1e-6f);
  EXPECT_NEAR(m[1], 0.0f, 1e-6f);
  EXPECT_NEAR(m[2], -0.03f * std::sin(2 * half), 1e-6f);
  // 上一張已經往左轉 90 度：世界的 −z 是那時的右邊
  const float r = std::sqrt(0.5f);
  const float left[4] = {0, r, 0, r}, fwd[3] = {0, 1.6f, -0.02f};
  ref.set(true, left, at);
  ref.pair(true, left, fwd).eye_move(0.0f, m);
  EXPECT_NEAR(m[0], 0.02f, 1e-6f);
  EXPECT_NEAR(m[2], 0.0f, 1e-6f);
  // 跳了 30 cm（重新置中）、或不知道位置：當作沒有移動資訊，轉動照用
  const float far_away[3] = {0.3f, 1.6f, 0};
  EXPECT_TRUE(ref.pair(true, left, far_away).ok);
  EXPECT_FALSE(ref.pair(true, left, far_away).moved_ok);
  EXPECT_FALSE(ref.pair(true, left).moved_ok);
}

TEST(VrMvDual, PairNeedsReference) {
  const float q[4] = {0, 0, 0, 1};
  const float flipped[4] = {0, 0, 0, -1};
  const float turned[4] = {0, std::sin(0.1f), 0, std::cos(0.1f)};  // 11.5 度
  ref_t ref;
  EXPECT_FALSE(ref.pair(true, q).ok);
  ref.set(true, q);
  EXPECT_TRUE(ref.pair(true, q).ok);
  EXPECT_TRUE(ref.pair(true, flipped).ok);  // q 與 −q 是同一個方向
  EXPECT_FALSE(ref.pair(false, q).ok);
  EXPECT_FALSE(ref.pair(true, turned).ok);
  EXPECT_TRUE(ref.pair(true, turned).too_fast);
  ref.drop();
  EXPECT_FALSE(ref.pair(true, q).ok);
  ref.set(false, q);  // 上一張沒有姿態：不能當參考
  EXPECT_FALSE(ref.pair(true, q).ok);
}

TEST(VrMvDual, ReopenedEyeHasNoReference) {
  // 只有一隻眼的編碼器換卡重開：那張卡上沒有上一張的亮度，兩眼都不可以比
  const float q[4] = {0, 0, 0, 1};
  for (const auto &[left, right] : {std::pair {true, false}, std::pair {false, true}, std::pair {false, false}}) {
    ref_t ref;
    ref.set(true, q);
    ref.require(left, right);
    EXPECT_FALSE(ref.pair(true, q).ok);
  }
  ref_t ref;
  ref.set(true, q);
  ref.require(true, true);
  EXPECT_TRUE(ref.pair(true, q).ok);
}

namespace {
  // 以固定間隔餵 secs 秒，回傳第幾秒停用（沒停＝-1）
  double feed(budget_monitor_t &m, double &t, double secs, double cost_ms, bool late, double interval_ms) {
    const double end = t + secs;
    while (t < end) {
      if (m.on_picture(t, cost_ms, late, interval_ms)) {
        return t;
      }
      t += interval_ms / 1000.0;
    }
    return -1.0;
  }
}  // namespace

TEST(VrMvDual, BudgetStopsWhenOverAndRetries) {
  budget_monitor_t m;
  double t = 100.0;
  const double interval = 1000.0 / 72.0;
  EXPECT_LT(feed(m, t, 60.0, 4.0, false, interval), 0.0);  // 4/13.9＝29%：不停
  const double start = t;
  const double off_at = feed(m, t, 60.0, 7.0, false, interval);  // 50%：約 15 秒後停
  ASSERT_GT(off_at, 0.0);
  EXPECT_NEAR(off_at - start, 15.5, 1.5);
  EXPECT_DOUBLE_EQ(m.cooldown_s, 60.0);
  bool retried = false;
  EXPECT_TRUE(m.blocked(off_at + 59.0, &retried));
  EXPECT_FALSE(retried);
  EXPECT_FALSE(m.blocked(off_at + 60.5, &retried));
  EXPECT_TRUE(retried);
  t = off_at + 61.0;
  ASSERT_GT(feed(m, t, 60.0, 7.0, false, interval), 0.0);
  EXPECT_DOUBLE_EQ(m.cooldown_s, 180.0);
}

TEST(VrMvDual, BudgetSevereStopsFast) {
  budget_monitor_t m;
  double t = 0.0;
  const double off_at = feed(m, t, 60.0, 20.0, false, 1000.0 / 72.0);
  ASSERT_GE(off_at, 0.0);
  EXPECT_LT(off_at, 8.0);  // 暖機 3 秒＋3 秒
  EXPECT_DOUBLE_EQ(m.cooldown_s, 300.0);
}

TEST(VrMvDual, BudgetLateVectorsStop) {
  // 成本看起來便宜，但向量總是趕不上影像：頭盔一格都補不了，也要停、讓頭盔自己估
  budget_monitor_t m;
  double t = 0.0;
  EXPECT_GT(feed(m, t, 60.0, 4.0, true, 1000.0 / 72.0), 0.0);
  // 三張晚一張：頭盔一半以上的格補不了，也要停；十張晚一張不停
  for (const auto &[every, stops] : {std::pair {3, true}, std::pair {10, false}}) {
    budget_monitor_t k;
    bool stopped = false;
    for (int i = 0; i < 72 * 60 && !stopped; ++i) {
      stopped = k.on_picture(i / 72.0, 4.0, i % every == 0, 1000.0 / 72.0);
    }
    EXPECT_EQ(stopped, stops) << "every=" << every;
  }
}

TEST(VrMvSingle, LateLimitFollowsTheLateSender) {
  // §VR-GAME-MV-LATE：72 fps、3～5 ms 就好的向量都補送得到，不可以算來不及；真的太晚（超過六成間隔）才算
  const double interval = 1000.0 / 72.0;
  const auto slow_pictures = [interval](double lag) {
    late_window_t w;
    int n = 0;
    for (int i = 0; i < 72 * 20; ++i) {
      n += w.on_picture(100.0 + i / 72.0, lag, single_late_limit_ms(interval)) ? 1 : 0;
    }
    return n;
  };
  EXPECT_EQ(slow_pictures(3.6), 0);
  EXPECT_EQ(slow_pictures(4.9), 0);
  EXPECT_GE(slow_pictures(9.0), 72 * 18);
  // 間隔很短時不低於原本的界線
  EXPECT_DOUBLE_EQ(single_late_limit_ms(2.0), k_late_ms);
}

TEST(VrMvSingle, LateWindow) {
  // §VR-MV-AFTER-SEND：單顯卡路徑的向量在影像送出之後才好，送出端只等 2 ms。72 fps 的舊門檻是 5.56 ms，
  // 落在 3～5.56 ms 的向量每張都算完卻沒人送：要算成超標
  const auto run = [](auto lag_of, int seconds) {
    late_window_t w;
    int slow_pictures = 0;
    for (int i = 0; i < 72 * seconds; ++i) {
      slow_pictures += w.on_picture(100.0 + i / 72.0, lag_of(i)) ? 1 : 0;
    }
    return slow_pictures;
  };
  // 每張 4.5 ms：第一秒還沒有結論，之後每一張都算來不及
  EXPECT_GE(run([](int) { return 4.5; }, 20), 72 * 18);
  // 每張 2.0 ms：趕得上，一張都不算
  EXPECT_EQ(run([](int) { return 2.0; }, 20), 0);
  // 剛好等於門檻不算晚
  EXPECT_EQ(run([](int) { return k_late_ms; }, 20), 0);
  // 三成晚到算超標，兩成不算（比例跟雙顯卡的 budget_monitor_t 一樣是四分之一）
  EXPECT_GE(run([](int i) { return i % 10 < 3 ? 4.5 : 1.0; }, 20), 72 * 18);
  EXPECT_EQ(run([](int i) { return i % 10 < 2 ? 4.5 : 1.0; }, 20), 0);
  // 壞了幾秒又好了：結論跟著窗口走，不會卡在「來不及」
  {
    late_window_t w;
    bool slow = false;
    for (int i = 0; i < 72 * 5; ++i) {
      slow = w.on_picture(i / 72.0, 4.5);
    }
    EXPECT_TRUE(slow);
    for (int i = 72 * 5; i < 72 * 8; ++i) {
      slow = w.on_picture(i / 72.0, 1.0);
    }
    EXPECT_FALSE(slow);
    // reset 之後第一個窗口滿之前不算來不及
    w.reset();
    EXPECT_FALSE(w.on_picture(1000.0, 9.0));
  }
  // 中斷過（遊戲自己的向量接手、換擷取環：那幾秒沒有張數進來）：舊窗口的殘段與結論都不算，恢復後從頭量
  {
    late_window_t w;
    bool slow = false;
    for (int i = 0; i < 72 * 10; ++i) {
      slow = w.on_picture(i / 72.0, 4.5);
    }
    EXPECT_TRUE(slow);
    EXPECT_FALSE(w.restarted);
    // 隔 8 秒後每張都準時：第一張起就不算來不及；那一張要讓呼叫端知道中斷過（把累積的秒數歸零），之後的不用
    int slow_after = 0;
    for (int i = 0; i < 72 * 3; ++i) {
      slow_after += w.on_picture(18.0 + i / 72.0, 0.5) ? 1 : 0;
      EXPECT_EQ(w.restarted, i == 0);
    }
    EXPECT_EQ(slow_after, 0);
    // 遊戲自己的向量逐張交錯出現（每隔一張略過，間隔 1/36 秒）不算中斷：呼叫端累積的秒數不可以被一直歸零
    late_window_t alt;
    int restarts = 0;
    for (int i = 0; i < 36 * 20; ++i) {
      alt.on_picture(500.0 + i / 36.0, 4.5);
      restarts += alt.restarted ? 1 : 0;
    }
    EXPECT_EQ(restarts, 1);  // 只有第一張
    // 中斷前只有半秒的殘段（還沒有結論、但晚到的比例很高）：恢復後一張準時的不可以被那半秒結算成來不及
    late_window_t h;
    for (int i = 0; i < 36; ++i) {
      EXPECT_FALSE(h.on_picture(i / 72.0, 9.0));
    }
    EXPECT_FALSE(h.on_picture(30.0, 0.5));
    // 沒有中斷（張與張之間不到半秒）時照舊：半速 36 fps 也一樣算得出結論
    late_window_t s;
    bool half_slow = false;
    for (int i = 0; i < 36 * 5; ++i) {
      half_slow = s.on_picture(i / 36.0, 4.5);
    }
    EXPECT_TRUE(half_slow);
  }
}

TEST(VrMvDual, LumaRange) {
  // limited（16..235）與 full（0..255）換成同一個 0..1，信心門檻才是同一把尺；padding 不可以讀進來
  for (const bool full : {true, false}) {
    for (const double v : {0.0, 0.5, 1.0}) {
      eye_t e;
      e.fill(64, 64, full, [&](double, double) {
        return v;
      });
      EXPECT_NEAR(viple_mv_luma8(e.y.data(), e.pitch, 7, 7, full ? 1 : 0), v, 0.003) << "full=" << full;
    }
  }
}

TEST(VrMvDual, BudgetGapIsNotASecond) {
  budget_monitor_t m;
  double t = 0.0;
  for (int i = 0; i < 100; ++i) {  // 每次半速只撐 0.5 秒：湊不滿一個窗口，不累計
    EXPECT_LT(feed(m, t, 0.5, 9.0, false, 1000.0 / 72.0), 0.0);
    m.idle();
    t += 5.0;
  }
  EXPECT_EQ(m.mon.cost_bad_secs, 0);
}

TEST(VrMvDual, PictureCost) {
  EXPECT_DOUBLE_EQ(both_eyes_gpu_ms(2.0, 3.0, false), 3.0);  // 兩張卡同時做：取慢的
  EXPECT_DOUBLE_EQ(both_eyes_gpu_ms(2.0, 3.0, true), 5.0);  // 同一張卡照順序做：相加
  EXPECT_DOUBLE_EQ(both_eyes_gpu_ms(-1.0, 3.0, true), 3.0);  // 一眼量不到不會把另一眼扣掉
  EXPECT_DOUBLE_EQ(picture_cost_ms(3.0, 0.5, 0.4), 3.4);
  EXPECT_DOUBLE_EQ(picture_cost_ms(2.0, 5.0, 0.4), 5.4);
  EXPECT_DOUBLE_EQ(picture_cost_ms(both_eyes_gpu_ms(-1.0, -1.0, true), 1.0, 0.5), 1.5);  // 量不到 GPU 時間就看等待
}

TEST(VrMvDual, MergedGridGoesThroughTheCodec) {
  // 合併後的格子照既有的線上格式打得出來（頭盔端不必改）
  const auto g = eye_grid(2160, 2160, kMaxW, kMaxH);
  std::vector<viple_mv_cell_t> left(g.out_w * g.out_h, viple_mv_cell_t {40, 0, 1, 256});
  std::vector<viple_mv_cell_t> right(g.out_w * g.out_h, viple_mv_cell_t {-40, 8, 1, 256});
  const int w = g.out_w * 2;
  std::vector<int16_t> vx(w * g.out_h), vy(w * g.out_h);
  stats_t st;
  merge_eye(left.data(), 0, g.out_w, g.out_h, vx.data(), vy.data(), st);
  merge_eye(right.data(), 1, g.out_w, g.out_h, vx.data(), vy.data(), st);
  vr::mv_budget::controller_t budget;
  budget.set_rate(50000, 72, 0);
  std::vector<uint8_t> comp;
  uint16_t gw = 0, gh = 0;
  ASSERT_TRUE(vr::mv_codec::encode_budgeted(budget, 0, static_cast<uint16_t>(w), static_cast<uint16_t>(g.out_h), vr::mv_codec::k_flag_server_assist | vr::mv_codec::k_flag_head_rot_subtracted, vx.data(), vy.data(), comp, gw, gh));
  EXPECT_EQ(gw, w);
  EXPECT_EQ(gh, g.out_h);
  EXPECT_GT(comp.size(), 12u);
}
