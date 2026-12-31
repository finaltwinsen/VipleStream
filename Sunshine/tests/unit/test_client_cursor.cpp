/**
 * @file tests/unit/test_client_cursor.cpp
 * @brief §CLIENT-CURSOR：游標改由觀看端顯示的主機端純邏輯（src/client_cursor.h）。
 *
 * 涵蓋：0x5516／0x5517 編碼解析（長度與範圍）、Windows 點陣轉 BGRA（alpha 全 0 的 32 位元、單色遮罩、
 * 反相像素補白邊、超過 128 的縮放與熱點在邊界）、形狀編號與最近 16 個快取、送出計畫
 * （送一半換形狀、同一個游標來回切換 1000 次不重送、17 種形狀輪流、送失敗重試）、
 * 狀態判斷（剪裁範圍、被拉回去：快速移動與延遲抖動不誤判、CAPTURED 維持與加倍、連續 60 秒沒事歸零）。
 *
 * 獨立編譯：scripts/ut/ut_mingw.sh . test_client_cursor（只依賴這個標頭）。
 */
#include "../tests_common.h"

#include <src/client_cursor.h>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

using namespace client_cursor;

namespace {

shape_t solid_shape(std::uint16_t w, std::uint16_t h, std::uint16_t hot_x, std::uint16_t hot_y,
                    std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a = 255) {
  shape_t s;
  s.width = w;
  s.height = h;
  s.hot_x = hot_x;
  s.hot_y = hot_y;
  s.bgra.assign(static_cast<std::size_t>(w) * h * 4, 0);
  for (std::size_t i = 0; i + 3 < s.bgra.size(); i += 4) {
    s.bgra[i] = b;
    s.bgra[i + 1] = g;
    s.bgra[i + 2] = r;
    s.bgra[i + 3] = a;
  }
  return s;
}

shape_t shape_with_seed(std::uint16_t seed) {
  auto s = solid_shape(2, 2, 0, 0, static_cast<std::uint8_t>(seed), 0, 0);
  return s;
}

void set_px(std::vector<std::uint8_t> &bgra, std::uint32_t w, std::uint32_t x, std::uint32_t y,
            std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a) {
  auto *p = &bgra[(static_cast<std::size_t>(y) * w + x) * 4];
  p[0] = b;
  p[1] = g;
  p[2] = r;
  p[3] = a;
}

std::array<std::uint8_t, 4> get_px(const shape_t &s, std::uint32_t x, std::uint32_t y) {
  const auto *p = &s.bgra[(static_cast<std::size_t>(y) * s.width + x) * 4];
  return {p[0], p[1], p[2], p[3]};
}

// 假觀看端：照 ClientCursor.h 的規則組形狀（依編號收集各段，收齊才算完整），並記錄收到的狀態。
struct fake_client_t {
  struct rx_t {
    shape_t meta;
    std::vector<std::uint8_t> data;
    std::vector<char> filled;
    bool complete = false;
  };
  std::unordered_map<std::uint16_t, rx_t> shapes;
  std::map<std::uint16_t, int> chunks_by_id;
  int chunks = 0;
  std::vector<std::pair<state_e, std::uint16_t>> states;

  void receive_chunk(const shape_chunk_t &c) {
    auto &rx = shapes[c.shape_id];
    if (rx.data.empty()) {
      rx.meta.width = c.width;
      rx.meta.height = c.height;
      rx.meta.hot_x = c.hot_x;
      rx.meta.hot_y = c.hot_y;
      const std::size_t total = static_cast<std::size_t>(c.width) * c.height * 4;
      rx.data.assign(total, 0);
      rx.filled.assign(total, 0);
      rx.meta.bgra.assign(total, 0);
    }
    EXPECT_EQ(c.width, rx.meta.width);
    EXPECT_EQ(c.height, rx.meta.height);
    for (std::uint16_t i = 0; i < c.length; ++i) {
      rx.data[c.offset + i] = c.data[i];
      rx.filled[c.offset + i] = 1;
    }
    ++chunks;
    ++chunks_by_id[c.shape_id];
    rx.complete = std::all_of(rx.filled.begin(), rx.filled.end(), [](char v) { return v != 0; });
    if (rx.complete) {
      rx.meta.bgra = rx.data;
    }
  }

  void receive_state(state_e s, std::uint16_t shape_id) {
    states.emplace_back(s, shape_id);
    if (shape_id != 0) {
      // 主機先送完形狀才送引用它的狀態：收到狀態時形狀必須已收齊。
      ASSERT_TRUE(shapes.count(shape_id) && shapes[shape_id].complete);
    }
  }

  bool has_complete(std::uint16_t id) const {
    const auto it = shapes.find(id);
    return it != shapes.end() && it->second.complete;
  }
};

// 模擬 stream.cpp 控制執行緒的一圈：形狀每圈最多 8 段，送完才送狀態（含位置重送判斷）。
void run_tick(sender_t &sender, fake_client_t &client, const shape_t *current, state_e state,
              std::uint16_t x = 0, std::uint16_t y = 0, std::uint64_t now_ms = 0, bool client_no_draw = false) {
  if (current) {
    sender.set_current_shape(*current);
  }
  sender.set_client_no_draw(client_no_draw);
  shape_chunk_t chunk;
  int sent = 0;
  while (sent < kMaxChunksPerTick && sender.next_chunk(chunk)) {
    client.receive_chunk(chunk);
    sender.chunk_sent(chunk.length);
    ++sent;
  }
  const auto id = sender.current_id();
  if (!sender.shape_chunk_due() &&
      (sender.state_due(state, id) || sender.position_resend_due(state, id, x, y, now_ms))) {
    client.receive_state(state, id);
    sender.state_sent(state, id, x, y, now_ms);
  }
}

sample_t shown_at(int x, int y) {
  sample_t s;
  s.visibility = cursor_visibility::sample_e::shown;
  s.pos_valid = true;
  s.x = x;
  s.y = y;
  s.clip_valid = true;
  s.clip_left = 0;
  s.clip_top = 0;
  s.clip_right = 1920;
  s.clip_bottom = 1080;
  s.screen_width = 1920;
  s.screen_height = 1080;
  return s;
}

/// 一次「被拉回去」：觀看端目標在 (ax, ay)，主機游標停在 (hx, hy)。回傳最後一步的狀態，
/// now 推進到被算那一刻（第一步定住位置、第二步 stale 10 ms、第三步確認）。
state_e pull_once(tracker_t &t, std::uint64_t &now, int ax, int ay, int hx, int hy) {
  t.note_absolute(ax, ay, now);
  EXPECT_EQ(t.step(shown_at(hx, hy), now), state_e::free);
  now += kPullStaleMs;
  EXPECT_EQ(t.step(shown_at(hx, hy), now), state_e::free);
  now += 8;
  return t.step(shown_at(hx, hy), now);
}

/// 連續被拉回去三次（真實規格：1 秒內 3 次）應進 CAPTURED。回傳進 CAPTURED 的時刻。
std::uint64_t pull_into_captured(tracker_t &t, std::uint64_t &now) {
  EXPECT_EQ(pull_once(t, now, 200, 100, 900, 500), state_e::free);  // 第 1 次（host 停在 900,500）
  now += 100;
  EXPECT_EQ(pull_once(t, now, 300, 100, 900, 500), state_e::free);  // 第 2 次
  now += 100;
  EXPECT_EQ(pull_once(t, now, 400, 100, 900, 500), state_e::captured);  // 第 3 次
  return now;
}

}  // namespace

