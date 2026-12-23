/**
 * @file tests/linux_vr/test_hotspot.cpp
 * @brief §HOTSPOT-LINUX：挑網卡、世代與快照、加入看門狗的純邏輯（不碰 NetworkManager）。
 */
#include "src/platform/linux/vr_linux_hotspot_logic.h"

#include <algorithm>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>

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

// §REVIEW-1224 S4-6：log 不寫連線名稱，原因要留著
TEST(Hotspot, ErrorTextHidesTheConnectionName) {
  EXPECT_EQ(mask_connection_name("Connection 'Home' is not available on device wlan0 because device is not available"),
            "Connection '<connection>' is not available on device wlan0 because device is not available");
  EXPECT_EQ(mask_connection_name("GDBus.Error:org.x: Connection 'Bob's WiFi' is not available on device wlan0 because y"),
            "GDBus.Error:org.x: Connection '<connection>' is not available on device wlan0 because y");
  EXPECT_EQ(mask_connection_name("Connection 'Home"), "Connection '<connection>");
  EXPECT_EQ(mask_connection_name("Not authorized to control networking."), "Not authorized to control networking.");
  EXPECT_EQ(mask_connection_name(""), "");
}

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

TEST(HotspotBorrow, WaitsForACardThatIsStillReconnecting) {
  // 剛還給家用 Wi-Fi、還在連（或正在斷）：不挑，但要等它；查詢照樣說可以
  for (const auto st : {kNmDevStatePrepare, 70u, 90u, kNmDevStateDeactivating}) {
    std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", st)};
    const auto p = pick_device(devs, 5, wired_client());
    EXPECT_EQ(p.index, -1);
    EXPECT_EQ(p.busy, 1);
    EXPECT_TRUE(wait_for_pick(p)) << st;
    EXPECT_EQ(query_state(p), HS_READY) << st;
  }
  {
    // 連好了：照既有規則借
    std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStateActivated)};
    const auto p = pick_device(devs, 5, wired_client());
    EXPECT_EQ(p.index, 1);
    EXPECT_TRUE(p.borrowed);
    EXPECT_FALSE(wait_for_pick(p));
  }
  {
    // 有別張閒著的：不必等
    std::vector<nm_device_t> devs {wifi("wlan0", kNmDevStatePrepare), wifi("wlan1", kNmDevStateDisconnected)};
    const auto p = pick_device(devs, 5, wired_client());
    EXPECT_EQ(p.index, 1);
    EXPECT_FALSE(wait_for_pick(p));
  }
}

TEST(HotspotBorrow, DoesNotWaitForACardItMayNotUse) {
  std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStatePrepare)};
  {
    const auto p = pick_device(devs, 5, wired_client(false));  // 設定關閉
    EXPECT_FALSE(wait_for_pick(p));
    EXPECT_EQ(query_state(p), HS_NO_ADAPTER);
  }
  {
    auto c = wired_client();
    c.client_ifaces.push_back("wlan0");  // client 就走這張
    EXPECT_FALSE(wait_for_pick(pick_device(devs, 5, c)));
  }
  {
    devs[1].caps = kNmWifiCapFreqValid | 0x200;  // 只有 2.4 GHz
    const auto p = pick_device(devs, 5, wired_client());
    EXPECT_FALSE(wait_for_pick(p));
    EXPECT_EQ(p.band_mismatch, 1);
  }
  {
    std::vector<nm_device_t> idle {wifi("wlan0", kNmDevStateUnavailable), wifi("wlan1", kNmDevStateActivated)};
    EXPECT_FALSE(wait_for_pick(pick_device(idle, 5)));
  }
}

