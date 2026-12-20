/**
 * @file tests/unit/test_vr_hud.cpp
 * @brief §VR-HUD（server 端）：STATS 2.1.28 欄位怎麼填（vr/vr_hud.h）、driver_status 新欄位的位移（vr_ipc_abi_table.h）。
 */
#include <cstring>
#include <gtest/gtest.h>
#include <src/vr/vr_hud.h>
#include <src/vr/vr_ipc_abi.h>
#include <src/vr/vr_ipc_abi_table.h>
#include <tools/linux_vr/common/viple_vr_ipc_proto.h>

namespace hud = vr::hud;

// 核對結論的值要和 layer 的定義一致（vr_hud.h 不 include layer 的標頭）
static_assert(hud::kVerifySame == (uint32_t) viple_vr_ipc::VerifyOutcome::Same);
static_assert(hud::kVerifyConverged == (uint32_t) viple_vr_ipc::VerifyOutcome::Converged);
static_assert(hud::kVerifySecondWrong == (uint32_t) viple_vr_ipc::VerifyOutcome::SecondWrong);

namespace {
  hud::fovea_in_t asked(int pct) {
    hud::fovea_in_t in;
    in.pcvr = true;
    in.asked_pct = pct;
    in.final_pct = 100;
    return in;
  }
}  // namespace

TEST(VrHud, FieldsDefaultToUnknown) {
  const hud::fields_t f;
  VIPLE_VR_TLV_STATS st;
  std::memset(&st, 0x5A, sizeof st);
  hud::apply(st, f);
  EXPECT_EQ(st.renderW, 0);
  EXPECT_EQ(st.renderH, 0);
  EXPECT_EQ(st.targetKbps, 0u);
  EXPECT_EQ(st.qpX10, 0);
  EXPECT_EQ(st.splitPermille, 0xFFFF);  // 0 是「分工 0%」
  EXPECT_EQ(st.gpuState, VIPLE_VR_GPU_UNKNOWN);
  EXPECT_EQ(st.gpuReason, 0);
  EXPECT_EQ(st.foveaState, VIPLE_VR_FOVEA_UNKNOWN);
  EXPECT_EQ(st.statusFlags, 0);
  EXPECT_EQ(hud::format_log(f), "render=? | fovea=? | gpu=? reason=0 split=? | target=? kbps qp=?");
}

TEST(VrHud, FoveaStateEveryCase) {
  hud::fovea_in_t in = asked(150);
  in.pcvr = false;
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_UNKNOWN);

  EXPECT_EQ(hud::fovea_state_of(asked(100)), VIPLE_VR_FOVEA_OFF_BY_CLIENT);
  EXPECT_EQ(hud::fovea_state_of(asked(0)), VIPLE_VR_FOVEA_OFF_BY_CLIENT);

  in = asked(150);
  in.direct_app = true;
  in.tiles_on = true;  // 直接提交的遊戲主機一律關，其他結果不看
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_OFF_HOST);

  in = asked(150);
  in.tiles_on = true;
  in.final_pct = 150;
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_TILES);

  in = asked(150);
  in.final_pct = 140;
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_CURVE);

  in = asked(150);
  in.plan_fovea_allowed = false;
  in.plan_client_cannot_show = true;
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_OFF_CLIENT_OLD);
  in.plan_client_cannot_show = false;  // Windows 開發用雙影像等：主機還不支援
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_OFF_HOST);

  in = asked(150);
  in.plan_tiles_only = true;
  in.host_tiles_off = true;
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_OFF_HOST);
  in.host_tiles_off = false;
  in.client_tiles_off = true;
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_OFF_BY_CLIENT);
  in.client_tiles_off = false;
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_OFF_RENDER);  // 只會分塊、兩邊都開著，卻沒有分塊＝渲染沒有比串流大

  in = asked(150);
  EXPECT_EQ(hud::fovea_state_of(in), VIPLE_VR_FOVEA_OFF_RENDER);
}

