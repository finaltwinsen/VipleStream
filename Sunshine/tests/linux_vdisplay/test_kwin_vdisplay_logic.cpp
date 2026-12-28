/**
 * @file tests/linux_vdisplay/test_kwin_vdisplay_logic.cpp
 * @brief §LINUX-VDISP：虛擬螢幕的純邏輯（kscreen-doctor -j 解析、標記檔、恢復決策、模式核對、輸入外框）。
 */
#include <algorithm>

#include <gtest/gtest.h>

#include "src/platform/linux/kwin_vdisplay_logic.h"

using namespace kwin_vdisplay::logic;

namespace {
  // 實機（KWin 6.8.4）的 kscreen-doctor -j 輸出縮減版：兩台實體螢幕，模式編號是字串
  const char *k_two_physical = R"({
    "outputs": [
      {"id": 1, "name": "HDMI-A-4", "enabled": true, "connected": true, "currentModeId": "1",
       "pos": {"x": 1920, "y": 0}, "priority": 2, "scale": 1, "size": {"width": 720, "height": 480},
       "modes": [{"id": "1", "name": "720x480@60", "refreshRate": 59.94, "size": {"width": 720, "height": 480}},
                 {"id": "2", "name": "1920x1080@60", "refreshRate": 59.94, "size": {"width": 1920, "height": 1080}}]},
      {"id": 2, "name": "HDMI-A-1", "enabled": true, "connected": true, "currentModeId": "22",
       "pos": {"x": 0, "y": 0}, "priority": 1, "scale": 1, "size": {"width": 1920, "height": 1080},
       "modes": [{"id": "20", "name": "1920x1080@60", "refreshRate": 60, "size": {"width": 1920, "height": 1080}},
                 {"id": "21", "name": "1920x1080@120", "refreshRate": 119.88, "size": {"width": 1920, "height": 1080}},
                 {"id": "22", "name": "1920x1080@120", "refreshRate": 120.0, "size": {"width": 1920, "height": 1080}}]}
    ],
    "screen": {}
  })";

  // 串流中：虛擬螢幕開著、兩台實體關著；KWin 重編了模式編號（22 → 25）
  const char *k_streaming = R"({
    "outputs": [
      {"id": 1, "name": "Virtual-VipleStream", "enabled": true, "connected": true, "currentModeId": "3",
       "pos": {"x": 0, "y": 0}, "priority": 1, "scale": 1,
       "modes": [{"id": "1", "refreshRate": 60, "size": {"width": 2560, "height": 1440}},
                 {"id": "3", "refreshRate": 119.88, "size": {"width": 2560, "height": 1440}}]},
      {"id": 2, "name": "HDMI-A-4", "enabled": false, "connected": true, "currentModeId": "4",
       "pos": {"x": 1920, "y": 0}, "priority": 3, "scale": 1,
       "modes": [{"id": "4", "refreshRate": 59.94, "size": {"width": 720, "height": 480}}]},
      {"id": 3, "name": "HDMI-A-1", "enabled": false, "connected": true, "currentModeId": "25",
       "pos": {"x": 0, "y": 0}, "priority": 2, "scale": 1,
       "modes": [{"id": "23", "refreshRate": 60, "size": {"width": 1920, "height": 1080}},
                 {"id": "24", "refreshRate": 119.88, "size": {"width": 1920, "height": 1080}},
                 {"id": "25", "refreshRate": 120.0, "size": {"width": 1920, "height": 1080}}]}
    ]
  })";

  std::vector<output_t> parse(const char *j) {
    auto o = parse_kscreen_json(j);
    EXPECT_TRUE(o.has_value());
    return o ? *o : std::vector<output_t> {};
  }

  bool has(const std::vector<std::string> &v, const std::string &s) {
    return std::find(v.begin(), v.end(), s) != v.end();
  }
}  // namespace

TEST(KwinVdisplayLogic, ParsesKscreenJson) {
  auto outs = parse(k_two_physical);
  ASSERT_EQ(outs.size(), 2u);
  const auto *a1 = find_output(outs, "HDMI-A-1");
  ASSERT_NE(a1, nullptr);
  EXPECT_TRUE(a1->enabled);
  EXPECT_EQ(a1->mode_id, "22");
  EXPECT_EQ(a1->width, 1920);
  EXPECT_EQ(a1->height, 1080);
  EXPECT_DOUBLE_EQ(a1->hz, 120.0);
  EXPECT_EQ(a1->priority, 1);
  EXPECT_EQ(a1->modes.size(), 3u);
  const auto *a4 = find_output(outs, "HDMI-A-4");
  ASSERT_NE(a4, nullptr);
  EXPECT_EQ(a4->x, 1920);
  EXPECT_FALSE(is_virtual(*a4));
}

