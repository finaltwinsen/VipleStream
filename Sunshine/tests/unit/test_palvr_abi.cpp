/**
 * @file tests/unit/test_palvr_abi.cpp
 * @brief §PALVR 第 0 期：只測 palvr_abi.h 的版面與 seqlock。沒有 GPU、沒有管線。
 */
#include "../tests_common.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include <src/vr/palvr_barcode.h>

#if defined(_M_X64) || defined(__x86_64__)

  #include <src/vr/palvr_abi.h>
  #include <src/vr/vr_ipc_abi.h>

namespace {

  void write_pose(palvr_pose_slot_t *slot, uint64_t n, uint32_t sample_id) {
    palvr_pose_slot_t tmp;
    std::memset(&tmp, 0, sizeof(tmp));
    tmp.abi_version = PALVR_ABI_VERSION;
    tmp.sample_id = sample_id;
    tmp.seq_no = n + 1;
    tmp.head_rot[0] = (float) sample_id;
    tmp.head_rot[1] = (float) sample_id;
    tmp.head_rot[2] = (float) sample_id;
    tmp.head_rot[3] = 1.0f;
    tmp.head_pos[0] = (float) sample_id;
    palvr_seq_write_begin(&slot->seq, 2 * n + 1);
    std::memcpy(reinterpret_cast<char *>(slot) + sizeof(uint64_t), reinterpret_cast<const char *>(&tmp) + sizeof(uint64_t), sizeof(tmp) - sizeof(uint64_t));
    palvr_store_release_u64(&slot->seq, 2 * n + 2);
  }

  bool pose_consistent(const palvr_pose_slot_t &s) {
    if (s.sample_id == 0) {
      return false;
    }
    const float mark = (float) s.sample_id;
    return s.head_rot[0] == mark && s.head_rot[1] == mark && s.head_rot[2] == mark && s.head_rot[3] == 1.0f && s.head_pos[0] == mark;
  }

  void write_frame(palvr_frame_desc_t *slot, uint64_t frame_seq, uint32_t sample_id) {
    palvr_frame_desc_t tmp;
    std::memset(&tmp, 0, sizeof(tmp));
    tmp.frame_seq = frame_seq;
    tmp.sample_id = sample_id;
    tmp.render_rot[0] = (float) sample_id;
    tmp.render_rot[1] = (float) sample_id;
    tmp.render_rot[2] = (float) sample_id;
    tmp.render_rot[3] = 1.0f;
    tmp.render_pos[0] = (float) sample_id;
    tmp.present_ticks = (int64_t) frame_seq;
    const uint64_t n = frame_seq - 1;
    palvr_seq_write_begin(&slot->seq, 2 * n + 1);
    std::memcpy(reinterpret_cast<char *>(slot) + sizeof(uint64_t), reinterpret_cast<const char *>(&tmp) + sizeof(uint64_t), sizeof(tmp) - sizeof(uint64_t));
    palvr_store_release_u64(&slot->seq, 2 * n + 2);
  }

  bool frame_consistent(const palvr_frame_desc_t &s) {
    if (s.sample_id == 0 || s.frame_seq == 0) {
      return false;
    }
    const float mark = (float) s.sample_id;
    return s.render_rot[0] == mark && s.render_rot[1] == mark && s.render_rot[2] == mark && s.render_rot[3] == 1.0f && s.render_pos[0] == mark && s.present_ticks == (int64_t) s.frame_seq;
  }

}  // namespace