TEST(ClientCursor, StateWireRoundTrip) {
  state_msg_t s;
  s.state = state_e::captured;
  s.shape_id = 513;
  s.x = 65535;
  s.y = 12345;
  s.display_width = 2560;
  s.display_height = 1440;
  std::uint8_t buf[kStateWireSize] = {};
  ASSERT_TRUE(encode_state(s, buf));
  EXPECT_EQ(buf[0], 1);
  EXPECT_EQ(buf[1], kKindState);
  EXPECT_EQ(buf[2], 3);
  EXPECT_EQ(buf[3], 0);
  EXPECT_EQ(get_u16(buf + 14), 0);
  state_msg_t out;
  ASSERT_TRUE(parse_state(buf, sizeof(buf), out));
  EXPECT_EQ(out, s);
}

TEST(ClientCursor, StateWireRejectsAndClamps) {
  std::uint8_t buf[kStateWireSize] = {};
  state_msg_t s;
  s.state = state_e::unknown;
  ASSERT_TRUE(encode_state(s, buf));
  state_msg_t out;
  EXPECT_FALSE(parse_state(buf, kStateWireSize - 1, out));
  EXPECT_FALSE(parse_state(nullptr, kStateWireSize, out));
  std::array<std::uint8_t, kStateWireSize> bad {};
  std::copy(std::begin(buf), std::end(buf), bad.begin());
  bad[0] = 2;
  EXPECT_FALSE(parse_state(bad.data(), bad.size(), out));
  bad = {};
  std::copy(std::begin(buf), std::end(buf), bad.begin());
  bad[1] = kKindShape;
  EXPECT_FALSE(parse_state(bad.data(), bad.size(), out));
  bad = {};
  std::copy(std::begin(buf), std::end(buf), bad.begin());
  bad[2] = 9;  // 未認得的狀態照 ClientCursor.h 對成 unknown，不整則丟棄
  ASSERT_TRUE(parse_state(bad.data(), bad.size(), out));
  EXPECT_EQ(out.state, state_e::unknown);
  // 比版本 1 長的照樣收
  std::uint8_t longer[kStateWireSize + 3] = {};
  std::copy(std::begin(buf), std::end(buf), std::begin(longer));
  EXPECT_TRUE(parse_state(longer, sizeof(longer), out));
  // 編不合法的狀態值
  s.state = static_cast<state_e>(9);
  EXPECT_FALSE(encode_state(s, buf));
}

TEST(ClientCursor, ShapeChunkWire) {
  const std::uint8_t data[4] = {10, 20, 30, 40};
  std::uint8_t buf[kShapeHeaderSize + 4] = {};
  ASSERT_TRUE(encode_shape_chunk(7, 4, 4, 3, 0, 60, data, 4, buf));
  EXPECT_EQ(buf[0], 1);
  EXPECT_EQ(buf[1], kKindShape);
  EXPECT_EQ(get_u16(buf + 4), 7);
  EXPECT_EQ(static_cast<std::uint32_t>(get_u16(buf + 14)) | (static_cast<std::uint32_t>(get_u16(buf + 16)) << 16), 60u);
  EXPECT_EQ(get_u16(buf + 18), 4);
  shape_chunk_t c;
  ASSERT_TRUE(parse_shape_chunk(buf, sizeof(buf), c));
  EXPECT_EQ(c.shape_id, 7);
  EXPECT_EQ(c.width, 4);
  EXPECT_EQ(c.height, 4);
  EXPECT_EQ(c.hot_x, 3);
  EXPECT_EQ(c.offset, 60u);
  EXPECT_EQ(c.length, 4);
  EXPECT_EQ(c.data[0], 10);
  EXPECT_EQ(c.data[3], 40);
}

TEST(ClientCursor, ShapeChunkRangeRejects) {
  shape_chunk_t c;
  std::uint8_t buf[kShapeHeaderSize + 4] = {};
  const std::uint8_t data[4] = {1, 2, 3, 4};
  ASSERT_TRUE(encode_shape_chunk(1, 4, 4, 0, 0, 0, data, 4, buf));
  // 解析端反例：編號 0、寬 0、寬超過 128、熱點等於寬、長度 0、長度超過 1024、起點超出總長、長度超出總長、緩衝太短
  struct bad_case {
    std::uint16_t id, w, h, hx, hy, len;
    std::uint32_t off;
  };
  for (const auto b : std::vector<bad_case> {
           {0, 4, 4, 0, 0, 4, 0}, {1, 0, 4, 0, 0, 4, 0}, {1, 129, 4, 0, 0, 4, 0}, {1, 4, 0, 0, 0, 4, 0},
           {1, 4, 129, 0, 0, 4, 0}, {1, 4, 4, 4, 0, 4, 0}, {1, 4, 4, 0, 4, 4, 0}, {1, 4, 4, 0, 0, 0, 0},
           {1, 4, 4, 0, 0, 1025, 0}, {1, 4, 4, 0, 0, 4, 64}, {1, 4, 4, 0, 0, 8, 60}}) {
    std::uint8_t tmp[kShapeHeaderSize] = {};
    tmp[0] = 1;
    tmp[1] = kKindShape;
    put_u16(tmp + 4, b.id);
    put_u16(tmp + 6, b.w);
    put_u16(tmp + 8, b.h);
    put_u16(tmp + 10, b.hx);
    put_u16(tmp + 12, b.hy);
    tmp[14] = static_cast<std::uint8_t>(b.off & 0xFF);
    tmp[18] = static_cast<std::uint8_t>(b.len & 0xFF);
    tmp[19] = static_cast<std::uint8_t>((b.len >> 8) & 0xFF);
    std::vector<std::uint8_t> big(kShapeHeaderSize + 2048, 0);
    std::copy(std::begin(tmp), std::end(tmp), big.begin());
    EXPECT_FALSE(parse_shape_chunk(big.data(), big.size(), c)) << "id=" << b.id << " w=" << b.w << " len=" << b.len;
    EXPECT_FALSE(encode_shape_chunk(b.id, b.w, b.h, b.hx, b.hy, b.off, data, b.len, buf)) << "encode";
  }
  EXPECT_FALSE(parse_shape_chunk(buf, kShapeHeaderSize + 3, c));  // 資料比聲明的短
  EXPECT_FALSE(parse_shape_chunk(buf, kShapeHeaderSize - 1, c));
}

