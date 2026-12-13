/**
 * @file tests/unit/test_vr_palvr_hands.cpp
 * @brief §PALVR-HANDS P0：手的四元數相對頭的 yaw／pitch、盤點行、每秒最多一行。
 *
 * 角度的正負號對齊模擬頭盔 `--vr-puppet`（vrsynthetic.cpp：先 yaw 繞 +Y，再 pitch 繞 +X）。
 * 這裡把那組公式重寫一份當輸入，不 include client 的程式。
 */
#include "../tests_common.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#include <src/vr/vr_palvr_hands_core.h>

using vr::palvr_hands::aim_deg_t;
using vr::palvr_hands::aim_relative_deg;
using vr::palvr_hands::consider_emit;
using vr::palvr_hands::emit_state_t;
using vr::palvr_hands::format_hands_line;
using vr::palvr_hands::hands_snapshot_t;
using vr::palvr_hands::make_snapshot;
using vr::palvr_hands::snapshot_changed;

namespace {

  constexpr double k_pi = 3.14159265358979323846;
  constexpr double k_deg = k_pi / 180.0;

  /// 與 vrsynthetic.cpp 的 yprToQuat 相同：q = qYaw(+Y) * qPitch(+X) * qRoll(+Z)，x,y,z,w
  void puppet_quat(double yaw_deg, double pitch_deg, double roll_deg, float q[4]) {
    const double yaw = yaw_deg * k_deg;
    const double pitch = pitch_deg * k_deg;
    const double roll = roll_deg * k_deg;
    const double cy = std::cos(yaw * 0.5);
    const double sy = std::sin(yaw * 0.5);
    const double cp = std::cos(pitch * 0.5);
    const double sp = std::sin(pitch * 0.5);
    const double cr = std::cos(roll * 0.5);
    const double sr = std::sin(roll * 0.5);
    const double yx = cy * sp;
    const double yy = sy * cp;
    const double yz = -sy * sp;
    const double yw = cy * cp;
    q[0] = static_cast<float>(yx * cr + yy * sr);
    q[1] = static_cast<float>(yy * cr - yx * sr);
    q[2] = static_cast<float>(yz * cr + yw * sr);
    q[3] = static_cast<float>(yw * cr - yz * sr);
  }

  aim_deg_t aim_ypr(double head_yaw, double head_pitch, double hand_yaw, double hand_pitch, double hand_roll = 0.0) {
    float head[4];
    float hand[4];
    puppet_quat(head_yaw, head_pitch, 0.0, head);
    puppet_quat(hand_yaw, hand_pitch, hand_roll, hand);
    return aim_relative_deg(head, hand);
  }

  void set_pose(VIPLE_VR_POSE &pose, float x, float y, float z, const float rot[4]) {
    pose.pos[0] = x;
    pose.pos[1] = y;
    pose.pos[2] = z;
    std::memcpy(pose.rot, rot, sizeof pose.rot);
  }

  VIPLE_VR_TRACKING base_sample() {
    VIPLE_VR_TRACKING s {};
    s.version = VIPLE_VR_TRACKING_VERSION;
    s.flags = static_cast<uint8_t>(VIPLE_VR_TRK_HMD | VIPLE_VR_TRK_LEFT | VIPLE_VR_TRK_RIGHT);
    s.sampleId = 42;
    float ident[4];
    puppet_quat(0.0, 0.0, 0.0, ident);
    set_pose(s.pose[VIPLE_VR_POSE_HMD], 0.0f, 1.5f, 0.0f, ident);
    set_pose(s.pose[VIPLE_VR_POSE_LEFT], -0.25f, 1.5f, -0.5f, ident);
    set_pose(s.pose[VIPLE_VR_POSE_RIGHT], 0.25f, 1.25f, -0.5f, ident);
    for (int i = 0; i < 2; ++i) {
      s.input[i].flags = static_cast<uint8_t>(VIPLE_VR_CTRL_ACTIVE | VIPLE_VR_CTRL_FOCUSED);
      s.input[i].profile = VIPLE_VR_CTRL_PROFILE_FRAME;
    }
    return s;
  }

}  // namespace

