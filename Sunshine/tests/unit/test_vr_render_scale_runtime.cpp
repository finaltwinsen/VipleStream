/**
 * @file tests/unit/test_vr_render_scale_runtime.cpp
 * @brief §VR-RSCALE-RT：算圖比例接到我們自己的 runtime 的場次（src/vr/vr_render_scale_runtime.h，與控制器多的兩條規則）。
 *
 * 不 include ../tests_common.h，理由同 test_vr_render_scale_auto.cpp。
 * rig_t 模擬一場：遊戲每張的時間＝max(週期, 較慢那張顯示卡的時間, CPU 時間)，顯示卡時間跟像素數（比例的平方）成正比。
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <src/vr/vr_render_scale_runtime.h>
#include <string>

using namespace vr::rscale;

namespace {
  constexpr int64_t P144 = k_ns_per_s / 144;
  constexpr int64_t MS = k_ns_per_ms;

  /// 一款遊戲的記憶（vr_render_scale.json 的一筆）
  struct memory_t {
    int pct = 100;
    int probe_prev = 0;
    int64_t up_wait_ns = 0;
  };

  struct rig_t {
    double gpu_ms_at_100[2] = {4.0, 4.0};  ///< 兩張卡 100% 時每張各要多久
    double cpu_ms = 3.0;
    int hz = 144;
    int raises = 0, lowers = 0, tights = 0, reverts = 0, not_gpu = 0, no_room = 0;

    /// 跑一場，把決策寫回記憶
    void session(memory_t &m, int base, int seconds = 600) {
      controller_t ctl;
      sampler_t s;
      ctl.reset(m.pct, base, hz, 0);
      ctl.carry_over(m.probe_prev, m.up_wait_ns);
      const int64_t period = k_ns_per_s / hz;
      const double k = ctl.pct() / 100.0;
      const double slow = std::max(gpu_ms_at_100[0], gpu_ms_at_100[1]) * k * k;
      const int eye = gpu_ms_at_100[1] > gpu_ms_at_100[0] ? 1 : 0;
      const int64_t frame = std::max<int64_t>(period, (int64_t) (std::max(slow, cpu_ms) * 1e6));
      const auto wait = (int64_t) (slow * 1e6) * (slow * 1e6 > (double) period ? 2 : 1);
      int64_t now = 1000 * MS, fed = now;
      uint64_t tick = 1;
      for (const int64_t end = now + (int64_t) seconds * k_ns_per_s; now < end; now += frame) {
        const int64_t jitter = (int64_t) (tick % 5) * 300'000;  // 送出時刻本身有一點抖動
        s.on_image(tick++, now + jitter, wait, eye, period);
        if (now - fed >= 100 * MS) {
          fed = now;
          ctl.on_batch(now, s.take());
          if (const auto d = ctl.tick(now)) {
            raises += d->action == action_e::raise_;
            lowers += d->action == action_e::lower;
            tights += d->action == action_e::tight;
            reverts += d->action == action_e::revert;
            not_gpu += d->action == action_e::not_gpu;
            no_room += d->action == action_e::no_room;
          }
        }
      }
      m.pct = ctl.pct();
      m.probe_prev = ctl.pending_probe_prev_pct();
      m.up_wait_ns = ctl.up_wait_ns();
    }
  };
}  // namespace

TEST(VrRenderScaleRuntime, EachPathRemembersItsOwnScale)
{
  EXPECT_EQ(memory_key("488310", path_e::steamvr, 144), "488310");  // 舊的記憶檔照讀
  EXPECT_EQ(memory_key("488310", path_e::runtime_one_gpu, 144), "488310@one-gpu@144hz");
  EXPECT_EQ(memory_key("488310", path_e::runtime_two_gpus, 144), "488310@two-gpus@144hz");
  // 半速與全速各記各的：週期差兩倍，顯示卡的餘裕完全不同
  EXPECT_NE(memory_key("488310", path_e::runtime_two_gpus, 72), memory_key("488310", path_e::runtime_two_gpus, 144));
  EXPECT_EQ(memory_key("488310", path_e::runtime_two_gpus, 0), "488310@two-gpus");
  EXPECT_EQ(memory_key("", path_e::runtime_two_gpus, 144), "");
}

TEST(VrRenderScaleRuntime, EyeSizeFollowsTheScale)
{
  auto s = eye_size(2160, 2160, 100, 2700);
  EXPECT_EQ(s.w, 2160);
  EXPECT_EQ(s.h, 2160);
  s = eye_size(2160, 2160, 80, 2700);
  EXPECT_EQ(s.w, 1728);
  EXPECT_EQ(s.h, 1728);
  s = eye_size(2160, 2160, 125, 2700);
  EXPECT_EQ(s.w, 2700);
  EXPECT_EQ(s.h, 2700);
  s = eye_size(2160, 2160, 200, 2700);  // 上限
  EXPECT_EQ(s.w, 2700);
  s = eye_size(2000, 2200, 110, 2700);  // 兩軸同一個倍率、取偶數
  EXPECT_EQ(s.w, 2200);
  EXPECT_EQ(s.h, 2420);
  s = eye_size(1729, 1731, 100, 2700);  // 100% 一個像素都不動
  EXPECT_EQ(s.w, 1729);
  EXPECT_EQ(s.h, 1731);
  EXPECT_EQ(eye_size(2160, 2160, 0, 2700).w, 2160);  // 沒有協商到比例
  EXPECT_EQ(eye_size(0, 0, 100, 2700).w, 0);
}

TEST(VrRenderScaleRuntime, TheTileFloorRaisesOnlyTheBase)
{
  constexpr auto two = path_e::runtime_two_gpus;
  constexpr auto one = path_e::runtime_one_gpu;
  EXPECT_EQ(base_pct(two, 1440, 72, 100, 2700, true), 150);
  EXPECT_EQ(base_pct(two, 1440, 90, 100, 2700, true), 150);
  EXPECT_EQ(base_pct(two, 2160, 72, 100, 2700, true), 125);  // 受算圖上限
  EXPECT_EQ(base_pct(two, 1440, 120, 100, 2700, true), 100);  // 90 Hz 以上維持原本的比例
  EXPECT_EQ(base_pct(two, 1440, 72, 100, 2700, false), 100);  // 不會分塊就不多算
  EXPECT_EQ(base_pct(one, 1440, 72, 100, 2700, true), 100);
  EXPECT_EQ(base_pct(two, 1440, 72, 80, 2700, true), 80);  // 使用者明確要省顯示卡
  EXPECT_EQ(base_pct(two, 1440, 72, 180, 2700, true), 180);
}

TEST(VrRenderScaleRuntime, TilesGoalOnlyWhereTheScaleIsInTheWay)
{
  constexpr auto two = path_e::runtime_two_gpus;
  constexpr auto one = path_e::runtime_one_gpu;
  const auto on = [](int pct) {
    return pct >= 125;
  };
  const auto g = tiles_goal(two, 1152, 144, 100, 2700, true, on);
  EXPECT_EQ(g.from, 100);
  EXPECT_EQ(g.min, 125);
  EXPECT_EQ(g.goal, 150);
  EXPECT_EQ(g.eye_w, 1152);
  EXPECT_EQ(tiles_goal(one, 1440, 72, 100, 2700, true, on).goal, 150);
  EXPECT_EQ(tiles_goal(two, 2160, 144, 100, 2700, true, on).goal, 125);  // 受算圖上限
  EXPECT_EQ(tiles_goal(two, 2160, 144, 100, 2160, true, on).goal, 0);  // 上限不夠分塊
  EXPECT_EQ(tiles_goal(two, 1440, 72, 100, 2700, true, on).goal, 0);  // 這裡直接拉高
  EXPECT_EQ(tiles_goal(two, 1440, 144, 80, 2700, true, on).goal, 0);  // 使用者要省顯示卡
  EXPECT_EQ(tiles_goal(two, 1440, 144, 180, 2700, true, on).goal, 0);  // 本來就夠
  EXPECT_EQ(tiles_goal(two, 1440, 144, 100, 2700, false, on).goal, 0);  // 固定比例
  EXPECT_EQ(tiles_goal(path_e::steamvr, 1440, 144, 100, 2700, true, on).goal, 0);
  EXPECT_EQ(tiles_goal(two, 1440, 144, 100, 2700, true, [](int) { return false; }).goal, 0);  // 頭盔沒要注視點
}

namespace {
  constexpr tiles_goal_t goal_at(int from, int eye_w, int goal = 150) {
    return {from, 125, goal, eye_w};
  }

  /// 舊版寫的一筆：沒有 from 與 eye_w（讀檔時 from 補成 base，這裡用 0 一起驗預設）
  constexpr saved_t old_record(int pct, int base, int probe_prev = 0, int up_wait_s = 0) {
    return {pct, base, 0, 0, probe_prev, up_wait_s};
  }
}  // namespace

TEST(VrRenderScaleRuntime, OldRecordsKeepWhatWasLearnedBelowTheConfiguredScale)
{
  // 144 Hz 吃緊降到 90%、上限 100%。升級後上限變成 150%：保留 90%
  const auto m = adopt_saved(old_record(90, 100, 80, 120), 150, goal_at(100, 1440));
  EXPECT_EQ(m, (saved_t {90, 150, 100, 1440, 80, 120}));
  // 開關注視點、每眼 1440 與 2160（上限 125%）之間切換也保留
  auto k = adopt_saved(m, 100, {});
  EXPECT_EQ(k.pct, 90);
  k = adopt_saved(k, 125, goal_at(100, 2160, 125));
  EXPECT_EQ(k.pct, 90);
  EXPECT_EQ(k.up_wait_s, 120);
  // 同樣的條件再來一次不變（不會每場都重寫檔案）
  EXPECT_EQ(adopt_saved(k, 125, goal_at(100, 2160, 125)), k);
}

TEST(VrRenderScaleRuntime, ChangingTheConfiguredScaleStartsOver)
{
  // 試升失敗退回 100%（上限 150%、設定 100%）；使用者改設定成 150%：上限一樣，仍要從 150% 重新學
  const saved_t reverted {100, 150, 100, 1440, 0, 240};
  EXPECT_EQ(adopt_saved(reverted, 150, {}), (saved_t {150, 150, 150, 0, 0, 0}));
  // 反過來：設定 150% 記住的，改回 100% 從 100% 開始
  EXPECT_EQ(adopt_saved({150, 150, 150, 0, 0, 0}, 150, goal_at(100, 1440)).pct, 100);
  // 120% → 100%
  EXPECT_EQ(adopt_saved({120, 150, 120, 1440, 0, 0}, 150, goal_at(100, 1440)).pct, 100);
  // 缺欄位的紀錄當成設定值＝上限
  EXPECT_EQ(adopt_saved(old_record(100, 150), 150, goal_at(100, 1440)), (saved_t {100, 150, 100, 1440, 0, 0}));
}

TEST(VrRenderScaleRuntime, ARaisedScaleOnlyCountsForTheSizeItWasMeasuredAt)
{
  const saved_t learned {150, 150, 100, 1152, 0, 0};
  EXPECT_EQ(adopt_saved(learned, 150, goal_at(100, 1152)), learned);
  // 每眼 1728 的上限也是 150%，但像素多 2.25 倍：從設定值重新量
  EXPECT_EQ(adopt_saved(learned, 150, goal_at(100, 1728)), (saved_t {100, 150, 100, 1728, 0, 0}));
  // 還沒確認的試升一起清掉，退避的等待時間留著
  EXPECT_EQ(adopt_saved({150, 150, 100, 1152, 100, 120}, 150, goal_at(100, 1728)), (saved_t {100, 150, 100, 1728, 0, 120}));
  // 紀錄沒有尺寸
  EXPECT_EQ(adopt_saved({150, 150, 100, 0, 0, 0}, 150, goal_at(100, 1152)).pct, 100);
  // 關掉注視點：上限回到 100%
  EXPECT_EQ(adopt_saved(learned, 100, {}).pct, 100);
}

TEST(VrRenderScaleRuntime, WithoutATilesGoalTheRecordFollowsOnlyTheBase)
{
  // SteamVR 路徑、固定比例、90 Hz 以下的一卡一眼：和以前一樣，base 相同就原樣沿用、不同就從 base 重新學
  for (const int base : {100, 125, 150}) {
    for (const int pct : {50, 90, 100, 125, 150, 200}) {
      for (const int old_base : {100, 150}) {
        const auto m = adopt_saved(old_record(pct, old_base, 50, 120), base, {});
        EXPECT_EQ(m.pct, old_base == base ? pct : base);
        EXPECT_EQ(m.probe_prev, old_base == base ? 50 : 0);
        EXPECT_EQ(m.up_wait_s, old_base == base ? 120 : 0);
        EXPECT_EQ(m.base, base);
        EXPECT_EQ(m.from, base);
        EXPECT_EQ(m.eye_w, 0);
      }
    }
  }
  EXPECT_EQ(fresh_pct(150, {}), 150);
  EXPECT_EQ(fresh_pct(150, goal_at(100, 1152)), 100);
}

TEST(VrRenderScaleRuntime, AGameSlightlyTooSlowIsNotMissed)
{
  // runtime 在遊戲落後時從現在重新起算：每張間隔 1.18 個週期，四捨五入永遠是 1 格
  sampler_t s;
  const int64_t frame = P144 * 118 / 100;
  for (int i = 0; i < 1000; ++i) {
    s.on_image((uint64_t) i + 1, MS + i * frame, 5 * MS, 1, P144);
  }
  const auto b = s.take();
  EXPECT_EQ(b.presents, 1000u);
  EXPECT_EQ(b.submits, 1000u);
  EXPECT_NEAR((double) b.missed_slots, 180.0, 2.0);
  EXPECT_NEAR((double) b.late_frames, 180.0, 2.0);
  EXPECT_EQ(b.gpu_slower[1], 1000u);
  EXPECT_EQ(b.gpu_frames, 1000u);
}

TEST(VrRenderScaleRuntime, JitterOnTimeIsNotLate)
{
  sampler_t s;
  for (int i = 0; i < 2000; ++i) {
    s.on_image((uint64_t) i + 1, MS + i * P144 + (i * 7919 % 5) * MS, 5 * MS, 0, P144);  // 0～4 ms 的抖動
  }
  const auto b = s.take();
  EXPECT_EQ(b.late_frames, 0u);
  EXPECT_EQ(b.missed_slots, 0u);
}

TEST(VrRenderScaleRuntime, SubmitJitterWiderThanAPeriodIsNotLate)
{
  // 雙顯卡沒有 displayTime，用送出時刻：遊戲準時、但送出時刻前後差 9 ms（144 Hz 的一個週期是 6.9 ms）
  constexpr int64_t wobble[6] = {0, 3 * MS, 6 * MS, 9 * MS, 6 * MS, 3 * MS};
  sampler_t s;
  for (int i = 0; i < 2000; ++i) {
    s.on_image((uint64_t) i + 1, 100 * MS + i * P144 + wobble[i % 6], 5 * MS, 0, P144);
  }
  auto b = s.take();
  EXPECT_LE(b.late_frames, 1u);
  EXPECT_LE(b.missed_slots, 1u);
  // 同樣的抖動、但遊戲真的慢 18%：照樣看得出來
  s.restart();
  for (int i = 0; i < 2000; ++i) {
    s.on_image((uint64_t) i + 1, 100 * MS + i * (P144 * 118 / 100) + wobble[i % 6], 5 * MS, 0, P144);
  }
  b = s.take();
  EXPECT_NEAR((double) b.missed_slots, 360.0, 4.0);
}

TEST(VrRenderScaleRuntime, SkippedTicksCountOnlyWhenTheGpuIsBehind)
{
  // 每三張掉一張。顯示卡 5 ms 就做完：是編碼端來不及收，不算到算圖頭上
  sampler_t s;
  uint64_t tick = 1;
  for (int i = 0; i < 300; ++i) {
    s.on_image(tick, (int64_t) tick * P144, 5 * MS, 0, P144);
    tick += i % 2 == 0 ? 1 : 2;
  }
  auto b = s.take();
  EXPECT_EQ(b.submits, b.presents);
  EXPECT_EQ(b.missed_slots, 0u);
  // 同樣掉張、但顯示卡積了兩個週期的工作
  s.restart();
  for (int i = 0; i < 300; ++i) {
    s.on_image(tick, (int64_t) tick * P144, 2 * P144, 0, P144);
    tick += i % 2 == 0 ? 1 : 2;
  }
  b = s.take();
  EXPECT_EQ(b.submits, 300u);
  EXPECT_GT(b.presents, 440u);
}

TEST(VrRenderScaleRuntime, RestartsAndBadStampsStartOver)
{
  sampler_t s;
  s.on_image(100, 10 * k_ns_per_s, 5 * MS, 0, P144);
  s.on_image(1, 20 * k_ns_per_s, 5 * MS, 0, P144);  // 遊戲重開，編號倒退
  s.on_image(2, 0, 5 * MS, 0, P144);  // 沒有時刻
  s.on_image(3, 30 * k_ns_per_s, -1, -1, P144);
  s.restart();
  s.on_image(4, 90 * k_ns_per_s, 5 * MS, 0, P144);
  const auto b = s.take();
  EXPECT_EQ(b.presents, 5u);
  EXPECT_EQ(b.missed_slots, 0u);
  EXPECT_EQ(b.gpu_frames, 4u);
  EXPECT_TRUE(s.empty());
}

TEST(VrRenderScaleRuntime, TheSlowerGpuDecides)
{
  rig_t r;
  r.gpu_ms_at_100[0] = 3.0;
  r.gpu_ms_at_100[1] = 8.0;  // 只有第二張卡撐不住 6.94 ms
  memory_t m;
  r.session(m, 100, 120);
  EXPECT_EQ(r.lowers, 1);
  EXPECT_EQ(m.pct, 90);

  rig_t ok;  // 兩張都有餘裕（低於吃緊門檻 72%）就不動
  ok.gpu_ms_at_100[1] = 4.5;
  memory_t n;
  ok.session(n, 100, 600);
  EXPECT_EQ(n.pct, 100);
  EXPECT_EQ(ok.lowers + ok.tights, 0);
}

TEST(VrRenderScaleRuntime, ASlowCpuDoesNotLowerTheScale)
{
  rig_t r;
  r.cpu_ms = 10.0;
  r.gpu_ms_at_100[0] = r.gpu_ms_at_100[1] = 2.5;
  memory_t m;
  r.session(m, 100);
  EXPECT_EQ(m.pct, 100);
  EXPECT_EQ(r.lowers, 0);
  EXPECT_GE(r.not_gpu, 1);
  EXPECT_LE(r.not_gpu, 6);  // 120 秒最多一行
}

TEST(VrRenderScaleRuntime, ASlowCpuIsJudgedAgainstTheRealFrameTime)
{
  // GRIP 實機：40 fps、顯示卡每張 4.9 ms。超過 144 Hz 的半個週期，但只用掉實際 25 ms 的兩成
  rig_t r;
  r.cpu_ms = 25.0;
  r.gpu_ms_at_100[0] = 4.0;
  r.gpu_ms_at_100[1] = 4.9;
  memory_t m;
  r.session(m, 100);
  EXPECT_EQ(m.pct, 100);
  EXPECT_EQ(r.lowers, 0);

  // 之前已經被降過的：一場升一階，回到上限就停
  m.pct = 80;
  for (int i = 0; i < 4; ++i) {
    r.session(m, 100);
  }
  EXPECT_EQ(m.pct, 100);
  EXPECT_EQ(r.raises, 2);
  EXPECT_EQ(r.lowers + r.reverts, 0);

  // 升上去放不進目標週期的不升（場景一變輕就換顯示卡撐不住）
  rig_t tight;
  tight.cpu_ms = 25.0;
  tight.gpu_ms_at_100[0] = tight.gpu_ms_at_100[1] = 6.5;
  memory_t t;
  for (int i = 0; i < 3; ++i) {
    tight.session(t, 125);
  }
  EXPECT_EQ(t.pct, 100);
  EXPECT_EQ(tight.raises + tight.lowers, 0);
}

TEST(VrRenderScaleRuntime, SettlesInsteadOfSwingingBackAndForth)
{
  // §VR-RSCALE-TIGHT：100% 時較慢那張卡 5.5 ms（79% 吃緊）；125% 掉幀降到 110%，再因吃緊退到 90%（4.46 ms），
  // 之後每次想試升 100% 都推算出 5.5 ms（≥ 72%）而停在 hold-no-room，不會反覆試升退回
  rig_t r;
  r.gpu_ms_at_100[0] = 4.0;
  r.gpu_ms_at_100[1] = 5.5;
  memory_t m;
  m.pct = 125;
  for (int i = 0; i < 40; ++i) {
    r.session(m, 125);
  }
  EXPECT_EQ(m.pct, 90);
  EXPECT_EQ(r.lowers, 1);
  EXPECT_EQ(r.tights, 2);
  EXPECT_EQ(r.raises, 0);
  EXPECT_EQ(r.reverts, 0);
  EXPECT_GE(r.no_room, 30);  // 之後每場都看過、知道升上去會吃緊

  // 使用者在遊戲裡調低畫質之後有餘裕了（125% 約 4.69 ms < 72%）：還是升得回去
  r.gpu_ms_at_100[0] = r.gpu_ms_at_100[1] = 3.0;
  for (int i = 0; i < 4; ++i) {
    r.session(m, 125);
  }
  EXPECT_EQ(m.pct, 125);
  EXPECT_EQ(r.reverts, 0);
}

TEST(VrRenderScaleRuntime, TheDriverPathKeepsItsOldRules)
{
  // SteamVR 沒有顯示卡時間：撐不住照樣降，試升失敗過也照樣只看等待時間
  controller_t c;
  c.reset(90, 100, 72, 0);
  c.carry_over(0, 120 * k_ns_per_s);
  std::optional<decision_t> d;
  int64_t now = 0;
  for (int w = 0; w < 14 && !d; ++w) {
    for (int i = 0; i < 720; ++i) {
      c.on_present(now + (int64_t) (i + 1) * 13 * MS, 1);
      c.on_submit(now);
    }
    now += 10 * k_ns_per_s;
    d = c.tick(now);
  }
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->action, action_e::raise_);
}
