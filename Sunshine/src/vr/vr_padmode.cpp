/**
 * @file src/vr/vr_padmode.cpp
 * @brief §VR-PADMODE：手把模式的決策。商店分類與手動選擇的持久化在 vr_storecats.cpp（§VR-UNIFY 共用同一份快取）。
 */
#include "vr_padmode.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <string>
#include <thread>

#include "src/logging.h"
#include "src/platform/common.h"
#include "vr_storecats.h"

#ifdef _WIN32
  #include <windows.h>

  #include "src/platform/windows/steam_scanner.h"
#endif

namespace vr::padmode {

  static_assert(k_dpad_up == platf::DPAD_UP && k_dpad_down == platf::DPAD_DOWN && k_dpad_left == platf::DPAD_LEFT &&
                  k_dpad_right == platf::DPAD_RIGHT && k_start == platf::START && k_back == platf::BACK &&
                  k_left_stick == platf::LEFT_STICK && k_right_stick == platf::RIGHT_STICK && k_left_button == platf::LEFT_BUTTON &&
                  k_right_button == platf::RIGHT_BUTTON && k_a == platf::A && k_b == platf::B && k_x == platf::X && k_y == platf::Y,
                "vr_padmode_map.h 的按鍵旗標必須與 platf::* 同值");

  // ── controller_t ──

  controller_t::controller_t(hooks_t hooks, bool start_thread):
      h_(std::move(hooks)) {
    if (start_thread) {
      worker_ = std::thread([this]() {
        std::unique_lock lk(mtx_);
        while (!stop_) {
          lk.unlock();
          poll_once();
          lk.lock();
          cv_.wait_for(lk, std::chrono::milliseconds(k_poll_ms), [this]() {
            return stop_ || toggle_req_;
          });
        }
      });
    }
  }

  controller_t::~controller_t() {
    {
      std::lock_guard lk(mtx_);
      stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
    std::lock_guard lk(mtx_);
    if (pad_id_ >= 0 && h_.pad_free) {
      h_.pad_free(pad_id_);
      BOOST_LOG(info) << "[VIPLE-VR-PADMODE] session ended, virtual Xbox pad removed";
    }
    pad_id_ = -1;
  }

  bool controller_t::pad_active() const {
    std::lock_guard lk(mtx_);
    return pad_id_ >= 0;
  }

  void controller_t::on_sample(const VIPLE_VR_CONTROLLER_INPUT in[2], int64_t now_ms) {
    on_sample(in, nullptr, nullptr, now_ms);
  }

  void controller_t::on_sample(const VIPLE_VR_CONTROLLER_INPUT in[2], const float *l, const float *r, int64_t now_ms) {
    on_sample(in, l, r, nullptr, now_ms);
  }

  void controller_t::on_sample(const VIPLE_VR_CONTROLLER_INPUT in[2], const float *l, const float *r, const hand_view_in_t *hv, int64_t now_ms) {
    bool wake = false;
    std::string sent_line;
    {
      std::lock_guard lk(mtx_);
      bool held = false;
      if (combo_.step(both_menu(in), now_ms, k_hold_ms, &held)) {
        toggle_req_ = true;
        wake = true;
      }
      const int range = wheel_range_deg(in);
      if (range != wheel_range_) {
        BOOST_LOG(info) << "[VIPLE-VR-WHEEL] steering wheel " << (range ? "on, range=" + std::to_string(range) + " deg" : std::string("off"));
        wheel_range_ = range;
        wheel_.reset();
      }
      if (pad_id_ >= 0 && h_.pad_update) {
        xpad_t x = map_frame(in, held);
        if (range > 0) {
          const bool both = l && r && (in[0].flags & VIPLE_VR_CTRL_ACTIVE) && (in[1].flags & VIPLE_VR_CTRL_ACTIVE);
          if (const auto a = wheel_.step(l, r, both)) {
            x.lx = wheel_to_stick(*a, range);  // 算不出角度時（某一手沒在追蹤）維持搖桿
          }
        }
        bool hand = false;
        if (hv) {
          hand = apply_hand_view(x, in, *hv);  // §PALVR-HANDS P1：按住右手握把時用手的方向推右搖桿 X
        }
        if (!sent_ || !(x == last_)) {
          h_.pad_update(pad_id_, x);
          last_ = x;
          sent_ = true;
        }
        if (hv) {
          // 實際送進 ViGEm 的狀態（不是盤點時算的那份）。有變化才印、每秒最多一行；變化發生在 1 秒內時下一筆補印
          if (!(x == hv_logged_) || hv_log_ms_ < 0) {
            hv_dirty_ = true;
          }
          if (hv_dirty_ && (hv_log_ms_ < 0 || now_ms - hv_log_ms_ >= 1000)) {
            const std::string aim = hv->aim_ok ? std::format("{:.0f},{:.0f}", hv->yaw_deg, hv->pitch_deg) : std::string("na");
            sent_line = std::format("[VIPLE-VR-PADMODE] pad sent id={} xbtn=0x{:08x} LT={} RT={} LS={},{} RS={},{} hand_view={} clutch={} aim={}",
                                    pad_id_, x.buttons, static_cast<int>(x.lt), static_cast<int>(x.rt), static_cast<int>(x.lx), static_cast<int>(x.ly),
                                    static_cast<int>(x.rx), static_cast<int>(x.ry), hand ? 1 : 0, hand_view_clutch(in[1]) ? 1 : 0, aim);
            hv_logged_ = x;
            hv_log_ms_ = now_ms;
            hv_dirty_ = false;
          }
        }
      }
    }
    if (!sent_line.empty()) {
      BOOST_LOG(info) << sent_line;
    }
    if (wake) {
      cv_.notify_all();
    }
  }

  void controller_t::poll_once() {
    bool toggle = false;
    bool active = false;
    {
      std::lock_guard lk(mtx_);
      toggle = toggle_req_;
      toggle_req_ = false;
      active = pad_id_ >= 0;
    }

    const uint32_t pid = h_.scene_pid ? h_.scene_pid() : 0;
    if (pid != pid_) {
      pid_ = pid;
      app_ = pid != 0 && h_.resolve ? h_.resolve(pid) : std::nullopt;
      if (app_) {
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] scene app pid=" << pid << " key=" << app_->key << " name=\"" << app_->name << '"';
      } else {
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] scene app pid=" << pid << (pid ? " (not a known game)" : " (none)");
      }
      decided_ = false;
    }

