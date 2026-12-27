/**
 * @file tests/unit/test_vr_game_mv_late.cpp
 * @brief §VR-GAME-MV-LATE：遊戲 MV 工作逾時補送的期限、佇列規則與背景執行緒（src/vr/vr_game_mv_late.h）。
 *
 * 受測標頭只依賴標準函式庫；這個檔案只 include gtest 與受測標頭，可以單獨編譯執行。
 */
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <src/vr/vr_game_mv_late.h>

namespace gl = vr::game_mv_late;
using namespace std::chrono_literals;

namespace {
  using job_t = video::vr_game_mv_job_t;
  using steady_clock_t = std::chrono::steady_clock;

  // 假 hub：補送的 ctx 就指向它（生產路徑是 multilink hub）。欄位由補送執行緒寫，測試端讀 atomic。
  struct fake_hub_t {
    std::atomic<int> sends {0};
    std::atomic<int> sent_events {0};
    std::atomic<int> drop_events {0};
    std::atomic<int> drop_failed_events {0};
    std::atomic<uint32_t> last_frame {0};
    std::atomic<int> last_step {0};
    std::atomic<int> last_gain {0};
    std::mutex mtx;
    std::string last_data;
  };

  int fake_send(void *ctx, uint32_t frame, uint8_t step, uint16_t gain, const uint8_t *data, size_t len) {
    auto *hub = static_cast<fake_hub_t *>(ctx);
    if (hub == nullptr || data == nullptr || len == 0) {
      return 0;
    }
    {
      std::lock_guard lk {hub->mtx};
      hub->last_data.assign(reinterpret_cast<const char *>(data), len);
    }
    hub->last_frame.store(frame, std::memory_order_relaxed);
    hub->last_step.store(step, std::memory_order_relaxed);
    hub->last_gain.store(gain, std::memory_order_relaxed);
    hub->sends.fetch_add(1, std::memory_order_relaxed);
    return 1;
  }

  void fake_on_sent(void *ctx) {
    static_cast<fake_hub_t *>(ctx)->sent_events.fetch_add(1, std::memory_order_relaxed);
  }

  void fake_on_drop(void *ctx, bool failed) {
    auto *hub = static_cast<fake_hub_t *>(ctx);
    hub->drop_events.fetch_add(1, std::memory_order_relaxed);
    if (failed) {
      hub->drop_failed_events.fetch_add(1, std::memory_order_relaxed);
    }
  }

  struct fixture_t {
    std::shared_ptr<fake_hub_t> hub = std::make_shared<fake_hub_t>();
    std::shared_ptr<void> keep;
    gl::sender_t sender;

    fixture_t():
        keep {hub},
        sender {&fake_send, &fake_on_sent, &fake_on_drop, nullptr} {
    }
  };

  std::shared_ptr<job_t> make_job(std::vector<uint8_t> compressed = {}) {
    auto job = std::make_shared<job_t>();
    job->compressed = std::move(compressed);
    return job;
  }

  void complete_job(const std::shared_ptr<job_t> &job, std::vector<uint8_t> compressed) {
    job->compressed = std::move(compressed);
    job->state.store(job_t::ready, std::memory_order_release);
  }

  gl::ticket_t make_ticket(uint32_t frame, const std::shared_ptr<void> &keep, std::shared_ptr<job_t> job, steady_clock_t::time_point deadline) {
    gl::ticket_t t;
    t.frame = frame;
    t.k_step = 1;
    t.gain_q10 = 1024;
    t.job = std::move(job);
    t.keep = keep;
    t.deadline = deadline;
    return t;
  }

  // 等到 pred 成立（或逾時）。執行緒測試的等待上限給寬：驗的是「結果會到」，不是時序邊界。
  template<typename Pred>
  bool wait_until(Pred pred, std::chrono::milliseconds budget = 5000ms) {
    const auto until = steady_clock_t::now() + budget;
    while (steady_clock_t::now() < until) {
      if (pred()) {
        return true;
      }
      std::this_thread::sleep_for(2ms);
    }
    return pred();
  }
}  // namespace

TEST(VrGameMvLateBudget, OneStreamFrameClampedBetween4And25Ms) {
  EXPECT_EQ(gl::budget_us(72, 1), 13888);   // 一個 72 fps 串流幀
  EXPECT_EQ(gl::budget_us(144, 2), 13888);  // 72 fps 半速（144 場次 div 2）同一個串流幀
  EXPECT_EQ(gl::budget_us(60, 1), 16666);
  EXPECT_EQ(gl::budget_us(120, 1), 8333);
  EXPECT_EQ(gl::budget_us(240, 1), 4166);
  EXPECT_EQ(gl::budget_us(30, 1), 25000);   // 下限之外往上夾
  EXPECT_EQ(gl::budget_us(1000, 1), 4000);  // 上限之外往下夾
  EXPECT_EQ(gl::budget_us(0, 1), 13888);    // fps 不明用 72
  EXPECT_EQ(gl::budget_us(-5, 0), 13888);   // div ≤0 算 1
}

