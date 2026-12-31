/**
 * @file src/kwin_cursor_stream.h
 * @brief §CLIENT-CURSOR（Linux／KWin 虛擬螢幕）：metadata 串流的純邏輯——影像來源選擇器、
 *        每個 buffer 的游標合併、預乘 RGBA 轉形狀（裁透明邊時熱點一起修正）。
 *
 * 只有規則，不碰 PipeWire、不開執行緒、不記 log，時間全部由參數傳入，單元測試見
 * tests/unit/test_kwin_cursor_stream.cpp。接線在 platform/linux/portalgrab.cpp（雙串流擷取）與
 * platform/linux/misc.cpp 的 platf::client_cursor_sample()。
 *
 * 背景（KWin 6.8.4 的行為，見協定 zkde_screencast_unstable_v1 的 pointer 列舉）：
 * 同一個輸出可以開好幾條串流，每條各自決定游標要不要畫進影像：
 * A＝embedded（2，游標畫進影像，既有行為）、B＝metadata（4，影像不帶游標，
 * 每個 buffer 帶 SPA_META_Cursor）。影像裡不要畫游標時改用 B，觀看端看不到游標就改用 A，
 * 游標藏起來時維持目前那一條不切（切過去也只是同一張沒有游標的畫面，白費一趟）。
 * metadata 只在游標變時送的 buffer 影像是空的（SPA_CHUNK_FLAG_CORRUPTED），那種 buffer
 * 只能拿游標資料，不算一張影像；判斷在呼叫端（portalgrab.cpp），這個標頭只處理真的交過來的資料。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

// local includes
#include "src/client_cursor.h"
#include "src/linux_cursor.h"

namespace kwin_cursor_stream {
  /// KWin 每個 buffer 最多宣告這麼大的游標圖（256×256，見 portalgrab.cpp 的 SPA_PARAM_Meta）。
  constexpr std::uint32_t kMaxBitmapDim = 256;

  /// 影像來源：A＝既有的 embedded 串流，B＝metadata 串流。
  enum class source_e : std::uint8_t {
    embedded,
    metadata,
  };

  inline const char *source_name(source_e s) {
    return s == source_e::metadata ? "metadata" : "embedded";
  }

  /// 要換到目標串流的第一張有效影像後才真的換過去（見 selector_t）；這段時間上限。
  constexpr std::uint64_t kSwitchTimeoutMs = 300;
  /// 換到 B 之後，A 繼續 active 這麼久才停（省GPU），避免 suppressed 邊界附近來回切。
  constexpr std::uint64_t kDeactivateEmbeddedMs = 2000;

  struct selector_input_t {
    bool suppressed = false;     ///< 影像裡不要畫游標（全域 client_cursor_suppressed）
    bool cursor_hidden = false;  ///< 游標藏起來或不在這個輸出：兩條的影像一樣，用 B 就能把 A 停掉
    bool b_available = false;    ///< B 已開起來且還活著；沒有 B 整場只有 A
    bool frame_from_pending_arrived = false;  ///< 呼叫端觀察到目標串流的第一張有效影像
    std::uint64_t now_ms = 0;
  };

  struct selector_result_t {
    source_e current = source_e::embedded;
    bool pending = false;
    source_e pending_target = source_e::embedded;  ///< pending 時才有意義
    bool activate_target = false;                  ///< 這一步才開始等目標：呼叫端先 set_active(true)
    bool deactivate_embedded = false;              ///< 換到 B 已滿 kDeactivateEmbeddedMs：呼叫端 set_active(false) 停 A（只報告一次）
    bool switched = false;                         ///< 這一步收到目標第一張影像、來源已換
    bool switch_timed_out = false;                 ///< 等了 kSwitchTimeoutMs 還沒收到目標影像：繼續用舊來源
  };

  /**
   * @brief 影像來源選擇器（呼叫端在擷取執行緒每圈餵一次）。
   * @details 規則：
   *          - suppressed → 要 B；看得見游標但不 suppressed（unknown／captured／剛開始）→ 要 A；
   *          - 游標藏起來 → 也要 B：影像一樣，A 停掉後合成器每張只要畫一次（遊戲多半是這種）；
   *          - B 不可用 → 一律要 A（整場照舊，樣本走 unknown 的路）；
   *          - 要換的時候先回 activate_target（呼叫端 set_active(true)），收到第一張有效影像才換，
   *            在那之前繼續用舊的；滿 kSwitchTimeoutMs 還沒到就回 switch_timed_out 並放棄這一次
   *            （下一圈還需要換就重新開始等）。
   *          - 換到 B 之後滿 kDeactivateEmbeddedMs 才回 deactivate_embedded（只回一次）；2 秒內
   *            換回 A 就取消。B 在整場都保持 active（要靠它拿游標資料），不會被停。
   */
  class selector_t {
  public:
    selector_result_t step(const selector_input_t &in) {
      selector_result_t out;

      const source_e wanted = ((in.suppressed || in.cursor_hidden) && in.b_available) ? source_e::metadata : source_e::embedded;
      bool timed_out_now = false;

      if (pending_) {
        if (pending_->target != wanted) {
          pending_.reset();  // 需求反了：取消舊的等待，下面重新開始等新的目標
        } else if (in.frame_from_pending_arrived) {
          current_ = pending_->target;
          pending_.reset();
          out.switched = true;
          if (current_ == source_e::metadata) {
            deactivate_at_ = in.now_ms + kDeactivateEmbeddedMs;
            embedded_active_ = true;  // A 還開著，2 秒後才停；這期間換回來就不用停
          } else {
            deactivate_at_.reset();  // 回到 A：不再有「停 A」這回事（A 是目前來源，本來就 active）
            embedded_active_ = true;
          }
        } else if (in.now_ms >= pending_->since_ms && in.now_ms - pending_->since_ms >= kSwitchTimeoutMs) {
          pending_.reset();
          out.switch_timed_out = true;
          timed_out_now = true;  // 這一步只回報逾時就停（呼叫端 log 後繼續用舊的），下一圈才重新等
        }
      }

      if (!pending_ && !timed_out_now && wanted != current_) {
        pending_ = pending_t {wanted, in.now_ms};
        out.activate_target = true;
        if (wanted == source_e::embedded) {
          // A 重新開著：這次等待若中途取消（又要 B），也要記得 2 秒後再停它
          embedded_active_ = true;
          deactivate_at_ = in.now_ms + kDeactivateEmbeddedMs;
        }
      }

      out.current = current_;
      if (pending_) {
        out.pending = true;
        out.pending_target = pending_->target;
      }
      return finish(in.now_ms, out);
    }

    void reset() {
      current_ = source_e::embedded;
      pending_.reset();
      deactivate_at_.reset();
      embedded_active_ = true;
    }

    source_e current() const {
      return current_;
    }
    bool pending() const {
      return pending_.has_value();
    }
    std::optional<source_e> pending_target() const {
      return pending_ ? std::optional<source_e> {pending_->target} : std::nullopt;
    }
    /// A 目前是不是 active（給呼叫端／測試對照，停用只由 deactivate_embedded 那一步觸發）。
    bool embedded_active() const {
      return embedded_active_;
    }

  private:
    struct pending_t {
      source_e target = source_e::embedded;
      std::uint64_t since_ms = 0;
    };

    /// 2 秒到期檢查放在出口：只有目前在 B、且還沒停過 A 才回。
    selector_result_t finish(std::uint64_t now_ms, selector_result_t &out) {
      if (current_ == source_e::metadata && !pending_ && embedded_active_ && deactivate_at_ &&
          now_ms >= *deactivate_at_) {
        out.deactivate_embedded = true;
        embedded_active_ = false;
        deactivate_at_.reset();
      }
      out.current = current_;
      return out;
    }

    source_e current_ = source_e::embedded;
    std::optional<pending_t> pending_;
    std::optional<std::uint64_t> deactivate_at_;  ///< 換到 B 後停 A 的時刻；還沒滿 2 秒就換回 A 就取消
    bool embedded_active_ = true;                 ///< A 一接上就是 active（pw_stream_connect 後的狀態）
  };

  /// 一個 buffer 的游標 metadata（呼叫端已把 bitmap 複製出來並打包成 w×h×4；座標是輸出像素）。
  struct cursor_buffer_t {
    bool has_meta = false;    ///< 這個 buffer 沒有 SPA_META_Cursor 時整筆忽略（位置也不更新）
    std::uint32_t id = 0;     ///< 0＝游標藏起來或不在這個輸出（只看 id，其他欄位不可信）
    int pos_x = 0;            ///< 熱點在輸出裡的像素位置（id≠0 才有意義）
    int pos_y = 0;
    int hot_x = 0;            ///< 熱點在圖內的座標（id≠0 才有意義）
    int hot_y = 0;
    bool has_bitmap = false;  ///< bitmap_offset≠0 才有圖（KWin 只在圖變的那一個 buffer 給一次）
    std::uint32_t bitmap_w = 0;
    std::uint32_t bitmap_h = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> bitmap;  ///< 預乘 RGBA、bitmap_w×bitmap_h×4
  };

  /// 合併後（發布給取樣端的）游標狀態：位置只在有 buffer 時更新，沒有圖就沿用上一張。
  struct merged_t {
    bool has = false;  ///< 至少看過一個帶 meta 的 buffer
    bool visible = false;
    int pos_x = 0;
    int pos_y = 0;
    int hot_x = 0;
    int hot_y = 0;
    std::uint32_t bitmap_w = 0;
    std::uint32_t bitmap_h = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> bitmap;
  };

  /**
   * @brief 「每個 dequeue 出來的 buffer 都要先讀游標資料才可以丟掉」的合併規則。
   * @details 呼叫端在把較舊的 buffer 還給 PipeWire 之前，對每一個都呼叫 apply()：
   *          - 沒有 meta → 整筆忽略，狀態不動；
   *          - id==0 → visible＝false（位置與圖留著不用，圖要留到游標再出現時沿用）；
   *          - id≠0 → visible＝true、位置與熱點換成這一個的；有合法的圖才換圖，沒有圖沿用上一張
   *            （合法＝尺寸非零、不超過上限、位元組數對得上，否則當作這一個沒給圖）。
   */
  class merger_t {
  public:
    const merged_t &apply(const cursor_buffer_t &buf) {
      if (!buf.has_meta) {
        return state_;
      }
      state_.has = true;
      if (buf.id == 0) {
        state_.visible = false;
        return state_;
      }
      state_.visible = true;
      state_.pos_x = buf.pos_x;
      state_.pos_y = buf.pos_y;
      state_.hot_x = buf.hot_x;
      state_.hot_y = buf.hot_y;
      if (buf.has_bitmap && buf.bitmap && buf.bitmap_w > 0 && buf.bitmap_h > 0 &&
          buf.bitmap_w <= kMaxBitmapDim && buf.bitmap_h <= kMaxBitmapDim &&
          buf.bitmap->size() == static_cast<std::size_t>(buf.bitmap_w) * buf.bitmap_h * 4) {
        state_.bitmap_w = buf.bitmap_w;
        state_.bitmap_h = buf.bitmap_h;
        state_.bitmap = buf.bitmap;
      }
      return state_;
    }

    const merged_t &state() const {
      return state_;
    }

    void reset() {
      state_ = {};
    }

  private:
    merged_t state_;
  };

  enum class shape_status_e : std::uint8_t {
    ok,
    blank,    ///< 整張全透明：呼叫端回 hidden
    too_big,  ///< 裁完（或含熱點展開後）超過協定上限 128：呼叫端回 unknown，不縮放
    invalid,  ///< 熱點落在圖外、尺寸不合法：呼叫端回 unknown
  };

  struct shape_result_t {
    shape_status_e status = shape_status_e::invalid;
    client_cursor::shape_t shape;  ///< status==ok 才有意義（BGRA、不預乘、熱點已修正）
  };

  /**
   * @brief 預乘 RGBA 圖＋圖內熱點 → 可送觀看端的形狀（重用 linux_cursor::prepare 的轉換與裁邊）。
   * @details KWin 的 bitmap 是 SPA_VIDEO_FORMAT_RGBA 的預乘像素（記憶體依序 R、G、B、A），
   *          prepare 吃的是 BGRA 序的預乘位元組，所以先把 R、B 對調再交給它。
   *          裁邊後熱點跟著減（hot－crop）；熱點落在裁掉的那一邊（透明邊裡）就不裁那一邊：
   *          把那一邊展開到熱點為止（中間是定義上全透明的列／行，補 0），展開後超過 128 回 too_big。
   *          熱點在圖外（負數或 ≥ 尺寸）回 invalid；整張全透明回 blank。
   */
  inline shape_result_t shape_from_premult_rgba(const std::uint8_t *rgba, std::uint32_t width, std::uint32_t height,
                                                int hot_x, int hot_y) {
    shape_result_t out;
    if (rgba == nullptr || width == 0 || height == 0 || width > kMaxBitmapDim || height > kMaxBitmapDim ||
        hot_x < 0 || hot_y < 0 || static_cast<std::uint32_t>(hot_x) >= width ||
        static_cast<std::uint32_t>(hot_y) >= height) {
      return out;
    }

    std::vector<std::uint8_t> bgra_premult(static_cast<std::size_t>(width) * height * 4);
    for (std::size_t i = 0; i + 3 < bgra_premult.size(); i += 4) {
      bgra_premult[i] = rgba[i + 2];      // B
      bgra_premult[i + 1] = rgba[i + 1];  // G
      bgra_premult[i + 2] = rgba[i];      // R
      bgra_premult[i + 3] = rgba[i + 3];  // A
    }
    const auto prep = linux_cursor::prepare(bgra_premult.data(), width, height);
    if (!prep.valid) {
      return out;
    }
    if (prep.blank) {
      out.status = shape_status_e::blank;
      return out;
    }
    if (prep.too_big) {
      out.status = shape_status_e::too_big;
      return out;
    }

    // 展開的範圍：裁邊的範圍把熱點也包進來（熱點在透明邊裡的那一邊不裁）。
    const int left = std::min(prep.crop_x, hot_x);
    const int top = std::min(prep.crop_y, hot_y);
    const int right = std::max(prep.crop_x + static_cast<int>(prep.crop_w), hot_x + 1);   // 不含
    const int bottom = std::max(prep.crop_y + static_cast<int>(prep.crop_h), hot_y + 1);  // 不含
    const int new_w = right - left;
    const int new_h = bottom - top;
    if (new_w <= 0 || new_h <= 0 ||
        new_w > static_cast<int>(client_cursor::kMaxDim) ||
        new_h > static_cast<int>(client_cursor::kMaxDim)) {
      out.status = shape_status_e::too_big;
      return out;
    }

    client_cursor::shape_t shape;
    shape.width = static_cast<std::uint16_t>(new_w);
    shape.height = static_cast<std::uint16_t>(new_h);
    shape.hot_x = static_cast<std::uint16_t>(hot_x - left);
    shape.hot_y = static_cast<std::uint16_t>(hot_y - top);
    shape.bgra.assign(static_cast<std::size_t>(new_w) * new_h * 4, 0);
    const int dst_x = prep.crop_x - left;
    const int dst_y = prep.crop_y - top;
    for (std::uint32_t y = 0; y < prep.crop_h; ++y) {
      const std::uint8_t *src_row = &prep.shape.bgra[static_cast<std::size_t>(y) * prep.shape.width * 4];
      std::uint8_t *dst_row = &shape.bgra[(static_cast<std::size_t>(dst_y + static_cast<std::int32_t>(y)) * new_w + dst_x) * 4];
      std::copy_n(src_row, static_cast<std::size_t>(prep.shape.width) * 4, dst_row);
    }
    if (!client_cursor::valid_shape(shape)) {
      return out;  // 理論上不會發生（範圍已夾在協定上限內）；當 invalid 安全回 unknown
    }
    out.status = shape_status_e::ok;
    out.shape = std::move(shape);
    return out;
  }
}  // namespace kwin_cursor_stream
