/**
 * @file tests/unit/test_vr_refresh.cpp
 * @brief §VR-RATE-HZ 單元測試：場次中途換更新率的 host 端規則（接受與否、等 driver 回報、編碼器碼率換算、
 *        C2S_HZ／S2C_HZ 的版面，以及換更新率之後 LATCH 控制器與分頻的狀態）。
 */
#include "../tests_common.h"

#include <atomic>
#include <cstring>
#include <thread>

#include <src/vr/vr_refresh.h>
#include <src/vr/vr_session.h>

namespace {
  using namespace vr::refresh;

  ctx_t ctx(int session_x10 = 1440, int live_x10 = 1440, bool capable = true, bool pending = false) {
    ctx_t c;
    c.pcvr = true;
    c.driver_capable = capable;
    c.session_hz_x10 = session_x10;
    c.live_hz_x10 = live_x10;
    c.pending = pending;
    return c;
  }
}  // namespace

TEST(VrRefresh, WireLayout) {
  // 新舊版互通靠的是 TLV 的長度與欄位位置：不可以動
  EXPECT_EQ(sizeof(VIPLE_VR_TLV_HZ), 8u);
  EXPECT_EQ(sizeof(VIPLE_VR_TLV_HZ_STATUS), 20u);
  EXPECT_EQ(offsetof(VIPLE_VR_TLV_HZ, seq), 4u);
  EXPECT_EQ(offsetof(VIPLE_VR_TLV_HZ_STATUS, result), 4u);
  EXPECT_EQ(offsetof(VIPLE_VR_TLV_HZ_STATUS, qpX10), 8u);
  EXPECT_EQ(offsetof(VIPLE_VR_TLV_HZ_STATUS, targetKbps), 12u);
  EXPECT_EQ(offsetof(VIPLE_VR_TLV_HZ_STATUS, firstFrame), 16u);
  // 沒有和既有的 subtype 撞號
  EXPECT_NE(VIPLE_VR_C2S_HZ, VIPLE_VR_C2S_RATE);
  EXPECT_NE(VIPLE_VR_C2S_HZ, VIPLE_VR_C2S_HOTSPOT_STATE);
  EXPECT_NE(VIPLE_VR_S2C_HZ, VIPLE_VR_S2C_RSCALE);
  EXPECT_NE(VIPLE_VR_S2C_HZ, VIPLE_VR_S2C_RATE);
}

TEST(VrRefresh, JudgeAcceptsTheLadder) {
  EXPECT_EQ(judge(1200, false, ctx()), verdict_e::apply);
  EXPECT_EQ(judge(900, false, ctx()), verdict_e::apply);
  EXPECT_EQ(judge(720, false, ctx()), verdict_e::apply);
  // 升回協商的值
  EXPECT_EQ(judge(1440, false, ctx(1440, 900)), verdict_e::apply);
  EXPECT_EQ(judge(1200, false, ctx(1440, 900)), verdict_e::apply);
}

TEST(VrRefresh, JudgeRefusals) {
  // 高於 /launch 協商的值：編碼器的 level、ring 的節拍都是照它建的
  EXPECT_EQ(judge(1440, false, ctx(900, 900)), verdict_e::refuse_above_session);
  EXPECT_EQ(judge(1200, false, ctx(900, 720)), verdict_e::refuse_above_session);
  // 量測誤差內算同一個（143.9 對 144）
  EXPECT_EQ(judge(1439, false, ctx(1440, 900)), verdict_e::apply);
  EXPECT_EQ(judge(1445, false, ctx(1440, 900)), verdict_e::apply);
  // 太低
  EXPECT_EQ(judge(450, false, ctx()), verdict_e::refuse_range);
  EXPECT_EQ(judge(0, false, ctx()), verdict_e::refuse_range);
  // driver 不支援（舊 driver、Linux host）
  EXPECT_EQ(judge(900, false, ctx(1440, 1440, false)), verdict_e::refuse_no_driver);
  // 上一筆還在等 driver
  EXPECT_EQ(judge(900, false, ctx(1440, 1440, true, true)), verdict_e::refuse_busy);
  // 不是 PCVR
  ctx_t c = ctx();
  c.pcvr = false;
  EXPECT_EQ(judge(900, false, c), verdict_e::refuse_not_pcvr);
  EXPECT_FALSE(capable(c));
}

