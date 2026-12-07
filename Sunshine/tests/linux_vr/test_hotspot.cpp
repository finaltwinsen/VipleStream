/**
 * @file tests/linux_vr/test_hotspot.cpp
 * @brief §HOTSPOT-LINUX：挑網卡、世代與快照、加入看門狗的純邏輯（不碰 NetworkManager）。
 */
#include "src/platform/linux/vr_linux_hotspot_logic.h"

#include <gtest/gtest.h>

using namespace platf::linux_hotspot;
using namespace std::chrono_literals;

namespace {
  nm_device_t wifi(const char *iface, std::uint32_t state, std::uint16_t vid = 0, std::uint16_t pid = 0, std::uint32_t caps = 0x700) {
    nm_device_t d;
    d.path = std::string("/dev/") + iface;
    d.iface = iface;
    d.type = kNmDeviceTypeWifi;
    d.state = state;
    d.caps = caps;
    d.usb_vid = vid;
    d.usb_pid = pid;
    return d;
  }

  nm_device_t ethernet(const char *iface) {
    nm_device_t d = wifi(iface, kNmDevStateActivated);
    d.type = 1;
    return d;
  }
}  // namespace

TEST(Hotspot, PickNeverTouchesConnectedInterfaces) {
  // 家用 Wi-Fi 連著、有線連著、沒有別張：不挑（不可以把使用者上網的那張拉去連熱點）
  std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStateActivated)};
  const auto p = pick_device(devs, 6);
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.busy, 1);
  EXPECT_FALSE(p.already);
}

TEST(Hotspot, PickPrefersValveAdapter) {
  std::vector<nm_device_t> devs {
    wifi("wlan0", kNmDevStateActivated),
    wifi("wlan1", kNmDevStateDisconnected),
    wifi("wlan2", kNmDevStateDisconnected, kValveVid, kValvePid),
  };
  const auto p = pick_device(devs, 6);
  ASSERT_EQ(p.index, 2);
  EXPECT_FALSE(p.already);
}

TEST(Hotspot, PickFallsBackToAnyFreeInterfaceByName) {
  std::vector<nm_device_t> devs {
    wifi("wlp9s0", kNmDevStateDisconnected),
    wifi("wlan1", kNmDevStateFailed),
  };
  EXPECT_EQ(pick_device(devs, 6).index, 1);  // 名稱排序：wlan1 < wlp9s0
}

TEST(Hotspot, PickReusesInterfaceAlreadyOnHotspot) {
  auto ours = wifi("wlan1", kNmDevStateActivated);
  ours.ours = true;
  auto foreign = wifi("wlan2", kNmDevStatePrepare);
  foreign.on_target = true;
  {
    std::vector<nm_device_t> devs {wifi("wlan0", kNmDevStateActivated), ours};
    const auto p = pick_device(devs, 6);
    EXPECT_EQ(p.index, 1);
    EXPECT_TRUE(p.already);
  }
  {
    std::vector<nm_device_t> devs {wifi("wlan3", kNmDevStateDisconnected, kValveVid, kValvePid), foreign};
    const auto p = pick_device(devs, 6);
    EXPECT_EQ(p.index, 1);
    EXPECT_TRUE(p.already);
  }
}

TEST(Hotspot, PickSkipsUnavailableAndBandMismatch) {
  std::vector<nm_device_t> devs {
    wifi("wlan0", kNmDevStateUnavailable),  // rfkill 或網卡關著
    wifi("wlan1", 10),  // 沒受管理
    wifi("wlan2", kNmDevStateDisconnected, 0, 0, kNmWifiCapFreqValid | 0x200),  // 只有 2.4 GHz
  };
  auto p = pick_device(devs, 6);
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.unavailable, 2);
  EXPECT_EQ(p.band_mismatch, 1);
  // 2.4 GHz 熱點時只有 2.4 GHz 的網卡也可以；頻段不明（0）照 Windows 當成 6 GHz
  EXPECT_EQ(pick_device(devs, 2).index, 2);
  EXPECT_EQ(pick_device(devs, 0).index, -1);
  // 能力沒有 FREQ_VALID（驅動沒報）時不擋
  devs[2].caps = 0;
  EXPECT_EQ(pick_device(devs, 6).index, 2);
}

TEST(Hotspot, ParseHex16) {
  EXPECT_EQ(parse_hex16("28de\n"), 0x28DE);
  EXPECT_EQ(parse_hex16("2432"), 0x2432);
  EXPECT_EQ(parse_hex16(""), 0);
  EXPECT_EQ(parse_hex16("xyz"), 0);
  EXPECT_EQ(parse_hex16("123456"), 0);
}