TEST(KwinVdisplayLogic, VirtualOutputWithoutEnabledKeyCountsAsOn) {
  // 實機：KWin 的虛擬輸出不支援停用，kscreen-doctor -j 沒有 "enabled" 這個欄位
  const char *j = R"({"outputs": [
    {"id": 1, "name": "Virtual-VipleStream", "connected": true, "currentModeId": "1", "pos": {"x": 0, "y": 0}, "priority": 1, "scale": 1,
     "modes": [{"id": "1", "refreshRate": 60, "size": {"width": 1920, "height": 1080}}]},
    {"id": 2, "name": "HDMI-A-1", "enabled": false, "connected": true, "currentModeId": "25", "pos": {"x": 0, "y": 0}, "priority": 2, "scale": 1,
     "modes": [{"id": "25", "refreshRate": 120.0, "size": {"width": 1920, "height": 1080}}]}]})";
  auto outs = parse(j);
  const auto *v = find_output(outs, virtual_output_name());
  ASSERT_NE(v, nullptr);
  EXPECT_TRUE(v->enabled);
  EXPECT_TRUE(exclusive_ok(outs, virtual_output_name()));
  EXPECT_TRUE(exclusive_args(outs, virtual_output_name()).empty());
  EXPECT_TRUE(virtual_geometry(outs, virtual_output_name()).has_value());
}

TEST(KwinVdisplayLogic, RejectsGarbage) {
  std::string err;
  EXPECT_FALSE(parse_kscreen_json("not json", &err).has_value());
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(parse_kscreen_json(R"({"screen":{}})").has_value());
}

TEST(KwinVdisplayLogic, RefreshMatchingTolerance) {
  EXPECT_TRUE(refresh_matches(119.88, 120.0));  // CVT reduced
  EXPECT_TRUE(refresh_matches(60.0, 60.0));
  EXPECT_TRUE(refresh_matches(59.94, 60.0));
  EXPECT_FALSE(refresh_matches(60.0, 120.0));
  EXPECT_FALSE(refresh_matches(100.0, 120.0));
  EXPECT_FALSE(refresh_matches(0.0, 60.0));
}

TEST(KwinVdisplayLogic, FindModePicksClosestRefresh) {
  auto outs = parse(k_two_physical);
  const auto *a1 = find_output(outs, "HDMI-A-1");
  ASSERT_NE(a1, nullptr);
  EXPECT_EQ(find_mode(*a1, 1920, 1080, 120.0).value_or(""), "22");
  EXPECT_EQ(find_mode(*a1, 1920, 1080, 119.88).value_or(""), "21");
  EXPECT_EQ(find_mode(*a1, 1920, 1080, 60.0).value_or(""), "20");
  EXPECT_FALSE(find_mode(*a1, 2560, 1440, 60.0).has_value());
  EXPECT_FALSE(find_mode(*a1, 1920, 1080, 144.0).has_value());
}

TEST(KwinVdisplayLogic, CustomModeArg) {
  EXPECT_EQ(custom_mode_arg("Virtual-VipleStream", 2560, 1440, 120.0), "output.Virtual-VipleStream.addCustomMode.2560.1440.120000.reduced");
  EXPECT_EQ(custom_mode_arg("Virtual-VipleStream", 1920, 1080, 59.94), "output.Virtual-VipleStream.addCustomMode.1920.1080.59940.reduced");
}

TEST(KwinVdisplayLogic, MarkerRoundTripSkipsVirtual) {
  auto outs = parse(k_streaming);
  auto m = snapshot(outs, 4242, 1700000000);
  ASSERT_EQ(m.outputs.size(), 2u);  // 虛擬輸出不記
  for (const auto &s : m.outputs) {
    EXPECT_FALSE(s.name.starts_with("Virtual-"));
  }
  auto text = serialize_marker(m);
  auto back = parse_marker(text);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->pid, 4242);
  EXPECT_EQ(back->created, 1700000000);
  ASSERT_EQ(back->outputs.size(), 2u);
  EXPECT_EQ(back->outputs[1].name, "HDMI-A-1");
  EXPECT_EQ(back->outputs[1].width, 1920);
  EXPECT_DOUBLE_EQ(back->outputs[1].hz, 120.0);
  EXPECT_FALSE(back->outputs[1].enabled);
}

TEST(KwinVdisplayLogic, MarkerRejectsBadInput) {
  EXPECT_FALSE(parse_marker("").has_value());
  EXPECT_FALSE(parse_marker(R"({"version":2,"outputs":[]})").has_value());
  EXPECT_FALSE(parse_marker(R"({"version":1})").has_value());
}

