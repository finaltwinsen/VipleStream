// SPDX-License-Identifier: GPL-3.0-only
// 雙卡 layer 擷取環尺寸／格式決策（純函式，可供單元測試獨立引入）
#pragma once

#include <cstdint>

enum class MpRingAction : uint8_t {
  Copy = 0,
  BlitScale = 1,
  Rebuild = 2,
  Skip = 3,
};

inline constexpr uint32_t kMpRingStableFrames = 30u;
inline constexpr uint32_t kMpRingImmediateRebuilds = 2u;
inline constexpr uint64_t kMpRingRebuildCooldownNs = 10000000000ull;
inline constexpr uint64_t kMpCapReconnectDelayNs = 500000000ull;

// ── 擷取環配不出來（§DUAL-BFAIL-RING，12-18）────────────────────────────
/// 第二張卡配擷取環時記憶體不足，常常只是遊戲剛載入、瞬間吃滿（host 12-18 Hellsweeper：6 GB 的卡第一次 VkResult -2、
/// 1 秒後重試就成功），第一次就判故障會白白退回一張卡。要連續配不出來這麼久、而且失敗夠多次才算；
/// 還沒送出過畫面（遊戲還在載入）放寬到 30 秒，送過之後維持 10 秒。DEVICE_LOST 照樣當場判
inline constexpr uint64_t kRingOomFaultNs = 10000000000ull;
inline constexpr uint64_t kRingOomStartupFaultNs = 30000000000ull;
inline constexpr uint32_t kRingOomFaultFails = 5;
/// r 是 VkResult 的值（這個標頭不 include Vulkan，單元測試也用得到）：-1 OUT_OF_HOST_MEMORY、-2 OUT_OF_DEVICE_MEMORY、-4 DEVICE_LOST
/// had_frame：這一場是否已送出過畫面（false＝仍在載入，等待門檻放寬到 30 秒）
inline constexpr bool ring_fail_is_fault(int32_t r, uint32_t fails, uint64_t since_first_ns, bool had_frame = true) {
  if (r == -4) return true;
  if (r != -1 && r != -2) return false;
  const uint64_t lim = had_frame ? kRingOomFaultNs : kRingOomStartupFaultNs;
  return fails >= kRingOomFaultFails && since_first_ns >= lim;
}

enum class MpCapResetKind : uint8_t {
  Disconnect = 0,
  PlannedRebuild = 1,
  SplitStop = 2,  ///< §DUAL-BFAIL：停分眼，右眼的擷取搬到第一張卡（兩條連線都是自己關的，不是對方斷線）
};

struct MpCapResetPolicy {
  uint64_t reconnect_delay_ns = 0;
  bool count_disconnect = false;
};

/**
 * @brief 決定重置雙卡擷取連線後的重連延遲與是否計入斷線次數。
 *
 * 計畫內重建擷取環時不沿用 0.5 秒延遲（下一幀立即重連），也不計入斷線；
 * 停分眼（SplitStop）同樣是自己關的連線，
 * 每等一刻頭盔就多停一刻，也立即重連；實際斷線才維持 0.5 秒重連延遲並計入斷線次數。
 */
inline constexpr MpCapResetPolicy mp_cap_reset_policy(MpCapResetKind kind) {
  if (kind != MpCapResetKind::Disconnect) {
    return {0ull, false};
  }
  return {kMpCapReconnectDelayNs, true};
}

// 計畫內重建的第一次連線一定立即（mp_cap_reset 把 reconnect_at 設成 0）；連不上時再給幾次
// 不用等 0.5 秒的機會，讓 server 把舊連線收完。前 3 次失敗後才退回 0.5 秒，避免一直空轉。
inline constexpr uint32_t kMpPlannedRebuildImmediateRetries = 3u;

/**
 * @brief 雙卡擷取連線失敗後的重連延遲。
 *
 * @param kind 這次重置的原因（計畫內重建／真的斷線）
 * @param failed_attempts 這次重置以來已經失敗幾次（0＝還沒試過）
 */
