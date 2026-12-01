/**
 * @file tests/unit/test_flat_mv_wire.cpp
 * @brief §FLAT-FRUC-SRV：向量線上格式（Exp-Golomb＋MED 預測、SEI 包裝與 client 端剝除）的來回測試。
 */
#include "../tests_common.h"

#include <random>
#include <src/flat_mv_wire.h>

namespace {
  flat_mv_wire::header_t hdr(uint16_t w, uint16_t h, uint8_t flags = 0) {
    flat_mv_wire::header_t x {};
    x.version = flat_mv_wire::k_version;
    x.flags = flags;
    x.cell_log2 = 4;
    x.step_q3 = 8;
    x.grid_w = w;
    x.grid_h = h;
    x.src_w = 1920;
    x.src_h = 1080;
    return x;
  }
}  // namespace

TEST(FlatMvWire, RoundTripRandomAndExtremes) {
  std::mt19937 rng(1234);
  for (int iter = 0; iter < 50; ++iter) {
    const uint16_t w = 1 + rng() % 130;
    const uint16_t h = 1 + rng() % 70;
    std::vector<int16_t> qx(w * h), qy(w * h);
    for (size_t i = 0; i < qx.size(); ++i) {
      // 大多數小值、偶爾極端值（含 ±32767）
      const int r = rng() % 100;
      qx[i] = r < 90 ? (int16_t) ((int) (rng() % 9) - 4) : (int16_t) ((int) (rng() % 65535) - 32767);
      qy[i] = r < 95 ? (int16_t) ((int) (rng() % 5) - 2) : (int16_t) ((int) (rng() % 65535) - 32767);
    }
    std::vector<uint8_t> body;
    flat_mv_wire::encode(hdr(w, h), qx.data(), qy.data(), body);
    flat_mv_wire::header_t out {};
    std::vector<int16_t> dx, dy;
    ASSERT_TRUE(flat_mv_wire::decode(body.data(), body.size(), out, dx, dy));
    EXPECT_EQ(dx, qx);
    EXPECT_EQ(dy, qy);
    EXPECT_EQ(out.grid_w, w);
    EXPECT_EQ(out.grid_h, h);
  }
}

TEST(FlatMvWire, ZeroFieldIsTiny) {
  std::vector<int16_t> z(120 * 68, 0);
  std::vector<uint8_t> body;
  flat_mv_wire::encode(hdr(120, 68), z.data(), z.data(), body);
  // 每格每分量 1 bit
  EXPECT_EQ(body.size(), 16u + (120u * 68u * 2u + 7u) / 8u);
}

TEST(FlatMvWire, StaticHasNoPayload) {
  std::vector<uint8_t> body;
  flat_mv_wire::encode(hdr(120, 68, flat_mv_wire::k_flag_static), nullptr, nullptr, body);
  EXPECT_EQ(body.size(), 16u);
  flat_mv_wire::header_t out {};
  std::vector<int16_t> dx, dy;
  ASSERT_TRUE(flat_mv_wire::decode(body.data(), body.size(), out, dx, dy));
  EXPECT_TRUE(out.flags & flat_mv_wire::k_flag_static);
  EXPECT_TRUE(dx.empty());
}

TEST(FlatMvWire, SeiWrapAndStripHevcAndH264) {
  std::mt19937 rng(77);
  for (int codec = 0; codec < 2; ++codec) {
    for (int iter = 0; iter < 20; ++iter) {
      // 假的 AU：起始碼＋一段亂數（不含 00 00 0x）的 slice
      std::vector<uint8_t> au = {0, 0, 0, 1, (uint8_t) (codec == 1 ? 0x02 : 0x41), 0x01};
      const size_t n = 1000 + rng() % 50000;
      for (size_t i = 0; i < n; ++i) {
        au.push_back((uint8_t) (1 + rng() % 255));
      }
      const size_t orig = au.size();
      std::vector<int16_t> qx(120 * 68), qy(120 * 68);
      for (auto &v : qx) {
        v = (int16_t) ((int) (rng() % 3) - 1);
      }
      for (auto &v : qy) {
        v = (int16_t) 0;  // 大量 0：會產生很多 0x00 位元組，必須正確防偽
      }
      std::vector<uint8_t> body, nal;
      flat_mv_wire::encode(hdr(120, 68), qx.data(), qy.data(), body);
      flat_mv_wire::wrap_sei(codec, body, nal);
      // 防偽之後不可以出現 00 00 0x（x≤3），起始碼除外
      for (size_t i = 3; i + 2 < nal.size(); ++i) {
        EXPECT_FALSE(nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] <= 3) << "at " << i;
      }
      au.insert(au.end(), nal.begin(), nal.end());
      std::vector<uint8_t> got;
      const long cut = flat_mv_wire::find_and_extract(au.data(), au.size(), codec, got);
      ASSERT_EQ(cut, (long) orig);
      EXPECT_EQ(got, body);
      // 沒有附加時找不到
      std::vector<uint8_t> none;
      EXPECT_EQ(flat_mv_wire::find_and_extract(au.data(), orig, codec, none), -1);
      // codec 不對時找不到
      EXPECT_EQ(flat_mv_wire::find_and_extract(au.data(), au.size(), 1 - codec, none), -1);
    }
  }
}

TEST(FlatMvWire, RejectsGarbage) {
  std::vector<uint8_t> junk(64, 0xAB);
  flat_mv_wire::header_t out {};
  std::vector<int16_t> dx, dy;
  EXPECT_FALSE(flat_mv_wire::decode(junk.data(), junk.size(), out, dx, dy));
  // 位元流截斷
  std::vector<int16_t> qx(50 * 20, 3), qy(50 * 20, -3);
  std::vector<uint8_t> body;
  flat_mv_wire::encode(hdr(50, 20), qx.data(), qy.data(), body);
  body.resize(body.size() / 2);
  EXPECT_FALSE(flat_mv_wire::decode(body.data(), body.size(), out, dx, dy));
}
