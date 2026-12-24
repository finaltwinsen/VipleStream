/**
 * @file tests/unit/test_flat_mv_halfpel.cpp
 * @brief §FLAT-MV-HALFPEL：半格候選的共用規則（步距、縮圖級跳過、每秒成本閘門、wire step_q3=4 相容）單元測試。
 */
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <vector>

#include <src/flat_mv_layout.h>
#include <src/flat_mv_wire.h>
#include <src/fruc_srv_auto_off.h>

using namespace flat_mv_halfpel;

TEST(FlatMvHalfPel, StepUnitsAndWireStep) {
  // 原尺寸：估計器像素＝原始像素；半格＝0.5 原始像素，wire step_q3＝4（4/8 px）
  EXPECT_FLOAT_EQ(quant_step(false, false), 1.0f);
  EXPECT_FLOAT_EQ(quant_step(false, true), 0.5f);
  // 縮一半再估：估計器像素＝0.5 原始像素；半格＝0.25 估計器像素＝0.5 原始像素
  EXPECT_FLOAT_EQ(quant_step(true, false), 0.5f);
  EXPECT_FLOAT_EQ(quant_step(true, true), 0.25f);
  EXPECT_EQ(step_q3(false), 8);
  EXPECT_EQ(step_q3(true), 4);
  // 半格旗標不可撞到 cs_refine 既有的 b0／b1
  EXPECT_EQ(k_flag_halfpel & 3u, 0u);
  EXPECT_GT(k_margin, 0.0f);
}

TEST(FlatMvHalfPel, GeometrySkipsThumbnailTierOnly) {
  EXPECT_TRUE(geometry_ok(false, 1920, 1080));
  EXPECT_TRUE(geometry_ok(false, 640, 360));
  EXPECT_FALSE(geometry_ok(false, 639, 360));
  EXPECT_FALSE(geometry_ok(false, 640, 359));
  EXPECT_FALSE(geometry_ok(false, 480, 270));
  // 縮一半的來源照樣依尺寸判斷；預算由 cost gate 管，不在這裡一律關
  EXPECT_TRUE(geometry_ok(true, 1920, 1080));
  EXPECT_FALSE(geometry_ok(true, 639, 359));
}

TEST(FlatMvHalfPel, CostGateHysteresisAndCalmWindows) {
  gate_t g;
  g.reset(true);
  EXPECT_TRUE(g.enabled());
  const double b = 1000.0 / 60.0;
  // 高於 30% 預算：這一秒之後跳過半格
  g.observe_window(0.31 * b, b);
  EXPECT_FALSE(g.enabled());
  // 中間帶（20%～30%）維持原本狀態，並清掉連續低負載計數
  g.observe_window(0.15 * b, b);
  g.observe_window(0.15 * b, b);
  EXPECT_FALSE(g.enabled());
  g.observe_window(0.25 * b, b);
  g.observe_window(0.15 * b, b);
  g.observe_window(0.15 * b, b);
  EXPECT_FALSE(g.enabled());  // 中間那一秒打斷連續計數
  g.observe_window(0.15 * b, b);
  EXPECT_TRUE(g.enabled());   // 連續 3 秒低於 20% 才恢復
  // 開著時低負載維持開；到中間帶也維持開
  g.observe_window(0.05 * b, b);
  EXPECT_TRUE(g.enabled());
  g.observe_window(0.25 * b, b);
  EXPECT_TRUE(g.enabled());
  // 邊界：剛好 30% 不算超標（嚴格大於）、剛好 20% 不算低（嚴格小於）
  g.observe_window(0.30 * b, b);
  EXPECT_TRUE(g.enabled());
  g.observe_window(0.31 * b, b);
  EXPECT_FALSE(g.enabled());
  // 預算或成本不明：不動狀態
  g.observe_window(-1.0, b);
  g.observe_window(0.05 * b, 0.0);
  EXPECT_FALSE(g.enabled());
}

