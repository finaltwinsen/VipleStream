/**
 * @file tests/unit/test_vr_xr_quads.cpp
 * @brief §XR-QUAD：OpenXR 平面層的純邏輯（順序與混色、內容來源、要不要留著等清單、計數 log）。
 */
#include <gtest/gtest.h>
#include <tools/linux_vr/common/viple_xr_quads.h>
#include <vector>

using namespace viple_xr_quads;

namespace {
  struct Px {
    float c, a;
  };

  float factor(uint32_t f, const Px &src, const Px &dst) {
    switch (f) {
      case 0: return 0;
      case 1: return 1;
      case 6: return src.a;
      case 7: return 1 - src.a;
      case 9: return 1 - dst.a;
      default: ADD_FAILURE() << "unexpected blend factor " << f; return 0;
    }
  }

  // 固定管線照 pipe_blend 算一個通道
  Px draw(uint32_t pipe, Px tex, const Px &dst) {
    const PipeBlend b = pipe_blend(pipe);
    if (b.frag_alpha == 1) tex.a = 1;
    if (b.frag_alpha == 2) tex.c *= tex.a;
    if (!b.enable) return tex;
    return {tex.c * factor(b.src, tex, dst) + dst.c * factor(b.dst, tex, dst), tex.a * factor(b.src_a, tex, dst) + dst.a * factor(b.dst_a, tex, dst)};
  }

  // 一般的由後往前合成（預乘）
  Px over(const Px &front, const Px &back) {
    return {front.c + back.c * (1 - front.a), front.a + back.a * (1 - front.a)};
  }

  Mirror good() {
    return {.exists = true, .lazy = false, .stale = false, .external = false, .one_eye = false, .layers = 1, .depth = 1, .samples = 1, .sampled = true, .right_only = false};
  }

  constexpr int64_t kS = 1000000000ll;
}  // namespace

TEST(VrXrQuads, PlaceFollowsLayerOrder) {
  EXPECT_EQ(place_of(false, false, false), Place::Over);
  EXPECT_EQ(place_of(false, true, true), Place::Over);
  EXPECT_EQ(place_of(true, false, false), Place::Hidden);
  EXPECT_EQ(place_of(true, false, true), Place::Hidden);  // 沒有開混色時，未預乘旗標沒有意義
  EXPECT_EQ(place_of(true, true, false), Place::Under);
  EXPECT_EQ(place_of(true, true, true), Place::Unsupported);
}

TEST(VrXrQuads, OverPipesMatchOpenXrBlending) {
  const Px eye {0.5f, 1.0f};
  const Px o = draw(pipe_of(Place::Over, blend_of(false, true)), {0.2f, 0.3f}, eye);
  EXPECT_FLOAT_EQ(o.c, 0.2f);
  const Px p = draw(pipe_of(Place::Over, blend_of(true, false)), {0.2f, 0.4f}, eye);
  EXPECT_FLOAT_EQ(p.c, 0.2f + 0.5f * 0.6f);
  EXPECT_FLOAT_EQ(p.a, 1.0f);
  const Px u = draw(pipe_of(Place::Over, blend_of(true, true)), {0.8f, 0.25f}, eye);
  EXPECT_FLOAT_EQ(u.c, 0.8f * 0.25f + 0.5f * 0.75f);
  EXPECT_FLOAT_EQ(u.a, 1.0f);
}

// 墊在下面的要先畫離眼圖最近的；結果要和由後往前合成一樣
TEST(VrXrQuads, UnderPipesFrontToBackEqualBackToFront) {
  const Px eye {0.3f, 0.5f};  // 預乘
  const Px near_premult {0.2f, 0.4f}, far_straight {0.9f, 0.5f}, far_opaque {0.7f, 0.1f};
  Px a = draw(pipe_of(Place::Under, 1), near_premult, eye);
  a = draw(pipe_of(Place::Under, 2), far_straight, a);
  a = draw(pipe_of(Place::Under, 0), far_opaque, a);
  Px b = {0.7f, 1.0f};
  b = over({0.9f * 0.5f, 0.5f}, b);
  b = over(near_premult, b);
  b = over(eye, b);
  EXPECT_NEAR(a.c, b.c, 1e-6);
  EXPECT_NEAR(a.a, b.a, 1e-6);
}