TEST(Hotspot, BookGenerationsAndStaleness) {
  round_book_t b;
  const auto now = clock::now();
  const auto e1 = b.expect();
  EXPECT_TRUE(b.pub_hold);
  EXPECT_FALSE(b.stale(e1.gen));
  // 新的一則到了：舊的過期，結果不寫
  const auto e2 = b.expect();
  EXPECT_TRUE(b.stale(e1.gen));
  EXPECT_FALSE(b.publish(e1.gen, false, HS_NO_ADAPTER, 0, 0, 0, now));
  EXPECT_FALSE(b.arm(e1.gen));
  EXPECT_TRUE(b.arm(e2.gen));
  EXPECT_TRUE(b.watch_publish(e2.gen, HS_TRYING, 0, 0, 1, now));
  EXPECT_EQ(b.pub_state, HS_TRYING);
  EXPECT_NE(b.pub_seq, e2.seq);
  EXPECT_FALSE(b.pub_hold);
  // 頭盔關了熱點：看門狗不能再寫
  EXPECT_TRUE(b.stop());
  EXPECT_FALSE(b.armed);
  EXPECT_FALSE(b.watch_publish(e2.gen, HS_JOINED, 0, 0, 1, now));
  EXPECT_EQ(b.pub_state, HS_TRYING);
}

TEST(Hotspot, BookQueryOnlyChecksReqGen) {
  round_book_t b;
  const auto e = b.expect();
  b.closed_gen = e.gen;  // 查詢在開頭就把自己標成 closed
  EXPECT_FALSE(b.publish(e.gen, false, HS_READY, 0, 0, 0, clock::now()));
  EXPECT_TRUE(b.publish(e.gen, true, HS_READY, 0, 0, 0, clock::now()));
  EXPECT_EQ(b.pub_state, HS_READY);
}

TEST(Hotspot, BookCancelPending) {
  round_book_t b;
  auto e = b.expect();
  // 還沒 arm：只標 closed，之後的 arm 失敗
  EXPECT_EQ(b.cancel_pending(e.gen), round_book_t::cancel_e::closed_only);
  EXPECT_FALSE(b.arm(e.gen));
  EXPECT_EQ(b.cancel_pending(e.gen), round_book_t::cancel_e::none);
  // arm 了、沒連上過：停掉
  e = b.expect();
  ASSERT_TRUE(b.arm(e.gen));
  EXPECT_EQ(b.cancel_pending(e.gen), round_book_t::cancel_e::stop_unjoined);
  EXPECT_FALSE(b.armed);
  // arm 了、連上過：留給跨場延續
  e = b.expect();
  ASSERT_TRUE(b.arm(e.gen));
  b.ever_joined = true;
  EXPECT_EQ(b.cancel_pending(e.gen), round_book_t::cancel_e::closed_only);
  EXPECT_TRUE(b.armed);
  EXPECT_TRUE(b.watch_publish(e.gen, HS_LEFT, 0, 0, 2, clock::now()));
  // 0 與過期的世代不動
  EXPECT_EQ(b.cancel_pending(0), round_book_t::cancel_e::none);
  EXPECT_EQ(b.cancel_pending(e.gen - 1), round_book_t::cancel_e::none);
}

TEST(Hotspot, TrackerJoins) {
  join_tracker_t t;
  const auto t0 = clock::now();
  t.arm(t0);
  obs_t o;
  o.engaged = true;
  auto s = t.step(t0 + 1s, o);  // 正在連
  EXPECT_EQ(s.act, act_e::none);
  EXPECT_FALSE(s.publish);
  o.activated = true;
  s = t.step(t0 + 2s, o);  // 連上了但還沒拿到位址
  EXPECT_FALSE(s.publish);
  o.has_ip = true;
  s = t.step(t0 + 3s, o);
  EXPECT_TRUE(s.publish);
  EXPECT_EQ(s.state, HS_JOINED);
  EXPECT_TRUE(t.ever_joined());
  s = t.step(t0 + 4s, o);  // 狀態沒變不重報
  EXPECT_FALSE(s.publish);
}

