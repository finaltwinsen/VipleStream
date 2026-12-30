/**
 * @file local_cursor.h
 * @brief §CLIENT-CURSOR：閘道把主機的 0x5516 形狀組齊、記住最近的形狀與狀態，決定哪些要轉成 JSON 送給頁面。
 *
 * 純邏輯、不碰執行緒與網路（單元測試 tests/test_local_cursor.cpp 直接編）。
 * 形狀的組裝規則跟桌面端 moonlight-qt/app/streaming/input/clientcursor.h 的 ShapeStore 相同：
 * 段落起點要接上已收到的長度（重複與跳號不收、半成品保留），換編號丟掉上一張的半成品，
 * 同一編號換了尺寸或熱點就整張作廢，起點 0 又來一次是主機從頭重送。
 * 快取留最近 kCacheMax 個，跟協定（ClientCursor.h 的 VIPLE_CC_CACHE）一致；主機覺得觀看端
 * 已經淘汰的形狀會整張重送，所以快取滿了就淘汰最久沒用過的那個。
 *
 * 轉發規則（controller 照這裡回的東西送 JSON）：
 * - 同一場同一個 id 只送一次：形狀組齊時送，送過的記在 sent 名單，名單也只留最近 kCacheMax 個
 *   （頁面那邊同樣留最近 16 個，規則要對齊，主機重送被淘汰的形狀時才送得過去）。
 * - 狀態引用到的形狀算「用過」一次（更新名單順序），跟桌面端相同。
 * - 觀看者 attach 時把快取裡的形狀全部重送（頁面重新連上要重送）、把最新狀態也重送一次；
 *   detach（頁面斷線、被換下）後只記不清名單，形狀與狀態繼續留給下一個 attach 的頁面。
 * - 狀態只在內容真的變了時回傳要送：主機的位置重送（同狀態同編號、只有位置不同）不會變成 JSON。
 */
#pragma once

#include "backend.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <utility>

namespace gw {
  /// 跟協定一致的上限（ClientCursor.h 的 VIPLE_CC_MAX_DIM／VIPLE_CC_SHAPE_CHUNK_MAX／VIPLE_CC_CACHE）。
  inline constexpr uint16_t cursor_max_dim = 128;
  inline constexpr size_t cursor_chunk_max = 1024;
  inline constexpr size_t cursor_cache_max = 16;

  /// BGRA 轉 RGBA（頁面的 canvas 要 RGBA）；不足一整個像素的尾巴直接丟掉（組齊的形狀不會有尾巴）。
  inline bytes_t bgra_to_rgba(std::span<const uint8_t> bgra) {
    bytes_t out;
    out.reserve(bgra.size() & ~size_t {3});
    for (size_t i = 0; i + 4 <= bgra.size(); i += 4) {
      out.push_back(bgra[i + 2]);
      out.push_back(bgra[i + 1]);
      out.push_back(bgra[i]);
      out.push_back(bgra[i + 3]);
    }
    return out;
  }

  /// 0x5516 形狀的分段重組（規則見檔頭）。
  class cursor_assembler_t {
  public:
    void reset() {
      pending_.reset();
    }

    /// 餵進一段；這一張剛好組齊時回傳它（組齊的同時把半成品清掉）。範圍不合法的段落直接略過，不動半成品。
    std::optional<client_cursor_shape_t> offer(const client_cursor_chunk_t &chunk) {
      if (chunk.id == 0 || chunk.w == 0 || chunk.h == 0 || chunk.w > cursor_max_dim || chunk.h > cursor_max_dim ||
          chunk.hx >= chunk.w || chunk.hy >= chunk.h || chunk.data.empty() || chunk.data.size() > cursor_chunk_max) {
        return std::nullopt;
      }
      const uint32_t total = static_cast<uint32_t>(chunk.w) * chunk.h * 4;
      if (chunk.offset >= total || chunk.data.size() > total - chunk.offset) {
        return std::nullopt;
      }
      if (!pending_ || pending_->id != chunk.id) {
        pending_ = pending_t {chunk.id, chunk.w, chunk.h, chunk.hx, chunk.hy, {}};
      } else if (chunk.w != pending_->w || chunk.h != pending_->h || chunk.hx != pending_->hx || chunk.hy != pending_->hy) {
        pending_.reset();  // 同一編號卻換了尺寸／熱點：兩張對不起來，整張丟掉重來
        return std::nullopt;
      } else if (chunk.offset == 0) {
        pending_->data.clear();  // 主機從頭重送
      }
      if (pending_->data.size() != chunk.offset) {
        return std::nullopt;  // 重複（較小）或跳號（較大）：不收，半成品保留
      }
      pending_->data.insert(pending_->data.end(), chunk.data.begin(), chunk.data.end());
      if (pending_->data.size() != total) {
        return std::nullopt;
      }
      client_cursor_shape_t done {pending_->id, pending_->w, pending_->h, pending_->hx, pending_->hy, std::move(pending_->data)};
      pending_.reset();
      return done;
    }

