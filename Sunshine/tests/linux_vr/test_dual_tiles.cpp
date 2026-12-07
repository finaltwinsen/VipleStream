/**
 * @file tests/linux_vr/test_dual_tiles.cpp
 * @brief §VR-DUAL-TILES：一卡一眼＋注視點分塊的純邏輯（協商決策、版面、裁切座標、視線跟隨）。
 */
#include "src/vr/vr_dual_tiles.h"
#include "src/vr/vr_fovea_profile.h"

#include <cmath>
#include <gtest/gtest.h>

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
  plan_t p = plan(true, true, kTiles | kDualTiles);
  EXPECT_TRUE(p.fovea_allowed);
  EXPECT_TRUE(p.tiles_allowed);
  EXPECT_TRUE(p.tiles_only);
  // 舊 client（12-06 的頭盔 2.0.443）：跟以前一樣整個關掉
  p = plan(true, true, kTiles);
  EXPECT_FALSE(p.fovea_allowed);
  EXPECT_FALSE(p.tiles_allowed);
  // Linux 單一編碼器：不做注視點（以前會協商出影像沒照做的 fovea／分塊）
  p = plan(true, false, kTiles | kDualTiles);
  EXPECT_FALSE(p.fovea_allowed);
  EXPECT_FALSE(p.tiles_allowed);
}

TEST(DualTiles, PlanWindowsUnchanged) {
  plan_t p = plan(false, false, kTiles | kDualTiles);
  EXPECT_TRUE(p.fovea_allowed);
  EXPECT_TRUE(p.tiles_allowed);
  EXPECT_FALSE(p.tiles_only);  // Windows 一般場次照舊可以退回變形曲線
  p = plan(false, true, kTiles | kDualTiles);
  EXPECT_FALSE(p.fovea_allowed);  // Windows 的一卡一眼（開發用）照舊不做
  EXPECT_FALSE(p.tiles_allowed);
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
