/**
 * @file tests/unit/test_vr_dual_verify.cpp
 * @brief §DUAL-VERIFY：執行中核對第二張卡畫得對不對的純邏輯（縮圖比較、裁判、一次核對的狀態機、排程、耗時）。
 */
#include <functional>
#include <gtest/gtest.h>
#include <random>
#include <tools/linux_vr/dualgpu/viple_layer_verify.h>

using namespace viple_dual_verify;

namespace {
  struct Rgb {
    float r, g, b;
  };

  // 有紋理的「世界」：一面不重複的圖案牆。右眼看到的是左眼往左移 disparity 個縮圖像素
  Rgb wall(float u, float v) {
    auto h = [](int x, int y) {
      uint32_t n = (uint32_t) x * 374761393u + (uint32_t) y * 668265263u;
      n = (n ^ (n >> 13)) * 1274126177u;
      return (float) ((n ^ (n >> 16)) & 255u);
    };
    const int x = (int) std::floor(u / 6.f), y = (int) std::floor(v / 6.f);
    const float t = 40.f + h(x, y) * 0.6f;
    return {t, 40.f + h(x + 91, y) * 0.5f, 30.f + h(x, y + 57) * 0.4f};
  }

  using Paint = std::function<bool(float u, float v, Rgb &c)>;  // 世界座標上的東西（看板、缺塊）；回 true＝蓋上去

  constexpr float kDisp = 22.f;

  std::vector<uint8_t> image(bool right, const std::vector<Paint> &paints = {}, float gain = 1.f, int noise = 0, unsigned seed = 1) {
    std::vector<uint8_t> px((size_t) kThumb * kThumb * 4, 255);
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> nd(-noise, noise);
    for (int y = 0; y < kThumb; y++)
      for (int x = 0; x < kThumb; x++) {
        const float u = (float) x + (right ? kDisp : 0.f), v = (float) y;
        Rgb c = wall(u, v);
        for (auto &p : paints) p(u, v, c);
        uint8_t *q = &px[((size_t) y * kThumb + x) * 4];
        const float ch[3] = {c.b, c.g, c.r};
        for (int k = 0; k < 3; k++) q[k] = (uint8_t) std::clamp((int) std::lround(ch[k] * gain) + (noise ? nd(rng) : 0), 0, 255);
      }
    return px;
  }

  Planes planes(const std::vector<uint8_t> &px) {
    Planes p;
    to_planes(px.data(), true, p);
    return p;
  }

  bool inside(float u, float v, float x0, float y0, float x1, float y1) { return u >= x0 && u < x1 && v >= y0 && v < y1; }

  // 影片看板：有內容
  Paint video() {
    return [](float u, float v, Rgb &c) {
      if (!inside(u, v, 96, 96, 160, 144)) return false;
      const bool k = ((int) (u / 8) + (int) (v / 8)) & 1;
      c = k ? Rgb {230, 40, 40} : Rgb {30, 60, 220};
      return true;
    };
  }
  // 看板還在、影片沒有（空的灰色面板；旁邊本來就有一大塊同樣的灰色面板）
  Paint empty_panel() {
    return [](float u, float v, Rgb &c) {
      if (!inside(u, v, 96, 96, 160, 144)) return false;
      c = {110, 110, 110};
      return true;
    };
  }
  Paint grey_side_panel() {
    return [](float u, float v, Rgb &c) {
      if (!inside(u, v, 168, 80, 232, 160)) return false;
      c = {110, 110, 110};
      return true;
    };
  }

  FrameResult frame(const Planes &l, const Planes &ra, const Planes &rb, bool ref = true) {
    Planes a = l, b = ra, c = rb;
    uint32_t n = ref ? 0 : 1;
    return compare(a, b, c, n);
  }

  Outcome run(const std::function<FrameResult(int)> &fr, int *compared = nullptr, int *frames = nullptr) {
    Probe p;
    p.start();
    for (int i = 0; i < 2000 && !p.done(); i++) {
      if (p.tick()) break;
      p.add(fr(i));
    }
    if (compared) *compared = p.compared();
    if (frames) *frames = p.frames();
    return p.outcome();
  }
}  // namespace

TEST(VrDualVerifyDiff, IdenticalAndTinyNoiseAreTheSame) {
  const Planes a = planes(image(true)), n = planes(image(true, {}, 1.f, 4, 7));
  EXPECT_FALSE(diff(a, a).different);
  EXPECT_EQ(diff(a, a).worst, 0.f);
  EXPECT_FALSE(diff(a, n).different);  // 不同架構的取整誤差不算
}

TEST(VrDualVerifyDiff, SmallMissingBoardIsDifferent) {
  // 眼睛畫面約 3% 的看板（左右眼比對整場都漏掉的那種大小）
  const Planes a = planes(image(true, {video()})), b = planes(image(true, {empty_panel()}));
  const Diff d = diff(a, b);
  EXPECT_TRUE(d.different);
  EXPECT_GT(d.worst, kBlockDiff);
  EXPECT_GE(d.permille(), kBadPermille);
  EXPECT_LT(d.permille(), 100);
}

TEST(VrDualVerifyDiff, OneBlockIsNotEnoughTwoAre) {
  auto spot = [](float x1) -> Paint {
    return [x1](float u, float v, Rgb &c) {
      if (!inside(u - kDisp, v, 64, 64, x1, 80)) return false;
      c = {255, 255, 255};
      return true;
    };
  };
  const Planes a = planes(image(true));
  const Diff one = diff(a, planes(image(true, {spot(80)}))), two = diff(a, planes(image(true, {spot(96)})));
  EXPECT_EQ(one.bad, 1);
  EXPECT_FALSE(one.different);
  EXPECT_EQ(two.bad, 2);
  EXPECT_TRUE(two.different);
}

TEST(VrDualVerifyDiff, ColorOnlyDifferenceCounts) {
  std::vector<uint8_t> x((size_t) kThumb * kThumb * 4), y = x;
  for (size_t i = 0; i < x.size(); i += 4) {
    x[i] = 100, x[i + 1] = 100, x[i + 2] = 100;
    y[i] = 100, y[i + 1] = 84, y[i + 2] = 154;  // 亮度約略相同、偏紅
  }
  const Diff d = diff(planes(x), planes(y));
  EXPECT_LT(std::fabs(d.mean_a - d.mean_b), 2.f);
  EXPECT_TRUE(d.different);
}

