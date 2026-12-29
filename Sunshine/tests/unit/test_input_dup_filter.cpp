/**
 * @file tests/unit/test_input_dup_filter.cpp
 * @brief §Q-DUP-INPUT：輸入先到先用只執行一次、缺號短暫等待、狀態不被舊資料蓋掉。
 *
 * 重複、亂序、缺號逾時、seq 繞回、很舊的重放、偽造（只檢查不記錄）。
 */
#include "../tests_common.h"

#include <src/input_dup_filter.h>

#include <algorithm>

namespace idf = input_dup;

namespace {
  using kind_e = idf::kind_e;
  using via_e = idf::via_e;
  using decision_e = idf::decision_e;

  constexpr std::uint64_t k_t0 = 1'000'000;

  /// 依 admit 的 release 清單模擬執行：把被放行的 seq 依序記下來，
  /// 看起來就像 stream.cpp 的 handler（payload 由呼叫端保管、這裡只記 seq）
  struct rig_t {
    idf::filter_t f;
    std::vector<std::uint32_t> executed;

    idf::outcome_t take(std::uint32_t seq, kind_e kind, via_e via, std::uint64_t now = k_t0, bool is_release = false) {
      auto out = f.admit(seq, kind, via, now, is_release ? idf::late_e::execute : idf::late_e::drop);
      for (auto s : out.release) {
        executed.push_back(s);
      }
      const bool in_release = std::find(out.release.begin(), out.release.end(), seq) != out.release.end();
      if (out.decision == decision_e::execute && kind != kind_e::ordered && !in_release) {
        executed.push_back(seq);  // state（緩衝空時）／other 立即執行，不在 release 清單裡
      }
      return out;
    }

    void tick(std::uint64_t now) {
      for (auto s : f.poll(now)) {
        executed.push_back(s);
      }
    }
  };
}  // namespace

// ── 重複：同一個 seq 第二份（另一條路）到達，不可再執行 ─────────────────────

TEST(InputDupFilter, DuplicateSecondCopyIsDropped) {
  rig_t r;
  auto o1 = r.take(10, kind_e::ordered, via_e::enet);
  EXPECT_EQ(o1.decision, decision_e::execute);
  auto o2 = r.take(10, kind_e::ordered, via_e::quic);
  EXPECT_EQ(o2.decision, decision_e::drop_duplicate);
  EXPECT_TRUE(o2.release.empty());
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10}));
  EXPECT_EQ(r.f.counters().enet_first, 1u);
  EXPECT_EQ(r.f.counters().quic_first, 0u);  // 副本不算「先到」
  EXPECT_EQ(r.f.counters().dup_drop, 1u);
}

TEST(InputDupFilter, QuicFirstWinsOverEnetSecondCopy) {
  rig_t r;
  EXPECT_EQ(r.take(7, kind_e::ordered, via_e::quic).decision, decision_e::execute);
  EXPECT_EQ(r.take(7, kind_e::ordered, via_e::enet).decision, decision_e::drop_duplicate);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {7}));
  EXPECT_EQ(r.f.counters().quic_first, 1u);
  EXPECT_EQ(r.f.counters().dup_drop, 1u);
}

// §CTRL-REPLAY 先擋下來的副本（連解密都沒做）：note_seen_drop 補計數、狀態不變
TEST(InputDupFilter, ReplayWindowPreDroppedCopyIsCountedWithoutStateChange) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet);
  r.f.note_seen_drop(10);
  r.f.note_seen_drop(10);
  r.f.note_seen_drop(9);   // 沒收過的 seq：補計數不可憑空造記錄
  r.f.note_seen_drop(999);  // 比最大的還新：不計
  EXPECT_EQ(r.f.counters().dup_drop, 2u);
  EXPECT_FALSE(r.f.has_buffered());
  EXPECT_EQ(r.take(11, kind_e::ordered, via_e::quic).decision, decision_e::execute);
}

// ── 偽造：只有 check（already_seen）不記錄，真封包之後仍可收 ──────────────────

