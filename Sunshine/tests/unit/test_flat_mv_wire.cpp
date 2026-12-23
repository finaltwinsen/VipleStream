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

  // 2.1.195 以前的逐格解碼（照抄），當「一次搬 8 格」的基準
  bool ref_decode(const uint8_t *data, size_t len, std::vector<int16_t> &qx, std::vector<int16_t> &qy) {
    flat_mv_wire::header_t h {};
    std::memcpy(&h, data, sizeof(h));
    const int W = h.grid_w;
    const int H = h.grid_h;
    qx.assign((size_t) W * H, 0);
    qy.assign((size_t) W * H, 0);
    flat_mv_wire::bit_reader_t br(data + sizeof(h), len - sizeof(h), h.payload_bits);
    for (int plane = 0; plane < 2; ++plane) {
      std::vector<int16_t> &q = plane == 0 ? qx : qy;
      for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
          uint32_t z = 0;
          if (!br.exp_golomb(z) || z > 131071u) {
            return false;
          }
          const int r = (z & 1u) ? (int) ((z + 1) / 2) : -(int) (z / 2);
          const int a = x > 0 ? q[y * W + x - 1] : 0;
          const int b = y > 0 ? q[(y - 1) * W + x] : 0;
          const int c = (x > 0 && y > 0) ? q[(y - 1) * W + x - 1] : 0;
          const int v = r + flat_mv_wire::med_pred(a, b, c);
          if (v < -32768 || v > 32767) {
            return false;
          }
          q[y * W + x] = (int16_t) v;
        }
      }
    }
    return true;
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

// §REVIEW-1224 P7-2：連續殘差 0 一次搬 8 格，結果（含壞資料被拒收的位置）要和逐格做完全相同
TEST(FlatMvWire, BlockDecodeMatchesPerCellDecode) {
  std::mt19937 rng(20261223);
  auto compare = [](const std::vector<uint8_t> &body) {
    flat_mv_wire::header_t out {};
    std::vector<int16_t> dx, dy, rx, ry;
    const bool ok = flat_mv_wire::decode(body.data(), body.size(), out, dx, dy);
    ASSERT_EQ(ok, ref_decode(body.data(), body.size(), rx, ry));
    ASSERT_EQ(dx, rx);
    ASSERT_EQ(dy, ry);
  };
  for (int iter = 0; iter < 600; ++iter) {
    // 每一種寬度餘數都要有；內容：靜止、整片平移、幾塊在動、每列／每欄不同、滿的亂數
    const int w = iter < 40 ? 1 + iter : (int) (1 + rng() % 200);
    const int h = 1 + rng() % 40;
    std::vector<int16_t> qx(w * h, 0), qy(w * h, 0);
    const int kind = iter % 6;
    const int16_t px = (int16_t) ((int) (rng() % 61) - 30);
    const int16_t py = (int16_t) ((int) (rng() % 61) - 30);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        const size_t i = (size_t) y * w + x;
        if (kind == 1 || (kind == 2 && x > w / 3 && x < w / 2 && y > h / 4)) {
          qx[i] = px;
          qy[i] = py;
        } else if (kind == 3) {
          qx[i] = (int16_t) (y * 3);
          qy[i] = (int16_t) (x / 9);
        } else if (kind == 4) {
          qx[i] = (int16_t) rng();
          qy[i] = (int16_t) rng();
        }
      }
    }
    for (int k = 0; kind == 5 && k < 1 + w * h / 40; ++k) {
      qx[rng() % qx.size()] = (int16_t) ((int) (rng() % 9) - 4);
      qy[rng() % qy.size()] = (int16_t) ((int) (rng() % 9) - 4);
    }
    std::vector<uint8_t> body;
    flat_mv_wire::encode(hdr((uint16_t) w, (uint16_t) h), qx.data(), qy.data(), body);
    compare(body);
    {
      flat_mv_wire::header_t out {};
      std::vector<int16_t> dx, dy;
      ASSERT_TRUE(flat_mv_wire::decode(body.data(), body.size(), out, dx, dy));
      ASSERT_EQ(dx, qx);
      ASSERT_EQ(dy, qy);
    }
    if (body.size() > sizeof(flat_mv_wire::header_t) + 1) {
      // 截短的位元流、少宣告幾個位元、亂掉的位元組
      std::vector<uint8_t> cut(body.begin(), body.begin() + (long) (sizeof(flat_mv_wire::header_t) + rng() % (body.size() - sizeof(flat_mv_wire::header_t))));
      compare(cut);
      flat_mv_wire::header_t less {};
      std::memcpy(&less, body.data(), sizeof(less));
      less.payload_bits -= 1 + rng() % std::min<uint32_t>(less.payload_bits, 9);
      std::vector<uint8_t> bits = body;
      std::memcpy(bits.data(), &less, sizeof(less));
      compare(bits);
      std::vector<uint8_t> bad = body;
      for (int k = 0; k < 3; ++k) {
        bad[sizeof(flat_mv_wire::header_t) + rng() % (bad.size() - sizeof(flat_mv_wire::header_t))] = rng() % 2 ? 0xFF : (uint8_t) rng();
      }
      compare(bad);
    }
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