// 滿版的那一筆：四個頂點剛好在角落，左上角取到影像的左上角（quad.vert 的算式）
TEST(VrXrQuads, FullScreenDrawIsIdentity) {
  for (const float px : {0.0f, 1.0f})
    for (const float py : {0.0f, 1.0f}) {
      const float x = kFullMvp[0] * (px - 0.5f), y = kFullMvp[5] * (py - 0.5f);
      const float u = kFullUv[0] + px * kFullUv[2], v = kFullUv[1] + (1 - py) * kFullUv[3];
      EXPECT_FLOAT_EQ((x + 1) / 2, u);
      EXPECT_FLOAT_EQ((y + 1) / 2, v);  // Vulkan 的 NDC 往下
    }
}

TEST(VrXrQuads, FrameHeaderIsChecked) {
  Frame f {};
  EXPECT_FALSE(frame_ok(nullptr));
  f.struct_size = sizeof f, f.version = kVersion, f.quad_size = sizeof(Quad), f.device = 1;
  EXPECT_TRUE(frame_ok(&f));
  f.count = kMaxQuads + 1;
  EXPECT_FALSE(frame_ok(&f));
  f.count = 0;
  // 每個欄位單獨壞一次：少檢查哪一個都要有測試失敗
  auto bad = [&](auto set) {
    Frame b = f;
    set(b);
    return !frame_ok(&b);
  };
  EXPECT_TRUE(frame_ok(&f));
  EXPECT_TRUE(bad([](Frame &b) { b.version++; }));
  EXPECT_TRUE(bad([](Frame &b) { b.struct_size -= sizeof(Quad); }));
  EXPECT_TRUE(bad([](Frame &b) { b.quad_size -= 8; }));
  EXPECT_TRUE(bad([](Frame &b) { b.device = 0; }));
}

TEST(VrXrQuads, SourceUsesMirrorOnlyWhenTrusted) {
  const char *why = nullptr;
  EXPECT_EQ(source_of(good(), &why), Source::Both);
  auto with = [&](auto set) {
    Mirror m = good();
    set(m);
    const Source s = source_of(m, &why);
    EXPECT_NE(why[0], 0);  // 不能直接用的都要有原因
    return s;
  };
  EXPECT_EQ(with([](Mirror &m) { m.stale = true; }), Source::Copy);
  EXPECT_EQ(with([](Mirror &m) { m.lazy = true, m.exists = false; }), Source::Copy);
  EXPECT_EQ(with([](Mirror &m) { m.external = true; }), Source::Copy);
  EXPECT_EQ(with([](Mirror &m) { m.one_eye = true; }), Source::Copy);
  EXPECT_EQ(with([](Mirror &m) { m.layers = 2; }), Source::Copy);
  EXPECT_EQ(with([](Mirror &m) { m.right_only = m.one_eye = true; }), Source::None);
  EXPECT_EQ(with([](Mirror &m) { m.samples = 4; }), Source::None);
  EXPECT_EQ(with([](Mirror &m) { m.sampled = false; }), Source::None);
}

TEST(VrXrQuads, HoldGateNeverHoldsWithoutQuads) {
  HoldGate g;
  for (uint64_t t = 1; t < 500; t++) {
    EXPECT_FALSE(g.hold(t));
    g.end(t, 0);
  }
}

TEST(VrXrQuads, HoldGateArmsAndDisarms) {
  HoldGate g;
  EXPECT_FALSE(g.hold(1));
  g.end(1, 2);
  EXPECT_FALSE(g.matched(false));
  EXPECT_TRUE(g.hold(2));
  g.end(2, 2);
  EXPECT_FALSE(g.hold(2));  // 清單已經來過：來晚的擷取不等
  uint64_t t = 3;
  uint32_t held = 0;
  for (; t < 500; t++) {
    held += g.hold(t);
    g.end(t, 0);
  }
  EXPECT_GT(held, 60u);
  EXPECT_LE(held, HoldGate::kArm);
  EXPECT_FALSE(g.hold(t));
}

