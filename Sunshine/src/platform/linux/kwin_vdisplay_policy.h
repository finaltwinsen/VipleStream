/**
 * @file src/platform/linux/kwin_vdisplay_policy.h
 * @brief §LINUX-VDISP-FALLBACK：KWin 虛擬螢幕「等多久、要不要再試一次、失敗後退回一般擷取多久、何時提早結束退回」的純邏輯。
 *
 * 只用標準函式庫、時間一律由呼叫端以毫秒傳入（不讀時鐘、不寫 log），所以 tests/unit 在每個平台都能編來測。
 * 實際的建立與退回狀態在 kwin_vdisplay.cpp。
 *
 * 背景（2026-12-19，兩張同型獨顯、螢幕接在第二張、編碼器在第一張的機器）：
 *  - 等 KWin 的 created 事件原本固定 10 秒；KWin 主執行緒忙的時候超過，那一場就建不起來。
 *  - 建不起來之後固定 10 分鐘改用一般擷取；那台機器的一般（KMS）擷取每一張都匯入失敗，等於 10 分鐘完全不能串流。
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace kwin_vdisplay::policy {

  // ---------------------------------------------------------------- 等 created 事件的上限

  inline constexpr std::int64_t k_create_timeout_floor_ms = 10'000;  ///< 沒有量過、或量到的都很快時的上限（原本的固定值）
  inline constexpr std::int64_t k_create_timeout_cap_ms = 25'000;  ///< 第一次嘗試最多等這麼久
  inline constexpr std::int64_t k_create_margin_ms = 2'000;  ///< 最慢樣本的兩倍之外再留的餘裕
  inline constexpr std::int64_t k_create_retry_extra_ms = 10'000;  ///< 逾時後重試那一次多等的時間
  inline constexpr std::int64_t k_create_retry_cap_ms = 30'000;  ///< 重試那一次最多等這麼久
  inline constexpr int k_create_attempts = 2;  ///< 逾時後只再試一次（每試一次實體螢幕都可能被關掉再打開）
  inline constexpr std::size_t k_create_samples = 8;  ///< 記最近幾次成功建立時等 created 的時間

  /// 最近幾次成功建立時「等 created 事件」花的時間（毫秒）。只記成功的：逾時那次沒有量到值。
  struct create_history_t {
    std::array<std::int64_t, k_create_samples> ms {};
    std::size_t count = 0;
    std::size_t next = 0;

    void add(std::int64_t waited_ms) {
      ms[next] = std::max<std::int64_t>(waited_ms, 0);
      next = (next + 1) % k_create_samples;
      count = std::min(count + 1, k_create_samples);
    }

    /// 最近樣本裡最慢的一次；沒有樣本回 0
    std::int64_t slowest() const {
      std::int64_t m = 0;
      for (std::size_t i = 0; i < count; ++i) {
        m = std::max(m, ms[i]);
      }
      return m;
    }
  };

  /**
   * @brief 這一次等 created 事件的上限。
   * @param slowest_ms 最近成功樣本裡最慢的一次（0＝沒有樣本）
   * @param attempt 0＝第一次，1＝逾時後的重試
   *
   * 第一次：max(10 秒, 最慢樣本×2＋2 秒)，最多 25 秒——平常很快的機器維持 10 秒，量到慢的機器自動放寬。
   * 重試：第一次的上限再加 10 秒，最多 30 秒（等待期間 client 一直收得到黑畫面，不會首幀逾時）。
   */
  inline std::int64_t create_timeout_ms(std::int64_t slowest_ms, int attempt) {
    const std::int64_t s = std::clamp<std::int64_t>(slowest_ms, 0, k_create_timeout_cap_ms);
    const std::int64_t first = std::clamp(s * 2 + k_create_margin_ms, k_create_timeout_floor_ms, k_create_timeout_cap_ms);
    if (attempt <= 0) {
      return first;
    }
    return std::min(first + k_create_retry_extra_ms, k_create_retry_cap_ms);
  }

  /// 建立虛擬輸出這一步的結果
  enum class create_result_e {
    created,  ///< 收到 created
    timeout,  ///< 等到上限都沒有回應
    failed,  ///< compositor 明確回 failed
    closed,  ///< compositor 關掉串流
    broken,  ///< Wayland 連線斷了
    aborted,  ///< server 正在停止，不等了
    other,  ///< 建立之外的步驟失敗（kscreen-doctor、標記檔、模式、排列）
  };

  inline const char *to_string(create_result_e r) {
    switch (r) {
      case create_result_e::created:
        return "created";
      case create_result_e::timeout:
        return "timeout";
      case create_result_e::failed:
        return "failed";
      case create_result_e::closed:
        return "closed";
      case create_result_e::broken:
        return "connection-lost";
      case create_result_e::aborted:
        return "aborted";
      case create_result_e::other:
        return "other";
    }
    return "?";
  }

  /**
   * @brief 這次失敗之後要不要立刻再建一次。
   * 只有「逾時」才再試（compositor 明確拒絕、連線斷掉、其他步驟失敗，再試也是同樣結果）；
   * server 正在停止、或擷取端已經不要了（client 斷線）就不試。
   * @param attempts_done 已經試過幾次（含這一次）
   */
  inline bool should_retry_create(create_result_e r, int attempts_done, bool stopping_or_cancelled) {
    return r == create_result_e::timeout && attempts_done < k_create_attempts && !stopping_or_cancelled;
  }

  // ---------------------------------------------------------------- 失敗後退回一般擷取

  inline constexpr std::int64_t k_hold_level1_ms = 60'000;  ///< 第一次失敗：退回 1 分鐘
  inline constexpr std::int64_t k_hold_level2_ms = 180'000;  ///< 連續第二次：3 分鐘
  inline constexpr std::int64_t k_hold_level3_ms = 600'000;  ///< 第三次起：10 分鐘（原本的固定值）
  inline constexpr std::uint64_t k_regular_dead_min_failures = 8;  ///< 一般擷取連續匯入失敗幾張（且沒有任何一張成功）才算沒有畫面
  inline constexpr std::int64_t k_early_end_step_ms = 20'000;  ///< 提早結束退回的最短間隔：每一級 20 秒
  inline constexpr std::int64_t k_early_end_cap_ms = 120'000;  ///< 最短間隔的上限
  inline constexpr int k_level_cap = 1'000;

  /// 連續第 level 次失敗（1 起算）之後退回一般擷取多久
  inline std::int64_t fallback_hold_ms(int level) {
    if (level <= 1) {
      return k_hold_level1_ms;
    }
    if (level == 2) {
      return k_hold_level2_ms;
    }
    return k_hold_level3_ms;
  }

  /**
   * @brief 一般擷取沒有畫面時，退回至少要維持多久才可以提早結束。
   * 每次再試虛擬螢幕，實體螢幕都可能被關掉再打開；間隔太短 compositor 也還沒忙完（逾時那一場就是收掉 10 秒後又開）。
   * 連續失敗越多次間隔越長：20、40、60 … 秒，最多 2 分鐘。
   */
  inline std::int64_t early_end_min_ms(int level) {
    const std::int64_t l = std::clamp(level, 1, k_level_cap);
    return std::min(l * k_early_end_step_ms, k_early_end_cap_ms);
  }

  /**
   * @brief 退回狀態。呼叫端自己上鎖；時間是單調時鐘的毫秒；ok／fail 是「一般擷取匯入成功／失敗的張數」的累計值
   *（由編碼裝置在每次匯入擷取影像時累加，這裡只看退回開始之後的增加量）。
   */
  struct fallback_t {
    enum class state_e {
      idle,  ///< 沒有在退回：可以用虛擬螢幕
      holding,  ///< 退回中：用一般擷取
      expired,  ///< 退回時間剛到：從這一次起可以再試（只回報一次）
      ended_early,  ///< 一般擷取沒有畫面，退回提早結束：從這一次起可以再試（只回報一次）
    };

    int level = 0;  ///< 連續失敗次數；只有虛擬螢幕真的擷取到畫面才歸零（提早結束、時間到都不歸零）
    std::int64_t since_ms = 0;
    std::int64_t until_ms = 0;  ///< 0＝沒有在退回
    std::uint64_t base_ok = 0;
    std::uint64_t base_fail = 0;
    int early_ends = 0;  ///< 累計提早結束幾次（診斷用）

    bool holding() const {
      return until_ms != 0;
    }

    /// 虛擬螢幕建立或擷取失敗。回傳這一次退回多久（毫秒）。
    std::int64_t on_failure(std::int64_t now_ms, std::uint64_t ok, std::uint64_t fail) {
      level = std::min(level + 1, k_level_cap);
      const auto hold = fallback_hold_ms(level);
      since_ms = now_ms;
      until_ms = now_ms + hold;
      if (until_ms == 0) {
        until_ms = 1;  // 0 保留給「沒有在退回」
      }
      base_ok = ok;
      base_fail = fail;
      return hold;
    }

    /// 虛擬螢幕擷取到畫面：連續失敗歸零
    void on_success() {
      level = 0;
      until_ms = 0;
    }

    /// 退回開始之後一般擷取成功／失敗的張數
    std::uint64_t ok_since(std::uint64_t ok) const {
      return ok - base_ok;
    }

    std::uint64_t fail_since(std::uint64_t fail) const {
      return fail - base_fail;
    }

    /**
     * @brief 現在能不能用虛擬螢幕。idle／expired／ended_early＝可以，holding＝不行。
     *
     * 提早結束的條件（三個都要成立）：
     *  - 退回開始之後一般擷取沒有任何一張匯入成功（有一張成功就不提早，照原訂時間；這是遲滯，時好時壞的不會來回切）；
     *  - 匯入失敗累計至少 k_regular_dead_min_failures 張；
     *  - 退回已經維持 early_end_min_ms(level)。
     */
    state_e poll(std::int64_t now_ms, std::uint64_t ok, std::uint64_t fail) {
      if (until_ms == 0) {
        return state_e::idle;
      }
      if (now_ms >= until_ms) {
        until_ms = 0;
        return state_e::expired;
      }
      if (ok_since(ok) == 0 && fail_since(fail) >= k_regular_dead_min_failures && now_ms - since_ms >= early_end_min_ms(level)) {
        until_ms = 0;
        ++early_ends;
        return state_e::ended_early;
      }
      return state_e::holding;
    }
  };

  // ---------------------------------------------------------------- 換模式不重建（§KWIN-MODE-INPLACE，2.1.189 起）

  /*
   * KWin 建虛擬輸出時套用上次存下的模式，和這次要的不同就得改。協定的更新率上限在「開始錄這個輸出」的那一刻固定，以前的做法是
   * 改模式 → 關掉虛擬輸出 → 同名再建。關掉的瞬間 KWin 會把實體螢幕打開、再建時又關掉，多兩次 modeset，黑畫面大半花在這裡。
   * 改成：虛擬輸出留著，改完模式之後另外開一條「錄這個輸出」的串流（zkde_screencast 的 stream_output），更新率上限就是新的。
   * 行不通（KWin 拒絕、沒有回應、接上了卻沒有畫面）時照舊關掉再建；確定不行就這個 server 行程都不再試。
   */
  inline constexpr std::int64_t k_inplace_output_ms = 500;  ///< 等 wl_output 的名稱出現
  inline constexpr std::int64_t k_inplace_timeout_ms = 3'000;  ///< 等第二條串流的 created；輸出已經在，正常是幾十毫秒
  inline constexpr std::int64_t k_inplace_first_frame_ms = 5'000;  ///< 接上之後這麼久沒有任何一張畫面＝這條串流不能用
  inline constexpr int k_inplace_max_misses = 2;  ///< 連續沒有回應幾次就不再試（一次可能只是 KWin 剛好在忙）

  /// 換模式不重建這條路還能不能用。呼叫端自己上鎖。
  struct inplace_t {
    bool disabled = false;
    int misses = 0;

    bool allowed() const {
      return !disabled;
    }

    /// 開第二條串流的結果
    void on_open(create_result_e r) {
      switch (r) {
        case create_result_e::created:
          misses = 0;
          break;
        case create_result_e::failed:
        case create_result_e::closed:
          disabled = true;  // compositor 明確說不行，再試也一樣
          break;
        case create_result_e::timeout:
        case create_result_e::other:
          disabled = disabled || ++misses >= k_inplace_max_misses;
          break;
        case create_result_e::broken:
        case create_result_e::aborted:
          break;  // 連線斷了或 server 要停了，看不出這條路行不行
      }
    }

    /// 開得起來，但是接不上 PipeWire 或沒有畫面
    void on_capture_failed() {
      disabled = true;
    }
  };

  /**
   * @brief 已經有虛擬螢幕、要換成另一個模式時，能不能原地換（不收掉再建）。
   * 還有別的擷取者時不行：KWin 會讓虛擬輸出跟著主串流的消費端改大小，舊的擷取者會把模式改回去。
   */
  inline bool can_switch_in_place(bool stream_alive, int refs, const inplace_t &s) {
    return stream_alive && refs == 0 && s.allowed();
  }

  /// 接上之後一直沒有畫面，要不要放棄這條原地換模式的串流、改成關掉再建
  inline bool first_frame_overdue(bool inplace, bool got_frame, std::int64_t since_connected_ms) {
    return inplace && !got_frame && since_connected_ms >= k_inplace_first_frame_ms;
  }

  /// 虛擬螢幕這次是怎麼準備好的（log 用）
  enum class path_e {
    fresh,  ///< 建立一次就是要的模式
    inplace,  ///< 建立後（或沿用 3 秒寬限內的）改模式，不重建
    recreate,  ///< 改模式後關掉再建（以前的做法）
    reuse,  ///< 沿用寬限內的，模式本來就相符
  };

  inline const char *to_string(path_e p) {
    switch (p) {
      case path_e::fresh:
        return "fresh";
      case path_e::inplace:
        return "inplace";
      case path_e::recreate:
        return "recreate";
      case path_e::reuse:
        return "reuse";
    }
    return "?";
  }

}  // namespace kwin_vdisplay::policy