TEST(VrGameMvLateDisposition, ReadyWithinShortWaitIsNotQueued) {
  using st = job_t::wait_state_t;
  // 準時（短等內完成且非空）：當場送，不進補送佇列
  EXPECT_EQ(gl::disposition_of(st::ready, false), gl::wait_disposition_e::send_now);
  // 逾時：才交補送
  EXPECT_EQ(gl::disposition_of(st::timeout, true), gl::wait_disposition_e::send_late);
  EXPECT_EQ(gl::disposition_of(st::timeout, false), gl::wait_disposition_e::send_late);
  // 失敗與「ready 但結果為空」都直接算失敗，不進佇列
  EXPECT_EQ(gl::disposition_of(st::failed, true), gl::wait_disposition_e::failed);
  EXPECT_EQ(gl::disposition_of(st::ready, true), gl::wait_disposition_e::failed);
}

TEST(VrGameMvLateQueue, FullQueueDropsOldestAndDedupsByHubAndFrame) {
  auto hub_a = std::make_shared<fake_hub_t>();
  auto hub_b = std::make_shared<fake_hub_t>();
  const std::shared_ptr<void> keep_a = hub_a;
  const std::shared_ptr<void> keep_b = hub_b;
  const auto deadline = steady_clock_t::now() + 60s;

  gl::queue_t q;
  for (uint32_t f = 1; f <= gl::k_queue_cap; ++f) {
    auto r = q.push(make_ticket(f, keep_a, make_job(), deadline));
    EXPECT_EQ(r.admit, gl::admit_e::queued) << f;
    EXPECT_FALSE(r.dropped.has_value()) << f;
  }
  ASSERT_EQ(q.size(), gl::k_queue_cap);

  // 同一 hub 的同一幀重複登記：duplicate，不丟最舊的
  {
    auto r = q.push(make_ticket(3, keep_a, make_job(), deadline));
    EXPECT_EQ(r.admit, gl::admit_e::duplicate);
    EXPECT_FALSE(r.dropped.has_value());
    EXPECT_EQ(q.size(), gl::k_queue_cap);
  }

  // 滿了再進一張：丟最舊的（frame 1）
  {
    auto r = q.push(make_ticket(99, keep_a, make_job(), deadline));
    EXPECT_EQ(r.admit, gl::admit_e::queued);
    ASSERT_TRUE(r.dropped.has_value());
    EXPECT_EQ(r.dropped->frame, 1u);
    EXPECT_EQ(q.size(), gl::k_queue_cap);
  }

  // 不同 hub 的同一幀號是不同的一張：照常登記（再多一張，丟目前最舊的 frame 2）
  {
    auto r = q.push(make_ticket(3, keep_b, make_job(), deadline));
    EXPECT_EQ(r.admit, gl::admit_e::queued);
    ASSERT_TRUE(r.dropped.has_value());
    EXPECT_EQ(r.dropped->frame, 2u);
  }

  // 無效票不進佇列
  {
    gl::ticket_t bad;
    bad.frame = 7;
    bad.keep = keep_a;  // job 是空的
    EXPECT_EQ(q.push(bad).admit, gl::admit_e::invalid);
    gl::ticket_t bad2;
    bad2.frame = 7;
    bad2.job = make_job();  // keep 是空的
    EXPECT_EQ(q.push(bad2).admit, gl::admit_e::invalid);
  }
}

