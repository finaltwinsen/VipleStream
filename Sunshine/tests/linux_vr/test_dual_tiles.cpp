/**
 * @file tests/linux_vr/test_dual_tiles.cpp
 * @brief §VR-DUAL-TILES（一卡一眼）與 §VR-SINGLE-TILES（單卡一個編碼器）注視點分塊的純邏輯：協商決策、版面、裁切座標、視線跟隨。
 */
#include "src/platform/linux/vr_linux_capture.h"
#include "src/vr/vr_dual_tiles.h"
#include "src/vr/vr_fovea_profile.h"

#include <cmath>
#include <gtest/gtest.h>
#include <vector>

using namespace vr::dual_tiles;

namespace {
  constexpr uint32_t kTiles = VIPLE_VR_CLIENT_CAP_FOVEA_TILES;
  constexpr uint32_t kDualTiles = VIPLE_VR_CLIENT_CAP_DUAL_TILES;
  // 頭盔 12-06 的視角（tan）：左右不對稱、上下不對稱
  constexpr float kFovL[4] = {-1.0f, 0.9f, 1.05f, -1.15f};
  constexpr float kFovR[4] = {-0.9f, 1.0f, 1.05f, -1.15f};
}  // namespace

TEST(DualTiles, CapBitIsNew) {
  // 不能和已經有的 vrCaps 位元撞到
  EXPECT_EQ(kDualTiles, 0x100u);
  EXPECT_EQ(kDualTiles & (VIPLE_VR_CLIENT_CAP_RECOVERY_INTRA | VIPLE_VR_CLIENT_CAP_TRACK_THREAD | VIPLE_VR_CLIENT_CAP_GAZE | VIPLE_VR_CLIENT_CAP_SKELETON |
                          VIPLE_VR_CLIENT_CAP_MULTILINK | VIPLE_VR_CLIENT_CAP_GAZE_FOVEA | VIPLE_VR_CLIENT_CAP_FOVEA_INSET | VIPLE_VR_CLIENT_CAP_FOVEA_TILES),
            0u);
  EXPECT_TRUE(client_ok(kTiles | kDualTiles));
  EXPECT_FALSE(client_ok(kTiles));  // 舊 client：懂分塊，不懂雙影像＋分塊
  EXPECT_FALSE(client_ok(kDualTiles));  // 只帶新位元、沒帶分塊（dev 選項把分塊關掉時）
}

TEST(DualTiles, PlanLinux) {
  // Linux 一卡一眼、client 懂：保留注視點，只能分塊
  plan_t p = plan(true, true, kTiles | kDualTiles, true);
  EXPECT_TRUE(p.fovea_allowed);
  EXPECT_TRUE(p.tiles_allowed);
  EXPECT_TRUE(p.tiles_only);
  // 舊 client（12-06 的頭盔 2.0.443）：跟以前一樣整個關掉
  p = plan(true, true, kTiles, true);
  EXPECT_FALSE(p.fovea_allowed);
  EXPECT_FALSE(p.tiles_allowed);
}

TEST(SingleTiles, PlanLinux) {
  // §VR-SINGLE-TILES：單卡也分塊，同樣不退回變形曲線
  plan_t p = plan(true, false, kTiles | kDualTiles, true);
  EXPECT_TRUE(p.fovea_allowed);
  EXPECT_TRUE(p.tiles_allowed);
  EXPECT_TRUE(p.tiles_only);
  // 版面和 Windows 單卡相同：懂分塊就行，不必懂一卡一眼的排法（2.0.121 起、一卡一眼之前的 client）
  p = plan(true, false, kTiles, true);
  EXPECT_TRUE(p.tiles_allowed);
  // 不懂分塊的 client（舊版、Android、模擬頭盔）：維持整張編碼
  for (const uint32_t caps : {0u, static_cast<uint32_t>(VIPLE_VR_CLIENT_CAP_RECOVERY_INTRA | VIPLE_VR_CLIENT_CAP_MULTILINK), static_cast<uint32_t>(VIPLE_VR_CLIENT_CAP_FOVEA_INSET), kDualTiles}) {
    p = plan(true, false, caps, true);
    EXPECT_FALSE(p.fovea_allowed) << caps;
    EXPECT_FALSE(p.tiles_allowed) << caps;
    EXPECT_STREQ(p.why, "the client cannot show foveation tiles") << caps;
  }
}