TEST(FlatMvHalfPel, GeometryOffAndRestart) {
  gate_t g;
  g.reset(false);
  EXPECT_FALSE(g.enabled());
  for (int i = 0; i < 10; ++i) {
    g.observe_window(0.0, 16.6667);
  }
  EXPECT_FALSE(g.enabled());  // 縮圖級永遠不開
  g.reset(true);
  EXPECT_TRUE(g.enabled());
  g.force_time_off();  // 自動停用重來：先關，等低負載 3 秒
  EXPECT_FALSE(g.enabled());
  for (int i = 0; i < 2; ++i) {
    g.observe_window(0.01, 16.6667);
    EXPECT_FALSE(g.enabled());
  }
  g.observe_window(0.01, 16.6667);
  EXPECT_TRUE(g.enabled());
}

TEST(FlatMvHalfPel, TimeGateStopsAfterRepeatedOverbudget) {
  gate_t g;
  g.reset(true);
  const double b = 1000.0 / 60.0;
  for (int round = 0; round < k_bad_windows_to_stop; ++round) {
    g.observe_window(0.35 * b, b);
    EXPECT_FALSE(g.enabled());
    if (round + 1 < k_bad_windows_to_stop) {
      for (int i = 0; i < k_calm_windows; ++i) {
        g.observe_window(0.05 * b, b);
      }
      EXPECT_TRUE(g.enabled());
    }
  }
  EXPECT_FALSE(g.enabled());
  EXPECT_TRUE(g.stopped);
  for (int i = 0; i < 20; ++i) {
    g.observe_window(0.0, b);
  }
  EXPECT_FALSE(g.enabled());  // 這次反覆超標已停掉半格，這一場不再來回切換
  g.reset(true);
  EXPECT_TRUE(g.enabled());
}

TEST(FlatMvHalfPel, TimeGateKeepsHalfPelFromTriggeringAutoOff) {
  // 基底成本 35% 預算（不觸發 auto-off 的 40% 門檻），半格把它推到 55%：
  // 第一個超標窗口就跳過半格，後續回到 35%，auto-off 的連續計數不會成立。
  gate_t g;
  g.reset(true);
  fruc_srv_auto::flat_monitor_t mon;
  const double budget = 1000.0 / 60.0;
  bool auto_disabled = false;
  for (int sec = 0; sec < 60; ++sec) {
    const double cost = (g.enabled() ? 0.55 : 0.35) * budget;
    g.observe_window(cost, budget);
    fruc_srv_auto::window_t w;
    w.avg_cost_ms = cost;
    w.budget_ms = budget;
    w.have_interval = false;
    if (mon.on_window(w, false).action == fruc_srv_auto::action_e::disable) {
      auto_disabled = true;
    }
  }
  EXPECT_FALSE(auto_disabled);
  EXPECT_FALSE(g.enabled());
}

TEST(FlatMvHalfPel, WireStepQ3FourRoundTripsAndOldDecodeAcceptsIt) {
  flat_mv_wire::header_t h {};
  h.version = flat_mv_wire::k_version;
  h.cell_log2 = 4;
  h.step_q3 = step_q3(true);
  h.grid_w = 8;
  h.grid_h = 4;
  h.src_w = 1920;
  h.src_h = 1080;
  std::vector<int16_t> qx(32), qy(32);
  for (size_t i = 0; i < qx.size(); ++i) {
    qx[i] = static_cast<int16_t>((static_cast<int>(i) % 7) - 3);
    qy[i] = static_cast<int16_t>(-(static_cast<int>(i) % 5) + 2);
  }
  std::vector<uint8_t> body;
  flat_mv_wire::encode(h, qx.data(), qy.data(), body);
  flat_mv_wire::header_t out {};
  std::vector<int16_t> dx, dy;
  ASSERT_TRUE(flat_mv_wire::decode(body.data(), body.size(), out, dx, dy));
  EXPECT_EQ(out.step_q3, 4);
  EXPECT_EQ(dx, qx);
  EXPECT_EQ(dy, qy);
}

// 內顯加粗格子會重建資源：同一場已經停掉的半格不可以又打開
TEST(FlatMvHalfPel, ResizeKeepsTheVerdictWithinASession) {
  gate_t g;
  g.reset(true);
  g.force_time_off();
  g.stopped = true;
  g.resize(true);
  EXPECT_FALSE(g.enabled());
  g.resize(false);  // 變成縮圖級
  EXPECT_FALSE(g.enabled());
  g.resize(true);  // 換回夠大的來源：重新量
  EXPECT_TRUE(g.enabled());
}
