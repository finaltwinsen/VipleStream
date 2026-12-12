/**
 * @file tests/unit/test_logdrop_summary.cpp
 * @brief Test §VR-COMPAT-LOGDROP：src/logdrop.h 的 `vrCompat=` 摘要掃描、最多 8 筆與字元過濾。
 */
#include "../tests_common.h"

#include <string>
#include <vector>

#include <src/logdrop.h>

namespace ld = logdrop::detail;

TEST(LogdropSummaryVrCompat, ParsesOrderAndCapsAtEight) {
  const std::string body =
    "[2026-12-09 10:00:00.000]: Info: some unrelated line\n"
    "[2026-12-09 10:00:05.000]: Info: [VIPLE-VR-COMPAT] outcome appid=488310 build=16754321 os=win shim=opencomposite first=dual final=runtime result=fallback checks=dual_not_splitting streamed=20 fps=- split=- gpus=2 pair=single\n"
    "[2026-12-09 10:01:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=488310 build=16754321 os=win shim=native first=steamvr final=steamvr result=ok checks=- streamed=60 fps=90.0 split=- gpus=2 pair=single\n"
    "[2026-12-09 10:02:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=1001 build=? os=linux shim=xrizer first=runtime final=runtime result=failed checks=shim streamed=0 fps=- split=- gpus=1 pair=-\n"
    "[2026-12-09 10:03:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=1002 build=1 os=linux shim=xrizer first=dual final=dual result=ok checks=- streamed=30 fps=- split=500 gpus=2 pair=dual\n"
    "[2026-12-09 10:04:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=1003 build=2 os=linux shim=xrizer first=dual final=runtime result=aborted checks=- streamed=2 fps=- split=- gpus=2 pair=dual\n"
    "[2026-12-09 10:05:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=1004 build=3 os=win shim=native first=steamvr final=steamvr result=ok checks=- streamed=50 fps=90.0 split=- gpus=1 pair=-\n"
    "[2026-12-09 10:06:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=1005 build=4 os=win shim=opencomposite first=runtime final=runtime result=failed checks=hello_timeout streamed=0 fps=- split=- gpus=1 pair=-\n"
    "[2026-12-09 10:07:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=1006 build=5 os=linux shim=xrizer first=dual final=dual result=ok checks=- streamed=40 fps=- split=700 gpus=2 pair=dual\n"
    "[2026-12-09 10:08:00.000]: Info: [VIPLE-VR-COMPAT] outcome appid=1007 build=6 os=linux shim=xrizer first=dual final=dual result=ok checks=- streamed=40 fps=- split=700 gpus=2 pair=dual\n";

  std::vector<ld::vr_compat_entry_t> entries;
  std::size_t pos = 0;
  while (pos < body.size()) {
    const auto nl = body.find('\n', pos);
    const auto end = nl == std::string::npos ? body.size() : nl;
    ld::scan_vr_compat_line(std::string_view {body}.substr(pos, end - pos), entries);
    if (nl == std::string::npos) {
      break;
    }
    pos = nl + 1;
  }

  ASSERT_EQ(entries.size(), 8u);
  EXPECT_EQ(
    ld::build_vr_compat_summary(entries),
    "488310:runtime:fallback,488310:steamvr:ok,1001:runtime:failed,1002:dual:ok,"
    "1003:runtime:aborted,1004:steamvr:ok,1005:runtime:failed,1006:dual:ok"
  );
}

TEST(LogdropSummaryVrCompat, KeepCharsFiltersUnsafeCharactersAndSkipsMalformed) {
  std::vector<ld::vr_compat_entry_t> entries;
  // 含空白／路徑／不合法字元的 malformed 行不應吃掉額度
  ld::scan_vr_compat_line("[VIPLE-VR-COMPAT] outcome appid=abc final=runtime result=ok", entries);
  ld::scan_vr_compat_line("[VIPLE-VR-COMPAT] outcome appid=488310 final= result=ok", entries);
  ld::scan_vr_compat_line("[VIPLE-VR-COMPAT] outcome_extra appid=488310 final=dual result=ok", entries);
  EXPECT_TRUE(entries.empty());

  entries.push_back({"488310/..\\x", "dual:bad!", "ok;drop"});
  EXPECT_EQ(ld::build_vr_compat_summary(entries), "488310:dualbad:okdrop");

  // 正常無行時的輸出為空（build_summary 不輸出 vrCompat=）
  EXPECT_EQ(ld::build_vr_compat_summary({}), "");
}

TEST(LogdropSummaryVrCompat, ConsistFieldIsAppendedForDualSessions) {
  std::vector<ld::vr_compat_entry_t> entries;
  ld::scan_vr_compat_line(
    "[VIPLE-VR-COMPAT] outcome appid=1002 build=1 os=linux shim=xrizer first=dual final=dual result=ok checks=dual_inconsistent streamed=30 fps=- split=500 gpus=2 pair=dual consist=bad",
    entries);
  ld::scan_vr_compat_line(
    "[VIPLE-VR-COMPAT] outcome appid=1003 build=2 os=linux shim=xrizer first=dual final=dual result=ok checks=- streamed=30 fps=- split=500 gpus=2 pair=dual consist=ok",
    entries);
  // 沒有 consist= 的舊行維持三段格式
  ld::scan_vr_compat_line(
    "[VIPLE-VR-COMPAT] outcome appid=1004 build=3 os=linux shim=xrizer first=runtime final=runtime result=ok checks=- streamed=30 fps=- split=- gpus=1 pair=-",
    entries);
  EXPECT_EQ(ld::build_vr_compat_summary(entries), "1002:dual:ok:bad,1003:dual:ok:ok,1004:runtime:ok");
}
