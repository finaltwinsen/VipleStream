/**
 * @file tests/unit/test_kwin_cursor_stream.cpp
 * @brief §CLIENT-CURSOR（Linux／KWin 虛擬螢幕）：src/kwin_cursor_stream.h 的純邏輯。
 *
 * 涵蓋：影像來源選擇器（suppressed→B、看得見→A、藏起來→不切、等第一張才換、300 ms 逾時、
 * 來回切、換到 B 後 2 秒才停 A、B 不可用時整場 A）、「每個 buffer 都要先讀游標才丟掉」的合併
 * （圖只在變的那一個 buffer 給、之後的位置 buffer 沿用舊圖、id 0 之後再出現沒有圖也沿用舊圖）、
 * 預乘 RGBA 轉形狀（通道與不預乘、裁透明邊時熱點跟著減、熱點在裁掉的那一邊不裁那一邊、
 * 展開後超過 128、整張全透明、熱點在圖外）。
 *
 * 獨立編譯：scripts/ut/ut_mingw.sh . test_kwin_cursor_stream（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/kwin_cursor_stream.h>

#include <vector>

using namespace kwin_cursor_stream;

namespace {

selector_input_t input_at(std::uint64_t now_ms, bool suppressed = false, bool hidden = false,
                          bool b_available = true, bool frame_arrived = false) {
  selector_input_t in;
  in.now_ms = now_ms;
  in.suppressed = suppressed;
  in.cursor_hidden = hidden;
  in.b_available = b_available;
  in.frame_from_pending_arrived = frame_arrived;
  return in;
}

/// 一張預乘 RGBA 點陣（記憶體依序 R、G、B、A），有效矩形外的像素全透明（顏色歸零）。
std::vector<std::uint8_t> make_rgba(std::uint32_t w, std::uint32_t h,
                                    std::int32_t x0, std::int32_t y0, std::int32_t x1, std::int32_t y1,
                                    std::array<std::uint8_t, 4> px) {
  std::vector<std::uint8_t> v(static_cast<std::size_t>(w) * h * 4, 0);
  for (std::int32_t y = y0; y <= y1; ++y) {
    for (std::int32_t x = x0; x <= x1; ++x) {
      auto *p = &v[(static_cast<std::size_t>(y) * w + x) * 4];
      p[0] = px[0];
      p[1] = px[1];
      p[2] = px[2];
      p[3] = px[3];
    }
  }
  return v;
}

std::shared_ptr<const std::vector<std::uint8_t>> bitmap_of(std::vector<std::uint8_t> v) {
  return std::make_shared<const std::vector<std::uint8_t>>(std::move(v));
}

cursor_buffer_t buffer_at(int pos_x, int pos_y, int hot_x, int hot_y,
                          std::shared_ptr<const std::vector<std::uint8_t>> bitmap = {},
                          std::uint32_t bw = 0, std::uint32_t bh = 0) {
  cursor_buffer_t b;
  b.has_meta = true;
  b.id = 1;
  b.pos_x = pos_x;
  b.pos_y = pos_y;
  b.hot_x = hot_x;
  b.hot_y = hot_y;
  b.has_bitmap = bitmap != nullptr;
  b.bitmap_w = bw;
  b.bitmap_h = bh;
  b.bitmap = std::move(bitmap);
  return b;
}

}  // namespace

TEST(KwinCursorSelector, VisibleStaysOnEmbedded) {
  selector_t s;
  const auto r = s.step(input_at(1000));
  EXPECT_EQ(r.current, source_e::embedded);
  EXPECT_FALSE(r.pending);
  EXPECT_FALSE(r.activate_target) << "本來就在 A，不需要換";
  EXPECT_FALSE(r.switched);
  EXPECT_FALSE(s.pending_target().has_value());
}

TEST(KwinCursorSelector, SuppressedWaitsForFirstMetadataFrame) {
  selector_t s;
  // suppressed：一開始等 B（先 set_active），在收到第一張前繼續用 A。
  auto r = s.step(input_at(1000, true));
  EXPECT_TRUE(r.activate_target);
  EXPECT_EQ(r.current, source_e::embedded) << "換過去之前繼續用舊的";
  EXPECT_TRUE(r.pending);
  EXPECT_EQ(r.pending_target, source_e::metadata);

  // 還沒收到目標影像：不再重複 activate、還在等。
  r = s.step(input_at(1100, true));
  EXPECT_FALSE(r.activate_target);
  EXPECT_FALSE(r.switched);
  EXPECT_EQ(r.current, source_e::embedded);

  // 收到 B 的第一張有效影像才換。
  r = s.step(input_at(1200, true, false, true, true));
  EXPECT_TRUE(r.switched);
  EXPECT_EQ(r.current, source_e::metadata);
  EXPECT_FALSE(r.pending);

  // 之後 suppressed 還在：不會再開始等（已經在 B）。
  r = s.step(input_at(1300, true));
  EXPECT_FALSE(r.pending);
  EXPECT_FALSE(r.switched);
  EXPECT_EQ(r.current, source_e::metadata);
}

TEST(KwinCursorSelector, SwitchBackToEmbeddedAndPingPong) {
  selector_t s;
  s.step(input_at(0, true));
  ASSERT_EQ(s.step(input_at(10, true, false, true, true)).current, source_e::metadata);

  // 觀看端不再自己畫（suppressed 解除）、游標看得見 → 等 A，第一張 A 影像到才換。
  auto r = s.step(input_at(100));
  EXPECT_TRUE(r.activate_target);
  EXPECT_EQ(r.pending_target, source_e::embedded);
  EXPECT_EQ(r.current, source_e::metadata) << "還沒收到 A 第一張前繼續用 B";
  r = s.step(input_at(150, false, false, true, true));
  EXPECT_TRUE(r.switched);
  EXPECT_EQ(r.current, source_e::embedded) << "來回切的第一趟";

  // 再切去 B、再切回來，一樣要等第一張。
  s.step(input_at(200, true));
  r = s.step(input_at(250, true, false, true, true));
  EXPECT_TRUE(r.switched);
  EXPECT_EQ(r.current, source_e::metadata) << "來回切的第二趟";
  s.step(input_at(300));
  r = s.step(input_at(350, false, false, true, true));
  EXPECT_TRUE(r.switched);
  EXPECT_EQ(r.current, source_e::embedded);
}

// 游標藏起來：兩條影像一樣，也換到 B，好把 A 停掉。
TEST(KwinCursorSelector, HiddenUsesMetadataSoEmbeddedCanStop) {
  selector_t s;
  EXPECT_TRUE(s.step(input_at(0, false, true)).activate_target);
  EXPECT_TRUE(s.step(input_at(10, false, true, true, true)).switched);
  EXPECT_FALSE(s.step(input_at(2009, false, true)).deactivate_embedded);
  EXPECT_TRUE(s.step(input_at(2010, false, true)).deactivate_embedded);
  // 又看得見、觀看端沒在畫：回 A
  const auto r = s.step(input_at(2500));
  EXPECT_TRUE(r.activate_target);
  EXPECT_EQ(r.pending_target, source_e::embedded);
}

// 等 A 的期間不可以把 A 停掉；等待取消後（又要 B）仍要在 2 秒後停。
TEST(KwinCursorSelector, WaitingForEmbeddedNeverStopsIt) {
  selector_t s;
  s.step(input_at(0, true));
  ASSERT_TRUE(s.step(input_at(100, true, false, true, true)).switched);  // 本來 2100 要停 A
  EXPECT_TRUE(s.step(input_at(2050)).activate_target);
  EXPECT_FALSE(s.step(input_at(2150)).deactivate_embedded);
  EXPECT_FALSE(s.step(input_at(2200, true)).deactivate_embedded);  // 取消等待，留在 B
  EXPECT_EQ(s.current(), source_e::metadata);
  EXPECT_FALSE(s.step(input_at(4049, true)).deactivate_embedded);
  EXPECT_TRUE(s.step(input_at(4050, true)).deactivate_embedded);
}

TEST(KwinCursorSelector, SwitchTimeoutKeepsOldSourceAndRetries) {
  selector_t s;
  s.step(input_at(1000, true));  // 開始等 B
  auto r = s.step(input_at(1299, true));
  EXPECT_TRUE(r.pending) << "299 ms 還沒逾時";
  EXPECT_FALSE(r.switch_timed_out);
  r = s.step(input_at(1300, true));
  EXPECT_TRUE(r.switch_timed_out) << "滿 300 ms 還沒收到";
  EXPECT_EQ(r.current, source_e::embedded) << "逾時繼續用舊的";
  EXPECT_FALSE(r.pending);

  // 下一圈 suppress 還成立就重新等（再 activate 一次）。
  r = s.step(input_at(1310, true));
  EXPECT_TRUE(r.activate_target);
  EXPECT_TRUE(r.pending);
  // 這一次在期限內到就換成功。
  r = s.step(input_at(1400, true, false, true, true));
  EXPECT_TRUE(r.switched);
  EXPECT_EQ(r.current, source_e::metadata);
}

TEST(KwinCursorSelector, DeactivatesEmbeddedTwoSecondsAfterSwitchToMetadata) {
  selector_t s;
  s.step(input_at(1000, true));
  ASSERT_TRUE(s.step(input_at(1100, true, false, true, true)).switched);  // 1100 換到 B

  auto r = s.step(input_at(3099, true));
  EXPECT_FALSE(r.deactivate_embedded) << "還沒滿 2 秒不偷停 A";
  EXPECT_TRUE(s.embedded_active());
  r = s.step(input_at(3100, true));
  EXPECT_TRUE(r.deactivate_embedded) << "滿 2 秒停 A（省 GPU）";
  EXPECT_FALSE(s.embedded_active());
  r = s.step(input_at(3200, true));
  EXPECT_FALSE(r.deactivate_embedded) << "停 A 只報告一次";

  // 換回 A 要重新 activate（A 已停），收到第一張才換。
  r = s.step(input_at(3300));
  EXPECT_TRUE(r.activate_target);
  EXPECT_EQ(r.pending_target, source_e::embedded);
  r = s.step(input_at(3400, false, false, true, true));
  EXPECT_TRUE(r.switched);
  EXPECT_TRUE(s.embedded_active()) << "回到 A 之後 A 是目前來源";
}

TEST(KwinCursorSelector, SwitchBackBeforeTwoSecondsCancelsDeactivation) {
  selector_t s;
  s.step(input_at(0, true));
  ASSERT_TRUE(s.step(input_at(100, true, false, true, true)).switched);  // 100 換到 B，本來 2100 要停 A
  s.step(input_at(500));
  ASSERT_TRUE(s.step(input_at(600, false, false, true, true)).switched);  // 600 就換回 A

  // 過了原本的 2 秒時刻也不會停 A（A 是目前來源）。
  const auto r = s.step(input_at(5000));
  EXPECT_FALSE(r.deactivate_embedded);
  EXPECT_TRUE(s.embedded_active());
  EXPECT_EQ(r.current, source_e::embedded);
}

TEST(KwinCursorSelector, NoMetadataStreamMeansEmbeddedOnly) {
  selector_t s;
  // B 開不起來：suppressed 也不能換（整場照舊只有 A）。
  auto r = s.step(input_at(0, true, false, false));
  EXPECT_FALSE(r.pending);
  EXPECT_FALSE(r.activate_target);
  EXPECT_EQ(r.current, source_e::embedded);

  // 在 B 上時 B 死掉（b_available 變 false）：要換回 A（先 activate、等第一張）。
  s.step(input_at(100, true));
  ASSERT_TRUE(s.step(input_at(200, true, false, true, true)).switched);
  r = s.step(input_at(300, true, false, false));
  EXPECT_TRUE(r.activate_target) << "B 沒了就回 A";
  EXPECT_EQ(r.pending_target, source_e::embedded);
  r = s.step(input_at(400, true, false, false, true));
  EXPECT_TRUE(r.switched);
  EXPECT_EQ(r.current, source_e::embedded);
}

TEST(KwinCursorSelector, WantReversalCancelsPendingAndStartsNew) {
  selector_t s;
  s.step(input_at(0, true));  // 等 B
  ASSERT_EQ(s.pending_target(), source_e::metadata);
  // suppressed 解除（還沒換過去）：取消等 B，改等 A——但目前就在 A，所以只是取消。
  auto r = s.step(input_at(50));
  EXPECT_EQ(r.current, source_e::embedded);
  EXPECT_FALSE(r.pending);
  EXPECT_FALSE(r.switched);
}

TEST(KwinCursorMerger, PositionOnlyBuffersKeepLastBitmap) {
  merger_t m;
  const auto bmp = bitmap_of(make_rgba(16, 16, 0, 0, 15, 15, {200, 100, 50, 255}));
  // 連續三個 buffer：圖在第一個，第二、三個只有位置（圖沒有變時 KWin 不帶圖）。
  ASSERT_TRUE(m.apply(buffer_at(100, 100, 3, 4)).visible);  // 還沒有圖的那一個（先驗沒圖也能動）
  const auto &after_first = m.apply(buffer_at(110, 105, 3, 4, bmp, 16, 16));
  EXPECT_EQ(after_first.pos_x, 110);
  EXPECT_EQ(after_first.bitmap.get(), bmp.get());
  const auto &after_second = m.apply(buffer_at(120, 115, 3, 4));
  const auto &after_third = m.apply(buffer_at(130, 125, 3, 4));
  EXPECT_TRUE(after_third.visible);
  EXPECT_EQ(after_third.pos_x, 130) << "結果是新位置＋第一個的圖";
  EXPECT_EQ(after_third.pos_y, 125);
  EXPECT_EQ(after_third.bitmap.get(), after_second.bitmap.get());
  EXPECT_EQ(after_third.bitmap.get(), bmp.get());
  EXPECT_EQ(after_third.bitmap_w, 16u);
  EXPECT_EQ(after_third.bitmap_h, 16u);
}

TEST(KwinCursorMerger, HiddenThenVisibleWithoutBitmapReusesLastBitmap) {
  merger_t m;
  const auto bmp = bitmap_of(make_rgba(8, 8, 0, 0, 7, 7, {1, 2, 3, 255}));
  m.apply(buffer_at(10, 10, 1, 1, bmp, 8, 8));

  cursor_buffer_t hidden;
  hidden.has_meta = true;
  hidden.id = 0;  // 只看 id：位置欄位不填（呼叫端不可讀）
  EXPECT_FALSE(m.apply(hidden).visible);
  EXPECT_EQ(m.state().bitmap.get(), bmp.get()) << "藏起來不丟圖";

  // 再出現但沒有圖：沿用上次的圖，位置與熱點用這一個的。
  const auto &back = m.apply(buffer_at(50, 60, 2, 2));
  EXPECT_TRUE(back.visible);
  EXPECT_EQ(back.pos_x, 50);
  EXPECT_EQ(back.pos_y, 60);
  EXPECT_EQ(back.bitmap.get(), bmp.get());
}

TEST(KwinCursorMerger, NoMetaAndInvalidBitmapAreIgnoredSafely) {
  merger_t m;
  cursor_buffer_t no_meta;
  no_meta.has_meta = false;
  no_meta.id = 1;
  no_meta.pos_x = 999;
  EXPECT_FALSE(m.apply(no_meta).has) << "沒有 meta 的 buffer 整筆忽略（連位置都不更新）";

  const auto bmp = bitmap_of(make_rgba(8, 8, 0, 0, 7, 7, {9, 9, 9, 255}));
  m.apply(buffer_at(10, 10, 0, 0, bmp, 8, 8));
  // 圖到了但尺寸對不上位元組數：當作沒給圖（沿用上一張），位置照更新。
  cursor_buffer_t bad = buffer_at(20, 20, 0, 0, bmp, 4, 4);
  const auto &after_bad = m.apply(bad);
  EXPECT_EQ(after_bad.pos_x, 20);
  EXPECT_EQ(after_bad.bitmap_w, 8u) << "壞圖不換掉上一張";
  // 超過上限：同樣不換。
  cursor_buffer_t huge = buffer_at(30, 30, 0, 0, bmp, 300, 300);
  EXPECT_EQ(m.apply(huge).bitmap_w, 8u);
}

TEST(KwinCursorShape, PremultipliedRgbaToStraightBgra) {
  // 一個像素：預乘 (R,G,B) = (50,100,25)、A = 100 → 不預乘各除以 alpha 再乘 255；通道順序是 BGRA。
  const std::uint8_t px[4] = {50, 100, 25, 100};
  const auto r = shape_from_premult_rgba(px, 1, 1, 0, 0);
  ASSERT_EQ(r.status, shape_status_e::ok);
  EXPECT_EQ(r.shape.bgra.size(), 4u);
  EXPECT_EQ(r.shape.bgra[0], 64);   // B = 25*255/100 = 63.75 → 64
  EXPECT_EQ(r.shape.bgra[1], 255);  // G = 100*255/100（夾上限）
  EXPECT_EQ(r.shape.bgra[2], 128);  // R = 50*255/100 = 127.5 → 128
  EXPECT_EQ(r.shape.bgra[3], 100);
}

TEST(KwinCursorShape, CropsTransparentBordersAndShiftsHotspot) {
  // 有效範圍 x 2..12、y 3..13；熱點 (5,7) 在圖內 → 裁完 (3,4)。
  const auto px = make_rgba(32, 32, 2, 3, 12, 13, {10, 20, 30, 255});
  const auto r = shape_from_premult_rgba(px.data(), 32, 32, 5, 7);
  ASSERT_EQ(r.status, shape_status_e::ok);
  EXPECT_EQ(r.shape.width, 11);
  EXPECT_EQ(r.shape.height, 11);
  EXPECT_EQ(r.shape.hot_x, 3);
  EXPECT_EQ(r.shape.hot_y, 4);
  EXPECT_EQ(r.shape.bgra[3], 255) << "裁完第一個像素是不透明的（原圖 (2,3)）";
}

TEST(KwinCursorShape, HotspotInTransparentBorderKeepsThatSide) {
  // 有效範圍 x 從 10 開始、y 從 3 開始；熱點 (5,1) 落在裁掉的透明邊裡：
  // 左邊不裁到熱點為止、上邊同理，熱點變成裁完圖的 (0,0)，展開的列／行是透明的。
  const auto px = make_rgba(32, 32, 10, 3, 20, 13, {10, 20, 30, 255});
  const auto r = shape_from_premult_rgba(px.data(), 32, 32, 5, 1);
  ASSERT_EQ(r.status, shape_status_e::ok);
  EXPECT_EQ(r.shape.width, 16) << "左邊展開：5..20";
  EXPECT_EQ(r.shape.height, 13) << "上邊展開：1..13";
  EXPECT_EQ(r.shape.hot_x, 0);
  EXPECT_EQ(r.shape.hot_y, 0);
  // 熱點那一列是透明邊（定義上全透明）：alpha 0。
  EXPECT_EQ(r.shape.bgra[3], 0);
  // 原來的有效左上 (10,3) 在展開圖裡的 (5,2)，是不透明的。
  const auto *p = &r.shape.bgra[(static_cast<std::size_t>(2) * r.shape.width + 5) * 4];
  EXPECT_EQ(p[3], 255);
}

TEST(KwinCursorShape, HotspotBeyondOpaqueKeepsRightAndBottom) {
  // 有效範圍到 (12,13)；熱點 (20,25) 在右、下透明邊裡：右邊與下邊展開到熱點（含熱點那一列／行）。
  const auto px = make_rgba(32, 32, 2, 3, 12, 13, {10, 20, 30, 255});
  const auto r = shape_from_premult_rgba(px.data(), 32, 32, 20, 25);
  ASSERT_EQ(r.status, shape_status_e::ok);
  EXPECT_EQ(r.shape.width, 19) << "2..20";
  EXPECT_EQ(r.shape.height, 23) << "3..25";
  EXPECT_EQ(r.shape.hot_x, 18);
  EXPECT_EQ(r.shape.hot_y, 22);
  EXPECT_TRUE(client_cursor::valid_shape(r.shape));
}

TEST(KwinCursorShape, TooBigBlankAndInvalidHotspot) {
  // 裁完 200 寬 > 128：too_big（不縮放，呼叫端回 unknown）。
  const auto wide = make_rgba(200, 8, 0, 0, 199, 7, {10, 20, 30, 255});
  EXPECT_EQ(shape_from_premult_rgba(wide.data(), 200, 8, 0, 0).status, shape_status_e::too_big);

  // 裁得下 128，但熱點展開後超過：透明邊很寬、熱點在最左邊 → 展開超過 128。
  const auto sparse = make_rgba(200, 8, 150, 0, 199, 7, {10, 20, 30, 255});
  EXPECT_EQ(shape_from_premult_rgba(sparse.data(), 200, 8, 0, 0).status, shape_status_e::too_big);

  // 整張全透明：blank（呼叫端回 hidden）。
  const std::vector<std::uint8_t> zeros(16 * 4, 0);
  EXPECT_EQ(shape_from_premult_rgba(zeros.data(), 4, 4, 0, 0).status, shape_status_e::blank);

  // 熱點在圖外／沒有圖／尺寸為 0：invalid。
  const auto px = make_rgba(16, 16, 0, 0, 15, 15, {10, 20, 30, 255});
  EXPECT_EQ(shape_from_premult_rgba(px.data(), 16, 16, 16, 0).status, shape_status_e::invalid);
  EXPECT_EQ(shape_from_premult_rgba(px.data(), 16, 16, -1, 0).status, shape_status_e::invalid);
  EXPECT_EQ(shape_from_premult_rgba(nullptr, 16, 16, 0, 0).status, shape_status_e::invalid);
  EXPECT_EQ(shape_from_premult_rgba(px.data(), 0, 16, 0, 0).status, shape_status_e::invalid);
}