TEST(VrRefresh, JudgeKeepsTheStreamAboveTheMinimumAtHalfRate) {
  // 144 Hz 半速（72 fps）時要求 72 Hz：36 fps，低於串流的下限（C2S_RATE 在 72 Hz 要求半速時用的同一條）
  ctx_t c = ctx();
  c.div = 2;
  EXPECT_EQ(judge(720, false, c), verdict_e::refuse_stream_fps);
  EXPECT_EQ(judge(800, false, c), verdict_e::refuse_stream_fps);
  EXPECT_EQ(judge(900, false, c), verdict_e::apply);  // 45 fps：剛好在下限
  EXPECT_EQ(judge(1200, false, c), verdict_e::apply);
  // 查詢與「已經是那個值」不受影響
  EXPECT_EQ(judge(720, true, c), verdict_e::already);
  c.live_hz_x10 = 900;
  EXPECT_EQ(judge(900, false, c), verdict_e::already);
  // 升回去永遠可以
  EXPECT_EQ(judge(1440, false, c), verdict_e::apply);
  // 全速時 72 Hz 照常接受
  c.div = 1;
  EXPECT_EQ(judge(720, false, c), verdict_e::apply);
}

// 控制訊息改走 QUIC 時，C2S_HZ 的處理（begin）和每輪的 poll／status_due 不在同一條執行緒：狀態要一致
TEST(VrRefresh, TrackerIsSafeAcrossThreads) {
  tracker_t t;
  t.reset(1440);
  std::atomic<bool> stop {false};
  std::atomic<int> bad {0};
  std::thread ticker([&]() {
    int64_t now = 0;
    while (!stop.load()) {
      // driver 一直回報 90：只有等的是 90 的那一筆可以算套用
      if (const auto o = t.poll(90000, now++)) {
        if (o->applied && o->hz_x10 != 900) {
          bad.fetch_add(1);
        }
      }
      (void) t.status_due(now);
      (void) t.pending();
    }
  });
  for (int i = 0; i < 20000; ++i) {
    t.note_client();
    t.begin((i & 1) ? 720 : 900, (uint16_t) (i + 1), 0);
  }
  stop.store(true);
  ticker.join();
  EXPECT_EQ(bad.load(), 0);
  const int live = t.live_hz_x10();
  EXPECT_TRUE(live == 1440 || live == 900);
}

TEST(VrRefresh, QueryAndNoOp) {
  // 查詢不改任何東西，就算 driver 不支援也回現況
  EXPECT_EQ(judge(1440, true, ctx(1440, 1440, false)), verdict_e::already);
  EXPECT_EQ(judge(300, true, ctx()), verdict_e::already);
  // 已經是那個值：不必送 driver（driver 不支援也一樣回 APPLIED）
  EXPECT_EQ(judge(900, false, ctx(1440, 900)), verdict_e::already);
  EXPECT_EQ(judge(899, false, ctx(1440, 900, false)), verdict_e::already);
  EXPECT_TRUE(capable(ctx()));
  EXPECT_FALSE(capable(ctx(1440, 1440, false)));
}

TEST(VrRefresh, DriverMhz) {
  EXPECT_EQ(driver_mhz(900, 1440), 90000u);
  EXPECT_EQ(driver_mhz(899, 1440), 90000u);  // 量到 89.9 → 90
  EXPECT_EQ(driver_mhz(1199, 1440), 120000u);
  EXPECT_EQ(driver_mhz(720, 1440), 72000u);
  EXPECT_EQ(driver_mhz(1439, 1440), 144000u);  // 回到協商值：用協商值本身
  EXPECT_EQ(period_ns(900), 11'111'111);
  EXPECT_EQ(period_ns(1440), 6'944'444);
  EXPECT_EQ(period_ns(0), 0);
}