TEST(PalvrHandsAim, PuppetYawPositiveIsLeft) {
  const aim_deg_t a = aim_ypr(0.0, 0.0, 90.0, 0.0);
  ASSERT_TRUE(a.ok);
  EXPECT_NEAR(a.yaw_deg, 90.0f, 0.05f);
  EXPECT_NEAR(a.pitch_deg, 0.0f, 0.05f);
  const aim_deg_t b = aim_ypr(0.0, 0.0, -90.0, 0.0);
  ASSERT_TRUE(b.ok);
  EXPECT_NEAR(b.yaw_deg, -90.0f, 0.05f);
}

TEST(PalvrHandsAim, PuppetPitchPositiveIsUp) {
  const aim_deg_t a = aim_ypr(0.0, 0.0, 0.0, 30.0);
  ASSERT_TRUE(a.ok);
  EXPECT_NEAR(a.yaw_deg, 0.0f, 0.05f);
  EXPECT_NEAR(a.pitch_deg, 30.0f, 0.05f);
  const aim_deg_t b = aim_ypr(0.0, 0.0, 0.0, -20.0);
  ASSERT_TRUE(b.ok);
  EXPECT_NEAR(b.pitch_deg, -20.0f, 0.05f);
}

TEST(PalvrHandsAim, SameYawAsHeadIsZero) {
  const aim_deg_t a = aim_ypr(30.0, 10.0, 30.0, 10.0);
  ASSERT_TRUE(a.ok);
  EXPECT_NEAR(a.yaw_deg, 0.0f, 0.05f);
  EXPECT_NEAR(a.pitch_deg, 0.0f, 0.05f);
  const aim_deg_t b = aim_ypr(30.0, 0.0, 90.0, 0.0);
  ASSERT_TRUE(b.ok);
  EXPECT_NEAR(b.yaw_deg, 60.0f, 0.05f);
}

TEST(PalvrHandsAim, WorldForwardWhenHeadYawedLeftIsNegative) {
  // 頭往左轉 30 度、手仍朝世界 -Z：相對頭是往右，yaw 為負
  const aim_deg_t a = aim_ypr(30.0, 0.0, 0.0, 0.0);
  ASSERT_TRUE(a.ok);
  EXPECT_NEAR(a.yaw_deg, -30.0f, 0.05f);
  EXPECT_NEAR(a.pitch_deg, 0.0f, 0.05f);
}

TEST(PalvrHandsAim, RollAroundForwardDoesNotChangeAim) {
  const aim_deg_t a = aim_ypr(0.0, 0.0, 0.0, 20.0, 80.0);
  ASSERT_TRUE(a.ok);
  EXPECT_NEAR(a.yaw_deg, 0.0f, 0.05f);
  EXPECT_NEAR(a.pitch_deg, 20.0f, 0.05f);
  const aim_deg_t b = aim_ypr(0.0, 0.0, 90.0, 0.0, 45.0);
  ASSERT_TRUE(b.ok);
  EXPECT_NEAR(b.yaw_deg, 90.0f, 0.05f);
  EXPECT_NEAR(b.pitch_deg, 0.0f, 0.05f);
}

TEST(PalvrHandsAim, MultiplyOrderIsInverseHeadTimesHand) {
  // 頭先 pitch 90（朝世界 +Y）、手 yaw 90（朝世界 -X）。
  // q_rel = inverse(頭) * 手 → 相對頭往左，yaw +90、pitch 0。
  // 若乘反成「手 * inverse(頭)」，同一組會變成 pitch -90，這個測試會失敗。
  const aim_deg_t a = aim_ypr(0.0, 90.0, 90.0, 0.0);
  ASSERT_TRUE(a.ok);
  EXPECT_NEAR(a.yaw_deg, 90.0f, 0.05f);
  EXPECT_NEAR(a.pitch_deg, 0.0f, 0.05f);

  // 頭 yaw 90（朝世界 -X）、手 pitch 90（朝世界 +Y）→ 相對頭往上。
  // pitch ±90 時 yaw 在極點，不鎖 yaw。
  const aim_deg_t b = aim_ypr(90.0, 0.0, 0.0, 90.0);
  ASSERT_TRUE(b.ok);
  EXPECT_NEAR(b.pitch_deg, 90.0f, 0.05f);
}