TEST(SingleTiles, PlanSwitchOff) {
  // single_tiles＝false（Windows 的 runtime 路徑現在這樣傳）：單卡照舊整張，一卡一眼不受影響
  plan_t p = plan(true, false, kTiles | kDualTiles, false);
  EXPECT_FALSE(p.fovea_allowed);
  EXPECT_FALSE(p.tiles_allowed);
  EXPECT_TRUE(p.tiles_only);
  p = plan(true, true, kTiles | kDualTiles, false);
  EXPECT_TRUE(p.fovea_allowed);
  EXPECT_TRUE(p.tiles_allowed);
}

TEST(DualTiles, PlanWindowsUnchanged) {
  for (const bool single_tiles : {false, true}) {  // driver 那條路不看這個參數
    plan_t p = plan(false, false, kTiles | kDualTiles, single_tiles);
    EXPECT_TRUE(p.fovea_allowed);
    EXPECT_TRUE(p.tiles_allowed);
    EXPECT_FALSE(p.tiles_only);  // Windows 一般場次照舊可以退回變形曲線
    p = plan(false, false, 0, single_tiles);
    EXPECT_TRUE(p.fovea_allowed);  // 不懂分塊的 client 照舊用變形曲線（分塊由 vr_tiles_of 擋）
    p = plan(false, true, kTiles | kDualTiles, single_tiles);
    EXPECT_FALSE(p.fovea_allowed);  // Windows 的一卡一眼（開發用）照舊不做
    EXPECT_FALSE(p.tiles_allowed);
  }
}

TEST(DualTiles, LayoutAndPackedSplit) {
  // 每眼 1440、算圖 2160、small：每塊 1056（和 nvhttp 的 vr_tiles_of 同一個函式）
  const auto t = vr::fovea::compute_tiles(1440, 1440, 2160, 2160, 1);
  ASSERT_TRUE(t.on);
  EXPECT_EQ(t.tile_w, 1056);
  const eye_layout_t l = eye_layout(t.tile_w, t.tile_h);
  EXPECT_EQ(l.enc_w, 1056);
  EXPECT_EQ(l.enc_h, 2112);
  // RTSP 的 packed＝2·每塊 × 2·每塊；每眼一欄＝packed 寬的一半、同高
  EXPECT_TRUE(packed_splits_into_eyes(2 * t.tile_w, 2 * t.tile_h, t.tile_w, t.tile_h));
  EXPECT_EQ(l.enc_w * 2, 2 * t.tile_w);
  EXPECT_FALSE(packed_splits_into_eyes(2880, 1440, t.tile_w, t.tile_h));  // 沒分塊的並排尺寸
  EXPECT_FALSE(packed_splits_into_eyes(2112, 2112, 0, 0));
  // 編碼器要求偶數、每塊是 32 的倍數：每眼寬（tile_w）與 2·tile_h 都是偶數，dst_y0＝tile_h 也是偶數（NV12 的 UV 一列管兩列）
  EXPECT_EQ(t.tile_w % 32, 0);
  EXPECT_EQ(t.tile_h % 2, 0);
  // large 在每眼 1440、算圖 2160：每塊就是 1440（＝host 單卡 12-06 的 foveaTiles=1440x1440）
  const auto big = vr::fovea::compute_tiles(1440, 1440, 2160, 2160, 3);
  ASSERT_TRUE(big.on);
  EXPECT_EQ(big.tile_w, 1440);
  // 算圖沒有比串流大（12-06 的雙卡場次：1440 算 1440）就不分塊
  EXPECT_FALSE(vr::fovea::compute_tiles(1440, 1440, 1440, 1440, 1).on);
}