TEST(VrDualVerifyDiff, BlankNeedsDarkAndFlat) {
  std::vector<uint8_t> k((size_t) kThumb * kThumb * 4, 0);
  EXPECT_TRUE(blank(planes(k)));
  for (int y = 100; y < 130; y++)
    for (int x = 100; x < 130; x++) k[((size_t) y * kThumb + x) * 4 + 1] = 200;  // 全黑裡有一盞燈
  EXPECT_FALSE(blank(planes(k)));
  EXPECT_FALSE(blank(planes(image(false))));
}

TEST(VrDualVerifyDiff, RgbaAndBgraGiveTheSamePlanes) {
  auto b = image(true), r = b;
  for (size_t i = 0; i < r.size(); i += 4) std::swap(r[i], r[i + 2]);
  Planes pb, pr;
  to_planes(b.data(), true, pb);
  to_planes(r.data(), false, pr);
  EXPECT_EQ(pb.y, pr.y);
  EXPECT_EQ(pb.cb, pr.cb);
  EXPECT_EQ(pb.cr, pr.cr);
}

TEST(VrDualVerifyReferee, MissingVideoOnSecondGpu) {
  // 旁邊就有一塊同樣的灰色面板：右眼的空面板在左眼也找得到（旁邊那一塊），要反過來看左眼的影片哪一張有
  const Planes l = planes(image(false, {grey_side_panel(), video()}));
  const Planes ok = planes(image(true, {grey_side_panel(), video()})), bad = planes(image(true, {grey_side_panel(), empty_panel()}));
  const Verdict v = referee(l, ok, bad, diff(ok, bad));
  EXPECT_EQ(v.side, 1) << "votes " << v.votes_a << ":" << v.votes_b << " looked " << v.looked;
  // 反過來：缺東西的是第一張卡
  const Verdict w = referee(l, bad, ok, diff(bad, ok));
  EXPECT_EQ(w.side, -1) << "votes " << w.votes_a << ":" << w.votes_b;
}

TEST(VrDualVerifyReferee, FirstGpuMissingAFlatObject) {
  // A 缺了一個純色的東西、露出後面有紋理的牆：有紋理的那份不可以因此贏
  Paint slab = [](float u, float v, Rgb &c) {
    if (!inside(u, v, 80, 80, 176, 176)) return false;
    c = {235, 235, 235};
    return true;
  };
  const Planes l = planes(image(false, {slab})), rb = planes(image(true, {slab})), ra = planes(image(true));
  EXPECT_EQ(referee(l, ra, rb, diff(ra, rb)).side, -1);
}

TEST(VrDualVerifyReferee, WholeEyeBlackOrMuchDarker) {
  const Planes l = planes(image(false)), ra = planes(image(true));
  const Planes black = planes(image(true, {}, 0.f)), dark = planes(image(true, {}, 0.54f));
  EXPECT_EQ(referee(l, ra, black, diff(ra, black)).side, 1);
  EXPECT_EQ(referee(l, ra, dark, diff(ra, dark)).side, 1);  // ACC 那種 0.54 倍
  EXPECT_EQ(referee(l, black, ra, diff(black, ra)).side, -1);
}

TEST(VrDualVerifyReferee, SmallUniformExposureGapIsUndecided) {
  // 兩張卡各自的自動曝光差一點：整張亮度差 12%。分不出誰該是對的
  const Planes l = planes(image(false)), ra = planes(image(true)), rb = planes(image(true, {}, 0.88f));
  const Diff d = diff(ra, rb);
  EXPECT_TRUE(d.different);
  const Verdict v = referee(l, ra, rb, d);
  EXPECT_TRUE(v.gain_only);
  EXPECT_EQ(v.side, 0);
  EXPECT_NEAR(v.gain, 0.88f, 0.03f);
}

TEST(VrDualVerifyReferee, NeitherLooksLikeTheLeftEye) {
  auto junk = [](float k) -> Paint {
    return [k](float u, float v, Rgb &c) {
      if (!inside(u, v, 96, 96, 160, 144)) return false;
      const int q = ((int) (u * k) ^ (int) (v * k)) & 63;
      c = {(float) q * 4, 255.f - (float) q * 4, k * 40};
      return true;
    };
  };
  const Planes l = planes(image(false, {video()})), ra = planes(image(true, {junk(1.3f)})), rb = planes(image(true, {junk(2.1f)}));
  EXPECT_EQ(referee(l, ra, rb, diff(ra, rb)).side, 0);
}

TEST(VrDualVerifyReferee, RightEdgeWithoutCounterpartIsNotVoted) {
  // 只有右眼看得到的右緣（左眼畫面裡沒有）：不可以拿來判
  Paint edge = [](float u, float v, Rgb &c) {
    if (!inside(u, v, 262, 64, 280, 192)) return false;
    c = {250, 250, 250};
    return true;
  };
  const Planes l = planes(image(false)), ra = planes(image(true)), rb = planes(image(true, {edge}));
  const Diff d = diff(ra, rb);
  ASSERT_TRUE(d.different);
  EXPECT_EQ(referee(l, ra, rb, d).side, 0);
}

namespace {
  // 有遠近的場景：牆在 kDisp，東西各有自己的視差。who：0＝左眼、1＝第一張卡的右眼、2＝第二張卡的右眼
  enum Wall { Random, Smooth, Tiles };
  enum Tex { Flat, Checker, Text };
  struct Obj {
    float x, y, w, h, extra;  // x：左眼裡的位置；extra：比牆多多少視差（比較近）
    Tex tex = Checker;
    bool in[3] = {true, true, true};
  };