TEST(InputDupFilter, ForgedCheckDoesNotConsumeSeq) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet);
  // 偽造封包：seq 看起來是新的，但 GCM 驗證不過 → 呼叫端只呼叫 already_seen，不呼叫 admit
  EXPECT_FALSE(r.f.already_seen(11));
  EXPECT_FALSE(r.f.already_seen(11));
  // 真的 seq=11 之後到達，照常執行（沒有被偽造的那次擠掉）
  EXPECT_EQ(r.take(11, kind_e::ordered, via_e::quic).decision, decision_e::execute);
  EXPECT_TRUE(r.f.already_seen(11));
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11}));
}

// ── 缺號是別人（非輸入訊息共用同一 seq）：不等的情況 ────────────────────────

TEST(InputDupFilter, GapFromOtherMessagesDoesNotHoldInput) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet);
  r.take(11, kind_e::other, via_e::enet);  // ping／loss stats 走 ENet-only，佔掉一個 seq
  auto o = r.take(12, kind_e::ordered, via_e::quic);
  EXPECT_EQ(o.decision, decision_e::execute) << "共用 seq 的缺號有 other 補上時不可等";
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11, 12})) << "other(11) 照舊立即執行，只是不等它";
}

TEST(InputDupFilter, NoGapExecutesImmediately) {
  rig_t r;
  for (std::uint32_t s = 100; s < 200; ++s) {
    EXPECT_EQ(r.take(s, kind_e::ordered, via_e::enet).decision, decision_e::execute) << s;
  }
  EXPECT_FALSE(r.f.has_buffered());
}

// ── 亂序：按下／放開不可倒過來 ──────────────────────────────────────────────

TEST(InputDupFilter, OutOfOrderKeyUpWaitsForKeyDown) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet);  // 前一則
  auto o = r.take(12, kind_e::ordered, via_e::quic);  // key-up 先到（QUIC 快路）
  EXPECT_EQ(o.decision, decision_e::buffered);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10}));
  // key-down 從 ENet 補到：兩個依序放出，key-down 在 key-up 前面
  auto o2 = r.take(11, kind_e::ordered, via_e::enet);
  EXPECT_EQ(o2.decision, decision_e::execute);
  EXPECT_EQ(o2.release, (std::vector<std::uint32_t> {11, 12}));
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11, 12}));
}

TEST(InputDupFilter, BufferedDuplicateIsSingleExecution) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet);
  EXPECT_EQ(r.take(12, kind_e::ordered, via_e::quic).decision, decision_e::buffered);
  // 緩衝中的同一則，第二份（ENet）到達：已認證收過，不重複排
  EXPECT_EQ(r.take(12, kind_e::ordered, via_e::enet).decision, decision_e::drop_duplicate);
  r.take(11, kind_e::ordered, via_e::enet);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11, 12}));
}

// ── 缺號逾時：等滿上限就放行，之後才到的缺號不可倒著執行 ─────────────────────

TEST(InputDupFilter, MissingSeqTimesOutAndLateArrivalIsStale) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet, k_t0);
  EXPECT_EQ(r.take(12, kind_e::ordered, via_e::quic, k_t0).decision, decision_e::buffered);
  r.tick(k_t0 + idf::filter_t::k_hold_us - 1);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10})) << "還沒等滿不可放行";
  r.tick(k_t0 + idf::filter_t::k_hold_us);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 12})) << "等滿上限跳過缺號放行";
  EXPECT_EQ(r.f.counters().timeout_release, 1u);
  // 缺號的 seq=11 是按下（非放開）之後才到（ENet 重傳）：在後面的封包之後
  // 執行會倒過來，當過舊丟掉（按下晚到不可補執行，見放開晚到的對照測試）
  auto late = r.take(11, kind_e::ordered, via_e::enet, k_t0 + idf::filter_t::k_hold_us + 1, false);
  EXPECT_EQ(late.decision, decision_e::drop_stale);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 12}));
  EXPECT_EQ(r.f.counters().stale_drop, 1u);
}

