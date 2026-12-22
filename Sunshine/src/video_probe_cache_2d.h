/**
 * @file src/video_probe_cache_2d.h
 * @brief §PROBE-CACHE-2D（2026-12-14）：2D（桌面）編碼器探測結果的行程內快取，只留判斷規則（純函式）。
 *
 * 2D 的 /launch 原本只靠 platf::needs_encoder_reenumeration()（DXGI IsCurrent）決定要不要重探：
 * configure_display 改了解析度／更新率、或服務啟動後的第一場，它就回 true，整套探測（H.264、HEVC、AV1、
 * 10-bit、4:4:4 各建一次編碼器）重跑一次，host 實測 0.96～1.6 秒。
 *
 * 探測用的編碼設定全是寫死的 1920x1080@60，結果與桌面的解析度、更新率無關；會影響結果的是：
 * - 擷取的輸出落在哪一張卡（host 有兩張能力不同的卡：一張有 AV1、一張沒有），以及那張卡的驅動版本；
 * - 編碼相關設定（encoder、hevc_mode、av1_mode、adapter_name、output_name）；
 * - 輸出是不是 HDR（DYNAMIC_RANGE 的驗證會依 is_hdr() 走不同的轉換 shader；保守起見放進鍵）。
 *
 * 安全原則（快取錯了也不可以讓 client 拿到錯的編碼能力）：
 * - 卡的身分一律取自「真的建出來的 display」（完整探測與複驗用的同一個），不另外列舉去猜；說不出身分就不快取。
 * - 命中後仍在目前的輸出上建 display、確認卡的身分相同，並用「宣稱的最高規格」真的編一張；失敗就丟掉、完整探測。
 * - 服務剛開機就啟動時（驅動可能還沒就緒）的那次啟動探測不種快取：複驗只能確認「宣稱的還在」，
 *   看不出「當時少探到 HEVC／AV1」，降級的結果會被凍住。
 *
 * Linux（2026-12-19）：platf::needs_encoder_reenumeration() 恆回 true，每次 /launch 都會走到這份快取；卡的身分由
 * platform/linux/probe_identity.h 組。
 * Linux（2026-12-20）：同一台主機會輪流用兩種擷取來源——KMS 與 KWin 虛擬螢幕（斷線後幾秒內還在，這時進來的探測會接上它），
 * 身分與 HDR 狀態都不同。只留一筆的話兩邊互相把對方清掉，所以改成每個來源各留一筆（entries_t）；
 * 沿用的規則不變：身分與 HDR 完全相同才用，用之前一定再真的編一張。
 *
 * 這個標頭不含平台標頭，單元測試在 tests/unit/test_video_probe_cache_2d.cpp。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace video::probe_cache_2d {

  /// 最多留幾筆。Linux 一台主機會輪流用幾種擷取來源（見檔頭）；Windows 維持原本的一筆。
#ifdef _WIN32
  inline constexpr std::size_t k_max_entries = 1;
#else
  inline constexpr std::size_t k_max_entries = 4;
#endif

  /// 系統開機多久之後的啟動探測才可以種快取（開機初期驅動與顯示器列舉可能還在跑）
  inline constexpr int64_t k_min_uptime_for_startup_seed_s = 300;

  /// 快取鍵：完整探測時記下、命中前比對。不含解析度與更新率（探測結果與它們無關）。
  /// §FLAT-NVENC-444：舊版（沒有 4:4:4 探測）的快取不可被當成支援，能力版本不同就當快取未命中。
  inline constexpr int k_current_caps_version = 2;

  struct key_t {
    int caps_version = k_current_caps_version;  ///< 探測能力規則版本
    std::string adapter;  ///< 擷取輸出所在的卡（display 給的）。Windows：LUID＋vendor:device:subsys:rev＋UMD 驅動版本；
                          ///< Linux：擷取後端、擷取卡（KMS）＋全部顯示卡的型號與核心驅動版本（platform/linux/probe_identity.h）
    bool hdr = false;  ///< 探測當下那個輸出是不是 HDR
    std::string encoder;  ///< config::video.encoder
    int hevc_mode = 0;  ///< config::video.hevc_mode
    int av1_mode = 0;  ///< config::video.av1_mode
    std::string adapter_name;  ///< config::video.adapter_name
    std::string output_name;  ///< config::video.output_name（原始設定字串）

    bool operator==(const key_t &) const = default;
  };

  enum class verdict_e {
    hit,  ///< 可以沿用（呼叫端還要真的編一張確認）
    no_entry,  ///< 沒有存過
    config_changed,  ///< 編碼相關設定改了
    adapter_unknown,  ///< 這次的 display 說不出自己在哪張卡
    adapter_changed,  ///< 這次的輸出在另一張卡，或驅動版本變了
    hdr_changed,  ///< 輸出的 HDR 狀態和探測時不同
    no_match,  ///< 有存過別的擷取來源，但沒有這一種（只有可以留好幾筆時才會出現）
    capabilities_version,  ///< 快取的能力規則版本舊了（例如未含 4:4:4 探測）
  };

  inline std::string_view verdict_name(verdict_e v) {
    switch (v) {
      case verdict_e::hit:
        return "hit";
      case verdict_e::no_entry:
        return "not cached";
      case verdict_e::config_changed:
        return "encoder settings changed";
      case verdict_e::adapter_unknown:
        return "display did not report its adapter";
      case verdict_e::adapter_changed:
        return "capture output is on another adapter or the driver changed";
      case verdict_e::hdr_changed:
        return "output HDR state changed";
      case verdict_e::no_match:
        return "not cached for this capture source";
      case verdict_e::capabilities_version:
        return "probe capability version changed";
    }
    return "?";
  }

  /**
   * @brief 第一段：只看設定（還沒建 display 前就能判斷，不中就不必建 display）
   * @param stored 存下來的鍵；nullopt＝沒有存過
   * @param now 目前的設定（adapter／hdr 欄位不看）
   */
  inline verdict_e check_config(const std::optional<key_t> &stored, const key_t &now) {
    if (!stored) {
      return verdict_e::no_entry;
    }
    if (stored->adapter.empty()) {
      return verdict_e::adapter_unknown;  // 存的時候就不該存；防呆
    }
    if (stored->caps_version != now.caps_version) {
      return verdict_e::capabilities_version;
    }
    if (stored->encoder != now.encoder || stored->hevc_mode != now.hevc_mode || stored->av1_mode != now.av1_mode ||
        stored->adapter_name != now.adapter_name || stored->output_name != now.output_name) {
      return verdict_e::config_changed;
    }
    return verdict_e::hit;
  }

  /**
   * @brief 第二段：在目前的輸出上建出 display 之後，比對它實際所在的卡與 HDR 狀態
   * @param adapter_now 這次 display 給的卡身分；空字串＝說不出來
   */
  inline verdict_e check_display(const key_t &stored, std::string_view adapter_now, bool hdr_now) {
    if (adapter_now.empty()) {
      return verdict_e::adapter_unknown;
    }
    if (stored.adapter != adapter_now) {
      return verdict_e::adapter_changed;
    }
    if (stored.hdr != hdr_now) {
      return verdict_e::hdr_changed;
    }
    return verdict_e::hit;
  }

  /// 兩把鍵的編碼相關設定相同（adapter／hdr 不看）
  inline bool same_config(const key_t &a, const key_t &b) {
    return check_config(a, b) == verdict_e::hit;
  }

  /**
   * @brief 沒有命中時，已經存著的要不要清掉。
   * 設定改了：全部作廢。只是這次的 display 不同（卡、HDR）或說不出身分：可以留好幾筆時，別的來源那幾筆仍然有效、留著；
   * 只留一筆時照原本的規則清掉。
   */
  inline bool miss_drops_cache(verdict_e v, std::size_t max_entries) {
    switch (v) {
      case verdict_e::hit:
      case verdict_e::no_entry:
        return false;
      case verdict_e::adapter_unknown:
      case verdict_e::adapter_changed:
      case verdict_e::hdr_changed:
      case verdict_e::no_match:
        return max_entries <= 1;
      case verdict_e::config_changed:
      case verdict_e::capabilities_version:
        break;
    }
    return true;
  }

  /**
   * @brief 每個擷取來源（adapter＋hdr）一筆，最近用過的在最前面。T 要有 key 成員（key_t）。呼叫端自己上鎖。
   * 裡面的每一筆設定都相同：存進新設定的一筆時，舊設定的全部丟掉。
   */
  template<class T>
  class entries_t {
  public:
    const T *front() const {
      return v_.empty() ? nullptr : &v_.front();
    }

    const T *find(const key_t &key) const {
      const auto it = std::find_if(v_.begin(), v_.end(), [&](const T &e) {
        return e.key == key;
      });
      return it == v_.end() ? nullptr : &*it;
    }

    /// 命中之後移到最前面（下一次先拿它試，也最晚被擠掉）
    void touch(const key_t &key) {
      const auto it = std::find_if(v_.begin(), v_.end(), [&](const T &e) {
        return e.key == key;
      });
      if (it != v_.end()) {
        std::rotate(v_.begin(), it, it + 1);
      }
    }

    /// 存一筆：取代同一把鍵的舊資料、丟掉設定不同的，超過上限丟最久沒用的
    void put(T entry, std::size_t max_entries) {
      std::erase_if(v_, [&](const T &e) {
        return e.key == entry.key || !same_config(e.key, entry.key);
      });
      v_.insert(v_.begin(), std::move(entry));
      if (v_.size() > std::max<std::size_t>(max_entries, 1)) {
        v_.resize(std::max<std::size_t>(max_entries, 1));
      }
    }

    void clear() {
      v_.clear();
    }

    std::size_t size() const {
      return v_.size();
    }

  private:
    std::vector<T> v_;
  };

  /**
   * @brief 完整探測的結果能不能存
   * @param adapter 探測用的 display 給的卡身分
   * @param always_reprobe 選到的是「每次都要重探」的編碼器（軟體編碼）
   * @param startup 這次是服務啟動時的探測（不是 /launch）
   * @param uptime_s 系統開機多久（秒）；負數＝不知道
   */
  inline bool may_store(std::string_view adapter, bool always_reprobe, bool startup, int64_t uptime_s) {
    if (adapter.empty() || always_reprobe) {
      return false;
    }
    if (startup && (uptime_s < 0 || uptime_s < k_min_uptime_for_startup_seed_s)) {
      return false;
    }
    return true;
  }

  /**
   * @brief §REVIEW-1214 PROBE-DOWNGRADE：完整探測結果的能力摘要，用來比「這次是不是比以前少」。
   *
   * 降級的結果一旦存進快取就會被凍住：命中時的複驗只確認「宣稱的最高規格還編得出來」，看不出當時少探到的 HEVC／AV1。
   * 做法（不用期限）：另外記住同一把鍵（同卡、同驅動版本、同設定、同 HDR）看過的最佳結果，這個記錄不跟著快取作廢；
   * 完整探測的結果比它少就不存（下一次 /launch 照舊完整探測，等探到不少於最佳的才再存）。
   * 不用期限的理由：/launch 之間通常隔很久，10 分鐘的期限會讓快取幾乎每次都過期，等於關掉這個功能；
   * 而且期限只是縮短凍住的時間，降級的結果在期限內照樣被沿用。
   * 偵測不到的情況：行程裡第一次完整探測就降級（沒有比較對象）——啟動探測已經避開開機初期，剩下的只能靠作廢後重探。
   */
  enum cap_bit_e : std::uint32_t {
    cap_h264 = 1u << 0,
    cap_hevc = 1u << 1,
    cap_hevc_10bit = 1u << 2,
    cap_av1 = 1u << 3,
    cap_av1_10bit = 1u << 4,
    cap_yuv444_h264 = 1u << 5,
    cap_yuv444_hevc = 1u << 6,
    cap_yuv444_av1 = 1u << 7,
    cap_rfi = 1u << 8,  ///< reference frame invalidation
  };

  struct caps_t {
    int encoder_rank = -1;  ///< 選中的編碼器在探測順序裡的位置（越小越優先）；-1＝沒選到
    std::uint32_t bits = 0;  ///< cap_bit_e 的組合

    bool operator==(const caps_t &) const = default;
  };

  /// now 比 best 少：換成順序較後的編碼器，或同一個編碼器少了 best 有的任何一項能力（多一項少一項也算少）
  inline bool is_downgrade(const caps_t &best, const caps_t &now) {
    if (best.encoder_rank < 0) {
      return false;
    }
    if (now.encoder_rank < 0) {
      return true;
    }
    if (now.encoder_rank != best.encoder_rank) {
      return now.encoder_rank > best.encoder_rank;
    }
    return (best.bits & ~now.bits) != 0;
  }

  /// 同一把鍵看過的最佳結果（不跟著快取作廢）
  struct best_t {
    key_t key;
    caps_t caps;
  };

  enum class store_e {
    store,  ///< 存進快取，並記成這把鍵的最佳結果
    skip_downgrade,  ///< 比同一把鍵看過的最佳結果少：不存（最佳結果留著）
  };

  /// may_store 通過之後：這次的完整探測結果要不要存
  inline store_e decide_store(const std::optional<best_t> &best, const key_t &key, const caps_t &now) {
    if (best && best->key == key && is_downgrade(best->caps, now)) {
      return store_e::skip_downgrade;
    }
    return store_e::store;
  }

  /**
   * @brief 複驗要編哪一種：宣稱的最高規格（AV1 ＞ HEVC ＞ H.264；宣稱 10-bit 就用 10-bit）
   * @return {videoFormat（0=H.264 1=HEVC 2=AV1）, dynamicRange（0/1）}
   */
  struct revalidate_pick_t {
    int video_format = 0;
    int dynamic_range = 0;

    bool operator==(const revalidate_pick_t &) const = default;
  };

  inline revalidate_pick_t revalidate_pick(bool hevc_passed, bool hevc_10bit, bool av1_passed, bool av1_10bit) {
    if (av1_passed) {
      return {2, av1_10bit ? 1 : 0};
    }
    if (hevc_passed) {
      return {1, hevc_10bit ? 1 : 0};
    }
    return {0, 0};
  }

}  // namespace video::probe_cache_2d
