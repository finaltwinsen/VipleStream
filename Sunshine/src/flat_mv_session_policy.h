/**
 * @file src/flat_mv_session_policy.h
 * @brief §FLAT-MV-SESSION：平面主機向量（Linux Vulkan）「每一場重新判斷」的純邏輯（不含 vulkan.h，給單元測試用）。
 *
 * 背景（2026-12-19，兩張同級獨顯、螢幕與編碼器不在同一張卡的主機）：
 *  1. 運算裝置對齊擷取／編碼所在的卡（§FLAT-MV-GPU-ALIGN）原本行程內只做一次。先跑過虛擬螢幕場次（對齊到編碼器的卡）
 *     之後改用 KMS 擷取，提示雖然每次建立擷取都更新，裝置卻留在編碼器那張卡，另一張卡匯出的 dmabuf 一律匯不進來。
 *  2. 之後回到虛擬螢幕擷取，同一個裝置連自己的影像都建不起來（黑畫面的上傳路徑也沒有向量），重啟 server 才恢復。
 *     當時沒有留下任何 VkResult，成因無法從 log 確認；這裡不猜成因，只把「上一場在這個裝置上一張都沒算成」當成量到的
 *     訊號，下一場開始、沒有人在用裝置時重建它。
 *
 * 這個檔只回答三個問題，實際的 Vulkan 動作在 platform/linux/flat_fruc_mv_vk.cpp：
 *  - plan()：這一場開始時裝置要不要動（留著／搬到另一張卡／重建 device／重建 instance）。
 *  - health_t：一場結束時的統計怎麼累積成「要修」的判斷（有遲滯、有上限，不會每場都重建）。
 *  - import_retry_t：同一種 dmabuf 匯入失敗後，這一場隔幾張再試（只在引擎內，不跨場次）。
 */
#pragma once

#include <cstdint>

namespace flat_mv_session {
  // ---------------------------------------------------------------------------------------------
  // 一場（一個引擎）結束時的統計
  // ---------------------------------------------------------------------------------------------
  struct end_stats_t {
    std::uint32_t observed = 0;  ///< 進到引擎、打算算向量的張數（不含自動停用、診斷抑制的）
    std::uint32_t submits_ok = 0;  ///< 成功送出運算的張數
    std::uint32_t no_source = 0;  ///< 這一張沒有可用的畫面來源（沒有可匯入的 dmabuf、也沒有 CPU 像素），跟裝置無關
    std::uint32_t import_ok = 0;  ///< 成功匯入的 dmabuf 數（不含快取命中）
    std::uint32_t import_fail = 0;  ///< 匯入失敗的次數（外來的緩衝區，可能只是格式不合，不代表裝置壞了）
    std::uint32_t hard_fail = 0;  ///< 裝置自己的資源建不起來／送不出去的次數（健康的裝置上不該發生）
    std::uint32_t hard_tail = 0;  ///< 最後一次成功送出之後連續的 hard_fail 次數
    bool lost = false;  ///< 任何一步回 VK_ERROR_DEVICE_LOST
  };

  enum class verdict_e {
    idle,  ///< 這一場沒有做過任何事（沒有幀進來）
    ok,  ///< 有算成，結尾也沒有連續失敗
    import_only,  ///< 只有匯入失敗（沒有 CPU 像素可退），裝置本身沒有失敗紀錄
    no_source,  ///< 有幀進來，但沒有任何一張有可用的畫面來源，也沒有任何失敗紀錄
    no_result,  ///< 有幀進來、一張都沒算成，卻沒有上面任何一種紀錄（例如每一張都等不到上一張的 fence）；不是「沒有幀進來」
    bad,  ///< 裝置自己的資源失敗
    lost,  ///< 裝置遺失
  };

  constexpr const char *verdict_name(verdict_e v) {
    switch (v) {
      case verdict_e::ok:
        return "ok";
      case verdict_e::import_only:
        return "import-only";
      case verdict_e::no_source:
        return "no-source";
      case verdict_e::no_result:
        return "no-result";
      case verdict_e::bad:
        return "device-failing";
      case verdict_e::lost:
        return "device-lost";
      default:
        return "idle";
    }
  }

  constexpr verdict_e judge(const end_stats_t &s) {
    if (s.lost) {
      return verdict_e::lost;
    }
    if (s.hard_tail > 0) {
      return verdict_e::bad;
    }
    if (s.submits_ok > 0) {
      return verdict_e::ok;
    }
    if (s.import_fail > 0) {
      return verdict_e::import_only;
    }
    if (s.no_source > 0) {
      return verdict_e::no_source;
    }
    return s.observed > 0 ? verdict_e::no_result : verdict_e::idle;
  }

  // ---------------------------------------------------------------------------------------------
  // 裝置健康：跨場次累積，決定下一場開始時要不要重建
  // ---------------------------------------------------------------------------------------------

