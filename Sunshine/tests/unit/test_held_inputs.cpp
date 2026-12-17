/**
 * @file tests/unit/test_held_inputs.cpp
 * @brief §INPUT-RECONNECT-RELEASE（SV-R078）：控制連線重連時要放開哪些按著的輸入（src/held_inputs.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_held_inputs（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/held_inputs.h>

namespace hi = held_inputs;
using hi::path_e;

namespace {
  // kpid＝VK << 8 | flags（input.cpp 的 make_kpid）
  constexpr std::uint32_t k_w = 0x57 << 8;
  constexpr std::uint32_t k_a = 0x41 << 8;
  constexpr std::uint32_t k_c = 0x43 << 8;
  constexpr std::uint32_t k_ctrl = 0xA2 << 8;

  std::vector<std::uint32_t> held_keys(const hi::tracker_t &t) {
    std::vector<std::uint32_t> out;
    t.for_each_key([&](std::uint32_t id) {
      out.push_back(id);
    });
    return out;
  }
}  // namespace

// 重現順序：按住 W → 控制連線斷掉 → 放開的那則在 client 的舊連線裡一起丟了 → 重連。W 要放開，而且只放開一次
TEST(HeldInputs, ReproKeyUpLostDuringOutage) {
  hi::tracker_t t;
  t.key(k_w, true, path_e::control);
  // （放開沒有送到，host 這裡什麼都沒發生）
  auto lost = t.take_lost();
  EXPECT_EQ(lost.keys, (std::vector<std::uint32_t> {k_w}));
  EXPECT_FALSE(lost.empty());
  EXPECT_TRUE(held_keys(t).empty());
  // 馬上又重連一次（client 連著試兩次）：沒有東西可放
  EXPECT_TRUE(t.take_lost().empty());
}

// 放開有送到：重連時沒有東西可放
TEST(HeldInputs, NothingHeld) {
  hi::tracker_t t;
  EXPECT_TRUE(t.take_lost().empty());
  t.key(k_w, true, path_e::control);
  t.key(k_w, false, path_e::control);
  t.button(1, true, path_e::control);
  t.button(1, false, path_e::control);
  EXPECT_TRUE(t.take_lost().empty());
}

// 斷線期間輸入改走 QUIC 一路沒停：那時按下、還按著的是真的按著，留著；斷線前按的才放
TEST(HeldInputs, KeysPressedThroughFallbackAreKept) {
  hi::tracker_t t;
  t.key(k_w, true, path_e::control);
  t.key(k_a, true, path_e::fallback);
  t.button(3, true, path_e::fallback);
  auto lost = t.take_lost();
  EXPECT_EQ(lost.keys, (std::vector<std::uint32_t> {k_w}));
  EXPECT_TRUE(lost.buttons.empty());
  EXPECT_EQ(held_keys(t), (std::vector<std::uint32_t> {k_a}));
  // 留著的之後照常放開
  t.key(k_a, false, path_e::control);
  EXPECT_TRUE(held_keys(t).empty());
}

// 斷線前按著、斷線期間經 QUIC 放開：已經放開了
TEST(HeldInputs, ReleaseThroughFallbackCounts) {
  hi::tracker_t t;
  t.key(k_w, true, path_e::control);
  t.key(k_w, false, path_e::fallback);
  EXPECT_TRUE(t.take_lost().empty());
}

// 放開掉了、使用者又經 QUIC 按了一次：host 看到的是「已經按著又按下」。現在真的按著，不可以放開
TEST(HeldInputs, PressedAgainThroughFallback) {
  hi::tracker_t t;
  t.key(k_w, true, path_e::control);
  t.key_again(k_w, path_e::fallback);
  t.button(1, true, path_e::control);
  t.button_again(1, path_e::fallback);
  EXPECT_TRUE(t.take_lost().empty());
  EXPECT_EQ(held_keys(t), (std::vector<std::uint32_t> {k_w}));
}

// 別台 client 先按著的鍵，這一場又送了一次按下：不認領，重連時不可以替別人放開
TEST(HeldInputs, KeyHeldByAnotherSessionIsNotClaimed) {
  hi::tracker_t t;
  t.key_again(k_w, path_e::control);
  t.button_again(1, path_e::control);
  EXPECT_TRUE(t.take_lost().empty());
}

// 後按的先放（Ctrl＋C：先放 C 再放 Ctrl）
TEST(HeldInputs, ReleaseOrderIsReversed) {
  hi::tracker_t t;
  t.key(k_ctrl, true, path_e::control);
  t.key(k_c, true, path_e::control);
  t.button(1, true, path_e::control);
  t.button(5, true, path_e::control);
  const auto lost = t.take_lost();
  EXPECT_EQ(lost.keys, (std::vector<std::uint32_t> {k_c, k_ctrl}));
  EXPECT_EQ(lost.buttons, (std::vector<int> {5, 1}));
}

// 重複的按下不會記兩次
TEST(HeldInputs, RepeatedDownIsRecordedOnce) {
  hi::tracker_t t;
  t.key(k_w, true, path_e::control);
  t.key(k_w, true, path_e::control);
  t.key(k_w, false, path_e::control);
  EXPECT_TRUE(t.take_lost().empty());
}

// 手把：最後一份狀態從控制連線來、而且有東西不在原位才歸零；之後新的狀態照常記
TEST(HeldInputs, Pads) {
  hi::tracker_t t;
  t.pad(0, true, path_e::control);
  t.pad(1, false, path_e::control);  // 在原位
  t.pad(2, true, path_e::fallback);  // 斷線期間經 QUIC 更新過
  t.pad(3, true, path_e::control);
  t.pad(3, true, path_e::fallback);  // 最後一份是 QUIC 來的
  auto lost = t.take_lost();
  EXPECT_EQ(lost.pads, (std::vector<int> {0}));
  // 留下來的兩支改記成控制連線的：沒有再更新就又重連，這次要歸零；0 已經歸零過，不再做一次
  EXPECT_EQ(t.take_lost().pads, (std::vector<int> {2, 3}));
  EXPECT_TRUE(t.take_lost().empty());
  t.pad(0, true, path_e::control);
  EXPECT_EQ(t.take_lost().pads, (std::vector<int> {0}));
}

// 拔掉的手把不再處理；超出範圍的槽位不出錯
TEST(HeldInputs, PadGoneAndOutOfRange) {
  hi::tracker_t t;
  t.pad(4, true, path_e::control);
  t.pad_touch(4, path_e::control);
  t.pad_gone(4);
  t.pad(-1, true, path_e::control);
  t.pad((int) hi::k_max_pads, true, path_e::control);
  t.pad_touch(99, path_e::control);
  t.pad_gone(-5);
  EXPECT_TRUE(t.take_lost().empty());
}

// 觸控板、觸控／筆、直通的實體手把：有收過事件就抬起一次，經 QUIC 更新過的留著
TEST(HeldInputs, TouchesAndRawPad) {
  hi::tracker_t t;
  t.pad_touch(2, path_e::control);
  t.contact(path_e::control);
  t.raw_pad(path_e::control);
  auto lost = t.take_lost();
  EXPECT_EQ(lost.pad_touches, (std::vector<int> {2}));
  EXPECT_TRUE(lost.contacts);
  EXPECT_TRUE(lost.raw_pad);
  EXPECT_TRUE(t.take_lost().empty());

  t.contact(path_e::control);
  t.contact(path_e::fallback);
  t.raw_pad(path_e::fallback);
  t.pad_touch(2, path_e::fallback);
  EXPECT_TRUE(t.take_lost().empty());
}

// 兩次斷線：QUIC 期間按下、第一次重連時留著；控制連線又斷、放開丟在裡面 → 第二次重連要放開
TEST(HeldInputs, ReproKeptThenLostInSecondOutage) {
  hi::tracker_t t;
  t.key(k_w, true, path_e::fallback);
  t.button(3, true, path_e::fallback);
  EXPECT_TRUE(t.take_lost().empty());
  EXPECT_EQ(held_keys(t), (std::vector<std::uint32_t> {k_w}));
  const auto lost = t.take_lost();
  EXPECT_EQ(lost.keys, (std::vector<std::uint32_t> {k_w}));
  EXPECT_EQ(lost.buttons, (std::vector<int> {3}));
  EXPECT_TRUE(held_keys(t).empty());
  EXPECT_TRUE(t.take_lost().empty());
}

// 同上：手把狀態、觸控板、觸控／筆、直通的實體手把各自都要
TEST(HeldInputs, SecondOutagePadsAndTouches) {
  hi::tracker_t t;
  t.pad(1, true, path_e::fallback);
  t.pad_touch(2, path_e::fallback);
  t.contact(path_e::fallback);
  t.raw_pad(path_e::fallback);
  EXPECT_TRUE(t.take_lost().empty());
  const auto lost = t.take_lost();
  EXPECT_EQ(lost.pads, (std::vector<int> {1}));
  EXPECT_EQ(lost.pad_touches, (std::vector<int> {2}));
  EXPECT_TRUE(lost.contacts);
  EXPECT_TRUE(lost.raw_pad);
  EXPECT_TRUE(t.take_lost().empty());
}

// 第二次斷線期間又經 QUIC 更新過（還按著）：照樣留著
TEST(HeldInputs, SecondOutageRefreshedThroughFallbackIsKept) {
  hi::tracker_t t;
  t.key(k_w, true, path_e::fallback);
  t.pad(0, true, path_e::fallback);
  EXPECT_TRUE(t.take_lost().empty());
  t.key_again(k_w, path_e::fallback);
  t.pad(0, true, path_e::fallback);
  EXPECT_TRUE(t.take_lost().empty());
  EXPECT_EQ(held_keys(t), (std::vector<std::uint32_t> {k_w}));
}