TEST(VrRefresh, TrackerAppliesOnDriverAck) {
  tracker_t t;
  t.reset(1440);
  EXPECT_EQ(t.live_hz(), 144);
  EXPECT_FALSE(t.changed());
  EXPECT_FALSE(t.poll(0, 1000).has_value());  // 沒有要求

  const uint32_t mhz = t.begin(900, 7, 1000);
  EXPECT_EQ(mhz, 90000u);
  EXPECT_TRUE(t.pending());
  EXPECT_EQ(t.live_hz(), 144);  // driver 還沒回報：編碼端照舊
  EXPECT_FALSE(t.poll(0, 1010).has_value());
  // driver 回報的是別的值（上一次的）：不算
  EXPECT_FALSE(t.poll(120000, 1020).has_value());

  const auto o = t.poll(90000, 1035);
  ASSERT_TRUE(o.has_value());
  EXPECT_TRUE(o->applied);
  EXPECT_EQ(o->seq, 7);
  EXPECT_EQ(o->hz_x10, 900);
  EXPECT_EQ(o->took_ms, 35);
  EXPECT_FALSE(t.pending());
  EXPECT_EQ(t.live_hz(), 90);
  EXPECT_EQ(t.live_hz_x10(), 900);
  EXPECT_TRUE(t.changed());
  EXPECT_EQ(t.changes(), 1u);

  // 升回去
  EXPECT_EQ(t.begin(1440, 8, 5000), 144000u);
  const auto up = t.poll(144000, 5020);
  ASSERT_TRUE(up.has_value());
  EXPECT_TRUE(up->applied);
  EXPECT_FALSE(t.changed());
  EXPECT_EQ(t.changes(), 2u);
}

TEST(VrRefresh, TrackerTimesOutAndReverts) {
  tracker_t t;
  t.reset(1440);
  t.begin(900, 3, 1000);
  EXPECT_FALSE(t.poll(0, 1000 + k_driver_timeout_ms - 1).has_value());
  const auto o = t.poll(0, 1000 + k_driver_timeout_ms);
  ASSERT_TRUE(o.has_value());
  EXPECT_FALSE(o->applied);
  EXPECT_EQ(o->seq, 3);
  EXPECT_EQ(o->hz_x10, 1440);
  EXPECT_EQ(o->revert_mhz, 144000u);  // 叫 driver 回到原本的值（它可能晚一點才套用）
  EXPECT_FALSE(t.pending());
  EXPECT_EQ(t.live_hz(), 144);
  EXPECT_EQ(t.changes(), 0u);

  // 從 90 Hz 再降 72 逾時：回到 90，不是協商值
  t.begin(900, 4, 3000);
  ASSERT_TRUE(t.poll(90000, 3010).has_value());
  t.begin(720, 5, 9000);
  const auto o2 = t.poll(90000, 9000 + k_driver_timeout_ms);  // driver 還在回報舊的 90
  ASSERT_TRUE(o2.has_value());
  EXPECT_FALSE(o2->applied);
  EXPECT_EQ(o2->revert_mhz, 90000u);
  EXPECT_EQ(t.live_hz(), 90);
}

TEST(VrRefresh, StatusOnlyForNewClients) {
  tracker_t t;
  t.reset(1440);
  // 舊 client 從不送 C2S_HZ：一則狀態都不送
  EXPECT_FALSE(t.status_due(100000));
  EXPECT_FALSE(t.status_due(200000));
  t.note_client();
  EXPECT_TRUE(t.status_due(200000));
  EXPECT_FALSE(t.status_due(200500));
  EXPECT_TRUE(t.status_due(201000));
}