TEST(PalvrAbi, SizesAndOffsets) {
  EXPECT_EQ(sizeof(palvr_pose_slot_t), 192u);
  EXPECT_EQ(offsetof(palvr_pose_slot_t, head_pos), 40u);
  EXPECT_EQ(offsetof(palvr_pose_slot_t, fov_tan), 92u);
  EXPECT_EQ(offsetof(palvr_pose_slot_t, eye_to_head_x), 128u);
  EXPECT_EQ(offsetof(palvr_pose_slot_t, reserved1), 152u);

  EXPECT_EQ(sizeof(palvr_frame_desc_t), 192u);
  EXPECT_EQ(offsetof(palvr_frame_desc_t, render_pos), 48u);
  EXPECT_EQ(offsetof(palvr_frame_desc_t, present_ticks), 128u);
  EXPECT_EQ(offsetof(palvr_frame_desc_t, engine_frame_seq), 144u);
  EXPECT_EQ(offsetof(palvr_frame_desc_t, reserved), 168u);

  EXPECT_EQ(offsetof(palvr_shm_t, server), 0u);
  EXPECT_EQ(offsetof(palvr_shm_t, writer), 64u);
  EXPECT_EQ(offsetof(palvr_shm_t, poses), 128u);
  EXPECT_EQ(offsetof(palvr_shm_t, frames), 1728u);
  EXPECT_EQ(offsetof(palvr_shm_t, consume), 3328u);
  EXPECT_EQ(sizeof(palvr_shm_t), 3392u);
  EXPECT_LE(sizeof(palvr_shm_t), PALVR_SHM_SECTION_SIZE);

  EXPECT_EQ(sizeof(palvr_textures_t), 96u);
  EXPECT_EQ(PALVR_MAGIC_PIPE, 0x52564C50u);
  EXPECT_EQ(PALVR_MAGIC_SHM, 0x48564C50u);
  EXPECT_EQ(PALVR_FRM_POSE_VALID, 0x01u);
  EXPECT_EQ(PALVR_FRM_ECHO_MATCHED, 0x02u);
  EXPECT_EQ(PALVR_REJ_ADAPTER_MISMATCH, VRIPC_REJ_ADAPTER_MISMATCH);
  EXPECT_EQ(PALVR_REJ_IDENTITY, VRIPC_REJ_IDENTITY);
  EXPECT_EQ(PALVR_REJ_TEXTURE_INVALID, VRIPC_REJ_TEXTURE_INVALID);
  EXPECT_EQ(PALVR_BYE_NORMAL, VRIPC_BYE_NORMAL);
  EXPECT_EQ(PALVR_BYE_DEVICE_LOST, VRIPC_BYE_DEVICE_LOST);
  EXPECT_EQ(PALVR_BYE_PROTOCOL_ERROR, VRIPC_BYE_PROTOCOL_ERROR);
  EXPECT_EQ(PALVR_FRM_POSE_VALID, VRIPC_FRM_POSE_VALID);
  EXPECT_EQ(PALVR_FRM_ECHO_MATCHED, VRIPC_FRM_ECHO_MATCHED);
  EXPECT_EQ(PALVR_FRM_POSE_FALLBACK, VRIPC_FRM_POSE_FALLBACK);
  EXPECT_EQ(PALVR_FRM_REPEATED, VRIPC_FRM_REPEATED);
  // 0x10 是線上的 POS_RELATIVE。沒有姿態的旗標必須留在低 8 bit 外面，才不會被抄進 0x81。
  EXPECT_EQ(PALVR_FRM_POSE_NONE, 0x200u);
  EXPECT_EQ(PALVR_FRM_POSE_NONE & 0xFFu, 0u);
}

TEST(PalvrAbi, OddSeqIsNotASuccessfulRead) {
  palvr_pose_slot_t slot;
  std::memset(&slot, 0, sizeof(slot));
  slot.sample_id = 1;
  slot.head_rot[0] = 1.0f;
  palvr_seq_write_begin(&slot.seq, 1);
  slot.sample_id = 2;
  slot.head_rot[0] = 99.0f;

  palvr_pose_slot_t out;
  std::memset(&out, 0, sizeof(out));
  EXPECT_EQ(palvr_seq_read(&slot.seq, &out, &slot, sizeof(out)), 0);

  slot.sample_id = 2;
  slot.head_rot[0] = 2.0f;
  slot.head_rot[1] = 2.0f;
  slot.head_rot[2] = 2.0f;
  slot.head_rot[3] = 1.0f;
  slot.head_pos[0] = 2.0f;
  palvr_store_release_u64(&slot.seq, 2);
  EXPECT_EQ(palvr_seq_read(&slot.seq, &out, &slot, sizeof(out)), 1);
  EXPECT_TRUE(pose_consistent(out));
  EXPECT_EQ(out.sample_id, 2u);
  EXPECT_FLOAT_EQ(out.head_rot[0], 2.0f);
}