inline constexpr uint64_t mp_reconnect_retry_delay_ns(MpCapResetKind kind, uint32_t failed_attempts) {
  if (kind != MpCapResetKind::Disconnect && failed_attempts <= kMpPlannedRebuildImmediateRetries) {
    return 0ull;
  }
  return kMpCapReconnectDelayNs;
}

/**
 * @brief 雙卡擷取連線（重）連時 log 用的原因。
 *
 * @param kind 最近一次重置的原因
 * @param connects_before 這次之前已經連上過幾次（0＝場次的第一次連線，還沒有「重」連）
 */
inline constexpr const char *mp_cap_connect_reason_name(MpCapResetKind kind, uint64_t connects_before) {
  if (connects_before == 0) {
    return "首次連線";
  }
  return kind == MpCapResetKind::PlannedRebuild ? "計畫內重建" : kind == MpCapResetKind::SplitStop ? "停分眼後重連" : "斷線後重連";
}

inline constexpr uint32_t kMpScaleLeaveFrames = 30u;
inline constexpr uint64_t kMpScaleLogIntervalNs = 10000000000ull;
inline constexpr uint32_t kMpRectJitterPeriod1 = 7u;
inline constexpr uint32_t kMpRectJitterPeriod2 = 45u;

inline constexpr uint32_t kVkFormatUndefined = 0u;
inline constexpr uint32_t kVkFormatR8G8B8A8Unorm = 37u;
inline constexpr uint32_t kVkFormatR8G8B8A8Srgb = 43u;
inline constexpr uint32_t kVkFormatB8G8R8A8Unorm = 44u;
inline constexpr uint32_t kVkFormatB8G8R8A8Srgb = 50u;

/**
 * @brief 決定 BlitScale 時需不需要 sRGB 暫存圖，以及暫存圖的 VkFormat。
 *
 * 來源為 8 位元 sRGB（B8G8R8A8_SRGB／R8G8B8A8_SRGB）且擷取環為 8 位元 UNORM 時，
 * 必須先 blit 進通道順序與擷取環一致的 sRGB 暫存圖（讓硬體重新編碼回 sRGB），再用 vkCmdCopyImage
 * 逐位元複製進擷取環，避免直接 blit 到 UNORM 造成畫面偏暗。不需要時回傳 VK_FORMAT_UNDEFINED（0）。
 */
inline constexpr uint32_t mp_scale_tmp_format(uint32_t src_fmt, uint32_t ring_fmt) {
  const bool src_srgb = (src_fmt == kVkFormatR8G8B8A8Srgb) || (src_fmt == kVkFormatB8G8R8A8Srgb);
  if (!src_srgb) {
    return kVkFormatUndefined;
  }
  if (ring_fmt == kVkFormatB8G8R8A8Unorm) {
    return kVkFormatB8G8R8A8Srgb;
  }
  if (ring_fmt == kVkFormatR8G8B8A8Unorm) {
    return kVkFormatR8G8B8A8Srgb;
  }
  return kVkFormatUndefined;
}

/**
 * @brief 決定目前這幀要如何處理雙卡擷取環。
 *
 * @param ring_w 現有擷取環寬度（0 表示尚未建環）
 * @param ring_h 現有擷取環高度（0 表示尚未建環）
 * @param ring_fmt 現有擷取環格式（VkFormat 數值）
 * @param rect_w 本幀來源矩形寬度
 * @param rect_h 本幀來源矩形高度
 * @param fmt 本幀希望使用的擷取環格式（VkFormat 數值）
 * @param stable_frames 新尺寸／格式已連續維持幾幀
 * @param rebuilds_done 目前已重建次數
 * @param ns_since_last_rebuild 距離上次重建經過的奈秒數
 * @param blit_ok 來源與擷取環在對應顯示卡上是否都支援 blit
 */