TEST(HotspotBorrow, ReconnectingCardThatCannotUse6GhzIsReportedAtOnce) {
  std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", kNmDevStatePrepare)};
  devs[1].six_ghz = nl::six_ghz_e::vlp_not_allowed;
  const auto p = pick_device(devs, 6, wired_client());
  EXPECT_FALSE(wait_for_pick(p));
  EXPECT_EQ(no_pick_verdict(p).flags, HS_F_NEED_5GHZ);
  EXPECT_TRUE(wait_for_pick(pick_device(devs, 5, wired_client())));  // 改開 5 GHz 之後：等它連好再借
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

// ---------------------------------------------------------------------------------------------
// §HOTSPOT-5G-FALLBACK：nl80211 的訊息解析、判斷、挑網卡與沿用
// ---------------------------------------------------------------------------------------------

namespace {
  using blob = std::vector<std::uint8_t>;
  constexpr std::uint16_t kFam = 0x1C;

  template<class T>
  void put(blob &b, T v) {
    const auto *p = reinterpret_cast<const std::uint8_t *>(&v);
    b.insert(b.end(), p, p + sizeof(v));
  }

  blob attr(std::uint16_t type, const blob &v) {
    blob b;
    nl::put_attr(b, type, v.data(), v.size());
    return b;
  }

  blob u32(std::uint32_t v) {
    blob b;
    put(b, v);
    return b;
  }

  blob operator+(blob a, const blob &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
  }

  /// 核心送的一則訊息；genl＝要不要帶 genlmsghdr
  blob nlmsg(std::uint16_t type, std::uint32_t seq, const blob &body, bool genl = true, std::uint16_t flags = 2) {
    blob b;
    put<std::uint32_t>(b, static_cast<std::uint32_t>(16 + (genl ? 4 : 0) + body.size()));
    put<std::uint16_t>(b, type);
    put<std::uint16_t>(b, flags);
    put<std::uint32_t>(b, seq);
    put<std::uint32_t>(b, 0);
    if (genl) {
      b.insert(b.end(), {3, 1, 0, 0});
    }
    return b + body;
  }

  /// 一個頻道（NO_IR 與 MAX_TX_POWER 是雜訊，要略過）
  blob chan(std::uint32_t mhz, bool disabled, bool no_vlp) {
    auto v = attr(1, u32(mhz)) + attr(3, {}) + attr(6, u32(2200));
    if (disabled) {
      v = v + attr(2, {});
    }
    if (no_vlp) {
      v = v + attr(30, {});
    }
    return v;
  }

  /// 分段 dump：每則訊息一個頻道，和核心一樣（巢狀屬性帶 NLA_F_NESTED）
  blob wiphy(std::uint32_t seq, std::uint16_t band_idx, std::uint16_t chan_idx, const blob &c) {
    const auto freqs = attr(0x8000 | 1, attr(0x8000 | chan_idx, c));
    return nlmsg(kFam, seq, attr(1, u32(0)) + attr(0x8000 | 22, attr(0x8000 | band_idx, freqs)));
  }

  nl::reply_t parse(const blob &b, std::uint32_t seq = 2) {
    nl::reply_t r;
    nl::parse_datagram({b.data(), b.size()}, kFam, seq, r);
    return r;
  }

  const blob kDone = nlmsg(nl::kNlmsgDone, 2, u32(0), false);
}  // namespace

TEST(Hotspot5gFallback, RequestsMatchTheKernelLayout) {
  const auto f = nl::request_family(1);
  ASSERT_EQ(f.size(), 16u + 4u + 12u);
  EXPECT_EQ(nl::rd<std::uint32_t>(f.data()), f.size());
  EXPECT_EQ(nl::rd<std::uint16_t>(f.data() + 4), 16);
  EXPECT_EQ(f[16], 3);  // CTRL_CMD_GETFAMILY
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(f.data() + 24)), "nl80211");

  const auto w = nl::request_wiphy(kFam, 2, 7);
  ASSERT_EQ(w.size(), 16u + 4u + 8u + 4u);
  EXPECT_EQ(nl::rd<std::uint16_t>(w.data() + 6), 0x301);  // REQUEST | DUMP
  EXPECT_EQ(nl::rd<std::uint32_t>(w.data() + 24), 7u);
  EXPECT_EQ(nl::rd<std::uint16_t>(w.data() + 30), 174);
}

TEST(Hotspot5gFallback, ParsesFamilyId) {
  blob id;
  put<std::uint16_t>(id, kFam);
  const auto m = nlmsg(nl::kGenlIdCtrl, 1, attr(2, {'n', 'l', 0}) + attr(1, id));
  nl::reply_t r;
  nl::parse_datagram({m.data(), m.size()}, nl::kGenlIdCtrl, 1, r);
  EXPECT_FALSE(r.failed);
  EXPECT_EQ(r.family_id, kFam);
}

