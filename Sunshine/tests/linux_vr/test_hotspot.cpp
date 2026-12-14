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

namespace {
  // §HOTSPOT-BORROW：client 經有線 eno1 連進來、那條路活著
  borrow_ctx_t wired_client(bool allowed = true) {
    borrow_ctx_t c;
    c.allowed = allowed;
    c.client_ifaces = {"eno1"};
    c.client_path_alive = true;
    return c;
  }
}  // namespace

TEST(HotspotBorrow, IdleInterfaceStillWinsOverBorrowing) {
  // 閒著的卡照舊優先：有閒著的就不借連著家用 Wi-Fi 的那張（即使那張是 Valve 適配器）
  std::vector<nm_device_t> devs {
    ethernet("eno1"),
    wifi("wlan0", kNmDevStateActivated, kValveVid, kValvePid),
    wifi("wlan1", kNmDevStateDisconnected),
  };
  const auto p = pick_device(devs, 6, wired_client());
  EXPECT_EQ(p.index, 2);
  EXPECT_FALSE(p.borrowed);
  EXPECT_FALSE(p.already);
}

TEST(HotspotBorrow, BorrowsTheConnectedCardWhenAnotherPathCarriesTheClient) {
  // 只有一張已連線的無線網卡＋client 走有線：借用
  std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStateActivated)};
  const auto p = pick_device(devs, 6, wired_client());
  EXPECT_EQ(p.index, 1);
  EXPECT_TRUE(p.borrowed);
  EXPECT_EQ(p.busy, 0);
}

TEST(HotspotBorrow, NeverBorrowsTheCardTheClientStreamsOver) {
  std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStateActivated)};
  // client 連的是 wlan0 的位址（或路由出口在 wlan0）
  borrow_ctx_t c;
  c.allowed = true;
  c.client_ifaces = {"wlan0"};
  c.client_path_alive = true;
  auto p = pick_device(devs, 6, c);
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.busy, 1);
  EXPECT_EQ(p.borrow_block, borrow_e::client_on_this);
  // 本機位址在 eno1、出口卻在 wlan0：一樣不借
  c.client_ifaces = {"eno1", "wlan0"};
  p = pick_device(devs, 6, c);
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.borrow_block, borrow_e::client_on_this);
}

TEST(HotspotBorrow, NeedsAKnownAndLivePath) {
  std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStateActivated)};
  borrow_ctx_t c;
  c.allowed = true;  // 不知道 client 走哪張卡
  auto p = pick_device(devs, 6, c);
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.borrow_block, borrow_e::client_unknown);
  c = wired_client();
  c.client_path_alive = false;  // 有線那條沒在跑
  p = pick_device(devs, 6, c);
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.borrow_block, borrow_e::no_other_path);
}

TEST(HotspotBorrow, DisabledSettingKeepsTheOldBehaviour) {
  std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStateActivated)};
  const auto p = pick_device(devs, 6, wired_client(false));
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.busy, 1);
  EXPECT_EQ(p.borrow_block, borrow_e::disabled);
  EXPECT_EQ(can_borrow("wlan0", wired_client(false)), borrow_e::disabled);
  EXPECT_EQ(can_borrow("wlan0", wired_client()), borrow_e::ok);
}

TEST(HotspotBorrow, TransitionalStatesAndBandAreRespected) {
  // 正在連、正在斷的不搶；只有 2.4 GHz 的卡就算可以借也不挑
  std::vector<nm_device_t> devs {
    ethernet("eno1"),
    wifi("wlan0", kNmDevStatePrepare),
    wifi("wlan1", kNmDevStateDeactivating),
    wifi("wlan2", kNmDevStateActivated, 0, 0, kNmWifiCapFreqValid | 0x200),
  };
  const auto p = pick_device(devs, 6, wired_client());
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.busy, 2);
  EXPECT_EQ(p.band_mismatch, 1);
}