TEST(ClientCursor, DrawWire) {
  std::uint8_t buf[kC2sWireSize] = {};
  bool out = false;
  encode_draw(true, buf);
  EXPECT_EQ(buf[0], 1);
  EXPECT_EQ(buf[1], 1);
  ASSERT_TRUE(parse_draw(buf, sizeof(buf), out));
  EXPECT_TRUE(out);
  encode_draw(false, buf);
  ASSERT_TRUE(parse_draw(buf, sizeof(buf), out));
  EXPECT_FALSE(out);
  EXPECT_FALSE(parse_draw(buf, 3, out));
  EXPECT_FALSE(parse_draw(nullptr, 4, out));
  buf[0] = 0;
  EXPECT_FALSE(parse_draw(buf, sizeof(buf), out));
  buf[0] = 1;
  buf[1] = 2;
  EXPECT_FALSE(parse_draw(buf, sizeof(buf), out));
}

TEST(ClientCursor, ColorWithAlphaCopied) {
  raw_image_t raw;
  raw.width = 2;
  raw.height = 2;
  raw.color.assign(16, 0);
  set_px(raw.color, 2, 0, 0, 1, 2, 3, 255);
  set_px(raw.color, 2, 1, 0, 4, 5, 6, 0);  // alpha 0 但整張不是全 0：照 alpha，顏色保留
  set_px(raw.color, 2, 0, 1, 7, 8, 9, 128);
  set_px(raw.color, 2, 1, 1, 10, 11, 12, 255);
  shape_t s;
  ASSERT_TRUE(windows_to_bgra(raw, s));
  EXPECT_EQ(s.bgra, raw.color);
  EXPECT_EQ(s.hot_x, 0);
}

TEST(ClientCursor, ColorAlphaAllZeroUsesAndMask) {
  raw_image_t raw;
  raw.width = 4;
  raw.height = 1;
  raw.hot_x = 2;
  raw.color.assign(16, 0);
  set_px(raw.color, 4, 0, 0, 10, 0, 0, 0);
  set_px(raw.color, 4, 1, 0, 20, 0, 0, 0);
  set_px(raw.color, 4, 2, 0, 30, 0, 0, 0);
  set_px(raw.color, 4, 3, 0, 40, 0, 0, 0);
  raw.mask_stride = 1;
  raw.mask = {0b10100000};  // AND=1（第 0、2 像素）透明，AND=0 不透明
  shape_t s;
  ASSERT_TRUE(windows_to_bgra(raw, s));
  EXPECT_EQ(get_px(s, 0, 0), (std::array<std::uint8_t, 4> {0, 0, 0, 0}));
  EXPECT_EQ(get_px(s, 1, 0), (std::array<std::uint8_t, 4> {20, 0, 0, 255}));
  EXPECT_EQ(get_px(s, 2, 0), (std::array<std::uint8_t, 4> {0, 0, 0, 0}));
  EXPECT_EQ(get_px(s, 3, 0), (std::array<std::uint8_t, 4> {40, 0, 0, 255}));
  EXPECT_EQ(s.hot_x, 2);
}

TEST(ClientCursor, ColorAlphaAllZeroNoMaskIsOpaque) {
  raw_image_t raw;
  raw.width = 2;
  raw.height = 1;
  raw.color = {1, 2, 3, 0, 4, 5, 6, 0};
  shape_t s;
  ASSERT_TRUE(windows_to_bgra(raw, s));
  EXPECT_EQ(get_px(s, 0, 0), (std::array<std::uint8_t, 4> {1, 2, 3, 255}));
  EXPECT_EQ(get_px(s, 1, 0), (std::array<std::uint8_t, 4> {4, 5, 6, 255}));
}

TEST(ClientCursor, MonochromeMaskAndInvertedOutline) {
  raw_image_t raw;
  raw.width = 2;
  raw.height = 2;
  raw.mask_stride = 1;
  // AND 列（上）: 10 / 01；XOR 列（下）: 01 / 11
  // (0,0) AND1 XOR0 透明；(1,0) AND0 XOR1 白；(0,1) AND0 XOR1 白；(1,1) AND1 XOR1 反相
  raw.mask = {0b10000000, 0b01000000, 0b01000000, 0b11000000};
  shape_t s;
  ASSERT_TRUE(windows_to_bgra(raw, s));
  EXPECT_EQ(get_px(s, 1, 0), (std::array<std::uint8_t, 4> {255, 255, 255, 255}));
  EXPECT_EQ(get_px(s, 0, 1), (std::array<std::uint8_t, 4> {255, 255, 255, 255}));
  EXPECT_EQ(get_px(s, 1, 1), (std::array<std::uint8_t, 4> {0, 0, 0, 255}));      // 反相像素畫成黑
  EXPECT_EQ(get_px(s, 0, 0), (std::array<std::uint8_t, 4> {255, 255, 255, 255}));  // 外圍原本透明處補白
}

TEST(ClientCursor, MonochromeBlackAndTransparentStay) {
  raw_image_t raw;
  raw.width = 3;
  raw.height = 1;
  raw.mask_stride = 1;
  raw.mask = {0b01000000, 0b00000000};  // AND: 黑 透明 白前身…(0,0)AND0/XOR0 黑；(1,0)AND1/XOR0 透明；(2,0)AND0/XOR0 黑
  shape_t s;
  ASSERT_TRUE(windows_to_bgra(raw, s));
  EXPECT_EQ(get_px(s, 0, 0), (std::array<std::uint8_t, 4> {0, 0, 0, 255}));
  EXPECT_EQ(get_px(s, 1, 0), (std::array<std::uint8_t, 4> {0, 0, 0, 0}));
  EXPECT_EQ(get_px(s, 2, 0), (std::array<std::uint8_t, 4> {0, 0, 0, 255}));
}

