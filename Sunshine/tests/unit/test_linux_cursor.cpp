/**
 * @file tests/unit/test_linux_cursor.cpp
 * @brief §CLIENT-CURSOR（Linux／KMS）：src/linux_cursor.h 的純邏輯。
 *
 * 涵蓋：預乘 ARGB 轉不預乘 BGRA、裁掉全透明的邊（熱點與位置一起修正）、「雜湊＋尺寸 → 熱點」
 * 快取的 LRU 淘汰、熱點量測（成功、熱點在 (0,0)、途中換形狀、途中有滑鼠輸入、有按鍵按著、
 * 貼著螢幕邊、逾時、退避、每分鐘上限）。量測的檢查都看「最後交給輸入那邊的座標」
 * （fake_input_t.moves）與「樣本最後回什麼」（result_t 的 vis／pos／shape），不是只看中間變數。
 *
 * 獨立編譯：scripts/ut/ut_mingw.sh . test_linux_cursor（只依賴標頭與 client_cursor.h）。
 */
#include "../tests_common.h"

#include <src/linux_cursor.h>

#include <vector>

using namespace linux_cursor;

namespace {

/// 一張預乘 ARGB8888 點陣（記憶體位元組依序 B、G、R、A）。fill 為圓形以外的矩形，seed 讓內容不同。
std::vector<std::uint8_t> make_argb(std::uint32_t w, std::uint32_t h,
                                    std::int32_t rect_x0, std::int32_t rect_y0,
                                    std::int32_t rect_x1, std::int32_t rect_y1,
                                    std::uint8_t seed = 0) {
  std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4, 0);
  for (std::int32_t y = rect_y0; y <= rect_y1; ++y) {
    for (std::int32_t x = rect_x0; x <= rect_x1; ++x) {
      if (x < 0 || y < 0 || x >= static_cast<std::int32_t>(w) || y >= static_cast<std::int32_t>(h)) {
        continue;
      }
      auto *p = &px[(static_cast<std::size_t>(y) * w + x) * 4];
      p[0] = static_cast<std::uint8_t>(10 + seed);
      p[1] = static_cast<std::uint8_t>(20 + seed);
      p[2] = static_cast<std::uint8_t>(30 + seed);
      p[3] = 255;
    }
  }
  return px;
}

/// 假的合成器＋輸入端：記錄最後交給輸入那邊的座標，並按真實熱點把平面搬到對應位置。
struct fake_input_t {
  std::vector<std::pair<int, int>> moves;  ///< 依序交給輸入那邊的絕對座標（桌面像素）
  int hot_x = 0;                           ///< 真實熱點（未裁座標），apply_move 搬平面用
  int hot_y = 0;
  bool send_ok = true;

  bool send(int x, int y) {
    if (!send_ok) {
      return false;
    }
    moves.emplace_back(x, y);
    return true;
  }

  /// 把最後一筆座標套用到平面：熱點落在送出的座標上，平面左上角回到「座標－真實熱點」。
  std::pair<int, int> apply_last_move() const {
    const auto &m = moves.back();
    return {m.first - hot_x, m.second - hot_y};
  }

  measurer_t::send_fn_t sender() {
    return [this](int x, int y) {
      return send(x, y);
    };
  }
};

/// 32×32、有效範圍 x 2..12、y 3..13（裁 11×11、位移 (2,3)）。真實熱點取未裁 (5,7) → 裁完 (3,4)。
prepared_t shape_a(std::uint8_t seed = 0) {
  const auto px = make_argb(32, 32, 2, 3, 12, 13, seed);
  return prepare(px.data(), 32, 32);
}

/// 一次量測的樣本（畫面 1920×1080、平面在 (500,400)、無按鍵、無輸入記錄）。
sample_in_t sample_of(const prepared_t &prep, int plane_x, int plane_y, std::uint64_t now_ms) {
  sample_in_t s;
  s.valid = true;
  s.fb_present = true;
  s.blank = prep.blank;
  s.too_big = prep.too_big;
  s.plane_x = plane_x;
  s.plane_y = plane_y;
  s.screen_width = 1920;
  s.screen_height = 1080;
  s.src_w = prep.src_w;
  s.src_h = prep.src_h;
  s.crop_x = prep.crop_x;
  s.crop_y = prep.crop_y;
  s.crop_w = prep.crop_w;
  s.crop_h = prep.crop_h;
  s.hash = prep.hash;
  s.cropped_shape = prep.valid && !prep.blank ? &prep.shape : nullptr;
  s.now_ms = now_ms;
  return s;
}