    if (toggle) {
      const bool want = !active;
      if (app_ && !app_->key.empty()) {
        if (h_.set_override) {
          h_.set_override(app_->key, want);
        }
      } else {
        session_override_set_ = true;
        session_override_ = want;
      }
      BOOST_LOG(info) << "[VIPLE-VR-PADMODE] manual toggle -> " << (want ? "xbox pad" : "vr controllers") << " for "
                      << (app_ ? app_->key + " (" + app_->name + ")" : std::string("no scene app (this session only)"));
      decided_ = true;
      apply(want, source_e::manual);
      return;
    }
    if (decided_) {
      return;
    }

    // §VR-SHORTCUT：覆寫在記住的手動選擇與商店快取之前，快取才蓋不掉。
    // pid 為 0（沒有場景、遊戲已結束）不套用，避免 xbox 在空場景被插上，也保留「遊戲結束就關手把」。
    // 對得到 Steam app id 就用那個；有行程但對不到才傳空字串，hook 改用這一場啟動的 shortcut，而且那個 id 不進商店查詢。
    const bool have_steam_id = app_ && !app_->appid.empty();
    if (h_.shortcut && (have_steam_id || pid_ != 0)) {
      const std::string scene_id = have_steam_id ? app_->appid : std::string {};
      if (const auto o = h_.shortcut(scene_id)) {
        decided_ = true;
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] " << (scene_id.empty() ? "session shortcut" : scene_id)
                        << ": shortcut override: " << (*o ? "xbox pad" : "vr controllers");
        apply(*o, source_e::shortcut);
        return;
      }
    }

    if (!app_ || app_->key.empty()) {
      decided_ = true;
      if (session_override_set_) {
        apply(session_override_, source_e::none);
      } else {
        apply(false, source_e::none);
      }
      return;
    }
    if (h_.get_override) {
      if (const auto o = h_.get_override(app_->key)) {
        decided_ = true;
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] " << app_->key << ": remembered manual choice -> " << (*o ? "xbox pad" : "vr controllers");
        // 記住的選擇：開成手把模式時提示（跟商店判斷一樣），維持 VR 手把不提示
        apply(*o, source_e::store);
        return;
      }
    }
    if (app_->appid.empty() || !h_.tracked) {
      decided_ = true;
      apply(false, source_e::none);
      return;
    }
    const auto t = h_.tracked(app_->appid);
    if (!t) {
      // 商店結果還沒回來：先維持 VR 手把，下一輪再看
      apply(false, source_e::none);
      return;
    }
    decided_ = true;
    BOOST_LOG(info) << "[VIPLE-VR-PADMODE] " << app_->appid << ": store says tracked controllers "
                    << (*t ? "supported -> vr controllers" : "NOT supported -> xbox pad");
    apply(!*t, source_e::store);
  }

  void controller_t::apply(bool want_pad, source_e source) {
    int cur;
    {
      std::lock_guard lk(mtx_);
      cur = pad_id_;
    }
    if (want_pad && cur < 0) {
      // 建立可能要幾十～上百 ms（ViGEm），不持鎖
      const int id = h_.pad_alloc ? h_.pad_alloc() : -1;
      if (id < 0) {
        BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] could not create the virtual Xbox pad (ViGEmBus missing?); staying on vr controllers";
        if (!unavailable_noticed_ && h_.notice) {
          unavailable_noticed_ = true;
          h_.notice(notice_e::pad_unavailable);
        }
        return;
      }
      {
        std::lock_guard lk(mtx_);
        pad_id_ = id;
        sent_ = false;
      }
      const char *how = source == source_e::manual ? "manual" : source == source_e::shortcut ? "shortcut" : "auto";
      BOOST_LOG(info) << "[VIPLE-VR-PADMODE] xbox pad mode ON (" << how << ") pad=" << id;
      if (h_.notice) {
        h_.notice(source == source_e::manual ? notice_e::pad_on_manual : notice_e::pad_on_auto);
      }
    } else if (!want_pad && cur >= 0) {
      {
        std::lock_guard lk(mtx_);
        pad_id_ = -1;
        sent_ = false;
      }
      if (h_.pad_free) {
        h_.pad_free(cur);
      }
      const char *how = source == source_e::manual ? "manual" : source == source_e::shortcut ? "shortcut" : "auto";
      BOOST_LOG(info) << "[VIPLE-VR-PADMODE] xbox pad mode OFF (" << how << ")";
      // 自動關（遊戲結束、換成 VR 手把遊戲）不提示，只有手動切回才提示
      if (source == source_e::manual && h_.notice) {
        h_.notice(notice_e::pad_off_manual);
      }
    } else if (source == source_e::manual && h_.notice) {
      // 手動要求的狀態本來就是現在的狀態，仍然回覆一次讓使用者知道
      h_.notice(want_pad ? notice_e::pad_on_manual : notice_e::pad_off_manual);
    }
  }

  // 商店分類與手動選擇在 vr_storecats（同一份 vr_padmode.json）。這裡只留原來的進入點。
  // 非 Steam appid（空的、或不是 1～10 位數字）維持 VR 手把，不排背景查詢。跟搬出去之前一樣。

  std::optional<bool> tracked_controller(const std::string &appid) {
    if (!::vr::storecats::app_id_ok(appid)) {
      return true;
    }
    return ::vr::storecats::tracked(appid);
  }

  std::optional<bool> manual_override(const std::string &key) {
    return ::vr::storecats::manual_override(key);
  }

  void set_manual_override(const std::string &key, bool pad) {
    ::vr::storecats::set_manual_override(key, pad);
  }

  // ── PID → 遊戲 ──