TEST(HotspotBorrow, OursOnTheBorrowedCardIsReused) {
  // 借來的卡已經連著我們的暫時連線：直接沿用，不算借用（借用紀錄由上一次留著）
  auto w = wifi("wlan0", kNmDevStateActivated);
  w.ours = true;
  std::vector<nm_device_t> devs {ethernet("eno1"), w};
  const auto p = pick_device(devs, 6, wired_client());
  EXPECT_EQ(p.index, 1);
  EXPECT_TRUE(p.already);
  EXPECT_FALSE(p.borrowed);
}

TEST(HotspotBorrow, RestorePlan) {
  const std::string orig = "11111111-2222-3333-4444-555555555555";
  const std::string ours = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";
  const std::string other = "99999999-8888-7777-6666-555555555555";
  // 原本閒著：不動（維持閒著）
  EXPECT_EQ(restore_plan("", "", false, false, ours), restore_e::none);
  // 我們已經離開、卡閒著：接回原連線
  EXPECT_EQ(restore_plan(orig, "", false, false, ours), restore_e::activate);
  // 我們的連線還在（正在斷）：一樣接回原連線（啟用時 NM 會把我們的換掉）
  EXPECT_EQ(restore_plan(orig, ours, true, false, ours), restore_e::activate);
  // NM 已經自己接回原連線、而且連好了
  EXPECT_EQ(restore_plan(orig, orig, true, true, ours), restore_e::already);
  // 原連線只是「正在連」：不賭 autoconnect，照樣明確啟用並等它連上
  EXPECT_EQ(restore_plan(orig, orig, true, false, ours), restore_e::activate);
  // 中途使用者在這張卡上接了別的：尊重現況
  EXPECT_EQ(restore_plan(orig, other, true, true, ours), restore_e::none);
  // 別的連線殘留但已經斷了：接回原連線
  EXPECT_EQ(restore_plan(orig, other, false, false, ours), restore_e::activate);
}