/// 連續餵同一個樣本（時間每次 +10 ms），回最後一步的結果。
result_t feed_n(measurer_t &m, fake_input_t &fake, const sample_in_t &base, int n, std::uint64_t &now) {
  result_t last;
  for (int i = 0; i < n; ++i) {
    auto s = base;
    s.now_ms = now;
    last = m.step(s, fake.sender());
    now += 10;
  }
  return last;
}

/// 把平面停在 (500,400) 餵滿 3 次（第 3 次開始量測並送 T），回 start 那一步的時刻。
std::uint64_t start_probe(measurer_t &m, fake_input_t &fake, const prepared_t &prep, int plane_x, int plane_y, std::uint64_t now) {
  auto s = sample_of(prep, plane_x, plane_y, now);
  result_t r;
  for (int i = 0; i < kStableSamplesToStart; ++i) {
    s.now_ms = now + 10 * static_cast<std::uint64_t>(i);
    r = m.step(s, fake.sender());
  }
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_TRUE(m.probing()) << "第 3 次樣本就該開始量測並送出 T";
  return now + 10 * (kStableSamplesToStart - 1);
}

}  // namespace

TEST(LinuxCursor, PremultipliedToStraight) {
  // 一個像素：預乘 (B,G,R) = (50,100,25)、A = 100 → 不預乘各除以 alpha 再乘 255，含四捨五入。
  const std::uint8_t px[4] = {50, 100, 25, 100};
  const auto prep = prepare(px, 1, 1);
  ASSERT_TRUE(prep.valid);
  ASSERT_FALSE(prep.blank);
  ASSERT_EQ(prep.shape.bgra.size(), 4u);
  EXPECT_EQ(prep.shape.bgra[0], 128);   // 50*255/100 = 127.5 → 128
  EXPECT_EQ(prep.shape.bgra[1], 255);   // 100*255/100 = 255（夾上限）
  EXPECT_EQ(prep.shape.bgra[2], 64);    // 25*255/100 = 63.75 → 64
  EXPECT_EQ(prep.shape.bgra[3], 100);

  // alpha 全 0 的像素顏色不保留（整格歸零），全透明點陣判 blank。
  const std::uint8_t transparent[8] = {90, 80, 70, 0, 1, 2, 3, 0};
  const auto blank = prepare(transparent, 2, 1);
  EXPECT_TRUE(blank.valid);
  EXPECT_TRUE(blank.blank);
  EXPECT_TRUE(blank.shape.bgra.empty());
  EXPECT_EQ(blank.crop_w, 0u);

  // alpha 255 原樣。
  const std::uint8_t opaque[4] = {10, 20, 30, 255};
  const auto solid = prepare(opaque, 1, 1);
  ASSERT_TRUE(solid.valid);
  EXPECT_EQ(solid.shape.bgra, (std::vector<std::uint8_t> {10, 20, 30, 255}));
}

TEST(LinuxCursor, CropTransparentBorders) {
  const auto prep = shape_a();
  ASSERT_TRUE(prep.valid);
  EXPECT_FALSE(prep.blank);
  EXPECT_FALSE(prep.too_big);
  EXPECT_EQ(prep.crop_x, 2);
  EXPECT_EQ(prep.crop_y, 3);
  EXPECT_EQ(prep.crop_w, 11u);
  EXPECT_EQ(prep.crop_h, 11u);
  EXPECT_EQ(prep.shape.width, 11);
  EXPECT_EQ(prep.shape.height, 11);
  // 裁完第一個像素是不透明的（原點陣 (2,3)）。
  EXPECT_EQ(prep.shape.bgra[3], 255);

  // 不規則：只有右下角一個像素 → 裁成 1×1。
  const auto px = make_argb(8, 8, 7, 7, 7, 7);
  const auto one = prepare(px.data(), 8, 8);
  EXPECT_EQ(one.crop_x, 7);
  EXPECT_EQ(one.crop_y, 7);
  EXPECT_EQ(one.crop_w, 1u);
  EXPECT_EQ(one.crop_h, 1u);

  // 裁完仍超過 128（整排不透明）→ too_big，不回傳可送的尺寸檢查失敗品。
  const auto wide_px = make_argb(200, 8, 0, 0, 199, 7);
  const auto wide = prepare(wide_px.data(), 200, 8);
  EXPECT_TRUE(wide.valid);
  EXPECT_FALSE(wide.blank);
  EXPECT_TRUE(wide.too_big);
  EXPECT_EQ(wide.crop_w, 200u);
}