// 逾時跳過之後才到的放開仍要執行（防按鍵卡住）；同一個鍵之後更新的按下
// 已經執行過也一樣執行放開。放開的第二份副本仍是 duplicate 丟掉
TEST(InputDupFilter, LateReleaseAfterTimeoutStillExecutes) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet, k_t0);
  r.take(11, kind_e::ordered, via_e::enet, k_t0);  // 第一次按下已執行
  // 12（放開）缺號未到，13（同一個鍵的下一次按下）先在緩衝裡等
  EXPECT_EQ(r.take(13, kind_e::ordered, via_e::quic, k_t0).decision, decision_e::buffered);
  r.tick(k_t0 + idf::filter_t::k_hold_us);  // 等滿 300 ms 跳過 12，先執行 13
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11, 13}));
  // 12 的放開這時才到（is_release）：照執行，不因 13 已經按下去而丟掉
  auto late = r.take(12, kind_e::ordered, via_e::enet, k_t0 + idf::filter_t::k_hold_us + 1, true);
  EXPECT_EQ(late.decision, decision_e::execute);
  EXPECT_EQ(late.release, (std::vector<std::uint32_t> {12}));
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11, 13, 12}));
  EXPECT_EQ(r.f.counters().stale_drop, 0u);
  // 同一則放開的第二份（另一條路）是副本，不可再執行一次
  EXPECT_EQ(r.take(12, kind_e::ordered, via_e::quic, k_t0 + idf::filter_t::k_hold_us + 2, true).decision,
            decision_e::drop_duplicate);
  EXPECT_EQ(r.executed.size(), 4u);
}

// 非輸入訊息先到不造成等待：other 立即執行，後到的有序輸入直接放行
TEST(InputDupFilter, NonInputArrivingFirstDoesNotHoldInput) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet, k_t0);
  auto o = r.take(12, kind_e::other, via_e::quic, k_t0);  // ping／loss stats 先一步到
  EXPECT_EQ(o.decision, decision_e::execute);
  EXPECT_FALSE(r.f.has_buffered()) << "other 先到不可讓後面的輸入開始等";
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 12}));
  auto o2 = r.take(11, kind_e::ordered, via_e::enet, k_t0);  // 缺號補上直接放行，不用等逾時
  EXPECT_EQ(o2.decision, decision_e::execute);
  EXPECT_EQ(o2.release, (std::vector<std::uint32_t> {11}));
  EXPECT_FALSE(r.f.has_buffered());
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 12, 11}));
}

TEST(InputDupFilter, TimeoutOnlyReleasesWhenGapExpirable) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet, k_t0);
  r.take(13, kind_e::ordered, via_e::quic, k_t0 + 1000);
  r.take(12, kind_e::ordered, via_e::quic, k_t0 + 2000);  // 兩個都在等 11
  // 13 等滿時 11 還是缺的：跳過 11 後 12、13 連續見到，一起依序放行
  r.tick(k_t0 + 1000 + idf::filter_t::k_hold_us);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 12, 13}));
}

TEST(InputDupFilter, BufferBoundForcesRelease) {
  EXPECT_EQ(idf::filter_t::k_max_buffered, 256u) << "緩衝上限 256 則";
  EXPECT_EQ(idf::filter_t::k_hold_us, 300000u) << "缺號等待上限 300 ms";
  rig_t r;
  r.take(1, kind_e::ordered, via_e::enet, k_t0);
  // seq=2 永遠缺著，後面一整排都在等：緩衝到上限就強制跳過缺號放行
  for (std::uint32_t s = 3; s < 3 + idf::filter_t::k_max_buffered + 40; ++s) {
    r.take(s, kind_e::ordered, via_e::quic, k_t0);
    EXPECT_LE(r.f.buffered_count(), idf::filter_t::k_max_buffered) << s;
  }
  EXPECT_GT(r.f.counters().timeout_release, 0u);
  EXPECT_FALSE(r.executed.empty());
}