TEST(VrRefresh, EncoderSettingScalesWithRate) {
  // 沒換過：和 §VR-RATE-ENC 原本的式子相同
  EXPECT_EQ(enc_setting_kbps(12000, 150000, 1440, 0, 1), 12000);
  EXPECT_EQ(enc_setting_kbps(12000, 150000, 1440, 1440, 1), 12000);
  EXPECT_EQ(enc_setting_kbps(12000, 150000, 1440, 0, 2), 24000);
  EXPECT_EQ(enc_setting_kbps(100000, 150000, 1440, 0, 2), 150000);  // 不超過 session 建立時的碼率
  // 144 → 90：設定值 ×1.6，實際送出才等於目標（每張的位元是 144 fps 時的 1.6 倍）
  EXPECT_EQ(enc_setting_kbps(10000, 150000, 1440, 900, 1), 16000);
  EXPECT_EQ(enc_setting_kbps(10000, 150000, 1440, 720, 1), 20000);
  EXPECT_EQ(enc_setting_kbps(10000, 150000, 1440, 1200, 1), 12000);
  // 90 Hz 再半速（45 fps）
  EXPECT_EQ(enc_setting_kbps(10000, 150000, 1440, 900, 2), 32000);
  // 上限
  EXPECT_EQ(enc_setting_kbps(120000, 150000, 1440, 900, 1), 150000);
  // 目標本身高過 session 碼率（不該發生）：至少不往下砍
  EXPECT_EQ(enc_setting_kbps(160000, 150000, 1440, 900, 1), 160000);
  EXPECT_EQ(enc_setting_kbps(0, 150000, 1440, 900, 1), 0);
}

TEST(VrRefresh, StatusQp) {
  EXPECT_EQ(status_qp_x10(-1), 0);  // 不知道
  EXPECT_EQ(status_qp_x10(0), 0);
  EXPECT_EQ(status_qp_x10(3690), 369);
  EXPECT_EQ(status_qp_x10(5), 1);
}

// session_state_t：S2C_HZ 的內容、換更新率之後分頻與 LATCH 控制器的狀態
TEST(VrRefresh, SessionStateStatusAndRetune) {
  vr::negotiated_t neg;
  neg.params.hz = 144;
  neg.params.period_ns = 6'944'444;
  neg.pcvr = true;
  vr::session_state_t st {neg, nullptr, 0};
  EXPECT_EQ(st.live_hz(), 144);
  EXPECT_EQ(st.refresh().session_hz_x10(), 1440);

  st.configure_latch(vr::latch::mode_e::v2, 50, 6'944'444);
  st.refresh().begin(900, 11, 0);
  ASSERT_TRUE(st.refresh().poll(90000, 20).has_value());
  EXPECT_EQ(st.live_hz(), 90);
  st.retune_latch_period(11'111'111);  // 不可當掉；模式不變

  st.queue_hz_status(VIPLE_VR_HZ_RESULT_APPLIED, 11, true, 2460, 1, 12306, 4321, true);
  const auto out = st.drain_s2c();
  ASSERT_EQ(out.size(), 1u);
  EXPECT_TRUE(out[0].reliable);
  ASSERT_EQ(out[0].tlv.size(), 2u + sizeof(VIPLE_VR_TLV_HZ_STATUS));
  EXPECT_EQ(out[0].tlv[0], VIPLE_VR_S2C_HZ);
  EXPECT_EQ(out[0].tlv[1], sizeof(VIPLE_VR_TLV_HZ_STATUS));
  VIPLE_VR_TLV_HZ_STATUS s {};
  std::memcpy(&s, out[0].tlv.data() + 2, sizeof(s));
  EXPECT_EQ(s.hzX10, 900);
  EXPECT_EQ(s.seq, 11);
  EXPECT_EQ(s.result, VIPLE_VR_HZ_RESULT_APPLIED);
  // 2.0.434 起每則狀態都帶 MV_LIVE（主機會即時送 MV 開關），這裡跟著實作
  EXPECT_EQ(s.flags, VIPLE_VR_HZ_F_CAPABLE | VIPLE_VR_HZ_F_MV_LIVE);
  EXPECT_EQ(s.codec, 1);
  EXPECT_EQ(s.div, 1);
  EXPECT_EQ(s.qpX10, 246);
  EXPECT_EQ(s.targetKbps, 12306u);
  EXPECT_EQ(s.firstFrame, 4321u);

  // 每秒的狀態：不可靠通道、QP 不知道
  st.queue_hz_status(VIPLE_VR_HZ_RESULT_STATUS, 0, false, -1, -1, 0, 0, false);
  const auto out2 = st.drain_s2c();
  ASSERT_EQ(out2.size(), 1u);
  EXPECT_FALSE(out2[0].reliable);
  std::memcpy(&s, out2[0].tlv.data() + 2, sizeof(s));
  EXPECT_EQ(s.qpX10, 0);
  EXPECT_EQ(s.codec, 0xFF);
  EXPECT_EQ(s.flags, VIPLE_VR_HZ_F_MV_LIVE);

  // §VR-RT-PACE：走我們自己 runtime 的場次一律帶 RUNTIME（還不能換時也帶，client 才知道要等）
  st.queue_hz_status(VIPLE_VR_HZ_RESULT_STATUS, 0, false, -1, -1, 0, 0, false, true);
  std::memcpy(&s, st.drain_s2c().at(0).tlv.data() + 2, sizeof(s));
  EXPECT_EQ(s.flags, VIPLE_VR_HZ_F_MV_LIVE | VIPLE_VR_HZ_F_RUNTIME);
  st.queue_hz_status(VIPLE_VR_HZ_RESULT_STATUS, 0, true, -1, -1, 0, 0, false, true);
  std::memcpy(&s, st.drain_s2c().at(0).tlv.data() + 2, sizeof(s));
  EXPECT_EQ(s.flags, VIPLE_VR_HZ_F_CAPABLE | VIPLE_VR_HZ_F_MV_LIVE | VIPLE_VR_HZ_F_RUNTIME);
}