TEST(ClientCursor, RawRejectsBadInput) {
  shape_t s;
  raw_image_t raw;
  EXPECT_FALSE(windows_to_bgra(raw, s));  // 寬高 0
  raw.width = 2;
  raw.height = 2;
  raw.color.assign(12, 0);  // 尺寸不符
  EXPECT_FALSE(windows_to_bgra(raw, s));
  raw.color.clear();        // 單色但沒有遮罩
  EXPECT_FALSE(windows_to_bgra(raw, s));
  raw.mask_stride = 1;
  raw.mask.assign(3, 0);  // 單色需要 2*height 列
  EXPECT_FALSE(windows_to_bgra(raw, s));
}

TEST(ClientCursor, DownscaleAreaAverageAlphaWeighted) {
  // 256x1：偶數像素不透明白、奇數像素全透明 → 縮到 128x1 後每一格 alpha = 平均(255,0)=128，顏色是 alpha 加權的白（不是灰）。
  raw_image_t raw;
  raw.width = 256;
  raw.height = 1;
  raw.color.assign(256 * 4, 0);
  for (std::uint32_t x = 0; x < 256; x += 2) {
    set_px(raw.color, 256, x, 0, 255, 255, 255, 255);
  }
  shape_t s;
  ASSERT_TRUE(windows_to_bgra(raw, s));
  EXPECT_EQ(s.width, 128);
  EXPECT_EQ(s.height, 1);
  for (std::uint32_t x = 0; x < 128; ++x) {
    EXPECT_EQ(get_px(s, x, 0), (std::array<std::uint8_t, 4> {255, 255, 255, 128})) << x;
  }
}

TEST(ClientCursor, DownscaleKeepsProportionsAndHotspotInside) {
  raw_image_t raw;
  raw.width = 256;
  raw.height = 256;
  raw.hot_x = 255;  // 熱點在邊界（最後一像素）
  raw.hot_y = 255;
  raw.color.assign(static_cast<std::size_t>(256) * 256 * 4, 0);
  for (std::uint32_t y = 0; y < 256; ++y) {
    for (std::uint32_t x = 0; x < 256; ++x) {
      if (x < 128) {
        set_px(raw.color, 256, x, y, 0, 0, 0, 255);
      } else {
        set_px(raw.color, 256, x, y, 255, 255, 255, 255);
      }
    }
  }
  shape_t s;
  ASSERT_TRUE(windows_to_bgra(raw, s));
  EXPECT_EQ(s.width, 128);
  EXPECT_EQ(s.height, 128);
  EXPECT_LT(s.hot_x, s.width);
  EXPECT_LT(s.hot_y, s.height);
  EXPECT_EQ(get_px(s, 0, 0), (std::array<std::uint8_t, 4> {0, 0, 0, 255}));
  EXPECT_EQ(get_px(s, 127, 0), (std::array<std::uint8_t, 4> {255, 255, 255, 255}));

  // 寬高比例不同：256x128 縮到 128x64
  shape_t wide = solid_shape(2, 1, 0, 0, 0, 0, 0);
  wide.width = 256;
  wide.height = 128;
  wide.bgra.assign(static_cast<std::size_t>(256) * 128 * 4, 200);
  wide.hot_x = 255;
  wide.hot_y = 127;
  shape_t w;
  ASSERT_TRUE(fit_within_max_dim(wide, w));
  EXPECT_EQ(w.width, 128);
  EXPECT_EQ(w.height, 64);
  EXPECT_EQ(w.hot_x, 127);
  EXPECT_EQ(w.hot_y, 63);

  // 熱點在原尺寸的邊界、不縮放時維持在界內；超出範圍的熱點夾到最後一像素。
  auto small = solid_shape(4, 4, 3, 3, 1, 2, 3);
  shape_t sm;
  ASSERT_TRUE(fit_within_max_dim(small, sm));
  EXPECT_EQ(sm.hot_x, 3);
  EXPECT_LT(sm.hot_x, sm.width);
  small.hot_x = 99;
  small.hot_y = 99;
  ASSERT_TRUE(fit_within_max_dim(small, sm));
  EXPECT_EQ(sm.hot_x, sm.width - 1);
  EXPECT_EQ(sm.hot_y, sm.height - 1);
}

TEST(ClientCursor, AllocatorWrapsAndSkipsRecent) {
  using slot_e = shape_id_allocator_t::slot_e;
  shape_id_allocator_t a {65535};
  const auto free_all = [](std::uint16_t) { return slot_e::free_id; };
  EXPECT_EQ(a.allocate(free_all), 65535);
  EXPECT_EQ(a.allocate(free_all), 1);  // 回到 1
  EXPECT_EQ(a.allocate(free_all), 2);

  shape_id_allocator_t b {65535};
  const auto one_is_recent = [](std::uint16_t id) {
    return id == 1 ? slot_e::in_use_recent : slot_e::free_id;
  };
  EXPECT_EQ(b.allocate(one_is_recent), 65535);
  EXPECT_EQ(b.allocate(one_is_recent), 2);  // 跳過還在快取裡的 1

  shape_id_allocator_t c {1};
  const auto one_is_evictable = [](std::uint16_t id) {
    return id == 1 ? slot_e::in_use_evictable : slot_e::in_use_recent;
  };
  EXPECT_EQ(c.allocate(one_is_evictable), 1);  // 已淘汰的可重用
}

TEST(ClientCursor, CacheSameContentSameId) {
  shape_cache_t cache;
  const auto a = shape_with_seed(1);
  const auto b = shape_with_seed(2);
  EXPECT_EQ(cache.id_for(a), 1);
  EXPECT_EQ(cache.id_for(a), 1);  // 內容完全一樣才同號
  EXPECT_EQ(cache.id_for(b), 2);
  auto diff_hot = a;
  diff_hot.hot_x = 1;
  EXPECT_EQ(cache.id_for(diff_hot), 3);  // 熱點不同也算不同形狀
  auto diff_px = a;
  diff_px.bgra[0] ^= 1;
  EXPECT_EQ(cache.id_for(diff_px), 4);
  EXPECT_EQ(cache.id_for(shape_t {}), 0);  // 不合法的形狀不配編號
  cache.reset();
  EXPECT_EQ(cache.id_for(b), 1);  // 重新連上從 1 重新開始
}