  /// 連續幾次 hard_fail（中間沒有任何一張成功）才算裝置有問題。編碼器每秒重建的場次一場只有一兩張，所以跨場次累加。
  constexpr std::uint32_t k_hard_streak_to_repair = 3;
  /// device、instance 都重建過還是不行：隔這麼久才再試一輪（重建 device 在兩張 1660 Ti 的主機量到約 1 秒，會卡住編碼執行緒）
  constexpr std::int64_t k_repair_retry_ms = 60000;

  enum class repair_e {
    none,  ///< 不用修
    device,  ///< 重建 VkDevice（同一張卡）
    instance,  ///< 重建 VkInstance 並重新列舉裝置
    wait,  ///< 該修但剛修過一輪沒用，等 k_repair_retry_ms
  };

  constexpr const char *repair_name(repair_e r) {
    switch (r) {
      case repair_e::device:
        return "device";
      case repair_e::instance:
        return "instance";
      case repair_e::wait:
        return "wait";
      default:
        return "none";
    }
  }

  struct health_t {
    std::uint32_t hard_streak = 0;  ///< 跨場次連續的 hard_fail（任何一張成功就歸零）
    bool lost = false;  ///< 有引擎回報過裝置遺失，還沒重建
    int level = 0;  ///< 這一輪已經修到哪一級：0 還沒修、1 重建過 device、2 重建過 instance
    std::int64_t last_repair_ms = 0;  ///< 上一次重建的時間（level > 0 時有效）

    constexpr bool sick() const {
      return lost || hard_streak >= k_hard_streak_to_repair;
    }

    /// 一個引擎結束時呼叫
    constexpr void on_end(const end_stats_t &s) {
      if (s.lost) {
        lost = true;
      }
      if (s.submits_ok > 0) {
        // 這一場有算成：之前累積的不算，只留這一場結尾的連續失敗
        hard_streak = s.hard_tail;
        if (s.hard_tail == 0 && !s.lost) {
          level = 0;  // 完全正常的一場：修復階梯歸零
        }
      } else {
        const std::uint64_t sum = static_cast<std::uint64_t>(hard_streak) + s.hard_tail;
        hard_streak = sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(sum);
      }
    }

    /// 這一場開始、沒有任何引擎在用裝置時問：要修哪一級
    constexpr repair_e next_repair(std::int64_t now_ms) const {
      if (!sick()) {
        return repair_e::none;
      }
      if (level <= 0) {
        return repair_e::device;
      }
      if (level == 1) {
        return repair_e::instance;
      }
      return now_ms - last_repair_ms >= k_repair_retry_ms ? repair_e::device : repair_e::wait;
    }

    /// 做完重建之後呼叫（不論重建出來的裝置之後好不好用；好不好用由下一場的 on_end 判斷）
    constexpr void on_repair(repair_e done, std::int64_t now_ms) {
      if (done != repair_e::device && done != repair_e::instance) {
        return;
      }
      lost = false;
      hard_streak = 0;
      level = done == repair_e::instance ? 2 : 1;
      last_repair_ms = now_ms;
    }
  };

  // ---------------------------------------------------------------------------------------------
  // 這一場開始時裝置要不要動
  // ---------------------------------------------------------------------------------------------
  enum class act_e {
    keep,  ///< 不動
    busy,  ///< 該動但還有別的引擎在用同一個裝置：不動，只記一行
    open,  ///< 目前沒有裝置（上一次開失敗）：照這一場的提示開
    move,  ///< 這一場的擷取／編碼在另一張卡：搬過去
    repair_device,  ///< 上一場量到裝置有問題：在這一場選的卡上重建 VkDevice
    repair_instance,  ///< 重建 device 沒用：連 VkInstance 一起重建
  };

  constexpr const char *act_name(act_e a) {
    switch (a) {
      case act_e::busy:
        return "busy";
      case act_e::open:
        return "open";
      case act_e::move:
        return "move";
      case act_e::repair_device:
        return "repair-device";
      case act_e::repair_instance:
        return "repair-instance";
      default:
        return "keep";
    }
  }

  struct plan_in_t {
    int live_engines = 0;  ///< 這一刻還活著的引擎數（不含正要建立的這一個）
    bool have_device = false;  ///< 目前有沒有建好的 VkDevice
    int cur_index = -1;  ///< 目前裝置在候選清單的位置
    int want_index = -1;  ///< 依這一場的提示選出來的位置（-1＝沒有可用裝置）
    repair_e repair = repair_e::none;  ///< health_t::next_repair() 的結果
  };

