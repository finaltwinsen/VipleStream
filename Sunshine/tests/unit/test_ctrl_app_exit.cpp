/**
 * @file tests/unit/test_ctrl_app_exit.cpp
 * @brief §REVIEW-1223 R5-1：App 結束時控制迴圈的規則（src/ctrl_app_exit.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_ctrl_app_exit（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/ctrl_app_exit.h>
#include <vector>

namespace ae = ctrl_app_exit;
using namespace std::chrono_literals;

namespace {
  // 控制迴圈的縮影：掃清單 → 查 App → 停場次，順序與 controlBroadcastThread 相同
  struct fake_session_t {
    std::uint64_t seen_pass = 0;
    bool peer = false;
    bool notified = false;
    bool running = true;  // false＝還在 start() 裡，stop() 沒有作用
    bool stop_requested = false;
    bool stopping = false;
    bool control_end = false;
    int notices = 0;
  };

  struct fake_loop_t {
    std::vector<fake_session_t *> list;
    std::uint64_t pass = 0;
    bool left = false;

    // during_query：查 App 狀態的那段時間裡發生的事
    template<class F>
    void once(bool app_running, bool shutdown, F &&during_query) {
      if (left || ae::leave_loop(shutdown, false)) {
        left = true;
        return;
      }
      ++pass;
      for (auto it = list.begin(); it != list.end();) {
        if ((*it)->stopping) {
          (*it)->control_end = true;
          it = list.erase(it);
          continue;
        }
        (*it)->seen_pass = pass;
        ++it;
      }
      during_query();
      for (auto *s : list) {
        const auto act = ae::step(app_running, s->seen_pass, pass, s->peer, s->notified);
        if (act == ae::action_e::keep) {
          continue;
        }
        if (act == ae::action_e::notify_and_stop) {
          s->notified = true;
          ++s->notices;
        }
        s->stop_requested = true;
        if (s->running) {
          s->stopping = true;
        }
      }
    }

    void once(bool app_running, bool shutdown = false) {
      once(app_running, shutdown, [] {
      });
    }
  };
}  // namespace

// 控制執行緒先開、清單還是空的、App 已經結束：晚放進來的場次仍然有人服務，連上之後收到通知並正常收掉
TEST(CtrlAppExit, SessionListedAfterTheAppEndedIsStillServed) {
  fake_loop_t loop;
  loop.once(false);
  loop.once(false);
  EXPECT_FALSE(loop.left);

  fake_session_t late;
  loop.list.push_back(&late);
  loop.once(false);
  EXPECT_FALSE(late.stopping);  // 還沒連上：先等，client 才收得到通知
  late.peer = true;
  loop.once(false);
  EXPECT_TRUE(late.stopping);
  EXPECT_EQ(late.notices, 1);
  loop.once(false);
  EXPECT_TRUE(late.control_end);
}

// 一直沒連上的場次由逾時停掉（這裡直接設 stopping），controlEnd 一樣要送出
TEST(CtrlAppExit, SessionThatNeverConnectsStillEnds) {
  fake_loop_t loop;
  loop.once(false);
  fake_session_t late;
  loop.list.push_back(&late);
  loop.once(false);
  late.stopping = true;
  loop.once(false);
  EXPECT_TRUE(late.control_end);
  EXPECT_EQ(late.notices, 0);
}

// 舊場次收尾時新場次進來：查 App 的那段時間才放進清單的，不可以跟著舊結果一起停
TEST(CtrlAppExit, SessionListedDuringTheQueryIsLeftAlone) {
  fake_loop_t loop;
  fake_session_t old_one;
  fake_session_t new_one;
  old_one.peer = true;
  new_one.peer = true;
  loop.list.push_back(&old_one);
  loop.once(false, false, [&] {
    loop.list.push_back(&new_one);
  });
  EXPECT_TRUE(old_one.stopping);
  EXPECT_FALSE(new_one.stop_requested);
  EXPECT_EQ(new_one.notices, 0);
  loop.once(true);  // 新的 App 在跑
  EXPECT_TRUE(old_one.control_end);
  EXPECT_FALSE(new_one.stop_requested);
}

// 還沒連上的場次不拖住其他場次
TEST(CtrlAppExit, WaitingSessionDoesNotKeepTheOthers) {
  fake_loop_t loop;
  fake_session_t connected;
  fake_session_t waiting;
  connected.peer = true;
  loop.list = {&connected, &waiting};
  loop.once(false);
  EXPECT_TRUE(connected.stopping);
  EXPECT_FALSE(waiting.stop_requested);
}

// 還在啟動的場次：停止要求每輪再送，通知只送一次
TEST(CtrlAppExit, NoticeIsSentOnceWhileStarting) {
  fake_loop_t loop;
  fake_session_t s;
  s.peer = true;
  s.running = false;
  loop.list.push_back(&s);
  loop.once(false);
  loop.once(false);
  EXPECT_FALSE(s.stopping);
  EXPECT_TRUE(s.stop_requested);
  s.running = true;
  loop.once(false);
  EXPECT_TRUE(s.stopping);
  EXPECT_EQ(s.notices, 1);
}

TEST(CtrlAppExit, RunningAppKeepsEverything) {
  EXPECT_EQ(ae::step(true, 5, 5, true, false), ae::action_e::keep);
  EXPECT_EQ(ae::step(true, 5, 5, true, true), ae::action_e::keep);
}

TEST(CtrlAppExit, LoopLeavesOnlyOnShutdown) {
  EXPECT_FALSE(ae::leave_loop(false, false));
  EXPECT_TRUE(ae::leave_loop(true, false));
  EXPECT_TRUE(ae::leave_loop(false, true));
  fake_loop_t loop;
  loop.once(true, true);
  EXPECT_TRUE(loop.left);
}

TEST(CtrlAppExit, HoldsTheDisconnectUntilTheNoticeIsAcknowledged) {
  EXPECT_TRUE(ae::hold_disconnect(true, true, true, 0ms));
  EXPECT_FALSE(ae::hold_disconnect(true, true, false, 0ms));  // 已確認
  EXPECT_FALSE(ae::hold_disconnect(true, false, true, 0ms));  // 對方已經斷線
  EXPECT_FALSE(ae::hold_disconnect(false, true, true, 0ms));  // 沒送過通知：照舊立刻拆
  EXPECT_FALSE(ae::hold_disconnect(true, true, true, ae::k_notice_linger));  // 有上限
}