TEST(KwinVdisplayLogic, NothingToRestoreWhenUnchanged) {
  auto before = parse(k_two_physical);
  auto m = snapshot(before, 1, 0);
  EXPECT_TRUE(marker_has_enabled_output(m));
  EXPECT_TRUE(restore_args(m, before).empty());
  EXPECT_TRUE(restored(m, before));
}

TEST(KwinVdisplayLogic, RestoreReenablesWithRenumberedModes) {
  auto before = parse(k_two_physical);
  auto m = snapshot(before, 1, 0);
  auto during = parse(k_streaming);
  EXPECT_FALSE(restored(m, during));
  auto args = restore_args(m, during);
  EXPECT_TRUE(has(args, "output.HDMI-A-1.enable"));
  EXPECT_TRUE(has(args, "output.HDMI-A-4.enable"));
  // 目前模式 25 是 1920x1080@120，和原本相同：不帶 mode
  for (const auto &a : args) {
    EXPECT_EQ(a.find(".mode."), std::string::npos) << a;
  }
  EXPECT_TRUE(has(args, "output.HDMI-A-1.priority.1"));
  EXPECT_TRUE(has(args, "output.HDMI-A-4.priority.2"));
  // 位置原本就一樣
  EXPECT_FALSE(has(args, "output.HDMI-A-4.position.1920,0"));
}

TEST(KwinVdisplayLogic, RestoreChangesModeByIdFromCurrentList) {
  auto before = parse(k_two_physical);
  auto m = snapshot(before, 1, 0);
  auto during = parse(k_streaming);
  // 假設 KWin 把 HDMI-A-1 換成 60 Hz（編號 23）
  for (auto &o : during) {
    if (o.name == "HDMI-A-1") {
      o.mode_id = "23";
      o.hz = 60.0;
      o.enabled = true;
      o.priority = 1;
    }
  }
  auto args = restore_args(m, during);
  EXPECT_TRUE(has(args, "output.HDMI-A-1.mode.25")) << "should map 1920x1080@120 to the current id";
}

TEST(KwinVdisplayLogic, RestoreNeverDisablesAndSkipsUnplugged) {
  auto before = parse(k_two_physical);
  auto m = snapshot(before, 1, 0);
  m.outputs[0].enabled = false;  // HDMI-A-4 原本是關的
  auto during = parse(k_streaming);
  during.erase(std::remove_if(during.begin(), during.end(), [](const output_t &o) {
                 return o.name == "HDMI-A-1";
               }),
               during.end());  // HDMI-A-1 拔掉了
  auto args = restore_args(m, during);
  EXPECT_TRUE(args.empty());
  for (const auto &a : args) {
    EXPECT_EQ(a.find(".disable"), std::string::npos);
  }
  EXPECT_TRUE(restored(m, during));  // 沒有可恢復的對象
}

TEST(KwinVdisplayLogic, RestoredRequiresAnEnabledOutput) {
  auto before = parse(k_two_physical);
  auto m = snapshot(before, 1, 0);
  auto during = parse(k_streaming);
  EXPECT_FALSE(restored(m, during));
}

TEST(KwinVdisplayLogic, WatchdogArgsCoverEnabledPhysicalOnly) {
  auto before = parse(k_two_physical);
  auto m = snapshot(before, 1, 0);
  auto args = watchdog_args(m);
  EXPECT_TRUE(has(args, "output.HDMI-A-1.enable"));
  EXPECT_TRUE(has(args, "output.HDMI-A-1.position.0,0"));
  EXPECT_TRUE(has(args, "output.HDMI-A-1.priority.1"));
  EXPECT_TRUE(has(args, "output.HDMI-A-4.enable"));
  EXPECT_TRUE(has(args, "output.HDMI-A-4.position.1920,0"));
  for (const auto &a : args) {
    EXPECT_EQ(a.find("Virtual-"), std::string::npos);
    EXPECT_EQ(a.find(".mode."), std::string::npos);
  }
  m.outputs.clear();
  EXPECT_TRUE(watchdog_args(m).empty());
  EXPECT_FALSE(marker_has_enabled_output(m));
}

TEST(KwinVdisplayLogic, ExclusiveArgsAndCheck) {
  auto outs = parse(k_two_physical);
  output_t v;
  v.id = 3;
  v.name = virtual_output_name();
  v.enabled = true;
  v.connected = true;
  v.width = 1920;
  v.height = 1080;
  v.hz = 60.0;
  v.x = 2640;
  v.priority = 3;
  outs.push_back(v);
  EXPECT_FALSE(exclusive_ok(outs, v.name));
  auto args = exclusive_args(outs, v.name);
  EXPECT_TRUE(has(args, "output.Virtual-VipleStream.priority.1"));
  EXPECT_TRUE(has(args, "output.Virtual-VipleStream.position.0,0"));
  EXPECT_TRUE(has(args, "output.HDMI-A-1.disable"));
  EXPECT_TRUE(has(args, "output.HDMI-A-4.disable"));

  auto during = parse(k_streaming);
  EXPECT_TRUE(exclusive_ok(during, virtual_output_name()));
  EXPECT_TRUE(exclusive_args(during, virtual_output_name()).empty());
  EXPECT_TRUE(exclusive_args(during, "Virtual-Missing").empty());
}