TEST(ClientCursor, SenderToggle1000TimesNoResend) {
  sender_t sender;
  fake_client_t client;
  const auto a = shape_with_seed(1);
  const auto b = shape_with_seed(2);
  run_tick(sender, client, &a, state_e::free);
  run_tick(sender, client, &b, state_e::free);
  ASSERT_TRUE(client.has_complete(1));
  ASSERT_TRUE(client.has_complete(2));
  const int chunks_after_both = client.chunks;
  ASSERT_EQ(chunks_after_both, 2);  // 2x2x4=16 位元組，一段就夠
  for (int i = 0; i < 1000; ++i) {
    run_tick(sender, client, (i % 2 == 0) ? &a : &b, state_e::free);
  }
  EXPECT_EQ(client.chunks, chunks_after_both);  // 來回切換 1000 次不重送形狀
  // 狀態有跟著切換（編號 1/2 交替），但每一則引用的形狀都已收齊（receive_state 內有檢查）。
  EXPECT_EQ(client.states.size(), 1002u);
}

TEST(ClientCursor, SenderAbandonsHalfSentShape) {
  sender_t sender;
  fake_client_t client;
  // 128x128 = 64 段，每圈最多 8 段
  auto big = solid_shape(128, 128, 0, 0, 9, 9, 9);
  const auto small = shape_with_seed(3);

  sender.set_current_shape(big);
  const auto big_id = sender.current_id();
  shape_chunk_t chunk;
  int sent = 0;
  while (sent < 3 && sender.next_chunk(chunk)) {
    EXPECT_EQ(chunk.offset, static_cast<std::uint32_t>(sent * kShapeChunkMax));
    client.receive_chunk(chunk);
    sender.chunk_sent(chunk.length);
    ++sent;
  }
  ASSERT_TRUE(sender.shape_chunk_due());

  // 送到一半換成另一個形狀：先送完新的，狀態只能引用新的。
  run_tick(sender, client, &small, state_e::free);
  ASSERT_FALSE(client.states.empty());
  EXPECT_EQ(client.states.back().second, sender.current_id());
  EXPECT_TRUE(client.has_complete(sender.current_id()));
  EXPECT_EQ(big_id, 1);
  EXPECT_FALSE(client.has_complete(big_id));  // 半套不算收齊

  // 切回來：從頭重送（同一個編號），第一段 offset 從 0 開始。
  sender.set_current_shape(big);
  ASSERT_TRUE(sender.next_chunk(chunk));
  EXPECT_EQ(chunk.shape_id, big_id);
  EXPECT_EQ(chunk.offset, 0u);
  client.receive_chunk(chunk);
  sender.chunk_sent(chunk.length);
  for (int guard = 0; guard < 64 && sender.shape_chunk_due(); ++guard) {
    run_tick(sender, client, &big, state_e::free);
  }
  EXPECT_FALSE(sender.shape_chunk_due());
  EXPECT_TRUE(client.has_complete(big_id));
  // 補送完之後狀態才引用它（最後一則狀態的形狀已收齊，receive_state 已檢查）
  run_tick(sender, client, &big, state_e::free);
  EXPECT_EQ(client.states.back().second, big_id);
}

TEST(ClientCursor, SenderRetriesFailedChunk) {
  // 送失敗的定義：不呼叫 chunk_sent。下一圈再問，拿到的還是同一段（offset 不動），不會漏。
  sender_t sender;
  const auto a = solid_shape(64, 64, 0, 0, 5, 6, 7);  // 16 段
  sender.set_current_shape(a);
  shape_chunk_t first, again;
  ASSERT_TRUE(sender.next_chunk(first));
  ASSERT_TRUE(sender.next_chunk(again));  // 假裝上一段送失敗
  EXPECT_EQ(again.offset, first.offset);
  EXPECT_EQ(again.length, first.length);
  // 成功送出第一段之後才推進；第二段失敗時停在第二段。
  sender.chunk_sent(first.length);
  shape_chunk_t second;
  ASSERT_TRUE(sender.next_chunk(second));
  EXPECT_EQ(second.offset, first.length);
  ASSERT_TRUE(sender.next_chunk(again));
  EXPECT_EQ(again.offset, second.offset);
  EXPECT_TRUE(sender.shape_chunk_due());
}

TEST(ClientCursor, SenderFailedStateSendIsRetriedByCaller) {
  // 狀態送失敗的定義：不呼叫 state_sent。state_due 持續為真，下一圈重送；送成功才不再送。
  sender_t sender;
  const auto a = shape_with_seed(1);
  fake_client_t client;
  run_tick(sender, client, &a, state_e::free);
  ASSERT_EQ(client.states.size(), 1u);
  EXPECT_FALSE(sender.state_due(state_e::free, sender.current_id()));
  EXPECT_TRUE(sender.state_due(state_e::hidden, sender.current_id()));
  EXPECT_TRUE(sender.state_due(state_e::free, sender.current_id() + 1));
}

TEST(ClientCursor, SenderSeventeenShapesResendWithSameId) {
  sender_t sender;
  fake_client_t client;
  std::vector<shape_t> shapes;
  for (int i = 0; i < 17; ++i) {
    shapes.push_back(shape_with_seed(static_cast<std::uint16_t>(i + 1)));
  }
  std::map<std::uint16_t, std::uint16_t> id_by_seed;
  for (int round = 0; round < 3; ++round) {
    for (std::size_t i = 0; i < shapes.size(); ++i) {
      run_tick(sender, client, &shapes[i], state_e::free);
      const auto id = sender.current_id();
      if (round == 0) {
        id_by_seed[static_cast<std::uint16_t>(i + 1)] = id;
      }
      EXPECT_EQ(id, id_by_seed[static_cast<std::uint16_t>(i + 1)]) << "編號不變 round=" << round << " i=" << i;
      EXPECT_TRUE(client.has_complete(id));
    }
  }
  // 17 種輪流（>16 的最近名單）每一輪每個形狀都要重送：LIFO 淘汰會讓上一輪最舊的先被淘汰，整圈都重送。
  for (std::size_t i = 0; i < shapes.size(); ++i) {
    const auto id = id_by_seed[static_cast<std::uint16_t>(i + 1)];
    EXPECT_EQ(client.chunks_by_id[id], 3) << "seed=" << i + 1;  // 每輪各送一次（2x2 一段）
  }
}