TEST(FlatMvWire, HostOffStatusRoundTrip) {
  std::vector<uint8_t> body;
  flat_mv_wire::encode(hdr(120, 68, flat_mv_wire::k_flag_static | flat_mv_wire::k_flag_host_off), nullptr, nullptr, body);
  flat_mv_wire::status_t st {};
  st.gpu_ms_x100 = 7130;
  st.cpu_ms_x100 = 7150;
  st.budget_ms_x100 = 1667;
  st.load_pct = 255;  // 欄位是 uint8，>100% 一律夾住；資訊頁用 gpu+cpu/budget 重算
  st.reason = flat_mv_wire::k_host_off_reason_cost;
  flat_mv_wire::append_status(body, st);
  EXPECT_EQ(body.size(), sizeof(flat_mv_wire::header_t) + sizeof(flat_mv_wire::status_t));
  flat_mv_wire::header_t out {};
  std::vector<int16_t> dx, dy;
  ASSERT_TRUE(flat_mv_wire::decode(body.data(), body.size(), out, dx, dy));
  EXPECT_TRUE(out.flags & flat_mv_wire::k_flag_host_off);
  flat_mv_wire::status_t got {};
  ASSERT_TRUE(flat_mv_wire::read_status(body.data(), body.size(), got));
  EXPECT_EQ(got.gpu_ms_x100, 7130);
  EXPECT_EQ(got.cpu_ms_x100, 7150);
  EXPECT_EQ(got.budget_ms_x100, 1667);
  EXPECT_EQ(got.load_pct, 255);
  EXPECT_EQ(got.reason, flat_mv_wire::k_host_off_reason_cost);
}