TEST(HotspotBorrow, MarkerRoundTrip) {
  marker_t m;
  m.our_uuid = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";
  m.has_borrow = true;
  m.iface = "wlan0";
  m.orig_uuid = "11111111-2222-3333-4444-555555555555";
  m.dev_autoconnect_was = true;
  const auto r = marker_parse(marker_format(m));
  EXPECT_EQ(r.our_uuid, m.our_uuid);
  ASSERT_TRUE(r.has_borrow);
  EXPECT_EQ(r.iface, "wlan0");
  EXPECT_EQ(r.orig_uuid, m.orig_uuid);
  EXPECT_TRUE(r.dev_autoconnect_was);

  // 只有借用紀錄（我們的連線已經收掉、還沒接回原連線）
  m.our_uuid.clear();
  m.dev_autoconnect_was = false;
  const auto r2 = marker_parse(marker_format(m));
  EXPECT_TRUE(r2.our_uuid.empty());
  ASSERT_TRUE(r2.has_borrow);
  EXPECT_FALSE(r2.dev_autoconnect_was);

  // 舊版標記檔（只有 UUID）
  const auto r3 = marker_parse("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\n");
  EXPECT_EQ(r3.our_uuid, "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee");
  EXPECT_FALSE(r3.has_borrow);

  // 壞掉的內容不拿來動任何連線
  EXPECT_FALSE(marker_parse("x\nborrow wlan0 not-a-uuid 1\n").has_borrow);
  EXPECT_FALSE(marker_parse("\nborrow wl/an0 11111111-2222-3333-4444-555555555555 1\n").has_borrow);
  EXPECT_FALSE(marker_parse("\nborrow wlan0 11111111-2222-3333-4444-555555555555 2\n").has_borrow);
  EXPECT_TRUE(marker_parse("").our_uuid.empty());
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

// §VR-HOTSPOT-6G-HIDDEN-1214：頻道換算、釘頻、掃描摘要
TEST(Hotspot6gHidden, ChannelFreq) {
  EXPECT_EQ(channel_freq(kBand6G, 37), 6135u);  // 頭盔熱點（hbs6）
  EXPECT_EQ(channel_freq(kBand6G, 1), 5955u);
  EXPECT_EQ(channel_freq(kBand6G, 233), 7115u);
  EXPECT_EQ(channel_freq(kBand6G, 2), 5935u);
  EXPECT_EQ(channel_freq(kBand6G, 36), 0u);  // 6 GHz 的 20 MHz 頻道是 4n+1
  EXPECT_EQ(channel_freq(kBand6G, 237), 0u);
  EXPECT_EQ(channel_freq(0, 37), 6135u);  // band 0 一向當 6 GHz
  EXPECT_EQ(channel_freq(kBand5G, 36), 5180u);
  EXPECT_EQ(channel_freq(kBand5G, 149), 5745u);
  EXPECT_EQ(channel_freq(kBand2G, 1), 2412u);
  EXPECT_EQ(channel_freq(kBand2G, 14), 2484u);
  EXPECT_EQ(channel_freq(kBand2G, 15), 0u);
  EXPECT_EQ(freq_band(6135), kBand6G);
  EXPECT_EQ(freq_band(5745), kBand5G);
  EXPECT_EQ(freq_band(2422), kBand2G);
  EXPECT_EQ(freq_band(0), 0);
}

TEST(Hotspot6gHidden, PinOnlyWithAValidChannel) {
  // 舊 client／頭盔腳本沒填頻道（0）：不釘、不猜
  EXPECT_EQ(plan_pin(kBand6G, 0).nm_band, nullptr);
  EXPECT_EQ(plan_pin(kBand6G, 36).nm_band, nullptr);  // 不合法
  const auto p = plan_pin(kBand6G, 37);
  ASSERT_NE(p.nm_band, nullptr);
  EXPECT_STREQ(p.nm_band, "6GHz");
  EXPECT_EQ(p.channel, 37u);
  EXPECT_EQ(p.freq, 6135u);
  EXPECT_STREQ(plan_pin(0, 37).nm_band, "6GHz");
  EXPECT_STREQ(plan_pin(kBand5G, 149).nm_band, "a");
  EXPECT_STREQ(plan_pin(kBand2G, 6).nm_band, "bg");
}

TEST(Hotspot6gHidden, ScanSummary) {
  // 12-14 CachyOS 的樣子：6 GHz 只有家用路由器 6375 的兩筆（一筆隱藏），6135 什麼都沒有
  std::vector<ap_obs_t> aps {
    {5180, 100, 4, false},
    {6375, 100, 0, false},
    {6375, 54, 4, false},
    {5745, 79, 4, false},
    {2422, 100, 8, false},
  };
  auto v = summarize_scan(aps, kBand6G, 6135);
  EXPECT_EQ(v.total, 5);
  EXPECT_EQ(v.band_n, 2);
  EXPECT_EQ(v.band_hidden, 1);
  EXPECT_EQ(v.target_n, 0);
  EXPECT_EQ(v.target_best, -1);
  EXPECT_EQ(v.match_n, 0);
  EXPECT_EQ(v.band_freqs, "6375x2(h1)");

  // 熱點頻率上有一筆隱藏 BSS、沒對上 SSID
  aps.push_back({6135, 40, 0, false});
  v = summarize_scan(aps, kBand6G, 6135);
  EXPECT_EQ(v.target_n, 1);
  EXPECT_EQ(v.target_hidden, 1);
  EXPECT_EQ(v.target_best, 40);
  EXPECT_EQ(v.band_freqs, "6135x1(h1),6375x2(h1)");

  // 不知道頻道：target_n＝-1，只看頻段
  v = summarize_scan(aps, 0, 0);
  EXPECT_EQ(v.target_n, -1);
  EXPECT_EQ(v.band_n, 3);

  // 沒有任何 6 GHz
  v = summarize_scan({{5180, 90, 4, false}}, kBand6G, 6135);
  EXPECT_EQ(v.band_freqs, "none");
  EXPECT_EQ(v.target_n, 0);

  // 對上 SSID（問到名字了）
  v = summarize_scan({{6135, 70, 14, true}}, kBand6G, 6135);
  EXPECT_EQ(v.match_n, 1);
  EXPECT_EQ(v.target_hidden, 0);
}