inline MpRingAction mp_ring_action(uint32_t ring_w, uint32_t ring_h, uint32_t ring_fmt,
                                   uint32_t rect_w, uint32_t rect_h, uint32_t fmt,
                                   uint32_t stable_frames, uint32_t rebuilds_done,
                                   uint64_t ns_since_last_rebuild, bool blit_ok) {
  if (rect_w == 0 || rect_h == 0) {
    return MpRingAction::Skip;
  }
  if (ring_w == 0 || ring_h == 0) {
    return MpRingAction::Rebuild;
  }
  if (ring_w == rect_w && ring_h == rect_h && ring_fmt == fmt) {
    return MpRingAction::Copy;
  }
  const bool rate_ok = (rebuilds_done < kMpRingImmediateRebuilds) ||
                       (ns_since_last_rebuild >= kMpRingRebuildCooldownNs);
  if (stable_frames >= kMpRingStableFrames && rate_ok) {
    return MpRingAction::Rebuild;
  }
  return blit_ok ? MpRingAction::BlitScale : MpRingAction::Skip;
}

/**
 * @brief 縮放模式每 10 秒摘要的統計資料。
 */
struct MpScaleSummary {
  uint64_t window_ns = 0;
  uint64_t scale_frames = 0;
  uint64_t copy_frames = 0;
  uint64_t enters = 0;
  uint64_t leaves = 0;
  uint32_t min_w = 0;
  uint32_t min_h = 0;
  uint32_t max_w = 0;
  uint32_t max_h = 0;
  uint64_t total_scale_frames = 0;
};

/**
 * @brief 縮放模式 log 狀態機單幀回傳結果，指示這一幀應印出哪些行。
 */
struct MpScaleLogResult {
  bool log_enter = false;
  bool log_leave = false;
  bool log_summary = false;
  uint64_t leave_total_scale_frames = 0;
  MpScaleSummary summary {};
};

/**
 * @brief 雙卡擷取縮放模式的 log 狀態機（純結構，含離開遲滯、牆上時鐘摘要與進入／離開限流）。
 */
struct MpScaleLog {
  bool active = false;
  uint32_t copy_streak = 0;
  uint64_t total_scale_frames = 0;
  bool has_summary = false;
  uint64_t summary_ns = 0;
  bool has_enter_log = false;
  uint64_t last_enter_log_ns = 0;
  bool has_leave_log = false;
  uint64_t last_leave_log_ns = 0;
  bool has_activity = false;
  uint64_t last_activity_ns = 0;
  uint64_t win_scale_frames = 0;
  uint64_t win_copy_frames = 0;
  uint64_t win_enters = 0;
  uint64_t win_leaves = 0;
  uint32_t min_w = 0;
  uint32_t min_h = 0;
  uint32_t max_w = 0;
  uint32_t max_h = 0;

  static bool elapsed(uint64_t now_ns, uint64_t since_ns) {
    return now_ns >= since_ns && (now_ns - since_ns >= kMpScaleLogIntervalNs);
  }

