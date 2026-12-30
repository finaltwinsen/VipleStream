/**
 * @file src/platform/linux/portal_output_watch.h
 * @brief §PORTAL-RESIZE：portal 擷取途中螢幕改了解析度，要不要重建擷取。
 *
 * KWin 不會為此重新協商 PipeWire 的格式：它把新的桌面縮放進原本的大小繼續送。同比例縮小時這樣最好（不中斷）；
 * 長寬比不同就會被拉變形，變大則一直是糊的，兩種都要等到重新連線才會好。重建一次擷取就會拿到新的大小，不用再授權。
 * 會自己重新協商的合成器走原本的路，不受影響。
 */
#pragma once

#include <chrono>
#include <cstdint>

#ifdef SUNSHINE_BUILD_WAYLAND
  #include <algorithm>
  #include <cstring>
  #include <memory>
  #include <poll.h>
  #include <vector>
  #include <wayland-client.h>
#endif

namespace portal_output_watch {
  using clock = std::chrono::steady_clock;

  struct extent_t {
    int w = 0;
    int h = 0;
    bool operator==(const extent_t &) const = default;
  };

  /// 擷取大小 cap、螢幕現在的大小 out：畫面會變形，或會比螢幕糊，才值得中斷一下重建
  constexpr bool needs_rebuild(extent_t cap, extent_t out) {
    if (cap.w <= 0 || cap.h <= 0 || out.w <= 0 || out.h <= 0) {
      return false;
    }
    if (out.w > cap.w || out.h > cap.h) {
      return true;
    }
    // 長寬比差 1% 以內當成相同（1366x768 對 16:9 之類的取整）
    const auto a = static_cast<std::int64_t>(cap.w) * out.h;
    const auto b = static_cast<std::int64_t>(cap.h) * out.w;
    const auto diff = a > b ? a - b : b - a;
    return diff * 100 > (a > b ? a : b);
  }

  /// 遊戲開全螢幕時常連換兩三次模式：停住這麼久才算數，不要每次都重建
  constexpr std::chrono::milliseconds k_settle {400};

  class settle_t {
  public:
    /// 每次看到螢幕現在的大小就叫；穩定下來而且需要重建時回 true
    bool feed(clock::time_point now, extent_t cap, extent_t out) {
      if (!(out == last_)) {
        last_ = out;
        since_ = now;
      }
      return needs_rebuild(cap, out) && now - since_ >= k_settle;
    }

  private:
    extent_t last_ {};
    clock::time_point since_ {};
  };

#ifdef SUNSHINE_BUILD_WAYLAND
  /// 自己開一條 Wayland 連線聽 wl_output 的模式。開始時會等合成器回一次，之後每次查都不等待。
  class watch_t {
  public:
    watch_t() = default;
    watch_t(const watch_t &) = delete;
    watch_t &operator=(const watch_t &) = delete;

    ~watch_t() {
      stop();
    }

    /// cap＝協商出來的擷取大小。剛好一個螢幕是這個大小才看它；對不上或有兩個一樣大的就不看，免得看錯螢幕
    void start(extent_t cap) {
      stop();
      cap_ = cap;
      settle_ = {};
      display_ = wl_display_connect(nullptr);
      if (!display_) {
        return;
      }
      registry_ = wl_display_get_registry(display_);
      wl_registry_add_listener(registry_, &k_registry, this);
      if (wl_display_roundtrip(display_) < 0 || wl_display_roundtrip(display_) < 0) {
        stop();
        return;
      }
      for (const auto &o : outputs_) {
        if (o->size() == cap) {
          if (watched_) {
            stop();
            return;
          }
          watched_ = o.get();
        }
      }
      if (!watched_) {
        stop();
      }
    }

    void stop() {
      watched_ = nullptr;
      for (const auto &o : outputs_) {
        wl_output_destroy(o->proxy);
      }
      outputs_.clear();
      if (registry_) {
        wl_registry_destroy(registry_);
        registry_ = nullptr;
      }
      if (display_) {
        wl_display_disconnect(display_);
        display_ = nullptr;
      }
    }

    /// 擷取迴圈每張叫一次，自己節流。螢幕改成需要重建的大小時回 true
    bool changed(clock::time_point now) {
      if (!watched_ || now < next_) {
        return false;
      }
      next_ = now + std::chrono::milliseconds {100};
      if (!pump() || !watched_) {
        stop();
        return false;
      }
      return settle_.feed(now, cap_, watched_->size());
    }

    extent_t size() const {
      return watched_ ? watched_->size() : extent_t {};
    }

  private:
    struct output_t {
      wl_output *proxy = nullptr;
      std::uint32_t id = 0;
      std::int32_t transform = 0;
      extent_t mode {};

      /// 轉 90／270 度的螢幕（wl_output 的 transform 是奇數）看到的寬高相反
      extent_t size() const {
        return (transform & 1) ? extent_t {mode.h, mode.w} : mode;
      }
    };

    /// 只收已經到的事件，不等
    bool pump() {
      while (wl_display_prepare_read(display_) != 0) {
        if (wl_display_dispatch_pending(display_) < 0) {
          return false;
        }
      }
      wl_display_flush(display_);
      pollfd p {wl_display_get_fd(display_), POLLIN, 0};
      if (::poll(&p, 1, 0) > 0) {
        if (wl_display_read_events(display_) < 0) {
          return false;
        }
      } else {
        wl_display_cancel_read(display_);
      }
      return wl_display_dispatch_pending(display_) >= 0;
    }

    static void on_global(void *data, wl_registry *registry, std::uint32_t id, const char *interface, std::uint32_t version) {
      auto *self = static_cast<watch_t *>(data);
      if (std::strcmp(interface, wl_output_interface.name) != 0) {
        return;
      }
      auto o = std::make_unique<output_t>();
      o->id = id;
      o->proxy = static_cast<wl_output *>(wl_registry_bind(registry, id, &wl_output_interface, std::min<std::uint32_t>(version, 2)));
      wl_output_add_listener(o->proxy, &k_output, o.get());
      self->outputs_.push_back(std::move(o));
    }

    static void on_global_remove(void *data, wl_registry *, std::uint32_t id) {
      auto *self = static_cast<watch_t *>(data);
      if (self->watched_ && self->watched_->id == id) {
        self->watched_ = nullptr;  // 螢幕拔掉由擷取原本的斷線處理；changed() 會收掉連線
      }
    }

    static void on_geometry(void *data, wl_output *, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t, const char *, const char *, std::int32_t transform) {
      static_cast<output_t *>(data)->transform = transform;
    }

    static void on_mode(void *data, wl_output *, std::uint32_t flags, std::int32_t w, std::int32_t h, std::int32_t) {
      if (flags & WL_OUTPUT_MODE_CURRENT) {
        static_cast<output_t *>(data)->mode = {w, h};
      }
    }

    static void on_done(void *, wl_output *) {}

    static void on_scale(void *, wl_output *, std::int32_t) {}

    static constexpr wl_registry_listener k_registry {.global = on_global, .global_remove = on_global_remove};
    static constexpr wl_output_listener k_output {.geometry = on_geometry, .mode = on_mode, .done = on_done, .scale = on_scale};

    wl_display *display_ = nullptr;
    wl_registry *registry_ = nullptr;
    std::vector<std::unique_ptr<output_t>> outputs_;
    output_t *watched_ = nullptr;
    extent_t cap_ {};
    settle_t settle_;
    clock::time_point next_ {};
  };
#endif
}  // namespace portal_output_watch