  Rgb wall_of(Wall k, float u, float v) {
    if (k == Random) return wall(u, v);
    if (k == Tiles) return ((int) std::floor(u / 12) + (int) std::floor(v / 12)) & 1 ? Rgb {150, 150, 150} : Rgb {90, 90, 90};
    float q = 0;
    for (int o = 1; o < 4; o++) q += std::sin(u * 0.03f * o + 3) + std::cos(v * 0.04f * o + 6);
    return {90 + q * 8, 88 + q * 7, 80 + q * 6};
  }

  Rgb tex_of(Tex t, float u, float v) {
    if (t == Flat) return {200, 170, 140};
    if (t == Checker) return ((int) (u / 8) + (int) (v / 8)) & 1 ? Rgb {230, 40, 40} : Rgb {30, 60, 220};
    return ((int) (u / 3) + (int) (v / 4)) & 1 ? Rgb {245, 245, 245} : Rgb {20, 20, 30};
  }

  Planes view(int who, Wall k, const std::vector<Obj> &objs, const std::function<float(float)> &tone = {}, float scale = 1.f, int noise = 0, unsigned seed = 1) {
    std::vector<uint8_t> px((size_t) kThumb * kThumb * 4, 255);
    std::mt19937 rng(seed);
    for (int y = 0; y < kThumb; y++)
      for (int x = 0; x < kThumb; x++) {
        Rgb c = wall_of(k, (float) x + (who ? kDisp : 0.f), (float) y);
        for (auto &o : objs) {
          const float u = (float) x + (who ? kDisp + o.extra : 0.f);
          if (o.in[who] && inside(u, (float) y, o.x, o.y, o.x + o.w, o.y + o.h)) c = tex_of(o.tex, u, (float) y);
        }
        const float ch[3] = {c.b * scale, c.g * scale, c.r * scale};
        for (int i = 0; i < 3; i++) {
          const float q = (tone ? tone(ch[i]) : ch[i]) + (noise ? (float) (rng() % (unsigned) (2 * noise + 1)) - (float) noise : 0.f);
          px[((size_t) y * kThumb + x) * 4 + i] = (uint8_t) std::clamp((int) std::lround(q), 0, 255);
        }
      }
    return planes(px);
  }

  /// 有一張卡沒畫 o 時裁判的結論：a＝第一張卡缺、b＝第二張卡少畫
  struct Sides {
    int a, b;
  };
  Sides lacks(Wall k, const Obj &o, int noise = 0) {
    const Planes l = view(0, k, {o}, {}, 1.f, noise, 1), with = view(1, k, {o}, {}, 1.f, noise, 2), without = view(1, k, {}, {}, 1.f, noise, 2);
    return {frame(l, without, with).v.side, frame(l, with, without).v.side};
  }

  // 遊戲的曝光：線性倍率乘在色調曲線（ACES 近似）與 sRGB 之前
  std::function<float(float)> film(float k) {
    return [k](float q) {
      const float x = std::pow(q / 255.f, 2.2f) * 2.f * k, y = x * (2.51f * x + 0.03f) / (x * (2.43f * x + 0.59f) + 0.14f);
      return 255.f * std::pow(std::clamp(y, 0.f, 1.f), 1.f / 2.2f);
    };
  }
}  // namespace

TEST(VrDualVerifyReferee, NearObjectsNeverFlipTheVerdict) {
  // 比牆近的東西：它旁邊的牆左眼看得到、有畫它的那張右眼被擋住、沒畫它的那張露出來。這條牆不可以讓沒畫的那張贏
  int decided = 0;
  for (Wall k : {Random, Smooth, Tiles})
    for (Tex t : {Flat, Checker, Text})
      for (float w : {20.f, 24.f, 32.f, 48.f})
        for (float e : {8.f, 12.f, 18.f, 28.f}) {
          const Obj o {100, 96, w, 64, e, t};
          const auto [a, b] = lacks(k, o);
          EXPECT_LE(a, 0) << "wall " << k << " tex " << t << " w " << w << " extra " << e;
          EXPECT_GE(b, 0) << "wall " << k << " tex " << t << " w " << w << " extra " << e;
          decided += (a != 0) + (b != 0);
        }
  EXPECT_GT(decided, 50);  // 不可以靠全部不判來過關（共 288 個）
}

TEST(VrDualVerifyReferee, SameDepthObjectsAreDecidedOnEveryWall) {
  // 重複圖案的牆（磁磚）有好幾個一樣好的位移；低對比的牆量不到位移
  for (Wall k : {Random, Smooth, Tiles})
    for (Tex t : {Flat, Checker, Text})
      for (float w : {32.f, 48.f, 80.f})
        for (int noise : {0, 2}) {
          const Obj o {100, 96, w, 64, 0, t};
          const auto [a, b] = lacks(k, o, noise);
          EXPECT_EQ(a, -1) << "wall " << k << " tex " << t << " w " << w << " noise " << noise;
          EXPECT_EQ(b, 1) << "wall " << k << " tex " << t << " w " << w << " noise " << noise;
        }
}

TEST(VrDualVerifyReferee, NearObjectThatLooksDifferentInEachEye) {
  // 手、槍這種很近的東西，兩眼看到的樣子差很多，在右眼對不上左眼。第一張卡缺它的時候，只剩旁邊露出來的牆對得上
  for (float w : {24.f, 32.f, 48.f})
    for (float e : {12.f, 20.f, 28.f}) {
      const Obj left {100, 96, w * 1.2f, 64, e, Text, {true, false, false}}, right {100, 96, w, 64, e, Flat, {false, false, true}};
      const Planes l = view(0, Random, {left, right}), ra = view(1, Random, {left, right}), rb = view(2, Random, {left, right});
      EXPECT_LE(frame(l, ra, rb).v.side, 0) << "w " << w << " extra " << e;
    }
}

TEST(VrDualVerifyReferee, NearObjectPartlyOutsideTheLeftEye) {
  // 右緣的近物在左眼已經出了畫面：左眼看得到後面的牆，不代表右眼也該看得到
  for (float x : {216.f, 230.f, 250.f, 262.f})
    for (float e : {12.f, 20.f, 28.f}) EXPECT_LE(lacks(Random, {x, 60, 48, 90, e, Text}).a, 0) << "x " << x << " extra " << e;
}