  void note_size(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) {
      return;
    }
    if (min_w == 0 || w < min_w) {
      min_w = w;
    }
    if (min_h == 0 || h < min_h) {
      min_h = h;
    }
    if (w > max_w) {
      max_w = w;
    }
    if (h > max_h) {
      max_h = h;
    }
  }

  MpScaleSummary make_summary(uint64_t now_ns) const {
    return {
      now_ns >= summary_ns ? (now_ns - summary_ns) : 0,
      win_scale_frames,
      win_copy_frames,
      win_enters,
      win_leaves,
      min_w,
      min_h,
      max_w,
      max_h,
      total_scale_frames,
    };
  }

  void reset_window(uint64_t now_ns) {
    has_summary = true;
    summary_ns = now_ns;
    win_scale_frames = 0;
    win_copy_frames = 0;
    win_enters = 0;
    win_leaves = 0;
    min_w = 0;
    min_h = 0;
    max_w = 0;
    max_h = 0;
  }

  void clear_window() {
    reset_window(0);
    has_summary = false;
  }

  void maybe_emit_summary(uint64_t now_ns, MpScaleLogResult &res) {
    if (has_summary && elapsed(now_ns, summary_ns)) {
      res.log_summary = true;
      res.summary = make_summary(now_ns);
      reset_window(now_ns);
    }
  }

  /**
   * @brief 立即離開縮放模式（用於重建擷取環、無法 blit 或暫存圖建立失敗）。
   */
  MpScaleLogResult leave(uint64_t now_ns) {
    MpScaleLogResult res {};
    if (!active) {
      return res;
    }
    active = false;
    copy_streak = 0;
    win_leaves++;
    has_activity = true;
    last_activity_ns = now_ns;
    maybe_emit_summary(now_ns, res);
    if (!has_leave_log || elapsed(now_ns, last_leave_log_ns)) {
      res.log_leave = true;
      res.leave_total_scale_frames = total_scale_frames;
      has_leave_log = true;
      last_leave_log_ns = now_ns;
    }
    return res;
  }

  /**
   * @brief 依本幀擷取動作、來源尺寸與目前時間推進狀態機，回傳這幀要印的 log。
   */
  MpScaleLogResult on_frame(MpRingAction action, uint32_t w, uint32_t h, uint64_t now_ns) {
    if (action == MpRingAction::Rebuild || action == MpRingAction::Skip) {
      return leave(now_ns);
    }
    MpScaleLogResult res {};
    if (action == MpRingAction::Copy) {
      if (!active) {
        return res;
      }
      win_copy_frames++;
      note_size(w, h);
      has_activity = true;
      last_activity_ns = now_ns;
      copy_streak++;
      if (copy_streak >= kMpScaleLeaveFrames) {
        return leave(now_ns);
      }
      maybe_emit_summary(now_ns, res);
      return res;
    }
    // BlitScale
    if (!active) {
      // 離開後若超過 10 秒沒有新的縮放活動，舊視窗直接作廢，不補印過期摘要
      if (has_summary && has_activity && elapsed(now_ns, last_activity_ns)) {
        clear_window();
      }
      active = true;
      copy_streak = 0;
      win_enters++;
      if (!has_summary) {
        has_summary = true;
        summary_ns = now_ns;
      }
      if (!has_enter_log || elapsed(now_ns, last_enter_log_ns)) {
        res.log_enter = true;
        has_enter_log = true;
        last_enter_log_ns = now_ns;
      }
    } else {
      copy_streak = 0;
    }
    total_scale_frames++;
    win_scale_frames++;
    note_size(w, h);
    has_activity = true;
    last_activity_ns = now_ns;
    maybe_emit_summary(now_ns, res);
    return res;
  }
};

/**
 * @brief 解析測試鉤子 VIPLE_TEST_RECT_JITTER 的切換週期（"2" 為 45 幀、其他非 "0" 為 7 幀、未設或 "0" 為 0）。
 */
inline constexpr uint32_t mp_rect_jitter_period(const char *val) {
  if (!val || !val[0] || val[0] == '0') {
    return 0u;
  }
  if (val[0] == '2' && val[1] == '\0') {
    return kMpRectJitterPeriod2;
  }
  return kMpRectJitterPeriod1;
}

/**
 * @brief 測試鉤子 VIPLE_TEST_RECT_JITTER：依指定週期在 100、94、88 之間輪替縮放百分比。
 */
inline constexpr int mp_rect_jitter_pct(uint64_t frame, uint32_t period = kMpRectJitterPeriod1) {
  constexpr int kPcts[3] = {100, 94, 88};
  const uint32_t p = period == 0u ? kMpRectJitterPeriod1 : period;
  return kPcts[(frame / p) % 3u];
}

/**
 * @brief 依指定百分比從左上角縮放矩形寬高，對齊偶數且最小為 2（原始值 < 2 時保留原值）。
 */
