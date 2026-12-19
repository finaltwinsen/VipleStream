/**
 * @file src/platform/linux/capture_heal_policy.h
 * @brief §CAP-HEAL：同一場裡，編碼器連續匯入不了 KMS 擷取的畫面時，什麼時候重建擷取、重建成哪一種。
 *
 * 背景：匯入失敗（cuda.cpp、vaapi.cpp、vulkan_encode.cpp 的 convert）只會讓編碼迴圈重建「編碼器」（video.cpp
 * capture_async，連續 30 次就結束串流）。擷取端不知道畫面沒人收得下，所以同一場一直是黑的，要下一場才會重新挑擷取來源。
 *
 * 規則：
 *  1. 連續 k_trip_failures 張都匯入失敗、中間一張也沒成功 → 重建擷取。
 *  2. 第 1 次照原本的流程重選擷取來源與螢幕（reselect）。螢幕換了卡、換了模式，或 KWin 虛擬螢幕的退回剛好結束時有用。
 *  3. 第 2 次改成擷取端自己讀回記憶體再交給編碼器（cpu-copy）。擷取卡與編碼器不同卡、畫面跨不過去時有用；
 *     同一張卡也匯入不了的格式，擷取端自己多半也匯入不了，那時由 copy_failed() 換回來。
 *     沒有讀回路徑的組合（Vulkan 編碼、CUDA 的 10-bit 或 4:4:4）第 2 次仍是 reselect，但要隔 k_reselect_gap_ms：
 *     讓虛擬螢幕的退回有機會先到期（kwin_vdisplay_policy.h 的 early_end_min_ms，第一級 20 秒），又趕在 30 次上限之前。
 *  4. 上限 k_max_rebuilds 次。用完就不再重建，交給原本的 30 次上限收尾。
 *  5. 遲滯：成功一張不會把次數還回來；距離上一次重建滿 k_refill_ms 而且之後成功滿 k_refill_frames 張才歸零。
 *     所以時好時壞的來源最多每 k_refill_ms 重建 k_max_rebuilds 次。
 *
 * header-only、只用標準函式庫（理由同 capture_import_diag.h）。
 */
#pragma once

#include <cstdint>
#include <mutex>

namespace platf::cap_heal {

  inline constexpr int k_trip_failures = 4;  ///< 連續失敗幾張才重建
  inline constexpr int k_max_rebuilds = 2;  ///< 次數還沒還回來之前最多重建幾次
  inline constexpr std::int64_t k_min_gap_ms = 2'000;  ///< 兩次重建的最短間隔
  inline constexpr std::int64_t k_reselect_gap_ms = 21'000;  ///< 沒有讀回路徑時，第 2 次 reselect 的最短間隔
  inline constexpr std::int64_t k_refill_ms = 120'000;  ///< 次數歸零：距離上一次重建至少這麼久…
  inline constexpr std::uint64_t k_refill_frames = 60;  ///< …而且之後至少成功這麼多張

  enum class step_e {
    none,
    reselect,  ///< 照原本的流程重建擷取（重選來源與螢幕）
    cpu_copy,  ///< 重建成「擷取端讀回記憶體」
  };

  inline const char *step_name(step_e s) {
    switch (s) {
      case step_e::reselect:
        return "reselect";
      case step_e::cpu_copy:
        return "cpu-copy";
      case step_e::none:
        break;
    }
    return "none";
  }

  enum class encoder_e {
    cuda,
    vaapi,
    other,
  };

  /// 編碼器收不收得下從記憶體上傳的畫面：CUDA 那條路只支援 8-bit 4:2:0（cuda_t::set_frame 只認 NV12）；Vulkan 沒有
  inline bool copy_supported(encoder_e enc, bool ten_bit, bool yuv444) {
    switch (enc) {
      case encoder_e::cuda:
        return !ten_bit && !yuv444;
      case encoder_e::vaapi:
        return !yuv444;
      case encoder_e::other:
        break;
    }
    return false;
  }

  struct decision_t {
    step_e step = step_e::none;  ///< 不是 none：呼叫端現在就重建擷取
    int rebuild = 0;  ///< 這是第幾次（1 起算）
    std::uint64_t streak = 0;  ///< 連續失敗了幾張
    bool exhausted = false;  ///< 次數用完、仍然匯入不了（每次用完只回報一次）
    bool recovered = false;  ///< 重建之後第一次匯入成功（每次重建只回報一次）
  };