TEST(LinuxCursor, PrepareRejectsBadInput) {
  const std::uint8_t px[4] = {1, 2, 3, 255};
  EXPECT_FALSE(prepare(nullptr, 1, 1).valid);
  EXPECT_FALSE(prepare(px, 0, 1).valid);
  EXPECT_FALSE(prepare(px, 1, 0).valid);
  EXPECT_FALSE(prepare(px, 3000, 1).valid);  // 超過來源上限：不配置
  EXPECT_EQ(content_hash(nullptr, 1, 1), 0u);
  const auto px2 = make_argb(4, 4, 0, 0, 3, 3, 1);
  EXPECT_NE(content_hash(px, 1, 1), content_hash(px2.data(), 4, 4));
}

TEST(LinuxCursor, HotspotCacheLruEviction) {
  hotspot_cache_t cache;
  const auto key = [](std::uint64_t h) {
    return cache_key_t {h, 4, 4};
  };
  for (std::uint64_t i = 0; i < kHotspotCacheSize; ++i) {
    cache.store(key(i), hotspot_cache_t::entry_t {static_cast<int>(i), static_cast<int>(i)});
  }
  ASSERT_EQ(cache.size(), kHotspotCacheSize);
  // 用過最舊的（0）把它移到最前面，再塞第 65 個：被淘汰的應該是次舊的（1），不是剛用過的 0。
  ASSERT_TRUE(cache.find(key(0)).has_value());
  cache.store(key(1000), hotspot_cache_t::entry_t {0, 0});
  EXPECT_EQ(cache.size(), kHotspotCacheSize);
  EXPECT_TRUE(cache.find(key(0)).has_value()) << "剛用過的不該被淘汰";
  EXPECT_FALSE(cache.find(key(1)).has_value()) << "最久沒用的先淘汰";
  EXPECT_TRUE(cache.find(key(1000)).has_value());
  // 尺寸也算進鍵：同雜湊不同尺寸是不同形狀。
  EXPECT_FALSE(cache.find(cache_key_t {0, 8, 4}).has_value());
  // 同一個鍵再塞：更新內容、不長大。
  cache.store(key(0), hotspot_cache_t::entry_t {3, 2});
  EXPECT_EQ(cache.size(), kHotspotCacheSize);
  const auto found = cache.find(key(0));
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->hot_x, 3);
  EXPECT_EQ(found->hot_y, 2);
}