TEST(PalvrAbi, PoseAndFrameSeqlockDoNotMixFields) {
  palvr_pose_slot_t pose;
  palvr_frame_desc_t frame;
  std::memset(&pose, 0, sizeof(pose));
  std::memset(&frame, 0, sizeof(frame));

  uint64_t pose_ok = 0;
  uint64_t frame_ok = 0;
  uint64_t pose_bad = 0;
  uint64_t frame_bad = 0;

  std::thread writer([&] {
    for (uint32_t i = 1; i <= 4000; ++i) {
      write_pose(&pose, i - 1, i);
      write_frame(&frame, i, i);
    }
  });

  std::thread reader([&] {
    uint32_t pose_seen = 0;
    uint32_t frame_seen = 0;
    while (pose_seen < 4000 || frame_seen < 4000) {
      palvr_pose_slot_t p;
      if (palvr_seq_read(&pose.seq, &p, &pose, sizeof(p)) && p.sample_id != 0) {
        if (!pose_consistent(p)) {
          ++pose_bad;
        } else {
          ++pose_ok;
          if (p.sample_id > pose_seen) {
            pose_seen = p.sample_id;
          }
        }
      }
      palvr_frame_desc_t f;
      if (palvr_seq_read(&frame.seq, &f, &frame, sizeof(f)) && f.sample_id != 0) {
        if (!frame_consistent(f)) {
          ++frame_bad;
        } else {
          ++frame_ok;
          if (f.frame_seq > frame_seen) {
            frame_seen = (uint32_t) f.frame_seq;
          }
        }
      }
    }
  });

  writer.join();
  reader.join();

  EXPECT_EQ(pose_bad, 0u);
  EXPECT_EQ(frame_bad, 0u);
  EXPECT_GT(pose_ok, 0u);
  EXPECT_GT(frame_ok, 0u);
}

TEST(PalvrBarcode, BarcodeQuatRoundTrip) {
  const double yaw = 0.5 * 3.14159265358979323846 / 180.0;
  const float rot[4] = {
    0.0f,
    static_cast<float>(std::sin(yaw * 0.5)),
    0.0f,
    static_cast<float>(std::cos(yaw * 0.5)),
  };
  int16_t expect[4] = {};
  palvr::barcode::quantize_quat(rot, expect);

  constexpr int eye = 64;
  constexpr int pitch = eye * 4;
  std::vector<uint8_t> left(static_cast<size_t>(pitch) * eye);
  std::vector<uint8_t> right(left.size());
  palvr::barcode::fill_eye(left.data(), pitch, eye, eye, 0, 0x12345678u, 42u, rot);
  palvr::barcode::fill_eye(right.data(), pitch, eye, eye, 1, 0x12345678u, 42u, rot);
  const auto dl = palvr::barcode::decode_eye(left.data(), pitch);
  const auto dr = palvr::barcode::decode_eye(right.data(), pitch);
  EXPECT_TRUE(dl.ok);
  EXPECT_TRUE(dr.ok);
  EXPECT_TRUE(dl.quat_ok);
  EXPECT_TRUE(dr.quat_ok);
  EXPECT_EQ(dl.eye, 0u);
  EXPECT_EQ(dr.eye, 1u);
  EXPECT_EQ(dl.frame_lo, 0x12345678u);
  EXPECT_EQ(dr.frame_lo, 0x12345678u);
  EXPECT_EQ(dl.sample_id, 42u);
  EXPECT_EQ(dr.sample_id, 42u);
  EXPECT_TRUE(palvr::barcode::quat_quant_close(dl.quat, expect));
  EXPECT_TRUE(palvr::barcode::quat_quant_close(dr.quat, expect));
  for (int i = 0; i < 4; ++i) {
    const int d = static_cast<int>(dl.quat[i]) - static_cast<int>(expect[i]);
    EXPECT_LE(d, 1);
    EXPECT_GE(d, -1);
  }
}