TEST(ClientCursor, SenderSixteenShapesNoResend) {
  sender_t sender;
  fake_client_t client;
  std::vector<shape_t> shapes;
  for (int i = 0; i < 16; ++i) {
    shapes.push_back(shape_with_seed(static_cast<std::uint16_t>(i + 1)));
  }
  for (int round = 0; round < 2; ++round) {
    for (const auto &s : shapes) {
      run_tick(sender, client, &s, state_e::free);
    }
  }
  for (const auto &[id, n] : client.chunks_by_id) {
    EXPECT_EQ(n, 1) << "id=" << id;
  }
}

TEST(ClientCursor, SenderPositionResendInterval) {
  // 補充協定：觀看端還沒自己畫（還沒收到 0x5517 也算）、FREE、位置變了 → 每 100 ms 最多重送一次狀態（帶最新位置）。
  sender_t sender;
  fake_client_t client;
  const auto a = shape_with_seed(1);

  run_tick(sender, client, &a, state_e::free, 100, 200, 1000);
  ASSERT_EQ(client.states.size(), 1u);  // 首送

  run_tick(sender, client, &a, state_e::free, 150, 200, 1099);  // 間隔未滿 100 ms
  EXPECT_EQ(client.states.size(), 1u);
  run_tick(sender, client, &a, state_e::free, 150, 200, 1100);  // 滿 100 ms：重送
  ASSERT_EQ(client.states.size(), 2u);
  EXPECT_EQ(client.states.back().first, state_e::free);
  EXPECT_EQ(client.states.back().second, sender.current_id());

  run_tick(sender, client, &a, state_e::free, 150, 200, 1150);  // 位置沒變（即使間隔已滿）：不送
  EXPECT_EQ(client.states.size(), 2u);

  run_tick(sender, client, &a, state_e::free, 151, 200, 1160);  // 又變了，但間隔還沒滿（上次 1100）
  EXPECT_EQ(client.states.size(), 2u);
  run_tick(sender, client, &a, state_e::free, 151, 200, 1200);
  EXPECT_EQ(client.states.size(), 3u);

  // 純邏輯層再確認：只改變 y 也算位置改變；FREE 以外不重送（state 改變本身由 state_due 負責首送）。
  EXPECT_FALSE(sender.position_resend_due(state_e::free, sender.current_id(), 151, 200, 5000));
  EXPECT_TRUE(sender.position_resend_due(state_e::free, sender.current_id(), 151, 201, 5000));
  EXPECT_FALSE(sender.position_resend_due(state_e::hidden, sender.current_id(), 200, 200, 5000));
  EXPECT_FALSE(sender.position_resend_due(state_e::captured, sender.current_id(), 200, 200, 5000));
  EXPECT_FALSE(sender.position_resend_due(state_e::unknown, sender.current_id(), 200, 200, 5000));
}

TEST(ClientCursor, SenderPositionResendStopsWhenViewerDraws) {
  // 觀看端已經在自己畫（最近一次 0x5517 是 1）之後：只剩 state/shapeId 改變才送，位置變化不重送。
  sender_t sender;
  fake_client_t client;
  const auto a = shape_with_seed(1);
  const auto b = shape_with_seed(2);

  run_tick(sender, client, &a, state_e::free, 100, 100, 1000, false);
  ASSERT_EQ(client.states.size(), 1u);

  run_tick(sender, client, &a, state_e::free, 300, 100, 2000, true);  // 切成觀看端自己畫：位置變了也不重送
  EXPECT_EQ(client.states.size(), 1u);
  EXPECT_FALSE(sender.position_resend_due(state_e::free, sender.current_id(), 300, 100, 9999));

  // 自己畫期間 shapeId 改變照樣送。
  run_tick(sender, client, &b, state_e::free, 300, 100, 2100, true);
  EXPECT_EQ(client.states.size(), 2u);
  EXPECT_EQ(client.states.back().second, sender.current_id());

  // 切回還沒自己畫（0x5517 送 0）之後，位置與上次送的（300,100）不同且間隔已滿 → 重送（焦點回來的那次放指標用）。
  run_tick(sender, client, &b, state_e::free, 400, 100, 2200, false);
  EXPECT_EQ(client.states.size(), 3u);
}

TEST(ClientCursor, SenderNoPositionResendBeforeFirstState) {
  sender_t sender;
  const auto a = shape_with_seed(1);
  sender.set_current_shape(a);
  // 還沒送過狀態：位置重送不負責首送（由 state_due 回 true）。
  EXPECT_FALSE(sender.position_resend_due(state_e::free, sender.current_id(), 10, 10, 10000));
  EXPECT_TRUE(sender.state_due(state_e::free, sender.current_id()));
}

TEST(ClientCursor, TrackerClipHalfBoundary) {
  tracker_t t;
  std::uint64_t now = 1000;
  EXPECT_EQ(t.step(shown_at(10, 10), now), state_e::free);
  auto s = shown_at(10, 10);
  s.clip_right = 960;  // 恰好螢幕寬的一半：不算小
  EXPECT_EQ(t.step(s, now + 8), state_e::free);
  s.clip_right = 959;  // 小於一半
  EXPECT_EQ(t.step(s, now + 16), state_e::captured);
  s.clip_right = 1920;
  s.clip_bottom = 539;  // 高小於一半
  EXPECT_EQ(t.step(s, now + 24), state_e::captured);
}

TEST(ClientCursor, TrackerClipMinHold) {
  tracker_t t;
  std::uint64_t now = 1000;
  EXPECT_EQ(t.step(shown_at(10, 10), now), state_e::free);
  auto small = shown_at(10, 10);
  small.clip_right = 100;
  EXPECT_EQ(t.step(small, now + 8), state_e::captured);
  const std::uint64_t entry = now + 8;
  EXPECT_EQ(t.step(shown_at(10, 10), entry + 1000), state_e::captured);  // 剪裁變大也不馬上升 FREE
  EXPECT_EQ(t.step(shown_at(10, 10), entry + 1999), state_e::captured);
  EXPECT_EQ(t.step(shown_at(10, 10), entry + 2000), state_e::free);
}