TEST(PalvrHandsAim, PitchNinetyRelativeToLevelHand) {
  // 頭朝正上方、手仍朝世界 -Z：相對頭是往下
  const aim_deg_t a = aim_ypr(0.0, 90.0, 0.0, 0.0);
  ASSERT_TRUE(a.ok);
  EXPECT_NEAR(a.pitch_deg, -90.0f, 0.05f);
  const aim_deg_t b = aim_ypr(0.0, 90.0, 0.0, 90.0);
  ASSERT_TRUE(b.ok);
  EXPECT_NEAR(b.yaw_deg, 0.0f, 0.05f);
  EXPECT_NEAR(b.pitch_deg, 0.0f, 0.05f);
}

TEST(PalvrHandsAim, NegatedQuaternionMatches) {
  float head[4];
  float hand[4];
  puppet_quat(15.0, -10.0, 0.0, head);
  puppet_quat(40.0, 25.0, 0.0, hand);
  const aim_deg_t a = aim_relative_deg(head, hand);
  float neg[4] = {-hand[0], -hand[1], -hand[2], -hand[3]};
  const aim_deg_t b = aim_relative_deg(head, neg);
  ASSERT_TRUE(a.ok);
  ASSERT_TRUE(b.ok);
  EXPECT_NEAR(a.yaw_deg, b.yaw_deg, 0.05f);
  EXPECT_NEAR(a.pitch_deg, b.pitch_deg, 0.05f);
}