TEST(PalvrBarcode, BarcodeCoreStillDecodesWithQuat) {
  const float rot[4] = {0.1f, -0.2f, 0.3f, 0.9f};
  uint8_t payload[palvr::barcode::k_payload_bytes] = {};
  palvr::barcode::pack_payload(payload, 1, 99u, 7u, rot);
  EXPECT_EQ(payload[0], palvr::barcode::k_magic);
  EXPECT_EQ(payload[1], 1u);
  uint8_t core = 0;
  for (int i = 0; i < palvr::barcode::k_core_bytes - 1; ++i) {
    core = static_cast<uint8_t>(core ^ payload[i]);
  }
  EXPECT_EQ(payload[palvr::barcode::k_core_bytes - 1], core);
  const uint8_t saved = payload[11];
  payload[11] = static_cast<uint8_t>(payload[11] ^ 0xFFu);
  uint8_t core_after = 0;
  for (int i = 0; i < palvr::barcode::k_core_bytes - 1; ++i) {
    core_after = static_cast<uint8_t>(core_after ^ payload[i]);
  }
  EXPECT_EQ(payload[10], core_after);
  payload[11] = saved;
  uint8_t qx = 0;
  for (int i = 0; i < palvr::barcode::k_quat_bytes; ++i) {
    qx = static_cast<uint8_t>(qx ^ payload[palvr::barcode::k_core_bytes + i]);
  }
  EXPECT_EQ(payload[palvr::barcode::k_payload_bytes - 1], qx);
  EXPECT_EQ(palvr::barcode::k_payload_bytes, 20);
  EXPECT_EQ(palvr::barcode::k_rows, 10);
  EXPECT_EQ(palvr::barcode::k_grid_h, 22);

  int16_t ident[4] = {};
  palvr::barcode::quantize_quat(nullptr, ident);
  EXPECT_EQ(ident[0], 0);
  EXPECT_EQ(ident[1], 0);
  EXPECT_EQ(ident[2], 0);
  EXPECT_EQ(ident[3], 32767);
}

TEST(PalvrBarcode, BarcodeQuatToleranceOneStep) {
  const int16_t a[4] = {0, 1, -2, 32767};
  int16_t b[4] = {1, 0, -1, 32766};
  EXPECT_TRUE(palvr::barcode::quat_quant_close(a, b));
  b[0] = 2;
  EXPECT_FALSE(palvr::barcode::quat_quant_close(a, b));
}

// §PALVR-EYE-AUTO／§PALVR-VIEW-TOGGLE：reserved_u32 的編法（palvr.dll 端照同一套解碼）
TEST(PalvrAbi, PackReservedLayout) {
  const uint32_t v = palvr_pack_reserved(1440, 1440, 3);
  EXPECT_EQ(v >> 31, 1u);
  EXPECT_EQ((v >> 24) & 0xFu, 3u);
  EXPECT_EQ(((v >> 12) & 0xFFFu) * 2u, 1440u);
  EXPECT_EQ((v & 0xFFFu) * 2u, 1440u);
  // 計數只取 4 位元，繞回不影響尺寸
  const uint32_t w = palvr_pack_reserved(2304, 2160, 17);
  EXPECT_EQ((w >> 24) & 0xFu, 1u);
  EXPECT_EQ(((w >> 12) & 0xFFFu) * 2u, 2304u);
  EXPECT_EQ((w & 0xFFFu) * 2u, 2160u);
  // 沒有尺寸（或超出 12 位元）時尺寸欄位為 0，計數與標記仍在
  const uint32_t z = palvr_pack_reserved(0, 0, 5);
  EXPECT_EQ(z & 0xFFFFFFu, 0u);
  EXPECT_EQ((z >> 24) & 0xFu, 5u);
  EXPECT_EQ(palvr_pack_reserved(9000, 1000, 0) & 0xFFFFFFu, 0u);
}

#else

TEST(PalvrAbi, SkippedOnNonX64) {
  GTEST_SKIP() << "palvr_abi.h is x64 only";
}

#endif