TEST(DualTiles, SourceCropNative) {
  // 來源就是協商的算圖尺寸：原生 1:1
  crop_t c = source_crop(552, 300, 1056, 1056, 2160, 2160, 2160, 2160);
  EXPECT_EQ(c.x, 552);
  EXPECT_EQ(c.y, 300);
  EXPECT_EQ(c.w, 1056);
  EXPECT_EQ(c.h, 1056);
  // 超出右下角：夾回來源內
  c = source_crop(1500, 1500, 1056, 1056, 2160, 2160, 2160, 2160);
  EXPECT_EQ(c.x, 2160 - 1056);
  EXPECT_EQ(c.y, 2160 - 1056);
  c = source_crop(-5, -5, 1056, 1056, 2160, 2160, 2160, 2160);
  EXPECT_EQ(c.x, 0);
  EXPECT_EQ(c.y, 0);
}

TEST(DualTiles, SourceCropScaled) {
  // 遊戲自己再乘了算圖倍率（交出 2700 而不是 2160）：位置與大小照比例
  crop_t c = source_crop(552, 552, 1056, 1056, 2160, 2160, 2700, 2700);
  EXPECT_EQ(c.w, 1320);
  EXPECT_EQ(c.h, 1320);
  EXPECT_EQ(c.x, 690);
  EXPECT_EQ(c.y, 690);
  // 換算後的範圍在畫面上的位置和 client 擺的一致（正規化座標相同）
  EXPECT_NEAR(static_cast<double>(c.x) / 2700, 552.0 / 2160, 1e-3);
  EXPECT_NEAR(static_cast<double>(c.x + c.w) / 2700, (552.0 + 1056) / 2160, 1e-3);
  // 來源比一塊還小：整張、不越界
  c = source_crop(0, 0, 1056, 1056, 2160, 2160, 640, 640);
  EXPECT_GE(c.x, 0);
  EXPECT_LE(c.x + c.w, 640);
  EXPECT_LE(c.y + c.h, 640);
  // 壞參數
  c = source_crop(0, 0, 0, 1056, 2160, 2160, 2160, 2160);
  EXPECT_EQ(c.w, 0);
}

// ── §VR-SINGLE-TILES：單卡一個編碼器編整張 ──────────────────────────────────────────────────────

namespace {
  eye_spans_t spans_of(const platf::linux_vr::EyeSplit &s, int src_w) {
    return eye_spans(s.stereo, static_cast<int>(s.left_x), static_cast<int>(s.left_w), static_cast<int>(s.right_x), static_cast<int>(s.right_w), src_w);
  }

  bool inside(const crop_t &r, int x, int y, int w, int h) {
    return r.w > 0 && r.h > 0 && r.x >= x && r.y >= y && r.x + r.w <= x + w && r.y + r.h <= y + h;
  }
}  // namespace

TEST(SingleTiles, EyeSpansFollowTheCaptureSplit) {
  using namespace platf::linux_vr;
  // 並排、runtime 有寫左眼寬
  eye_spans_t s = spans_of(make_eye_split(CaptureLayout::Sbs, false, 4320, 2160), 4320);
  EXPECT_EQ(s.eye[0].x, 0);
  EXPECT_EQ(s.eye[0].w, 2160);
  EXPECT_EQ(s.eye[1].x, 2160);
  EXPECT_EQ(s.eye[1].w, 2160);
  // 沒寫左眼寬（0）＝對半切；總寬是奇數時多的那一欄在右眼，兩眼不重疊也不留空
  s = spans_of(make_eye_split(CaptureLayout::Sbs, false, 4321, 0), 4321);
  EXPECT_EQ(s.eye[0].w, 2160);
  EXPECT_EQ(s.eye[1].x, 2160);
  EXPECT_EQ(s.eye[1].w, 2161);
  // 兩眼不一樣寬
  s = spans_of(make_eye_split(CaptureLayout::Sbs, false, 4000, 1999), 4000);
  EXPECT_EQ(s.eye[0].w, 1999);
  EXPECT_EQ(s.eye[1].x, 1999);
  EXPECT_EQ(s.eye[1].w, 2001);
  // 環裡只有一隻眼：兩眼都看整張，不是各看半張
  s = spans_of(make_eye_split(CaptureLayout::SeparateEyes, false, 2160, 0), 2160);
  for (const eye_span_t &eye : s.eye) {
    EXPECT_EQ(eye.x, 0);
    EXPECT_EQ(eye.w, 2160);
  }
}