TEST(VrHud, GpuState) {
  hud::gpu_in_t in;
  EXPECT_EQ(hud::gpu_state_of(in).state, VIPLE_VR_GPU_UNKNOWN);
  in.pcvr = true;
  in.gpu_reason = VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU;
  EXPECT_EQ(hud::gpu_state_of(in).state, VIPLE_VR_GPU_ONE);
  EXPECT_EQ(hud::gpu_state_of(in).reason, VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU);
  in.stopped = true;  // 本來就一張卡：中途停分眼不適用
  EXPECT_EQ(hud::gpu_state_of(in).state, VIPLE_VR_GPU_ONE);
  in = {};
  in.pcvr = true;
  in.two_gpus = true;
  EXPECT_EQ(hud::gpu_state_of(in).state, VIPLE_VR_GPU_DUAL);
  EXPECT_EQ(hud::gpu_state_of(in).reason, 0);
  in.stopped = true;
  in.stop_reason = VIPLE_VR_DUAL_NOTICE_SECOND_GPU;
  EXPECT_EQ(hud::gpu_state_of(in).state, VIPLE_VR_GPU_DUAL_STOPPED);
  EXPECT_EQ(hud::gpu_state_of(in).reason, VIPLE_VR_DUAL_NOTICE_SECOND_GPU);
}

TEST(VrHud, RenderPickAndHold) {
  // 擷取到的 > driver 量到的 > 建議值；只有前兩者算量到
  auto r = hud::pick_render(1832, 1920, 1500, 1500, 2160, 2160);
  EXPECT_EQ(r.w, 1832);
  EXPECT_TRUE(r.measured);
  r = hud::pick_render(0, 0, 1513, 1600, 2160, 2160);
  EXPECT_EQ(r.w, 1513);
  EXPECT_TRUE(r.measured);
  r = hud::pick_render(0, 0, 0, 0, 2160, 2160);
  EXPECT_EQ(r.w, 2160);
  EXPECT_FALSE(r.measured);
  r = hud::pick_render(0, 0, 70000, 10, 0, 0);  // driver 寫的值超出範圍：不採用
  EXPECT_EQ(r.w, 0);
  EXPECT_FALSE(r.measured);
  EXPECT_FALSE(hud::render_size_ok(15, 100));
  EXPECT_FALSE(hud::render_size_ok(100, 8193));
  EXPECT_TRUE(hud::render_size_ok(16, 8192));

  hud::render_hold_t hold;
  EXPECT_EQ(hold.update({2000, 2000, true}).w, 2000);
  EXPECT_EQ(hold.update({2080, 2000, true}).w, 2000);  // 4%：不換
  EXPECT_EQ(hold.update({2110, 2000, true}).w, 2110);  // 5% 以上：換
  EXPECT_EQ(hold.update({2110, 2000, false}).measured, false);  // 種類變了立刻換
  EXPECT_EQ(hold.update({0, 0, false}).w, 0);  // 變成不知道立刻換

  // 打包：範圍外的當成沒有
  EXPECT_EQ(hud::live::pack(1832, 1920), (1832u << 16) | 1920u);
  EXPECT_EQ(hud::live::pack(0, 1920), 0u);
  EXPECT_EQ(hud::live::unpack_w(hud::live::pack(1832, 1920)), 1832u);
  EXPECT_EQ(hud::live::unpack_h(hud::live::pack(1832, 1920)), 1920u);
}