// ── 狀態型：新狀態先到，舊狀態後到不可蓋掉 ─────────────────────────────────

TEST(InputDupFilter, StaleStateDoesNotOverwriteNewer) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet);
  // 絕對座標／手把狀態不等缺號：seq=12 先到就先用
  EXPECT_EQ(r.take(12, kind_e::state, via_e::quic).decision, decision_e::execute);
  // seq=11 的舊狀態後到（另一條路慢）：丟掉，不可蓋回舊位置
  EXPECT_EQ(r.take(11, kind_e::state, via_e::enet).decision, decision_e::drop_stale);
  EXPECT_EQ(r.take(13, kind_e::state, via_e::enet).decision, decision_e::execute);
  EXPECT_EQ(r.f.counters().stale_drop, 1u);
}

// 緩衝裡有點擊等待時，後面的絕對座標／累計位移不可先執行，照 seq 排隊
TEST(InputDupFilter, StateQueuedBehindBufferedClick) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet, k_t0);
  // 12（點擊：按下）缺 11 在緩衝裡等；13（絕對座標）、14（累計位移）跟著進緩衝
  EXPECT_EQ(r.take(12, kind_e::ordered, via_e::quic, k_t0).decision, decision_e::buffered);
  EXPECT_EQ(r.take(13, kind_e::state, via_e::quic, k_t0).decision, decision_e::buffered);
  EXPECT_EQ(r.take(14, kind_e::state, via_e::quic, k_t0).decision, decision_e::buffered);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10})) << "座標不可在點擊之前先執行";
  // 11 補上：11、12、13、14 依 seq 順序一次放出
  auto o = r.take(11, kind_e::ordered, via_e::enet, k_t0);
  EXPECT_EQ(o.decision, decision_e::execute);
  EXPECT_EQ(o.release, (std::vector<std::uint32_t> {11, 12, 13, 14}));
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11, 12, 13, 14}));
  EXPECT_FALSE(r.f.has_buffered());
}

// 多手把狀態當有序：按一下只有按下＋放開兩則，第一則晚到要在第二則之前執行；
// 逾時跳過之後才到的第一則依有序規則丟掉（不會補一次按鍵）
TEST(InputDupFilter, MultiControllerTapWaitsForFirstPacket) {
  rig_t r;
  r.take(10, kind_e::ordered, via_e::enet, k_t0);
  EXPECT_EQ(r.take(12, kind_e::ordered, via_e::quic, k_t0).decision, decision_e::buffered);
  auto o = r.take(11, kind_e::ordered, via_e::enet, k_t0);
  EXPECT_EQ(o.release, (std::vector<std::uint32_t> {11, 12}));
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {10, 11, 12}));

  rig_t late;
  late.take(10, kind_e::ordered, via_e::enet, k_t0);
  late.take(12, kind_e::ordered, via_e::quic, k_t0);
  late.tick(k_t0 + idf::filter_t::k_hold_us);  // 跳過 11 放行 12
  EXPECT_EQ(late.take(11, kind_e::ordered, via_e::enet, k_t0 + idf::filter_t::k_hold_us + 1, false).decision,
            decision_e::drop_stale);
  EXPECT_EQ(late.executed, (std::vector<std::uint32_t> {10, 12}));
}

TEST(InputDupFilter, StateDuplicateIsDropped) {
  rig_t r;
  EXPECT_EQ(r.take(5, kind_e::state, via_e::quic).decision, decision_e::execute);
  EXPECT_EQ(r.take(5, kind_e::state, via_e::enet).decision, decision_e::drop_duplicate);
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {5}));
}

// ── seq 繞回 ────────────────────────────────────────────────────────────────