TEST(SingleTiles, LayoutMatchesTheWindowsPackedPicture) {
  const int org[2][2] = {{552, 300}, {480, 310}};
  const packed_blits_t b = packed_blits(eye_spans(true, 0, 2160, 2160, 2160, 4320), 2160, 1056, 1056, 2160, 2160, org);
  ASSERT_TRUE(b.ok);
  // 上排左右眼全視野：各自那一眼的整張 → 一塊
  EXPECT_EQ(b.full[0].src.x, 0);
  EXPECT_EQ(b.full[1].src.x, 2160);
  for (int e = 0; e < 2; ++e) {
    EXPECT_EQ(b.full[e].src.y, 0);
    EXPECT_EQ(b.full[e].src.w, 2160);
    EXPECT_EQ(b.full[e].src.h, 2160);
    EXPECT_EQ(b.full[e].dst.x, e * 1056);
    EXPECT_EQ(b.full[e].dst.y, 0);
    // 下排左右眼注視點：原生 1:1，來源座標＝這一眼的左緣＋上線的左上角
    EXPECT_EQ(b.gaze[e].src.x, e * 2160 + org[e][0]);
    EXPECT_EQ(b.gaze[e].src.y, org[e][1]);
    EXPECT_EQ(b.gaze[e].src.w, 1056);
    EXPECT_EQ(b.gaze[e].src.h, 1056);
    EXPECT_EQ(b.gaze[e].dst.x, e * 1056);
    EXPECT_EQ(b.gaze[e].dst.y, 1056);
  }
}

TEST(SingleTiles, EveryPackedPixelIsWrittenOnce) {
  // 四塊剛好鋪滿編碼影像：不重疊、不留空；起點與大小都是偶數，NV12 的 UV（2×2 一格）也剛好鋪滿
  constexpr int kEye = 400, kRender = 600;
  const auto t = vr::fovea::compute_tiles(kEye, kEye, kRender, kRender, 1);
  ASSERT_TRUE(t.on);
  ASSERT_EQ(t.tile_w, 288);
  const int org[2][2] = {{0, 0}, {kRender - t.tile_w, kRender - t.tile_h}};
  const packed_blits_t b = packed_blits(eye_spans(true, 0, kRender, kRender, kRender, 2 * kRender), kRender, t.tile_w, t.tile_h, t.render_w, t.render_h, org);
  ASSERT_TRUE(b.ok);
  const int pw = 2 * t.tile_w, ph = 2 * t.tile_h;
  std::vector<int> luma(static_cast<size_t>(pw) * ph, 0), chroma(static_cast<size_t>(pw / 2) * (ph / 2), 0);
  for (const blit_t &q : {b.full[0], b.full[1], b.gaze[0], b.gaze[1]}) {
    EXPECT_EQ(q.dst.x % 2, 0);
    EXPECT_EQ(q.dst.y % 2, 0);
    EXPECT_EQ(q.dst.w % 2, 0);
    EXPECT_EQ(q.dst.h % 2, 0);
    ASSERT_TRUE(inside(q.dst, 0, 0, pw, ph));
    for (int y = q.dst.y; y < q.dst.y + q.dst.h; ++y) {
      for (int x = q.dst.x; x < q.dst.x + q.dst.w; ++x) {
        ++luma[static_cast<size_t>(y) * pw + x];
      }
    }
    for (int y = q.dst.y / 2; y < (q.dst.y + q.dst.h) / 2; ++y) {
      for (int x = q.dst.x / 2; x < (q.dst.x + q.dst.w) / 2; ++x) {
        ++chroma[static_cast<size_t>(y) * (pw / 2) + x];
      }
    }
  }
  for (const int n : luma) {
    ASSERT_EQ(n, 1);
  }
  for (const int n : chroma) {
    ASSERT_EQ(n, 1);
  }
}