  private:
    struct pending_t {
      uint16_t id {};
      uint16_t w {};
      uint16_t h {};
      uint16_t hx {};
      uint16_t hy {};
      bytes_t data {};
    };

    std::optional<pending_t> pending_;
  };

  /// 組齊、快取與「現在該不該送」的決定，全部在主執行緒上用（common-c 的回呼先複製再轉過來）。
  class local_cursor_t {
  public:
    /// 新的一場 backend 場次：形狀快取、最新狀態與半成品全清（主機那邊編號也從 1 重新開始）。
    void reset() {
      assembler_.reset();
      cache_.clear();
      latest_.reset();
      detach();
    }

    /// 觀看者離開（斷線、被換下）：送過的名單與已送狀態清掉，下一個 attach 要重送；快取與最新狀態留著。
    void detach() {
      attached_ = false;
      sent_.clear();
      sent_state_.reset();
    }

    bool attached() const {
      return attached_;
    }

    /// 觀看者接上：回快取裡全部的形狀（舊的先送），並記成已送。最新狀態由 latest_state() + on_state() 重送。
    std::vector<client_cursor_shape_t> attach() {
      attached_ = true;
      sent_.clear();
      for (const auto &shape : cache_) {
        sent_.push_back(shape.id);
      }
      sent_state_.reset();
      return {cache_.begin(), cache_.end()};
    }

    const std::optional<client_cursor_state_t> &latest_state() const {
      return latest_;
    }

    /// 餵進形狀的一段；組齊、且這一場這一頁還沒送過時回傳要送的形狀。
    /// attach 之前（還沒進串流、或觀看者離開的寬限期）到達的形狀只進快取，attach 時一次送。
    std::optional<client_cursor_shape_t> on_chunk(const client_cursor_chunk_t &chunk) {
      if (find_cache(chunk.id) != nullptr) {
        return std::nullopt;  // 已在快取裡：同一編號內容不會變（規則見檔頭）
      }
      auto done = assembler_.offer(chunk);
      if (!done) {
        return std::nullopt;
      }
      cache_.push_back(*done);
      while (cache_.size() > cursor_cache_max) {
        cache_.pop_front();  // 最久沒組齊的那個先淘汰
      }
      if (!attached_ || is_sent(done->id)) {
        return std::nullopt;  // 這一頁已經有了（主機重送被淘汰的形狀時，名單前面的就是頁面已淘汰的）
      }
      touch_sent(done->id);
      return done;
    }

    /// 餵進一則狀態；內容跟上次送給這頁的不同、且觀看者接著時回傳要送的狀態（位置重送不會到這步）。
    std::optional<client_cursor_state_t> on_state(const client_cursor_state_t &now) {
      latest_ = now;
      if (now.id != 0) {
        touch_cache(now.id);  // 狀態引用到了＝用過一次：快取與送過名單都更新順序（跟桌面端相同）
        if (is_sent(now.id)) {
          touch_sent(now.id);
        }
      }
      if (!attached_) {
        return std::nullopt;
      }
      if (sent_state_ && *sent_state_ == now) {
        return std::nullopt;
      }
      sent_state_ = now;
      return now;
    }

  private:
    void touch_cache(uint16_t id) {
      for (auto it = cache_.begin(); it != cache_.end(); ++it) {
        if (it->id == id) {
          auto shape = std::move(*it);
          cache_.erase(it);
          cache_.push_back(std::move(shape));
          return;
        }
      }
    }

    const client_cursor_shape_t *find_cache(uint16_t id) const {
      for (const auto &shape : cache_) {
        if (shape.id == id) {
          return &shape;
        }
      }
      return nullptr;
    }

    bool is_sent(uint16_t id) const {
      return std::find(sent_.begin(), sent_.end(), id) != sent_.end();
    }

    void touch_sent(uint16_t id) {
      const auto it = std::find(sent_.begin(), sent_.end(), id);
      if (it != sent_.end()) {
        sent_.erase(it);
      }
      sent_.push_back(id);
      while (sent_.size() > cursor_cache_max) {
        sent_.pop_front();
      }
    }

    cursor_assembler_t assembler_;
    std::deque<client_cursor_shape_t> cache_;  // 最前面最久、最下面最近組齊
    std::deque<uint16_t> sent_;                // 已送給目前這一頁的編號，同樣前舊後新
    std::optional<client_cursor_state_t> latest_;
    std::optional<client_cursor_state_t> sent_state_;
    bool attached_ {};
  };
}  // namespace gw