TEST(Hotspot5gFallback, JudgesTheHotspotChannel) {
  // AX210 的樣子：5 GHz 正常、6 GHz 每個頻道都有 NO_6GHZ_VLP_CLIENT
  auto r = parse(wiphy(2, 1, 0, chan(5745, false, false)) + wiphy(2, 3, 0, chan(5975, false, true)) + wiphy(2, 3, 1, chan(6135, false, true)) + kDone);
  EXPECT_FALSE(r.failed);
  EXPECT_TRUE(r.done);
  ASSERT_EQ(r.chans.size(), 3u);
  EXPECT_EQ(nl::judge_6ghz(r, 6135), nl::six_ghz_e::vlp_not_allowed);
  EXPECT_EQ(nl::judge_6ghz(r, 0), nl::six_ghz_e::vlp_not_allowed);
  EXPECT_EQ(nl::judge_6ghz(r, 6215), nl::six_ghz_e::no_channel);

  // 能用（舊核心沒有 VLP 屬性時也是這個樣子：照舊連）
  r = parse(wiphy(2, 3, 0, chan(5975, true, false)) + wiphy(2, 3, 1, chan(6135, false, false)) + kDone);
  EXPECT_EQ(nl::judge_6ghz(r, 6135), nl::six_ghz_e::ok);
  EXPECT_EQ(nl::judge_6ghz(r, 5975), nl::six_ghz_e::disabled);
  EXPECT_EQ(nl::judge_6ghz(r, 0), nl::six_ghz_e::ok);  // 不知道頻道：有一個能用就照舊連

  // 沒有 6 GHz 的網卡
  r = parse(wiphy(2, 1, 0, chan(5745, false, false)) + kDone);
  EXPECT_EQ(nl::judge_6ghz(r, 6135), nl::six_ghz_e::no_channel);
  EXPECT_EQ(nl::judge_6ghz(r, 0), nl::six_ghz_e::no_channel);
}

TEST(Hotspot5gFallback, IncompleteAnswersAreUnknown) {
  const auto c = wiphy(2, 3, 0, chan(6135, false, true));
  EXPECT_EQ(nl::judge_6ghz(nl::reply_t {}, 6135), nl::six_ghz_e::unknown);
  EXPECT_EQ(nl::judge_6ghz(parse(c), 6135), nl::six_ghz_e::unknown);  // 還沒 DONE
  EXPECT_EQ(nl::judge_6ghz(parse(kDone), 6135), nl::six_ghz_e::unknown);  // 沒有任何頻道（介面不是無線）
  EXPECT_TRUE(parse(nlmsg(nl::kNlmsgError, 2, u32(static_cast<std::uint32_t>(-95)), false)).failed);
  EXPECT_EQ(nl::judge_6ghz(parse(c + nlmsg(nl::kNlmsgDone, 2, u32(static_cast<std::uint32_t>(-19)), false)), 6135), nl::six_ghz_e::unknown);
  // dump 途中設定變了
  EXPECT_TRUE(parse(nlmsg(kFam, 2, attr(1, u32(0)), true, 2 | nl::kNlmFDumpIntr)).failed);
  // 別的序號（上一次查詢的殘留）與別的類型：略過
  const auto r = parse(wiphy(9, 3, 0, chan(6135, false, true)) + nlmsg(0x33, 2, {1, 2, 3, 4}) + wiphy(2, 3, 0, chan(6135, false, false)) + kDone);
  EXPECT_FALSE(r.failed);
  ASSERT_EQ(r.chans.size(), 1u);
  EXPECT_EQ(nl::judge_6ghz(r, 6135), nl::six_ghz_e::ok);
}

TEST(Hotspot5gFallback, TruncatedOrCorruptMessagesStayInBounds) {
  const auto full = wiphy(2, 3, 0, chan(6135, false, true)) + wiphy(2, 3, 1, chan(6215, false, false)) + kDone;
  // 每一種截斷長度：複製到剛好大小的 heap 區塊（位址檢查工具抓得到越界），結果不可以是完整的回答
  for (std::size_t n = 0; n < full.size(); ++n) {
    const std::unique_ptr<std::uint8_t[]> p(new std::uint8_t[n]);
    std::copy_n(full.begin(), n, p.get());
    nl::reply_t r;
    nl::parse_datagram({p.get(), n}, kFam, 2, r);
    EXPECT_FALSE(r.done && !r.failed) << n;
    EXPECT_EQ(nl::judge_6ghz(r, 6135), nl::six_ghz_e::unknown) << n;
  }
  // 每個 16 位元欄位換成極端值：只要不越界、不卡住
  for (std::size_t i = 0; i + 2 <= full.size(); i += 2) {
    for (const std::uint16_t v : {0x0000, 0x0001, 0x0003, 0x0005, 0x7FFF, 0xFFFF}) {
      const std::unique_ptr<std::uint8_t[]> p(new std::uint8_t[full.size()]);
      std::copy(full.begin(), full.end(), p.get());
      std::memcpy(p.get() + i, &v, 2);
      nl::reply_t r;
      nl::parse_datagram({p.get(), full.size()}, kFam, 2, r);
      EXPECT_LE(r.chans.size(), full.size() / 4);
    }
  }
}