TEST(VrRefresh, SteamVrDualEyeCannotSwitch) {
  namespace rf = vr::refresh;
  rf::ctx_t c;
  c.pcvr = true;
  c.driver_capable = true;
  c.session_hz_x10 = c.live_hz_x10 = 1440;
  EXPECT_TRUE(rf::capable(c));
  EXPECT_EQ(rf::judge(1200, false, c), rf::verdict_e::apply);
  c.dual_steamvr = true;
  EXPECT_FALSE(rf::capable(c));
  EXPECT_NE(rf::judge(1200, false, c), rf::verdict_e::apply);
}

TEST(VrRefresh, ResendAfterTheGameComesBack) {
  namespace rf = vr::refresh;
  EXPECT_TRUE(rf::should_resend(true, false, 0, 900, 5000));  // 重新開啟：指令歸零
  EXPECT_TRUE(rf::should_resend(true, false, 120000, 900, 5000));
  EXPECT_FALSE(rf::should_resend(true, false, 90000, 900, 5000));  // 已經寫著（runtime 還沒回報也一樣）
  EXPECT_FALSE(rf::should_resend(false, false, 0, 1440, 5000));  // 沒有換過
  EXPECT_FALSE(rf::should_resend(true, true, 0, 900, 5000));  // 正在等另一個要求
  EXPECT_FALSE(rf::should_resend(true, false, 0, 900, 500));  // 剛送過
}

TEST(VrRefresh, StalledRuntimeIsNotARefusal) {
  namespace rf = vr::refresh;
  static_assert(rf::k_runtime_stall_ms < rf::k_driver_timeout_ms);
  const auto run = [](bool attached) {
    rf::tracker_t t;
    t.reset(1440);
    const uint32_t mhz = t.begin(1200, 7, 10000);
    EXPECT_EQ(t.pending_ms(10400), 400);
    for (int64_t now = 10000; now <= 12000; now += 4) {  // 遊戲卡在讀取：一直沒有回報
      if (const auto o = t.poll(rf::confirmed_mhz(0, mhz, t.pending_ms(now), attached), now)) {
        EXPECT_EQ(t.pending_ms(now), 0);
        return std::make_pair(o->applied, t.live_hz_x10());
      }
    }
    ADD_FAILURE() << "no outcome";
    return std::make_pair(false, 0);
  };
  EXPECT_EQ(run(true), std::make_pair(true, 1200));
  EXPECT_EQ(run(false), std::make_pair(false, 1440));  // 沒有接上的 runtime、SteamVR driver：照舊逾時拒絕
  EXPECT_EQ(rf::confirmed_mhz(120000, 120000, 30, true), 120000u);  // 正常：一回報就算數
}
