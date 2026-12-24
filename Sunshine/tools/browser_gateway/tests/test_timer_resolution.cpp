// 計時器精度要求次數：只在 0→1 要求系統、1→0 還回去，多場重疊照計數。
#include "check.h"
#include "timer_resolution.h"

#include <vector>

using namespace gw;

int main() {
  std::vector<bool> calls;
  {
    timer_resolution_t timer {[&](bool wanted) {
      calls.push_back(wanted);
    }};
    CHECK(timer.active() == 0);
    CHECK(!timer.release());  // 沒有要求過就還：不算、也不叫系統
    CHECK(calls.empty());
    CHECK(timer.acquire());  // 第一場：0→1
    CHECK(timer.active() == 1);
    CHECK(calls == std::vector<bool> {true});
    CHECK(!timer.acquire());  // 第二場重疊：只加計數
    CHECK(timer.active() == 2);
    CHECK(calls == std::vector<bool> {true});
    CHECK(!timer.release());  // 第一場結束：還在 2→1，不還系統
    CHECK(timer.active() == 1);
    CHECK(calls == std::vector<bool> {true});
    CHECK(timer.release());  // 最後一場結束：1→0
    CHECK(timer.active() == 0);
    CHECK(calls == (std::vector<bool> {true, false}));
    CHECK(!timer.release());  // 多還不算
    CHECK(calls == (std::vector<bool> {true, false}));
    CHECK(timer.acquire());  // 下一場再要一次
    CHECK(timer.release());
    CHECK(calls == (std::vector<bool> {true, false, true, false}));
  }
  {
    timer_resolution_t silent;
    CHECK(silent.acquire());
    CHECK(silent.active() == 1);
    CHECK(silent.release());
    CHECK(silent.active() == 0);
  }
  return report("timer_resolution");
}
