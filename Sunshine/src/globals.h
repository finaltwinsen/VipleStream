/**
 * @file globals.h
 * @brief Declarations for globally accessible variables and functions.
 */
#pragma once

// local includes
#include "entry_handler.h"
#include "thread_pool.h"

/**
 * @brief A thread pool for processing tasks.
 */
extern thread_pool_util::ThreadPool task_pool;

/**
 * @brief A boolean flag to indicate whether the cursor should be displayed.
 */
extern bool display_cursor;

#ifdef _WIN32
  // Declare global singleton used for NVIDIA control panel modifications
  #include "platform/windows/nvprefs/nvprefs_interface.h"

/**
 * @brief A global singleton used for NVIDIA control panel modifications.
 */
extern nvprefs::nvprefs_interface nvprefs_instance;
#endif

/**
 * @brief Handles process-wide communication.
 */
namespace mail {
#define MAIL(x) \
  constexpr auto x = std::string_view { \
    #x \
  }

  /**
   * @brief A process-wide communication mechanism.
   */
  extern safe::mail_t man;

  // Global mail
  MAIL(shutdown);
  MAIL(broadcast_shutdown);
  MAIL(video_packets);
  MAIL(audio_packets);
  MAIL(switch_display);

  // Local mail
  MAIL(touch_port);
  MAIL(idr);
  MAIL(invalidate_ref_frames);
  MAIL(gamepad_feedback);
  MAIL(hdr);
  MAIL(bitrate_change);  // VipleStream: adaptive bitrate (kbps)
  MAIL(fps_change);      // VipleStream: dynamic FPS change from client
  MAIL(view_phase);      // §VIEW-PHASE: client 回報 pacer 等待（0x5515）
  MAIL(vr_refresh);      // VipleStream 2.0 §VR: LOSS → 開一波 intra refresh（值 = wave 長度，幀）
  MAIL(audio_status);    // VipleStream §AUD-MON: 擷取健康狀態（audio::status_e），control 執行緒轉給 client
  MAIL(capture_status);  // VipleStream §SRV-LIMIT: 2D 擷取／編碼 10 秒判定（cap_verdict::status_t），control 執行緒以 0x5511 轉給 client
#undef MAIL

}  // namespace mail
