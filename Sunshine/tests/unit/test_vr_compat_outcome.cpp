/**
 * @file tests/unit/test_vr_compat_outcome.cpp
 * @brief Test §VR-COMPAT-LOGDROP：src/vr/vr_compat_outcome.h 的單行 outcome 格式、去重上限與字元過濾。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <limits>
#include <string>

// local imports
#include <src/vr/vr_compat_outcome.h>

namespace vc = vr::compat;

TEST(VrCompatOutcome, OkSingleAndDual) {
  vc::outcome_t o;
  o.appid = 488310;
  o.build = "16754321";
  o.os = vc::os_e::linux_os;
  o.shim = vc::shim_e::xrizer;
  o.first = vc::step_e::dual;
  o.final = vc::step_e::dual;
  o.result = vc::result_e::ok;
  o.streamed_sec = 42;
  o.mean_fps = 89.64;
  o.split_permille = 406;
  o.gpus = 2;
  o.pair = vc::pair_e::dual;

  EXPECT_EQ(
    vc::format_outcome(o),
    "[VIPLE-VR-COMPAT] outcome appid=488310 build=16754321 os=linux shim=xrizer "
    "first=dual final=dual result=ok checks=- streamed=42 fps=89.6 split=406 gpus=2 pair=dual"
  );
}

TEST(VrCompatOutcome, FallbackDualToRuntimeWithChecks) {
  vc::outcome_t o;
  o.appid = 488310;
  o.build = "16754321";
  o.os = vc::os_e::win;
  o.shim = vc::shim_e::opencomposite;
  o.first = vc::step_e::dual;
  o.final = vc::step_e::runtime;
  o.result = vc::result_e::fallback;
  vc::add_outcome_check(o, "dual_not_splitting");
  vc::add_outcome_check(o, "dual_not_splitting");  // 重複應去掉
  vc::add_outcome_check(o, "hello_timeout");
  o.streamed_sec = 30;
  o.split_permille = 500;  // 退成 runtime 後不是 dual，必須輸出 '-'
  o.gpus = 2;
  o.pair = vc::pair_e::single;

  EXPECT_EQ(
    vc::format_outcome(o),
    "[VIPLE-VR-COMPAT] outcome appid=488310 build=16754321 os=win shim=opencomposite "
    "first=dual final=runtime result=fallback checks=dual_not_splitting,hello_timeout "
    "streamed=30 fps=- split=- gpus=2 pair=single"
  );
}

TEST(VrCompatOutcome, FailedAndCheckCap) {
  vc::outcome_t o;
  o.appid = 620980;
  o.build = "";  // 空值退成 '?'
  o.os = vc::os_e::win;
  o.shim = vc::shim_e::opencomposite;
  o.first = vc::step_e::runtime;
  o.final = vc::step_e::runtime;
  o.result = vc::result_e::failed;
  for (const char *c : {"c1", "c2", "c3", "c4", "c5", "c6", "c7"}) {
    o.checks.push_back(c);
  }
  o.streamed_sec = -5;  // 負數夾為 0
  o.gpus = 0;  // 夾為 1
  o.pair = vc::pair_e::none;

  EXPECT_EQ(
    vc::format_outcome(o),
    "[VIPLE-VR-COMPAT] outcome appid=620980 build=? os=win shim=opencomposite "
    "first=runtime final=runtime result=failed checks=c1,c2,c3,c4,c5,c6 "
    "streamed=0 fps=- split=- gpus=1 pair=-"
  );
}

TEST(VrCompatOutcome, AbortedSteamvr) {
  vc::outcome_t o;
  o.appid = 546560;
  o.build = "999";
  o.os = vc::os_e::win;
  o.shim = vc::shim_e::native;
  o.first = vc::step_e::steamvr;
  o.final = vc::step_e::steamvr;
  o.result = vc::result_e::aborted;
  o.streamed_sec = 7;
  o.mean_fps = 90.0;
  o.gpus = 1;
  o.pair = vc::pair_e::none;

  EXPECT_EQ(
    vc::format_outcome(o),
    "[VIPLE-VR-COMPAT] outcome appid=546560 build=999 os=win shim=native "
    "first=steamvr final=steamvr result=aborted checks=- streamed=7 fps=90.0 split=- gpus=1 pair=-"
  );
}

TEST(VrCompatOutcome, CharacterFilteringPreventsLeaks) {
  vc::outcome_t o;
  o.appid = 12345;
  o.build = "C:\\Users\\alice\\123";
  o.os = vc::os_e::win;
  o.shim = vc::shim_e::opencomposite;
  o.first = vc::step_e::dual;
  o.final = vc::step_e::dual;
  o.result = vc::result_e::failed;
  o.checks = {
    "bad check",
    "/home/alice/secret",
    "C:\\Users\\Bob\\game.exe",
    "HOST_NAME",
    "line\nbreak",
    "valid_check-1",
    "valid_check-1",
  };
  o.streamed_sec = 10;
  o.mean_fps = std::numeric_limits<double>::quiet_NaN();
  o.split_permille = 2500;  // 夾成 1000
  o.gpus = 4;  // 夾成 2
  o.pair = vc::pair_e::dual;

  const std::string line = vc::format_outcome(o);
  EXPECT_EQ(line.find('\n'), std::string::npos);
  EXPECT_EQ(line.find('\\'), std::string::npos);
  EXPECT_EQ(line.find('/'), std::string::npos);
  EXPECT_EQ(line.find("alice"), std::string::npos);
  EXPECT_EQ(line.find("Bob"), std::string::npos);
  EXPECT_EQ(line.find("HOST_NAME"), std::string::npos);
  EXPECT_EQ(
    line,
    "[VIPLE-VR-COMPAT] outcome appid=12345 build=? os=win shim=opencomposite "
    "first=dual final=dual result=failed checks=valid_check-1 "
    "streamed=10 fps=- split=1000 gpus=2 pair=dual"
  );
}

TEST(VrCompatOutcome, ComputeMeanFps) {
  EXPECT_FALSE(vc::compute_mean_fps(0, 10000).has_value());
  EXPECT_FALSE(vc::compute_mean_fps(1, 10000).has_value());
  EXPECT_FALSE(vc::compute_mean_fps(144, 999).has_value());
  EXPECT_FALSE(vc::compute_mean_fps(10, -1).has_value());

  const auto f100 = vc::compute_mean_fps(101, 1000);
  ASSERT_TRUE(f100.has_value());
  EXPECT_NEAR(*f100, 100.0, 1e-6);

  // 144 fps × 38 s = 5472 intervals -> 5473 frames
  const auto f144 = vc::compute_mean_fps(5473, 38000);
  ASSERT_TRUE(f144.has_value());
  EXPECT_NEAR(*f144, 144.0, 1e-6);

  vc::outcome_t o;
  o.appid = 488310;
  o.build = "27246861";
  o.os = vc::os_e::win;
  o.shim = vc::shim_e::opencomposite;
  o.first = vc::step_e::dual;
  o.final = vc::step_e::dual;
  o.result = vc::result_e::ok;
  o.streamed_sec = 38;
  o.mean_fps = f144;
  o.split_permille = 409;
  o.gpus = 2;
  o.pair = vc::pair_e::single;
  EXPECT_NE(vc::format_outcome(o).find("fps=144.0"), std::string::npos);

  o.single_fps = 70.24;
  EXPECT_NE(vc::format_outcome(o).find(" pair=single single=70.2"), std::string::npos);
}
