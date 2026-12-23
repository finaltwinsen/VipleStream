/**
 * @file src/cursor_visibility.h
 * @brief §BROWSER-CURSOR：「游標現在是不是被程式藏起來」的純邏輯，給瀏覽器串流決定要不要鎖住滑鼠。
 *
 * 只有規則，不碰系統 API 與 logging，單元測試可以單獨編。取樣在各平台（platf::cursor_visibility_sample），
 * 接線在 stream.cpp（只有瀏覽器閘道那一場會啟動），協定見 docs/specs/browser_streaming.md §5.1、§7。
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace cursor_visibility {
  /// 0x5514 的內容（wire 上的值，不可以改）
  enum class state_e : std::uint8_t {
    unknown = 0,  ///< 這台主機或這種擷取方式看不出來；收到的那一方照沒有這個訊號時的規則做
    shown = 1,
    hidden = 2,
  };

  enum class sample_e : std::uint8_t {
    unknown,
    shown,
    hidden,
    keep,  ///< 這一次不算數，維持上一個結論
  };

  inline const char *name(state_e s) {
    switch (s) {
      case state_e::shown:
        return "shown";
      case state_e::hidden:
        return "hidden";
      default:
        return "unknown";
    }
  }

  /**
   * @brief Windows 的 GetCursorInfo。
   * @param ok 呼叫成功
   * @param flags CURSORINFO::flags（1＝CURSOR_SHOWING，2＝CURSOR_SUPPRESSED）
   * @param has_shape CURSORINFO::hCursor 不是 NULL。SetCursor(NULL) 藏起來的游標，flags 仍然是 SHOWING
   * @param seen 這個行程看過游標。沒接滑鼠的主機本來就沒有游標，那不是程式藏的
   */
  inline sample_e from_windows(bool ok, std::uint32_t flags, bool has_shape, bool seen) {
    if (!ok) {
      return sample_e::unknown;
    }
    if (flags & 2) {
      return sample_e::keep;  // 剛用過觸控，系統自己收起來的
    }
    if ((flags & 1) && has_shape) {
      return sample_e::shown;
    }
    return seen ? sample_e::hidden : sample_e::unknown;
  }

  /// 整張透明的游標：X11 與部分 Wayland 程式這樣藏。pixel 是 ARGB，stride 是一列有幾個元素
  template<class Pixel>
  bool blank_argb(const Pixel *pixels, std::size_t width, std::size_t height, std::size_t stride) {
    for (std::size_t y = 0; y < height; ++y) {
      for (std::size_t x = 0; x < width; ++x) {
        if ((static_cast<std::uint32_t>(pixels[y * stride + x]) >> 24) != 0) {
          return false;
        }
      }
    }
    return true;
  }

  inline std::uint64_t clock_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
  }

  /**
   * @brief 擷取執行緒順手看到的游標狀態（Linux 沒有跟擷取無關的問法）。寫的是擷取執行緒，讀的是取樣執行緒。
   *
   * 擷取停掉或換成看不到游標的方式之後不會再有人寫，所以太舊的當成不知道。
   */
  class published_t {
  public:
    static constexpr std::uint64_t stale_ms = 2000;

    void store(bool visible, std::uint64_t now_ms) {
      packed_.store(now_ms << 2 | (visible ? 1u : 2u), std::memory_order_relaxed);
    }

    sample_e load(std::uint64_t now_ms) const {
      const auto v = packed_.load(std::memory_order_relaxed);
      const auto at = v >> 2;
      if (v == 0 || (now_ms > at && now_ms - at > stale_ms)) {
        return sample_e::unknown;
      }
      return (v & 3) == 1 ? sample_e::shown : sample_e::hidden;
    }

  private:
    std::atomic<std::uint64_t> packed_ {0};
  };

  inline published_t g_captured;  ///< 整台主機只有一個游標；同時有兩個擷取時誰最後寫都一樣

  /**
   * @brief 遲滯：把每 50 ms 一次的取樣變成穩定的狀態。
   *
   * 「藏起來」要連續一段時間才算（讀取畫面、切選單時會閃）；「出現」馬上算，頁面才不會在使用者已經移動滑鼠、
   * 正要點桌面的那一下把滑鼠鎖住。鎖住之後要不要放開，由頁面自己再等一下（pointer-policy.js）。
   */
  class tracker_t {
  public:
    static constexpr std::uint64_t hidden_ms = 300;
    static constexpr std::uint64_t unknown_ms = 1000;  ///< 換桌面（UAC、鎖定畫面）的那一下讀不到

    /// @return 狀態變了才有值；第一個結論也算
    std::optional<state_e> step(sample_e s, std::uint64_t now_ms) {
      if (s == sample_e::keep) {
        return std::nullopt;
      }
      const auto next = s == sample_e::shown ? state_e::shown : s == sample_e::hidden ? state_e::hidden : state_e::unknown;
      if (next == state_) {
        pending_ = next;
        return std::nullopt;
      }
      if (next != pending_) {
        pending_ = next;
        since_ = now_ms;
      }
      const auto wait = next == state_e::shown ? 0 : next == state_e::hidden ? hidden_ms : unknown_ms;
      if (now_ms - since_ < wait) {
        return std::nullopt;
      }
      state_ = next;
      return state_;
    }

  private:
    std::optional<state_e> state_;
    std::optional<state_e> pending_;
    std::uint64_t since_ {};
  };
}  // namespace cursor_visibility
