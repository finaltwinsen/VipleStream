// 直連逾時的純判斷：晚到的候選給一小段寬限，沒新候選仍照 5 秒收掉。
#include "rtc_timing.h"
#include "check.h"

using namespace gw;

int main() {
  CHECK(rtc_path_ms == 5000 && rtc_candidate_grace_ms == 1500);

  // 沒有候選、或候選在 answer 之前／太早到：維持 answer + 5 秒
  CHECK(rtc_path_deadline(1000, 0) == 6000);
  CHECK(rtc_path_deadline(1000, 1000) == 6000);
  CHECK(rtc_path_deadline(1000, 2000) == 6000);
  CHECK(rtc_path_deadline(1000, 3499) == 6000);

  // 候選晚到：從最後一個候選再加 1.5 秒
  CHECK(rtc_path_deadline(1000, 3499) == 6000);
  CHECK(rtc_path_deadline(1000, 4500) == 6000);
  CHECK(rtc_path_deadline(1000, 4501) == 6001);
  CHECK(rtc_path_deadline(1000, 5220) == 6720);
  CHECK(rtc_path_deadline(1000, 6000, 5000, 0) == 6000);  // 不給寬限就維持原本
  CHECK(rtc_path_deadline(1000, 6000, 5000, 500) == 6500);

  // 邊界：期限那一刻不算過期，下一個毫秒才算
  CHECK(!rtc_path_expired(6000, 1000, 2000));
  CHECK(rtc_path_expired(6001, 1000, 2000));
  CHECK(!rtc_path_expired(6720, 1000, 5220));
  CHECK(rtc_path_expired(6721, 1000, 5220));

  // 最後候選才決定：最後一個候選越晚，期限才越晚
  CHECK(rtc_path_deadline(1000, 4500) == 6000);
  CHECK(rtc_path_deadline(1000, 5200) == 6700);
  return report("test_rtc_timing");
}
