/**
 * @file tests/unit/test_input_dup_classify.cpp
 * @brief §Q-DUP-INPUT：用 client 真正的封包結構排出明文，確認分類讀對位置；整份狀態與舊缺號的處理。
 */
#include "../tests_common.h"

#include <src/input_dup_classify.h>

#include <vector>

using namespace input_dup;

namespace {
  template<class T>
  std::vector<std::uint8_t> plain(const T &pkt) {
    std::vector<std::uint8_t> v {0x06, 0x02, (std::uint8_t) sizeof(T), 0};
    const auto *b = reinterpret_cast<const std::uint8_t *>(&pkt);
    v.insert(v.end(), b, b + sizeof(T));
    return v;
  }

  template<class T>
  class_t of(const T &pkt) {
    const auto v = plain(pkt);
    return classify(true, v.data(), v.size());
  }
}  // namespace

TEST(InputDupClassify, KeyAndButton) {
  NV_KEYBOARD_PACKET k {};
  k.header.size = 0x12345678;  // 大小欄位不可被當成種類
  k.header.magic = KEY_DOWN_EVENT_MAGIC;
  EXPECT_EQ(of(k).kind, kind_e::ordered);
  EXPECT_EQ(of(k).late, late_e::drop);
  k.header.magic = KEY_UP_EVENT_MAGIC;
  EXPECT_EQ(of(k).kind, kind_e::ordered);
  EXPECT_EQ(of(k).late, late_e::execute);
  NV_ABS_MOUSE_MOVE_PACKET m {};
  m.header.magic = MOUSE_MOVE_ABS_MAGIC;
  EXPECT_EQ(of(m).kind, kind_e::state);
}

TEST(InputDupClassify, TouchReleaseRunsLate) {
  SS_TOUCH_PACKET t {};
  t.header.magic = SS_TOUCH_MAGIC;
  t.eventType = LI_TOUCH_EVENT_DOWN;
  EXPECT_EQ(of(t).kind, kind_e::ordered);
  EXPECT_EQ(of(t).late, late_e::drop);
  t.eventType = LI_TOUCH_EVENT_UP;
  EXPECT_EQ(of(t).late, late_e::execute);
  SS_CONTROLLER_TOUCH_PACKET c {};
  c.header.magic = SS_CONTROLLER_TOUCH_MAGIC;
  c.controllerNumber = LI_TOUCH_EVENT_UP;  // 編號不可被當成事件
  c.eventType = LI_TOUCH_EVENT_DOWN;
  EXPECT_EQ(of(c).late, late_e::drop);
  c.eventType = LI_TOUCH_EVENT_CANCEL;
  EXPECT_EQ(of(c).late, late_e::execute);
}

TEST(InputDupClassify, PadCarriesItsNumber) {
  NV_MULTI_CONTROLLER_PACKET p {};
  p.header.magic = MULTI_CONTROLLER_MAGIC_GEN5;
  p.controllerNumber = 3;
  EXPECT_EQ(of(p).late, late_e::newest_of_source);
  EXPECT_EQ(of(p).source, 4u);
  EXPECT_EQ(classify(false, nullptr, 0).kind, kind_e::other);
}

// 手把最後一次放開遺失、逾時後才到：同一支沒有更新的就要執行；已有更新的才丟
TEST(InputDupFilterSource, LatePadStateRunsOnlyIfNewest) {
  constexpr auto H = filter_t::k_hold_us;
  filter_t f;
  f.admit(10, kind_e::ordered, via_e::enet, 1000, late_e::newest_of_source, 1);
  f.admit(12, kind_e::ordered, via_e::enet, 1000, late_e::newest_of_source, 2);
  EXPECT_EQ(f.poll(1000 + H), (std::vector<std::uint32_t> {12}));
  EXPECT_EQ(f.admit(11, kind_e::ordered, via_e::quic, 2000 + H, late_e::newest_of_source, 1).decision, decision_e::execute);

  filter_t g;
  g.admit(10, kind_e::ordered, via_e::enet, 1000, late_e::newest_of_source, 1);
  g.admit(12, kind_e::ordered, via_e::enet, 1000, late_e::newest_of_source, 1);
  g.poll(1000 + H);
  EXPECT_EQ(g.admit(11, kind_e::ordered, via_e::quic, 2000 + H, late_e::newest_of_source, 1).decision, decision_e::drop_stale);
}

// 很久以前缺的號不可讓現在的點擊再等一次
TEST(InputDupFilterSource, OldGapDoesNotDelayClick) {
  constexpr auto H = filter_t::k_hold_us;
  filter_t f;
  f.admit(10, kind_e::state, via_e::enet, 1000);
  f.admit(12, kind_e::state, via_e::enet, 1000);  // 缺 11
  f.admit(13, kind_e::state, via_e::enet, 2000);
  EXPECT_EQ(f.admit(14, kind_e::ordered, via_e::enet, 3000 + H).decision, decision_e::execute);
  // 剛缺的照舊等
  f.admit(16, kind_e::state, via_e::enet, 4000 + H);
  EXPECT_EQ(f.admit(17, kind_e::ordered, via_e::enet, 5000 + H).decision, decision_e::buffered);
  EXPECT_EQ(f.admit(15, kind_e::other, via_e::quic, 6000 + H).release, (std::vector<std::uint32_t> {17}));
}