TEST(ClientCursor, TrackerHiddenUsesHysteresisAndWinsOverClip) {
  tracker_t t;
  std::uint64_t now = 1000;
  EXPECT_EQ(t.step(shown_at(10, 10), now), state_e::free);
  auto s = shown_at(10, 10);
  s.visibility = cursor_visibility::sample_e::hidden;
  for (int i = 0; i < 6; ++i) {
    EXPECT_EQ(t.step(s, now + 50 * (i + 1)), state_e::free) << i;  // 300 ms 遲滯還沒走完
  }
  EXPECT_EQ(t.step(s, now + 350), state_e::hidden);
  s.clip_right = 100;  // 已藏起來時剪裁再小，藏起來仍然優先
  EXPECT_EQ(t.step(s, now + 400), state_e::hidden);
}

TEST(ClientCursor, TrackerPullDistanceAndStaleBoundary) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(104, 100), now), state_e::free);
  t.note_absolute(100, 100, now);
  // 離 4 像素整：不算超過 4
  EXPECT_EQ(t.step(shown_at(104, 100), now + 20), state_e::free);
  EXPECT_EQ(t.step(shown_at(104, 100), now + 28), state_e::free);
  EXPECT_EQ(t.pull_count_in_window(), 0u);
  // 離 5 像素、停在那裡：10 ms 之後、連續兩次才算一次
  now += 100;
  t.note_absolute(100, 100, now);
  EXPECT_EQ(t.step(shown_at(105, 100), now), state_e::free);
  EXPECT_EQ(t.step(shown_at(105, 100), now + 9), state_e::free);  // 還沒過 10 ms
  EXPECT_EQ(t.pull_count_in_window(), 0u);
  EXPECT_EQ(t.step(shown_at(105, 100), now + 17), state_e::free);
  EXPECT_EQ(t.pull_count_in_window(), 0u);  // 第一次符合（確認次數）
  EXPECT_EQ(t.step(shown_at(105, 100), now + 25), state_e::free);
  EXPECT_EQ(t.pull_count_in_window(), 1u);  // 第二次符合才記一次
  // 同一個目標停著不放：不會重複記（要等新的絕對座標）
  EXPECT_EQ(t.step(shown_at(105, 100), now + 100), state_e::free);
  EXPECT_EQ(t.step(shown_at(105, 100), now + 200), state_e::free);
  EXPECT_EQ(t.pull_count_in_window(), 1u);
}

TEST(ClientCursor, TrackerPullClampedByClip) {
  tracker_t t;
  const std::uint64_t now = 1000;
  auto s = shown_at(1499, 100);
  s.clip_left = 100;
  s.clip_right = 1500;  // 1400 寬 ≥ 螢幕一半，不是 CAPTURED 的剪裁
  s.clip_top = 0;
  s.clip_bottom = 1080;
  ASSERT_EQ(t.step(s, now), state_e::free);
  t.note_absolute(1800, 100, now);  // 目標在剪裁範圍外：主機游標到邊界就是被夾住，不是被拉回去
  for (int i = 1; i <= 4; ++i) {
    EXPECT_EQ(t.step(s, now + 10 * i), state_e::free);
  }
  EXPECT_EQ(t.pull_count_in_window(), 0u);
}

TEST(ClientCursor, TrackerFastMovementNotMispredicted) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(100, 100), now), state_e::free);
  for (int i = 0; i < 60; ++i) {
    const int target_x = 100 + i * 20;
    t.note_absolute(target_x, 100, now);
    const int host_x = target_x - 60;  // 主機游標落後目標一大截（封包還在路上）
    EXPECT_EQ(t.step(shown_at(host_x, 100), now), state_e::free) << i;
    now += 8;
  }
  EXPECT_EQ(t.pull_count_in_window(), 0u);
  EXPECT_EQ(t.state(), state_e::free);
}

TEST(ClientCursor, TrackerLatencyJitterNotMispredicted) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(400, 100), now), state_e::free);
  t.note_absolute(500, 100, now);
  // 延遲抖動：絕對座標隔了很久沒更新，但主機游標還在往目標移動（距離一直變小）→ 不算被拉回去。
  const int positions[] = {420, 445, 470, 488, 496, 499, 500};
  for (std::size_t i = 0; i < sizeof(positions) / sizeof(positions[0]); ++i) {
    EXPECT_EQ(t.step(shown_at(positions[i], 100), now + 16 + 8 * static_cast<std::uint64_t>(i)), state_e::free) << i;
  }
  EXPECT_EQ(t.pull_count_in_window(), 0u);
  // 到目標後停住：距離在門檻內，同樣不算。
  EXPECT_EQ(t.step(shown_at(500, 100), now + 200), state_e::free);
  EXPECT_EQ(t.pull_count_in_window(), 0u);
  // 真的停在遠處不動（被拉回去）才算一次。
  EXPECT_EQ(pull_once(t, now += 300, 500, 100, 200, 100), state_e::free);
  EXPECT_EQ(t.pull_count_in_window(), 1u);
}

// 手一直在動（座標每次取樣都有更新）、程式每 16 ms 把游標拉回中央：要在 200 ms 內認出來
TEST(ClientCursor, TrackerPulledBackWhileMovingCaptures) {
  tracker_t t;
  std::uint64_t now = 1000;
  t.step(shown_at(960, 540), now);
  int captured_after = -1;
  for (int i = 0; i < 100; ++i) {
    now += 8;
    const int target = 960 + (i % 40) * 6;
    t.note_absolute(target, 540, now);
    const bool recentred = i % 2 == 0;
    if (t.step(shown_at(recentred ? 960 : target, 540), now) == state_e::captured) {
      captured_after = (i + 1) * 8;
      break;
    }
  }
  ASSERT_GT(captured_after, 0);
  EXPECT_LE(captured_after, 200);
}

// 座標停著、主機旁的人把滑鼠移走：只算一次，不進 CAPTURED
TEST(ClientCursor, TrackerSingleFarMoveWhileIdleStaysFree) {
  tracker_t t;
  std::uint64_t now = 1000;
  t.step(shown_at(500, 500), now);
  t.note_absolute(500, 500, now);
  for (int i = 0; i < 200; ++i) {
    now += 8;
    EXPECT_EQ(t.step(shown_at(900, 700), now), state_e::free);
  }
}