TEST(SingleTiles, GazeInTheCornersStaysInsideItsEye) {
  // 視線在四個角（遠超出視野）、兩種寬度（含奇數、兩眼不同寬、遊戲自己放大縮小）：裁切貼在自己那一眼的邊上，不會讀到另一眼
  struct src_t {
    int left_w, right_w, h;
  };
  for (const src_t &s : {src_t {2160, 2160, 2160}, src_t {2161, 2159, 2161}, src_t {2700, 2700, 2700}, src_t {1439, 1441, 1437}, src_t {640, 640, 480}}) {
    const eye_spans_t spans = eye_spans(true, 0, s.left_w, s.left_w, s.right_w, s.left_w + s.right_w);
    for (const float gx : {-5.0f, 5.0f}) {
      for (const float gy : {-5.0f, 5.0f}) {
        int org[2][2];
        for (int e = 0; e < 2; ++e) {
          const origin_t o = gaze_origin(gx, gy, e == 0 ? kFovL : kFovR, 2160, 2160, 1056, 1056);
          EXPECT_TRUE(o.clamped);
          org[e][0] = o.x;
          org[e][1] = o.y;
        }
        const packed_blits_t b = packed_blits(spans, s.h, 1056, 1056, 2160, 2160, org);
        ASSERT_TRUE(b.ok);
        for (int e = 0; e < 2; ++e) {
          const eye_span_t &eye = spans.eye[e];
          const crop_t &c = b.gaze[e].src;
          EXPECT_TRUE(inside(c, eye.x, 0, eye.w, s.h)) << s.left_w << " eye " << e;
          EXPECT_TRUE(inside(b.full[e].src, eye.x, 0, eye.w, s.h));
          // 往右看到底＝貼右緣、往左＝貼左緣；往上看（gy 正）＝貼上緣
          EXPECT_EQ(gx < 0 ? c.x : c.x + c.w, gx < 0 ? eye.x : eye.x + eye.w);
          EXPECT_EQ(gy > 0 ? c.y : c.y + c.h, gy > 0 ? 0 : s.h);
        }
      }
    }
  }
}

TEST(SingleTiles, HeaderCarriesTheExactPixel) {
  // 0x82 的四欄：stream.cpp 乘 65535 四捨五入成 u16，common-c 除 65535，client 再乘回去四捨五入。每個值都要原封不動
  for (int px = 0; px <= 65535; ++px) {
    const auto wire = static_cast<uint16_t>(std::lround(std::clamp(header_coord(px), 0.0f, 1.0f) * 65535.0f));
    ASSERT_EQ(wire, px);
    const float meta = static_cast<float>(wire) / 65535.0f;
    ASSERT_EQ(std::lround(meta * 65535.0f), px);
  }
}

TEST(SingleTiles, ClientPutsTheGazeTileWhereItWasCut) {
  // client 照 0x82 的像素座標把注視點那塊擺在 [x/rw, (x+tw)/rw]（xrvideo.cpp）；主機實際裁的範圍換成這一眼的比例要一樣。
  // 遊戲交出的尺寸不等於協商的算圖尺寸（含奇數）時，差距不超過一個來源像素
  for (const int src : {2160, 2161, 2700, 1439, 1080}) {
    const eye_spans_t spans = eye_spans(true, 0, src, src, src, 2 * src);
    for (const float gx : {-0.6f, 0.0f, 0.25f, 0.7f}) {
      for (const float gy : {-0.8f, 0.0f, 0.4f}) {
        int org[2][2];
        for (int e = 0; e < 2; ++e) {
          const origin_t o = gaze_origin(gx, gy, e == 0 ? kFovL : kFovR, 2160, 2160, 1056, 1056);
          org[e][0] = o.x;
          org[e][1] = o.y;
        }
        const packed_blits_t b = packed_blits(spans, src, 1056, 1056, 2160, 2160, org);
        ASSERT_TRUE(b.ok);
        for (int e = 0; e < 2; ++e) {
          const crop_t &c = b.gaze[e].src;
          const double tol = 1.0 / src + 1e-9;
          EXPECT_NEAR(static_cast<double>(c.x - spans.eye[e].x) / src, org[e][0] / 2160.0, tol);
          EXPECT_NEAR(static_cast<double>(c.x + c.w - spans.eye[e].x) / src, (org[e][0] + 1056) / 2160.0, tol);
          EXPECT_NEAR(static_cast<double>(c.y) / src, org[e][1] / 2160.0, tol);
          EXPECT_NEAR(static_cast<double>(c.y + c.h) / src, (org[e][1] + 1056) / 2160.0, tol);
        }
      }
    }
  }
}