TEST(VrDualVerifyReferee, ExposureGapThroughAToneCurveIsUndecided) {
  // 曝光差的是線性倍率，過了色調曲線之後亮部暗部的倍率不同，單一個倍率對不齊
  for (Wall k : {Random, Smooth})
    for (float g : {0.7f, 0.8f, 1.25f, 1.5f}) {
      const Obj o {60, 40, 90, 60, 2, Flat};
      const FrameResult f = frame(view(0, k, {o}, film(1)), view(1, k, {o}, film(1)), view(2, k, {o}, film(g)));
      EXPECT_TRUE(f.d.different) << "wall " << k << " gain " << g;
      EXPECT_TRUE(f.v.gain_only) << "wall " << k << " gain " << g << " bad " << f.v.looked;
      EXPECT_EQ(f.v.side, 0);
    }
}

TEST(VrDualVerifyReferee, MissingPanelIsStillSeenThroughAnExposureGap) {
  for (Wall k : {Random, Smooth})
    for (float g : {0.8f, 1.25f})
      for (bool a_lacks : {false, true}) {
        Obj o {90, 80, 64, 64, 0, Checker};
        o.in[a_lacks ? 1 : 2] = false;
        EXPECT_EQ(frame(view(0, k, {o}, film(1)), view(1, k, {o}, film(1)), view(2, k, {o}, film(g))).v.side, a_lacks ? -1 : 1) << "wall " << k << " gain " << g;
      }
}

TEST(VrDualVerifyReferee, DarkSceneWithABlackRightEye) {
  // 平均亮度約 6：右眼整張全黑也只差 6，不放大就會當成一樣
  const Planes l = view(0, Random, {}, {}, 0.06f), ra = view(1, Random, {}, {}, 0.06f), k = planes(std::vector<uint8_t>((size_t) kThumb * kThumb * 4, 0));
  ASSERT_LT(mean_of(ra.y), 7.f);
  const FrameResult f = frame(l, ra, k);
  EXPECT_TRUE(f.d.different);
  EXPECT_EQ(f.v.side, 1);
  EXPECT_FALSE(frame(l, ra, ra).d.different);
  EXPECT_FALSE(frame(l, ra, view(2, Random, {}, {}, 0.06f, 1, 3)).d.different);  // 取整誤差放大之後仍然不算
}

TEST(VrDualVerifyReferee, KnownLimitRightEyeOnlyContent) {
  // 先天分不出來的：只有右眼才有的 HUD，第一張卡缺了，會判成第二張卡畫錯。12-18 使用者決定：內容不同不停分眼（§DUAL-VERIFY-HARD）
  EXPECT_EQ(frame(view(0, Random, {{120, 96, 64, 48, 0, Text, {false, false, true}}}), view(1, Random, {}), view(2, Random, {{120, 96, 64, 48, 0, Text, {false, false, true}}})).v.side, 1);
}

TEST(VrDualVerifyProbe, MovingPanelsEndWithTheRightOutcome) {
  auto go = [](Wall k, float e, bool a_lacks) {
    std::vector<FrameResult> fs;
    for (int i = 0; i < kWindow * (1 + kFlatWindows); i++) {
      if (i % kRefereeEvery) {
        fs.push_back(fs.back());
        fs.back().refereed = false;
        continue;
      }
      Obj o {100 + 10 * std::sin((float) i * 0.1f), 96, 48, 64, e, Checker};
      o.in[a_lacks ? 1 : 2] = false;
      fs.push_back(frame(view(0, k, {o}, {}, 1.f, 1, (unsigned) i), view(1, k, {o}, {}, 1.f, 1, (unsigned) i + 999), view(2, k, {o}, {}, 1.f, 1, (unsigned) i + 999)));
    }
    return run([&](int i) { return fs[(size_t) std::min<int>(i, (int) fs.size() - 1)]; });
  };
  for (Wall k : {Random, Smooth, Tiles}) {
    EXPECT_EQ(go(k, 0, false), Outcome::SecondWrong) << "wall " << k;
    EXPECT_EQ(go(k, 0, true), Outcome::FirstStale) << "wall " << k;
    for (float e : {12.f, 28.f}) {
      EXPECT_NE(go(k, e, true), Outcome::SecondWrong) << "wall " << k << " extra " << e;
      EXPECT_NE(go(k, e, false), Outcome::FirstStale) << "wall " << k << " extra " << e;
    }
  }
}

TEST(VrDualVerifyProbe, CaptureOutageIsAnInterruptionNotAVerdict) {
  FrameResult hi;
  hi.ok = true, hi.d.different = true, hi.d.energy = 10, hi.refereed = true, hi.v.side = 1;
  Probe p;
  p.start();
  for (int i = 0; i < 40; i++) p.tick(), p.add(hi);
  for (int i = 0; i < kGapFrames - 1; i++) EXPECT_FALSE(p.tick(false));
  EXPECT_FALSE(p.tick(true));  // 剛好恢復：接著比
  for (int i = 0; i < kGapFrames - 1; i++) EXPECT_FALSE(p.tick(false));
  EXPECT_TRUE(p.tick(false));
  EXPECT_EQ(p.outcome(), Outcome::NotPossible);
  EXPECT_TRUE(p.interrupted());
  Probe q;  // 有擷取、但一直比不成：才是「核對不了」
  q.start();
  while (!q.tick()) {}
  EXPECT_FALSE(q.interrupted());
}

TEST(VrDualVerifyProbe, SameEndsAfterThreeFrames) {
  const Planes l = planes(image(false)), r = planes(image(true));
  const FrameResult f = frame(l, r, r);
  int n = 0;
  EXPECT_EQ(run([&](int) { return f; }, &n), Outcome::Same);
  EXPECT_EQ(n, kSameStreak);
}

TEST(VrDualVerifyProbe, ConvergesLikeTaa) {
  // 第一張卡的右眼從空的歷史開始，每幀混 8%（TAA）
  const Planes l = planes(image(false)), rb = planes(image(true));
  std::vector<FrameResult> fs;
  for (int i = 0; i < 150; i++) {
    const float k = 1.f - std::pow(0.92f, (float) (i + 1));
    fs.push_back(frame(l, planes(image(true, {}, k)), rb, i % kRefereeEvery == 0));
  }
  int n = 0;
  EXPECT_EQ(run([&](int i) { return fs[(size_t) std::min(i, 149)]; }, &n), Outcome::Converged);
  EXPECT_GT(n, 10);
  EXPECT_LT(n, kMaxFrames);
}