inline void mp_apply_rect_jitter(int32_t &w, int32_t &h, int pct) {
  if (pct == 100 || w <= 0 || h <= 0) {
    return;
  }
  int32_t nw = static_cast<int32_t>((static_cast<int64_t>(w) * pct / 100) & ~1);
  int32_t nh = static_cast<int32_t>((static_cast<int64_t>(h) * pct / 100) & ~1);
  if (nw < 2) {
    nw = w >= 2 ? 2 : w;
  }
  if (nh < 2) {
    nh = h >= 2 ? 2 : h;
  }
  w = nw;
  h = nh;
}

// ── §DUAL-RING-EARLY ────────────────────────────────────────────────────
/// server 隨設定下發的每眼算圖尺寸「<寬>x<高>」（VIPLE_MIRROR_EYE_PX）。layer 在第二張卡還空著的時候照它把右眼的擷取影像先建好。
/// 格式不對、或 256～8192 以外回 false（不先建，照舊等第一幀）
inline constexpr bool parse_eye_px(const char *s, uint32_t *w, uint32_t *h) {
  if (!s) {
    return false;
  }
  uint32_t v[2] {0, 0};
  int k = 0, digits = 0;
  for (; *s; s++) {
    if (*s >= '0' && *s <= '9') {
      if (digits >= 5) {
        return false;
      }
      v[k] = v[k] * 10u + (uint32_t) (*s - '0');
      digits++;
    } else if ((*s == 'x' || *s == 'X') && k == 0 && digits > 0) {
      k = 1;
      digits = 0;
    } else {
      return false;
    }
  }
  if (k != 1 || digits == 0) {
    return false;
  }
  if (v[0] < 256u || v[1] < 256u || v[0] > 8192u || v[1] > 8192u) {
    return false;
  }
  if (w) {
    *w = v[0];
  }
  if (h) {
    *h = v[1];
  }
  return true;
}

/// 換尺寸時新的右眼擷取影像配不出來（第二張卡被遊戲用滿）：沿用舊的環縮放，隔這麼久再試一次。
/// 30 秒起每失敗一次加倍，最長 10 分鐘（每試一次都要放掉佔位再配，不必試得太密）
inline constexpr uint64_t ring_rebuild_backoff_ns(uint32_t fails) {
  constexpr uint64_t kMax = 600000000000ull;
  uint64_t ns = 30000000000ull;
  for (uint32_t i = 1; i < fails && ns < kMax; i++) {
    ns *= 2;
  }
  return ns < kMax ? ns : kMax;
}

/// 先建好的擷取影像（一張卡兩種格式各 3 張）加上 64 MB 佔位放不放得進 layer 替自己留的量（reserve_bytes，見 own_reserve）。
/// 放不進就不先建：多出來的會佔到遊戲以為自己能用的顯示記憶體
inline constexpr bool pre_ring_fits(uint32_t w, uint32_t h, uint64_t reserve_bytes) {
  const uint64_t imgs = 6ull * (uint64_t) w * (uint64_t) h * 4ull;
  return imgs + (64ull << 20) <= reserve_bytes;
}

// ── §DUAL-ONCE：只畫一次的內容不可以只在第一張卡畫 ─────────────────────────
/// 「只在第一張卡畫、第二張卡等讀到才跟著畫」（旁觀鏡頭、第一個 XR 幀之前的繪圖層）的前提是那張影像每一幀都會重畫。
/// 只畫一次的東西（快取的陰影圖、開場算一次的查表貼圖）第二張卡之後讀到的永遠是空的：2026-12-21 Assetto Corsa Competizione
/// 的陰影圖在第一個 XR 幀之前畫好，右眼整場比左眼暗一半。這類繪圖層看起來是：沒有 color attachment（只寫深度），
/// 或每一張都不大於 1024x1024。符合的兩張卡都照畫
inline constexpr bool once_only_pass_like(bool any_color, uint32_t max_w, uint32_t max_h) {
  return !any_color || (max_w <= 1024u && max_h <= 1024u);
}
/// VkFormat 是不是深度／模板格式（D16_UNORM 124 ～ D32_SFLOAT_S8_UINT 130）
inline constexpr bool vk_format_is_depth_stencil(uint32_t f) {
  return f >= 124u && f <= 130u;
}