TEST(VrHud, EyesDifferNeedsTwoInARow) {
  hud::eyes_differ_t e;
  EXPECT_FALSE(e.on_result(hud::kVerifySecondWrong));
  EXPECT_FALSE(e.flag);
  EXPECT_TRUE(e.on_result(hud::kVerifySecondWrong));
  EXPECT_TRUE(e.flag);
  EXPECT_FALSE(e.on_result(hud::kVerifySecondWrong));  // 已經設了：沒改變
  EXPECT_FALSE(e.on_result((uint32_t) viple_vr_ipc::VerifyOutcome::Unsure));  // 其他結論不動
  EXPECT_TRUE(e.flag);
  EXPECT_TRUE(e.on_result(hud::kVerifyConverged));
  EXPECT_FALSE(e.flag);
  // 中間夾一次 Same 就從頭算
  EXPECT_FALSE(e.on_result(hud::kVerifySecondWrong));
  EXPECT_FALSE(e.on_result(hud::kVerifySame));
  EXPECT_FALSE(e.on_result(hud::kVerifySecondWrong));
  EXPECT_FALSE(e.flag);
}

TEST(VrHud, ConsistVerifyOnlyWhenItTurnsBad) {
  hud::consist_verify_t c;
  EXPECT_FALSE(c.want_verify(0));
  EXPECT_TRUE(c.want_verify(1));  // 變成 bad
  EXPECT_FALSE(c.want_verify(1));  // 同一段不一致的其他樣本
  EXPECT_FALSE(c.want_verify(1));
  EXPECT_TRUE(c.want_verify(2));  // 好過一陣子之後又變 bad
  EXPECT_FALSE(c.want_verify(0));  // 新的一場重新計數
  EXPECT_TRUE(c.want_verify(1));
}

TEST(VrHud, ConsistVerifyMixedBadSamples) {
  // §DUAL-VERIFY-MIXED：好壞交錯、沒有 warning，10 個樣本裡 3 個 bad 也要核對，60 秒內不重送
  hud::consist_verify_t c;
  EXPECT_FALSE(c.want_verify(0, 5, 2, 0.0));
  EXPECT_TRUE(c.want_verify(0, 10, 4, 10.0));
  EXPECT_FALSE(c.want_verify(0, 20, 8, 20.0));  // 離上次不到 60 秒
  EXPECT_TRUE(c.want_verify(0, 30, 12, 75.0));
  EXPECT_FALSE(c.want_verify(0, 40, 13, 140.0));  // 這 10 個只有 1 個 bad
  // 偶爾一個 bad 不送
  hud::consist_verify_t d;
  EXPECT_FALSE(d.want_verify(0, 10, 2, 100.0));
  EXPECT_FALSE(d.want_verify(0, 20, 4, 200.0));
}

TEST(VrHud, ConsistVerifyOnDrift) {
  // §DUAL-CONSIST-DRIFT：樣本都判 ok，但兩眼比這一場先前明顯不像（drifts 增加）也要核對
  hud::consist_verify_t c;
  EXPECT_FALSE(c.want_verify(0, 20, 0, 40.0, 0));
  EXPECT_TRUE(c.want_verify(0, 23, 0, 46.0, 1));
  EXPECT_STREQ(c.why, "the eyes look less alike than earlier in this session");
  EXPECT_FALSE(c.want_verify(0, 24, 0, 48.0, 1));  // 同一次只送一次
  EXPECT_TRUE(c.want_verify(0, 60, 0, 120.0, 2));
  // 剛因為別的原因請 layer 核對過（不到 60 秒）：這一次略過，也不會留到之後補送
  hud::consist_verify_t d;
  EXPECT_TRUE(d.want_verify(1, 10, 5, 20.0, 0));
  EXPECT_FALSE(d.want_verify(1, 15, 5, 30.0, 1));
  EXPECT_FALSE(d.want_verify(1, 60, 5, 120.0, 1));
  // 警告與變差同時出現：只送一次（原因是警告）
  hud::consist_verify_t e;
  EXPECT_TRUE(e.want_verify(1, 10, 5, 20.0, 1));
  EXPECT_STREQ(e.why, "several bad samples in a row");
  EXPECT_FALSE(e.want_verify(1, 11, 5, 22.0, 1));
  // 新的一場（計數歸零）重新開始
  EXPECT_FALSE(e.want_verify(0, 2, 0, 500.0, 0));
  EXPECT_TRUE(e.want_verify(0, 23, 0, 546.0, 1));
}

