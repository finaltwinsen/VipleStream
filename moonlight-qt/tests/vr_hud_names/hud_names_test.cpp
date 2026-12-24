// §VR-HUD：vr_hud.h 的狀態名稱與 format_log 欄位（server 每 10 秒一行 [VIPLE-VR-HUD]）。
#include "src/vr/vr_hud.h"

#include <cstdio>
#include <string>

using namespace vr::hud;

static int g_Fail = 0;

#define CHECK_STR(got, want)                                             \
  do {                                                                   \
    const std::string g = (got);                                         \
    const std::string w = (want);                                        \
    if (g != w) {                                                        \
      std::printf("FAIL %s:%d: %s -> \"%s\", expected \"%s\"\n",         \
                  __FILE__, __LINE__, #got, g.c_str(), w.c_str());       \
      ++g_Fail;                                                          \
    }                                                                    \
  } while (0)

int main() {
  CHECK_STR(gpu_state_name(VIPLE_VR_GPU_ONE), "one");
  CHECK_STR(gpu_state_name(VIPLE_VR_GPU_DUAL), "two");
  CHECK_STR(gpu_state_name(VIPLE_VR_GPU_DUAL_STOPPED), "changed-to-one");
  CHECK_STR(gpu_state_name(VIPLE_VR_GPU_UNKNOWN), "?");
  CHECK_STR(gpu_state_name(0xFE), "?");

  CHECK_STR(fovea_state_name(VIPLE_VR_FOVEA_OFF_BY_CLIENT), "off");
  CHECK_STR(fovea_state_name(VIPLE_VR_FOVEA_TILES), "tiles");
  CHECK_STR(fovea_state_name(VIPLE_VR_FOVEA_CURVE), "curve");
  CHECK_STR(fovea_state_name(VIPLE_VR_FOVEA_OFF_RENDER), "not-active(render-not-above-stream)");
  CHECK_STR(fovea_state_name(VIPLE_VR_FOVEA_OFF_HOST), "not-active(host)");
  CHECK_STR(fovea_state_name(VIPLE_VR_FOVEA_OFF_CLIENT_OLD), "not-active(client-too-old)");
  CHECK_STR(fovea_state_name(VIPLE_VR_FOVEA_UNKNOWN), "?");
  CHECK_STR(fovea_state_name(0xFE), "?");

  // format_log：未知值、建議解析度與退成一張卡的原因都要照固定欄位印出
  fields_t f;
  f.gpu_state = VIPLE_VR_GPU_DUAL_STOPPED;
  f.gpu_reason = 7;
  f.fovea_state = VIPLE_VR_FOVEA_OFF_CLIENT_OLD;
  CHECK_STR(format_log(f),
            "render=? | fovea=not-active(client-too-old) | gpu=changed-to-one reason=7 split=? | target=? kbps qp=?");

  f.render_w = 2160;
  f.render_h = 2024;
  f.status_flags = 0;
  f.gpu_state = VIPLE_VR_GPU_ONE;
  f.gpu_reason = 0;
  f.fovea_state = VIPLE_VR_FOVEA_OFF_RENDER;
  f.split_permille = 0xFFFF;
  CHECK_STR(format_log(f),
            "render=2160x2024(suggested) | fovea=not-active(render-not-above-stream) | gpu=one reason=0 split=? | target=? kbps qp=?");

  f.render_w = 1728;
  f.render_h = 1728;
  f.status_flags = VIPLE_VR_STATUS_F_RENDER_MEASURED;
  f.fovea_state = VIPLE_VR_FOVEA_OFF_HOST;
  f.split_permille = 0;
  f.target_kbps = 32000;
  f.qp_x10 = 205;
  CHECK_STR(format_log(f),
            "render=1728x1728(measured) | fovea=not-active(host) | gpu=one reason=0 split=0.0% | target=32000 kbps qp=20.5");

  if (g_Fail != 0) {
    std::printf("FAILED: %d\n", g_Fail);
    return 1;
  }
  std::printf("PASS: HUD names and log fields\n");
  return 0;
}