TEST(SingleTiles, RefusesWhatItCannotPack) {
  const int org[2][2] = {{0, 0}, {0, 0}};
  const eye_spans_t spans = eye_spans(true, 0, 2160, 2160, 2160, 4320);
  EXPECT_FALSE(packed_blits(spans, 2160, 1055, 1056, 2160, 2160, org).ok);  // 奇數寬：右半欄的 UV 會錯開一個 byte（U、V 對調）
  EXPECT_FALSE(packed_blits(spans, 2160, 1056, 1055, 2160, 2160, org).ok);  // 奇數高：下排的 UV 起點對不到整數列
  EXPECT_FALSE(packed_blits(spans, 2160, 0, 1056, 2160, 2160, org).ok);
  EXPECT_FALSE(packed_blits(spans, 0, 1056, 1056, 2160, 2160, org).ok);  // 沒有來源
  EXPECT_FALSE(packed_blits(spans, 2160, 1056, 1056, 0, 0, org).ok);
  // 協商出來的塊一定是偶數（每個檔位、各種串流尺寸）
  for (int eye = 1000; eye <= 2400; eye += 7) {
    for (int tier = 1; tier <= 3; ++tier) {
      const auto t = vr::fovea::compute_tiles(eye, eye + 1, eye * 2, (eye + 1) * 2, tier);
      ASSERT_TRUE(t.on);
      EXPECT_EQ(t.tile_w % 2, 0);
      EXPECT_EQ(t.tile_h % 2, 0);
      EXPECT_TRUE(packed_splits_into_eyes(2 * t.tile_w, 2 * t.tile_h, t.tile_w, t.tile_h));
    }
  }
}

TEST(SingleTiles, NotUsedWhenTheRenderIsNotLarger) {
  // §VR-FOVEA-SANE-1214：算圖沒有比串流大（Linux 單卡預設算圖 100%）就不分塊，三個檔位都一樣；協商端因此編整張
  for (int tier = 1; tier <= 3; ++tier) {
    EXPECT_FALSE(vr::fovea::compute_tiles(2160, 2160, 2160, 2160, tier).on);
    EXPECT_FALSE(vr::fovea::compute_tiles(1440, 1440, 1584, 1584, tier).on);  // 110%
  }
  EXPECT_TRUE(vr::fovea::compute_tiles(1440, 1440, 2160, 2160, 1).on);  // 150%
}

TEST(DualTiles, GazeOrigin) {
  // 正前方：每眼依自己的視角，不一定在影像正中
  origin_t o = gaze_origin(0.0f, 0.0f, kFovL, 2160, 2160, 1056, 1056);
  EXPECT_FALSE(o.clamped);
  // cx = (0 - (-1.0)) / 1.9；ox = cx·2160 − 528
  EXPECT_NEAR(o.x, 1.0 / 1.9 * 2160.0 - 528.0, 1.0);
  // cy = (1.05 − 0) / 2.2
  EXPECT_NEAR(o.y, 1.05 / 2.2 * 2160.0 - 528.0, 1.0);
  const origin_t r = gaze_origin(0.0f, 0.0f, kFovR, 2160, 2160, 1056, 1056);
  EXPECT_GT(o.x, r.x);  // 左眼的光軸偏右（左邊看得比較寬）
  // 往右看：x 變大；往上看：y 變小（y 由上緣算）
  const origin_t right = gaze_origin(0.3f, 0.0f, kFovL, 2160, 2160, 1056, 1056);
  const origin_t up = gaze_origin(0.0f, 0.3f, kFovL, 2160, 2160, 1056, 1056);
  EXPECT_GT(right.x, o.x);
  EXPECT_EQ(right.y, o.y);
  EXPECT_LT(up.y, o.y);
  // 看到最邊上：夾在可裁切範圍內並標記
  const origin_t far = gaze_origin(5.0f, -5.0f, kFovL, 2160, 2160, 1056, 1056);
  EXPECT_TRUE(far.clamped);
  EXPECT_EQ(far.x, 2160 - 1056);
  EXPECT_EQ(far.y, 2160 - 1056);
  // NaN 視線：當正中
  const origin_t nan = gaze_origin(std::nanf(""), std::nanf(""), kFovL, 2160, 2160, 1056, 1056);
  EXPECT_EQ(nan.x, 1080 - 528);
  EXPECT_EQ(nan.y, 1080 - 528);
}