TEST(Hotspot, TrackerRetriesThenUnreachable) {
  join_tracker_t t;
  const auto t0 = clock::now();
  t.arm(t0);
  obs_t gone;
  gone.reason = kNmReasonSsidNotFound;
  auto s = t.step(t0 + 1s, gone);
  EXPECT_EQ(s.act, act_e::none);  // 重試間隔還沒到
  s = t.step(t0 + 3s, gone);
  EXPECT_EQ(s.act, act_e::activate);
  t.note_attempt(t0 + 3s);
  EXPECT_EQ(t.attempts(), 2);
  for (int i = 4; i < 40; ++i) {
    t.keepalive(t0 + std::chrono::seconds(i));
    s = t.step(t0 + std::chrono::seconds(i), gone);
    EXPECT_FALSE(s.publish) << i;
    if (s.act == act_e::activate) {
      t.note_attempt(t0 + std::chrono::seconds(i));
    }
  }
  t.keepalive(t0 + 40s);
  s = t.step(t0 + 40s, gone);
  EXPECT_TRUE(s.publish);
  EXPECT_EQ(s.state, HS_UNREACHABLE);
  EXPECT_EQ(s.flags, 0);
  EXPECT_EQ(s.reason, kNmReasonSsidNotFound);
  EXPECT_EQ(t.phase(), phase_e::given_up);
  // 判定之後改成慢速重試
  t.note_attempt(t0 + 40s);
  s = t.step(t0 + 50s, gone);
  EXPECT_EQ(s.act, act_e::none);
  t.keepalive(t0 + 55s);
  s = t.step(t0 + 55s, gone);
  EXPECT_EQ(s.act, act_e::activate);
}

TEST(Hotspot, TrackerWrongKeyIsFailedSeen) {
  join_tracker_t t;
  const auto t0 = clock::now();
  t.arm(t0);
  obs_t o;
  o.reason = kNmReasonNoSecrets;
  for (int i = 1; i <= 40; ++i) {
    t.keepalive(t0 + std::chrono::seconds(i));
    auto s = t.step(t0 + std::chrono::seconds(i), o);
    if (s.act == act_e::activate) {
      t.note_attempt(t0 + std::chrono::seconds(i));
    }
    if (s.publish) {
      EXPECT_EQ(i, 40);
      EXPECT_EQ(s.state, HS_FAILED);
      EXPECT_EQ(s.flags, HS_F_SEEN);
    }
  }
  EXPECT_TRUE(t.seen());
}

TEST(Hotspot, TrackerLeftThenGaveUp) {
  join_tracker_t t;
  const auto t0 = clock::now();
  t.arm(t0);
  obs_t up;
  up.engaged = up.activated = up.has_ip = true;
  EXPECT_EQ(t.step(t0 + 2s, up).state, HS_JOINED);
  obs_t down;
  t.keepalive(t0 + 10s);
  auto s = t.step(t0 + 10s, down);
  EXPECT_TRUE(s.publish);
  EXPECT_EQ(s.state, HS_LEFT);
  EXPECT_EQ(s.act, act_e::activate);  // 斷了立刻重連
  t.note_attempt(t0 + 10s);
  // 重新連上
  s = t.step(t0 + 12s, up);
  EXPECT_EQ(s.state, HS_JOINED);
  // 再斷、40 秒都回不來：GAVE_UP
  t.keepalive(t0 + 20s);
  s = t.step(t0 + 20s, down);
  EXPECT_EQ(s.state, HS_LEFT);
  t.note_attempt(t0 + 20s);
  bool gave_up = false;
  for (int i = 21; i <= 61; ++i) {
    t.keepalive(t0 + std::chrono::seconds(i));
    s = t.step(t0 + std::chrono::seconds(i), down);
    if (s.act == act_e::activate) {
      t.note_attempt(t0 + std::chrono::seconds(i));
    }
    if (s.publish && s.state == HS_GAVE_UP) {
      gave_up = true;
      EXPECT_EQ(i, 60);
    }
  }
  EXPECT_TRUE(gave_up);
}

TEST(Hotspot, TrackerLeavesWhenKeepaliveLapses) {
  join_tracker_t t;
  const auto t0 = clock::now();
  t.arm(t0);
  obs_t up;
  up.engaged = up.activated = up.has_ip = true;
  t.step(t0 + 1s, up);
  t.keepalive(t0 + 10s);
  t.keepalive(t0 + 20s);
  EXPECT_EQ(t.step(t0 + 44s, up).act, act_e::none);  // 20 + 25 = 45
  EXPECT_EQ(t.step(t0 + 45s, up).act, act_e::leave);
  EXPECT_EQ(t.phase(), phase_e::idle);
  EXPECT_EQ(t.step(t0 + 46s, up).act, act_e::none);  // 收工後不再動作
  t.keepalive(t0 + 47s);  // 收工後續命無效
  EXPECT_EQ(t.step(t0 + 48s, up).act, act_e::none);
}

TEST(Hotspot, TrackerExpireLeavesImmediately) {
  join_tracker_t t;
  const auto t0 = clock::now();
  t.arm(t0);
  t.expire();  // 頭盔關了熱點／查詢／cancel_pending
  obs_t o;
  o.engaged = true;
  EXPECT_EQ(t.step(t0 + 1s, o).act, act_e::leave);
}