TEST(VrDualVerifyProbe, SecondWrongWhenItStaysHighAndBothDirections) {
  const Planes l = planes(image(false, {video()})), ok = planes(image(true, {video()})), bad = planes(image(true, {empty_panel()}));
  const FrameResult wrong = frame(l, ok, bad), stale = frame(l, bad, ok);
  int n = 0;
  auto every = [&](const FrameResult &f) {
    return [&f](int i) {
      FrameResult x = f;
      x.refereed = i % kRefereeEvery == 0;
      return x;
    };
  };
  EXPECT_EQ(run(every(wrong), &n), Outcome::SecondWrong);
  EXPECT_EQ(n, kWindow * (1 + kFlatWindows));
  EXPECT_EQ(run(every(stale)), Outcome::FirstStale);
}

TEST(VrDualVerifyProbe, UndecidedRefereeIsUnsure) {
  const Planes l = planes(image(false)), ra = planes(image(true)), rb = planes(image(true, {}, 0.88f));
  const FrameResult f = frame(l, ra, rb);
  EXPECT_EQ(run([&](int) { return f; }), Outcome::Unsure);
  // 裁判的票一半一半
  FrameResult g = f;
  g.v.gain_only = false;
  EXPECT_EQ(run([&](int i) {
    g.v.side = i % 2 ? 1 : -1;
    return g;
  }),
    Outcome::Unsure);
}

TEST(VrDualVerifyProbe, StillShrinkingAtTheLimitIsUnsure) {
  // 每個視窗都比上一個小 20%，但到上限還沒追上：不可以下結論，就算裁判說 B 錯
  EXPECT_EQ(run([&](int i) {
    FrameResult f;
    f.ok = true;
    f.d.different = true;
    f.d.bad = 20;
    f.d.energy = 40.f * std::pow(0.8f, (float) (i / kWindow));
    f.refereed = true;
    f.v.side = 1;
    return f;
  }),
    Outcome::Unsure);
}

TEST(VrDualVerifyProbe, OccasionalNoiseConverges) {
  FrameResult same, noisy;
  same.ok = noisy.ok = true;
  noisy.d.different = true, noisy.d.bad = 2, noisy.d.energy = 0.3f;
  EXPECT_EQ(run([&](int i) { return i % 5 == 1 ? noisy : same; }), Outcome::Converged);
}

TEST(VrDualVerifyProbe, BlankOrMissingFramesNeverDecide) {
  const Planes k = planes(std::vector<uint8_t>((size_t) kThumb * kThumb * 4, 0));
  const FrameResult f = frame(k, k, k);
  int n = 0, t = 0;
  EXPECT_EQ(run([&](int) { return f; }, &n, &t), Outcome::NotPossible);
  EXPECT_EQ(n, 0);
  EXPECT_EQ(t, kArmFrames);
  FrameResult bad;  // 第二張卡逾時：沒有縮圖
  bad.d.different = true, bad.refereed = true, bad.v.side = 1;
  EXPECT_EQ(run([&](int) { return bad; }), Outcome::NotPossible);
  // 比到一半就再也比不成
  FrameResult hi;
  hi.ok = true, hi.d.different = true, hi.d.energy = 10, hi.refereed = true, hi.v.side = 1;
  EXPECT_EQ(run([&](int i) { return i < 40 ? hi : bad; }), Outcome::NotPossible);
}

TEST(VrDualVerifySched, StartWaitsForContent) {
  Sched s;
  uint64_t t = 100 * kSec;
  for (int i = 0; i < 30; i++, t += kSec) {
    s.watch(t, true, 10);
    EXPECT_EQ(s.poll(t), Why::None);
  }
  const uint64_t c = t;
  s.watch(c, false, 300);
  EXPECT_EQ(s.poll(c + kStartNs - 1), Why::None);
  EXPECT_EQ(s.poll(c + kStartNs), Why::Start);
}

namespace {
  // 開場那一次已經做完的排程
  Sched started(uint64_t &t, Outcome o = Outcome::Same, int compared = 3, double slow = 1.0) {
    Sched s;
    t = 1000 * kSec;
    s.watch(t, false, 300);
    t += kStartNs;
    s.begun(s.poll(t));
    s.ended(t, o, compared, slow);
    return s;
  }
}  // namespace

TEST(VrDualVerifySched, PeriodGrowsWithPassesUpToTheLimit) {
  uint64_t t = 0;
  Sched s = started(t);
  uint64_t last = 0;
  for (int i = 0; i < 12; i++) {
    const uint64_t p = s.period();
    EXPECT_GE(p, last);
    EXPECT_LE(p, kPeriodMaxNs);
    last = p;
    EXPECT_EQ(s.poll(t + p - 1), Why::None);
    EXPECT_EQ(s.poll(t + p), Why::Periodic);
    t += p;
    s.begun(Why::Periodic);
    s.ended(t, Outcome::Same, 3, 1.0);
  }
  EXPECT_EQ(last, kPeriodMaxNs);
}

TEST(VrDualVerifySched, SlowConvergingGameGoesStraightToTheLongPeriod) {
  uint64_t t = 0;
  EXPECT_EQ(started(t, Outcome::Converged, kSlowConverge).period(), kPeriodMaxNs);
  EXPECT_EQ(started(t, Outcome::Converged, kSlowConverge - 1).period(), kPeriodNs);
}

TEST(VrDualVerifySched, TwoWrongRoundsInARowConfirm) {
  uint64_t t = 0;
  Sched s = started(t, Outcome::SecondWrong, 90);
  EXPECT_EQ(s.poll(t + kRetryNs - 1), Why::None);
  s.request(t + 1);  // 第二輪排好了：要求不可以讓它提早
  EXPECT_EQ(s.poll(t + kRetryNs - 1), Why::None);
  EXPECT_EQ(s.poll(t + kRetryNs), Why::Retry);
  t += kRetryNs;
  s.begun(Why::Retry);
  EXPECT_TRUE(s.ended(t, Outcome::SecondWrong, 90, 1.0));
  EXPECT_TRUE(s.halted());
}