  /**
   * 每建立一個引擎（＝每一場、每次編碼器重建）問一次。
   * 還有別的引擎在用時一律不動裝置（同一個 VkDevice 上還有它們的資源與送出中的工作）。
   * 修復優先於搬卡：重建時本來就照這一場選的卡開。
   */
  constexpr act_e plan(const plan_in_t &in) {
    const bool wants_repair = in.repair == repair_e::device || in.repair == repair_e::instance;
    const bool wants_move = in.want_index >= 0 && in.want_index != in.cur_index;
    if (in.live_engines > 0) {
      return (wants_repair || wants_move || !in.have_device) ? act_e::busy : act_e::keep;
    }
    if (in.repair == repair_e::instance) {
      return act_e::repair_instance;
    }
    if (in.repair == repair_e::device) {
      return act_e::repair_device;
    }
    if (!in.have_device) {
      return act_e::open;
    }
    if (wants_move) {
      return act_e::move;
    }
    return act_e::keep;
  }

  /// 連 VkInstance／裝置清單都沒有時（重建 instance 失敗過），至少隔這麼久才再試一次（編碼器每秒重建的場次每秒都會來問）
  constexpr std::int64_t k_instance_retry_ms = 5000;

  constexpr bool instance_retry_due(bool tried_before, std::int64_t now_ms, std::int64_t last_try_ms) {
    return !tried_before || now_ms - last_try_ms >= k_instance_retry_ms;
  }

  // ---------------------------------------------------------------------------------------------
  // 同一場內 dmabuf 匯入失敗後隔幾張再試
  // ---------------------------------------------------------------------------------------------
  struct import_key_t {
    std::uint32_t fourcc = 0;
    std::uint64_t modifier = 0;
    int width = 0;
    int height = 0;

    constexpr bool operator==(const import_key_t &o) const {
      return fourcc == o.fourcc && modifier == o.modifier && width == o.width && height == o.height;
    }
  };

  /// 最多隔這麼多張才再試一次（30 fps 約 8.5 秒、60 fps 約 4 秒）
  constexpr std::uint32_t k_import_skip_cap = 255;

  /// 連續失敗 fails 次之後要跳過幾張：0、1、3、7 … 到上限。第一次失敗不跳（portal 的幀第二張才有 CPU 複本，馬上再試一次）
  constexpr std::uint32_t import_skip_frames(std::uint32_t fails) {
    if (fails <= 1) {
      return 0;
    }
    const std::uint32_t shift = fails - 1 > 8 ? 8 : fails - 1;
    const std::uint32_t skip = (1u << shift) - 1u;
    return skip > k_import_skip_cap ? k_import_skip_cap : skip;
  }

  /**
   * 原本匯入失敗後每一張都整套重來（dup fd、查記憶體型別、建影像、配置），出事那一場重試了六百多次。
   * 同一種緩衝區（格式、modifier、尺寸）失敗後改成越隔越久才試；換了一種就立刻試。只存在引擎裡，下一場從頭來。
   */
  struct import_retry_t {
    import_key_t key {};
    bool have_key = false;
    std::uint32_t fails = 0;  ///< 這一種連續失敗幾次
    std::uint32_t skip_left = 0;  ///< 還要跳過幾張
    std::uint32_t skipped = 0;  ///< 這一場總共跳過幾張（給結束時的 log）

    /// 這一張要不要真的去匯入。false＝當成匯入失敗處理（照舊走上傳／CPU 像素的退路）
    constexpr bool should_try(const import_key_t &k) {
      if (!have_key || !(key == k)) {
        key = k;
        have_key = true;
        fails = 0;
        skip_left = 0;
        return true;
      }
      if (skip_left > 0) {
        --skip_left;
        ++skipped;
        return false;
      }
      return true;
    }

    /// should_try() 回 true 之後，把結果告訴它
    constexpr void on_result(bool ok) {
      if (ok) {
        fails = 0;
        skip_left = 0;
        return;
      }
      if (fails < 0xFFFFu) {
        ++fails;
      }
      skip_left = import_skip_frames(fails);
    }
  };

  // ---------------------------------------------------------------------------------------------
  // 10 秒統計行的 pipe= 欄位：照實際的取用時機印
  // ---------------------------------------------------------------------------------------------

  /**
   * early＝在硬體編碼進行中就把向量取好的張數（video.cpp 的 take_early，只有原生 NVENC 路徑有），
   * late＝編碼完成之後才取的張數（FFmpeg 編碼一律是這種）。
   * 原本這一欄印的是「最後一張取用時 GPU 工作是不是已經送出」，FFmpeg 路徑畫面有動就印 overlap，
   * 跟同一場 [VIPLE-FRUC-SRV-TX] 的 overlapped=0 對不起來。
   */
  constexpr const char *pipe_name(std::uint32_t early, std::uint32_t late) {
    if (early > 0 && late > 0) {
      return "mixed";
    }
    if (early > 0) {
      return "overlap";
    }
    if (late > 0) {
      return "after-encode";
    }
    return "none";
  }
}  // namespace flat_mv_session
