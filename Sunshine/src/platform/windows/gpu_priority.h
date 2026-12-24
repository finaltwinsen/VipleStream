/**
 * @file src/platform/windows/gpu_priority.h
 * @brief VipleStream 2.0 §VR-GPU-PRIO：行程的 GPU 排程優先權（D3DKMTSetProcessSchedulingPriorityClass）由這裡統一設定。
 *
 * 這個等級是整個行程的，要設它的有兩處：桌面擷取的初始化（display_base.cpp，包含編碼器探測）與 VR 擷取期間
 * （display_vr.cpp、display_linux_vr.cpp）。以前各設各的：VR 擷取中途有人探測桌面編碼器，就把這一場的值蓋掉，
 * 之後 VR 結束時又蓋回去。現在的規則：
 *   - 桌面只登記「依設定該有的值」（set_base）；沒有 VR 擷取時立刻套用，有的話等它結束再套用
 *   - VR 擷取期間的值由 capture_scope 決定（多個同時存在時聽最新的那個），最後一個解構時還原成登記的值
 * capture_scope 是區域變數，擷取迴圈不管從哪裡離開都會還原。
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

// local includes
#include "src/vr/vr_gpu_prio_auto.h"

namespace platf::gpu_prio {

  using ::vr::gpu_prio::level_e;
  using ::vr::gpu_prio::path_e;

  /// REALTIME 與 IDXGIDevice::SetGPUThreadPriority(7) 需要的權限（SE_INC_BASE_PRIORITY_NAME）
  void enable_privilege();

  enum class base_e {
    applied,
    deferred,  ///< VR 擷取正在用自己的值，結束時才套用
    failed,
    unavailable,  ///< gdi32 沒有這個函式
  };

  /// 桌面擷取要的值
  base_e set_base(level_e level);

  struct adapter_id_t {
    uint32_t luid_low = 0;
    int32_t luid_high = 0;
    uint32_t vendor = 0;
  };

  /// 硬體加速 GPU 排程（HAGS）。Windows 是每張卡各自一個開關
  enum class hags_e {
    disabled,
    enabled,
    unknown,  ///< 查不到（舊驅動、舊系統）：決定等級時當成關著
  };

  hags_e query_hags(const adapter_id_t &adapter);
  const char *hags_name(hags_e hags);

  /**
   * @brief §REVIEW-1224 P4v-2：這台主機每張實體顯示卡的 HAGS 狀態各印一行，一個行程只印一次。
   *
   * 以前只印桌面擷取用的那張。雙顯卡時另一張開著，log 看不出來，但 REALTIME 能不能用、停頓怎麼解讀都跟它有關。
   */
  void log_hags_once();

  /**
   * @brief VR 擷取期間的 GPU 優先權；建構與解構、tick() 都在擷取執行緒。
   *
   * vr_gpu_priority = high：整段用 HIGH。realtime（預設）：設定允許 REALTIME 時用 REALTIME，NVIDIA 顯示卡再依
   * 逐幀時間自動決定要不要降（§VR-GPU-PRIO-AUTO，vr_gpu_prio_auto.h）；硬體加速 GPU 排程開著而且
   * nvenc_realtime_hags 關著時整段用 HIGH。
   */
  class capture_scope {
  public:
    /**
     * @param shape   影像大小、幀率、格式（上一場量到的時間能不能拿來比）
     * @param adapter 擷取所在的那張卡；沒有給＝自家 runtime 路徑，看這台主機全部的顯示卡
     */
    capture_scope(path_e path, const std::string &shape, std::optional<adapter_id_t> adapter = std::nullopt);
    ~capture_scope();

    capture_scope(const capture_scope &) = delete;
    capture_scope &operator=(const capture_scope &) = delete;

    /// 擷取迴圈每圈呼叫；實際每 100 ms 做一次
    void tick() {
      if (const auto now = std::chrono::steady_clock::now(); now >= next_) {
        next_ = now + std::chrono::milliseconds(100);
        evaluate(now);
      }
    }

  private:
    void evaluate(std::chrono::steady_clock::time_point now);

    uint64_t id_ = 0;
    std::chrono::steady_clock::time_point next_ {};
  };

}  // namespace platf::gpu_prio