TEST(VrDualVerifySched, AnythingElseBetweenTheRoundsStartsOver) {
  for (Outcome mid : {Outcome::Same, Outcome::Converged, Outcome::FirstStale, Outcome::NotPossible}) {
    uint64_t t = 0;
    Sched s = started(t, Outcome::SecondWrong, 90);
    t += kRetryNs;
    s.begun(Why::Retry);
    EXPECT_FALSE(s.ended(t, mid, 90, 1.0));
    t += kHaltReqGapNs;
    s.begun(Why::Request);
    EXPECT_FALSE(s.ended(t, Outcome::SecondWrong, 90, 1.0)) << "outcome " << (int) mid;
  }
}

// 2026-12-20 注入測試：第一輪判第二張卡畫錯，複核那一輪分不出來（差異還在）。以前就此停止，現在再複核
TEST(VrDualVerifySched, UnsureRecheckKeepsTheFirstRoundAndTriesAgain) {
  uint64_t t = 0;
  Sched s = started(t, Outcome::SecondWrong, 90);
  t += kRetryNs;
  s.begun(Why::Retry);
  EXPECT_FALSE(s.ended(t, Outcome::Unsure, 90, 1.0));
  EXPECT_FALSE(s.halted());
  EXPECT_EQ(s.poll(t + kRetryNs - 1), Why::None);
  EXPECT_EQ(s.poll(t + kRetryNs), Why::Retry);
  t += kRetryNs;
  s.begun(Why::Retry);
  EXPECT_TRUE(s.ended(t, Outcome::SecondWrong, 90, 1.0));  // 第一輪加這一輪
  EXPECT_TRUE(s.halted());
}

TEST(VrDualVerifySched, UnsureRecheckGivesUpAfterTheLimit) {
  uint64_t t = 0;
  Sched s = started(t, Outcome::SecondWrong, 90);
  for (int i = 0; i < viple_dual_verify::kUnsureRetries; i++) {
    t += kRetryNs;
    s.begun(Why::Retry);
    EXPECT_FALSE(s.ended(t, Outcome::Unsure, 90, 1.0));
    EXPECT_FALSE(s.halted()) << i;
  }
  t += kRetryNs;
  s.begun(Why::Retry);
  EXPECT_FALSE(s.ended(t, Outcome::Unsure, 90, 1.0));
  EXPECT_TRUE(s.halted());  // 一直分不出來：照舊停止
  // 複核中出現「一樣」就從頭算
  uint64_t t2 = 0;
  Sched s2 = started(t2, Outcome::SecondWrong, 90);
  t2 += kRetryNs;
  s2.begun(Why::Retry);
  EXPECT_FALSE(s2.ended(t2, Outcome::Unsure, 90, 1.0));
  t2 += kRetryNs;
  s2.begun(Why::Retry);
  EXPECT_FALSE(s2.ended(t2, Outcome::Same, 90, 1.0));
  t2 += kPeriodNs;
  s2.begun(Why::Periodic);
  EXPECT_FALSE(s2.ended(t2, Outcome::SecondWrong, 90, 1.0));
}

TEST(VrDualVerifySched, UndecidedStopsEverythingButDistantRequests) {
  for (Outcome o : {Outcome::FirstStale, Outcome::Unsure}) {
    uint64_t t = 0;
    Sched s = started(t, o, 90);
    EXPECT_FALSE(s.halted());  // 開場那一次分不出來：剛進遊戲什麼都還在變，下一次照常再做一次
    EXPECT_EQ(s.poll(t + kPeriodNs), Why::Periodic);
    t += kPeriodNs;
    s.begun(Why::Periodic);
    s.ended(t, o, 90, 1.0);
    EXPECT_TRUE(s.halted());
    EXPECT_EQ(s.poll(t + 10 * kPeriodMaxNs), Why::None);
    EXPECT_FALSE(s.request(t + kHaltReqGapNs - 1));
    EXPECT_EQ(s.poll(t + kHaltReqGapNs - 1), Why::None);
    EXPECT_TRUE(s.request(t + kHaltReqGapNs));
    EXPECT_EQ(s.poll(t + kHaltReqGapNs), Why::Request);
  }
}

TEST(VrDualVerifySched, RequestRunsSoonButNotBackToBack) {
  uint64_t t = 0;
  Sched s = started(t);
  EXPECT_TRUE(s.request(t + kSec));
  EXPECT_EQ(s.poll(t + kSec), Why::None);
  EXPECT_EQ(s.poll(t + kReqGapNs), Why::Request);
  s.begun(Why::Request);
  s.ended(t + kReqGapNs, Outcome::Same, 3, 1.0);
  EXPECT_EQ(s.poll(t + 3 * kReqGapNs), Why::None);  // 一次要求只做一次
}

TEST(VrDualVerifySched, NoticeableStutterTwiceStopsThePeriodicOnes) {
  uint64_t t = 0;
  Sched s = started(t, Outcome::Same, 3, 1.3);
  EXPECT_FALSE(s.periodic_off());
  s.begun(Why::Periodic);
  s.ended(t += kPeriodNs, Outcome::Same, 3, 1.05);  // 中間一次不慢：重算
  s.begun(Why::Periodic);
  s.ended(t += kPeriodNs, Outcome::Same, 3, 1.3);
  EXPECT_FALSE(s.periodic_off());
  s.begun(Why::Periodic);
  s.ended(t += kPeriodNs, Outcome::Same, 3, 1.2);
  EXPECT_TRUE(s.periodic_off());
  EXPECT_EQ(s.poll(t + 5 * kPeriodMaxNs), Why::None);
  EXPECT_TRUE(s.request(t + kPeriodNs));
  EXPECT_EQ(s.poll(t + kPeriodNs), Why::Request);  // 換場景與 server 要求照做
}