TEST(VrXrQuads, HoldGateStopsWhenRuntimeStopsEndingFrames) {
  HoldGate g;
  g.end(1, 1);
  uint32_t held = 0;
  for (uint64_t t = 2; t < 50; t++) held += g.hold(t);
  EXPECT_LE(held, 3u);
}

TEST(VrXrQuads, HoldGateBacksOffAfterLongMisses) {
  HoldGate g;
  uint32_t n = 0;
  for (uint32_t i = 0; i < HoldGate::kMissMax; i++) {
    g.end(i, 1);
    n += g.matched(false);
  }
  EXPECT_EQ(n, 1u);
  EXPECT_FALSE(g.hold(100000));
  g.end(1, 1);
  EXPECT_FALSE(g.matched(true));
  EXPECT_TRUE(g.hold(2));
}

// runtime 的尾巴要比 layer 留著的期間長：不然最後幾幀會沒有人來放
TEST(VrXrQuads, CallGateOutlastsHold) {
  EXPECT_GT(CallGate::kTail, HoldGate::kArm);
  CallGate c;
  EXPECT_FALSE(c.want(0, 0));
  EXPECT_TRUE(c.want(1, 0));
  uint32_t n = 0;
  for (int i = 0; i < 1000; i++) n += c.want(0, 0);
  EXPECT_EQ(n, CallGate::kTail);
}

TEST(VrXrQuads, CallGateRetriesLater) {
  CallGate c;
  c.result(Status::Off, 0);
  EXPECT_FALSE(c.want(1, 29 * kS));
  EXPECT_TRUE(c.want(1, 30 * kS));
  c.result(Status::Drawn, 30 * kS);
  EXPECT_TRUE(c.want(1, 30 * kS));
  c.result(Status::Inactive, 40 * kS);
  EXPECT_FALSE(c.want(1, 40 * kS));
  EXPECT_TRUE(c.want(1, 41 * kS));
}

TEST(VrXrQuads, LogSilentWithoutQuads) {
  Log l;
  for (int i = 0; i < 20000; i++) EXPECT_TRUE(l.frame({}, "layer", i * kS / 90).empty());
  EXPECT_TRUE(l.finish().empty());
}

TEST(VrXrQuads, LogDoesNotFlood) {
  Log l;
  FrameCounts a, b;
  a.over = 1;
  a.size(1.5f, 1.0f, 1024, 768);
  b.over = 2, b.unusable = 1;
  std::vector<std::string> out;
  for (int i = 0; i < 90 * 600; i++) {  // 十分鐘，每幀都在兩種組合之間跳
    const std::string s = l.frame(i % 2 ? a : b, "layer", kS + i * kS / 90);
    if (!s.empty()) out.push_back(s);
  }
  ASSERT_FALSE(out.empty());
  EXPECT_NE(out[0].find("[VIPLE-XR-QUAD] first:"), std::string::npos);
  EXPECT_LE(out.size(), 32u);
  EXPECT_NE(l.finish().find("end:"), std::string::npos);
}

TEST(VrXrQuads, LogCountsAndSize) {
  Log l;
  FrameCounts c;
  c.over = 1, c.hidden = 1, c.cylinder = 1, c.eye_left = 1;
  c.size(0.5f, 0.5f, 100, 100);
  c.size(2.0f, 1.0f, 1920, 1080);
  c.size(0.1f, 0.1f, 10, 10);
  const std::string s = l.frame(c, "runtime", kS);
  EXPECT_NE(s.find("with-quads=1 quads=2 max/frame=2 drawn-by=runtime"), std::string::npos) << s;
  EXPECT_NE(s.find("2.00x1.00 m 1920x1080 px"), std::string::npos) << s;
  EXPECT_NE(s.find("cylinder=1"), std::string::npos) << s;
}
