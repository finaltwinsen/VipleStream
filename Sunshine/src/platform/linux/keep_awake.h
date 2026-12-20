/**
 * @file src/platform/linux/keep_awake.h
 * @brief §MEDIA-AWAKE／§STREAM-AWAKE：Linux 非阻塞擋住閒置自動睡眠（見 keep_awake.cpp）。
 */
#pragma once

namespace platf::linux_keep_awake {
  /// §MEDIA-AWAKE／§STREAM-AWAKE：非阻塞要求擋住閒置自動睡眠，到期自動放掉。
  void keep_awake(int minutes);
}  // namespace platf::linux_keep_awake