TEST(VrHud, Compose) {
  hud::stats_in_t in;
  in.gpu.pcvr = true;
  in.gpu.two_gpus = true;
  in.split_permille = 739;
  in.target_kbps = 120000;
  in.avg_qp_x100 = 2345;
  in.fovea_state = VIPLE_VR_FOVEA_TILES;
  in.render = {1832, 1920, true};
  in.eyes_differ = true;
  hud::fields_t f = hud::compose(in);
  EXPECT_EQ(f.gpu_state, VIPLE_VR_GPU_DUAL);
  EXPECT_EQ(f.split_permille, 739);
  EXPECT_EQ(f.target_kbps, 120000u);
  EXPECT_EQ(f.qp_x10, 235);
  EXPECT_EQ(f.fovea_state, VIPLE_VR_FOVEA_TILES);
  EXPECT_EQ(f.render_w, 1832);
  EXPECT_EQ(f.status_flags, VIPLE_VR_STATUS_F_RENDER_MEASURED | VIPLE_VR_STATUS_F_EYES_DIFFER);
  EXPECT_EQ(hud::format_log(f), "render=1832x1920(measured) | fovea=tiles | gpu=two reason=0 split=73.9% EYES-DIFFER | target=120000 kbps qp=23.5");

  // 一張卡：分工比例與右眼提示都不適用
  in.gpu.two_gpus = false;
  in.gpu.gpu_reason = VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED;
  in.render = {2160, 2160, false};
  f = hud::compose(in);
  EXPECT_EQ(f.gpu_state, VIPLE_VR_GPU_ONE);
  EXPECT_EQ(f.gpu_reason, VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED);
  EXPECT_EQ(f.split_permille, 0xFFFF);
  EXPECT_EQ(f.status_flags, 0);  // 建議值不設「量到」
  EXPECT_EQ(f.render_w, 2160);

  // 分工 0% 要寫成 0，不是不知道
  in.gpu.two_gpus = true;
  in.split_permille = 0;
  in.eyes_differ = false;
  EXPECT_EQ(hud::compose(in).split_permille, 0);
  in.split_permille = -1;
  EXPECT_EQ(hud::compose(in).split_permille, 0xFFFF);

  // 不知道的值
  hud::stats_in_t none;
  none.gpu.pcvr = true;
  none.target_kbps = 0;
  none.avg_qp_x100 = -1;
  f = hud::compose(none);
  EXPECT_EQ(f.target_kbps, 0u);
  EXPECT_EQ(f.qp_x10, 0);
  EXPECT_EQ(f.render_w, 0);
  EXPECT_EQ(f.status_flags, 0);
}

TEST(VrHud, DriverStatusSceneRenderOffsets) {
  // 結構大小與 ABI 版號不變：用的是原本 reserved1 的前 8 bytes
  EXPECT_EQ(sizeof(vripc_driver_status_t), 192u);
  EXPECT_EQ(offsetof(vripc_driver_status_t, scene_render_w), 176u);
  EXPECT_EQ(offsetof(vripc_driver_status_t, scene_render_h), 180u);
  EXPECT_EQ(offsetof(vripc_driver_status_t, reserved1), 184u);
  // ABI 表（建置時 --check 會擋下漏列）也有這兩欄，位移相同
  int found = 0;
  for (const auto &row : vripc_abi_table::k_rows) {
    if (std::strcmp(row.key, "off.vripc_driver_status_t.scene_render_w") == 0) {
      EXPECT_EQ(row.value, 176u);
      ++found;
    }
    if (std::strcmp(row.key, "off.vripc_driver_status_t.scene_render_h") == 0) {
      EXPECT_EQ(row.value, 180u);
      ++found;
    }
  }
  EXPECT_EQ(found, 2);
}