TEST(LinuxCursor, MeasureSuccessRestoresAndShows) {
  measurer_t m;
  fake_input_t fake;
  fake.hot_x = 5;  // 真實熱點（未裁座標）
  fake.hot_y = 7;
  const auto prep = shape_a();
  ASSERT_EQ(prep.crop_x, 2);
  ASSERT_EQ(prep.crop_y, 3);

  std::uint64_t now = 1000;
  // 前兩次位置沒變滿 3 次：不送。還沒有熱點的形狀回 unknown、形狀不送。
  auto r = feed_n(m, fake, sample_of(prep, 500, 400, now), 2, now);
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_FALSE(r.has_shape);
  EXPECT_TRUE(r.shape_unknown);
  EXPECT_FALSE(r.pos_valid);
  EXPECT_TRUE(fake.moves.empty());

  r = feed_n(m, fake, sample_of(prep, 500, 400, now), 1, now);  // 第 3 次樣本（now 已推進到 1020）：開始量測
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  ASSERT_EQ(fake.moves.size(), 1u);
  EXPECT_EQ(fake.moves[0], (std::pair<int, int> {499, 400})) << "T 是目前平面左上角 P0";
  EXPECT_TRUE(m.probing());

  // 合成器把熱點搬到 T：平面左上 = T - H。
  auto [px, py] = fake.apply_last_move();
  EXPECT_EQ(px, 494);
  EXPECT_EQ(py, 393);
  auto s = sample_of(prep, px, py, 1030 + 10);
  r = m.step(s, fake.sender());  // 第一次看到 P1
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_EQ(fake.moves.size(), 1u) << "還沒定住不送回原位";
  r = m.step([&] {
    auto t = s;
    t.now_ms += 10;
    return t;
  }(),
             fake.sender());  // 第二次停在同一個 P1：判定熱點
  ASSERT_TRUE(r.event.has_value());
  EXPECT_TRUE(r.event->measured);
  EXPECT_EQ(r.event->width, 11u);
  EXPECT_EQ(r.event->height, 11u);
  EXPECT_EQ(r.event->hot_x, 3) << "裁完熱點 x = 5 - 裁邊 2";
  EXPECT_EQ(r.event->hot_y, 4);
  EXPECT_EQ(r.event->elapsed_ms, 30u);  // 1020 送出 T、1050 第二次停在 P1
  EXPECT_EQ(r.vis, result_t::vis_e::unknown) << "送回原位的途中先不回 shown";

  // 下一步：送回原位 P0 + H = (505,407) 交給輸入那邊。
  r = m.step([&] {
    auto t = s;
    t.now_ms += 20;
    return t;
  }(),
             fake.sender());
  ASSERT_EQ(fake.moves.size(), 2u);
  EXPECT_EQ(fake.moves[1], (std::pair<int, int> {505, 407})) << "送回原來熱點的位置";
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);

  // 平面回到 P0：樣本回 shown，位置是熱點在桌面的座標，形狀帶量到的熱點。
  auto [rx, ry] = fake.apply_last_move();
  EXPECT_EQ(rx, 500);
  EXPECT_EQ(ry, 400);
  r = m.step(sample_of(prep, rx, ry, 1080), fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::shown);
  ASSERT_TRUE(r.pos_valid);
  EXPECT_EQ(r.x, 505);  // 平面 500 + 裁邊 2 + 熱點 3
  EXPECT_EQ(r.y, 407);  // 平面 400 + 裁邊 3 + 熱點 4
  ASSERT_TRUE(r.has_shape);
  EXPECT_EQ(r.shape.width, 11);
  EXPECT_EQ(r.shape.height, 11);
  EXPECT_EQ(r.shape.hot_x, 3);
  EXPECT_EQ(r.shape.hot_y, 4);
  EXPECT_EQ(fake.moves.size(), 2u) << "量完之後不再移動游標";

  // 同一個形狀之後在別的位置出現：直接 shown，不再量測。
  r = m.step(sample_of(prep, 700, 600, 2000), fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::shown);
  EXPECT_EQ(r.x, 705);
  EXPECT_EQ(r.y, 607);
  EXPECT_EQ(fake.moves.size(), 2u);
}

TEST(LinuxCursor, MeasureHotspotAtOrigin) {
  measurer_t m;
  fake_input_t fake;
  fake.hot_x = 0;
  fake.hot_y = 0;
  const auto px = make_argb(16, 16, 0, 0, 9, 9);  // 有效範圍從 (0,0) 開始，裁邊位移為 0
  const auto prep = prepare(px.data(), 16, 16);
  ASSERT_EQ(prep.crop_x, 0);
  ASSERT_EQ(prep.crop_y, 0);

  const auto start_ms = start_probe(m, fake, prep, 500, 400, 1000);
  ASSERT_EQ(fake.moves.size(), 1u);
  EXPECT_EQ(fake.moves[0], (std::pair<int, int> {499, 400}));

  // 目標在圖外一格，熱點 (0,0) 時平面也會動一格：不靠「沒動」猜。
  EXPECT_EQ(fake.apply_last_move(), (std::pair<int, int> {499, 400}));
  m.step(sample_of(prep, 499, 400, start_ms + 10), fake.sender());
  auto r = m.step(sample_of(prep, 499, 400, start_ms + 20), fake.sender());
  ASSERT_TRUE(r.event.has_value());
  EXPECT_TRUE(r.event->measured);
  EXPECT_EQ(r.event->hot_x, 0);
  EXPECT_EQ(r.event->hot_y, 0);

  // 下一步送回原位（P0 + (0,0)），再下一步平面還在 P0 就回 shown。
  m.step(sample_of(prep, 500, 400, start_ms + 130), fake.sender());
  ASSERT_EQ(fake.moves.size(), 2u);
  EXPECT_EQ(fake.moves[1], (std::pair<int, int> {500, 400}));
  r = m.step(sample_of(prep, 500, 400, start_ms + 140), fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::shown);
  EXPECT_EQ(r.x, 500);
  EXPECT_EQ(r.y, 400);
  ASSERT_TRUE(r.has_shape);
  EXPECT_EQ(r.shape.hot_x, 0);
  EXPECT_EQ(r.shape.hot_y, 0);
}