TEST(Hotspot5gFallback, BlockedCardIsNotJoinedNorBorrowed) {
  borrow_ctx_t ctx;
  ctx.allowed = true;
  ctx.client_ifaces = {"eno1"};
  ctx.client_path_alive = true;
  for (const auto state : {kNmDevStateDisconnected, kNmDevStateActivated}) {
    std::vector<nm_device_t> devs {ethernet("eno1"), wifi("wlan0", state)};
    devs[1].six_ghz = nl::six_ghz_e::vlp_not_allowed;
    const auto p = pick_device(devs, 6, ctx);
    EXPECT_EQ(p.index, -1);
    EXPECT_FALSE(p.borrowed);
    EXPECT_EQ(p.need_5ghz, 1);
    EXPECT_EQ(p.need_5ghz_iface, "wlan0");
    const auto v = no_pick_verdict(p);
    EXPECT_EQ(v.state, HS_UNREACHABLE);
    EXPECT_EQ(v.flags, HS_F_NEED_5GHZ);
    EXPECT_EQ(v.reason, kReasonSixGhz);
    EXPECT_EQ(query_state(p), HS_READY);  // 查詢：可以改開 5 GHz，不是沒有網卡
    EXPECT_EQ(pick_device(devs, 0, ctx).need_5ghz, 1);  // 頻段不知道＝當 6 GHz
    // 頭盔改開 5 GHz 之後同一張就能用
    EXPECT_EQ(pick_device(devs, 5, ctx).index, 1);
  }
  // client 就走這張卡：改 5 GHz 也不會借，不可以叫頭盔換頻段
  std::vector<nm_device_t> devs {wifi("wlan0", kNmDevStateActivated)};
  devs[0].six_ghz = nl::six_ghz_e::vlp_not_allowed;
  ctx.client_ifaces = {"wlan0"};
  const auto p = pick_device(devs, 6, ctx);
  EXPECT_EQ(p.need_5ghz, 0);
  EXPECT_EQ(no_pick_verdict(p).state, HS_NO_ADAPTER);
  EXPECT_EQ(no_pick_verdict(p).flags, 0);
  EXPECT_EQ(query_state(p), HS_NO_ADAPTER);
}

TEST(Hotspot5gFallback, AnotherUsableCardWins) {
  std::vector<nm_device_t> devs {wifi("wlan0", kNmDevStateDisconnected), wifi("wlan1", kNmDevStateDisconnected), wifi("wlan2", kNmDevStateDisconnected)};
  devs[0].six_ghz = nl::six_ghz_e::no_channel;
  devs[1].six_ghz = nl::six_ghz_e::ok;
  EXPECT_EQ(pick_device(devs, 6).index, 1);
  devs[1].six_ghz = nl::six_ghz_e::disabled;
  EXPECT_EQ(pick_device(devs, 6).index, 2);  // 問不到的照舊連
}

TEST(Hotspot5gFallback, ReuseOnlyOnTheSameBandAndChannel) {
  EXPECT_TRUE(can_reuse_round(6, 37, 6, 37));
  EXPECT_TRUE(can_reuse_round(0, 37, 6, 37));  // 0＝當 6 GHz
  EXPECT_TRUE(can_reuse_round(5, 0, 5, 149));  // 之後才知道頻道：不算變
  EXPECT_TRUE(can_reuse_round(5, 149, 5, 0));
  EXPECT_FALSE(can_reuse_round(6, 37, 5, 149));
  EXPECT_FALSE(can_reuse_round(6, 37, 5, 0));
  EXPECT_FALSE(can_reuse_round(0, 0, 5, 0));
  EXPECT_FALSE(can_reuse_round(5, 149, 5, 36));
}

TEST(Hotspot5gFallback, FiveGhzPin) {
  const auto p = plan_pin(5, 149);
  ASSERT_NE(p.nm_band, nullptr);
  EXPECT_STREQ(p.nm_band, "a");
  EXPECT_EQ(p.freq, 5745u);
  EXPECT_EQ(plan_pin(5, 0).nm_band, nullptr);
  EXPECT_EQ(retry_channel(5, 149), 0);
  EXPECT_EQ(retry_channel(6, 37), 37);
  EXPECT_EQ(retry_channel(0, 37), 37);
}

TEST(Hotspot5gFallback, FlagsReachTheSnapshot) {
  round_book_t b;
  const auto g = b.expect().gen;
  ASSERT_TRUE(b.publish(g, false, HS_UNREACHABLE, HS_F_NEED_5GHZ, kReasonSixGhz, 0, clock::now()));
  EXPECT_EQ(b.pub_state, HS_UNREACHABLE);
  EXPECT_EQ(b.pub_flags, HS_F_NEED_5GHZ);
  EXPECT_FALSE(b.armed);
  // 頭盔換到 5 GHz 之後的新一輪：旗標不殘留
  const auto g2 = b.expect().gen;
  ASSERT_TRUE(b.arm(g2));
  ASSERT_TRUE(b.watch_publish(g2, HS_TRYING, 0, 0, 1, clock::now()));
  EXPECT_EQ(b.pub_flags, 0);
}