TEST(KwinVdisplayLogic, GeometryWhenAlone) {
  auto during = parse(k_streaming);
  auto g = virtual_geometry(during, virtual_output_name());
  ASSERT_TRUE(g.has_value());
  EXPECT_EQ(g->offset_x, 0);
  EXPECT_EQ(g->offset_y, 0);
  EXPECT_EQ(g->env_width, 2560);
  EXPECT_EQ(g->env_height, 1440);
  EXPECT_EQ(g->width, 2560);
}

TEST(KwinVdisplayLogic, GeometryWithPhysicalStillOn) {
  // 沒能停用實體螢幕時：虛擬螢幕在右邊（2640,0），外框含三台
  auto outs = parse(k_two_physical);
  output_t v;
  v.name = virtual_output_name();
  v.enabled = v.connected = true;
  v.width = 1920;
  v.height = 1080;
  v.x = 2640;
  outs.push_back(v);
  auto g = virtual_geometry(outs, v.name);
  ASSERT_TRUE(g.has_value());
  EXPECT_EQ(g->offset_x, 2640);
  EXPECT_EQ(g->env_width, 4560);
  EXPECT_EQ(g->env_height, 1080);
}

TEST(KwinVdisplayLogic, GeometryHonoursScaleAndNegativeOrigin) {
  std::vector<output_t> outs(2);
  outs[0].name = "DP-1";
  outs[0].enabled = outs[0].connected = true;
  outs[0].width = 3840;
  outs[0].height = 2160;
  outs[0].scale = 2.0;
  outs[0].x = -1920;
  outs[1].name = virtual_output_name();
  outs[1].enabled = outs[1].connected = true;
  outs[1].width = 1920;
  outs[1].height = 1080;
  auto g = virtual_geometry(outs, outs[1].name);
  ASSERT_TRUE(g.has_value());
  EXPECT_EQ(g->offset_x, 1920);
  EXPECT_EQ(g->env_width, 3840);
  EXPECT_EQ(g->env_height, 1080);
  outs[1].enabled = false;
  EXPECT_FALSE(virtual_geometry(outs, outs[1].name).has_value());
}

TEST(KwinVdisplayLogic, RequestedHz) {
  EXPECT_DOUBLE_EQ(requested_hz(60, 0), 60.0);
  EXPECT_DOUBLE_EQ(requested_hz(60, 5994), 59.94);
  EXPECT_DOUBLE_EQ(requested_hz(0, 0), 60.0);
}

TEST(KwinVdisplayLogic, DisplayHzLeavesRoomForServerAssistedRateChanges) {
  EXPECT_DOUBLE_EQ(display_hz(40, 0, true), 120.0);
  EXPECT_DOUBLE_EQ(display_hz(30, 3000, true), 90.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true), 60.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, false, true), 120.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, false, false), 60.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, true, true), 180.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, true, true), 180.0);
  EXPECT_DOUBLE_EQ(display_hz(60, 0, false, true), 60.0);
  EXPECT_DOUBLE_EQ(display_hz(40, 0, false), 40.0);
}

TEST(KwinVdisplayLogic, AssumedLayoutForAsyncSetup) {
  // 背景建立好、只剩虛擬螢幕：和假設相同，直接接上
  auto during = parse(k_streaming);
  auto g = virtual_geometry(during, virtual_output_name());
  ASSERT_TRUE(g.has_value());
  EXPECT_TRUE(matches_assumed_layout(*g, 2560, 1440));
  // client 要的大小不同（模式沒改成）
  EXPECT_FALSE(matches_assumed_layout(*g, 1920, 1080));
  // 實體螢幕沒關掉：虛擬螢幕在右邊、外框較大
  auto outs = parse(k_two_physical);
  output_t v;
  v.name = virtual_output_name();
  v.enabled = v.connected = true;
  v.width = 1920;
  v.height = 1080;
  v.x = 2640;
  outs.push_back(v);
  auto g2 = virtual_geometry(outs, v.name);
  ASSERT_TRUE(g2.has_value());
  EXPECT_FALSE(matches_assumed_layout(*g2, 1920, 1080));
}