#ifdef _WIN32
  namespace {
    std::wstring lower(std::wstring s) {
      std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(::towlower(c));
      });
      return s;
    }

    std::string narrow(const std::wstring &w) {
      if (w.empty()) {
        return {};
      }
      const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
      std::string s(n > 0 ? n : 0, '\0');
      if (n > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), s.data(), n, nullptr, nullptr);
      }
      return s;
    }

    std::wstring widen(const std::string &s) {
      if (s.empty()) {
        return {};
      }
      const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
      std::wstring w(n > 0 ? n : 0, L'\0');
      if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), w.data(), n);
      }
      return w;
    }

    std::wstring normalize_dir(std::wstring d) {
      std::replace(d.begin(), d.end(), L'/', L'\\');
      while (!d.empty() && d.back() == L'\\') {
        d.pop_back();
      }
      return lower(d) + L"\\";
    }
  }  // namespace

  std::optional<app_t> resolve_pid(uint32_t pid) {
    if (pid == 0) {
      return std::nullopt;
    }
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
      BOOST_LOG(info) << "[VIPLE-VR-PADMODE] cannot open scene process " << pid << " (error " << GetLastError() << ')';
      return std::nullopt;
    }
    wchar_t buf[MAX_PATH * 2] {};
    DWORD n = (DWORD) std::size(buf);
    const BOOL ok = QueryFullProcessImageNameW(h, 0, buf, &n);
    CloseHandle(h);
    if (!ok || n == 0) {
      return std::nullopt;
    }
    const std::wstring path(buf, n);
    std::wstring lpath = lower(path);
    std::replace(lpath.begin(), lpath.end(), L'/', L'\\');

    if (const auto scan = viple::steam::scan_cached()) {
      const viple::steam::App *best = nullptr;
      size_t best_len = 0;
      for (const auto &a : scan->apps) {
        if (a.install_dir.empty()) {
          continue;
        }
        const std::wstring dir = normalize_dir(widen(a.install_dir));
        if (lpath.size() > dir.size() && lpath.compare(0, dir.size(), dir) == 0 && dir.size() > best_len) {
          best = &a;
          best_len = dir.size();
        }
      }
      if (best) {
        return app_t {best->app_id, best->app_id, best->name};
      }
    }
    const auto slash = path.find_last_of(L"\\/");
    const std::wstring file = slash == std::wstring::npos ? path : path.substr(slash + 1);
    return app_t {"exe:" + narrow(lower(file)), "", narrow(file)};
  }
#else
  std::optional<app_t> resolve_pid(uint32_t) {
    return std::nullopt;
  }
#endif

}  // namespace vr::padmode
