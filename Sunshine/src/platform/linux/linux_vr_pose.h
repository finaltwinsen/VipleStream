/**
 * @file src/platform/linux/linux_vr_pose.h
 * @brief 把 client 回送的 OpenXR 頭部姿態寫進 /dev/shm/viple-palvr-pose（PalVRPoseV1）。
 */
#pragma once

#include <cstdint>

namespace platf::linux_vr {
  // 編排器進入 ACTIVE 時打開。0x5506 只有在這扇門開著時才寫檔。
  void set_tracking_open(bool open);
  bool tracking_is_open();

  // pos[3]、rot[4]（x,y,z,w）是 OpenXR。寫入前換成帕魯相機座標。frame_hint 用 sample_id。
  void publish_openxr_pose(const float pos[3], const float rot[4], uint32_t frame_hint);
}  // namespace platf::linux_vr