TEST(InputDupFilter, SequenceWraparound) {
  rig_t r;
  EXPECT_EQ(r.take(0xFFFFFFFEu, kind_e::ordered, via_e::enet).decision, decision_e::execute);
  EXPECT_EQ(r.take(0xFFFFFFFFu, kind_e::ordered, via_e::enet).decision, decision_e::execute);
  EXPECT_EQ(r.take(0u, kind_e::ordered, via_e::quic).decision, decision_e::execute);
  EXPECT_EQ(r.take(1u, kind_e::ordered, via_e::enet).decision, decision_e::execute);
  EXPECT_EQ(r.take(0xFFFFFFFFu, kind_e::ordered, via_e::quic).decision, decision_e::drop_duplicate);
  EXPECT_EQ(r.take(0u, kind_e::ordered, via_e::enet).decision, decision_e::drop_duplicate);
}

TEST(InputDupFilter, ReorderAcrossWraparound) {
  rig_t r;
  r.take(0xFFFFFFFEu, kind_e::ordered, via_e::enet, k_t0);
  // 繞回後的 seq=0 先到（中間少了 0xFFFFFFFF）：先緩衝
  EXPECT_EQ(r.take(0u, kind_e::ordered, via_e::quic, k_t0).decision, decision_e::buffered);
  auto o = r.take(0xFFFFFFFFu, kind_e::ordered, via_e::enet, k_t0);
  EXPECT_EQ(o.decision, decision_e::execute);
  EXPECT_EQ(o.release, (std::vector<std::uint32_t> {0xFFFFFFFFu, 0u}));
  EXPECT_EQ(r.executed, (std::vector<std::uint32_t> {0xFFFFFFFEu, 0xFFFFFFFFu, 0u}));
}

// ── 很舊的重放：比視窗還舊的一律丟掉，視窗邊界正確 ──────────────────────────

TEST(InputDupFilter, VeryOldReplayBeyondWindowIsStale) {
  rig_t r;
  r.take(100000, kind_e::ordered, via_e::enet);
  const std::uint32_t edge = 100000 - idf::filter_t::k_seen_window;  // 剛好出視窗
  EXPECT_EQ(r.take(edge, kind_e::ordered, via_e::quic).decision, decision_e::drop_stale);
  EXPECT_EQ(r.take(edge - 5, kind_e::ordered, via_e::enet).decision, decision_e::drop_stale);
  EXPECT_EQ(r.f.counters().stale_drop, 2u);
  // 視窗裡最舊的一格（還沒收過）：seq 比已執行的 100000 還舊，執行了會倒過來，一樣丟
  EXPECT_EQ(r.take(100001 - idf::filter_t::k_seen_window, kind_e::ordered, via_e::enet).decision, decision_e::drop_stale);
}

// ── 計數器：10 秒彙總取走後歸零，先到的路徑分開計 ───────────────────────────

TEST(InputDupFilter, CountersSplitByViaAndResetOnTake) {
  rig_t r;
  r.take(1, kind_e::ordered, via_e::enet, k_t0);
  r.take(2, kind_e::ordered, via_e::quic, k_t0);
  r.take(3, kind_e::state, via_e::quic, k_t0);
  r.take(3, kind_e::state, via_e::enet, k_t0);  // 副本
  auto c = r.f.take_counters();
  EXPECT_EQ(c.enet_first, 1u);
  EXPECT_EQ(c.quic_first, 2u);
  EXPECT_EQ(c.dup_drop, 1u);
  EXPECT_EQ(r.f.counters().quic_first, 0u) << "take_counters 之後歸零";
  EXPECT_EQ(r.f.counters().enet_first, 0u);
}

// ── 第一則：場次剛開始時不等任何缺號 ────────────────────────────────────────

TEST(InputDupFilter, FirstPacketNeverWaits) {
  rig_t r;
  // seq 不從 0 開始也一樣（開場的 START 等訊息在前面已經佔掉一截 seq）
  EXPECT_EQ(r.take(50, kind_e::ordered, via_e::quic).decision, decision_e::execute);
  EXPECT_EQ(r.take(52, kind_e::ordered, via_e::enet).decision, decision_e::buffered);
}