TEST(DualTiles, HalfFloat) {
  EXPECT_FLOAT_EQ(half_to_float(0x0000), 0.0f);
  EXPECT_FLOAT_EQ(half_to_float(0x3c00), 1.0f);
  EXPECT_FLOAT_EQ(half_to_float(0xbc00), -1.0f);
  EXPECT_FLOAT_EQ(half_to_float(0x3800), 0.5f);
  EXPECT_NEAR(half_to_float(0x3266), 0.2f, 1e-3f);  // 0.2 rad
  EXPECT_FLOAT_EQ(half_to_float(0x0001), std::ldexp(1.0f, -24));  // 次正規數
  EXPECT_TRUE(std::isnan(half_to_float(0x7e00)));
  EXPECT_TRUE(std::isinf(half_to_float(0x7c00)));
}

TEST(DualTiles, GazeUsable) {
  EXPECT_TRUE(gaze_usable(true, 200, 10, 0.1f, -0.2f));
  EXPECT_FALSE(gaze_usable(false, 200, 10, 0.1f, -0.2f));  // 這筆沒帶視線
  EXPECT_FALSE(gaze_usable(true, 0, 10, 0.1f, -0.2f));  // 信心 0
  EXPECT_FALSE(gaze_usable(true, 200, 300, 0.1f, -0.2f));  // 太舊
  EXPECT_FALSE(gaze_usable(true, 200, 10, 1.6f, 0.0f));  // 超過 ±85°
  EXPECT_FALSE(gaze_usable(true, 200, 10, std::nanf(""), 0.0f));
}

TEST(DualTiles, GazeFollow) {
  gaze_follow_t f(2000);
  float tx = 9, ty = 9;
  // 沒有視線：正前方
  f.update(false, 0, 0, 1'000'000, &tx, &ty);
  EXPECT_EQ(tx, 0.0f);
  EXPECT_EQ(ty, 0.0f);
  // 第一筆有效視線：直接採用
  f.update(true, 0.2f, 0.1f, 2'000'000, &tx, &ty);
  EXPECT_FLOAT_EQ(tx, 0.2f);
  EXPECT_FLOAT_EQ(ty, 0.1f);
  EXPECT_EQ(f.take_moves(), 0u);  // 第一次不算移動
  // 小於 2° 的晃動：不動
  f.update(true, 0.2f + 0.02f, 0.1f, 3'000'000, &tx, &ty);
  EXPECT_FLOAT_EQ(tx, 0.2f);
  // 超過死區：一次移到位
  f.update(true, -0.3f, 0.0f, 4'000'000, &tx, &ty);
  EXPECT_FLOAT_EQ(tx, -0.3f);
  EXPECT_EQ(f.take_moves(), 1u);
  // 眨眼（中斷不到 0.5 秒）：留在原位
  f.update(false, 0, 0, 4'000'000 + 300'000'000, &tx, &ty);
  EXPECT_FLOAT_EQ(tx, -0.3f);
  // 中斷超過 0.5 秒：回正前方
  f.update(false, 0, 0, 4'000'000 + 600'000'000, &tx, &ty);
  EXPECT_EQ(tx, 0.0f);
  EXPECT_EQ(ty, 0.0f);
  // 之後第一筆又直接採用
  f.update(true, 0.05f, 0.0f, 700'000'000, &tx, &ty);
  EXPECT_FLOAT_EQ(tx, 0.05f);
}
