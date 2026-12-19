/**
 * @file tests/unit/test_flat_mv_session_policy.cpp
 * @brief §FLAT-MV-SESSION：平面主機向量每一場重新判斷裝置、裝置健康的遲滯、匯入重試間隔、pipe= 欄位（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/flat_mv_session_policy.h>
#include <src/vk_device_pick.h>

using namespace flat_mv_session;

namespace {
  plan_in_t in(int live, bool have, int cur, int want, repair_e repair = repair_e::none) {
    plan_in_t p;
    p.live_engines = live;
    p.have_device = have;
    p.cur_index = cur;
    p.want_index = want;
    p.repair = repair;
    return p;
  }

  end_stats_t ended(std::uint32_t submits, std::uint32_t hard, std::uint32_t tail, std::uint32_t import_fail = 0, bool lost = false) {
    end_stats_t s;
    s.submits_ok = submits;
    s.hard_fail = hard;
    s.hard_tail = tail;
    s.import_fail = import_fail;
    s.lost = lost;
    return s;
  }

  import_key_t key(std::uint32_t fourcc, std::uint64_t modifier, int w = 1920, int h = 1080) {
    import_key_t k;
    k.fourcc = fourcc;
    k.modifier = modifier;
    k.width = w;
    k.height = h;
    return k;
  }

  // 2026-12-19 那台主機 log 裡的兩種緩衝區
  constexpr std::uint32_t AR24 = 0x34325241;  // 虛擬螢幕（PipeWire）
  constexpr std::uint32_t AB30 = 0x30334241;  // KMS 掃瞄輸出
  constexpr std::uint64_t MOD_VDISP = 0x300000000e08014ull;
  constexpr std::uint64_t MOD_KMS = 0x300000000606014ull;
}  // namespace

// ---- 這一場開始時裝置要不要動 ----

TEST(FlatMvSessionPlan, SameCardKeeps) {
  EXPECT_EQ(plan(in(0, true, 0, 0)), act_e::keep);
  EXPECT_EQ(plan(in(0, true, 1, 1)), act_e::keep);
}

// §FLAT-MV-HINT-SESSION：同一場中途重建編碼器時，拿這一場自己的節點選卡；另一個 client 的探測只改得到行程共用的值
TEST(FlatMvSessionPlan, AnotherClientsProbeDoesNotMoveARunningSession) {
  using namespace vk_device_pick;
  const std::uint64_t card1 = node_key(226, 1);
  const std::uint64_t card2 = node_key(226, 2);
  const cand_t cands[2] = {{3, card2, node_key(226, 129)}, {3, card1, node_key(226, 128)}};

  // 場次：擷取與編碼都在 card1，運算裝置開在候選 1
  const auto session = pick(cands, 2, card1, card1);
  ASSERT_EQ(session.index, 1);
  EXPECT_EQ(session.why, why_e::capture_node);

  // 進行中另一個 client 探測，擷取沒有節點、編碼在 card2。照那組值選會搬卡（2.1.53 以前的行為）
  const auto probe = pick(cands, 2, k_no_node, card2);
  EXPECT_EQ(plan(in(0, true, session.index, probe.index)), act_e::move);

  // 這一場重建編碼器，用自己的節點再選一次：不動
  EXPECT_EQ(plan(in(0, true, session.index, pick(cands, 2, card1, card1).index)), act_e::keep);
}

// 回報的情境：先跑虛擬螢幕（裝置在編碼器那張，候選 0），之後 KMS 擷取（提示指到螢幕那張，候選 1）——每一場都要能搬
TEST(FlatMvSessionPlan, EverySessionFollowsItsCaptureSource) {
  EXPECT_EQ(plan(in(0, true, 0, 1)), act_e::move);  // 虛擬螢幕 → KMS
  EXPECT_EQ(plan(in(0, true, 1, 0)), act_e::move);  // KMS → 虛擬螢幕：搬回來
  EXPECT_EQ(plan(in(0, true, 0, 0)), act_e::keep);  // 同一種來源連開：不動（開一次裝置約 1 秒）
}

TEST(FlatMvSessionPlan, NeverTouchesTheDeviceWhileAnotherEngineUsesIt) {
  EXPECT_EQ(plan(in(1, true, 0, 1)), act_e::busy);
  EXPECT_EQ(plan(in(2, true, 0, 0, repair_e::device)), act_e::busy);
  EXPECT_EQ(plan(in(1, true, 0, 0, repair_e::instance)), act_e::busy);
  EXPECT_EQ(plan(in(1, true, 0, 0)), act_e::keep);
  EXPECT_EQ(plan(in(1, true, 0, 0, repair_e::wait)), act_e::keep);
}

TEST(FlatMvSessionPlan, NoCandidateDoesNotMove) {
  EXPECT_EQ(plan(in(0, true, 0, -1)), act_e::keep);
}

TEST(FlatMvSessionPlan, OpensWhenThereIsNoDevice) {
  EXPECT_EQ(plan(in(0, false, -1, 0)), act_e::open);
  EXPECT_EQ(plan(in(0, false, -1, 1, repair_e::wait)), act_e::open);
}

TEST(FlatMvSessionPlan, RepairComesBeforeMove) {
  EXPECT_EQ(plan(in(0, true, 0, 1, repair_e::device)), act_e::repair_device);
  EXPECT_EQ(plan(in(0, true, 0, 0, repair_e::instance)), act_e::repair_instance);
  EXPECT_EQ(plan(in(0, true, 0, 0, repair_e::wait)), act_e::keep);
  EXPECT_EQ(plan(in(0, true, 0, 1, repair_e::wait)), act_e::move);  // 等冷卻時照樣可以搬卡
}

// ---- 一場的結算 ----

TEST(FlatMvSessionJudge, Verdicts) {
  EXPECT_EQ(judge(ended(0, 0, 0)), verdict_e::idle);
  EXPECT_EQ(judge(ended(300, 0, 0)), verdict_e::ok);
  EXPECT_EQ(judge(ended(300, 2, 0)), verdict_e::ok);  // 中途失敗過但後來又算成
  EXPECT_EQ(judge(ended(0, 0, 0, 12)), verdict_e::import_only);
  EXPECT_EQ(judge(ended(0, 5, 5, 12)), verdict_e::bad);
  EXPECT_EQ(judge(ended(300, 4, 4)), verdict_e::bad);  // 算到一半之後一路失敗到結束
  EXPECT_EQ(judge(ended(300, 0, 0, 0, true)), verdict_e::lost);
  // 有幀進來、沒有任何失敗紀錄、也沒有一張有畫面來源：要有自己的名字（結束那一行靠它看出走了哪條路）
  end_stats_t s;
  s.observed = 87;
  s.no_source = 87;
  EXPECT_EQ(judge(s), verdict_e::no_source);
  s.import_fail = 3;
  EXPECT_EQ(judge(s), verdict_e::import_only);
  // 有幀進來、一張都沒算成、也沒有任何一種紀錄（每一張都等不到 fence）：不可印成 idle（idle＝沒有幀進來）
  end_stats_t stalled;
  stalled.observed = 120;
  EXPECT_EQ(judge(stalled), verdict_e::no_result);
}

// 引擎 init 失敗（engine_for 把它的結算交給 health）：一場算一次裝置自身失敗，累積到門檻就修，不會每場都只印 init failed
TEST(FlatMvSessionHealth, InitFailuresAccumulateLikeAnyDeviceFailure) {
  health_t h;
  end_stats_t init_failed;  // observed=0：init 就失敗，一張都沒進來
  init_failed.hard_fail = 1;
  init_failed.hard_tail = 1;
  EXPECT_EQ(judge(init_failed), verdict_e::bad);
  h.on_end(init_failed);
  h.on_end(init_failed);
  EXPECT_EQ(h.next_repair(0), repair_e::none);
  h.on_end(init_failed);
  EXPECT_EQ(h.next_repair(0), repair_e::device);
  end_stats_t lost = init_failed;
  lost.lost = true;
  health_t h2;
  h2.on_end(lost);
  EXPECT_EQ(h2.next_repair(0), repair_e::device);  // init 回裝置遺失：下一場就重建
}

// 沒有畫面來源不是裝置的問題：不修
TEST(FlatMvSessionHealth, NoSourceNeverRepairs) {
  health_t h;
  end_stats_t s;
  s.observed = 600;
  s.no_source = 600;
  for (int i = 0; i < 10; ++i) {
    h.on_end(s);
  }
  EXPECT_EQ(h.next_repair(0), repair_e::none);
}

// 重建 instance 失敗之後沒有裝置清單：之後的場次要再試（不可卡到重啟），但有間隔
TEST(FlatMvSessionPlan, InstanceRetryIsRateLimited) {
  EXPECT_EQ(plan(in(0, false, -1, -1)), act_e::open);  // 沒有候選也要走 open，讓呼叫端有機會重開 instance
  EXPECT_TRUE(instance_retry_due(false, 0, 0));
  EXPECT_FALSE(instance_retry_due(true, 1000, 0));
  EXPECT_FALSE(instance_retry_due(true, k_instance_retry_ms - 1, 0));
  EXPECT_TRUE(instance_retry_due(true, k_instance_retry_ms, 0));
}

// ---- 裝置健康 ----

TEST(FlatMvSessionHealth, HealthySessionsNeverRepair) {
  health_t h;
  for (int i = 0; i < 20; ++i) {
    h.on_end(ended(300, 0, 0));
    EXPECT_EQ(h.next_repair(i * 1000), repair_e::none);
  }
}

// 匯入不了外來的 dmabuf（格式不合、另一張卡的緩衝區）不代表裝置壞了：不可因此每一場都花 1 秒重建
TEST(FlatMvSessionHealth, ImportOnlyFailuresNeverRepair) {
  health_t h;
  for (int i = 0; i < 50; ++i) {
    h.on_end(ended(0, 0, 0, 600));
  }
  EXPECT_FALSE(h.sick());
  EXPECT_EQ(h.next_repair(0), repair_e::none);
}

// 回報的情境：回到虛擬螢幕那一場，黑畫面的上傳路徑也沒有向量（裝置自己的資源建不起來）→ 下一場開始前重建
TEST(FlatMvSessionHealth, DeviceFailuresRepairAtTheNextSession) {
  health_t h;
  h.on_end(ended(0, 8, 8, 3));
  EXPECT_TRUE(h.sick());
  EXPECT_EQ(h.next_repair(1000), repair_e::device);
}

// 編碼器每秒重建的場次一場只有一兩張：跨場次累加到門檻才修；不到門檻不動
TEST(FlatMvSessionHealth, ShortSessionsAccumulateToTheThreshold) {
  health_t h;
  h.on_end(ended(0, 1, 1));
  EXPECT_EQ(h.next_repair(0), repair_e::none);
  h.on_end(ended(0, 1, 1));
  EXPECT_EQ(h.next_repair(0), repair_e::none);
  h.on_end(ended(0, 1, 1));
  EXPECT_EQ(h.hard_streak, k_hard_streak_to_repair);
  EXPECT_EQ(h.next_repair(0), repair_e::device);
}

TEST(FlatMvSessionHealth, AnySuccessfulFrameClearsTheStreak) {
  health_t h;
  h.on_end(ended(0, 2, 2));
  h.on_end(ended(100, 0, 0));
  EXPECT_EQ(h.hard_streak, 0u);
  h.on_end(ended(0, 2, 2));
  EXPECT_EQ(h.next_repair(0), repair_e::none);  // 2 < 門檻；之前的 2 次已經被成功的那一場清掉
}

TEST(FlatMvSessionHealth, IdleSessionChangesNothing) {
  health_t h;
  h.on_end(ended(0, 2, 2));
  h.on_end(ended(0, 0, 0));
  EXPECT_EQ(h.hard_streak, 2u);
}

TEST(FlatMvSessionHealth, DeviceLostRepairsImmediately) {
  health_t h;
  h.on_end(ended(500, 0, 0, 0, true));
  EXPECT_EQ(h.next_repair(0), repair_e::device);
}

// 階梯：device → instance → 等 60 秒 → 再一輪。不會每一場都重建
TEST(FlatMvSessionHealth, LadderEscalatesThenWaits) {
  health_t h;
  std::int64_t t = 100000;
  h.on_end(ended(0, 9, 9));
  ASSERT_EQ(h.next_repair(t), repair_e::device);
  h.on_repair(repair_e::device, t);
  EXPECT_EQ(h.next_repair(t), repair_e::none);  // 剛修完：先讓這一場跑跑看

  h.on_end(ended(0, 9, 9));  // 重建 device 之後還是不行
  t += 2000;
  ASSERT_EQ(h.next_repair(t), repair_e::instance);
  h.on_repair(repair_e::instance, t);

  h.on_end(ended(0, 9, 9));  // 連 instance 都重建了還是不行
  EXPECT_EQ(h.next_repair(t + 1000), repair_e::wait);
  EXPECT_EQ(h.next_repair(t + k_repair_retry_ms - 1), repair_e::wait);
  ASSERT_EQ(h.next_repair(t + k_repair_retry_ms), repair_e::device);
  h.on_repair(repair_e::device, t + k_repair_retry_ms);
  EXPECT_EQ(h.level, 1);
}

TEST(FlatMvSessionHealth, CleanSessionResetsTheLadder) {
  health_t h;
  h.on_end(ended(0, 9, 9));
  h.on_repair(repair_e::device, 0);
  h.on_end(ended(300, 0, 0));  // 修好了
  EXPECT_EQ(h.level, 0);
  h.on_end(ended(0, 9, 9));  // 很久以後又壞：從 device 那一級重新開始，不直接跳 instance
  EXPECT_EQ(h.next_repair(5000), repair_e::device);
}

TEST(FlatMvSessionHealth, OnRepairIgnoresNonRepairs) {
  health_t h;
  h.on_end(ended(0, 9, 9));
  h.on_repair(repair_e::none, 0);
  h.on_repair(repair_e::wait, 0);
  EXPECT_TRUE(h.sick());
  EXPECT_EQ(h.level, 0);
}

// 修復＋搬卡合在一起：回報的那一連串事件
TEST(FlatMvSessionHealth, ReportedSequenceEndToEnd) {
  health_t h;
  // 1. 虛擬螢幕場次正常（裝置在候選 0）
  h.on_end(ended(671, 0, 0));
  // 2. 虛擬螢幕逾時 → KMS：提示指到候選 1，沒有引擎在用 → 搬
  EXPECT_EQ(plan(in(0, true, 0, 1, h.next_repair(0))), act_e::move);
  // 3. KMS 場次（假設搬過去之後匯入仍失敗、沒有 CPU 像素）：只有匯入失敗，不修裝置
  h.on_end(ended(0, 0, 0, 12));
  EXPECT_EQ(h.next_repair(0), repair_e::none);
  // 4. 回到虛擬螢幕：提示指回候選 0 → 搬回來
  EXPECT_EQ(plan(in(0, true, 1, 0, h.next_repair(0))), act_e::move);
  // 5. 假設這個裝置連自己的影像都建不起來 → 下一場開始前重建，而不是等重啟 server
  h.on_end(ended(0, 700, 700, 11));
  EXPECT_EQ(plan(in(0, true, 0, 0, h.next_repair(0))), act_e::repair_device);
}

// ---- 匯入重試間隔 ----

TEST(FlatMvSessionImport, SkipTable) {
  EXPECT_EQ(import_skip_frames(0), 0u);
  EXPECT_EQ(import_skip_frames(1), 0u);
  EXPECT_EQ(import_skip_frames(2), 1u);
  EXPECT_EQ(import_skip_frames(3), 3u);
  EXPECT_EQ(import_skip_frames(4), 7u);
  EXPECT_EQ(import_skip_frames(9), 255u);
  EXPECT_EQ(import_skip_frames(10), k_import_skip_cap);
  EXPECT_EQ(import_skip_frames(60000), k_import_skip_cap);
}

TEST(FlatMvSessionImport, SuccessNeverSkips) {
  import_retry_t r;
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(r.should_try(key(AR24, MOD_VDISP)));
    r.on_result(true);
  }
  EXPECT_EQ(r.skipped, 0u);
}

// 出事那一場 665 張每一張都整套重試；現在同一種緩衝區越隔越久才試
TEST(FlatMvSessionImport, FailingFormatIsRetriedLessAndLess) {
  import_retry_t r;
  int tries = 0;
  for (int frame = 0; frame < 665; ++frame) {
    if (r.should_try(key(AR24, MOD_VDISP))) {
      ++tries;
      r.on_result(false);
    }
  }
  EXPECT_EQ(tries, 10);  // 第 0、1、3、7、15、31、63、127、255、511 張
  EXPECT_EQ(r.skipped, 655u);
}

// 第一次失敗後下一張馬上再試（portal 的幀第二張才帶 CPU 複本，不能因為跳過而少一次機會）
TEST(FlatMvSessionImport, SecondFrameAlwaysTries) {
  import_retry_t r;
  ASSERT_TRUE(r.should_try(key(AR24, MOD_VDISP)));
  r.on_result(false);
  EXPECT_TRUE(r.should_try(key(AR24, MOD_VDISP)));
}

TEST(FlatMvSessionImport, DifferentBufferKindTriesImmediately) {
  import_retry_t r;
  for (int i = 0; i < 6; ++i) {
    if (r.should_try(key(AB30, MOD_KMS))) {
      r.on_result(false);
    }
  }
  EXPECT_GT(r.skip_left, 0u);
  EXPECT_TRUE(r.should_try(key(AR24, MOD_VDISP)));  // 換了格式／modifier
  r.on_result(false);
  EXPECT_TRUE(r.should_try(key(AR24, MOD_VDISP, 2560, 1440)));  // 換了尺寸
}

TEST(FlatMvSessionImport, SuccessAfterFailuresResetsTheBackoff) {
  import_retry_t r;
  for (int i = 0; i < 40; ++i) {
    if (r.should_try(key(AR24, MOD_VDISP))) {
      r.on_result(false);
    }
  }
  while (!r.should_try(key(AR24, MOD_VDISP))) {
  }
  r.on_result(true);
  EXPECT_EQ(r.fails, 0u);
  EXPECT_TRUE(r.should_try(key(AR24, MOD_VDISP)));
  r.on_result(false);
  EXPECT_TRUE(r.should_try(key(AR24, MOD_VDISP)));  // 又從頭：第一次失敗不跳
}

// 新的一場（新的引擎）是新的 import_retry_t：上一場的失敗不帶過來
TEST(FlatMvSessionImport, NewSessionStartsFresh) {
  import_retry_t last_session;
  for (int i = 0; i < 300; ++i) {
    if (last_session.should_try(key(AR24, MOD_VDISP))) {
      last_session.on_result(false);
    }
  }
  import_retry_t this_session;
  EXPECT_TRUE(this_session.should_try(key(AR24, MOD_VDISP)));
}

// ---- pipe= 欄位 ----

TEST(FlatMvSessionPipe, NamesFollowWhereTheVectorsWereTaken) {
  EXPECT_STREQ(pipe_name(0, 0), "none");
  EXPECT_STREQ(pipe_name(0, 300), "after-encode");  // FFmpeg 編碼（[VIPLE-FRUC-SRV-TX] overlapped=0）
  EXPECT_STREQ(pipe_name(300, 0), "overlap");  // 原生 NVENC：硬體編碼進行中先取
  EXPECT_STREQ(pipe_name(299, 1), "mixed");
}

TEST(FlatMvSessionNames, AreDistinctForLogs) {
  EXPECT_STREQ(act_name(act_e::keep), "keep");
  EXPECT_STREQ(act_name(act_e::busy), "busy");
  EXPECT_STREQ(act_name(act_e::open), "open");
  EXPECT_STREQ(act_name(act_e::move), "move");
  EXPECT_STREQ(act_name(act_e::repair_device), "repair-device");
  EXPECT_STREQ(act_name(act_e::repair_instance), "repair-instance");
  EXPECT_STREQ(repair_name(repair_e::wait), "wait");
  EXPECT_STREQ(verdict_name(verdict_e::import_only), "import-only");
  EXPECT_STREQ(verdict_name(verdict_e::no_source), "no-source");
  EXPECT_STREQ(verdict_name(verdict_e::no_result), "no-result");
  EXPECT_STREQ(verdict_name(verdict_e::idle), "idle");
  EXPECT_STREQ(verdict_name(verdict_e::bad), "device-failing");
  EXPECT_STREQ(verdict_name(verdict_e::lost), "device-lost");
}
