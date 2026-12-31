/**
 * @file src/linux_cursor.h
 * @brief §CLIENT-CURSOR（Linux／KMS）：游標平面點陣的純邏輯——預乘 ARGB 轉不預乘 BGRA、裁掉全透明的邊、
 *        「內容雜湊＋尺寸 → 熱點」快取，以及用絕對座標量熱點的狀態機。
 *
 * 只有規則，不碰 DRM、不開執行緒、不記 log，時間全部由參數傳入，單元測試見
 * tests/unit/test_linux_cursor.cpp。取樣與接線在 platform/linux/misc.cpp 的
 * platf::client_cursor_sample()，點陣快照由 platform/linux/kmsgrab.cpp 發布。
 *
 * KMS 游標平面沒有熱點：CRTC_X／CRTC_Y 是圖的左上角，點陣是預乘 alpha 的 ARGB8888。
 * 觀看端要收到 FREE＋形狀（含熱點）才會改送絕對座標，所以主機要自己先量熱點：
 * 在游標靜止時把熱點送到平面左上角 P0（送絕對座標 T＝P0），平面被合成器搬到
 * P1＝T－H，由此反推 H＝T－P1，再把游標送回 P0＋H。
 * 平面沒有 FB 時分不出「程式藏起來」還是「合成器改用軟體游標」，一律 unknown，
 * 不可以回 hidden；這一層對應的輸入由 valid／fb_present 兩個旗標表達，規則在呼叫端。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

// local includes
#include "src/client_cursor.h"

namespace linux_cursor {
  /// 協定的形狀上限（與 client_cursor::kMaxDim 相同，128×128）。
  constexpr std::uint16_t kMaxDim = client_cursor::kMaxDim;
  /// 「雜湊＋尺寸 → 熱點」快取上限。
  constexpr std::size_t kHotspotCacheSize = 64;
  /// 開始量測前，最近一次滑鼠輸入至少要過去這麼久（毫秒）。
  constexpr std::uint64_t kIdleInputQuietMs = 60;
  /// 送出 T 之後等平面搬好（或判定熱點 0,0）的逾時（毫秒）。
  constexpr std::uint64_t kProbeTimeoutMs = 120;
  /// 送回原位之後等平面回到原位的逾時（毫秒）；逾時就以現在的位置回 shown（熱點已量到，位置以樣本為準）。
  constexpr std::uint64_t kRestoreTimeoutMs = 120;
  /// 開始量測要平面位置連續幾次樣本不變。
  constexpr int kStableSamplesToStart = 3;
  /// 平面搬到新位置後，連續幾次樣本停在同一個 P1 才算數（含第一次看到 P1 的那次）。
  constexpr int kSettledSamples = 2;
  /// 每分鐘全部加起來最多量幾次。
  constexpr std::size_t kMaxProbesPerMinute = 10;
  constexpr int kProbeOffsetX = -1;  ///< 量測目標相對平面左上角的位移：在圖外，熱點不論在哪裡平面都一定會動
  /// 量失敗的形狀退避（毫秒）：第 1、2、3 次失敗之後隔這麼久才再試；第 4 次失敗之後這一場不再試。
  constexpr std::uint64_t kBackoffMs[3] = {2000, 10000, 60000};
  constexpr int kMaxProbeFailures = 4;
  /// 原始點陣來源尺寸上限（與 Windows 取樣相同）：超過當成讀錯，不配置異常大的緩衝區。
  constexpr std::uint32_t kMaxSourceDim = 2048;

  /// FNV-1a 64（與 client_cursor::shape_hash 同一組常數）：先定位再逐位元比對內容，雜湊撞到也不會把不同形狀當成同一個。
  inline std::uint64_t content_hash(const std::uint8_t *argb, std::uint32_t width, std::uint32_t height) {
    if (argb == nullptr || width == 0 || height == 0) {
      return 0;
    }
    std::uint64_t h = 14695981039346656037ull;
    const auto mix = [&h](std::uint64_t v) {
      h ^= v & 0xFF;
      h *= 1099511628211ull;
      h ^= (v >> 8) & 0xFF;
      h *= 1099511628211ull;
    };
    mix(width);
    mix(height);
    const std::size_t total = static_cast<std::size_t>(width) * height * 4;
    for (std::size_t i = 0; i < total; ++i) {
      h ^= argb[i];
      h *= 1099511628211ull;
    }
    return h;
  }

  /// 轉好（未填熱點）並裁過邊的點陣。
  struct prepared_t {
    bool valid = false;    ///< 轉換成功（blank／too_big 也算轉成功，由下面兩個旗標區分）
    bool blank = false;    ///< 整張全透明：裁完是空的，沒有形狀
    bool too_big = false;  ///< 裁完仍超過協定上限 128×128
    std::uint32_t src_w = 0;
    std::uint32_t src_h = 0;
    int crop_x = 0;  ///< 裁掉左邊多少（全透明的列）
    int crop_y = 0;
    std::uint32_t crop_w = 0;
    std::uint32_t crop_h = 0;
    std::uint64_t hash = 0;  ///< 原始預乘點陣的內容雜湊（不含熱點、不含裁邊）
    client_cursor::shape_t shape;  ///< 裁完的不預乘 BGRA，熱點暫填 0,0；blank 時是空的
  };

  /**
   * @brief 預乘 ARGB8888 → 不預乘 BGRA，並裁掉四周全透明的邊。
   * @details 輸入是 DRM framebuffer 的位元組（little-endian 時每像素依序是 B、G、R、A，與 BGRA 同序）。
   *          不預乘：c = round(c_premult × 255 / a)，夾到 255；a＝0 的像素整格歸零（看不見的像素不帶顏色）。
   *          裁邊只看 alpha：alpha 全 0 的列／行裁掉，回報裁掉多少（crop_x／crop_y），熱點與平面位置由呼叫端
   *          用同一個位移一起修正。裁完仍超過 kMaxDim 時 too_big＝true（此時不縮放、直接 unknown：游標形狀縮放
   *          後熱點還要跟著縮，與量測互相干擾，不在這一版做）。
   */
  inline prepared_t prepare(const std::uint8_t *argb, std::uint32_t width, std::uint32_t height) {
    prepared_t out;
    if (argb == nullptr || width == 0 || height == 0 || width > kMaxSourceDim || height > kMaxSourceDim) {
      return out;
    }
    out.src_w = width;
    out.src_h = height;
    out.hash = content_hash(argb, width, height);
    out.valid = true;

    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(width) * height * 4, 0);
    std::int32_t min_x = static_cast<std::int32_t>(width);
    std::int32_t min_y = static_cast<std::int32_t>(height);
    std::int32_t max_x = -1;
    std::int32_t max_y = -1;
    for (std::uint32_t y = 0; y < height; ++y) {
      for (std::uint32_t x = 0; x < width; ++x) {
        const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 4;
        const std::uint32_t a = argb[i + 3];
        if (a == 0) {
          continue;
        }
        if (a == 255) {
          bgra[i] = argb[i];
          bgra[i + 1] = argb[i + 1];
          bgra[i + 2] = argb[i + 2];
          bgra[i + 3] = 255;
        } else {
          for (int c = 0; c < 3; ++c) {
            const std::uint32_t v = (static_cast<std::uint32_t>(argb[i + c]) * 255 + a / 2) / a;
            bgra[i + c] = static_cast<std::uint8_t>(std::min<std::uint32_t>(v, 255));
          }
          bgra[i + 3] = static_cast<std::uint8_t>(a);
        }
        min_x = std::min(min_x, static_cast<std::int32_t>(x));
        max_x = std::max(max_x, static_cast<std::int32_t>(x));
        min_y = std::min(min_y, static_cast<std::int32_t>(y));
        max_y = std::max(max_y, static_cast<std::int32_t>(y));
      }
    }
    if (max_x < 0) {
      out.blank = true;
      return out;
    }
    out.crop_x = min_x;
    out.crop_y = min_y;
    out.crop_w = static_cast<std::uint32_t>(max_x - min_x + 1);
    out.crop_h = static_cast<std::uint32_t>(max_y - min_y + 1);
    out.too_big = out.crop_w > kMaxDim || out.crop_h > kMaxDim;
    out.shape.width = static_cast<std::uint16_t>(out.crop_w);
    out.shape.height = static_cast<std::uint16_t>(out.crop_h);
    out.shape.hot_x = 0;
    out.shape.hot_y = 0;
    out.shape.bgra.assign(static_cast<std::size_t>(out.crop_w) * out.crop_h * 4, 0);
    for (std::uint32_t y = 0; y < out.crop_h; ++y) {
      const std::uint8_t *src_row = &bgra[(static_cast<std::size_t>(min_y + static_cast<std::int32_t>(y)) * width + min_x) * 4];
      std::copy_n(src_row, static_cast<std::size_t>(out.crop_w) * 4, &out.shape.bgra[static_cast<std::size_t>(y) * out.crop_w * 4]);
    }
    return out;
  }

  /// 快取鍵：「雜湊＋尺寸」。FB 編號會被核心重用，不可以拿來當鍵（同一個編號可能是另一支游標）。
  struct cache_key_t {
    std::uint64_t hash = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    bool operator==(const cache_key_t &) const = default;
  };

  struct cache_key_hash_t {
    std::size_t operator()(const cache_key_t &k) const noexcept {
      std::uint64_t h = k.hash;
      h ^= static_cast<std::uint64_t>(k.width) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
      h ^= static_cast<std::uint64_t>(k.height) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
      return static_cast<std::size_t>(h);
    }
  };

  /**
   * @brief 「雜湊＋尺寸 → 熱點」快取，上限 kHotspotCacheSize，最久沒用到的先淘汰（LRU）。
   * @details 熱點存的座標是裁完之後的點陣座標（0..寬-1、0..高-1）。同一個內容雜湊必然同一個裁邊結果，
   *          所以裁完的座標可以直接用，不必再存位移。
   */
  class hotspot_cache_t {
  public:
    struct entry_t {
      int hot_x = 0;  ///< 裁完點陣內的熱點
      int hot_y = 0;
    };

    std::optional<entry_t> find(const cache_key_t &key) {
      const auto it = entries_.find(key);
      if (it == entries_.end()) {
        return std::nullopt;
      }
      if (const auto pos = std::find(order_.begin(), order_.end(), key); pos != order_.end()) {
        order_.splice(order_.begin(), order_, pos);  // 用過一次就移到最前面（最近用）
      }
      return it->second;
    }

    void store(const cache_key_t &key, const entry_t &entry) {
      if (const auto it = entries_.find(key); it != entries_.end()) {
        it->second = entry;
        if (const auto pos = std::find(order_.begin(), order_.end(), key); pos != order_.end()) {
          order_.splice(order_.begin(), order_, pos);
        }
        return;
      }
      if (entries_.size() >= kHotspotCacheSize && !order_.empty()) {
        entries_.erase(order_.back());  // 最久沒用的先淘汰
        order_.pop_back();
      }
      entries_.emplace(key, entry);
      order_.push_front(key);
    }

    void clear() {
      entries_.clear();
      order_.clear();
    }

    std::size_t size() const {
      return entries_.size();
    }

  private:
    std::unordered_map<cache_key_t, entry_t, cache_key_hash_t> entries_;
    std::list<cache_key_t> order_;  // index 0 = 最近用過
  };

  enum class fail_e : std::uint8_t {
    none,
    shape_changed,  ///< 量測途中形狀換了（或平面不見了）
    input,          ///< 量測途中出現別的滑鼠輸入（含按鍵按著），或開始時機不對以外的中斷
    timeout,        ///< 等平面搬好逾時（120 ms 之後位置還在動）
    out_of_range,   ///< 反推的熱點落在點陣範圍外
  };

  inline const char *fail_name(fail_e f) {
    switch (f) {
      case fail_e::shape_changed:
        return "shape-changed";
      case fail_e::input:
        return "input";
      case fail_e::timeout:
        return "timeout";
      case fail_e::out_of_range:
        return "out-of-range";
      case fail_e::none:
        return "none";
    }
    return "none";
  }

  /// 量測事件（給呼叫端寫 log，節流在呼叫端）。
  struct event_t {
    bool measured = false;  ///< true＝量到了；false＝失敗（reason 是原因）
    fail_e reason = fail_e::none;
    std::uint32_t width = 0;   ///< 裁完點陣尺寸
    std::uint32_t height = 0;
    int hot_x = 0;  ///< 裁完點陣內的熱點（measured 或 out-of-range 時有意義）
    int hot_y = 0;
    std::uint64_t elapsed_ms = 0;  ///< 送出 T 到判定成功的時間（measured 時）
  };

  /// 一次樣本的輸入（全部由呼叫端填，時間與滑鼠輸入狀態都傳進來，不自己讀時鐘）。
  struct sample_in_t {
    bool valid = false;       ///< 呼叫端的前置檢查都過了（FB 在、座標可用、尺寸合法、點陣讀得到）；blank／too_big 時也是 true
    bool fb_present = false;  ///< 游標平面有 FB；沒有＝unknown（樣本最後一定回 unknown）
    bool blank = false;       ///< 點陣整張透明（程式藏游標）：這一層回 hidden、不送形狀
    bool too_big = false;     ///< 裁完超過 128：回 unknown、不量測
    int plane_x = 0;          ///< 未裁點陣左上角在桌面像素中的位置（與主機絕對座標同一座標系）
    int plane_y = 0;
    int screen_width = 0;   ///< 桌面寬（像素，判靠邊用），0＝不知道（不量）。
    int screen_height = 0;
    std::uint32_t src_w = 0;  ///< 未裁點陣尺寸
    std::uint32_t src_h = 0;
    int crop_x = 0;  ///< 裁掉多少（同 prepared_t）
    int crop_y = 0;
    std::uint32_t crop_w = 0;
    std::uint32_t crop_h = 0;
    std::uint64_t hash = 0;  ///< 未裁點陣內容雜湊
    const client_cursor::shape_t *cropped_shape = nullptr;  ///< 裁完形狀（熱點 0,0），量到之後填熱點回傳；nullptr＝呼叫端沒有形狀（不送）
    std::uint64_t now_ms = 0;
    bool any_button_down = false;    ///< 現在有沒有（滑鼠）按鍵按著
    bool have_last_mouse = false;    ///< 有沒有任何滑鼠輸入記錄（false＝從來沒有，視為安靜已久）
    std::uint64_t last_mouse_input_ms = 0;  ///< 最近一次滑鼠輸入時刻（不含本機量測自己送的座標），have_last_mouse 才有意義
    bool mouse_enabled = true;  ///< config::input.mouse；關閉時不量
  };

  /// 一次樣本的輸出：最後回給觀看端的狀態就是 vis／pos／shape，量測命令透過 sender 送出。
  struct result_t {
    enum class vis_e : std::uint8_t {
      unknown,  ///< 影像照畫、觀看端送相對移動
      shown,    ///< 看得見且熱點已知：pos_valid＋shape 一起成立才送 FREE
      hidden,   ///< 點陣全透明：觀看端鎖住滑鼠送相對移動
    };

    vis_e vis = vis_e::unknown;
    bool pos_valid = false;  ///< x／y 是熱點在桌面像素中的位置（只在 shown 時有意義）
    int x = 0;
    int y = 0;
    bool has_shape = false;
    client_cursor::shape_t shape;
    bool shape_unknown = false;  ///< 目前有形狀但還不能送（還沒量到熱點、裁完太大、藏起來）：呼叫端要清掉上一支已發布的形狀
    std::optional<event_t> event;  ///< 這一步剛量到或剛失敗才有值
    const char *waiting = nullptr;  ///< 有形狀、還沒有熱點又沒開始量時的原因（寫 log 用）；nullptr＝沒在等
  };

  /**
   * @brief 熱點量測狀態機。
   * @details 流程（座標都是桌面像素）：
   *          - 空閒且遇到快取裡沒有的形狀時，在「沒有按鍵按著、最近 kIdleInputQuietMs 沒有滑鼠輸入、
   *            平面位置連續 kStableSamplesToStart 次樣本沒變、平面離螢幕邊一個點陣寬以上」才開始：
   *            記下 P0（目前平面左上角），送絕對座標 T＝P0 往左一格（kProbeOffsetX）。
   *          - 等平面位置變成新的 P1（或逾時 kProbeTimeoutMs）：H（未裁座標）＝T－P1。
   *            P1 之後連續兩次樣本停在同一個位置、期間形狀沒換、沒有別的滑鼠輸入，才算量到；
   *            H 換算成裁完座標後必須落在點陣範圍內（含邊界，0..寬-1、0..高-1）。
   *            T 往左偏一格，所以熱點 (0,0) 時平面也會動；逾時還停在 P0 就是沒生效，算失敗。
   *          - 量到立刻送絕對座標 P0＋H 把游標送回原位，並等平面回到 P0（或逾時）才回 shown；
   *            等不到就以目前樣本的位置回 shown（熱點本身已確定，不必等游標回原位）。
   *          - 不成立就放棄這次量測；還知道 H（反推在未裁點陣範圍內）時把游標送回 P0＋H，還不知道 H 時不動。
   *          - 量失敗的形狀退避 2 秒、10 秒、60 秒，第 4 次失敗之後這一場不再試；每分鐘全部最多量 10 次，
   *            超過就等下一分鐘（不算失敗、不退避）。
   *          靠邊是指平面座標被螢幕邊夾住、量到的 P1 不可信：P0 距左／上邊不到點陣寬，或 P0＋點陣大小
   *          距右／下邊不到點陣寬（x 用未裁寬、y 用未裁高）就先不量（不算失敗，人把游標移開之後再量）。
   *          sender 回 false（送不出去）時不開始、不算次數，下一次樣本再試。
   */
  class measurer_t {
  public:
    using send_fn_t = std::function<bool(int, int)>;

    result_t step(const sample_in_t &s, const send_fn_t &send) {
      result_t out;

      // 每分鐘上限：只留最近 60 秒之內開始的量測。
      while (!attempt_starts_.empty() && s.now_ms >= attempt_starts_.front() && s.now_ms - attempt_starts_.front() >= 60000) {
        attempt_starts_.pop_front();
      }

      const cache_key_t key {s.hash, s.src_w, s.src_h};
      const bool shape_ok = s.valid && s.fb_present && !s.blank && !s.too_big && s.hash != 0 && s.src_w > 0 && s.src_h > 0;

      // 空閒時的穩定度（量測中不使用，失敗或新形狀時重新累積）。
      if (shape_ok && (phase_ == phase_e::idle || phase_ == phase_e::restoring)) {
        if (stable_valid_ && stable_key_ == key && stable_x_ == s.plane_x && stable_y_ == s.plane_y) {
          ++stable_count_;
        } else {
          stable_valid_ = true;
          stable_key_ = key;
          stable_x_ = s.plane_x;
          stable_y_ = s.plane_y;
          stable_count_ = 1;
        }
      } else if (phase_ == phase_e::idle) {
        stable_valid_ = false;
        stable_count_ = 0;
      }

      if (phase_ == phase_e::restoring) {
        if (!restore_sent_ && send) {
          restore_sent_ = send(restore_x_, restore_y_);
        }
        const bool same_shape = shape_ok && key == restore_key_;
        const bool user_input = s.any_button_down || (s.have_last_mouse && s.last_mouse_input_ms > restore_start_ms_);
        const bool back = same_shape && s.plane_x == restore_plane_x_ && s.plane_y == restore_plane_y_;
        const bool timed_out = s.now_ms >= restore_start_ms_ && s.now_ms - restore_start_ms_ >= kRestoreTimeoutMs;
        if (back || timed_out || user_input || !same_shape) {
          phase_ = phase_e::idle;  // 往下走空閒評估，這一步就可能回 shown（量到時熱點已進快取）
        } else {
          out.shape_unknown = true;  // 還在送回原位的路上：先不回 shown，不用過期的位置
          return out;
        }
      }

      if (phase_ == phase_e::probing) {
        const bool same_shape = shape_ok && key == probe_key_;
        if (!same_shape) {
          return fail(out, s, fail_e::shape_changed);
        }
        if (s.any_button_down || (s.have_last_mouse && s.last_mouse_input_ms > probe_start_ms_)) {
          return fail(out, s, fail_e::input);
        }

        if (s.plane_x == candidate_x_ && s.plane_y == candidate_y_) {
          ++settled_count_;
        } else {
          candidate_x_ = s.plane_x;
          candidate_y_ = s.plane_y;
          settled_count_ = 1;
        }
        const bool moved = s.plane_x != probe_p0_x_ || s.plane_y != probe_p0_y_;
        const bool settled = moved && settled_count_ >= kSettledSamples;
        const bool timed_out = s.now_ms >= probe_start_ms_ && s.now_ms - probe_start_ms_ >= kProbeTimeoutMs;

        if (settled) {
          const int hx = probe_p0_x_ + kProbeOffsetX - candidate_x_;  // 未裁座標的熱點
          const int hy = probe_p0_y_ - candidate_y_;
          return settle(out, s, hx, hy);
        }
        if (timed_out) {
          // 目標偏了一格，熱點不論在圖的哪裡平面都一定會動；沒動就是座標沒生效（例如程式鎖住指標），不可猜成 (0,0)
          return fail(out, s, fail_e::timeout);
        }
        out.shape_unknown = true;
        return out;
      }

      // 空閒：目前樣本本身的結論。
      if (!s.valid || !s.fb_present) {
        return out;
      }
      if (s.blank) {
        out.vis = result_t::vis_e::hidden;
        out.shape_unknown = true;
        return out;
      }
      if (!shape_ok) {
        out.shape_unknown = true;  // too_big 或雜湊不可用：不送形狀、不量測
        return out;
      }
      if (const auto hit = cache_.find(key)) {
        if (s.cropped_shape != nullptr) {
          const int hx = hit->hot_x;
          const int hy = hit->hot_y;
          if (hx >= 0 && hy >= 0 && static_cast<std::uint32_t>(hx) < s.crop_w && static_cast<std::uint32_t>(hy) < s.crop_h) {
            out.shape = *s.cropped_shape;
            out.shape.width = static_cast<std::uint16_t>(s.crop_w);
            out.shape.height = static_cast<std::uint16_t>(s.crop_h);
            out.shape.hot_x = static_cast<std::uint16_t>(hx);
            out.shape.hot_y = static_cast<std::uint16_t>(hy);
            if (client_cursor::valid_shape(out.shape)) {
              out.has_shape = true;
              out.vis = result_t::vis_e::shown;
              out.pos_valid = true;
              out.x = s.plane_x + s.crop_x + hx;
              out.y = s.plane_y + s.crop_y + hy;
              return out;
            }
          }
        }
        out.shape_unknown = true;  // 快取裡有但這次形狀不合法（理論上不會發生）
        return out;
      }

      out.shape_unknown = true;  // 還沒有熱點的形狀：unknown、形狀不送

      // 開始量測的時機。
      if (!s.mouse_enabled || s.any_button_down) {
        out.waiting = "button";
        return out;
      }
      if (s.have_last_mouse && (s.last_mouse_input_ms > s.now_ms || s.now_ms - s.last_mouse_input_ms < kIdleInputQuietMs)) {
        out.waiting = "input";
        return out;
      }
      if (!stable_valid_ || stable_count_ < kStableSamplesToStart || !(stable_key_ == key)) {
        out.waiting = "moving";
        return out;
      }
      if (s.screen_width <= 0 || s.screen_height <= 0) {
        return out;
      }
      // 貼著螢幕邊：平面座標可能被夾住，先不量（不算失敗）。
      if (s.plane_x < static_cast<int>(s.src_w) || s.plane_y < static_cast<int>(s.src_h) ||
          s.plane_x + static_cast<int>(s.src_w) > s.screen_width - static_cast<int>(s.src_w) ||
          s.plane_y + static_cast<int>(s.src_h) > s.screen_height - static_cast<int>(s.src_h)) {
        out.waiting = "edge";
        return out;
      }
      if (const auto it = backoff_.find(key); it != backoff_.end() && (it->second.exhausted || s.now_ms < it->second.next_try_ms)) {
        out.waiting = "retry-later";
        return out;
      }
      if (attempt_starts_.size() >= kMaxProbesPerMinute) {
        out.waiting = "minute-cap";
        return out;
      }
      if (!send || !send(s.plane_x + kProbeOffsetX, s.plane_y)) {
        return out;  // 送不出去不開始、不算次數
      }

      phase_ = phase_e::probing;
      probe_key_ = key;
      probe_p0_x_ = s.plane_x;
      probe_p0_y_ = s.plane_y;
      candidate_x_ = s.plane_x;
      candidate_y_ = s.plane_y;
      settled_count_ = 1;
      probe_start_ms_ = s.now_ms;
      probe_crop_x_ = s.crop_x;
      probe_crop_y_ = s.crop_y;
      probe_crop_w_ = s.crop_w;
      probe_crop_h_ = s.crop_h;
      probe_src_w_ = s.src_w;
      probe_src_h_ = s.src_h;
      attempt_starts_.push_back(s.now_ms);
      ++attempts_started_;
      return out;
    }

    hotspot_cache_t &cache() {
      return cache_;
    }
    std::size_t attempts_started() const {
      return attempts_started_;
    }
    bool probing() const {
      return phase_ == phase_e::probing;
    }

  private:
    enum class phase_e : std::uint8_t {
      idle,
      probing,
      restoring,
    };

    struct backoff_t {
      int failures = 0;
      std::uint64_t next_try_ms = 0;
      bool exhausted = false;
    };

    /// P1 已定（或逾時判定 (0,0)）：hx／hy 是未裁座標的熱點。
    result_t settle(result_t &out, const sample_in_t &s, int hx, int hy) {
      const int crop_hx = hx - probe_crop_x_;
      const int crop_hy = hy - probe_crop_y_;
      const bool in_cropped = crop_hx >= 0 && crop_hy >= 0 && static_cast<std::uint32_t>(crop_hx) < probe_crop_w_ &&
                               static_cast<std::uint32_t>(crop_hy) < probe_crop_h_;
      const bool in_src = hx >= 0 && hy >= 0 && static_cast<std::uint32_t>(hx) < probe_src_w_ &&
                          static_cast<std::uint32_t>(hy) < probe_src_h_;
      event_t ev;
      ev.width = probe_crop_w_;
      ev.height = probe_crop_h_;
      ev.hot_x = crop_hx;
      ev.hot_y = crop_hy;
      ev.elapsed_ms = s.now_ms >= probe_start_ms_ ? s.now_ms - probe_start_ms_ : 0;

      if (in_cropped) {
        cache_.store(probe_key_, hotspot_cache_t::entry_t {crop_hx, crop_hy});
        backoff_.erase(probe_key_);
        ev.measured = true;
        out.event = ev;
        begin_restore(true, probe_p0_x_ + hx, probe_p0_y_ + hy, s);
        out.shape_unknown = true;
        return out;
      }

      ev.reason = fail_e::out_of_range;
      out.event = ev;
      record_failure(probe_key_, s.now_ms);
      if (in_src) {
        // 反推的熱點在未裁點陣內（只是落在裁掉的透明邊）：位置是可信的，送回原位再放棄。
        begin_restore(false, probe_p0_x_ + hx, probe_p0_y_ + hy, s);
      } else {
        phase_ = phase_e::idle;  // 還不知道 H：不動
      }
      out.shape_unknown = true;
      return out;
    }

    /// 放棄這次量測：記退避、回 unknown。熱點還不知道（未定住）時不送回原位，游標停在送出 T 之後的位置。
    result_t fail(result_t &out, const sample_in_t &s, fail_e reason) {
      event_t ev;
      ev.measured = false;
      ev.reason = reason;
      ev.width = probe_crop_w_;
      ev.height = probe_crop_h_;
      ev.elapsed_ms = s.now_ms >= probe_start_ms_ ? s.now_ms - probe_start_ms_ : 0;
      out.event = ev;
      record_failure(probe_key_, s.now_ms);
      phase_ = phase_e::idle;
      out.shape_unknown = s.valid && s.fb_present && !s.blank;
      return out;
    }

    void begin_restore(bool success, int restore_x, int restore_y, const sample_in_t &s) {
      (void) success;  // 成功與失敗送回原位是同一件事，差別只在快取與退避（呼叫端已處理）
      phase_ = phase_e::restoring;
      restore_key_ = probe_key_;
      restore_plane_x_ = probe_p0_x_;
      restore_plane_y_ = probe_p0_y_;
      restore_x_ = restore_x;
      restore_y_ = restore_y;
      restore_start_ms_ = s.now_ms;
      restore_sent_ = false;
      // 送回原位由下一次 step 的 restoring 分支送（第一次會立刻送，因為 restore_sent_ 還是 false）。
    }

    void record_failure(const cache_key_t &key, std::uint64_t now_ms) {
      auto &b = backoff_[key];
      ++b.failures;
      if (b.failures >= kMaxProbeFailures) {
        b.exhausted = true;
      } else {
        b.next_try_ms = now_ms + kBackoffMs[b.failures - 1];
      }
    }

    hotspot_cache_t cache_;
    std::unordered_map<cache_key_t, backoff_t, cache_key_hash_t> backoff_;
    std::deque<std::uint64_t> attempt_starts_;
    std::size_t attempts_started_ = 0;

    phase_e phase_ = phase_e::idle;

    // 空閒穩定度。
    bool stable_valid_ = false;
    cache_key_t stable_key_;
    int stable_x_ = 0;
    int stable_y_ = 0;
    int stable_count_ = 0;

    // 量測中（probe_* 是開始當下的快照，期間形狀不能換，尺寸也不變）。
    cache_key_t probe_key_;
    int probe_p0_x_ = 0;
    int probe_p0_y_ = 0;
    int candidate_x_ = 0;
    int candidate_y_ = 0;
    int settled_count_ = 0;
    std::uint64_t probe_start_ms_ = 0;
    int probe_crop_x_ = 0;
    int probe_crop_y_ = 0;
    std::uint32_t probe_crop_w_ = 0;
    std::uint32_t probe_crop_h_ = 0;
    std::uint32_t probe_src_w_ = 0;
    std::uint32_t probe_src_h_ = 0;

    // 送回原位中。
    cache_key_t restore_key_;
    int restore_plane_x_ = 0;
    int restore_plane_y_ = 0;
    int restore_x_ = 0;
    int restore_y_ = 0;
    std::uint64_t restore_start_ms_ = 0;
    bool restore_sent_ = false;
  };
}  // namespace linux_cursor
