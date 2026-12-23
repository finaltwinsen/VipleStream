// 還沒送出的控制訊息：震動只留最新的，結束與換路不會被擠掉（docs/specs/browser_streaming.md §5.1）
#include "check.h"
#include "control_queue.h"

using namespace gw;

int main() {
  {  // 線路停住時遊戲一直改震動強度：每支手把一則，後面的訊息都還在
    control_queue_t q;
    q.push("first");
    for (int i = 0; i < 1000; ++i) {
      q.push("rumble" + std::to_string(i % 2) + ":" + std::to_string(i), control_e::normal, 1 + i % 2);
    }
    q.push("end", control_e::must);
    CHECK(q.size() == 4);
    CHECK(q.pop() == "first");
    CHECK(q.pop() == "rumble0:998");
    CHECK(q.pop() == "rumble1:999");
    CHECK(q.pop() == "end");
    q.push("rumble0:0", control_e::normal, 1);  // 前一則送出去了，這一則要另外送
    CHECK(q.size() == 1);
  }
  {  // 其他東西堆滿時：一般的丟掉，結束還是排得進去
    control_queue_t q;
    for (int i = 0; i < 1000; ++i) {
      q.push("pong");
    }
    CHECK(q.size() == control_queue_t::max_items);
    q.push("end", control_e::must);
    CHECK(q.size() == control_queue_t::max_items + 1);
    while (q.size() > 1) {
      q.pop();
    }
    CHECK(q.pop() == "end" && q.empty());
  }
  return report("control_queue");
}