TEST(ClientCursor, TrackerThreePullsWithinWindowCaptures) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(900, 500), now), state_e::free);
  const auto at = pull_into_captured(t, now);
  EXPECT_EQ(t.captured_until_ms(), at + 2000);
  EXPECT_EQ(t.next_pull_hold_ms(), 4000);
  // 最少維持 2 秒
  EXPECT_EQ(t.step(shown_at(400, 100), at + 1000), state_e::captured);
  EXPECT_EQ(t.step(shown_at(400, 100), at + 1999), state_e::captured);
  EXPECT_EQ(t.step(shown_at(400, 100), at + 2000), state_e::free);
}

TEST(ClientCursor, TrackerPullsSpacedOutDoNotCapture) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(900, 500), now), state_e::free);
  EXPECT_EQ(pull_once(t, now, 200, 100, 900, 500), state_e::free);
  now += 600;
  EXPECT_EQ(pull_once(t, now, 300, 100, 900, 500), state_e::free);
  now += 600;  // 第一次已超過 1 秒窗口
  EXPECT_EQ(pull_once(t, now, 400, 100, 900, 500), state_e::free);
  EXPECT_EQ(t.state(), state_e::free);
}

TEST(ClientCursor, TrackerCapturedHoldDoublesToCap) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(900, 500), now), state_e::free);
  const std::uint64_t holds[] = {2000, 4000, 8000, 16000, 32000, 60000, 60000};
  for (const auto hold : holds) {
    const auto at = pull_into_captured(t, now);
    EXPECT_EQ(t.captured_until_ms(), at + hold) << "hold=" << hold;
    EXPECT_EQ(t.step(shown_at(400, 100), at + hold - 1), state_e::captured);
    now = at + hold;
    EXPECT_EQ(t.step(shown_at(400, 100), now), state_e::free) << "hold=" << hold;
    now += 100;
  }
  EXPECT_EQ(t.next_pull_hold_ms(), 60000);  // 上限 60 秒
}

TEST(ClientCursor, TrackerCleanSixtySecondsResetsDoubling) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(900, 500), now), state_e::free);
  const auto at = pull_into_captured(t, now);
  ASSERT_EQ(t.next_pull_hold_ms(), 4000);
  now = at + 2000;
  ASSERT_EQ(t.step(shown_at(400, 100), now), state_e::free);  // 離開 CAPTURED，FREE 計時開始
  ASSERT_EQ(t.step(shown_at(400, 100), now + 59999), state_e::free);
  EXPECT_EQ(t.next_pull_hold_ms(), 4000);  // 還沒滿 60 秒
  ASSERT_EQ(t.step(shown_at(400, 100), now + 60000), state_e::free);
  EXPECT_EQ(t.next_pull_hold_ms(), 2000);  // 連續 60 秒沒事歸零
  now += 60000;
  const auto at2 = pull_into_captured(t, now);
  EXPECT_EQ(t.captured_until_ms(), at2 + 2000);
}

TEST(ClientCursor, SuppressSessionOk) {
  // 一般（非瀏覽器）場次：唯一一場、且沒有瀏覽器場次在跑才抑制（改瀏覽器場次前後的行為一致）。
  EXPECT_TRUE(suppress_session_ok(1, false, false, false));
  EXPECT_FALSE(suppress_session_ok(1, false, false, true));   // 有瀏覽器場次在跑：不抑制
  EXPECT_FALSE(suppress_session_ok(0, false, false, false));  // 沒有場次在跑
  EXPECT_FALSE(suppress_session_ok(2, false, false, false));  // 第二場在跑：不抑制
  // 瀏覽器場次：這一場自己就是登記中的那個瀏覽器場次、而且是唯一一場才抑制。
  EXPECT_TRUE(suppress_session_ok(1, true, true, true));
  EXPECT_FALSE(suppress_session_ok(1, true, false, true));   // 登記中的不是這一場（上一場的殘留或另一場）
  EXPECT_FALSE(suppress_session_ok(1, true, true, false));   // 已登記卻說沒有任何瀏覽器場次：自相矛盾，不抑制
  EXPECT_FALSE(suppress_session_ok(2, true, true, true));    // 第二場在跑（例如桌面 client 也連著）：不抑制
  EXPECT_FALSE(suppress_session_ok(0, true, true, true));
}

TEST(ClientCursor, TrackerStaleAbsoluteAfterCapturedDoesNotInstantlyRetrigger) {
  tracker_t t;
  std::uint64_t now = 1000;
  ASSERT_EQ(t.step(shown_at(900, 500), now), state_e::free);
  const auto at = pull_into_captured(t, now);
  now = at + 2000;
  ASSERT_EQ(t.step(shown_at(900, 500), now), state_e::free);
  // 沒有新的絕對座標（觀看端還沒重新送）不可以因為舊座標又算被拉回去。
  EXPECT_EQ(t.step(shown_at(900, 500), now + 100), state_e::free);
  EXPECT_EQ(t.step(shown_at(900, 500), now + 1000), state_e::free);
  EXPECT_EQ(t.pull_count_in_window(), 0u);
  EXPECT_FALSE(t.absolute_valid());
}

// 位置落後的平台（Linux 每張畫面才讀一次）：快速移動與剛停下時差很多是正常的，不算被拉回去；停很久還差才算。
TEST(ClientCursor, LaggingPositionIsNotPull) {
  using namespace client_cursor;
  const auto run = [](std::uint64_t lag, bool real_pull) {
    tracker_t t;
    sample_t s;
    s.visibility = cursor_visibility::sample_e::shown;
    s.pos_valid = true;
    s.screen_width = 1920;
    s.screen_height = 1080;
    s.pos_lag_ms = lag;
    s.x = s.y = 500;
    std::uint64_t now = 1000;
    for (int i = 0; i < 80; ++i, now += 8) {
      t.step(s, now);
    }
    bool captured = false;
    int target = 500;
    for (int swipe = 0; swipe < 8; ++swipe) {
      const int dir = swipe % 2 ? -1 : 1;
      std::vector<int> history(5, target);  // 取樣看到的是 40 ms 前的位置
      for (int i = 0; i < 30; ++i, now += 8) {
        if (i < 10) {
          target += dir * 40;
          t.note_absolute(target, 500, now);
        }
        history.push_back(target);
        s.x = real_pull ? 500 : history[history.size() - 6];
        captured |= t.step(s, now) == state_e::captured;
      }
    }
    return captured;
  };
  EXPECT_FALSE(run(60, false));
  EXPECT_TRUE(run(0, false)) << "不放寬時同樣的動作會誤判，這就是要放寬的原因";
  EXPECT_TRUE(run(60, true)) << "游標真的一直被留在原地";
}