TEST(LinuxCursor, MeasureFailsWhenShapeChangesMidway) {
  measurer_t m;
  fake_input_t fake;
  fake.hot_x = 5;
  fake.hot_y = 7;
  const auto prep_a = shape_a(0);
  const auto prep_b = shape_a(40);  // 內容不同：雜湊不同
  ASSERT_NE(prep_a.hash, prep_b.hash);

  start_probe(m, fake, prep_a, 500, 400, 1000);
  ASSERT_EQ(fake.moves.size(), 1u);

  // 途中換成另一支形狀（平面也搬了）：放棄、不送回原位（H 還不知道）。
  auto r = m.step(sample_of(prep_b, 495, 393, 1030), fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_TRUE(r.shape_unknown);
  EXPECT_FALSE(r.has_shape);
  ASSERT_TRUE(r.event.has_value());
  EXPECT_FALSE(r.event->measured);
  EXPECT_EQ(r.event->reason, fail_e::shape_changed);
  EXPECT_EQ(fake.moves.size(), 1u) << "還不知道 H 時不動，不送回原位";
  EXPECT_FALSE(m.probing());

  // B 還沒有熱點：連續停穩也只會開始量 B（送 B 的 T），這之前樣本都是 unknown 不送形狀。
  std::uint64_t now = 1040;
  r = feed_n(m, fake, sample_of(prep_b, 495, 393, now), 2, now);
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_FALSE(r.has_shape);
  EXPECT_EQ(fake.moves.size(), 1u);
}

TEST(LinuxCursor, MeasureFailsWhenExternalInputArrives) {
  measurer_t m;
  fake_input_t fake;
  fake.hot_x = 5;
  fake.hot_y = 7;
  const auto prep = shape_a();
  const auto start_ms = start_probe(m, fake, prep, 500, 400, 1000);
  ASSERT_EQ(fake.moves.size(), 1u);

  // 平面搬好了，但同一時間觀看端送了滑鼠輸入（最近滑鼠輸入時間晚於開始時刻）。
  auto [px, py] = fake.apply_last_move();
  auto s = sample_of(prep, px, py, start_ms + 10);
  s.have_last_mouse = true;
  s.last_mouse_input_ms = start_ms + 5;
  auto r = m.step(s, fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  ASSERT_TRUE(r.event.has_value());
  EXPECT_EQ(r.event->reason, fail_e::input);
  EXPECT_EQ(fake.moves.size(), 1u) << "被外部輸入打斷：還不知道 H，不送回原位";
}

TEST(LinuxCursor, NoMeasureWhileButtonDownOrRecentInput) {
  measurer_t m;
  fake_input_t fake;
  const auto prep = shape_a();

  // 有按鍵按著：停穩再多也不開始、不送座標，樣本回 unknown。
  std::uint64_t now = 1000;
  auto held = sample_of(prep, 500, 400, now);
  held.any_button_down = true;
  auto r = feed_n(m, fake, held, 5, now);
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_TRUE(fake.moves.empty());
  EXPECT_FALSE(m.probing());

  // 放開後下一次就開始（穩定度已累積）。
  r = feed_n(m, fake, sample_of(prep, 500, 400, now), 1, now);
  EXPECT_TRUE(m.probing());
  EXPECT_EQ(fake.moves.size(), 1u);

  // 另一台 measurer：最近 60 ms 內有滑鼠輸入也不開始；恰好 60 ms 可以。
  measurer_t m2;
  fake_input_t fake2;
  for (int i = 0; i < 3; ++i) {
    auto recent = sample_of(prep, 500, 400, 2000 + 10 * static_cast<std::uint64_t>(i));
    recent.have_last_mouse = true;
    recent.last_mouse_input_ms = recent.now_ms - 59;  // 每一步都維持在 60 ms 安靜期內
    m2.step(recent, fake2.sender());
  }
  EXPECT_TRUE(fake2.moves.empty()) << "59 ms 前的輸入還在安靜期內";
  auto at_boundary = sample_of(prep, 500, 400, 2000 + 30);
  at_boundary.have_last_mouse = true;
  at_boundary.last_mouse_input_ms = 2000 + 30 - 60;
  r = m2.step(at_boundary, fake2.sender());
  EXPECT_TRUE(m2.probing()) << "恰好滿 60 ms 可以開始";
  EXPECT_EQ(fake2.moves.size(), 1u);
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
}

TEST(LinuxCursor, NoMeasureNearScreenEdge) {
  measurer_t m;
  fake_input_t fake;
  const auto prep = shape_a();  // 未裁 32×32，平面在 (500,400) 時正常流程會量

  std::uint64_t now = 1000;
  // 貼左邊（x < 點陣寬）、貼右邊（距右邊不到點陣寬）：停穩也不開始。
  auto r = feed_n(m, fake, sample_of(prep, 10, 400, now), 4, now);
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_TRUE(fake.moves.empty());
  r = feed_n(m, fake, sample_of(prep, 1900, 400, now), 4, now);
  EXPECT_TRUE(fake.moves.empty()) << "1900 + 32 > 1920 - 32，貼右邊";
  r = feed_n(m, fake, sample_of(prep, 500, 5, now), 4, now);
  EXPECT_TRUE(fake.moves.empty()) << "貼上邊";

  // 靠邊不算失敗：移進中間停穩 3 次就開始（沒有退避）。
  r = feed_n(m, fake, sample_of(prep, 500, 400, now), 3, now);
  EXPECT_TRUE(m.probing());
  EXPECT_EQ(fake.moves.size(), 1u);
  EXPECT_EQ(fake.moves[0], (std::pair<int, int> {499, 400}));
}

TEST(LinuxCursor, UnmovedPlaneIsNotHotspotZero) {
  measurer_t m;
  fake_input_t fake;
  const auto prep = shape_a();
  const auto start_ms = start_probe(m, fake, prep, 500, 400, 1000);
  auto r = m.step(sample_of(prep, 500, 400, start_ms + 119), fake.sender());
  EXPECT_FALSE(r.event.has_value());
  r = m.step(sample_of(prep, 500, 400, start_ms + 120), fake.sender());
  ASSERT_TRUE(r.event.has_value());
  EXPECT_FALSE(r.event->measured) << "座標沒生效，不可猜成 (0,0)";
  EXPECT_EQ(r.event->reason, fail_e::timeout);
  EXPECT_FALSE(r.has_shape);
}

TEST(LinuxCursor, MeasureTimeoutWhileStillMoving) {
  measurer_t m;
  fake_input_t fake;
  fake.hot_x = 5;
  fake.hot_y = 7;
  const auto prep = shape_a();
  const auto start_ms = start_probe(m, fake, prep, 500, 400, 1000);
  ASSERT_EQ(fake.moves.size(), 1u);

  // 平面一直在動（合成器還在追），120 ms 後還沒定住同一個 P1 兩次。
  int px = 495;
  result_t r;
  for (std::uint64_t t = start_ms + 20; t < start_ms + 120; t += 20) {
    r = m.step(sample_of(prep, px, 393, t), fake.sender());
    px -= 3;
    EXPECT_FALSE(r.event.has_value()) << t;
  }
  r = m.step(sample_of(prep, px, 390, start_ms + 120), fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  ASSERT_TRUE(r.event.has_value());
  EXPECT_FALSE(r.event->measured);
  EXPECT_EQ(r.event->reason, fail_e::timeout);
  EXPECT_EQ(fake.moves.size(), 1u) << "逾時失敗時 H 還不可信，不送回原位";
}

TEST(LinuxCursor, MeasureOutOfRangeRestoresByUncroppedHotspot) {
  measurer_t m;
  fake_input_t fake;
  // 真實熱點 (5,6) 落在裁掉的透明邊（有效範圍 x 從 10 開始）：反推 H 在未裁點陣內、但裁完座標是負的。
  const auto px = make_argb(32, 32, 10, 3, 20, 13);
  const auto prep = prepare(px.data(), 32, 32);
  ASSERT_EQ(prep.crop_x, 10);
  fake.hot_x = 5;
  fake.hot_y = 6;

  const auto start_ms = start_probe(m, fake, prep, 500, 400, 1000);
  ASSERT_EQ(fake.moves.size(), 1u);
  auto [mx, my] = fake.apply_last_move();
  EXPECT_EQ(mx, 494);
  EXPECT_EQ(my, 394);
  m.step(sample_of(prep, mx, my, start_ms + 10), fake.sender());
  auto r = m.step(sample_of(prep, mx, my, start_ms + 20), fake.sender());
  ASSERT_TRUE(r.event.has_value());
  EXPECT_FALSE(r.event->measured);
  EXPECT_EQ(r.event->reason, fail_e::out_of_range);
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_FALSE(r.has_shape);

  // H 在未裁範圍內：送回原位（P0+H），交給輸入那邊的座標是 (505,406)。
  r = m.step(sample_of(prep, mx, my, start_ms + 30), fake.sender());
  ASSERT_EQ(fake.moves.size(), 2u);
  EXPECT_EQ(fake.moves[1], (std::pair<int, int> {505, 406})) << "H 可信就送回原位";

  // 回到 P0 後樣本仍是 unknown、不送形狀（熱點沒有進快取，下次會退避後重量）。
  auto [bx, by] = fake.apply_last_move();
  EXPECT_EQ(bx, 500);
  EXPECT_EQ(by, 400);
  r = m.step(sample_of(prep, bx, by, start_ms + 40), fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_FALSE(r.has_shape);
  EXPECT_TRUE(r.shape_unknown);
}

TEST(LinuxCursor, FailedShapeBackoffThenExhausted) {
  measurer_t m;
  fake_input_t fake;
  const auto prep = shape_a();
  const auto invalid = [] {
    sample_in_t s;  // 平面不見了（valid=false）：量測中會判 shape-changed 失敗
    s.valid = false;
    s.fb_present = false;
    return s;
  }();

  std::uint64_t now = 1000;
  const auto try_once = [&](std::uint64_t at) {
    // 停穩 3 次：第 3 次若退避已過就開始並送 T。
    auto base = sample_of(prep, 500, 400, at);
    result_t r;
    for (int i = 0; i < 3; ++i) {
      base.now_ms = at;
      r = m.step(base, fake.sender());
    }
    if (m.probing()) {
      auto bad = invalid;
      bad.now_ms = at;
      const auto fr = m.step(bad, fake.sender());
      EXPECT_EQ(fr.event->reason, fail_e::shape_changed);
    }
    return r;
  };

  // 第 1 次：1000 開始、1000 失敗 → 退避 2 秒。
  try_once(1000);
  ASSERT_EQ(fake.moves.size(), 1u);
  EXPECT_EQ(m.attempts_started(), 1u);
  // 退避中（+1999）不再送。
  try_once(2999);
  EXPECT_EQ(fake.moves.size(), 1u);
  // 第 2 次失敗（3000）→ 退避 10 秒。
  try_once(3000);
  ASSERT_EQ(fake.moves.size(), 2u);
  try_once(12999);
  EXPECT_EQ(fake.moves.size(), 2u);
  // 第 3 次失敗（13000）→ 退避 60 秒。
  try_once(13000);
  ASSERT_EQ(fake.moves.size(), 3u);
  try_once(72999);
  EXPECT_EQ(fake.moves.size(), 3u);
  // 第 4 次失敗（73000）→ 這一場不再試（等多久都不開始）。
  try_once(73000);
  ASSERT_EQ(fake.moves.size(), 4u);
  try_once(1000000);
  EXPECT_EQ(fake.moves.size(), 4u) << "第 4 次失敗後本場不再試";
  EXPECT_EQ(m.attempts_started(), 4u);
}

TEST(LinuxCursor, PerMinuteProbeCap) {
  measurer_t m;
  fake_input_t fake;
  const auto invalid = [] {
    sample_in_t s;
    s.valid = false;
    s.fb_present = false;
    return s;
  }();

  std::uint64_t now = 1000;
  // 10 支不同形狀各量一次並失敗（途中平面不見），都在同一分鐘內。
  for (int i = 0; i < 10; ++i) {
    const auto prep = shape_a(static_cast<std::uint8_t>(i + 1));
    feed_n(m, fake, sample_of(prep, 500, 400, now), 3, now);
    ASSERT_TRUE(m.probing()) << "第 " << i + 1 << " 次該開始";
    auto bad = invalid;
    bad.now_ms = now;
    m.step(bad, fake.sender());
    now += 10;
  }
  ASSERT_EQ(fake.moves.size(), 10u);
  const auto first_start = 1020;  // 第 1 支第 3 次樣本的時刻（1000 + 兩個 10 ms 步）
  EXPECT_EQ(m.attempts_started(), 10u);

  // 第 11 支：停穩也不開始（每分鐘上限），不送座標、樣本 unknown。
  const auto prep21 = shape_a(99);
  auto base = sample_of(prep21, 500, 400, now);
  auto r = feed_n(m, fake, base, 3, now);
  EXPECT_EQ(fake.moves.size(), 10u);
  EXPECT_FALSE(m.probing());
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_FALSE(r.has_shape);

  // 第一支的開始時刻滑出 60 秒窗口後就有名額（不算失敗、不用等退避）。
  base.now_ms = first_start + 60000;
  r = m.step(base, fake.sender());
  EXPECT_TRUE(m.probing()) << "分鐘窗口過去後可以再量";
  ASSERT_EQ(fake.moves.size(), 11u);
  EXPECT_EQ(fake.moves.back(), (std::pair<int, int> {499, 400}));
}

TEST(LinuxCursor, BlankAndTooBigSamples) {
  measurer_t m;
  fake_input_t fake;

  const std::uint8_t zeros[64 * 4] = {};
  const auto blank = prepare(zeros, 64, 1);
  ASSERT_TRUE(blank.blank);
  // blank 在 sample_of 裡 cropped_shape 是 nullptr：回 hidden、不送形狀。
  auto s = sample_of(blank, 500, 400, 1000);
  auto r = m.step(s, fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::hidden);
  EXPECT_FALSE(r.has_shape);
  EXPECT_TRUE(fake.moves.empty());

  const auto wide_px = make_argb(200, 8, 0, 0, 199, 7);
  const auto wide = prepare(wide_px.data(), 200, 8);
  ASSERT_TRUE(wide.too_big);
  s = sample_of(wide, 500, 400, 1100);
  r = m.step(s, fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_TRUE(r.shape_unknown);
  EXPECT_FALSE(r.has_shape);
  EXPECT_TRUE(fake.moves.empty()) << "裁完太大不量測";
}

TEST(LinuxCursor, NoMeasureWhenMouseDisabledOrNoSender) {
  const auto prep = shape_a();

  measurer_t m;
  fake_input_t fake;
  auto s = sample_of(prep, 500, 400, 1000);
  s.mouse_enabled = false;
  result_t r;
  for (int i = 0; i < 3; ++i) {
    s.now_ms = 1000 + 10 * static_cast<std::uint64_t>(i);
    r = m.step(s, fake.sender());
  }
  EXPECT_EQ(r.vis, result_t::vis_e::unknown);
  EXPECT_TRUE(fake.moves.empty());
  EXPECT_FALSE(m.probing());

  // sender 送不出去（回 false）：不開始、不算次數。
  measurer_t m2;
  fake_input_t fake2;
  fake2.send_ok = false;
  std::uint64_t now = 1000;
  feed_n(m2, fake2, sample_of(prep, 500, 400, now), 4, now);
  EXPECT_TRUE(fake2.moves.empty());
  EXPECT_FALSE(m2.probing());
  EXPECT_EQ(m2.attempts_started(), 0u);
  // sender 恢復後下一次樣本就開始。
  fake2.send_ok = true;
  feed_n(m2, fake2, sample_of(prep, 500, 400, now), 1, now);
  EXPECT_TRUE(m2.probing());
  EXPECT_EQ(fake2.moves.size(), 1u);
}

TEST(LinuxCursor, NoFramebufferIsUnknownNotHidden) {
  measurer_t m;
  fake_input_t fake;
  sample_in_t s;  // 平面沒有 FB
  s.valid = true;
  s.fb_present = false;
  s.now_ms = 1000;
  const auto r = m.step(s, fake.sender());
  EXPECT_EQ(r.vis, result_t::vis_e::unknown) << "沒有 FB 不可回 hidden";
  EXPECT_FALSE(r.has_shape);
  EXPECT_TRUE(fake.moves.empty());
}