TEST(VrDualVerifySched, SceneChangeByDrawsAndByBlackScreen) {
  uint64_t t = 0;
  Sched s = started(t);
  auto feed = [&](double draws, int n) {
    for (int i = 0; i < n; i++) s.watch(t += kSec, false, draws);
  };
  feed(400, 10);  // 轉頭造成的變化：不到一倍
  EXPECT_EQ(s.poll(t + kSceneGapNs), Why::None);
  for (int i = 0; i < 20; i++) s.watch(t += kSec, false, i % 2 ? 200 : 900);  // 一直跳、沒有穩定
  EXPECT_EQ(s.poll(t + kSceneGapNs), Why::None);
  feed(900, kSceneSamples);
  EXPECT_EQ(s.poll(t), Why::Scene);
  s.begun(Why::Scene);
  s.ended(t, Outcome::Same, 3, 1.0);
  s.watch(t += kSec, true, 5);  // 眨一下的全黑不算
  feed(900, kSceneSamples);
  EXPECT_EQ(s.poll(t + kSceneGapNs * 4), Why::None);
  s.watch(t += kSec, true, 5), s.watch(t += kSec, true, 5);
  feed(900, kSceneSamples - 1);
  EXPECT_EQ(s.poll(t + kSceneGapNs * 4), Why::None);
  feed(900, 1);
  EXPECT_EQ(s.poll(t), Why::None);  // 通過過一次，間隔已經加倍；黑畫面不重設
  EXPECT_EQ(s.poll(t + 2 * kSceneGapNs), Why::Scene);
}

TEST(VrDualVerifySched, SceneNeedsTheGapAndBacksOff) {
  uint64_t t = 0;
  Sched s = started(t);
  const uint64_t end = t;
  for (int i = 0; i < kSceneSamples; i++) s.watch(t += kSec, false, 900);
  EXPECT_EQ(s.poll(end + kSceneGapNs - 1), Why::None);
  EXPECT_EQ(s.poll(end + kSceneGapNs), Why::Scene);
  t = end + kSceneGapNs;
  s.begun(Why::Scene);
  s.ended(t, Outcome::Same, 3, 1.0);
  const uint64_t end2 = t;
  for (int i = 0; i < kSceneSamples; i++) s.watch(t += kSec, false, 300);
  EXPECT_EQ(s.poll(end2 + kSceneGapNs), Why::None);
  EXPECT_EQ(s.poll(end2 + 2 * kSceneGapNs), Why::Scene);
}

TEST(VrDualVerifySched, FrequentFadesDoNotKeepChecking) {
  // 每 45 秒淡出一次的遊戲跑一小時；後者每次都會頓、又要 28 幀才追得上
  auto hour = [](Outcome o, int frames, double slow) {
    Sched s;
    int n = 0;
    for (uint64_t i = 1; i <= 3600; i++) {
      s.watch(i * kSec, i % 45 < 2, 300);
      const Why w = s.poll(i * kSec);
      if (w == Why::None) continue;
      s.begun(w);
      s.ended(i * kSec, o, frames, slow);
      n++;
    }
    return n;
  };
  EXPECT_LE(hour(Outcome::Same, 3, 1.0), 22);
  EXPECT_LE(hour(Outcome::Converged, 28, 1.7), 20);
  EXPECT_GE(hour(Outcome::Converged, 28, 1.7), 5);
}

TEST(VrDualVerifySched, SceneChecksSlowDownWhenTheyAreNoticeable) {
  uint64_t t = 0;
  Sched s = started(t, Outcome::Converged, kSlowConverge);
  EXPECT_EQ(s.scene_gap(), kPeriodNs);
  Sched f = started(t);
  EXPECT_EQ(f.scene_gap(), kSceneGapNs);
}

TEST(VrDualVerifySched, InterruptedCheckIsDoneAgain) {
  uint64_t t = 0;
  Sched s = started(t, Outcome::SecondWrong, 90);
  for (int i = 0; i < 5; i++) {  // 重連很多次的場次：不可以算成「這款遊戲核對不了」
    const Why w = s.poll(t += kReqGapNs);
    ASSERT_EQ(w, Why::Retry);
    s.begun(w);
    EXPECT_FALSE(s.ended(t, Outcome::NotPossible, 0, 1.0, true));
    EXPECT_FALSE(s.halted());
    EXPECT_EQ(s.poll(t + kReqGapNs - 1), Why::None);
  }
  s.begun(s.poll(t += kReqGapNs));
  EXPECT_TRUE(s.ended(t, Outcome::SecondWrong, 90, 1.0));  // 第一輪的結果還在，補做的算第二輪
}

TEST(VrDualVerifySched, GivesUpAfterRepeatedNotPossible) {
  uint64_t t = 0;
  Sched s = started(t, Outcome::NotPossible, 0);
  EXPECT_FALSE(s.halted());
  s.begun(Why::Periodic);
  s.ended(t += kPeriodNs, Outcome::NotPossible, 0, 1.0);
  EXPECT_TRUE(s.halted());
}

TEST(VrDualVerifyPace, MeasuresExtraTime) {
  Pace p;
  uint64_t t = kSec;
  for (int i = 0; i < 100; i++) p.frame(t += 11'000'000, false);
  p.start();
  for (int i = 0; i < 10; i++) p.frame(t += 16'500'000, true);
  EXPECT_NEAR(p.ratio(), 1.5, 0.01);
  EXPECT_NEAR(p.extra_ms(), 55.0, 0.1);
  EXPECT_NEAR(p.base_ms(), 11.0, 0.01);
  Pace q;  // 還沒量到平常的：不可以算出倍率
  q.start();
  q.frame(t += 1, true), q.frame(t += 50'000'000, true);
  EXPECT_EQ(q.ratio(), 0.0);
}

TEST(VrDualVerifyProto, ResultCarriesTheNumbers) {
  const auto m = viple_vr_ipc::make_verify_result(77, Outcome::SecondWrong, 143, 31, 91, "x");
  uint32_t o = 0, w = 0, p = 0, f = 0;
  viple_vr_ipc::verify_result_fields(m, &o, &w, &p, &f);
  EXPECT_EQ(o, (uint32_t) Outcome::SecondWrong);
  EXPECT_EQ(w, 143u);
  EXPECT_EQ(p, 31u);
  EXPECT_EQ(f, 91u);
}