TEST(PalvrHandsAim, ZeroAndNonFiniteAreNotAim) {
  const float ident[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  EXPECT_FALSE(aim_relative_deg(ident, zero).ok);
  EXPECT_FALSE(aim_relative_deg(zero, ident).ok);
  const float bad[4] = {0.0f, 0.0f, 0.0f, std::numeric_limits<float>::quiet_NaN()};
  EXPECT_FALSE(aim_relative_deg(ident, bad).ok);
  const float inf[4] = {0.0f, std::numeric_limits<float>::infinity(), 0.0f, 1.0f};
  EXPECT_FALSE(aim_relative_deg(inf, ident).ok);
}

TEST(PalvrHandsLine, GoldenRightATriggerStickAndYaw90) {
  VIPLE_VR_TRACKING s = base_sample();
  float yaw90[4];
  puppet_quat(90.0, 0.0, 0.0, yaw90);
  std::memcpy(s.pose[VIPLE_VR_POSE_RIGHT].rot, yaw90, sizeof yaw90);
  s.input[1].buttons = VIPLE_VR_BTN_A;
  s.input[1].trigger = 65535;
  s.input[1].stickX = 32767;
  s.input[1].stickY = -32768;
  const hands_snapshot_t snap = make_snapshot(s);
  ASSERT_TRUE(snap.hand[1].aim_ok);
  EXPECT_NEAR(snap.hand[1].yaw_deg, 90.0f, 0.05f);
  EXPECT_NEAR(snap.hand[1].pitch_deg, 0.0f, 0.05f);
  EXPECT_EQ(snap.xbox.rt, 255);
  EXPECT_EQ(snap.xbox.rx, 32767);
  EXPECT_EQ(snap.xbox.ry, -32768);
  const std::string line = format_hands_line(snap);
  EXPECT_EQ(
    line,
    "[VIPLE-PALVR] hands id=42 "
    "L act=1 trk=1 pos=-0.250,1.500,-0.500 yaw=0.0 pitch=0.0 trig=0.00 grip=0.00 stick=0,0 btn=0x00000000 "
    "R act=1 trk=1 pos=0.250,1.250,-0.500 yaw=90.0 pitch=0.0 trig=1.00 grip=0.00 stick=32767,-32768 btn=0x00000004 "
    "xbox A=1 B=0 X=0 Y=0 LB=0 RB=0 LT=0 RT=255 LS=0,0 RS=32767,-32768 "
    "L3=0 R3=0 DU=0 DD=0 DL=0 DR=0 Start=0 Back=0 xbtn=0x00001000");
}

TEST(PalvrHandsLine, InactiveHandDoesNotDriveXbox) {
  VIPLE_VR_TRACKING s = base_sample();
  s.input[1].flags = VIPLE_VR_CTRL_FOCUSED;  // 沒有 ACTIVE
  s.input[1].buttons = VIPLE_VR_BTN_A;
  s.input[1].trigger = 65535;
  s.input[1].stickX = 1000;
  const std::string line = format_hands_line(make_snapshot(s));
  EXPECT_NE(line.find("R act=0 trk=1"), std::string::npos);
  EXPECT_NE(line.find("btn=0x00000004"), std::string::npos);
  EXPECT_NE(line.find("trig=1.00"), std::string::npos);
  EXPECT_NE(line.find("xbox A=0 B=0 X=0 Y=0 LB=0 RB=0 LT=0 RT=0 LS=0,0 RS=0,0"), std::string::npos);
}

TEST(PalvrHandsLine, GripAnalogIsLoggedButNotMapped) {
  VIPLE_VR_TRACKING s = base_sample();
  s.input[1].grip = 65535;
  s.input[1].buttons = VIPLE_VR_BTN_GRIP;
  const std::string line = format_hands_line(make_snapshot(s));
  EXPECT_NE(line.find("grip=1.00"), std::string::npos);
  EXPECT_NE(line.find("xbox A=0 B=0 X=0 Y=0 LB=0 RB=0 LT=0 RT=0"), std::string::npos);
}

TEST(PalvrHandsLine, MissingPosePrintsNa) {
  VIPLE_VR_TRACKING s = base_sample();
  s.flags = static_cast<uint8_t>(VIPLE_VR_TRK_HMD | VIPLE_VR_TRK_LEFT);
  s.input[1].trigger = 65535;
  const std::string line = format_hands_line(make_snapshot(s));
  EXPECT_NE(line.find("R act=1 trk=0 pos=na yaw=na pitch=na"), std::string::npos);
  EXPECT_NE(line.find("RT=255"), std::string::npos);
}

TEST(PalvrHandsLine, PositionDoesNotChangeAim) {
  VIPLE_VR_TRACKING s = base_sample();
  float yaw90[4];
  puppet_quat(90.0, 0.0, 0.0, yaw90);
  std::memcpy(s.pose[VIPLE_VR_POSE_RIGHT].rot, yaw90, sizeof yaw90);
  const hands_snapshot_t a = make_snapshot(s);
  s.pose[VIPLE_VR_POSE_RIGHT].pos[0] += 1.0f;
  const hands_snapshot_t b = make_snapshot(s);
  EXPECT_NEAR(a.hand[1].yaw_deg, b.hand[1].yaw_deg, 0.001f);
  EXPECT_NEAR(a.hand[1].pitch_deg, b.hand[1].pitch_deg, 0.001f);
  EXPECT_TRUE(snapshot_changed(a, b));
}

TEST(PalvrHandsLine, FrameLeftAIsDpadDown) {
  VIPLE_VR_TRACKING s = base_sample();
  s.input[0].buttons = VIPLE_VR_BTN_A;
  const std::string line = format_hands_line(make_snapshot(s));
  EXPECT_NE(line.find("DD=1"), std::string::npos);
  EXPECT_NE(line.find("A=0"), std::string::npos);
  EXPECT_NE(line.find("xbtn=0x00000002"), std::string::npos);
}

TEST(PalvrHandsLine, BothThumbstickClicksDropL3R3) {
  VIPLE_VR_TRACKING s = base_sample();
  s.input[0].buttons = VIPLE_VR_BTN_THUMBSTICK;
  s.input[1].buttons = VIPLE_VR_BTN_THUMBSTICK;
  s.input[0].stickX = 100;
  s.input[1].stickX = -100;
  const std::string line = format_hands_line(make_snapshot(s));
  EXPECT_NE(line.find("LS=100,0 RS=-100,0"), std::string::npos);
  EXPECT_NE(line.find("L3=0 R3=0"), std::string::npos);
}

TEST(PalvrHandsChange, DeadbandIgnoresPuppetWobble) {
  VIPLE_VR_TRACKING s = base_sample();
  const hands_snapshot_t a = make_snapshot(s);
  s.pose[VIPLE_VR_POSE_RIGHT].pos[0] += 0.001f;  // 1 mm，低於 5 mm
  hands_snapshot_t b = make_snapshot(s);
  b.hand[1].yaw_deg = a.hand[1].yaw_deg + 0.4f;  // 低於 1 度
  b.hand[1].aim_ok = true;
  EXPECT_FALSE(snapshot_changed(a, b));

  b.hand[1].yaw_deg = a.hand[1].yaw_deg + 1.1f;
  EXPECT_TRUE(snapshot_changed(a, b));

  s = base_sample();
  s.pose[VIPLE_VR_POSE_LEFT].pos[2] += 0.006f;  // 6 mm
  EXPECT_TRUE(snapshot_changed(a, make_snapshot(s)));
}

TEST(PalvrHandsEmit, FirstThenQuietUntilChangeAndInterval) {
  VIPLE_VR_TRACKING s = base_sample();
  const hands_snapshot_t s0 = make_snapshot(s);
  emit_state_t st;
  auto d = consider_emit(st, s0, 0);
  EXPECT_TRUE(d.emit);
  st = d.next;

  d = consider_emit(st, s0, 500);
  EXPECT_FALSE(d.emit);
  st = d.next;

  s.input[1].buttons = VIPLE_VR_BTN_A;
  s.input[1].trigger = 65535;
  const hands_snapshot_t s1 = make_snapshot(s);
  d = consider_emit(st, s1, 999);
  EXPECT_FALSE(d.emit);  // 有變，但距上一行還不滿 1 秒
  st = d.next;

  d = consider_emit(st, s1, 1000);
  EXPECT_TRUE(d.emit);
  st = d.next;

  d = consider_emit(st, s1, 1900);
  EXPECT_FALSE(d.emit);  // 沒變，連續追蹤不補印
  EXPECT_EQ(d.next.last.hand[1].buttons, VIPLE_VR_BTN_A);
}

TEST(PalvrHandsEmit, GapWithoutSamplesPrintsOnce) {
  const hands_snapshot_t s0 = make_snapshot(base_sample());
  emit_state_t st;
  auto d = consider_emit(st, s0, 0);
  ASSERT_TRUE(d.emit);
  st = d.next;
  d = consider_emit(st, s0, 1000);
  EXPECT_TRUE(d.emit);  // 中間沒有樣本，新的一段即使沒變也印
  st = d.next;
  d = consider_emit(st, s0, 1500);
  EXPECT_FALSE(d.emit);
}

// ── §PALVR-HANDS P1：按住右手握把時用手的方向推右搖桿 X ──

namespace {
  VIPLE_VR_TRACKING hand_view_sample(double hand_yaw, double hand_pitch, bool grip_btn) {
    VIPLE_VR_TRACKING s = base_sample();
    float q[4];
    puppet_quat(hand_yaw, hand_pitch, 0.0, q);
    std::memcpy(s.pose[VIPLE_VR_POSE_RIGHT].rot, q, sizeof q);
    if (grip_btn) {
      s.input[1].buttons |= VIPLE_VR_BTN_GRIP;
    }
    return s;
  }
}  // namespace

TEST(PalvrHandsView, StickCurveDeadzoneSignAndSaturation) {
  using vr::padmode::hand_view_stick_x;
  EXPECT_EQ(hand_view_stick_x(0.0f), 0);
  EXPECT_EQ(hand_view_stick_x(12.0f), 0);
  EXPECT_EQ(hand_view_stick_x(-11.9f), 0);
  // 往左（yaw 正）＝搖桿 X 負；12～40 度線性
  EXPECT_EQ(hand_view_stick_x(26.0f), -16384);
  EXPECT_EQ(hand_view_stick_x(-26.0f), 16384);
  EXPECT_EQ(hand_view_stick_x(40.0f), -32767);
  EXPECT_EQ(hand_view_stick_x(-90.0f), 32767);
  EXPECT_EQ(hand_view_stick_x(std::numeric_limits<float>::quiet_NaN()), 0);
}

TEST(PalvrHandsView, NoClutchKeepsStick) {
  VIPLE_VR_TRACKING s = hand_view_sample(-30.0, 0.0, false);
  s.input[1].stickX = 1234;
  const hands_snapshot_t snap = make_snapshot(s);
  EXPECT_EQ(snap.xbox.rx, 1234);
}

TEST(PalvrHandsView, GripHeldTurnsByHandYaw) {
  // 手往右 30 度（yaw -30）→ 右搖桿 X 正：(30-12)/(40-12)*32767
  const hands_snapshot_t right = make_snapshot(hand_view_sample(-30.0, 0.0, true));
  EXPECT_NEAR(right.xbox.rx, 21064, 2);
  EXPECT_EQ(right.xbox.ry, 0);
  const hands_snapshot_t left = make_snapshot(hand_view_sample(60.0, 0.0, true));
  EXPECT_EQ(left.xbox.rx, -32767);
  // 握把只當離合器，不產生 Xbox 按鍵
  EXPECT_EQ(right.xbox.buttons, 0u);
  // 死區內送 0
  const hands_snapshot_t center = make_snapshot(hand_view_sample(8.0, 0.0, true));
  EXPECT_EQ(center.xbox.rx, 0);
}

TEST(PalvrHandsView, AnalogGripCountsAsClutch) {
  VIPLE_VR_TRACKING s = hand_view_sample(-30.0, 0.0, false);
  s.input[1].grip = 40000;
  EXPECT_GT(make_snapshot(s).xbox.rx, 20000);
  s.input[1].grip = 20000;
  EXPECT_EQ(make_snapshot(s).xbox.rx, 0);
}

TEST(PalvrHandsView, RealStickWins) {
  VIPLE_VR_TRACKING s = hand_view_sample(-30.0, 0.0, true);
  s.input[1].stickX = -20000;
  EXPECT_EQ(make_snapshot(s).xbox.rx, -20000);
  s.input[1].stickX = 0;
  s.input[1].stickY = 9000;  // 推上下也算在用搖桿
  const hands_snapshot_t snap = make_snapshot(s);
  EXPECT_EQ(snap.xbox.rx, 0);
  EXPECT_EQ(snap.xbox.ry, 9000);
  s.input[1].stickY = 3000;  // 死區內的搖桿雜訊：由手決定
  EXPECT_NEAR(make_snapshot(s).xbox.rx, 21064, 2);
}

TEST(PalvrHandsView, SteepPitchIsIgnored) {
  // 手指向下方（垂著）時 yaw 不可靠，不轉
  const hands_snapshot_t down = make_snapshot(hand_view_sample(-30.0, -70.0, true));
  EXPECT_EQ(down.xbox.rx, 0);
  const hands_snapshot_t ok = make_snapshot(hand_view_sample(-30.0, 40.0, true));
  EXPECT_GT(ok.xbox.rx, 20000);
}

TEST(PalvrHandsView, InactiveOrUntrackedHandDoesNothing) {
  VIPLE_VR_TRACKING s = hand_view_sample(-30.0, 0.0, true);
  s.input[1].flags = VIPLE_VR_CTRL_FOCUSED;
  EXPECT_EQ(make_snapshot(s).xbox.rx, 0);
  s = hand_view_sample(-30.0, 0.0, true);
  s.flags = static_cast<uint8_t>(VIPLE_VR_TRK_HMD | VIPLE_VR_TRK_LEFT);
  EXPECT_FALSE(vr::palvr_hands::right_hand_view(s).aim_ok);
  EXPECT_EQ(make_snapshot(s).xbox.rx, 0);
}

TEST(PalvrHandsView, HeadTurnIsRelative) {
  // 頭往左 30、手也往左 30：相對頭是 0 → 不轉（頭轉已經由 palvr 管）
  VIPLE_VR_TRACKING s = hand_view_sample(30.0, 0.0, true);
  float hq[4];
  puppet_quat(30.0, 0.0, 0.0, hq);
  std::memcpy(s.pose[VIPLE_VR_POSE_HMD].rot, hq, sizeof hq);
  EXPECT_EQ(make_snapshot(s).xbox.rx, 0);
}

// §REVIEW-1213 U024#1：極大但有限的座標不可讓 lround 溢位（未定義行為），一律印 na
TEST(PalvrHandsLine, HugeFinitePositionPrintsNa) {
  using vr::palvr_hands::format_milli;
  EXPECT_EQ(format_milli(1.2344f), "1.234");
  EXPECT_EQ(format_milli(-0.5f), "-0.500");
  EXPECT_EQ(format_milli(3.0e6f), "na");
  EXPECT_EQ(format_milli(-1.0e30f), "na");
  EXPECT_EQ(format_milli(3.4e38f), "na");
  EXPECT_EQ(format_milli(999999.0f), "999999.000");
}