TEST(VrGameMvLateSender, LateJobIsSentOnceWithItsMeta) {
  fixture_t fx;
  ASSERT_TRUE(fx.sender.start());
  auto job = make_job();
  auto ticket = make_ticket(4242, fx.keep, job, steady_clock_t::now() + 30s);
  ticket.k_step = 3;
  ticket.gain_q10 = 2048;
  ASSERT_EQ(fx.sender.enqueue(ticket), gl::admit_e::queued);

  // 送出中（或佇列中）同幀再登記一次：duplicate，不會送第二次
  EXPECT_EQ(fx.sender.enqueue(make_ticket(4242, fx.keep, job, steady_clock_t::now() + 30s)), gl::admit_e::duplicate);

  complete_job(job, {9, 8, 7, 6});
  ASSERT_TRUE(wait_until([&] {
    return fx.hub->sent_events.load(std::memory_order_relaxed) == 1;
  }));
  EXPECT_EQ(fx.hub->sends.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(fx.hub->drop_events.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(fx.hub->last_frame.load(std::memory_order_relaxed), 4242u);
  EXPECT_EQ(fx.hub->last_step.load(std::memory_order_relaxed), 3);
  EXPECT_EQ(fx.hub->last_gain.load(std::memory_order_relaxed), 2048);
  {
    std::lock_guard lk {fx.hub->mtx};
    EXPECT_EQ(fx.hub->last_data, std::string("\x09\x08\x07\x06", 4));
  }
  fx.sender.stop();
}

TEST(VrGameMvLateSender, ExpiredJobIsDroppedNotSent) {
  fixture_t fx;
  ASSERT_TRUE(fx.sender.start());
  auto job = make_job();  // 永遠 pending
  ASSERT_EQ(fx.sender.enqueue(make_ticket(77, fx.keep, job, steady_clock_t::now() + 30ms)), gl::admit_e::queued);
  ASSERT_TRUE(wait_until([&] {
    return fx.hub->drop_events.load(std::memory_order_relaxed) == 1;
  }));
  EXPECT_EQ(fx.hub->sends.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(fx.hub->sent_events.load(std::memory_order_relaxed), 0);
  // 逾時放棄不是失敗（failed 分類只給工作失敗／送不出去）
  EXPECT_EQ(fx.hub->drop_failed_events.load(std::memory_order_relaxed), 0);
  fx.sender.stop();
}

TEST(VrGameMvLateSender, ReadyAfterDeadlineIsNotSent) {
  fixture_t fx;
  ASSERT_TRUE(fx.sender.start());
  auto job = make_job();
  ASSERT_EQ(fx.sender.enqueue(make_ticket(79, fx.keep, job, steady_clock_t::now() + 30ms)), gl::admit_e::queued);
  // 等期限確實過了（並且讓 worker 至少醒來判過一次）才讓工作完成：過期的向量不送
  std::this_thread::sleep_for(150ms);
  complete_job(job, {1, 2, 3});
  ASSERT_TRUE(wait_until([&] {
    return fx.hub->drop_events.load(std::memory_order_relaxed) == 1;
  }));
  EXPECT_EQ(fx.hub->sends.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(fx.hub->sent_events.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(fx.hub->drop_failed_events.load(std::memory_order_relaxed), 0);
  fx.sender.stop();
}

TEST(VrGameMvLateSender, FailedJobIsDroppedAsFailed) {
  fixture_t fx;
  ASSERT_TRUE(fx.sender.start());
  auto job = make_job();
  job->state.store(job_t::failed, std::memory_order_release);
  ASSERT_EQ(fx.sender.enqueue(make_ticket(78, fx.keep, job, steady_clock_t::now() + 30s)), gl::admit_e::queued);
  ASSERT_TRUE(wait_until([&] {
    return fx.hub->drop_failed_events.load(std::memory_order_relaxed) == 1;
  }));
  EXPECT_EQ(fx.hub->sends.load(std::memory_order_relaxed), 0);
  fx.sender.stop();
}

TEST(VrGameMvLateSender, StopJoinsEvenWhenJobNeverCompletes) {
  // 明確 stop：一張期限很遠、永遠不會完成的工作在佇列裡，stop 必須收得掉（不會等工作）
  {
    fixture_t fx;
    ASSERT_TRUE(fx.sender.start());
    auto job = make_job();
    ASSERT_EQ(fx.sender.enqueue(make_ticket(88, fx.keep, job, steady_clock_t::now() + 3600s)), gl::admit_e::queued);
    const auto begin = steady_clock_t::now();
    fx.sender.stop();
    EXPECT_LT(steady_clock_t::now() - begin, 5s);
    fx.sender.stop();  // 重複 stop 也行
  }
  // 不呼叫 stop、直接讓 sender 解構也要收得掉
  {
    fixture_t fx;
    ASSERT_TRUE(fx.sender.start());
    auto job = make_job();
    ASSERT_EQ(fx.sender.enqueue(make_ticket(89, fx.keep, job, steady_clock_t::now() + 3600s)), gl::admit_e::queued);
  }  // 解構子在這裡 join；卡住的話這個測試就過不了（執行逾時）
}

TEST(VrGameMvLateSender, EnqueueBeforeStartIsStopped) {
  fixture_t fx;
  auto job = make_job();
  EXPECT_EQ(fx.sender.enqueue(make_ticket(90, fx.keep, job, steady_clock_t::now() + 30s)), gl::admit_e::stopped);
}