TEST(FlatMvWire, LowConfidenceHeuristic) {
  // 殘差低、速度慢：正常（pan／text 的向量可靠）
  EXPECT_FALSE(flat_mv_wire::low_confidence(0.01f, 0.05f, 10.0f, 1.0f));
  // 三分之一的格殘差高：新內容／遮擋
  EXPECT_TRUE(flat_mv_wire::low_confidence(0.03f, 0.40f, 5.0f, 1.0f));
  // 有在動且殘差高
  EXPECT_TRUE(flat_mv_wire::low_confidence(0.08f, 0.10f, 8.0f, 2.0f));
  // 單向快平移（速度高、時間差大，但殘差低）→ 不要誤判
  EXPECT_FALSE(flat_mv_wire::low_confidence(0.01f, 0.05f, 20.0f, 30.0f));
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

namespace {
  void push_test_obu(std::vector<uint8_t> &au, uint8_t obu_type, bool has_ext, uint8_t ext, const std::vector<uint8_t> &payload) {
    const uint8_t hdr = (uint8_t) (((obu_type & 0x0Fu) << 3) | (has_ext ? 0x04u : 0u) | 0x02u);
    au.push_back(hdr);
    if (has_ext) {
      au.push_back(ext);
    }
    flat_mv_wire::write_leb128(au, (uint32_t) payload.size());
    au.insert(au.end(), payload.begin(), payload.end());
  }
}  // namespace

TEST(FlatMvWire, Av1ObuPaddingWrapAndStrip) {
  std::mt19937 rng(2026);
  for (int iter = 0; iter < 20; ++iter) {
    // 模擬典型 AV1 AU：TD (2) + SEQ_HDR (1) + FRAME (6, 含 extension byte) + 編碼器普通 OBU_PADDING (15)
    std::vector<uint8_t> au;
    push_test_obu(au, 2, false, 0, {});  // Temporal Delimiter (size 0)
    push_test_obu(au, 1, false, 0, {0x00, 0x01, 0x02, 0x03, 0x04});
    std::vector<uint8_t> frame_payload(1000 + rng() % 20000);
    for (auto &b : frame_payload) {
      b = (uint8_t) (rng() % 256);
    }
    push_test_obu(au, 6, true, 0x28, frame_payload);
    push_test_obu(au, 15, false, 0, {0xAA, 0xBB, 0xCC, 0xDD});  // 非我們的普通 padding

    std::vector<int16_t> qx(120 * 68), qy(120 * 68);
    for (size_t i = 0; i < qx.size(); ++i) {
      qx[i] = (int16_t) ((int) (rng() % 9) - 4);
      qy[i] = (int16_t) ((int) (rng() % 7) - 3);
    }
    std::vector<uint8_t> body, obu, combined;
    flat_mv_wire::encode(hdr(120, 68), qx.data(), qy.data(), body);
    flat_mv_wire::wrap_sei(2, body, obu);
    EXPECT_EQ(obu[0], flat_mv_wire::k_av1_obu_padding_hdr);

    ASSERT_TRUE(flat_mv_wire::append_av1_obu(au.data(), au.size(), obu, combined));
    ASSERT_EQ(combined.size(), au.size() + obu.size());

    std::vector<uint8_t> got;
    const long cut = flat_mv_wire::find_and_extract(combined.data(), combined.size(), 2, got);
    ASSERT_EQ(cut, (long) au.size());
    EXPECT_EQ(got, body);

    flat_mv_wire::header_t out_h {};
    std::vector<int16_t> dx, dy;
    ASSERT_TRUE(flat_mv_wire::decode(got.data(), got.size(), out_h, dx, dy));
    EXPECT_EQ(dx, qx);
    EXPECT_EQ(dy, qy);

    // 沒附加（只有編碼器普通 OBU_PADDING）回 -1；codec 錯配回 -1
    std::vector<uint8_t> none;
    EXPECT_EQ(flat_mv_wire::find_and_extract(au.data(), au.size(), 2, none), -1);
    EXPECT_EQ(flat_mv_wire::find_and_extract(combined.data(), combined.size(), 1, none), -1);
    EXPECT_EQ(flat_mv_wire::find_and_extract(combined.data(), combined.size(), 0, none), -1);
  }
}

TEST(FlatMvWire, Av1AppendFixesMissingSizeField) {
  std::vector<uint8_t> au;
  push_test_obu(au, 2, false, 0, {});
  // 最後一個 OBU 故意不帶 obu_has_size_field (0x02 = 0)
  au.push_back((6u << 3) | 0x04u);  // FRAME + ext, no size field
  au.push_back(0x10);               // ext byte
  const std::vector<uint8_t> raw_frame = {0x11, 0x22, 0x33, 0x44, 0x55};
  au.insert(au.end(), raw_frame.begin(), raw_frame.end());

  std::vector<int16_t> qx(16 * 9, 2), qy(16 * 9, -1);
  std::vector<uint8_t> body, obu, combined;
  flat_mv_wire::encode(hdr(16, 9), qx.data(), qy.data(), body);
  flat_mv_wire::wrap_sei(2, body, obu);

  ASSERT_TRUE(flat_mv_wire::append_av1_obu(au.data(), au.size(), obu, combined));
  std::vector<uint8_t> got;
  const long cut = flat_mv_wire::find_and_extract(combined.data(), combined.size(), 2, got);
  ASSERT_GT(cut, 0);
  EXPECT_EQ((size_t) cut, combined.size() - obu.size());
  EXPECT_EQ(got, body);
}

TEST(FlatMvWire, Av1RejectsMalformedObu) {
  std::vector<uint8_t> body, obu;
  flat_mv_wire::encode(hdr(8, 8, flat_mv_wire::k_flag_static), nullptr, nullptr, body);
  flat_mv_wire::wrap_sei(2, body, obu);

  // forbidden_bit = 1
  std::vector<uint8_t> bad_forbidden = {0x80 | (2u << 3) | 0x02u, 0x00};
  std::vector<uint8_t> out;
  EXPECT_FALSE(flat_mv_wire::append_av1_obu(bad_forbidden.data(), bad_forbidden.size(), obu, out));
  EXPECT_EQ(flat_mv_wire::find_and_extract(bad_forbidden.data(), bad_forbidden.size(), 2, out), -1);

  // 截斷的 LEB128 / 越界長度
  std::vector<uint8_t> bad_len = {(6u << 3) | 0x02u, 0x50, 0x01, 0x02};
  EXPECT_FALSE(flat_mv_wire::append_av1_obu(bad_len.data(), bad_len.size(), obu, out));
  EXPECT_EQ(flat_mv_wire::find_and_extract(bad_len.data(), bad_len.size(), 2, out), -1);
}