  /// 一場（一條擷取執行緒）的狀態。ok／fail 是 capture_import_diag.h 的累計張數，時間是單調時鐘毫秒
  class state_t {
  public:
    void begin(std::uint64_t ok, std::uint64_t fail) {
      *this = state_t {};
      ok_ = ok;
      fail_ = fail;
    }

    /**
     * @brief 一個新的 KMS 擷取開始時呼叫：連續失敗從這一刻起算。
     * poll() 只有 KMS 擷取會呼叫，但張數是每一種擷取共用的：同一場先用虛擬螢幕（PipeWire）匯入失敗幾張、再退回 KMS 時，
     * 不重新對齊的話，KMS 一張都還沒交出去就會被判成連續失敗。重建的次數與時間不動（換擷取不會把次數還回來）。
     */
    void attach(std::uint64_t ok, std::uint64_t fail) {
      if (ok != ok_) {
        awaiting_recovery_ = false;  // 重建之後換成別的擷取來源而且匯入成功過：已經恢復，不必等到下一次用 KMS 才回報
      }
      ok_ = ok;
      fail_ = fail;
      streak_ = 0;
    }

    decision_t poll(std::int64_t now_ms, std::uint64_t ok, std::uint64_t fail, bool copy_available) {
      decision_t d;
      if (ok != ok_) {
        // 兩次 poll 之間有成功也有失敗時分不出先後，當成沒有連續失敗（寧可晚一點）
        streak_ = 0;
        d.recovered = awaiting_recovery_;
        awaiting_recovery_ = false;
      } else {
        streak_ += fail - fail_;
      }
      ok_ = ok;
      fail_ = fail;

      if (rebuilds_ > 0 && now_ms - last_ms_ >= k_refill_ms && ok - ok_at_rebuild_ >= k_refill_frames) {
        rebuilds_ = 0;
        exhausted_told_ = false;
      }
      if (streak_ < static_cast<std::uint64_t>(k_trip_failures)) {
        return d;
      }
      d.streak = streak_;
      if (rebuilds_ >= k_max_rebuilds) {
        if (now_ms - last_ms_ >= k_min_gap_ms && !exhausted_told_) {
          exhausted_told_ = true;
          d.exhausted = true;
        }
        return d;
      }
      const bool copy = rebuilds_ > 0 && copy_available && !copy_banned_;
      if (rebuilds_ > 0 && now_ms - last_ms_ < (copy ? k_min_gap_ms : k_reselect_gap_ms)) {
        return d;
      }
      d.step = copy ? step_e::cpu_copy : step_e::reselect;
      d.rebuild = ++rebuilds_;
      copy_ = copy;
      last_ms_ = now_ms;
      ok_at_rebuild_ = ok;
      streak_ = 0;
      awaiting_recovery_ = true;
      return d;
    }

    /// 這一場接下來建的擷取要用讀回記憶體的那種
    bool copy_mode() const {
      return copy_;
    }

    /// 讀回成功一張。回 true＝這是第一張
    bool copy_good() {
      const bool first = copy_ && !copy_good_;
      copy_good_ = copy_good_ || copy_;
      awaiting_recovery_ = awaiting_recovery_ && !copy_;
      return first;
    }

    /**
     * @brief 讀回這條路建不起來，或還沒成功過就匯入失敗：換回原本的擷取，這一場不再試，也不再重建。
     * 已經成功過的不算（那是換模式之類的暫時失敗），照擷取原本的錯誤處理重建，仍用讀回。
     * @return true＝真的換回來了
     */
    bool copy_failed() {
      if (!copy_ || copy_good_) {
        return false;
      }
      copy_ = false;
      copy_banned_ = true;
      rebuilds_ = k_max_rebuilds;
      return true;
    }

  private:
    std::uint64_t ok_ = 0;
    std::uint64_t fail_ = 0;
    std::uint64_t streak_ = 0;
    std::uint64_t ok_at_rebuild_ = 0;
    std::int64_t last_ms_ = 0;
    int rebuilds_ = 0;
    bool copy_ = false;
    bool copy_good_ = false;
    bool copy_banned_ = false;
    bool awaiting_recovery_ = false;
    bool exhausted_told_ = false;
  };

  // 桌面擷取只有一條執行緒（video.cpp 的 capture_thread_async），狀態跟著它：開始時 begin()。
  inline std::mutex g_mtx;
  inline state_t g_state;

  template<class F>
  auto with_state(F &&f) {
    std::lock_guard lk {g_mtx};
    return f(g_state);
  }

}  // namespace platf::cap_heal