// §DUAL-VERIFY-HARD（12-18 使用者決定）：內容不同不是停分眼的理由；只有第二張卡的右眼空白或凍住才是明確故障
namespace {
  Paint moving_box(int i) {
    return [i](float u, float v, Rgb &c) {
      const float x0 = 60.f + (float) ((i * 3) % 120);
      if (!inside(u, v, x0, 90, x0 + 40, 150)) return false;
      const bool k = ((int) (u / 6) + (int) (v / 6)) & 1;
      c = k ? Rgb {240, 220, 30} : Rgb {20, 30, 200};
      return true;
    };
  }

  /// 轉頭：整面牆跟著平移（每幀 3 個縮圖像素）
  Paint pan(int i) {
    return [i](float u, float v, Rgb &c) {
      c = wall(u + 3.f * (float) i, v);
      return true;
    };
  }

  /// 跑完一次核對，回 Probe（看結論與 hard_fault）
  Probe run_probe(const std::function<FrameResult(int)> &fr) {
    Probe p;
    p.start();
    for (int i = 0; i < 2000 && !p.done(); i++) {
      if (p.tick()) break;
      p.add(fr(i));
    }
    return p;
  }
}  // namespace

TEST(VrDualVerifyHard, BlankSecondEyeIsAHardFault) {
  std::vector<uint8_t> grey((size_t) kThumb * kThumb * 4, 255);
  for (size_t i = 0; i < grey.size(); i += 4) grey[i] = grey[i + 1] = grey[i + 2] = 90;
  const Planes g = planes(grey);
  const Probe p = run_probe([&](int i) {
    return frame(planes(image(false, {moving_box(i)})), planes(image(true, {moving_box(i)})), g, i % kRefereeEvery == 0);
  });
  EXPECT_EQ(p.outcome(), Outcome::SecondWrong);
  ASSERT_NE(p.hard_fault(), nullptr);
  EXPECT_STREQ(p.hard_fault(), "blank");
}

TEST(VrDualVerifyHard, FrozenSecondEyeIsAHardFault) {
  // 第二張卡沒畫唯一會動的東西（頭不動）：右眼是靜止的世界，也算凍住
  const Probe only_mover = run_probe([&](int i) {
    return frame(planes(image(false, {moving_box(i)})), planes(image(true, {moving_box(i)})), planes(image(true)), i % kRefereeEvery == 0);
  });
  ASSERT_NE(only_mover.hard_fault(), nullptr);
  EXPECT_STREQ(only_mover.hard_fault(), "frozen");
  const Planes stuck = planes(image(true, {pan(0)}));
  const Probe p = run_probe([&](int i) {
    return frame(planes(image(false, {pan(i)})), planes(image(true, {pan(i)})), stuck, i % kRefereeEvery == 0);
  });
  ASSERT_NE(p.hard_fault(), nullptr) << "outcome " << (int) p.outcome();
  EXPECT_STREQ(p.hard_fault(), "frozen");
  EXPECT_EQ(p.outcome(), Outcome::SecondWrong);
}

TEST(VrDualVerifyHard, ContentDifferencesAreNotHardFaults) {
  // 第二張卡少畫一個不動的東西、或只有右眼才有的東西：都不是明確故障（場景裡有東西在動，第二張卡也跟著動）
  const Probe missing = run_probe([&](int i) {
    return frame(planes(image(false, {moving_box(i), video()})), planes(image(true, {moving_box(i), video()})), planes(image(true, {moving_box(i)})), i % kRefereeEvery == 0);
  });
  EXPECT_EQ(missing.hard_fault(), nullptr);
  const Probe hud = run_probe([&](int i) {
    return frame(planes(image(false, {moving_box(i)})), planes(image(true, {moving_box(i)})), planes(image(true, {moving_box(i), video()})), i % kRefereeEvery == 0);
  });
  EXPECT_EQ(hud.hard_fault(), nullptr);
  // 兩張卡一樣、場景不動：沒有變化可看，也不是凍住
  const Probe still = run_probe([&](int) { return frame(planes(image(false)), planes(image(true)), planes(image(true))); });
  EXPECT_EQ(still.hard_fault(), nullptr);
}

TEST(VrDualVerifyHard, SecondRoundWaitsForMotionBeforeCallingItSame) {
  // 第二輪確認凍住：前幾幀場景沒動（看起來一樣），之後對手動了、第二張卡還是同一張
  const Planes stuck = planes(image(true, {moving_box(0)}));
  auto fr = [&](int i) {
    const int t = i < 5 ? 0 : i;
    return frame(planes(image(false, {moving_box(t)})), planes(image(true, {moving_box(t)})), stuck, i % kRefereeEvery == 0);
  };
  Probe quick;
  quick.start();
  for (int i = 0; i < 2000 && !quick.done(); i++) {
    if (quick.tick()) break;
    quick.add(fr(i));
  }
  EXPECT_EQ(quick.outcome(), Outcome::Same);  // 一般的核對：前 3 幀一樣就結束
  Probe watch;
  watch.start(true);
  for (int i = 0; i < 2000 && !watch.done(); i++) {
    if (watch.tick()) break;
    watch.add(fr(i));
  }
  EXPECT_EQ(watch.outcome(), Outcome::SecondWrong);
  ASSERT_NE(watch.hard_fault(), nullptr);
  EXPECT_STREQ(watch.hard_fault(), "frozen");
  // 第二輪但第二張卡其實好了（跟著動）：照常判一樣
  Probe healthy;
  healthy.start(true);
  for (int i = 0; i < 2000 && !healthy.done(); i++) {
    if (healthy.tick()) break;
    const int t = i < 5 ? 0 : i;
    healthy.add(frame(planes(image(false, {moving_box(t)})), planes(image(true, {moving_box(t)})), planes(image(true, {moving_box(t)})), i % kRefereeEvery == 0));
  }
  EXPECT_EQ(healthy.hard_fault(), nullptr);
  EXPECT_NE(healthy.outcome(), Outcome::SecondWrong);
}
