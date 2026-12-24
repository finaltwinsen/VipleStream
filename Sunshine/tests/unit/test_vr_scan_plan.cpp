/**
 * @file tests/unit/test_vr_scan_plan.cpp
 * @brief §VR-SCAN-BACKGROUND：開場介面掃描要沿用、背景掃還是先掃（src/vr/vr_scan_plan.h）。
 */
#include <gtest/gtest.h>

#include <src/vr/vr_scan_plan.h>

using namespace vr::scan_plan;

namespace {
  record_t rec(std::string verdict, std::string buildid = "100", std::string ver = "2.1.203", bool has = true) {
    record_t r;
    r.has_record = has;
    r.scan_verdict = std::move(verdict);
    r.scan_buildid = std::move(buildid);
    r.scan_server_version = std::move(ver);
    return r;
  }
}  // namespace

TEST(VrScanPlanTest, NoRecordOrNoScanIsBefore) {
  EXPECT_EQ(choose({}, "100", "2.1.203"), action_e::before);
  EXPECT_EQ(choose(rec("", "100", "2.1.203"), "100", "2.1.203"), action_e::before);
  EXPECT_EQ(choose(rec("ok", "100", "2.1.203", false), "100", "2.1.203"), action_e::before);
  EXPECT_EQ(std::string(action_name(action_e::before)), "before");
}

TEST(VrScanPlanTest, SameBuildAndServerReusesEvenUnsupported) {
  EXPECT_EQ(choose(rec("ok"), "100", "2.1.203"), action_e::reuse);
  EXPECT_EQ(choose(rec("unsupported"), "100", "2.1.203"), action_e::reuse);
  EXPECT_EQ(choose(rec("unknown"), "100", "2.1.203"), action_e::reuse);
  EXPECT_EQ(std::string(action_name(action_e::reuse)), "reuse");
}

TEST(VrScanPlanTest, OldBuildOrServerNonUnsupportedGoesBackground) {
  EXPECT_EQ(choose(rec("ok", "099", "2.1.203"), "100", "2.1.203"), action_e::background);
  EXPECT_EQ(choose(rec("ok", "100", "2.1.202"), "100", "2.1.203"), action_e::background);
  EXPECT_EQ(choose(rec("unknown", "099", "2.1.203"), "100", "2.1.203"), action_e::background);
  EXPECT_EQ(choose(rec("not_openvr", "100", "2.1.202"), "100", "2.1.203"), action_e::background);
  // 舊紀錄沒有 build 號（移轉來的）但掃過且不是 unsupported：一樣先開、背景再掃
  EXPECT_EQ(choose(rec("ok", "", "2.1.203"), "100", "2.1.203"), action_e::background);
  EXPECT_EQ(std::string(action_name(action_e::background)), "background");
}

TEST(VrScanPlanTest, OldUnsupportedStaysBefore) {
  EXPECT_EQ(choose(rec("unsupported", "099", "2.1.203"), "100", "2.1.203"), action_e::before);
  EXPECT_EQ(choose(rec("unsupported", "100", "2.1.202"), "100", "2.1.203"), action_e::before);
  EXPECT_EQ(choose(rec("unsupported", "", "2.1.203"), "100", "2.1.203"), action_e::before);
}

TEST(VrScanPlanTest, UnknownCurrentBuildCannotReuseButCanGoBackground) {
  EXPECT_EQ(choose(rec("ok", "100", "2.1.203"), "", "2.1.203"), action_e::background);
  EXPECT_EQ(choose(rec("unsupported", "100", "2.1.203"), "", "2.1.203"), action_e::before);
  // 沒版號可沿用：不能算 reuse
  EXPECT_NE(choose(rec("ok", "", "2.1.203"), "", "2.1.203"), action_e::reuse);
}
